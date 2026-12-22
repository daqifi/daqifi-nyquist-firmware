/*
 * #881 (codex r4/r5 on #1259): nothing may bring WiFi back after the user
 * turned it off. A hard reset arms a deferred INIT that re-enables WiFi 2 s
 * later; after SYSTem:COMMunicate:LAN:POWer 0 (PowerOff -> Deinit: latch set,
 * deferred INIT cancelled, DEINIT queued) no path may arm it again.
 *
 * Paths that arm it (every caller of wifi_manager_HardReset() and of the
 * deadline itself, enumerated for r6):
 *   - MaybeResetWincForRxDone()       the HIF layer's reset request
 *   - iperf2's MaybeAutoReset()       every iperf session end, including the
 *                                     one inside Iperf2_Stop(), which the
 *                                     two paths above and Deinit all call
 *   - SCPI_LANHardReset()             SYSTem:COMMunicate:LAN:HRESet
 *   - the APPLY divert in ProcessState (not spliceable here; it reaches the
 *                                     same HardResetImpl() these tests drive)
 * All of them now go through ArmHardResetLocked(), which refuses while WiFi
 * is off by request.
 *
 * wifi_manager.c and iperf2.c are not host-includable (FreeRTOS, Harmony,
 * the WINC driver), so the recipe splices the REAL functions involved out of
 * both into gen_881_wifi_reset.h and compiles them against the prelude below.
 * Iperf2_Stop() and MaybeAutoReset() are the real ones, not stubs: the r5
 * finding lived in Iperf2_Stop()'s nested auto-reset. "WiFi stays off" is
 * asserted as: the deferred-INIT deadline is disarmed and no INIT is queued.
 * ProcessState's deferred INIT fires only while gWifiReinitDeadlineTick is
 * nonzero, and nothing else in these sequences queues INIT.
 *
 * #1602: MaybeResetWincForInitFault() -- the escalation for a WINC init that
 * latched the driver in an error state -- is spliced too, with
 * ArmHardResetForLocked() (its backoff) and WincInitFaultEpisodeEndLocked().
 * The driver's status is gDrvStatus behind a stubbed WDRV_WINC_Status().
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_framework.h"
#include "gen_881_wifi_defs.h"   /* #1592: the backstop window's defines */

/* ---- prelude: what the spliced functions reference ------------------- */
typedef uint32_t TickType_t;
static TickType_t gNow = 1000;
static TickType_t xTaskGetTickCount(void) { return gNow; }
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
static int gCritical;
static unsigned gCritEntries;
#define taskENTER_CRITICAL() (gCritical++, gCritEntries++)
#define taskEXIT_CRITICAL()  (gCritical--)
#define LOG_I(...) ((void)0)
static unsigned gLogE;
#define LOG_E(...) (gLogE++)

typedef enum { WIFI_MANAGER_EVENT_INIT, WIFI_MANAGER_EVENT_DEINIT } wifi_manager_event_t;
static unsigned gInits, gDeinits;
static bool SendEvent(wifi_manager_event_t e)
{
    if (e == WIFI_MANAGER_EVENT_INIT) gInits++; else gDeinits++;
    return true;
}
static void InvalidateStaLinkState(void) {}
static bool gTeardownWindow;
static bool IsWithinApplyTeardownWindow(void) { return gTeardownWindow; }

static uint32_t gHifRequests;
uint32_t hif_rx_reset_requests(void) { return gHifRequests; }
/* #1592: the HIF's send-side reason, and its zero-grant streak. */
static const char *gHifWhy;
const char *hif_take_send_reset_reason(void) { const char *w = gHifWhy; gHifWhy = NULL; return w; }
void hif_boot_scrub(void) { }
static uint32_t gZeroTotal, gRealTotal, gEpoch;
void hif_grant_counts(uint32_t *z, uint32_t *r, uint32_t *e)
{
    *z = gZeroTotal; *r = gRealTotal; *e = gEpoch;
}
static uint32_t gZgSnapZero[WINC_ZERO_GRANT_SNAPS];
static uint32_t gZgSnapReal[WINC_ZERO_GRANT_SNAPS];
static TickType_t gZgSnapTick[WINC_ZERO_GRANT_SNAPS];
static uint32_t gZgSnapNext;
static uint32_t gZgSnapCount;
static uint32_t gZgEpoch;
static uint32_t gZgZeroSeen;
static TickType_t gZgFreshTick;
static void ZeroGrantWindowRestart(void);
static volatile uint32_t gWincZeroGrantResets;

struct wifi_settings { uint8_t isEnabled; };
static struct wifi_settings gSettings;
/* fw#1605 re-gate 2: the escalation tests the FW-update flags. A copy of the
 * union and its accessor (wifi_manager.c); only these two bits are used. */
