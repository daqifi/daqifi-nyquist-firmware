#!/usr/bin/env python3
"""#1621: pin WHERE the SD ring metrics are fed.

run_1621_ring_metrics_tests runs the two helpers verbatim but cannot see their
call sites. A review of the branch showed four wiring mutants passing every
other check: the WRITE_TO_FILE drain's note deleted (the drain gap then reads
as the whole session), the refused-add note deleted (the high-water misses the
full ring), the WriteToBuffer note moved past the mutex give, and the swap's
note deleted. This pins, in sd_card_manager.c (comments stripped):

  D  every CircularBuf_ProcessBytes(&gSDCardData.wCirbuf ...) is followed by
     sd_NoteRingDrained(true); before the next wMutex give;
  R  every CircularBuf_Reset / CircularBuf_InitExternal on wCirbuf is followed
     by sd_NoteRingDrained(false); before the next wMutex give -- except the
     boot init, the one InitExternal that is followed by the mutex's own
     creation (the stamp starts false there);
  P  sd_card_manager_WriteToBuffer calls sd_NoteRingLevel exactly twice (the
     refused add and the accepted add), each after the function's wMutex take
     and with that path's give still ahead of it (before its return);
  M  wCirbuf is changed through no CircularBuf_ call other than those above
     and AddBytes (Init, Deinit, Resize would bypass the stamp);
  S  SCPIInterface.c calls sd_card_manager_ResetRingMetrics() exactly four
     times: once in STATS:CLEar, and once in each session arm -- START,
     THRoughput and WIFI:FINd -- after that arm's PrepareStreamingBuffers
     (fw#1643 r1: THR and FINd used to keep the previous session's values).
     The reset's body (critical section only, no mutex) is re-checked by
     tools/lint/scpi_stream_gate.py's EXEMPT, since STATS:CLEar runs mid-stream.

  B  SD:BENCHmark (SCPIStorageSD.c) is not a session, so it must not move the
     last session's SD ring metrics (fw#1643): exactly one
     sd_card_manager_PauseRingMetrics() in the whole source tree under check,
     directly after the benchmark's `ownsBenchFlag = true;` claim. Nothing in
     the benchmark resumes: the SD task can still drain bench data after it
     returns (fw#1643 r4), so the file also never calls
     sd_card_manager_ResetRingMetrics (which would end the pause);
  RP sd_card_manager_ResetRingMetrics clears gSdRingPaused (a session arm or
     STATS:CLEar is what resumes recording), inside its critical section;
  SP both SD ring stores (fill high-water, drain gap) require !gSdRingPaused.

#1641's USB write-ring low-water (UsbRingMinFreeBytes), in UsbCdc.c:

  UP the shared add body UsbCdc_AddToRing calls UsbCdc_NoteRingFree exactly
     twice (refused for space, accepted), each after its wMutex take, with the
     give still ahead of it on its own path, and each directly under
     `if (measure)`;
  UW only the stream is measured (fw#1643 r2): UsbCdc_WriteToBuffer passes
     measure=false, UsbCdc_WriteStreamToBuffer passes true, and
     UsbCdc_WriteToBufferUnless (SD:GET reply chunks) notes nothing -- so a
     reply after STOP, or into the idle ring an SD:GET re-partitions to, cannot
     move a finished session's mark;
  UV streaming.c's Streaming_UsbWrite is the one caller of
     UsbCdc_WriteStreamToBuffer, and streaming.c writes the USB ring through
     nothing else (a stream write through UsbCdc_WriteToBuffer would go
     unmeasured);
  UA every CircularBuf_AddBytes on a USB wCirbuf is inside UsbCdc_AddToRing or
     UsbCdc_WriteToBufferUnless (another producer would bypass the split);
  US SCPIInterface.c calls UsbCdc_ResetRingMetrics() exactly four times, each
     right after one of the four sd_card_manager_ResetRingMetrics() calls;
  UR UsbCdc_ResetRingMetrics takes no mutex (it runs mid-stream; the gate's
     forbidden classes do not cover UsbCdc_, so this pin does);
  UE UsbCdc_AddToRing reads gUsbRingEpoch inside its wMutex take, before its
     first free-space reading, and every note passes that ringEpoch (a reading
     from before a reset must not be stored after it);
  UL UsbRingMinFreeBytes is the LAST line SCPI_GetStreamStats prints, so no
     existing line moved.

Usage: check_1621_ring_wiring.py [--self-test]
"""
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
MGR = HERE / '../../firmware/src/services/sd_card_services/sd_card_manager.c'
SCPI = HERE / '../../firmware/src/services/SCPI/SCPIInterface.c'
USB = HERE / '../../firmware/src/services/UsbCdc/UsbCdc.c'
STRM = HERE / '../../firmware/src/services/streaming.c'
BENCH = HERE / '../../firmware/src/services/SCPI/SCPIStorageSD.c'
BENCH_SIG = 'scpi_result_t SCPI_StorageSDBenchmark(scpi_t'
ADD_SIG = 'static size_t UsbCdc_AddToRing('
USB_TAKE = 'xSemaphoreTake(client->wMutex'
USB_GIVE = 'xSemaphoreGive(client->wMutex)'

