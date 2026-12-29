#!/usr/bin/env python3
"""#1336: pin how SD:BENCHmark? 1 is wired to Util/SdBenchReport.h.

test_1336_bench_report.c tests the helpers themselves. This checks that the
firmware calls them where the guarantees depend on it:

  Q  SCPI_StorageSDBenchmarkQuery: reads its optional argument with
     SCPI_OptionalParamInt32, refuses any value other than 1 with -224, and
     writes exactly one reply, the one SdBenchReport_Format built. A second
     write, or a hand-built reply, would break the byte-identical plain form.
  B  SCPI_StorageSDBenchmark: takes the first-file snapshot AFTER the last
     readiness test and BEFORE the timing starts, keeps the path only if
     SdBenchReport_LeafIsOwn says it is this run's own file, and publishes the
     part count together with resultAvailable (the only `= true` of it) in one
     critical section; the start-of-run reset is one critical section
     that clears the flag first.
     It reads its own write-arm number once, right after its plain-write
     arm's refusal test and claim release (which #1160 requires to follow the
     arm directly), and the part count takes that number and the session end's.
  M  sd_card_manager.c: the session-end latch (counter, arm count,
     generation) runs immediately before the split-state reset, and nothing
     else writes the generation. Every write arm is numbered inside the
     critical section that decides the arm kind, and nothing else writes the
     arm counters.

Textual, like the other check_*.py pins: it can be fooled by a deliberate
rewrite, and is here to catch an honest edit that drops a call. --self-test
proves each pin fails when its line is removed from the real source.
"""
import os
import re
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
SCPI = os.path.join(ROOT, 'firmware', 'src', 'services', 'SCPI', 'SCPIStorageSD.c')
MGR = os.path.join(ROOT, 'firmware', 'src', 'services', 'sd_card_services', 'sd_card_manager.c')


def read(p):
    with open(p, encoding='utf-8', newline='') as f:
        return f.read().replace('\r\n', '\n')


def strip_comments(t):
    t = re.sub(r'/\*.*?\*/', lambda m: '\n' * m.group(0).count('\n'), t, flags=re.S)
    return re.sub(r'//[^\n]*', '', t)


def body(text, signature):
    """The brace-balanced body of the function whose definition starts with
    `signature`, or None."""
    i = text.find(signature)
    if i < 0:
        return None
    j = text.find('{', i)
    depth = 0
    for k in range(j, len(text)):
        if text[k] == '{':
            depth += 1
        elif text[k] == '}':
            depth -= 1
            if depth == 0:
                return text[j:k + 1]
    return None


