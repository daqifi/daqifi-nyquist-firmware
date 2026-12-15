/* ==========================================================================
 * test_1506_wifi_reset_window.c -- issue #1506
 *
 * WHAT WAS WRONG
 *
 * A session start was refused while an iperf2 run was active, but not in the
 * two windows around the WiFi hard reset that ends one:
 *
 *  (a) Every iperf2 end publishes IDLE (ResetContext) BEFORE arming its
 *      auto-reset (MaybeAutoReset -> wifi_manager_HardReset). A start that
 *      read the mode in between saw "not active" with the reset still to come.
 *      The order itself must stay: HardResetImpl calls Iperf2_Stop() first, and
 *      only an IDLE mode makes that nested call a no-op.
 *  (b) The hard reset is queued, not done. Its deadline expires on a timer
 *      apart from the event queue, so "deadline clear" does not mean the
 *      DEINIT -- the destructive part -- has run.
 *
 * WHAT THIS RUNS
 *
 * The REAL code, spliced verbatim by the Makefile:
 *   from iperf2.c        Iperf2_Context, gEndInFlight, ResetContext,
 *                        MaybeAutoReset, EndSession, Iperf2_IsBusy, Iperf2_Stop
 *   from wifi_manager.c  the owed-DEINIT state, ArmHardResetLocked,
 *                        ReleaseHardResetDeinit, wifi_manager_IsHardResetPending
 * The iperf2 half calls a stand-in wifi_manager_HardReset that does what
 * HardResetImpl does in order -- Iperf2_Stop() first, then arm -- and records
 * the session-start guard's view (Iperf2_IsBusy) at the moment of the arm.
 *
 * ON UNMODIFIED origin/main EndSession, Iperf2_IsBusy, ReleaseHardResetDeinit
 * and wifi_manager_IsHardResetPending do not exist, so the splices find no
 * function and the build fails. Mutants run by the PR: swapping EndSession's
 * order, or dropping its gEndInFlight bracket, FAILs the iperf2 rows; dropping
 * the owed count from the accessor FAILs the window-(b) row.
 * ========================================================================== */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "test_framework.h"

/* ---- RTOS stand-ins ---- */
typedef uint32_t TickType_t;
static TickType_t g_tick;
static TickType_t xTaskGetTickCount(void) { return g_tick; }
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))      /* 1 kHz tick, as configured */
static int g_depth, g_enter, g_exit, g_underflow;
#define taskENTER_CRITICAL() do { g_enter++; g_depth++; } while (0)
#define taskEXIT_CRITICAL()  do { g_exit++; if (g_depth == 0) g_underflow++; else g_depth--; } while (0)

/* ---- logging: LOG_E is RECORDED, because the fallback must not be silent ---- */
static int g_log_e;
static char g_last_log_e[160];
#define LOG_E(...) do { g_log_e++; snprintf(g_last_log_e, sizeof g_last_log_e, __VA_ARGS__); } while (0)
#define LOG_I(...) ((void)0)

/* ================================================================ iperf2 half */
#include "iperf2.h"

#include "gen_1506_ip2_ctx.h"          /* typedef struct {...} Iperf2_Context; */
static Iperf2_Context gCtx;
static volatile bool gAutoResetOnStop = true;
#include "gen_1506_ip2_counter.h"      /* static volatile uint32_t gEndInFlight */

static int g_finalize, g_closeall;
static void FinalizeStats(void) { g_finalize++; }
static void CloseAll(void) { g_closeall++; }

static void MaybeAutoReset(void);
void Iperf2_Stop(void);
bool Iperf2_IsBusy(void);

/* Stand-in for wifi_manager_HardReset, in HardResetImpl's order. */
static int  g_arms;
static bool g_busy_at_arm;
static int  g_mode_at_arm;
static int  g_reentry_depth;
bool wifi_manager_HardReset(void) {
    g_reentry_depth++;
    if (g_reentry_depth > 4) { return false; }      /* runaway recursion guard */
    Iperf2_Stop();                                  /* HardResetImpl does this first */
    g_busy_at_arm = Iperf2_IsBusy();                /* what a session start reads now */
    g_mode_at_arm = (int)gCtx.mode;
    g_arms++;
    g_reentry_depth--;
    return true;
}

#include "gen_1506_ip2_funcs.h"        /* ResetContext, MaybeAutoReset, EndSession,
                                          Iperf2_IsBusy, Iperf2_Stop -- verbatim */

