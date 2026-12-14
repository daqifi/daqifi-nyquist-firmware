#ifndef POWER_SET_GATE_H
#define POWER_SET_GATE_H

/* #1481: what SYSTem:POWer:STATe <target> may do, given the board's current
 * power state and the request already pending. Pure, with no includes beyond
 * the enums, so the host tests run the same function the firmware does.
 *
 * WHY. A power-down is applied in two steps: the request is posted
 * (requestedPowerState = DO_POWER_DOWN) and the power task flips powerState to
 * STANDBY on its next Power_UpdateState() pass, up to ~1.1 s later. Until that
 * flip, powerState still reads POWERED_UP, so "already in the requested state"
 * used to swallow a POW 1 that arrived in the window, and the pending
 * power-down then ran -- the later command lost, with no error. Measured on fw
 * 148ed9ee: a POW 1 sent 0-0.5 s after POW 0 was lost 8/8, one at >= 1.0 s held
 * 6/6. Overwriting the request instead is not safe either: SYST:POW:STAT 0 has
 * already de-initialised WiFi by then, and only the STANDBY->up edge brings it
 * back, so the board would stay up with WiFi dead.
 *
 * So an up-request (1 or 2) that finds a power-down pending -- posted, or
 * committed by SCPI and not yet posted (`downInFlight`) -- is REFUSED (the
 * caller pushes -200): loud instead of lost. This also covers a power-down
 * posted by the button. "Pending" lasts until Power_Down() has run, NOT until
 * the flip: the same Power_UpdateState() pass flips powerState to STANDBY and
 * then, in the STANDBY handler, closes the SD log (up to
 * POWER_DOWN_SD_WAIT_MS, 10 s) before Power_Down() clears the request to
 * NO_CHANGE. An up-request posted after the flip was erased by that clear --
 * accepted, then lost (audit r1). The request reads DO_POWER_DOWN for that
 * whole span, so the rule is simply "DO_POWER_DOWN posted, or in flight,
 * whatever powerState reads". It cannot stick: LED_Tasks sets shutdownNotified
 * whenever DO_POWER_DOWN is pending (UI.c), on the same task and before
 * Power_Tasks, so the pass that flips also runs Power_Down().
 *
 * SCPI's own POW 0 waits for that completion before it answers
 * (PowerSet_DownOutcome, bounded by POWER_SET_DOWN_WAIT_MS). On expiry it still
 * answers OK while the down is committed -- it will happen; only an SD log
 * close takes this long -- and -200 only if it was cancelled. The one
 * canceller: the button's STANDBY branch posting DO_POWER_UP, possible only
 * when DO_POWER_DOWN was posted between LED_Tasks and Power_Tasks of one loop
 * iteration, so the flip pass skipped Power_Down() and the request sat in
 * STANDBY for up to one pass (~1 s) -- a newer, physical request.
 *
 * THE MIRROR. A power-up has the same two steps from the other side: posted
 * in STANDBY, applied by the STANDBY handler on its next pass. Until then
 * powerState still reads STANDBY, so "already in the requested state"
 * swallowed a POW 0, and the pending power-up then ran. Measured on the fix
 * image before this case was added: a POW 0 sent 0-0.6 s after POW 1 from
 * STANDBY was lost 7/8; at >= 0.6 s it held 5/5. So a POW 0 that finds an
 * up-request pending while powerState is still STANDBY is refused the same
 * way. Bounded: the STANDBY handler consumes an up-request on its next pass
 * whether or not it can power up (Power_Up, or dropped for insufficient
 * power), so the refusal lasts about one pass. In EXT_DOWN or POWERED_UP a
 * POW 0 is applied and wins, as the later command.
 *
 * UP OVER UP (audit r4). The same one-slot loss happens between the two
 * up-requests, so the rule is keyed on the REQUEST, in every state: while
 * DO_POWER_UP or DO_POWER_UP_EXT_DOWN is pending, the same target is a NOOP
 * (already requested) and the other up target is refused. Not "last one
 * wins": a handler that has already captured the pending up (Power_Up's
 * 50 ms delays, in STANDBY) finishes it and then clears the request, erasing
 * a replacement; and a target equal to the current state was a NOOP that
 * left the conflicting request to run. Keying on the request, not the state,
 * also refuses through the gap where a handler has published the new state
 * but not yet cleared the request. Bounded: every state now consumes every
 * up-request within one pass (EXT_DOWN clears a satisfied
 * DO_POWER_UP_EXT_DOWN, the mirror of POWERED_UP's DO_POWER_UP clear).
 */

