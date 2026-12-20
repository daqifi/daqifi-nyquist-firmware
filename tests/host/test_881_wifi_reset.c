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
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_framework.h"

/* ---- prelude: what the spliced functions reference ------------------- */
typedef uint32_t TickType_t;
static TickType_t gNow = 1000;
static TickType_t xTaskGetTickCount(void) { return gNow; }
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
static int gCritical;
#define taskENTER_CRITICAL() (gCritical++)
#define taskEXIT_CRITICAL()  (gCritical--)
#define LOG_I(...) ((void)0)
#define LOG_E(...) ((void)0)

typedef enum { WIFI_MANAGER_EVENT_INIT, WIFI_MANAGER_EVENT_DEINIT } wifi_manager_event_t;
static unsigned gInits, gDeinits;
static bool SendEvent(wifi_manager_event_t e)
{
    if (e == WIFI_MANAGER_EVENT_INIT) gInits++; else gDeinits++;
    return true;
}
static void InvalidateStaLinkState(void) {}
static bool IsWithinApplyTeardownWindow(void) { return false; }

static uint32_t gHifRequests;
uint32_t hif_rx_reset_requests(void) { return gHifRequests; }
/* #1592: the HIF's send-side reason, and its zero-grant streak. */
static const char *gHifWhy;
const char *hif_take_send_reset_reason(void) { const char *w = gHifWhy; gHifWhy = NULL; return w; }
void hif_boot_scrub(void) { }
static uint32_t gStreak, gStreaks, gZeroTotal;
void hif_zero_grant_state(uint32_t *s, uint32_t *n, uint32_t *t)
{
    *s = gStreak; *n = gStreaks; *t = gZeroTotal;
}
static uint32_t gZeroGrantStreakTimed;
static TickType_t gZeroGrantStreakTick;
static uint32_t gZeroGrantTotalSeen;
static TickType_t gZeroGrantFreshTick;
static volatile uint32_t gWincZeroGrantResets;

struct wifi_settings { uint8_t isEnabled; };
static struct wifi_settings gSettings;
static struct { struct wifi_settings *pWifiSettings; } gStateMachineContext = { &gSettings };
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
}

static int reset_armed(void) { return gWifiReinitDeadlineTick != 0; }

/* #1592: a zero-grant streak of n, the s-th to begin, as the HIF reports it. */
static void zero_streak(uint32_t n, uint32_t s)
{
    gStreak = n; gStreaks = s; gZeroTotal += n;
}

/* The same streak, ms later, one zero grant longer: still being refused. */
static void zero_grants_continue(uint32_t ms)
{
    gNow += ms;
    gStreak++; gZeroTotal++;
}

/* Keep the streak growing for ms, one zero grant and one backstop pass
 * every 100 ms. */
static void zero_grants_keep_coming(uint32_t ms)
{
    uint32_t t;
    for (t = 0; t < ms; t += 100u) {
        zero_grants_continue(100u);
        MaybeResetWincForZeroGrants();
    }
}

static void zero_grants_reset_clean(void)
{
    wifi_up();
    gStreak = gStreaks = gZeroTotal = 0;
    gZeroGrantStreakTimed = 0;
    gZeroGrantStreakTick = 0;
    gZeroGrantTotalSeen = 0;
    gZeroGrantFreshTick = 0;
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

/* The backstop: WINC_ZERO_GRANT_RESET_COUNT zero grants in a row, first seen
 * WINC_ZERO_GRANT_RESET_MS ago and still coming, reset the WINC -- once. */
TEST(growing_zero_grant_streak_resets_the_winc_after_its_time)
{
    zero_grants_reset_clean();
    zero_streak(WINC_ZERO_GRANT_RESET_COUNT + 5u, 1);
    MaybeResetWincForZeroGrants();          /* first sighting starts the clock */
    ASSERT_EQ(reset_armed(), 0);
    zero_grants_keep_coming(WINC_ZERO_GRANT_RESET_MS - 100u);
    ASSERT_EQ(reset_armed(), 0);
    zero_grants_continue(100u);
    MaybeResetWincForZeroGrants();
    ASSERT_EQ(reset_armed(), 1);
    ASSERT_EQ(gDeinits, 1);
    ASSERT_EQ(gWincZeroGrantResets, 1);
    gNow += 10u * WINC_ZERO_GRANT_RESET_MS;  /* the streak lingers until reinit */
    MaybeResetWincForZeroGrants();
    ASSERT_EQ(gDeinits, 1);                  /* the reset in flight is not re-armed */
    ASSERT_EQ(gWincZeroGrantResets, 1);
    ASSERT_EQ(gCritical, 0);
}

/* #1592 r3: a streak that has stopped growing is not a WINC refusing sends:
 * its senders went away (a client lost, an idle device), and the streak only
 * ends at the next real grant. However long it stands, no reset; and once
 * zero grants come again, the reset follows within the fresh window. */
TEST(standing_zero_grant_streak_never_resets)
{
    zero_grants_reset_clean();
    zero_streak(WINC_ZERO_GRANT_RESET_COUNT, 1);
    MaybeResetWincForZeroGrants();
    gNow += 100u * WINC_ZERO_GRANT_RESET_MS;   /* nothing sent since */
    MaybeResetWincForZeroGrants();
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gWincZeroGrantResets, 0);
    zero_grants_continue(10u);                 /* a send is refused again */
    MaybeResetWincForZeroGrants();
    ASSERT_EQ(reset_armed(), 1);
    ASSERT_EQ(gWincZeroGrantResets, 1);
}

