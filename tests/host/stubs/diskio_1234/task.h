/* Host stub: the tick getter and vTaskDelay, faked in the test. */
#ifndef STUB_TASK_H
#define STUB_TASK_H
#include "FreeRTOS.h"
TickType_t xTaskGetTickCount(void);
void vTaskDelay(TickType_t ticks);
#endif
