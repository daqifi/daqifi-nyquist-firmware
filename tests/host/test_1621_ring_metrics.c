/*
 * #1621: the SD ring's high-water and longest-drain-wait metrics.
 *
 * sd_NoteRingLevel (producer, after each add) and sd_NoteRingDrained
 * (consumer, after an extraction, a reset or a ring swap) are spliced
 * VERBATIM out of sd_card_manager.c by the Makefile and run here against a
 * fake tick and a fake ring level. What they must do:
 *   - the high-water is the largest fill seen, and the free space recorded
 *     with it is the ring's free space at that moment, not a later one;
 *   - a wait starts when the ring first holds a full sector, and a drain
 *     records how long that sector waited;
 *   - what is left after a drain waits from the drain, not from the first
 *     sector's arrival;
 *   - a reset or swap ends a wait without recording it (discarding is not
 *     draining);
 *   - less than a sector is never "waiting" (low-rate idle time is excluded);
 *   - the span survives a tick-counter wrap.
 *
 * fw#1643 r1: sd_card_manager_ResetRingMetrics, sd_RingSyncEpoch and the
 * reset-epoch variables are spliced too. The reset takes no mutex, so:
 *   - it zeroes the metrics, and a sector already waiting at the reset waits
 *     from the reset tick, not from its first arrival;
 *   - a reading begun before a reset is not stored after it. The fake tick's
 *     hook fires the REAL reset inside a note, between its reading and its
 *     store -- the window a concurrent STATS:CLEar can hit;
 *   - adopting a reset keeps the waiting flag (the consumer adopts it after
 *     its extraction, so re-deriving it from the level would lose the wait),
 *     and keeps a stamp a racing note set after the reset;
 *   - while paused (SD:BENCHmark, fw#1643) adds and drains store nothing,
 *     including the drain of bench data AFTER the bench returns (r4: its
 *     idle wait timed out or it stalled), so the last session's values
 *     survive until a reset; the reset (session arm or STATS:CLEar) ends the
 *     pause and recording resumes, timed from the reset. The real
 *     sd_card_manager_PauseRingMetrics is spliced.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "test_framework.h"

typedef uint32_t TickType_t;
#define configTICK_RATE_HZ ((TickType_t)1000)
#define pdTICKS_TO_MS(xTimeInTicks) \
    ((TickType_t)(((uint64_t)(xTimeInTicks) * (uint64_t)1000U) / (uint64_t)configTICK_RATE_HZ))

#include "gen_1621_defs.h"   /* SD_SECTOR_SIZE_BYTES, from sd_card_manager.c */

static TickType_t g_now;
static uint32_t g_avail;     /* what the ring holds after the call */
static int g_critical;       /* nesting: every enter must be matched */
static void (*g_tick_hook)(void);   /* one-shot: cleared before it runs */
static TickType_t xTaskGetTickCount(void) {
    void (*h)(void) = g_tick_hook;
    g_tick_hook = 0;
    if (h) { h(); }
    return g_now;
}
#define taskENTER_CRITICAL() (g_critical++)
#define taskEXIT_CRITICAL()  (g_critical--)

typedef struct { int unused; } CircularBuf_t;
static uint32_t CircularBuf_NumBytesAvailable(CircularBuf_t *b) { (void)b; return g_avail; }
static struct { CircularBuf_t wCirbuf; } gSDCardData;

typedef struct {
    uint32_t ringFillMaxBytes;
    uint32_t ringMinFreeBytes;
    uint32_t ringDrainWaitMaxMs;
} sd_card_write_metrics_t;
static sd_card_write_metrics_t gSdWriteMetrics;
static bool gSdRingSectorWaiting;
static TickType_t gSdRingSectorSince;

#include "gen_1621_note.h"

#define RING 32768u

static void reset(TickType_t now) {
    gSdWriteMetrics = (sd_card_write_metrics_t){0};
    gSdRingSectorWaiting = false;
    gSdRingSectorSince = 0;
    gSdRingEpoch = 0u;
    gSdRingSeenEpoch = 0u;
    gSdRingResetTick = 0;
    gSdRingPaused = false;
    g_tick_hook = 0;
    g_now = now;
    g_avail = 0;
    g_critical = 0;
}

/* The producer added bytes: the ring now holds `used`. */
static void add_to(uint32_t used, TickType_t at) {
    g_now = at;
    g_avail = used;
    sd_NoteRingLevel(used, RING);
}

/* The consumer extracted, leaving `left`. */
static void drain_to(uint32_t left, TickType_t at) {
    g_now = at;
    g_avail = left;
    sd_NoteRingDrained(true);
}

