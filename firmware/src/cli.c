/*
 * Configuration from the serial console: everything the web page can set.
 * "show config" prints the settings as commands that set them again, so a
 * copy of the output is a backup.
 *
 * Settings take effect at once (VLANs only with "vlan on"), are kept across a
 * restart only after "save", and failures print a line starting with "error:".
 */
#include <stdlib.h>
#include <string.h>
#include "app.h"

#define ALL ((1u << NPORTS) - 1)

static const char *const speeds[6] = { "auto", "1000", "100", "100h", "10", "10h" };

static const char help[] =
    "show:     status | show config | vlan | mac [flush] | unifi\r\n"
    "ports:    port <n> on|off | name <n> <text> | speed <n> auto|1000|100|100h|10|10h\r\n"
    "poe:      poe <n> on|off|cycle | limit <watt, 0=none> | keep on|off\r\n"
    "vlan:     vlan <id> untagged <ports> [tagged <ports>] | vlan <id> name <text>\r\n"
    "          vlan del <id> | vlan clear | pvid <n> <id> | vlan mgmt <id> | vlan on|off\r\n"
    "traffic:  mirror <to> <ports> [rx|tx|both] | mirror off | block <n> <ports>\r\n"
    "          rate <n> <in> <out> | storm <bcast> <mcast> <unknown>  (Mbit/s, 0=off)\r\n"
    "          eee <ports>\r\n"
    "network:  ip|mask|gw <a.b.c.d> | dhcp on|off | uplink <n>\r\n"
    "access:   password <new> | logout\r\n"
    "loops:    loop off|report|block | cable <n> (test)\r\n"
    "links:    jumbo on|off|default | flow <ports> on|off|default\r\n"
    "          lag <ports> static|lacp|passive | lag off\r\n"
    "qos:      qos off|strict|weighted [dot1p] [dscp] | prio <ports> <0-7>\r\n"
    "igmp:     igmp on|off\r\n"
    "acl:      acl <1-8> drop|permit|prio <p> ports <ports> [smac|dmac <mac>] [type <hex>]\r\n"
    "          [vlan <id>] [sip|dip <ip/len>] [proto <p>] [dport <n>] | acl <n> off | acl clear\r\n"
    "more:     show features | modules\r\n"
    "unifi:    unifi on|off|forget|<controller ip> | unifi port <n>\r\n"
    "hardware: map <n> <chip> <swport> | internal <link0> <link1> <chip:port> | probe\r\n"
    "          r <chip> <reg> | w <chip> <reg> <val> | phy [addr]   (hex)\r\n"
    "system:   save | defaults | reboot\r\n"
    "<ports> is like 1-4,9 or all or none\r\n";

void cli_help(void)
{
    log_puts(help);
}

static void fail(const char *why)
{
    log_printf("error: %s\r\n", why);
}

static void ok(void)
{
    log_puts("ok\r\n");
}

static int number(const char *s, long lo, long hi, long *v)
{
    char *e;

    *v = strtol(s, &e, 10);
    return e != s && !*e && *v >= lo && *v <= hi;
}

static int port_number(const char *s, int max)
{
    long v;

    return number(s, 1, max, &v) ? (int)v : 0;
}

static int on_off(const char *s)
{
    return !strcmp(s, "on") ? 1 : !strcmp(s, "off") ? 0 : -1;
}

/* "1-4,9", "all" or "none" */
static int port_list(const char *s, uint16_t *mask)
{
    uint16_t m = 0;
    char *e;

    if (!strcmp(s, "all") || !strcmp(s, "none")) {
        *mask = s[0] == 'a' ? ALL : 0;
        return 1;
    }
    for (;;) {
        long a = strtol(s, &e, 10), b = a;
        if (e == s)
            return 0;
        if (*e == '-') {
            s = e + 1;
            b = strtol(s, &e, 10);
            if (e == s)
                return 0;
        }
        if (a < 1 || b > NPORTS || a > b)
            return 0;
        for (; a <= b; a++)
            m |= (uint16_t)(1u << (a - 1));
        if (!*e)
            break;
        if (*e != ',')
            return 0;
        s = e + 1;
    }
    *mask = m;
    return 1;
}

/* the reverse; two of these can be used in one printf */
static const char *list_text(uint16_t m)
{
    static char buf[2][24];
    static uint8_t n;
    char *s = buf[n ^= 1], *p = s;
    int i = 0, j;

    while (i < NPORTS) {
        if (!(m & (1u << i))) {
            i++;
            continue;
        }
        for (j = i; j + 1 < NPORTS && (m & (1u << (j + 1))); j++)
            ;
        if (p != s)
            *p++ = ',';
        if (i + 1 >= 10)
            *p++ = '1';
        *p++ = (char)('0' + (i + 1) % 10);
        if (j > i) {
            *p++ = '-';
            if (j + 1 >= 10)
                *p++ = '1';
            *p++ = (char)('0' + (j + 1) % 10);
        }
        i = j + 1;
    }
    if (p == s)
        return "none";
    *p = 0;
    return s;
}

