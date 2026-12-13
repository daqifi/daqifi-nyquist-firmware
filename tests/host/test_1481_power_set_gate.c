/* ==========================================================================
 * test_1481_power_set_gate.c -- issue #1481
 *
 * SYSTem:POWer:STATe 1 sent while a power-down was still pending used to be
 * swallowed as "already powered up", and the pending power-down then ran: the
 * later command lost, with OK and an empty error queue. Measured on fw
 * 148ed9ee: lost 8/8 when sent 0-0.5 s after POW 0, held 6/6 at >= 1.0 s.
 *
 * This runs the REAL decision (HAL/Power/PowerSetGate.h, included as-is --
 * it has no Harmony dependencies) over every (target, state, pending)
 * combination, and runs the OLD decision -- the early return the setter had
 * -- over the same rows. The two must disagree on exactly the rows where the
 * old setter lost a command, and agree everywhere else: a test that cannot
 * fail on the old code is not a regression test.
 *
 * It also runs PowerSet_Commit -- the decide-and-write the setter makes
 * inside one critical section, because SYST:POW:STAT runs on two tasks --
 * through the interleavings that a split decide-then-write gets wrong.
 *
 * check_1481_power_set_wiring.py pins that SCPI_SetPowerState actually calls
 * PowerSet_Commit inside the critical section and acts on each outcome.
 * ========================================================================== */

#include "test_framework.h"
#include "HAL/Power/PowerSetGate.h"

/* The pre-#1481 setter, as a decision: "already in the requested state" by
 * powerState alone, otherwise post the request. */
static PowerSetDecision old_decide(int target, POWER_STATE state,
                                   POWER_STATE_REQUEST pending) {
    (void)pending;
    if ((target == 0 && state == STANDBY) ||
        (target == 1 && state == POWERED_UP) ||
        (target == 2 && state == POWERED_UP_EXT_DOWN)) {
        return POWER_SET_NOOP;
    }
    return POWER_SET_APPLY;
}

/* The firmware's outcome for a request posted while DO_POWER_DOWN is pending
 * and powerState has not flipped: the old setter's NOOP left the down-request
 * in place (lost), and its APPLY overwrote it with an up-request while
 * SYST:POW:STAT 0 had already de-initialised WiFi (board up, WiFi dead). */
static int window(POWER_STATE state, POWER_STATE_REQUEST pending,
                  int inFlight) {
    return (pending == DO_POWER_DOWN || inFlight) && state != STANDBY;
}

/* The mirror: an up-request posted in STANDBY and not yet applied. Only a
 * POW 0 is lost there (it was a NOOP while the power-up then ran). */
static int up_window(int target, POWER_STATE state,
                     POWER_STATE_REQUEST pending) {
    return target == 0 && state == STANDBY &&
           (pending == DO_POWER_UP || pending == DO_POWER_UP_EXT_DOWN);
}

TEST(the_measured_loss_is_refused_not_swallowed) {
    /* The bench case: POW 0 posted from POWERED_UP, POW 1 before the flip. */
    ASSERT_EQ(old_decide(1, POWERED_UP, DO_POWER_DOWN), POWER_SET_NOOP);
    ASSERT_EQ(PowerSet_Decide(1, POWERED_UP, DO_POWER_DOWN, 0),
              POWER_SET_REFUSE_PENDING);
}

