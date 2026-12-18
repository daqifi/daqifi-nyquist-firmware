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
 * Whether the ERROR that follows a disconnect is retried is decided in the
 * ERROR handler by one test, IsWithinApplyTeardownWindow(): inside the window
 * it logs and breaks before queuing REINIT. The rule pins that branch, so the
 * question this test asks of the callback is the one that decides the retry:
 * after the callback, is the window still open?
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
    WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED
} wifi_manager_event_t;

static struct {
    wifi_manager_stateFlag_t eventFlags;
    WDRV_WINC_ASSOC_HANDLE assocHandle;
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

/* Critical-section stub. A test can make another task (app_WifiTask) run
 * just before the section is taken: g_preempt is called once, there. */
static void (*g_preempt)(void);
static int g_cs_depth;
static void cs_enter(void) {
    if (g_cs_depth == 0 && g_preempt != NULL) {
        void (*f)(void) = g_preempt;
        g_preempt = NULL;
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

#include "gen_1583_fns.h"

static void reset(bool staStarted) {
    memset(&gStateMachineContext, 0, sizeof(gStateMachineContext));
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
    g_cs_depth = 0;
    ArmApplyTeardownDeadline();         /* the restart path arms the window */
}

/* Whether this disconnect ends in a retry. The STA_DISCONNECTED handler
 * queues an ERROR only for STA_DISCONNECTED, not for the teardown event, and
 * the ERROR handler retries iff the window is closed when it runs. Both are
 * pinned against the firmware text by the Makefile. */
static bool error_is_retried(void) {
    return g_disc_event == WIFI_MANAGER_EVENT_STA_DISCONNECTED &&
           !IsWithinApplyTeardownWindow();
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
    ASSERT_EQ(g_sent_conn, 1);
    ASSERT_EQ(gApplyTeardownStartTick, (TickType_t)(10000 + 1600));
    g_now = 10000 + 1700;
    ASSERT_TRUE(IsWithinApplyTeardownWindow());
}

TEST(a_failure_preempted_across_a_newer_arm_leaves_its_window) {
    reset(true);
    g_preempt = newer_apply_arms;
    disconnect(T_M2M_ERR_SCAN_FAIL, 10000 + 1500);
    ASSERT_EQ(gApplyTeardownStartTick, (TickType_t)(10000 + 1600));
    g_now = 10000 + 1700;
    ASSERT_TRUE(IsWithinApplyTeardownWindow());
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
    RUN(a_failure_preempted_across_a_newer_arm_leaves_its_window);
    return TEST_SUMMARY();
}
