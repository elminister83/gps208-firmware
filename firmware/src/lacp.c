/*
 * LACP (IEEE 802.3ad) for the two aggregation groups.
 *
 * The switch chips hand the LACP frames to this processor instead of
 * forwarding them, with Realtek's 8 byte CPU tag naming the port they came in
 * on; frames we send carry the same tag to name the port they must leave by.
 * The processor hangs from one chip only, so the other one is reached through
 * the link between them with a second tag.
 *
 * A port of an LACP group carries traffic only while its partner agrees to
 * aggregate it. While no port of the group hears a partner, one of them keeps
 * forwarding: never a loop, and the link to a device without LACP still works.
 */
#include <string.h>
#include "CH57x_common.h"
#include "eth_driver.h"
#include "app.h"

/* from the driver (wch/eth_driver.c); its header declares neither */
extern ETH_DMADESCTypeDef *DMATxDescToSet;
extern uint32_t ETH_TxPktChainMode(uint16_t len, uint32_t *buf);

#define REG_CPU_PORTS   0x1219
#define REG_CPU_CTRL    0x121A
#define REG_RMA_SLOW    0x0802      /* 01-80-C2-00-00-02 */
#define REG_STP_STATE   0x0A00      /* two bits per port, 1 blocking, 3 forwarding */
#define REG_TRUNK_MASK  0x08D0

#define S_ACTIVE        0x01
#define S_SHORT         0x02
#define S_AGGREGATE     0x04
#define S_SYNC          0x08
#define S_COLLECT       0x10
#define S_DISTRIBUTE    0x20
#define S_DEFAULTED     0x40

#define EXPIRE_MS       90000u      /* we ask the partner for one frame each 30 s */
#define PDU_LEN         110
#define RXLEN           72
#define NQUEUE          4

static struct lacp_port {
    uint8_t partner[14];    /* as in its frames: system priority and address,
                               key, port priority and number */
    uint8_t pstate, state, heard;
    uint32_t rx_at, tx_at;
} lp[NPORTS];

uint16_t lacp_up;           /* front ports carrying traffic in an LACP group */

/* filled by the Ethernet interrupt, emptied by lacp_poll */
static uint8_t queue[NQUEUE][RXLEN];
static volatile uint8_t q_head, q_tail;

SEAM void l2_rx(const uint8_t *frame, uint16_t len)
{
    uint8_t n = (uint8_t)((q_head + 1) % NQUEUE);
    uint16_t type = (uint16_t)(frame[12] << 8 | frame[13]);

    if ((type != 0x8899 && type != 0x8809) || len < 60 || n == q_tail)
        return;
    memcpy(queue[q_head], frame, RXLEN);
    q_head = n;
}

static int configured(void)
{
    return cfg.lag_mode[0] >= LAG_ACTIVE || cfg.lag_mode[1] >= LAG_ACTIVE;
}

/* the chip this processor hangs from, its port there, and the link ports */
static int way(int *cpu_port, int link[2])
{
    int c, cpu, chip = -1;

    for (c = 0; c < 2; c++) {
        sw_internal(c, &link[c], &cpu);
        if (cpu >= 0 && chip < 0) {
            chip = c;
            *cpu_port = cpu;
        }
    }
    return chip;
}

static void states(int c, uint16_t blocked)
{
    uint16_t v = 0xFFFF;
    int p;

    for (p = 0; p < 8; p++)
        if (blocked & (1 << p))
            v = (uint16_t)((v & ~(3 << (2 * p))) | (1 << (2 * p)));
    if (smi_read(c, REG_STP_STATE) != v)
        smi_write(c, REG_STP_STATE, v);
}

