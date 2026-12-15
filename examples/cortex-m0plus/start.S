// Startup for a Cortex-M0+ with the memory of m0plus.ld. It sets up the
// variables of the program and calls `firmware`.
.syntax unified
.cpu cortex-m0plus
.thumb

.section .vectors,"a",%progbits
.word __stack_top
.word Reset_Handler
// NMI to PendSV. Unused slots are reserved by the architecture.
.rept 13
.word Default_Handler
.endr
// SysTick and the 32 external lines that ARMv6-M allows. Each #interrupt(n)
// defines a strong alloy.handler.n, and the remaining slots use
// Default_Handler.
.altmacro
.macro handler_slot n
.weak alloy.handler.\n
.thumb_set alloy.handler.\n, Default_Handler
.word alloy.handler.\n
.endm
.set slot, 15
.rept 33
handler_slot %slot
.set slot, slot + 1
.endr
.noaltmacro

.section .text.Reset_Handler,"ax",%progbits
.global Reset_Handler
.type Reset_Handler, %function
.thumb_func
Reset_Handler:
    // Copy the initial values of variables from flash.
    ldr r0, =__data_start
    ldr r1, =__data_end
    ldr r2, =__data_load
1:  cmp r0, r1
    bhs 2f
    ldr r3, [r2]
    str r3, [r0]
    adds r0, #4
    adds r2, #4
    b 1b
    // Clear the others.
2:  ldr r0, =__bss_start
    ldr r1, =__bss_end
    movs r2, #0
3:  cmp r0, r1
    bhs 4f
    str r2, [r0]
    adds r0, #4
    b 3b
4:  bl firmware
5:  wfi
    b 5b
.size Reset_Handler, . - Reset_Handler

.section .text.Default_Handler,"ax",%progbits
.global Default_Handler
.type Default_Handler, %function
.thumb_func
Default_Handler:
    b Default_Handler
.size Default_Handler, . - Default_Handler

.section .text.enable_interrupts,"ax",%progbits
.global enable_interrupts
.type enable_interrupts, %function
.thumb_func
enable_interrupts:
    cpsie i
    bx lr
.size enable_interrupts, . - enable_interrupts

.section .text.wait_interrupt,"ax",%progbits
.global wait_interrupt
.type wait_interrupt, %function
.thumb_func
wait_interrupt:
    wfi
    bx lr
.size wait_interrupt, . - wait_interrupt