/* the remaining words as one name: printable, and harmless inside JSON */
static void join(char **a, int n, char *out, int max)
{
    int i, len = 0;
    const char *s;

    for (i = 0; i < n; i++) {
        if (i && len < max - 1)
            out[len++] = ' ';
        for (s = a[i]; *s && len < max - 1; s++)
            out[len++] = *s < 0x20 || *s > 0x7E || *s == '"' || *s == '\\' ? '_' : *s;
    }
    out[len] = 0;
}

static void apply(int what)
{
    const char *err = sw_apply(what);

    if (err)
        fail(err);
    else
        ok();
}

/* ---- VLAN ---- */
static int slot(long id)
{
    int k;

    for (k = 0; k < NVLAN; k++)
        if (cfg.vlan[k].id == id)
            return k;
    return -1;
}

/* a port whose PVID names a VLAN it left moves to one it is still in */
static void fix_pvid(void)
{
    int i, k;

    for (i = 0; i < NPORTS; i++) {
        uint16_t bit = (uint16_t)(1u << i);

        k = cfg.pvid[i] ? slot(cfg.pvid[i]) : -1;
        if (k >= 0 && (cfg.vlan[k].members & bit))
            continue;
        for (k = 0; k < NVLAN && !(cfg.vlan[k].id && (cfg.vlan[k].untagged & bit)); k++)
            ;
        if (k == NVLAN)
            for (k = 0; k < NVLAN && !(cfg.vlan[k].id && (cfg.vlan[k].members & bit)); k++)
                ;
        cfg.pvid[i] = k < NVLAN ? cfg.vlan[k].id : 1;
    }
}

static void vlan_clear(void)
{
    int i;

    memset(&cfg.vlan[1], 0, sizeof(cfg.vlan) - sizeof(cfg.vlan[0]));
    cfg.vlan[0].members = cfg.vlan[0].untagged = ALL;
    for (i = 0; i < NPORTS; i++)
        cfg.pvid[i] = 1;
    cfg.mgmt_vid = 0;
}

/* Sets the whole membership of one VLAN. An untagged port leaves any other
 * untagged VLAN; a port that loses its only untagged one returns to VLAN 1. */
static const char *vlan_set(long id, uint16_t untag, uint16_t tag)
{
    int k = slot(id), i, j;
    uint16_t before;

    if (untag & tag)
        return "a port cannot be both tagged and untagged";
    if (k < 0) {
        for (k = 1; k < NVLAN && cfg.vlan[k].id; k++)
            ;
        if (k == NVLAN)
            return "at most 8 VLANs";
        memset(&cfg.vlan[k], 0, sizeof(cfg.vlan[k]));
        cfg.vlan[k].id = (uint16_t)id;
    }
    before = cfg.vlan[k].untagged;
    cfg.vlan[k].members = untag | tag;
    cfg.vlan[k].untagged = untag;
    for (i = 0; i < NPORTS; i++) {
        uint16_t bit = (uint16_t)(1u << i);

        if (untag & bit) {
            for (j = 0; j < NVLAN; j++)
                if (j != k && (cfg.vlan[j].untagged & bit)) {
                    cfg.vlan[j].untagged &= (uint16_t)~bit;
                    cfg.vlan[j].members &= (uint16_t)~bit;
                }
            cfg.pvid[i] = (uint16_t)id;
        } else if (k && (before & bit)) {
            for (j = 0; j < NVLAN && !(cfg.vlan[j].untagged & bit); j++)
                ;
            if (j == NVLAN) {
                cfg.vlan[0].members |= bit;
                cfg.vlan[0].untagged |= bit;
                cfg.pvid[i] = 1;
            }
        }
    }
    fix_pvid();
    return 0;
}

static const char *vlan_problem(void)
{
    int i, k;

    k = slot(mgmt_vid());
    if (k < 0 || !cfg.vlan[k].members)
        return "the management VLAN must exist and have a port";
    for (i = 0; i < NPORTS; i++) {
        k = slot(cfg.pvid[i]);
        if (k < 0 || !(cfg.vlan[k].members & (1u << i)))
            return "a port is not a member of the VLAN of its PVID";
    }
    return 0;
}

static void vlan_list(void)
{
    int i, k;

    log_printf("vlan %s, management on %d\r\n", cfg.vlan_on ? "on" : "off", mgmt_vid());
    for (k = 0; k < NVLAN; k++) {
        const struct vlan *v = &cfg.vlan[k];
        if (v->id)
            log_printf("  %4u %-11.11s untagged %s  tagged %s\r\n", v->id, v->name, list_text(v->untagged),
                       list_text((uint16_t)(v->members & ~v->untagged)));
    }
    log_puts("  pvid");
    for (i = 0; i < NPORTS; i++)
        log_printf(" %d:%u", i + 1, cfg.pvid[i]);
    log_puts("\r\n");
}

static void vlan_apply(int on)
{
    uint8_t before = cfg.vlan_on;
    const char *err = on ? vlan_problem() : 0;

    if (!err) {
        cfg.vlan_on = (uint8_t)on;
        err = sw_apply(SW_VLAN);
        if (err)
            cfg.vlan_on = before;
    }
    if (err)
        fail(err);
    else
        ok();
}

