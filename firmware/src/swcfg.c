/*
 * VLAN, mirroring, isolation, rate limits, storm control, EEE and the MAC
 * table of the two RTL8367S. Register numbers as in Realtek's rtl8367c API.
 *
 * The two chips are joined by one of their extra ports and the management
 * processor hangs from another: a VLAN set-up has to carry every VLAN over the
 * first and keep the second in the management VLAN, so both must be known
 * before VLANs are switched on.
 */
#include <string.h>
#include "app.h"

#define REG_TABLE_CTRL      0x0500
#define REG_TABLE_ADDR      0x0501
#define REG_LUT_STATUS      0x0502
#define REG_TABLE_WDATA     0x0510
#define REG_TABLE_RDATA     0x0520
#define REG_PVID            0x0700      /* two ports per register */
#define REG_MEMBER_CFG      0x0728      /* four registers per entry */
#define REG_VLAN_CTRL       0x07A8
#define REG_VLAN_INGRESS    0x07A9
#define REG_ISOLATION       0x08A2
#define REG_STORM_ENABLE    0x0A40      /* broadcast, multicast, unknown unicast */
#define REG_L2_FLUSH        0x0A39
#define REG_MIRROR_CTRL     0x121C
#define REG_MIRROR_SRC      0x12FB
#define REG_PORT_STATUS     0x1352
#define REG_METER_RATE      0x1400      /* two registers per meter */
#define REG_INGRESS_RATE    0x000F      /* + port << 5 */
#define REG_EGRESS_RATE     0x038C      /* + port << 1 */
#define OCP_EEE             0xA5D0
#define RATE_NONE           0x7FFFFu    /* units of 8 kbit/s */

static uint16_t written[NVLAN];     /* VLAN ids put into the chips since boot */
static uint16_t managed = 1;        /* VLAN the management processor is in */

int sw_chip_of(int i) { return (cfg.map[i] >> 4) & 1; }
int sw_port_of(int i) { return cfg.map[i] & 7; }
#define chip_of     sw_chip_of
#define port_of     sw_port_of
#define local       sw_local
#define rmw         sw_rmw

int sw_front(int chip, int port)
{
    int i;

    for (i = 0; i < NPORTS; i++)
        if (chip_of(i) == chip && port_of(i) == port)
            return i + 1;
    return 0;
}

/* front port mask -> switch port mask on one chip */
uint16_t sw_local(int c, uint16_t front)
{
    uint16_t m = 0;
    int i;

    for (i = 0; i < NPORTS; i++)
        if ((front & (1u << i)) && chip_of(i) == c)
            m |= (uint16_t)(1u << port_of(i));
    return m;
}

void sw_rmw(int c, uint16_t reg, uint16_t mask, uint16_t val)
{
    int v = smi_read(c, reg);

    if (v >= 0)
        smi_write(c, reg, (uint16_t)((v & ~mask) | (val & mask)));
}

void sw_internal(int c, int *link, int *cpu)
{
    int p, v;

    *link = cfg.link_port[c] <= 10 ? cfg.link_port[c] : -1;
    *cpu = cfg.cpu_port != 0xFF && (cfg.cpu_port >> 4) == c ? cfg.cpu_port & 15 : -1;
    for (p = 5; p <= 7; p++) {
        v = smi_read(c, (uint16_t)(REG_PORT_STATUS + p));
        if (v < 0 || !(v & 0x10))
            continue;
        if ((v & 3) == 2 && cfg.link_port[c] == 0xFF && *link < 0 && p != *cpu)
            *link = p;      /* 1000 Mbit/s: the other switch chip */
        else if ((v & 3) <= 1 && cfg.cpu_port == 0xFF && *cpu < 0)
            *cpu = p;       /* 10 or 100 Mbit/s: the RTL8201F */
    }
}

