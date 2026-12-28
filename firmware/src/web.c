/*
 * Small web server: one page, a few JSON documents and POST actions.
 * The page is public and holds the login form, and /api/hello gives it what it
 * needs to sign; everything else must carry a signature (see auth.c).
 * Replies are generated in pieces and end by closing the connection.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "CH57x_common.h"
#include "eth_driver.h"
#include "app.h"

extern const uint8_t web_page[];
extern const uint32_t web_page_len;

#define NCONN      2
#define BODY_MAX   192        /* also the longest command line */
#define LINE_MAXW  160
#define IDLE_MS    8000

enum { C_FREE, C_HEAD, C_BODY, C_UPLOAD, C_SEND, C_CLOSING };
enum { R_NONE, R_PAGE, R_STATUS, R_CFG, R_MAC, R_FEAT, R_HELLO, R_TEXT };

struct conn {
    uint8_t state, sock, reply, post, sig, long_line;
    uint8_t mac[MAC_LEN];       /* the signature and its counter */
    uint32_t count;
    uint8_t chip, listed;       /* walking the MAC table */
    uint16_t llen, blen, addr;
    uint16_t step, off, chunk_len;
    uint32_t clen, pos, seen;
    const char *text;
    char path[48];
    union {                     /* the header lines come first, then the body */
        char line[LINE_MAXW];
        char body[BODY_MAX];
    };
};

static struct conn conns[NCONN];
/* an upload is let in only after a signed request from the same place */
static uint32_t ticket_ip, ticket_count, ticket_until;
static uint32_t last_request;

uint32_t web_idle_ms(void) { return ms_now - last_request; }
/* one reply piece; owned by one connection while it is being sent */
static char chunk[448];
static struct conn *chunk_owner;
static uint16_t cn;
static uint32_t confirm_by;     /* a VLAN change waits to be confirmed until then */
static uint32_t install_len;    /* a checked update waits to be installed */
static uint8_t reboot_due;

#define CONFIRM_MS 60000
#define MOVE_MS    180000   /* a new management VLAN: time to find the new address */

int web_vlan_pending(void) { return confirm_by != 0; }

static struct conn *find(uint8_t sock)
{
    int i;

    for (i = 0; i < NCONN; i++)
        if (conns[i].state != C_FREE && conns[i].sock == sock)
            return &conns[i];
    return 0;
}

static struct conn *uploading;

static void drop(struct conn *c)
{
    if (uploading == c)
        uploading = 0;
    if (chunk_owner == c)
        chunk_owner = 0;
    c->state = C_FREE;
}

static void shut(struct conn *c)
{
    WCHNET_SocketClose(c->sock, TCP_CLOSE_NORMAL);
    drop(c);
}

SEAM void web_open(uint8_t sock)
{
    int i;
    struct conn *c = find(sock);

    if (c)
        drop(c);
    for (i = 0; i < NCONN; i++)
        if (conns[i].state == C_FREE) {
            c = &conns[i];
            memset(c, 0, sizeof(*c));
            c->sock = sock;
            c->state = C_HEAD;
            c->seen = ms_now;
            return;
        }
    WCHNET_SocketClose(sock, TCP_CLOSE_RST);
}

void web_closed(uint8_t sock)
{
    struct conn *c = find(sock);

    if (c)
        drop(c);
}

/* ---- request ---- */
static int starts(const char *line, const char *name)
{
    int i;

    for (i = 0; name[i]; i++)
        if ((line[i] | 0x20) != (name[i] | 0x20))
            return 0;
    while (line[i] == ' ')
        i++;
    return i;
}

static void header_line(struct conn *c)
{
    int i;

    if (!c->path[0]) {
        char *sp;
        const char *p = c->line;
        if (!strncmp(p, "GET ", 4))
            p += 4;
        else if (!strncmp(p, "POST ", 5)) {
            p += 5;
            c->post = 1;
        } else {
            strcpy(c->path, "?");
            return;
        }
        sp = strchr(p, ' ');
        if (sp)
            *sp = 0;
        strncpy(c->path, p, sizeof(c->path) - 1);
        return;
    }
    if ((i = starts(c->line, "authorization:")) && !strncmp(c->line + i, "GPS ", 4)) {
        c->sig = (uint8_t)auth_parse(c->line + i + 4, &c->count, c->mac);
    } else if ((i = starts(c->line, "content-length:"))) {
        unsigned long v = strtoul(c->line + i, 0, 10);
        c->clen = v;
    }
}

