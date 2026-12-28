/*
 * The part of the two RTL8367S this firmware uses: link state, MIB counters
 * and copper port power-down. Register numbers as in Realtek's rtl8367c API.
 * At boot only what the user has configured is written, so an unconfigured
 * unit keeps the behaviour the switches start with on their own.
 */
#include <string.h>
#include "CH57x_common.h"
#include "app.h"

#define REG_MAGIC           0x13C2
#define REG_PORT_STATUS     0x1352
#define REG_MIB_COUNTER0    0x1000
#define REG_MIB_ADDRESS     0x1004
#define REG_MIB_CTRL        0x1005
#define REG_OCP_MSB         0x1D15
#define REG_IND_CTRL        0x1F00
#define REG_IND_STATUS      0x1F01
#define REG_IND_ADDR        0x1F02
#define REG_IND_WDATA       0x1F03
#define REG_IND_RDATA       0x1F04

struct port_stat ports[NPORTS];

static void restore(void);

/* The network chips are held by a line of this processor: PB23 or PB22, the two
 * wires the "phy" command drives, and it was found to clear the switches. They
 * are pulsed together. Without the pulse the RTL8201F gives the switch no clock. */
static void chips_reset(void)
{
    GPIOB_ResetBits(GPIO_Pin_23 | GPIO_Pin_22);
    GPIOB_ModeCfg(GPIO_Pin_23 | GPIO_Pin_22, GPIO_ModeOut_PP_5mA);
    delay_us(50000);
    GPIOB_ModeCfg(GPIO_Pin_23, GPIO_ModeIN_Floating);
    GPIOB_ModeCfg(GPIO_Pin_22, GPIO_ModeIN_PU);
}

static void serdes(int c, uint16_t data, uint16_t addr)
{
    smi_write(c, 0x6602, data);
    smi_write(c, 0x6601, addr);
    smi_write(c, 0x6600, 0x00C0);
}

/* The two ports inside each chip, off after reset: SGMII at 1000 Mbit/s to the
 * other chip and, on the first chip only, MII at 10 Mbit/s to the RTL8201F and so
 * to this processor. A link forced on a port with nothing behind it fills the
 * chip's buffers, and with flow control the whole network stops. */
static void links_up(int c)
{
    static const uint16_t init[8][2] = {
        { 0x04D7, 0x0480 }, { 0xF994, 0x0481 }, { 0x31A2, 0x0482 }, { 0x6960, 0x0483 },
        { 0x9728, 0x0484 }, { 0x9D85, 0x0423 }, { 0xD810, 0x0424 }, { 0x83F2, 0x002E },
    };
    int i;

    smi_write(c, 0x13C3, c ? 0 : 2);
    smi_write(c, 0x13C4, c ? 0 : 0x1014);
    for (i = 0; i < 8; i++)
        serdes(c, init[i][0], init[i][1]);
    smi_write(c, 0x1D11, 0x1540);
    smi_write(c, 0x1305, 0x0090);
    serdes(c, 0x7106, 0x0003);
    smi_write(c, 0x1D11, 0x7740);
    smi_write(c, 0x1311, 0x1076);
}

void sw_init(void)
{
    int c, id, i;

    chips_reset();
    /* they take a while to answer */
    for (i = 0; i < 20 && (smi_probe(0) < 0 || smi_probe(1) < 0); i++)
        delay_us(50000);
    for (c = 0; c < 2; c++) {
        id = smi_probe(c);
        if (id < 0)
            log_printf("switch %d: no answer on its two wires\r\n", c);
        else {
            log_printf("switch %d: chip id %04x\r\n", c, id);
            /* leave the registers unlocked for the status reads */
            smi_write(c, REG_MAGIC, 0x0249);
            links_up(c);
        }
    }
    restore();
    sw_boot_apply();
}

static int map_chip(int i) { return (cfg.map[i] >> 4) & 1; }
static int map_port(int i) { return cfg.map[i] & 7; }

/* ---- PHY access through the indirect registers ---- */
static int phy_wait(int c)
{
    int i, v;

    for (i = 0; i < 100; i++) {
        v = smi_read(c, REG_IND_STATUS);
        if (v < 0)
            return -1;
        if (!v)
            return 0;
    }
    return -1;
}

