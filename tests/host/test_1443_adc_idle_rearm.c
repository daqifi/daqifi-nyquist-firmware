/*
 * test_1443_adc_idle_rearm.c -- #1443: an analog module is re-armed for its
 * next IDLE conversion once the last one completed, so idle reads stay live.
 *
 * Compiles the REAL firmware/src/Util/AdcIdleRearm.h, which ADC_Tasks
 * (HAL/ADC.c) calls once per module per pass. check_1443_idle_rearm_wiring.py
 * (run in this binary's recipe) pins HOW ADC_Tasks and streaming.c call it:
 * the session check and the trigger inside one critical section, the
 * completion sequence read before the trigger, the drains at START (before
 * the LATEST invalidation) and STOP (before Running = false), and one writer
 * per completion sequence.
 *
 * Three layers:
 *   1. the decision tables (AdcIdle_Decide, AdcIdle_DrainStep), row by row;
 *   2. a pass-by-pass model of ADC_Tasks' idle block (it mirrors that block;
 *      the wiring check is what ties the mirror to ADC.c) driving the real
 *      helper against a fake ADC whose conversion completes N passes after a
 *      trigger. Its CONTROL row runs the same model with main's pre-#1443
 *      rule ("trigger only from IDLE") and must see exactly ONE trigger --
 *      the bug, reproduced -- so the model cannot pass vacuously.
 *   3. a session model (fw#1444 audit r1): an ADC whose result reaches LATEST
 *      one step AFTER the hardware finishes (the EOS task lags the scan),
 *      START/STOP with their drains, and the admission's interleavings. Each
 *      hazard has a CONTROL row showing the model sees it without the fix.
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

TEST(test_never_while_a_session_owns_the_adc) {
    /* sessionActive = IsEnabled || Running: the stop window (IsEnabled
     * false, Running true) and the start window (IsEnabled true, Running not
     * yet) both hold -- including an IDLE module (r2: r1 let IDLE through). */
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, true, 6, 5, 10, 0, TIMEOUT));
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_IN_FLIGHT, true, 5, 5, 1000, 0, TIMEOUT));
    ASSERT_EQ(ADC_IDLE_HOLD,
        AdcIdle_Decide(ADC_IDLE_KIND_IDLE, true, 0, 0, 0, 0, TIMEOUT));
}

#define BOUND 50u