static uint32_t peer_ip(const struct conn *c)
{
    uint32_t ip;

    memcpy(&ip, SocketInf[c->sock].IPAddr, 4);
    return ip;
}

/* ---- actions ---- */
static int query(const char *s, const char *key, char *out, int max)
{
    size_t k = strlen(key);

    while (s && *s) {
        if (!strncmp(s, key, k) && s[k] == '=') {
            int n = 0;
            s += k + 1;
            while (*s && *s != '&' && n < max - 1) {
                char ch = *s++;
                if (ch == '+')
                    ch = ' ';
                else if (ch == '%' && s[0] && s[1]) {
                    char h[3] = { s[0], s[1], 0 };
                    ch = (char)strtoul(h, 0, 16);
                    s += 2;
                }
                out[n++] = ch;
            }
            out[n] = 0;
            return 1;
        }
        s = strchr(s, '&');
        if (s)
            s++;
    }
    out[0] = 0;
    return 0;
}

static int ip_value(const char *body, const char *key, uint8_t *ip)
{
    char v[20], *p = v, *e;
    uint8_t out[4];
    int i;

    if (!query(body, key, v, sizeof(v)))
        return 0;
    for (i = 0; i < 4; i++) {
        unsigned long n = strtoul(p, &e, 10);
        if (e == p || n > 255 || *e != (i < 3 ? '.' : 0))
            return -1;
        out[i] = (uint8_t)n;
        p = e + 1;
    }
    memcpy(ip, out, 4);
    return 0;
}

static long num_value(const char *s, const char *key, long def)
{
    char v[12];

    return query(s, key, v, sizeof(v)) && v[0] ? strtol(v, 0, 10) : def;
}

static const char *store(void)
{
    return config_save() ? "write failed" : "ok";
}

/* the page sends the new salt and the new key, masked; never the password */
static const char *password(const struct conn *c)
{
    char v[2 * KEY_LEN + 1];
    uint8_t salt[SALT_LEN], key[KEY_LEN];

    query(c->body, "s", v, sizeof(v));
    if (unhex(v, salt, SALT_LEN))
        return "invalid request";
    query(c->body, "k", v, sizeof(v));
    if (unhex(v, key, KEY_LEN))
        return "invalid request";
    auth_unmask(c->count, key);
    /* only the page can check the length: here there is just the key */
    return password_set_key(salt, key) ? "write failed" : "password changed";
}

static const char *settings(const char *b)
{
    char host[sizeof(cfg.host)];
    long n;

    if (ip_value(b, "ip", cfg.ip) || ip_value(b, "mask", cfg.mask) ||
        ip_value(b, "gw", cfg.gw) || ip_value(b, "ctrl", cfg.ctrl_ip)) {
        config_load();
        return "invalid IP address";
    }
    if (query(b, "host", host, sizeof(host)))
        host_set(host);
    cfg.dhcp = num_value(b, "dhcp", cfg.dhcp) != 0;
    cfg.unifi = num_value(b, "unifi", cfg.unifi) != 0;
    cfg.poe_save = num_value(b, "keep", cfg.poe_save) != 0;
    n = num_value(b, "cport", cfg.ctrl_port);
    if (n > 0 && n <= 65535)
        cfg.ctrl_port = (uint16_t)n;
    n = num_value(b, "limit", cfg.poe_limit_w);
    if (n >= 0 && n <= 1000)
        cfg.poe_limit_w = (uint16_t)n;
    n = num_value(b, "uplink", cfg.uplink);
    if (n >= 1 && n <= NPORTS)
        cfg.uplink = (uint8_t)n;
    return config_save() ? "write failed" : "saved; network and UniFi apply at the next restart";
}

/* a name as received: printable, and harmless inside JSON */
static void clean_name(const char *body, char *out, int max)
{
    int i;

    query(body, "name", out, max);
    for (i = 0; out[i]; i++)
        if (out[i] < 0x20 || out[i] > 0x7E || out[i] == '"' || out[i] == '\\')
            out[i] = '_';
}

