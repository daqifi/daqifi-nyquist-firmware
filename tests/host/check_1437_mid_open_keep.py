#!/usr/bin/env python3
"""#1437: a teardown that lands after a rotation's new file OPENED keeps the
buffered tail for that file, and the part starts with its header.

sd_card_manager_ProcessState() is not host-compilable and the window is a timing
race on the bench, so this guards the SHAPE of the fix in the source, and each
pin has a mutant in --self-test that it must catch:

  K1  OPEN_FILE's #782 abort arm with NO file (the #1124 refusal, a failed open)
      still abandons the rotation window and breaks.
  K2  an abort WITH a file closes the window through
      sd_EndRotationWindowKeepingBuffer() and does NOT break, so it reaches the
      success arm's fresh accounting and stream header.
  K3  sd_EndRotationWindowKeepingBuffer() clears gSdRotating under wMutex and
      neither resets the ring nor reports it as a discard.
  K4  the header decision reads `latch || gStreamingLogAtTeardown` on the abort
      path and the plain latch otherwise.
  K5  the teardown record is OR-ed in, in the same critical section, right
      before the NONE arm clears the latch; reset by a WRITE-mode update;
      scrubbed at init; written nowhere else.
  K6  the manifest create/resume steps are skipped on the abort path.
  K7  SYST:STOR:SD:FAILNext 4: consumed only for a VALID handle while
      gSdRotating, by a test-and-clear inside a critical section, placed after
      SYS_FS_FileOpen and before the #782 check; the hold loop is bounded by
      SD_FAILNEXT_ROTATION_HOLD_MS and ends when mode stops being WRITE;
      scrubbed at init.
  K8  the setter accepts 0..4 (3 is #1422's card drop), arms the hold for
      exactly 4, and the getter reports 4.

And it models K4 + K5 as written: the four cases in the commit message.

Comments and string literals are stripped first: the prose names every
identifier pinned here, so a raw search would pass on the comments alone.

Usage:  check_1437_mid_open_keep.py <sd_card_manager.c> <SCPIStorageSD.c>
        check_1437_mid_open_keep.py --self-test <sd_card_manager.c> <SCPIStorageSD.c>
"""
import re
import sys


def strip(src):
    """Blank comments and string/char literals, keeping length and newlines."""
    out, i, n = [], 0, len(src)
    while i < n:
        two = src[i:i + 2]
        c = src[i]
        if two == '//':
            while i < n and src[i] != '\n':
                out.append(' ')
                i += 1
        elif two == '/*':
            end = src.find('*/', i + 2)
            end = n if end < 0 else end + 2
            out.append(''.join('\n' if ch == '\n' else ' ' for ch in src[i:end]))
            i = end
        elif c in '"\'':
            out.append(c)
            i += 1
            while i < n and src[i] != c:
                if src[i] == '\\':
                    out.append(' ')
                    i += 1
                out.append('\n' if i < n and src[i] == '\n' else ' ')
                i += 1
            if i < n:
                out.append(c)
                i += 1
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def ws(s):
    return re.sub(r'\s+', ' ', s).strip()


def body(src, sig):
    """The brace-balanced body of the function whose definition starts `sig`."""
    at = src.find(sig)
    if at < 0:
        return None
    o = src.find('{', at)
    depth, i = 0, o
    while i < len(src):
        if src[i] == '{':
            depth += 1
        elif src[i] == '}':
            depth -= 1
            if depth == 0:
                return src[o:i + 1]
        i += 1
    return None


def block_after(text, head):
    """The brace-balanced block opened by the first `{` after `head` (in a
    whitespace-normalised text), or None."""
    at = text.find(head)
    if at < 0:
        return None
    o = text.find('{', at + len(head) - 1)
    depth, i = 0, o
    while i < len(text):
        if text[i] == '{':
            depth += 1
        elif text[i] == '}':
            depth -= 1
            if depth == 0:
                return text[o:i + 1]
        i += 1
    return None


