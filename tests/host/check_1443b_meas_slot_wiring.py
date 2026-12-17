#!/usr/bin/env python3
"""#1443 part (b): pin where "converted" comes from and that MEAS uses it.

test_1443b_meas_slot.c proves MeasSlot_Decide maps (enabled, converted) to
ZERO / NAN / VALUE. It cannot prove the firmware feeds it the right flag, or
that both MEAS forms ask it. This checks the real sources:

  W1  BoardData_Set's `case BOARDDATA_AIN_LATEST:` sets
      `g_BoardData.AInLatestConverted[index] = 1u` in BOTH branches, each
      time AFTER the sample memcpy and BEFORE that branch's critical-section
      exit (ISR: taskEXIT_CRITICAL_FROM_ISR; task: taskEXIT_CRITICAL) -- so a
      reader that sees the flag sees a complete sample;
  W2  those are the ONLY assignments to AInLatestConverted in firmware/src
      (third_party/libraries/config excluded), and it is cleared in bulk in
      two places only: init's memset and BoardData_AInForgetConverted's
      (#1485, the power-up), the latter in a critical section;
  W3  InitializeBoardData clears it with a memset;
  W4  SCPI_ADCVoltageGet calls MeasEmitSlot exactly twice (single and
      all-channel form) and no longer reads a slot itself: no `Timestamp`,
      no `ADC_ConvertToVoltage`, no `BOARDDATA_AIN_LATEST,` lookup in it;
  W5  MeasEmitSlot decides with
      MeasSlot_Decide(enabled, BoardData_AInLatestConverted(index)) and
      emits MEAS_NAN_TEXT for MEAS_SLOT_NAN.

Comments are stripped first (check_1427's lexer, as check_1434 does) so a
check never passes on its own documentation.

    python3 check_1443b_meas_slot_wiring.py
    python3 check_1443b_meas_slot_wiring.py --self-test

Exit 0 = wired. Exit 1 = a finding, printed.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                           function_span)

FW = os.path.join(HERE, '..', '..', 'firmware', 'src')
BOARDDATA = os.path.join(FW, 'state', 'data', 'BoardData.c')
SCPIADC = os.path.join(FW, 'services', 'SCPI', 'SCPIADC.c')

FLAG_SET = re.compile(r'g_BoardData\s*\.\s*AInLatestConverted\s*\[\s*index\s*\]\s*=\s*1u?\s*;')
FLAG_WRITE = re.compile(r'(?:\b\w+\s*(?:\.|->)\s*)?AInLatestConverted\s*\[[^\]]*\]\s*(?:[-+*/|&^]?=)(?!=)')


def latest_case(code):
    """The text of BoardData_Set's `case BOARDDATA_AIN_LATEST:` up to the next
    case label. Scoped to BoardData_Set: BoardData_Get has the same label."""
    span = function_span(code, 'BoardData_Set')
    if span is None:
        return None
    code = code[span[0]:span[1]]
    m = re.search(r'case\s+BOARDDATA_AIN_LATEST\s*:', code)
    if not m:
        return None
    nxt = re.search(r'\bcase\s+BOARDDATA_\w+\s*:', code[m.end():])
    return code[m.end(): m.end() + nxt.start()] if nxt else code[m.end():]


def branch_ok(seg, enter, exit_):
    """enter ... memcpy ... FLAG_SET ... exit, in that order, in `seg`."""
    e = re.search(enter, seg)
    if not e:
        return 'no %s' % enter
    x = re.search(exit_, seg[e.end():])
    if not x:
        return 'no %s after %s' % (exit_, enter)
    body = seg[e.end(): e.end() + x.start()]
    mc = re.search(r'\bmemcpy\s*\(\s*&\s*g_BoardData\s*\.\s*AInLatest\s*\.\s*Data', body)
    fs = FLAG_SET.search(body)
    if not mc:
        return 'no sample memcpy inside the section'
    if not fs:
        return 'flag not set inside the section'
    if fs.start() < mc.start():
        return 'flag set BEFORE the sample copy'
    return None


def check(boarddata, scpiadc, others=()):
    findings = []
    bd = strip_comments(boarddata)
    sa = strip_comments(scpiadc)

    # W1
    case = latest_case(bd)
    if case is None:
        findings.append('W1: case BOARDDATA_AIN_LATEST not found in BoardData_Set')
    else:
        isr = re.search(r'if\s*\(\s*uxInterruptNesting\s*!=\s*0u?\s*\)', case)
        if not isr:
            findings.append('W1: the ISR/task split (uxInterruptNesting) is gone')
        else:
            els = re.search(r'\}\s*else\s*\{', case[isr.end():])
            isr_seg = case[isr.end(): isr.end() + (els.start() if els else len(case))]
            task_seg = case[isr.end() + els.end():] if els else ''
            r = branch_ok(isr_seg, r'taskENTER_CRITICAL_FROM_ISR\s*\(', r'taskEXIT_CRITICAL_FROM_ISR\s*\(')
            if r:
                findings.append('W1 (ISR branch): ' + r)
            r = branch_ok(task_seg, r'taskENTER_CRITICAL\s*\(\s*\)', r'taskEXIT_CRITICAL\s*\(\s*\)')
            if r:
                findings.append('W1 (task branch): ' + r)

    # W2
    writes = [('BoardData.c', m) for m in FLAG_WRITE.finditer(bd)]
    writes += [('SCPIADC.c', m) for m in FLAG_WRITE.finditer(sa)]
    for name, text in others:
        writes += [(name, m) for m in FLAG_WRITE.finditer(strip_comments(text))]
    sets = [w for w in writes if FLAG_SET.match(w[1].string, w[1].start())]
    if len(writes) != 2 or len(sets) != 2:
        findings.append('W2: AInLatestConverted has %d write(s), %d of them the '
                        'setter\'s "= 1u"; want exactly the 2 in BoardData_Set (%s)'
                        % (len(writes), len(sets), sorted({w[0] for w in writes})))

    # W2b: the bulk writes are init's memset and the power-up's
    texts = [bd, sa] + [strip_comments(x) for _, x in others]
    bulk = sum(len(re.findall(r'\b(?:memset|memcpy|memmove)\s*\([^;]*AInLatestConverted', x))
               for x in texts)
    if bulk != 2:
        findings.append('W2: %d memset/memcpy/memmove of AInLatestConverted; want the '
                        'ones in InitializeBoardData and BoardData_AInForgetConverted'
                        % bulk)
    forget = function_span(bd, 'BoardData_AInForgetConverted')
    if forget is None or not re.fullmatch(
            r'\s*\{?\s*taskENTER_CRITICAL\s*\(\s*\)\s*;\s*memset\s*\(\s*'
            r'g_BoardData\s*\.\s*AInLatestConverted\s*,\s*0\s*,\s*sizeof\s*\(\s*'
            r'g_BoardData\s*\.\s*AInLatestConverted\s*\)\s*\)\s*;\s*'
            r'taskEXIT_CRITICAL\s*\(\s*\)\s*;\s*\}?\s*', bd[forget[0]:forget[1]]):
        findings.append('W2: BoardData_AInForgetConverted must clear every mark, in a '
                        'critical section, and do nothing else')

    # W3
    init = function_span(bd, 'InitializeBoardData')
    if init is None or not re.search(r'\bmemset\s*\(\s*boardData\s*->\s*AInLatestConverted\b',
                                     bd[init[0]:init[1]]):
        findings.append('W3: InitializeBoardData does not memset AInLatestConverted')

    # W4
    get = function_span(sa, 'SCPI_ADCVoltageGet')
    if get is None:
        findings.append('W4: SCPI_ADCVoltageGet not found')
    else:
        body = sa[get[0]:get[1]]
        n = len(re.findall(r'\bMeasEmitSlot\s*\(', body))
        if n != 2:
            findings.append('W4: SCPI_ADCVoltageGet calls MeasEmitSlot %d times, want 2' % n)
        for pat, what in ((r'\bTimestamp\b', 'reads a slot Timestamp'),
                          (r'\bADC_ConvertToVoltage\s*\(', 'converts a slot itself'),
                          (r'BOARDDATA_AIN_LATEST\s*,', 'looks a slot up itself')):
            if re.search(pat, body):
                findings.append('W4: SCPI_ADCVoltageGet ' + what)

    # W5
    emit = function_span(sa, 'MeasEmitSlot')
    if emit is None:
        findings.append('W5: MeasEmitSlot not found')
    else:
        body = sa[emit[0]:emit[1]]
        if not re.search(r'MeasSlot_Decide\s*\(\s*enabled\s*,\s*BoardData_AInLatestConverted\s*\(\s*index\s*\)\s*\)', body):
            findings.append('W5: MeasEmitSlot does not decide on '
                            'MeasSlot_Decide(enabled, BoardData_AInLatestConverted(index))')
        nan = re.search(r'case\s+MEAS_SLOT_NAN\s*:(.*?)\breturn\b', body, re.S)
        if not nan or not re.search(r'SCPI_ResultCharacters\s*\(\s*context\s*,\s*MEAS_NAN_TEXT\b', nan.group(1)):
            findings.append('W5: MEAS_SLOT_NAN does not emit MEAS_NAN_TEXT')
    return findings


def other_sources():
    """Every other firmware .c file, for W2's writer census."""
    out = []
    for root, dirs, files in os.walk(FW):
        dirs[:] = [d for d in dirs if d not in ('third_party', 'libraries', 'config')]
        for f in files:
            p = os.path.join(root, f)
            if f.endswith('.c') and os.path.abspath(p) not in (os.path.abspath(BOARDDATA), os.path.abspath(SCPIADC)):
                with open(p, encoding='utf-8', errors='replace') as fh:
                    t = fh.read()
                if 'AInLatestConverted' in t:
                    out.append((os.path.relpath(p, FW), t))
    return out


