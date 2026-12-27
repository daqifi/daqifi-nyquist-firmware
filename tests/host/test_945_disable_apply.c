/*
 * #945: SYST:COMM:LAN:ENAbled 0 + APPLY must STOP a running radio, and a
 * WiFi setting staged in standby must reach the first power-up.
 *
 * PART 1 -- wifi_manager_UpdateNetworkSettings and wifi_manager_Deinit
 * (spliced verbatim out of wifi_manager.c as gen_945_update.h). A powered
 * disable of a radio whose APPLIED copy was enabled takes the deinit path --
 * standby's and LAN:POWer 0's: one DEINIT, no REINIT, the gate released; a
 * disable in standby, or of a radio already disabled, queues nothing; a
 * failed enqueue rolls the settings back and returns false; a disable still
 * cancels an armed deferred INIT; a WiFi module update's entering and leaving
 * APPLY (FW_UPDATE_REQUESTED set) stay the single gated REINIT (case 11).
 *
 * ORDER -- what the WifiTask then does with the queue is MODELLED (run_queue),
 * not spliced: MainState is not host-compilable. The Makefile pins each rule
 * the model uses against the firmware text: DEINIT and the REINIT fresh-init
 * fallback transition to MainState; a transition runs EXIT, which resets the
 * queue, then ENTRY, which queues INIT iff isEnabled; REINIT's !isEnabled
 * branch stops the radio and leaves the gate alone; the steady state an INIT
 * or a reconfigure reaches (AP_STARTED / STA_CONNECTED) releases the gate.
 *
 * PART 2 -- ColdInitAdoptRuntimeSettings (spliced as gen_945_cold.h). The
 * first power-up adopts the WHOLE runtime copy, MAC excepted, before MainState
 * ENTRY reads isEnabled: so ENAbled 0 + SAVE in standby keeps the radio off,
 * and ENAbled 1 beside a new name/security/password never brings up the old
 * ones.
 *
 * PART 3 (#1764) -- StandbyReinitAdoptAndRequest (spliced into gen_945_cold.h
 * with StandbyReinitRequestLocked): the warm standby->powered re-init adopts
 * the same whole copy, MAC kept, inside the critical section that takes the
 * bring-up request. These cases RUN the real code.
 *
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
/* Preemption: another task's whole command runs at one chosen point, once --
 * leaving the first outermost critical section (HOOK_CRIT), inside
 * BoardData_Set i.e. after an update's settings copy (HOOK_COPIED), right
 * after a DEINIT is queued (HOOK_QUEUED), or while Iperf2_Stop blocks. */
enum { HOOK_NONE, HOOK_CRIT, HOOK_COPIED, HOOK_QUEUED, HOOK_IPERF };
static int g_hook_at;
static void (*g_hook)(void);
static void fire(int at) {
    if (g_hook_at == at && g_hook != NULL) { void (*f)(void) = g_hook; g_hook = NULL; f(); }
}
#define taskENTER_CRITICAL() (g_crit_depth++)
#define taskEXIT_CRITICAL() do { if (--g_crit_depth == 0) fire(HOOK_CRIT); } while (0)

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
static void fire(int at);
static void BoardData_Set(int what, int i, void *p) { (void)what; (void)i; (void)p; fire(HOOK_COPIED); }
static wifi_manager_settings_t g_rt;
static bool g_rt_null;
static void *BoardRunTimeConfig_Get(int what) { (void)what; return g_rt_null ? NULL : &g_rt; }

typedef struct { uint16_t value; } wifi_manager_stateFlag_t;
#define WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED 0x1u
#define WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY 0x2u
static uint8_t GetEventFlagStatus(wifi_manager_stateFlag_t f, uint16_t flag) { return (f.value & flag) != 0; }

static wifi_manager_settings_t g_live;
typedef int DRV_HANDLE;
#define DRV_HANDLE_INVALID (-1)
typedef struct {
    wifi_manager_stateFlag_t eventFlags;
    wifi_manager_settings_t *pWifiSettings;
    DRV_HANDLE wdrvHandle;
} stateMachineInst_t;
static stateMachineInst_t gStateMachineContext = { { 0 }, &g_live, DRV_HANDLE_INVALID };

/* DisableBssDisconnect's dependencies (the REINIT !isEnabled disconnect) */
#define WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING (1u << 10)
static void SetEventFlag(wifi_manager_stateFlag_t *f, uint16_t flag) { f->value |= flag; }
static void ResetEventFlag(wifi_manager_stateFlag_t *f, uint16_t flag) { f->value &= (uint16_t)~flag; }
typedef enum {
    WDRV_WINC_STATUS_OK, WDRV_WINC_STATUS_REQUEST_ERROR,
    WDRV_WINC_STATUS_INVALID_ARG, WDRV_WINC_STATUS_DISCONNECT_FAIL
} WDRV_WINC_STATUS;
static int g_disc_calls;
static WDRV_WINC_STATUS g_disc_status;  /* what an OPEN handle's disconnect returns */
static WDRV_WINC_STATUS WDRV_WINC_BSSDisconnect(DRV_HANDLE h) {
    g_disc_calls++;
    return h == DRV_HANDLE_INVALID ? WDRV_WINC_STATUS_INVALID_ARG   /* wdrv_winc_sta.c:489 */
                                   : g_disc_status;
}

