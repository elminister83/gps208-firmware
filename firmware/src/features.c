/*
 * The rest of what the two RTL8367S can do for us: loop detection, cable test,
 * jumbo frames, flow control, QoS, static link aggregation, IGMP/MLD snooping
 * and ingress ACLs. Register numbers and table layouts as in Realtek's
 * rtl8367c API. Each apply function leaves a feature that is off and was never
 * on untouched, and undoes one that the chips still hold after a restart of
 * this processor.
 */
#include <string.h>
#include "app.h"

#define REG_TABLE_CTRL      0x0500
#define REG_TABLE_ADDR      0x0501
#define REG_TABLE_WDATA     0x0510

#define REG_RLDP_CTRL0      0x18E0      /* +1 retries, +2 +3 periods, +4 tx ports */
#define REG_RLDP_MAGIC      0x18E8
#define REG_RLDP_LOOPED     0x18F1
#define REG_MAX_LEN         0x088C
#define REG_PORT_PRIO       0x0877
#define REG_PRIO_DECISION   0x087B
#define REG_PRIO_REMAP      0x0865
#define REG_DSCP_PRIO       0x0867
#define REG_QUEUE_NUMBER    0x0900
#define REG_PRIO_QUEUE4     0x090A      /* the table used with four queues */
#define REG_QUEUE_TYPE      0x0302
#define REG_WFQ_WEIGHT      0x030C
#define REG_TRUNK_MASK      0x08D0
#define REG_LUT_CFG         0x0A30
#define REG_IGMP_CFG0       0x1C00
#define REG_IGMP_ROUTER     0x1C04
#define REG_IGMP_PORT       0x1C05
#define REG_IGMP_REPORT     0x1C15
#define REG_IGMP_DYN_ROUTER 0x1C16
#define REG_ACL_TEMPLATE    0x0600
#define REG_ACL_ACTION      0x0614
#define REG_ACL_ENABLE      0x06D5
#define REG_ACL_UNMATCHED   0x06D6
#define REG_ACL_RESET       0x06D9
#define REG_FIELD_SELECTOR  0x12E7

#define RETRY_BLOCKED_MS    300000u

/* ---- loop detection (RLDP, done by the chips) ---- */
uint16_t loop_blocked;          /* front ports we switched off */
uint16_t loop_seen;             /* front ports a loop is seen on now */
uint8_t loop_internal;          /* ...or on the link between the two chips */
static uint32_t blocked_at[NPORTS];

static void release(int i)
{
    loop_blocked &= (uint16_t)~(1u << i);
    if (!(cfg.port_off & (1u << i)))
        sw_port_power(i + 1, 1);
}

static void block(int i)
{
    if (i + 1 == cfg.uplink || sw_port_power(i + 1, 0))
        return;         /* never cut the way to the management */
    loop_blocked |= (uint16_t)(1u << i);
    blocked_at[i] = ms_now;
    log_printf("loop: port %d switched off for 5 minutes\r\n", i + 1);
}

static void apply_loop(void)
{
    int c, i, v;

    for (i = 0; i < NPORTS; i++)
        if ((loop_blocked & (1u << i)) && cfg.loop != 2)
            release(i);
    loop_seen = loop_internal = 0;
    for (c = 0; c < 2; c++) {
        v = smi_read(c, REG_RLDP_CTRL0);
        if (v < 0)
            continue;
        if (!cfg.loop) {
            if (v & 1) {
                smi_write(c, REG_RLDP_CTRL0, (uint16_t)(v & ~1));
                smi_write(c, REG_RLDP_CTRL0 + 4, 0);
            }
            continue;
        }
        /* a different identifier in each chip, so that one sees the other's */
        for (i = 0; i < 3; i++)
            smi_write(c, (uint16_t)(REG_RLDP_MAGIC + i),
                      (uint16_t)(net.mac[2 * i] << 8 | (net.mac[2 * i + 1] ^ (c << 7))));
        smi_write(c, REG_RLDP_CTRL0 + 1, 3 << 8 | 3);
        smi_write(c, REG_RLDP_CTRL0 + 2, 1000);
        smi_write(c, REG_RLDP_CTRL0 + 3, 1000);
        smi_write(c, REG_RLDP_CTRL0 + 4, sw_local(c, ALL_PORTS));
        smi_write(c, REG_RLDP_CTRL0, (uint16_t)((v & ~0x4000) | 0x4005));
    }
}