TEST(an_up_request_never_overwrites_a_pending_down_before_the_flip) {
    /* From EXT_DOWN, the old setter APPLIED a POW 1 over the pending down. */
    ASSERT_EQ(old_decide(1, POWERED_UP_EXT_DOWN, DO_POWER_DOWN),
              POWER_SET_APPLY);
    ASSERT_EQ(PowerSet_Decide(1, POWERED_UP_EXT_DOWN, DO_POWER_DOWN, 0),
              POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(PowerSet_Decide(2, POWERED_UP, DO_POWER_DOWN, 0),
              POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(PowerSet_Decide(2, POWERED_UP_EXT_DOWN, DO_POWER_DOWN, 0),
              POWER_SET_REFUSE_PENDING);
}

TEST(a_pow1_during_the_wifi_deinit_before_the_post_is_refused) {
    /* Bench, fix image without this input: a USB POW 1 0-0.3 s after a TCP
     * POW 0 arrived during the #400 de-init, before DO_POWER_DOWN was posted,
     * and was a silent no-op; the power-down then ran. */
    ASSERT_EQ(old_decide(1, POWERED_UP, NO_CHANGE), POWER_SET_NOOP);
    ASSERT_EQ(PowerSet_Decide(1, POWERED_UP, NO_CHANGE, 1),
              POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(PowerSet_Decide(0, POWERED_UP, NO_CHANGE, 1),
              POWER_SET_AWAIT_DOWN);
    /* After the flip, in-flight changes nothing: the old path is kept. */
    ASSERT_EQ(PowerSet_Decide(1, STANDBY, DO_POWER_DOWN, 1), POWER_SET_APPLY);
}

TEST(the_mirror_a_pow0_during_a_pending_powerup_is_refused) {
    /* Bench, fix image before this case: POW 0 sent 0-0.6 s after POW 1
     * from STANDBY was lost 7/8 -- the power-up then ran. */
    ASSERT_EQ(old_decide(0, STANDBY, DO_POWER_UP), POWER_SET_NOOP);
    ASSERT_EQ(PowerSet_Decide(0, STANDBY, DO_POWER_UP, 0),
              POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(PowerSet_Decide(0, STANDBY, DO_POWER_UP_EXT_DOWN, 0),
              POWER_SET_REFUSE_PENDING);
    /* Once it has landed, or outside STANDBY, POW 0 applies and wins. */
    ASSERT_EQ(PowerSet_Decide(0, POWERED_UP_EXT_DOWN, DO_POWER_UP, 0),
              POWER_SET_APPLY);
    ASSERT_EQ(PowerSet_Decide(0, POWERED_UP, DO_POWER_UP, 0),
              POWER_SET_APPLY);
    /* An up over an up is not refused: same direction, last one wins. */
    ASSERT_EQ(PowerSet_Decide(2, STANDBY, DO_POWER_UP, 0), POWER_SET_APPLY);
    ASSERT_EQ(PowerSet_Decide(1, STANDBY, DO_POWER_UP, 0), POWER_SET_APPLY);
    /* and the commit writes nothing for the refused POW 0 */
    volatile POWER_STATE_REQUEST pend = DO_POWER_UP;
    volatile uint32_t f = 0u;
    ASSERT_EQ(PowerSet_Commit(0, STANDBY, &pend, &f),
              POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(pend, DO_POWER_UP);
    ASSERT_EQ(f, 0u);
}

TEST(a_second_pow0_waits_and_posts_nothing) {
    ASSERT_EQ(PowerSet_Decide(0, POWERED_UP, DO_POWER_DOWN, 0),
              POWER_SET_AWAIT_DOWN);
    ASSERT_EQ(PowerSet_Decide(0, POWERED_UP_EXT_DOWN, DO_POWER_DOWN, 0),
              POWER_SET_AWAIT_DOWN);
}

TEST(after_the_flip_the_old_path_is_kept) {
    /* powerState == STANDBY with DO_POWER_DOWN still pending (the rails wait
     * for the LED sequence): a POW 1 is posted as before -- that path powers
     * up through the STANDBY handler and was measured to hold. */
    ASSERT_EQ(PowerSet_Decide(1, STANDBY, DO_POWER_DOWN, 0), POWER_SET_APPLY);
    ASSERT_EQ(PowerSet_Decide(2, STANDBY, DO_POWER_DOWN, 0), POWER_SET_APPLY);
    ASSERT_EQ(PowerSet_Decide(0, STANDBY, DO_POWER_DOWN, 0), POWER_SET_NOOP);
}

TEST(outside_the_window_new_equals_old_on_every_row) {
    static const POWER_STATE states[] = {STANDBY, POWERED_UP,
                                         POWERED_UP_EXT_DOWN};
    static const POWER_STATE_REQUEST pend[] = {NO_CHANGE, DO_POWER_UP,
                                               DO_POWER_UP_EXT_DOWN,
                                               DO_POWER_DOWN};
    int rows = 0, differ = 0;
    for (int t = 0; t <= 2; t++) {
        for (unsigned s = 0; s < sizeof states / sizeof *states; s++) {
            for (unsigned p = 0; p < sizeof pend / sizeof *pend; p++) {
                for (int f = 0; f <= 1; f++) {
                    PowerSetDecision n = PowerSet_Decide(t, states[s],
                                                         pend[p], f);
                    PowerSetDecision o = old_decide(t, states[s], pend[p]);
                    rows++;
                    if (window(states[s], pend[p], f)) {
                        differ++;
                        ASSERT_TRUE(n != o);
                        ASSERT_EQ(n, t == 0 ? POWER_SET_AWAIT_DOWN
                                            : POWER_SET_REFUSE_PENDING);
                    } else if (up_window(t, states[s], pend[p])) {
                        differ++;
                        ASSERT_EQ(o, POWER_SET_NOOP);
                        ASSERT_EQ(n, POWER_SET_REFUSE_PENDING);
                    } else {
                        ASSERT_EQ(n, o);
                    }
                }
            }
        }
    }
    ASSERT_EQ(rows, 72);
    /* down side: not-yet-flipped states (2) x {DOWN pending: in-flight 0 or
     * 1, or one of the 3 other requests with in-flight 1} (5) x 3 targets;
     * up side: target 0 x STANDBY x 2 up-requests x in-flight 0/1 */
    ASSERT_EQ(differ, 30 + 4);
}

TEST(the_wait_bound_covers_one_power_task_pass) {
    /* Power_UpdateState() runs once per 1000 ms, checked every ~100 ms. */
    ASSERT_TRUE(POWER_SET_DOWN_WAIT_MS >= 1100u);
    ASSERT_TRUE(POWER_SET_DOWN_WAIT_MS <= 5000u);
}

/* ---- PowerSet_Commit: decide and write as one step ------------------- */

typedef struct {
    POWER_STATE state;
    volatile POWER_STATE_REQUEST pending;
    volatile uint32_t inFlight;
} Board;

static PowerSetDecision commit(Board *b, int target) {
    return PowerSet_Commit(target, b->state, &b->pending, &b->inFlight);
}

TEST(two_concurrent_pow0_commit_once) {
    /* Interleaved: USB POW 0 commits, then TCP POW 0 runs before the first
     * has posted anything. The second must wait, not commit again. */
    Board b = {POWERED_UP, NO_CHANGE, 0u};
    ASSERT_EQ(commit(&b, 0), POWER_SET_APPLY);
    ASSERT_EQ(b.inFlight, 1u);
    ASSERT_EQ(b.pending, NO_CHANGE);      /* posted later, after the de-init */
    ASSERT_EQ(commit(&b, 0), POWER_SET_AWAIT_DOWN);
    ASSERT_EQ(b.inFlight, 1u);
}

TEST(a_pow1_after_a_committed_pow0_is_refused_and_writes_nothing) {
    Board b = {POWERED_UP, NO_CHANGE, 0u};
    ASSERT_EQ(commit(&b, 0), POWER_SET_APPLY);
    ASSERT_EQ(commit(&b, 1), POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(commit(&b, 2), POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(b.pending, NO_CHANGE);
    ASSERT_EQ(b.inFlight, 1u);
}

TEST(a_pow1_committed_first_is_overridden_by_a_later_pow0) {
    /* Last committed command wins, and neither is refused. */
    Board b = {POWERED_UP_EXT_DOWN, NO_CHANGE, 0u};
    ASSERT_EQ(commit(&b, 1), POWER_SET_APPLY);
    ASSERT_EQ(b.pending, DO_POWER_UP);
    ASSERT_EQ(b.inFlight, 0u);
    ASSERT_EQ(commit(&b, 0), POWER_SET_APPLY);
    ASSERT_EQ(b.inFlight, 1u);
}

TEST(the_split_decide_then_write_lets_both_pow0s_commit) {
    /* What the critical section prevents: both tasks decide before either
     * writes. Modelled with PowerSet_Decide + a later write, as the setter
     * had it; both would run the WiFi de-init and both would own the flag. */
    Board b = {POWERED_UP, NO_CHANGE, 0u};
    PowerSetDecision d1 = PowerSet_Decide(0, b.state, b.pending,
                                          b.inFlight != 0u);
    PowerSetDecision d2 = PowerSet_Decide(0, b.state, b.pending,
                                          b.inFlight != 0u);
    ASSERT_EQ(d1, POWER_SET_APPLY);
    ASSERT_EQ(d2, POWER_SET_APPLY);
    /* and PowerSet_Commit, run back to back, gives them different answers */
    Board c = {POWERED_UP, NO_CHANGE, 0u};
    ASSERT_TRUE(commit(&c, 0) != commit(&c, 0));
}

TEST(commit_writes_only_on_apply_and_only_its_own_field) {
    static const POWER_STATE states[] = {STANDBY, POWERED_UP,
                                         POWERED_UP_EXT_DOWN};
    static const POWER_STATE_REQUEST pend[] = {NO_CHANGE, DO_POWER_UP,
                                               DO_POWER_UP_EXT_DOWN,
                                               DO_POWER_DOWN};
    int rows = 0;
    for (int t = 0; t <= 2; t++) {
        for (unsigned s = 0; s < sizeof states / sizeof *states; s++) {
            for (unsigned p = 0; p < sizeof pend / sizeof *pend; p++) {
                for (uint32_t f = 0; f <= 1; f++) {
                    Board b = {states[s], pend[p], f};
                    PowerSetDecision want =
                            PowerSet_Decide(t, states[s], pend[p], f != 0u);
                    ASSERT_EQ(commit(&b, t), want);
                    rows++;
                    if (want != POWER_SET_APPLY) {
                        ASSERT_EQ(b.pending, pend[p]);
                        ASSERT_EQ(b.inFlight, f);
                    } else if (t == 0) {
                        ASSERT_EQ(b.pending, pend[p]);
                        ASSERT_EQ(b.inFlight, 1u);
                    } else {
                        ASSERT_EQ(b.pending, t == 1 ? DO_POWER_UP
                                                    : DO_POWER_UP_EXT_DOWN);
                        ASSERT_EQ(b.inFlight, f);
                    }
                }
            }
        }
    }
    ASSERT_EQ(rows, 72);
}

int main(void) {
    RUN(the_measured_loss_is_refused_not_swallowed);
    RUN(an_up_request_never_overwrites_a_pending_down_before_the_flip);
    RUN(a_pow1_during_the_wifi_deinit_before_the_post_is_refused);
    RUN(the_mirror_a_pow0_during_a_pending_powerup_is_refused);
    RUN(a_second_pow0_waits_and_posts_nothing);
    RUN(after_the_flip_the_old_path_is_kept);
    RUN(outside_the_window_new_equals_old_on_every_row);
    RUN(the_wait_bound_covers_one_power_task_pass);
    RUN(two_concurrent_pow0_commit_once);
    RUN(a_pow1_after_a_committed_pow0_is_refused_and_writes_nothing);
    RUN(a_pow1_committed_first_is_overridden_by_a_later_pow0);
    RUN(the_split_decide_then_write_lets_both_pow0s_commit);
    RUN(commit_writes_only_on_apply_and_only_its_own_field);
    return TEST_SUMMARY();
}
