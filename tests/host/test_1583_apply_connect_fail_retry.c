/*
 * #1583: a STA connect that FAILS inside the APPLY teardown window must still
 * be retried.
 *
 * The REAL StaEventCallback, ArmApplyTeardownDeadline,
 * IsWithinApplyTeardownWindow and GetEventFlagStatus are spliced verbatim out
 * of wifi_manager.c (see the Makefile rule). Stubbed here: the WINC types and
 * error codes (their values pinned by the rule against m2m_types.h and
 * wdrv_winc_common.h), the tick counter, the logger and SendEvent.
 *
 * Whether an ERROR is retried is decided in the ERROR handler by one test,
 * IsApplyTeardownCascadeError(event) (spliced verbatim): when it is true the
 * handler logs and breaks before queuing REINIT. The rule pins that branch.
 * The ERROR a disconnect queues is a LINK_ERROR (pinned), so the question this
 * test asks of the callback is the one that decides the retry: after the
 * callback, is the window still open?
 *
 * r2: an ERROR raised SYNCHRONOUSLY by a restart path (INIT, the STA restart's
 * context/DHCP/connect calls, the HardReset divert) is a plain ERROR, and is
 * retried even inside the window. The rule pins that LINK_ERROR is sent from
 * exactly the 3 socket-event failures and the disconnect handler, so every
 * synchronous site sends a plain ERROR.
 *
 * Without the fix, a scan failure that lands inside the window after the
 * restart path issued its new connect is logged at LOG_I and leaves the
 * window open, so its ERROR is dropped and nothing reconnects.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "test_framework.h"

typedef uint32_t TickType_t;
typedef uintptr_t DRV_HANDLE;
typedef uintptr_t WDRV_WINC_ASSOC_HANDLE;
#define WDRV_WINC_ASSOC_HANDLE_INVALID ((WDRV_WINC_ASSOC_HANDLE)0)

typedef enum {
    WDRV_WINC_CONN_STATE_IDLE,
    WDRV_WINC_CONN_STATE_CONNECTING,
    WDRV_WINC_CONN_STATE_CONNECTED,
    WDRV_WINC_CONN_STATE_DISCONNECTING,
    WDRV_WINC_CONN_STATE_DISCONNECTED,
    WDRV_WINC_CONN_STATE_FAILED
} WDRV_WINC_CONN_STATE;

/* Values from m2m_types.h tenuM2mConnChangedErrcode (pinned by the rule). */
#define T_M2M_ERR_SCAN_FAIL  1
#define T_M2M_ERR_JOIN_FAIL  2
#define T_M2M_ERR_AUTH_FAIL  3
#define T_M2M_ERR_ASSOC_FAIL 4
#define T_M2M_ERR_CONN_INPROGRESS 5
typedef enum {
    WDRV_WINC_CONN_ERROR_SCAN = T_M2M_ERR_SCAN_FAIL,
    WDRV_WINC_CONN_ERROR_AUTH = T_M2M_ERR_AUTH_FAIL,
    WDRV_WINC_CONN_ERROR_ASSOC = T_M2M_ERR_ASSOC_FAIL,
    WDRV_WINC_CONN_ERROR_INPROGRESS = T_M2M_ERR_CONN_INPROGRESS,
    WDRV_WINC_CONN_ERROR_NOCRED,
    WDRV_WINC_CONN_ERROR_UNKNOWN
} WDRV_WINC_CONN_ERROR;

typedef struct {
#include "gen_1583_flags.h"
} wifi_manager_stateFlag_t;

typedef enum {
    WIFI_MANAGER_EVENT_STA_CONNECTED = 100,
    WIFI_MANAGER_EVENT_STA_DISCONNECTED,
    WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED,
    WIFI_MANAGER_EVENT_ERROR,
    WIFI_MANAGER_EVENT_LINK_ERROR
} wifi_manager_event_t;

/* What InvalidateStaLinkState touches (r3): the settings fields, the RSSI/BSSID
 * caches. Field names are the firmware's; the spliced code uses nothing else. */
