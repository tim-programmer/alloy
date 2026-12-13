.syntax unified
.cpu cortex-m33
.thumb

.section .vectors,"a",%progbits
.word __stack_top
.word Reset_Handler
.rept 13
.word Default_Handler
.endr
// The linker inserts the compiler-generated SysTick vector here.
.section .external_vectors,"a",%progbits
.rept 156
.word Default_Handler
.endr

.section .text.Reset_Handler,"ax",%progbits
.global Reset_Handler
.thumb_func
Reset_Handler:
    cpsid i
    ldr r0, =__stack_top
    msr msp, r0
    movs r2, #0
    ldr r0, =0xe000e010
    str r2, [r0]             // stop SysTick
    ldr r0, =0xe000ed04
    ldr r1, =0x02000000
    str r1, [r0]             // clear pending SysTick
    ldr r0, =0xe000ed08
    ldr r1, =__vectors
    str r1, [r0]
    dsb
    isb
    ldr r0, =__bss_start
    ldr r1, =__bss_end
1:
    cmp r0, r1
    bhs 2f
    str r2, [r0], #4
    b 1b
2:
    ldr r0, =alloy_status
    bl firmware
.global stopped
stopped:
    cpsid i
    b stopped

.thumb_func
Default_Handler:
    b Default_Handler

.global enable_interrupts
.thumb_func
enable_interrupts:
    dsb
    cpsie i
    isb
    bx lr

.global wait_interrupt
.thumb_func
wait_interrupt:
    wfi
    bx lr
