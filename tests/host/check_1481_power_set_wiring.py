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
  P4  AWAIT and the committed POW 0 path both answer through
      SCPI_PowerDownAnswer on the wait's outcome, which answers OK for DONE
      and COMPLETING (a committed down still completing at the bound will
      happen) and pushes -200 for CANCELLED;
  P5  the wait reads powerState, the request and the flag through
      PowerSet_DownOutcome under ONE critical section (a torn read looks
      CANCELLED), loops only while COMPLETING, is bounded by
      POWER_SET_DOWN_WAIT_MS, and yields;
  P6  the flag is never written by a plain assignment (raised only in
      PowerSet_Commit, lowered only in PowerSet_PostDown), and the file never
      writes requestedPowerState directly -- every write goes through the
      gate's helpers;
  P7  the committed path (SCPI_PowerDownCommitted) has exactly one return, at
      its end, the wait; and it calls PowerSet_PostDown -- the post and the
      lowering, together -- exactly once, alone in a critical section, before
      it. So the flag comes down on every outcome (a leaked flag would refuse
      every later POW 1 until reboot), and the down is pending by one field
      or the other with no gap;
  P8  AWAIT latches the #454 auto-promote suppression from a fresh VBUS read,
      as the committed path does (audit r1: a button down latched on battery,
      then USB arrives before it completes).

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
    wait = body(text, 'static PowerSetDownOutcome SCPI_PowerAwaitDown(')
    down = body(text, 'static PowerSetDownOutcome SCPI_PowerDownCommitted(')
    answer = body(text, 'static scpi_result_t SCPI_PowerDownAnswer(')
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

    def case(src, label):
        cm = re.search(r'case ' + label + r':(.*?)(?=case [A-Z_]+:|default:)',
                       src, re.S)
        return cm.group(1) if cm else ''

    ref = case(setter, 'POWER_SET_REFUSE_PENDING')
    if 'SCPI_ERROR_EXECUTION_ERROR' not in ref or 'return SCPI_RES_ERR' \
            not in ref:
        out.append('P2: REFUSE does not push -200 and return')
    if re.search(r'param1\s*==\s*1\s*&&\s*pPowerData->powerState\s*==\s*'
                 r'POWERED_UP\b', setter) or 'PowerSet_Decide(' in setter:
        out.append('P3: the setter still decides outside PowerSet_Commit')

    aw = case(setter, 'POWER_SET_AWAIT_DOWN')
    if not re.search(r'return SCPI_PowerDownAnswer\(\s*context\s*,\s*'
                     r'SCPI_PowerAwaitDown\(pPowerData\)\s*\);', aw):
        out.append('P4: AWAIT does not answer on the wait\'s outcome')
    if not re.search(r'return SCPI_PowerDownAnswer\(\s*context\s*,\s*'
                     r'SCPI_PowerDownCommitted\(pPowerData\)\s*\);\s*\}$',
                     setter):
        out.append('P4: the committed POW 0 does not answer on its outcome')
    if answer is None:
        out.append('P4: SCPI_PowerDownAnswer not found')
    else:
        done = case(answer, 'POWER_SET_DOWN_DONE')
        comp = case(answer, 'POWER_SET_DOWN_COMPLETING')
        canc = answer[answer.find('case POWER_SET_DOWN_CANCELLED:'):]
        for lbl, arm in (('DONE', done), ('COMPLETING', comp)):
            if 'return SCPI_RES_OK;' not in arm or 'ErrorPush' in arm:
                out.append('P4: %s does not answer OK without an error' % lbl)
        if 'LOG_I(' not in comp:
            out.append('P4: COMPLETING does not log that it is completing')
        if 'case POWER_SET_DOWN_CANCELLED:' not in answer \
                or 'SCPI_ERROR_EXECUTION_ERROR' not in canc \
                or 'return SCPI_RES_ERR;' not in canc:
            out.append('P4: CANCELLED does not push -200')

    if wait is None:
        out.append('P5: SCPI_PowerAwaitDown not found')
    else:
        wm = re.search(r'taskENTER_CRITICAL\(\);(.*?)taskEXIT_CRITICAL\(\);',
                       wait, re.S)
        snap = (r'\s*const PowerSetDownOutcome outcome = PowerSet_DownOutcome'
                r'\(\s*pPowerData->powerState\s*,\s*'
                r'pPowerData->requestedPowerState\s*,\s*' + FLAG +
                r'\s*!=\s*0u\s*\);\s*')
        if not wm or not re.fullmatch(snap, wm.group(1)):
            out.append('P5: the wait does not snapshot all three fields in '
                       'one critical section')
        if not re.search(r'outcome\s*!=\s*POWER_SET_DOWN_COMPLETING\s*\|\|',
                         wait):
            out.append('P5: the wait does not stop on a non-COMPLETING '
                       'outcome')
        if 'POWER_SET_DOWN_WAIT_MS' not in wait:
            out.append('P5: the wait is not bounded by POWER_SET_DOWN_WAIT_MS')
        if 'vTaskDelay' not in wait:
            out.append('P5: the wait does not yield')

    writes = re.findall(r'\b' + FLAG + r'\s*=(?!=)', text)
    init = len(re.findall(r'static volatile uint32_t ' + FLAG + r'\s*=',
                          text))
    if len(writes) != init:
        out.append('P6: the flag is assigned directly (%d plain writes)'
                   % (len(writes) - init))
    if re.search(r'requestedPowerState\s*=(?!=)', text):
        out.append('P6: requestedPowerState is written outside the gate')

    if down is None:
        out.append('P7: SCPI_PowerDownCommitted not found')
    else:
        rets = re.findall(r'\breturn\b', down)
        if len(rets) != 1 or not re.search(
                r'return SCPI_PowerAwaitDown\(pPowerData\);\s*\}$', down):
            out.append('P7: the committed path has an exit other than its '
                       'final wait (%d returns)' % len(rets))
        pm = re.search(r'taskENTER_CRITICAL\(\);(.*?)taskEXIT_CRITICAL\(\);',
                       down, re.S)
        post = (r'\s*PowerSet_PostDown\(\s*&pPowerData->requestedPowerState'
                r'\s*,\s*&' + FLAG + r'\s*\);\s*')
        if text.count('PowerSet_PostDown(') != 1 or not pm \
                or not re.fullmatch(post, pm.group(1)):
            out.append('P7: the committed path does not post and lower once, '
                       'alone in a critical section')
    if not re.search(r'pPowerData->autoPromotedThisVbusSession\s*=\s*'
                     r'Power_IsVbusPresentFresh\(\);\s*return '
                     r'SCPI_PowerDownAnswer', aw):
        out.append('P8: AWAIT does not latch the #454 suppression')
    return out


