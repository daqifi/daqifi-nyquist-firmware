#!/usr/bin/env python3
"""After a standby, a power-up takes the MCU's hold on the 3.3 V supply again.

SYSTem:POWer:STATe 0 releases the hold (EN_3_3V, RH12) by making the pin an
input. The latch stayed 1. Power_Write() compares the wanted value with the latch,
so the next power-up saw "already on" and left the pin an input: only USB kept
the 3.3 V supply up, and pulling the cable turned the board off with a full
battery, also during a recording.

PowerApi.c is not host-compilable, so this takes Power_Write(), Power_Up() and
Power_Down() out of it verbatim and runs them on a model of the RH12 latch and
direction bits. The pin may never be driven low, not even for one instruction.

Usage:  check_power_hold_retaken.py <PowerApi.c>
        check_power_hold_retaken.py --self-test <PowerApi.c>
"""
import os
import re
import subprocess
import sys
import tempfile

NAMES = ('ReadGpioPinStateLatched', 'Power_Write', 'Power_Up', 'Power_Down')

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef enum { PORT_D, PORT_H, PORT_J } GPIO_PORT;
typedef enum { STANDBY, POWERED_UP, POWERED_UP_EXT_DOWN } POWER_STATE;
typedef enum { NO_CHANGE, DO_POWER_UP, DO_POWER_UP_EXT_DOWN, DO_POWER_DOWN } POWER_STATE_REQUEST;
static struct {
    struct { bool initComplete; struct { bool pgStat; } status; } BQ24297Data;
    POWER_STATE powerState;
    POWER_STATE_REQUEST requestedPowerState;
    bool battVoltageValid;
    int chargePct;
} data_ = { .BQ24297Data = { true, { true } } }, *pData = &data_;
static struct { unsigned char EN_3_3V_Val, EN_5_10V_Val, EN_12V_Val, EN_Vref_Val; }
    rails_, *pWriteVariables = &rails_;
static const struct {
    GPIO_PORT EN_3_3V_Ch, EN_5_10V_Ch, EN_12V_Ch, EN_Vref_Ch;
    unsigned EN_3_3V_Bit, EN_5_10V_Bit, EN_12V_Bit, EN_Vref_Bit;
} config_ = { PORT_H, PORT_D, PORT_H, PORT_J, 12, 0, 15, 15 }, *pConfig = &config_;
static uint32_t sPowerDownCount;