/* A loop through both chips only shows on the link between them: switch the
 * ports off one at a time until it goes away. */
static void find_through_link(void)
{
    static uint32_t since;
    static int8_t probing = -1;
    static uint8_t next;
    int i;

    if (probing >= 0) {
        if (ms_now - since < 4000)
            return;
        if (!loop_internal) {       /* that was the one */
            probing = -1;
            return;
        }
        release(probing);
        probing = -1;
    }
    if (!loop_internal || loop_seen || cfg.loop != 2) {
        since = ms_now;
        return;
    }
    if (ms_now - since < 4000)
        return;
    for (i = 0; i < NPORTS; i++) {
        next = (uint8_t)((next + 1) % NPORTS);
        if (ports[next].up && next + 1 != cfg.uplink && !(loop_blocked & (1u << next))) {
            block(next);
            probing = (loop_blocked & (1u << next)) ? (int8_t)next : -1;
            since = ms_now;
            return;
        }
    }
}

static void poll_loop(void)
{
    uint16_t seen = 0;
    uint8_t internal = 0;
    int c, i, link, cpu, v;

    for (i = 0; i < NPORTS; i++)
        if ((loop_blocked & (1u << i)) && ms_now - blocked_at[i] > RETRY_BLOCKED_MS)
            release(i);
    if (!cfg.loop)
        return;
    for (c = 0; c < 2; c++) {
        v = smi_read(c, REG_RLDP_LOOPED);
        if (v <= 0)
            continue;
        for (i = 0; i < NPORTS; i++)
            if (sw_local(c, (uint16_t)(1u << i)) & v)
                seen |= (uint16_t)(1u << i);
        sw_internal(c, &link, &cpu);
        if (link >= 0 && (v & (1 << link)))
            internal = 1;
    }
    for (i = 0; i < NPORTS; i++)
        if (seen & (uint16_t)~loop_seen & (1u << i)) {
            log_printf("loop: seen on port %d\r\n", i + 1);
            if (cfg.loop == 2 && !(loop_blocked & (1u << i)))
                block(i);
        }
    if (internal && !loop_internal)
        log_printf("loop: seen between the two switch chips\r\n");
    loop_seen = seen;
    loop_internal = internal;
    find_through_link();
}

/* ---- cable test (RTCT, done by the PHY) ---- */
struct cable cable;

int sw_cable_start(int port)
{
    int c, p, v;

    if (cable.state == CABLE_RUNNING || port < 1 || port > NPORTS || port == cfg.uplink ||
        sw_port_of(port - 1) > 4)
        return -1;
    c = sw_chip_of(port - 1);
    p = sw_port_of(port - 1);
    v = sw_ocp_read(c, p, 0xA422);
    if (v < 0)
        return -1;
    v &= 0x7FFF;
    sw_ocp_write(c, p, 0xA422, (uint16_t)v);
    v |= 0x00F2;
    sw_ocp_write(c, p, 0xA422, (uint16_t)v);
    sw_ocp_write(c, p, 0xA422, (uint16_t)(v | 1));
    cable.port = (uint8_t)port;
    cable.state = CABLE_RUNNING;
    cable.at = ms_now;
    return 0;
}

static int cable_read(int c, int p, uint16_t addr)
{
    sw_ocp_write(c, p, 0xA436, addr);
    return sw_ocp_read(c, p, 0xA438);
}

