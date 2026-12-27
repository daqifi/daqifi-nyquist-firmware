/*
 * #1580 r2: wifi_manager_UpdateNetworkSettings promises that a false return
 * means no state changed. Its REINIT enqueue can fail, and then it rolls the
 * settings and the APPLY gate back. The audit (r1) found it had already
 * abandoned the open link-loss episode by then, and the rollback did not
 * restore it: an episode in progress went uncounted on an update that never
 * happened. The abandon now runs only after nothing can roll back.
 *
 * The REAL wifi_manager_UpdateNetworkSettings and the REAL episode block
 * (gen_1580_fns.h, made by the #1580 clear rule) are spliced verbatim out of
 * wifi_manager.c. Stubbed here: board data, the settings struct, the flags,
 * SendEvent and the logger.
 *
 * #1602: an applied update also cancels a hard reset still waiting for its
 * deferred INIT and ends a failed-init episode; a refused or rolled-back one
 * must leave both as they were (a rolled-back update keeps WiFi's way back).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "test_framework.h"

typedef uint32_t TickType_t;
static TickType_t g_tick = 1000u;
static TickType_t xTaskGetTickCount(void) { return g_tick; }
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define taskENTER_CRITICAL() do { } while (0)
#define taskEXIT_CRITICAL() do { } while (0)

#include "gen_1580_fns.h"

static int g_log_e;
#define LOG_E(...) (g_log_e++)

typedef struct { uint8_t addr[6]; } WDRV_WINC_MAC_ADDR;
typedef struct {
    WDRV_WINC_MAC_ADDR macAddr;
    bool isEnabled;
    bool powerSaveDisabled;
    uint8_t ssid[8];
} wifi_manager_settings_t;

enum { POWERED_UP = 1, POWERED_UP_EXT_DOWN = 2 };
typedef struct { int powerState; } tPowerData;
enum { BOARDDATA_POWER_DATA, BOARDDATA_WIFI_SETTINGS };
enum { BOARDRUNTIME_WIFI_SETTINGS };
static tPowerData g_power = { POWERED_UP };
static void *BoardData_Get(int what, int i) { (void)i; return what == BOARDDATA_POWER_DATA ? &g_power : NULL; }
static void BoardData_Set(int what, int i, void *p) { (void)what; (void)i; (void)p; }
static wifi_manager_settings_t g_rt;
static wifi_manager_settings_t *BoardRunTimeConfig_Get(int what) { (void)what; return &g_rt; }

typedef struct { uint16_t value; } wifi_manager_stateFlag_t;
#define WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED 0x1u
static uint8_t GetEventFlagStatus(wifi_manager_stateFlag_t f, uint16_t flag) { return (f.value & flag) != 0; }

static wifi_manager_settings_t g_live;
static struct {
    wifi_manager_stateFlag_t eventFlags;
    wifi_manager_settings_t *pWifiSettings;
} gStateMachineContext = { { 0 }, &g_live };

#define WIFI_APPLY_GATE_TIMEOUT_MS 30000u
static volatile bool gApplyInProgress;
static volatile TickType_t gApplyInProgressDeadlineTick;

typedef enum { WIFI_MANAGER_EVENT_REINIT = 7, WIFI_MANAGER_EVENT_DEINIT = 8 } wifi_manager_event_t;
static bool g_queue_full;
static int g_reinits;
static bool SendEvent(wifi_manager_event_t e) {
    if (g_queue_full) return false;
    if (e == WIFI_MANAGER_EVENT_REINIT) g_reinits++;
    return true;
}

/* #945: the disable stop. Not reached here: fresh() zeroes the applied copy,
 * so no update stops a running radio (test_945_disable_apply.c covers it). */
static void Iperf2_Stop(void) { }
static void DeinitCommit(void) { }

/* #1602 */
static volatile TickType_t gWifiReinitDeadlineTick;
static int g_episode_ends;
static void WincInitFaultEpisodeEndLocked(void) { g_episode_ends++; }

#include "gen_1580_update.h"

/* An established link (its lease), lost: one open episode, 2 attempts in. */
static void open_episode(void) {
    memset(&gStaLink, 0, sizeof(gStaLink));
    uint32_t a, ms;
    (void)StaLinkEpisodeClose(StaLinkGen(), &a, &ms);
    StaLinkEpisodeOpen(StaLinkGen(), true);
    StaLinkNoteAttempt();
    StaLinkNoteAttempt();
}

static void fresh(bool enabled, bool queueFull) {
    memset(&g_live, 0, sizeof(g_live));
    gApplyInProgress = false;
    gApplyInProgressDeadlineTick = 0;
    g_queue_full = queueFull;
    g_reinits = 0;
    g_log_e = 0;
    g_power.powerState = POWERED_UP;
    gWifiReinitDeadlineTick = 0;
    g_episode_ends = 0;
    (void)enabled;
    open_episode();
}

