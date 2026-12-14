// The parts of FreeRTOS that the Alloy tasks use. #c_import reads this file,
// which accepts numbers and pointers but no macros or structures.
#include <stdbool.h>
#include <stdint.h>

// Creates both tasks and runs them. Returns only if that fails.
void rtos_start(void);
void rtos_delay(uint32_t milliseconds);
// Each waits for at most the given time.
bool counts_send(uint32_t count, uint32_t milliseconds);
bool counts_receive(uint32_t *count, uint32_t milliseconds);
// The tick interrupt of the kernel. The name belongs to FreeRTOS.
void SysTick_Handler(void);
