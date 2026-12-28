/*
 * Recovery program in the first KiB of the flash. It owns the vector table the
 * chip uses, passes every interrupt on to the program above it, and installs an
 * update received from the web page. An installation cut short, by a power
 * failure for instance, is done again at the next start.
 *
 * Only the serial programmer writes this block: updates from the web page leave
 * it alone, so a change here reaches a switch only through the serial port.
 * Nothing here may use the program above it, its libraries or its variables.
 */
#include "CH57x_common.h"
#include "app.h"

extern uint32_t _estack;

void Boot_Reset(void);

/* Cortex-M0 cannot move the vector table: jump through the one at APP_BASE. */
__attribute__((naked)) void Boot_Forward(void)
{
    __asm volatile(
        ".syntax unified\n\t"
        "mrs r0, ipsr\n\t"          /* number of the exception being served */
        "lsls r0, r0, #2\n\t"
        "movs r1, #4\n\t"
        "lsls r1, r1, #8\n\t"       /* r1 = APP_BASE */
        "ldr r0, [r1, r0]\n\t"
        "bx r0\n\t"
        ".syntax divided\n\t");
}
_Static_assert(APP_BASE == 4u << 8, "Boot_Forward builds APP_BASE by hand");

__attribute__((section(".boot_vectors"), used))
void (*const boot_vectors[36])(void) = {
    (void (*)(void))&_estack, Boot_Reset, [2 ... 35] = Boot_Forward,
};

static uint32_t crc_of(uint32_t addr, uint32_t len)
{
    const volatile uint8_t *p = (const volatile uint8_t *)addr;
    uint32_t c = 0xFFFFFFFFu;
    int k;

    while (len--) {
        c ^= *p++;
        for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

static void flash_command(uint32_t addr, uint32_t data, uint8_t cmd)
{
    R32_FLASH_ADDR = addr;
    R32_FLASH_DATA = data;
    R8_FLASH_PROTECT = RB_ROM_WE_MUST_10 | RB_ROM_CODE_WE;
    R8_FLASH_COMMAND = cmd;
    (void)R16_FLASH_STATUS;
    R8_FLASH_PROTECT = RB_ROM_WE_MUST_10;
}

/* internal 32 MHz clock, and no flash writing while the supply is low */
static void prepare(void)
{
    volatile int wait;

    R8_SAFE_ACCESS_SIG = SAFE_ACCESS_SIG1;
    R8_SAFE_ACCESS_SIG = SAFE_ACCESS_SIG2;
    R16_CLK_SYS_CFG = (2 << 6) | 0x08;
    R8_SAFE_ACCESS_SIG = 0;
    R8_SAFE_ACCESS_SIG = SAFE_ACCESS_SIG1;
    R8_SAFE_ACCESS_SIG = SAFE_ACCESS_SIG2;
    R8_BAT_DET_CFG = 1;
    R8_BAT_DET_CTRL = RB_BAT_DET_EN;
    R8_SAFE_ACCESS_SIG = 0;
    for (wait = 0; wait < 1000; wait++)
        ;
    while (R8_BAT_STATUS & 0x03)
        ;
}

static void restart(void)
{
    R8_SAFE_ACCESS_SIG = SAFE_ACCESS_SIG1;
    R8_SAFE_ACCESS_SIG = SAFE_ACCESS_SIG2;
    R8_RST_WDOG_CTRL |= RB_SOFTWARE_RESET;
    for (;;)
        ;
}

static void install(uint32_t len, uint32_t crc)
{
    uint32_t a;

    if (crc_of(STAGE_ADDR, len) != crc)
        return;                         /* never copy a damaged file */
    prepare();
    if (crc_of(APP_BASE, len) != crc) {
        for (a = 0; a < len; a += 4) {
            if (!(a & 511))
                flash_command(APP_BASE + a, 0, ROM_CMD_ERASE);
            flash_command(APP_BASE + a, *(const volatile uint32_t *)(STAGE_ADDR + a), ROM_CMD_PROG);
        }
        if (crc_of(APP_BASE, len) != crc)
            restart();                  /* the record is still there: again */
    }
    flash_command(RECORD_ADDR, 0, ROM_CMD_ERASE);
}

void Boot_Reset(void)
{
    const volatile struct fw_record *r = (const volatile struct fw_record *)RECORD_ADDR;
    const volatile uint32_t *app = (const volatile uint32_t *)APP_BASE;
    uint32_t len = r->len, crc = r->crc;

    if (r->magic == RECORD_MAGIC && r->check == ~(len ^ crc) && len >= 1024 && len <= APP_MAX)
        install(len, crc);

    if (app[0] == (uint32_t)&_estack && (app[1] & 1) && app[1] > APP_BASE && app[1] < APP_BASE + APP_MAX)
        __asm volatile("msr msp, %0\n\tbx %1" :: "r"(app[0]), "r"(app[1]));
    for (;;)                            /* nothing to run: the serial programmer still works */
        ;
}