#define WIFI_APPLY_GATE_TIMEOUT_MS 30000u
static volatile bool gApplyInProgress;
static volatile TickType_t gApplyInProgressDeadlineTick;

typedef enum {
    WIFI_MANAGER_EVENT_REINIT = 7, WIFI_MANAGER_EVENT_DEINIT, WIFI_MANAGER_EVENT_INIT
} wifi_manager_event_t;
static bool g_queue_full;
static int g_reinits, g_deinits;
static wifi_manager_event_t g_q[32];
static int g_qn;
/* g_queue_full: the enqueue fails outright (the real SendEvent's forced
 * re-send failed too). g_queue_stalled: the WifiTask is not draining, so the
 * queue stays full; the real SendEvent then drops the stale events and forces
 * a lifecycle event in (pinned by the Makefile). */
static bool g_queue_stalled;
static bool SendEvent(wifi_manager_event_t e) {
    if (g_queue_full) return false;
    if (g_queue_stalled) { g_qn = 0; g_queue_stalled = false; }
    if (g_qn == 32) return false;
    if (e == WIFI_MANAGER_EVENT_REINIT) g_reinits++;
    if (e == WIFI_MANAGER_EVENT_DEINIT) g_deinits++;
    g_q[g_qn++] = e;
    if (e == WIFI_MANAGER_EVENT_DEINIT) fire(HOOK_QUEUED);
    return true;
}

static volatile TickType_t gWifiReinitDeadlineTick;
static int g_episode_ends;
static void WincInitFaultEpisodeEndLocked(void) { g_episode_ends++; }

/* wifi_manager_Deinit's other dependencies */
static int g_iperf_stops, g_link_invalidations, g_send_reasons_taken;
static uint32_t gRxResetHandled, g_hif_rx_requests;
static void Iperf2_Stop(void) { g_iperf_stops++; fire(HOOK_IPERF); }
static uint32_t hif_rx_reset_requests(void) { return g_hif_rx_requests; }
static const char *hif_take_send_reset_reason(void) { g_send_reasons_taken++; return NULL; }
static void InvalidateStaLinkState(void) { g_link_invalidations++; }

static volatile bool gWincDeepPowerOff;
static bool StandbyReinitRequestLocked(bool userEnabled);
static void ColdInitAdoptRuntimeSettings(wifi_manager_settings_t *pLive);

#include "gen_945_update.h"
#include "gen_945_cold.h"

/* ---- the WifiTask model (rules pinned by the Makefile) ---- */
static bool g_radio_on;
static char g_radio_ssid[33];
static int g_radio_on_with_f;  /* times a radio came up named "F" */
static void radio_up(void) {
    g_radio_on = true;
    gStateMachineContext.wdrvHandle = 1;        /* INIT opened the driver */
    strcpy(g_radio_ssid, g_live.ssid);
    if (strcmp(g_live.ssid, "F") == 0) g_radio_on_with_f++;
    gApplyInProgressDeadlineTick = 0;   /* AP_STARTED / STA_CONNECTED */
    gApplyInProgress = false;
}
static void transition(void) {          /* EXIT resets the queue, then ENTRY */
    g_qn = 0;
    gStateMachineContext.wdrvHandle = DRV_HANDLE_INVALID;  /* DEINIT/ENTRY; flags kept */
    if (g_live.isEnabled) SendEvent(WIFI_MANAGER_EVENT_INIT);
}
static void run_queue(void) {
    while (g_qn > 0) {
        wifi_manager_event_t e = g_q[0];
        memmove(g_q, g_q + 1, (size_t)(--g_qn) * sizeof(g_q[0]));
        if (e == WIFI_MANAGER_EVENT_DEINIT) {
            g_radio_on = false;
            transition();
        } else if (e == WIFI_MANAGER_EVENT_INIT) {
            if (g_live.isEnabled) radio_up();   /* #1602: not if disabled meanwhile */
        } else if (!g_live.isEnabled) {
            DisableBssDisconnect(&gStateMachineContext);  /* the real code */
            g_radio_on = false;                 /* REINIT !isEnabled branch */
        } else if (g_radio_on) {
            radio_up();                         /* REINIT reconfigure */
        } else {
            transition();                       /* REINIT fresh-init fallback */
        }
    }
}
/* DEINIT re-queued behind the events after it (driver BUSY) */
static void deinit_requeued_behind(void) {
    for (int i = 0; i < g_qn; i++) {
        if (g_q[i] == WIFI_MANAGER_EVENT_DEINIT) {
            memmove(g_q + i, g_q + i + 1, (size_t)(g_qn - i - 1) * sizeof(g_q[0]));
            g_q[g_qn - 1] = WIFI_MANAGER_EVENT_DEINIT;
            return;
        }
    }
}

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
    /* open if the radio is up; OFF means a #945 disable's DEINIT closed it */
    gStateMachineContext.wdrvHandle = appliedEnabled ? 1 : DRV_HANDLE_INVALID;
    g_disc_calls = 0;
    g_disc_status = WDRV_WINC_STATUS_OK;
    gApplyInProgress = false;
    gApplyInProgressDeadlineTick = 0;
    g_queue_full = false;
    g_queue_stalled = false;
    g_reinits = 0;
    g_deinits = 0;
    g_qn = 0;
    g_iperf_stops = g_link_invalidations = g_send_reasons_taken = 0;
    g_hif_rx_requests = 7u;
    gRxResetHandled = 0;
    g_radio_on = appliedEnabled;
    strcpy(g_radio_ssid, appliedEnabled ? "OLD" : "");
    g_radio_on_with_f = 0;
    g_hook_at = HOOK_NONE;
    g_hook = NULL;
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

