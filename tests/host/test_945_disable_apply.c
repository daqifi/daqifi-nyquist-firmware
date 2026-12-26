/*
 * #945: SYST:COMM:LAN:ENAbled 0 + APPLY must STOP a running radio, and a
 * WiFi setting staged in standby must reach the first power-up.
 *
 * PART 1 -- wifi_manager_UpdateNetworkSettings (spliced verbatim out of
 * wifi_manager.c as gen_945_update.h). A powered disable of a radio whose
 * APPLIED copy was enabled queues one REINIT (its !isEnabled branch stops the
 * AP or STA) without claiming the APPLY gate; a disable in standby, or of a
 * radio already disabled, queues nothing; a failed enqueue rolls the settings
 * back and returns false; a disable still cancels an armed deferred INIT; a
 * WiFi module update's entering and leaving APPLY (FW_UPDATE_REQUESTED set)
 * stay the single gated REINIT with ENAbled 0 (case 11).
 *
 * PART 2 -- ColdInitAdoptRuntimeSettings (spliced as gen_945_cold.h). The
 * first power-up adopts the WHOLE runtime copy, MAC excepted, before MainState
 * ENTRY reads isEnabled: so ENAbled 0 + SAVE in standby keeps the radio off,
 * and ENAbled 1 beside a new name/security/password never brings up the old
 * ones.
 *
 * Not reachable here: the REINIT handler's disable branch itself (its
 * open-handle guard has only the source check check_945_disable_guard.py).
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
static int g_crit_depth;
#define taskENTER_CRITICAL() (g_crit_depth++)
#define taskEXIT_CRITICAL() (g_crit_depth--)

#include "gen_1580_fns.h"

static int g_log_e;
#define LOG_E(...) (g_log_e++)

typedef struct { uint8_t addr[6]; } WDRV_WINC_MAC_ADDR;
typedef struct {
    bool isEnabled;
    bool powerSaveDisabled;
    int networkMode;
    char ssid[33];
    char hostName[33];
    uint8_t rssi_percent;
    int securityMode;
    uint8_t passKeyLength;
    uint8_t passKey[65];
    WDRV_WINC_MAC_ADDR macAddr;
    uint32_t ipAddr;
    uint16_t tcpPort;
    bool ssidHidden;
} wifi_manager_settings_t;
enum { SEC_OPEN = 0, SEC_WPA = 3 };
enum { MODE_STA = 1, MODE_AP = 4 };

enum { STANDBY = 0, POWERED_UP = 1, POWERED_UP_EXT_DOWN = 2 };
typedef struct { int powerState; } tPowerData;
enum { BOARDDATA_POWER_DATA, BOARDDATA_WIFI_SETTINGS };
enum { BOARDRUNTIME_WIFI_SETTINGS };
static tPowerData g_power = { POWERED_UP };
static void *BoardData_Get(int what, int i) { (void)i; return what == BOARDDATA_POWER_DATA ? &g_power : NULL; }
static void BoardData_Set(int what, int i, void *p) { (void)what; (void)i; (void)p; }
static wifi_manager_settings_t g_rt;
static bool g_rt_null;
static void *BoardRunTimeConfig_Get(int what) { (void)what; return g_rt_null ? NULL : &g_rt; }

typedef struct { uint16_t value; } wifi_manager_stateFlag_t;
#define WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED 0x1u
#define WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY 0x2u
static uint8_t GetEventFlagStatus(wifi_manager_stateFlag_t f, uint16_t flag) { return (f.value & flag) != 0; }

static wifi_manager_settings_t g_live;
static struct {
    wifi_manager_stateFlag_t eventFlags;
    wifi_manager_settings_t *pWifiSettings;
} gStateMachineContext = { { 0 }, &g_live };

#define WIFI_APPLY_GATE_TIMEOUT_MS 30000u
static volatile bool gApplyInProgress;
static volatile TickType_t gApplyInProgressDeadlineTick;

typedef enum { WIFI_MANAGER_EVENT_REINIT = 7 } wifi_manager_event_t;
static bool g_queue_full;
static int g_reinits;
static bool SendEvent(wifi_manager_event_t e) {
    if (g_queue_full) return false;
    if (e == WIFI_MANAGER_EVENT_REINIT) g_reinits++;
    return true;
}

static volatile TickType_t gWifiReinitDeadlineTick;
static int g_episode_ends;
static void WincInitFaultEpisodeEndLocked(void) { g_episode_ends++; }

#include "gen_945_update.h"
#include "gen_945_cold.h"

static void open_episode(void) {
    memset(&gStaLink, 0, sizeof(gStaLink));
    uint32_t a, ms;
    (void)StaLinkEpisodeClose(StaLinkGen(), &a, &ms);
    StaLinkEpisodeOpen(StaLinkGen(), true);
    StaLinkNoteAttempt();
}

/* The applied (live) copy: enabled or not, named "OLD", open. */
static void fresh(bool appliedEnabled) {
    memset(&g_live, 0, sizeof(g_live));
    g_live.isEnabled = appliedEnabled;
    strcpy(g_live.ssid, "OLD");
    gStateMachineContext.eventFlags.value = 0;
    gApplyInProgress = false;
    gApplyInProgressDeadlineTick = 0;
    g_queue_full = false;
    g_reinits = 0;
    g_log_e = 0;
    g_power.powerState = POWERED_UP;
    gWifiReinitDeadlineTick = 0;
    g_episode_ends = 0;
    g_crit_depth = 0;
    g_rt_null = false;
    open_episode();
}

