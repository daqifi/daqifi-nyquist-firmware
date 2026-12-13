#!/usr/bin/env python3
"""#1481 wiring pins: SCPI_SetPowerState must ACT on PowerSet_Commit.

test_1481_power_set_gate.c proves the decision and the commit are right; it
cannot see whether the setter uses them (SCPIInterface.c does not build on the
host). This reads the real source, comments stripped:

  P1  the setter commits through PowerSet_Commit on powerState, the request
      and the in-flight flag, and that call is ALONE inside one
      taskENTER_CRITICAL/taskEXIT_CRITICAL pair (the handler runs on two
      tasks: a split decide-then-write lets two POW 0s both commit);
  P2  REFUSE pushes SCPI_ERROR_EXECUTION_ERROR and returns;
  P3  the setter no longer decides by itself: no powerState-only early
      return, no direct PowerSet_Decide call;
  P4  AWAIT waits for STANDBY and pushes an error when the wait expires, and
      so does the committed POW 0 path;
  P5  the wait compares powerState against STANDBY, is bounded by
      POWER_SET_DOWN_WAIT_MS, and yields;
  P6  the in-flight flag is never raised outside PowerSet_Commit, and is
      lowered exactly once in the file -- the statement right after the
      committed path returns, with nothing in between;
  P7  the committed path (SCPI_PowerDownCommitted) has exactly one return, at
      its end, and posts DO_POWER_DOWN -- so the lowering in P6 runs on every
      outcome (a leaked flag would refuse every later POW 1 until reboot).

--self-test first checks the UNMUTATED source passes (the control), then runs
every pin against mutated copies, each of which must fail.
"""
import re
import sys
from pathlib import Path

SRC = (Path(__file__).resolve().parents[2]
       / 'firmware/src/services/SCPI/SCPIInterface.c')
FLAG = 'sScpiPowerDownInFlight'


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
                return text[j:k + 1]
    return None


def problems(raw):
    text = strip_comments(raw)
    out = []
    setter = body(text, 'static scpi_result_t SCPI_SetPowerState(')
    wait = body(text, 'static bool SCPI_PowerAwaitStandby(')
    down = body(text, 'static bool SCPI_PowerDownCommitted(')
    if setter is None:
        return ['SCPI_SetPowerState not found']

    m = re.search(r'taskENTER_CRITICAL\(\);(.*?)taskEXIT_CRITICAL\(\);',
                  setter, re.S)
    commit = (r'\s*const PowerSetDecision decision = PowerSet_Commit\(\s*'
              r'param1\s*,\s*pPowerData->powerState\s*,\s*'
              r'&pPowerData->requestedPowerState\s*,\s*&' + FLAG +
              r'\s*\);\s*')
    if not m or not re.fullmatch(commit, m.group(1)) \
            or setter.count('taskENTER_CRITICAL') != 1 \
            or setter.count('taskEXIT_CRITICAL') != 1:
        out.append('P1: PowerSet_Commit is not alone inside one critical '
                   'section')

    def case(label):
        cm = re.search(r'case ' + label + r':(.*?)(?=case [A-Z_]+:|default:)',
                       setter, re.S)
        return cm.group(1) if cm else ''

    ref = case('POWER_SET_REFUSE_DOWN_PENDING')
    if 'SCPI_ERROR_EXECUTION_ERROR' not in ref or 'return SCPI_RES_ERR' \
            not in ref:
        out.append('P2: REFUSE does not push -200 and return')
    if re.search(r'param1\s*==\s*1\s*&&\s*pPowerData->powerState\s*==\s*'
                 r'POWERED_UP\b', setter) or 'PowerSet_Decide(' in setter:
        out.append('P3: the setter still decides outside PowerSet_Commit')
    aw = case('POWER_SET_AWAIT_DOWN')
    if not re.search(r'!\s*SCPI_PowerAwaitStandby\(pPowerData\)', aw) \
            or 'SCPI_ERROR_EXECUTION_ERROR' not in aw:
        out.append('P4: AWAIT does not wait with an error on expiry')
    if not re.search(r'const bool landed = SCPI_PowerDownCommitted\('
                     r'pPowerData\);\s*' + FLAG + r' = 0u;', setter):
        out.append('P6: the flag lowering is not the statement right after '
                   'the committed POW 0 path')
    lm = re.search(r'if \(!landed\) \{(.*?)\}', setter, re.S)
    if not lm or 'SCPI_ERROR_EXECUTION_ERROR' not in lm.group(1):
        out.append('P4: the committed POW 0 pushes no error on expiry')
    if wait is None:
        out.append('P5: SCPI_PowerAwaitStandby not found')
    else:
        if not re.search(r'powerState\s*!=\s*STANDBY', wait):
            out.append('P5: the wait does not test powerState != STANDBY')
        if 'POWER_SET_DOWN_WAIT_MS' not in wait:
            out.append('P5: the wait is not bounded by POWER_SET_DOWN_WAIT_MS')
        if 'vTaskDelay' not in wait:
            out.append('P5: the wait does not yield')
    # Every plain assignment to the flag, by its assigned value. The
    # definition's initialiser is a 0u write that is not a lowering.
    values = [v.strip() for v in
              re.findall(r'\b' + FLAG + r'\s*=(?!=)\s*([^;]*);', text)]
    init = len(re.findall(r'static volatile uint32_t ' + FLAG + r'\s*=',
                          text))
    raises = [v for v in values if v != '0u']
    lowers = [v for v in values if v == '0u']
    if raises or len(lowers) - init != 1:
        out.append('P6: the flag is written outside PowerSet_Commit and the '
                   'single lowering (%d raises, %d lowerings)'
                   % (len(raises), len(lowers) - init))
    if down is None:
        out.append('P7: SCPI_PowerDownCommitted not found')
    else:
        rets = re.findall(r'\breturn\b', down)
        if len(rets) != 1 or not re.search(
                r'return SCPI_PowerAwaitStandby\(pPowerData\);\s*\}$', down):
            out.append('P7: the committed path has an exit other than its '
                       'final wait (%d returns)' % len(rets))
        if 'requestedPowerState = DO_POWER_DOWN;' not in down:
            out.append('P7: the committed path does not post DO_POWER_DOWN')
    return out