def check(mgr_raw, scpi_raw):
    errs = []
    m = ws(strip(mgr_raw))
    s = ws(strip(scpi_raw))

    # The OPEN_FILE write arm, from the data-file open to the READ/CRC arm.
    a0 = m.find('gSDCardData.fileHandle = SYS_FS_FileOpen(gSDCardData.filePath, '
                '(SYS_FS_FILE_OPEN_WRITE_PLUS));')
    a1 = m.find('} else if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_READ ||', a0)
    if a0 < 0 or a1 < 0:
        return ['the OPEN_FILE write arm was not found (open .. READ arm)']
    w = m[a0:a1]

    chk = w.find('bool openAborted; taskENTER_CRITICAL();')
    if chk < 0:
        errs.append('the #782 check (bool openAborted; taskENTER_CRITICAL();) is not in the arm')

    # K1
    k1h = 'if (openAborted && (gSDCardData.fileHandle == SYS_FS_HANDLE_INVALID)) {'
    k1 = block_after(w, k1h)
    if not k1 or 'sd_AbandonRotationWindow(' not in k1 or not k1.rstrip('} ').endswith('break;'):
        errs.append('K1: the no-file abort arm does not abandon the window and break')
    # K2
    k2h = 'if (openAborted) { sd_EndRotationWindowKeepingBuffer(); }'
    k2 = w.find(k2h)
    fresh = w.find('SdManifest_FreshFileAccounting(', k2 if k2 >= 0 else 0)
    hdr = w.find('Streaming_GetSdFileHeader(&hdr)')
    k1end = w.find(k1h) + len(k1h) + len(k1 or '') if k1 else -1
    if k2 < 0 or not (k1end <= k2 < fresh < hdr):
        errs.append('K2: an abort with a file does not keep the buffer and fall '
                    'through to the accounting and the header')
    elif 'break;' in w[k2:hdr]:
        errs.append('K2: a break between the keep and the header ends the abort path early')
    # K3
    keep = body(m, 'static void sd_EndRotationWindowKeepingBuffer(void) {')
    if not keep or not re.search(
            r'SD_TakeMutexDebug\(gSDCardData\.wMutex, "?[^)]*"?\); gSdRotating = false;', keep) \
            or 'xSemaphoreGive(gSDCardData.wMutex);' not in keep \
            or 'CircularBuf_Reset' in keep or 'Streaming_ReportSdDiscard' in keep:
        errs.append('K3: the keep helper must clear gSdRotating under wMutex, '
                    'without a reset or a discard report')
    # K4
    k4 = ('bool openNeedsStreamHeader = (gSdRotating || resumedAfterError) && '
          '(openAborted ? (gWriteSessionIsStreamingLog || gStreamingLogAtTeardown) '
          ': gWriteSessionIsStreamingLog);')
    if k4 not in w or not (chk < w.find(k4) < w.find('taskEXIT_CRITICAL();', chk)):
        errs.append('K4: the header decision is not latch||teardown-record on abort, '
                    'inside the #782 critical section')
    # K5
    impl = body(m, 'static bool sd_UpdateSettingsImpl(') or ''
    impl = ws(impl)
    none_arm = ('} else if (pSettings->mode == SD_CARD_MANAGER_MODE_NONE) { '
                'gStreamingLogAtTeardown = gStreamingLogAtTeardown || '
                'gWriteSessionIsStreamingLog; gWriteSessionIsStreamingLog = false; }')
    reset = ('if (pSettings->mode == SD_CARD_MANAGER_MODE_WRITE) { '
             'gStreamingLogAtTeardown = false; }')
    ni, ri = impl.find(none_arm), impl.find(reset)
    cs_end = impl.find('taskEXIT_CRITICAL();', max(ni, ri))
    cs_start = impl.rfind('taskENTER_CRITICAL();', 0, min(ni, ri) if min(ni, ri) >= 0 else 0)
    if ni < 0 or ri < 0 or cs_start < 0 or cs_end < 0 \
            or 'taskEXIT_CRITICAL();' in impl[cs_start:min(ni, ri)]:
        errs.append('K5: the teardown record is not OR-ed in before the NONE arm '
                    'clears the latch, and reset by WRITE, in one critical section')
    writes = re.findall(r'gStreamingLogAtTeardown\s*=(?!=)', m)
    if len(writes) != 4 or 'gStreamingLogAtTeardown = false;' not in ws(
            body(m, 'bool sd_card_manager_Init(') or ''):
        errs.append('K5: gStreamingLogAtTeardown must be written exactly at the '
                    'declaration, the init scrub, the NONE arm and the WRITE reset')
    # K6
    if 'if (openAborted) { } else if (openIsStreamingLog && !gSDCardData.manifestOpenAttempted) {' not in w:
        errs.append('K6: the manifest create/resume steps are not skipped on the abort path')
    # K7
    hook = ('bool holdThisOpen = false; if (gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID) '
            '{ taskENTER_CRITICAL(); if (gFailNextHoldRotationOpen && gSdRotating) '
            '{ gFailNextHoldRotationOpen = false; holdThisOpen = true; } '
            'taskEXIT_CRITICAL(); }')
    loop = ('while (((xTaskGetTickCount() - holdStart) < '
            'pdMS_TO_TICKS(SD_FAILNEXT_ROTATION_HOLD_MS)) && '
            '(gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE)) {')
    hi, li = w.find(hook), w.find(loop)
    if hi < 0 or li < 0 or chk < 0 or not (hi < li < chk):
        errs.append('K7: the FAILNext 4 hold is not a valid-handle rotation-only '
                    'test-and-clear, bounded, ending on teardown, before the #782 check')
    if not re.search(r'#define SD_FAILNEXT_ROTATION_HOLD_MS\s+\d+U', mgr_raw):
        errs.append('K7: SD_FAILNEXT_ROTATION_HOLD_MS is not a bounded constant')
    if 'gFailNextHoldRotationOpen = false;' not in ws(body(m, 'bool sd_card_manager_Init(') or ''):
        errs.append('K7: the hold arm is not scrubbed at init')
    # K8
    # 3 is #1422's card drop, merged before this change landed: 0..4 all valid
    if 'if (param1 < 0 || param1 > 4) {' not in s:
        errs.append('K8: the setter range is not 0..4')
    if 'sd_card_manager_SetFailNextHoldRotationOpen(param1 == 4);' not in s:
        errs.append('K8: the setter does not arm the hold for exactly 4')
    if 'sd_card_manager_FailNextHoldRotationOpenArmed() ? 4 :' not in s:
        errs.append('K8: the getter does not report 4')
    return errs


