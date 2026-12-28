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
        features_poll();
        net_poll();
        web_poll();
        if (cfg.unifi)
            unifi_poll();
    }
}