static wifi_manager_settings_t enabled_settings(const char *ssid) {
    wifi_manager_settings_t s = disabled_settings();
    s.isEnabled = true;
    strcpy(s.ssid, ssid);
    return s;
}

TEST(powered_disable_of_an_enabled_radio_takes_the_deinit_path) {
    fresh(true);
    gApplyInProgress = false;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_deinits, 1);
    ASSERT_EQ(g_reinits, 0);
    ASSERT_EQ(g_iperf_stops, 1);              /* Deinit's teardown, whole */
    ASSERT_EQ(g_link_invalidations, 1);
    ASSERT_EQ(gRxResetHandled, 7u);           /* #881 requests cleared */
    ASSERT_EQ(g_send_reasons_taken, 1);
    ASSERT_FALSE(gApplyInProgress);
    ASSERT_FALSE(g_live.isEnabled);
    ASSERT_EQ(g_log_e, 0);
    ASSERT_EQ(g_crit_depth, 0);
    ASSERT_FALSE(gStaLink.episodeOpen);       /* #1580: applied, so abandoned */
    run_queue();
    ASSERT_FALSE(g_radio_on);                 /* ENTRY queued no INIT */
    ASSERT_EQ(g_qn, 0);
    /* battery-only power counts as powered too */
    fresh(true);
    g_power.powerState = POWERED_UP_EXT_DOWN;
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_deinits, 1);
    ASSERT_EQ(g_reinits, 0);
}

TEST(disable_in_standby_queues_nothing) {
    fresh(true);
    g_power.powerState = STANDBY;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_qn, 0);
    ASSERT_EQ(g_iperf_stops, 0);
    ASSERT_FALSE(gApplyInProgress);
    ASSERT_FALSE(g_live.isEnabled);
}

TEST(disable_of_a_radio_already_disabled_queues_nothing) {
    fresh(false);
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_qn, 0);
    ASSERT_EQ(g_iperf_stops, 0);
    ASSERT_TRUE(strcmp(g_live.ssid, "NEW") == 0);          /* the settings still apply */
}

TEST(enabled_apply_is_unchanged_it_claims_the_gate_and_queues_one_reinit) {
    fresh(false);
    wifi_manager_settings_t s = enabled_settings("NEW");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_EQ(g_deinits, 0);
    ASSERT_TRUE(gApplyInProgress);
    ASSERT_EQ(gApplyInProgressDeadlineTick, 1000u + WIFI_APPLY_GATE_TIMEOUT_MS);
    ASSERT_TRUE(g_live.isEnabled);
}

/* "false means no state changed" for the settings: the radio runs on, so the
 * applied copy goes back to what it runs with. */
TEST(a_stop_that_cannot_be_queued_rolls_the_settings_back_and_returns_false) {
    fresh(true);
    g_queue_full = true;
    gApplyInProgress = true;                    /* another APPLY's claim */
    gApplyInProgressDeadlineTick = 4242u;
    const uint32_t gen = gStaLink.gen;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_FALSE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_TRUE(g_live.isEnabled);              /* still running, still says so */
    ASSERT_TRUE(strcmp(g_live.ssid, "OLD") == 0);
    ASSERT_EQ(g_log_e, 1);
    ASSERT_TRUE(gApplyInProgress);              /* r3: DEINIT is queued first, */
    ASSERT_EQ(gApplyInProgressDeadlineTick, 4242);  /* so nothing else changed */
    ASSERT_EQ(g_iperf_stops, 1);    /* except iperf2, stopped before the chip */
    ASSERT_EQ(g_link_invalidations, 0);
    ASSERT_EQ(gRxResetHandled, 0);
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
    ASSERT_EQ(g_qn, 0);        /* its DEINIT is already tearing the radio down */
    ASSERT_FALSE(gApplyInProgress);
}