CLEAR_FN = 'scpi_result_t SCPI_ClearStreamStats(scpi_t'
ARM_FNS = ('scpi_result_t SCPI_StartStreamingClaimed(',
           'scpi_result_t SCPI_RunThroughputBenchClaimed(',
           'scpi_result_t SCPI_WifiFindRateClaimed(')
GIVE = 'xSemaphoreGive(gSDCardData.wMutex)'
TAKE = 'SD_TakeMutexDebug(gSDCardData.wMutex'
BOOT = 'gSDCardData.wMutex = xSemaphoreCreateMutex();'


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)),
                  text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def body(text, signature):
    i = text.find(signature)
    if i < 0:
        return None
    j = text.find('{', i)
    depth = 0
    for k in range(j, len(text)):
        depth += {'{': 1, '}': -1}.get(text[k], 0)
        if depth == 0:
            return text[j:k + 1]
    return None


def followed_before_give(text, start, note):
    give = text.find(GIVE, start)
    seg = text[start:give if give >= 0 else len(text)]
    return note in seg


def _inside_lock(fn, at, take, give):
    ret = fn.find('return', at)
    return fn.rfind(take, 0, at) >= 0 and give in fn[at:ret if ret >= 0 else None]


def check_usb(usb, s, strm=None):
    errs = []
    u = strip_comments(usb)
    spans = []
    for sig, want, tag in ((ADD_SIG, 2, 'UP'),
                           ('size_t UsbCdc_WriteToBufferUnless(', 0, 'UW')):
        fn = body(u, sig)
        if fn is None:
            errs.append(f'{tag}: {sig.split("(")[0]} not found')
            continue
        start = u.find(fn)
        spans.append((start, start + len(fn)))
        notes = [x.start() for x in re.finditer(r'UsbCdc_NoteRingFree\(', fn)]
        if len(notes) != want:
            errs.append(f'{tag}: {sig.split("(")[0]} calls UsbCdc_NoteRingFree '
                        f'{len(notes)} time(s), expected {want}')
        for at in notes:
            if not _inside_lock(fn, at, USB_TAKE, USB_GIVE):
                errs.append(f'{tag}: a UsbCdc_NoteRingFree call is not inside '
                            f'the wMutex take/give')
            if not re.search(r'if\s*\(\s*measure\s*\)\s*\{\s*$', fn[:at]):
                errs.append(f'{tag}: a UsbCdc_NoteRingFree call is not directly '
                            f'under `if (measure)`')
    for sig, flag in (('size_t UsbCdc_WriteToBuffer(UsbCdcData_t', 'false'),
                      ('size_t UsbCdc_WriteStreamToBuffer(', 'true')):
        fn = body(u, sig)
        name = sig.split('(')[0].split()[-1]
        calls = re.findall(r'UsbCdc_AddToRing\(([^;]*)\);', fn or '')
        if fn is None or len(calls) != 1 or \
                not re.search(r',\s*' + flag + r'\s*$', calls[0]):
            errs.append(f'UW: {name} must make exactly one UsbCdc_AddToRing call '
                        f'with measure={flag}')
    if strm is not None:
        t = strip_comments(strm)
        uw = body(t, 'static size_t Streaming_UsbWrite(')
        if t.count('UsbCdc_WriteStreamToBuffer(') != 1 or uw is None \
                or 'UsbCdc_WriteStreamToBuffer(' not in uw:
            errs.append('UV: streaming.c must call UsbCdc_WriteStreamToBuffer '
                        'exactly once, from Streaming_UsbWrite')
        if re.search(r'UsbCdc_WriteToBuffer(Unless)?\(', t):
            errs.append('UV: streaming.c writes the USB ring through '
                        'UsbCdc_WriteToBuffer, which is not measured')
    adds = [x.start() for x in re.finditer(
        r'CircularBuf_AddBytes\(\s*&(?:client->|gRunTimeUsbSttings\.)wCirbuf', u)]
    if not adds:
        errs.append('UA: no CircularBuf_AddBytes on the USB ring found')
    for at in adds:
        if not any(a <= at < z for a, z in spans):
            line = u.count('\n', 0, at) + 1
            errs.append(f'UA: the AddBytes at UsbCdc.c line {line} is outside '
                        f'UsbCdc_AddToRing and UsbCdc_WriteToBufferUnless')
    sd_resets = [x.end() for x in re.finditer(
        r'sd_card_manager_ResetRingMetrics\(\);', s)]
    usb_resets = [x.start() for x in re.finditer(r'UsbCdc_ResetRingMetrics\(\);', s)]
    if len(usb_resets) != 4:
        errs.append(f'US: SCPIInterface.c calls UsbCdc_ResetRingMetrics() '
                    f'{len(usb_resets)} time(s), expected 4 (STATS:CLEar, START, THR, FINd)')
    rfn = body(u, 'void UsbCdc_ResetRingMetrics(')
    if rfn is None:
        errs.append('UR: UsbCdc_ResetRingMetrics not found')
    elif 'xSemaphoreTake' in rfn or 'wMutex' in rfn:
        errs.append('UR: UsbCdc_ResetRingMetrics takes the wMutex; STATS:CLEar '
                    'runs it mid-stream, where it must not block')
    for sig in (ADD_SIG,):
        fn = body(u, sig)
        if fn is None:
            continue
        name = sig.split('(')[0].split()[-1]
        take = fn.find(USB_TAKE)
        ep = fn.find('= gUsbRingEpoch;')
        free = fn.find('CircularBuf_NumBytesFree(')
        if not (0 <= take < ep and (free < 0 or ep < free)):
            errs.append(f'UE: {name} does not read gUsbRingEpoch after its take '
                        f'and before its first free-space reading')
        for x in re.finditer(r'UsbCdc_NoteRingFree\(([^;]*)\);', fn):
            if not re.search(r',\s*ringEpoch\s*$', x.group(1)):
                errs.append(f'UE: a UsbCdc_NoteRingFree call in {name} does not '
                            f'pass ringEpoch')
    for at in usb_resets:
        if not any(0 <= at - e and s[e:at].strip() == '' for e in sd_resets):
            line = s.count('\n', 0, at) + 1
            errs.append(f'US: the UsbCdc_ResetRingMetrics() at line {line} does '
                        f'not directly follow an SD ring reset')
    stats = body(s, 'scpi_result_t SCPI_GetStreamStats(scpi_t')
    if stats is None:
        errs.append('UL: SCPI_GetStreamStats not found')
    else:
        prints = re.findall(r'scpi_printf\(\s*context\s*,\s*"([A-Za-z0-9_]+)=', stats)
        if not prints or prints[-1] != 'UsbRingMinFreeBytes':
            errs.append(f'UL: the last STR:STATS? line is '
                        f'{prints[-1] if prints else None}, expected UsbRingMinFreeBytes')
        if prints.count('UsbRingMinFreeBytes') != 1:
            errs.append('UL: UsbRingMinFreeBytes is printed '
                        f'{prints.count("UsbRingMinFreeBytes")} time(s), expected 1')
    return errs


