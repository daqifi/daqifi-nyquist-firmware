/* Host stub: the SD driver's CRC-state getter, faked in the test. */
#ifndef STUB_DRV_SDSPI_H
#define STUB_DRV_SDSPI_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
typedef uintptr_t SYS_MODULE_OBJ;
#define DRV_SDSPI_INDEX_0 0
void DRV_SDSPI_GetCrcStats(SYS_MODULE_OBJ object, bool *crcEnabled, uint32_t *resyncs);
#endif
