/* #1618: the status LEDs show low battery and charging-in-standby.
 *
 * Runs the shipped code against stubs:
 *   - LED_SelectPattern() from firmware/src/HAL/UI/LedPattern.h, included
 *     directly, checked over all 32 inputs against a reference table written
 *     here independently;
 *   - LED_Tasks() and the COMMON_UI_CONFIG pattern tables, spliced VERBATIM by
 *     gen_1618_led_tasks.py into gen_1618_led_tasks.h, driven pass by pass
 *     with the GPIO writes recorded.
 *
 * Before #1618: rows 10 and 11 (low battery) were unreachable, row 3
 * (plugged in, standby, charging) was all zeros, and the battery flag was the
 * charger's VSYS_STAT bit alone.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_framework.h"
#include "HAL/UI/LedPattern.h"

#include "gen_1618_led_defs.h"

/* ---- stubs for what LED_Tasks() touches ---------------------------------- */
typedef int GPIO_PIN;
enum { LED_WHITE_PIN = 1, LED_BLUE_PIN = 2, BUTTON_PIN = 3 };
enum { CHG_STAT_NOCHARGE, CHG_STAT_PRECHARGE, CHG_STAT_FASTCHARGE, CHG_STAT_CHARGED };
typedef enum { STANDBY = 0, POWERED_UP, POWERED_UP_EXT_DOWN } POWER_STATE;
typedef enum { NO_CHANGE, DO_POWER_UP, DO_POWER_UP_EXT_DOWN, DO_POWER_DOWN } POWER_STATE_REQUEST;

typedef struct {
    struct { struct { bool pgStat; bool vsysStat; int chgStat; } status; } BQ24297Data;
    POWER_STATE powerState;
    POWER_STATE_REQUEST requestedPowerState;
    bool shutdownNotified;
} tPowerData;

typedef struct { bool patterns[MAX_PATTERNS][MAX_SEQ_NUM]; uint32_t period[MAX_PATTERNS]; } tLEDIndication;
typedef struct { GPIO_PIN LED1_Pin, LED2_Pin, button_Pin; tLEDIndication LED1_Ind, LED2_Ind; } tUIConfig;
typedef struct { bool LED1, LED2, button; } tUIReadVars;

static bool led[4];
static void GPIO_PinWrite(GPIO_PIN pin, bool v) { led[pin] = v; }
static bool GPIO_PinRead(GPIO_PIN pin) { return led[pin]; }

/* The firmware's predicate is the power manager's; the test sets it here and
 * leaves VSYS_STAT false, so code reading VSYS_STAT directly shows no warning. */
static bool battLowStub;
static bool Power_BatteryIsLow(void) { return battLowStub; }

static bool gIdentifyActive;
static void LED_IdentifyTasks(bool restart) { (void)restart; }

static tUIConfig config = COMMON_UI_CONFIG;
static tUIReadVars readVars;
static tPowerData power;
static tUIConfig *gpConfig = &config;
static tUIReadVars *gpReadVariables = &readVars;
static tPowerData *gpPowerData = &power;

#include "gen_1618_led_tasks.h"

/* ---- helpers -------------------------------------------------------------- */
enum { USB = 1, BATT = 0 };

static void state(bool plugged, POWER_STATE ps, bool charging, bool low) {
    power.BQ24297Data.status.pgStat = plugged;
    power.BQ24297Data.status.vsysStat = false;
    power.BQ24297Data.status.chgStat = charging ? CHG_STAT_FASTCHARGE : CHG_STAT_NOCHARGE;
    power.powerState = ps;
    power.requestedPowerState = NO_CHANGE;
    battLowStub = low;
}

/* End whatever sequence is running, as a power-down request does. */
static void restart(void) {
    power.requestedPowerState = DO_POWER_DOWN;
    LED_Tasks(false);
    power.requestedPowerState = NO_CHANGE;
    power.shutdownNotified = false;
}

#define TRACE_LEN 96
/* Run n passes; record each LED's level after each pass as '0'/'1'. */
static void run(int n, bool streaming, char *w, char *b) {
    for (int k = 0; k < n; k++) {
        LED_Tasks(streaming);
        if (w) w[k] = led[LED_WHITE_PIN] ? '1' : '0';
        if (b) b[k] = led[LED_BLUE_PIN] ? '1' : '0';
    }
    if (w) w[n] = '\0';
    if (b) b[n] = '\0';
}

/* ---- the pure selection, over every input --------------------------------- */
static int8_t reference(bool usb, bool on, bool chg, bool str, bool low) {
    /* Row-by-row from the wiki's pattern table, written as a lookup, not as
     * the firmware's nested ifs. Index: usb on chg str low (bit 4..0). */
    static const int8_t want[32] = {
        /* battery, standby: nothing */
        0, 0, 0, 0, 0, 0, 0, 0,
        /* battery, on: !chg -> 8 / 10 low / 9 streaming / 11 both; chg -> 0 */
        8, 10, 9, 11, 0, 0, 0, 0,
        /* USB, standby: only charging and not streaming -> 3 */
        0, 0, 0, 0, 3, 3, 0, 0,
        /* USB, on: battery level never shown */
        4, 4, 6, 6, 5, 5, 7, 7,
    };
    return want[(usb << 4) | (on << 3) | (chg << 2) | (str << 1) | low];
}

