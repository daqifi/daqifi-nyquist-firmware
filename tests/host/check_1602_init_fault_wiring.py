#!/usr/bin/env python3
"""#1602 wiring pins: the INIT case must USE the failed-init escalation.

test_881_wifi_reset.c drives the real MaybeResetWincForInitFault(), and
test_1580_update_rollback.c the real wifi_manager_UpdateNetworkSettings(). They
cannot see MainState's INIT case (wifi_manager.c does not build on the host),
which is where the escalation must be called and where a successful init must
end the episode. This reads the real source, comments stripped:

  W1  MainState's INIT case, in its not-READY branch, calls
      MaybeResetWincForInitFault() and breaks when it returns true, BEFORE the
      branch re-queues INIT. (Queueing INIT after an armed reset would race
      the DEINIT; not calling it at all is the #1602 defect.)
  W2  the same case, past that branch (an init that reached READY), ends the
      episode: WincInitFaultEpisodeEndLocked() inside one
      taskENTER_CRITICAL/taskEXIT_CRITICAL pair.
  W3  wifi_manager_Deinit() ends the episode inside its critical section
      (in DeinitCommit(), its state changes, since #945).
  W4  WincInitFaultEpisodeEndLocked() has exactly four callers (W2, W3,
      wifi_manager_UpdateNetworkSettings and the FW-update request, W18) and MaybeResetWincForInitFault()
      exactly one (W1): a new caller is a new path that needs its own review.
  W5  SYST:STR:STATS? prints WincInitFaultResets from
      wifi_manager_GetWincInitFaultResets(), and STATS:CLEar calls
      wifi_manager_ClearWincInitFaultResets().
  W6  CONnected? (SCPI_LANConnectedGet) answers INITFAULT from its DISABLED arm
      while wifi_manager_InitFaultEpisodeOpen() is true -- the reset holds WiFi
      off for the whole backoff, so without it the fault reads as "WiFi off".
      That getter returns gWincInitFaultEpisode, and nothing else in the SCPI
      layer calls it: the shared WiFi-ready gate must keep refusing DISABLED,
      or ADDRess? would answer during a reset.
  W7  the test hook's kind 3 (SYSTem:DIAGnostic:WINC:FAULT 3,<n>) fails an init
      where a real one fails: nm_drv_init_hold(), inside #if HOOK_WINC_FAULT(),
      checks hif_fault_take_init_fail() BEFORE nm_spi_init() and takes the
      same exit (ret = M2M_ERR_BUS_FAIL; goto ERR1), so nothing a real failure
      would have set up is skipped or torn down differently.
  W8  the setter accepts kind 3, with n bounded by WINC_FAULT_INIT_MAX_N (5).
  W9  the standby power-up's re-init (wifi_manager_Init, queue already made,
      via StandbyReinitAdoptAndRequest() since #1764) takes its bring-up
      request through StandbyReinitRequestLocked() inside one critical
      section, and queues INIT only on its result; the helper
      clears the deep-power-down latch when it re-arms isEnabled (fw#1605
      audit round 2: left set, a failed init after a standby was never reset).
  W10 FW_UPDATE_READY re-initialises an UNINITIALIZED descriptor (invalidating
      the object first) and waits on it under the BUSY budget: FW_UPDATE_INIT's
      Initialize() hands back a descriptor whose teardown is still pending
      after a DEINIT, and the bridge then ran with SPI closed (final gate F0).
  W11 MainState's INIT case does not start the AP/STA when WiFi was disabled
      during the init: the isEnabled test breaks out before INITIALIZED is set
      and before the firmware-version read that begins the start (F2).
  W12 CONnected?'s NO_LINK arm answers INITFAULT while an episode is open: a
      late failure's stale START reads NO_LINK through a retry window (F4).
      With W6 that makes exactly two callers of the episode getter in the SCPI
      layer, both inside SCPI_LANConnectedGet.
  W13 the failed-init escalation does not honour the deep-power-down latch;
      every other reset does. ArmHardResetForLocked() does not test it,
      ArmHardResetLocked() tests it before calling it with 2 s, and
      ArmHardResetForLocked() has exactly those two callers (F1).
  W14 MainState's INIT case re-checks isEnabled after the AP/STA start and
      queues REINIT as its last act (Codex re-gate, A).
  W15 ProcessState's deferred INIT stands down, inside its critical section,
      while a WiFi firmware update is requested or running (re-gate, B).
  W16 after its re-init, FW_UPDATE_READY waits 30 s (a full driver init) from
      the re-init, 3 s otherwise, and clears the mark when it proceeds.
  W17 the escalation stands down first in its critical section while a WiFi
      firmware update is requested or running.
  W18 the FW-update request cancels the deferred INIT and ends the episode in
      one critical section with its flag.
  W19 with WiFi disabled, a latched failure (status < UNINITIALIZED) stops
      re-queuing INIT; a BUSY init still does.

--self-test first checks the UNMUTATED source passes (the control), then runs
every pin against mutated copies, each of which must fail.
"""
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
WM = REPO / 'firmware/src/services/wifi_services/wifi_manager.c'
SI = REPO / 'firmware/src/services/SCPI/SCPIInterface.c'
SL = REPO / 'firmware/src/services/SCPI/SCPILAN.c'
ND = REPO / 'firmware/src/config/default/driver/winc/drv/driver/nmdrv.c'

