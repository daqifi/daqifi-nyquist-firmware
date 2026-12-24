/*
 * #1641 (in #1643): the USB write ring's low-water mark, UsbRingMinFreeBytes.
 *
 * The two variables, UsbCdc_NoteRingFree, UsbCdc_GetRingMinFreeBytes,
 * UsbCdc_ResetRingMetrics, the producers (UsbCdc_AddToRing,
 * UsbCdc_WriteToBuffer, UsbCdc_WriteStreamToBuffer, UsbCdc_WriteToBufferUnless)
 * and the ring swap UsbCdc_SetWriteBuffer are spliced VERBATIM out of UsbCdc.c
 * by the Makefile and run here against a stub ring and stub locks. What they
 * must do:
 *   - read -1 before any write has reached the ring, and again after a reset;
 *   - keep the LEAST free space seen; a later, larger reading does not raise it;
 *   - record a full ring as 0, which is not the same as "no write" (-1);
 *   - ignore any client but the default one (STR:STATS? reports that one);
 *   - clamp a reading to INT32_MAX, so it never prints negative and never
 *     collides with the sentinel;
 *   - balance every critical section;
 *   - reset WITHOUT the ring mutex (fw#1643 r1: STATS:CLEar runs mid-stream),
 *     and still never store a reading taken before the reset: the producer
 *     passes the epoch it read before measuring, and a reset bumps it;
 *   - measure ONLY stream writes (fw#1643 r2): a reply or an SD:GET chunk
 *     moves nothing, though the space it holds shows at the next stream
 *     write; after the stream stops, neither replies nor a ring swap through
 *     the real UsbCdc_SetWriteBuffer (the idle re-partition an SD:GET does)
 *     move the finished session's mark.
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
#define PB_PROFILE_COUNTERS 0
#define portMAX_DELAY 0xFFFFFFFFu
#define pdTRUE 1
static void LOG_I(const char *fmt, ...) { (void)fmt; }
typedef void* SemaphoreHandle_t;
static int g_takes, g_held;   /* ring mutex: every take, and takes minus gives */
static int xSemaphoreTake(SemaphoreHandle_t m, uint32_t t) {
    (void)m; (void)t; g_takes++; g_held++; return pdTRUE;
}
static int xSemaphoreGive(SemaphoreHandle_t m) { (void)m; g_held--; return pdTRUE; }

/* A stub ring with the real field names UsbCdc_SetWriteBuffer writes. */
typedef struct {
    uint8_t *insertPtr, *removePtr;
    volatile uint32_t producedBytes, consumedBytes;
    uint8_t *buf_ptr;
    uint32_t buf_size;
    bool _ownsMemory;
} CircularBuf_t;
static uint32_t CircularBuf_NumBytesFree(CircularBuf_t *b) {
    return b->buf_size - (b->producedBytes - b->consumedBytes);
}
static uint32_t CircularBuf_AddBytes(CircularBuf_t *b, uint8_t *d, uint32_t n) {
    (void)d; b->producedBytes += n; return n;
}

typedef struct { SemaphoreHandle_t wMutex; CircularBuf_t wCirbuf; } UsbCdcData_t;
static UsbCdcData_t gRunTimeUsbSttings;
static UsbCdcData_t gOtherClient;
static int g_mutex_obj;
static uint8_t g_ring64[65536], g_ring16[16384];
static char g_data[4096];

static bool never_refuse(void) { return false; }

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
    g_takes = 0;
    UsbCdc_ResetRingMetrics();
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), -1);
    ASSERT_EQ(g_takes, 0);
    ASSERT_EQ(g_critical, 0);
}

/* A session's ring: the 64 KB stream layout, empty, then a reset (the arm). */
static void arm_session(void) {
    gRunTimeUsbSttings.wMutex = &g_mutex_obj;
    UsbCdc_SetWriteBuffer(g_ring64, sizeof g_ring64);
    fresh();
    g_held = 0;
}
/* The host reads everything queued so far. */
static void host_drains(void) {
    gRunTimeUsbSttings.wCirbuf.consumedBytes = gRunTimeUsbSttings.wCirbuf.producedBytes;
}

TEST(only_stream_writes_are_measured) {
    arm_session();
    ASSERT_EQ(UsbCdc_WriteToBuffer(NULL, g_data, 3000u), 3000u);           /* a reply */
    ASSERT_EQ(UsbCdc_WriteToBufferUnless(g_data, 1024u, never_refuse), 1024u);  /* SD:GET */
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), -1);  /* neither is a stream write */
    ASSERT_EQ(UsbCdc_WriteStreamToBuffer(g_data, 500u), 500u);
    /* The reply and the chunk still hold space: the stream write saw it. */
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), 65536 - 3000 - 1024 - 500);
    ASSERT_EQ(g_held, 0);
    ASSERT_EQ(g_critical, 0);
}

TEST(a_refused_stream_write_records_the_full_ring) {
    arm_session();
    gRunTimeUsbSttings.wCirbuf.producedBytes = 65536u - 100u;   /* 100 B free */
    ASSERT_EQ(UsbCdc_WriteStreamToBuffer(g_data, 512u), 0u);     /* refused */
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), 100);
    ASSERT_EQ(g_held, 0);
}

TEST(after_stop_replies_and_the_idle_swap_leave_the_mark_alone) {
    arm_session();
    for (int i = 0; i < 20; i++) {                /* a healthy stream */
        ASSERT_EQ(UsbCdc_WriteStreamToBuffer(g_data, 2048u), 2048u);
        host_drains();
    }
    const int32_t session = UsbCdc_GetRingMinFreeBytes();
    ASSERT_EQ(session, 65536 - 2048);
    /* STOP; then SD:GET: the idle re-partition swaps in the 16 KB ring
     * through the REAL UsbCdc_SetWriteBuffer, and the GET's 1 KB chunks fill
     * it until one is refused for space. */
    UsbCdc_SetWriteBuffer(g_ring16, sizeof g_ring16);
    ASSERT_EQ(gRunTimeUsbSttings.wCirbuf.buf_size, 16384u);
    size_t queued = 0;
    while (UsbCdc_WriteToBufferUnless(g_data, 1024u, never_refuse) == 1024u) {
        queued += 1024u;
    }
    ASSERT_EQ(queued, 16384u);                    /* full: the next was refused */
    ASSERT_EQ(UsbCdc_WriteToBuffer(NULL, g_data, 64u), 0u);   /* a reply: refused too */
    ASSERT_EQ(UsbCdc_GetRingMinFreeBytes(), session);         /* frozen at the stop */
    ASSERT_EQ(g_held, 0);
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
    RUN(only_stream_writes_are_measured);
    RUN(a_refused_stream_write_records_the_full_ring);
    RUN(after_stop_replies_and_the_idle_swap_leave_the_mark_alone);
    RUN(a_reading_from_before_a_reset_is_not_stored_after_it);
    return TEST_SUMMARY();
}
