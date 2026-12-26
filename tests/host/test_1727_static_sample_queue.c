/* #1727: the sample queue's storage is carved in the streaming pool.
 *
 * Compiles the REAL StreamingBufferPool.c (its two firmware includes are
 * stripped by the Makefile), the REAL AInSampleList_SlotBytes and slot-count
 * limits out of AInSample.h, and the REAL index conversions out of
 * AInSample.c. Only the element-size formula and the logger are modelled.
 *
 * Over a sequence of re-partitions (different channel counts, maximize and
 * fixed counts, manual buffer sizes) it asserts, after each one:
 *   - the queue's storage exists, holds exactly the slot count, and is
 *     2-aligned;
 *   - every region (USB, WiFi, encoder, SD ring, slots, free list, queue)
 *     lies inside the pool and is disjoint from every other;
 *   - a maximized partition leaves less than one slot unused, so the slot
 *     cost the partition charges and the bytes GetSamplePool carves agree;
 *   - an index conversion refuses anything outside the current pool.
 * A slot cost that omitted the queue item over-carves a maximized partition,
 * and GetSamplePool then refuses it: the first assertion catches that.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "test_framework.h"

#define LOG_E(...) ((void)0)
#define LOG_I(...) ((void)0)

/* AInSample.h: the 8-byte header the element-size formula assumes (pinned
 * there by a _Static_assert) and the formula itself. */
#define MAX_AIN_PUBLIC_CHANNELS 16
typedef struct {
    uint32_t timestamp;
    uint8_t channelCount;
    uint8_t pad[3];
    uint32_t Values[];
} AInPublicSampleList_t;
_Static_assert(sizeof(AInPublicSampleList_t) == 8u, "header is 8 bytes");
static inline size_t AInSampleList_ElementSize(uint8_t channelCount) {
    return sizeof(AInPublicSampleList_t) + (size_t)channelCount * sizeof(uint32_t);
}

/* Spliced verbatim: the queue item type, SlotBytes and the count limits. */
#include "gen_1727_slot.h"

/* The REAL pool, includes stripped. */
#include "gen_1727_pool.c"

/* The REAL index conversions, over these three statics (AInSample.c's). */
static uint8_t* samplePoolBase = NULL;
static uint32_t poolCapacity = 0;
static size_t poolElementStride = 0;
#include "gen_1727_idx.h"

/* The REAL link-measurement depth cap and its layout enum (fw#1741 r1). */
#include "gen_1727_measure.h"

typedef struct { uintptr_t lo, hi; const char* name; } Region;