typedef union {
    enum {
        WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED = 1 << 8,
        WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY = 1 << 9,
    } flag;
    uint16_t value;
} wifi_manager_stateFlag_t;
static uint8_t GetEventFlagStatus(wifi_manager_stateFlag_t s, uint16_t flag)
{
    return (s.value & flag) ? 1 : 0;
}
static struct {
    struct wifi_settings *pWifiSettings;
    wifi_manager_stateFlag_t eventFlags;
} gStateMachineContext = { &gSettings, { .value = 0 } };
static volatile TickType_t gWifiReinitDeadlineTick;
static volatile bool gApplyInProgress;
static volatile TickType_t gApplyInProgressDeadlineTick;
static volatile bool gWincDeepPowerOff;
static volatile bool gDefaultNameSuffixKnown; /* #1351: must NOT be written by wifi_manager_Deinit */
static uint32_t gRxResetHandled;   /* r5+; unused by older sources */
/* r6+. A copy: a rename in wifi_manager.c fails this build, not the test. */
typedef enum {
    HARD_RESET_QUEUED,
    HARD_RESET_REFUSED,
    HARD_RESET_QUEUE_FAILED,
} hard_reset_result_t;
static hard_reset_result_t HardResetImpl(void);

/* iperf2.c's side. */
enum { IPERF2_MODE_IDLE, IPERF2_MODE_ACTIVE };
static struct { int mode; unsigned long long bytes_confirmed; } gCtx;
static volatile bool gAutoResetOnStop = true;
static int gPreemptPowerOff;        /* LAN:POWer 0 lands inside Iperf2_Stop */
bool wifi_manager_PowerOff(void);
static void FinalizeStats(void)
{
    /* Iperf2_Stop() has passed its active-mode check: the point the audit
     * had USB SCPI (priority 7) preempt it with LAN:POWer 0. */
    if (gPreemptPowerOff) { gPreemptPowerOff = 0; (void)wifi_manager_PowerOff(); }
}
static void CloseAll(void) {}
static void ResetContext(void) { gCtx.mode = IPERF2_MODE_IDLE; }

void Iperf2_Stop(void);
static void MaybeAutoReset(void);
bool wifi_manager_HardReset(void);

/* #1602: the WINC driver's side, and the escalation's state. */
typedef enum {
    SYS_STATUS_ERROR_EXTENDED = -10,
    SYS_STATUS_ERROR = -1,
    SYS_STATUS_UNINITIALIZED = 0,
    SYS_STATUS_BUSY = 1,
    SYS_STATUS_READY = 2,
} SYS_STATUS;
typedef uintptr_t SYS_MODULE_OBJ;
#define SYS_MODULE_OBJ_INVALID ((SYS_MODULE_OBJ)-1)
static struct { SYS_MODULE_OBJ drvWifiWinc; } sysObj;
static SYS_STATUS gDrvStatus;
static SYS_STATUS WDRV_WINC_Status(SYS_MODULE_OBJ o)
{
    return o == SYS_MODULE_OBJ_INVALID ? SYS_STATUS_ERROR : gDrvStatus;
}
static bool gWincInitFaultEpisode;
static uint32_t gWincInitFaultBackoffMs;
static volatile uint32_t gWincInitFaultResets;
static bool ArmHardResetForLocked(uint32_t delayMs);
static void WincInitFaultEpisodeEndLocked(void);
static bool StandbyReinitRequestLocked(bool userEnabled);

#include "gen_881_wifi_reset.h"

/* ---- helpers ---------------------------------------------------------- */
static void wifi_up(void)
{
    gSettings.isEnabled = 1;
    gWincDeepPowerOff = false;
    gWifiReinitDeadlineTick = 0;
    gApplyInProgress = false;
    gInits = gDeinits = 0;
    gCritical = 0;
    gNow = 1000;
    gCtx.mode = IPERF2_MODE_IDLE;
    gAutoResetOnStop = true;
    gPreemptPowerOff = 0;
    gTeardownWindow = false;
    gLogE = 0;
    gStateMachineContext.eventFlags.value = 0;
}

static int reset_armed(void) { return gWifiReinitDeadlineTick != 0; }

/* #1592: drive the backstop for ms, one pass per 100 ms. Each step adds z
 * zero grants, and r real ones on every real_every_ms-th ms (0 = never).
 * -> ms into the drive when a reset first armed, or -1. */
static long drive(uint32_t ms, uint32_t z, uint32_t r, uint32_t real_every_ms)
{
    long first = -1;
    uint32_t t;
    for (t = 100u; t <= ms; t += 100u) {
        gNow += 100u;
        gZeroTotal += z;
        if (r != 0u && real_every_ms != 0u && t % real_every_ms == 0u)
            gRealTotal += r;
        MaybeResetWincForZeroGrants();
        if (first < 0 && reset_armed())
            first = (long)t;
    }
    return first;
}

/* The drained WINC measured on the bench: ~165 zero grants/s with ~1 real
 * grant/s among them (>99% zero). */
static long drive_drained(uint32_t ms) { return drive(ms, 17u, 1u, 1000u); }

static void zero_grants_reset_clean(void)
{
    wifi_up();
    gZeroTotal = gRealTotal = 0;
    gZgEpoch = gEpoch;
    gZgZeroSeen = gZeroTotal;
    ZeroGrantWindowRestart();
    gWincZeroGrantResets = 0;
}

static void assert_wifi_stays_off(void)
{
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gInits, 0);
    ASSERT_EQ(gSettings.isEnabled, 0);
    ASSERT_EQ(gCritical, 0);
}

/* ---- MaybeResetWincForRxDone ----------------------------------------- */