/* ---- VLAN ---- */
static void vlan4k(int c, uint16_t vid, uint16_t mbr, uint16_t untag)
{
    smi_write(c, REG_TABLE_WDATA, (uint16_t)((mbr & 0xFF) | ((untag & 0xFF) << 8)));
    smi_write(c, REG_TABLE_WDATA + 1, 1 << 14);         /* learn per VLAN */
    smi_write(c, REG_TABLE_WDATA + 2, (uint16_t)(((mbr >> 8) & 7) | (((untag >> 8) & 7) << 3)));
    smi_write(c, REG_TABLE_ADDR, vid);
    smi_write(c, REG_TABLE_CTRL, (1 << 3) | 3);         /* write, VLAN table */
}

static void member_cfg(int c, int idx, uint16_t mbr, uint16_t vid)
{
    uint16_t reg = (uint16_t)(REG_MEMBER_CFG + idx * 4);

    smi_write(c, reg, mbr);
    smi_write(c, reg + 1, 0);
    smi_write(c, reg + 2, 0);
    smi_write(c, reg + 3, vid);
}

static void set_pvid(int c, int port, int idx)
{
    int shift = (port & 1) * 8;

    rmw(c, (uint16_t)(REG_PVID + (port >> 1)), (uint16_t)(0x1F << shift), (uint16_t)(idx << shift));
}

static const char *apply_vlan(void)
{
    int link[2], cpu[2], c, i, k, m;
    uint16_t now = cfg.vlan_on ? (uint16_t)mgmt_vid() : 1;

    for (c = 0; c < 2; c++) {
        if (!smi_present(c))
            return "a switch chip does not answer";
        sw_internal(c, &link[c], &cpu[c]);
    }
    if (cfg.vlan_on && (link[0] < 0 || link[1] < 0 || (cpu[0] < 0) == (cpu[1] < 0)))
        return "internal ports not recognised: VLANs not applied";
    for (m = 0; m < NVLAN - 1 && cfg.vlan[m].id != now; m++)
        ;
    if (cfg.vlan_on && (cfg.vlan[m].id != now || !cfg.vlan[m].members))
        return "the management VLAN does not exist or has no ports";

    /* first remove the VLANs that are no longer wanted */
    for (i = 0; i < NVLAN; i++) {
        if (!written[i])
            continue;
        for (k = 0; cfg.vlan_on && k < NVLAN && cfg.vlan[k].id != written[i]; k++)
            ;
        if (!cfg.vlan_on || k == NVLAN)
            for (c = 0; c < 2; c++)
                vlan4k(c, written[i], 0, 0);
        written[i] = 0;
    }
    for (c = 0; c < 2; c++) {
        if (!cfg.vlan_on) {
            /* filtering off; one VLAN with everybody, untagged, stays behind */
            rmw(c, REG_VLAN_CTRL, 1, 0);
            vlan4k(c, 1, 0x7FF, 0x7FF);
            member_cfg(c, 0, 0x7FF, 1);
            for (i = 0; i <= 10; i++)
                set_pvid(c, i, 0);
            continue;
        }
        for (k = 0; k < NVLAN; k++) {
            const struct vlan *v = &cfg.vlan[k];
            uint16_t mbr, untag;

            if (!v->id) {
                member_cfg(c, k, 0, 0);
                continue;
            }
            mbr = local(c, v->members);
            untag = local(c, v->members & v->untagged);
            mbr |= (uint16_t)(1u << link[c]);           /* tagged to the other chip */
            if (v->id == now && cpu[c] >= 0) {
                mbr |= (uint16_t)(1u << cpu[c]);
                untag |= (uint16_t)(1u << cpu[c]);
            }
            vlan4k(c, v->id, mbr, untag);
            member_cfg(c, k, mbr, v->id);
            written[k] = v->id;
        }
        for (i = 0; i <= 10; i++)
            set_pvid(c, i, i == cpu[c] ? m : 0);
        for (i = 0; i < NPORTS; i++) {
            if (chip_of(i) != c)
                continue;
            for (k = 0; k < NVLAN && cfg.vlan[k].id != cfg.pvid[i]; k++)
                ;
            set_pvid(c, port_of(i), k < NVLAN ? k : 0);
        }
        smi_write(c, REG_VLAN_INGRESS, 0x7FF);
        rmw(c, REG_VLAN_CTRL, 1, 1);
    }
    if (now != managed) {
        managed = now;
        net_rejoin();       /* a different network: the old address is of no use */
    }
    return 0;
}