void lacp_apply(void)
{
    int c, chip, cpu = 0, link[2], v, up, i;

    chip = way(&cpu, link);
    for (i = 0; i < NPORTS; i++)
        if (!((cfg.lag_mode[sw_chip_of(i)] >= LAG_ACTIVE) && (cfg.lag[sw_chip_of(i)] & (1u << i))))
            memset(&lp[i], 0, sizeof(lp[i]));
    for (c = 0; c < 2; c++) {
        v = smi_read(c, REG_CPU_CTRL);
        if (v < 0)
            continue;
        up = c == chip ? cpu : link[c];
        if (configured() && chip >= 0 && up >= 0) {
            smi_write(c, REG_CPU_PORTS, (uint16_t)(1 << up));
            /* tags on, only on trapped frames, after the source address */
            smi_write(c, REG_CPU_CTRL, (uint16_t)((v & ~0x047F) | 1 | (1 << 1) |
                                                  ((up & 7) << 3) | ((up >> 3) << 10)));
            sw_rmw(c, REG_RMA_SLOW, 0x0187, 0x0087);    /* trap to the processor */
        } else if (v & 1) {
            smi_write(c, REG_CPU_CTRL, (uint16_t)(v & ~1));
            smi_write(c, REG_CPU_PORTS, 0);
            sw_rmw(c, REG_RMA_SLOW, 0x0180, 0);
        }
        if (cfg.lag_mode[c] < LAG_ACTIVE)
            states(c, 0);
    }
    if (configured() && chip < 0)
        log_printf("lacp: the processor's switch port is not known\r\n");
}

/* ---- frames ---- */
static uint8_t *tag(uint8_t *p, uint16_t ports)
{
    *p++ = 0x88; *p++ = 0x99; *p++ = 0x04; *p++ = 0x00;
    *p++ = 0x00; *p++ = 0x20;               /* do not learn our address */
    *p++ = (uint8_t)(ports >> 8); *p++ = (uint8_t)ports;
    return p;
}

static uint8_t *half(uint8_t *p, uint8_t type, const uint8_t *id, uint8_t state)
{
    *p++ = type;
    *p++ = 20;
    memcpy(p, id, 14);                      /* system, key, port */
    p += 14;
    *p++ = state;
    memset(p, 0, 3);
    return p + 3;
}

static int send(int i)
{
    static const uint8_t slow[6] = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x02 };
    int c = sw_chip_of(i), chip, cpu = 0, link[2];
    uint8_t actor[14], *p, *frame, *pdu;
    uint16_t len;

    chip = way(&cpu, link);
    if (chip < 0 || (c != chip && (link[0] < 0 || link[1] < 0)))
        return -1;
    /* the library's own send buffer: free while the descriptor is ours */
    if (!DMATxDescToSet || (DMATxDescToSet->Status & ETH_DMATxDesc_OWN))
        return -1;                          /* network not started, or busy */
    frame = p = (uint8_t *)DMATxDescToSet->Buffer1Addr;
    memset(p, 0, 144);
    memcpy(p, slow, 6);
    memcpy(p + 6, net.mac, 6);
    p += 12;
    if (c != chip)
        p = tag(p, (uint16_t)(1 << link[chip]));
    p = tag(p, (uint16_t)(1 << sw_port_of(i)));
    *p++ = 0x88; *p++ = 0x09;
    pdu = p;
    *p++ = 1;                               /* LACP */
    *p++ = 1;                               /* version */
    actor[0] = 0x80; actor[1] = 0x00;
    memcpy(actor + 2, net.mac, 6);
    actor[8] = 0; actor[9] = (uint8_t)(c + 1);
    actor[10] = 0x80; actor[11] = 0x00;
    actor[12] = 0; actor[13] = (uint8_t)(i + 1);
    p = half(p, 1, actor, lp[i].state);
    p = half(p, 2, lp[i].partner, lp[i].pstate);
    *p++ = 3; *p = 16;                      /* collector: no delay wanted */
    len = (uint16_t)(pdu - frame + PDU_LEN);
    if (!ETH_TxPktChainMode(len, (uint32_t *)frame))
        return -1;
    return 0;
}