/* Baseline: with WiFi up, a request is served by one hard reset. */
TEST(request_is_served_by_one_reset_while_wifi_is_up)
{
    wifi_up();
    gHifRequests++;
    MaybeResetWincForRxDone();
    ASSERT_EQ(reset_armed(), 1);
    ASSERT_EQ(gDeinits, 1);
    ASSERT_EQ(gSettings.isEnabled, 0);
    MaybeResetWincForRxDone();              /* served once, not again */
    ASSERT_EQ(gDeinits, 1);
    ASSERT_EQ(gCritical, 0);
}

/* The r4 audit's sequence: request, then POWer 0, then the manager loop. */
TEST(power_off_cancels_a_pending_reset_request)
{
    wifi_up();
    gHifRequests++;
    ASSERT_TRUE(wifi_manager_PowerOff());
    MaybeResetWincForRxDone();
    assert_wifi_stays_off();
    ASSERT_EQ(gWincDeepPowerOff, true);
    ASSERT_EQ(gDeinits, 1);                 /* PowerOff's own, only */
}

/* #1351 (reverses #1266 r3): closing the WINC must NOT forget the cached MAC
 * suffix. The MAC is the module's own, so the next start applies the same
 * suffix, and a bare default staged while the module is down (standby, then
 * LAN:FACRESET 0) must still be reported as "DAQiFi-XXXX". #1266 cleared a flag
 * here, which made the getters report "" after a close. Drives the REAL
 * function bodies (spliced from wifi_manager.c), including the button-standby
 * path through wifi_manager_Deinit. */
TEST(deinit_keeps_the_default_name_suffix)
{
    wifi_up();
    gDefaultNameSuffixKnown = true;
    ASSERT_TRUE(wifi_manager_Deinit());
    ASSERT_EQ(gDefaultNameSuffixKnown, true);
    ASSERT_EQ(gDeinits, 1);                 /* the event is queued, not processed */
}

TEST(power_off_keeps_the_default_name_suffix)
{
    wifi_up();
    gDefaultNameSuffixKnown = true;
    ASSERT_TRUE(wifi_manager_PowerOff());
    ASSERT_EQ(gDefaultNameSuffixKnown, true);
}

/* A request counted while WiFi is already off is consumed, not served, and
 * does not resurface once WiFi is enabled again. */
TEST(request_while_wifi_is_off_is_consumed)
{
    wifi_up();
    ASSERT_TRUE(wifi_manager_PowerOff());
    gHifRequests++;
    MaybeResetWincForRxDone();
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gDeinits, 1);
    gSettings.isEnabled = 1;                /* POWer 1 brought it back */
    gWincDeepPowerOff = false;
    MaybeResetWincForRxDone();
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gDeinits, 1);
}

/* POWer 0 then POWer 1 before the manager loop runs: the bring-up
 * re-initialises the WINC, so the request the power-off superseded must not
 * cost a second, spurious reset afterwards. */
TEST(request_superseded_by_power_off_stays_consumed_after_power_on)
{
    wifi_up();
    gHifRequests++;
    ASSERT_TRUE(wifi_manager_PowerOff());
    gSettings.isEnabled = 1;                /* POWer 1 (wifi_manager_PowerOn) */
    gWincDeepPowerOff = false;
    MaybeResetWincForRxDone();
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gDeinits, 1);
}

/* A request during a reset already in flight is served by that reset: its
 * deadline is not pushed back and no second DEINIT is queued. */
TEST(request_during_a_reset_in_flight_is_served_by_it)
{
    TickType_t armed;
    wifi_up();
    ASSERT_TRUE(wifi_manager_HardReset());
    armed = gWifiReinitDeadlineTick;
    gNow += 500;
    gHifRequests++;
    MaybeResetWincForRxDone();
    ASSERT_EQ(gWifiReinitDeadlineTick, armed);
    ASSERT_EQ(gDeinits, 1);
}

/* ---- iperf2's auto-reset (real Iperf2_Stop / MaybeAutoReset) ---------- */

/* The r5 audit's sequence: a HIF request arms a reset; MaybeResetWincFor-
 * RxDone() then runs Iperf2_Stop() on a live session with AUTOReset on, and
 * LAN:POWer 0 preempts it after its active-mode check. When Stop resumes,
 * its auto-reset must not re-arm the deferred INIT. */
TEST(iperf_auto_reset_after_a_preempting_power_off_is_refused)
{
    wifi_up();
    gCtx.mode = IPERF2_MODE_ACTIVE;
    gPreemptPowerOff = 1;
    gHifRequests++;
    MaybeResetWincForRxDone();
    assert_wifi_stays_off();
    ASSERT_EQ(gWincDeepPowerOff, true);
}

/* The same preemption with no HIF request: an iperf stop of its own. */
TEST(iperf_stop_preempted_by_power_off_does_not_reset)
{
    wifi_up();
    gCtx.mode = IPERF2_MODE_ACTIVE;
    gPreemptPowerOff = 1;
    Iperf2_Stop();
    assert_wifi_stays_off();
}

/* Baseline: an iperf session ending while WiFi is up still auto-resets. */
TEST(iperf_session_end_while_wifi_is_up_still_resets)
{
    wifi_up();
    gCtx.mode = IPERF2_MODE_ACTIVE;
    Iperf2_Stop();
    ASSERT_EQ(reset_armed(), 1);
    ASSERT_TRUE(gDeinits >= 1);
}