static wifi_manager_settings_t disabled_settings(void) {
    wifi_manager_settings_t s;
    memset(&s, 0, sizeof(s));
    s.isEnabled = false;
    strcpy(s.ssid, "NEW");
    return s;
}

/* ---- PART 1: the disable APPLY ---- */

TEST(powered_disable_of_an_enabled_radio_queues_one_stop_and_leaves_the_gate_free) {
    fresh(true);
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_FALSE(gApplyInProgress);
    ASSERT_EQ(gApplyInProgressDeadlineTick, 0);
    ASSERT_FALSE(g_live.isEnabled);
    ASSERT_EQ(g_log_e, 0);
    ASSERT_FALSE(gStaLink.episodeOpen);       /* #1580: applied, so abandoned */
    /* battery-only power counts as powered too */
    fresh(true);
    g_power.powerState = POWERED_UP_EXT_DOWN;
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_FALSE(gApplyInProgress);
}

TEST(disable_in_standby_queues_nothing) {
    fresh(true);
    g_power.powerState = STANDBY;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 0);
    ASSERT_FALSE(gApplyInProgress);
    ASSERT_FALSE(g_live.isEnabled);
}

TEST(disable_of_a_radio_already_disabled_queues_nothing) {
    fresh(false);
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 0);
    ASSERT_FALSE(gApplyInProgress);
    ASSERT_TRUE(strcmp(g_live.ssid, "NEW") == 0);          /* the settings still apply */
}

TEST(enabled_apply_is_unchanged_it_claims_the_gate_and_queues_one_reinit) {
    fresh(false);
    wifi_manager_settings_t s = disabled_settings();
    s.isEnabled = true;
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_TRUE(gApplyInProgress);
    ASSERT_EQ(gApplyInProgressDeadlineTick, 1000u + WIFI_APPLY_GATE_TIMEOUT_MS);
    ASSERT_TRUE(g_live.isEnabled);
}

TEST(a_stop_that_cannot_be_queued_rolls_the_settings_back_and_returns_false) {
    fresh(true);
    g_queue_full = true;
    gWifiReinitDeadlineTick = 5000u;
    const uint32_t gen = gStaLink.gen;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_FALSE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_TRUE(g_live.isEnabled);              /* still running, still says so */
    ASSERT_TRUE(strcmp(g_live.ssid, "OLD") == 0);
    ASSERT_EQ(g_log_e, 1);
    ASSERT_FALSE(gApplyInProgress);             /* never claimed */
    ASSERT_EQ(gWifiReinitDeadlineTick, 5000);   /* nothing changed */
    ASSERT_EQ(g_episode_ends, 0);
    ASSERT_TRUE(gStaLink.episodeOpen);
    ASSERT_EQ(gStaLink.gen, gen);
}