static void vlan_command(int n, char **a)
{
    long id;
    int i, k;
    uint16_t untag = 0, tag = 0, *dst;
    const char *err;

    if (n == 1) {
        vlan_list();
    } else if (n == 2 && on_off(a[1]) >= 0) {
        vlan_apply(on_off(a[1]));
    } else if (n == 2 && !strcmp(a[1], "clear")) {
        vlan_clear();
        ok();
    } else if (n == 3 && !strcmp(a[1], "mgmt")) {
        if (!number(a[2], 1, 4094, &id) || (k = slot(id)) < 0 || !cfg.vlan[k].members) {
            fail("no such VLAN, or one with no ports");
            return;
        }
        cfg.mgmt_vid = (uint16_t)(id == 1 ? 0 : id);
        log_puts("ok, 'vlan on' applies it\r\n");
    } else if (n == 3 && !strcmp(a[1], "del")) {
        if (!number(a[2], 2, 4094, &id) || (k = slot(id)) < 0) {
            fail("no such VLAN (VLAN 1 stays)");
            return;
        }
        if (id == mgmt_vid()) {
            fail("it is the management VLAN: move that first");
            return;
        }
        vlan_set(id, 0, 0);     /* gives the ports back to VLAN 1 */
        memset(&cfg.vlan[k], 0, sizeof(cfg.vlan[k]));
        fix_pvid();
        ok();
    } else if (n >= 4 && number(a[1], 1, 4094, &id) && !strcmp(a[2], "name")) {
        if ((k = slot(id)) < 0) {
            fail("no such VLAN");
            return;
        }
        join(a + 3, n - 3, cfg.vlan[k].name, sizeof(cfg.vlan[k].name));
        ok();
    } else if ((n == 4 || n == 6) && number(a[1], 1, 4094, &id)) {
        for (i = 2; i < n; i += 2) {
            dst = !strcmp(a[i], "untagged") ? &untag : !strcmp(a[i], "tagged") ? &tag : 0;
            if (!dst || !port_list(a[i + 1], dst)) {
                fail("use: vlan <id> untagged <ports> tagged <ports>");
                return;
            }
        }
        err = vlan_set(id, untag, tag);
        if (err)
            fail(err);
        else
            log_puts("ok, 'vlan on' applies it\r\n");
    } else {
        fail("see 'help'");
    }
}

/* ---- backup ---- */
#define IPF "%u.%u.%u.%u"
#define IPA(a) a[0], a[1], a[2], a[3]

static void end_of(uint8_t port)
{
    if (port == 0xFF)
        log_puts(" auto");
    else
        log_printf(" %u", port);
}

static void show_config(void)
{
    int i, k;

    log_printf("# GPS208 %s; the password and the UniFi adoption are not listed\r\n", FW_VERSION);
    for (i = 0; i < NPORTS; i++)
        log_printf("map %d %u %u\r\n", i + 1, cfg.map[i] >> 4, cfg.map[i] & 7);
    log_printf("uplink %u\r\n", cfg.uplink);
    for (i = 0; i < NPORTS; i++)
        log_printf("name %d %s\r\n", i + 1, cfg.name[i]);
    for (i = 0; i < NPORTS; i++)
        log_printf("speed %d %s\r\n", i + 1, speeds[cfg.speed[i] < 6 ? cfg.speed[i] : 0]);
    log_printf("keep %s\r\nlimit %u\r\n", cfg.poe_save ? "on" : "off", cfg.poe_limit_w);
    if (cfg.poe_save) {
        for (i = 0; i < NPORTS; i++)
            log_printf("port %d %s\r\n", i + 1, (cfg.port_off & (1u << i)) ? "off" : "on");
        for (i = 0; i < NPOE; i++)
            log_printf("poe %d %s\r\n", i + 1, (cfg.poe_mask & (0x80 >> i)) ? "on" : "off");
    }

    /* VLAN 1 last, so that it ends up exactly as listed */
    log_puts("vlan clear\r\n");
    for (k = 1; k <= NVLAN; k++) {
        const struct vlan *v = &cfg.vlan[k % NVLAN];
        if (!v->id)
            continue;
        log_printf("vlan %u untagged %s tagged %s\r\n", v->id, list_text(v->untagged),
                   list_text((uint16_t)(v->members & ~v->untagged)));
        if (v->name[0])
            log_printf("vlan %u name %.11s\r\n", v->id, v->name);
    }
    for (i = 0; i < NPORTS; i++)
        log_printf("pvid %d %u\r\n", i + 1, cfg.pvid[i]);
    log_printf("internal");
    end_of(cfg.link_port[0]);
    end_of(cfg.link_port[1]);
    if (cfg.cpu_port == 0xFF)
        log_puts(" auto\r\n");
    else
        log_printf(" %u:%u\r\n", cfg.cpu_port >> 4, cfg.cpu_port & 15);
    log_printf("vlan mgmt %d\r\n", mgmt_vid());
    log_printf("vlan %s\r\n", cfg.vlan_on ? "on" : "off");

    if (cfg.mirror_dst)
        log_printf("mirror %u %s %s\r\n", cfg.mirror_dst, list_text(cfg.mirror_src),
                   cfg.mirror_dir == 1 ? "rx" : cfg.mirror_dir == 2 ? "tx" : "both");
    else
        log_puts("mirror off\r\n");
    for (i = 0; i < NPORTS; i++)
        log_printf("block %d %s\r\n", i + 1, list_text(cfg.iso_block[i]));
    for (i = 0; i < NPORTS; i++)
        log_printf("rate %d %u %u\r\n", i + 1, cfg.rate_in[i], cfg.rate_out[i]);
    log_printf("storm %u %u %u\r\n", cfg.storm[0], cfg.storm[1], cfg.storm[2]);
    log_printf("eee %s\r\n", list_text(cfg.eee));
    for (i = 0; cli_features(i); i++)
        ;

    log_printf("unifi " IPF "\r\n", IPA(cfg.ctrl_ip));
    log_printf("unifi port %u\r\nunifi %s\r\n", cfg.ctrl_port, cfg.unifi ? "on" : "off");
    log_printf("ip " IPF "\r\n", IPA(cfg.ip));
    log_printf("mask " IPF "\r\n", IPA(cfg.mask));
    log_printf("gw " IPF "\r\n", IPA(cfg.gw));
    log_printf("dhcp %s\r\nsave\r\n", cfg.dhcp ? "on" : "off");
}

