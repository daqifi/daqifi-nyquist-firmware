#ifndef DIO_PWM_MATH_H
#define DIO_PWM_MATH_H

/* #1544: the arithmetic of the DIO terminal's PWM, with no register access so
 * the host tests can run it (tests/host/test_1544_pwm_duty.c).
 *
 * One PWM period is `counts` ticks of TMR3, so PR3 holds counts - 1 (FRM
 * DS61111E Figure 16-17: period = PRy + 1). The pin is high for `compare`
 * ticks of it. Section 16.3.3.3: a compare of 0 keeps the pin low, and one
 * above PR3 keeps it high. Both ends therefore need the period to be counts,
 * not counts + 1: with PR3 = counts, 100 % would still drop for one tick. */

#include <stdbool.h>
#include <stdint.h>

#define DIO_PWM_PRESCALERS        { 1u, 2u, 4u, 8u, 16u, 32u, 64u, 256u }
#define DIO_PWM_PRESCALER_COUNT   8u
#define DIO_PWM_MAX_PRESCALE      256u
#define DIO_PWM_MAX_COUNTS        0xFFFFu
/* Fewer than two ticks is no waveform. */
#define DIO_PWM_MIN_COUNTS        2u
/* The prescaler is chosen so that a period has more ticks than this, where the
 * clock allows it. */
#define DIO_PWM_WANTED_COUNTS     2000u

/* TMR3's prescaler index and period for `hz`. False when `hz` is outside what
 * the timer can do; the outputs are then untouched. */
static inline bool DioPwm_Timebase(uint32_t clockHz, uint32_t hz,
                                   uint8_t *prescalerIndex, uint32_t *counts) {
    static const uint16_t prescalers[DIO_PWM_PRESCALER_COUNT] = DIO_PWM_PRESCALERS;
    if (hz == 0u) {
        return false;
    }
    uint8_t index = DIO_PWM_PRESCALER_COUNT - 1u;
    while (index > 0u &&
           (clockHz / prescalers[index]) <= (uint64_t)DIO_PWM_WANTED_COUNTS * hz) {
        index--;
    }
    uint32_t ticks = (clockHz / prescalers[index]) / hz;
    if (ticks < DIO_PWM_MIN_COUNTS || ticks > DIO_PWM_MAX_COUNTS) {
        return false;
    }
    *prescalerIndex = index;
    *counts = ticks;
    return true;
}

/* The compare value for `percent` (0..100) of a period of `counts` ticks,
 * rounded to the nearest tick. False when the period is too short for it: a
 * duty between 0 and 100 must not come out as always low or always high. */
static inline bool DioPwm_Compare(uint32_t counts, uint32_t percent,
                                  uint16_t *compare) {
    uint32_t ticks = (counts * percent + 50u) / 100u;
    if ((percent > 0u && ticks == 0u) || (percent < 100u && ticks >= counts)) {
        return false;
    }
    *compare = (uint16_t)ticks;
    return true;
}

#endif /* DIO_PWM_MATH_H */