static void poll_cable(void)
{
    int c, p, k, v, code, len;

    if (cable.state != CABLE_RUNNING || ms_now - cable.at < 500)
        return;
    c = sw_chip_of(cable.port - 1);
    p = sw_port_of(cable.port - 1);
    v = sw_ocp_read(c, p, 0xA422);
    if (v < 0 || !(v & 0x8000)) {
        if (ms_now - cable.at < 8000)
            return;
        cable.state = CABLE_FAILED;
    } else {
        cable.state = CABLE_DONE;
        for (k = 0; k < 4; k++) {
            code = cable_read(c, p, (uint16_t)(0x802A + 4 * k));
            len = cable_read(c, p, (uint16_t)(0x802C + 4 * k));
            cable.pair[k] = code == 0x48 ? PAIR_OPEN : code == 0x50 ? PAIR_SHORT :
                            code == 0x42 || code == 0x44 ? PAIR_MISMATCH :
                            code == 0x60 ? PAIR_OK : PAIR_UNKNOWN;
            cable.cm[k] = len < 0 ? 0 : (uint16_t)((uint32_t)len * 5 / 4);
        }
    }
    v = sw_phy_read(c, p, 0);
    if (v >= 0)
        sw_phy_write(c, p, 0, (uint16_t)(v | 0x0200));      /* link again */
    cable_report();
}

static const char *const pair_text[] = { "?", "ok", "open", "short", "mismatch" };

void cable_report(void)
{
    int k;

    if (!cable.port)
        return;
    log_printf("cable %u %s", cable.port, cable.state == CABLE_RUNNING ? "testing" :
               cable.state == CABLE_DONE ? "done" : "failed");
    for (k = 0; cable.state == CABLE_DONE && k < 4; k++)
        log_printf(" %c:%s:%u.%um", 'A' + k, pair_text[cable.pair[k]], cable.cm[k] / 100, cable.cm[k] / 10 % 10);
    log_puts("\r\n");
}

/* ---- jumbo frames: every port uses the first length setting ---- */
static void apply_jumbo(void)
{
    int c, v, want;

    for (c = 0; c < 2; c++) {
        v = smi_read(c, REG_MAX_LEN);
        if (v < 0)
            continue;
        want = cfg.jumbo == 2 ? 9216 : cfg.jumbo == 1 || (v & 0x3FFF) == 9216 ? 1536 : 0;
        if (want && (v & 0x3FFF) != want)
            smi_write(c, REG_MAX_LEN, (uint16_t)((v & ~0x3FFF) | want));
    }
}

/* ---- flow control: advertised by each PHY ---- */
static void apply_flow(void)
{
    int i, c, p, v, want;

    for (i = 0; i < NPORTS; i++) {
        uint16_t bit = (uint16_t)(1u << i);

        c = sw_chip_of(i);
        p = sw_port_of(i);
        if (!((cfg.flow_on | cfg.flow_off) & bit) || p > 4)
            continue;
        v = sw_phy_read(c, p, 4);
        if (v < 0)
            continue;
        want = (cfg.flow_on & bit) ? (v | 0x0C00) : (v & ~0x0C00);
        if (want == v)
            continue;
        sw_phy_write(c, p, 4, (uint16_t)want);
        v = sw_phy_read(c, p, 0);
        if (v >= 0)
            sw_phy_write(c, p, 0, (uint16_t)(v | 0x0200));
    }
}