/* ---- MAC table ---- */
static void mac_list(void)
{
    struct mac_entry e;
    int c, link, cpu, front, shown = 0;
    uint16_t addr;

    for (c = 0; c < 2; c++) {
        sw_internal(c, &link, &cpu);
        for (addr = 0; shown < 200 && sw_mac_next(c, &addr, &e);) {
            front = sw_front(c, e.port);
            if (!front && e.port != cpu)
                continue;       /* learned by the other chip */
            log_printf("%02x:%02x:%02x:%02x:%02x:%02x  vlan %4u  ", e.mac[0], e.mac[1], e.mac[2],
                       e.mac[3], e.mac[4], e.mac[5], e.vid);
            if (front)
                log_printf("port %d\r\n", front);
            else
                log_puts("management\r\n");
            shown++;
        }
    }
    log_printf("%d addresses%s\r\n", shown, shown >= 200 ? " (list cut)" : "");
}

/* ---- commands ---- */
static int ip_command(int n, char **a)
{
    uint8_t *dst = !strcmp(a[0], "ip") ? cfg.ip : !strcmp(a[0], "mask") ? cfg.mask : !strcmp(a[0], "gw") ? cfg.gw : 0;

    if (!dst)
        return 0;
    if (n != 2 || parse_ip(a[1], dst)) {
        fail("bad address");
        return 1;
    }
    if (dst == cfg.ip)
        cfg.dhcp = 0;
    log_puts("ok, save and reboot\r\n");
    return 1;
}

static void unifi_command(int n, char **a)
{
    long v;

    if (n == 1) {
        unifi_status();
        return;
    }
    if (n == 3 && !strcmp(a[1], "port") && number(a[2], 1, 65535, &v))
        cfg.ctrl_port = (uint16_t)v;
    else if (n == 2 && on_off(a[1]) >= 0)
        cfg.unifi = (uint8_t)on_off(a[1]);
    else if (n == 2 && !strcmp(a[1], "forget"))
        unifi_forget();
    else if (n == 2 && !parse_ip(a[1], cfg.ctrl_ip))
        cfg.unifi = 1;
    else {
        fail("see 'help'");
        return;
    }
    log_puts("ok, save and reboot\r\n");
}

static void port_end(const char *s, int chip, uint8_t *out)
{
    long v;

    if (!strcmp(s, "auto"))
        *out = 0xFF;
    else if (number(s, 0, 10, &v))
        *out = (uint8_t)((chip << 4) | v);
}

/* ---- loop, jumbo, flow, QoS, aggregation, IGMP, ACL ---- */
static const char *const loop_word[] = { "off", "report", "block" };
static const char *const jumbo_word[] = { "default", "off", "on" };
static const char *const lag_word[] = { "off", "static", "lacp", "passive" };
static const char *const act_word[] = { "drop", "permit", "prio" };

static int word_of(const char *s, const char *const *w, int n)
{
    int k;

    for (k = 0; k < n; k++)
        if (!strcmp(s, w[k]))
            return k;
    return -1;
}

static int parse_mac(const char *s, uint8_t *m)
{
    int i;
    char *e;

    for (i = 0; i < 6; i++) {
        unsigned long v = strtoul(s, &e, 16);
        if (e == s || v > 255 || *e != (i < 5 ? ':' : 0))
            return 0;
        m[i] = (uint8_t)v;
        s = e + 1;
    }
    return 1;
}

/* "10.0.0.0/24" or a single address */
static int parse_net(char *s, uint8_t *ip, uint8_t *len)
{
    char *slash = strchr(s, '/');
    long v = 32;

    if (slash) {
        *slash = 0;
        if (!number(slash + 1, 1, 32, &v))
            return 0;
    }
    *len = (uint8_t)v;
    return !parse_ip(s, ip);
}