/* ---- wifi_manager_HardReset (LAN:HRESet; the APPLY divert's core) ----- */

TEST(hard_reset_arms_while_wifi_is_up)
{
    wifi_up();
    ASSERT_TRUE(wifi_manager_HardReset());
    ASSERT_EQ(reset_armed(), 1);
    ASSERT_EQ(gSettings.isEnabled, 0);
    ASSERT_EQ(gDeinits, 1);
}

TEST(hard_reset_is_refused_while_powered_off)
{
    wifi_up();
    ASSERT_TRUE(wifi_manager_PowerOff());
    ASSERT_FALSE(wifi_manager_HardReset());
    assert_wifi_stays_off();
    ASSERT_EQ(gDeinits, 1);
}

/* PowerOff() sets the latch, then runs Deinit(). A reset from another task
 * between the two (LAN:POWer 0 over TCP SCPI on the WifiTask, preempted by
 * LAN:HRESet over USB) still sees WiFi enabled; only the latch stops it. */
TEST(hard_reset_is_refused_between_the_power_off_latch_and_its_deinit)
{
    wifi_up();
    gWincDeepPowerOff = true;               /* PowerOff's first store */
    ASSERT_FALSE(wifi_manager_HardReset());
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gDeinits, 0);
}

TEST(hard_reset_is_refused_while_wifi_is_disabled)
{
    wifi_up();
    ASSERT_TRUE(wifi_manager_Deinit());     /* ENAbled 0 + APPLY, or standby */
    ASSERT_FALSE(wifi_manager_HardReset());
    assert_wifi_stays_off();
}

/* ---- tick wrap (codex r5, blind leg) --------------------------------- */

/* now + 2000 ticks wraps to exactly 0, the "no deadline" sentinel. Stored
 * as is, the deferred INIT is never scheduled and WiFi stays off for good. */
TEST(deadline_that_wraps_to_zero_is_still_armed)
{
    wifi_up();
    gNow = 0xFFFFF830u;                     /* + 2000 == 0 (mod 2^32) */
    ASSERT_TRUE(wifi_manager_HardReset());
    ASSERT_EQ(reset_armed(), 1);
    /* ProcessState's expiry test, (int32_t)(now - deadline) >= 0, is wrap
     * safe: not yet due at arming, due 2001 ticks after it. */
    ASSERT_TRUE((int32_t)(gNow - gWifiReinitDeadlineTick) < 0);
    ASSERT_TRUE((int32_t)((TickType_t)(gNow + 2001u) - gWifiReinitDeadlineTick) >= 0);
}

TEST(hif_request_deadline_that_wraps_to_zero_is_still_armed)
{
    wifi_up();
    gNow = 0xFFFFF830u;
    gHifRequests++;
    MaybeResetWincForRxDone();
    ASSERT_EQ(reset_armed(), 1);
}

/* ---- #1592: MaybeResetWincForZeroGrants ------------------------------ */

/* The backstop judges a window: a drained WINC that still frees the odd
 * buffer (the #1597 case: real grants interleaved) is reset within one
 * window and a slot of the drain starting -- once. */
TEST(drained_winc_with_interleaved_real_grants_resets_within_a_window)
{
    long at;
    zero_grants_reset_clean();
    at = drive_drained(3u * WINC_ZERO_GRANT_WINDOW_MS);
    ASSERT_TRUE(at >= (long)WINC_ZERO_GRANT_WINDOW_MS);
    ASSERT_TRUE(at <= (long)(WINC_ZERO_GRANT_WINDOW_MS + WINC_ZERO_GRANT_SLOT_MS + 100u));
    ASSERT_EQ(gDeinits, 1);
    ASSERT_EQ(gWincZeroGrantResets, 1);       /* the reset in flight is not re-armed */
    ASSERT_EQ(gCritical, 0);
}

/* A healthy busy WINC answers 0 now and then, between real grants. */
TEST(few_zero_grants_among_many_real_ones_never_reset)
{
    zero_grants_reset_clean();
    ASSERT_EQ(drive(60000u, 5u, 20u, 100u), -1);   /* 20% zero, 250 per window */
    ASSERT_EQ(gWincZeroGrantResets, 0);
}

/* The fraction boundary: 94% zero is a busy WINC, 96% is a drained one. */
TEST(zero_fraction_just_under_the_threshold_never_resets)
{
    zero_grants_reset_clean();
    ASSERT_EQ(drive(60000u, 47u, 3u, 100u), -1);   /* 94% */
    zero_grants_reset_clean();
    ASSERT_TRUE(drive(60000u, 48u, 2u, 100u) > 0);  /* 96% */
}

/* All zero, but too few to be a WINC refusing a sender: no reset. */
TEST(all_zero_but_fewer_than_the_minimum_never_resets)
{
    zero_grants_reset_clean();
    ASSERT_EQ(drive(60000u, 1u, 0u, 0u), -1);      /* 10/s: 50-56 per window */
    ASSERT_EQ(gWincZeroGrantResets, 0);
}

