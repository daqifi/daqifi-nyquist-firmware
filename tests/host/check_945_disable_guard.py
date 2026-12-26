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

  check_945_disable_guard.py WIFI_MANAGER_C   check the file
  check_945_disable_guard.py --self-test      the check rejects its mutants
"""
import sys

BRANCH_OPEN = '            if (!pInstance->pWifiSettings->isEnabled) {'
CASE = 'case WIFI_MANAGER_EVENT_REINIT:'
GUARD = 'if (DRV_HANDLE_INVALID != pInstance->wdrvHandle) {'
CALL = 'WDRV_WINC_BSSDisconnect('
LOGE = 'LOG_E("WiFi: BSS disconnect failed on disable'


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
    return out


SAMPLE = '''        case WIFI_MANAGER_EVENT_REINIT:
            x();
            if (!pInstance->pWifiSettings->isEnabled) {
                a();
                {
                    if (DRV_HANDLE_INVALID != pInstance->wdrvHandle) {
                        const WDRV_WINC_STATUS discStatus = WDRV_WINC_BSSDisconnect(pInstance->wdrvHandle);
                        if (!ok) {
                            LOG_E("WiFi: BSS disconnect failed on disable (status=%d)", (int)discStatus);
                        }
                    }
                }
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
     '                    }\n                }\n                break;',
     '                    }\n                    LOG_E("WiFi: BSS disconnect failed on disable");\n'
     '                }\n                break;'),
    ('disconnect deleted',
     'WDRV_WINC_BSSDisconnect(pInstance->wdrvHandle);', '0;'),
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