static void show_rule(int i)
{
    const struct acl_rule *r = &cfg.acl[i];

    log_printf("acl %d %s", i + 1, act_word[r->action]);
    if (r->action == ACL_PRIO)
        log_printf(" %u", r->prio);
    log_printf(" ports %s", list_text(r->ports));
    if (r->match & ACL_M_SMAC)
        log_printf(" smac %02x:%02x:%02x:%02x:%02x:%02x", r->smac[0], r->smac[1], r->smac[2], r->smac[3], r->smac[4], r->smac[5]);
    if (r->match & ACL_M_DMAC)
        log_printf(" dmac %02x:%02x:%02x:%02x:%02x:%02x", r->dmac[0], r->dmac[1], r->dmac[2], r->dmac[3], r->dmac[4], r->dmac[5]);
    if (r->match & ACL_M_TYPE)
        log_printf(" type %04x", r->etype);
    if (r->match & ACL_M_VLAN)
        log_printf(" vlan %u", r->vid);
    if (r->match & ACL_M_SIP)
        log_printf(" sip %u.%u.%u.%u/%u", IPA(r->sip), r->slen);
    if (r->match & ACL_M_DIP)
        log_printf(" dip %u.%u.%u.%u/%u", IPA(r->dip), r->dlen);
    if (r->match & ACL_M_PROTO)
        log_printf(" proto %u", r->proto);
    if (r->match & ACL_M_DPORT)
        log_printf(" dport %u", r->dport);
    log_puts("\r\n");
}

/* the settings above as commands; one piece per step so that the web page can
 * fetch them through a small buffer. Returns 0 past the last step. */
int cli_features(int step)
{
    int i, c;

    if (step == 0) {
        log_printf("loop %s\r\njumbo %s\r\nigmp %s\r\n", loop_word[cfg.loop < 3 ? cfg.loop : 0],
                   jumbo_word[cfg.jumbo < 3 ? cfg.jumbo : 0], cfg.igmp ? "on" : "off");
        if (cfg.flow_on)
            log_printf("flow %s on\r\n", list_text(cfg.flow_on));
        if (cfg.flow_off)
            log_printf("flow %s off\r\n", list_text(cfg.flow_off));
        if (cfg.qos & QOS_ON)
            log_printf("qos %s%s%s\r\n", (cfg.qos & QOS_WFQ) ? "weighted" : "strict",
                       (cfg.qos & QOS_DOT1P) ? " dot1p" : "", (cfg.qos & QOS_DSCP) ? " dscp" : "");
        else
            log_puts("qos off\r\n");
    } else if (step == 1) {
        for (c = 0; c < 8; c++) {
            uint16_t m = 0;
            for (i = 0; i < NPORTS; i++)
                if (cfg.prio[i] == c)
                    m |= (uint16_t)(1u << i);
            if (m)
                log_printf("prio %s %d\r\n", list_text(m), c);
        }
        log_puts("lag off\r\n");
        for (c = 0; c < 2; c++)
            if (cfg.lag_mode[c] && cfg.lag_mode[c] < 4)
                log_printf("lag %s %s\r\n", list_text(cfg.lag[c]), lag_word[cfg.lag_mode[c]]);
        log_puts("acl clear\r\n");
    } else if (step < 2 + NACL) {
        if (cfg.acl[step - 2].ports)
            show_rule(step - 2);
    } else {
        return 0;
    }
    return 1;
}

/* what is going on now, as comments */
void cli_feature_state(void)
{
    log_printf("# loop on %s blocked %s%s\r\n", list_text(loop_seen), list_text(loop_blocked),
               loop_internal ? " between-chips" : "");
    log_printf("# lacp up %s\r\n", list_text(lacp_up));
    if (cable.port) {
        log_puts("# ");
        cable_report();
    }
}

static void modules(void)
{
    static const char *const name[] = { "unifi", "loop", "cable", "jumbo", "flow", "qos", "lag", "igmp", "acl" };
    int i, on[9] = { cfg.unifi, cfg.loop, 1, cfg.jumbo == 2, cfg.flow_on != 0, cfg.qos & QOS_ON,
                     cfg.lag_mode[0] || cfg.lag_mode[1], cfg.igmp, 0 };

    for (i = 0; i < NACL; i++)
        on[8] |= cfg.acl[i].ports != 0;
    for (i = 0; i < 9; i++)
        log_printf("%-6s 1.0  %s\r\n", name[i], on[i] ? "on" : "off");
}

static void lag_command(int n, char **a)
{
    uint16_t m = 0;
    int mode, i, c = -1, count = 0;

    if (n >= 2 && !strcmp(a[1], "off")) {
        if (n == 3 && !port_list(a[2], &m)) {
            fail("see 'help'");
            return;
        }
        for (c = 0; c < 2; c++)
            if (n == 2 || (cfg.lag[c] & m)) {
                cfg.lag_mode[c] = LAG_OFF;
                cfg.lag[c] = 0;
            }
        apply(SW_LAG);
        return;
    }
    mode = n == 3 ? word_of(a[2], lag_word, 4) : -1;
    if (mode < 1 || !port_list(a[1], &m)) {
        fail("use: lag <ports> static|lacp|passive");
        return;
    }
    for (i = 0; i < NPORTS; i++) {
        if (!(m & (1u << i)))
            continue;
        if ((c >= 0 && sw_chip_of(i) != c) || sw_port_of(i) > 3 || i + 1 == cfg.uplink) {
            fail("a group takes 2 to 4 of the first four ports of one switch chip, not the uplink");
            return;
        }
        c = sw_chip_of(i);
        count++;
    }
    if (count < 2) {
        fail("a group needs at least two ports");
        return;
    }
    cfg.lag[c] = m;
    cfg.lag_mode[c] = (uint8_t)mode;
    apply(SW_LAG);
    if (cfg.vlan_on)
        log_puts("note: give the ports of a group the same VLANs\r\n");
}

