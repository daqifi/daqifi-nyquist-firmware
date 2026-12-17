#!/usr/bin/env python3
"""#1485 wiring pins: the standby health read.

In standby the ADC reference is off, so no monitoring channel converts and the
snapshot freezes. The fix turns the reference on from the POWER TASK (the only
writer of the rails), lets it settle 20 ms, scans once, and turns it off. This
reads the real source, comments stripped, and pins:

  S1  ADC_StandbyMonitorScan triggers the SHARED-core scan -- the mechanism
      measured on hardware -- never RQCNVRT on a scanned input (FRM
      DS60001344B Register 22-11 Note 2: unpredictable), and its wait is
      bounded;
  S2  no user-channel result is stored during a health scan: the ISR path returns early
      and the EOS task skips user reads (the scan also converts user inputs);
  S3  the power task services the request only in STANDBY with no power change
      pending, settles POWER_HEALTH_REF_SETTLE_MS (20) with the reference ON,
      scans, and turns the reference OFF again; Power_Tasks calls it;
  S4  the requester never writes a rail (pWriteVariables / Power_Write);
  S13 (r8) the scan trigger is a read-modify-write of ADCCON3, which also holds
      the module enables a SCPI task writes, so it is in a critical section;
  S12 (r6) the power task drops a sample past its reuse time on EVERY pass,
      before the no-request return, so tick wrap cannot make it recent again;
  S11 (r5) a requester never waits across a stream: it refuses BEFORE waiting,
      and again on EVERY poll, while the board is not in STANDBY, a power
      change is pending or a stream is enabled. Power_Up() keeps its request
      pending across its delays and publishes the powered state LAST, so a
      waiter leaves before a START can pass its power gate. All four callers
      reach the wait through this one function;
  S5  BAT:LEVel? in standby answers Power_ChargePctFromVoltage of a fresh
      VBATT sample or -1, and never writes chargePct;
  S6  DIAG:ADC? samples BEFORE it reads the snapshot, and prints 10V=NA in
      standby; SYST:INFo? prints NA for +10V in standby;
  S7  MEAS:VOLT:DC? of one channel in standby refuses a user input, refuses
      the 10V monitor, and refuses when no fresh sample was taken;
  S10 (r3) the gates key on the health-scan HOLD, never on powerState: STANDBY
      is published before a running stream is drained, so a powerState gate
      discards real stream samples and real crossings. The scan refuses while
      a stream is enabled, sets the hold before its trigger, keeps it on a
      timeout, clears it after a stored scan; Power_Up releases it;
  S8  (r2) the threshold comparator ISR acknowledges a health-scan event but does
      not count, latch or mask -- a health scan must not consume a user alarm;
  S9  (r2) the all-channel MEAS:VOLT:DC? samples first in standby (or -200)
      and answers the SCPI NaN for the 10V slot and every enabled user input;
  S14 Power_Up forgets every "converted" mark after the last rail delay and
      before it publishes the powered state, so no value from before or during
      standby is answered as new; nothing else calls that function.
  S3 also pins (r2) that the service drives ONLY the reference pin and puts
  back the state it found: an all-rail Power_Write() there turned the active-
  low 12 V enable on after a cold boot.

    python3 check_1485_standby_health_wiring.py [--self-test]
"""
import re
import sys
from pathlib import Path

SRC = Path(__file__).resolve().parents[2] / 'firmware' / 'src'
FILES = {
    'adc': SRC / 'HAL' / 'ADC.c',
    'pwr': SRC / 'HAL' / 'Power' / 'PowerApi.c',
    'scpi': SRC / 'services' / 'SCPI' / 'SCPIInterface.c',
    'adcs': SRC / 'services' / 'SCPI' / 'SCPIADC.c',
    'thr': SRC / 'HAL' / 'ADC' / 'AdcThreshold.c',
}


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)),
                  text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def body(text, signature):
    i = text.find(signature)
    if i < 0:
        return None
    j = text.index('{', i)
    depth = 0
    for k in range(j, len(text)):
        if text[k] == '{':
            depth += 1
        elif text[k] == '}':
            depth -= 1
            if depth == 0:
                return re.sub(r'\s+', ' ', text[j:k + 1])
    return None


