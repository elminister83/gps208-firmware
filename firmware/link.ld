/* CH579: 250 KiB code flash, 32 KiB SRAM. The first KiB is the recovery program
 * (src/boot.c), the program follows up to 0x1EE00; an update is received above
 * it (src/update.c). From 0x3D800 up: the update record, the password, the UniFi
 * data and the settings (src/app.h, src/config.c, unifi/uf_store.h). */
ENTRY(Boot_Reset)

MEMORY
{
  BOOT  (rx)  : ORIGIN = 0x00000000, LENGTH = 0x400
  FLASH (rx)  : ORIGIN = 0x00000400, LENGTH = 0x1EA00      /* APP_BASE, APP_MAX */
  RAM   (rwx) : ORIGIN = 0x20000000, LENGTH = 0x8000
}

_estack = ORIGIN(RAM) + LENGTH(RAM);
_Min_Stack_Size = 0x600;

SECTIONS
{
  .boot : { KEEP(*boot.o(.boot_vectors)) *boot.o(.text* .rodata* .data* .bss*) } > BOOT
  .isr_vector : { KEEP(*(.isr_vector)) KEEP(*(.fwid)) } > FLASH
  .text : { . = ALIGN(4); *(.text*) *(.rodata*) . = ALIGN(4); } > FLASH
  .ARM.exidx : { *(.ARM.exidx*) } > FLASH
  _sidata = LOADADDR(.data);
  .data : { . = ALIGN(4); _sdata = .; *(.data*) . = ALIGN(4); _edata = .; } > RAM AT > FLASH
  .bss (NOLOAD) : { . = ALIGN(4); _sbss = .; *(.bss*) *(COMMON) . = ALIGN(4); _ebss = .; end = .; _end = .; } > RAM
  ASSERT(_ebss + _Min_Stack_Size <= _estack, "RAM overflow: no room for the stack")
}
