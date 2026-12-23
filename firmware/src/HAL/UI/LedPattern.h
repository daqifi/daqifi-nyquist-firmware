/* LedPattern.h -- which status-LED pattern a board state asks for (#1618).
 *
 * Pure logic, no hardware: LED_Tasks() calls it every pass, and the host test
 * (tests/host/test_1618_led_pattern.c) runs it over every input.
 *
 * The index selects a row of COMMON_UI_CONFIG's LED1_Ind/LED2_Ind tables
 * (CommonBoardConfig.h). 0 means "no pattern": LED_Tasks() then ends any
 * running sequence and the LEDs go dark. LED_Tasks() owns the two override
 * cases (pattern 4 on a power-up request, 0 on a power-down request); this
 * function covers every other state. Row 1 is the error overlay, which nothing
 * sets yet (#1618: what "error" means is an open product decision). Row 2 has
 * a table entry and no selector.
 *
 * Low battery comes FIRST among the on-battery rows. Before #1618 the
 * powered-on rows 8 and 9 had their `&& !battLow` commented out, so they
 * matched every low-battery state first and rows 10 and 11 were unreachable.
 * battLow is the power manager's own conservation predicate
 * (Power_BatteryIsLow()), not the charger's VSYS_STAT bit alone: that bit is
 * what moves the board on to STANDBY within a few power-task passes, so a
 * pattern keyed on it alone would rarely, if ever, get to show.
 *
 * LED_PatternTakesOver() lets a low-battery pattern replace a running one at
 * once instead of waiting for it to finish its two cycles (up to 3.2 s), which
 * could be longer than the board has left.
 */
#ifndef LED_PATTERN_H
#define LED_PATTERN_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    LED_PATTERN_NONE                  = 0,
    LED_PATTERN_ERROR                 = 1,  /* overlay; never set (see above) */
    LED_PATTERN_STANDBY_CHARGING      = 3,
    LED_PATTERN_USB_ON                = 4,
    LED_PATTERN_USB_ON_CHARGING       = 5,
    LED_PATTERN_USB_ON_STREAMING      = 6,
    LED_PATTERN_USB_ON_CHARGING_STREAMING = 7,
    LED_PATTERN_BATT_ON               = 8,
    LED_PATTERN_BATT_ON_STREAMING     = 9,
    LED_PATTERN_BATT_LOW              = 10,
    LED_PATTERN_BATT_LOW_STREAMING    = 11,
};

static inline int8_t LED_SelectPattern(bool pluggedIn, bool poweredOn,
                                       bool charging, bool streaming,
                                       bool battLow) {
    if (pluggedIn) {
        if (!poweredOn) {
            /* Standby on USB: shown only while the battery charges. */
            return (charging && !streaming) ? LED_PATTERN_STANDBY_CHARGING
                                            : LED_PATTERN_NONE;
        }
        if (charging) {
            return streaming ? LED_PATTERN_USB_ON_CHARGING_STREAMING
                             : LED_PATTERN_USB_ON_CHARGING;
        }
        return streaming ? LED_PATTERN_USB_ON_STREAMING : LED_PATTERN_USB_ON;
    }
    /* On battery. Charging without an input is not a real state; it shows
     * nothing rather than a guess. */
    if (!poweredOn || charging) {
        return LED_PATTERN_NONE;
    }
    if (battLow) {
        return streaming ? LED_PATTERN_BATT_LOW_STREAMING : LED_PATTERN_BATT_LOW;
    }
    return streaming ? LED_PATTERN_BATT_ON_STREAMING : LED_PATTERN_BATT_ON;
}

static inline bool LED_PatternIsLowBattery(int8_t pattern) {
    return pattern == LED_PATTERN_BATT_LOW ||
           pattern == LED_PATTERN_BATT_LOW_STREAMING;
}

/* Should `wanted` replace the running `current` now rather than when it
 * ends? Only a low-battery warning replacing something that is not one. */
static inline bool LED_PatternTakesOver(int8_t wanted, int8_t current) {
    return current != LED_PATTERN_NONE && LED_PatternIsLowBattery(wanted) &&
           !LED_PatternIsLowBattery(current);
}

#ifdef __cplusplus
}
#endif

#endif /* LED_PATTERN_H */