static int check_partition(uint32_t usb, uint32_t wifi, uint32_t enc, uint32_t sd,
                           uint32_t count, uint8_t channels, bool maximize)
{
    size_t elem = AInSampleList_ElementSize(channels);
    StreamingBufferPool_Partition(usb, wifi, enc, sd, count, elem);

    void* pool; int16_t* freeList; uint16_t* queue; uint32_t n; size_t es;
    StreamingBufferPool_GetSamplePool(&pool, &freeList, &queue, &n, &es);
    ASSERT_TRUE(pool != NULL && freeList != NULL && queue != NULL);
    if (pool == NULL || freeList == NULL || queue == NULL) {
        return 1;
    }
    ASSERT_EQ(n, StreamingBufferPool_SampleCount());
    ASSERT_EQ(es, elem);
    ASSERT_TRUE(n >= 1u && n <= MAX_AIN_SAMPLE_COUNT);
    ASSERT_EQ(((uintptr_t)queue) & 1u, 0u);

    uint8_t* b; uint32_t s;
    Region r[7];
    StreamingBufferPool_GetUsb(&b, &s);        r[0] = (Region){(uintptr_t)b, (uintptr_t)b + s, "usb"};
    StreamingBufferPool_GetWifi(&b, &s);       r[1] = (Region){(uintptr_t)b, (uintptr_t)b + s, "wifi"};
    StreamingBufferPool_GetEncoder(&b, &s);    r[2] = (Region){(uintptr_t)b, (uintptr_t)b + s, "enc"};
    StreamingBufferPool_GetSdCircular(&b, &s); r[3] = (Region){(uintptr_t)b, (uintptr_t)b + s, "sd"};
    r[4] = (Region){(uintptr_t)pool, (uintptr_t)pool + n * elem, "slots"};
    r[5] = (Region){(uintptr_t)freeList, (uintptr_t)freeList + n * sizeof(int16_t), "free"};
    r[6] = (Region){(uintptr_t)queue, (uintptr_t)queue + n * sizeof(AInSampleQueueItem_t), "queue"};

    uintptr_t lo = (uintptr_t)gPoolStorage, hi = lo + STATIC_POOL_SIZE;
    for (int i = 0; i < 7; i++) {
        ASSERT_TRUE(r[i].lo >= lo && r[i].hi <= hi);
        for (int j = i + 1; j < 7; j++) {
            bool disjoint = r[i].hi <= r[j].lo || r[j].hi <= r[i].lo;
            if (!disjoint) {
                printf("    overlap: %s and %s\n", r[i].name, r[j].name);
            }
            ASSERT_TRUE(disjoint);
        }
    }
    if (maximize && n < MAX_AIN_SAMPLE_COUNT) {
        /* The slot cost and the carve agree: less than one slot (plus the
         * sample start's 4-byte alignment) is left unused. */
        ASSERT_TRUE(hi - r[6].hi < AInSampleList_SlotBytes(elem) + 3u);
    }

    /* Index conversions against this pool. */
    samplePoolBase = (uint8_t*)pool;
    poolCapacity = n;
    poolElementStride = elem;
    AInSampleQueueItem_t idx = 0xFFFFu;
    ASSERT_TRUE(AInSampleList_SlotToIndex((AInPublicSampleList_t*)pool, &idx));
    ASSERT_EQ(idx, 0u);
    AInPublicSampleList_t* last =
        (AInPublicSampleList_t*)((uint8_t*)pool + (size_t)(n - 1u) * elem);
    ASSERT_TRUE(AInSampleList_SlotToIndex(last, &idx));
    ASSERT_EQ(idx, (AInSampleQueueItem_t)(n - 1u));
    ASSERT_TRUE(AInSampleList_IndexToSlot(idx) == last);
    AInPublicSampleList_t* past =
        (AInPublicSampleList_t*)((uint8_t*)pool + (size_t)n * elem);
    ASSERT_FALSE(AInSampleList_SlotToIndex(past, &idx));
    ASSERT_FALSE(AInSampleList_SlotToIndex(
        (AInPublicSampleList_t*)((uint8_t*)pool + 4u), &idx));
    ASSERT_TRUE(AInSampleList_IndexToSlot((AInSampleQueueItem_t)n) == NULL);
    return 0;
}

TEST(boot_partition_carves_the_queue)
{
    StreamingBufferPool_Init(STREAMING_USB_DEFAULT, STREAMING_WIFI_MIN,
                             ENCODER_BUFFER_DEFAULT, STREAMING_SD_CIRCULAR_MIN,
                             DEFAULT_AIN_SAMPLE_COUNT);
    check_partition(STREAMING_USB_DEFAULT, STREAMING_WIFI_MIN, ENCODER_BUFFER_DEFAULT,
                    STREAMING_SD_CIRCULAR_MIN, DEFAULT_AIN_SAMPLE_COUNT, 16, false);
    ASSERT_EQ(StreamingBufferPool_SampleCount(), DEFAULT_AIN_SAMPLE_COUNT);
}

TEST(repartitions_keep_every_region_disjoint)
{
    /* USB-only maximize at 16, 10, 5 and 1 channels (1 hits the count cap). */
    check_partition(STREAMING_USB_DEFAULT, STREAMING_WIFI_MIN, ENCODER_BUFFER_DEFAULT,
                    STREAMING_SD_CIRCULAR_MIN, 0, 16, true);
    check_partition(STREAMING_USB_DEFAULT, STREAMING_WIFI_MIN, ENCODER_BUFFER_DEFAULT,
                    STREAMING_SD_CIRCULAR_MIN, 0, 10, true);
    check_partition(STREAMING_USB_DEFAULT, STREAMING_WIFI_MIN, ENCODER_BUFFER_DEFAULT,
                    STREAMING_SD_CIRCULAR_MIN, 0, 5, true);
    check_partition(STREAMING_USB_DEFAULT, STREAMING_WIFI_MIN, ENCODER_BUFFER_DEFAULT,
                    STREAMING_SD_CIRCULAR_MIN, 0, 1, true);
    /* The design's USB 1-channel figure: (194352 - 79224) / 16. */
    ASSERT_EQ(StreamingBufferPool_SampleCount(), 7195u);
    /* Every ring at its minimum: 1 channel then hits the count cap. */
    check_partition(STREAMING_USB_MIN, STREAMING_WIFI_MIN, ENCODER_BUFFER_MIN,
                    STREAMING_SD_CIRCULAR_MIN, 0, 1, true);
    ASSERT_EQ(StreamingBufferPool_SampleCount(), MAX_AIN_SAMPLE_COUNT);
    /* A big WiFi ring with a fixed count, then a manual USB + SD layout, then
     * back to a small fixed count: shrinking after growing. */
    check_partition(STREAMING_USB_MIN, 140000u, ENCODER_BUFFER_DEFAULT,
                    STREAMING_SD_CIRCULAR_MIN, DEFAULT_AIN_SAMPLE_COUNT, 5, false);
    check_partition(32768u, STREAMING_WIFI_MIN, 16384u, 32768u, 0, 16, true);
    check_partition(STREAMING_USB_DEFAULT, STREAMING_WIFI_MIN, ENCODER_BUFFER_DEFAULT,
                    STREAMING_SD_CIRCULAR_MIN, 200u, 8, false);
    ASSERT_EQ(StreamingBufferPool_SampleCount(), 200u);
}