/* ---- mirroring: source and monitor port must be on the same chip ---- */
static void apply_mirror(void)
{
    int c, d = cfg.mirror_dst - 1;

    for (c = 0; c < 2; c++) {
        uint16_t src = 0, ctrl = 0;
        int first = 0;

        if (d >= 0 && d < NPORTS && chip_of(d) == c)
            src = local(c, cfg.mirror_src & (uint16_t)~(1u << d));
        if (src) {
            while (!(src & (1u << first)))
                first++;
            ctrl = (uint16_t)(first | (port_of(d) << 4) | ((cfg.mirror_dir & 1) << 9) |
                              ((cfg.mirror_dir & 2) << 9));
        }
        smi_write(c, REG_MIRROR_SRC, src);
        rmw(c, REG_MIRROR_CTRL, 0x06FF, ctrl);
    }
}

/* ---- isolation: only between ports of the same chip ---- */
static void apply_isolation(void)
{
    int i;

    for (i = 0; i < NPORTS; i++)
        smi_write(chip_of(i), (uint16_t)(REG_ISOLATION + port_of(i)),
                  (uint16_t)(0x7FF & ~local(chip_of(i), cfg.iso_block[i] & (uint16_t)~(1u << i))));
}

/* ---- bandwidth ---- */
static void rate(int c, uint16_t reg, uint32_t units)
{
    smi_write(c, reg, (uint16_t)units);
    rmw(c, reg + 1, 7, (uint16_t)(units >> 16));
}

static uint32_t units_of(uint16_t mbit)
{
    return mbit ? (uint32_t)mbit * 125 : RATE_NONE;
}

static void apply_rate(void)
{
    int i;

    for (i = 0; i < NPORTS; i++) {
        rate(chip_of(i), (uint16_t)(REG_INGRESS_RATE + (port_of(i) << 5)), units_of(cfg.rate_in[i]));
        rate(chip_of(i), (uint16_t)(REG_EGRESS_RATE + (port_of(i) << 1)), units_of(cfg.rate_out[i]));
    }
}

/* storm control uses the first three shared meters, one per kind of traffic */
static void apply_storm(void)
{
    static const uint16_t meter_reg[3] = { 0x0A44, 0x0A4C, 0x0A54 };
    int c, k, i;

    for (c = 0; c < 2; c++)
        for (k = 0; k < 3; k++) {
            uint16_t all = local(c, (1 << NPORTS) - 1);

            if (cfg.storm[k]) {
                rate(c, (uint16_t)(REG_METER_RATE + 2 * k), units_of(cfg.storm[k]));
                for (i = 0; i < NPORTS; i++)
                    if (chip_of(i) == c) {
                        int shift = (port_of(i) & 1) * 8;
                        rmw(c, (uint16_t)(meter_reg[k] + (port_of(i) >> 1)), (uint16_t)(0xFF << shift),
                            (uint16_t)(k << shift));
                    }
            }
            rmw(c, (uint16_t)(REG_STORM_ENABLE + k), all, cfg.storm[k] ? all : 0);
        }
}

static void apply_eee(void)
{
    int i, v, want;

    for (i = 0; i < NPORTS; i++) {
        if (port_of(i) > 4)
            continue;
        v = sw_ocp_read(chip_of(i), port_of(i), OCP_EEE);
        if (v < 0)
            continue;
        want = (cfg.eee & (1u << i)) ? (v | 6) : (v & ~6);
        if (want == v)
            continue;
        sw_ocp_write(chip_of(i), port_of(i), OCP_EEE, (uint16_t)want);
        v = sw_phy_read(chip_of(i), port_of(i), 0);
        if (v >= 0)
            sw_phy_write(chip_of(i), port_of(i), 0, (uint16_t)(v | 0x0200));
    }
}