static void ip2_reset_counters(void) {
    g_finalize = g_closeall = g_arms = 0;
    g_busy_at_arm = false; g_mode_at_arm = -1; g_reentry_depth = 0;
    g_depth = g_enter = g_exit = g_underflow = 0;
}

static void test_natural_end_closes_window_a(void) {
    ip2_reset_counters();
    gAutoResetOnStop = true;
    gCtx.mode = IPERF2_MODE_TX_BLAST;               /* a run completing on its own */
    EndSession();
    ASSERT_EQ(1, g_arms);                       /* armed once */
    ASSERT_EQ((int)IPERF2_MODE_IDLE, g_mode_at_arm); /* order kept: IDLE first */
    ASSERT_TRUE(g_busy_at_arm);                     /* (a): a start at the arm is refused */
    ASSERT_EQ(0, g_finalize);                   /* nested Iperf2_Stop was a no-op */
    ASSERT_EQ(0, g_closeall);
    ASSERT_FALSE(Iperf2_IsBusy());                  /* and the window ends with the end */
    ASSERT_EQ(0, (int)gEndInFlight);
    ASSERT_EQ(g_enter, g_exit);
    ASSERT_EQ(0, g_underflow);
}

static void test_stop_runs_once_and_arms_once(void) {
    ip2_reset_counters();
    gAutoResetOnStop = true;
    gCtx.mode = IPERF2_MODE_TCP_SERVER;
    Iperf2_Stop();
    ASSERT_EQ(1, g_finalize);                   /* the outer stop only */
    ASSERT_EQ(1, g_closeall);
    ASSERT_EQ(1, g_arms);                       /* one arm -> one DEINIT */
    ASSERT_TRUE(g_busy_at_arm);
    ASSERT_FALSE(Iperf2_IsBusy());
    ASSERT_EQ(0, (int)gEndInFlight);
}

static void test_idle_stop_is_a_noop(void) {
    ip2_reset_counters();
    gCtx.mode = IPERF2_MODE_IDLE;
    Iperf2_Stop();
    ASSERT_EQ(0, g_finalize);
    ASSERT_EQ(0, g_arms);
    ASSERT_FALSE(Iperf2_IsBusy());
}

static void test_autoreset_off_arms_nothing(void) {
    ip2_reset_counters();
    gAutoResetOnStop = false;
    gCtx.mode = IPERF2_MODE_UDP_CLIENT;
    EndSession();
    ASSERT_EQ(0, g_arms);
    ASSERT_FALSE(Iperf2_IsBusy());
    ASSERT_EQ(0, (int)gEndInFlight);
    gAutoResetOnStop = true;
}

static void test_active_mode_is_busy(void) {
    gCtx.mode = IPERF2_MODE_TCP_CLIENT;
    ASSERT_TRUE(Iperf2_IsBusy());
    gCtx.mode = IPERF2_MODE_IDLE;
}

/* ========================================================= wifi_manager half */
typedef struct { uint8_t isEnabled; } wm_settings_1506_t;
static wm_settings_1506_t g_settings = { 1 };
static struct { wm_settings_1506_t *pWifiSettings; } gStateMachineContext = { &g_settings };
static volatile bool gWincDeepPowerOff = false;
static volatile bool gApplyInProgress = false;
static volatile TickType_t gApplyInProgressDeadlineTick = 0;
static volatile TickType_t gWifiReinitDeadlineTick = 0;

#include "gen_1506_wm_state.h"         /* owed count, arm tick, fallback ms */
#include "gen_1506_wm_funcs.h"         /* ArmHardResetLocked, ReleaseHardResetDeinit,
                                          wifi_manager_IsHardResetPending -- verbatim */

static void wm_reset(void) {
    g_settings.isEnabled = 1; gWincDeepPowerOff = false;
    gWifiReinitDeadlineTick = 0; gHardResetDeinitsOwed = 0; gHardResetArmTick = 0;
    g_tick = 1000; g_log_e = 0; g_last_log_e[0] = 0;
    g_depth = g_enter = g_exit = g_underflow = 0;
}

/* What ProcessState's deadline branch does when the 2 s settle has passed. */
static void deadline_fires(void) { gWifiReinitDeadlineTick = 0; g_settings.isEnabled = 1; }

static bool arm(void) {
    bool armed;
    taskENTER_CRITICAL();
    armed = ArmHardResetLocked();
    taskEXIT_CRITICAL();
    return armed;
}

