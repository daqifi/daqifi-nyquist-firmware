/*
 * AdcIdleRearm.h -- #1443: when ADC_Tasks may start the next IDLE conversion
 * of an analog module, and when a session boundary may proceed past one.
 *
 * THE BUG IT FIXES. ADC_Tasks triggers an idle conversion only from
 * AINTASK_IDLE (the #354 gate), and a trigger leaves the module BUSY. Before
 * #1443 nothing ever moved a module from BUSY back to IDLE: the only IDLE
 * write was the post-init one. So each power-up got exactly ONE idle
 * conversion. Afterwards MEAS:VOLT:DC? returned the last conversion before
 * STOP (frozen), SYST:INFo? reported the rails as stale, and the power
 * manager's ADC-based battery percentage stopped tracking the battery.
 *
 * THE RULE (AdcIdle_Decide). Nothing is triggered while a session owns the
 * ADC (`sessionActive` = StreamingConfig.IsEnabled || Running), whatever the
 * module's state. Otherwise a module in flight (CONVSTART/BUSY) may be
 * re-armed when:
 *   - its conversion has COMPLETED: the ADC type's completion sequence (one
 *     counter per ADC type, each written by exactly one task -- the MC12b EOS
 *     task, the AD7609 deferred handler) differs from the value read BEFORE
 *     the last trigger. Reading it before the trigger means a completion that
 *     lands between the trigger and the bookkeeping store is still seen (the
 *     lost-wakeup ordering).
 *   - or, as a bounded fallback, `timeoutTicks` have passed with no
 *     completion, so a lost end-of-scan cannot stick it BUSY again (the bug in
 *     another form). The caller counts these. `trigTick` must be read in the
 *     same critical section as the trigger: a stale stamp makes a healthy,
 *     still-running conversion look timed out.
 * Kept from #354: INITIALIZING / DISABLED (any other state) is never
 * triggered here, and IDLE is triggered at once.
 *
 * WHY `sessionActive` IS NOT ENOUGH ON ITS OWN (fw#1444 audit r1). It is a
 * snapshot. ADC.c therefore reads it and issues the trigger inside ONE
 * critical section (so a START cannot run between the check and the trigger),
 * and the session boundaries wait for idle work to finish:
 *   - Streaming_Start drains any idle conversion still in flight BEFORE it
 *     invalidates the LATEST cache and resets the priming sequence, so a
 *     pre-session sample cannot land in the new session;
 *   - Streaming_Stop drains the last session scan BEFORE it clears Running,
 *     because restoring an unchanged scan list does not wait for it, and
 *     re-triggering a scan in progress is undefined (FRM DS60001344 §22.3.2).
 * AdcIdle_DrainStep is the per-module decision of that wait.
 *
 * Pure and header-only, so tests/host/test_1443_adc_idle_rearm.c compiles the
 * exact decisions the device runs. check_1443_idle_rearm_wiring.py pins how
 * ADC.c and streaming.c call them.
 */
#ifndef ADC_IDLE_REARM_H
#define ADC_IDLE_REARM_H

#include <stdbool.h>
#include <stdint.h>

/* How the caller classifies the module's AInTaskState_t. */
typedef enum {
    ADC_IDLE_KIND_IDLE = 0,     /* AINTASK_IDLE */
    ADC_IDLE_KIND_IN_FLIGHT,    /* AINTASK_CONVSTART, AINTASK_BUSY */
    ADC_IDLE_KIND_OTHER         /* INITIALIZING, DISABLED, CONVCOMPLETE */
} AdcIdleKind;

typedef enum {
    ADC_IDLE_HOLD = 0,              /* do nothing this pass */
    ADC_IDLE_TRIGGER,               /* idle, or the conversion completed */
    ADC_IDLE_TRIGGER_AFTER_TIMEOUT  /* no completion within the bound */
} AdcIdleDecision;

/*
 * sessionActive    StreamingConfig.IsEnabled || Running, read in the same
 *                  critical section as the trigger
 * doneSeqNow       the ADC type's completion sequence, read BEFORE the
 *                  trigger (and stored as the next call's doneSeqAtTrigger)
 * nowTick/trigTick ticks now / when the last trigger was issued; the
 *                  difference is taken unsigned, so it is wrap-safe
 */
static inline AdcIdleDecision AdcIdle_Decide(AdcIdleKind kind,
                                             bool sessionActive,
                                             uint32_t doneSeqNow,
                                             uint32_t doneSeqAtTrigger,
                                             uint32_t nowTick,
                                             uint32_t trigTick,
                                             uint32_t timeoutTicks) {
    if (sessionActive) {
        return ADC_IDLE_HOLD;
    }
    if (kind == ADC_IDLE_KIND_IDLE) {
        return ADC_IDLE_TRIGGER;
    }
    if (kind != ADC_IDLE_KIND_IN_FLIGHT) {
        return ADC_IDLE_HOLD;
    }
    if (doneSeqNow != doneSeqAtTrigger) {
        return ADC_IDLE_TRIGGER;
    }
    if ((uint32_t)(nowTick - trigTick) >= timeoutTicks) {
        return ADC_IDLE_TRIGGER_AFTER_TIMEOUT;
    }
    return ADC_IDLE_HOLD;
}

typedef enum {
    ADC_DRAIN_DONE = 0,     /* nothing of ours in flight: proceed */
    ADC_DRAIN_WAIT,         /* our conversion has not completed yet */
    ADC_DRAIN_EXPIRED       /* not completed within the bound: proceed, log */
} AdcDrainStep;

/*
 * One step of a session boundary's wait for a module's idle conversion.
 * pending          the last idle trigger actually started a conversion
 * doneSeqNow/AtTrigger as for AdcIdle_Decide
 * waitedTicks      ticks spent waiting so far; boundTicks the limit
 */
static inline AdcDrainStep AdcIdle_DrainStep(bool pending,
                                             uint32_t doneSeqNow,
                                             uint32_t doneSeqAtTrigger,
                                             uint32_t waitedTicks,
                                             uint32_t boundTicks) {
    if (!pending || doneSeqNow != doneSeqAtTrigger) {
        return ADC_DRAIN_DONE;
    }
    if (waitedTicks >= boundTicks) {
        return ADC_DRAIN_EXPIRED;
    }
    return ADC_DRAIN_WAIT;
}

#endif /* ADC_IDLE_REARM_H */