MUTANTS = [
    ('P1', 'taskEXIT_CRITICAL();\n\n    switch (decision)',
     'taskEXIT_CRITICAL();\n    taskENTER_CRITICAL();\n    taskEXIT_CRITICAL();'
     '\n\n    switch (decision)'),
    ('P1', '    taskENTER_CRITICAL();\n    const PowerSetDecision decision',
     '    const PowerSetDecision decision'),
    ('P1', '            &sScpiPowerDownInFlight);\n    taskEXIT_CRITICAL();\n\n',
     '            &sScpiPowerDownInFlight);\n    (void)0;\n'
     '    taskEXIT_CRITICAL();\n\n'),
    ('P2', '''            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        case POWER_SET_AWAIT_DOWN:''', '''            return SCPI_RES_OK;
        case POWER_SET_AWAIT_DOWN:'''),
    ('P4', '''            return SCPI_PowerDownAnswer(context,
                                        SCPI_PowerAwaitDown(pPowerData));''',
     '''            (void)SCPI_PowerAwaitDown(pPowerData);
            return SCPI_RES_OK;'''),
    ('P4', '    return SCPI_PowerDownAnswer(context, SCPI_PowerDownCommitted('
           'pPowerData));',
     '    (void)SCPI_PowerDownCommitted(pPowerData);\n    return SCPI_RES_OK;'),
    ('P4', '''                  (unsigned)POWER_SET_DOWN_WAIT_MS);
            return SCPI_RES_OK;
        case POWER_SET_DOWN_CANCELLED:''', '''                  (unsigned)POWER_SET_DOWN_WAIT_MS);
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        case POWER_SET_DOWN_CANCELLED:'''),
    ('P4', '''                  "power-up request before it completed");
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;''', '''                  "power-up request before it completed");
            return SCPI_RES_OK;'''),
    ('P5', '''        taskENTER_CRITICAL();
        const PowerSetDownOutcome outcome''',
     '''        const PowerSetDownOutcome outcome'''),
    ('P5', 'outcome != POWER_SET_DOWN_COMPLETING ||',
     'outcome == POWER_SET_DOWN_DONE ||'),
    ('P5', '''        wifi_manager_ProcessStateNoTcpRx();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}''', '''        wifi_manager_ProcessStateNoTcpRx();
    }
}'''),
    ('P6', '''        // PowerSet_Commit posted the up-request.''',
     '''        sScpiPowerDownInFlight = 0u;'''),
    ('P6', '''        // PowerSet_Commit posted the up-request.''',
     '''        pPowerData->requestedPowerState = DO_POWER_UP;'''),
    ('P7', '''    taskENTER_CRITICAL();
    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);
    taskEXIT_CRITICAL();''', '''    if (!Power_IsVbusPresentFresh()) { return POWER_SET_DOWN_CANCELLED; }
    taskENTER_CRITICAL();
    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);
    taskEXIT_CRITICAL();'''),
    ('P7', '''    taskENTER_CRITICAL();
    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);
    taskEXIT_CRITICAL();''', '''    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);'''),
    ('P7', '''    taskENTER_CRITICAL();
    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);
    taskEXIT_CRITICAL();''', ''),
    ('P8', '''            pPowerData->autoPromotedThisVbusSession = Power_IsVbusPresentFresh();
            return SCPI_PowerDownAnswer(context,''', '''            return SCPI_PowerDownAnswer(context,'''),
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
              '(P1-P8 hold)')
    return 1 if got else 0


if __name__ == '__main__':
    sys.exit(main())
