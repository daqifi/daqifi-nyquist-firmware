#!/usr/bin/env python3
"""#1801: pin how SPACe?'s GET_SPACE state uses the free-count write-back.

test_1801_space_writeback.c proves what f_syncvol writes, on the real ff.c.
This pins what that test cannot see, in sd_card_manager.c's GET_SPACE case:
  1. f_syncvol(0U) is called exactly once, on the success path only, AFTER the
     answer is stored (spaceResultValid = true), so a write-back can never
     change what this query reports. It does run before the waiter is
     signalled (sd_OpSignalComplete), so it delays the reply by one sector
     write; the count is saved either way;
  2. its result goes only into a LOG_E condition, never into the answer or
     lastOperationSuccess.
Comments are stripped first, so a commented-out call does not count.
"""
import re
import sys


def strip_comments(src):
    src = re.sub(r'/\*.*?\*/', lambda m: '\n' * m.group(0).count('\n'), src, flags=re.S)
    return re.sub(r'//[^\n]*', '', src)


def main(path):
    src = strip_comments(open(path, encoding='utf-8', errors='replace').read())
    start = src.find('case SD_CARD_MANAGER_PROCESS_STATE_GET_SPACE:\n')
    if start < 0:
        start = src.find('case SD_CARD_MANAGER_PROCESS_STATE_GET_SPACE:')
    end = src.find('case SD_CARD_MANAGER_PROCESS_STATE_COMPUTE_CRC:', start)
    if start < 0 or end < 0:
        print('FAIL: GET_SPACE case not found in', path)
        return 1
    case = src[start:end]
    fails = []
    calls = [m.start() for m in re.finditer(r'\bf_syncvol\s*\(', case)]
    if len(calls) != 1:
        fails.append('f_syncvol called %d times in GET_SPACE (want 1)' % len(calls))
    else:
        call = calls[0]
        pub = case.find('gSDCardData.spaceResultValid = true;')
        els = case.find('} else {')
        if pub < 0 or call < pub:
            fails.append('f_syncvol is not after the answer is published')
        if els >= 0 and call > els:
            fails.append('f_syncvol is not on the success path')
        line = case[case.rfind('\n', 0, call) + 1:case.find('\n', call)]
        if not re.match(r'\s*if\s*\(\s*f_syncvol\s*\(\s*0U\s*\)\s*!=\s*FR_OK\s*\)\s*\{\s*$', line):
            fails.append('f_syncvol result is used for more than a log: %r' % line.strip())
        body = case[case.find('{', call):case.find('}', call) + 1]
        if 'LOG_E(' not in body or re.search(r'spaceResult|lastOperationSuccess', body):
            fails.append('the failure branch must only log: %r' % body)
    if not re.search(r'^extern FRESULT f_syncvol\(BYTE vol\);', src, flags=re.M):
        fails.append('extern declaration of f_syncvol missing')
    for f in fails:
        print('FAIL #1801 wiring:', f)
    if not fails:
        print('OK: #1801 write-back runs after the answer is published and only logs')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