/* ---- QoS: four queues; priority from the port, 802.1p, DSCP or an ACL ---- */
static void apply_qos(void)
{
    int c, i, p, on = cfg.qos & QOS_ON;

    for (c = 0; c < 2; c++) {
        int v = smi_read(c, REG_QUEUE_NUMBER);
        uint16_t prio[2] = { 0, 0 };

        if (v < 0 || (!on && (v & 7) != 4))
            continue;
        for (p = 0; p <= 7; p++)
            sw_rmw(c, (uint16_t)(REG_QUEUE_NUMBER + (p >> 2)), (uint16_t)(7 << ((p & 3) * 4)),
                   (uint16_t)((on ? 4 : 1) << ((p & 3) * 4)));
        if (!on)
            continue;
        smi_write(c, REG_PRIO_QUEUE4, 0x1100);          /* 0,1 2,3 -> queues 0 and 1 */
        smi_write(c, REG_PRIO_QUEUE4 + 1, 0x7722);      /* 4,5 -> 2, 6,7 -> 7 */
        smi_write(c, REG_PRIO_REMAP, 0x3210);
        smi_write(c, REG_PRIO_REMAP + 1, 0x7654);
        /* which source wins: ACL, then what is trusted, then the port */
        smi_write(c, REG_PRIO_DECISION, 0x8010);
        smi_write(c, REG_PRIO_DECISION + 1,
                  (uint16_t)(((cfg.qos & QOS_DOT1P) ? 0x20 : 0x02) << 8 | ((cfg.qos & QOS_DSCP) ? 0x40 : 0x01)));
        smi_write(c, REG_PRIO_DECISION + 2, 0x0804);
        smi_write(c, REG_PRIO_DECISION + 3, 0x0804);
        for (i = 0; i < 16; i++)                        /* DSCP class -> priority */
            smi_write(c, (uint16_t)(REG_DSCP_PRIO + i), (uint16_t)((i >> 1) * 0x1111));
        for (i = 0; i < NPORTS; i++)
            if (sw_chip_of(i) == c && sw_port_of(i) < 8)
                prio[sw_port_of(i) >> 2] |= (uint16_t)((cfg.prio[i] & 7) << ((sw_port_of(i) & 3) * 4));
        smi_write(c, REG_PORT_PRIO, prio[0]);
        smi_write(c, REG_PORT_PRIO + 1, prio[1]);
        for (p = 0; p <= 7; p++) {
            sw_rmw(c, (uint16_t)(REG_QUEUE_TYPE + (p >> 1)), (uint16_t)(0xFF << ((p & 1) * 8)),
                   (uint16_t)(((cfg.qos & QOS_WFQ) ? 0x87 : 0) << ((p & 1) * 8)));
            for (i = 0; i < 8; i++)
                smi_write(c, (uint16_t)(REG_WFQ_WEIGHT + (p << 3) + i),
                          (uint16_t)(i == 7 ? 8 : i == 2 ? 4 : i == 1 ? 2 : 1));
        }
    }
}

/* ---- static link aggregation: one group per chip, its first four ports ---- */
static void apply_lag(void)
{
    int c;

    for (c = 0; c < 2; c++) {
        int v = smi_read(c, REG_TRUNK_MASK);
        uint16_t mask = cfg.lag_mode[c] == LAG_STATIC ? sw_local(c, cfg.lag[c]) & 0x0F : 0;

        if (v >= 0 && (v & 0x0F) != mask && cfg.lag_mode[c] < LAG_ACTIVE)
            smi_write(c, REG_TRUNK_MASK, (uint16_t)((v & ~0x0F) | mask));
    }
    lacp_apply();
}

/* ---- IGMP and MLD snooping (done by the chips) ---- */
static void apply_igmp(void)
{
    int c, p, v, link, cpu;

    for (c = 0; c < 2; c++) {
        v = smi_read(c, REG_IGMP_CFG0);
        if (v < 0 || (!cfg.igmp && !(v & 1)))
            continue;
        if (!cfg.igmp) {
            smi_write(c, REG_IGMP_CFG0, (uint16_t)(v & ~1));
            sw_rmw(c, REG_LUT_CFG, 0x18, 0);
            continue;
        }
        sw_rmw(c, REG_LUT_CFG, 0x18, 0x18);             /* look up IP multicast */
        for (p = 0; p < 8; p++)     /* v1, v2 and MLDv1 learned; v3 and MLDv2 flooded */
            smi_write(c, (uint16_t)(REG_IGMP_PORT + p), 0x0110);
        sw_rmw(c, REG_IGMP_REPORT, 3, 1);
        smi_write(c, REG_IGMP_DYN_ROUTER, 0x07FF);
        /* queriers are up the uplink, or behind the other chip */
        sw_internal(c, &link, &cpu);
        smi_write(c, REG_IGMP_ROUTER, (uint16_t)(sw_local(c, (uint16_t)(1u << (cfg.uplink - 1))) |
                                                 (link >= 0 ? 1 << link : 0)));
        smi_write(c, REG_IGMP_CFG0, (uint16_t)(v | 9));         /* on, fast leave */
    }
}

/* ---- ingress ACLs ----
 * Two layouts of the eight compared words: MAC addresses, or IPv4 addresses
 * with protocol and destination port. Both end with EtherType and VLAN tag. */