def model():
    """K4 + K5 as written: (latch, record) through arm/teardown, then the abort
    path's header answer `latch or record`. -> list of failures."""
    def arm(st, kind, mode):
        latch, rec = st
        if kind == 'STREAMING':
            latch = True
        elif kind == 'PLAIN':
            latch = False
        elif mode == 'NONE':
            rec = rec or latch
            latch = False
        if mode == 'WRITE':
            rec = False
        return latch, rec

    def run(*steps):
        st = (False, False)
        for k, mo in steps:
            st = arm(st, k, mo)
        return st[0] or st[1]
    errs = []
    cases = [
        ('a streaming log torn down keeps its header',
         run(('STREAMING', 'WRITE'), ('GEN', 'NONE')), True),
        ('a second teardown does not erase it',
         run(('STREAMING', 'WRITE'), ('GEN', 'NONE'), ('GEN', 'NONE')), True),
        ('a plain session gets none',
         run(('PLAIN', 'WRITE'), ('GEN', 'NONE')), False),
        ('a generic WRITE after a log gets none',
         run(('STREAMING', 'WRITE'), ('GEN', 'NONE'), ('GEN', 'WRITE'),
             ('GEN', 'NONE')), False),
        ('a teardown into READ keeps it (latch untouched)',
         run(('STREAMING', 'WRITE'), ('GEN', 'READ')), True),
    ]
    for name, got, want in cases:
        if got != want:
            errs.append(f'model: {name}: got {got}, want {want}')
    return errs