/* The last zero grant must be within WINC_ZERO_GRANT_RESET_FRESH_MS. */
TEST(zero_grant_streak_quiet_for_the_fresh_window_does_not_reset)
{
    zero_grants_reset_clean();
    zero_streak(WINC_ZERO_GRANT_RESET_COUNT, 1);
    MaybeResetWincForZeroGrants();
    zero_grants_keep_coming(WINC_ZERO_GRANT_RESET_MS - 100u);
    ASSERT_EQ(reset_armed(), 0);
    gNow += WINC_ZERO_GRANT_RESET_FRESH_MS;    /* then silence */
    MaybeResetWincForZeroGrants();
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gWincZeroGrantResets, 0);

    /* One ms less silence, and the same streak is still fresh: reset. */
    zero_grants_reset_clean();
    zero_streak(WINC_ZERO_GRANT_RESET_COUNT, 1);
    MaybeResetWincForZeroGrants();
    zero_grants_keep_coming(WINC_ZERO_GRANT_RESET_MS - 100u);
    gNow += WINC_ZERO_GRANT_RESET_FRESH_MS - 1u;
    MaybeResetWincForZeroGrants();
    ASSERT_EQ(reset_armed(), 1);
    ASSERT_EQ(gWincZeroGrantResets, 1);
}

/* A short streak is a busy WINC, however long it lasts. */
TEST(short_zero_grant_streak_never_resets)
{
    zero_grants_reset_clean();
    zero_streak(WINC_ZERO_GRANT_RESET_COUNT - 1u, 1);
    MaybeResetWincForZeroGrants();
    gNow += 100u * WINC_ZERO_GRANT_RESET_MS;
    MaybeResetWincForZeroGrants();
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gWincZeroGrantResets, 0);
}

/* Streaks broken by a real grant are separate: each is timed from its own
 * first sighting, so many short ones never add up to a reset. */
TEST(each_new_zero_grant_streak_is_timed_afresh)
{
    uint32_t i;
    zero_grants_reset_clean();
    for (i = 1; i <= 10; i++) {
        zero_streak(WINC_ZERO_GRANT_RESET_COUNT + 1u, i);
        MaybeResetWincForZeroGrants();
        gNow += WINC_ZERO_GRANT_RESET_MS - 1u;
        MaybeResetWincForZeroGrants();
    }
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gWincZeroGrantResets, 0);
}

/* Not while the user has WiFi off, and not inside an APPLY. */
TEST(zero_grant_reset_is_refused_while_wifi_is_disabled)
{
    zero_grants_reset_clean();
    gSettings.isEnabled = 0;
    zero_streak(WINC_ZERO_GRANT_RESET_COUNT, 1);
    MaybeResetWincForZeroGrants();
    zero_grants_keep_coming(WINC_ZERO_GRANT_RESET_MS + 100u);
    ASSERT_EQ(reset_armed(), 0);
    ASSERT_EQ(gDeinits, 0);
    ASSERT_EQ(gWincZeroGrantResets, 0);
    ASSERT_EQ(gCritical, 0);
}

TEST(zero_grant_reset_waits_out_an_apply)
{
    zero_grants_reset_clean();
    zero_streak(WINC_ZERO_GRANT_RESET_COUNT, 1);
    MaybeResetWincForZeroGrants();
    gApplyInProgress = true;
    zero_grants_keep_coming(WINC_ZERO_GRANT_RESET_MS);
    ASSERT_EQ(reset_armed(), 0);
    gApplyInProgress = false;
    zero_grants_continue(100u);
    MaybeResetWincForZeroGrants();
    ASSERT_EQ(reset_armed(), 1);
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
    RUN(growing_zero_grant_streak_resets_the_winc_after_its_time);
    RUN(standing_zero_grant_streak_never_resets);
    RUN(zero_grant_streak_quiet_for_the_fresh_window_does_not_reset);
    RUN(short_zero_grant_streak_never_resets);
    RUN(each_new_zero_grant_streak_is_timed_afresh);
    RUN(zero_grant_reset_is_refused_while_wifi_is_disabled);
    RUN(zero_grant_reset_waits_out_an_apply);
    RUN(send_side_reason_is_taken_whether_or_not_served);
    RUN(deinit_takes_a_pending_send_side_reason);
    return TEST_SUMMARY();
}