def check(scpi_text, mgr_text):
    errs = []
    s = strip_comments(scpi_text)
    m = strip_comments(mgr_text)

    q = body(s, 'scpi_result_t SCPI_StorageSDBenchmarkQuery(scpi_t * context)')
    if q is None:
        errs.append('Q: SCPI_StorageSDBenchmarkQuery not found')
    else:
        if 'SCPI_OptionalParamInt32(context, &detailArg)' not in q:
            errs.append('Q: the optional argument is not read with SCPI_OptionalParamInt32')
        if not re.search(r'if \(detailArg != 1\) \{\s*SCPI_ErrorPush\(context, '
                         r'SCPI_ERROR_ILLEGAL_PARAMETER_VALUE\);\s*return SCPI_RES_ERR;', q):
            errs.append('Q: a value other than 1 is not refused with -224 before any write')
        writes = re.findall(r'interface->write\(', q)
        if len(writes) != 1 or 'context->interface->write(context, resultStr, len);' not in q:
            errs.append('Q: the query must write exactly one reply, resultStr from '
                        'SdBenchReport_Format (found %d writes)' % len(writes))
        if not re.search(r'size_t len = SdBenchReport_Format\(resultStr, sizeof\(resultStr\),', q):
            errs.append('Q: the reply is not built by SdBenchReport_Format')

    b = body(s, 'scpi_result_t SCPI_StorageSDBenchmark(scpi_t * context)')
    if b is None:
        errs.append('B: SCPI_StorageSDBenchmark not found')
    else:
        snap = b.find('sd_card_manager_GetWriteFile(gSDBenchmarkPath')
        last_ready = b.rfind('sd_card_manager_IsWriteReady()')
        start = b.find('uint32_t startTime = xTaskGetTickCount();')
        if snap < 0:
            errs.append('B: no first-file snapshot (sd_card_manager_GetWriteFile)')
        elif not (last_ready < snap < start):
            errs.append('B: the snapshot must come after the last readiness test and '
                        'before the timing starts')
        if not re.search(r'&& SdBenchReport_LeafIsOwn\(gSDBenchmarkPath, benchLogFile\);', b):
            errs.append('B: the path is kept without SdBenchReport_LeafIsOwn')
        if len(re.findall(r'resultAvailable = true', b)) != 1:
            errs.append('B: resultAvailable must be set true in exactly one place')
        pub = re.search(r'taskENTER_CRITICAL\(\);\s*gSDBenchmarkParts = parts;\s*'
                        r'if \(parts == 0U\) \{\s*gSDBenchmarkPath\[0\] = \'\\0\';\s*\}\s*'
                        r'gSDBenchmarkResults\.resultAvailable = true;\s*taskEXIT_CRITICAL\(\);', b)
        if not pub:
            errs.append('B: parts, the path withdrawal and resultAvailable are not '
                        'published in one critical section')
        reset = re.search(r'taskENTER_CRITICAL\(\);\s*gSDBenchmarkResults\.resultAvailable = false;'
                          r'(?:\s*gSDBenchmarkResults\.\w+ = 0;){3}\s*'
                          r"gSDBenchmarkPath\[0\] = '\\0';\s*gSDBenchmarkParts = 0U;\s*"
                          r'taskEXIT_CRITICAL\(\);', b)
        if not reset or len(re.findall(r'resultAvailable = false', b)) != 1:
            errs.append('B: the start-of-run reset (flag, numbers, path, parts) is not one '
                        'critical section with the flag cleared first')
        if not re.search(r'SdBenchReport_Parts\(benchFirstCounter, endCounter, benchEndGen0, endGen,'
                         r'\s*benchArmSeq, endArmSeq,\s*benchAccepted, bytesWritten\)', b):
            errs.append('B: the part count does not come from SdBenchReport_Parts with the '
                        'run\'s own arm number and the session end\'s')
        arm_at = b.find('bool benchArmed = sd_card_manager_UpdateSettingsForPlainWrite(')
        refuse = re.search(r'if \(!benchArmed\) \{.*?goto __exit_point;\s*\}\s*'
                           r'sd_card_manager_ReleaseClaim\(\);\s*'
                           r'const uint32_t benchArmSeq = sd_card_manager_GetPlainArmSeq\(\);',
                           b[arm_at:] if arm_at >= 0 else '', re.S)
        if arm_at < 0 or not refuse or b.count('sd_card_manager_GetPlainArmSeq()') != 1:
            errs.append('B: the run\'s arm number is not read once, right after the arm\'s '
                        'refusal test and claim release')
        if 'sd_card_manager_GetSessionEnd(&endCounter, &endGen, &endArmSeq);' not in b:
            errs.append('B: the session end is not read with its arm count')
        # #1451 r4: the accepted-byte count is read once BEFORE the arm (so
        # every byte the session takes is after it) and once at the end, after
        # the idle wait, as an unsigned difference.
        snap = re.search(r'const uint32_t benchAccepted0 = sd_card_manager_GetAcceptedBytes\(\);\s*'
                         r'pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_WRITE;', b)
        endr = re.search(r'sd_card_manager_GetSessionEnd\(&endCounter, &endGen, &endArmSeq\);.*?'
                         r'const uint32_t benchAccepted =\s*'
                         r'\(uint32_t\)\(sd_card_manager_GetAcceptedBytes\(\) - benchAccepted0\);', b, re.S)
        idle = b.find('while (!sd_card_manager_IsIdle() && idleWait < 500)')
        if (not snap or not endr or b.count('sd_card_manager_GetAcceptedBytes()') != 2
                or idle < 0 or not (idle < endr.start())):
            errs.append('B: the accepted-byte count is not read once right before the arm '
                        'and once after the idle wait as a difference')

    latch = re.search(r'taskENTER_CRITICAL\(\);\s*gSdSessionEndCounter = gSDCardData\.fileCounter;\s*'
                      r'gSdSessionEndArmSeq = gSdWriteArmSeq;\s*gSdSessionEndGen\+\+;\s*taskEXIT_CRITICAL\(\);\s*'
                      r'gSDCardData\.fileCounter = 0;', m)
    if not latch:
        errs.append('M: the session-end latch does not immediately precede the '
                    'split-state reset')
    if len(re.findall(r'(?<!uint32_t )gSdSessionEndGen\s*(\+\+|[+\-]?=(?!=))', m)) != 1:
        errs.append('M: gSdSessionEndGen must be written in exactly one place')
    impl = body(m, 'static bool sd_UpdateSettingsImpl(')
    arm = re.search(r'taskENTER_CRITICAL\(\);\s*if \(\(arm != SD_WRITE_ARM_NONE\)\s*'
                    r'\|\| \(pSettings->mode == SD_CARD_MANAGER_MODE_WRITE\)\) \{\s*'
                    r'gSdWriteArmSeq\+\+;\s*if \(arm == SD_WRITE_ARM_PLAIN\) \{\s*'
                    r'gSdPlainArmSeq = gSdWriteArmSeq;\s*\}\s*\}\s*'
                    r'if \(arm == SD_WRITE_ARM_STREAMING\) \{', impl or '')
    if not arm:
        errs.append('M: every write arm is not numbered in the arm-kind critical section')
    wtb = body(m, 'size_t sd_card_manager_WriteToBuffer(')
    if not re.search(r'size_t bytesAdded = CircularBuf_AddBytes\(&gSDCardData\.wCirbuf, \(uint8_t\*\)pData, len\);\s*'
                     r'gSdAcceptedBytes \+= \(uint32_t\)bytesAdded;[^\n]*\n\s*'
                     # #1621: the ring high-water note, still under wMutex
                     r'(?:sd_NoteRingLevel\([^;]*\);\s*)?'
                     r'xSemaphoreGive\(gSDCardData\.wMutex\);', wtb or ''):
        errs.append('M: WriteToBuffer does not count the bytes it accepted, under wMutex')
    if len(re.findall(r'(?<!uint32_t )\bgSdAcceptedBytes\s*(\+\+|[+\-]?=(?!=))', m)) != 1:
        errs.append('M: gSdAcceptedBytes must be written in exactly one place')
    for name in ('gSdWriteArmSeq', 'gSdPlainArmSeq', 'gSdSessionEndArmSeq'):
        if len(re.findall(r'(?<!uint32_t )\b%s\s*(\+\+|[+\-]?=(?!=))' % name, m)) != 1:
            errs.append('M: %s must be written in exactly one place' % name)
    return errs


