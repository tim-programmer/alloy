ENTRY(Reset_Handler)
MEMORY { SRAM (rwx) : ORIGIN = 0x30000000, LENGTH = 32K }
__stack_top = ORIGIN(SRAM) + LENGTH(SRAM);
SECTIONS {
    .vectors : {
        __vectors = .;
        KEEP(*(.vectors))
    } > SRAM
    ASSERT(SIZEOF(.vectors) == 172 * 4, "incorrect vector table size")
    /* The chip ends at vector 171. The table covers everything below that. */
    .unexpected : {
        KEEP(*(.alloy.vector.17[2-9] .alloy.vector.1[89]? .alloy.vector.2??))
    } > SRAM
    ASSERT(SIZEOF(.unexpected) == 0, "interrupt vector beyond MCXN947 table")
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
