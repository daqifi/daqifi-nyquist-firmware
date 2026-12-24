/*
 * #1641 (in #1643): the USB write ring's low-water mark, UsbRingMinFreeBytes.
 *
 * The variable, UsbCdc_NoteRingFree, UsbCdc_GetRingMinFreeBytes and
 * UsbCdc_ResetRingMetrics are spliced VERBATIM out of UsbCdc.c by the
 * Makefile and run here against stub locks. What they must do:
 *   - read -1 before any write has reached the ring, and again after a reset;
 *   - keep the LEAST free space seen; a later, larger reading does not raise it;
 *   - record a full ring as 0, which is not the same as "no write" (-1);
 *   - ignore any client but the default one (STR:STATS? reports that one);
 *   - clamp a reading to INT32_MAX, so it never prints negative and never
 *     collides with the sentinel;
 *   - balance every critical section, and take and give the ring mutex on a
 *     reset when it exists (and not touch it before it is created).
 * check_1621_ring_wiring.py pins the CALL SITES, which this cannot see.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "test_framework.h"

static int g_critical;       /* nesting: every enter must be matched */
static int g_taken;          /* ring mutex: takes minus gives */
static int g_takes;
#define taskENTER_CRITICAL() (g_critical++)
#define taskEXIT_CRITICAL()  (g_critical--)
#define portMAX_DELAY 0xFFFFFFFFu
typedef void* SemaphoreHandle_t;
static int xSemaphoreTake(SemaphoreHandle_t m, uint32_t t) {
    (void)m; (void)t; g_taken++; g_takes++; return 1;
}
static int xSemaphoreGive(SemaphoreHandle_t m) { (void)m; g_taken--; return 1; }

typedef struct { SemaphoreHandle_t wMutex; } UsbCdcData_t;
static UsbCdcData_t gRunTimeUsbSttings;
static UsbCdcData_t gOtherClient;
static int g_mutex_obj;

#include "gen_1641_usb_ring.h"

static void fresh(void) {
    UsbCdc_ResetRingMetrics();
    g_critical = 0;
    g_taken = 0;
    g_takes = 0;
}

TEST(reads_minus_one_before_any_write) {
    /* The spliced initializer, before any reset has run. */
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), -1);
}

TEST(keeps_the_least_free_space) {
    fresh();
    UsbCdc_NoteRingFree(&gRunTimeUsbSttings, 60000u);
    UsbCdc_NoteRingFree(&gRunTimeUsbSttings, 12000u);
    UsbCdc_NoteRingFree(&gRunTimeUsbSttings, 50000u);   /* larger: ignored */
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), 12000);
    ASSERT_EQ(g_critical, 0);
}

TEST(a_full_ring_reads_zero_not_minus_one) {
    fresh();
    UsbCdc_NoteRingFree(&gRunTimeUsbSttings, 0u);
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), 0);
}

TEST(another_client_is_not_measured) {
    fresh();
    UsbCdc_NoteRingFree(&gOtherClient, 10u);
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), -1);
    UsbCdc_NoteRingFree(&gRunTimeUsbSttings, 40000u);
    UsbCdc_NoteRingFree(&gOtherClient, 10u);
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), 40000);
}

TEST(a_reading_never_becomes_the_sentinel) {
    fresh();
    UsbCdc_NoteRingFree(&gRunTimeUsbSttings, (size_t)UINT32_MAX);
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), INT32_MAX);   /* clamped, positive */
    fresh();
    UsbCdc_NoteRingFree(&gRunTimeUsbSttings, (size_t)INT32_MAX + 1u);
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), INT32_MAX);
    if (sizeof(size_t) > sizeof(uint32_t)) {
        fresh();
        UsbCdc_NoteRingFree(&gRunTimeUsbSttings, (size_t)UINT32_MAX + 5u);
        ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), INT32_MAX);
    }
}

TEST(a_reset_reads_minus_one_and_locks_when_it_can) {
    gRunTimeUsbSttings.wMutex = NULL;       /* before UsbCdc init */
    fresh();
    UsbCdc_NoteRingFree(&gRunTimeUsbSttings, 100u);
    UsbCdc_ResetRingMetrics();
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), -1);
    ASSERT_EQ(g_takes, 0);                  /* no mutex to take yet */
    gRunTimeUsbSttings.wMutex = &g_mutex_obj;
    UsbCdc_NoteRingFree(&gRunTimeUsbSttings, 100u);
    UsbCdc_ResetRingMetrics();
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), -1);
    ASSERT_EQ(g_takes, 1);
    ASSERT_EQ(g_taken, 0);
    ASSERT_EQ(g_critical, 0);
}

int main(void) {
    printf("test_1641_usb_ring_lowwater\n");
    RUN(reads_minus_one_before_any_write);
    RUN(keeps_the_least_free_space);
    RUN(a_full_ring_reads_zero_not_minus_one);
    RUN(another_client_is_not_measured);
    RUN(a_reading_never_becomes_the_sentinel);
    RUN(a_reset_reads_minus_one_and_locks_when_it_can);
    return TEST_SUMMARY();
}
