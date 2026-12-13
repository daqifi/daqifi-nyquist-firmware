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
 * And it runs PowerSet_DownOutcome -- where a power-down stands, which
 * SYST:POW:STAT 0 waits on and answers from -- over every snapshot, along the
 * commit-to-Power_Down() sequence, and through the expiry and the one
 * cancellation (a button power-up in STANDBY before Power_Down()).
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

/* A request posted while a power-down is pending -- DO_POWER_DOWN posted, or
 * committed and not yet posted -- in ANY powerState. Before the flip the old
 * setter's NOOP left the down-request in place (lost), and its APPLY overwrote
 * it while SYST:POW:STAT 0 had already de-initialised WiFi. After the flip,
 * its APPLY posted an up-request that Power_Down() then erased (audit r1:
 * the flip and Power_Down() are one pass apart by the SD-log close). */
static int window(POWER_STATE state, POWER_STATE_REQUEST pending,
                  int inFlight) {
    (void)state;
    return pending == DO_POWER_DOWN || inFlight;
}

/* The mirror: an up-request posted in STANDBY and not yet applied. Only a
 * POW 0 is lost there (it was a NOOP while the power-up then ran). */
static int up_window(int target, POWER_STATE state,
                     POWER_STATE_REQUEST pending, int inFlight) {
    return target == 0 && state == STANDBY && !inFlight &&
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
    /* Audit r1 F2: a button long-press completes a shutdown during the
     * de-init (STANDBY, NO_CHANGE) while the flag is still up. A POW 1 must
     * still be refused: the in-flight POW 0 will post DO_POWER_DOWN over it. */
    ASSERT_EQ(PowerSet_Decide(1, STANDBY, NO_CHANGE, 1),
              POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(PowerSet_Decide(2, STANDBY, NO_CHANGE, 1),
              POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(PowerSet_Decide(1, STANDBY, DO_POWER_DOWN, 1),
              POWER_SET_REFUSE_PENDING);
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

TEST(after_the_flip_the_down_is_pending_until_power_down) {
    /* Audit r1 F1: powerState == STANDBY with DO_POWER_DOWN still posted --
     * the SD log is closing, Power_Down() has not run. The old path (and the
     * first version of this gate) posted DO_POWER_UP, which Power_Down() then
     * cleared to NO_CHANGE: OK, empty queue, board off. */
    ASSERT_EQ(old_decide(1, STANDBY, DO_POWER_DOWN), POWER_SET_APPLY);
    ASSERT_EQ(PowerSet_Decide(1, STANDBY, DO_POWER_DOWN, 0),
              POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(PowerSet_Decide(2, STANDBY, DO_POWER_DOWN, 0),
              POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(PowerSet_Decide(0, STANDBY, DO_POWER_DOWN, 0),
              POWER_SET_AWAIT_DOWN);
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
                    } else if (up_window(t, states[s], pend[p], f)) {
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
    /* down side: every state (3) x {DOWN posted: in-flight 0 or 1, or one of
     * the 3 other requests with in-flight 1} (5) x 3 targets = 45;
     * up side: target 0 x STANDBY x 2 up-requests x in-flight 0 = 2 (with
     * in-flight 1 the down side's AWAIT wins). */
    ASSERT_EQ(differ, 45 + 2);
}

TEST(the_wait_bound_covers_one_power_task_pass) {
    /* Power_UpdateState() runs once per 1000 ms, checked every ~100 ms. An SD
     * log close can outlast it; that is the COMPLETING answer, not a bound
     * to raise. */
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

/* ---- the power-down's outcome: completion, expiry, cancellation ------ */

TEST(outcome_over_every_snapshot) {
    static const POWER_STATE states[] = {STANDBY, POWERED_UP,
                                         POWERED_UP_EXT_DOWN};
    static const POWER_STATE_REQUEST pend[] = {NO_CHANGE, DO_POWER_UP,
                                               DO_POWER_UP_EXT_DOWN,
                                               DO_POWER_DOWN};
    int rows = 0, done = 0, completing = 0, cancelled = 0;
    for (unsigned s = 0; s < sizeof states / sizeof *states; s++) {
        for (unsigned p = 0; p < sizeof pend / sizeof *pend; p++) {
            for (int f = 0; f <= 1; f++) {
                PowerSetDownOutcome o =
                        PowerSet_DownOutcome(states[s], pend[p], f);
                rows++;
                if (pend[p] == DO_POWER_DOWN || f) {
                    ASSERT_EQ(o, POWER_SET_DOWN_COMPLETING);
                    completing++;
                } else if (states[s] == STANDBY && pend[p] == NO_CHANGE) {
                    ASSERT_EQ(o, POWER_SET_DOWN_DONE);
                    done++;
                } else {
                    ASSERT_EQ(o, POWER_SET_DOWN_CANCELLED);
                    cancelled++;
                }
            }
        }
    }
    ASSERT_EQ(rows, 24);
    ASSERT_EQ(done, 1);
    ASSERT_EQ(completing, 3 * (2 + 3));
    ASSERT_EQ(cancelled, 24 - 1 - 15);
}

TEST(the_flip_alone_is_not_completion) {
    /* Audit r1 F1: STANDBY with DO_POWER_DOWN still posted is the SD-log
     * close, before Power_Down(). The first version answered here. */
    ASSERT_EQ(PowerSet_DownOutcome(STANDBY, DO_POWER_DOWN, 0),
              POWER_SET_DOWN_COMPLETING);
    ASSERT_EQ(PowerSet_DownOutcome(STANDBY, NO_CHANGE, 0),
              POWER_SET_DOWN_DONE);
}

TEST(the_down_is_pending_continuously_from_commit_to_power_down) {
    /* commit -> (de-init) -> post -> flip -> Power_Down: at no step may a
     * POW 1 be accepted, and the outcome is COMPLETING until the end. */
    Board b = {POWERED_UP, NO_CHANGE, 0u};
    ASSERT_EQ(commit(&b, 0), POWER_SET_APPLY);
    ASSERT_EQ(PowerSet_DownOutcome(b.state, b.pending, b.inFlight != 0u),
              POWER_SET_DOWN_COMPLETING);
    ASSERT_EQ(commit(&b, 1), POWER_SET_REFUSE_PENDING);
    PowerSet_PostDown(&b.pending, &b.inFlight);
    ASSERT_EQ(b.pending, DO_POWER_DOWN);
    ASSERT_EQ(b.inFlight, 0u);
    ASSERT_EQ(PowerSet_DownOutcome(b.state, b.pending, 0),
              POWER_SET_DOWN_COMPLETING);
    ASSERT_EQ(commit(&b, 1), POWER_SET_REFUSE_PENDING);
    b.state = STANDBY;                        /* the flip */
    ASSERT_EQ(PowerSet_DownOutcome(b.state, b.pending, 0),
              POWER_SET_DOWN_COMPLETING);
    ASSERT_EQ(commit(&b, 1), POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(commit(&b, 0), POWER_SET_AWAIT_DOWN);
    b.pending = NO_CHANGE;                    /* Power_Down() */
    ASSERT_EQ(PowerSet_DownOutcome(b.state, b.pending, 0),
              POWER_SET_DOWN_DONE);
    ASSERT_EQ(commit(&b, 1), POWER_SET_APPLY); /* now a POW 1 holds */
}

/* The setter's wait, modelled on a timeline of snapshots one poll apart:
 * stop when not COMPLETING or at the bound, and report the outcome then. */
static PowerSetDownOutcome wait_over(const POWER_STATE *st,
                                     const POWER_STATE_REQUEST *pe,
                                     const int *fl, int n, int bound) {
    PowerSetDownOutcome o = POWER_SET_DOWN_COMPLETING;
    for (int i = 0; i < n; i++) {
        o = PowerSet_DownOutcome(st[i], pe[i], fl[i]);
        if (o != POWER_SET_DOWN_COMPLETING || i >= bound) {
            return o;
        }
    }
    return o;
}

TEST(expiry_while_committed_answers_ok) {
    /* An SD close outlasting the bound: still DO_POWER_DOWN at expiry. The
     * setter maps COMPLETING to OK + LOG_I, not -200. */
    const POWER_STATE st[] = {POWERED_UP, STANDBY, STANDBY, STANDBY};
    const POWER_STATE_REQUEST pe[] = {DO_POWER_DOWN, DO_POWER_DOWN,
                                      DO_POWER_DOWN, DO_POWER_DOWN};
    const int fl[] = {0, 0, 0, 0};
    ASSERT_EQ(wait_over(st, pe, fl, 4, 2), POWER_SET_DOWN_COMPLETING);
    /* and in flight at expiry counts as committed too */
    const int up[] = {1, 1, 1, 1};
    const POWER_STATE_REQUEST nc[] = {NO_CHANGE, NO_CHANGE, NO_CHANGE,
                                      NO_CHANGE};
    const POWER_STATE pu[] = {POWERED_UP, POWERED_UP, POWERED_UP,
                              POWERED_UP};
    ASSERT_EQ(wait_over(pu, nc, up, 4, 2), POWER_SET_DOWN_COMPLETING);
}

TEST(expiry_finds_a_button_powerup_and_answers_cancelled) {
    /* The one canceller: DO_POWER_DOWN posted between LED_Tasks and
     * Power_Tasks, so the flip pass skipped Power_Down(); a held button in
     * STANDBY then posts DO_POWER_UP over it. The wait must report
     * CANCELLED (-200), at expiry or as soon as it is seen. */
    const POWER_STATE st[] = {POWERED_UP, STANDBY, STANDBY, POWERED_UP};
    const POWER_STATE_REQUEST pe[] = {DO_POWER_DOWN, DO_POWER_DOWN,
                                      DO_POWER_UP, NO_CHANGE};
    const int fl[] = {0, 0, 0, 0};
    ASSERT_EQ(wait_over(st, pe, fl, 4, 3), POWER_SET_DOWN_CANCELLED);
    ASSERT_EQ(PowerSet_DownOutcome(STANDBY, DO_POWER_UP, 0),
              POWER_SET_DOWN_CANCELLED);
    ASSERT_EQ(PowerSet_DownOutcome(POWERED_UP, NO_CHANGE, 0),
              POWER_SET_DOWN_CANCELLED);
}

TEST(a_completed_down_stops_the_wait_early) {
    const POWER_STATE st[] = {POWERED_UP, STANDBY, STANDBY, STANDBY};
    const POWER_STATE_REQUEST pe[] = {DO_POWER_DOWN, DO_POWER_DOWN, NO_CHANGE,
                                      DO_POWER_DOWN};
    const int fl[] = {0, 0, 0, 0};
    ASSERT_EQ(wait_over(st, pe, fl, 4, 3), POWER_SET_DOWN_DONE);
}

int main(void) {
    RUN(the_measured_loss_is_refused_not_swallowed);
    RUN(an_up_request_never_overwrites_a_pending_down_before_the_flip);
    RUN(a_pow1_during_the_wifi_deinit_before_the_post_is_refused);
    RUN(the_mirror_a_pow0_during_a_pending_powerup_is_refused);
    RUN(a_second_pow0_waits_and_posts_nothing);
    RUN(after_the_flip_the_down_is_pending_until_power_down);
    RUN(outside_the_window_new_equals_old_on_every_row);
    RUN(the_wait_bound_covers_one_power_task_pass);
    RUN(two_concurrent_pow0_commit_once);
    RUN(a_pow1_after_a_committed_pow0_is_refused_and_writes_nothing);
    RUN(a_pow1_committed_first_is_overridden_by_a_later_pow0);
    RUN(the_split_decide_then_write_lets_both_pow0s_commit);
    RUN(commit_writes_only_on_apply_and_only_its_own_field);
    RUN(outcome_over_every_snapshot);
    RUN(the_flip_alone_is_not_completion);
    RUN(the_down_is_pending_continuously_from_commit_to_power_down);
    RUN(expiry_while_committed_answers_ok);
    RUN(expiry_finds_a_button_powerup_and_answers_cancelled);
    RUN(a_completed_down_stops_the_wait_early);
    return TEST_SUMMARY();
}
