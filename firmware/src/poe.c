/*
 * PoE controller U4 on UART3 (PA4/PA5), 9600 8N1, as heard on the stock unit:
 *   "read\r\n"      -> "w1,...,w8,volt,mask" with no line end
 *   "write:XX\r\n"  -> enable mask, hex without leading zeros, bit7 = port 1
 * The watts come the other way round from the mask: w1 is port 8, w8 is port 1.
 */
#include <stdlib.h>
#include <string.h>
#include "CH57x_common.h"
#include "app.h"

struct poe poe;

static struct ring rx;

void UART3_IRQHandler(void)
{
    while (R8_UART3_RFC)
        ring_put(&rx, R8_UART3_RBR);
}

static char line[96];
static int len;
static uint32_t last_rx, last_read, last_ok, cycle_at[NPOE];
static uint8_t want, want_set, over;

static void tx(const char *s)
{
    UART3_SendString((PUINT8)s, strlen(s));
}

void poe_init(void)
{
    GPIOA_SetBits(GPIO_Pin_5);
    GPIOA_ModeCfg(GPIO_Pin_4, GPIO_ModeIN_PU);
    GPIOA_ModeCfg(GPIO_Pin_5, GPIO_ModeOut_PP_5mA);
    UART3_DefInit();
    UART3_BaudRateCfg(9600);
    UART3_INTCfg(ENABLE, RB_IER_RECV_RDY);
    NVIC_EnableIRQ(UART3_IRQn);
    poe.mask = 0xFF;
    /* touch the controller only when the user saved a setting */
    want = cfg.poe_mask;
    want_set = cfg.poe_save;
}

static void send_mask(void)
{
    static const char hex[] = "0123456789abcdef";
    char cmd[16] = "write:";
    int n = 6;

    if (want >> 4)
        cmd[n++] = hex[want >> 4];
    cmd[n++] = hex[want & 15];
    cmd[n++] = '\r';
    cmd[n++] = '\n';
    cmd[n] = 0;
    tx(cmd);
}

/* "0.0" -> 0 tenths; returns the text after the number */
static const char *tenths(const char *p, uint16_t *out)
{
    unsigned v = 0;

    if (*p < '0' || *p > '9')
        return 0;
    while (*p >= '0' && *p <= '9')
        v = v * 10 + (unsigned)(*p++ - '0');
    v *= 10;
    if (*p == '.') {
        p++;
        if (*p >= '0' && *p <= '9')
            v += (unsigned)(*p++ - '0');
        while (*p >= '0' && *p <= '9')
            p++;
    }
    *out = (uint16_t)v;
    return p;
}

static void parse(void)
{
    const char *p = line;
    uint16_t v[NPOE + 1];
    char *end;
    unsigned long m;
    int i;

    line[len] = 0;
    for (i = 0; i <= NPOE; i++) {
        p = tenths(p, &v[i]);
        if (!p || *p++ != ',')
            return;
    }
    m = strtoul(p, &end, 16);
    if (end == p || m > 0xFF)
        return;
    for (i = 0; i < NPOE; i++)
        poe.dw[i] = v[NPOE - 1 - i];
    poe.dv = v[NPOE];
    poe.mask = (uint8_t)m;
    poe.valid = 1;
    poe.replies++;
    last_ok = ms_now;
    if (!want_set)
        want = poe.mask;
}

int poe_port_on(int port)
{
    return port >= 1 && port <= NPOE && (poe.mask & (0x80 >> (port - 1))) != 0;
}

/* what was last asked for, which the reply of the controller trails; a port
 * being power cycled counts as on, because it is about to come back */
int poe_port_wanted(int port)
{
    if (port < 1 || port > NPOE)
        return 0;
    if (cycle_at[port - 1])
        return 1;
    return ((want_set ? want : poe.mask) & (0x80 >> (port - 1))) != 0;
}

void poe_set(int port, int on)
{
    uint8_t bit;

    if (port < 1 || port > NPOE)
        return;
    bit = (uint8_t)(0x80 >> (port - 1));
    if (!want_set)
        want = poe.mask;
    want = on ? (want | bit) : (want & ~bit);
    want_set = 1;
    cycle_at[port - 1] = 0;
    send_mask();
    cfg.poe_mask = want;
}

void poe_cycle(int port)
{
    if (port < 1 || port > NPOE)
        return;
    poe_set(port, 0);
    cycle_at[port - 1] = ms_now + 3000;
    if (!cycle_at[port - 1])
        cycle_at[port - 1] = 1;
}

uint16_t poe_total_dw(void)
{
    uint32_t t = 0;
    int i;

    for (i = 0; i < NPOE; i++)
        t += poe.dw[i];
    return (uint16_t)t;
}

/* Over the configured budget twice in a row: drop the highest powered port. */
static void budget(void)
{
    int p;

    if (!cfg.poe_limit_w || poe_total_dw() <= cfg.poe_limit_w * 10) {
        over = 0;
        return;
    }
    if (++over < 2)
        return;
    over = 0;
    for (p = NPOE; p >= 1; p--)
        if (poe_port_on(p) && poe.dw[p - 1]) {
            log_printf("poe: over %u W, port %d off\r\n", cfg.poe_limit_w, p);
            poe_set(p, 0);
            return;
        }
}

SEAM void poe_poll(void)
{
    int i, c;

    while ((c = ring_get(&rx)) >= 0) {
        if (len < (int)sizeof(line) - 1)
            line[len++] = (char)c;
        last_rx = ms_now;
    }
    /* the reply has no terminator: an idle gap ends it */
    if (len && ms_now - last_rx > 30) {
        uint32_t before = poe.replies;
        parse();
        len = 0;
        if (poe.replies != before)
            budget();
    }
    if (ms_now - last_read >= 3000) {
        last_read = ms_now;
        /* put the saved mask back if the controller lost it */
        if (want_set && poe.valid && poe.mask != want)
            send_mask();
        else
            tx("read\r\n");
    }
    for (i = 0; i < NPOE; i++)
        if (cycle_at[i] && (int32_t)(ms_now - cycle_at[i]) >= 0)
            poe_set(i + 1, 1);
    if (poe.valid && ms_now - last_ok > 10000)
        poe.valid = 0;
}
