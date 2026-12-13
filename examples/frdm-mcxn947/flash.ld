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
        __systick = .;
        KEEP(*(.alloy.vector.15))
        KEEP(*(.external_vectors))
    } > FLASH
    ASSERT(__systick == __vectors + 60, "incorrect SysTick slot")
    ASSERT(SIZEOF(.vectors) == 172 * 4, "missing or duplicate vector")
    .unexpected : { KEEP(*(.alloy.vector.*)) } > FLASH
    ASSERT(SIZEOF(.unexpected) == 0, "unmapped interrupt vector")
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
