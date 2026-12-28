/*
 * Maintenance console on the 4-hole header (UART1, 115200 8N1). It is the way
 * in when the network does not come up, and the tool to inspect the hardware.
 * The settings commands are in cli.c. It asks for the same password as the web
 * page, and the factory one has to be changed before anything else. A forgotten
 * password can be reset with "recover" in the first minute after power-on:
 * whoever can do that could also reprogram the chip.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "CH57x_common.h"
#include "app.h"

static char cmd[160];
static int cmd_len;
static struct ring rx;

enum { LOCKED, NEW1, NEW2, OPEN };
static uint8_t state;
static char first[PASS_MAX];    /* the new password, typed once */
static uint32_t used_at;
static uint8_t late;             /* the time for "recover" is over */

#define IDLE_LOGOUT_MS  600000u
#define RECOVER_MS      60000u
#define SERIAL_TRIES    5       /* then one password a minute */
#define SERIAL_PAUSE_MS 60000u

static const char *prompt(void)
{
    static const char *const p[] = { "password: ", "new password: ", "again: ", "> " };

    return p[state];
}

void console_lock(void)
{
    state = LOCKED;
}

void console_start(void)
{
    state = LOCKED;
    log_puts(prompt());
}

/* one line typed while not logged in, or choosing the password */
static void login(const char *line)
{
    int r;

    if (state == LOCKED) {
        static uint8_t misses;
        static uint32_t missed_at;
        int paused = misses >= SERIAL_TRIES && ms_now - missed_at < SERIAL_PAUSE_MS;

        if (!paused && line[0] && strcmp(line, "recover") && password_check(line)) {
            misses = 0;
            if (password_is_default()) {
                log_puts("the factory password must be changed now\r\n");
                state = NEW1;
            } else {
                state = OPEN;
                log_puts("type 'help' for commands\r\n");
            }
        } else if (!strcmp(line, "recover")) {
            if (!late) {
                password_reset();
                log_puts("factory password restored\r\n");
            } else {
                log_puts("error: only in the first minute after power-on\r\n");
            }
        } else if (paused && line[0]) {
            log_puts("error: too many wrong passwords, wait a minute\r\n");
        } else if (line[0]) {
            if (misses < SERIAL_TRIES)
                misses++;
            missed_at = ms_now;
            delay_us(50000);        /* slows down guessing */
            delay_us(50000);
            log_puts("error: wrong password\r\n");
        }
    } else if (state == NEW1) {
        if (strlen(line) >= sizeof(first)) {
            log_puts("error: 6 to 23 characters, no spaces\r\n");
            return;
        }
        strcpy(first, line);
        if (line[0])
            state = NEW2;
    } else {
        state = NEW1;
        if (strcmp(line, first)) {
            log_puts("error: the two do not match\r\n");
            return;
        }
        r = password_set(line);
        if (r == PASS_BAD)
            log_puts("error: 6 to 23 characters, no spaces\r\n");
        else if (r)
            log_puts("error: write failed\r\n");
        else {
            state = OPEN;
            log_puts("password changed, it is the same on the web page\r\n");
        }
        memset(first, 0, sizeof(first));
    }
}

void UART1_IRQHandler(void)
{
    while (R8_UART1_RFC)
        ring_put(&rx, R8_UART1_RBR);
}

/* while the web page runs a command, its output is collected for the reply */
static char *capture;
static int capture_len, capture_max;

void log_capture(char *buf, int max)
{
    capture = buf;
    capture_max = max;
    capture_len = 0;
}

int log_captured(void)
{
    capture = 0;
    return capture_len;
}

void log_puts(const char *s)
{
    int n = (int)strlen(s);

    if (!capture) {
        UART1_SendString((PUINT8)s, (uint16_t)n);
        return;
    }
    if (n > capture_max - capture_len)
        n = capture_max - capture_len;
    memcpy(capture + capture_len, s, (size_t)n);
    capture_len += n;
}

void log_printf(const char *fmt, ...)
{
    char b[160];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    log_puts(b);
}

void console_init(void)
{
    GPIOA_SetBits(GPIO_Pin_9);
    GPIOA_ModeCfg(GPIO_Pin_8, GPIO_ModeIN_PU);
    GPIOA_ModeCfg(GPIO_Pin_9, GPIO_ModeOut_PP_5mA);
    UART1_DefInit();
    UART1_INTCfg(ENABLE, RB_IER_RECV_RDY);
    NVIC_EnableIRQ(UART1_IRQn);
}

