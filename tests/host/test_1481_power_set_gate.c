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
 * check_1481_power_set_wiring.py pins that SCPI_SetPowerState actually calls
 * this function and acts on each outcome (refuse -> -200, wait after POW 0).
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
static int window(POWER_STATE state, POWER_STATE_REQUEST pending) {
    return pending == DO_POWER_DOWN && state != STANDBY;
}

TEST(the_measured_loss_is_refused_not_swallowed) {
    /* The bench case: POW 0 posted from POWERED_UP, POW 1 before the flip. */
    ASSERT_EQ(old_decide(1, POWERED_UP, DO_POWER_DOWN), POWER_SET_NOOP);
    ASSERT_EQ(PowerSet_Decide(1, POWERED_UP, DO_POWER_DOWN),
              POWER_SET_REFUSE_DOWN_PENDING);
}

TEST(an_up_request_never_overwrites_a_pending_down_before_the_flip) {
    /* From EXT_DOWN, the old setter APPLIED a POW 1 over the pending down. */
    ASSERT_EQ(old_decide(1, POWERED_UP_EXT_DOWN, DO_POWER_DOWN),
              POWER_SET_APPLY);
    ASSERT_EQ(PowerSet_Decide(1, POWERED_UP_EXT_DOWN, DO_POWER_DOWN),
              POWER_SET_REFUSE_DOWN_PENDING);
    ASSERT_EQ(PowerSet_Decide(2, POWERED_UP, DO_POWER_DOWN),
              POWER_SET_REFUSE_DOWN_PENDING);
    ASSERT_EQ(PowerSet_Decide(2, POWERED_UP_EXT_DOWN, DO_POWER_DOWN),
              POWER_SET_REFUSE_DOWN_PENDING);
}

TEST(a_second_pow0_waits_and_posts_nothing) {
    ASSERT_EQ(PowerSet_Decide(0, POWERED_UP, DO_POWER_DOWN),
              POWER_SET_AWAIT_DOWN);
    ASSERT_EQ(PowerSet_Decide(0, POWERED_UP_EXT_DOWN, DO_POWER_DOWN),
              POWER_SET_AWAIT_DOWN);
}

TEST(after_the_flip_the_old_path_is_kept) {
    /* powerState == STANDBY with DO_POWER_DOWN still pending (the rails wait
     * for the LED sequence): a POW 1 is posted as before -- that path powers
     * up through the STANDBY handler and was measured to hold. */
    ASSERT_EQ(PowerSet_Decide(1, STANDBY, DO_POWER_DOWN), POWER_SET_APPLY);
    ASSERT_EQ(PowerSet_Decide(2, STANDBY, DO_POWER_DOWN), POWER_SET_APPLY);
    ASSERT_EQ(PowerSet_Decide(0, STANDBY, DO_POWER_DOWN), POWER_SET_NOOP);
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
                PowerSetDecision n = PowerSet_Decide(t, states[s], pend[p]);
                PowerSetDecision o = old_decide(t, states[s], pend[p]);
                rows++;
                if (window(states[s], pend[p])) {
                    differ++;
                    ASSERT_TRUE(n != o);
                } else {
                    ASSERT_EQ(n, o);
                }
            }
        }
    }
    ASSERT_EQ(rows, 36);
    ASSERT_EQ(differ, 6);   /* 3 targets x the 2 not-yet-flipped states */
}

TEST(the_wait_bound_covers_one_power_task_pass) {
    /* Power_UpdateState() runs once per 1000 ms, checked every ~100 ms. */
    ASSERT_TRUE(POWER_SET_DOWN_WAIT_MS >= 1100u);
    ASSERT_TRUE(POWER_SET_DOWN_WAIT_MS <= 5000u);
}

int main(void) {
    RUN(the_measured_loss_is_refused_not_swallowed);
    RUN(an_up_request_never_overwrites_a_pending_down_before_the_flip);
    RUN(a_second_pow0_waits_and_posts_nothing);
    RUN(after_the_flip_the_old_path_is_kept);
    RUN(outside_the_window_new_equals_old_on_every_row);
    RUN(the_wait_bound_covers_one_power_task_pass);
    return TEST_SUMMARY();
}