/* The approved named case: a hard reset for a failed init left its deferred
 * INIT armed (ArmHardResetForLocked zeroes the applied isEnabled and sets the
 * deadline). A disable APPLY must cancel it, or the deferred INIT would turn
 * WiFi back on (it sets isEnabled unconditionally). */
TEST(disable_apply_while_a_deferred_init_is_armed_leaves_wifi_off) {
    fresh(false);
    gWifiReinitDeadlineTick = 5000u;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(gWifiReinitDeadlineTick, 0);
    ASSERT_EQ(g_episode_ends, 1);
    ASSERT_FALSE(g_live.isEnabled);
    ASSERT_EQ(g_reinits, 0);   /* its DEINIT is already tearing the radio down */
    ASSERT_FALSE(gApplyInProgress);
}

/* r1 [1]: this case used to end at "leaves the gate alone", which stranded
 * the gate for 30 s -- the earlier APPLY's AP_STARTED / STA_CONNECTED cannot
 * arrive once the radio is stopped, so the next APPLY got -200. The gate is
 * now released by the REINIT's disable branch once the radio is down (as
 * wifi_manager_Deinit does), pinned by check_945_disable_guard.py [1]; that
 * handler is not host-compilable. At ENQUEUE it is still held, deliberately:
 * the earlier APPLY's REINIT is still queued, and freeing the gate here
 * would let a third APPLY stack behind it. */
TEST(disable_while_another_apply_holds_the_gate_queues_the_stop_that_releases_it) {
    fresh(true);
    gApplyInProgress = true;
    gApplyInProgressDeadlineTick = 4242u;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);          /* the stop, whose REINIT releases the gate */
    ASSERT_TRUE(gApplyInProgress);    /* not yet: the earlier REINIT is queued */
    ASSERT_EQ(gApplyInProgressDeadlineTick, 4242);
    ASSERT_FALSE(g_live.isEnabled);   /* what the queued REINITs will read */
}

TEST(disable_with_a_wifi_fw_update_requested_keeps_the_gated_reinit_path) {
    fresh(true);
    gStateMachineContext.eventFlags.value = WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_TRUE(gApplyInProgress);
}

/* Case 11: the WiFi module update. python-core's updater and Core's send
 * LAN:FWUpdate (which sets FW_UPDATE_REQUESTED synchronously, before its reply)
 * and then a bare APPLY, with ENAbled possibly 0.
 * ENTERING: the flag makes it the existing gated REINIT (the bridge entry), so
 * exactly one REINIT and no stop, whether the radio was running or not.
 * LEAVING: REQUESTED is still set (only the REINIT's FW_UPDATE_READY branch
 * clears it), so the leaving APPLY is the same single gated REINIT, whose
 * READY branch queues the DEINIT; no second REINIT races that DEINIT, and
 * ENTRY then starts nothing because the applied isEnabled is 0. */
TEST(wifi_module_update_enter_and_leave_with_enabled_0_take_the_gated_path_and_queue_no_stop) {
    /* entering, radio running (applied copy enabled) */
    fresh(true);
    gStateMachineContext.eventFlags.value = WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_TRUE(gApplyInProgress);
    /* entering, radio already off */
    fresh(false);
    gStateMachineContext.eventFlags.value = WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED;
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_TRUE(gApplyInProgress);
    /* leaving: bridge up (REQUESTED | READY), applied copy 0 from the entry */
    fresh(false);
    gStateMachineContext.eventFlags.value = WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED |
                                            WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY;
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_TRUE(gApplyInProgress);
    ASSERT_FALSE(g_live.isEnabled);
    /* leaving with an applied copy of 1 (entered with ENAbled 1) */
    fresh(true);
    gStateMachineContext.eventFlags.value = WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED |
                                            WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY;
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_TRUE(gApplyInProgress);
    /* a queue-full on the gated path rolls back AND releases the gate */
    fresh(true);
    gStateMachineContext.eventFlags.value = WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED;
    g_queue_full = true;
    ASSERT_FALSE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_FALSE(gApplyInProgress);
    ASSERT_TRUE(g_live.isEnabled);
}

/* ---- PART 2: the first power-up ---- */

