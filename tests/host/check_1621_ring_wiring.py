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
  S  SCPIInterface.c calls sd_card_manager_ResetRingMetrics() exactly twice
     (STATS:CLEar and stream start).

#1641's USB write-ring low-water (UsbRingMinFreeBytes), in UsbCdc.c:

  UP UsbCdc_WriteToBuffer calls UsbCdc_NoteRingFree exactly twice (refused
     for space, accepted), each after its wMutex take and with the give still
     ahead of it on its own path;
  UU UsbCdc_WriteToBufferUnless calls it exactly once, inside take/give;
  UA every CircularBuf_AddBytes on a USB wCirbuf is inside one of those two
     (another producer would fill the ring unmeasured);
  US SCPIInterface.c calls UsbCdc_ResetRingMetrics() exactly twice, each
     right after one of the two sd_card_manager_ResetRingMetrics() calls;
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
USB_TAKE = 'xSemaphoreTake(client->wMutex'
USB_GIVE = 'xSemaphoreGive(client->wMutex)'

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


def check_usb(usb, s):
    errs = []
    u = strip_comments(usb)
    spans = []
    for sig, want, tag in (
            ('size_t UsbCdc_WriteToBuffer(UsbCdcData_t', 2, 'UP'),
            ('size_t UsbCdc_WriteToBufferUnless(', 1, 'UU')):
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
    adds = [x.start() for x in re.finditer(
        r'CircularBuf_AddBytes\(\s*&(?:client->|gRunTimeUsbSttings\.)wCirbuf', u)]
    if not adds:
        errs.append('UA: no CircularBuf_AddBytes on the USB ring found')
    for at in adds:
        if not any(a <= at < z for a, z in spans):
            line = u.count('\n', 0, at) + 1
            errs.append(f'UA: the AddBytes at UsbCdc.c line {line} is outside '
                        f'both measured producers')
    sd_resets = [x.end() for x in re.finditer(
        r'sd_card_manager_ResetRingMetrics\(\);', s)]
    usb_resets = [x.start() for x in re.finditer(r'UsbCdc_ResetRingMetrics\(\);', s)]
    if len(usb_resets) != 2:
        errs.append(f'US: SCPIInterface.c calls UsbCdc_ResetRingMetrics() '
                    f'{len(usb_resets)} time(s), expected 2 (STATS:CLEar, stream start)')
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


def check(mgr, scpi, usb=None):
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
    if n != 2:
        errs.append(f'S: SCPIInterface.c calls sd_card_manager_ResetRingMetrics() '
                    f'{n} time(s), expected 2 (STATS:CLEar, stream start)')
    if usb is not None:
        errs += check_usb(usb, s)
    return errs


def self_test(mgr, scpi, usb):
    base = check(mgr, scpi, usb)
    if base:
        print('self-test: the real tree does not pass:', base)
        return 1
    note_ok = ('        sd_NoteRingLevel((uint32_t)CircularBuf_NumBytesAvailable'
               '(&gSDCardData.wCirbuf),\n')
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
         lambda t: _nth_sub(t, 'sd_card_manager_ResetRingMetrics();', '', 1)),
        ('the CLEar reset dropped', 'scpi',
         lambda t: _nth_sub(t, 'sd_card_manager_ResetRingMetrics();', '', 0)),
        ('a note only in a comment', 'mgr',
         lambda t: _nth_sub(t, 'sd_NoteRingDrained(true);',
                            '/* sd_NoteRingDrained(true); */', 0)),
        ('U1 the USB refused-for-space note deleted', 'usb',
         lambda t: t.replace('        UsbCdc_NoteRingFree(client, currentFree);', '', 1)),
        ('U2 the USB accepted-add note deleted', 'usb',
         lambda t: t.replace('    UsbCdc_NoteRingFree(client, CircularBuf_NumBytesFree'
                             '(&client->wCirbuf));', '', 1)),
        ('U3 the USB note moved past the give', 'usb',
         lambda t: t.replace(
             '    UsbCdc_NoteRingFree(client, CircularBuf_NumBytesFree(&client->wCirbuf));'
             '   /* #1641 */\n    xSemaphoreGive(client->wMutex);\n',
             '    xSemaphoreGive(client->wMutex);\n'
             '    UsbCdc_NoteRingFree(client, CircularBuf_NumBytesFree(&client->wCirbuf));\n', 1)),
        ('U4 the Unless note deleted', 'usb',
         lambda t: t.replace('        UsbCdc_NoteRingFree(client, freeNow);', '', 1)),
        ('U5 an unmeasured USB producer', 'usb',
         lambda t: t + '\nvoid z(void) { CircularBuf_AddBytes(&gRunTimeUsbSttings.wCirbuf, 0, 1); }\n'),
        ('U6 the USB note only in a comment', 'usb',
         lambda t: t.replace('        UsbCdc_NoteRingFree(client, freeNow);',
                             '        /* UsbCdc_NoteRingFree(client, freeNow); */', 1)),
        ('U7 the USB START reset dropped', 'scpi',
         lambda t: _nth_sub(t, 'UsbCdc_ResetRingMetrics();', '', 1)),
        ('U8 the USB CLEar reset dropped', 'scpi',
         lambda t: _nth_sub(t, 'UsbCdc_ResetRingMetrics();', '', 0)),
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
        if (m2, s2, u2) == (mgr, scpi, usb):
            bad.append(f'{name}: anchor not found')
        elif not check(m2, s2, u2):
            bad.append(f'{name}: SURVIVED')
    for b in bad:
        print('  FAIL', b)
    print(f'self-test: {len(mutants)} mutants, '
          + ('all killed' if not bad else 'SURVIVORS'))
    return 1 if bad else 0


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
    if '--self-test' in sys.argv[1:]:
        sys.exit(self_test(mgr, scpi, usb))
    errs = check(mgr, scpi, usb)
    for e in errs:
        print('FAIL', e)
    if errs:
        sys.exit(1)
    print('OK: #1621 SD ring metrics wiring (drains, resets, producer, START/CLEar)'
          ' and #1641 USB ring low-water wiring')


if __name__ == '__main__':
    main()