def problems(src):
    t = {k: strip_comments(v) for k, v in src.items()}
    out = []

    # S1
    scan = body(t['adc'], 'bool ADC_StandbyMonitorScan(')
    if scan is None:
        return ['S1: ADC_StandbyMonitorScan not found']
    if 'MC12B_ADC_TYPE_SHARED' not in scan or 'MC12B_ADC_TYPE_ALL' in scan:
        out.append('S1: the standby scan must trigger the SHARED scan only')
    if 'ADCHS_ChannelConversionStart' in scan or 'RQCNVRT' in scan:
        out.append('S1: no RQCNVRT on a scanned input (FRM Reg 22-11 Note 2)')
    if not re.search(r'while \(gMc12bConvDoneSeq == seqBefore\) \{ if \(\(xTaskGetTickCount\(\) '
                     r'- t0\) > pdMS_TO_TICKS\(timeoutMs\)\) \{ return false; \}', scan):
        out.append('S1: the scan wait is not bounded by timeoutMs')

    # S10
    if not re.search(r'^\{ if \(Streaming_IsActiveOnNonWifiInterface\(\) \|\| '
                     r'Streaming_IsActiveOnWifiInterface\(\)\) \{ return false; \}', scan):
        out.append('S10: the scan must refuse, first, while any stream is enabled')
    if not re.search(r'taskENTER_CRITICAL\(\); gHealthScanHold = true; \(void\)MC12b_TriggerConversion\('
                     r'&gpBoardRuntimeConfig->AInChannels, &gpBoardConfig->AInChannels, \w+\); '
                     r'taskEXIT_CRITICAL\(\);', scan):
        out.append('S13: the trigger is a read-modify-write of ADCCON3 and must be in a '
                   'critical section')
    if not re.search(r'gHealthScanHold = true; \(void\)MC12b_TriggerConversion\(', scan):
        out.append('S10: the hold must be set immediately before the trigger')
    if not re.search(r'return false; \} vTaskDelay\(1\); \} gHealthScanHold = false; '
                     r'return gLastDiagScanTick != tickBefore;', scan):
        out.append('S10: the hold must be kept on a timeout and cleared after a stored scan')
    held = body(t['adc'], 'static inline bool ADC_HealthScanHeld(')
    if held is None or re.sub(r'\s+', '', held) != '{returngHealthScanHold;}':
        out.append('S10: ADC_HealthScanHeld must read the hold and nothing else')
    trip10 = body(t['thr'], 'void AdcThreshold_IsrTrip(')
    if trip10 is None or 'powerState' in trip10 or 'STANDBY' in trip10:
        out.append('S10: the threshold ISR gates on the power state; STANDBY is '
                   'published before a stream is drained')
    up = body(t['pwr'], 'static void Power_Up(bool enableExtPower) {')
    if up is None or not up.startswith('{ ADC_ReleaseHealthScanHold();'):
        out.append('S10: Power_Up must release the hold first')
    rel = body(t['adc'], 'void ADC_ReleaseHealthScanHold(')
    if rel is None or re.sub(r'\s+', '', rel) != '{gHealthScanHold=false;}':
        out.append('S10: ADC_ReleaseHealthScanHold must only clear the hold')

    # S2
    isr = body(t['adc'], 'bool ADC_ReadADCSampleFromISR(')
    if isr is None or not re.search(r'int i = 0; if \(ADC_HealthScanHeld\(\)\) \{ return false; \}', isr):
        out.append('S2: the user-result ISR path does not return first during a health scan')
    if not re.search(r'if \(!isMonitoring && ADC_HealthScanHeld\(\)\) continue;', t['adc']):
        out.append('S2: the EOS task stores user results during a health scan')

    # S3
    svc = body(t['pwr'], 'static void Power_ServiceStandbyHealth(')
    if svc is None:
        return out + ['S3: Power_ServiceStandbyHealth not found']
    if not re.search(r'if \(pData->powerState == STANDBY && pData->requestedPowerState == '
                     r'NO_CHANGE\) \{ const bool vrefWas = ReadGpioPinStateLatched\('
                     r'pConfig->EN_Vref_Ch, pConfig->EN_Vref_Bit\); Power_DriveVrefOnly\(true\); '
                     r'vTaskDelay\(pdMS_TO_TICKS\(POWER_HEALTH_REF_SETTLE_MS\)\); '
                     r'ok = ADC_StandbyMonitorScan\(POWER_HEALTH_SCAN_MS\); '
                     r'Power_DriveVrefOnly\(vrefWas\);', svc):
        out.append('S3: the service must be STANDBY+NO_CHANGE: ref ON, settle, scan, ref back')
    if 'Power_Write' in svc:
        out.append('S3: the service reconciles every rail (Power_Write); drive Vref only')
    # S12
    if not svc.startswith('{ taskENTER_CRITICAL(); if (sHealthOk && (xTaskGetTickCount() - '
                          'sHealthTick) >= pdMS_TO_TICKS(POWER_HEALTH_REUSE_MS)) { '
                          'sHealthOk = false; } taskEXIT_CRITICAL(); if (!sHealthWanted) {'):
        out.append('S12: the service must drop an expired sample first, on every pass')
    drv = body(t['pwr'], 'static void Power_DriveVrefOnly(')
    if drv is None or 'Power_Write' in drv or re.search(r'EN_(3_3V|5_10V|12V)', drv) \
            or 'PWR_VREF_EN_Set' not in drv or 'PWR_VREF_EN_Clear' not in drv:
        out.append('S3: Power_DriveVrefOnly must touch the reference pin and nothing else')
    if not re.search(r'#define POWER_HEALTH_REF_SETTLE_MS\s+20u', src['pwr']):
        out.append('S3: the reference settle is not the measured-and-approved 20 ms')
    tasks = body(t['pwr'], 'void Power_Tasks(void) {')
    if tasks is None or 'Power_ServiceStandbyHealth();' not in tasks:
        out.append('S3: Power_Tasks does not service the request')

    # S4
    req = body(t['pwr'], 'bool Power_StandbyHealthSample(')
    if req is None:
        out.append('S4: Power_StandbyHealthSample not found')
    elif 'pWriteVariables' in req or 'Power_Write' in req:
        out.append('S4: the requester writes a rail; only the power task may')

    # S11
    may = body(t['pwr'], 'static bool Power_HealthWaitAllowed(void) {')
    if may != ('{ return pData->powerState == STANDBY && pData->requestedPowerState '
               '== NO_CHANGE && !Streaming_IsActiveOnNonWifiInterface() && '
               '!Streaming_IsActiveOnWifiInterface(); }'):
        out.append('S11: the wait must need STANDBY, no pending power change and no stream')
    if req is not None and not req.startswith(
            '{ if (!Power_HealthWaitAllowed()) { return false; }'):
        out.append('S11: the requester must refuse before it waits')
    if req is not None and ('while (sHealthGen == gen) { if (!Power_HealthWaitAllowed()) '
                            '{ return false; }') not in req:
        out.append('S11: the wait must re-check the refusal on every poll')
    if up is None or not re.search(
            r'vTaskDelay\(pdMS_TO_TICKS\(50\)\); '
            r'(?:BoardData_AInForgetConverted\(\); )?if \(enableExtPower && '
            r'pWriteVariables->EN_5_10V_Val\) \{ pData->powerState = POWERED_UP; \} '
            r'else \{ pData->powerState = POWERED_UP_EXT_DOWN; \} \}$', up) \
            or up.count('pData->powerState =') != 2 or 'requestedPowerState =' in up:
        out.append('S11: Power_Up must publish the powered state last, its request '
                   'still pending')

    # S14
    if up is None or not re.search(
            r'EN_Vref_Val = true; Power_Write\(\); vTaskDelay\(pdMS_TO_TICKS\(50\)\); '
            r'BoardData_AInForgetConverted\(\); if \(enableExtPower && ', up):
        out.append('S14: Power_Up must forget the converted marks after the reference '
                   'settled and before it publishes the powered state')
    uses = sum(x.count('BoardData_AInForgetConverted(') for x in t.values())
    if uses != 1:
        out.append('S14: BoardData_AInForgetConverted is called %d times, want 1' % uses)

    calls = [t[k].count('Power_StandbyHealthSample()') for k in ('scpi', 'adcs')]
    if calls != [2, 2]:
        out.append('S11: expected 2+2 callers of Power_StandbyHealthSample, got %r' % calls)
    if t['pwr'].count('sHealthWanted = true;') != 1:
        out.append('S11: a health sample is requested outside Power_StandbyHealthSample')

    # S5
    bat = body(t['scpi'], 'static scpi_result_t SCPI_BatteryLevelGet(')
    if bat is None or not re.search(
            r'if \(pPowerData->powerState == STANDBY\) \{ int16_t pct = -1; '
            r'if \(Power_StandbyHealthSample\(\)\) \{.*?pct = Power_ChargePctFromVoltage\(', bat):
        out.append('S5: BAT:LEVel? standby must be a fresh-sample percentage or -1')
    elif 'chargePct =' in bat:
        out.append('S5: BAT:LEVel? writes chargePct')

    # S6
    diag = body(t['scpi'], 'static scpi_result_t SCPI_DiagADCGet(')
    if diag is None:
        out.append('S6: SCPI_DiagADCGet not found')
    else:
        a = diag.find('Power_StandbyHealthSample()')
        b = diag.find('BOARDDATA_AIN_LATEST, i')
        c = diag.find('ADC_GetLastDiagScanTick()')
        if a < 0 or b < 0 or c < 0 or not (a < b and a < c):
            out.append('S6: DIAG:ADC? must sample before it reads the snapshot and its age')
        if not re.search(r'if \(standby && channelId == ADC_CHANNEL_10V\) \{ len \+= snprintf'
                         r'\(out \+ len, sizeof\(out\) - \(size_t\)len, "%s%s=NA"', diag):
            out.append('S6: DIAG:ADC? does not print 10V=NA in standby')
    if not re.search(r'if \(pPw != NULL && pPw->powerState == STANDBY\) \{ strcpy\(str10, "NA"\);',
                     re.sub(r'\s+', ' ', t['scpi'])):
        out.append('S6: SYST:INFo? does not print NA for +10V in standby')

    # S7
    meas = re.sub(r'\s+', ' ', t['adcs'])
    if not re.search(r'if \(pPower != NULL && pPower->powerState == STANDBY\) \{ '
                     r'if \(ch < ADC_CHANNEL_3_3V\) \{ LOG_E\([^;]*; SCPI_ErrorPush\(context, '
                     r'SCPI_ERROR_EXECUTION_ERROR\); return SCPI_RES_ERR; \} '
                     r'if \(ch == ADC_CHANNEL_10V\) \{ LOG_E\([^;]*; SCPI_ErrorPush\(context, '
                     r'SCPI_ERROR_EXECUTION_ERROR\); return SCPI_RES_ERR; \} '
                     r'if \(!Power_StandbyHealthSample\(\)\) \{.*?SCPI_ErrorPush\(context, '
                     r'SCPI_ERROR_EXECUTION_ERROR\); return SCPI_RES_ERR; \}', meas):
        out.append('S7: MEAS:VOLT:DC? must refuse a user input, 10V and an unsampled '
                   'monitor in standby')

    # S8
    trip = body(t['thr'], 'void AdcThreshold_IsrTrip(')
    if trip is None or not re.search(
            r'thr_IntClearFlag\(unit\); if \(ADC_IsHealthScanHeld\(\)\) \{ return; \} '
            r'gUnits\[unit\]\.tripCount\+\+;', trip):
        out.append('S8: the threshold ISR must acknowledge, then return during a health scan '
                   'before counting, latching or masking')

    # S9
    if not re.search(r'if \(standbyAll && !Power_StandbyHealthSample\(\)\) \{.*?'
                     r'SCPI_ErrorPush\(context, SCPI_ERROR_EXECUTION_ERROR\); return SCPI_RES_ERR; \}',
                     meas):
        out.append('S9: the all-channel MEAS must sample first in standby or refuse')
    if not re.search(r'if \(standbyAll && pAInConfig != NULL && '
                     r'pRuntimeAInChannels->Data\[i\]\.IsEnabled && i < pAInConfig->Size && '
                     r'\(pAInConfig->Data\[i\]\.DaqifiAdcChannelId < ADC_CHANNEL_3_3V \|\| '
                     r'pAInConfig->Data\[i\]\.DaqifiAdcChannelId == ADC_CHANNEL_10V\)\) '
                     r'\{ SCPI_ResultCharacters\(context, MEAS_NAN_TEXT,', meas):
        out.append('S9: the all-channel MEAS must answer NaN for the 10V slot and every '
                   'enabled user input in standby')
    return out


