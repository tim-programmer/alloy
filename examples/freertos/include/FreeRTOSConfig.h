// FreeRTOS for core 0 of the MCXN947, which runs in secure state after a reset.
#pragma once

#define configCPU_CLOCK_HZ 12000000
#define configTICK_RATE_HZ 1000
#define configTICK_TYPE_WIDTH_IN_BITS TICK_TYPE_WIDTH_32_BITS
#define configUSE_PREEMPTION 1
#define configMAX_PRIORITIES 4
#define configMINIMAL_STACK_SIZE 128

// The chip has three priority bits. Handlers at priority 0 are never delayed
// by the kernel and must not call it.
#define configMAX_SYSCALL_INTERRUPT_PRIORITY 0x20

#define configRUN_FREERTOS_SECURE_ONLY 1
#define configENABLE_TRUSTZONE 0
#define configENABLE_MPU 0
// Alloy passes floating-point numbers in integer registers, and the compiler
// does not use the unit at all.
#define configENABLE_FPU 0
#define configENABLE_MVE 0
// The tick comes through an Alloy handler, see measure.alloy.
#define configCHECK_HANDLER_INSTALLATION 0

// All memory is reserved when linking, so there is no heap.
#define configSUPPORT_STATIC_ALLOCATION 1
#define configSUPPORT_DYNAMIC_ALLOCATION 0
#define configKERNEL_PROVIDED_STATIC_MEMORY 1
#define configUSE_TIMERS 0
#define configUSE_IDLE_HOOK 0
#define configUSE_TICK_HOOK 0

#define INCLUDE_vTaskDelay 1

// Ends in the fault handler. A test on the board reports where.
#define configASSERT(x) ((x) ? (void)0 : __builtin_trap())