TEST(high_water_and_its_free_space) {
    reset(0);
    add_to(1000, 1);
    add_to(20000, 2);
    add_to(5000, 3);                       /* lower: not a new high-water */
    ASSERT_EQ(gSdWriteMetrics.ringFillMaxBytes, 20000u);
    ASSERT_EQ(gSdWriteMetrics.ringMinFreeBytes, RING - 20000u);
    add_to(RING, 4);                       /* full, e.g. a refused add */
    ASSERT_EQ(gSdWriteMetrics.ringMinFreeBytes, 0u);
    ASSERT_EQ(g_critical, 0);
}

TEST(a_sector_waits_until_drained) {
    reset(100);
    add_to(200, 100);                      /* under a sector: no wait yet */
    add_to(SD_SECTOR_SIZE_BYTES, 110);     /* a full sector: the wait starts */
    add_to(3000, 150);                     /* more data does not restart it */
    drain_to(0, 360);
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 250u);
    ASSERT_TRUE(!gSdRingSectorWaiting);
}

TEST(the_rest_waits_from_the_drain) {
    reset(0);
    add_to(4096, 10);
    drain_to(1024, 40);                    /* 30 ms; a full sector is left */
    ASSERT_TRUE(gSdRingSectorWaiting);
    drain_to(0, 60);                       /* that sector waited 20 ms, not 50 */
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 30u);
    add_to(600, 100);
    drain_to(0, 190);                      /* a longer one replaces it */
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 90u);
    add_to(600, 200);
    drain_to(0, 210);                      /* a shorter one does not */
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 90u);
    ASSERT_EQ(g_critical, 0);
}

TEST(a_reset_is_not_a_drain) {
    reset(0);
    add_to(8192, 5);
    g_now = 905;
    g_avail = 0;
    sd_NoteRingDrained(false);             /* ring reset or swapped */
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 0u);
    ASSERT_TRUE(!gSdRingSectorWaiting);
    add_to(512, 1000);                     /* the next wait starts afresh */
    drain_to(0, 1007);
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 7u);
}

TEST(exactly_a_sector_left_still_waits) {
    reset(0);
    add_to(1536, 0);
    drain_to(SD_SECTOR_SIZE_BYTES, 10);    /* one whole sector left over */
    ASSERT_TRUE(gSdRingSectorWaiting);
    drain_to(0, 75);
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 65u);
}

TEST(less_than_a_sector_never_waits) {
    reset(0);
    add_to(SD_SECTOR_SIZE_BYTES - 1u, 0);
    drain_to(0, 5000);                     /* a slow trickle, drained late */
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 0u);
    drain_to(SD_SECTOR_SIZE_BYTES - 1u, 6000);
    ASSERT_TRUE(!gSdRingSectorWaiting);
}

TEST(the_span_survives_a_tick_wrap) {
    reset(0xFFFFFFF0u);
    add_to(1024, 0xFFFFFFF0u);
    drain_to(0, 0x10u);
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 32u);
}

TEST(a_reset_zeroes_and_times_a_waiting_sector_from_the_reset) {
    reset(0);
    add_to(4096, 10);                      /* a sector waits from 10 */
    drain_to(2048, 40);                    /* 30 ms recorded; a sector left */
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 30u);
    g_now = 500;
    sd_card_manager_ResetRingMetrics();    /* STATS:CLEar, mid-stream */
    ASSERT_EQ(gSdWriteMetrics.ringFillMaxBytes, 0u);
    ASSERT_EQ(gSdWriteMetrics.ringMinFreeBytes, 0u);
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 0u);
    drain_to(0, 525);                      /* waited since 40, counted from 500 */
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 25u);
    add_to(700, 530);
    ASSERT_EQ(gSdWriteMetrics.ringFillMaxBytes, 700u);
    ASSERT_EQ(g_critical, 0);
}

static void reset_now(void) { sd_card_manager_ResetRingMetrics(); }

TEST(a_drain_wait_measured_before_a_reset_is_not_stored_after_it) {
    reset(0);
    add_to(4096, 10);
    g_now = 900;
    g_avail = 0;
    g_tick_hook = reset_now;               /* the reset lands mid-note */
    sd_NoteRingDrained(true);              /* 890 ms, measured pre-reset */
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 0u);
    ASSERT_EQ(g_critical, 0);
}

TEST(a_fill_measured_before_a_reset_is_not_stored_after_it) {
    reset(0);
    g_now = 20;
    g_avail = 9000;
    g_tick_hook = reset_now;               /* the wait-start tick read */
    sd_NoteRingLevel(9000, RING);
    ASSERT_EQ(gSdWriteMetrics.ringFillMaxBytes, 0u);
    add_to(9100, 30);                      /* the next reading is recorded */
    ASSERT_EQ(gSdWriteMetrics.ringFillMaxBytes, 9100u);
    ASSERT_EQ(g_critical, 0);
}

