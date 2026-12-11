/*
 * test_1443_adc_idle_rearm.c -- #1443: an analog module is re-armed for its
 * next IDLE conversion once the last one completed, so idle reads stay live.
 *
 * Compiles the REAL firmware/src/Util/AdcIdleRearm.h, which ADC_Tasks
 * (HAL/ADC.c) calls once per module per pass. check_1443_idle_rearm_wiring.py
 * (run in this binary's recipe) pins HOW ADC_Tasks calls it: the completion
 * sequence read before the trigger, IDLE written before the trigger, Running
 * passed as streamRunning, and one writer per completion sequence.
 *
 * Two layers:
 *   1. the decision table, row by row;
 *   2. a pass-by-pass model of ADC_Tasks' idle block (it mirrors that block;
 *      the wiring check is what ties the mirror to ADC.c) driving the real
 *      helper against a fake ADC whose conversion completes N passes after a
 *      trigger. Its CONTROL row runs the same model with main's pre-#1443
 *      rule ("trigger only from IDLE") and must see exactly ONE trigger --
 *      the bug, reproduced -- so the model cannot pass vacuously.
 *
 * WHAT THIS CANNOT SEE: that the EOS task and the AD7609 handler really run
 * once per completed conversion on the device, or the stop-window timing.
 * The bench companion test in daqifi-python-test-suite covers the device end
 * to end (idle MEAS refreshes; SYST:INFo? rail age stays small).
 */
#include <stdint.h>
#include <stdio.h>
#include "test_framework.h"
#include "AdcIdleRearm.h"

#define TIMEOUT 50u

/* ---- 1. the decision table ------------------------------------------------ */

TEST(test_idle_triggers_at_once) {
    ASSERT_EQ(ADC_IDLE_TRIGGER,
        AdcIdle_Decide(ADC_IDLE_KIND_IDLE, false, 0, 0, 0, 0, TIMEOUT));
}

TEST(test_other_states_never_trigger) {
    /* #354: INITIALIZING / DISABLED -- even with a completion and an expired
     * bound, and whether or not a stream runs. */
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_OTHER, false, 7, 3, 1000, 0, TIMEOUT));
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_OTHER, true, 7, 3, 1000, 0, TIMEOUT));
}

TEST(test_in_flight_holds_until_completion) {
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, false, 5, 5, 10, 0, TIMEOUT));
    ASSERT_EQ(ADC_IDLE_TRIGGER,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, false, 6, 5, 10, 0, TIMEOUT));
    /* any difference counts, including a sequence that wrapped */
    ASSERT_EQ(ADC_IDLE_TRIGGER,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, false, 0, 0xFFFFFFFFu, 10, 0, TIMEOUT));
}

TEST(test_in_flight_times_out_at_the_bound) {
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, false, 5, 5, TIMEOUT - 1u, 0, TIMEOUT));
    ASSERT_EQ(ADC_IDLE_TRIGGER_AFTER_TIMEOUT,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, false, 5, 5, TIMEOUT, 0, TIMEOUT));
    /* tick wrap: triggered 10 ticks before the counter wrapped. 2 ticks
     * later the counter has NOT wrapped yet, but trigTick + bound has -- a
     * `now >= trigTick + bound` form fires here, the unsigned difference
     * does not. */
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, false, 5, 5, 0xFFFFFFF8u, 0xFFFFFFF6u, TIMEOUT));
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, false, 5, 5, 20u, 0xFFFFFFF6u, TIMEOUT));
    ASSERT_EQ(ADC_IDLE_TRIGGER_AFTER_TIMEOUT,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, false, 5, 5, 40u, 0xFFFFFFF6u, TIMEOUT));
}

TEST(test_never_while_a_stream_runs) {
    /* the stop window: IsEnabled already false, Running still true */
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, true, 6, 5, 10, 0, TIMEOUT));
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, true, 5, 5, 1000, 0, TIMEOUT));
}

/* ---- 2. ADC_Tasks' idle block, pass by pass -------------------------------- */

enum { ST_IDLE, ST_BUSY, ST_DISABLED };

typedef struct {
    int state;              /* AInTaskState, reduced */
    uint32_t doneSeq;       /* the ADC type's completion sequence */
    uint32_t trigSeq, trigTick;
    int pendingPasses;      /* passes until the in-flight conversion completes; -1 = none */
    int completeAfter;      /* fake ADC: completes this many passes after a trigger; <0 = never */
    int raceCompletion;     /* completion lands right after the trigger call, before the next read */
    bool powered;
    unsigned triggers, timeouts, conversions;
} Model;

static AdcIdleKind kind_of(int st) {
    return st == ST_IDLE ? ADC_IDLE_KIND_IDLE
         : st == ST_BUSY ? ADC_IDLE_KIND_IN_FLIGHT : ADC_IDLE_KIND_OTHER;
}

/* ADC_TriggerConversion_Generic: returns before touching the state when
 * unpowered; otherwise starts a conversion and leaves the module BUSY. */
static void fake_trigger(Model *m) {
    if (!m->powered) {
        return;
    }
    m->triggers++;
    m->state = ST_BUSY;
    if (m->raceCompletion) {
        m->doneSeq++;       /* the EOS task preempted us and finished */
        m->conversions++;
        m->pendingPasses = -1;
    } else {
        m->pendingPasses = m->completeAfter;
    }
}