ESC = 'MaybeResetWincForInitFault'
END = 'WincInitFaultEpisodeEndLocked'


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)),
                  text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def block(text, start):
    """The brace block that opens at the first '{' at or after start."""
    j = text.index('{', start)
    depth = 0
    for k in range(j, len(text)):
        if text[k] == '{':
            depth += 1
        elif text[k] == '}':
            depth -= 1
            if depth == 0:
                return j, k + 1
    return None


def body(text, signature):
    i = text.find(signature)
    if i < 0:
        return None
    span = block(text, i)
    return text[span[0]:span[1]] if span else None


def crit_holds(region, call):
    """True if some ENTER..EXIT critical pair in region contains call()."""
    for m in re.finditer(r'taskENTER_CRITICAL\(\);(.*?)taskEXIT_CRITICAL\(\);',
                         region, flags=re.S):
        if re.search(r'\b%s\(\)\s*;' % call, m.group(1)):
            return True
    return False


def problems(wm_raw, si_raw, sl_raw, nd_raw):
    wm = strip_comments(wm_raw)
    si = strip_comments(si_raw)
    sl = strip_comments(sl_raw)
    out = []

    # W7 -- the kind-3 injection site (preprocessor lines kept: they are code)
    nd = strip_comments(nd_raw)
    hold = body(nd, 'int8_t nm_drv_init_hold(void)')
    if hold is None:
        out.append('W7: nm_drv_init_hold not found')
    else:
        inj = re.search(r'#if HOOK_WINC_FAULT\(\)\s*if \(hif_fault_take_init_fail\(\)\) \{'
                        r'[^{}]*?ret = M2M_ERR_BUS_FAIL;\s*goto ERR1;\s*\}\s*#endif', hold)
        spi = hold.find('ret = nm_spi_init();')
        if inj is None:
            out.append('W7: nm_drv_init_hold has no hooked "if (hif_fault_take_init_fail()) '
                       '{ ret = M2M_ERR_BUS_FAIL; goto ERR1; }"')
        elif spi < 0 or inj.start() > spi:
            out.append('W7: the kind-3 check is not before nm_spi_init()')
        spi_err = re.search(r'ret = nm_spi_init\(\);\s*if \(M2M_SUCCESS != ret\) \{[^{}]*goto (ERR\d)', hold)
        if spi_err is None or spi_err.group(1) != 'ERR1':
            out.append('W7: nm_spi_init()\'s own failure no longer exits through ERR1, '
                       'so the hook no longer takes the same path')

    # W9 -- the standby power-up's bring-up request
    init = body(wm, 'bool wifi_manager_Init(wifi_manager_settings_t * pSettings) {')
    if init is None:
        out.append('W9: wifi_manager_Init not found')
    elif not re.search(r'if \(StandbyReinitAdoptAndRequest\(\)\) \{\s*SendEvent\(WIFI_MANAGER_EVENT_INIT\);', init) \
            or not re.search(r'taskENTER_CRITICAL\(\);[^\n]*\s*ColdInitAdoptRuntimeSettings\([^;]*\);'
                             r'\s*bringUp = StandbyReinitRequestLocked\(userEnabled\);'
                             r'\s*taskEXIT_CRITICAL\(\);\s*return bringUp;',
                             body(wm, 'static bool StandbyReinitAdoptAndRequest(void) {') or ''):
        out.append('W9: wifi_manager_Init does not request the standby bring-up through '
                   'StandbyReinitRequestLocked() in one critical section, INIT on its result')
    helper = body(wm, 'static bool StandbyReinitRequestLocked(bool userEnabled) {')
    if helper is None:
        out.append('W9: StandbyReinitRequestLocked not found')
    elif not re.search(r'->isEnabled = 1;\s*gWincDeepPowerOff = false;\s*return true;', helper):
        out.append('W9: StandbyReinitRequestLocked does not clear the deep-power-down latch '
                   'when it re-arms isEnabled')

    # W8 -- the setter's range
    setter = body(si, 'static scpi_result_t SCPI_DiagWincFaultSet(scpi_t * context)')
    if setter is None:
        out.append('W8: SCPI_DiagWincFaultSet not found')
    else:
        if not re.search(r'kind < 0 \|\| kind > 3 \|\|', setter):
            out.append('W8: the setter does not accept exactly kinds 0-3')
        if not re.search(r'\(kind == 3 && n > WINC_FAULT_INIT_MAX_N\)', setter):
            out.append('W8: kind 3 is not bounded by WINC_FAULT_INIT_MAX_N')
    if not re.search(r'#define WINC_FAULT_INIT_MAX_N 5\b', si):
        out.append('W8: WINC_FAULT_INIT_MAX_N is not 5')

    # W1/W2 -- the INIT case of MainState
    main = body(wm, 'static wifi_manager_stateMachineReturnStatus_t MainState(stateMachineInst_t * const pInstance, uint16_t event) {')
    if main is None:
        return ['MainState not found']
    ci = main.find('case WIFI_MANAGER_EVENT_INIT:')
    if ci < 0:
        return ['MainState: case WIFI_MANAGER_EVENT_INIT not found']
    nxt = re.search(r'\n\s*case WIFI_MANAGER_EVENT_\w+:', main[ci + 1:])
    case = main[ci:ci + 1 + nxt.start()] if nxt else main[ci:]
    bi = case.find('if (wincStatus != SYS_STATUS_READY) {')
    if bi < 0:
        out.append('W1: the INIT case has no "if (wincStatus != SYS_STATUS_READY)" branch')
    else:
        span = block(case, bi)
        branch = case[span[0]:span[1]]
        after = case[span[1]:]
        m = re.search(r'if\s*\(\s*%s\(\)\s*\)\s*\{\s*break;\s*\}' % ESC, branch)
        q = list(re.finditer(r'SendEvent\(WIFI_MANAGER_EVENT_INIT\);', branch))
        if m is None:
            out.append('W1: the not-READY branch does not "if (%s()) { break; }"' % ESC)
        elif not q:
            out.append('W1: the not-READY branch no longer re-queues INIT at all')
        elif m.start() > q[-1].start():
            out.append('W1: %s() is called after the branch re-queues INIT' % ESC)
        if not crit_holds(after, END):
            out.append('W2: an init that reached READY does not end the episode '
                       'inside a critical section')

    # W3 -- Deinit
    deinit = body(wm, 'static void DeinitCommit(void) {')
    if deinit is None or 'DeinitCommit();' not in (body(wm, 'bool wifi_manager_Deinit() {') or ''):
        out.append('W3: wifi_manager_Deinit / DeinitCommit not found')
    elif not crit_holds(deinit, END):
        out.append('W3: wifi_manager_Deinit does not end the episode inside its '
                   'critical section')

    # W4 -- caller census
    ends = len(re.findall(r'\b%s\(\)\s*;' % END, wm))
    escs = len(re.findall(r'\b%s\(\)' % ESC, wm))   # (void) decls do not match
    upd = body(wm, 'bool wifi_manager_UpdateNetworkSettings(wifi_manager_settings_t * pSettings) {')
    if ends != 4:
        out.append('W4: %s() has %d callers, want 4' % (END, ends))
    if upd is None or not crit_holds(upd, END):
        out.append('W4: wifi_manager_UpdateNetworkSettings does not end the '
                   'episode inside a critical section')
    if escs != 1:
        out.append('W4: %s() has %d callers, want 1' % (ESC, escs))

    # W5 -- STATS? and STATS:CLEar
    stats = body(si, 'scpi_result_t SCPI_GetStreamStats(scpi_t * context) {')
    clear = body(si, 'static scpi_result_t SCPI_ClearStreamStats(scpi_t * context) {')
    if stats is None or not re.search(
            r'"WincInitFaultResets=%lu\\r\\n",\s*\(unsigned long\)'
            r'wifi_manager_GetWincInitFaultResets\(\)', stats):
        out.append('W5: SYST:STR:STATS? does not print WincInitFaultResets')
    if clear is None or 'wifi_manager_ClearWincInitFaultResets();' not in clear:
        out.append('W5: STATS:CLEar does not clear WincInitFaultResets')

    # W6 -- CONnected? reports the fault through the backoff
    OPEN = 'wifi_manager_InitFaultEpisodeOpen'
    conn = body(sl, 'scpi_result_t SCPI_LANConnectedGet(scpi_t * context) {')
    arm = None
    if conn is not None:
        ai = conn.find('case WIFI_LINK_STATE_DISABLED:')
        if ai >= 0:
            bk = conn.find('break;', ai)
            arm = conn[ai:bk] if bk >= 0 else None
    if arm is None:
        out.append('W6: SCPI_LANConnectedGet has no DISABLED arm ending in break')
    elif not re.search(r'if\s*\(\s*%s\(\)\s*\)\s*\{\s*SCPI_ResultMnemonic\(context,\s*"INITFAULT"\);'
                       r'\s*return SCPI_RES_OK;\s*\}' % OPEN, arm):
        out.append('W6: the DISABLED arm does not answer INITFAULT while %s()' % OPEN)
    getter = body(wm, 'bool %s(void) {' % OPEN)
    if getter is None or not re.search(r'return\s+gWincInitFaultEpisode\s*;', getter):
        out.append('W6: %s() does not return gWincInitFaultEpisode' % OPEN)
    calls = (len(re.findall(r'\b%s\(\)' % OPEN, sl))
             + len(re.findall(r'\b%s\(\)' % OPEN, si)))
    inside = len(re.findall(r'\b%s\(\)' % OPEN, conn)) if conn is not None else 0
    if calls != 2 or inside != 2:
        out.append('W6: %s() has %d callers in the SCPI layer (%d in CONnected?), want 2, '
                   'both in CONnected? (the shared gate must not consult it)'
                   % (OPEN, calls, inside))

    # W12 -- CONnected?'s NO_LINK arm
    nolink = None
    if conn is not None:
        ni = conn.find('case WIFI_LINK_STATE_NO_LINK:')
        if ni >= 0:
            nr = conn.find('return SCPI_RES_OK;', ni)
            nolink = conn[ni:nr] if nr >= 0 else None
    if nolink is None or not re.search(
            r'SCPI_ResultMnemonic\(context,\s*%s\(\)\s*\?\s*"INITFAULT"\s*:\s*"NOLINK"\);' % OPEN,
            nolink):
        out.append('W12: the NO_LINK arm does not answer INITFAULT while %s()' % OPEN)

    # W10 -- FW_UPDATE_READY re-initialises a stale descriptor
    fi = wm.find('case WIFI_MANAGER_EVENT_WIFI_FW_UPDATE_READY:')
    fe = wm.find('case WIFI_MANAGER_EVENT_', fi + 10) if fi >= 0 else -1
    fwr = wm[fi:fe] if fi >= 0 and fe > fi else None
    if fwr is None or not re.search(
            r'if \(wincStatus == SYS_STATUS_UNINITIALIZED\) \{\s*'
            r'sysObj\.drvWifiWinc = SYS_MODULE_OBJ_INVALID;\s*'
            r'sysObj\.drvWifiWinc = WDRV_WINC_Initialize\(0, NULL\);\s*'
            r'wincStatus = WDRV_WINC_Status\(sysObj\.drvWifiWinc\);\s*'
            r'sFwUpdReadyReinit = true;\s*sFwUpdReadyWaiting = true;\s*'
            r'sFwUpdReadySince = xTaskGetTickCount\(\);\s*\}', fwr):
        out.append('W10: FW_UPDATE_READY does not re-initialise an UNINITIALIZED descriptor '
                   '(object invalidated first) before its wait')
    elif not re.search(r'if \(wincStatus == SYS_STATUS_BUSY \|\| wincStatus == SYS_STATUS_UNINITIALIZED\) \{',
                       fwr):
        out.append('W10: FW_UPDATE_READY does not wait on UNINITIALIZED under the BUSY budget')
    # W16 -- after a re-init, READY waits out a full driver init, from the re-init
    elif not re.search(r'pdMS_TO_TICKS\(sFwUpdReadyReinit \? 30000U : 3000U\)', fwr) \
            or not re.search(r'sFwUpdReadyWaiting = false;\s*sFwUpdReadyReinit = false;', fwr):
        out.append('W16: FW_UPDATE_READY does not wait 30 s after its re-init (3 s otherwise), '
                   'or does not clear the re-init mark when it proceeds')

    # W17 -- the escalation stands down, in its critical section, for a FW update
    esc = body(wm, 'static bool MaybeResetWincForInitFault(void) {') or ''
    if not re.search(r'taskENTER_CRITICAL\(\);\s*'
                     r'if \(GetEventFlagStatus\(gStateMachineContext\.eventFlags,\s*'
                     r'WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED\) \|\|\s*'
                     r'GetEventFlagStatus\(gStateMachineContext\.eventFlags,\s*'
                     r'WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY\)\) \{\s*\}\s*'
                     r'else if \(gWifiReinitDeadlineTick != 0\) \{', esc):
        out.append('W17: the escalation does not stand down, first in its critical section, '
                   'while a WiFi firmware update is requested or running')

    # W18 -- the request cancels a pending reset and ends the episode, atomically
    req = body(wm, 'void wifi_manager_RequestWifiFirmwareUpdate(void) {') or ''
    if not re.search(r'taskENTER_CRITICAL\(\);\s*SetEventFlag\(&gStateMachineContext\.eventFlags, '
                     r'WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED\);\s*'
                     r'gWifiReinitDeadlineTick = 0;\s*WincInitFaultEpisodeEndLocked\(\);\s*'
                     r'taskEXIT_CRITICAL\(\);', req):
        out.append('W18: the FW-update request does not cancel the deferred INIT and end the '
                   'episode in one critical section with its flag')

    # W11 -- INIT does not start a radio disabled during its init
    ii = wm.find('case WIFI_MANAGER_EVENT_INIT:')
    ie = wm.find('case WIFI_MANAGER_EVENT_', ii + 10) if ii >= 0 else -1
    initc = wm[ii:ie] if ii >= 0 and ie > ii else ''
    if not re.search(r'if \(!pInstance->pWifiSettings->isEnabled\) \{\s*LOG_I\([^;]*\);\s*break;\s*\}\s*'
                     r'SetEventFlag\(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_INITIALIZED\);\s*'
                     r'if \(m2m_wifi_get_firmware_version', initc):
        out.append('W11: the INIT case does not stop before INITIALIZED and the AP/STA start '
                   'when WiFi was disabled during the init')

    # W19 -- disabled, a latched failure stops re-queuing INIT
    if not re.search(r'if \(MaybeResetWincForInitFault\(\)\) \{\s*break;\s*\}\s*'
                     r'if \(wincStatus < SYS_STATUS_UNINITIALIZED &&\s*'
                     r'!pInstance->pWifiSettings->isEnabled\) \{\s*LOG_I\([^;]*\);\s*break;\s*\}\s*'
                     r'vTaskDelay\(pdMS_TO_TICKS\(10\)\);', initc):
        out.append('W19: a latched failure with WiFi disabled still re-queues INIT')

    # W14 -- a disable that lands during the start is acted on after it
    tail = re.search(r'if \(!pInstance->pWifiSettings->isEnabled\) \{\s*LOG_I\([^;]*\);\s*'
                     r'SendEvent\(WIFI_MANAGER_EVENT_REINIT\);\s*\}\s*break;\s*$', initc)
    last_start = max(initc.rfind('WDRV_WINC_APStart('), initc.rfind('WDRV_WINC_BSSConnect('))
    if tail is None or last_start < 0 or tail.start() < last_start:
        out.append('W14: the INIT case does not re-check isEnabled after the AP/STA start '
                   'and queue REINIT as its last act')

    # W15 -- the deferred INIT stands down while a WiFi firmware update owns the chip
    ok15 = False
    for cm in re.finditer(r'taskENTER_CRITICAL\(\);(.*?)taskEXIT_CRITICAL\(\);', wm, flags=re.S):
        if re.search(r'gWifiReinitDeadlineTick = 0;\s*'
                     r'if \(GetEventFlagStatus\(gStateMachineContext\.eventFlags,\s*'
                     r'WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED\) \|\|\s*'
                     r'GetEventFlagStatus\(gStateMachineContext\.eventFlags,\s*'
                     r'WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY\)\) \{\s*\}\s*'
                     r'else if \(gStateMachineContext\.pWifiSettings != NULL\) \{\s*'
                     r'gStateMachineContext\.pWifiSettings->isEnabled = 1;\s*doInit = true;',
                     cm.group(1)):
            ok15 = True
    if not ok15:
        out.append('W15: the deferred INIT does not stand down, inside its critical section, '
                   'while a WiFi firmware update is requested or running')

    # W13 -- the latch, on every reset but the escalation
    fl = body(wm, 'static bool ArmHardResetForLocked(uint32_t delayMs) {')
    lk = body(wm, 'static bool ArmHardResetLocked(void) {')
    if fl is None or 'gWincDeepPowerOff' in fl:
        out.append('W13: ArmHardResetForLocked() missing or tests the latch')
    if lk is None or not re.search(r'if \(gWincDeepPowerOff\) \{\s*return false;\s*\}\s*'
                                   r'return ArmHardResetForLocked\(2000U\);', lk):
        out.append('W13: ArmHardResetLocked() does not refuse on the latch before arming 2 s')
    callers = [l for l in wm.splitlines()
               if 'ArmHardResetForLocked(' in l and not l.lstrip().startswith('static bool ArmHardResetForLocked(')]
    if len(callers) != 2:
        out.append('W13: ArmHardResetForLocked() has %d callers, want 2 '
                   '(ArmHardResetLocked and the escalation)' % len(callers))
    return out


