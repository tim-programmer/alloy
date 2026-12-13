/* Debugger-loaded image for core 0. Use 32 KiB of the secure SRAM alias. */
ENTRY(Reset_Handler)
MEMORY { SRAM (rwx) : ORIGIN = 0x30000000, LENGTH = 32K }
__stack_top = ORIGIN(SRAM) + LENGTH(SRAM);
SECTIONS {
    .vectors : { KEEP(*(.vectors)) } > SRAM
    /* This startup file has no interrupt slots. Use blink_start.S for those. */
    .unexpected : { KEEP(*(.alloy.vector.*)) } > SRAM
    ASSERT(SIZEOF(.unexpected) == 0, "startup.S does not support interrupts")
    .text : { *(.text*) *(.rodata*) } > SRAM
    .ARM.exidx : { *(.ARM.exidx*) } > SRAM
    .data : { *(.data*) } > SRAM
    .bss (NOLOAD) : ALIGN(4) {
        __bss_start = .;
        *(.bss*) *(COMMON)
        . = ALIGN(4);
        alloy_status = .;
        . += 4;
        __bss_end = .;
    } > SRAM
    ASSERT(__bss_end <= __stack_top - 4096, "insufficient stack space")
}
