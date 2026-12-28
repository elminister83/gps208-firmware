/*
 * Settings live in code flash above the program. The data flash, which holds
 * the factory identity of the unit, is never touched.
 */
#include <string.h>
#include "CH57x_common.h"
#include "app.h"

/* two copies written in turn: a save cut short leaves the previous one */
#define CFG_SLOT(n) (0x3E000u + 0x400u * (n))
#define CFG_MIN     offsetof(struct config, speed)  /* what every version has */
#define CFG_MAGIC  0x38303247u  /* "G208" */

struct config cfg;
static uint8_t cfg_slot = 1;      /* the copy in use */

uint32_t crc32_buf(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t c = 0xFFFFFFFFu;
    int k;

    while (n--) {
        c ^= *b++;
        for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

int cf_erase(uint32_t addr)
{
    uint32_t irq;
    int r;

    SYS_DisableAllIrq(&irq);
    r = FlashBlockErase(addr);
    SYS_RecoverIrq(irq);
    return r ? -1 : 0;
}

int cf_write(uint32_t addr, const void *p, uint16_t len)
{
    static uint32_t buf[32];
    const uint8_t *src = p;
    uint32_t irq;

    while (len) {
        uint16_t n = len > sizeof(buf) ? sizeof(buf) : len;
        uint16_t words = (uint16_t)((n + 3) & ~3);
        memset(buf, 0xFF, sizeof(buf));
        memcpy(buf, src, n);
        SYS_DisableAllIrq(&irq);
        if (FlashWriteBuf(addr, (PUINT32)buf, words)) {
            SYS_RecoverIrq(irq);
            return -1;
        }
        SYS_RecoverIrq(irq);
        addr += n;
        src += n;
        len -= n;
    }
    return 0;
}

void host_set(const char *name)
{
    int i;

    /* what DHCP takes: letters, digits and hyphens */
    for (i = 0; i < (int)sizeof(cfg.host) - 1 && name[i]; i++) {
        char c = name[i], l = c | 32;
        cfg.host[i] = (l >= 'a' && l <= 'z') || (c >= '0' && c <= '9') ? c : '-';
    }
    cfg.host[i] = 0;
    if (!i)
        strcpy(cfg.host, HOST_DEFAULT);
}

/* "Port 3", "Uplink 1" */
static void default_name(char *s, int i, int digit)
{
    strcpy(s, i < NPOE ? "Port 0" : "Uplink 0");
    s[strlen(s) - 1] = (char)('0' + digit);
}

/* chip << 4 | switch port of each front port, in the order of the numbers: 1..8 PoE
 * as printed on the case, then Uplink 1 and Uplink 2. From left to right the sockets
 * are Uplink 1, Uplink 2 (next to port 1), 1..8. */
static const uint8_t front_map[NPORTS] = {
    0x12, 0x11, 0x10, 0x04, 0x03, 0x02, 0x01, 0x00, 0x14, 0x13
};

/* Up to 0.8.0 the sockets were numbered from the other end. New port i (from 0) was
 * old port was(i), and the other way round too: the change is made of swaps. */
static int was(int i)
{
    return i < NPOE ? NPOE - 1 - i : NPOE + NPORTS - 1 - i;
}

static void turn_mask(uint16_t *m)
{
    uint16_t r = 0;
    int i;

    for (i = 0; i < NPORTS; i++)
        if (*m & (1u << was(i)))
            r |= (uint16_t)(1u << i);
    *m = r;
}

static void turn_list(void *list, int size)
{
    uint8_t *a = list, t;
    int i, k;

    for (i = 0; i < NPORTS; i++)
        if (was(i) > i)
            for (k = 0; k < size; k++) {
                t = a[i * size + k];
                a[i * size + k] = a[was(i) * size + k];
                a[was(i) * size + k] = t;
            }
}

static void turn_port(uint8_t *p)
{
    if (*p >= 1 && *p <= NPORTS)
        *p = (uint8_t)(was(*p - 1) + 1);
}

/* Settings saved with the old numbering follow their sockets. poe_mask stays as it
 * is: it counts in the channels of the PoE controller, which follow the case. */
static void turn_round(void)
{
    char name[sizeof(cfg.name[0])];
    int i;

    for (i = 0; i < NPORTS; i++) {          /* default names do not move */
        default_name(name, i, i < NPOE ? i + 1 : NPORTS - i);
        if (!strcmp(cfg.name[i], name))
            cfg.name[i][0] = 0;
    }
    turn_list(cfg.map, 1);
    turn_list(cfg.name, sizeof(cfg.name[0]));
    turn_list(cfg.pvid, 2);
    turn_list(cfg.iso_block, 2);
    turn_list(cfg.rate_in, 2);
    turn_list(cfg.rate_out, 2);
    turn_list(cfg.speed, 1);
    turn_list(cfg.prio, 1);
    for (i = 0; i < NPORTS; i++) {
        turn_mask(&cfg.iso_block[i]);
        if (!cfg.name[i][0])
            default_name(cfg.name[i], i, i < NPOE ? i + 1 : i - NPOE + 1);
    }
    for (i = 0; i < NVLAN; i++) {
        turn_mask(&cfg.vlan[i].members);
        turn_mask(&cfg.vlan[i].untagged);
    }
    for (i = 0; i < NACL; i++)
        turn_mask(&cfg.acl[i].ports);
    turn_mask(&cfg.port_off);
    turn_mask(&cfg.mirror_src);
    turn_mask(&cfg.eee);
    turn_mask(&cfg.flow_on);
    turn_mask(&cfg.flow_off);
    turn_mask(&cfg.lag[0]);
    turn_mask(&cfg.lag[1]);
    turn_port(&cfg.uplink);
    turn_port(&cfg.mirror_dst);
}

void config_defaults(void)
{
    uint16_t seq = cfg.seq;
    int i;

    memset(&cfg, 0, sizeof(cfg));
    cfg.seq = seq;          /* so that saved defaults are the newer copy */
    cfg.magic = CFG_MAGIC;
    cfg.size = sizeof(cfg);
    cfg.dhcp = 1;
    cfg.unifi = 0;
    cfg.ip[0] = 192; cfg.ip[1] = 168; cfg.ip[2] = 1; cfg.ip[3] = 20;
    cfg.mask[0] = 255; cfg.mask[1] = 255; cfg.mask[2] = 255;
    cfg.gw[0] = 192; cfg.gw[1] = 168; cfg.gw[2] = 1; cfg.gw[3] = 1;
    cfg.ctrl_port = 8080;
    cfg.poe_mask = 0xFF;
    cfg.uplink = 10;           /* "Uplink 2", the socket next to port 1 */
#ifdef DIAG
    cfg.flow_off = 0x3FF;      /* bring-up: never ask the network to pause (see links_up) */
#endif
    memcpy(cfg.map, front_map, sizeof(front_map));
    strcpy(cfg.user, "admin");
    strcpy(cfg.host, HOST_DEFAULT);
    for (i = 0; i < NPORTS; i++) {
        default_name(cfg.name[i], i, i < NPOE ? i + 1 : i - NPOE + 1);
        cfg.pvid[i] = 1;
    }
    cfg.vlan[0].id = 1;
    cfg.vlan[0].members = cfg.vlan[0].untagged = (1 << NPORTS) - 1;
    strcpy(cfg.vlan[0].name, "default");
    cfg.link_port[0] = cfg.link_port[1] = 0xFF;
    cfg.cpu_port = 0xFF;
    cfg.mirror_dir = 3;
}

/* a stored copy that reads back as it was written, or 0 */
static const struct config *stored(int n)
{
    const struct config *f = (const struct config *)CFG_SLOT(n);
    uint32_t size = f->size;

    if (f->magic != CFG_MAGIC || size < CFG_MIN || size > 1020 || (size & 3) ||
        *(const uint32_t *)((const uint8_t *)f + size) != crc32_buf(f, size))
        return 0;
    return f;
}

/* the factory layout of the versions up to 0.8.0 */
static const uint8_t old_map[NPORTS] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x10, 0x11, 0x12, 0x13, 0x14
};

void config_load(void)
{
    const struct config *a = stored(0), *b = stored(1), *f;

    password_load();
    cfg_slot = b && (!a || (int16_t)(b->seq - a->seq) > 0);
    f = cfg_slot ? b : a;
    config_defaults();
    if (f) {
        /* a copy written by an older version is shorter: the rest stays default */
        memcpy(&cfg, f, f->size < sizeof(cfg) ? f->size : sizeof(cfg));
        cfg.size = sizeof(cfg);
        if (!cfg.host[0])                   /* the older copy's padding */
            strcpy(cfg.host, HOST_DEFAULT);
        if (f->size <= offsetof(struct config, numbering) && !memcmp(cfg.map, old_map, sizeof(old_map)))
            turn_round();
    }
}

int config_save(void)
{
    uint8_t to = cfg_slot ^ 1;
    uint32_t addr = CFG_SLOT(to), crc;

    _Static_assert(sizeof(struct config) <= 1020 && !(sizeof(struct config) & 3),
                   "settings must fit two flash blocks");
    cfg.seq++;
    crc = crc32_buf(&cfg, sizeof(cfg));
    /* the CRC goes last: until then the copy does not count */
    if (cf_erase(addr) || cf_erase(addr + 512) || cf_write(addr, &cfg, sizeof(cfg)) ||
        cf_write(addr + sizeof(cfg), &crc, sizeof(crc)) || !stored(to))
        return -1;
    cfg_slot = to;
    return 0;
}
