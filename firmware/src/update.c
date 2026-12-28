/*
 * Firmware update from the web page: the new program is stored in the upper
 * half of the flash and checked; after a restart the recovery program at the
 * start of the flash (boot.c) copies it over the old one.
 */
#include <string.h>
#include "CH57x_common.h"
#include "app.h"

/* a program must carry this text right after its vector table */
__attribute__((section(".fwid"), used)) const char fw_id[8] = { 'G', 'P', 'S', '2', '0', '8', 'V', '6' };

int fw_write(uint32_t off, const uint8_t *p, uint16_t len)
{
    if (off + len > APP_MAX)
        return -1;
    if (!(off & 511) && cf_erase(STAGE_ADDR + off))
        return -1;
    return cf_write(STAGE_ADDR + off, p, len);
}

const char *fw_check(uint32_t len, uint32_t crc)
{
    const uint8_t *img = (const uint8_t *)STAGE_ADDR;
    const uint32_t *vec = (const uint32_t *)STAGE_ADDR;
    uint32_t id = (uint32_t)(uintptr_t)fw_id - APP_BASE;    /* offset in the file */

    if (crc32_buf(img, len) != crc)
        return "file danneggiato durante il trasferimento";
    if (len < 1024 || vec[0] != 0x20008000u || !(vec[1] & 1) || vec[1] < APP_BASE || vec[1] >= APP_BASE + len ||
        memcmp(img + id, fw_id, sizeof(fw_id)))
        return "non e' un firmware GPS208";
    return 0;
}

void fw_apply(uint32_t len)
{
    struct fw_record r = { RECORD_MAGIC, len, crc32_buf((const void *)STAGE_ADDR, len), 0 };

    r.check = ~(r.len ^ r.crc);
    if (!cf_erase(RECORD_ADDR))
        cf_write(RECORD_ADDR, &r, sizeof(r));
    sys_reboot();
}