typedef enum {
    WIFI_MANAGER_NETWORK_MODE_STA = 1,
    WIFI_MANAGER_NETWORK_MODE_AP = 4
} wifi_manager_networkMode_t;
typedef struct {
    bool isEnabled;   /* #945 r1: a CONNECTED dropped while disabled is disconnected */
    wifi_manager_networkMode_t networkMode;
    union { uint32_t Val; } ipAddr;
    uint8_t rssi_percent;
} t_settings;
#define WDRV_WINC_MAC_ADDR_LEN 6
static volatile bool gRssiUpdatePending, gRssiUpdateComplete, gBssidUpdateComplete;
static volatile uint8_t gLastRssiPercentage;
static volatile uint8_t gLastBssid[WDRV_WINC_MAC_ADDR_LEN];
static t_settings g_settings;

/* DhcpEventCallback's dependencies. The lease reaches mDNS only through
 * mdns_responder_UpdateIp (pinned, with the responder's silence while its
 * address is 0, by the Makefile). */
#define UNUSED(x) ((void)(x))
#define INET_ADDRSTRLEN 16
#define AF_INET 2
static const char *inet_ntop(int af, const void *src, char *dst, unsigned n) {
    (void)af; (void)src; (void)n; return dst;
}
static uint32_t g_mdns_ip;
static int g_mdns_updates;
static void mdns_responder_UpdateIp(uint32_t ip) { g_mdns_ip = ip; g_mdns_updates++; }

static struct {
    wifi_manager_stateFlag_t eventFlags;
    WDRV_WINC_ASSOC_HANDLE assocHandle;
    t_settings *pWifiSettings;
} gStateMachineContext;

/* Tick: the firmware runs configTICK_RATE_HZ 1000 (pinned), so 1 tick = 1 ms. */
static TickType_t g_now;
static TickType_t xTaskGetTickCount(void) { return g_now; }
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

static int g_log_e, g_log_i, g_log_d;
static void log_sink(int *count, const char *fmt, ...) { (void)fmt; (*count)++; }
#define LOG_E(...) log_sink(&g_log_e, __VA_ARGS__)
#define LOG_I(...) log_sink(&g_log_i, __VA_ARGS__)
#define LOG_D(...) log_sink(&g_log_d, __VA_ARGS__)

static int g_sent_disc, g_sent_teardown, g_sent_conn;
static wifi_manager_event_t g_disc_event;   /* the last disconnect event sent */
static bool SendEvent(wifi_manager_event_t e) {
    if (e == WIFI_MANAGER_EVENT_STA_DISCONNECTED) g_sent_disc++;
    if (e == WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED) g_sent_teardown++;
    if (e == WIFI_MANAGER_EVENT_STA_CONNECTED) g_sent_conn++;
    if (e != WIFI_MANAGER_EVENT_STA_CONNECTED) g_disc_event = e;
    return true;
}

/* Critical-section stub. A test can make another task run just before an
 * outermost section is entered: g_preempt is called once, there.
 *
 * WHICH section is chosen by STATE, never by count: with
 * g_preempt_after_window_end set, the hook fires only at the first outermost
 * section entered after the APPLY window has been cleared. Counting sections
 * broke when a stacked change added one ahead of the window's (#1582). The hook
 * records how often it fired, and whether the window was clear when it did, so
 * a test can prove it fired exactly where intended rather than passing because
 * it never fired. */
static volatile TickType_t gApplyTeardownStartTick;   /* defined below too (tentative) */
static void (*g_preempt)(void);
static bool g_preempt_after_window_end;
static int g_preempt_fired;
static bool g_preempt_fired_window_clear;
static int g_cs_depth;
static void cs_enter(void) {
    if (g_cs_depth == 0 && g_preempt != NULL &&
        (!g_preempt_after_window_end || gApplyTeardownStartTick == 0)) {
        void (*f)(void) = g_preempt;
        g_preempt = NULL;
        g_preempt_fired++;
        g_preempt_fired_window_clear = (gApplyTeardownStartTick == 0);
        f();
    }
    g_cs_depth++;
}
static void cs_exit(void) { g_cs_depth--; }
#define taskENTER_CRITICAL() cs_enter()
#define taskEXIT_CRITICAL() cs_exit()

static volatile bool gApplyInProgress;
static volatile TickType_t gApplyTeardownStartTick;
#include "gen_1583_window_ms.h"

/* #945 r1: StaEventCallback disconnects an association that completes after
 * a disable. The stub records each call, and whether the teardown window was
 * armed when it was made (the window must demote the disconnect it causes). */
