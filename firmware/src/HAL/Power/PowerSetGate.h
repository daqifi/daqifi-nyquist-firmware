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
 * committed by SCPI and not yet posted (`downInFlight`) -- BEFORE the flip,
 * is REFUSED (the caller pushes -200): loud instead of lost. This also covers
 * a power-down posted by the button or low battery. After the flip
 * (powerState == STANDBY), a pending DO_POWER_DOWN is overwritten exactly as
 * before -- that path powers up through the STANDBY handler and was measured
 * to hold. SCPI's own POW 0 additionally waits for the flip before it answers
 * (POWER_SET_DOWN_WAIT_MS), so SCPI followed by SCPI never meets the window.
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
 */

#include <stdint.h>
#include "HAL/Power/PowerStates.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bound on SYST:POW:STAT 0's wait for powerState to read STANDBY, measured
 * from the post. Power_UpdateState() runs once per second, checked every
 * ~100 ms (app_PowerAndUITask), so a healthy flip lands within ~1.1 s. */
#define POWER_SET_DOWN_WAIT_MS 2000u

typedef enum {
    POWER_SET_APPLY = 0,          /* post the request (and, for 0, wait)    */
    POWER_SET_NOOP,               /* already there, nothing pending: OK     */
    POWER_SET_AWAIT_DOWN,         /* 0 while a power-down is already pending:
                                     post nothing, just wait for the flip   */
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
    const int downPending = (pending == DO_POWER_DOWN || downInFlight) &&
                            (state != STANDBY);
    if (downPending) {
        return (target == 0) ? POWER_SET_AWAIT_DOWN
                             : POWER_SET_REFUSE_PENDING;
    }
    const int upPending = (pending == DO_POWER_UP ||
                           pending == DO_POWER_UP_EXT_DOWN) &&
                          (state == STANDBY);
    if (upPending && target == 0) {
        return POWER_SET_REFUSE_PENDING;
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

#ifdef __cplusplus
}
#endif

#endif /* POWER_SET_GATE_H */