/* As GPIO_Initialize() leaves RH12: an input, latch 0. */
static uint32_t lat_[3], TRISH = 1u << 12;
static bool drivenLow;
static uint32_t GPIO_PortLatchRead(GPIO_PORT port) { return lat_[port]; }
static void Put(GPIO_PORT port, unsigned bit, bool on) {
    lat_[port] = (lat_[port] & ~(1u << bit)) | ((uint32_t)on << bit);
}
static bool Output(void) { return !(TRISH >> 12 & 1u); }
static bool Held(void) { return Output() && (lat_[PORT_H] >> 12 & 1u); }
static void Watch(void) { if (Output() && !Held()) drivenLow = true; }
#define PWR_3_3V_EN_Set()          (Put(PORT_H, 12, true), Watch())
#define PWR_3_3V_EN_Clear()        (Put(PORT_H, 12, false), Watch())
#define PWR_3_3V_EN_OutputEnable() (TRISH &= ~(1u << 12), Watch())
#define PWR_3_3V_EN_InputEnable()  (TRISH |= 1u << 12, Watch())
#define PWR_5V_EN_OutputEnable()   ((void)0)
#define PWR_5V_EN_Set()            Put(PORT_D, 0, true)
#define PWR_5V_EN_Clear()          Put(PORT_D, 0, false)
#define PWR_12V_EN_OutputEnable()  ((void)0)
#define PWR_12V_EN_Set()           Put(PORT_H, 15, true)
#define PWR_12V_EN_Clear()         Put(PORT_H, 15, false)
#define PWR_VREF_EN_OutputEnable() ((void)0)
#define PWR_VREF_EN_Set()          Put(PORT_J, 15, true)
#define PWR_VREF_EN_Clear()        Put(PORT_J, 15, false)
#define pdMS_TO_TICKS(ms) (ms)
#define LOG_E(...) ((void)0)
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
static void vTaskDelay(int ticks) { (void)ticks; }
static void ADC_ReleaseHealthScanHold(void) {}
static void BoardData_AInForgetConverted(void) {}
static void Power_UpdateStatusFromGPIO(void) {}
static bool sd_card_manager_IsBusy(void) { return false; }
'''

MAIN = r'''
int main(void) {
    int bad = 0;
    for (int cycle = 1; cycle <= 3; cycle++) {
        bool ext = cycle != 2;                  /* POW 1, POW 2, POW 1 */
        Power_Up(ext);
        if (!Held() || data_.powerState != (ext ? POWERED_UP : POWERED_UP_EXT_DOWN)) {
            printf("power-up %d: state %d, the 3.3 V hold is %s (RH12 %s, latch %u)\n", cycle,
                   data_.powerState, Held() ? "taken" : "NOT taken",
                   Output() ? "output" : "input", (unsigned)(lat_[PORT_H] >> 12 & 1u));
            bad = 1;
        }
        Power_Down();
        if (Output() || data_.powerState != STANDBY) {
            printf("standby %d: the 3.3 V hold is not released\n", cycle);
            bad = 1;
        }
    }
    if (drivenLow) {
        printf("RH12 was driven low\n");
        bad = 1;
    }
    return bad;
}
'''

MUTANTS = (
    ('the latch stays 1 after a release, as before the fix', 'PWR_3_3V_EN_Clear();', ''),
    ('never releases', 'PWR_3_3V_EN_InputEnable();', ''),
    ('drives low before it releases',
     re.compile(r'PWR_3_3V_EN_InputEnable\(\);(.*?)PWR_3_3V_EN_Clear\(\);', re.S),
     r'PWR_3_3V_EN_Clear();\1PWR_3_3V_EN_InputEnable();'),
    ('output before the latch is 1',
     re.compile(r'PWR_3_3V_EN_Set\(\);( +//.*\n +)PWR_3_3V_EN_OutputEnable\(\);'),
     r'PWR_3_3V_EN_OutputEnable();\1PWR_3_3V_EN_Set();'),
)


def run_c(prog):
    """Compile and run. '' when it exits 0, else what went wrong."""
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
        with open(c, 'w', encoding='utf-8') as f:
            f.write(prog)
        r = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall', '-o', exe, c],
                           capture_output=True, text=True)
        if r.returncode:
            return 'does not compile:\n' + r.stderr
        r = subprocess.run([exe], capture_output=True, text=True)
        return '' if r.returncode == 0 else 'wrong behaviour:\n' + r.stdout


def check(src):
    """'' when the hold follows the power state, else what went wrong."""
    code = re.findall(r'^#define BATT_\w+ .*$', src, re.M)
    for name in NAMES:
        funcs = re.findall(r'^(?:static )?\w+ %s\([^)]*\) \{.*?^\}\n' % name, src, re.M | re.S)
        if len(funcs) != 1:
            return '%s() found %d times, not once' % (name, len(funcs))
        code += funcs
    return run_c(PRE + '\n'.join(code) + MAIN)


def self_test(src):
    control = check(src)
    failed = ['the unchanged source fails: ' + control] if control else []
    for name, old, new in MUTANTS:
        mutant = old.sub(new, src) if isinstance(old, re.Pattern) else src.replace(old, new)
        why = check(mutant) if mutant != src else 'nothing to change'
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
    with open(paths[0], encoding='utf-8') as f:
        src = f.read()
    if '--self-test' in argv:
        return self_test(src)
    why = check(src)
    print('FAIL ' + why if why else
          'ok: every power-up takes the 3.3 V hold, every standby releases it')
    return 1 if why else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
