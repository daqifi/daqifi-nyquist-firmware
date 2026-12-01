#ifndef SDSPI_1217_FREERTOS_H
#define SDSPI_1217_FREERTOS_H
/* #1234: the tick type and conversions drv_sdspi.c uses for its busy-period
 * bus release. The tick is the test's pass clock (1 ms), see xTaskGetTickCount
 * and vTaskDelay in test_1217_abandoned_write.c. */
#include <stdint.h>
typedef uint32_t TickType_t;
#define portTICK_PERIOD_MS ((TickType_t)1U)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#endif