/* Gate: another client's enabled APPLY ("F") holds it, its REINIT queued.
 * The disable is accepted and frees that claim -- the claimed APPLY is
 * superseded (its isEnabled is overwritten with 0), so its radio never
 * comes up, and the gate is not stranded: the next APPLY is accepted. */
TEST(disable_during_another_apply_neither_strands_the_gate_nor_lets_that_apply_run) {
    fresh(true);
    wifi_manager_settings_t f = enabled_settings("F");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&f));
    ASSERT_TRUE(gApplyInProgress);
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_FALSE(gApplyInProgress);           /* released by Deinit, not stranded */
    ASSERT_EQ(gApplyInProgressDeadlineTick, 0);
    run_queue();
    ASSERT_FALSE(g_radio_on);
    ASSERT_EQ(g_radio_on_with_f, 0);          /* the superseded APPLY never ran */
    wifi_manager_settings_t n = enabled_settings("N");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&n));   /* no -200 */
    run_queue();
    ASSERT_TRUE(g_radio_on);
    ASSERT_TRUE(strcmp(g_radio_ssid, "N") == 0);
    ASSERT_FALSE(gApplyInProgress);
}

/* A disable that stops nothing touches no claim. */
TEST(a_disable_that_stops_nothing_leaves_another_claim_alone) {
    fresh(false);
    gApplyInProgress = true;
    gApplyInProgressDeadlineTick = 4242u;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_TRUE(gApplyInProgress);
    ASSERT_EQ(gApplyInProgressDeadlineTick, 4242);
    fresh(true);
    g_power.powerState = STANDBY;
    gApplyInProgress = true;
    gApplyInProgressDeadlineTick = 4242u;
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_TRUE(gApplyInProgress);
    ASSERT_EQ(gApplyInProgressDeadlineTick, 4242);
}

/* ORDER (3a): ENAbled 0 + APPLY, then ENAbled 1 + APPLY with new settings
 * while the DEINIT is still queued: [DEINIT, REINIT]. DEINIT's transition
 * flushes the REINIT, and ENTRY reads isEnabled 1 -> INIT -> ON, new. */
TEST(off_then_on_while_the_deinit_is_queued_ends_on_with_the_new_settings) {
    fresh(true);
    wifi_manager_settings_t off = disabled_settings(), on = enabled_settings("NEW2");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&on));
    ASSERT_EQ(g_qn, 2);
    ASSERT_EQ(g_q[0], WIFI_MANAGER_EVENT_DEINIT);
    ASSERT_EQ(g_q[1], WIFI_MANAGER_EVENT_REINIT);
    run_queue();
    ASSERT_TRUE(g_radio_on);
    ASSERT_TRUE(strcmp(g_radio_ssid, "NEW2") == 0);
    ASSERT_FALSE(gApplyInProgress);
}

/* ...while the DEINIT runs: driver BUSY re-queues it behind the REINIT,
 * [REINIT, DEINIT]. The REINIT reconfigures, DEINIT tears down, ENTRY reads
 * isEnabled 1 -> INIT -> ON, new. */
TEST(off_then_on_while_the_deinit_runs_ends_on_with_the_new_settings) {
    fresh(true);
    wifi_manager_settings_t off = disabled_settings(), on = enabled_settings("NEW2");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&on));
    deinit_requeued_behind();
    ASSERT_EQ(g_q[0], WIFI_MANAGER_EVENT_REINIT);
    run_queue();
    ASSERT_TRUE(g_radio_on);
    ASSERT_TRUE(strcmp(g_radio_ssid, "NEW2") == 0);
    ASSERT_FALSE(gApplyInProgress);
}

/* ...after it ran: [REINIT] on a closed driver takes the fresh-INIT path. */
TEST(off_then_on_after_the_deinit_ran_takes_the_fresh_init_path) {
    fresh(true);
    wifi_manager_settings_t off = disabled_settings(), on = enabled_settings("NEW2");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
    run_queue();
    ASSERT_FALSE(g_radio_on);
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&on));
    run_queue();
    ASSERT_TRUE(g_radio_on);
    ASSERT_TRUE(strcmp(g_radio_ssid, "NEW2") == 0);
}

/* ORDER (3b): on, off, on, off before the WifiTask runs, from ON and from
 * OFF. Each off releases the gate the on before it claimed, so every command
 * is accepted: [REINIT, DEINIT, REINIT, DEINIT]. The first REINIT reads
 * isEnabled 0 and stops; the first DEINIT's transition flushes the rest and
 * ENTRY reads isEnabled 0. Ends OFF, gate free. */