def check_bench(mgr, bench):
    errs = []
    m, b = strip_comments(mgr), strip_comments(bench)
    # The DEFINITIONS (ending in `{`): the bare names also match the forward
    # declarations, and body() would then read the next function.
    for sig, cond in (('static void sd_NoteRingLevel(uint32_t used, uint32_t size) {',
                       'ringFillMaxBytes'),
                      ('static void sd_NoteRingDrained(bool record) {',
                       'ringDrainWaitMaxMs')):
        fn = body(m, sig) or ''
        # The guard of the STORE: the last `if (...) {` before the assignment
        # (the unlocked `if (x > max)` pre-check ahead of it needs neither).
        at = fn.find('gSdWriteMetrics.' + cond + ' =')
        guards = re.findall(r'if\s*\(([^{]*)\)\s*\{', fn[:at]) if at >= 0 else []
        g = guards[-1] if guards else ''
        if not ('!gSdRingPaused' in g and 'epoch == gSdRingEpoch' in g):
            errs.append(f'SP: a {cond} store in {sig.split("(")[0].split()[-1]} '
                        f'does not require the epoch and !gSdRingPaused')
    fn = body(b, BENCH_SIG)
    if fn is None:
        return errs + ['B: SCPI_StorageSDBenchmark not found']
    calls = r'sd_card_manager_PauseRingMetrics\s*\('
    on = [x.start() for x in re.finditer(r'sd_card_manager_PauseRingMetrics\(\s*\);', fn)]
    if len(on) != 1 or len(re.findall(calls, b)) != 1 or \
            not re.search(r'ownsBenchFlag\s*=\s*true;\s*$', fn[:on[0]]):
        errs.append('B: SCPIStorageSD.c must call sd_card_manager_PauseRingMetrics() '
                    'exactly once, directly after the benchmark\'s ownsBenchFlag = '
                    'true claim, and nowhere else (nothing in the bench resumes)')
    if re.search(r'sd_card_manager_ResetRingMetrics\s*\(', b):
        errs.append('B: SCPIStorageSD.c must not call sd_card_manager_ResetRingMetrics: '
                    'it ends the benchmark\'s pause while the SD task may still be '
                    'draining bench data (fw#1643 r4)')
    rs = body(m, 'void sd_card_manager_ResetRingMetrics(void) {') or ''
    enter, leave = rs.find('taskENTER_CRITICAL();'), rs.find('taskEXIT_CRITICAL();')
    clr = rs.find('gSdRingPaused = false;')
    if not (0 <= enter < clr < leave):
        errs.append('RP: sd_card_manager_ResetRingMetrics must clear gSdRingPaused '
                    'inside its critical section')
    ps = body(m, 'void sd_card_manager_PauseRingMetrics(void) {') or ''
    if 'gSdRingPaused = true;' not in ps or 'gSdRingEpoch++;' not in ps:
        errs.append('RP: sd_card_manager_PauseRingMetrics must set gSdRingPaused '
                    'and bump the epoch')
    return errs


