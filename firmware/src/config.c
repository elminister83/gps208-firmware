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

void config_defaults(void)
{
    static const uint8_t map[NPORTS] = {
        /* a guess until the ports are identified with a cable */
        0x00, 0x01, 0x02, 0x03, 0x10, 0x11, 0x12, 0x13, 0x04, 0x14
    };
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
    cfg.uplink = 9;
    memcpy(cfg.map, map, sizeof(map));
    strcpy(cfg.user, "admin");
    for (i = 0; i < NPORTS; i++) {
        strcpy(cfg.name[i], i < NPOE ? "Porta 0" : "Uplink 0");
        cfg.name[i][strlen(cfg.name[i]) - 1] = (char)('1' + (i < NPOE ? i : i - NPOE));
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
