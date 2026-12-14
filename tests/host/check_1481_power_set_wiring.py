#!/usr/bin/env python3
"""#1481 wiring pins: SCPI_SetPowerState must ACT on PowerSet_Commit.

test_1481_power_set_gate.c proves the decision and the commit are right; it
cannot see whether the setter uses them (SCPIInterface.c does not build on the
host). This reads the real source, comments stripped:

  P1  the setter commits through PowerSet_Commit on powerState, the request
      and the in-flight flag, inside one taskENTER_CRITICAL/taskEXIT_CRITICAL
      pair holding only that call and the Power_DownCount() capture an AWAIT
      waits on (the handler runs on two tasks: a split decide-then-write lets
      two POW 0s both commit);
  P2  REFUSE pushes SCPI_ERROR_EXECUTION_ERROR and returns;
  P3  the setter no longer decides by itself: no powerState-only early
      return, no direct PowerSet_Decide call;
  P4  AWAIT and the committed POW 0 path both answer through
      SCPI_PowerDownAnswer on the wait's outcome, which answers OK for DONE
      and COMPLETING (a committed down still completing at the bound will
      happen) and pushes -200 for CANCELLED;
  P5  the wait reads the request, the flag and Power_DownCount() through
      PowerSet_DownOutcome under ONE critical section, against the capture it
      was handed; loops only while COMPLETING, is bounded by
      POWER_SET_DOWN_WAIT_MS, and yields; and pumps WiFi only when it runs on
      the WiFi task (a TCP command) -- any other caller pumping contends for
      gProcessStateMutex, whose timeout logs an error per miss;
  P6  the flag is never written by a plain assignment (raised only in
      PowerSet_Commit, lowered only in PowerSet_PostDown), and the file never
      writes requestedPowerState directly -- every write goes through the
      gate's helpers;
  P7  the committed path (SCPI_PowerDownCommitted) has exactly one return, at
      its end, the wait; and it calls PowerSet_PostDown -- the post and the
      lowering, together -- exactly once, in a critical section holding only
      it and the Power_DownCount() capture, before it. So the flag comes down
      on every outcome (a leaked flag would refuse every later POW 1 until
      reboot), the down is pending by one field or the other with no gap, and
      the capture cannot miss a Power_Down() that follows the post;
  P8  AWAIT latches the #454 auto-promote suppression from a fresh VBUS read,
      as the committed path does (audit r1: a button down latched on battery,
      then USB arrives before it completes);
  P9  neither the setter nor the committed path calls
      BoardData_Set(BOARDDATA_POWER_DATA, ...): it memcpys the stored struct
      onto itself, and a preempting Power_Down() would be written back over;
  P10 the wait logs nothing, and SCPI_PowerDownAnswer logs at most one line
      per outcome (none for DONE, one LOG_I for COMPLETING, one LOG_E for
      CANCELLED) -- a POW 0 costs the log at most that one line;
  P11 (PowerApi.c) sPowerDownCount has one writer, Power_Down(), whose LAST
      statement is one critical section holding exactly the request clear and
      the increment (either order) -- published together, so a reader that
      snapshots under its own critical section never sees the clear without
      the count (audit r3).
  P12 SCPI_PowerWaitPumpUsb pumps the USB ring (UsbCdc_PumpWrite) only when
      it runs on the USB task, and both waits call it in every step -- the
      wait for Power_Down() and the 500 ms WiFi de-init pump in the committed
      path -- so a USB+SD stream is not starved while POW 0 waits (audit r4);
  P13 (PowerApi.c) the POWERED_UP and EXT_DOWN handlers each BEGIN with one
      critical section holding exactly PowerSet_ClearIfSatisfied for the
      request that state satisfies (DO_POWER_UP, DO_POWER_UP_EXT_DOWN): a
      compare-and-clear, so a POW 0 posted meanwhile is not erased, and EXT_DOWN
      consumes a satisfied request, bounding the gate's up-over-up refusal to
      one pass (audit r4).
      And, keyed on the PREDICATE rather than the sites (audit r5): the only
      `requestedPowerState = NO_CHANGE` in PowerApi.c is Power_Down()'s, and
      every other clear is PowerSet_ClearIfSatisfied alone in one critical
      section -- so a branch that acts on a request and clears it afterwards
      (STANDBY after Power_Up, POWERED_UP's demote, EXT_DOWN's manual
      recovery) cannot erase a POW 0 posted while it worked, and a NEW
      unconditional clear anywhere in the file fails this pin.
  P14 the set side, tree-wide (audit r5): every plain store to
      requestedPowerState in firmware/src is one of the allowed writers --
      Power_Down()'s clear, the boot reboot-handoff
      (Power_ConsumeRebootRestore), the two button stores in UI.c (same task
      as the handlers, by design) and the BoardData init -- and every
      PowerSet_SetIfIdle (USB auto-power-on) is alone in one critical section,
      with its LOG_I and latch only on a successful post. A new writer of
      either kind fails a pin.

--self-test first checks the UNMUTATED source passes (the control), then runs
every pin against mutated copies, each of which must fail.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2] / 'firmware/src'
SRC = (Path(__file__).resolve().parents[2]
       / 'firmware/src/services/SCPI/SCPIInterface.c')
PAPI = (Path(__file__).resolve().parents[2]
        / 'firmware/src/HAL/Power/PowerApi.c')
COUNT = 'sPowerDownCount'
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


def problems(raw, papi_raw):
    text = strip_comments(raw)
    papi = strip_comments(papi_raw)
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
              r'\s*\);\s*downsAtDecide\s*=\s*Power_DownCount\(\);\s*')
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
                     r'SCPI_PowerAwaitDown\(\s*context\s*,\s*pPowerData'
                     r'\s*,\s*downsAtDecide\s*\)\s*\);', aw):
        out.append('P4: AWAIT does not answer on the wait\'s outcome')
    if not re.search(r'return SCPI_PowerDownAnswer\(\s*context\s*,\s*'
                     r'SCPI_PowerDownCommitted\(\s*context\s*,\s*'
                     r'pPowerData\s*\)\s*\);\s*\}$',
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
                r'\(\s*pPowerData->requestedPowerState\s*,\s*' + FLAG +
                r'\s*!=\s*0u\s*,\s*Power_DownCount\(\)\s*,\s*'
                r'downsAtCapture\s*\);\s*')
        if not wm or not re.fullmatch(snap, wm.group(1)):
            out.append('P5: the wait does not snapshot the request, the flag '
                       'and the counter in one critical section')
        if not re.search(r'outcome\s*!=\s*POWER_SET_DOWN_COMPLETING\s*\|\|',
                         wait):
            out.append('P5: the wait does not stop on a non-COMPLETING '
                       'outcome')
        if 'POWER_SET_DOWN_WAIT_MS' not in wait:
            out.append('P5: the wait is not bounded by POWER_SET_DOWN_WAIT_MS')
        if 'vTaskDelay' not in wait:
            out.append('P5: the wait does not yield')
        gate = re.search(r'const bool onWifiTask\s*=\s*\(\s*SCPI_GetInterface'
                         r'\(\s*context\s*\)\s*==\s*StreamingInterface_WiFi'
                         r'\s*\);', wait)
        pumps = re.findall(r'wifi_manager_ProcessState\w*\(', wait)
        if not gate or len(pumps) != 1 or not re.search(
                r'if\s*\(\s*onWifiTask\s*\)\s*\{\s*'
                r'wifi_manager_ProcessStateNoTcpRx\(\);\s*\}', wait):
            out.append('P5: the wait pumps WiFi from a task other than the '
                       'WiFi task')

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
                r'return SCPI_PowerAwaitDown\(\s*context\s*,\s*pPowerData'
                r'\s*,\s*downsAtPost\s*\);\s*\}$', down):
            out.append('P7: the committed path has an exit other than its '
                       'final wait (%d returns)' % len(rets))
        pm = re.search(r'taskENTER_CRITICAL\(\);(.*?)taskEXIT_CRITICAL\(\);',
                       down, re.S)
        post = (r'\s*PowerSet_PostDown\(\s*&pPowerData->requestedPowerState'
                r'\s*,\s*&' + FLAG + r'\s*\);\s*downsAtPost\s*=\s*'
                r'Power_DownCount\(\);\s*')
        if text.count('PowerSet_PostDown(') != 1 or not pm \
                or not re.fullmatch(post, pm.group(1)):
            out.append('P7: the committed path does not post, lower and '
                       'capture once, alone in a critical section')
    if not re.search(r'pPowerData->autoPromotedThisVbusSession\s*=\s*'
                     r'Power_IsVbusPresentFresh\(\);\s*return '
                     r'SCPI_PowerDownAnswer', aw):
        out.append('P8: AWAIT does not latch the #454 suppression')

    for lbl, src in (('the setter', setter), ('the committed path', down)):
        if src is not None and re.search(
                r'BoardData_Set\(\s*BOARDDATA_POWER_DATA', src):
            out.append('P9: %s copies the power struct onto itself' % lbl)

    if wait is not None and re.search(r'\bLOG_[A-Z_]+\(', wait):
        out.append('P10: the wait logs')
    if answer is not None:
        arms = {'DONE': case(answer, 'POWER_SET_DOWN_DONE'),
                'COMPLETING': case(answer, 'POWER_SET_DOWN_COMPLETING'),
                'CANCELLED': answer[answer.find(
                    'case POWER_SET_DOWN_CANCELLED:'):]}
        want = {'DONE': 0, 'COMPLETING': 1, 'CANCELLED': 1}
        for lbl, arm in arms.items():
            n = len(re.findall(r'\bLOG_[A-Z_]+\(', arm))
            if n != want[lbl]:
                out.append('P10: the %s answer logs %d lines, not %d'
                           % (lbl, n, want[lbl]))

    pd = body(papi, 'void Power_Down(void) {')
    writes = re.findall(r'(?:\b' + COUNT + r'\s*(?:\+\+|--|[-+*/|&^]?=(?!=))'
                        r'|(?:\+\+|--)\s*' + COUNT + r'\b)', papi)
    inits = len(re.findall(r'static volatile uint32_t ' + COUNT + r'\s*=',
                           papi))
    clear = r'pData->requestedPowerState\s*=\s*NO_CHANGE;'
    bump = COUNT + r'\+\+;'
    pair = (r'taskENTER_CRITICAL\(\);\s*(?:' + clear + r'\s*' + bump + r'|' +
            bump + r'\s*' + clear + r')\s*taskEXIT_CRITICAL\(\);\s*\}$')
    if pd is None or not re.search(pair, pd) or inits != 1 \
            or len(writes) != inits + 1 \
            or len(re.findall(r'requestedPowerState\s*=(?!=)', pd)) != 1:
        out.append('P11: the clear and the bump are not published together, '
                   'last, by Power_Down() alone (%d writes)'
                   % (len(writes) - inits))

    pump = body(text, 'static void SCPI_PowerWaitPumpUsb(void) {')
    call = r'SCPI_PowerWaitPumpUsb\(\);'
    if pump is None or not re.fullmatch(
            r'\{\s*if\s*\(\s*UsbCdc_CallerIsUsbTask\(\)\s*\)\s*\{\s*'
            r'UsbCdc_PumpWrite\(\);\s*\}\s*\}', pump):
        out.append('P12: SCPI_PowerWaitPumpUsb does not pump USB only on the '
                   'USB task')
    if wait is None or not re.search(
            call + r'\s*vTaskDelay\(pdMS_TO_TICKS\(5\)\);\s*\}\s*\}$',
            wait) or len(re.findall(call, wait)) != 1:
        out.append('P12: the wait for Power_Down() does not pump USB in each '
                   'step')
    if down is None or not re.search(
            r'pdMS_TO_TICKS\(500\)\)\s*\{\s*'
            r'wifi_manager_ProcessStateNoTcpRx\(\);\s*' + call +
            r'\s*vTaskDelay\(pdMS_TO_TICKS\(5\)\);\s*\}', down) \
            or len(re.findall(call, down)) != 1:
        out.append('P12: the 500 ms de-init pump does not pump USB in each '
                   'step')

    for name, req in (('Power_HandlePoweredUpState', 'DO_POWER_UP'),
                      ('Power_HandlePoweredUpExtDownState',
                       'DO_POWER_UP_EXT_DOWN')):
        h = body(papi, 'static void %s(void) {' % name)
        head = (r'\{\s*taskENTER_CRITICAL\(\);\s*PowerSet_ClearIfSatisfied'
                r'\(\s*&pData->requestedPowerState\s*,\s*' + req +
                r'\s*\);\s*taskEXIT_CRITICAL\(\);')
        plain = (r'requestedPowerState\s*==\s*' + req + r'\s*\)\s*\{\s*'
                 r'pData->requestedPowerState\s*=\s*NO_CHANGE;\s*\}')
        if h is None or not re.match(head, h) or re.search(plain, h):
            out.append('P13: %s does not begin with a one-critical-section '
                       'compare-and-clear of %s' % (name, req))

    # P13, the predicate: no unconditional NO_CHANGE clear outside Power_Down.
    pdown = body(papi, 'void Power_Down(void) {') or ''
    clears = len(re.findall(r'requestedPowerState\s*=\s*NO_CHANGE\s*;', papi))
    if clears != 1 or len(re.findall(
            r'requestedPowerState\s*=\s*NO_CHANGE\s*;', pdown)) != 1:
        out.append('P13: %d unconditional NO_CHANGE clear(s) of '
                   'requestedPowerState in PowerApi.c; only Power_Down() may '
                   'clear it unconditionally' % clears)
    cif = r'PowerSet_ClearIfSatisfied\(\s*&pData->requestedPowerState\s*,\s*\w+\s*\);'
    wrapped = r'taskENTER_CRITICAL\(\);\s*' + cif + r'\s*taskEXIT_CRITICAL\(\);'
    if len(re.findall(cif, papi)) != len(re.findall(wrapped, papi)):
        out.append('P13: a PowerSet_ClearIfSatisfied of requestedPowerState '
                   'is not alone in one critical section')
    sby = body(papi, 'static void Power_HandleStandbyState(void) {') or ''
    up = body(papi, 'static void Power_HandlePoweredUpState(void) {') or ''
    ext = body(papi, 'static void Power_HandlePoweredUpExtDownState(void) {') or ''
    def acted(h, read, req):
        m = re.search(read, h)
        return m is not None and re.search(
            r'taskENTER_CRITICAL\(\);\s*PowerSet_ClearIfSatisfied\(\s*'
            r'&pData->requestedPowerState\s*,\s*' + req +
            r'\s*\);\s*taskEXIT_CRITICAL\(\);', body(h, h[m.start():m.end()]) or '')
    if not re.search(r'const\s+POWER_STATE_REQUEST\s+upReq\s*=\s*'
                     r'pData->requestedPowerState\s*;', sby) or len(re.findall(
            r'taskENTER_CRITICAL\(\);\s*PowerSet_ClearIfSatisfied\(\s*'
            r'&pData->requestedPowerState\s*,\s*upReq\s*\);\s*'
            r'taskEXIT_CRITICAL\(\);', sby)) != 2:
        out.append('P13: the STANDBY up branch does not read the request once '
                   '(upReq) and compare-and-clear exactly it on both exits')
    if not acted(up, r'if \(pData->requestedPowerState == DO_POWER_UP_EXT_DOWN\) \{',
                 'DO_POWER_UP_EXT_DOWN'):
        out.append('P13: POWERED_UP\'s demote branch does not compare-and-clear '
                   'DO_POWER_UP_EXT_DOWN')
    if not acted(ext, r'if \(pData->requestedPowerState == DO_POWER_UP\) \{',
                 'DO_POWER_UP'):
        out.append('P13: EXT_DOWN\'s manual-recovery branch does not '
                   'compare-and-clear DO_POWER_UP')

    # P14, the set side, over the whole tree.
    out += writer_problems(papi, OTHERS if OTHERS is not None else load_others())
    sif = r'PowerSet_SetIfIdle\(\s*&pData->requestedPowerState\s*,\s*DO_POWER_UP\s*\);'
    sw = (r'taskENTER_CRITICAL\(\);\s*(\w+)\s*=\s*' + sif +
          r'\s*taskEXIT_CRITICAL\(\);\s*if\s*\(\s*\1\s*\)\s*\{\s*'
          r'LOG_I\([^;]*\);\s*pData->autoPromotedThisVbusSession\s*=\s*true;\s*\}')
    if len(re.findall(sif, papi)) != 1 or not re.search(sw, papi):
        out.append('P14: USB auto-power-on does not post through one '
                   'PowerSet_SetIfIdle alone in a critical section, logging '
                   'and latching only when it posted')
    return out


# P14's allowed plain stores: file -> function (None = file scope / init) ->
# the exact right-hand sides, each exactly once.
ALLOWED = {
    'HAL/Power/PowerApi.c': {'Power_Down': ['NO_CHANGE'],
                             'Power_ConsumeRebootRestore': ['(POWER_STATE_REQUEST)req']},
    'HAL/UI/UI.c': {None: ['DO_POWER_UP', 'DO_POWER_DOWN']},
    'state/data/BoardData.c': {None: ['NO_CHANGE']},
}
OTHERS = None


def load_others():
    """Every firmware/src .c/.h other than PowerApi.c that names the field."""
    got = {}
    for f in sorted(ROOT.rglob('*')):
        if f.suffix not in ('.c', '.h') or 'third_party' in f.parts:
            continue
        rel = f.relative_to(ROOT).as_posix()
        if rel == 'HAL/Power/PowerApi.c':
            continue
        t = f.read_text(encoding='utf-8', errors='replace')
        if 'requestedPowerState' in t:
            got[rel] = t.replace('\r\n', '\n')
    return got


def writer_problems(papi, others):
    out = []
    files = dict(others)
    files['HAL/Power/PowerApi.c'] = papi
    for rel, raw in sorted(files.items()):
        t = strip_comments(raw)
        allowed = ALLOWED.get(rel, {})
        seen = {}
        for m in re.finditer(r'\brequestedPowerState\s*=(?!=)\s*([^;]+);', t):
            rhs = re.sub(r'\s+', '', m.group(1))
            fn = None
            for name in allowed:
                if name is None:
                    continue
                b = body(t, name + '(void) {')
                if b is not None:
                    i = t.find(b)
                    if i <= m.start() < i + len(b):
                        fn = name
            ok = rhs in [re.sub(r'\s+', '', x) for x in allowed.get(fn, [])]
            if not ok:
                out.append('P14: %s stores requestedPowerState = %s outside '
                           'the gate and its helpers' % (rel, rhs))
            seen[(fn, rhs)] = seen.get((fn, rhs), 0) + 1
        for fn, rhss in allowed.items():
            for r in rhss:
                if seen.get((fn, re.sub(r'\s+', '', r)), 0) != 1:
                    out.append('P14: %s: expected exactly one allowed store %s '
                               '= %s, found %d' % (rel, fn or '(file)', r,
                               seen.get((fn, re.sub(r'\s+', '', r)), 0)))
    return out


MUTANTS = [
    ('P1', 'taskEXIT_CRITICAL();\n\n    switch (decision)',
     'taskEXIT_CRITICAL();\n    taskENTER_CRITICAL();\n    taskEXIT_CRITICAL();'
     '\n\n    switch (decision)'),
    ('P1', '    taskENTER_CRITICAL();\n    const PowerSetDecision decision',
     '    const PowerSetDecision decision'),
    ('P1', '    downsAtDecide = Power_DownCount();\n    taskEXIT_CRITICAL();',
     '    downsAtDecide = Power_DownCount();\n    (void)0;\n'
     '    taskEXIT_CRITICAL();'),
    ('P1', '    downsAtDecide = Power_DownCount();\n    taskEXIT_CRITICAL();',
     '    taskEXIT_CRITICAL();\n    downsAtDecide = Power_DownCount();'),
    ('P2', '''            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        case POWER_SET_AWAIT_DOWN:''', '''            return SCPI_RES_OK;
        case POWER_SET_AWAIT_DOWN:'''),
    ('P4', '''            return SCPI_PowerDownAnswer(context,
                    SCPI_PowerAwaitDown(context, pPowerData, downsAtDecide));''',
     '''            (void)SCPI_PowerAwaitDown(context, pPowerData, downsAtDecide);
            return SCPI_RES_OK;'''),
    ('P4', '''            return SCPI_PowerDownAnswer(context,
                    SCPI_PowerAwaitDown(context, pPowerData, downsAtDecide));''',
     '''            return SCPI_PowerDownAnswer(context,
                    SCPI_PowerAwaitDown(context, pPowerData, 0u));'''),
    ('P4', '''    return SCPI_PowerDownAnswer(context,
                                SCPI_PowerDownCommitted(context, pPowerData));''',
     '    (void)SCPI_PowerDownCommitted(context, pPowerData);\n'
     '    return SCPI_RES_OK;'),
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
    ('P5', '''        SCPI_PowerWaitPumpUsb();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}''', '''        SCPI_PowerWaitPumpUsb();
    }
}'''),
    ('P12', '    if (UsbCdc_CallerIsUsbTask()) {',
     '    if (!UsbCdc_CallerIsUsbTask()) {'),
    ('P12', '''        SCPI_PowerWaitPumpUsb();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}''', '''        vTaskDelay(pdMS_TO_TICKS(5));
    }
}'''),
    ('P12', '''            wifi_manager_ProcessStateNoTcpRx();
            SCPI_PowerWaitPumpUsb();''',
     '            wifi_manager_ProcessStateNoTcpRx();'),
    ('P5', '''        if (onWifiTask) {
            wifi_manager_ProcessStateNoTcpRx();
        }''', '''        wifi_manager_ProcessStateNoTcpRx();'''),
    ('P5', '(SCPI_GetInterface(context) == StreamingInterface_WiFi);',
     '(SCPI_GetInterface(context) != StreamingInterface_WiFi);'),
    ('P5', '                Power_DownCount(), downsAtCapture);',
     '                Power_DownCount(), Power_DownCount());'),
    ('P6', '''        // PowerSet_Commit posted the up-request.''',
     '''        sScpiPowerDownInFlight = 0u;'''),
    ('P6', '''        // PowerSet_Commit posted the up-request.''',
     '''        pPowerData->requestedPowerState = DO_POWER_UP;'''),
    ('P7', '''    taskENTER_CRITICAL();
    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);
    downsAtPost = Power_DownCount();
    taskEXIT_CRITICAL();''', '''    if (!Power_IsVbusPresentFresh()) { return POWER_SET_DOWN_CANCELLED; }
    taskENTER_CRITICAL();
    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);
    downsAtPost = Power_DownCount();
    taskEXIT_CRITICAL();'''),
    ('P7', '''    taskENTER_CRITICAL();
    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);
    downsAtPost = Power_DownCount();
    taskEXIT_CRITICAL();''', '''    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);
    downsAtPost = Power_DownCount();'''),
    ('P7', '    downsAtPost = Power_DownCount();\n    taskEXIT_CRITICAL();',
     '    taskEXIT_CRITICAL();\n    downsAtPost = Power_DownCount();'),
    ('P7', '''    taskENTER_CRITICAL();
    PowerSet_PostDown(&pPowerData->requestedPowerState,
                      &sScpiPowerDownInFlight);
    downsAtPost = Power_DownCount();
    taskEXIT_CRITICAL();''', ''),
    ('P9', '        // PowerSet_Commit posted the up-request. No BoardData_Set',
     '        BoardData_Set(BOARDDATA_POWER_DATA, 0, pPowerData);\n'
     '        // PowerSet_Commit posted the up-request. No BoardData_Set'),
    ('P9', '    return SCPI_PowerAwaitDown(context, pPowerData, downsAtPost);',
     '    BoardData_Set(BOARDDATA_POWER_DATA, 0, pPowerData);\n'
     '    return SCPI_PowerAwaitDown(context, pPowerData, downsAtPost);'),
    ('P10', '        if (onWifiTask) {',
     '        LOG_D("SYST:POW:STAT 0: waiting");\n        if (onWifiTask) {'),
    ('P10', '''                  (unsigned)POWER_SET_DOWN_WAIT_MS);
            return SCPI_RES_OK;
        case POWER_SET_DOWN_CANCELLED:''', '''                  (unsigned)POWER_SET_DOWN_WAIT_MS);
            LOG_E("SYST:POW:STAT 0: late");
            return SCPI_RES_OK;
        case POWER_SET_DOWN_CANCELLED:'''),
    ('P8', '''            pPowerData->autoPromotedThisVbusSession = Power_IsVbusPresentFresh();
            return SCPI_PowerDownAnswer(context,''', '''            return SCPI_PowerDownAnswer(context,'''),
]


PAPI_MUTANTS = [
    ('P11', '    sPowerDownCount++;\n    taskEXIT_CRITICAL();',
     '    taskEXIT_CRITICAL();'),
    ('P11', '''    taskENTER_CRITICAL();
    pData->requestedPowerState = NO_CHANGE;
    sPowerDownCount++;
    taskEXIT_CRITICAL();''', '''    pData->requestedPowerState = NO_CHANGE;
    sPowerDownCount++;'''),
    ('P11', '    sPowerDownCount++;\n    taskEXIT_CRITICAL();',
     '    taskEXIT_CRITICAL();\n    sPowerDownCount++;'),
    ('P11', '''    pData->requestedPowerState = NO_CHANGE;
    sPowerDownCount++;''', '''    pData->requestedPowerState = NO_CHANGE;
    taskEXIT_CRITICAL();
    taskENTER_CRITICAL();
    sPowerDownCount++;'''),
    ('P11', 'uint32_t Power_DownCount(void) {\n',
     'uint32_t Power_DownCount(void) {\n    sPowerDownCount += 0u;\n'),
    ('P13', '''    taskENTER_CRITICAL();
    PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP);
    taskEXIT_CRITICAL();''',
     '    PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP);'),
    ('P13', '\n    PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP);',
     '''\n    if (pData->requestedPowerState == DO_POWER_UP) {
        pData->requestedPowerState = NO_CHANGE;
    }'''),
    ('P13', '''    taskENTER_CRITICAL();
    PowerSet_ClearIfSatisfied(&pData->requestedPowerState,
                              DO_POWER_UP_EXT_DOWN);
    taskEXIT_CRITICAL();''',
     '''    PowerSet_ClearIfSatisfied(&pData->requestedPowerState,
                              DO_POWER_UP_EXT_DOWN);'''),
    ('P13', '''    PowerSet_ClearIfSatisfied(&pData->requestedPowerState,
                              DO_POWER_UP_EXT_DOWN);''',
     '''    if (pData->requestedPowerState == DO_POWER_UP_EXT_DOWN) {
        pData->requestedPowerState = NO_CHANGE;
    }'''),
    # audit r5: each in-branch clear back to the unconditional store
    ('P13', '            Power_Up(enableExtPower);\n            taskENTER_CRITICAL();\n            PowerSet_ClearIfSatisfied(&pData->requestedPowerState, upReq);\n            taskEXIT_CRITICAL();',
     '            Power_Up(enableExtPower);\n            pData->requestedPowerState = NO_CHANGE;'),
    ('P13', '            pData->shutdownNotified = false;\n            taskENTER_CRITICAL();\n            PowerSet_ClearIfSatisfied(&pData->requestedPowerState, upReq);\n            taskEXIT_CRITICAL();',
     '            pData->shutdownNotified = false;\n            pData->requestedPowerState = NO_CHANGE;'),
    ('P13', '        taskENTER_CRITICAL();\n        PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP_EXT_DOWN);\n        taskEXIT_CRITICAL();',
     '        pData->requestedPowerState = NO_CHANGE;'),
    ('P13', '\n        taskENTER_CRITICAL();\n        PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP);\n        taskEXIT_CRITICAL();',
     '\n        pData->requestedPowerState = NO_CHANGE;'),
    # ... or compare-and-clear without its critical section, or keyed wrong
    ('P13', '        taskENTER_CRITICAL();\n        PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP_EXT_DOWN);\n        taskEXIT_CRITICAL();',
     '        PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP_EXT_DOWN);'),
    ('P13', '            Power_Up(enableExtPower);\n            taskENTER_CRITICAL();\n            PowerSet_ClearIfSatisfied(&pData->requestedPowerState, upReq);',
     '            Power_Up(enableExtPower);\n            taskENTER_CRITICAL();\n            PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP);'),
    ('P13', '    const POWER_STATE_REQUEST upReq = pData->requestedPowerState;',
     '    const POWER_STATE_REQUEST upReq = DO_POWER_UP;'),
    # the set side
    ('P14', '''            bool posted;
            taskENTER_CRITICAL();
            posted = PowerSet_SetIfIdle(&pData->requestedPowerState,
                                        DO_POWER_UP);
            taskEXIT_CRITICAL();
            if (posted) {
                LOG_I("Power: auto-power-up on USB (#454)");
                pData->autoPromotedThisVbusSession = true;
            }''', '''            LOG_I("Power: auto-power-up on USB (#454)");
            pData->requestedPowerState = DO_POWER_UP;
            pData->autoPromotedThisVbusSession = true;'''),
    ('P14', '''            taskENTER_CRITICAL();
            posted = PowerSet_SetIfIdle''', '''            posted = PowerSet_SetIfIdle'''),
    ('P14', '''            if (posted) {
                LOG_I("Power: auto-power-up on USB (#454)");
                pData->autoPromotedThisVbusSession = true;
            }''', '''            LOG_I("Power: auto-power-up on USB (#454)");
            pData->autoPromotedThisVbusSession = true;'''),
    ('P14', '    pData->requestedPowerState = (POWER_STATE_REQUEST)req;',
     '    pData->requestedPowerState = (POWER_STATE_REQUEST)req;\n    pData->requestedPowerState = DO_POWER_UP;'),
]


def self_test(text, papi):
    fails = 0
    base = problems(text, papi)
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
        got = problems(text.replace(old, new, 1), papi)
        if not any(g.startswith(tag) for g in got):
            print('self-test: mutant %s SURVIVED (%s)' % (tag, got))
            fails += 1
    for tag, old, new in PAPI_MUTANTS:
        if papi.count(old) != 1:
            print('self-test: mutant %s anchor found %d times in PowerApi.c'
                  % (tag, papi.count(old)))
            fails += 1
            continue
        got = problems(text, papi.replace(old, new, 1))
        if not any(g.startswith(tag) for g in got):
            print('self-test: mutant %s SURVIVED (%s)' % (tag, got))
            fails += 1
    tree = OTHERS if OTHERS is not None else load_others()
    for label, rel, old, new in (
            ('a new writer in another file', 'HAL/UI/UI.c',
             'gpPowerData->requestedPowerState = DO_POWER_DOWN;',
             'gpPowerData->requestedPowerState = DO_POWER_DOWN;\n'
             '                    gpPowerData->requestedPowerState = DO_POWER_UP_EXT_DOWN;'),
            ('an allowed store removed', 'state/data/BoardData.c',
             'PowerData.requestedPowerState = NO_CHANGE;', 'PowerData.reserved = 0;')):
        m = dict(tree)
        if rel not in m or m[rel].count(old) != 1:
            print('self-test: tree mutant %r anchor missing' % label)
            fails += 1
            continue
        m[rel] = m[rel].replace(old, new)
        if not any(g.startswith('P14') for g in writer_problems(papi, m)):
            print('self-test: tree mutant %r SURVIVED' % label)
            fails += 1
    old_ret = text.replace(
        '    // #1481: decide and commit as ONE step',
        '    if (param1 == 1 && pPowerData->powerState == POWERED_UP) '
        '{ return SCPI_RES_OK; }\n    // #1481: decide and commit as ONE step',
        1)
    if old_ret == text or not any(g.startswith('P3') for g in
                                  problems(old_ret, papi)):
        print('self-test: mutant P3 SURVIVED or did not apply')
        fails += 1
    print('self-test: %d mutants, %d failure(s)'
          % (len(MUTANTS) + len(PAPI_MUTANTS) + 3, fails))
    return 1 if fails else 0


def main():
    global OTHERS
    OTHERS = load_others()      # one tree walk, shared by every mutant
    text = SRC.read_text(encoding='utf-8', errors='replace').replace('\r\n',
                                                                     '\n')
    papi = PAPI.read_text(encoding='utf-8', errors='replace').replace('\r\n',
                                                                      '\n')
    if '--self-test' in sys.argv[1:]:
        return self_test(text, papi)
    got = problems(text, papi)
    for g in got:
        print('check-1481: ' + g)
    if not got:
        print('check-1481: SCPI_SetPowerState commits through PowerSet_Commit '
              '(P1-P14 hold)')
    return 1 if got else 0


if __name__ == '__main__':
    sys.exit(main())
