/*
 * #1580 (option B): STATS:CLEar during an OPEN STA link-loss episode re-counts
 * that episode instead of leaving it uncounted.
 *
 * The REAL sta_link_state_t, the episode helpers (StaLinkGen, Open,
 * NoteAttempt, Abandon, Close; Close also marks the link established at a
 * lease) and wifi_manager_GetStaLinkStats /
 * wifi_manager_ClearStaLinkStats are spliced verbatim out of wifi_manager.c,
 * and wifi_manager_sta_link_stats_t out of wifi_manager.h (see the Makefile
 * rule). Stubbed here: the tick counter and the critical-section macros.
 *
 * Before the fix a clear zeroed the counters but left the episode open, so its
 * later close read WifiStaReconnects=1 with WifiStaDisconnects=0.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "test_framework.h"

typedef uint32_t TickType_t;
static TickType_t g_tick;
static int g_crit_depth, g_crit_max;
static TickType_t xTaskGetTickCount(void) { return g_tick; }
#define taskENTER_CRITICAL() do { g_crit_depth++; if (g_crit_depth > g_crit_max) g_crit_max = g_crit_depth; } while (0)
#define taskEXIT_CRITICAL() do { g_crit_depth--; } while (0)

#include "gen_1580_fns.h"

static void reset(void) {
    memset(&gStaLink, 0, sizeof(gStaLink));
    g_tick = 1000u;
    g_crit_depth = 0;
}

static wifi_manager_sta_link_stats_t read_stats(void) {
    wifi_manager_sta_link_stats_t s;
    memset(&s, 0xA5, sizeof(s));
    wifi_manager_GetStaLinkStats(&s);
    return s;
}

/* An established link (its lease, as DhcpEventCallback records it), a genuine
 * drop as StaEventCallback records it, then n reconnect attempts. */
static void drop_with_attempts(uint32_t n) {
    uint32_t a = 0, ms = 0;
    (void)StaLinkEpisodeClose(StaLinkGen(), &a, &ms);   /* the link is up */
    StaLinkEpisodeOpen(StaLinkGen(), true);
    for (uint32_t i = 0; i < n; i++) {
        StaLinkNoteAttempt();
    }
}

static bool close_episode(uint32_t *attempts, uint32_t *ms) {
    return StaLinkEpisodeClose(StaLinkGen(), attempts, ms);
}

TEST(clear_with_no_episode_zeroes_everything) {
    reset();
    drop_with_attempts(2);
    uint32_t a = 0, ms = 0;
    g_tick += 500u;
    ASSERT_TRUE(close_episode(&a, &ms));
    wifi_manager_ClearStaLinkStats();
    wifi_manager_sta_link_stats_t s = read_stats();
    ASSERT_EQ(s.disconnects, 0);
    ASSERT_EQ(s.reconnectAttempts, 0);
    ASSERT_EQ(s.reconnects, 0);
    ASSERT_EQ(s.lastReconnectMs, 0);
    ASSERT_EQ(g_crit_depth, 0);
}

TEST(clear_mid_episode_recounts_it) {
    reset();
    drop_with_attempts(3);
    wifi_manager_ClearStaLinkStats();
    wifi_manager_sta_link_stats_t s = read_stats();
    ASSERT_EQ(s.disconnects, 1);        /* the episode is still in progress */
    ASSERT_EQ(s.reconnectAttempts, 3);  /* its attempts so far */
    ASSERT_EQ(s.reconnects, 0);
    ASSERT_EQ(s.lastReconnectMs, 0);
    ASSERT_EQ(g_crit_depth, 0);
}

TEST(close_after_mid_episode_clear_keeps_reconnects_le_disconnects) {
    reset();
    drop_with_attempts(3);
    g_tick += 4000u;
    wifi_manager_ClearStaLinkStats();
    StaLinkNoteAttempt();
    StaLinkNoteAttempt();
    g_tick += 2500u;
    uint32_t a = 0, ms = 0;
    ASSERT_TRUE(close_episode(&a, &ms));  /* still closes: the log line pairs */
    ASSERT_EQ(a, 5);
    ASSERT_EQ(ms, 6500);                  /* the start tick survived the clear */
    wifi_manager_sta_link_stats_t s = read_stats();
    ASSERT_EQ(s.disconnects, 1);
    ASSERT_EQ(s.reconnectAttempts, 5);
    ASSERT_EQ(s.reconnects, 1);
    ASSERT_EQ(s.lastReconnectMs, 6500);
    ASSERT_TRUE(s.reconnects <= s.disconnects);
}

TEST(clear_after_abandon_counts_nothing) {
    reset();
    drop_with_attempts(4);
    StaLinkEpisodeAbandon();
    wifi_manager_ClearStaLinkStats();
    wifi_manager_sta_link_stats_t s = read_stats();
    ASSERT_EQ(s.disconnects, 0);
    ASSERT_EQ(s.reconnectAttempts, 0);
    ASSERT_EQ(s.reconnects, 0);
    uint32_t a = 0, ms = 0;
    ASSERT_FALSE(close_episode(&a, &ms));
}

TEST(second_clear_mid_episode_is_idempotent) {
    reset();
    drop_with_attempts(2);
    wifi_manager_ClearStaLinkStats();
    StaLinkNoteAttempt();
    wifi_manager_ClearStaLinkStats();
    wifi_manager_sta_link_stats_t s = read_stats();
    ASSERT_EQ(s.disconnects, 1);
    ASSERT_EQ(s.reconnectAttempts, 3);
    ASSERT_EQ(s.reconnects, 0);
}

TEST(earlier_episodes_are_not_resurrected) {
    reset();
    uint32_t a = 0, ms = 0;
    drop_with_attempts(1);
    ASSERT_TRUE(close_episode(&a, &ms));
    drop_with_attempts(1);
    ASSERT_TRUE(close_episode(&a, &ms));
    drop_with_attempts(6);   /* third episode, open at the clear */
    wifi_manager_sta_link_stats_t before = read_stats();
    ASSERT_EQ(before.disconnects, 3);
    ASSERT_EQ(before.reconnectAttempts, 8);
    ASSERT_EQ(before.reconnects, 2);
    wifi_manager_ClearStaLinkStats();
    wifi_manager_sta_link_stats_t s = read_stats();
    ASSERT_EQ(s.disconnects, 1);
    ASSERT_EQ(s.reconnectAttempts, 6);
    ASSERT_EQ(s.reconnects, 0);
    ASSERT_EQ(s.lastReconnectMs, 0);
}

int main(void) {
    printf("#1580 STATS:CLEar during an open STA link-loss episode\n");
    RUN(clear_with_no_episode_zeroes_everything);
    RUN(clear_mid_episode_recounts_it);
    RUN(close_after_mid_episode_clear_keeps_reconnects_le_disconnects);
    RUN(clear_after_abandon_counts_nothing);
    RUN(second_clear_mid_episode_is_idempotent);
    RUN(earlier_episodes_are_not_resurrected);
    return TEST_SUMMARY();
}