static void test_pending_until_deinit_runs_window_b(void) {
    wm_reset();
    ASSERT_FALSE(wifi_manager_IsHardResetPending());
    ASSERT_TRUE(arm());
    ASSERT_TRUE(wifi_manager_IsHardResetPending());     /* armed: deadline set */
    g_tick += 2500;
    deadline_fires();                                   /* WifiTask held: the deadline */
    ASSERT_TRUE(wifi_manager_IsHardResetPending());     /* cleared, DEINIT still queued */
    ReleaseHardResetDeinit();                           /* the DEINIT handler completed */
    ASSERT_FALSE(wifi_manager_IsHardResetPending());
    ASSERT_EQ(0, g_log_e);
}

static void test_deadline_holds_after_a_fast_deinit(void) {
    wm_reset();
    ASSERT_TRUE(arm());
    ReleaseHardResetDeinit();                           /* DEINIT ran at once */
    ASSERT_TRUE(wifi_manager_IsHardResetPending());     /* the 2 s settle still refuses */
    g_tick += 2000;
    deadline_fires();
    ASSERT_FALSE(wifi_manager_IsHardResetPending());    /* and the refusal ENDS */
}

static void test_nested_arms_owe_two_deinits(void) {
    wm_reset();
    ASSERT_TRUE(arm());                                 /* iperf2's auto-reset, nested */
    ASSERT_TRUE(arm());                                 /* HardResetImpl's own arm */
    g_tick += 2500;
    deadline_fires();
    ReleaseHardResetDeinit();                           /* first DEINIT ran */
    ASSERT_TRUE(wifi_manager_IsHardResetPending());     /* second still queued */
    ReleaseHardResetDeinit();
    ASSERT_FALSE(wifi_manager_IsHardResetPending());
}

static void test_release_never_underflows(void) {
    wm_reset();
    ReleaseHardResetDeinit();                           /* a Deinit's DEINIT owes nothing */
    ASSERT_EQ(0, (int)gHardResetDeinitsOwed);
    ASSERT_FALSE(wifi_manager_IsHardResetPending());
}

static void test_lost_deinit_falls_back_and_logs(void) {
    wm_reset();
    ASSERT_TRUE(arm());
    g_tick += 2500;
    deadline_fires();                                   /* its DEINIT was dropped */
    g_tick += HARD_RESET_OWED_FALLBACK_MS - 2500 - 1;
    ASSERT_TRUE(wifi_manager_IsHardResetPending());     /* still inside the fallback */
    ASSERT_EQ(0, g_log_e);
    g_tick += 1;
    ASSERT_FALSE(wifi_manager_IsHardResetPending());    /* fallback fires ... */
    ASSERT_EQ(1, g_log_e);                          /* ... and is LOGGED */
    ASSERT_TRUE(strstr(g_last_log_e, "presumed lost") != NULL);
    ASSERT_FALSE(wifi_manager_IsHardResetPending());    /* once, not every call */
    ASSERT_EQ(1, g_log_e);
}

static void test_refused_arm_owes_nothing(void) {
    wm_reset();
    gWincDeepPowerOff = true;                           /* LAN:POWer 0 */
    ASSERT_FALSE(arm());
    ASSERT_EQ(0, (int)gHardResetDeinitsOwed);
    ASSERT_FALSE(wifi_manager_IsHardResetPending());
}

static void test_wm_critical_sections_balance(void) {
    wm_reset();
    (void)arm();
    (void)wifi_manager_IsHardResetPending();
    ReleaseHardResetDeinit();
    ASSERT_EQ(g_enter, g_exit);
    ASSERT_EQ(0, g_underflow);
}

int main(void) {
    RUN(test_natural_end_closes_window_a);
    RUN(test_stop_runs_once_and_arms_once);
    RUN(test_idle_stop_is_a_noop);
    RUN(test_autoreset_off_arms_nothing);
    RUN(test_active_mode_is_busy);
    RUN(test_pending_until_deinit_runs_window_b);
    RUN(test_deadline_holds_after_a_fast_deinit);
    RUN(test_nested_arms_owe_two_deinits);
    RUN(test_release_never_underflows);
    RUN(test_lost_deinit_falls_back_and_logs);
    RUN(test_refused_arm_owes_nothing);
    RUN(test_wm_critical_sections_balance);
    return TEST_SUMMARY();
}