/* "a,b,c" -> at most n numbers; returns how many were read */
static int list(const char *body, const char *key, uint16_t *out, int n, int base)
{
    char v[96], *p = v, *e;
    int i = 0;

    query(body, key, v, sizeof(v));
    while (i < n && *p) {
        unsigned long x = strtoul(p, &e, base);
        if (e == p)
            break;
        out[i++] = (uint16_t)x;
        p = *e ? e + 1 : e;
    }
    return i;
}

/* v=vid:members:untagged,... (masks in hex), p=pvid,..., on=0|1 */
static const char *vlan_action(const char *b)
{
    struct vlan t[NVLAN];
    uint16_t pvid[NPORTS], mask = 0;
    char v[176], *p = v;
    const char *err;
    int i, k, n = 0;
    long mgmt = num_value(b, "m", mgmt_vid()), before = cfg.vlan_on ? mgmt_vid() : 1;

    memset(t, 0, sizeof(t));
    query(b, "v", v, sizeof(v));
    while (*p && n < NVLAN) {
        char *e;
        unsigned long id = strtoul(p, &e, 10), m, u;
        if (*e != ':' || id < 1 || id > 4094)
            return "invalid VLAN list";
        m = strtoul(e + 1, &e, 16);
        if (*e != ':')
            return "invalid VLAN list";
        u = strtoul(e + 1, &e, 16);
        for (k = 0; k < n; k++)
            if (t[k].id == id)
                return "two VLANs with the same number";
        t[n].id = (uint16_t)id;
        t[n].members = (uint16_t)(m & ((1 << NPORTS) - 1));
        t[n].untagged = (uint16_t)(u & t[n].members);
        n++;
        p = *e == ',' ? e + 1 : e;
    }
    if (!n || t[0].id != 1)
        return "the first VLAN must be 1";
    for (k = 0; k < n && t[k].id != mgmt; k++)
        ;
    if (k == n || !t[k].members)
        return "the management VLAN must exist and have a port";
    if (list(b, "p", pvid, NPORTS, 10) != NPORTS)
        return "PVID mancanti";
    for (i = 0; i < NPORTS; i++) {
        for (k = 0; k < n && t[k].id != pvid[i]; k++)
            ;
        if (k == n)
            return "a PVID names a VLAN that does not exist";
        mask |= t[k].members & (1u << i);
    }
    if (mask != (1 << NPORTS) - 1)
        return "each port must belong to the VLAN of its PVID";

    for (k = 0; k < NVLAN; k++) {       /* keep the names given to each id */
        for (i = 0; i < NVLAN; i++)
            if (t[k].id && cfg.vlan[i].id == t[k].id)
                memcpy(t[k].name, cfg.vlan[i].name, sizeof(t[k].name));
    }
    memcpy(cfg.vlan, t, sizeof(t));
    memcpy(cfg.pvid, pvid, sizeof(pvid));
    cfg.vlan_on = num_value(b, "on", 0) != 0;
    cfg.mgmt_vid = (uint16_t)(mgmt == 1 ? 0 : mgmt);
    err = sw_apply(SW_VLAN);
    if (err) {
        config_load();
        return err;
    }
    k = cfg.dhcp && (cfg.vlan_on ? mgmt : 1) != before;
    confirm_by = ms_now + (k ? MOVE_MS : CONFIRM_MS);
    confirm_by += !confirm_by;
    return k ? "applied: confirm within 3 minutes from the new address" : "applied: confirm within 60 seconds";
}

static const char *speed_action(int p, long v)
{
    if (v < 0 || v > 5)
        return "invalid value";
    if (p == cfg.uplink && v > 1)
        return "the uplink port only allows auto and 1000";
    cfg.speed[p - 1] = (uint8_t)v;
    if (sw_port_speed(p)) {
        config_load();
        return "the switch does not answer";
    }
    return store();
}

static const char *applied(int what)
{
    const char *err = sw_apply(what);

    if (err) {
        config_load();
        return err;
    }
    return store();
}

