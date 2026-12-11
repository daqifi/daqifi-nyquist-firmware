#!/usr/bin/env python3
"""#1443: pin how HAL/ADC.c wires the idle re-arm.

test_1443_adc_idle_rearm.c proves Util/AdcIdleRearm.h decides correctly and
that a caller shaped like ADC_Tasks keeps converting. It cannot see ADC.c, so
this checks the shape there (comments stripped first, so prose cannot pass):

  W1  ADC_Tasks calls AdcIdle_Decide exactly once, passing
      `StreamingConfig.Running` (the stop-window guard) and `doneSeq`;
  W2  `doneSeq` is read from the completion sequences BEFORE that call, and
      after it, in this order: the state is written AINTASK_IDLE, the
      snapshot `gIdleTrigSeq[i] = doneSeq` is stored, THEN
      ADC_TriggerConversion is called. (Snapshot after the trigger loses a
      completion that lands in between; no IDLE write leaves an unpowered
      module BUSY.)
  W3  each completion sequence has ONE incrementing writer, in its task:
      gMc12bConvDoneSeq++ only in MC12bADC_EosInterruptTask,
      gAd7609ConvDoneSeq++ only in ADC_HandleAD7609Interrupt; any other
      assignment only in ADC_Init.

Runs inside the test binary's Makefile recipe, so the behaviour test and this
pin cannot be skipped separately (the check_1427 shape).

    python3 check_1443_idle_rearm_wiring.py [ADC.c]
    python3 check_1443_idle_rearm_wiring.py --self-test

Exit 0 = wired. Exit 1 = a finding, printed.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import strip_comments  # noqa: E402

SRC = os.path.join(HERE, '..', '..', 'firmware', 'src', 'HAL', 'ADC.c')
SEQS = {'gMc12bConvDoneSeq': 'MC12bADC_EosInterruptTask',
        'gAd7609ConvDoneSeq': 'ADC_HandleAD7609Interrupt'}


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


def check(src):
    t = strip_comments(src)
    out = []
    span = body(t, 'ADC_Tasks')
    if not span:
        return ['ADC_Tasks not found']
    tasks = t[span[0]:span[1]]
    calls = [m.start() for m in re.finditer(r'\bAdcIdle_Decide\s*\(', tasks)]
    if len(calls) != 1:
        return ['W1: ADC_Tasks calls AdcIdle_Decide %d times, want 1' % len(calls)]
    c = calls[0]
    close = tasks.find(';', c)
    args = tasks[c:close]
    if not re.search(r'StreamingConfig\s*\.\s*Running', args):
        out.append('W1: AdcIdle_Decide is not passed StreamingConfig.Running')
    if not re.search(r'\bdoneSeq\b', args):
        out.append('W1: AdcIdle_Decide is not passed doneSeq')
    rd = re.search(r'\bdoneSeq\s*=[^;]*\b(gAd7609ConvDoneSeq|gMc12bConvDoneSeq)\b', tasks)
    if not rd or rd.start() > c:
        out.append('W2: doneSeq is not read from a completion sequence before AdcIdle_Decide')
    after = tasks[close:]
    idle = re.search(r'AInTaskState\s*=\s*AINTASK_IDLE\s*;', after)
    snap = re.search(r'\bgIdleTrigSeq\s*\[\s*i\s*\]\s*=\s*doneSeq\s*;', after)
    trig = list(re.finditer(r'\bADC_TriggerConversion\s*\(', after))
    if not idle:
        out.append('W2: no AINTASK_IDLE write after AdcIdle_Decide')
    if not snap:
        out.append('W2: no gIdleTrigSeq[i] = doneSeq snapshot after AdcIdle_Decide')
    if len(trig) != 1:
        out.append('W2: %d ADC_TriggerConversion calls after AdcIdle_Decide, want 1' % len(trig))
    if idle and snap and len(trig) == 1:
        if not (idle.start() < trig[0].start() and snap.start() < trig[0].start()):
            out.append('W2: IDLE write and snapshot must both precede ADC_TriggerConversion')
    for seq, owner in SEQS.items():
        incs = [m.start() for m in re.finditer(r'\b' + seq + r'\s*\+\+|\+\+\s*' + seq + r'\b|\b' + seq + r'\s*\+=', t)]
        ob = body(t, owner)
        if len(incs) != 1:
            out.append('W3: %s has %d incrementing writers, want 1' % (seq, len(incs)))
        elif not ob or not (ob[0] <= incs[0] < ob[1]):
            out.append('W3: %s is not incremented inside %s' % (seq, owner))
        init = body(t, 'ADC_Init')
        for m in re.finditer(r'\b' + seq + r'\s*=(?!=)', t):
            if not init or not (init[0] <= m.start() < init[1]):
                out.append('W3: %s assigned outside ADC_Init' % seq)
    return out


def self_test():
    src = open(SRC).read()
    assert check(src) == [], check(src)
    T = 'ADC_TriggerConversion(m, MC12B_ADC_TYPE_ALL);\n        }'
    muts = {
        'no Decide call': ('AdcIdleDecision d = AdcIdle_Decide(kind,', 'AdcIdleDecision d = (AdcIdleDecision)(kind,'),
        'Running not passed': ('gpBoardRuntimeConfig->StreamingConfig.Running,\n                    doneSeq', 'false,\n                    doneSeq'),
        'snapshot after trigger': ('            gIdleTrigSeq[i] = doneSeq;\n', ''),
        'no IDLE write': ('            gpBoardData->AInState.Data[i].AInTaskState = AINTASK_IDLE;\n', ''),
        'second EOS writer': ('            gIdleTrigTick[i] = now;\n', '            gIdleTrigTick[i] = now;\n            gMc12bConvDoneSeq++;\n'),
        'EOS increment removed': ('        gMc12bConvDoneSeq++;\n', ''),
        'AD7609 increment removed': ('    gAd7609ConvDoneSeq++;\n', ''),
        'seq read after Decide': ('            uint32_t doneSeq = (m->Type == AIn_AD7609) ?\n                    gAd7609ConvDoneSeq : gMc12bConvDoneSeq;\n', '            uint32_t doneSeq = 0;\n'),
    }
    # snapshot after trigger: also re-add it after the trigger call
    bad = 0
    for name, (a, b) in muts.items():
        if src.count(a) != 1:
            print('self-test: anchor for %r not found exactly once' % name)
            return 1
        m = src.replace(a, b)
        if name == 'snapshot after trigger':
            m = m.replace(T, 'ADC_TriggerConversion(m, MC12B_ADC_TYPE_ALL);\n            gIdleTrigSeq[i] = doneSeq;\n        }')
        f = check(m)
        print('%-26s %s' % (name, 'caught: ' + f[0] if f else 'MISSED'))
        bad += not f
    print('self-test: %d/%d mutants caught' % (len(muts) - bad, len(muts)))
    return 1 if bad else 0


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == '--self-test':
        sys.exit(self_test())
    f = check(open(sys.argv[1] if len(sys.argv) > 1 else SRC).read())
    for x in f:
        print(x)
    sys.exit(1 if f else 0)