def _real():
    return {k: p.read_text(encoding='utf-8', errors='replace') for k, p in FILES.items()}


MUTANTS = [
    ('S1 scan triggers ALL (RQCNVRTs user T1 too)', 'adc',
     '&gpBoardConfig->AInChannels, MC12B_ADC_TYPE_SHARED);',
     '&gpBoardConfig->AInChannels, MC12B_ADC_TYPE_ALL);'),
    ('S2 ISR stores user results during a health scan', 'adc',
     '    if (ADC_HealthScanHeld()) {\n        return false;          /* #1485: see gHealthScanHold */\n    }\n',
     ''),
    ('S2 EOS stores user results during a health scan', 'adc',
     '            if (!isMonitoring && ADC_HealthScanHeld()) continue;   // #1485\n', ''),
    ('S10 r2 regression: the gate keyed on powerState', 'adc',
     'static inline bool ADC_HealthScanHeld(void) {\n    return gHealthScanHold;\n}',
     'static inline bool ADC_HealthScanHeld(void) {\n    return gpBoardData->PowerData.powerState == STANDBY;\n}'),
    ('S10 scan runs while a stream is enabled', 'adc',
     '    if (Streaming_IsActiveOnNonWifiInterface() ||\n        Streaming_IsActiveOnWifiInterface()) {\n        return false;\n    }\n', ''),
    ('S10 hold dropped on a timeout', 'adc',
     '            return false;      /* hold KEPT: see gHealthScanHold */',
     '            gHealthScanHold = false; return false;'),
    ('S13 trigger outside the critical section', 'adc',
     '    taskENTER_CRITICAL();\n    gHealthScanHold = true;\n', '    gHealthScanHold = true;\n'),
    ('S13 the section ends before the trigger', 'adc',
     '    taskENTER_CRITICAL();\n    gHealthScanHold = true;\n',
     '    taskENTER_CRITICAL();\n    taskEXIT_CRITICAL();\n    gHealthScanHold = true;\n'),
    ('S10 hold never set', 'adc',
     '    gHealthScanHold = true;\n', ''),
    ('S10 Power_Up does not release the hold', 'pwr',
     '    ADC_ReleaseHealthScanHold();\n', ''),
    ('S3 reference never put back', 'pwr',
     '        Power_DriveVrefOnly(vrefWas);\n', ''),
    ('S3 r1 regression: all-rail Power_Write in the service', 'pwr',
     '        Power_DriveVrefOnly(true);\n',
     '        pWriteVariables->EN_Vref_Val = true;\n        Power_Write();\n'),
    ('S10 threshold ISR keyed on STANDBY again', 'thr',
     '    if (ADC_IsHealthScanHeld()) {\n        return;\n    }\n',
     '    if (gpBoardData->PowerData.powerState == STANDBY) {\n        return;\n    }\n'),
    ('S8 health-scan trip counted and latched', 'thr',
     '    if (ADC_IsHealthScanHeld()) {\n        return;\n    }\n', ''),
    ('S9 all-channel answers a frozen list in standby', 'adcs',
     '        if (standbyAll && !Power_StandbyHealthSample()) {',
     '        if (0) {'),
    ('S9 all-channel answers the 10V number in standby', 'adcs',
     'pAInConfig->Data[i].DaqifiAdcChannelId == ADC_CHANNEL_10V)) {',
     'pAInConfig->Data[i].DaqifiAdcChannelId == 0xFFFFu)) {'),
    ('S9 all-channel answers frozen user inputs in standby', 'adcs',
     '(pAInConfig->Data[i].DaqifiAdcChannelId < ADC_CHANNEL_3_3V ||',
     '(false ||'),
    ('S7 a frozen user input is answered in standby', 'adcs',
     '            if (ch < ADC_CHANNEL_3_3V) {', '            if (0) {'),
    ('S7 the user-input refusal pushes no error', 'adcs',
     'inputs are not measured in standby (#1485)",\n                      (int)ch);\n'
     '                SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n',
     'inputs are not measured in standby (#1485)",\n                      (int)ch);\n'),
    ('S14 Power_Up keeps the marks from before standby', 'pwr',
     '    BoardData_AInForgetConverted();\n', ''),
    ('S14 the marks are forgotten before the rails settle', 'pwr',
     '    // Vref Enable\n    pWriteVariables->EN_Vref_Val = true;\n    Power_Write();\n'
     '    vTaskDelay(pdMS_TO_TICKS(50));\n',
     '    // Vref Enable\n    pWriteVariables->EN_Vref_Val = true;\n    Power_Write();\n'
     '    BoardData_AInForgetConverted();\n    vTaskDelay(pdMS_TO_TICKS(50));\n'),
    ('S14 a second caller forgets the marks', 'pwr',
     '    pData->powerState = STANDBY;\n    /* #1481: publish',
     '    pData->powerState = STANDBY;\n    BoardData_AInForgetConverted();\n    /* #1481: publish'),
    ('S3 settle shortened to 2 ms', 'pwr',
     '#define POWER_HEALTH_REF_SETTLE_MS  20u', '#define POWER_HEALTH_REF_SETTLE_MS  2u'),
    ('S3 serviced with a power change pending', 'pwr',
     '    if (pData->powerState == STANDBY &&\n        pData->requestedPowerState == NO_CHANGE) {\n',
     '    if (pData->powerState == STANDBY) {\n'),
    ('S12 an expired sample is never dropped', 'pwr',
     '        sHealthOk = false;\n    }\n    taskEXIT_CRITICAL();\n', '    }\n    taskEXIT_CRITICAL();\n'),
    ('S12 dropped only when a request is pending', 'pwr',
     '    if (sHealthOk && (xTaskGetTickCount() - sHealthTick) >=',
     '    if (sHealthWanted && sHealthOk && (xTaskGetTickCount() - sHealthTick) >='),
    ('S11 waits with a power change pending', 'pwr',
     '           pData->requestedPowerState == NO_CHANGE &&\n           !Streaming', '           !Streaming'),
    ('S11 waits with a USB/SD stream enabled', 'pwr',
     '           !Streaming_IsActiveOnNonWifiInterface() &&\n', ''),
    ('S11 waits with a WiFi stream enabled', 'pwr',
     ' &&\n           !Streaming_IsActiveOnWifiInterface();', ';'),
    ('S11 no refusal before the wait', 'pwr',
     'bool Power_StandbyHealthSample(void) {\n    if (!Power_HealthWaitAllowed()) {',
     'bool Power_StandbyHealthSample(void) {\n    if (pData->powerState != STANDBY) {'),
    ('S11 a waiter is not released by a power-up', 'pwr',
     '        if (!Power_HealthWaitAllowed()) {\n            return false;\n        }\n', ''),
    ('S11 Power_Up publishes the powered state first', 'pwr',
     '    ADC_ReleaseHealthScanHold();\n\n    /* Wait for battery',
     '    ADC_ReleaseHealthScanHold();\n    pData->powerState = POWERED_UP;\n\n    /* Wait for battery'),
    ('S5 BAT:LEVel? back to a bare -1', 'scpi',
     '                pct = Power_ChargePctFromVoltage(ADC_ConvertToVoltage(pVb));',
     '                pct = -1;'),
    ('S6 10V printed as a number in standby', 'scpi',
     'if (standby && channelId == ADC_CHANNEL_10V) {', 'if (0) {'),
    ('S7 unsampled monitor answered from the frozen value', 'adcs',
     '            if (!Power_StandbyHealthSample()) {',
     '            if (0) {'),
]


def self_test():
    real = _real()
    base = problems(real)
    rows = [('the real source passes', base == [], base)]
    for label, which, a, b in MUTANTS:
        src = dict(real)
        text = src[which].replace('\r\n', '\n')
        if text.count(a) != 1:
            rows.append(('mutant anchor present: ' + label, False, text.count(a)))
            continue
        src[which] = text.replace(a, b)
        got = problems(src)
        rows.append(('mutant caught: ' + label, bool(got), got[:1]))
    bad = 0
    for label, ok, got in rows:
        bad += not ok
        print('%-4s %-54s -> %r' % ('ok' if ok else 'FAIL', label, got))
    return bad


def main():
    if '--self-test' in sys.argv[1:]:
        sys.exit(1 if self_test() else 0)
    probs = problems(_real())
    for p in probs:
        print('#1485: ' + p)
    if probs:
        sys.exit(1)
    print('#1485: standby health read wired (S1-S14)')


if __name__ == '__main__':
    main()
