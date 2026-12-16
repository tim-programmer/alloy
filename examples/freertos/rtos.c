// Task and queue memory for the kernel, which Alloy cannot reserve with the
// sizes of FreeRTOS. Functions that are macros need a wrapper as well.
#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"

#include "rtos.h"

#define TASKS 4
#define STACK_WORDS 512
static StaticTask_t tasks[TASKS];
static StackType_t stacks[TASKS][STACK_WORDS];
static unsigned created;
static StaticQueue_t queue;
static uint8_t storage[4 * sizeof(uint32_t)];
static QueueHandle_t counts;

bool rtos_task(void (*run)(void *argument), uint32_t priority) {
  if (created == TASKS || priority >= configMAX_PRIORITIES)
    return false;
  xTaskCreateStatic(run, "alloy", STACK_WORDS, NULL, priority, stacks[created],
                    &tasks[created]);
  ++created;
  return true;
}
void rtos_run(void) {
  counts = xQueueCreateStatic(4, sizeof(uint32_t), storage, &queue);
  vTaskStartScheduler();
}
void rtos_delay(uint32_t milliseconds) {
  vTaskDelay(pdMS_TO_TICKS(milliseconds));
}
uint32_t rtos_ticks(void) { return xTaskGetTickCount(); }
bool counts_send(uint32_t count, uint32_t milliseconds) {
  return xQueueSend(counts, &count, pdMS_TO_TICKS(milliseconds)) == pdTRUE;
}
bool counts_receive(uint32_t *count, uint32_t milliseconds) {
  return xQueueReceive(counts, count, pdMS_TO_TICKS(milliseconds)) == pdTRUE;
}