TEST(test_drain_step_table) {
    /* nothing of ours pending: done at once, whatever the sequences say */
    ASSERT_EQ(ADC_DRAIN_DONE, AdcIdle_DrainStep(false, 5, 5, 0, BOUND));
    ASSERT_EQ(ADC_DRAIN_DONE, AdcIdle_DrainStep(false, 5, 5, BOUND, BOUND));
    /* pending: done once the completion sequence moved (incl. a wrap) */
    ASSERT_EQ(ADC_DRAIN_WAIT, AdcIdle_DrainStep(true, 5, 5, 0, BOUND));
    ASSERT_EQ(ADC_DRAIN_DONE, AdcIdle_DrainStep(true, 6, 5, 0, BOUND));
    ASSERT_EQ(ADC_DRAIN_DONE, AdcIdle_DrainStep(true, 0, 0xFFFFFFFFu, 0, BOUND));
    /* bounded: waits up to the bound, then expires -- never waits forever */
    ASSERT_EQ(ADC_DRAIN_WAIT, AdcIdle_DrainStep(true, 5, 5, BOUND - 1u, BOUND));
    ASSERT_EQ(ADC_DRAIN_EXPIRED, AdcIdle_DrainStep(true, 5, 5, BOUND, BOUND));
    /* a completion found on the last step still counts as done */
    ASSERT_EQ(ADC_DRAIN_DONE, AdcIdle_DrainStep(true, 6, 5, BOUND, BOUND));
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

/* ADC_IdleTriggerLocked: starts nothing when unpowered (the module then
 * stays IDLE); otherwise starts a conversion and the module goes BUSY. */
static void fake_trigger(Model *m) {
    if (!m->powered) {
        m->state = ST_IDLE;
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
    /* BUSY when power drops: the fallback re-arms once, starts nothing, and
     * the module then sits IDLE -- no timeout every 50 passes. */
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

/* ---- 3. sessions: START/STOP drains and atomic admission ------------------ */

/* One ADC, stepped in ticks. A conversion keeps the hardware busy for
 * `convTicks`; its result reaches LATEST (and the completion sequence moves)
 * `eosLag` ticks after that -- the EOS task runs after the scan finishes, so
 * "the hardware is idle" (UPDRDY) is NOT "the result is stored". */
enum { SRC_NONE, SRC_IDLE, SRC_SESSION };

typedef struct {
    bool isEnabled, running, invalidated;
    int state;
    uint32_t doneSeq, trigSeq, trigTick, now;
    bool pending;                       /* gIdlePending */
    int hwLeft, eosLeft, src;           /* -1 hwLeft = never finishes */
    int convTicks, eosLag;
    bool hung;                          /* the model's own safety cap fired */
    uint32_t stampLag;                  /* CONTROL: tick read this long before the lock */
    unsigned triggers, timeouts, leaks, overlaps, expiries;
} Sess;

static Sess sess(int convTicks, int eosLag) {
    Sess s = {0};
    s.state = ST_IDLE;
    s.convTicks = convTicks;
    s.eosLag = eosLag;
    return s;
}

static bool hw_busy(const Sess *s) { return s->hwLeft != 0; }

static void tick(Sess *s) {
    s->now++;
    if (s->hwLeft > 0 && --s->hwLeft == 0) {
        s->eosLeft = s->eosLag > 0 ? s->eosLag : 0;
        if (s->eosLeft == 0) {
            goto store;
        }
        return;
    }
    if (s->eosLeft > 0 && --s->eosLeft == 0) {
        goto store;
    }
    return;
store:
    /* the EOS task / AD7609 handler: LATEST written, then the sequence */
    if (s->src == SRC_IDLE && s->invalidated) {
        s->leaks++;                     /* a pre-session sample in the session */
    }
    s->src = SRC_NONE;
    s->doneSeq++;
}

static void hw_start(Sess *s, int src) {
    if (hw_busy(s) || s->eosLeft > 0) {
        s->overlaps++;                  /* retrigger while a scan is in progress */
    }
    s->hwLeft = s->convTicks;
    s->src = src;
}

typedef void (*Hook)(Sess *);

/* ADC_Tasks' admission. Atomic: `between` is NULL. The CONTROL passes a hook
 * that runs a START between the check and the trigger -- what a preempting
 * SCPI task could do if the two were not in one critical section. */
static void admit(Sess *s, Hook between) {
    bool session = s->isEnabled || s->running;
    uint32_t ds = s->doneSeq;
    AdcIdleDecision d = AdcIdle_Decide(kind_of(s->state), session, ds,
                                       s->trigSeq, s->now, s->trigTick, TIMEOUT);
    if (between) {
        between(s);
    }
    if (d == ADC_IDLE_HOLD) {
        return;
    }
    if (d == ADC_IDLE_TRIGGER_AFTER_TIMEOUT) {
        s->timeouts++;
    }
    hw_start(s, SRC_IDLE);
    s->triggers++;
    s->state = ST_BUSY;
    s->trigSeq = ds;
    s->trigTick = s->now - s->stampLag;   /* as built: read inside the lock, lag 0 */
    s->pending = true;
}

/* ADC_DrainIdle: the hardware wait (MC12b_DrainConversions), then the
 * completion-sequence wait (AdcIdle_DrainStep), then hand the module back
 * fresh. `seqWait` false is a CONTROL: hardware wait only. */
static void drain(Sess *s, bool seqWait) {
    uint32_t w = 0;
    while (hw_busy(s) && w < BOUND) {
        tick(s);
        w++;
    }
    bool expired = hw_busy(s);
    if (seqWait) {
        uint32_t waited = 0;
        for (;;) {
            AdcDrainStep st = AdcIdle_DrainStep(s->pending, s->doneSeq,
                                                s->trigSeq, waited, BOUND);
            if (st == ADC_DRAIN_EXPIRED) {
                expired = true;
            }
            if (st != ADC_DRAIN_WAIT) {
                break;
            }
            if (waited > 4u * BOUND) {      /* a drain that never ends: fail, */
                s->hung = true;             /* do not hang the suite */
                break;
            }
            tick(s);
            waited++;
        }
    }
    if (expired) {
        s->expiries++;
    }
    s->pending = false;
    if (s->state == ST_BUSY) {
        s->state = ST_IDLE;
    }
}

/* Streaming_Start: IsEnabled is set first (SCPI), then the drain, THEN the
 * LATEST invalidation. `mode` 0 = as built, 1 = no drain, 2 = hw wait only. */
static int gStartMode;
static void start(Sess *s) {
    s->isEnabled = true;
    if (gStartMode != 1) {
        drain(s, gStartMode != 2);
    }
    s->invalidated = true;
    s->running = true;
}

/* SCPI STOP then Streaming_Stop: IsEnabled false, timer stopped, the drain,
 * THEN Running = false. */
static void stop(Sess *s, bool withDrain) {
    s->isEnabled = false;
    if (withDrain) {
        drain(s, true);
    }
    s->running = false;
    s->invalidated = false;
}

static void idle_passes(Sess *s, unsigned n) {
    for (unsigned k = 0; k < n; k++) {
        tick(s);
        admit(s, NULL);
    }
}

TEST(test_start_waits_for_the_idle_result) {
    Sess s = sess(3, 1);
    admit(&s, NULL);                        /* idle conversion in flight */
    start(&s);
    for (int k = 0; k < 10; k++) {
        tick(&s);
    }
    ASSERT_EQ(0u, s.leaks);
    ASSERT_EQ(0u, s.expiries);
    ASSERT_TRUE(s.isEnabled && s.running);
}

TEST(test_control_start_without_drain_leaks) {
    Sess s = sess(3, 1);
    admit(&s, NULL);
    gStartMode = 1;
    start(&s);
    gStartMode = 0;
    for (int k = 0; k < 10; k++) {
        tick(&s);
    }
    ASSERT_EQ(1u, s.leaks);                 /* the r1 START hazard, reproduced */
}

TEST(test_control_hardware_wait_alone_leaks) {
    /* UPDRDY says the scan finished; the EOS task has not stored it yet */
    Sess s = sess(3, 1);
    admit(&s, NULL);
    gStartMode = 2;
    start(&s);
    gStartMode = 0;
    for (int k = 0; k < 10; k++) {
        tick(&s);
    }
    ASSERT_EQ(1u, s.leaks);
}

static void start_hook(Sess *s) { start(s); }

TEST(test_atomic_admission_has_no_leaking_order) {
    /* With the admission atomic a START lands before it or after it. */
    Sess a = sess(3, 1);
    start(&a);                              /* before: admission sees IsEnabled */
    admit(&a, NULL);
    for (int k = 0; k < 10; k++) {
        tick(&a);
    }
    ASSERT_EQ(0u, a.triggers);
    ASSERT_EQ(0u, a.leaks);

    Sess b = sess(3, 1);
    admit(&b, NULL);                        /* after: START drains our conversion */
    start(&b);
    for (int k = 0; k < 10; k++) {
        tick(&b);
    }
    ASSERT_EQ(1u, b.triggers);
    ASSERT_EQ(0u, b.leaks);
}

TEST(test_control_split_admission_leaks) {
    /* The START runs between the check and the trigger: it finds nothing
     * pending, invalidates, and the idle sample lands in the session. */
    Sess s = sess(3, 1);
    admit(&s, start_hook);
    for (int k = 0; k < 10; k++) {
        tick(&s);
    }
    ASSERT_EQ(1u, s.leaks);
}

TEST(test_stamp_at_admission_never_false_times_out) {
    /* A slow scan (10 ticks, well inside the 50-tick bound): with the tick
     * read inside the admission section, a running conversion is never
     * taken for a timed-out one, and nothing retriggers it. */
    Sess s = sess(10, 1);
    idle_passes(&s, 300);
    ASSERT_EQ(0u, s.timeouts);
    ASSERT_EQ(0u, s.overlaps);
    ASSERT_TRUE(s.triggers >= 20u);
}

TEST(test_control_stale_stamp_retriggers_a_running_scan) {
    /* fw#1444 audit r2: the tick read BEFORE the lock, then a 60-tick
     * preemption before the trigger. The fresh conversion carries a stamp
     * 60 ticks old, so the very next pass sees it "timed out" while it is
     * still converting, and retriggers it. */
    Sess s = sess(10, 1);
    s.stampLag = TIMEOUT + 10u;
    tick(&s);
    admit(&s, NULL);                        /* fresh conversion, stale stamp */
    tick(&s);
    admit(&s, NULL);
    ASSERT_EQ(1u, s.timeouts);
    ASSERT_EQ(1u, s.overlaps);              /* FRM sec. 22.3.2 violated */
}

static Sess streamed(void) {
    /* a session ran: idle conversion drained at START, then session scans
     * moved the completion sequence, and the last one is still converting */
    Sess s = sess(3, 1);
    admit(&s, NULL);
    start(&s);
    for (int k = 0; k < 3; k++) {
        hw_start(&s, SRC_SESSION);
        for (int j = 0; j < 4; j++) {
            tick(&s);
        }
    }
    hw_start(&s, SRC_SESSION);              /* the final scan, in flight */
    s.state = ST_BUSY;                      /* as the session's triggers leave it */
    return s;
}

TEST(test_stop_drains_before_idle_rearms) {
    Sess s = streamed();
    s.overlaps = 0;
    stop(&s, true);
    idle_passes(&s, 200);
    ASSERT_EQ(0u, s.overlaps);
    ASSERT_EQ(0u, s.timeouts);              /* first idle pass is fresh */
    ASSERT_EQ(0u, s.expiries);
    ASSERT_TRUE(s.triggers >= 40u);         /* idle conversions resumed */
    ASSERT_TRUE(!s.isEnabled && !s.running);
}

TEST(test_control_stop_without_drain_retriggers_a_scan) {
    Sess s = streamed();
    s.overlaps = 0;
    stop(&s, false);
    idle_passes(&s, 1);
    ASSERT_EQ(1u, s.overlaps);              /* the r1 STOP hazard, reproduced */
}

TEST(test_drain_expiry_never_half_sets_the_session) {
    Sess s = sess(-1, 0);                   /* the conversion never finishes */
    admit(&s, NULL);
    ASSERT_TRUE(hw_busy(&s));
    start(&s);
    ASSERT_TRUE(!s.hung);
    ASSERT_EQ(1u, s.expiries);              /* bounded, counted ... */
    ASSERT_TRUE(s.isEnabled && s.running);  /* ... and START still completed */
    ASSERT_TRUE(s.now <= 2u * BOUND);       /* hardware bound + sequence bound */
    stop(&s, true);
    ASSERT_EQ(2u, s.expiries);
    ASSERT_TRUE(!s.isEnabled && !s.running);
}

int main(void) {
    printf("#1443 ADC idle re-arm\n");
    RUN(test_idle_triggers_at_once);
    RUN(test_other_states_never_trigger);
    RUN(test_in_flight_holds_until_completion);
    RUN(test_in_flight_times_out_at_the_bound);
    RUN(test_never_while_a_session_owns_the_adc);
    RUN(test_drain_step_table);
    RUN(test_control_main_rule_triggers_once);
    RUN(test_conversions_keep_coming);
    RUN(test_lost_wakeup_is_not_lost);
    RUN(test_never_completing_rearms_by_timeout_only);
    RUN(test_unpowered_counts_no_timeouts);
    RUN(test_stop_window_holds_then_rearms);
    RUN(test_disabled_module_is_left_alone);
    RUN(test_start_waits_for_the_idle_result);
    RUN(test_control_start_without_drain_leaks);
    RUN(test_control_hardware_wait_alone_leaks);
    RUN(test_atomic_admission_has_no_leaking_order);
    RUN(test_control_split_admission_leaks);
    RUN(test_stamp_at_admission_never_false_times_out);
    RUN(test_control_stale_stamp_retriggers_a_running_scan);
    RUN(test_stop_drains_before_idle_rearms);
    RUN(test_control_stop_without_drain_retriggers_a_scan);
    RUN(test_drain_expiry_never_half_sets_the_session);
    return TEST_SUMMARY();
}