struct acl_bits { uint16_t data[8], care[8]; };

/* the TCAM wants "must be one" and "must be zero" instead of value and mask */
static void tcam(uint16_t *data, uint16_t *care)
{
    uint16_t d = *data, m = *care;

    *care = (uint16_t)(m & ~d);
    *data = (uint16_t)(m & d);
}

static void acl_write(int c, int index, int type, uint16_t ports, struct acl_bits *b,
                      int action, int prio)
{
    uint16_t data = (uint16_t)type, care = 7, ext_data = 0, ext_care, pm;
    int i;

    /* the port word is a set of excluded ports: matching one of them fails */
    pm = (uint16_t)(~ports & 0x7FF);
    care |= (uint16_t)((pm & 0xFF) << 8);
    ext_care = (uint16_t)(pm >> 8);
    tcam(&data, &care);
    tcam(&ext_data, &ext_care);
    for (i = 0; i < 8; i++)
        tcam(&b->data[i], &b->care[i]);

    smi_write(c, REG_TABLE_ADDR, (uint16_t)(index));            /* "care" half */
    smi_write(c, REG_TABLE_WDATA, care);
    for (i = 0; i < 8; i++)
        smi_write(c, (uint16_t)(REG_TABLE_WDATA + 1 + i), b->care[i]);
    smi_write(c, REG_TABLE_WDATA + 9, (uint16_t)(ext_care << 1));
    smi_write(c, REG_TABLE_CTRL, (1 << 3) | 1);
    smi_write(c, REG_TABLE_ADDR, (uint16_t)(1 << 6 | index));   /* "data" half, valid */
    smi_write(c, REG_TABLE_WDATA, data);
    for (i = 0; i < 8; i++)
        smi_write(c, (uint16_t)(REG_TABLE_WDATA + 1 + i), b->data[i]);
    smi_write(c, REG_TABLE_WDATA + 9, (uint16_t)(ext_data << 1 | 1));
    smi_write(c, REG_TABLE_CTRL, (1 << 3) | 1);

    /* action: drop = redirect to nobody; permit = add nobody, which stops
     * later rules from dropping; priority = set it */
    smi_write(c, REG_TABLE_ADDR, (uint16_t)index);
    smi_write(c, REG_TABLE_WDATA, 0);
    smi_write(c, REG_TABLE_WDATA + 1, (uint16_t)(action == ACL_DROP ? 1 << 14 : 0));
    smi_write(c, REG_TABLE_WDATA + 2, (uint16_t)(action == ACL_PRIO ? prio & 7 : 0));
    smi_write(c, REG_TABLE_WDATA + 3, 0);
    smi_write(c, REG_TABLE_CTRL, (1 << 3) | 2);
    sw_rmw(c, (uint16_t)(REG_ACL_ACTION + (index >> 1)), (uint16_t)(0x3F << ((index & 1) * 8)),
           (uint16_t)((action == ACL_PRIO ? 0x04 : 0x10) << ((index & 1) * 8)));
}

static void put_mac(struct acl_bits *b, int at, const uint8_t *m)
{
    int i;

    for (i = 0; i < 3; i++) {
        b->data[at + i] = (uint16_t)(m[4 - 2 * i] << 8 | m[5 - 2 * i]);
        b->care[at + i] = 0xFFFF;
    }
}

static void put_ip(struct acl_bits *b, int at, const uint8_t *ip, int len)
{
    uint32_t v = (uint32_t)ip[0] << 24 | (uint32_t)ip[1] << 16 | (uint32_t)ip[2] << 8 | ip[3];
    uint32_t m = len > 0 ? 0xFFFFFFFFu << (32 - (len > 32 ? 32 : len)) : 0;

    b->data[at] = (uint16_t)v;
    b->care[at] = (uint16_t)m;
    b->data[at + 1] = (uint16_t)(v >> 16);
    b->care[at + 1] = (uint16_t)(m >> 16);
}