/* Old evidence does not reset a WINC nobody is sending to; once a send is
 * refused again the grants are fresh and the reset follows. */
TEST(stale_zero_grants_never_reset_until_they_resume)
{
    zero_grants_reset_clean();
    ASSERT_EQ(drive(3000u, 17u, 0u, 0u), -1);      /* drained, then the senders stop */
    ASSERT_EQ(drive(60000u, 0u, 0u, 0u), -1);
    ASSERT_EQ(gWincZeroGrantResets, 0);
    ASSERT_TRUE(drive(WINC_ZERO_GRANT_WINDOW_MS + WINC_ZERO_GRANT_SLOT_MS + 100u,
                      17u, 0u, 0u) > 0);
}

/* The freshness boundary: the newest zero grant just inside FRESH_MS
 * counts, one exactly FRESH_MS old does not. */
TEST(freshness_boundary)
{
    zero_grants_reset_clean();
    ASSERT_EQ(drive(WINC_ZERO_GRANT_WINDOW_MS - 1000u, 30u, 0u, 0u), -1);
    ASSERT_EQ(drive(WINC_ZERO_GRANT_FRESH_MS + 1000u, 0u, 0u, 0u), -1);
    zero_grants_reset_clean();
    ASSERT_EQ(drive(WINC_ZERO_GRANT_WINDOW_MS - 100u, 30u, 0u, 0u), -1);
    gNow += WINC_ZERO_GRANT_FRESH_MS - 1u;          /* window now full, grant still fresh */
    MaybeResetWincForZeroGrants();
    ASSERT_EQ(reset_armed(), 1);
}

/* A WINC (de)init -- an APPLY, or any reset -- restarts the window: zero
 * grants from before it never count after it. */
TEST(a_winc_init_restarts_the_window)
{
    long at;
    zero_grants_reset_clean();
    ASSERT_EQ(drive(WINC_ZERO_GRANT_WINDOW_MS - 200u, 17u, 0u, 0u), -1);
    gEpoch++;                                       /* hif_init() */
    at = drive(2u * WINC_ZERO_GRANT_WINDOW_MS, 17u, 0u, 0u);
    ASSERT_TRUE(at >= (long)WINC_ZERO_GRANT_WINDOW_MS);
}

/* Not while the user has WiFi off, and not inside an APPLY. */
TEST(zero_grant_reset_is_refused_while_wifi_is_disabled)
{
    zero_grants_reset_clean();
    gSettings.isEnabled = 0;
    gCritEntries = 0;
    ASSERT_EQ(drive_drained(3u * WINC_ZERO_GRANT_WINDOW_MS), -1);
    ASSERT_EQ(gDeinits, 0);
    ASSERT_EQ(gWincZeroGrantResets, 0);
    ASSERT_EQ(gCritical, 0);
    /* A refused reset starts a fresh window: it is asked again once per
     * window, not on every pass (100 passes here). */
    ASSERT_TRUE(gCritEntries >= 1u && gCritEntries <= 3u);
}

TEST(zero_grant_reset_waits_out_an_apply)
{
    zero_grants_reset_clean();
    gApplyInProgress = true;
    ASSERT_EQ(drive_drained(2u * WINC_ZERO_GRANT_WINDOW_MS), -1);
    gApplyInProgress = false;
    ASSERT_TRUE(drive_drained(200u) > 0);
}

/* A send-side HIF request is served like any other, and its reason taken
 * even when it cannot be served, so it is never logged against another. */
TEST(send_side_reason_is_taken_whether_or_not_served)
{
    wifi_up();
    gSettings.isEnabled = 0;
    gHifWhy = "poll timeout";
    gHifRequests++;
    MaybeResetWincForRxDone();
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_TRUE(gHifWhy == NULL);
}

/* #1592 r3: wifi_manager_Deinit() consumes a pending HIF request
 * (gRxResetHandled); its send-side reason must go with it, or the next,
 * unrelated RX-side reset would be logged with a stale reason. */
TEST(deinit_takes_a_pending_send_side_reason)
{
    wifi_up();
    gHifWhy = "request unconfirmed";
    gHifRequests++;
    ASSERT_TRUE(wifi_manager_Deinit());
    ASSERT_TRUE(gHifWhy == NULL);
}

/* ---- MaybeResetWincForInitFault (#1602) ------------------------------ */

/* WiFi up, the driver latched in an error state, no episode open. */
static void latched(void)
{
    wifi_up();
    sysObj.drvWifiWinc = 1;
    gDrvStatus = SYS_STATUS_ERROR;
    gWincInitFaultEpisode = false;
    gWincInitFaultBackoffMs = 0;
    gWincInitFaultResets = 0;
}

/* What ProcessState's deferred INIT does when the deadline expires. */
static void deferred_init_fires(void)
{
    gNow = gWifiReinitDeadlineTick;
    gWifiReinitDeadlineTick = 0;
    gSettings.isEnabled = 1;
}

static void assert_nothing_done(void)
{
    ASSERT_EQ(gDeinits, 0);
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gWincInitFaultResets, 0);
    ASSERT_EQ(gWincInitFaultEpisode, false);
    ASSERT_EQ(gCritical, 0);
}