TEST(on_off_on_off_in_quick_succession_ends_off) {
    for (int start = 0; start < 2; start++) {
        fresh(start == 1);
        wifi_manager_settings_t on = enabled_settings("NEW2"), off = disabled_settings();
        ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&on));
        ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
        ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&on));
        ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
        ASSERT_EQ(g_deinits, 2);
        run_queue();
        ASSERT_FALSE(g_radio_on);
        ASSERT_FALSE(gApplyInProgress);
        ASSERT_EQ(g_qn, 0);
    }
}

/* LAST WRITER WINS. A TCP enabled APPLY ("T", WifiTask, priority 2) claims
 * the gate; a USB disable (priority 7) preempts it before its settings copy
 * and runs whole (DEINIT, the claim released). The TCP APPLY resumes, copies
 * isEnabled 1 and queues its REINIT: [DEINIT, REINIT] -> ON, "T". */
static void usb_disable(void) {
    wifi_manager_settings_t off = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
}
TEST(a_tcp_apply_preempted_before_its_copy_by_a_usb_disable_ends_on) {
    fresh(true);
    g_hook_at = HOOK_CRIT;
    g_hook = usb_disable;
    wifi_manager_settings_t t = enabled_settings("T");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&t));
    ASSERT_TRUE(g_hook == NULL);              /* the disable did run inside */
    ASSERT_EQ(g_deinits, 1);
    ASSERT_EQ(g_q[0], WIFI_MANAGER_EVENT_DEINIT);
    ASSERT_EQ(g_q[1], WIFI_MANAGER_EVENT_REINIT);
    run_queue();
    ASSERT_TRUE(g_radio_on);
    ASSERT_TRUE(strcmp(g_radio_ssid, "T") == 0);
    ASSERT_FALSE(gApplyInProgress);
}

/* The same race one step later: preempted AFTER its copy, before its REINIT
 * is queued. The disable's copy is now the last write, so it ends OFF even
 * though the TCP APPLY returns last: the final state is the last settings
 * copy's, not the last reply's. */
TEST(a_tcp_apply_preempted_after_its_copy_by_a_usb_disable_ends_off) {
    fresh(true);
    g_hook_at = HOOK_COPIED;
    g_hook = usb_disable;
    wifi_manager_settings_t t = enabled_settings("T");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&t));
    ASSERT_TRUE(g_hook == NULL);
    run_queue();
    ASSERT_FALSE(g_radio_on);
    ASSERT_FALSE(gApplyInProgress);
}

/* A USB enable ("U") preempts a TCP disable after its DEINIT is queued and
 * before DeinitCommit: the enable copied last, so it must end ON. (If
 * DeinitCommit rewrote isEnabled 0 it would end OFF.) */
static void usb_enable(void) {
    wifi_manager_settings_t u = enabled_settings("U");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&u));
}
TEST(a_usb_enable_preempting_a_disable_after_its_deinit_is_queued_ends_on) {
    fresh(true);
    g_hook_at = HOOK_QUEUED;
    g_hook = usb_enable;
    wifi_manager_settings_t off = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
    ASSERT_TRUE(g_hook == NULL);
    ASSERT_EQ(g_q[0], WIFI_MANAGER_EVENT_DEINIT);
    ASSERT_EQ(g_q[1], WIFI_MANAGER_EVENT_REINIT);
    run_queue();
    ASSERT_TRUE(g_radio_on);
    ASSERT_TRUE(strcmp(g_radio_ssid, "U") == 0);
}

/* A TCP enable that runs whole while a USB disable waits in Iperf2_Stop
 * (after the disable's copy, before its DEINIT): it copied last -> ON. */
static void tcp_enable(void) {
    wifi_manager_settings_t t = enabled_settings("T");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&t));
}
TEST(an_enable_that_runs_while_a_disable_waits_in_iperf2_stop_ends_on) {
    fresh(true);
    g_hook_at = HOOK_IPERF;
    g_hook = tcp_enable;
    wifi_manager_settings_t off = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
    ASSERT_TRUE(g_hook == NULL);
    ASSERT_EQ(g_q[0], WIFI_MANAGER_EVENT_REINIT);
    ASSERT_EQ(g_q[1], WIFI_MANAGER_EVENT_DEINIT);
    run_queue();
    ASSERT_TRUE(g_radio_on);
    ASSERT_TRUE(strcmp(g_radio_ssid, "T") == 0);
}

/* fw1762 r4: after a #945 disable (driver closed), ENAbled 1 + APPLY +
 * ENAbled 0 + APPLY in one USB write queues [REINIT, DEINIT] with isEnabled 0.
 * The REINIT's disable branch must not disconnect a closed handle: no
 * TEARDOWN_PENDING (a stale one is cleared) and no LOG_E. */
