#!/usr/bin/env python3
"""#945: the REINIT handler's WiFi-disable branch calls WDRV_WINC_BSSDisconnect
only on an OPEN driver handle.

WHY. Since #945 an ENAbled 0 + APPLY queues that branch whenever the applied
copy was enabled -- including after an INIT that never reached WDRV_WINC_Open,
and MainState ENTRY resets the handle to DRV_HANDLE_INVALID. On an invalid
handle BSSDisconnect returns INVALID_ARG, and the branch would arm
TEARDOWN_PENDING and LOG_E for an association that cannot exist.

WHY A SOURCE CHECK, AND ITS LIMIT. The handler is ~800 lines of
MainState that is not host-includable (Harmony, the WINC driver, FreeRTOS).
This check pins the guard's SHAPE: every BSSDisconnect inside the disable
branch sits inside an `if (DRV_HANDLE_INVALID != pInstance->wdrvHandle) {`
block, and the failure LOG_E is inside it too. It does not prove the effect;
it is weaker than a behavioural test.

r1 (review round 1 on PR #1762) adds three more pins on the same branch,
for the same reason (no host seam reaches it):
  [0] it arms the teardown window with the UNGATED ArmTeardownWindow(), never
      the gated ArmApplyTeardownDeadline(), which arms nothing for the
      ungated stop (that difference is shown behaviourally by
      test_945_inflight_connect.c);
  [3] it samples "connect in flight" (STA_STARTED set, STA_CONNECTED clear)
      BEFORE it clears STA_STARTED, and does not count REQUEST_ERROR as
      reaching the chip when a connect was in flight: TEARDOWN_PENDING stays
      set, so the next REINIT retries the disconnect;
  [1] it releases the APPLY gate (deadline first, then the flag, in one
      critical section) OUTSIDE the open-handle guard, before its break, so
      a stop that lands while an earlier APPLY holds the gate frees it --
      and only if the claim is still the one sampled at the branch entry, so
      an ENAbled 1 + APPLY that claims it mid-teardown keeps it.

  check_945_disable_guard.py WIFI_MANAGER_C   check the file
  check_945_disable_guard.py --self-test      the check rejects its mutants
"""
import sys

BRANCH_OPEN = '            if (!pInstance->pWifiSettings->isEnabled) {'
CASE = 'case WIFI_MANAGER_EVENT_REINIT:'
GUARD = 'if (DRV_HANDLE_INVALID != pInstance->wdrvHandle) {'
CALL = 'WDRV_WINC_BSSDisconnect('
LOGE = 'LOG_E("WiFi: BSS disconnect failed on disable'
ARM_UNGATED = 'ArmTeardownWindow();'
ARM_GATED = 'ArmApplyTeardownDeadline();'
SAMPLE_INFLIGHT = ('const bool staConnectWasStarted = '
                   'GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED) && '
                   '!GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);')
CLEAR_STARTED = 'ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED);'
IN_FLIGHT = ('const bool connectInFlight = staConnectWasStarted && '
             '(WDRV_WINC_STATUS_REQUEST_ERROR == discStatus);')
CLEAR_COND = 'if (reachedChip && !connectInFlight) {'
GATE_SNAP = 'const TickType_t gateAtEntry = gApplyInProgressDeadlineTick;'
RELEASE = ('taskENTER_CRITICAL(); if (gApplyInProgressDeadlineTick == gateAtEntry) { '
           'gApplyInProgressDeadlineTick = 0; gApplyInProgress = false; } taskEXIT_CRITICAL();')


def squash(text):
    """Comments dropped and whitespace runs collapsed, for multi-line pins."""
    import re
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    text = re.sub(r'//[^\n]*', ' ', text)
    return ' '.join(text.split())