/* fw#1605 re-gate 2: a WiFi firmware update owns the chip once requested.
 * The escalation's DEINIT would carry MainState into the bridge before the
 * update's APPLY, so it stands down: no DEINIT, nothing armed, no episode. */
static void escalation_stands_down_for(uint16_t flag)
{
    latched();
    gStateMachineContext.eventFlags.value = flag;
    ASSERT_TRUE(!MaybeResetWincForInitFault());
    ASSERT_EQ(gDeinits, 0);
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gSettings.isEnabled, 1);
    ASSERT_EQ(gWincInitFaultResets, 0);
    ASSERT_EQ(gWincInitFaultEpisode, false);
    ASSERT_EQ(gCritical, 0);
}
TEST(no_reset_while_a_wifi_fw_update_is_requested)
{
    escalation_stands_down_for(WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED);
}
TEST(no_reset_while_the_wifi_fw_update_bridge_runs)
{
    escalation_stands_down_for(WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY);
}

/* The defect: a latched driver gets ONE DEINIT, the deferred INIT is armed
 * for the minimum backoff, and no INIT is queued (it would race the DEINIT). */
TEST(a_latched_driver_error_queues_one_deinit)
{
    latched();
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(gDeinits, 1);
    ASSERT_EQ(gInits, 0);
    ASSERT_EQ(gWifiReinitDeadlineTick, gNow + WINC_INIT_FAULT_BACKOFF_MIN_MS);
    ASSERT_EQ(gSettings.isEnabled, 0);
    ASSERT_EQ(gWincInitFaultResets, 1);
    ASSERT_EQ(gWincInitFaultEpisode, true);
    ASSERT_EQ(gCritical, 0);
}

/* Every negative status is a latch, not just SYS_STATUS_ERROR. */
TEST(an_extended_error_status_is_a_latch_too)
{
    latched();
    gDrvStatus = SYS_STATUS_ERROR_EXTENDED;
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(gDeinits, 1);
}

/* Each failed retry doubles the delay: 2, 4, 8, 16, 32, then 60 s, capped. */
TEST(the_backoff_doubles_to_a_60_s_cap)
{
    static const uint32_t want[] = { 2000u, 4000u, 8000u, 16000u, 32000u,
                                     60000u, 60000u, 60000u };
    unsigned i;
    latched();
    for (i = 0; i < sizeof want / sizeof want[0]; i++) {
        ASSERT_TRUE(MaybeResetWincForInitFault());
        ASSERT_EQ(gWifiReinitDeadlineTick - gNow, want[i]);
        deferred_init_fires();      /* ... and the init fails again */
    }
    ASSERT_EQ(gDeinits, 8);
    ASSERT_EQ(gWincInitFaultResets, 8);
}

/* A successful init (or a user's off, or an APPLY) ends the episode, and the
 * next one starts from the minimum again. */
TEST(an_ended_episode_restarts_the_backoff)
{
    latched();
    ASSERT_TRUE(MaybeResetWincForInitFault());
    deferred_init_fires();
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(gWifiReinitDeadlineTick - gNow, 4000u);
    deferred_init_fires();
    WincInitFaultEpisodeEndLocked();        /* the init succeeded */
    ASSERT_EQ(gWincInitFaultEpisode, false);
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(gWifiReinitDeadlineTick - gNow, 2000u);
    ASSERT_EQ(gWincInitFaultResets, 3);     /* the counter is not reset */
}

/* Logged once per episode, not once per retry. */
TEST(the_failure_is_logged_once_per_episode)
{
    latched();
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(gLogE, 1);
    deferred_init_fires();
    ASSERT_TRUE(MaybeResetWincForInitFault());
    deferred_init_fires();
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(gLogE, 1);
    deferred_init_fires();
    WincInitFaultEpisodeEndLocked();
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(gLogE, 2);
}

/* An init still in progress is not a fault. */
TEST(a_busy_or_uninitialised_driver_is_left_alone)
{
    latched();
    gDrvStatus = SYS_STATUS_BUSY;
    ASSERT_FALSE(MaybeResetWincForInitFault());
    gDrvStatus = SYS_STATUS_UNINITIALIZED;
    ASSERT_FALSE(MaybeResetWincForInitFault());
    gDrvStatus = SYS_STATUS_READY;
    ASSERT_FALSE(MaybeResetWincForInitFault());
    assert_nothing_done();
}

/* No driver object: the status call reports an error for it, but that is not
 * a latched driver (REINIT parks an invalid object on a healthy board). */
TEST(an_invalid_driver_object_is_left_alone)
{
    latched();
    sysObj.drvWifiWinc = SYS_MODULE_OBJ_INVALID;
    ASSERT_FALSE(MaybeResetWincForInitFault());
    assert_nothing_done();
}

/* Not inside an APPLY: the caller keeps re-queueing INIT and tries again once
 * the gate drops. */
TEST(no_reset_inside_an_apply)
{
    latched();
    gApplyInProgress = true;
    ASSERT_FALSE(MaybeResetWincForInitFault());
    assert_nothing_done();
    gApplyInProgress = false;
    gTeardownWindow = true;
    ASSERT_FALSE(MaybeResetWincForInitFault());
    assert_nothing_done();
    gTeardownWindow = false;
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(gDeinits, 1);
}