/* One ADC_Tasks pass for one module, mirroring HAL/ADC.c. `mainRule` runs
 * the pre-#1443 gate instead of the helper (the control). */
static void pass(Model *m, uint32_t now, bool running, bool mainRule) {
    /* the completion task, if due */
    if (m->pendingPasses > 0 && --m->pendingPasses == 0) {
        m->doneSeq++;
        m->conversions++;
        m->pendingPasses = -1;
    }
    if (mainRule) {
        if (m->state == ST_IDLE) {
            fake_trigger(m);
        }
        return;
    }
    uint32_t doneSeq = m->doneSeq;          /* read BEFORE the trigger */
    AdcIdleDecision d = AdcIdle_Decide(kind_of(m->state), running, doneSeq,
                                       m->trigSeq, now, m->trigTick, TIMEOUT);
    if (d == ADC_IDLE_HOLD) {
        return;
    }
    if (d == ADC_IDLE_TRIGGER_AFTER_TIMEOUT) {
        m->timeouts++;
    }
    m->state = ST_IDLE;                     /* back to IDLE first */
    m->trigSeq = doneSeq;
    m->trigTick = now;
    fake_trigger(m);
}

static Model model(int completeAfter) {
    Model m = {0};
    m.state = ST_IDLE;
    m.pendingPasses = -1;
    m.completeAfter = completeAfter;
    m.powered = true;
    return m;
}

static void run(Model *m, unsigned passes, bool mainRule) {
    for (uint32_t t = 1; t <= passes; t++) {
        pass(m, t, false, mainRule);
    }
}

TEST(test_control_main_rule_triggers_once) {
    Model m = model(1);
    run(&m, 200, true);
    ASSERT_EQ(1u, m.triggers);      /* the #1443 bug, reproduced */
}

TEST(test_conversions_keep_coming) {
    Model m = model(1);                     /* completes on the next pass */
    run(&m, 200, false);
    ASSERT_TRUE(m.triggers >= 99u);    /* every other pass at worst */
    ASSERT_TRUE(m.conversions >= 98u);
    ASSERT_EQ(0u, m.timeouts);
}

TEST(test_lost_wakeup_is_not_lost) {
    /* completion lands between the trigger and the next read: seen through
     * the before-trigger snapshot, so the next pass re-arms by COMPLETION,
     * not by the timeout. */
    Model m = model(-1);
    m.raceCompletion = 1;
    run(&m, 20, false);
    ASSERT_TRUE(m.triggers >= 19u);
    ASSERT_EQ(0u, m.timeouts);
}

TEST(test_never_completing_rearms_by_timeout_only) {
    Model m = model(-1);                    /* the conversion never completes */
    run(&m, 200, false);
    /* first trigger at pass 1, then once per bound: 1, 51, 101, 151 */
    ASSERT_EQ(4u, m.triggers);
    ASSERT_EQ(3u, m.timeouts);
}

TEST(test_unpowered_counts_no_timeouts) {
    /* BUSY when power drops: the re-arm writes IDLE first, the trigger is a
     * no-op, and the module then sits IDLE -- no timeout every 50 passes. */
    Model m = model(-1);
    run(&m, 1, false);                      /* one conversion in flight */
    m.powered = false;
    for (uint32_t t = 2; t <= 400; t++) {
        pass(&m, t, false, false);
    }
    ASSERT_EQ(1u, m.timeouts);      /* the one in flight when power went */
    ASSERT_EQ(ST_IDLE, m.state);
}

TEST(test_stop_window_holds_then_rearms) {
    Model m = model(1);
    run(&m, 1, false);                      /* BUSY, as a stream leaves it */
    m.doneSeq += 5;                         /* session scans completed */
    unsigned before = m.triggers;
    for (uint32_t t = 2; t <= 100; t++) {
        pass(&m, t, true, false);           /* Running still true */
    }
    ASSERT_EQ(before, m.triggers);
    pass(&m, 101, false, false);            /* Running cleared */
    ASSERT_EQ(before + 1u, m.triggers);
    ASSERT_EQ(0u, m.timeouts);
}

TEST(test_disabled_module_is_left_alone) {
    Model m = model(1);
    m.state = ST_DISABLED;
    run(&m, 200, false);
    ASSERT_EQ(0u, m.triggers);
}

int main(void) {
    printf("#1443 ADC idle re-arm\n");
    RUN(test_idle_triggers_at_once);
    RUN(test_other_states_never_trigger);
    RUN(test_in_flight_holds_until_completion);
    RUN(test_in_flight_times_out_at_the_bound);
    RUN(test_never_while_a_stream_runs);
    RUN(test_control_main_rule_triggers_once);
    RUN(test_conversions_keep_coming);
    RUN(test_lost_wakeup_is_not_lost);
    RUN(test_never_completing_rearms_by_timeout_only);
    RUN(test_unpowered_counts_no_timeouts);
    RUN(test_stop_window_holds_then_rearms);
    RUN(test_disabled_module_is_left_alone);
    return TEST_SUMMARY();
}
