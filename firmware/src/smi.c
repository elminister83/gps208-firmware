/*
 * Bit-banged Realtek SMI to the two RTL8367S, plus read-only MDIO to the
 * RTL8201F. Which of the two wires of a chip is the clock is found at run time.
 * Frame: start, 0xB8 (write) / 0xB9 (read), reg low, reg high, data low,
 * data high, stop; the receiver acknowledges every byte.
 */
#include "CH57x_common.h"
#include "app.h"

struct bus { uint32_t a, b; uint8_t port_b; };
/* chip 0: QFN28 pins 1/2 (PA11, PA10); chip 1: pins 14/15 (PB7, PB4) */
static const struct bus buses[2] = {
    { 1u << 11, 1u << 10, 0 },
    { 1u << 7,  1u << 4,  1 },
};
static struct { uint32_t sck, sda; uint8_t port_b, found; } smi[2];

#define HALF() delay_us(2)

static void pin_out(int pb, uint32_t m)
{
    if (pb) GPIOB_ModeCfg(m, GPIO_ModeOut_PP_5mA);
    else    GPIOA_ModeCfg(m, GPIO_ModeOut_PP_5mA);
}
static void pin_in(int pb, uint32_t m)
{
    if (pb) GPIOB_ModeCfg(m, GPIO_ModeIN_PU);
    else    GPIOA_ModeCfg(m, GPIO_ModeIN_PU);
}
static void pin_set(int pb, uint32_t m, int v)
{
    if (pb) { if (v) GPIOB_SetBits(m); else GPIOB_ResetBits(m); }
    else    { if (v) GPIOA_SetBits(m); else GPIOA_ResetBits(m); }
}
static int pin_get(int pb, uint32_t m)
{
    return pb ? (GPIOB_ReadPortPin(m) != 0) : (GPIOA_ReadPortPin(m) != 0);
}

#define SCK(v)  pin_set(smi[c].port_b, smi[c].sck, v)
#define SDA(v)  pin_set(smi[c].port_b, smi[c].sda, v)

static void start(int c)
{
    pin_set(smi[c].port_b, smi[c].sck | smi[c].sda, 1);
    pin_out(smi[c].port_b, smi[c].sck | smi[c].sda);
    HALF(); SDA(0); HALF(); SCK(0); HALF();
}

static void stop(int c)
{
    pin_out(smi[c].port_b, smi[c].sda);
    SDA(0); HALF(); SCK(1); HALF(); SDA(1); HALF();
    /* one idle clock, then release both wires */
    SCK(0); HALF(); SCK(1); HALF();
    pin_in(smi[c].port_b, smi[c].sck | smi[c].sda);
}

static void out_bit(int c, int v)
{
    SDA(v); HALF(); SCK(1); HALF(); SCK(0);
}

static int in_bit(int c)
{
    int v;
    HALF(); SCK(1); HALF();
    v = pin_get(smi[c].port_b, smi[c].sda);
    SCK(0);
    return v;
}

static int out_byte(int c, uint8_t b)
{
    int i, nak;
    pin_out(smi[c].port_b, smi[c].sda);
    for (i = 7; i >= 0; i--)
        out_bit(c, (b >> i) & 1);
    pin_in(smi[c].port_b, smi[c].sda);
    nak = in_bit(c);
    return nak ? -1 : 0;
}

static uint8_t in_byte(int c, int last)
{
    int i;
    uint8_t b = 0;
    pin_in(smi[c].port_b, smi[c].sda);
    for (i = 0; i < 8; i++)
        b = (uint8_t)((b << 1) | in_bit(c));
    pin_out(smi[c].port_b, smi[c].sda);
    out_bit(c, last);
    return b;
}

static int xfer_read(int c, uint16_t reg)
{
    int err;
    uint8_t lo, hi;
    start(c);
    err = out_byte(c, 0xB9);
    err |= out_byte(c, reg & 0xFF);
    err |= out_byte(c, reg >> 8);
    lo = in_byte(c, 0);
    hi = in_byte(c, 1);
    stop(c);
    return err ? -1 : (int)(lo | (hi << 8));
}

static int xfer_write(int c, uint16_t reg, uint16_t val)
{
    int err;
    start(c);
    err = out_byte(c, 0xB8);
    err |= out_byte(c, reg & 0xFF);
    err |= out_byte(c, reg >> 8);
    err |= out_byte(c, val & 0xFF);
    err |= out_byte(c, val >> 8);
    stop(c);
    return err ? -1 : 0;
}

SEAM int smi_present(int c) { return smi[c].found; }

int smi_probe(int c)
{
    int swap, id;

    smi[c].found = 0;
    for (swap = 0; swap < 2; swap++) {
        smi[c].port_b = buses[c].port_b;
        smi[c].sck = swap ? buses[c].b : buses[c].a;
        smi[c].sda = swap ? buses[c].a : buses[c].b;
        pin_in(smi[c].port_b, smi[c].sck | smi[c].sda);
        /* registers above the unlock key read as 0 until it is written */
        if (xfer_write(c, 0x13C2, 0x0249))
            continue;
        id = xfer_read(c, 0x1300);
        xfer_write(c, 0x13C2, 0x0000);
        if (id > 0 && id != 0xFFFF) {
            smi[c].found = 1;
            return id;
        }
    }
    return -1;
}

int smi_read(int c, uint16_t reg)
{
    return smi[c].found ? xfer_read(c, reg) : -1;
}

int smi_write(int c, uint16_t reg, uint16_t val)
{
    return smi[c].found ? xfer_write(c, reg, val) : -1;
}

/* ---- MDIO: PB23 = MDC, PB22 = MDIO (open drain; PB22 is also the boot strap) */
#define MDC_PIN   (1u << 23)
#define MDIO_PIN  (1u << 22)

static void md_data(int v)
{
    if (v) GPIOB_ModeCfg(MDIO_PIN, GPIO_ModeIN_PU);
    else { GPIOB_ResetBits(MDIO_PIN); GPIOB_ModeCfg(MDIO_PIN, GPIO_ModeOut_PP_5mA); }
}
static void md_clock(void)
{
    delay_us(2); GPIOB_SetBits(MDC_PIN); delay_us(2); GPIOB_ResetBits(MDC_PIN);
}

int mdio_read(uint8_t phy, uint8_t reg)
{
    int i, v = 0, ta;
    uint16_t head = (uint16_t)(0x1800 | (phy << 5) | reg);  /* 01 10 phy reg */

    GPIOB_ResetBits(MDC_PIN);
    GPIOB_ModeCfg(MDC_PIN, GPIO_ModeOut_PP_5mA);
    md_data(1);
    for (i = 0; i < 32; i++)
        md_clock();
    for (i = 13; i >= 0; i--) {
        md_data((head >> i) & 1);
        md_clock();
    }
    md_data(1);
    md_clock();
    ta = GPIOB_ReadPortPin(MDIO_PIN) != 0;
    md_clock();
    for (i = 0; i < 16; i++) {
        v = (v << 1) | (GPIOB_ReadPortPin(MDIO_PIN) != 0);
        md_clock();
    }
    GPIOB_ModeCfg(MDC_PIN, GPIO_ModeIN_Floating);
    return ta ? -1 : v;
}