static const char *action(const struct conn *c)
{
    const char *path = c->path, *body = c->body;
    const char *q = strchr(path, '?');
    char a[8];
    int p, i;

    q = q ? q + 1 : "";
    p = (int)num_value(q, "p", 0);
    query(q, "a", a, sizeof(a));

    if (!strcmp(path, "/api/confirm")) {
        if (!confirm_by)
            return "nothing to confirm";
        confirm_by = 0;
        return store();
    }
    if (!strcmp(path, "/api/revert")) {
        if (!confirm_by)
            return "nothing to undo";
        confirm_by = 1;         /* web_poll puts the old set-up back */
        return "ok";
    }
    if (confirm_by)
        return "confirm or undo the VLAN change first";
    if (!strcmp(path, "/api/password"))
        return password(c);
    if (password_is_default())
        return "change the password first";
    if (!strcmp(path, "/api/fwstart")) {
        ticket_ip = peer_ip(c);
        ticket_count = c->count;
        ticket_until = (ms_now + 60000) | 1;
        return "ok";
    }

    if (!strncmp(path, "/api/poe?", 9) && p >= 1 && p <= NPOE) {
        if (!strcmp(a, "cycle"))
            poe_cycle(p);
        else
            poe_set(p, !strcmp(a, "on"));
        if (cfg.poe_save && strcmp(a, "cycle"))
            config_save();
        return "ok";
    }
    if (!strncmp(path, "/api/port?", 10) && p >= 1 && p <= NPORTS) {
        if (p == cfg.uplink && strcmp(a, "on"))
            return "this is the uplink port: change it in System first";
        if (sw_port_enable(p, !strcmp(a, "on")))
            return "the switch does not answer";
        ports[p - 1].enabled = !strcmp(a, "on");
        if (cfg.poe_save)
            config_save();
        return "ok";
    }
    if (!strncmp(path, "/api/name?", 10) && p >= 1 && p <= NPORTS) {
        clean_name(body, cfg.name[p - 1], sizeof(cfg.name[0]));
        return store();
    }
    if (!strncmp(path, "/api/speed?", 11) && p >= 1 && p <= NPORTS)
        return speed_action(p, num_value(q, "v", -1));
    if (!strncmp(path, "/api/map?", 9) && p >= 1 && p <= NPORTS) {
        cfg.map[p - 1] = (uint8_t)(((num_value(q, "chip", 0) & 1) << 4) | (num_value(q, "port", 0) & 7));
        return store();
    }
    if (!strcmp(path, "/api/vlan"))
        return vlan_action(body);
    if (!strncmp(path, "/api/vname?", 11)) {
        p = (int)num_value(q, "id", 0);
        for (i = 0; i < NVLAN; i++)
            if (p && cfg.vlan[i].id == p) {
                clean_name(body, cfg.vlan[i].name, sizeof(cfg.vlan[i].name));
                return store();
            }
        return "no such VLAN";
    }
    if (!strcmp(path, "/api/mirror")) {
        cfg.mirror_dst = (uint8_t)num_value(body, "dst", 0);
        cfg.mirror_src = (uint16_t)num_value(body, "src", 0);
        cfg.mirror_dir = (uint8_t)(num_value(body, "dir", 3) & 3);
        return applied(SW_MIRROR);
    }
    if (!strcmp(path, "/api/iso")) {
        list(body, "m", cfg.iso_block, NPORTS, 16);
        return applied(SW_ISO);
    }
    if (!strcmp(path, "/api/rate")) {
        list(body, "in", cfg.rate_in, NPORTS, 10);
        list(body, "out", cfg.rate_out, NPORTS, 10);
        return applied(SW_RATE);
    }
    if (!strcmp(path, "/api/storm")) {
        list(body, "v", cfg.storm, 3, 10);
        return applied(SW_STORM);
    }
    if (!strcmp(path, "/api/eee")) {
        cfg.eee = (uint16_t)num_value(body, "m", 0);
        return applied(SW_EEE);
    }
    if (!strcmp(path, "/api/internal")) {
        uint16_t x[3] = { 0xFF, 0xFF, 0xFF };
        list(body, "v", x, 3, 10);
        cfg.link_port[0] = (uint8_t)x[0];
        cfg.link_port[1] = (uint8_t)x[1];
        cfg.cpu_port = (uint8_t)x[2];
        return store();
    }
    if (!strcmp(path, "/api/flush")) {
        sw_mac_flush();
        return "MAC table cleared";
    }
    if (!strcmp(path, "/api/settings"))
        return settings(body);
    if (!strcmp(path, "/api/forget")) {
        unifi_forget();
        return "adoption removed";
    }
    if (!strcmp(path, "/api/reboot")) {
        reboot_due = 1;
        return "restarting the management chip";
    }
    if (!strcmp(path, "/api/defaults")) {
        password_reset();
        config_defaults();
        unifi_forget();
        sw_apply(SW_ALL);
        if (config_save())
            return "write failed";
        reboot_due = 1;
        return "factory settings restored, restarting";
    }
    return "unknown request";
}

