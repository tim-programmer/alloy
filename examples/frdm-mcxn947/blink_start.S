.syntax unified
.cpu cortex-m33
.thumb

.section .vectors,"a",%progbits
.word __stack_top
.word Reset_Handler
#ifdef ALLOY_FLASH_BOOT
.rept 6
.word Default_Handler
.endr
// Reserved entries in a plain unsigned MCXN947 image.
.word 0, 0, 0
.word SVC_Handler, Default_Handler, 0, PendSV_Handler
#else
.rept 9
.word Default_Handler
.endr
.word SVC_Handler, Default_Handler, Default_Handler, PendSV_Handler
#endif
// C can define these two. An RTOS switches tasks in them.
.weak SVC_Handler
.thumb_set SVC_Handler, Default_Handler
.weak PendSV_Handler
.thumb_set PendSV_Handler, Default_Handler
// SysTick and the 156 external lines. Each #interrupt(n) defines a strong
// alloy.handler.n, and the remaining slots use Default_Handler.
.altmacro
.macro handler_slot n
.weak alloy.handler.\n
.thumb_set alloy.handler.\n, Default_Handler
.word alloy.handler.\n
.endm
.set slot, 15
.rept 157
handler_slot %slot
.set slot, slot + 1
.endr
.noaltmacro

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
#ifdef ALLOY_FLASH_BOOT
    // Copy the aligned data image before calling any Alloy code.
    ldr r0, =__data_load
    ldr r1, =__data_start
    ldr r3, =__data_end
3:
    cmp r1, r3
    bhs 4f
    ldr r12, [r0], #4
    str r12, [r1], #4
    b 3b
4:
#endif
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
    // BASEPRI would also hide the interrupt from wfi, so a critical section
    // with --basepri changes to PRIMASK for the wait.
    mrs r0, primask
    mrs r1, basepri
    cpsid i
    movs r2, #0
    msr basepri, r2
    wfi
    msr basepri, r1
    msr primask, r0
    isb
    bx lr

// Give a buffer to the DMA controller. Passing its address out of Alloy also
// makes the compiler assume that later foreign calls may change the buffer.
.section .text.dma_address,"ax",%progbits
.global dma_address
.thumb_func
dma_address:
    bx lr

.section .text.memory_barrier,"ax",%progbits
.global memory_barrier
.thumb_func
memory_barrier:
    dsb
    bx lr