/* WiFi off by request: refused, nothing re-enables it. */
TEST(no_reset_while_wifi_is_disabled)
{
    latched();
    gSettings.isEnabled = 0;
    ASSERT_FALSE(MaybeResetWincForInitFault());
    assert_nothing_done();
}

/* A completed LAN:POWer 0 is never reset: Deinit zeroed isEnabled. */
TEST(no_reset_while_the_winc_is_powered_off)
{
    latched();
    ASSERT_TRUE(wifi_manager_PowerOff());
    gDeinits = 0;
    ASSERT_FALSE(MaybeResetWincForInitFault());
    assert_nothing_done();
    assert_wifi_stays_off();
    ASSERT_EQ(gWincDeepPowerOff, true);
}

/* fw#1605 final gate (F1): LAN:POWer 0, then ENAbled 1 + APPLY. The update
 * re-enables WiFi but only a successful init clears the latch, so when that
 * init failed the escalation used to refuse on the latch, forever. */
TEST(a_failed_init_after_an_apply_bring_up_from_power_off_is_reset)
{
    latched();
    ASSERT_TRUE(wifi_manager_PowerOff());
    gSettings.isEnabled = 1;               /* the APPLY's settings copy */
    ASSERT_EQ(gWincDeepPowerOff, true);
    gDeinits = 0;
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(gDeinits, 1);
    ASSERT_EQ(gWincInitFaultResets, 1);
    ASSERT_EQ(reset_armed(), 1);
    ASSERT_EQ(gCritical, 0);
}

/* Ignoring the latch cannot override a power-off in progress. PowerOff()
 * sets the latch, then Deinit(); an escalation between the two arms, and the
 * Deinit cancels it: WiFi stays off and the latch is kept for the DEINIT. */
TEST(a_reset_armed_inside_a_power_off_is_cancelled_by_its_deinit)
{
    latched();
    gWincDeepPowerOff = true;               /* PowerOff's first store */
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(reset_armed(), 1);
    ASSERT_TRUE(wifi_manager_Deinit());     /* PowerOff's second step */
    assert_wifi_stays_off();
    ASSERT_EQ(gWincDeepPowerOff, true);
    ASSERT_EQ(gWincInitFaultEpisode, false);
}

/* ...and in the other order the escalation is refused outright. */
TEST(a_reset_after_a_power_offs_deinit_is_refused)
{
    latched();
    gWincDeepPowerOff = true;
    ASSERT_TRUE(wifi_manager_Deinit());
    gDeinits = 0;
    ASSERT_FALSE(MaybeResetWincForInitFault());
    assert_nothing_done();
    assert_wifi_stays_off();
}

/* A reset already armed (any cause): drop this INIT -- the armed reset's
 * deferred INIT re-enters -- and arm nothing more. */
TEST(a_reset_in_flight_is_not_doubled)
{
    latched();
    gHifRequests++;
    MaybeResetWincForRxDone();              /* armed, DEINIT queued */
    ASSERT_EQ(gDeinits, 1);
    {
        const TickType_t deadline = gWifiReinitDeadlineTick;
        ASSERT_TRUE(MaybeResetWincForInitFault());
        ASSERT_EQ(gDeinits, 1);
        ASSERT_EQ(gWifiReinitDeadlineTick, deadline);
        ASSERT_EQ(gWincInitFaultResets, 0);
        ASSERT_EQ(gWincInitFaultEpisode, false);
    }
}

/* LAN:POWer 0 during an episode: the pending reset is cancelled, the episode
 * ends, and a latched driver seen afterwards is not reset. */
TEST(power_off_ends_an_episode_and_stays_off)
{
    latched();
    ASSERT_TRUE(MaybeResetWincForInitFault());
    deferred_init_fires();
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_TRUE(wifi_manager_PowerOff());
    ASSERT_EQ(gWincInitFaultEpisode, false);
    ASSERT_EQ(gWincInitFaultBackoffMs, 0);
    assert_wifi_stays_off();
    {
        const unsigned deinits = gDeinits;
        ASSERT_FALSE(MaybeResetWincForInitFault());
        ASSERT_EQ(gDeinits, deinits);
        assert_wifi_stays_off();
    }
}

/* The other callers keep their 2 s. */
TEST(other_resets_keep_their_2_s_delay)
{
    latched();
    ASSERT_TRUE(MaybeResetWincForInitFault());   /* backoff now 4 s */
    deferred_init_fires();
    ASSERT_TRUE(wifi_manager_HardReset());
    ASSERT_EQ(gWifiReinitDeadlineTick - gNow, 2000u);
}

/* fw#1605 audit round 2, bench leg S (2 of 2): the standby's PowerOff()
 * leaves the deep-power-down latch set, and the escalation then refused while
 * it was. So when the power-up's init failed, nothing reset the WINC. The
 * power-up's bring-up request clears the latch, as PowerOn() does (and the
 * escalation no longer honours it, final gate). */