/* ---- firmware upload: the body goes to flash in line-buffer sized pieces ---- */
static void text_reply(struct conn *c, const char *text)
{
    c->state = C_SEND;
    c->reply = R_TEXT;
    c->text = text;
    c->step = 1;    /* needs the reply header first */
    if (uploading == c)
        uploading = 0;
}

static void upload_start(struct conn *c)
{
    if (!ticket_until || (long)(ticket_until - ms_now) < 0 || c->sig != SIG_NEW ||
        c->count != ticket_count || peer_ip(c) != ticket_ip) {
        text_reply(c, "login required");
        return;
    }
    if (password_is_default()) {
        text_reply(c, "change the password first");
        return;
    }
    if (confirm_by || uploading || install_len) {
        text_reply(c, "another operation is in progress");
        return;
    }
    if (c->clen < 1024 || c->clen > APP_MAX) {
        text_reply(c, "invalid file size");
        return;
    }
    ticket_until = 0;
    uploading = c;
    c->state = C_UPLOAD;
    c->pos = 0;
    c->llen = 0;
}

static void upload_byte(struct conn *c, uint8_t ch)
{
    const char *q, *err;
    char v[12];

    c->line[c->llen++] = (char)ch;
    if (c->llen < 128 && c->pos + c->llen < c->clen)
        return;
    if (fw_write(c->pos, (const uint8_t *)c->line, c->llen)) {
        text_reply(c, "write failed");
        return;
    }
    c->pos += c->llen;
    c->llen = 0;
    if (c->pos < c->clen)
        return;
    q = strchr(c->path, '?');
    query(q ? q + 1 : "", "crc", v, sizeof(v));
    err = fw_check(c->clen, (uint32_t)strtoul(v, 0, 16));
    /* the signature covers the whole file, as it now lies in flash */
    if (!err && !auth_mac(c->count, c->mac, "POST", c->path, (const void *)STAGE_ADDR, c->clen))
        err = "invalid file signature";
    if (!err)
        install_len = c->clen;
    text_reply(c, err ? err : "ok");
}

static void add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* one command of the serial console, its output as the reply; "save" keeps it */
static void command(struct conn *c)
{
    char *a[NARGS] = { 0 };
    int n;

    if (password_is_default() || confirm_by || chunk_owner) {
        c->text = password_is_default() ? "change the password first" :
                  confirm_by ? "confirm or undo the VLAN change first" : "busy, try again";
        c->step = 1;
        return;
    }
    cn = 0;
    add("HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nConnection: close\r\n\r\n");
    n = console_words(c->body, a);
    log_capture(chunk + cn, (int)sizeof(chunk) - cn);
    if (!n || !strcmp(a[0], "password") || !strcmp(a[0], "logout") || !strcmp(a[0], "reboot") ||
        !strcmp(a[0], "defaults") || !cli_run(n, a))
        log_puts("error: command not available\r\n");
    cn = (uint16_t)(cn + log_captured());
    chunk_owner = c;
    c->off = 0;
    c->chunk_len = cn;
    c->step = 1;
}

static void route(struct conn *c)
{
    c->state = C_SEND;
    c->reply = R_TEXT;
    c->body[c->blen] = 0;
    if (!c->post && !strcmp(c->path, "/")) {
        c->reply = R_PAGE;
        return;
    }
    if (!c->post && !strcmp(c->path, "/api/hello")) {
        c->reply = R_HELLO;
        return;
    }
    switch (auth_request(peer_ip(c), c->sig, c->count, c->mac, c->post ? "POST" : "GET",
                         c->path, c->body, c->blen)) {
    case AUTH_BAD:
        c->text = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        return;
    case AUTH_OLD:
        c->text = "HTTP/1.1 409 Conflict\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        return;
    case AUTH_PAUSED:
        c->text = "HTTP/1.1 429 Too Many Requests\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        return;
    }
    if (c->post && !strcmp(c->path, "/api/cmd"))
        command(c);
    else if (c->post) {
        c->text = action(c);
        c->step = 1;    /* needs the reply header first */
    } else if (!strcmp(c->path, "/api/status"))
        c->reply = R_STATUS;
    else if (password_is_default())
        c->text = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    else if (!strcmp(c->path, "/api/cfg"))
        c->reply = R_CFG;
    else if (!strcmp(c->path, "/api/mac"))
        c->reply = R_MAC;
    else if (!strcmp(c->path, "/api/feat"))
        c->reply = R_FEAT;
    else
        c->text = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
}

