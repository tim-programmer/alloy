ENTRY(Reset_Handler)
/* Core 0, plain internal flash boot. Use the SDK secure aliases. */
MEMORY {
    FLASH (rx) : ORIGIN = 0x10000000, LENGTH = 128K
    SRAM (rw) : ORIGIN = 0x30000000, LENGTH = 32K
}
__stack_top = ORIGIN(SRAM) + LENGTH(SRAM);
SECTIONS {
    .vectors : {
        __vectors = .;
        KEEP(*(.vectors))
    } > FLASH
    ASSERT(SIZEOF(.vectors) == 172 * 4, "incorrect vector table size")
    /* The chip ends at vector 171. The table covers everything below that. */
    .unexpected : {
        KEEP(*(.alloy.vector.17[2-9] .alloy.vector.1[89]? .alloy.vector.2??))
    } > FLASH
    ASSERT(SIZEOF(.unexpected) == 0, "interrupt vector beyond MCXN947 table")
    .text ORIGIN(FLASH) + 0x400 : { *(.text*) *(.rodata*) } > FLASH
    .ARM.exidx : { *(.ARM.exidx*) } > FLASH
    .data : ALIGN(4) {
        __data_start = .;
        *(.data*)
        . = ALIGN(4);
        __data_end = .;
    } > SRAM AT> FLASH
    __data_load = LOADADDR(.data);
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
