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
 * the condition that drops the board to STANDBY, so a pattern keyed on it
 * alone would show for one pass before the board went dark.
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

#ifdef __cplusplus
}
#endif

#endif /* LED_PATTERN_H */