static void acl_command(int n, char **a)
{
    struct acl_rule r;
    long i, v;
    int k, at = 3, action;

    if (n == 2 && !strcmp(a[1], "clear")) {
        memset(cfg.acl, 0, sizeof(cfg.acl));
        apply(SW_ACL);
        return;
    }
    if (n < 3 || !number(a[1], 1, NACL, &i)) {
        fail("see 'help'");
        return;
    }
    if (!strcmp(a[2], "off")) {
        memset(&cfg.acl[i - 1], 0, sizeof(r));
        apply(SW_ACL);
        return;
    }
    memset(&r, 0, sizeof(r));
    action = word_of(a[2], act_word, 3);
    if (action == ACL_PRIO) {
        if (n < 4 || !number(a[3], 0, 7, &v))
            action = -1;
        else
            r.prio = (uint8_t)v;
        at = 4;
    }
    if (action < 0) {
        fail("drop, permit or prio <0-7>");
        return;
    }
    r.action = (uint8_t)action;
    for (k = at; k + 1 < n; k += 2) {
        const char *key = a[k];
        char *val = a[k + 1];
        int good = 0;

        if (!strcmp(key, "ports")) {
            good = port_list(val, &r.ports);
        } else if (!strcmp(key, "smac")) {
            good = parse_mac(val, r.smac);
            r.match |= ACL_M_SMAC;
        } else if (!strcmp(key, "dmac")) {
            good = parse_mac(val, r.dmac);
            r.match |= ACL_M_DMAC;
        } else if (!strcmp(key, "type")) {
            r.etype = (uint16_t)strtoul(val, 0, 16);
            r.match |= ACL_M_TYPE;
            good = r.etype >= 0x600;
        } else if (!strcmp(key, "vlan")) {
            good = number(val, 1, 4094, &v);
            r.vid = (uint16_t)v;
            r.match |= ACL_M_VLAN;
        } else if (!strcmp(key, "sip")) {
            good = parse_net(val, r.sip, &r.slen);
            r.match |= ACL_M_SIP;
        } else if (!strcmp(key, "dip")) {
            good = parse_net(val, r.dip, &r.dlen);
            r.match |= ACL_M_DIP;
        } else if (!strcmp(key, "proto")) {
            v = !strcmp(val, "tcp") ? 6 : !strcmp(val, "udp") ? 17 : !strcmp(val, "icmp") ? 1 : 0;
            good = v || number(val, 1, 255, &v);
            r.proto = (uint8_t)v;
            r.match |= ACL_M_PROTO;
        } else if (!strcmp(key, "dport")) {
            good = number(val, 1, 65535, &v);
            r.dport = (uint16_t)v;
            r.match |= ACL_M_DPORT;
        }
        if (!good) {
            fail("bad condition");
            return;
        }
    }
    if (k != n || !r.ports)
        fail("conditions come in pairs and 'ports' is needed");
    else if ((r.match & (ACL_M_SMAC | ACL_M_DMAC | ACL_M_TYPE)) &&
             (r.match & (ACL_M_SIP | ACL_M_DIP | ACL_M_PROTO | ACL_M_DPORT)))
        fail("MAC/type and IP conditions cannot share a rule");
    else if (r.action == ACL_DROP && !r.match && (r.ports & (1u << (cfg.uplink - 1))))
        fail("that would drop everything from the uplink");
    else {
        cfg.acl[i - 1] = r;
        apply(SW_ACL);
    }
}