typedef enum {
    WDRV_WINC_STATUS_OK = 0,
    WDRV_WINC_STATUS_REQUEST_ERROR,
    WDRV_WINC_STATUS_NOT_OPEN
} WDRV_WINC_STATUS;
static int g_bss_disc_calls;
static bool g_bss_disc_window_armed;
static WDRV_WINC_STATUS g_bss_disc_ret;
static WDRV_WINC_STATUS WDRV_WINC_BSSDisconnect(DRV_HANDLE h) {
    (void)h;
    g_bss_disc_calls++;
    g_bss_disc_window_armed = (gApplyTeardownStartTick != 0);
    return g_bss_disc_ret;
}

#include "gen_1583_fns.h"

static void reset(bool staStarted) {
    memset(&gStateMachineContext, 0, sizeof(gStateMachineContext));
    memset(&g_settings, 0, sizeof(g_settings));
    g_settings.networkMode = WIFI_MANAGER_NETWORK_MODE_STA;
    g_settings.isEnabled = true;
    gStateMachineContext.pWifiSettings = &g_settings;
    g_bss_disc_calls = 0;
    g_bss_disc_window_armed = false;
    g_bss_disc_ret = WDRV_WINC_STATUS_OK;
    if (staStarted) {
        gStateMachineContext.eventFlags.value = WIFI_MANAGER_STATE_FLAG_STA_STARTED;
    }
    gApplyInProgress = true;
    gApplyTeardownStartTick = 0;
    g_log_e = g_log_i = g_log_d = 0;
    g_sent_disc = g_sent_teardown = g_sent_conn = 0;
    g_disc_event = WIFI_MANAGER_EVENT_STA_CONNECTED;   /* none yet */
    g_now = 10000;
    g_preempt = NULL;
    g_preempt_after_window_end = false;
    g_preempt_fired = 0;
    g_preempt_fired_window_clear = false;
    g_cs_depth = 0;
    g_mdns_ip = 0;
    g_mdns_updates = 0;
    ArmApplyTeardownDeadline();         /* the restart path arms the window */
}

/* Whether an ERROR of this kind, handled now, is retried: the ERROR handler
 * breaks before queuing REINIT iff IsApplyTeardownCascadeError (pinned). */
static bool handled_error_is_retried(wifi_manager_event_t e) {
    return !IsApplyTeardownCascadeError(e);
}

/* Whether this disconnect ends in a retry. The STA_DISCONNECTED handler
 * queues a LINK_ERROR only for STA_DISCONNECTED, not for the teardown event.
 * Both are pinned against the firmware text by the Makefile. */
static bool error_is_retried(void) {
    return g_disc_event == WIFI_MANAGER_EVENT_STA_DISCONNECTED &&
           handled_error_is_retried(WIFI_MANAGER_EVENT_LINK_ERROR);
}

static void disconnect(int code, TickType_t at) {
    g_now = at;
    StaEventCallback(0, WDRV_WINC_ASSOC_HANDLE_INVALID,
                     WDRV_WINC_CONN_STATE_DISCONNECTED, (WDRV_WINC_CONN_ERROR)code);
}

/* The bug: the restart path issued its connect (STA_STARTED set), and the
 * connect fails with an absent AP about 2 s after the arm. */
TEST(scan_failure_of_the_new_connect_inside_the_window_is_retried) {
    reset(true);
    disconnect(T_M2M_ERR_SCAN_FAIL, 10000 + 1980);
    ASSERT_EQ(g_sent_disc, 1);
    ASSERT_EQ(g_log_e, 1);
    ASSERT_EQ(g_log_i, 0);
    ASSERT_TRUE(error_is_retried());
}

TEST(join_auth_and_assoc_failures_inside_the_window_are_retried) {
    const int codes[] = { T_M2M_ERR_JOIN_FAIL, T_M2M_ERR_AUTH_FAIL, T_M2M_ERR_ASSOC_FAIL };
    for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
        reset(true);
        disconnect(codes[i], 10000 + 900);
        ASSERT_EQ(g_log_e, 1);
        ASSERT_TRUE(error_is_retried());
    }
}

/* Control: the disconnect the teardown itself requested reports 0. It stays
 * demoted, and its ERROR does not restart the STA mid-teardown. */
TEST(the_teardowns_own_disconnect_stays_demoted) {
    reset(false);
    disconnect(0, 10000 + 300);
    ASSERT_EQ(g_sent_teardown, 1);
    ASSERT_EQ(g_sent_disc, 0);
    ASSERT_EQ(g_log_i, 1);
    ASSERT_EQ(g_log_e, 0);
    ASSERT_TRUE(!error_is_retried());
}

