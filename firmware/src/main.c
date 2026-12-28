/*
 * GPS208 V6 management firmware for the CH579.
 * The switch chips and the PoE controller work without it, so the firmware
 * changes nothing until asked to (or until a saved setting says so).
 */
#include "CH57x_common.h"
#include "eth_driver.h"
#include "app.h"

volatile uint32_t ms_now;

void SysTick_Handler(void)
{
    ms_now++;
    if (!(ms_now % WCHNETTIMERPERIOD))
        WCHNET_TimeIsr(WCHNETTIMERPERIOD);
}

void delay_us(uint32_t us)
{
    mDelayuS((UINT16)us);
}

void sys_reboot(void)
{
    mDelaymS(50);
    SYS_ResetExecute();
    for (;;) ;
}

static void clock_init(void)
{
    /* No 32 MHz crystal on this board: internal oscillator, PLL on for the
     * Ethernet transceiver. */
    HClk32M_Select(Clk32M_HSI);
    PWR_UnitModCfg(ENABLE, UNIT_SYS_PLL | UNIT_ETH_PHY);
    /* PA10/PA11 go to a switch chip: the 32 kHz crystal oscillator must stay
     * off. Plain register writes: the vendor function waits for a clock edge. */
    R8_SAFE_ACCESS_SIG = SAFE_ACCESS_SIG1;
    R8_SAFE_ACCESS_SIG = SAFE_ACCESS_SIG2;
    R8_CK32K_CONFIG = (R8_CK32K_CONFIG & ~(RB_CLK_OSC32K_XT | RB_CLK_XT32K_PON)) | RB_CLK_INT32K_PON;
    R8_SAFE_ACCESS_SIG = 0;
    mDelaymS(3);
    SetSysClock(CLK_SOURCE_HSI_32MHz);
}

#ifdef DIAG
/* bring-up only (DIAG=1 python build.py): what crosses the network, on the serial
 * port without signing in */
static void diag(void)
{
    extern volatile uint32_t eth_stat[5];
    extern uint32_t sw_mib(int c, int port, int idx);
    static uint32_t last;

    if (ms_now - last < 5000 || ms_now > 180000)
        return;
    last = ms_now;
    log_printf("diag %lu eth rx %lu bad %lu(%02lx) tx %lu err %lu", ms_now / 1000,
               eth_stat[0], eth_stat[1], eth_stat[2], eth_stat[3], eth_stat[4]);
    log_printf(" | mcu %lu/%lu link %lu/%lu %lu/%lu up %lu/%lu\r\n",
               sw_mib(0, 7, 0), sw_mib(0, 7, 28), sw_mib(0, 6, 0), sw_mib(0, 6, 28),
               sw_mib(1, 6, 0), sw_mib(1, 6, 28), sw_mib(1, 3, 0), sw_mib(1, 3, 28));
}
#endif

int main(void)
{
    clock_init();
    console_init();
    log_printf("\r\n\r\nGPS208 firmware %s\r\n", FW_VERSION);
    config_load();
    SysTick_Config(FREQ_SYS / 1000);
    poe_init();
    sw_init();
    net_init();
    if (cfg.unifi)
        unifi_start();
    console_start();

    for (;;) {
        console_poll();
        poe_poll();
        sw_poll();
#ifdef DIAG
        diag();
#endif
        features_poll();
        net_poll();
        web_poll();
        if (cfg.unifi)
            unifi_poll();
    }
}