/* 0 = not one of these */
static int feature_command(int n, char **a)
{
    const char *c = a[0];
    uint16_t m;
    long v;
    int k, i;

    if (!strcmp(c, "loop") && n == 2 && (k = word_of(a[1], loop_word, 3)) >= 0) {
        cfg.loop = (uint8_t)k;
        apply(SW_LOOP);
    } else if (!strcmp(c, "cable") && n == 2 && (k = port_number(a[1], NPORTS))) {
        if (sw_cable_start(k))
            fail("not on the uplink, one port at a time");
        else
            log_puts("testing, the result follows ('show features')\r\n");
    } else if (!strcmp(c, "jumbo") && n == 2 && (k = word_of(a[1], jumbo_word, 3)) >= 0) {
        cfg.jumbo = (uint8_t)k;
        apply(SW_JUMBO);
    } else if (!strcmp(c, "flow") && n == 3 && port_list(a[1], &m) &&
               (!strcmp(a[2], "default") || on_off(a[2]) >= 0)) {
        cfg.flow_on &= (uint16_t)~m;
        cfg.flow_off &= (uint16_t)~m;
        if (on_off(a[2]) == 1)
            cfg.flow_on |= m;
        else if (!on_off(a[2]))
            cfg.flow_off |= m;
        else
            log_puts("note: the chips' own setting returns after a power cycle\r\n");
        apply(SW_FLOW);
    } else if (!strcmp(c, "qos") && n >= 2) {
        uint8_t q = QOS_ON;
        if (!strcmp(a[1], "off") && n == 2)
            q = 0;
        else if (!strcmp(a[1], "weighted"))
            q |= QOS_WFQ;
        else if (strcmp(a[1], "strict")) {
            fail("off, strict or weighted, then dot1p and dscp");
            return 1;
        }
        for (i = 2; i < n; i++) {
            if (!strcmp(a[i], "dot1p"))
                q |= QOS_DOT1P;
            else if (!strcmp(a[i], "dscp"))
                q |= QOS_DSCP;
            else {
                fail("dot1p or dscp");
                return 1;
            }
        }
        cfg.qos = q;
        apply(SW_QOS);
    } else if (!strcmp(c, "prio") && n == 3 && port_list(a[1], &m) && number(a[2], 0, 7, &v)) {
        for (i = 0; i < NPORTS; i++)
            if (m & (1u << i))
                cfg.prio[i] = (uint8_t)v;
        apply(SW_QOS);
    } else if (!strcmp(c, "lag")) {
        lag_command(n, a);
    } else if (!strcmp(c, "igmp") && n == 2 && (k = on_off(a[1])) >= 0) {
        cfg.igmp = (uint8_t)k;
        apply(SW_IGMP);
    } else if (!strcmp(c, "acl")) {
        acl_command(n, a);
    } else {
        return 0;
    }
    return 1;
}