def check_r1(branch, g, g_end):
    out = []
    if branch.count(ARM_UNGATED) != 1:
        out.append('[0] the disable branch calls ArmTeardownWindow() %d times, need exactly 1'
                   % branch.count(ARM_UNGATED))
    if ARM_GATED in branch:
        out.append('[0] the disable branch uses the gated ArmApplyTeardownDeadline(), '
                   'which arms nothing for the ungated stop')
    flat = squash(branch)
    if flat.count(SAMPLE_INFLIGHT) != 1:
        out.append('[3] the connect-in-flight sample (STA_STARTED && !STA_CONNECTED) is missing')
    elif flat.count(CLEAR_STARTED) != 1 or flat.index(SAMPLE_INFLIGHT) > flat.index(CLEAR_STARTED):
        out.append('[3] the connect-in-flight sample is not taken before STA_STARTED is cleared')
    guard_flat = squash(branch[g:g_end])
    if guard_flat.count(IN_FLIGHT) != 1:
        out.append('[3] connectInFlight (in flight && REQUEST_ERROR) is not computed inside the guard')
    if guard_flat.count(CLEAR_COND) != 1:
        out.append('[3] TEARDOWN_PENDING is cleared without excluding a connect in flight')
    head, tail = squash(branch[:g]), squash(branch[g_end:])
    if RELEASE in head or RELEASE in squash(branch[g:g_end]):
        out.append('[1] the gate release sits before or inside the open-handle guard')
    if head.count(GATE_SNAP) != 1:
        out.append('[1] the gate claim is not sampled at the branch entry (gateAtEntry)')
    if tail.count(RELEASE) != 1:
        out.append('[1] the APPLY gate is not released (only the claim seen at entry; '
                   'deadline, then flag, in one critical section) after the guard')
    elif tail.index(RELEASE) > tail.rfind('break;'):
        out.append('[1] the gate release is after the branch\'s break')
    return out


def block_end(text, open_brace):
    """Index just past the brace matching text[open_brace] == '{'."""
    depth = 0
    for i in range(open_brace, len(text)):
        c = text[i]
        if c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return i + 1
    return -1


def check(src):
    out = []
    text = src.replace('\r', '')
    if text.count(CASE) != 1:
        return ['the REINIT case was not found exactly once']
    case_at = text.index(CASE)
    b = text.find(BRANCH_OPEN, case_at)
    if b < 0:
        return ['the disable branch (!isEnabled) of the REINIT case was not found']
    b_end = block_end(text, b + len(BRANCH_OPEN) - 1)
    if b_end < 0:
        return ['the disable branch does not close']
    branch = text[b:b_end]
    calls = [i for i in range(len(branch)) if branch.startswith(CALL, i)]
    if not calls:
        out.append('no BSSDisconnect in the disable branch (the disconnect itself is gone)')
    if branch.count(GUARD) != 1:
        out.append('the disable branch has %d open-handle guards, need exactly 1'
                   % branch.count(GUARD))
        return out
    g = branch.index(GUARD)
    g_end = block_end(branch, g + len(GUARD) - 1)
    for c in calls:
        if not (g < c < g_end):
            out.append('a BSSDisconnect in the disable branch is outside the open-handle guard')
    le = branch.find(LOGE)
    if branch.count(LOGE) != 1:
        out.append('the disable-failure LOG_E is present %d times, need exactly 1'
                   % branch.count(LOGE))
    elif not (g < le < g_end):
        out.append('the disable-failure LOG_E is outside the open-handle guard')
    out.extend(check_r1(branch, g, g_end))
    return out


SAMPLE = '''        case WIFI_MANAGER_EVENT_REINIT:
            x();
            ArmApplyTeardownDeadline();
            if (!pInstance->pWifiSettings->isEnabled) {
                const TickType_t gateAtEntry = gApplyInProgressDeadlineTick;
                a();
                const bool staConnectWasStarted =
                        GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED) &&
                        !GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);
                ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED);
                ArmTeardownWindow();
                {
                    if (DRV_HANDLE_INVALID != pInstance->wdrvHandle) {
                        const WDRV_WINC_STATUS discStatus = WDRV_WINC_BSSDisconnect(pInstance->wdrvHandle);
                        const bool connectInFlight =
                            staConnectWasStarted &&
                            (WDRV_WINC_STATUS_REQUEST_ERROR == discStatus);
                        if (reachedChip && !connectInFlight) {
                            clear();
                        }
                        if (!ok) {
                            LOG_E("WiFi: BSS disconnect failed on disable (status=%d)", (int)discStatus);
                        }
                    }
                }
                taskENTER_CRITICAL();
                if (gApplyInProgressDeadlineTick == gateAtEntry) {
                    gApplyInProgressDeadlineTick = 0;
                    gApplyInProgress = false;
                }
                taskEXIT_CRITICAL();
                break;
            }
            y = WDRV_WINC_BSSDisconnect(h);
'''