TEST(an_on_off_burst_after_a_disable_disconnects_nothing_and_logs_nothing) {
    fresh(true);
    wifi_manager_settings_t off = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
    run_queue();
    ASSERT_EQ(gStateMachineContext.wdrvHandle, DRV_HANDLE_INVALID);
    SetEventFlag(&gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
    g_disc_calls = 0;
    g_log_e = 0;
    wifi_manager_settings_t on = enabled_settings("B");
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&on));
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
    ASSERT_EQ(g_qn, 2);
    ASSERT_EQ(g_q[0], WIFI_MANAGER_EVENT_REINIT);
    ASSERT_EQ(g_q[1], WIFI_MANAGER_EVENT_DEINIT);
    run_queue();
    ASSERT_FALSE(g_radio_on);
    ASSERT_EQ(g_disc_calls, 0);
    ASSERT_FALSE(gStateMachineContext.eventFlags.value & WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
    ASSERT_EQ(g_log_e, 0);
}

/* Control for the case above: on an OPEN handle the same branch still records
 * a failed disconnect (TEARDOWN_PENDING + LOG_E) and clears on success. */
TEST(the_disable_disconnect_on_an_open_handle_keeps_its_1060_record) {
    fresh(true);
    g_disc_status = WDRV_WINC_STATUS_DISCONNECT_FAIL;
    DisableBssDisconnect(&gStateMachineContext);
    ASSERT_EQ(g_disc_calls, 1);
    ASSERT_TRUE(gStateMachineContext.eventFlags.value & WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
    ASSERT_EQ(g_log_e, 1);
    g_disc_status = WDRV_WINC_STATUS_REQUEST_ERROR;
    DisableBssDisconnect(&gStateMachineContext);
    ASSERT_FALSE(gStateMachineContext.eventFlags.value & WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
    ASSERT_EQ(g_log_e, 1);
    ASSERT_EQ(g_crit_depth, 0);
}

/* A WifiTask that does not drain for SECONDS (bench, main: an INIT retry loop
 * under SPI contention) does not refuse the stop: SendEvent waits 20 ms,
 * drops the stale events and forces the DEINIT in, so the APPLY is accepted,
 * the state commits only now, and the radio goes off when the task resumes.
 * Nothing retries, so a one-shot g_queue_full is the whole refused case. */
TEST(a_disable_while_the_wifi_task_stalls_is_accepted_and_ends_off) {
    fresh(true);
    for (int i = 0; i < 20; i++) g_q[g_qn++] = WIFI_MANAGER_EVENT_INIT;
    g_queue_stalled = true;
    gApplyInProgress = true;                    /* another APPLY's claim */
    gApplyInProgressDeadlineTick = 4242u;
    wifi_manager_settings_t off = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
    ASSERT_EQ(g_qn, 1);
    ASSERT_EQ(g_q[0], WIFI_MANAGER_EVENT_DEINIT);
    ASSERT_FALSE(g_live.isEnabled);
    ASSERT_FALSE(gApplyInProgress);
    ASSERT_TRUE(g_radio_on);                    /* until the task resumes */
    run_queue();
    ASSERT_FALSE(g_radio_on);
    ASSERT_EQ(g_qn, 0);
    ASSERT_EQ(g_log_e, 0);
}

/* Refused (the forced re-send failed too): old settings, false (-200), and
 * nothing pending, so a later drain leaves the radio on and a retry after it
 * is accepted -- no dependence on a later drain. */
TEST(a_refused_disable_leaves_nothing_pending_and_a_retry_is_accepted) {
    fresh(true);
    g_queue_full = true;
    wifi_manager_settings_t off = disabled_settings();
    ASSERT_FALSE(wifi_manager_UpdateNetworkSettings(&off));
    ASSERT_TRUE(g_live.isEnabled);
    ASSERT_TRUE(strcmp(g_live.ssid, "OLD") == 0);
    g_queue_full = false;
    run_queue();
    ASSERT_TRUE(g_radio_on);
    ASSERT_TRUE(g_live.isEnabled);
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&off));
    run_queue();
    ASSERT_FALSE(g_radio_on);
}