static void show(void)
{
    int i;

    log_printf("fw %s  up %lu s  mac %02x:%02x:%02x:%02x:%02x:%02x\r\n", FW_VERSION,
               (unsigned long)(ms_now / 1000), net.mac[0], net.mac[1], net.mac[2], net.mac[3], net.mac[4], net.mac[5]);
    log_printf("ip %u.%u.%u.%u  link %u  dhcp %u\r\n", net.ip[0], net.ip[1], net.ip[2], net.ip[3], net.link, net.dhcp_ok);
    log_printf("poe %s  %u.%u V  %u.%u W  mask %02x\r\n", poe.valid ? "ok" : "no reply",
               poe.dv / 10, poe.dv % 10, poe_total_dw() / 10, poe_total_dw() % 10, poe.mask);
    for (i = 0; i < NPORTS; i++) {
        log_printf("port %2d (%u.%u) %-4s %4u  %u.%u W  rx %lu kB  tx %lu kB  err %lu\r\n",
                   i + 1, cfg.map[i] >> 4, cfg.map[i] & 7, ports[i].up ? "up" : "down", ports[i].speed,
                   i < NPOE ? poe.dw[i] / 10 : 0, i < NPOE ? poe.dw[i] % 10 : 0,
                   (unsigned long)(ports[i].rx_bytes >> 10), (unsigned long)(ports[i].tx_bytes >> 10),
                   (unsigned long)ports[i].rx_err);
    }
}

int parse_ip(const char *s, uint8_t *ip)
{
    uint8_t out[4];
    int i;
    char *e;

    for (i = 0; i < 4; i++) {
        unsigned long v = strtoul(s, &e, 10);
        if (e == s || v > 255 || *e != (i < 3 ? '.' : 0))
            return -1;
        out[i] = (uint8_t)v;
        s = e + 1;
    }
    memcpy(ip, out, 4);
    return 0;
}

int console_words(char *line, char **a)
{
    int n = 0;

    /* by hand: the library's strtok drags half of stdio along */
    while (n < NARGS) {
        while (*line == ' ')
            line++;
        if (!*line)
            break;
        a[n++] = line;
        while (*line && *line != ' ')
            line++;
        if (*line)
            *line++ = 0;
    }
    return n;
}

static void run(char *line)
{
    char *a[NARGS] = { 0 };
    int n = console_words(line, a);

    if (!n || a[0][0] == '#')       /* comments, so that a saved file can be sent back */
        return;
    if (!strcmp(a[0], "status"))
        show();
    else if (!strcmp(a[0], "probe"))
        sw_init();
    else if (!strcmp(a[0], "r") && n == 3) {
        int v = smi_read(atoi(a[1]) & 1, (uint16_t)strtoul(a[2], 0, 16));
        log_printf(v < 0 ? "no answer\r\n" : "%04x\r\n", v);
    } else if (!strcmp(a[0], "w") && n == 4)
        log_printf("%s\r\n", smi_write(atoi(a[1]) & 1, (uint16_t)strtoul(a[2], 0, 16),
                                       (uint16_t)strtoul(a[3], 0, 16)) ? "failed" : "ok");
    else if (!strcmp(a[0], "phy")) {
        int addr, reg, first = n > 1 ? atoi(a[1]) : 0, last = n > 1 ? atoi(a[1]) : 31;
        for (addr = first; addr <= last; addr++) {
            int id = mdio_read((uint8_t)addr, 2);
            if (id < 0 || id == 0xFFFF)
                continue;
            log_printf("phy %d:", addr);
            for (reg = 0; reg < 8; reg++)
                log_printf(" %04x", mdio_read((uint8_t)addr, (uint8_t)reg));
            log_printf("  r16 %04x\r\n", mdio_read((uint8_t)addr, 16));
        }
        log_puts("done\r\n");
    } else if (!strcmp(a[0], "help"))
        cli_help();
    else if (!cli_run(n, a))
        log_puts("error: unknown or incomplete command, see 'help'\r\n");
}

/* a password is typed: show stars */
static int secret(void)
{
    return state != OPEN || (cmd_len >= 9 && !memcmp(cmd, "password ", 9));
}

void console_poll(void)
{
    static char last;
    int ch;

    if (ms_now >= RECOVER_MS)
        late = 1;
    if (state == OPEN && ms_now - used_at > IDLE_LOGOUT_MS) {
        state = LOCKED;
        cmd_len = 0;
        log_puts("\r\nlogged out\r\npassword: ");
    }
    while ((ch = ring_get(&rx)) >= 0) {
        char c = (char)ch;
        used_at = ms_now;
        if (c == '\r' || c == '\n') {
            /* one answer per line, whether it ends in CR, LF or both */
            if (!(c == '\n' && last == '\r')) {
                log_puts("\r\n");
                cmd[cmd_len] = 0;
                cmd_len = 0;
                if (state != OPEN)
                    login(cmd);
                else if (cmd[0]) {
                    run(cmd);
                    /* "defaults" brings the factory password back */
                    if (state == OPEN && password_is_default()) {
                        log_puts("the factory password must be changed now\r\n");
                        state = NEW1;
                    }
                }
                memset(cmd, 0, sizeof(cmd));
                log_puts(prompt());
            }
        } else if ((c == 8 || c == 127) && cmd_len) {
            cmd_len--;
            log_puts("\b \b");
        } else if (c >= 32 && c < 127 && cmd_len < (int)sizeof(cmd) - 1) {
            char echo[2];
            cmd[cmd_len++] = c;
            echo[0] = secret() && (state != OPEN || cmd_len > 9) ? '*' : c;
            echo[1] = 0;
            log_puts(echo);
        }
        last = c;
    }
}
