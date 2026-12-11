/*
 * AdcIdleRearm.h -- #1443: when ADC_Tasks may start the next IDLE conversion
 * of an analog module.
 *
 * THE BUG IT FIXES. ADC_Tasks triggers an idle conversion only from
 * AINTASK_IDLE (the #354 gate), and a trigger leaves the module BUSY
 * (ADC_TriggerConversion_Generic). Before #1443 nothing ever moved a module
 * from BUSY back to IDLE: the only IDLE write was the post-init one. So each
 * power-up got exactly ONE idle conversion. Afterwards MEAS:VOLT:DC? returned
 * the last conversion before STOP (frozen), and SYST:INFo? reported the rails
 * as stale.
 *
 * THE RULE. A module that is in flight (CONVSTART/BUSY) may be re-armed when:
 *   - its conversion has COMPLETED: the ADC type's completion sequence (one
 *     counter per ADC type, each written by exactly one task -- the MC12b EOS
 *     task, the AD7609 deferred handler) differs from the value read BEFORE
 *     the last trigger. Reading it before the trigger means a completion that
 *     lands between the trigger and the BUSY store is still seen. That is the
 *     lost-wakeup ordering.
 *   - or, as a bounded fallback, `timeoutTicks` have passed with no
 *     completion. Without this a failed trigger (Generic sets BUSY even when
 *     the driver call returns false) or a lost EOS would stick it BUSY again,
 *     which is the bug in another form. The caller counts these.
 * and NEVER while a stream is Running: between SCPI STOP clearing IsEnabled
 * and Streaming_Stop clearing Running, the session's hardware-triggered scans
 * may still run, and re-triggering a scan in progress is undefined
 * (FRM DS60001344E §22.3.2, #539). Streaming_Stop writes Running = false only
 * after it has stopped the timer, reverted to software triggering and
 * restored the idle scan list.
 * Kept from #354: a module that is INITIALIZING or DISABLED (or any other
 * state) is never triggered here, and IDLE is triggered at once.
 *
 * Pure and header-only, so tests/host/test_1443_adc_idle_rearm.c compiles the
 * exact decision the device runs. check_1443_idle_rearm_wiring.py pins how
 * ADC.c calls it.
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
 * doneSeqNow       the ADC type's completion sequence, read by the caller
 *                  BEFORE it triggers (and stored as the next call's
 *                  doneSeqAtTrigger when it does trigger)
 * nowTick/trigTick ticks now / when the last trigger was issued; the
 *                  difference is taken unsigned, so it is wrap-safe
 */
static inline AdcIdleDecision AdcIdle_Decide(AdcIdleKind kind,
                                             bool streamRunning,
                                             uint32_t doneSeqNow,
                                             uint32_t doneSeqAtTrigger,
                                             uint32_t nowTick,
                                             uint32_t trigTick,
                                             uint32_t timeoutTicks) {
    if (kind == ADC_IDLE_KIND_IDLE) {
        return ADC_IDLE_TRIGGER;
    }
    if (kind != ADC_IDLE_KIND_IN_FLIGHT || streamRunning) {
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

#endif /* ADC_IDLE_REARM_H */
