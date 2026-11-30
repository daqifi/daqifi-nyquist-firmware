/* Host stub: FreeRTOS tick type only. */
#ifndef STUB_FREERTOS_H
#define STUB_FREERTOS_H
#include <stdint.h>
typedef uint32_t TickType_t;
#define pdTICKS_TO_MS(t) ((uint32_t)(t))
#endif
