/* Vector table and C runtime start for the CH579 (Cortex-M0). */
#include "CH57x_common.h"

extern uint32_t _estack, _sidata, _sdata, _edata, _sbss, _ebss;
int main(void);

void Reset_Handler(void);
void Default_Handler(void) { for (;;) ; }
void HardFault_Handler(void);

#define WEAK __attribute__((weak, alias("Default_Handler")))
void NMI_Handler(void) WEAK;
void SVC_Handler(void) WEAK;
void PendSV_Handler(void) WEAK;
void SysTick_Handler(void) WEAK;
void ETH_IRQHandler(void) WEAK;
void UART1_IRQHandler(void) WEAK;
void UART3_IRQHandler(void) WEAK;

__attribute__((section(".isr_vector"), used))
void (*const vectors[])(void) = {
    (void (*)(void))&_estack, Reset_Handler, NMI_Handler, HardFault_Handler,
    0, 0, 0, 0, 0, 0, 0, SVC_Handler, 0, 0, PendSV_Handler, SysTick_Handler,
    /* TMR0, GPIO, SLAVE, SPI0, BB, LLE, USB, ETH, TMR1, TMR2, UART0, UART1 */
    Default_Handler, Default_Handler, Default_Handler, Default_Handler, Default_Handler, Default_Handler,
    Default_Handler, ETH_IRQHandler, Default_Handler, Default_Handler, Default_Handler, UART1_IRQHandler,
    /* RTC, ADC, SPI1, LED, TMR3, UART2, UART3, WDT */
    Default_Handler, Default_Handler, Default_Handler, Default_Handler, Default_Handler, Default_Handler,
    UART3_IRQHandler, Default_Handler,
};

void Reset_Handler(void)
{
    uint32_t *s = &_sidata, *d;

    for (d = &_sdata; d < &_edata;)
        *d++ = *s++;
    for (d = &_sbss; d < &_ebss;)
        *d++ = 0;
    main();
    for (;;) ;
}

/* A fault restarts the switch management only: forwarding and PoE go on. */
void HardFault_Handler(void)
{
    SYS_ResetExecute();
    for (;;) ;
}