def check(mgr, scpi, usb=None, strm=None, bench=None):
    errs = []
    m, s = strip_comments(mgr), strip_comments(scpi)
    drains = [x.start() for x in re.finditer(
        r'CircularBuf_ProcessBytes\(\s*&gSDCardData\.wCirbuf', m)]
    if not drains:
        errs.append('D: no CircularBuf_ProcessBytes on wCirbuf found')
    for at in drains:
        if not followed_before_give(m, at, 'sd_NoteRingDrained(true);'):
            line = m.count('\n', 0, at) + 1
            errs.append(f'D: the drain at line {line} is not followed by '
                        f'sd_NoteRingDrained(true) before the mutex give')
    resets = [x for x in re.finditer(
        r'CircularBuf_(Reset|InitExternal)\(\s*&gSDCardData\.wCirbuf', m)]
    boot = 0
    for x in resets:
        nxt = m.find(';', m.find(';', x.start()) + 1)
        tail = m[m.find(';', x.start()) + 1:nxt + 1].strip()
        if x.group(1) == 'InitExternal' and tail == BOOT:
            boot += 1
            continue
        if not followed_before_give(m, x.start(), 'sd_NoteRingDrained(false);'):
            line = m.count('\n', 0, x.start()) + 1
            errs.append(f'R: the {x.group(1)} at line {line} is not followed by '
                        f'sd_NoteRingDrained(false) before the mutex give')
    if boot != 1:
        errs.append(f'R: expected exactly one boot InitExternal (followed by '
                    f'the mutex creation), found {boot}')
    if len(resets) - boot < 1:
        errs.append('R: no Reset/InitExternal on wCirbuf besides the boot init')
    wtb = body(m, 'size_t sd_card_manager_WriteToBuffer(')
    if wtb is None:
        errs.append('P: sd_card_manager_WriteToBuffer not found')
    else:
        notes = [x.start() for x in re.finditer(r'sd_NoteRingLevel\(', wtb)]
        if len(notes) != 2:
            errs.append(f'P: WriteToBuffer calls sd_NoteRingLevel {len(notes)} '
                        f'time(s), expected 2 (refused add, accepted add)')
        for at in notes:
            # Inside the mutex: taken before it, and the give still ahead of
            # it on its own path (before the next return).
            ret = wtb.find('return', at)
            if wtb.rfind(TAKE, 0, at) < 0 or GIVE not in wtb[at:ret if ret >= 0 else None]:
                errs.append('P: a WriteToBuffer sd_NoteRingLevel call is not '
                            'inside the wMutex take/give')
    other = sorted(set(re.findall(
        r'(CircularBuf_\w+)\(\s*&gSDCardData\.wCirbuf', m)) - {
        'CircularBuf_ProcessBytes', 'CircularBuf_Reset',
        'CircularBuf_InitExternal', 'CircularBuf_AddBytes',
        'CircularBuf_NumBytesAvailable', 'CircularBuf_NumBytesFree'})
    if other:
        errs.append(f'M: wCirbuf is changed through {other}, which no ring '
                    f'note follows')
    n = s.count('sd_card_manager_ResetRingMetrics();')
    if n != 4:
        errs.append(f'S: SCPIInterface.c calls sd_card_manager_ResetRingMetrics() '
                    f'{n} time(s), expected 4 (STATS:CLEar, START, THR, FINd)')
    for sig, arm in ((CLEAR_FN, False),) + tuple((a, True) for a in ARM_FNS):
        fn = body(s, sig)
        name = sig.split('(')[0].split()[-1]
        if fn is None:
            errs.append(f'S: {name} not found')
            continue
        k = fn.count('sd_card_manager_ResetRingMetrics();')
        if k != 1:
            errs.append(f'S: {name} calls sd_card_manager_ResetRingMetrics() '
                        f'{k} time(s), expected 1')
        elif arm:
            prep = fn.find('PrepareStreamingBuffers(')
            if prep < 0 or fn.find('sd_card_manager_ResetRingMetrics();') < prep:
                errs.append(f'S: in {name} the ring reset is not after the '
                            f'session\'s PrepareStreamingBuffers')
    if usb is not None:
        errs += check_usb(usb, s, strm)
    if bench is not None:
        errs += check_bench(mgr, bench)
    return errs