#include <stdbool.h>
#include <stdint.h>
#include "HAL/Power/PowerStates.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bound on SYST:POW:STAT 0's wait for the power-down to complete, measured
 * from the post. Power_UpdateState() runs once per second, checked every
 * ~100 ms (app_PowerAndUITask), so without an SD log to close it completes
 * within ~1.1 s. Closing a log can take longer; the command then answers OK
 * with the down still completing (POWER_SET_DOWN_COMPLETING). */
#define POWER_SET_DOWN_WAIT_MS 2000u

typedef enum {
    POWER_SET_APPLY = 0,          /* post the request (and, for 0, wait)    */
    POWER_SET_NOOP,               /* already there, nothing pending: OK     */
    POWER_SET_AWAIT_DOWN,         /* 0 while a power-down is already pending:
                                     post nothing, wait for it to complete  */
    POWER_SET_REFUSE_PENDING      /* the opposite transition is pending and
                                     not yet applied -- 1/2 during a
                                     power-down, 0 during a power-up from
                                     STANDBY: push -200                     */
} PowerSetDecision;

/* `downInFlight`: SYST:POW:STAT 0 has committed to a power-down but has not
 * posted it yet -- it de-initialises WiFi first (#400, ~500 ms) -- so neither
 * powerState nor the request shows it. Measured on the bench: a POW 1 from
 * another transport in that window was a silent no-op and the power-down then
 * ran. It counts as pending. */
static inline PowerSetDecision PowerSet_Decide(int target, POWER_STATE state,
                                               POWER_STATE_REQUEST pending,
                                               int downInFlight) {
    const int downPending = (pending == DO_POWER_DOWN || downInFlight);
    if (downPending) {
        return (target == 0) ? POWER_SET_AWAIT_DOWN
                             : POWER_SET_REFUSE_PENDING;
    }
    if (pending == DO_POWER_UP || pending == DO_POWER_UP_EXT_DOWN) {
        const int queued = (pending == DO_POWER_UP) ? 1 : 2;
        if (target == queued) {
            return POWER_SET_NOOP;              /* already requested */
        }
        if (target != 0 || state == STANDBY) {
            return POWER_SET_REFUSE_PENDING;
        }
        /* POW 0 outside STANDBY: applied below, and wins as the later
         * command. If a handler already acting on the up erases it, the
         * completion counter answers CANCELLED (-200): loud, not lost. */
    }
    if ((target == 0 && state == STANDBY) ||
        (target == 1 && state == POWERED_UP) ||
        (target == 2 && state == POWERED_UP_EXT_DOWN)) {
        return POWER_SET_NOOP;
    }
    return POWER_SET_APPLY;
}

/* Decide AND commit, as one step. The caller must hold a critical section
 * around this call: SYST:POW:STAT runs on two tasks (USB CDC and, for TCP,
 * the WiFi task), and a decide followed later by a separate write lets two
 * POW 0s both commit, or a POW 1 slip between another POW 0's check and its
 * set. Committing means, for an APPLY:
 *   target 0  -> raise *downInFlight (the caller posts DO_POWER_DOWN after
 *                its WiFi de-init, and must lower the flag on every exit);
 *   target 1/2 -> post the up-request.
 * Any other decision changes nothing. */
static inline PowerSetDecision PowerSet_Commit(
        int target, POWER_STATE state,
        volatile POWER_STATE_REQUEST *pending,
        volatile uint32_t *downInFlight) {
    const PowerSetDecision d =
            PowerSet_Decide(target, state, *pending, *downInFlight != 0u);
    if (d == POWER_SET_APPLY) {
        if (target == 0) {
            *downInFlight = 1u;
        } else {
            *pending = (target == 1) ? DO_POWER_UP : DO_POWER_UP_EXT_DOWN;
        }
    }
    return d;
}

