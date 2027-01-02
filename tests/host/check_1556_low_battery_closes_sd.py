#!/usr/bin/env python3
"""#1556: a low battery ends a recording, and its file is closed before the rails
go off.

With OBDiag 0 the battery percentage stands still during a stream. The charger's
VSYS_STAT (battery under 3.0 V) then demoted the board to POWERED_UP_EXT_DOWN,
where the old percentage counted as "recovered": the rails came back on and the
handler returned before its own critical check, over and over, until the battery
was empty and the file still open.

PowerApi.c is not host-compilable, so this takes the two power-up state handlers
and what they call out of it verbatim, runs them against stubs over every
mix of USB power, VSYS_STAT, percentage, setting and pending request, and checks
the state they settle in. "Dips" is a battery that falls under 3.0 V only while
the 5 V and 10 V rails load it: the second reading, taken with them off, is fine
again, so the board must not shut down.

A shutdown also releases the MCU's own hold on the 3.3 V supply, as Power_Down()
does. Without that the board stays awake in standby and drains the empty battery.

Usage:  check_1556_low_battery_closes_sd.py <PowerApi.c>
        check_1556_low_battery_closes_sd.py --self-test <PowerApi.c>
"""
import os
import re
import subprocess
import sys
import tempfile

NAMES = ('Power_UpdateStatusIfNeeded', 'Power_FinishStreamingBeforeRailsOff',
         'Power_BatteryRecovered', 'Power_HandlePoweredUpState',
         'Power_HandlePoweredUpExtDownState')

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
typedef struct { bool EN_3_3V_Val, EN_5_10V_Val, EN_12V_Val, EN_Vref_Val; } Rails;
static Data data_, *pData = &data_;
static Rails rails_, *pWriteVariables = &rails_;
static int finished, railsAtFinish;
static TickType_t now_ = 100000;
static enum { FINE, LOW, DIPS } batt;
#define pdMS_TO_TICKS(ms) (ms)
#define LOG_D(...) ((void)0)
#define LOG_E(...) ((void)0)
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
static bool SCPI_StopStreamingForPowerDown(void) {
    finished++;
    railsAtFinish = rails_.EN_Vref_Val;
    return true;
}
static TickType_t xTaskGetTickCount(void) { return now_; }
static void Power_Update_Settings(void) {}
static void Power_UpdateStatusFromGPIO(void) {
    data_.BQ24297Data.status.vsysStat = batt == LOW || (batt == DIPS && rails_.EN_5_10V_Val);
    if (batt == DIPS && !rails_.EN_5_10V_Val) batt = FINE;      /* one dip */
}
static void Power_Write(void) {}
static void PowerSet_ClearIfSatisfied(volatile POWER_STATE_REQUEST *p, POWER_STATE_REQUEST r) {
    if (*p == r) *p = NO_CHANGE;
}
'''

MAIN = r'''
static const char *const NAME[] = {"STANDBY", "POWERED_UP", "POWERED_UP_EXT_DOWN"};
static const char *const BATT[] = {"fine", "under 3.0 V", "dips"};
int main(void) {
    static const int pct[] = {-1, 0, 4, 5, 14, 15, 24, 25, 80, 100};
    int bad = 0;
    for (unsigned p = 0; p < sizeof pct / sizeof pct[0]; p++)
        for (int b = FINE; b <= DIPS; b++)
            for (int m = 0; m < 16; m++) {
                bool usb = m & 1, autoUp = m & 2, ask = m & 4, down = m & 8;
                bool known = pct[p] >= 0;
                data_ = (Data){ .powerState = down ? POWERED_UP_EXT_DOWN : POWERED_UP,
                                .requestedPowerState = ask ? DO_POWER_UP : NO_CHANGE,
                                .autoExtPowerEnabled = autoUp,
                                .battVoltageValid = known, .chargePct = (int16_t)pct[p] };
                data_.BQ24297Data.status.pgStat = usb;
                rails_ = (Rails){ true, !down, false, true };
                batt = b;
                finished = 0;
                now_ += 10000;
                for (int pass = 0; pass < 8 && data_.powerState != STANDBY; pass++, now_ += 1000) {
                    if (data_.powerState == POWERED_UP) Power_HandlePoweredUpState();
                    else Power_HandlePoweredUpExtDownState();
                }
                bool demoted = down || b == DIPS;   /* POW 1 is used up in POWERED_UP */
                POWER_STATE want;
                if (usb) want = (down && !autoUp && !ask) ? POWERED_UP_EXT_DOWN : POWERED_UP;
                else if (b == LOW || (known && pct[p] < 5)) want = STANDBY;
                else if (known && pct[p] < 15) want = POWERED_UP_EXT_DOWN;
                else if (!demoted) want = POWERED_UP;
                else want = (pct[p] >= 25 && (autoUp || (down && ask))) ? POWERED_UP
                                                                        : POWERED_UP_EXT_DOWN;
                bool off = want == STANDBY;
                if (data_.powerState != want || finished != off || (off && !railsAtFinish)
                        || rails_.EN_5_10V_Val != (want == POWERED_UP) || (off && rails_.EN_Vref_Val)
                        || rails_.EN_3_3V_Val != !off) {
                    printf("USB %d, battery %s, %d %%, auto %d, POW 1 pending %d, from %s: "
                           "ends in %s, expected %s, stream finished %d time(s), "
                           "3.3 V hold %d\n", usb, BATT[b],
                           pct[p], autoUp, ask, NAME[down ? POWERED_UP_EXT_DOWN : POWERED_UP],
                           NAME[data_.powerState], NAME[want], finished, rails_.EN_3_3V_Val);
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
    ('shuts down on one dip, without a second reading',
     'Power_UpdateStatusIfNeeded(1000, &lastExtDownUpdate);', ';'),
    ('the 3.3 V hold is kept, as before the fix', 'pWriteVariables->EN_3_3V_Val = false;', ''),
)


def run_c(prog):
    """Compile and run. '' when it exits 0, else what went wrong."""
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
        with open(c, 'w') as f:
            f.write(prog)
        r = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall', '-o', exe, c],
                           capture_output=True, text=True)
        if r.returncode:
            return 'does not compile:\n' + r.stderr
        r = subprocess.run([exe], capture_output=True, text=True)
        return '' if r.returncode == 0 else 'wrong behaviour:\n' + r.stdout


def check(src):
    """'' when every state behaves, else what went wrong."""
    src, code = src.replace('\r\n', '\n'), []
    code += re.findall(r'^#define BATT_\w+ .*$', src, re.M)
    for name in NAMES:
        funcs = re.findall(r'^static \w+ %s\([^)]*\) \{.*?^\}\n' % name, src, re.M | re.S)
        if len(funcs) != 1:
            return '%s() found %d times, not once' % (name, len(funcs))
        code += funcs
    return run_c(PRE + '\n'.join(code) + MAIN)


def self_test(src):
    src = src.replace('\r\n', '\n')
    control = check(src)
    failed = ['the unchanged source fails: ' + control] if control else []
    for name, old, new in MUTANTS:
        why = check(src.replace(old, new)) if old in src else 'nothing to change'
        # Only wrong behaviour counts: a mutant that does not build proves nothing.
        if not why.startswith('wrong behaviour'):
            failed.append('%s: %s' % (name, why or 'not caught'))
    for line in failed:
        print('FAIL', line)
    print('self-test: %d mutants, %d problems' % (len(MUTANTS), len(failed)))
    return 1 if failed else 0


def main(argv):
    paths = [a for a in argv if a != '--self-test']
    if len(paths) != 1:
        print(__doc__)
        return 2
    with open(paths[0], encoding='utf-8', newline='') as f:
        src = f.read()
    if '--self-test' in argv:
        return self_test(src)
    why = check(src)
    print('FAIL ' + why if why else
          'ok: a low battery closes the recording before the rails go off')
    return 1 if why else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