# (label, file, [(old, new), ...]) -- each must make check() report.
MUTANTS = [
    ('ISR branch drops the flag', 'bd', [(
        '                           pSetValue, sizeof(AInSample));\n'
        '                    g_BoardData.AInLatestConverted[index] = 1u;\n'
        '                    taskEXIT_CRITICAL_FROM_ISR(uxSaved);',
        '                           pSetValue, sizeof(AInSample));\n'
        '                    taskEXIT_CRITICAL_FROM_ISR(uxSaved);')]),
    ('task branch sets the flag after the exit', 'bd', [(
        '                    g_BoardData.AInLatestConverted[index] = 1u;\n'
        '                    taskEXIT_CRITICAL();',
        '                    taskEXIT_CRITICAL();\n'
        '                    g_BoardData.AInLatestConverted[index] = 1u;')]),
    ('task branch sets the flag before the copy', 'bd', [(
        '                    taskENTER_CRITICAL();\n'
        '                    memcpy(&g_BoardData.AInLatest.Data[index],\n'
        '                           pSetValue, sizeof(AInSample));\n'
        '                    g_BoardData.AInLatestConverted[index] = 1u;',
        '                    taskENTER_CRITICAL();\n'
        '                    g_BoardData.AInLatestConverted[index] = 1u;\n'
        '                    memcpy(&g_BoardData.AInLatest.Data[index],\n'
        '                           pSetValue, sizeof(AInSample));')]),
    ('a second writer clears the flag', 'bd', [(
        '                g_BoardData.AInLatest.Data[ index ].Timestamp = *(uint32_t*) pSetValue;\n',
        '                g_BoardData.AInLatest.Data[ index ].Timestamp = *(uint32_t*) pSetValue;\n'
        '                g_BoardData.AInLatestConverted[index] = 0u;\n')]),
    ('init no longer clears the flag', 'bd', [(
        '    memset(boardData->AInLatestConverted, 0, sizeof (boardData->AInLatestConverted));\n', '')]),
    ('the power-up forgets only half of the marks', 'bd', [(
        '           sizeof (g_BoardData.AInLatestConverted));\n    taskEXIT_CRITICAL();',
        '           sizeof (g_BoardData.AInLatestConverted) / 2u);\n    taskEXIT_CRITICAL();')]),
    ('all-channel form back on the Timestamp gate', 'sa', [(
        '            MeasEmitSlot(context,\n'
        '                    pRuntimeAInChannels->Data[i].IsEnabled, i, precision);',
        '            AInSample *pAInLatest = BoardData_Get(BOARDDATA_AIN_LATEST, i);\n'
        '            if (!pRuntimeAInChannels->Data[i].IsEnabled || pAInLatest->Timestamp < 1) {\n'
        '                SCPI_ResultVoltage(context, 0.0, precision);\n'
        '            } else {\n'
        '                SCPI_ResultVoltage(context, ADC_ConvertToVoltage(pAInLatest), precision);\n'
        '            }')]),
    ('single form bypasses the helper', 'sa', [(
        '        MeasEmitSlot(context,\n'
        '                pRuntimeAInChannels->Data[index].IsEnabled, index, precision);',
        '        SCPI_ResultVoltage(context, ADC_ConvertToVoltage(\n'
        '                BoardData_Get(BOARDDATA_AIN_LATEST, index)), precision);')]),
    ('helper ignores the flag', 'sa', [(
        'MeasSlot_Decide(enabled, BoardData_AInLatestConverted(index))',
        'MeasSlot_Decide(enabled, true)')]),
    ('helper keys on the stamp', 'sa', [(
        'MeasSlot_Decide(enabled, BoardData_AInLatestConverted(index))',
        'MeasSlot_Decide(enabled, pAInLatest->Timestamp >= 1u)')]),
    # The anchor includes the case label: #1485 emits MEAS_NAN_TEXT a second
    # time (the 10V slot in standby), so the bare call is no longer unique.
    ('NaN case answers 0', 'sa', [(
        '            case MEAS_SLOT_NAN:\n'
        '                SCPI_ResultCharacters(context, MEAS_NAN_TEXT,\n'
        '                        sizeof (MEAS_NAN_TEXT) - 1u);',
        '            case MEAS_SLOT_NAN:\n'
        '                SCPI_ResultVoltage(context, 0.0, precision);')]),
    ('flag set outside the case (any writer)', 'other', [('', '')]),
    ('a second memset clears every flag', 'other2', [('', '')]),
]


