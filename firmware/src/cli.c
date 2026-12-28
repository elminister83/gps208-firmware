/*
 * Commands of the serial console and of the web page (/api/cmd). Everything is set
 * from the web page; the cable is for the password, the network and a restart.
 * The newer features are commands here because that is how the page sets them.
 *
 * Settings are kept across a restart only after "save", and failures print a line
 * starting with "error:".
 */
#include <stdlib.h>
#include <string.h>
#include "app.h"

#define ALL ((1u << NPORTS) - 1)

static const char help[] =
    "status | probe\r\n"
    "network:  ip|mask|gw <a.b.c.d> | dhcp on|off | uplink <n> | host <name>\r\n"
    "locked out by a VLAN: vlan off, then save\r\n"
    "access:   password <new> | logout\r\n"
    "system:   save | defaults | reboot\r\n"
    "everything else is set on the web page\r\n";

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

static void apply(int what)
{
    const char *err = sw_apply(what);

    if (err)
        fail(err);
    else
        ok();
}

#define IPA(a) a[0], a[1], a[2], a[3]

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
    int p, k;

    if (!strcmp(c, "modules") && n == 1) {
        modules();
        return 1;
    }
    if (web_vlan_pending()) {
        fail("a VLAN change made on the web page awaits confirmation");
        return 1;
    }

    if (!strcmp(c, "vlan") && n == 2 && !strcmp(a[1], "off")) {
        cfg.vlan_on = 0;                /* the way back in when a VLAN locks everybody out */
        apply(SW_VLAN);
    } else if (!strcmp(c, "host") && n == 2) {
        host_set(a[1]);
        ok();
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
    } else if (!strcmp(c, "save") && n == 1) {
        if (config_save())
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