TEST(the_moved_heap_bytes_are_in_the_pool)
{
    /* #1727: 4400 B (the boot queue's 1100 x 4 B storage) moved from the heap. */
    ASSERT_EQ(STATIC_POOL_SIZE, 189952u + 4400u);
    ASSERT_EQ(AInSampleList_SlotBytes(AInSampleList_ElementSize(5)),
              AInSampleList_ElementSize(5) + 4u);
}

TEST(a_link_measurement_keeps_the_boot_queue_depth)
{
    /* fw#1741 r1: before the static queue, a measurement's maximized carve was
     * clamped to the 1100-slot boot queue (the heap could not grow it), and
     * the finder's 95%-of-capacity trip is calibrated to that depth. */
    ASSERT_EQ(PrepMeasurePoolCount(PREP_LAYOUT_MEASURE, 0u), DEFAULT_AIN_SAMPLE_COUNT);
    ASSERT_EQ(PrepMeasurePoolCount(PREP_LAYOUT_MEASURE, 5000u), DEFAULT_AIN_SAMPLE_COUNT);
    ASSERT_EQ(PrepMeasurePoolCount(PREP_LAYOUT_MEASURE, DEFAULT_AIN_SAMPLE_COUNT),
              DEFAULT_AIN_SAMPLE_COUNT);
    ASSERT_EQ(PrepMeasurePoolCount(PREP_LAYOUT_MEASURE, 800u), 800u);
    /* Streams and the idle layout are untouched. */
    ASSERT_EQ(PrepMeasurePoolCount(PREP_LAYOUT_STREAM, 0u), 0u);
    ASSERT_EQ(PrepMeasurePoolCount(PREP_LAYOUT_STREAM, 5000u), 5000u);
    ASSERT_EQ(PrepMeasurePoolCount(PREP_LAYOUT_IDLE, 0u), 0u);

    /* The cap matters: a 1-channel WiFi-only measurement layout's remainder
     * holds several times 1100 slots when maximized ... */
    StreamingBufferPool_Init(STREAMING_USB_DEFAULT, STREAMING_WIFI_MIN,
                             ENCODER_BUFFER_DEFAULT, STREAMING_SD_CIRCULAR_MIN,
                             DEFAULT_AIN_SAMPLE_COUNT);
    check_partition(STREAMING_USB_MIN, STREAMING_WIFI_WIFI_ONLY, ENCODER_BUFFER_DEFAULT,
                    STREAMING_SD_CIRCULAR_MIN, 0u, 1, true);
    ASSERT_TRUE(StreamingBufferPool_SampleCount() > 4u * DEFAULT_AIN_SAMPLE_COUNT);
    /* ... and carves exactly the boot depth with the cap. */
    check_partition(STREAMING_USB_MIN, STREAMING_WIFI_WIFI_ONLY, ENCODER_BUFFER_DEFAULT,
                    STREAMING_SD_CIRCULAR_MIN,
                    PrepMeasurePoolCount(PREP_LAYOUT_MEASURE, 0u), 1, false);
    ASSERT_EQ(StreamingBufferPool_SampleCount(), DEFAULT_AIN_SAMPLE_COUNT);
}

int main(void)
{
    RUN(boot_partition_carves_the_queue);
    RUN(repartitions_keep_every_region_disjoint);
    RUN(the_moved_heap_bytes_are_in_the_pool);
    RUN(a_link_measurement_keeps_the_boot_queue_depth);
    return TEST_SUMMARY();
}