static int phy_addr(int c, int phy, uint32_t ocp)
{
    int v = smi_read(c, REG_OCP_MSB);

    if (v < 0 || phy_wait(c))
        return -1;
    smi_write(c, REG_OCP_MSB, (uint16_t)((v & ~0x0FC0) | (((ocp >> 10) & 0x3F) << 6)));
    return smi_write(c, REG_IND_ADDR,
                     (uint16_t)(0x2000 | (((ocp >> 6) & 0xF) << 8) | (phy << 5) | ((ocp >> 1) & 0x1F)));
}

int sw_ocp_read(int c, int phy, uint16_t ocp)
{
    if (phy_addr(c, phy, ocp))
        return -1;
    smi_write(c, REG_IND_CTRL, 1);
    if (phy_wait(c))
        return -1;
    return smi_read(c, REG_IND_RDATA);
}

int sw_ocp_write(int c, int phy, uint16_t ocp, uint16_t val)
{
    if (phy_addr(c, phy, ocp))
        return -1;
    smi_write(c, REG_IND_WDATA, val);
    smi_write(c, REG_IND_CTRL, 3);
    return phy_wait(c);
}

/* the standard PHY registers sit at 0xA400 + 2 * number */
int sw_phy_read(int c, int phy, int reg)
{
    return sw_ocp_read(c, phy, (uint16_t)(0xA400 + reg * 2));
}

int sw_phy_write(int c, int phy, int reg, uint16_t val)
{
    return sw_ocp_write(c, phy, (uint16_t)(0xA400 + reg * 2), val);
}

int sw_port_speed(int port)
{
    /* advertised abilities: register 4 bits 5..8 (10h 10f 100h 100f), register 9 bit 9 (1000f) */
    static const uint16_t adv4[6] = { 0x01E0, 0, 0x0100, 0x0080, 0x0040, 0x0020 };
    int i = port - 1, c, p, v4, v9, v0, code;

    if (i < 0 || i >= NPORTS || map_port(i) > 4)
        return -1;
    c = map_chip(i);
    p = map_port(i);
    code = cfg.speed[i] < 6 ? cfg.speed[i] : 0;
    v4 = sw_phy_read(c, p, 4);
    v9 = sw_phy_read(c, p, 9);
    v0 = sw_phy_read(c, p, 0);
    if (v4 < 0 || v9 < 0 || v0 < 0)
        return -1;
    sw_phy_write(c, p, 4, (uint16_t)((v4 & ~0x01E0) | adv4[code]));
    sw_phy_write(c, p, 9, (uint16_t)((v9 & ~0x0300) | (code <= 1 ? 0x0200 : 0)));
    return sw_phy_write(c, p, 0, (uint16_t)(v0 | 0x1200));  /* negotiate again */
}

int sw_port_power(int port, int on)
{
    int i = port - 1, c, p, v;

    if (i < 0 || i >= NPORTS || map_port(i) > 4)
        return -1;
    c = map_chip(i);
    p = map_port(i);
    v = sw_phy_read(c, p, 0);
    if (v < 0)
        return -1;
    /* BMCR bit 11 = power down; restart negotiation when coming back */
    v = on ? ((v & ~0x0800) | 0x0200) : (v | 0x0800);
    return sw_phy_write(c, p, 0, (uint16_t)v) ? -1 : 0;
}

int sw_port_enable(int port, int on)
{
    if (sw_port_power(port, on))
        return -1;
    if (on)
        cfg.port_off &= ~(1u << (port - 1));
    else
        cfg.port_off |= 1u << (port - 1);
    return 0;
}

static void restore(void)
{
    int i;

    for (i = 0; i < NPORTS; i++) {
        ports[i].enabled = 1;
        if (cfg.poe_save && (cfg.port_off & (1u << i)) && !sw_port_enable(i + 1, 0))
            ports[i].enabled = 0;
    }
}