MUTANTS = [
    ('P1', 'taskEXIT_CRITICAL();\n\n    switch (decision)',
     'taskEXIT_CRITICAL();\n    taskENTER_CRITICAL();\n    taskEXIT_CRITICAL();'
     '\n\n    switch (decision)'),
    ('P1', '    taskENTER_CRITICAL();\n    const PowerSetDecision decision',
     '    const PowerSetDecision decision'),
    ('P1', '            &sScpiPowerDownInFlight);\n    taskEXIT_CRITICAL();',
     '            &sScpiPowerDownInFlight);\n    (void)0;\n'
     '    taskEXIT_CRITICAL();'),
    ('P2', '''            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        case POWER_SET_AWAIT_DOWN:''', '''            return SCPI_RES_OK;
        case POWER_SET_AWAIT_DOWN:'''),
    ('P4', '            if (!SCPI_PowerAwaitStandby(pPowerData)) {',
     '            if (0) {'),
    ('P4', '''    sScpiPowerDownInFlight = 0u;
    if (!landed) {''', '''    sScpiPowerDownInFlight = 0u;
    if (0) {'''),
    ('P5', 'pPowerData->powerState != STANDBY',
     'pPowerData->powerState == STANDBY'),
    ('P6', '''    const bool landed = SCPI_PowerDownCommitted(pPowerData);
    sScpiPowerDownInFlight = 0u;''', '''    const bool landed = SCPI_PowerDownCommitted(pPowerData);
    if (landed) { return SCPI_RES_OK; }
    sScpiPowerDownInFlight = 0u;'''),
    ('P6', '''        // PowerSet_Commit posted the up-request.''',
     '''        sScpiPowerDownInFlight = 1u;'''),
    ('P6', '''    sScpiPowerDownInFlight = 0u;
    if (!landed) {''', '''    if (!landed) {'''),
    ('P7', '''    pPowerData->requestedPowerState = DO_POWER_DOWN;''',
     '''    if (!Power_IsVbusPresentFresh()) { return false; }
    pPowerData->requestedPowerState = DO_POWER_DOWN;'''),
    ('P7', '''    pPowerData->requestedPowerState = DO_POWER_DOWN;''', ''),
]


def self_test(text):
    fails = 0
    base = problems(text)
    if base:
        print('self-test: CONTROL FAILED -- the real source does not pass: %s'
              % base)
        return 1
    print('self-test: control (unmutated source) passes')
    for tag, old, new in MUTANTS:
        if text.count(old) != 1:
            print('self-test: mutant %s anchor found %d times'
                  % (tag, text.count(old)))
            fails += 1
            continue
        got = problems(text.replace(old, new, 1))
        if not any(g.startswith(tag) for g in got):
            print('self-test: mutant %s SURVIVED (%s)' % (tag, got))
            fails += 1
    old_ret = text.replace(
        '    // #1481: decide and commit as ONE step',
        '    if (param1 == 1 && pPowerData->powerState == POWERED_UP) '
        '{ return SCPI_RES_OK; }\n    // #1481: decide and commit as ONE step',
        1)
    if old_ret == text or not any(g.startswith('P3') for g in
                                  problems(old_ret)):
        print('self-test: mutant P3 SURVIVED or did not apply')
        fails += 1
    print('self-test: %d mutants, %d failure(s)' % (len(MUTANTS) + 1, fails))
    return 1 if fails else 0


def main():
    text = SRC.read_text(encoding='utf-8', errors='replace').replace('\r\n',
                                                                     '\n')
    if '--self-test' in sys.argv[1:]:
        return self_test(text)
    got = problems(text)
    for g in got:
        print('check-1481: ' + g)
    if not got:
        print('check-1481: SCPI_SetPowerState commits through PowerSet_Commit '
              '(P1-P7 hold)')
    return 1 if got else 0


if __name__ == '__main__':
    sys.exit(main())
