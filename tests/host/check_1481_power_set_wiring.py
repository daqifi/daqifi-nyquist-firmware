#!/usr/bin/env python3
"""#1481 wiring pins: SCPI_SetPowerState must ACT on PowerSet_Decide.

test_1481_power_set_gate.c proves the decision is right; it cannot see whether
the setter uses it (SCPIInterface.c does not build on the host). This reads the
real source and checks, inside the setter's own body:

  P1  the decision is computed from powerState AND requestedPowerState;
  P2  REFUSE pushes SCPI_ERROR_EXECUTION_ERROR and returns before any write
      to requestedPowerState;
  P3  the old powerState-only early return is gone;
  P4  after the request is posted, POW 0 waits for STANDBY and pushes an error
      when the wait expires;
  P5  the wait helper compares powerState against STANDBY, is bounded by
      POWER_SET_DOWN_WAIT_MS, and yields (vTaskDelay).

--self-test runs every pin against mutated copies, each of which must fail.
"""
import re
import sys
from pathlib import Path

SRC = (Path(__file__).resolve().parents[2]
       / 'firmware/src/services/SCPI/SCPIInterface.c')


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


def problems(text):
    out = []
    setter = body(text, 'static scpi_result_t SCPI_SetPowerState(')
    wait = body(text, 'static bool SCPI_PowerAwaitStandby(')
    if setter is None:
        return ['SCPI_SetPowerState not found']
    if wait is None:
        out.append('P5: SCPI_PowerAwaitStandby not found')
    if not re.search(r'PowerSet_Decide\(\s*param1\s*,\s*pPowerData->powerState'
                     r'\s*,\s*pPowerData->requestedPowerState\s*\)', setter):
        out.append('P1: PowerSet_Decide not called on powerState and '
                   'requestedPowerState')
    m = re.search(r'if\s*\(\s*decision\s*==\s*POWER_SET_REFUSE_DOWN_PENDING\s*\)'
                  r'\s*\{(.*?)\n    \}', setter, re.S)
    if not m or 'SCPI_ERROR_EXECUTION_ERROR' not in m.group(1) \
            or 'return SCPI_RES_ERR' not in m.group(1):
        out.append('P2: REFUSE does not push -200 and return')
    elif setter.find('requestedPowerState =') < setter.find(m.group(0)) \
            and setter.find('requestedPowerState =') >= 0:
        out.append('P2: requestedPowerState is written before the refusal')
    if re.search(r'param1\s*==\s*1\s*&&\s*pPowerData->powerState\s*==\s*'
                 r'POWERED_UP\s*\)', setter):
        out.append('P3: the powerState-only early return is still present')
    post = setter.rfind('BoardData_Set(')
    tail = setter[post:] if post >= 0 else ''
    if not re.search(r'param1\s*==\s*0\s*&&\s*!\s*SCPI_PowerAwaitStandby\(',
                     tail) or 'SCPI_ERROR_EXECUTION_ERROR' not in tail:
        out.append('P4: POW 0 does not wait for STANDBY after posting, with '
                   'an error on expiry')
    if wait is not None:
        if not re.search(r'powerState\s*!=\s*STANDBY', wait):
            out.append('P5: the wait does not test powerState != STANDBY')
        if 'POWER_SET_DOWN_WAIT_MS' not in wait:
            out.append('P5: the wait is not bounded by POWER_SET_DOWN_WAIT_MS')
        if 'vTaskDelay' not in wait:
            out.append('P5: the wait does not yield')
    return out


def self_test(text):
    mutants = [
        ('P1', r'pPowerData->requestedPowerState\);', 'NO_CHANGE);'),
        ('P2', r'SCPI_ErrorPush\(context, SCPI_ERROR_EXECUTION_ERROR\);\s*'
               r'return SCPI_RES_ERR;\s*\}\s*if \(decision == '
               r'POWER_SET_AWAIT_DOWN\)',
         'return SCPI_RES_OK;\n    }\n    if (decision == POWER_SET_AWAIT_DOWN)'),
        ('P4', r'if \(param1 == 0 && !SCPI_PowerAwaitStandby\(pPowerData\)\)',
         'if (0)'),
        ('P5', r'pPowerData->powerState != STANDBY',
         'pPowerData->powerState == STANDBY'),
        ('P5', r'vTaskDelay\(pdMS_TO_TICKS\(5\)\);\s*\}\s*return true;',
         '}\n    return true;'),
    ]
    fails = 0
    if problems(text):
        print('self-test: the real source does not pass: %s'
              % problems(text))
        return 1
    for tag, pat, rep in mutants:
        mut, n = re.subn(pat, rep, text, count=1)
        if n != 1:
            print('self-test: mutant %s did not apply' % tag)
            fails += 1
            continue
        got = problems(mut)
        if not any(g.startswith(tag) for g in got):
            print('self-test: mutant %s SURVIVED (%s)' % (tag, got))
            fails += 1
    # P3: re-add the old early return; it must be caught.
    old = text.replace('    // #1481: no-op, refuse, wait, or apply',
                       '    if ((param1 == 1 && pPowerData->powerState == '
                       'POWERED_UP)) { return SCPI_RES_OK; }\n'
                       '    // #1481: no-op, refuse, wait, or apply', 1)
    if not any(g.startswith('P3') for g in problems(old)):
        print('self-test: mutant P3 SURVIVED')
        fails += 1
    print('self-test: %d failure(s)' % fails)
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
        print('check-1481: SCPI_SetPowerState acts on PowerSet_Decide '
              '(P1-P5 hold)')
    return 1 if got else 0


if __name__ == '__main__':
    sys.exit(main())
