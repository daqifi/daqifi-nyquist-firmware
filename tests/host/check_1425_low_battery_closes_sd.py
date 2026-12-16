#!/usr/bin/env python3
"""#1425: a low battery ends a recording made without the USB cable, and its
file is closed before the rails go off.

With OBDiag 0 the battery percentage stands still during a stream. The charger's
VSYS_STAT (battery under 3.0 V) then demoted the board to POWERED_UP_EXT_DOWN,
where the old percentage counted as "recovered": the rails came back on and the
handler returned before its own critical check, over and over, until the battery
was empty and the file still open.

PowerApi.c is not host-compilable, so this takes the two power-up state handlers
and what they call out of it verbatim, runs them against stubs over every
mix of USB power, VSYS_STAT, percentage, setting and pending request, and checks
the state they settle in.

Usage:  check_1425_low_battery_closes_sd.py <PowerApi.c>
        check_1425_low_battery_closes_sd.py --self-test <PowerApi.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

NAMES = ('Power_FinishStreamingBeforeRailsOff', 'Power_BatteryRecovered',
         'Power_HandlePoweredUpState', 'Power_HandlePoweredUpExtDownState')

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t TickType_t;
typedef enum { STANDBY, POWERED_UP, POWERED_UP_EXT_DOWN } POWER_STATE;
typedef enum { NO_CHANGE, DO_POWER_UP, DO_POWER_UP_EXT_DOWN, DO_POWER_DOWN } POWER_STATE_REQUEST;
typedef struct {
    struct { struct { bool pgStat, vsysStat; } status; } BQ24297Data;
    POWER_STATE powerState;
    POWER_STATE_REQUEST requestedPowerState;
    bool autoExtPowerEnabled, battVoltageValid, shutdownNotified;
    int16_t chargePct;
} Data;
typedef struct { bool EN_5_10V_Val, EN_12V_Val, EN_Vref_Val; } Rails;
static Data data_, *pData = &data_;
static Rails rails_, *pWriteVariables = &rails_;
static int finished, railsAtFinish;
#define LOG_D(...) ((void)0)
#define LOG_E(...) ((void)0)
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
static bool SCPI_StopStreamingForPowerDown(void) {
    finished++;
    railsAtFinish = rails_.EN_Vref_Val;
    return true;
}
static bool Power_UpdateStatusIfNeeded(uint32_t ms, TickType_t *last) { (void)ms; (void)last; return false; }
static void Power_Update_Settings(void) {}
static void Power_UpdateStatusFromGPIO(void) {}
static void Power_Write(void) {}
static void PowerSet_ClearIfSatisfied(volatile POWER_STATE_REQUEST *p, POWER_STATE_REQUEST r) {
    if (*p == r) *p = NO_CHANGE;
}
'''

MAIN = r'''
static const char *const NAME[] = {"STANDBY", "POWERED_UP", "POWERED_UP_EXT_DOWN"};
int main(void) {
    static const int pct[] = {-1, 0, 4, 5, 14, 15, 24, 25, 80, 100};
    int bad = 0;
    for (unsigned p = 0; p < sizeof pct / sizeof pct[0]; p++)
        for (int m = 0; m < 32; m++) {
            bool usb = m & 1, low = m & 2, autoUp = m & 4, ask = m & 8, down = m & 16;
            data_ = (Data){ .powerState = down ? POWERED_UP_EXT_DOWN : POWERED_UP,
                            .requestedPowerState = ask ? DO_POWER_UP : NO_CHANGE,
                            .autoExtPowerEnabled = autoUp,
                            .battVoltageValid = pct[p] >= 0, .chargePct = (int16_t)pct[p] };
            data_.BQ24297Data.status.pgStat = usb;
            data_.BQ24297Data.status.vsysStat = low;
            rails_ = (Rails){ !down, false, true };
            finished = 0;
            for (int pass = 0; pass < 6 && data_.powerState != STANDBY; pass++) {
                if (data_.powerState == POWERED_UP) Power_HandlePoweredUpState();
                else Power_HandlePoweredUpExtDownState();
            }
            bool known = pct[p] >= 0;
            POWER_STATE want;
            if (usb) want = (down && !autoUp && !ask) ? POWERED_UP_EXT_DOWN : POWERED_UP;
            else if (low || (known && pct[p] < 5)) want = STANDBY;
            else if (known && pct[p] < 15) want = POWERED_UP_EXT_DOWN;
            else if (!down) want = POWERED_UP;
            else want = (pct[p] >= 25 && (autoUp || ask)) ? POWERED_UP : POWERED_UP_EXT_DOWN;
            bool off = want == STANDBY;
            if (data_.powerState != want || finished != off || (off && !railsAtFinish)
                    || rails_.EN_5_10V_Val != (want == POWERED_UP) || (off && rails_.EN_Vref_Val)) {
                printf("USB %d, under 3.0 V %d, %d %%, auto %d, POW 1 pending %d, from %s: "
                       "ends in %s, expected %s, stream finished %d time(s)\n", usb, low, pct[p],
                       autoUp, ask, NAME[down ? POWERED_UP_EXT_DOWN : POWERED_UP],
                       NAME[data_.powerState], NAME[want], finished);
                bad = 1;
            }
        }
    return bad;
}
'''

RULE = '!pData->BQ24297Data.status.vsysStat &&'
MUTANTS = (
    ('an old percentage beats the 3.0 V signal, as before the fix', RULE, ''),
    ('recovers whatever the percentage says',
     'pData->chargePct >= (BATT_EXT_DOWN_TH + BATT_HYST)', 'true'),
    ('never recovers', RULE, 'false &&'),
    ('USB power ignored', 'return pData->BQ24297Data.status.pgStat ||', 'return'),
    ('rails off with the file still open',
     'pData->powerState = STANDBY;\n        Power_FinishStreamingBeforeRailsOff();',
     'pData->powerState = STANDBY;'),
)


def check(src):
    """'' when every state behaves, else what went wrong."""
    src, code = src.replace('\r\n', '\n'), []
    code += re.findall(r'^#define BATT_\w+ .*$', src, re.M)
    for name in NAMES:
        funcs = re.findall(r'^static \w+ %s\(void\) \{.*?^\}\n' % name, src, re.M | re.S)
        if len(funcs) != 1:
            return '%s() found %d times, not once' % (name, len(funcs))
        code += funcs
    return run_c(PRE + '\n'.join(code) + MAIN)


if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: a low battery closes the recording before the rails go off'))