MUTANTS = [
    ('K1 no break', 'm',
     '"(mode=%s)", sd_card_manager_GetModeName());\n                    break;\n',
     '"(mode=%s)", sd_card_manager_GetModeName());\n'),
    ('K1 no abandon', 'm', 'sd_AbandonRotationWindow("session torn down mid-open");', ''),
    ('K2 keep removed', 'm', 'sd_EndRotationWindowKeepingBuffer();\n                }',
     '}'),
    ('K2 break after keep', 'm', 'sd_EndRotationWindowKeepingBuffer();\n                }',
     'sd_EndRotationWindowKeepingBuffer();\n                    break;\n                }'),
    ('K3 reset in keep', 'm', '    gSdRotating = false;\n    size_t buffered = CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf);\n    xSemaphoreGive',
     '    gSdRotating = false;\n    size_t buffered = CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf);\n    CircularBuf_Reset(&gSDCardData.wCirbuf);\n    xSemaphoreGive'),
    ('K4 live latch only', 'm', '(gWriteSessionIsStreamingLog\n                               || gStreamingLogAtTeardown)',
     'gWriteSessionIsStreamingLog'),
    ('K5 record after clear', 'm',
     '            gStreamingLogAtTeardown = gStreamingLogAtTeardown\n                                      || gWriteSessionIsStreamingLog;\n            gWriteSessionIsStreamingLog = false;',
     '            gWriteSessionIsStreamingLog = false;\n            gStreamingLogAtTeardown = gStreamingLogAtTeardown\n                                      || gWriteSessionIsStreamingLog;'),
    ('K5 no WRITE reset', 'm', '        if (pSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {\n            gStreamingLogAtTeardown = false;\n        }',
     ''),
    ('K5 no init scrub', 'm', '    gStreamingLogAtTeardown = false;  /* #1437: same #409 scrub */', ''),
    ('K6 manifest on abort', 'm', '                    if (openAborted) {\n                        /* nothing: see above */\n                    } else if (openIsStreamingLog',
     '                    if (openIsStreamingLog'),
    ('K7 any open', 'm', 'if (gFailNextHoldRotationOpen && gSdRotating) {',
     'if (gFailNextHoldRotationOpen) {'),
    ('K7 not cleared', 'm', '                        gFailNextHoldRotationOpen = false;\n                        holdThisOpen = true;',
     '                        holdThisOpen = true;'),
    ('K7 not ended by teardown', 'm',
     '                           && (gpSDCardSettings->mode\n                               == SD_CARD_MANAGER_MODE_WRITE)) {',
     ') {'),
    ('K7 no init scrub', 'm', '    gFailNextHoldRotationOpen = false;  /* #1437: same #409 scrub */', ''),
    ('K8 rejects 4', 's', 'if (param1 < 0 || param1 > 4) {', 'if (param1 < 0 || param1 > 3) {'),
    ('K8 arms on any', 's', 'SetFailNextHoldRotationOpen(param1 == 4)',
     'SetFailNextHoldRotationOpen(param1 != 0)'),
    ('K8 getter', 's', 'sd_card_manager_FailNextHoldRotationOpenArmed() ? 4 :',
     'sd_card_manager_FailNextHoldRotationOpenArmed() ? 2 :'),
]


def main(argv):
    self_test = argv[:1] == ['--self-test']
    if self_test:
        argv = argv[1:]
    if len(argv) != 2:
        print(__doc__)
        return 2
    mgr = open(argv[0], newline='').read().replace('\r\n', '\n')
    scpi = open(argv[1], newline='').read().replace('\r\n', '\n')
    errs = check(mgr, scpi) + model()
    if self_test:
        if errs:
            print('self-test: the real tree does not pass:', errs)
            return 1
        bad = 0
        for name, which, a, b in MUTANTS:
            src = mgr if which == 'm' else scpi
            if src.count(a) != 1:
                print(f'  mutant {name}: anchor found {src.count(a)}x (want 1)')
                bad += 1
                continue
            mm, ss = (src.replace(a, b), scpi) if which == 'm' else (mgr, src.replace(a, b))
            caught = bool(check(mm, ss))
            print(f'  mutant {name}: {"killed" if caught else "SURVIVED"}')
            bad += 0 if caught else 1
        print(f'self-test: {"OK" if not bad else "FAIL"} ({len(MUTANTS)} mutants)')
        return 1 if bad else 0
    for e in errs:
        print('FAIL:', e)
    print('#1437 mid-open keep:', 'FAIL' if errs else 'K1-K8 hold; model OK')
    return 1 if errs else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