SEAM void web_input(uint8_t sock, const uint8_t *p, int len)
{
    struct conn *c = find(sock);

    if (!c)
        return;
    c->seen = ms_now;
    last_request = ms_now;
    while (len-- > 0) {
        char ch = (char)*p++;
        if (c->state == C_HEAD) {
            if (ch == '\n') {
                if (c->llen && c->line[c->llen - 1] == '\r')
                    c->llen--;
                c->line[c->llen] = 0;
                if (!c->llen && !c->long_line && c->post && !strncmp(c->path, "/api/fw?", 8)) {
                    upload_start(c);
                } else if (!c->llen && !c->long_line) {
                    if (c->clen >= BODY_MAX) {
                        shut(c);
                        return;
                    }
                    c->state = C_BODY;
                    if (!c->clen)
                        route(c);
                } else if (c->llen) {
                    header_line(c);
                }
                c->llen = 0;
                c->long_line = 0;
            } else if (c->llen < LINE_MAXW - 1) {
                c->line[c->llen++] = ch;
            } else {
                c->long_line = 1;
            }
        } else if (c->state == C_UPLOAD) {
            upload_byte(c, (uint8_t)ch);
        } else if (c->state == C_BODY) {
            c->body[c->blen++] = ch;
            if (c->blen >= c->clen)
                route(c);
        }
    }
}

/* ---- reply ---- */
static void add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void add(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(chunk + cn, sizeof(chunk) - cn, fmt, ap);
    va_end(ap);
    if (n > 0)
        cn = (uint16_t)(cn + n < (int)sizeof(chunk) ? cn + n : (int)sizeof(chunk) - 1);
}

