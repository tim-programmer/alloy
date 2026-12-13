ENTRY(Reset_Handler)
MEMORY { SRAM (rwx) : ORIGIN = 0x30000000, LENGTH = 32K }
__stack_top = ORIGIN(SRAM) + LENGTH(SRAM);
SECTIONS {
    .vectors : {
        __vectors = .;
        KEEP(*(.vectors))
        __systick = .;
        KEEP(*(.alloy.vector.15))
        KEEP(*(.external_vectors))
    } > SRAM
    ASSERT(__systick == __vectors + 60, "incorrect SysTick slot")
    ASSERT(SIZEOF(.vectors) == 172 * 4, "missing or duplicate vector")
    .unexpected : { KEEP(*(.alloy.vector.*)) } > SRAM
    ASSERT(SIZEOF(.unexpected) == 0, "unmapped interrupt vector")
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
