#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Unified Streaming Memory Pool
 *
 * A static BSS array that holds ALL streaming-related memory:
 * USB circular buffer, WiFi circular buffer, sample pool array,
 * and sample free-list array.  Partitioned at each stream start
 * based on active interfaces — no malloc, no fragmentation.
 *
 * Layout after partition:
 *   [USB circular | WiFi circular | encoder buf | SD circular | <align> | samplePool[] | nextFree[]]
 *
 * Boot:   StreamingBufferPool_Init() sets default partition.
 * Start:  StreamingBufferPool_Partition() re-carves all regions.
 * Run:    Each module uses its region via external pointers.
 *
 * RAM budget: PIC32MZ has 512KB. This pool (194KB) + FreeRTOS heap (75KB)
 * + coherent pool (92KB) + WiFi SPI (32KB) + BSS/data (~30KB) + ISR stack (8KB) = ~431KB.
 */

/** Minimum buffer sizes (from module constraints) */
#define STREAMING_USB_MIN           2048   /* Min for SCPI responses when not streaming */
/* USB circular floor when USB is the ACTIVE streaming interface — the setter
 * floor and the CONF:CAP-advertised usb.min. The overcommit fallback uses this
 * (not STREAMING_USB_MIN) so a degraded partition can't drop active USB below
 * the advertised minimum (#549). Must equal USBCDC_WBUFFER_SIZE; a
 * _Static_assert in streaming.c ties the two so they can't drift. */
#define STREAMING_USB_ACTIVE_MIN    4096
#define STREAMING_WIFI_MIN          1400   /* SOCKET_BUFFER_MAX_LENGTH (one TCP packet) */
#define ENCODER_BUFFER_MIN          1024   /* Must fit at least one encoded sample set */
#define ENCODER_BUFFER_DEFAULT      8192   /* Optimal for USB; SD benefits from 16384 */
/* #703: the SD *read* path (SD:GET) reads into this SAME circular buffer and
 * bails (maxRead==0) if it is below one read-alignment unit (SD_READ_ALIGNMENT_SIZE
 * = 4096). So this floor is NOT "unused when inactive" — a non-SD stream shrinks
 * the SD circular to it, and SD:GET afterwards depends on it being >= 4096. At 512
 * every SD:GET after any non-SD stream silently failed until reboot. Keep >= 4096;
 * a _Static_assert in sd_card_manager.c cross-ties this to SD_READ_ALIGNMENT_SIZE. */
#define STREAMING_SD_CIRCULAR_MIN   4096   /* Min SD circular; also the SD:GET read floor (#703) */
/* #1631: ceiling for the SD circular ring, both for the SD-only auto layout
 * (which gives the ring the pool memory the sample queue cannot use) and for
 * SYSTem:MEMory:SD:BUFfer. 128 KB rides out ~0.9 s of card stall at 144 KB/s. */
#define STREAMING_SD_CIRCULAR_MAX   (128U * 1024U)
/* #1631/#113: the card pause, in ms, that the SD-only auto ring is designed
 * to ride out at every SD cap. Not read by the firmware: it is the stated
 * target that tests/host/test_1279_sd_idle_buffer_restore.c checks every
 * SD-only cap against (16-channel CSV is a recorded shortfall there), and the
 * bound #113 designs to. One constant, so the two cannot drift apart. */
#define STREAMING_SD_DESIGN_PAUSE_MS 250U