TEST(a_failed_init_after_a_standby_power_up_is_reset)
{
    latched();
    ASSERT_TRUE(wifi_manager_PowerOff());           /* standby entry */
    ASSERT_EQ(gWincDeepPowerOff, true);
    ASSERT_EQ(gSettings.isEnabled, 0);
    ASSERT_TRUE(StandbyReinitRequestLocked(true));   /* power-up, user has WiFi on */
    ASSERT_EQ(gSettings.isEnabled, 1);
    ASSERT_EQ(gWincDeepPowerOff, false);
    gDeinits = 0;
    gDrvStatus = SYS_STATUS_ERROR;                  /* its init failed */
    ASSERT_TRUE(MaybeResetWincForInitFault());
    ASSERT_EQ(gDeinits, 1);
    ASSERT_EQ(gWincInitFaultResets, 1);
    ASSERT_EQ(gWincInitFaultEpisode, true);
    ASSERT_EQ(gCritical, 0);
}

/* A user who had WiFi off stays off across the power cycle, latch and all. */
TEST(a_standby_power_up_with_wifi_disabled_brings_nothing_up)
{
    latched();
    ASSERT_TRUE(wifi_manager_PowerOff());
    ASSERT_EQ(StandbyReinitRequestLocked(false), false);
    ASSERT_EQ(gSettings.isEnabled, 0);
    ASSERT_EQ(gWincDeepPowerOff, true);
    gDeinits = 0;
    ASSERT_EQ(MaybeResetWincForInitFault(), false);
    ASSERT_EQ(gDeinits, 0);
}

/* The power-up cancels a deferred INIT either way (#656). */
TEST(a_standby_power_up_cancels_a_pending_deferred_init)
{
    wifi_up();
    gWifiReinitDeadlineTick = 5;
    (void)StandbyReinitRequestLocked(true);
    ASSERT_EQ(gWifiReinitDeadlineTick, 0);
    gWifiReinitDeadlineTick = 5;
    (void)StandbyReinitRequestLocked(false);
    ASSERT_EQ(gWifiReinitDeadlineTick, 0);
}

int main(void)
{
    printf("#881 WINC resets vs. an explicit power-off\n");
    RUN(request_is_served_by_one_reset_while_wifi_is_up);
    RUN(power_off_cancels_a_pending_reset_request);
    RUN(deinit_keeps_the_default_name_suffix);
    RUN(power_off_keeps_the_default_name_suffix);
    RUN(request_while_wifi_is_off_is_consumed);
    RUN(request_superseded_by_power_off_stays_consumed_after_power_on);
    RUN(request_during_a_reset_in_flight_is_served_by_it);
    RUN(iperf_auto_reset_after_a_preempting_power_off_is_refused);
    RUN(iperf_stop_preempted_by_power_off_does_not_reset);
    RUN(iperf_session_end_while_wifi_is_up_still_resets);
    RUN(hard_reset_arms_while_wifi_is_up);
    RUN(hard_reset_is_refused_while_powered_off);
    RUN(hard_reset_is_refused_between_the_power_off_latch_and_its_deinit);
    RUN(hard_reset_is_refused_while_wifi_is_disabled);
    RUN(deadline_that_wraps_to_zero_is_still_armed);
    RUN(hif_request_deadline_that_wraps_to_zero_is_still_armed);
    RUN(drained_winc_with_interleaved_real_grants_resets_within_a_window);
    RUN(few_zero_grants_among_many_real_ones_never_reset);
    RUN(zero_fraction_just_under_the_threshold_never_resets);
    RUN(all_zero_but_fewer_than_the_minimum_never_resets);
    RUN(stale_zero_grants_never_reset_until_they_resume);
    RUN(freshness_boundary);
    RUN(a_winc_init_restarts_the_window);
    RUN(zero_grant_reset_is_refused_while_wifi_is_disabled);
    RUN(zero_grant_reset_waits_out_an_apply);
    RUN(send_side_reason_is_taken_whether_or_not_served);
    RUN(deinit_takes_a_pending_send_side_reason);
    RUN(a_latched_driver_error_queues_one_deinit);
    RUN(an_extended_error_status_is_a_latch_too);
    RUN(the_backoff_doubles_to_a_60_s_cap);
    RUN(an_ended_episode_restarts_the_backoff);
    RUN(the_failure_is_logged_once_per_episode);
    RUN(a_busy_or_uninitialised_driver_is_left_alone);
    RUN(an_invalid_driver_object_is_left_alone);
    RUN(no_reset_inside_an_apply);
    RUN(no_reset_while_wifi_is_disabled);
    RUN(no_reset_while_the_winc_is_powered_off);
    RUN(a_failed_init_after_an_apply_bring_up_from_power_off_is_reset);
    RUN(a_reset_armed_inside_a_power_off_is_cancelled_by_its_deinit);
    RUN(a_reset_after_a_power_offs_deinit_is_refused);
    RUN(a_reset_in_flight_is_not_doubled);
    RUN(no_reset_while_a_wifi_fw_update_is_requested);
    RUN(no_reset_while_the_wifi_fw_update_bridge_runs);
    RUN(power_off_ends_an_episode_and_stays_off);
    RUN(other_resets_keep_their_2_s_delay);
    RUN(a_failed_init_after_a_standby_power_up_is_reset);
    RUN(a_standby_power_up_with_wifi_disabled_brings_nothing_up);
    RUN(a_standby_power_up_cancels_a_pending_deferred_init);
    return TEST_SUMMARY();
}