def _norm(t):
    return t.replace('\r\n', '\n')


def self_test():
    bd0 = _norm(open(BOARDDATA, encoding='utf-8').read())
    sa0 = _norm(open(SCPIADC, encoding='utf-8').read())
    base = check(bd0, sa0)
    if base:
        print('self-test: the real tree is not clean:', base)
        return 1
    caught = 0
    for label, which, edits in MUTANTS:
        bd, sa, others = bd0, sa0, ()
        if which == 'other':
            others = (('streaming.c (mutant)',
                       'void f(size_t i) { g_BoardData.AInLatestConverted[i] = 1u; }\n'),)
        if which == 'other2':
            others = (('streaming.c (mutant)',
                       'void f(void) { memset(g_BoardData.AInLatestConverted, 0, 24); }\n'),)
        for old, new in edits:
            if which in ('other', 'other2'):
                continue
            src = bd if which == 'bd' else sa
            n = src.count(old)
            if n != 1:
                print('self-test: anchor for %r found %d times, want 1' % (label, n))
                return 1
            src = src.replace(old, new)
            if which == 'bd':
                bd = src
            else:
                sa = src
        f = check(bd, sa, others)
        if f:
            caught += 1
            print('%-45s caught: %s' % (label, f[0]))
        else:
            print('%-45s SURVIVED' % label)
    print('self-test: %d/%d mutants caught' % (caught, len(MUTANTS)))
    return 0 if caught == len(MUTANTS) else 1


def main():
    if '--self-test' in sys.argv[1:]:
        return self_test()
    f = check(_norm(open(BOARDDATA, encoding='utf-8').read()),
              _norm(open(SCPIADC, encoding='utf-8').read()), other_sources())
    for x in f:
        print(x)
    return 1 if f else 0


if __name__ == '__main__':
    sys.exit(main())