/* printf of the small C library has no 64 bit support */
static const char *u64s(uint64_t v)
{
    static char b[4][21];
    static uint8_t n;
    char *e = b[n = (n + 1) & 3] + 20;

    *e = 0;
    do {
        *--e = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    return e;
}

#define IPF "%u.%u.%u.%u"
#define IPA(a) a[0], a[1], a[2], a[3]

/* step 0: device, step 1..NPORTS: one port, last: closing brackets */
static int status_piece(int step)
{
    long left = confirm_by ? (long)(confirm_by - ms_now) / 1000 : 0;

    cn = 0;
    if (step == 0) {
        int ad, ok, fail, http, vlan;
        unifi_json(&ad, &ok, &fail, &http, &vlan);
        add("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n");
        add("{\"fw\":\"%s\",\"up\":%lu,\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"ip\":\"" IPF "\",\"mask\":\"" IPF "\",\"gw\":\"" IPF "\",\"host\":\"%s\",",
            FW_VERSION, (unsigned long)(ms_now / 1000),
            net.mac[0], net.mac[1], net.mac[2], net.mac[3], net.mac[4], net.mac[5], IPA(net.ip), IPA(net.mask), IPA(net.gw), cfg.host);
        add("\"poeok\":%u,\"dv\":%u,\"dw\":%u,\"defpass\":%u,", poe.valid, poe.dv, poe_total_dw(),
            password_is_default());
        add("\"pend\":%ld,\"u\":{\"ad\":%d,\"ok\":%d,\"fail\":%d,\"http\":%d,\"vlan\":%d},",
            left > 0 ? left : 0, ad, ok, fail, http, vlan);
    } else if (step == 1) {
        add("\"c\":{\"dhcp\":%u,\"ip\":\"" IPF "\",\"mask\":\"" IPF "\",\"gw\":\"" IPF "\",",
            cfg.dhcp, IPA(cfg.ip), IPA(cfg.mask), IPA(cfg.gw));
        add("\"unifi\":%u,\"ctrl\":\"" IPF "\",\"cport\":%u,\"limit\":%u,\"uplink\":%u,\"keep\":%u},\"ports\":[",
            cfg.unifi, IPA(cfg.ctrl_ip), cfg.ctrl_port, cfg.poe_limit_w, cfg.uplink, cfg.poe_save);
    } else if (step < NPORTS + 2) {
        int i = step - 2;
        const struct port_stat *s = &ports[i];
        add("%s{\"name\":\"%s\",\"up\":%u,\"speed\":%u,\"full\":%u,\"en\":%u,\"chip\":%u,\"sp\":%u,",
            i ? "," : "", cfg.name[i], s->up, s->speed, s->full, s->enabled, cfg.map[i] >> 4, cfg.map[i] & 7);
        add("\"poe\":%d,\"dw\":%u,\"spd\":%u,", i < NPOE ? poe_port_on(i + 1) : -1, i < NPOE ? poe.dw[i] : 0,
            cfg.speed[i]);
        add("\"t\":%u,\"rx\":%s,\"tx\":%s,\"rxp\":%s,\"txp\":%s,\"err\":%lu,\"drop\":%lu}",
            s->at, u64s(s->rx_bytes), u64s(s->tx_bytes), u64s(s->rx_pkts), u64s(s->tx_pkts),
            (unsigned long)s->rx_err, (unsigned long)s->tx_drop);
    } else if (step == NPORTS + 2) {
        add("]}");
    } else {
        return 0;
    }
    return 1;
}

#define HEAD_JSON "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"

static void add_list(const char *name, const uint16_t *v, int n)
{
    int i;

    add("\"%s\":[", name);
    for (i = 0; i < n; i++)
        add("%s%u", i ? "," : "", v[i]);
    add("]");
}

static int cfg_piece(int step)
{
    cn = 0;
    if (step == 0) {
        int c, link, cpu;
        add(HEAD_JSON "{\"on\":%u,\"mv\":%u,\"int\":[", cfg.vlan_on, mgmt_vid());
        for (c = 0; c < 2; c++) {
            sw_internal(c, &link, &cpu);
            add("%s{\"link\":%d,\"cpu\":%d}", c ? "," : "", smi_present(c) ? link : -1, smi_present(c) ? cpu : -1);
        }
        add("],\"set\":[%u,%u,%u],\"vlan\":[", cfg.link_port[0], cfg.link_port[1], cfg.cpu_port);
    } else if (step <= NVLAN) {
        const struct vlan *v = &cfg.vlan[step - 1];
        if (v->id)
            add("%s{\"id\":%u,\"m\":%u,\"u\":%u,\"n\":\"%.11s\"}", step > 1 ? "," : "", v->id, v->members,
                v->untagged, v->name);
    } else if (step == NVLAN + 1) {
        add("],");
        add_list("pvid", cfg.pvid, NPORTS);
        add(",\"mir\":{\"src\":%u,\"dst\":%u,\"dir\":%u},", cfg.mirror_src, cfg.mirror_dst, cfg.mirror_dir);
        add_list("iso", cfg.iso_block, NPORTS);
    } else if (step == NVLAN + 2) {
        add(",");
        add_list("in", cfg.rate_in, NPORTS);
        add(",");
        add_list("out", cfg.rate_out, NPORTS);
    } else if (step == NVLAN + 3) {
        add(",");
        add_list("storm", cfg.storm, 3);
        add(",\"eee\":%u}", cfg.eee);
    } else {
        return 0;
    }
    return 1;
}

/* the settings of the newer features, as the commands that set them */
static int feat_piece(int step)
{
    int head;

    cn = 0;
    if (step == 0) {
        add("HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nCache-Control: no-store\r\n"
            "Connection: close\r\n\r\n");
        return 1;
    }
    head = step - 1;
    log_capture(chunk, (int)sizeof(chunk));
    if (head <= NACL + 1)
        cli_features(head);
    else if (head == NACL + 2)
        cli_feature_state();
    cn = (uint16_t)log_captured();
    return head <= NACL + 2;
}

/* one table entry per piece, read from the chips as the reply is sent */
static int mac_piece(struct conn *c)
{
    struct mac_entry e;
    int front, cpu, link;

    cn = 0;
    if (c->step == 0) {
        add(HEAD_JSON "[");
        return 1;
    }
    while (c->chip < 2) {
        if (!sw_mac_next(c->chip, &c->addr, &e)) {
            c->chip++;
            c->addr = 0;
            continue;
        }
        front = sw_front(c->chip, e.port);
        if (!front) {       /* this processor, or learned by the other chip */
            sw_internal(c->chip, &link, &cpu);
            if (e.port != cpu)
                continue;
        }
        add("%s{\"m\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"v\":%u,\"p\":%d,\"a\":%u}", c->listed ? "," : "",
            e.mac[0], e.mac[1], e.mac[2], e.mac[3], e.mac[4], e.mac[5], e.vid, front, e.age);
        c->listed = 1;
        return 1;
    }
    if (c->chip == 2) {
        c->chip = 3;
        add("]");
        return 1;
    }
    return 0;
}

#define PIECES(r) ((r) >= R_STATUS && (r) <= R_HELLO)

static int hello_piece(const struct conn *c)
{
    if (c->step)
        return 0;
    cn = 0;
    add("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n");
    auth_hello(chunk + cn, (int)sizeof(chunk) - cn, peer_ip(c));
    cn = (uint16_t)(cn + strlen(chunk + cn));
    return 1;
}

static void send_more(struct conn *c)
{
    const char *p;
    uint32_t n;
    int sent;

    if (c->reply == R_PAGE) {
        static const char head[] = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                                   "Content-Encoding: gzip\r\nX-Frame-Options: DENY\r\n"
                                   "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
        if (c->step == 0) {
            p = head + c->off;
            n = sizeof(head) - 1 - c->off;
            sent = net_tcp_send(c->sock, p, n);
            c->off = (uint16_t)(c->off + sent);
            if ((uint32_t)sent == n)
                c->step = 1;
        } else {
            n = web_page_len - c->pos;
            sent = net_tcp_send(c->sock, web_page + c->pos, n > 1024 ? 1024 : n);
            c->pos += sent;
            if (c->pos >= web_page_len)
                c->state = C_CLOSING;
        }
    } else {
        /* generated replies go through the shared piece buffer */
        if (chunk_owner && chunk_owner != c)
            return;
        if (!chunk_owner) {
            if (PIECES(c->reply)) {
                if (!(c->reply == R_STATUS ? status_piece(c->step) :
                      c->reply == R_CFG ? cfg_piece(c->step) :
                      c->reply == R_FEAT ? feat_piece(c->step) :
                      c->reply == R_HELLO ? hello_piece(c) : mac_piece(c))) {
                    c->state = C_CLOSING;
                    return;
                }
                if (!cn) {      /* a free VLAN slot: nothing to send */
                    c->step++;
                    return;
                }
            } else if (c->step == 1) {
                cn = 0;
                add("HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nConnection: close\r\n\r\n%s", c->text);
            } else {
                cn = 0;
                add("%s", c->text);
            }
            chunk_owner = c;
            c->off = 0;
            c->chunk_len = cn;
        }
        n = (uint32_t)(c->chunk_len - c->off);
        sent = net_tcp_send(c->sock, chunk + c->off, n);
        c->off = (uint16_t)(c->off + sent);
        if ((uint32_t)sent == n) {
            chunk_owner = 0;
            if (PIECES(c->reply))
                c->step++;
            else
                c->state = C_CLOSING;
        }
    }
    if (sent)
        c->seen = ms_now;
}

static int sending(void)
{
    int i;

    for (i = 0; i < NCONN; i++)
        if (conns[i].state == C_SEND)
            return 1;
    return 0;
}

SEAM void web_poll(void)
{
    static uint32_t due;
    int i;

    for (i = 0; i < NCONN; i++) {
        struct conn *c = &conns[i];
        if (c->state == C_FREE)
            continue;
        if (c->state == C_SEND)
            send_more(c);
        if (c->state == C_CLOSING)
            shut(c);
        else if (ms_now - c->seen > IDLE_MS)
            shut(c);
    }
    if (confirm_by && (confirm_by == 1 || (long)(ms_now - confirm_by) >= 0)) {
        /* nobody confirmed, perhaps because they no longer can: go back */
        confirm_by = 0;
        config_load();
        sw_apply(SW_VLAN);
        log_printf("VLAN change undone\r\n");
    }
    if (reboot_due || install_len) {
        if (!due)
            due = ms_now | 1;
        else if (ms_now - due > 500 && !sending()) {
            if (install_len)
                fw_apply(install_len);
            sys_reboot();
        }
    }
}