TEST(selection_matches_the_table_for_every_input) {
    for (int i = 0; i < 32; i++) {
        bool usb = i & 16, on = i & 8, chg = i & 4, str = i & 2, low = i & 1;
        ASSERT_EQ(LED_SelectPattern(usb, on, chg, str, low),
                  reference(usb, on, chg, str, low));
    }
}

TEST(selected_rows_exist_and_have_a_period) {
    for (int i = 0; i < 32; i++) {
        int8_t p = LED_SelectPattern(i & 16, i & 8, i & 4, i & 2, i & 1);
        ASSERT_TRUE(p >= 0 && p < MAX_PATTERNS);
        if (p != 0) {
            ASSERT_TRUE(config.LED1_Ind.period[p] > 0u || config.LED2_Ind.period[p] > 0u);
        }
    }
}

/* ---- LED_Tasks() with the shipped tables ---------------------------------- */
TEST(low_battery_double_blinks) {
    char w[TRACE_LEN + 1];
    state(BATT, POWERED_UP_EXT_DOWN, false, true);
    restart();
    run(TRACE_LEN, false, w, NULL);
    /* Row 10, white {1,0,1,0,0,0,0,0} at 200 ms a step. */
    ASSERT_TRUE(strstr(w, "110011") != NULL);
}

TEST(low_battery_streaming_also_blinks_blue) {
    char w[TRACE_LEN + 1], b[TRACE_LEN + 1];
    state(BATT, POWERED_UP, false, true);
    restart();
    run(TRACE_LEN, true, w, b);
    ASSERT_TRUE(strstr(w, "110011") != NULL);
    ASSERT_TRUE(strchr(b, '1') != NULL);
}

TEST(a_full_battery_single_blinks) {
    char w[TRACE_LEN + 1];
    state(BATT, POWERED_UP, false, false);
    restart();
    run(TRACE_LEN, false, w, NULL);
    ASSERT_TRUE(strchr(w, '1') != NULL);
    ASSERT_TRUE(strstr(w, "110011") == NULL);
}

TEST(low_battery_is_not_shown_on_usb) {
    char w[TRACE_LEN + 1];
    state(USB, POWERED_UP, false, true);
    restart();
    run(TRACE_LEN, false, w, NULL);
    ASSERT_TRUE(strstr(w, "110011") == NULL);
}

TEST(charging_in_standby_slow_blinks) {
    char w[TRACE_LEN + 1], b[TRACE_LEN + 1];
    state(USB, STANDBY, true, false);
    restart();
    run(TRACE_LEN, false, w, b);
    /* Row 3, white {1,1,1,1,0,0,0,0} at 400 ms a step: 1.6 s on, 1.6 s off. */
    ASSERT_TRUE(strstr(w, "1111111111111111") != NULL);
    ASSERT_TRUE(strstr(w, "1111111111111111111") == NULL);
    ASSERT_TRUE(strstr(w, "0000000000000000") != NULL);
    ASSERT_TRUE(strchr(b, '1') == NULL);
}

TEST(charged_in_standby_stays_dark) {
    char w[TRACE_LEN + 1];
    state(USB, STANDBY, false, false);
    restart();
    run(TRACE_LEN, false, w, NULL);
    ASSERT_TRUE(strchr(w, '1') == NULL);
}

/* Row 3's period is 4 and every other row's is 2. Leaving row 3 part-way
 * through a step must not stop the LEDs: try every phase. */
TEST(leaving_the_slow_row_at_any_phase_keeps_the_leds_moving) {
    for (int k = 1; k <= 8; k++) {
        char w[TRACE_LEN + 1];
        state(USB, STANDBY, true, false);
        restart();
        run(k, false, NULL, NULL);
        state(BATT, STANDBY, false, false);       /* no pattern: ends row 3 */
        run(1, false, NULL, NULL);
        state(BATT, POWERED_UP, false, false);    /* row 8 */
        run(TRACE_LEN, false, w, NULL);
        ASSERT_TRUE(strchr(w, '1') != NULL);
        ASSERT_TRUE(strchr(w, '0') != NULL);
    }
}

TEST(a_power_down_request_releases_the_power_task_at_once) {
    state(BATT, POWERED_UP, false, false);
    power.requestedPowerState = DO_POWER_DOWN;
    power.shutdownNotified = false;
    LED_Tasks(false);
    ASSERT_TRUE(power.shutdownNotified);
    power.requestedPowerState = NO_CHANGE;
}

int main(void) {
    printf("test_1618_led_pattern\n");
    RUN(selection_matches_the_table_for_every_input);
    RUN(selected_rows_exist_and_have_a_period);
    RUN(low_battery_double_blinks);
    RUN(low_battery_streaming_also_blinks_blue);
    RUN(a_full_battery_single_blinks);
    RUN(low_battery_is_not_shown_on_usb);
    RUN(charging_in_standby_slow_blinks);
    RUN(charged_in_standby_stays_dark);
    RUN(leaving_the_slow_row_at_any_phase_keeps_the_leds_moving);
    RUN(a_power_down_request_releases_the_power_task_at_once);
    return TEST_SUMMARY();
}