/* returns 0 when the command is not one of these */
int cli_run(int n, char **a)
{
    const char *c = a[0];
    long v, w;
    uint16_t m;
    int p, k;

    if (!strcmp(c, "show") && n == 2 && !strcmp(a[1], "config")) {
        show_config();
        return 1;
    }
    if (!strcmp(c, "show") && n == 2 && !strcmp(a[1], "features")) {
        for (k = 0; cli_features(k); k++)
            ;
        cli_feature_state();
        return 1;
    }
    if (!strcmp(c, "modules") && n == 1) {
        modules();
        return 1;
    }
    if (!strcmp(c, "mac") && n == 1) {
        mac_list();
        return 1;
    }
    if (!strcmp(c, "vlan") && n == 1) {
        vlan_list();
        return 1;
    }
    if (!strcmp(c, "unifi") && n == 1) {
        unifi_status();
        return 1;
    }
    if (web_vlan_pending()) {
        fail("a VLAN change made on the web page awaits confirmation");
        return 1;
    }

    if (!strcmp(c, "mac") && n == 2 && !strcmp(a[1], "flush")) {
        sw_mac_flush();
        ok();
    } else if (!strcmp(c, "port") && n == 3 && (p = port_number(a[1], NPORTS)) && (k = on_off(a[2])) >= 0) {
        if (sw_port_enable(p, k))
            fail("the switch chip does not answer");
        else {
            ports[p - 1].enabled = (uint8_t)k;
            ok();
        }
    } else if (!strcmp(c, "poe") && n == 3 && (p = port_number(a[1], NPOE))) {
        if (!strcmp(a[2], "cycle"))
            poe_cycle(p);
        else if ((k = on_off(a[2])) >= 0)
            poe_set(p, k);
        else {
            fail("on, off or cycle");
            return 1;
        }
        ok();
    } else if (!strcmp(c, "name") && n >= 2 && (p = port_number(a[1], NPORTS))) {
        join(a + 2, n - 2, cfg.name[p - 1], sizeof(cfg.name[0]));
        ok();
    } else if (!strcmp(c, "speed") && n == 3 && (p = port_number(a[1], NPORTS))) {
        for (k = 0; k < 6 && strcmp(a[2], speeds[k]); k++)
            ;
        if (k == 6)
            fail("auto, 1000, 100, 100h, 10 or 10h");
        else if (p == cfg.uplink && k > 1)
            fail("the uplink port allows only auto and 1000");
        else if (k == cfg.speed[p - 1])
            ok();
        else {
            uint8_t before = cfg.speed[p - 1];
            cfg.speed[p - 1] = (uint8_t)k;
            if (sw_port_speed(p)) {
                cfg.speed[p - 1] = before;
                fail("the switch chip does not answer");
            } else
                ok();
        }
    } else if (!strcmp(c, "limit") && n == 2 && number(a[1], 0, 1000, &v)) {
        cfg.poe_limit_w = (uint16_t)v;
        ok();
    } else if (!strcmp(c, "keep") && n == 2 && (k = on_off(a[1])) >= 0) {
        cfg.poe_save = (uint8_t)k;
        ok();
    } else if (!strcmp(c, "vlan")) {
        vlan_command(n, a);
    } else if (!strcmp(c, "pvid") && n == 3 && (p = port_number(a[1], NPORTS)) && number(a[2], 1, 4094, &v)) {
        k = slot(v);
        if (k < 0 || !(cfg.vlan[k].members & (1u << (p - 1))))
            fail("the port is not a member of that VLAN");
        else {
            cfg.pvid[p - 1] = (uint16_t)v;
            log_puts("ok, 'vlan on' applies it\r\n");
        }
    } else if (!strcmp(c, "mirror") && n == 2 && !strcmp(a[1], "off")) {
        cfg.mirror_dst = 0;
        cfg.mirror_src = 0;
        apply(SW_MIRROR);
    } else if (!strcmp(c, "mirror") && (n == 3 || n == 4) && (p = port_number(a[1], NPORTS)) && port_list(a[2], &m)) {
        k = n == 3 || !strcmp(a[3], "both") ? 3 : !strcmp(a[3], "rx") ? 1 : !strcmp(a[3], "tx") ? 2 : 0;
        for (v = 0; v < NPORTS; v++)
            if ((m & (1u << v)) && (v == p - 1 || (cfg.map[v] >> 4) != (cfg.map[p - 1] >> 4)))
                k = 0;
        if (!k)
            fail("sources must be other ports of the same chip as the destination");
        else {
            cfg.mirror_dst = (uint8_t)p;
            cfg.mirror_src = m;
            cfg.mirror_dir = (uint8_t)k;
            apply(SW_MIRROR);
        }
    } else if (!strcmp(c, "block") && n == 3 && (p = port_number(a[1], NPORTS)) && port_list(a[2], &m)) {
        for (v = 0; v < NPORTS; v++)
            if ((m & (1u << v)) && (v == p - 1 || (cfg.map[v] >> 4) != (cfg.map[p - 1] >> 4))) {
                fail("only other ports of the same chip can be blocked; use VLANs");
                return 1;
            }
        cfg.iso_block[p - 1] = m;
        apply(SW_ISO);
    } else if (!strcmp(c, "rate") && n == 4 && (p = port_number(a[1], NPORTS)) && number(a[2], 0, 1000, &v) &&
               number(a[3], 0, 1000, &w)) {
        cfg.rate_in[p - 1] = (uint16_t)v;
        cfg.rate_out[p - 1] = (uint16_t)w;
        apply(SW_RATE);
    } else if (!strcmp(c, "storm") && n == 4) {
        uint16_t s[3];
        for (k = 0; k < 3; k++) {
            if (!number(a[k + 1], 0, 1000, &v)) {
                fail("three numbers from 0 to 1000");
                return 1;
            }
            s[k] = (uint16_t)v;
        }
        memcpy(cfg.storm, s, sizeof(s));
        apply(SW_STORM);
    } else if (!strcmp(c, "eee") && n == 2 && port_list(a[1], &m)) {
        cfg.eee = m;
        apply(SW_EEE);
    } else if (feature_command(n, a)) {
        ;
    } else if (ip_command(n, a)) {
        ;
    } else if (!strcmp(c, "dhcp") && n == 2 && (k = on_off(a[1])) >= 0) {
        cfg.dhcp = (uint8_t)k;
        log_puts("ok, save and reboot\r\n");
    } else if (!strcmp(c, "uplink") && n == 2 && (p = port_number(a[1], NPORTS))) {
        cfg.uplink = (uint8_t)p;
        ok();
    } else if (!strcmp(c, "password") && n == 2) {
        k = password_set(a[1]);
        if (k == PASS_BAD)
            fail("6 to 23 characters, no spaces");
        else if (k)
            fail("write failed");
        else
            log_puts("password changed, on the web page too\r\n");
    } else if (!strcmp(c, "logout") && n == 1) {
        console_lock();
    } else if (!strcmp(c, "unifi")) {
        unifi_command(n, a);
    } else if (!strcmp(c, "map") && n == 4 && (p = port_number(a[1], NPORTS)) && number(a[2], 0, 1, &v) &&
               number(a[3], 0, 7, &w)) {
        cfg.map[p - 1] = (uint8_t)((v << 4) | w);
        ok();
    } else if (!strcmp(c, "internal") && n == 4) {
        char *sep = strchr(a[3], ':');
        port_end(a[1], 0, &cfg.link_port[0]);
        port_end(a[2], 0, &cfg.link_port[1]);
        if (!strcmp(a[3], "auto"))
            cfg.cpu_port = 0xFF;
        else if (sep) {
            *sep = 0;
            port_end(sep + 1, atoi(a[3]) & 1, &cfg.cpu_port);
        }
        ok();
    } else if (!strcmp(c, "save") && n == 1) {
        const char *err = cfg.vlan_on ? vlan_problem() : 0;
        if (err)
            fail(err);
        else if (config_save())
            fail("write failed");
        else
            log_puts("saved\r\n");
    } else if (!strcmp(c, "defaults") && n == 1) {
        password_reset();
        config_defaults();
        unifi_forget();
        sw_apply(SW_ALL);
        log_puts("factory password restored; defaults loaded, save and reboot\r\n");
    } else if (!strcmp(c, "reboot") && n == 1) {
        sys_reboot();
    } else {
        return 0;
    }
    return 1;
}