/* The reset lands at tick 15 inside a producer note, which then stamps its
 * new wait at 20: that stamp is after the reset and must be kept, not pulled
 * back to the reset tick. */
static void reset_at_15_then_20(void) {
    g_now = 15;
    sd_card_manager_ResetRingMetrics();
    g_now = 20;
}

TEST(a_wait_stamped_after_a_racing_reset_keeps_its_stamp) {
    reset(0);
    g_avail = 4096;
    g_tick_hook = reset_at_15_then_20;     /* fires at the wait-start tick read */
    sd_NoteRingLevel(4096, RING);          /* epoch 0 sync, then the reset */
    ASSERT_EQ(gSdRingSectorSince, 20u);
    drain_to(0, 50);                       /* adopts epoch 1: 30 ms, not 35 */
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 30u);
    ASSERT_EQ(g_critical, 0);
}

TEST(a_bench_while_paused_leaves_the_session_values) {
    reset(0);
    add_to(3000, 10);                      /* the session: fill 3000 */
    drain_to(0, 40);                       /* a 30 ms gap */
    g_now = 100;
    sd_card_manager_PauseRingMetrics();        /* SD:BENCHmark claims */
    add_to(RING, 110);                     /* the bench fills the ring */
    drain_to(1024, 900);                   /* a long bench gap; a sector left */
    drain_to(0, 1500);
    ASSERT_EQ(gSdWriteMetrics.ringFillMaxBytes, 3000u);
    ASSERT_EQ(gSdWriteMetrics.ringMinFreeBytes, RING - 3000u);
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 30u);
    ASSERT_EQ(g_critical, 0);
}

TEST(bench_data_drained_after_the_bench_returns_is_not_stored) {
    /* the r4 sequence: the bench returns (idle-wait timeout or stall) while
     * the SD task still holds its data, which drains seconds later */
    reset(0);
    add_to(3000, 10);
    drain_to(0, 40);                       /* the session: a 30 ms gap */
    g_now = 100;
    sd_card_manager_PauseRingMetrics();
    add_to(RING, 110);
    drain_to(1024, 900);                   /* a sector still waiting */
    g_now = 6000;                          /* the bench has returned */
    drain_to(0, 9000);
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 30u);
    ASSERT_EQ(gSdWriteMetrics.ringFillMaxBytes, 3000u);
}

TEST(a_session_arm_after_a_bench_records_again_from_the_arm) {
    reset(0);
    sd_card_manager_PauseRingMetrics();
    add_to(4096, 10);                      /* bench data waits from 10 */
    g_now = 400;
    sd_card_manager_ResetRingMetrics();    /* the next START */
    drain_to(0, 420);                      /* 20 ms after the arm, not 410 */
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 20u);
    add_to(2000, 430);
    ASSERT_EQ(gSdWriteMetrics.ringFillMaxBytes, 2000u);
}

static void pause_now(void) { sd_card_manager_PauseRingMetrics(); }

TEST(a_reading_straddling_the_pause_is_discarded) {
    reset(0);
    add_to(4096, 10);
    g_now = 900;
    g_avail = 0;
    g_tick_hook = pause_now;               /* the bench claims mid-note */
    sd_NoteRingDrained(true);
    ASSERT_EQ(gSdWriteMetrics.ringDrainWaitMaxMs, 0u);
    ASSERT_EQ(g_critical, 0);
}

int main(void) {
    printf("test_1621_ring_metrics\n");
    RUN(high_water_and_its_free_space);
    RUN(a_sector_waits_until_drained);
    RUN(the_rest_waits_from_the_drain);
    RUN(a_reset_is_not_a_drain);
    RUN(exactly_a_sector_left_still_waits);
    RUN(less_than_a_sector_never_waits);
    RUN(the_span_survives_a_tick_wrap);
    RUN(a_reset_zeroes_and_times_a_waiting_sector_from_the_reset);
    RUN(a_drain_wait_measured_before_a_reset_is_not_stored_after_it);
    RUN(a_fill_measured_before_a_reset_is_not_stored_after_it);
    RUN(a_wait_stamped_after_a_racing_reset_keeps_its_stamp);
    RUN(a_bench_while_paused_leaves_the_session_values);
    RUN(bench_data_drained_after_the_bench_returns_is_not_stored);
    RUN(a_session_arm_after_a_bench_records_again_from_the_arm);
    RUN(a_reading_straddling_the_pause_is_discarded);
    return TEST_SUMMARY();
}