const char *sw_apply(int what)
{
    if (!smi_present(0) && !smi_present(1))
        return "the switch chips do not answer";
    if (what & SW_MIRROR)
        apply_mirror();
    if (what & SW_ISO)
        apply_isolation();
    if (what & SW_RATE)
        apply_rate();
    if (what & SW_STORM)
        apply_storm();
    if (what & SW_EEE)
        apply_eee();
    if (what & SW_VLAN) {
        const char *err = apply_vlan();
        if (err)
            return err;
    }
    features_apply(what);       /* after the VLANs, which they sit on */
    return 0;
}

void sw_boot_apply(void)
{
    int what = 0, i, v;

    for (i = 0; i < NPORTS; i++) {
        if (cfg.iso_block[i])
            what |= SW_ISO;
        if (cfg.rate_in[i] || cfg.rate_out[i])
            what |= SW_RATE;
        if (cfg.speed[i])
            sw_port_speed(i + 1);
    }
    if (cfg.mirror_dst)
        what |= SW_MIRROR;
    if (cfg.storm[0] || cfg.storm[1] || cfg.storm[2])
        what |= SW_STORM;
    if (cfg.eee)
        what |= SW_EEE;
    /* the chips keep their settings while this processor restarts: undo a
     * VLAN set-up that was never confirmed */
    v = smi_read(0, REG_VLAN_CTRL);
    if (cfg.vlan_on || (v > 0 && (v & 1)))
        what |= SW_VLAN;
    /* these touch only what is configured or left over in the chips */
    what |= SW_LOOP | SW_JUMBO | SW_FLOW | SW_QOS | SW_LAG | SW_IGMP | SW_ACL;
    if (what) {
        const char *err = sw_apply(what);
        if (err)
            log_printf("switch: %s\r\n", err);
    }
}

/* ---- MAC address table ---- */
int sw_mac_next(int c, uint16_t *addr, struct mac_entry *e)
{
    int i, v, w[5];
    uint32_t found;

    if (!smi_present(c) || *addr >= 2112)
        return 0;
    smi_write(c, REG_TABLE_ADDR, *addr);
    smi_write(c, REG_TABLE_CTRL, (3 << 4) | 4);        /* next unicast entry, read, L2 table */
    for (i = 0;; i++) {
        v = smi_read(c, REG_LUT_STATUS);
        if (v < 0 || i == 100)
            return 0;
        if (!(v & 0x2000))
            break;
    }
    if (!(v & 0x1000))
        return 0;
    found = (uint32_t)((v & 0x7FF) | ((v & 0x4000) >> 3) | ((v & 0x800) << 1));
    if (found < *addr)
        return 0;       /* wrapped around */
    for (i = 0; i < 5; i++) {
        w[i] = smi_read(c, (uint16_t)(REG_TABLE_RDATA + i));
        if (w[i] < 0)
            return 0;
    }
    for (i = 0; i < 3; i++) {
        e->mac[i * 2] = (uint8_t)(w[2 - i] >> 8);
        e->mac[i * 2 + 1] = (uint8_t)w[2 - i];
    }
    e->vid = (uint16_t)(w[3] & 0x0FFF);
    e->port = (uint8_t)(((w[4] >> 8) & 7) | (((w[3] >> 15) & 1) << 3));
    e->age = (uint8_t)((w[4] >> 11) & 7);
    *addr = (uint16_t)(found + 1);
    return 1;
}

void sw_mac_flush(void)
{
    int c;

    for (c = 0; c < 2; c++)
        rmw(c, REG_L2_FLUSH, 1, 1);
}