def mutants(wm, si, sl, nd):
    """(name, wm, si, sl, nd) -- each must produce at least one problem."""
    def m(name, old, new, which='wm', count=1):
        src = {'wm': wm, 'si': si, 'sl': sl, 'nd': nd}[which]
        assert src.count(old) >= 1, 'mutant %s: anchor missing' % name
        mut = src.replace(old, new, count)
        return (name, mut if which == 'wm' else wm, mut if which == 'si' else si,
                mut if which == 'sl' else sl, mut if which == 'nd' else nd)

    # read_text() translates CRLF, so both sources are LF here.
    nl = '\n'
    esc_call = ('                    if (MaybeResetWincForInitFault()) {' + nl +
                '                        break;' + nl +
                '                    }' + nl)
    requeue = ('                    SendEvent(WIFI_MANAGER_EVENT_INIT);' + nl +
               '                    break;' + nl + '                }')
    w11 = ('            if (!pInstance->pWifiSettings->isEnabled) {' + nl +
           '                LOG_I("WiFi: disabled during its init - radio not started");' + nl +
           '                break;' + nl + '            }' + nl)
    setinit = '            SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_INITIALIZED);' + nl
    assert wm.count(w11) == 1 and (w11 + setinit) in wm, 'W11 mutant anchors missing'
    late = wm.replace(esc_call, '', 1).replace(
        requeue, '                    SendEvent(WIFI_MANAGER_EVENT_INIT);' + nl +
        esc_call + '                    break;' + nl + '                }', 1)
    return [
        m('W1 escalation dropped', esc_call, ''),
        m('W1 escalation without its break', esc_call,
          esc_call.replace('break;', ';')),
        ('W1 escalation after the re-queue', late, si, sl, nd),
        m('W2 success does not end the episode',
          '                    WincInitFaultEpisodeEndLocked();' + nl +
          '                    taskEXIT_CRITICAL();' + nl +
          '                    if (wasFault) {',
          '                    taskEXIT_CRITICAL();' + nl +
          '                    if (wasFault) {'),
        m('W2 success ends it outside the critical section',
          '                    taskENTER_CRITICAL();' + nl +
          '                    wasFault = gWincInitFaultEpisode;' + nl +
          '                    WincInitFaultEpisodeEndLocked();' + nl +
          '                    taskEXIT_CRITICAL();',
          '                    taskENTER_CRITICAL();' + nl +
          '                    wasFault = gWincInitFaultEpisode;' + nl +
          '                    taskEXIT_CRITICAL();' + nl +
          '                    WincInitFaultEpisodeEndLocked();'),
        m('W3 Deinit does not end the episode',
          '    WincInitFaultEpisodeEndLocked();' + nl +
          '    // Explicit teardown', '    // Explicit teardown'),
        m('W4 a fifth caller',
          'uint32_t wifi_manager_GetWincInitFaultResets(void) {' + nl,
          'uint32_t wifi_manager_GetWincInitFaultResets(void) {' + nl +
          '    WincInitFaultEpisodeEndLocked();' + nl),
        m('W4 a second escalation caller',
          'uint32_t wifi_manager_GetWincInitFaultResets(void) {' + nl,
          'uint32_t wifi_manager_GetWincInitFaultResets(void) {' + nl +
          '    (void)MaybeResetWincForInitFault();' + nl),
        m('W5 STATS? drops the field', '"WincInitFaultResets=%lu\\r\\n"',
          '"WincInitFaultResetz=%lu\\r\\n"', 'si'),
        m('W5 STATS:CLEar drops the clear',
          '    wifi_manager_ClearWincInitFaultResets();', '', 'si'),
        m('W6 CONnected? drops the episode arm',
          '            if (wifi_manager_InitFaultEpisodeOpen()) {' + nl +
          '                SCPI_ResultMnemonic(context, "INITFAULT");' + nl +
          '                return SCPI_RES_OK;' + nl +
          '            }' + nl, '', 'sl'),
        m('W6 the arm answers the wrong mnemonic',
          'SCPI_ResultMnemonic(context, "INITFAULT");' + nl +
          '                return SCPI_RES_OK;' + nl + '            }' + nl +
          '            break;',
          'SCPI_ResultMnemonic(context, "INIT");' + nl +
          '                return SCPI_RES_OK;' + nl + '            }' + nl +
          '            break;', 'sl'),
        m('W6 the getter reports no episode',
          '    return gWincInitFaultEpisode;', '    return false;'),
        m('W6 the shared gate consults the episode',
          'scpi_result_t SCPI_LANConnectedGet(scpi_t * context) {',
          'static bool Leak(void) { return wifi_manager_InitFaultEpisodeOpen(); }' + nl +
          'scpi_result_t SCPI_LANConnectedGet(scpi_t * context) {', 'sl'),
        m('W7 the injection dropped', '    if (hif_fault_take_init_fail()) {',
          '    if (0) {', 'nd'),
        m('W7 the injection takes another exit',
          '        ret = M2M_ERR_BUS_FAIL;' + nl + '        goto ERR1;',
          '        ret = M2M_ERR_BUS_FAIL;' + nl + '        return ret;', 'nd'),
        m('W7 the injection after nm_spi_init()',
          '    /* Must do this after global reset to set SPI data packet size. */' + nl +
          '    ret = nm_spi_init();' + nl,
          '', 'nd'),
        m('W9 the request outside the lock',
          '    bringUp = StandbyReinitRequestLocked(userEnabled);' + nl + '    taskEXIT_CRITICAL();',
          '    taskEXIT_CRITICAL();' + nl + '    bringUp = StandbyReinitRequestLocked(userEnabled);'),
        m('W9 INIT whatever the result', '        if (StandbyReinitAdoptAndRequest()) {' + nl,
          '        (void)StandbyReinitAdoptAndRequest();' + nl + '        if (1) {' + nl),
        m('W9 the latch left set', '    gStateMachineContext.pWifiSettings->isEnabled = 1;' + nl +
          '    gWincDeepPowerOff = false;' + nl + '    return true;',
          '    gStateMachineContext.pWifiSettings->isEnabled = 1;' + nl + '    return true;'),
        m('W12 NO_LINK always NOLINK',
          'wifi_manager_InitFaultEpisodeOpen() ? "INITFAULT" : "NOLINK"', '"NOLINK"', 'sl'),
        m('W12 NO_LINK always INITFAULT',
          'wifi_manager_InitFaultEpisodeOpen() ? "INITFAULT" : "NOLINK"',
          'wifi_manager_InitFaultEpisodeOpen() ? "INITFAULT" : "INITFAULT"', 'sl'),
        m('W10 no re-init at FW-update entry',
          '                sysObj.drvWifiWinc = WDRV_WINC_Initialize(0, NULL);' + nl +
          '                wincStatus = WDRV_WINC_Status(sysObj.drvWifiWinc);', ''),
        m('W10 re-init without invalidating first',
          '                sysObj.drvWifiWinc = SYS_MODULE_OBJ_INVALID;' + nl, ''),
        m('W10 no wait on UNINITIALIZED',
          'if (wincStatus == SYS_STATUS_BUSY || wincStatus == SYS_STATUS_UNINITIALIZED) {',
          'if (wincStatus == SYS_STATUS_BUSY) {'),
        m('W11 the radio started anyway',
          '            if (!pInstance->pWifiSettings->isEnabled) {' + nl +
          '                LOG_I("WiFi: disabled during its init - radio not started");' + nl +
          '                break;' + nl + '            }' + nl, ''),
        ('W11 the test after INITIALIZED', wm.replace(w11, '', 1).replace(
            setinit, setinit + w11, 1), si, sl, nd),
        m('W13 the escalation honours the latch',
          '        armed = ArmHardResetForLocked(delayMs);', '        armed = ArmHardResetLocked();'),
        m('W13 the latch back in the shared arm',
          'static bool ArmHardResetForLocked(uint32_t delayMs) {' + nl + '    TickType_t deadline;' + nl,
          'static bool ArmHardResetForLocked(uint32_t delayMs) {' + nl + '    TickType_t deadline;' + nl +
          '    if (gWincDeepPowerOff) { return false; }' + nl),
        m('W13 HRESet loses the latch',
          '    if (gWincDeepPowerOff) {' + nl + '        return false;' + nl + '    }' + nl +
          '    return ArmHardResetForLocked(2000U);', '    return ArmHardResetForLocked(2000U);'),
        m('W14 no re-check after the start',
          '            if (!pInstance->pWifiSettings->isEnabled) {' + nl +
          '                LOG_I("WiFi: disabled while it started - stopping it");' + nl +
          '                SendEvent(WIFI_MANAGER_EVENT_REINIT);' + nl + '            }' + nl, ''),
        m('W14 re-check queues INIT',
          '                LOG_I("WiFi: disabled while it started - stopping it");' + nl +
          '                SendEvent(WIFI_MANAGER_EVENT_REINIT);',
          '                LOG_I("WiFi: disabled while it started - stopping it");' + nl +
          '                SendEvent(WIFI_MANAGER_EVENT_INIT);'),
        m('W15 no stand-down', 'GetEventFlagStatus(gStateMachineContext.eventFlags,' + nl +
          '                    WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED) ||', '0 &&'),
        m('W15 bridge not covered', ' ||' + nl + '                GetEventFlagStatus(gStateMachineContext.eventFlags,' + nl +
          '                    WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY)) {', ') {'),
        m('W15 stand-down still re-enables', '            } else if (gStateMachineContext.pWifiSettings != NULL) {' + nl +
          '                gStateMachineContext.pWifiSettings->isEnabled = 1;',
          '            }' + nl + '            if (gStateMachineContext.pWifiSettings != NULL) {' + nl +
          '                gStateMachineContext.pWifiSettings->isEnabled = 1;'),
        m('W16 the 3 s budget after a re-init', 'sFwUpdReadyReinit ? 30000U : 3000U', 'sFwUpdReadyReinit ? 3000U : 3000U'),
        m('W16 the clock not restarted at the re-init',
          '                sFwUpdReadyWaiting = true;' + nl + '                sFwUpdReadySince = xTaskGetTickCount();' + nl +
          '            }' + nl + '            // Same tick-deadline', '            }' + nl + '            // Same tick-deadline'),
        m('W16 the mark kept', '            sFwUpdReadyReinit = false;' + nl, ''),
        m('W17 no stand-down in the escalation',
          '    if (GetEventFlagStatus(gStateMachineContext.eventFlags,' + nl +
          '            WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED) ||', '    if (0 &&'),
        m('W17 the bridge not covered', ' ||' + nl + '        GetEventFlagStatus(gStateMachineContext.eventFlags,' + nl +
          '            WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY)) {', ') {'),
        m('W18 the request leaves the reset armed',
          '    gWifiReinitDeadlineTick = 0;' + nl + '    WincInitFaultEpisodeEndLocked();' + nl + '    taskEXIT_CRITICAL();' + nl + '}',
          '    WincInitFaultEpisodeEndLocked();' + nl + '    taskEXIT_CRITICAL();' + nl + '}'),
        m('W18 the request outside the section',
          '    taskENTER_CRITICAL();' + nl + '    SetEventFlag(&gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED);',
          '    SetEventFlag(&gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED);' + nl + '    taskENTER_CRITICAL();'),
        m('W19 the loop keeps going', '                        LOG_I("WiFi: init failed with WiFi disabled - not retrying");' + nl +
          '                        break;', '                        LOG_I("WiFi: init failed with WiFi disabled - not retrying");'),
        m('W19 stops on BUSY too', 'if (wincStatus < SYS_STATUS_UNINITIALIZED &&', 'if (wincStatus != SYS_STATUS_READY &&'),
        m('W8 kind 3 refused', 'kind < 0 || kind > 3 ||', 'kind < 0 || kind > 2 ||', 'si'),
        m('W8 kind 3 unbounded', '            || (kind == 3 && n > WINC_FAULT_INIT_MAX_N)) {',
          ') {', 'si'),
    ]


def main():
    wm = WM.read_text(encoding='utf-8')
    si = SI.read_text(encoding='utf-8')
    sl = SL.read_text(encoding='utf-8')
    nd = ND.read_text(encoding='utf-8')
    if '--self-test' in sys.argv:
        base = problems(wm, si, sl, nd)
        if base:
            print('CONTROL FAILED (unmutated source):')
            for p in base:
                print('  ' + p)
            return 1
        bad = 0
        for name, mwm, msi, msl, mnd in mutants(wm, si, sl, nd):
            if mwm == wm and msi == si and msl == sl and mnd == nd:
                print('MUTANT INERT (no change): ' + name)
                bad += 1
                continue
            if not problems(mwm, msi, msl, mnd):
                print('MUTANT SURVIVED: ' + name)
                bad += 1
        n = len(mutants(wm, si, sl, nd))
        print('self-test: control passes, %d/%d mutants killed' % (n - bad, n))
        return 1 if bad else 0
    out = problems(wm, si, sl, nd)
    for p in out:
        print('FAIL ' + p)
    if not out:
        print('check_1602_init_fault_wiring: W1-W19 OK')
    return 1 if out else 0


if __name__ == '__main__':
    sys.exit(main())