static void receive(const uint8_t *f)
{
    int chip, cpu = 0, link[2], off = 12, n = 0, from[2] = { 0, 0 }, c, port, front;
    struct lacp_port *s;

    while (off + 8 <= RXLEN && f[off] == 0x88 && f[off + 1] == 0x99 && f[off + 2] == 0x04 && n < 2) {
        from[n++] = f[off + 7] & 0x0F;
        off += 8;
    }
    if (!n || off + 40 > RXLEN || f[off] != 0x88 || f[off + 1] != 0x09 || f[off + 2] != 1)
        return;
    chip = way(&cpu, link);
    if (chip < 0)
        return;
    c = chip;
    port = from[0];
    if (n == 2 && port == link[chip]) {     /* came over from the other chip */
        c = !chip;
        port = from[1];
    }
    front = sw_front(c, port);
    if (!front || cfg.lag_mode[c] < LAG_ACTIVE || !(cfg.lag[c] & (1u << (front - 1))))
        return;
    s = &lp[front - 1];
    f += off + 4;                           /* the actor's half of the frame */
    if (f[0] != 1 || f[1] != 20)
        return;
    if (!s->heard)
        s->tx_at = ms_now - 30000u;         /* answer at once */
    memcpy(s->partner, f + 2, 14);
    s->pstate = f[16];
    s->heard = 1;
    s->rx_at = ms_now;
}

/* ---- selection ---- */
static void group(int c)
{
    uint16_t members = cfg.lag[c], hw = 0, blocked = 0;
    int i, ref = -1, first = -1, any = 0, v;

    for (i = 0; i < NPORTS; i++) {
        if (!(members & (1u << i)))
            continue;
        if (!ports[i].up || (lp[i].heard && ms_now - lp[i].rx_at > EXPIRE_MS))
            lp[i].heard = 0;
        if (ports[i].up && first < 0)
            first = i;
        if (lp[i].heard) {
            any = 1;
            if (ref < 0 && (lp[i].pstate & S_AGGREGATE))
                ref = i;
        }
    }
    for (i = 0; i < NPORTS; i++) {
        struct lacp_port *s = &lp[i];
        uint8_t state, distributing = 0;

        if (!(members & (1u << i)))
            continue;
        state = (uint8_t)(S_AGGREGATE | (cfg.lag_mode[c] == LAG_ACTIVE ? S_ACTIVE : 0) |
                          (s->heard ? 0 : S_DEFAULTED));
        if (!s->heard) {
            memset(s->partner, 0, sizeof(s->partner));
            s->pstate = 0;
        } else if (ref >= 0 && (s->pstate & S_AGGREGATE) &&
                   !memcmp(s->partner, lp[ref].partner, 10)) {     /* same system and key */
            state |= S_SYNC;
            if (s->pstate & S_SYNC) {
                state |= S_COLLECT | S_DISTRIBUTE;
                distributing = 1;
            }
        }
        if (distributing)
            hw |= (uint16_t)(1u << i);
        else if (any || i != first)
            blocked |= (uint16_t)(1u << i);
        if (state != s->state) {
            s->state = state;
            s->tx_at = ms_now - 30000u;     /* tell the partner at once */
        }
    }
    lacp_up = (uint16_t)((lacp_up & ~members) | hw);
    states(c, sw_local(c, blocked));
    v = smi_read(c, REG_TRUNK_MASK);
    if (v >= 0 && (v & 0x0F) != (sw_local(c, hw) & 0x0F))
        smi_write(c, REG_TRUNK_MASK, (uint16_t)((v & ~0x0F) | (sw_local(c, hw) & 0x0F)));
}

static void transmit(void)
{
    int i, c;

    for (i = 0; i < NPORTS; i++) {
        struct lacp_port *s = &lp[i];
        uint32_t every;

        c = sw_chip_of(i);
        if (cfg.lag_mode[c] < LAG_ACTIVE || !(cfg.lag[c] & (1u << i)) || !ports[i].up)
            continue;
        if (cfg.lag_mode[c] != LAG_ACTIVE && !s->heard)
            continue;                       /* passive: speak when spoken to */
        every = !s->heard || (s->pstate & S_SHORT) ? 1000u : 30000u;
        if (ms_now - s->tx_at >= every && !send(i)) {
            s->tx_at = ms_now;
            return;                         /* one frame per pass */
        }
    }
}

SEAM void lacp_poll(void)
{
    static uint32_t last;
    int c;

    while (q_tail != q_head) {
        receive(queue[q_tail]);
        q_tail = (uint8_t)((q_tail + 1) % NQUEUE);
    }
    if (ms_now - last < 200 || !configured())
        return;
    last = ms_now;
    for (c = 0; c < 2; c++)
        if (cfg.lag_mode[c] >= LAG_ACTIVE)
            group(c);
    transmit();
}