/* ---- MIB counters ---- */
/* counter numbers of the chip */
#define MIB_IN_OCTETS    0
#define MIB_FCS          1
#define MIB_IN_UCAST     7
#define MIB_IN_MCAST     9
#define MIB_IN_BCAST     10
#define MIB_OUT_OCTETS   28
#define MIB_OUT_DISCARD  36
#define MIB_OUT_UCAST    38
#define MIB_OUT_MCAST    39
#define MIB_OUT_BCAST    40

static uint64_t mib_read(int c, int port, int idx)
{
    uint32_t off = 0x7C * (uint32_t)port;
    int i, v, n, reg;
    uint64_t r = 0;

    /* counter widths in 16-bit words: numbers 0, 19 and 28 are 64 bit */
    for (i = 0; i < idx; i++)
        off += (i == 0 || i == 19 || i == 28) ? 4 : 2;
    n = (idx == 0 || idx == 19 || idx == 28) ? 4 : 2;
    smi_write(c, REG_MIB_ADDRESS, (uint16_t)(off >> 2));
    for (i = 0; i < 100; i++) {
        v = smi_read(c, REG_MIB_CTRL);
        if (v < 0)
            return 0;
        if (!(v & 1))
            break;
    }
    reg = n == 4 ? REG_MIB_COUNTER0 + 3 : REG_MIB_COUNTER0 + (int)((off + 1) % 4);
    while (n--) {
        v = smi_read(c, (uint16_t)reg--);
        if (v < 0)
            return 0;
        r = (r << 16) | (uint16_t)v;
    }
    return r;
}

#ifdef DIAG
uint32_t sw_mib(int c, int port, int idx) { return (uint32_t)mib_read(c, port, idx); }
#endif

/* A switch chip can still be starting when this program first asks for it
 * (seen on the GPS208): the missing ones are asked again. */
static void retry(void)
{
    static uint32_t when;
    int c, id, found = 0;

    if ((smi_present(0) && smi_present(1)) || ms_now - when < 2000)
        return;
    when = ms_now;
    for (c = 0; c < 2; c++) {
        if (smi_present(c) || (id = smi_probe(c)) < 0)
            continue;
        log_printf("switch %d: chip id %04x\r\n", c, id);
        smi_write(c, REG_MAGIC, 0x0249);
        links_up(c);
        found = 1;
    }
    if (found) {
        restore();
        sw_boot_apply();
    }
}

/* One port per call, so the network is never kept waiting. */
SEAM void sw_poll(void)
{
    static uint32_t last;
    static int i;
    struct port_stat *s;
    int c, p, v;

    if (ms_now - last < 200)
        return;
    last = ms_now;
    retry();
    i = (i + 1) % NPORTS;
    s = &ports[i];
    c = map_chip(i);
    p = map_port(i);
    if (!smi_present(c)) {
        s->enabled = 1;
        return;
    }
    if (p <= 4) {
        v = sw_phy_read(c, p, 0);
        if (v >= 0)
            s->enabled = !(v & 0x0800);
    } else {
        s->enabled = 1;
    }
    v = smi_read(c, (uint16_t)(REG_PORT_STATUS + p));
    if (v < 0)
        return;
    s->up = (v >> 4) & 1;
    s->full = (v >> 2) & 1;
    s->speed = !s->up ? 0 : (v & 3) == 2 ? 1000 : (v & 3) == 1 ? 100 : 10;
    s->at = (uint16_t)ms_now;
    s->rx_bytes = mib_read(c, p, MIB_IN_OCTETS);
    s->tx_bytes = mib_read(c, p, MIB_OUT_OCTETS);
    s->rx_pkts = mib_read(c, p, MIB_IN_UCAST) + mib_read(c, p, MIB_IN_MCAST) + mib_read(c, p, MIB_IN_BCAST);
    s->tx_pkts = mib_read(c, p, MIB_OUT_UCAST) + mib_read(c, p, MIB_OUT_MCAST) + mib_read(c, p, MIB_OUT_BCAST);
    s->rx_err = (uint32_t)mib_read(c, p, MIB_FCS);
    s->tx_drop = (uint32_t)mib_read(c, p, MIB_OUT_DISCARD);
}
