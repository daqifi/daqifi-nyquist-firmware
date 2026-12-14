#!/usr/bin/env python3
"""#1494: pin that nothing calls BoardData_Set(BOARDDATA_POWER_DATA, ...).

Every caller this tree ever had passed the pointer BoardData_Get returned for
the same id, i.e. the stored struct itself, so the call only memcpys
g_BoardData.PowerData onto itself. The power task (priority 7) can preempt
that copy and update a field, and the rest of the copy then writes the stale
value back over it (#1481 r3 found it in SCPI_SetPowerState; #1494 removes the
three left in the AUTO setters). The fields the setters change are written in
place, so the call has no job to do.

There is no legitimate caller left, so the pin is simple: the id never appears
as BoardData_Set's first argument in any .c or .h under firmware/src
(comments stripped; vendor trees excluded). Headers count: an inline helper
in BoardData.h wrapping the call would otherwise evade it (fw#1496 r1). A new caller that genuinely copies a SEPARATE struct in would
have to update this check, which is the point: it must show that the power
task cannot be mid-update when it does.

    python3 check_1494_no_power_self_copy.py [--self-test]
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2] / 'firmware' / 'src'
# Vendor and generated trees: not ours, and they never see tBoardData.
EXCLUDE = ('third_party', 'libraries', 'config')
CALL_RE = re.compile(r'\bBoardData_Set\s*\(\s*BOARDDATA_POWER_DATA\b')


def strip_comments(text):
    """Comments blanked, line numbers kept."""
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)),
                  text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def calls(text):
    """-> [line numbers] of BoardData_Set(BOARDDATA_POWER_DATA, ...) in code."""
    code = strip_comments(text)
    return [code.count('\n', 0, m.start()) + 1 for m in CALL_RE.finditer(code)]


SUFFIXES = ('.c', '.h')


def sources():
    for p in sorted(q for q in ROOT.rglob('*') if q.suffix in SUFFIXES
                    and q.is_file()):
        rel = p.relative_to(ROOT)
        if rel.parts and rel.parts[0] in EXCLUDE:
            continue
        yield p, rel


def self_test():
    rows = [
        ('a one-line call is found',
         calls('x;\n    BoardData_Set(BOARDDATA_POWER_DATA, 0, p);\n'), [2]),
        ('a call split across lines is found',
         calls('BoardData_Set(\n        BOARDDATA_POWER_DATA,\n        0, p);'),
         [1]),
        ('a call inside a block comment is not',
         calls('/* No BoardData_Set(BOARDDATA_POWER_DATA, ...) here */'), []),
        ('a call inside a line comment is not',
         calls('// BoardData_Set(BOARDDATA_POWER_DATA, 0, p);'), []),
        ('another id is not',
         calls('BoardData_Set(BOARDDATA_WIFI_SETTINGS, 0, p);'), []),
        ('a Get of the id is not',
         calls('p = BoardData_Get(BOARDDATA_POWER_DATA, 0);'), []),
        ('a longer id sharing the prefix is not',
         calls('BoardData_Set(BOARDDATA_POWER_DATA_X, 0, p);'), []),
    ]
    bad = 0
    for label, got, want in rows:
        ok = got == want
        bad += not ok
        print('%-4s %-45s -> %r' % ('ok' if ok else 'FAIL', label, got))
    # The scan must actually reach the file the callers lived in, and the
    # header an inline wrapper would most naturally live in (fw#1496 r1).
    seen = {rel.as_posix() for _, rel in sources()}
    for must in ('services/SCPI/SCPIInterface.c', 'state/data/BoardData.h'):
        reach = must in seen
        bad += not reach
        print('%-4s %-45s -> %r' % ('ok' if reach else 'FAIL',
                                     'the scan covers ' + must, reach))
    vendor = any(rel.parts[0] in EXCLUDE for _, rel in sources())
    bad += vendor
    print('%-4s %-45s -> %r' % ('ok' if not vendor else 'FAIL',
                                 'no vendor tree is scanned', not vendor))
    return bad


def main():
    if '--self-test' in sys.argv[1:]:
        sys.exit(1 if self_test() else 0)
    found = []
    for p, rel in sources():
        for ln in calls(p.read_text(encoding='utf-8', errors='replace')):
            found.append('%s:%d' % (rel, ln))
    if found:
        print('#1494: BoardData_Set(BOARDDATA_POWER_DATA, ...) copies the stored '
              'power struct onto itself; write the field in place instead:')
        for f in found:
            print('  ' + f)
        sys.exit(1)
    print('#1494: no BoardData_Set(BOARDDATA_POWER_DATA, ...) in firmware/src')


if __name__ == '__main__':
    main()
