/*
 * #1641 (in #1643): the USB write ring's low-water mark, UsbRingMinFreeBytes.
 *
 * The two variables, UsbCdc_NoteRingFree, UsbCdc_GetRingMinFreeBytes and
 * UsbCdc_ResetRingMetrics are spliced VERBATIM out of UsbCdc.c by the
 * Makefile and run here against stub locks. What they must do:
 *   - read -1 before any write has reached the ring, and again after a reset;
 *   - keep the LEAST free space seen; a later, larger reading does not raise it;
 *   - record a full ring as 0, which is not the same as "no write" (-1);
 *   - ignore any client but the default one (STR:STATS? reports that one);
 *   - clamp a reading to INT32_MAX, so it never prints negative and never
 *     collides with the sentinel;
 *   - balance every critical section;
 *   - reset WITHOUT the ring mutex (fw#1643 r1: STATS:CLEar runs mid-stream),
 *     and still never store a reading taken before the reset: the producer
 *     passes the epoch it read before measuring, and a reset bumps it.
 * check_1621_ring_wiring.py pins the CALL SITES, which this cannot see.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "test_framework.h"

static int g_critical;       /* nesting: every enter must be matched */
#define taskENTER_CRITICAL() (g_critical++)
#define taskEXIT_CRITICAL()  (g_critical--)
/* No xSemaphoreTake/Give stubs on purpose: the reset must not lock (fw#1643
 * r1), so a reset that tried to would not even compile here. */
typedef void* SemaphoreHandle_t;

typedef struct { SemaphoreHandle_t wMutex; } UsbCdcData_t;
static UsbCdcData_t gRunTimeUsbSttings;
static UsbCdcData_t gOtherClient;
static int g_mutex_obj;

#include "gen_1641_usb_ring.h"

/* A producer's note: the epoch read now, as a producer reads it right after
 * its wMutex take. */
static void note(UsbCdcData_t *c, size_t f) { UsbCdc_NoteRingFree(c, f, gUsbRingEpoch); }

static void fresh(void) {
    UsbCdc_ResetRingMetrics();
    g_critical = 0;
}

TEST(reads_minus_one_before_any_write) {
    /* The spliced initializer, before any reset has run. */
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), -1);
}

TEST(keeps_the_least_free_space) {
    fresh();
    note(&gRunTimeUsbSttings, 60000u);
    note(&gRunTimeUsbSttings, 12000u);
    note(&gRunTimeUsbSttings, 50000u);   /* larger: ignored */
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), 12000);
    ASSERT_EQ(g_critical, 0);
}

TEST(a_full_ring_reads_zero_not_minus_one) {
    fresh();
    note(&gRunTimeUsbSttings, 0u);
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), 0);
}

TEST(another_client_is_not_measured) {
    fresh();
    note(&gOtherClient, 10u);
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), -1);
    note(&gRunTimeUsbSttings, 40000u);
    note(&gOtherClient, 10u);
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), 40000);
}

TEST(a_reading_never_becomes_the_sentinel) {
    fresh();
    note(&gRunTimeUsbSttings, (size_t)UINT32_MAX);
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), INT32_MAX);   /* clamped, positive */
    fresh();
    note(&gRunTimeUsbSttings, (size_t)INT32_MAX + 1u);
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), INT32_MAX);
    if (sizeof(size_t) > sizeof(uint32_t)) {
        fresh();
        note(&gRunTimeUsbSttings, (size_t)UINT32_MAX + 5u);
        ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), INT32_MAX);
    }
}

TEST(a_reset_reads_minus_one_and_takes_no_mutex) {
    gRunTimeUsbSttings.wMutex = &g_mutex_obj;   /* exists: still not taken */
    fresh();
    note(&gRunTimeUsbSttings, 100u);
    UsbCdc_ResetRingMetrics();
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), -1);
    ASSERT_EQ(g_critical, 0);
}

TEST(a_reading_from_before_a_reset_is_not_stored_after_it) {
    fresh();
    uint32_t before = gUsbRingEpoch;          /* the producer reads the epoch, */
    UsbCdc_ResetRingMetrics();                /* a mid-stream STATS:CLEar lands, */
    UsbCdc_NoteRingFree(&gRunTimeUsbSttings, 5u, before);   /* then it notes */
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), -1);
    note(&gRunTimeUsbSttings, 900u);          /* the next reading is recorded */
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), 900);
    ASSERT_EQ(g_critical, 0);
}

int main(void) {
    printf("test_1641_usb_ring_lowwater\n");
    RUN(reads_minus_one_before_any_write);
    RUN(keeps_the_least_free_space);
    RUN(a_full_ring_reads_zero_not_minus_one);
    RUN(another_client_is_not_measured);
    RUN(a_reading_never_becomes_the_sentinel);
    RUN(a_reset_reads_minus_one_and_takes_no_mutex);
    RUN(a_reading_from_before_a_reset_is_not_stored_after_it);
    return TEST_SUMMARY();
}