/* Control: a code 0 after the new connect was issued is still not a connect
 * failure. */
TEST(a_zero_code_with_sta_started_stays_demoted) {
    reset(true);
    disconnect(0, 10000 + 700);
    ASSERT_EQ(g_log_i, 1);
    ASSERT_TRUE(!error_is_retried());
}

/* Control: a failure code before the teardown issued its new connect
 * (STA_STARTED clear: an aborted earlier attempt) is the teardown's, and
 * stays demoted. */
TEST(a_failure_before_the_new_connect_stays_demoted) {
    reset(false);
    disconnect(T_M2M_ERR_SCAN_FAIL, 10000 + 400);
    ASSERT_EQ(g_log_i, 1);
    ASSERT_EQ(g_log_e, 0);
    ASSERT_TRUE(!error_is_retried());
}

/* Control: outside the window a failure was always retried. */
TEST(a_failure_outside_the_window_is_retried) {
    reset(true);
    disconnect(T_M2M_ERR_SCAN_FAIL, 10000 + 2500);
    ASSERT_EQ(g_log_e, 1);
    ASSERT_TRUE(error_is_retried());
}

/* In progress is not a disconnect at all. */
TEST(in_progress_is_ignored) {
    reset(true);
    disconnect(T_M2M_ERR_CONN_INPROGRESS, 10000 + 500);
    ASSERT_EQ(g_sent_disc, 0);
    ASSERT_EQ(g_log_e + g_log_i, 0);
}

/* The next restart arms a fresh window after one was ended. */
TEST(a_later_restart_arms_a_new_window) {
    reset(true);
    disconnect(T_M2M_ERR_SCAN_FAIL, 10000 + 1500);
    ASSERT_TRUE(error_is_retried());
    g_now = 15000;
    ArmApplyTeardownDeadline();
    ASSERT_TRUE(IsWithinApplyTeardownWindow());
}

/* The new connect succeeds inside the window: the teardown is over, so
 * losing that new link moments later is a genuine loss and is retried. */