static void nvm_boot(bool enabled) {
    memset(&g_live, 0, sizeof(g_live));
    g_live.isEnabled = enabled;
    g_live.networkMode = MODE_AP;
    strcpy(g_live.ssid, "OLD");
    strcpy(g_live.hostName, "OLDHOST");
    g_live.securityMode = SEC_OPEN;
    memcpy(&g_rt, &g_live, sizeof(g_rt));   /* boot seeds both from NVM */
    g_rt_null = false;
    g_crit_depth = 0;
}

TEST(cold_init_adopts_a_standby_disable) {
    nvm_boot(true);
    g_rt.isEnabled = false;                 /* ENAbled 0 (+ SAVE) in standby */
    ColdInitAdoptRuntimeSettings(&g_live);
    ASSERT_FALSE(g_live.isEnabled);
    ASSERT_EQ(g_crit_depth, 0);
}

TEST(cold_init_without_a_runtime_copy_changes_nothing) {
    nvm_boot(true);
    g_rt_null = true;
    ColdInitAdoptRuntimeSettings(&g_live);
    ASSERT_TRUE(g_live.isEnabled);
    ASSERT_TRUE(strcmp(g_live.ssid, "OLD") == 0);
}

/* Case 10: in standby on a board that was off, set a new name, WPA and a
 * password, and ENAbled 1. The first power-up must NEVER start the radio with
 * the old name or the old (open) security. */
TEST(cold_init_never_brings_up_the_old_name_or_security) {
    nvm_boot(false);
    g_live.macAddr.addr[0] = 0xAA;          /* the board's MAC lives in live */
    g_rt.macAddr.addr[0] = 0x11;
    strcpy(g_rt.ssid, "NEWNET");
    strcpy(g_rt.hostName, "NEWHOST");
    g_rt.securityMode = SEC_WPA;
    memcpy(g_rt.passKey, "s3cretpass", 10);
    g_rt.passKeyLength = 10;
    g_rt.isEnabled = true;
    ColdInitAdoptRuntimeSettings(&g_live);
    ASSERT_FALSE(g_live.isEnabled && strcmp(g_live.ssid, "OLD") == 0);
    ASSERT_FALSE(g_live.isEnabled && g_live.securityMode == SEC_OPEN);
    ASSERT_TRUE(g_live.isEnabled);
    ASSERT_TRUE(strcmp(g_live.ssid, "NEWNET") == 0);
    ASSERT_TRUE(strcmp(g_live.hostName, "NEWHOST") == 0);
    ASSERT_EQ(g_live.securityMode, SEC_WPA);
    ASSERT_EQ(g_live.passKeyLength, 10);
    ASSERT_TRUE(memcmp(g_live.passKey, "s3cretpass", 10) == 0);
    ASSERT_EQ(g_live.macAddr.addr[0], 0xAA); /* kept, as APPLY keeps it */
    ASSERT_EQ(g_crit_depth, 0);
}

int main(void) {
    printf("#945 a disable APPLY stops the radio; the first power-up adopts standby settings\n");
    RUN(powered_disable_of_an_enabled_radio_queues_one_stop_and_leaves_the_gate_free);
    RUN(disable_in_standby_queues_nothing);
    RUN(disable_of_a_radio_already_disabled_queues_nothing);
    RUN(enabled_apply_is_unchanged_it_claims_the_gate_and_queues_one_reinit);
    RUN(a_stop_that_cannot_be_queued_rolls_the_settings_back_and_returns_false);
    RUN(disable_apply_while_a_deferred_init_is_armed_leaves_wifi_off);
    RUN(disable_while_another_apply_holds_the_gate_queues_the_stop_that_releases_it);
    RUN(disable_with_a_wifi_fw_update_requested_keeps_the_gated_reinit_path);
    RUN(wifi_module_update_enter_and_leave_with_enabled_0_take_the_gated_path_and_queue_no_stop);
    RUN(cold_init_adopts_a_standby_disable);
    RUN(cold_init_without_a_runtime_copy_changes_nothing);
    RUN(cold_init_never_brings_up_the_old_name_or_security);
    return TEST_SUMMARY();
}
