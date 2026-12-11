#!/usr/bin/env python3
"""#1443: pin how the firmware wires the idle re-arm and its session drains.

test_1443_adc_idle_rearm.c proves Util/AdcIdleRearm.h decides correctly and
models the session hazards. It cannot see the firmware, so this checks the
shape there (comments stripped first, so prose cannot pass):

ADC.c, ADC_Tasks -- admission is ATOMIC (fw#1444 audit r1, Q3):
  W1  exactly one AdcIdle_Decide call, passed `sessionActive` and `doneSeq`;
      `sessionActive` is built from StreamingConfig.IsEnabled AND .Running.
  W2  exactly one taskENTER_CRITICAL/taskEXIT_CRITICAL pair, and inside it, in
      this order: the tick read (`now = xTaskGetTickCount()`; read before the
      lock, a preemption makes a fresh trigger look timed out -- audit r2),
      the sessionActive read, the doneSeq read (from a completion sequence),
      AdcIdle_Decide, ADC_IdleTriggerLocked, the `gIdleTrigSeq[i] = doneSeq`
      snapshot; and `gIdleTrigTick[i] = now` also inside it.
  W3  nothing that logs, prints, blocks or does FP between ENTER and EXIT --
      in ADC_Tasks and in ADC_DrainIdle -- nor anywhere in the locked trigger
      path (ADC_IdleTriggerLocked, which must call
      AD7609_TriggerConversionQuiet, whose own body must not log).
  W4  each completion sequence has ONE incrementing writer, in its task:
      gMc12bConvDoneSeq++ only in MC12bADC_EosInterruptTask,
      gAd7609ConvDoneSeq++ only in ADC_HandleAD7609Interrupt; any other
      assignment only in ADC_Init.
ADC.c / MC12bADC.c -- the drain itself:
  W5  ADC_DrainIdle calls MC12b_DrainConversions before any branch (the
      hardware wait is unconditional), then AdcIdle_DrainStep (the
      completion wait); MC12b_DrainConversions does NOT compare the scan list
      (ApplyScanList's early return is exactly what r1 missed) and calls
      MC12b_SuspendTriggersUntilIdle.
streaming.c -- where the drains sit:
  W6  Streaming_Stop calls ADC_DrainIdle AFTER the hardware trigger is
      reverted and BEFORE every `Running = false` (Q1).
  W7  Streaming_Start calls ADC_DrainIdle BEFORE the LATEST invalidation
      (`Timestamp = 0`), the scan-list apply and the priming reset (Q2).

Runs inside the test binary's Makefile recipe, so the behaviour test and this
pin cannot be skipped separately (the check_1427 shape).

    python3 check_1443_idle_rearm_wiring.py
    python3 check_1443_idle_rearm_wiring.py --self-test

Exit 0 = wired. Exit 1 = a finding, printed.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import strip_comments  # noqa: E402

FW = os.path.join(HERE, '..', '..', 'firmware', 'src')
FILES = {
    'adc': os.path.join(FW, 'HAL', 'ADC.c'),
    'stream': os.path.join(FW, 'services', 'streaming.c'),
    'mc12b': os.path.join(FW, 'HAL', 'ADC', 'MC12bADC.c'),
    'ad7609': os.path.join(FW, 'HAL', 'ADC', 'AD7609.c'),
}
SEQS = {'gMc12bConvDoneSeq': 'MC12bADC_EosInterruptTask',
        'gAd7609ConvDoneSeq': 'ADC_HandleAD7609Interrupt'}
# Things that may not run with interrupts masked (mcu-hygiene sections 1/7).
FORBIDDEN = re.compile(r'\b(LOG_\w+|printf|snprintf|vsnprintf|vTaskDelay|'
                       r'xSemaphoreTake|xQueueReceive|ulTaskNotifyTake|'
                       r'ADC_TriggerConversion|AD7609_TriggerConversion)\s*\(|'
                       r'\b(double|float)\b')


def body(text, name):
    """(start, end) of the body of the definition `name(...) {`, braces matched."""
    m = re.search(r'\b' + re.escape(name) + r'\s*\([^()]*\)\s*\{', text)
    if not m:
        return None
    i, depth = m.end() - 1, 0
    while i < len(text):
        if text[i] == '{':
            depth += 1
        elif text[i] == '}':
            depth -= 1
            if depth == 0:
                return m.end(), i
        i += 1
    return None


def get(text, name):
    span = body(text, name)
    return text[span[0]:span[1]] if span else None


def first(pattern, text):
    m = re.search(pattern, text)
    return m.start() if m else None


def critical_spans(text):
    """[(enter, exit)] for each taskENTER_CRITICAL()...taskEXIT_CRITICAL()."""
    enters = [m.end() for m in re.finditer(r'\btaskENTER_CRITICAL\s*\(\s*\)', text)]
    exits = [m.start() for m in re.finditer(r'\btaskEXIT_CRITICAL\s*\(\s*\)', text)]
    if len(enters) != len(exits):
        return None
    spans = list(zip(enters, exits))
    for a, b in spans:
        if a > b:
            return None
    return spans


def forbidden_inside(text, where):
    out = []
    spans = critical_spans(text)
    if spans is None:
        return ['W3: %s has unbalanced critical sections' % where]
    for a, b in spans:
        m = FORBIDDEN.search(text[a:b])
        if m:
            out.append('W3: %s does `%s` inside a critical section' % (where, m.group(0).strip()))
    return out


def check(srcs):
    t = {k: strip_comments(v) for k, v in srcs.items()}
    out = []
    adc = t['adc']

    # ---- W1-W3: ADC_Tasks admission ----
    tasks = get(adc, 'ADC_Tasks')
    if tasks is None:
        return ['ADC_Tasks not found']
    calls = [m.start() for m in re.finditer(r'\bAdcIdle_Decide\s*\(', tasks)]
    if len(calls) != 1:
        return ['W1: ADC_Tasks calls AdcIdle_Decide %d times, want 1' % len(calls)]
    c = calls[0]
    args = tasks[c:tasks.find(';', c)]
    if not re.search(r'\bsessionActive\b', args):
        out.append('W1: AdcIdle_Decide is not passed sessionActive')
    if not re.search(r'\bdoneSeq\b', args):
        out.append('W1: AdcIdle_Decide is not passed doneSeq')
    sa = re.search(r'\bsessionActive\s*=([^;]*);', tasks)
    if not sa or not (re.search(r'StreamingConfig\s*\.\s*IsEnabled', sa.group(1)) and
                      re.search(r'StreamingConfig\s*\.\s*Running', sa.group(1))):
        out.append('W1: sessionActive is not built from StreamingConfig.IsEnabled and .Running')
    spans = critical_spans(tasks)
    if not spans or len(spans) != 1:
        out.append('W2: ADC_Tasks needs exactly one critical section, has %s'
                   % ('unbalanced' if spans is None else len(spans)))
    else:
        a, b = spans[0]
        rd = re.search(r'\bdoneSeq\s*=[^;]*\b(gAd7609ConvDoneSeq|gMc12bConvDoneSeq)\b', tasks)
        trig = [m.start() for m in re.finditer(r'\bADC_IdleTriggerLocked\s*\(', tasks)]
        snap = first(r'\bgIdleTrigSeq\s*\[\s*i\s*\]\s*=\s*doneSeq\s*;', tasks)
        tk = re.search(r'\bnow\s*=\s*\(uint32_t\)\s*xTaskGetTickCount\s*\(|\bnow\s*=\s*xTaskGetTickCount\s*\(', tasks)
        steps = [('tick read (now = xTaskGetTickCount())', tk.start() if tk else None),
                 ('sessionActive read', sa.start() if sa else None),
                 ('doneSeq read', rd.start() if rd else None),
                 ('AdcIdle_Decide', c),
                 ('ADC_IdleTriggerLocked', trig[0] if len(trig) == 1 else None),
                 ('gIdleTrigSeq[i] = doneSeq', snap)]
        if len(trig) != 1:
            out.append('W2: %d ADC_IdleTriggerLocked calls in ADC_Tasks, want 1' % len(trig))
        prev = a
        for name, pos in steps:
            if pos is None:
                out.append('W2: %s missing from ADC_Tasks' % name)
                break
            if not (prev <= pos < b):
                out.append('W2: %s is not inside the admission critical section, in order' % name)
                break
            prev = pos
        st = first(r'\bgIdleTrigTick\s*\[\s*i\s*\]\s*=\s*now\s*;', tasks)
        if st is None or not (a <= st < b):
            out.append('W2: gIdleTrigTick[i] = now is not inside the admission critical section')
    out += forbidden_inside(tasks, 'ADC_Tasks')

    locked = get(adc, 'ADC_IdleTriggerLocked')
    if locked is None:
        out.append('W3: ADC_IdleTriggerLocked not found')
    else:
        if not re.search(r'\bAD7609_TriggerConversionQuiet\s*\(', locked):
            out.append('W3: ADC_IdleTriggerLocked does not use AD7609_TriggerConversionQuiet')
        m = FORBIDDEN.search(locked)
        if m:
            out.append('W3: ADC_IdleTriggerLocked does `%s` (it runs with interrupts masked)'
                       % m.group(0).strip())
    quiet = get(t['ad7609'], 'AD7609_TriggerConversionQuiet')
    if quiet is None:
        out.append('W3: AD7609_TriggerConversionQuiet not found')
    elif re.search(r'\b(LOG_\w+|printf)\s*\(', quiet):
        out.append('W3: AD7609_TriggerConversionQuiet logs')

    # ---- W4: completion sequences ----
    init = body(adc, 'ADC_Init')
    for seq, owner in SEQS.items():
        incs = [m.start() for m in re.finditer(
            r'\b' + seq + r'\s*\+\+|\+\+\s*' + seq + r'\b|\b' + seq + r'\s*\+=', adc)]
        ob = body(adc, owner)
        if len(incs) != 1:
            out.append('W4: %s has %d incrementing writers, want 1' % (seq, len(incs)))
        elif not ob or not (ob[0] <= incs[0] < ob[1]):
            out.append('W4: %s is not incremented inside %s' % (seq, owner))
        for m in re.finditer(r'\b' + seq + r'\s*=(?!=)', adc):
            if not init or not (init[0] <= m.start() < init[1]):
                out.append('W4: %s assigned outside ADC_Init' % seq)

    # ---- W5: the drain ----
    drain = get(adc, 'ADC_DrainIdle')
    if drain is None:
        out.append('W5: ADC_DrainIdle not found')
    else:
        hw = first(r'\bMC12b_DrainConversions\s*\(', drain)
        br = first(r'\b(if|for|while|switch|return)\b|\?', drain)
        if hw is None or (br is not None and br < hw):
            out.append('W5: ADC_DrainIdle does not call MC12b_DrainConversions unconditionally, first')
        step = first(r'\bAdcIdle_DrainStep\s*\(', drain)
        if step is None or (hw is not None and step < hw):
            out.append('W5: ADC_DrainIdle does not wait on AdcIdle_DrainStep after the hardware drain')
        out += forbidden_inside(drain, 'ADC_DrainIdle')
    mdrain = get(t['mc12b'], 'MC12b_DrainConversions')
    if mdrain is None:
        out.append('W5: MC12b_DrainConversions not found')
    else:
        if re.search(r'\bADCCSS[12]\b', mdrain):
            out.append('W5: MC12b_DrainConversions depends on the scan list (must drain regardless)')
        if not re.search(r'\bMC12b_SuspendTriggersUntilIdle\s*\(', mdrain):
            out.append('W5: MC12b_DrainConversions does not wait for UPDRDY')

    # ---- W6/W7: where the drains sit ----
    stop = get(t['stream'], 'Streaming_Stop')
    if stop is None:
        out.append('W6: Streaming_Stop not found')
    else:
        d = [m.start() for m in re.finditer(r'\bADC_DrainIdle\s*\(', stop)]
        hwoff = first(r'\bMC12b_ConfigureHardwareTrigger\s*\(\s*false', stop)
        rf = [m.start() for m in re.finditer(r'\bRunning\s*=\s*false\b', stop)]
        if len(d) != 1:
            out.append('W6: Streaming_Stop calls ADC_DrainIdle %d times, want 1' % len(d))
        elif hwoff is None or d[0] < hwoff:
            out.append('W6: Streaming_Stop drains before reverting the hardware trigger')
        elif not rf or any(r < d[0] for r in rf):
            out.append('W6: Streaming_Stop sets Running = false before the drain')
    start = get(t['stream'], 'Streaming_Start')
    if start is None:
        out.append('W7: Streaming_Start not found')
    else:
        d = [m.start() for m in re.finditer(r'\bADC_DrainIdle\s*\(', start)]
        later = [('the LATEST invalidation', first(r'\bTimestamp\s*=\s*0\s*;', start)),
                 ('MC12b_ApplyScanList', first(r'\bMC12b_ApplyScanList\s*\(', start)),
                 ('the priming reset', first(r'\bgPrimingPending\s*=', start))]
        if len(d) != 1:
            out.append('W7: Streaming_Start calls ADC_DrainIdle %d times, want 1' % len(d))
        else:
            for name, pos in later:
                if pos is None:
                    out.append('W7: %s not found in Streaming_Start' % name)
                elif pos < d[0]:
                    out.append('W7: Streaming_Start reaches %s before the drain' % name)
    return out


def load():
    return {k: open(p).read() for k, p in FILES.items()}


LOGBLK = ('            if (d == ADC_IDLE_TRIGGER_AFTER_TIMEOUT) {\n'
          '                gIdleRearmTimeouts++;\n')
SESS = ('            bool sessionActive =\n'
        '                    gpBoardRuntimeConfig->StreamingConfig.IsEnabled ||\n'
        '                    gpBoardRuntimeConfig->StreamingConfig.Running;\n')
ENTER = '            taskENTER_CRITICAL();\n            // The tick is read INSIDE'
TICK = '            uint32_t now = (uint32_t)xTaskGetTickCount();\n'
STOP_DRAIN = ('        if (!ADC_DrainIdle()) {\n'
              '            LOG_E("Streaming: ADC did not drain before STOP (#1443)");\n'
              '        }\n')
START_DRAIN = ('        if (gpRuntimeConfigStream->IsEnabled && !ADC_DrainIdle()) {\n'
               '            LOG_E("Streaming: idle ADC work did not drain before START (#1443)");\n'
               '        }\n')
ONCE = ('                LOG_E_ONCE(LOG_ONCE_ADC_IDLE_REARM_TIMEOUT,\n'
        '                        "ADC: idle conversion not done in 50 ms; re-armed anyway (#1443)");\n'
        '            }\n')

MUTANTS = [
    # Q3: atomic admission
    ('Q3 critical section removed', 'adc', [
        (ENTER, '            // The tick is read INSIDE'),
        ('                gIdlePending[i] = fired;\n            }\n            taskEXIT_CRITICAL();\n',
         '                gIdlePending[i] = fired;\n            }\n')]),
    ('Q3 session read before the lock', 'adc', [
        (SESS, ''),
        (ENTER, SESS + ENTER)]),
    ('r3 tick read before the lock', 'adc', [
        (TICK, ''),
        ('            const uint32_t timeoutTicks =\n',
         '            uint32_t now = (uint32_t)xTaskGetTickCount();\n            const uint32_t timeoutTicks =\n')]),
    ('r3 tick stamp after the lock', 'adc', [
        ('                gIdleTrigTick[i] = now;\n', ''),
        ('            taskEXIT_CRITICAL();\n\n' + LOGBLK,
         '            taskEXIT_CRITICAL();\n            gIdleTrigTick[i] = now;\n\n' + LOGBLK)]),
    ('Q3 Running only (the r1 check)', 'adc', [
        ('gpBoardRuntimeConfig->StreamingConfig.IsEnabled ||\n'
         '                    gpBoardRuntimeConfig->StreamingConfig.Running;',
         'gpBoardRuntimeConfig->StreamingConfig.Running;')]),
    ('Q3 LOG inside the lock', 'adc', [
        ('            taskEXIT_CRITICAL();\n\n' + LOGBLK, '\n' + LOGBLK),
        (ONCE, ONCE + '            taskEXIT_CRITICAL();\n')]),
    ('Q3 logging AD7609 trigger locked', 'adc', [
        ('            AD7609TrigStatus s = AD7609_TriggerConversionQuiet();',
         '            AD7609TrigStatus s = AD7609_TriggerConversion(&m->Config.AD7609)'
         ' ? AD7609_TRIG_STARTED : AD7609_TRIG_BUSY;')]),
    ('Q3 quiet trigger logs', 'ad7609', [
        ('    if (busy) {\n        return AD7609_TRIG_BUSY;',
         '    if (busy) {\n        LOG_D("AD7609 busy");\n        return AD7609_TRIG_BUSY;')]),
    ('Q3 back to the logging trigger', 'adc', [
        ('                bool fired = ADC_IdleTriggerLocked(m, isPowered, &noCfg);',
         '                fired = ADC_TriggerConversion(m, MC12B_ADC_TYPE_ALL);')]),
    ('Q3 snapshot after the lock', 'adc', [
        ('                gIdleTrigSeq[i] = doneSeq;\n', ''),
        ('            taskEXIT_CRITICAL();\n\n' + LOGBLK,
         '            taskEXIT_CRITICAL();\n            gIdleTrigSeq[i] = doneSeq;\n\n' + LOGBLK)]),
    # the drain
    ('drain: hardware wait conditional', 'adc', [
        ('    bool ok = MC12b_DrainConversions();',
         '    bool ok = (gIdleDrainTimeouts == 0u) ? MC12b_DrainConversions() : true;')]),
    ('drain: hardware wait dropped', 'adc', [
        ('    bool ok = MC12b_DrainConversions();', '    bool ok = true;')]),
    ('drain: completion wait dropped', 'adc', [
        ('            AdcDrainStep s = AdcIdle_DrainStep(pending, doneSeq, trigSeq,\n'
         '                                               waited, boundTicks);',
         '            AdcDrainStep s = ADC_DRAIN_DONE;'
         ' (void)doneSeq; (void)trigSeq; (void)pending;')]),
    ('drain: vTaskDelay inside the lock', 'adc', [
        ('            uint32_t trigSeq = gIdleTrigSeq[i];\n            taskEXIT_CRITICAL();',
         '            uint32_t trigSeq = gIdleTrigSeq[i];\n            vTaskDelay(0);\n'
         '            taskEXIT_CRITICAL();')]),
    ('drain: ApplyScanList-style early return', 'mc12b', [
        ('    if (!ADCCON1bits.ON) {\n        return true;\n    }\n    bool idle',
         '    if (!ADCCON1bits.ON || ADCCSS1 == 0u) {\n        return true;\n    }\n    bool idle')]),
    # Q1 / Q2: where the drains sit
    ('Q1 STOP drain removed', 'stream', [(STOP_DRAIN, '')]),
    ('Q1 STOP drain after Running=false', 'stream', [
        (STOP_DRAIN + '        gpRuntimeConfigStream->Running = false;\n',
         '        gpRuntimeConfigStream->Running = false;\n' + STOP_DRAIN)]),
    ('Q2 START drain removed', 'stream', [(START_DRAIN, '')]),
    ('Q2 START drain after invalidation', 'stream', [
        (START_DRAIN, ''),
        ('                MC12b_ApplyScanList(css1, css2);\n',
         START_DRAIN + '                MC12b_ApplyScanList(css1, css2);\n')]),
    # completion sequences (kept from r1)
    ('second EOS writer', 'adc', [
        ('                gIdleTrigTick[i] = now;\n',
         '                gIdleTrigTick[i] = now;\n                gMc12bConvDoneSeq++;\n')]),
    ('EOS increment removed', 'adc', [('        gMc12bConvDoneSeq++;\n', '')]),
    ('AD7609 increment removed', 'adc', [('    gAd7609ConvDoneSeq++;\n', '')]),
]


def self_test():
    srcs = load()
    base = check(srcs)
    if base:
        print('self-test: the tree itself fails: %s' % base)
        return 1
    bad = 0
    for name, key, edits in MUTANTS:
        m = dict(srcs)
        for a, b in edits:
            if m[key].count(a) != 1:
                print('self-test: anchor for %r found %d times, want 1: %r'
                      % (name, m[key].count(a), a[:60]))
                return 1
            m[key] = m[key].replace(a, b)
        f = check(m)
        print('%-40s %s' % (name, 'caught: ' + f[0] if f else 'MISSED'))
        bad += not f
    print('self-test: %d/%d mutants caught' % (len(MUTANTS) - bad, len(MUTANTS)))
    return 1 if bad else 0


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == '--self-test':
        sys.exit(self_test())
    f = check(load())
    for x in f:
        print(x)
    sys.exit(1 if f else 0)