TEST(losing_the_new_link_inside_the_window_is_retried) {
    reset(true);
    g_now = 10000 + 1300;
    StaEventCallback(0, 7, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
    ASSERT_EQ(g_sent_conn, 1);
    ASSERT_EQ(gStateMachineContext.assocHandle, 7u);
    g_now = 10000 + 1500;
    StaEventCallback(0, 7, WDRV_WINC_CONN_STATE_DISCONNECTED, (WDRV_WINC_CONN_ERROR)0);
    ASSERT_EQ(g_sent_disc, 1);
    ASSERT_EQ(g_log_e, 1);
    ASSERT_EQ(g_log_i, 0);
    ASSERT_TRUE(error_is_retried());
}

/* A newer APPLY arms its window while the callback is preempted after its
 * entry read. The callback must not end the NEWER window. */
static void newer_apply_arms(void) {
    g_now = 10000 + 1600;
    ArmApplyTeardownDeadline();
}

/* Audit r1: the teardown's own disconnect (code 0) arrives after the new
 * connect was issued, and the new link's CONNECTED then ends the window
 * before the disconnect's queued work runs. The classification travels with
 * the event, so no ERROR is queued and nothing restarts the healthy link. */
TEST(a_teardown_disconnect_stays_demoted_when_the_new_link_connects_first) {
    reset(true);
    disconnect(0, 10000 + 1500);
    ASSERT_EQ(g_sent_teardown, 1);
    ASSERT_EQ(g_sent_disc, 0);
    ASSERT_EQ(g_log_i, 1);
    g_now = 10000 + 1506;
    StaEventCallback(0, 7, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
    ASSERT_TRUE(!IsWithinApplyTeardownWindow());   /* the window has ended */
    ASSERT_TRUE(!error_is_retried());              /* but no ERROR was queued */
}

TEST(a_connected_preempted_across_a_newer_arm_leaves_its_window) {
    reset(true);
    g_now = 10000 + 1300;
    g_preempt = newer_apply_arms;
    StaEventCallback(0, 7, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
    ASSERT_EQ(g_preempt_fired, 1);
    ASSERT_EQ(g_sent_conn, 1);
    ASSERT_EQ(gApplyTeardownStartTick, (TickType_t)(10000 + 1600));
    g_now = 10000 + 1700;
    ASSERT_TRUE(IsWithinApplyTeardownWindow());
}

TEST(a_failure_preempted_across_a_newer_arm_leaves_its_window) {
    reset(true);
    g_preempt = newer_apply_arms;
    disconnect(T_M2M_ERR_SCAN_FAIL, 10000 + 1500);
    ASSERT_EQ(g_preempt_fired, 1);
    ASSERT_EQ(gApplyTeardownStartTick, (TickType_t)(10000 + 1600));
    g_now = 10000 + 1700;
    ASSERT_TRUE(IsWithinApplyTeardownWindow());
}

/* r3: the queued handler's link-state clear (the REAL InvalidateStaLinkState
 * and its #1583 wrapper, spliced). */
static void seed_link(WDRV_WINC_ASSOC_HANDLE h, uint32_t ip) {
    gStateMachineContext.assocHandle = h;
    g_settings.ipAddr.Val = ip;
    g_settings.rssi_percent = 60;
    gLastRssiPercentage = 60;
    gRssiUpdateComplete = true;
    gBssidUpdateComplete = true;
    gLastBssid[0] = 0xAA;
}
/* The old link's disconnect: delivered for ITS handle, as the WINC does (a
 * disconnect for another association is ignored while one is current). */
static void disconnect_old(int code, TickType_t at) {
    g_now = at;
    StaEventCallback(0, 5, WDRV_WINC_CONN_STATE_DISCONNECTED, (WDRV_WINC_CONN_ERROR)code);
}
static bool caches_cleared(void) {
    return g_settings.rssi_percent == 0 && gLastRssiPercentage == 0 &&
           !gRssiUpdateComplete && !gBssidUpdateComplete && gLastBssid[0] == 0;
}

/* Audit r2: the teardown's own disconnect and the new link's CONNECTED both
 * land before WifiTask drains either; the queued teardown event is handled
 * second. The new association's handle and address must survive it. */
TEST(a_teardown_handled_after_the_new_connect_keeps_the_new_link) {
    reset(true);
    seed_link(5, 0);                                   /* old link */
    disconnect_old(0, 10000 + 1998);                   /* the teardown's own */
    ASSERT_EQ(g_disc_event, WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED);
    ASSERT_EQ(gStateMachineContext.assocHandle, WDRV_WINC_ASSOC_HANDLE_INVALID);
    g_now = 10000 + 1999;
    StaEventCallback(0, 7, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
    g_settings.ipAddr.Val = 0x0A00000Bu;               /* its DHCP landed too */
    InvalidateStaLinkStateForDisconnect(g_disc_event); /* the queued handler */
    ASSERT_EQ(gStateMachineContext.assocHandle, 7u);
    ASSERT_EQ(g_settings.ipAddr.Val, 0x0A00000Bu);
    ASSERT_TRUE(caches_cleared());                     /* the old link's caches */
    ASSERT_EQ(g_cs_depth, 0);
}

/* The old link HAD an address, and the new link's lease has not landed when
 * the queued teardown is handled: the address kept must not be the old one. */
TEST(a_late_teardown_never_keeps_the_old_links_address) {
    reset(true);
    seed_link(5, 0x0A000005u);                          /* old link, with a lease */
    disconnect_old(0, 10000 + 1998);
    g_now = 10000 + 1999;
    StaEventCallback(0, 7, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
    InvalidateStaLinkStateForDisconnect(g_disc_event);  /* no DHCP yet */
    ASSERT_EQ(gStateMachineContext.assocHandle, 7u);
    ASSERT_EQ(g_settings.ipAddr.Val, 0u);
}

/* mDNS (coordinator, r4): the STA_CONNECTED handler starts the responder with
 * the settings address (pinned), and the responder stays silent while that is
 * 0 (pinned). After a late teardown it must start with 0, never the old link's
 * address, and the new lease must then reach it. */
TEST(mdns_starts_silent_after_a_late_teardown_then_gets_the_lease) {
    reset(true);
    seed_link(5, 0x0A000005u);
    disconnect_old(0, 10000 + 1998);
    g_now = 10000 + 1999;
    StaEventCallback(0, 7, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
    InvalidateStaLinkStateForDisconnect(g_disc_event);
    const uint32_t mdnsStart = g_settings.ipAddr.Val;  /* what the handler passes */
    ASSERT_EQ(mdnsStart, 0u);
    DhcpEventCallback(0, 0x0A00000Bu);                  /* the new lease */
    ASSERT_EQ(g_mdns_updates, 1);
    ASSERT_EQ(g_mdns_ip, 0x0A00000Bu);
    ASSERT_EQ(g_settings.ipAddr.Val, 0x0A00000Bu);
}

/* Audit r4: an APPLY to AP copies its settings (mode AP, the AP's own address)
 * before its REINIT runs. A late STA CONNECTED in between must not clear that
 * address: AP INIT reads it. */
TEST(connected_keeps_a_pending_ap_applys_address) {
    reset(true);
    g_settings.networkMode = WIFI_MANAGER_NETWORK_MODE_AP;
    g_settings.ipAddr.Val = 0x0A170001u;
    StaEventCallback(0, 7, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
    ASSERT_EQ(g_settings.ipAddr.Val, 0x0A170001u);
}

/* The settings copy runs on a higher-priority task, so it can land while the
 * callback runs: here just before the clear's critical section, the first one
 * entered after the window is cleared. The mode must be read inside it. */
static void apply_to_ap_now(void) {
    g_settings.networkMode = WIFI_MANAGER_NETWORK_MODE_AP;
    g_settings.ipAddr.Val = 0x0A170001u;
}
TEST(an_ap_apply_landing_during_connected_keeps_its_address) {
    reset(true);
    g_settings.ipAddr.Val = 0x0A000005u;                 /* an old STA lease */
    g_preempt = apply_to_ap_now;
    g_preempt_after_window_end = true;
    StaEventCallback(0, 7, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
    ASSERT_EQ(g_preempt_fired, 1);                       /* it fired, once, */
    ASSERT_TRUE(g_preempt_fired_window_clear);           /* after the window ended */
    ASSERT_EQ(g_settings.ipAddr.Val, 0x0A170001u);
    ASSERT_EQ(g_cs_depth, 0);
}

/* While an AP is up the address is the AP's own: CONNECTED must not clear it. */
TEST(connected_leaves_an_ap_address_alone) {
    reset(true);
    gStateMachineContext.eventFlags.value |= WIFI_MANAGER_STATE_FLAG_AP_STARTED;
    g_settings.ipAddr.Val = 0xC0A80101u;
    StaEventCallback(0, 7, WDRV_WINC_CONN_STATE_CONNECTED, (WDRV_WINC_CONN_ERROR)0);
    ASSERT_EQ(g_settings.ipAddr.Val, 0xC0A80101u);
}

/* Control: the usual order (handled before any new connect) clears it all. */
TEST(a_teardown_handled_before_the_new_connect_clears_the_link) {
    reset(true);
    seed_link(5, 0x0A000005u);
    disconnect_old(0, 10000 + 300);
    ASSERT_EQ(g_disc_event, WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED);
    InvalidateStaLinkStateForDisconnect(g_disc_event);
    ASSERT_EQ(gStateMachineContext.assocHandle, WDRV_WINC_ASSOC_HANDLE_INVALID);
    ASSERT_EQ(g_settings.ipAddr.Val, 0u);
    ASSERT_TRUE(caches_cleared());
}

/* Control: a plain STA_DISCONNECTED is unchanged -- it clears a valid handle
 * too (its ERROR's recovery reconnects). */
TEST(a_plain_disconnect_still_clears_everything) {
    reset(true);
    seed_link(7, 0x0A00000Bu);
    InvalidateStaLinkStateForDisconnect(WIFI_MANAGER_EVENT_STA_DISCONNECTED);
    ASSERT_EQ(gStateMachineContext.assocHandle, WDRV_WINC_ASSOC_HANDLE_INVALID);
    ASSERT_EQ(g_settings.ipAddr.Val, 0u);
    ASSERT_TRUE(caches_cleared());
}

/* r2 (pin3 audit): the STA restart path arms the window, waits 500 ms, then
 * sets up and issues its connect on this task. A synchronous failure there --
 * the BSS/auth context, IPUseDHCPSet refusing because the old association
 * completed during the wait, BSSConnect -- raises a plain ERROR inside the
 * window with STA_STARTED/STA_CONNECTED already clear. It must queue REINIT. */
TEST(a_synchronous_restart_failure_inside_the_window_queues_reinit) {
    reset(false);                       /* the restart path cleared STA_STARTED */
    g_now = 10000 + 500;                /* after its vTaskDelay(500) */
    ASSERT_TRUE(IsWithinApplyTeardownWindow());
    ASSERT_TRUE(handled_error_is_retried(WIFI_MANAGER_EVENT_ERROR));
}

/* ...at every millisecond of the window, including the HardReset divert's
 * INIT path, whose timing is unmeasured. */
TEST(a_synchronous_failure_is_retried_anywhere_in_the_window) {
    TickType_t ms;
    int dropped = 0;
    for (ms = 0; ms < WIFI_APPLY_TEARDOWN_WINDOW_MS; ms++) {
        reset(false);
        g_now = 10000 + ms;
        if (!IsWithinApplyTeardownWindow()) { dropped = -1; break; }
        if (!handled_error_is_retried(WIFI_MANAGER_EVENT_ERROR)) dropped++;
    }
    ASSERT_EQ(dropped, 0);
}

/* It does not end the window either: the teardown's own late disconnect,
 * still in flight, must stay demoted (no LOG_E, no second recovery). */
TEST(a_synchronous_failure_leaves_the_window_for_the_teardowns_disconnect) {
    reset(false);
    TickType_t armed = gApplyTeardownStartTick;
    g_now = 10000 + 500;
    ASSERT_TRUE(handled_error_is_retried(WIFI_MANAGER_EVENT_ERROR));
    ASSERT_EQ(gApplyTeardownStartTick, armed);
    disconnect(0, 10000 + 900);
    ASSERT_EQ(g_disc_event, WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED);
    ASSERT_EQ(g_log_e, 0);
}

/* Control: a LINK_ERROR (a socket or link event a teardown can cause) is
 * still dropped inside the window, and retried after it. */
TEST(a_link_error_is_dropped_inside_the_window_and_retried_after) {
    reset(true);
    g_now = 10000 + 500;
    ASSERT_FALSE(handled_error_is_retried(WIFI_MANAGER_EVENT_LINK_ERROR));
    g_now = 10000 + WIFI_APPLY_TEARDOWN_WINDOW_MS;
    ASSERT_TRUE(handled_error_is_retried(WIFI_MANAGER_EVENT_LINK_ERROR));
}

/* Control: with no APPLY, neither kind is ever dropped. */
TEST(with_no_window_every_error_is_retried) {
    reset(false);
    gApplyTeardownStartTick = 0;
    ASSERT_TRUE(handled_error_is_retried(WIFI_MANAGER_EVENT_ERROR));
    ASSERT_TRUE(handled_error_is_retried(WIFI_MANAGER_EVENT_LINK_ERROR));
}

int main(void) {
    printf("#1583 connect failure inside the APPLY teardown window (real StaEventCallback)\n");
    RUN(scan_failure_of_the_new_connect_inside_the_window_is_retried);
    RUN(join_auth_and_assoc_failures_inside_the_window_are_retried);
    RUN(the_teardowns_own_disconnect_stays_demoted);
    RUN(a_zero_code_with_sta_started_stays_demoted);
    RUN(a_failure_before_the_new_connect_stays_demoted);
    RUN(a_failure_outside_the_window_is_retried);
    RUN(in_progress_is_ignored);
    RUN(a_later_restart_arms_a_new_window);
    RUN(losing_the_new_link_inside_the_window_is_retried);
    RUN(a_teardown_disconnect_stays_demoted_when_the_new_link_connects_first);
    RUN(a_connected_preempted_across_a_newer_arm_leaves_its_window);
    RUN(a_teardown_handled_after_the_new_connect_keeps_the_new_link);
    RUN(a_late_teardown_never_keeps_the_old_links_address);
    RUN(connected_leaves_an_ap_address_alone);
    RUN(connected_keeps_a_pending_ap_applys_address);
    RUN(an_ap_apply_landing_during_connected_keeps_its_address);
    RUN(mdns_starts_silent_after_a_late_teardown_then_gets_the_lease);
    RUN(a_teardown_handled_before_the_new_connect_clears_the_link);
    RUN(a_plain_disconnect_still_clears_everything);
    RUN(a_failure_preempted_across_a_newer_arm_leaves_its_window);
    RUN(a_synchronous_restart_failure_inside_the_window_queues_reinit);
    RUN(a_synchronous_failure_is_retried_anywhere_in_the_window);
    RUN(a_synchronous_failure_leaves_the_window_for_the_teardowns_disconnect);
    RUN(a_link_error_is_dropped_inside_the_window_and_retried_after);
    RUN(with_no_window_every_error_is_retried);
    return TEST_SUMMARY();
}