static void acl_rule(int c, int index, const struct acl_rule *r, uint16_t ports)
{
    struct acl_bits b;
    int l3 = r->match & (ACL_M_SIP | ACL_M_DIP | ACL_M_PROTO | ACL_M_DPORT);

    memset(&b, 0, sizeof(b));
    if (l3) {
        if (r->match & ACL_M_SIP)
            put_ip(&b, 0, r->sip, r->slen);
        if (r->match & ACL_M_DIP)
            put_ip(&b, 2, r->dip, r->dlen);
        if (r->match & ACL_M_PROTO) {
            b.data[4] = r->proto;
            b.care[4] = 0x00FF;
        }
        if (r->match & ACL_M_DPORT) {
            b.data[5] = r->dport;
            b.care[5] = 0xFFFF;
        }
        b.data[6] = 0x0800;
        b.care[6] = 0xFFFF;
    } else {
        if (r->match & ACL_M_DMAC)
            put_mac(&b, 0, r->dmac);
        if (r->match & ACL_M_SMAC)
            put_mac(&b, 3, r->smac);
        if (r->match & ACL_M_TYPE) {
            b.data[6] = r->etype;
            b.care[6] = 0xFFFF;
        }
    }
    if (r->match & ACL_M_VLAN) {
        b.data[7] = r->vid;
        b.care[7] = 0x0FFF;
    }
    acl_write(c, index, l3 ? 1 : 0, ports, &b, r->action, r->prio);
}

static void apply_acl(void)
{
    /* field codes of the two layouts */
    static const uint16_t layout[8] = { 0x0201, 0x0403, 0x0605, 0x0907,
                                        0x1110, 0x1312, 0x4140, 0x0907 };
    int c, i, n, v;

    for (c = 0; c < 2; c++) {
        struct acl_rule r;
        uint16_t all = sw_local(c, ALL_PORTS), used = 0;

        for (i = 0; i < NACL; i++)
            used |= sw_local(c, cfg.acl[i].ports);
        v = smi_read(c, REG_ACL_ENABLE);
        if (v < 0 || (!used && !v))
            continue;
        smi_write(c, REG_ACL_ENABLE, 0);
        smi_write(c, REG_ACL_RESET, 1);
        if (!used)
            continue;
        for (i = 0; i < 8; i++)
            smi_write(c, (uint16_t)(REG_ACL_TEMPLATE + i), layout[i]);
        smi_write(c, REG_FIELD_SELECTOR, 3 << 8 | 8);       /* IPv4 TTL and protocol */
        smi_write(c, REG_FIELD_SELECTOR + 1, 6 << 8 | 2);   /* destination port */
        smi_write(c, REG_ACL_UNMATCHED, 0x07FF);
        /* whatever the rules say, the management stays reachable: frames for
         * this processor, and ARP coming from the uplink */
        memset(&r, 0, sizeof(r));
        r.action = ACL_PERMIT;
        r.match = ACL_M_DMAC;
        memcpy(r.dmac, net.mac, 6);
        acl_rule(c, 0, &r, all);
        r.match = ACL_M_TYPE;
        r.etype = 0x0806;
        if (sw_local(c, (uint16_t)(1u << (cfg.uplink - 1))))
            acl_rule(c, 1, &r, sw_local(c, (uint16_t)(1u << (cfg.uplink - 1))));
        for (i = 0, n = 2; i < NACL; i++) {
            uint16_t ports = sw_local(c, cfg.acl[i].ports);
            if (ports)
                acl_rule(c, n++, &cfg.acl[i], ports);
        }
        smi_write(c, REG_ACL_ENABLE, all);
    }
}

void features_apply(int what)
{
    if (what & SW_LOOP)
        apply_loop();
    if (what & SW_JUMBO)
        apply_jumbo();
    if (what & SW_FLOW)
        apply_flow();
    if (what & SW_QOS)
        apply_qos();
    if (what & SW_LAG)
        apply_lag();
    if (what & SW_IGMP)
        apply_igmp();
    if (what & SW_ACL)
        apply_acl();
}

SEAM void features_poll(void)
{
    static uint32_t last;

    lacp_poll();
    poll_cable();
    if (ms_now - last >= 1000) {
        last = ms_now;
        poll_loop();
    }
}
