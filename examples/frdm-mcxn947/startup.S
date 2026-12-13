.syntax unified
.cpu cortex-m33
.thumb

.section .vectors,"a",%progbits
.word __stack_top
.word Reset_Handler
.rept 14
.word Default_Handler
.endr

.section .text.Reset_Handler,"ax",%progbits
.global Reset_Handler
.thumb_func
Reset_Handler:
    cpsid i
    ldr r0, =__stack_top
    msr msp, r0
    ldr r0, =__bss_start
    ldr r1, =__bss_end
    movs r2, #0
clear:
    cmp r0, r1
    bhs ready
    str r2, [r0], #4
    b clear
ready:
    ldr r0, =alloy_status
    bl firmware
.global finished
finished:
    b finished

.thumb_func
Default_Handler:
    b Default_Handler