MUTANTS = [
    ('guard removed', GUARD, '{'),
    ('guard inverted', GUARD, 'if (DRV_HANDLE_INVALID == pInstance->wdrvHandle) {'),
    ('call moved before the guard',
     '                    if (DRV_HANDLE_INVALID',
     '                    (void)WDRV_WINC_BSSDisconnect(pInstance->wdrvHandle);\n'
     '                    if (DRV_HANDLE_INVALID'),
    ('LOG_E moved out of the guard',
     '                    }\n                }\n                taskENTER_CRITICAL();',
     '                    }\n                    LOG_E("WiFi: BSS disconnect failed on disable");\n'
     '                }\n                taskENTER_CRITICAL();'),
    ('disconnect deleted',
     'WDRV_WINC_BSSDisconnect(pInstance->wdrvHandle);', '0;'),
    ('[0] gated arm in the branch',
     '                ArmTeardownWindow();', '                ArmApplyTeardownDeadline();'),
    ('[0] arm deleted', '                ArmTeardownWindow();\n', ''),
    ('[3] in-flight sample taken after STA_STARTED is cleared',
     '                ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED);\n                ArmTeardownWindow();',
     '                ArmTeardownWindow();'),
    ('[3] REQUEST_ERROR counted as reaching the chip again',
     'if (reachedChip && !connectInFlight) {', 'if (reachedChip) {'),
    ('[3] in-flight sample drops !STA_CONNECTED',
     ' &&\n                        !GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);',
     ';'),
    ('[1] gate release deleted', '                    gApplyInProgress = false;\n', ''),
    ('[1] gate release order reversed',
     '                    gApplyInProgressDeadlineTick = 0;\n                    gApplyInProgress = false;',
     '                    gApplyInProgress = false;\n                    gApplyInProgressDeadlineTick = 0;'),
    ('[1] gate released unconditionally (drops a mid-teardown claim)',
     'if (gApplyInProgressDeadlineTick == gateAtEntry) {', 'if (1) {'),
    ('[1] entry sample deleted',
     '                const TickType_t gateAtEntry = gApplyInProgressDeadlineTick;\n', ''),
    ('[1] gate release moved inside the guard',
     '                    }\n                }\n                taskENTER_CRITICAL();\n                if (gApplyInProgressDeadlineTick == gateAtEntry) {\n                    gApplyInProgressDeadlineTick = 0;\n                    gApplyInProgress = false;\n                }\n                taskEXIT_CRITICAL();',
     '                        taskENTER_CRITICAL(); if (gApplyInProgressDeadlineTick == gateAtEntry) { gApplyInProgressDeadlineTick = 0; gApplyInProgress = false; } taskEXIT_CRITICAL();\n                    }\n                }'),
]


def self_test():
    bad = 0
    errs = check(SAMPLE)
    if errs:
        print('FAIL control: the unmutated sample is rejected: %s' % errs)
        bad += 1
    for name, old, new in MUTANTS:
        if SAMPLE.count(old) != 1:
            print('FAIL mutant "%s": anchor found %d times' % (name, SAMPLE.count(old)))
            bad += 1
            continue
        if not check(SAMPLE.replace(old, new)):
            print('FAIL mutant "%s" survived' % name)
            bad += 1
    print('self-test: control + %d mutants, %d failure(s)' % (len(MUTANTS), bad))
    return 1 if bad else 0


def main(argv):
    if argv[1:] == ['--self-test']:
        return self_test()
    if len(argv) != 2:
        print(__doc__)
        return 2
    with open(argv[1], encoding='utf-8') as f:
        errs = check(f.read())
    for e in errs:
        print('check-945-disable-guard: ' + e)
    if not errs:
        print('check-945-disable-guard: OK')
    return 1 if errs else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