TEST(disable_with_a_wifi_fw_update_requested_keeps_the_gated_reinit_path) {
    fresh(true);
    gStateMachineContext.eventFlags.value = WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED;
    wifi_manager_settings_t s = disabled_settings();
    ASSERT_TRUE(wifi_manager_UpdateNetworkSettings(&s));
    ASSERT_EQ(g_reinits, 1);
    ASSERT_EQ(g_deinits, 0);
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
    ASSERT_EQ(g_deinits, 0);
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
    ASSERT_EQ(g_deinits, 0);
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

/* ---- PART 3 (#1764): the warm standby->powered re-init ---- */

/* The state-machine copy as the standby Deinit leaves it: isEnabled 0, the
 * applied open AP with the MAC-suffixed default name, the chip's MAC, a
 * deep-power-down latch and a pending deferred INIT to cancel. The runtime
 * copy starts equal to what was applied (enabled), with a factory-zero MAC. */
static void warm_standby(void) {
    memset(&g_live, 0, sizeof(g_live));
    g_live.networkMode = MODE_AP;
    strcpy(g_live.ssid, "DAQiFi-95A7");
    strcpy(g_live.hostName, "DAQiFi-95A7");
    g_live.securityMode = SEC_OPEN;
    g_live.ipAddr = 0xC0A80101u;
    g_live.tcpPort = 9760;
    memcpy(g_live.macAddr.addr, "\xAA\xBB\xCC\xDD\x95\xA7", 6);
    memcpy(&g_rt, &g_live, sizeof(g_rt));
    g_rt.isEnabled = true;
    memset(&g_rt.macAddr, 0, sizeof(g_rt.macAddr));
    g_live.isEnabled = false;               /* Deinit zeroed it */
    g_rt_null = false;
    g_crit_depth = 0;
    gWincDeepPowerOff = true;
    gWifiReinitDeadlineTick = 1234u;
    gStateMachineContext.pWifiSettings = &g_live;
    g_hook_at = HOOK_NONE;
    g_hook = NULL;
}
static void assert_mac_kept(void) {
    ASSERT_TRUE(memcmp(g_live.macAddr.addr, "\xAA\xBB\xCC\xDD\x95\xA7", 6) == 0);
}

/* The #1764 sequence: SECurity 3 + PASs + ENAbled 1 staged in standby, no
 * APPLY, then POW 1. The radio must come up WPA, never open. */
TEST(warm_reinit_adopts_wpa_staged_in_standby) {
    warm_standby();
    g_rt.securityMode = SEC_WPA;
    memcpy(g_rt.passKey, "s3cretpass", 10);
    g_rt.passKeyLength = 10;
    ASSERT_TRUE(StandbyReinitAdoptAndRequest());
    ASSERT_FALSE(g_live.isEnabled && g_live.securityMode == SEC_OPEN);
    ASSERT_TRUE(g_live.isEnabled);
    ASSERT_EQ(g_live.securityMode, SEC_WPA);
    ASSERT_EQ(g_live.passKeyLength, 10);
    ASSERT_TRUE(memcmp(g_live.passKey, "s3cretpass", 10) == 0);
    assert_mac_kept();
}

TEST(warm_reinit_adopts_a_new_network_name) {
    warm_standby();
    strcpy(g_rt.ssid, "NEWNET");
    strcpy(g_rt.hostName, "NEWHOST");
    ASSERT_TRUE(StandbyReinitAdoptAndRequest());
    ASSERT_TRUE(strcmp(g_live.ssid, "NEWNET") == 0);
    ASSERT_TRUE(strcmp(g_live.hostName, "NEWHOST") == 0);
}

TEST(warm_reinit_adopts_a_mode_change_both_ways) {
    warm_standby();
    g_rt.networkMode = MODE_STA;            /* AP -> STA */
    ASSERT_TRUE(StandbyReinitAdoptAndRequest());
    ASSERT_EQ(g_live.networkMode, MODE_STA);
    warm_standby();
    g_live.networkMode = MODE_STA;          /* STA -> AP */
    g_rt.networkMode = MODE_AP;
    ASSERT_TRUE(StandbyReinitAdoptAndRequest());
    ASSERT_EQ(g_live.networkMode, MODE_AP);
}

TEST(warm_reinit_keeps_unchanged_settings_and_the_mac) {
    warm_standby();
    ASSERT_TRUE(StandbyReinitAdoptAndRequest());
    ASSERT_EQ(g_live.networkMode, MODE_AP);
    ASSERT_TRUE(strcmp(g_live.ssid, "DAQiFi-95A7") == 0);
    ASSERT_TRUE(strcmp(g_live.hostName, "DAQiFi-95A7") == 0);
    ASSERT_EQ(g_live.securityMode, SEC_OPEN);
    ASSERT_EQ(g_live.ipAddr, 0xC0A80101u);
    ASSERT_EQ(g_live.tcpPort, 9760);
    assert_mac_kept();                      /* not the runtime copy's zero */
    ASSERT_TRUE(g_live.isEnabled);
    ASSERT_FALSE(gWincDeepPowerOff);
    ASSERT_EQ(gWifiReinitDeadlineTick, 0);
}

TEST(warm_reinit_disabled_stays_off_but_still_adopts) {
    warm_standby();
    g_rt.isEnabled = false;
    g_rt.securityMode = SEC_WPA;
    strcpy(g_rt.ssid, "NEWNET");
    ASSERT_FALSE(StandbyReinitAdoptAndRequest());
    ASSERT_FALSE(g_live.isEnabled);
    ASSERT_EQ(g_live.securityMode, SEC_WPA);
    ASSERT_TRUE(strcmp(g_live.ssid, "NEWNET") == 0);
    assert_mac_kept();
    ASSERT_EQ(gWifiReinitDeadlineTick, 0);  /* cancelled regardless */
}

/* A preempting task can run only where the critical-section depth returns to
 * 0. There must be exactly one such point, after both the adopt and the
 * request: never isEnabled 1 with the latch still set or the deferred INIT
 * still armed. */
static int g_zero_exits;
static bool g_saw_enabled_before_request;
static void at_zero_exit(void) {
    g_zero_exits++;
    if (g_live.isEnabled && (gWincDeepPowerOff || gWifiReinitDeadlineTick != 0)) {
        g_saw_enabled_before_request = true;
    }
    if (g_zero_exits < 4) { g_hook = at_zero_exit; }   /* re-arm: count them */
}
TEST(warm_reinit_copy_and_request_share_one_balanced_critical_section) {
    warm_standby();
    g_zero_exits = 0;
    g_saw_enabled_before_request = false;
    g_hook_at = HOOK_CRIT;
    g_hook = at_zero_exit;
    ASSERT_TRUE(StandbyReinitAdoptAndRequest());
    ASSERT_EQ(g_crit_depth, 0);
    ASSERT_EQ(g_zero_exits, 1);
    ASSERT_FALSE(g_saw_enabled_before_request);
    ASSERT_TRUE(g_live.isEnabled);
}

TEST(warm_reinit_without_a_runtime_copy_changes_nothing) {
    warm_standby();
    g_rt_null = true;
    ASSERT_FALSE(StandbyReinitAdoptAndRequest());
    ASSERT_FALSE(g_live.isEnabled);
    ASSERT_TRUE(strcmp(g_live.ssid, "DAQiFi-95A7") == 0);
    ASSERT_EQ(g_live.securityMode, SEC_OPEN);
    assert_mac_kept();
    ASSERT_EQ(gWifiReinitDeadlineTick, 0);
    ASSERT_EQ(g_crit_depth, 0);
}

int main(void) {
    printf("#945 a disable APPLY stops the radio; the first power-up adopts standby settings\n");
    RUN(powered_disable_of_an_enabled_radio_takes_the_deinit_path);
    RUN(disable_in_standby_queues_nothing);
    RUN(disable_of_a_radio_already_disabled_queues_nothing);
    RUN(enabled_apply_is_unchanged_it_claims_the_gate_and_queues_one_reinit);
    RUN(a_stop_that_cannot_be_queued_rolls_the_settings_back_and_returns_false);
    RUN(disable_apply_while_a_deferred_init_is_armed_leaves_wifi_off);
    RUN(disable_during_another_apply_neither_strands_the_gate_nor_lets_that_apply_run);
    RUN(a_disable_that_stops_nothing_leaves_another_claim_alone);
    RUN(off_then_on_while_the_deinit_is_queued_ends_on_with_the_new_settings);
    RUN(off_then_on_while_the_deinit_runs_ends_on_with_the_new_settings);
    RUN(off_then_on_after_the_deinit_ran_takes_the_fresh_init_path);
    RUN(on_off_on_off_in_quick_succession_ends_off);
    RUN(a_tcp_apply_preempted_before_its_copy_by_a_usb_disable_ends_on);
    RUN(a_tcp_apply_preempted_after_its_copy_by_a_usb_disable_ends_off);
    RUN(a_usb_enable_preempting_a_disable_after_its_deinit_is_queued_ends_on);
    RUN(an_enable_that_runs_while_a_disable_waits_in_iperf2_stop_ends_on);
    RUN(an_on_off_burst_after_a_disable_disconnects_nothing_and_logs_nothing);
    RUN(the_disable_disconnect_on_an_open_handle_keeps_its_1060_record);
    RUN(a_disable_while_the_wifi_task_stalls_is_accepted_and_ends_off);
    RUN(a_refused_disable_leaves_nothing_pending_and_a_retry_is_accepted);
    RUN(disable_with_a_wifi_fw_update_requested_keeps_the_gated_reinit_path);
    RUN(wifi_module_update_enter_and_leave_with_enabled_0_take_the_gated_path_and_queue_no_stop);
    RUN(warm_reinit_adopts_wpa_staged_in_standby);
    RUN(warm_reinit_adopts_a_new_network_name);
    RUN(warm_reinit_adopts_a_mode_change_both_ways);
    RUN(warm_reinit_keeps_unchanged_settings_and_the_mac);
    RUN(warm_reinit_disabled_stays_off_but_still_adopts);
    RUN(warm_reinit_copy_and_request_share_one_balanced_critical_section);
    RUN(warm_reinit_without_a_runtime_copy_changes_nothing);
    RUN(cold_init_adopts_a_standby_disable);
    RUN(cold_init_without_a_runtime_copy_changes_nothing);
    RUN(cold_init_never_brings_up_the_old_name_or_security);
    return TEST_SUMMARY();
}