def self_test(mgr, scpi, usb, strm, bench):
    base = check(mgr, scpi, usb, strm, bench)
    if base:
        print('self-test: the real tree does not pass:', base)
        return 1
    note_ok = ('        sd_NoteRingLevel((uint32_t)CircularBuf_NumBytesAvailable'
               '(&gSDCardData.wCirbuf),\n')
    ACC = '        UsbCdc_NoteRingFree(client, CircularBuf_NumBytesFree(&client->wCirbuf), ringEpoch);'
    REF = '            UsbCdc_NoteRingFree(client, currentFree, ringEpoch);'
    EP = '    const uint32_t ringEpoch = gUsbRingEpoch;   /* #1641: before any free-space reading */\n'
    mutants = [
        ('W1 a drain note deleted', 'mgr',
         lambda t: _nth_sub(t, 'sd_NoteRingDrained(true);', '', 1)),
        ('a last drain note deleted', 'mgr',
         lambda t: _nth_sub(t, 'sd_NoteRingDrained(true);', '', 2)),
        ('W2 the refused-add note deleted', 'mgr',
         lambda t: _nth_sub(t, note_ok, '        (void)(\n', 0)),
        ('W3 the note moved past the give', 'mgr',
         lambda t: t.replace(
             '    xSemaphoreGive(gSDCardData.wMutex);\n    return bytesAdded;',
             '    xSemaphoreGive(gSDCardData.wMutex);\n    sd_NoteRingLevel(0u, 0u);\n'
             '    return bytesAdded;', 1)),
        ('W4 the swap note deleted', 'mgr',
         lambda t: t.replace('    sd_NoteRingDrained(false);   /* #1621: a new, '
                             'empty ring */\n', '', 1)),
        ('a reset note deleted', 'mgr',
         lambda t: _nth_sub(t, 'sd_NoteRingDrained(false);', '', 0)),
        ('a Resize bypass', 'mgr',
         lambda t: t + '\nvoid x(void) { CircularBuf_Resize(&gSDCardData.wCirbuf, 4); }\n'),
        ('a second boot-shaped init', 'mgr',
         lambda t: t + '\nvoid y(void) { CircularBuf_InitExternal(&gSDCardData.wCirbuf,'
                       ' 0, 0, 0);\n gSDCardData.wMutex = xSemaphoreCreateMutex(); }\n'),
        ('the START reset dropped', 'scpi',
         lambda t: _in_fn(t, ARM_FNS[0], 'sd_card_manager_ResetRingMetrics();', '')),
        ('the CLEar reset dropped', 'scpi',
         lambda t: _in_fn(t, CLEAR_FN, 'sd_card_manager_ResetRingMetrics();', '')),
        ('S1 the THR reset dropped', 'scpi',
         lambda t: _in_fn(t, ARM_FNS[1], 'sd_card_manager_ResetRingMetrics();', '')),
        ('S2 the FINd reset dropped', 'scpi',
         lambda t: _in_fn(t, ARM_FNS[2], 'sd_card_manager_ResetRingMetrics();', '')),
        ('S3 the THR reset moved before its partition', 'scpi',
         lambda t: _in_fn(_in_fn(t, ARM_FNS[1], 'sd_card_manager_ResetRingMetrics();', ''),
                          ARM_FNS[1], 'if (!PrepareStreamingBuffers(',
                          'sd_card_manager_ResetRingMetrics(); if (!PrepareStreamingBuffers(')),
        ('S4 two resets in START, none in FINd', 'scpi',
         lambda t: _in_fn(_in_fn(t, ARM_FNS[2], 'sd_card_manager_ResetRingMetrics();', ''),
                          ARM_FNS[0], 'sd_card_manager_ResetRingMetrics();',
                          'sd_card_manager_ResetRingMetrics(); sd_card_manager_ResetRingMetrics();')),
        ('a note only in a comment', 'mgr',
         lambda t: _nth_sub(t, 'sd_NoteRingDrained(true);',
                            '/* sd_NoteRingDrained(true); */', 0)),
        ('U1 the USB refused-for-space note deleted', 'usb',
         lambda t: t.replace(REF, '', 1)),
        ('U2 the USB accepted-add note deleted', 'usb',
         lambda t: t.replace(ACC, '', 1)),
        ('U3 the USB note moved past the give', 'usb',
         lambda t: t.replace(
             '    if (measure) {\n' + ACC + '   /* #1641 */\n    }\n    xSemaphoreGive(client->wMutex);\n',
             '    xSemaphoreGive(client->wMutex);\n    if (measure) {\n' + ACC + '\n    }\n', 1)),
        ('U4 an SD reply chunk measured again', 'usb',
         lambda t: _in_fn(t, 'size_t UsbCdc_WriteToBufferUnless(', '    xSemaphoreGive(client->wMutex);',
                          '    UsbCdc_NoteRingFree(client, 0u, gUsbRingEpoch);\n'
                          '    xSemaphoreGive(client->wMutex);')),
        ('U5 an unmeasured USB producer', 'usb',
         lambda t: t + '\nvoid z(void) { CircularBuf_AddBytes(&gRunTimeUsbSttings.wCirbuf, 0, 1); }\n'),
        ('U6 the USB note only in a comment', 'usb',
         lambda t: t.replace(ACC, '        /* ' + ACC.strip() + ' */', 1)),
        ('UW1 a note not under if (measure)', 'usb',
         lambda t: t.replace('        if (measure) {\n' + REF, '        {\n' + REF, 1)),
        ('UW2 every USB write measured', 'usb',
         lambda t: _in_fn(t, 'size_t UsbCdc_WriteToBuffer(UsbCdcData_t', 'len, false);', 'len, true);')),
        ('UW3 the stream write unmeasured', 'usb',
         lambda t: _in_fn(t, 'size_t UsbCdc_WriteStreamToBuffer(', 'len, true);', 'len, false);')),
        ('UV1 the stream back on UsbCdc_WriteToBuffer', 'strm',
         lambda t: t.replace('return UsbCdc_WriteStreamToBuffer(buf, len);',
                             'return UsbCdc_WriteToBuffer(NULL, buf, len);', 1)),
        ('UV2 a second, unmeasured stream path', 'strm',
         lambda t: t + '\nstatic size_t q(const char* b, size_t n) { return UsbCdc_WriteToBuffer(NULL, b, n); }\n'),
        ('B1 the bench pause dropped', 'bench',
         lambda t: _in_fn(t, BENCH_SIG, '    sd_card_manager_PauseRingMetrics();\n', '')),
        ('B4 the pause before the claim', 'bench',
         lambda t: _in_fn(_in_fn(t, BENCH_SIG, '    sd_card_manager_PauseRingMetrics();\n', ''),
                          BENCH_SIG, '    bool ownsBenchFlag = false;',
                          '    sd_card_manager_PauseRingMetrics();\n    bool ownsBenchFlag = false;')),
        ('B6 a resume put back at __exit_point (the r4 defect)', 'bench',
         lambda t: _in_fn(t, BENCH_SIG, '    if (ownsBenchFlag) {\n        gSDBenchmarkResults',
                          '    if (ownsBenchFlag) {\n        sd_card_manager_PauseRingMetrics();\n'
                          '        gSDBenchmarkResults')),
        ('B8 the bench resumes by resetting at __exit_point', 'bench',
         lambda t: _in_fn(t, BENCH_SIG, '    if (ownsBenchFlag) {\n        gSDBenchmarkResults',
                          '    if (ownsBenchFlag) {\n        sd_card_manager_ResetRingMetrics();\n'
                          '        gSDBenchmarkResults')),
        ('B7 a second pause elsewhere in the file', 'bench',
         lambda t: t.replace('scpi_result_t SCPI_StorageSDBenchmarkQuery(scpi_t * context) {',
                             'scpi_result_t SCPI_StorageSDBenchmarkQuery(scpi_t * context) {\n'
                             '    sd_card_manager_PauseRingMetrics();', 1)),
        ('RP1 the reset no longer ends the pause', 'mgr',
         lambda t: t.replace('    gSdRingPaused = false;   /* fw#1643: a reset ends', '    /* fw#1643: a reset ends', 1)),
        ('RP2 the pause sets nothing', 'mgr',
         lambda t: t.replace('    gSdRingPaused = true;\n', '', 1)),
        ('SP1 the fill store ignores the pause', 'mgr',
         lambda t: t.replace('(epoch == gSdRingEpoch) && !gSdRingPaused\n'
                             '                && (used > gSdWriteMetrics.ringFillMaxBytes)',
                             '(epoch == gSdRingEpoch)\n'
                             '                && (used > gSdWriteMetrics.ringFillMaxBytes)', 1)),
        ('SP2 the drain-gap store ignores the pause', 'mgr',
         lambda t: t.replace('(epoch == gSdRingEpoch) && !gSdRingPaused\n'
                             '                    && (waitedMs', '(epoch == gSdRingEpoch)\n'
                             '                    && (waitedMs', 1)),
        ('U7 the USB START reset dropped', 'scpi',
         lambda t: _in_fn(t, ARM_FNS[0], 'UsbCdc_ResetRingMetrics();', '')),
        ('U8 the USB CLEar reset dropped', 'scpi',
         lambda t: _in_fn(t, CLEAR_FN, 'UsbCdc_ResetRingMetrics();', '')),
        ('U11 the USB THR reset dropped', 'scpi',
         lambda t: _in_fn(t, ARM_FNS[1], 'UsbCdc_ResetRingMetrics();', '')),
        ('UR1 the USB reset takes the mutex again', 'usb',
         lambda t: t.replace('void UsbCdc_ResetRingMetrics(void) {\n',
                             'void UsbCdc_ResetRingMetrics(void) {\n'
                             '    xSemaphoreTake(gRunTimeUsbSttings.wMutex, portMAX_DELAY);\n', 1)),
        ('UE1 the epoch read after the free-space reading', 'usb',
         lambda t: t.replace(EP + '\n    // All-or-nothing', '\n    // All-or-nothing', 1).replace(
             '    if (currentFree < len) {\n',
             '    const uint32_t ringEpoch = gUsbRingEpoch;\n    if (currentFree < len) {\n', 1)),
        ('UE2 a note passes a fresh epoch read', 'usb',
         lambda t: t.replace(REF, REF.replace('ringEpoch);', 'gUsbRingEpoch);'), 1)),
        ('UE3 the epoch read before the take', 'usb',
         lambda t: _in_fn(_in_fn(t, ADD_SIG, EP, ''), ADD_SIG, '    if (len == 0) return 0;\n',
                          '    if (len == 0) return 0;\n    const uint32_t ringEpoch = gUsbRingEpoch;\n')),
        ('U9 the USB reset moved away from the SD reset', 'scpi',
         lambda t: _nth_sub(t, 'UsbCdc_ResetRingMetrics();', '', 0)
             + '\nvoid w(void) { UsbCdc_ResetRingMetrics(); }\n'),
        ('U10 the USB line no longer last', 'scpi',
         lambda t: t.replace(
             '    scpi_printf(context, "MidStreamRefusals=%u\\r\\n", '
             '(unsigned)Streaming_GetMidStreamRefusals());\n',
             '', 1).replace(
             '    SCPI_SyncQuesBits();\n\n    return SCPI_RES_OK;',
             '    scpi_printf(context, "MidStreamRefusals=%u\\r\\n", 0u);\n'
             '    SCPI_SyncQuesBits();\n\n    return SCPI_RES_OK;', 1)),
    ]
    bad = []
    for name, which, mut in mutants:
        m2 = mut(mgr) if which == 'mgr' else mgr
        s2 = mut(scpi) if which == 'scpi' else scpi
        u2 = mut(usb) if which == 'usb' else usb
        t2 = mut(strm) if which == 'strm' else strm
        b2 = mut(bench) if which == 'bench' else bench
        if (m2, s2, u2, t2, b2) == (mgr, scpi, usb, strm, bench):
            bad.append(f'{name}: anchor not found')
        elif not check(m2, s2, u2, t2, b2):
            bad.append(f'{name}: SURVIVED')
    for b in bad:
        print('  FAIL', b)
    print(f'self-test: {len(mutants)} mutants, '
          + ('all killed' if not bad else 'SURVIVORS'))
    return 1 if bad else 0


