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
 * commit-to-Power_Down() sequence, and through the expiry, the one
 * cancellation (a button power-up in STANDBY before Power_Down()), and a
 * completed down superseded by the other transport's POW 1 (audit r2: the
 * completion is Power_DownCount() advancing, never the state).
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

/* An up-request pending (and no down in flight). The old setter decided by
 * powerState alone, so two kinds of row were losses there:
 *   - the mirror: POW 0 in STANDBY was a NOOP while the power-up then ran;
 *   - up over up (audit r4): the other up target was a NOOP when it matched
 *     the current state (the pending up then ran), or an APPLY that a handler
 *     already acting on the pending up erased.
 * Returns the new decision for such a row, or -1 outside this window. The
 * same target is a NOOP (already requested). POW 0 outside STANDBY is not in
 * the window: it is applied, as on main. */
static int up_rule(int target, POWER_STATE state,
                   POWER_STATE_REQUEST pending, int inFlight) {
    if (inFlight || (pending != DO_POWER_UP &&
                     pending != DO_POWER_UP_EXT_DOWN)) {
        return -1;
    }
    const int queued = (pending == DO_POWER_UP) ? 1 : 2;
    if (target == queued) {
        return POWER_SET_NOOP;
    }
    if (target != 0 || state == STANDBY) {
        return POWER_SET_REFUSE_PENDING;
    }
    return -1;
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
    /* Up over up (audit r4) is NOT "last one wins": the other up target is
     * refused while an up is pending, and the same target is a NOOP. */
    ASSERT_EQ(PowerSet_Decide(2, STANDBY, DO_POWER_UP, 0),
              POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(PowerSet_Decide(1, STANDBY, DO_POWER_UP, 0), POWER_SET_NOOP);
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
    int rows = 0, differ = 0, same_req = 0;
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
                    } else if (up_rule(t, states[s], pend[p], f) >= 0) {
                        ASSERT_EQ((int)n, up_rule(t, states[s], pend[p], f));
                        if (n == POWER_SET_REFUSE_PENDING) {
                            differ++;   /* old: NOOP or APPLY -- a loss */
                        } else if (o != n) {
                            same_req++; /* old re-posted the same request */
                            ASSERT_EQ(o, POWER_SET_APPLY);
                        }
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
     * up side, in-flight 0, 2 up-requests: target 0 in STANDBY (1 state) plus
     * the other up target in all 3 states = 2 x (1 + 3) = 8. A same-target
     * row that the old setter re-posted (APPLY, harmless) now answers NOOP:
     * 2 up-requests x the 2 states that are not the target = 4. */
    ASSERT_EQ(differ, 45 + 8);
    ASSERT_EQ(same_req, 4);
}

/* Every (target x state x pending) row with no down in flight, written out
 * by hand from the rule rather than computed by it. */
TEST(every_row_of_the_gate_by_hand) {
    enum { N = POWER_SET_NOOP, A = POWER_SET_APPLY,
           R = POWER_SET_REFUSE_PENDING, W = POWER_SET_AWAIT_DOWN };
    static const POWER_STATE states[3] = {STANDBY, POWERED_UP,
                                          POWERED_UP_EXT_DOWN};
    static const POWER_STATE_REQUEST pend[4] = {NO_CHANGE, DO_POWER_DOWN,
                                                DO_POWER_UP,
                                                DO_POWER_UP_EXT_DOWN};
    /* [target][pending][state: STANDBY, POWERED_UP, EXT_DOWN] */
    static const int want[3][4][3] = {
        /* POW 0 */ {{N, A, A}, {W, W, W}, {R, A, A}, {R, A, A}},
        /* POW 1 */ {{A, N, A}, {R, R, R}, {N, N, N}, {R, R, R}},
        /* POW 2 */ {{A, A, N}, {R, R, R}, {R, R, R}, {N, N, N}},
    };
    int rows = 0;
    for (int t = 0; t < 3; t++) {
        for (int p = 0; p < 4; p++) {
            for (int s = 0; s < 3; s++) {
                ASSERT_EQ((int)PowerSet_Decide(t, states[s], pend[p], 0),
                          want[t][p][s]);
                rows++;
            }
        }
    }
    ASSERT_EQ(rows, 36);
}

/* The state handlers consume a request their state already satisfies with
 * PowerSet_ClearIfSatisfied (under a critical section on the device). */
TEST(a_satisfied_request_is_consumed_and_stops_blocking) {
    /* EXT_DOWN left pending in EXT_DOWN (POWERED_UP's battery demote set the
     * state without consuming it): POW 1 is refused until the EXT_DOWN
     * handler's next pass clears it, then applies. */
    volatile POWER_STATE_REQUEST pend = DO_POWER_UP_EXT_DOWN;
    ASSERT_EQ(PowerSet_Decide(1, POWERED_UP_EXT_DOWN, pend, 0),
              POWER_SET_REFUSE_PENDING);
    PowerSet_ClearIfSatisfied(&pend, DO_POWER_UP_EXT_DOWN);
    ASSERT_EQ(pend, NO_CHANGE);
    ASSERT_EQ(PowerSet_Decide(1, POWERED_UP_EXT_DOWN, pend, 0),
              POWER_SET_APPLY);
    /* and the POWERED_UP mirror */
    pend = DO_POWER_UP;
    ASSERT_EQ(PowerSet_Decide(2, POWERED_UP, pend, 0),
              POWER_SET_REFUSE_PENDING);
    PowerSet_ClearIfSatisfied(&pend, DO_POWER_UP);
    ASSERT_EQ(PowerSet_Decide(2, POWERED_UP, pend, 0), POWER_SET_APPLY);
    /* a request the state does not satisfy is left alone */
    pend = DO_POWER_UP;
    PowerSet_ClearIfSatisfied(&pend, DO_POWER_UP_EXT_DOWN);
    ASSERT_EQ(pend, DO_POWER_UP);
}

TEST(a_pow0_posted_where_the_handler_clears_is_done_not_cancelled) {
    /* State EXT_DOWN, a satisfied DO_POWER_UP_EXT_DOWN pending. A POW 0 is
     * applied (outside STANDBY) and posts DO_POWER_DOWN. The handler reads
     * and clears as one step, so the post lands before or after it -- never
     * between. Either way the down survives and Power_Down() runs: DONE. */
    for (int postFirst = 0; postFirst <= 1; postFirst++) {
        volatile POWER_STATE_REQUEST pend = DO_POWER_UP_EXT_DOWN;
        volatile uint32_t flag = 0u;
        uint32_t downs = 11u;
        if (!postFirst) {
            PowerSet_ClearIfSatisfied(&pend, DO_POWER_UP_EXT_DOWN);
        }
        ASSERT_EQ(PowerSet_Commit(0, POWERED_UP_EXT_DOWN, &pend, &flag),
                  POWER_SET_APPLY);
        PowerSet_PostDown(&pend, &flag);
        const uint32_t at = downs;
        if (postFirst) {
            PowerSet_ClearIfSatisfied(&pend, DO_POWER_UP_EXT_DOWN);
        }
        ASSERT_EQ(pend, DO_POWER_DOWN);           /* not erased */
        ASSERT_EQ(PowerSet_DownOutcome(pend, (int)flag, downs, at),
                  POWER_SET_DOWN_COMPLETING);
        pend = NO_CHANGE;                         /* Power_Down() ran */
        downs++;
        ASSERT_EQ(PowerSet_DownOutcome(pend, (int)flag, downs, at),
                  POWER_SET_DOWN_DONE);
    }
    /* The defect the compare prevents: an unconditional clear after a read
     * that saw the satisfied request erases the posted down, and the wait
     * reports CANCELLED for a valid POW 0. */
    volatile POWER_STATE_REQUEST pend = DO_POWER_UP_EXT_DOWN;
    volatile uint32_t flag = 0u;
    const int sawSatisfied = (pend == DO_POWER_UP_EXT_DOWN);
    PowerSet_PostDown(&pend, &flag);
    if (sawSatisfied) {
        pend = NO_CHANGE;
    }
    ASSERT_EQ(PowerSet_DownOutcome(pend, (int)flag, 11u, 11u),
              POWER_SET_DOWN_CANCELLED);
}

TEST(a_pow0_posted_while_an_up_branch_works_survives_its_clear) {
    /* Audit r5 (H1 + twins): the three branches that ACT on an up request
     * and clear it afterwards -- STANDBY after Power_Up() (whose last store
     * makes the state POWERED_UP), POWERED_UP's demote to EXT_DOWN, and
     * EXT_DOWN's manual recovery. Outside STANDBY the gate applies a POW 0
     * over the pending up, so one can be posted while the branch works. The
     * branch's compare-and-clear leaves it: Power_Down() runs, DONE. */
    static const struct { POWER_STATE_REQUEST acted; POWER_STATE st; } rows[] = {
        { DO_POWER_UP, POWERED_UP },               /* STANDBY, after Power_Up */
        { DO_POWER_UP_EXT_DOWN, POWERED_UP_EXT_DOWN }, /* idem, EXT_DOWN */
        { DO_POWER_UP_EXT_DOWN, POWERED_UP },      /* POWERED_UP demote */
        { DO_POWER_UP, POWERED_UP_EXT_DOWN },      /* EXT_DOWN manual recovery */
    };
    for (unsigned i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        volatile POWER_STATE_REQUEST pend = rows[i].acted;
        volatile uint32_t flag = 0u;
        ASSERT_EQ(PowerSet_Commit(0, rows[i].st, &pend, &flag), POWER_SET_APPLY);
        PowerSet_PostDown(&pend, &flag);
        PowerSet_ClearIfSatisfied(&pend, rows[i].acted);   /* the branch ends */
        ASSERT_EQ(pend, DO_POWER_DOWN);
        ASSERT_EQ(PowerSet_DownOutcome(pend, (int)flag, 5u, 5u),
                  POWER_SET_DOWN_COMPLETING);
        /* with no newer post, the branch's own request is consumed */
        pend = rows[i].acted;
        PowerSet_ClearIfSatisfied(&pend, rows[i].acted);
        ASSERT_EQ(pend, NO_CHANGE);
    }
}

TEST(auto_power_on_posts_only_when_nothing_is_pending) {
    /* Audit r5, the set-side twin: USB auto-power-on posts DO_POWER_UP only
     * if the request is still NO_CHANGE, as one step. A POW 2 (or any
     * request) that won the race keeps its value. */
    volatile POWER_STATE_REQUEST pend = NO_CHANGE;
    ASSERT_TRUE(PowerSet_SetIfIdle(&pend, DO_POWER_UP));
    ASSERT_EQ(pend, DO_POWER_UP);
    static const POWER_STATE_REQUEST won[] = {
        DO_POWER_UP_EXT_DOWN, DO_POWER_UP, DO_POWER_DOWN };
    for (unsigned i = 0; i < sizeof won / sizeof won[0]; i++) {
        pend = won[i];
        ASSERT_TRUE(!PowerSet_SetIfIdle(&pend, DO_POWER_UP));
        ASSERT_EQ(pend, won[i]);
    }
    /* The defect: a check that saw NO_CHANGE, then a POW 2 posted, then the
     * plain store -- the POW 2 that answered OK becomes a POW 1. */
    volatile uint32_t flag = 0u;
    pend = NO_CHANGE;
    const int sawIdle = (pend == NO_CHANGE);
    ASSERT_EQ(PowerSet_Commit(2, STANDBY, &pend, &flag), POWER_SET_APPLY);
    if (sawIdle) {
        pend = DO_POWER_UP;
    }
    ASSERT_EQ(pend, DO_POWER_UP);   /* the POW 2 is gone: what SetIfIdle prevents */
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

/* The r2 rule, kept as an oracle: completion read from the STATE. Audit r2
 * F4 is the row where it and the real one disagree. */
static PowerSetDownOutcome r2_outcome(POWER_STATE state,
                                      POWER_STATE_REQUEST pending, int f) {
    if (pending == DO_POWER_DOWN || f) {
        return POWER_SET_DOWN_COMPLETING;
    }
    if (state == STANDBY && pending == NO_CHANGE) {
        return POWER_SET_DOWN_DONE;
    }
    return POWER_SET_DOWN_CANCELLED;
}

TEST(outcome_over_every_snapshot) {
    static const POWER_STATE_REQUEST pend[] = {NO_CHANGE, DO_POWER_UP,
                                               DO_POWER_UP_EXT_DOWN,
                                               DO_POWER_DOWN};
    int rows = 0, done = 0, completing = 0, cancelled = 0;
    for (unsigned p = 0; p < sizeof pend / sizeof *pend; p++) {
        for (int f = 0; f <= 1; f++) {
            for (uint32_t adv = 0; adv <= 1; adv++) {
                PowerSetDownOutcome o =
                        PowerSet_DownOutcome(pend[p], f, 41u + adv, 41u);
                rows++;
                if (adv) {
                    ASSERT_EQ(o, POWER_SET_DOWN_DONE);
                    done++;
                } else if (pend[p] == DO_POWER_DOWN || f) {
                    ASSERT_EQ(o, POWER_SET_DOWN_COMPLETING);
                    completing++;
                } else {
                    ASSERT_EQ(o, POWER_SET_DOWN_CANCELLED);
                    cancelled++;
                }
            }
        }
    }
    ASSERT_EQ(rows, 16);
    ASSERT_EQ(done, 8);
    ASSERT_EQ(completing, 5);
    ASSERT_EQ(cancelled, 3);
}

TEST(the_state_is_not_the_completion_signal) {
    /* Audit r2 F4: the down ran (counter advanced), then a POW 1 from the
     * other transport was accepted before the waiter looked again. That is
     * DONE -- the r2 rule called it CANCELLED and answered -200. */
    ASSERT_EQ(PowerSet_DownOutcome(DO_POWER_UP, 0, 6u, 5u),
              POWER_SET_DOWN_DONE);
    ASSERT_EQ(PowerSet_DownOutcome(DO_POWER_UP_EXT_DOWN, 0, 6u, 5u),
              POWER_SET_DOWN_DONE);
    ASSERT_EQ(r2_outcome(STANDBY, DO_POWER_UP, 0), POWER_SET_DOWN_CANCELLED);
    /* a newer POW 0 posted after ours completed is still ours done */
    ASSERT_EQ(PowerSet_DownOutcome(DO_POWER_DOWN, 1, 6u, 5u),
              POWER_SET_DOWN_DONE);
    /* and without an advance, the flip alone (audit r1 F1) is COMPLETING */
    ASSERT_EQ(PowerSet_DownOutcome(DO_POWER_DOWN, 0, 5u, 5u),
              POWER_SET_DOWN_COMPLETING);
}

TEST(the_counter_wraps_harmlessly) {
    ASSERT_EQ(PowerSet_DownOutcome(NO_CHANGE, 0, 0u, 0xFFFFFFFFu),
              POWER_SET_DOWN_DONE);
    ASSERT_EQ(PowerSet_DownOutcome(DO_POWER_DOWN, 0, 0xFFFFFFFFu,
                                   0xFFFFFFFFu),
              POWER_SET_DOWN_COMPLETING);
}

TEST(the_down_is_pending_continuously_from_commit_to_power_down) {
    /* commit -> (de-init) -> post -> flip -> Power_Down: at no step may a
     * POW 1 be accepted, and the outcome is COMPLETING until the end. */
    Board b = {POWERED_UP, NO_CHANGE, 0u};
    uint32_t downs = 7u;
    ASSERT_EQ(commit(&b, 0), POWER_SET_APPLY);
    ASSERT_EQ(commit(&b, 1), POWER_SET_REFUSE_PENDING);
    PowerSet_PostDown(&b.pending, &b.inFlight);
    const uint32_t at = downs;                /* captured with the post */
    ASSERT_EQ(b.pending, DO_POWER_DOWN);
    ASSERT_EQ(b.inFlight, 0u);
    ASSERT_EQ(PowerSet_DownOutcome(b.pending, 0, downs, at),
              POWER_SET_DOWN_COMPLETING);
    ASSERT_EQ(commit(&b, 1), POWER_SET_REFUSE_PENDING);
    b.state = STANDBY;                        /* the flip */
    ASSERT_EQ(PowerSet_DownOutcome(b.pending, 0, downs, at),
              POWER_SET_DOWN_COMPLETING);
    ASSERT_EQ(commit(&b, 1), POWER_SET_REFUSE_PENDING);
    ASSERT_EQ(commit(&b, 0), POWER_SET_AWAIT_DOWN);
    b.pending = NO_CHANGE;                    /* Power_Down(): clear, */
    downs++;                                  /* then count           */
    ASSERT_EQ(PowerSet_DownOutcome(b.pending, 0, downs, at),
              POWER_SET_DOWN_DONE);
    ASSERT_EQ(commit(&b, 1), POWER_SET_APPLY); /* now a POW 1 holds */
    ASSERT_EQ(PowerSet_DownOutcome(b.pending, 0, downs, at),
              POWER_SET_DOWN_DONE);           /* and ours stays DONE (F4) */
}

/* The setter's wait, modelled on a timeline of snapshots one poll apart:
 * stop when not COMPLETING or at the bound, and report the outcome then. */
static PowerSetDownOutcome wait_over(const POWER_STATE_REQUEST *pe,
                                     const int *fl, const uint32_t *dn,
                                     uint32_t at, int n, int bound) {
    PowerSetDownOutcome o = POWER_SET_DOWN_COMPLETING;
    for (int i = 0; i < n; i++) {
        o = PowerSet_DownOutcome(pe[i], fl[i], dn[i], at);
        if (o != POWER_SET_DOWN_COMPLETING || i >= bound) {
            return o;
        }
    }
    return o;
}

TEST(expiry_while_committed_answers_ok) {
    /* An SD close outlasting the bound: still DO_POWER_DOWN at expiry. The
     * setter maps COMPLETING to OK + LOG_I, not -200. */
    const POWER_STATE_REQUEST pe[] = {DO_POWER_DOWN, DO_POWER_DOWN,
                                      DO_POWER_DOWN, DO_POWER_DOWN};
    const int fl[] = {0, 0, 0, 0};
    const uint32_t dn[] = {3u, 3u, 3u, 3u};
    ASSERT_EQ(wait_over(pe, fl, dn, 3u, 4, 2), POWER_SET_DOWN_COMPLETING);
    /* and in flight at expiry counts as committed too */
    const int up[] = {1, 1, 1, 1};
    const POWER_STATE_REQUEST nc[] = {NO_CHANGE, NO_CHANGE, NO_CHANGE,
                                      NO_CHANGE};
    ASSERT_EQ(wait_over(nc, up, dn, 3u, 4, 2), POWER_SET_DOWN_COMPLETING);
}

TEST(expiry_finds_a_button_powerup_and_answers_cancelled) {
    /* The one canceller: DO_POWER_DOWN posted between LED_Tasks and
     * Power_Tasks, so the flip pass skipped Power_Down(); a held button in
     * STANDBY then posts DO_POWER_UP over it. Power_Down() never ran, so the
     * counter never moved: CANCELLED (-200), as soon as it is seen. */
    const POWER_STATE_REQUEST pe[] = {DO_POWER_DOWN, DO_POWER_DOWN,
                                      DO_POWER_UP, NO_CHANGE};
    const int fl[] = {0, 0, 0, 0};
    const uint32_t dn[] = {3u, 3u, 3u, 3u};
    ASSERT_EQ(wait_over(pe, fl, dn, 3u, 4, 3), POWER_SET_DOWN_CANCELLED);
    ASSERT_EQ(PowerSet_DownOutcome(DO_POWER_UP, 0, 3u, 3u),
              POWER_SET_DOWN_CANCELLED);
    ASSERT_EQ(PowerSet_DownOutcome(NO_CHANGE, 0, 3u, 3u),
              POWER_SET_DOWN_CANCELLED);
}

TEST(a_completed_down_stops_the_wait_early) {
    const POWER_STATE_REQUEST pe[] = {DO_POWER_DOWN, DO_POWER_DOWN, NO_CHANGE,
                                      DO_POWER_DOWN};
    const int fl[] = {0, 0, 0, 0};
    const uint32_t dn[] = {3u, 3u, 4u, 4u};
    ASSERT_EQ(wait_over(pe, fl, dn, 3u, 4, 3), POWER_SET_DOWN_DONE);
}

TEST(a_completed_down_superseded_before_the_next_poll_is_done) {
    /* Audit r2 F4's timeline: the poll after Power_Down() already sees the
     * other transport's DO_POWER_UP. */
    const POWER_STATE_REQUEST pe[] = {DO_POWER_DOWN, DO_POWER_DOWN,
                                      DO_POWER_UP};
    const int fl[] = {0, 0, 0};
    const uint32_t dn[] = {3u, 3u, 4u};
    ASSERT_EQ(wait_over(pe, fl, dn, 3u, 3, 2), POWER_SET_DOWN_DONE);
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
    RUN(the_state_is_not_the_completion_signal);
    RUN(the_counter_wraps_harmlessly);
    RUN(the_down_is_pending_continuously_from_commit_to_power_down);
    RUN(expiry_while_committed_answers_ok);
    RUN(expiry_finds_a_button_powerup_and_answers_cancelled);
    RUN(a_completed_down_stops_the_wait_early);
    RUN(a_completed_down_superseded_before_the_next_poll_is_done);
    RUN(every_row_of_the_gate_by_hand);
    RUN(a_satisfied_request_is_consumed_and_stops_blocking);
    RUN(a_pow0_posted_where_the_handler_clears_is_done_not_cancelled);
    RUN(a_pow0_posted_while_an_up_branch_works_survives_its_clear);
    RUN(auto_power_on_posts_only_when_nothing_is_pending);
    return TEST_SUMMARY();
}