/** Active-interface defaults used by Streaming_ComputeAutoBuffers */
#define STREAMING_USB_DEFAULT       (64U * 1024U)  /* USB circular when active */
/* WiFi circular when WiFi is the active interface, and since #1714 its FLOOR:
 * auto-balance gives the ring whatever the pool has left after the other rings
 * and the queue's boot-depth slots (Streaming_RemainderRingSize), and this size
 * only when nothing is left over (15-16 channels).  WiFi is always
 * single-interface — the StreamingInterface enum has no USB+WiFi or
 * WiFi+SD value, and the SCPIInterface.c runtime guard refuses WiFi
 * while SD logging is active due to the SPI bus conflict.  So
 * auto-balance has nothing to choose between: hasWifi -> WIFI_ONLY
 * else MIN.
 *
 * Sized to claim the ~118 KB of streaming pool that previously sat
 * unused in WiFi-only sessions (old fixed 32 KB WiFi circular carved
 * only ~76 KB total with the boot-default sample pool of 1100
 * elements; the rest was unused).  Issue #497.
 *
 * Tradeoff (Qodo PR #501 pass 2): when SamplePoolCount is auto (0),
 * Partition() sets the pool depth from remaining pool bytes — so
 * bumping this constant shrinks the auto-sized sample pool and
 * indirectly shrinks the FreeRTOS heap used by AInSample's queue.
 * MAX_AIN_SAMPLE_COUNT is 10000 (not 1100 — that's the DEFAULT).
 * Acceptable because SamplePoolMaxUsed on actual workloads stays
 * ≤16 (per #497 evidence), so the post-shrink pool still has 100×
 * headroom. */
#define STREAMING_WIFI_WIFI_ONLY    (96U * 1024U)

/**
 * Initialize the pool and set default partition.
 * Call once at boot before USB/WiFi/sample pool init.
 *
 * @param defaultUsbSize   Initial USB buffer size
 * @param defaultWifiSize  Initial WiFi buffer size
 * @param defaultSampleCount Initial sample pool depth
 * @return true (always succeeds — static memory)
 */
bool StreamingBufferPool_Init(uint32_t defaultUsbSize, uint32_t defaultWifiSize,
                              uint32_t defaultEncoderSize, uint32_t defaultSdCircularSize,
                              uint32_t defaultSampleCount);

/**
 * Re-partition the pool.  All regions are reset (empty).
 * Must only be called when streaming is stopped.
 *
 * @param usbSize          Desired USB circular buffer size (clamped to min/available)
 * @param wifiSize         Desired WiFi circular buffer size (clamped to min/available)
 * @param encoderSize      Desired encoder buffer size
 * @param sdCircularSize   Desired SD circular buffer size
 * @param sampleCount      Desired sample pool depth (0 = maximize with remaining space)
 * @param sampleElementSize Bytes per sample element (from AInSampleList_ElementSize).
 *                          0 = use max (16-channel) element size.
 */
void StreamingBufferPool_Partition(uint32_t usbSize, uint32_t wifiSize,
                                   uint32_t encoderSize, uint32_t sdCircularSize,
                                   uint32_t sampleCount,
                                   size_t sampleElementSize);

/** Get current USB buffer region */
void StreamingBufferPool_GetUsb(uint8_t** buf, uint32_t* size);

/** Get current WiFi buffer region */
void StreamingBufferPool_GetWifi(uint8_t** buf, uint32_t* size);

/** Get current encoder buffer region */
void StreamingBufferPool_GetEncoder(uint8_t** buf, uint32_t* size);

/** Get current SD circular buffer region */
void StreamingBufferPool_GetSdCircular(uint8_t** buf, uint32_t* size);

/** Get current sample pool region, its free list and queue storage (#1727),
 *  count, and per-element size */
void StreamingBufferPool_GetSamplePool(void** poolBuf, int16_t** nextFreeBuf,
                                        uint16_t** queueBuf, /* AInSampleQueueItem_t */
                                        uint32_t* count, size_t* elementSize);

/** Query total pool size */
uint32_t StreamingBufferPool_TotalSize(void);
/** Query current USB partition size */
uint32_t StreamingBufferPool_UsbSize(void);
/** Query current WiFi partition size */
uint32_t StreamingBufferPool_WifiSize(void);
/** Query current encoder buffer size */
uint32_t StreamingBufferPool_EncoderSize(void);
/** Query current SD circular buffer size */
uint32_t StreamingBufferPool_SdCircularSize(void);
/** Query current sample pool count */
uint32_t StreamingBufferPool_SampleCount(void);

#ifdef __cplusplus
}
#endif