def _in_fn(text, sig, old, new):
    """Replace the first `old` inside the body of the function `sig`."""
    fn = body(text, sig)
    if fn is None or old not in fn:
        return text
    at = text.find(fn)
    return text[:at] + fn.replace(old, new, 1) + text[at + len(fn):]


def _nth_sub(text, old, new, n):
    i = -1
    for _ in range(n + 1):
        i = text.find(old, i + 1)
        if i < 0:
            return text
    return text[:i] + new + text[i + len(old):]


def main():
    mgr = MGR.read_text(errors='replace').replace('\r\n', '\n')
    scpi = SCPI.read_text(errors='replace').replace('\r\n', '\n')
    usb = USB.read_text(errors='replace').replace('\r\n', '\n')
    strm = STRM.read_text(errors='replace').replace('\r\n', '\n')
    bench = BENCH.read_text(errors='replace').replace('\r\n', '\n')
    if '--self-test' in sys.argv[1:]:
        sys.exit(self_test(mgr, scpi, usb, strm, bench))
    errs = check(mgr, scpi, usb, strm, bench)
    for e in errs:
        print('FAIL', e)
    if errs:
        sys.exit(1)
    print('OK: #1621 SD ring metrics wiring (drains, resets, producer, START/CLEar)'
          ' and #1641 USB ring low-water wiring')


if __name__ == '__main__':
    main()
