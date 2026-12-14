// Alloy has no function pointers, so C creates the tasks. FreeRTOS functions
// that are macros need a wrapper as well.
#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"

#include "rtos.h"

// Written in Alloy.
void measure_task(void *argument);
void display_task(void *argument);

#define STACK_WORDS 512
static StaticTask_t measure, display;
static StackType_t measure_stack[STACK_WORDS], display_stack[STACK_WORDS];
static StaticQueue_t queue;
static uint8_t storage[4 * sizeof(uint32_t)];
static QueueHandle_t counts;

void rtos_start(void) {
  counts = xQueueCreateStatic(4, sizeof(uint32_t), storage, &queue);
  xTaskCreateStatic(measure_task, "measure", STACK_WORDS, NULL, 1,
                    measure_stack, &measure);
  xTaskCreateStatic(display_task, "display", STACK_WORDS, NULL, 2,
                    display_stack, &display);
  vTaskStartScheduler();
}
void rtos_delay(uint32_t milliseconds) {
  vTaskDelay(pdMS_TO_TICKS(milliseconds));
}
bool counts_send(uint32_t count, uint32_t milliseconds) {
  return xQueueSend(counts, &count, pdMS_TO_TICKS(milliseconds)) == pdTRUE;
}
bool counts_receive(uint32_t *count, uint32_t milliseconds) {
  return xQueueReceive(counts, count, pdMS_TO_TICKS(milliseconds)) == pdTRUE;
}