def self_test():
    scpi, mgr = read(SCPI), read(MGR)
    ok = True
    if check(scpi, mgr):
        print('self-test: the real tree does not pass:', check(scpi, mgr))
        return 1
    mutants = [
        ('Q arg reader', 'scpi', 'SCPI_OptionalParamInt32(context, &detailArg)', 'SCPI_ParamInt32(context, &detailArg, FALSE)'),
        ('Q -224', 'scpi', 'if (detailArg != 1) {', 'if (detailArg > 1) {'),
        ('Q second write', 'scpi', 'context->interface->write(context, resultStr, len);',
         'context->interface->write(context, resultStr, len);\n    context->interface->write(context, "\\r\\n", 2);'),
        ('Q hand-built', 'scpi', 'size_t len = SdBenchReport_Format(', 'size_t len = 0; (void)SdBenchReport_Format('),
        ('B no snapshot', 'scpi', 'sd_card_manager_GetWriteFile(gSDBenchmarkPath', 'sd_card_manager_GetWriteFile(gOtherPath'),
        ('B no leaf test', 'scpi', '&& SdBenchReport_LeafIsOwn(gSDBenchmarkPath, benchLogFile);', ';'),
        ('B split publish', 'scpi', '        gSDBenchmarkResults.resultAvailable = true;\n        taskEXIT_CRITICAL();',
         '        taskEXIT_CRITICAL();\n        gSDBenchmarkResults.resultAvailable = true;'),
        ('B reset split', 'scpi', "    gSDBenchmarkParts = 0U;\n    taskEXIT_CRITICAL();\n",
         "    taskEXIT_CRITICAL();\n    gSDBenchmarkParts = 0U;\n"),
        ('B reset order', 'scpi', '    taskENTER_CRITICAL();\n    gSDBenchmarkResults.resultAvailable = false;\n',
         '    taskENTER_CRITICAL();\n    gSDBenchmarkResults.totalBytesWritten = 1;\n    gSDBenchmarkResults.resultAvailable = false;\n'),
        ('B parts source', 'scpi', 'SdBenchReport_Parts(benchFirstCounter, endCounter, benchEndGen0, endGen,', 'SdBenchReport_Parts1(benchFirstCounter, endCounter, benchEndGen0, endGen,'),
        ('B arm seq dropped', 'scpi', '                                      benchArmSeq, endArmSeq,', '                                      endArmSeq, endArmSeq,'),
        ('B arm seq late', 'scpi', '    const uint32_t benchArmSeq = sd_card_manager_GetPlainArmSeq();\n',
         '    vTaskDelay(1);\n    const uint32_t benchArmSeq = sd_card_manager_GetPlainArmSeq();\n'),
        ('B arm seq twice', 'scpi', '    // Start benchmark timing\n',
         '    (void)sd_card_manager_GetPlainArmSeq();\n    // Start benchmark timing\n'),
        ('B r4 byte check dropped', 'scpi', '                                      benchAccepted, bytesWritten)',
         '                                      bytesWritten, bytesWritten)'),
        ('B r4 snapshot after arm', 'scpi',
         '    const uint32_t benchAccepted0 = sd_card_manager_GetAcceptedBytes();\n    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_WRITE;',
         '    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_WRITE;\n    const uint32_t benchAccepted0 = sd_card_manager_GetAcceptedBytes();'),
        ('B r4 end read is not a difference', 'scpi',
         '(uint32_t)(sd_card_manager_GetAcceptedBytes() - benchAccepted0);',
         '(uint32_t)(sd_card_manager_GetAcceptedBytes());'),
        ('M r4 not counted', 'mgr', '    gSdAcceptedBytes += (uint32_t)bytesAdded;   /* #1336: under wMutex */\n', ''),
        ('M r4 counted outside the mutex', 'mgr',
         # (#1621: the ring note sits between the count and the give)
         '    gSdAcceptedBytes += (uint32_t)bytesAdded;   /* #1336: under wMutex */\n    sd_NoteRingLevel((uint32_t)CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf),\n                     gSDCardData.wCirbuf.buf_size);   /* #1621 */\n    xSemaphoreGive(gSDCardData.wMutex);\n',
         '    sd_NoteRingLevel((uint32_t)CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf),\n                     gSDCardData.wCirbuf.buf_size);   /* #1621 */\n    xSemaphoreGive(gSDCardData.wMutex);\n    gSdAcceptedBytes += (uint32_t)bytesAdded;   /* #1336: under wMutex */\n'),
        ('M r4 second writer', 'mgr', 'uint32_t sd_card_manager_GetAcceptedBytes(void) {\n',
         'uint32_t sd_card_manager_GetAcceptedBytes(void) {\n    gSdAcceptedBytes = 0U;\n'),
        ('M latch moved', 'mgr', '                gSdSessionEndGen++;\n', ''),
        ('M arm seq not latched', 'mgr', '                gSdSessionEndArmSeq = gSdWriteArmSeq;\n', ''),
        ('M arm unnumbered', 'mgr', '        if ((arm != SD_WRITE_ARM_NONE)\n                || (pSettings->mode == SD_CARD_MANAGER_MODE_WRITE)) {',
         '        if (arm != SD_WRITE_ARM_NONE) {'),
        ('M plain seq second writer', 'mgr', 'uint32_t sd_card_manager_GetPlainArmSeq(void) {',
         'uint32_t sd_card_manager_GetPlainArmSeq(void) {\n    gSdPlainArmSeq = gSdWriteArmSeq;'),
        ('M second writer', 'mgr', 'bool sd_card_manager_StartupDiskFull(void) {',
         'bool sd_card_manager_StartupDiskFull(void) {\n    gSdSessionEndGen = 0U;'),
    ]
    for label, which, old, new in mutants:
        src = scpi if which == 'scpi' else mgr
        if src.count(old) != 1:
            print('  FAIL %s: anchor found %d times' % (label, src.count(old)))
            ok = False
            continue
        mut = src.replace(old, new)
        errs = check(mut, mgr) if which == 'scpi' else check(scpi, mut)
        if not errs:
            print('  FAIL %s: survived' % label)
            ok = False
    print('self-test: %d mutants, %s' % (len(mutants), 'all killed' if ok else 'SURVIVORS'))
    return 0 if ok else 1


def main():
    if '--self-test' in sys.argv[1:]:
        return self_test()
    errs = check(read(SCPI), read(MGR))
    if errs:
        print('FAIL: #1336 SD:BENCHmark? wiring')
        for e in errs:
            print('  - ' + e)
        return 1
    print('OK: #1336 SD:BENCHmark? wiring (query, snapshot, publication, latch)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
