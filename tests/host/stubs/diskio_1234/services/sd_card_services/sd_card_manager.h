/* Host stub: the write-metrics hook disk_write calls once per call. */
#ifndef STUB_SD_CARD_MANAGER_H
#define STUB_SD_CARD_MANAGER_H
#include <stdint.h>
#include <stdbool.h>
void sd_card_manager_TrackWrite(uint32_t sectors, bool ok, uint32_t ms, bool alignedCopy);
#endif