TEST(a_rolled_back_update_leaves_the_episode_as_it_was) {
    fresh(true, true);
    const sta_link_state_t before = gStaLink;
    wifi_manager_settings_t s = { .isEnabled = true };
    ASSERT_FALSE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_FALSE(gApplyInProgress);                  /* the gate rolled back */
    ASSERT_TRUE(gStaLink.episodeOpen);
    ASSERT_EQ(gStaLink.gen, before.gen);
    ASSERT_EQ(gStaLink.disconnects, before.disconnects);
    ASSERT_EQ(gStaLink.episodeAttempts, before.episodeAttempts);
    /* and the link coming back still counts it */
    uint32_t a = 0, ms = 0;
    g_tick += 3000u;
    ASSERT_TRUE(StaLinkEpisodeClose(StaLinkGen(), &a, &ms));
    ASSERT_EQ(a, 2);
    ASSERT_EQ(ms, 3000);
}

/* Control: an accepted update that reinits abandons the episode. */
TEST(an_accepted_update_abandons_the_episode) {
    fresh(true, false);
    const uint32_t gen = gStaLink.gen;
    wifi_manager_settings_t s = { .isEnabled = true };
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_FALSE(gStaLink.episodeOpen);
    ASSERT_TRUE(gStaLink.gen != gen);
}

/* Control: an accepted update that does not reinit (WiFi disabled) still
 * abandons it. */
TEST(an_update_without_reinit_abandons_the_episode) {
    fresh(false, true);  /* the queue is full, but nothing is queued */
    wifi_manager_settings_t s = { .isEnabled = false };
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 0);
    ASSERT_FALSE(gStaLink.episodeOpen);
}

/* Control: the gate refusing (an APPLY already in flight) changes nothing. */
TEST(a_gate_refusal_leaves_the_episode_as_it_was) {
    fresh(true, false);
    gApplyInProgress = true;
    const uint32_t gen = gStaLink.gen;
    wifi_manager_settings_t s = { .isEnabled = true };
    ASSERT_FALSE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_TRUE(gStaLink.episodeOpen);
    ASSERT_EQ(gStaLink.gen, gen);
}

/* #1602: an accepted update that reinits supersedes a pending reset. */
TEST(an_accepted_update_cancels_a_pending_reset) {
    fresh(true, false);
    gWifiReinitDeadlineTick = 5000u;
    wifi_manager_settings_t s = { .isEnabled = true };
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_EQ(gWifiReinitDeadlineTick, 0);
    ASSERT_EQ(g_episode_ends, 1);
}

/* #1602: ENAbled 0 + APPLY during a reset: WiFi must stay off, so the
 * deferred INIT (which re-enables WiFi unconditionally) is cancelled. */
TEST(an_accepted_disable_cancels_a_pending_reset) {
    fresh(false, false);
    gWifiReinitDeadlineTick = 5000u;
    wifi_manager_settings_t s = { .isEnabled = false };
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 0);
    ASSERT_EQ(gWifiReinitDeadlineTick, 0);
    ASSERT_EQ(g_episode_ends, 1);
}

/* #1602: a rolled-back update leaves the reset armed: it is WiFi's only way
 * back, since the rollback restores the settings the reset disabled. */
TEST(a_rolled_back_update_keeps_a_pending_reset) {
    fresh(true, true);
    gWifiReinitDeadlineTick = 5000u;
    wifi_manager_settings_t s = { .isEnabled = true };
    ASSERT_FALSE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(gWifiReinitDeadlineTick, 5000);
    ASSERT_EQ(g_episode_ends, 0);
}

/* #1602: so does a gate refusal. */
TEST(a_gate_refusal_keeps_a_pending_reset) {
    fresh(true, false);
    gApplyInProgress = true;
    gWifiReinitDeadlineTick = 5000u;
    wifi_manager_settings_t s = { .isEnabled = true };
    ASSERT_FALSE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(gWifiReinitDeadlineTick, 5000);
    ASSERT_EQ(g_episode_ends, 0);
}

int main(void) {
    printf("#1580 r2 a rolled-back settings update leaves the link episode alone\n");
    RUN(a_rolled_back_update_leaves_the_episode_as_it_was);
    RUN(an_accepted_update_abandons_the_episode);
    RUN(an_update_without_reinit_abandons_the_episode);
    RUN(a_gate_refusal_leaves_the_episode_as_it_was);
    RUN(an_accepted_update_cancels_a_pending_reset);
    RUN(an_accepted_disable_cancels_a_pending_reset);
    RUN(a_rolled_back_update_keeps_a_pending_reset);
    RUN(a_gate_refusal_keeps_a_pending_reset);
    return TEST_SUMMARY();
}