/* Post the committed power-down and lower the in-flight flag, as one step
 * (caller holds a critical section): from PowerSet_Commit to Power_Down() the
 * down is pending by one field or the other, with no instant of neither. */
static inline void PowerSet_PostDown(volatile POWER_STATE_REQUEST *pending,
                                     volatile uint32_t *downInFlight) {
    *pending = DO_POWER_DOWN;
    *downInFlight = 0u;
}

typedef enum {
    POWER_SET_DOWN_DONE = 0,      /* Power_Down() has run since the capture  */
    POWER_SET_DOWN_COMPLETING,    /* not yet, but still committed: it will   */
    POWER_SET_DOWN_CANCELLED      /* neither: a newer up-request won         */
} PowerSetDownOutcome;

/* Where a power-down stands. `downsNow` is Power_DownCount() now and
 * `downsAtCapture` its value read in the same critical section that posted the
 * down (or, for a POW 0 that found one pending, that decided to await it).
 *
 * "Did it happen" is the COUNTER, never the state: Power_Down() clears the
 * request to NO_CHANGE, and a newer request (a POW 1 from the other transport,
 * which the gate rightly accepts once the down is done) overwrites that before
 * a waiter next looks -- so STANDBY + NO_CHANGE cannot tell "done, then
 * superseded" from "cancelled" (audit r2). Power_Down() is the counter's one
 * writer, and it clears the request and bumps the counter together inside one
 * critical section (audit r3), so a reader that also snapshots under a
 * critical section sees neither or both: an advance means the board went down
 * after the capture, whatever was posted since, and NO_CHANGE without an
 * advance is never a completion caught half-published.
 *
 * The caller reads the request, the flag and the counter under one critical
 * section. SYST:POW:STAT 0 waits while this is COMPLETING, then answers OK for
 * DONE or COMPLETING and -200 for CANCELLED. */
static inline PowerSetDownOutcome PowerSet_DownOutcome(
        POWER_STATE_REQUEST pending, int downInFlight,
        uint32_t downsNow, uint32_t downsAtCapture) {
    if (downsNow != downsAtCapture) {
        return POWER_SET_DOWN_DONE;
    }
    if (pending == DO_POWER_DOWN || downInFlight) {
        return POWER_SET_DOWN_COMPLETING;
    }
    return POWER_SET_DOWN_CANCELLED;
}

/* Clear a request the current state already satisfies, ONLY if it is still
 * that request (#1481). The state handlers call it inside one critical
 * section: a request posted meanwhile -- a POW 0's DO_POWER_DOWN, between a
 * read that saw the satisfied request and an unconditional clear -- would
 * otherwise be erased, and SYST:POW:STAT 0 would answer CANCELLED for a down
 * that was never run. Audit r5: the same holds for every branch that ACTS on
 * an up request and clears it afterwards (STANDBY after Power_Up, POWERED_UP's
 * demote, EXT_DOWN's manual recovery) -- the work in between (I2C, delays) is
 * exactly where the POW 0 lands. Power_Down()'s own clear is the only
 * unconditional one (check_1481 P13). */
static inline void PowerSet_ClearIfSatisfied(
        volatile POWER_STATE_REQUEST *pending, POWER_STATE_REQUEST satisfied) {
    if (*pending == satisfied) {
        *pending = NO_CHANGE;
    }
}

/* #1481 audit r5: the set-side twin, for a writer that posts only when
 * nothing is pending (USB auto-power-on). Call it inside ONE critical
 * section: a plain check-then-store let a POW 2 posted between the two be
 * overwritten with DO_POWER_UP after it had answered OK. -> true if posted. */
static inline bool PowerSet_SetIfIdle(
        volatile POWER_STATE_REQUEST *pending, POWER_STATE_REQUEST req) {
    if (*pending == NO_CHANGE) {
        *pending = req;
        return true;
    }
    return false;
}

#ifdef __cplusplus
}
#endif

#endif /* POWER_SET_GATE_H */
