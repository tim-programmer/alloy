// The parts of FreeRTOS that the Alloy tasks use. #c_import reads this file,
// which accepts numbers, pointers and function pointers but no macros or
// structures.
#include <stdbool.h>
#include <stdint.h>

// Creates a task from static memory. There is room for four.
bool rtos_task(void (*run)(void *argument), uint32_t priority);
// Runs the tasks. Returns only if that fails.
void rtos_run(void);
void rtos_delay(uint32_t milliseconds);
// Ticks of the kernel so far, one per millisecond.
uint32_t rtos_ticks(void);
// Each waits for at most the given time.
bool counts_send(uint32_t count, uint32_t milliseconds);
bool counts_receive(uint32_t *count, uint32_t milliseconds);
// The tick interrupt of the kernel. The name belongs to FreeRTOS.
void SysTick_Handler(void);
