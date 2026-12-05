#!/usr/bin/env python3
"""#1124 r42: #1031's error recovery advances past an EMPTY part exactly once.

The r41 audit (blind leg) found that a session whose FIRST write fails before
any byte lands ends instead of continuing: the recovery reopened the same part
name, and this PR's overwrite gate refused the session's own empty file as an
existing target. r42 advances the counter past an empty part that a session
start or rotation opened, and keeps the old same-name path for an empty part
that a recovery opened, so a card that fails every write cannot run the counter
up. test_1124_overwrite_gate.c models that rule; this pins the firmware to the
modelled shape, on comment-stripped source (cc -fpreprocessed -E, line markers
dropped), so prose cannot satisfy or trip it:

  (a) the FIRST statement of the recovery's `if (continueSession) {` block is
      `if ((gSDCardData.currentFileBytes > 0) || !gSDCardData.partOpenedByRecovery)
      { gSDCardData.fileCounter++; }`;
  (b) partOpenedByRecovery is assigned from resumedAfterError exactly once,
      as the statement right after `const bool resumedAfterError =
      gSDCardData.resumingAfterError;` (OPEN_FILE, every open);
  (c) every other assignment is `= false`, each directly after a
      `gSDCardData.resumingAfterError = false;` that is NOT OPEN_FILE's consume
      (the init scrub and DEINIT), and there are exactly two of them;
  (d) the field is read nowhere except the condition in (a).

Usage: check_1124_r42_empty_part.py SOURCE
       check_1124_r42_empty_part.py --self-test SOURCE
"""
import re
import subprocess
import sys

FIELD = 'gSDCardData.partOpenedByRecovery'
ADVANCE = re.compile(
    r'if\s*\(\s*continueSession\s*\)\s*\{\s*'
    r'if\s*\(\s*\(\s*gSDCardData\.currentFileBytes\s*>\s*0\s*\)\s*\|\|\s*'
    r'!\s*gSDCardData\.partOpenedByRecovery\s*\)\s*\{\s*'
    r'gSDCardData\.fileCounter\s*\+\+\s*;\s*\}')
OPEN_SET = re.compile(
    r'const\s+bool\s+resumedAfterError\s*=\s*gSDCardData\.resumingAfterError\s*;\s*'
    r'gSDCardData\.partOpenedByRecovery\s*=\s*resumedAfterError\s*;')
RESET = re.compile(
    r'gSDCardData\.resumingAfterError\s*=\s*false\s*;\s*'
    r'gSDCardData\.partOpenedByRecovery\s*=\s*false\s*;')
ASSIGN = re.compile(r'gSDCardData\.partOpenedByRecovery\s*=(?!=)\s*([^;]*);')
ANY = re.compile(r'gSDCardData\.partOpenedByRecovery\b')


def strip_comments(text):
    r = subprocess.run(['cc', '-fpreprocessed', '-E', '-x', 'c', '-'],
                       input=text, capture_output=True, text=True)
    if r.returncode != 0 or not r.stdout.strip():
        sys.exit('check_1124_r42_empty_part: could not preprocess the source')
    return re.sub(r'^#.*$', '', r.stdout, flags=re.M)


def checks(src):
    fails = []
    if not ANY.search(src):
        return ['partOpenedByRecovery not found (NOT EVALUATED) -- the field '
                'was renamed or removed']
    adv = list(ADVANCE.finditer(src))
    if len(adv) != 1:
        fails.append(f'(a) the recovery advance `if ((currentFileBytes > 0) || '
                     f'!partOpenedByRecovery) fileCounter++` as the first '
                     f'statement of `if (continueSession)` found {len(adv)}x, '
                     'expected 1 -- a first write that fails with 0 bytes would '
                     'reopen its own empty part and the gate would end the '
                     'session (r41 audit HIGH)')
    sets = list(OPEN_SET.finditer(src))
    if len(sets) != 1:
        fails.append(f'(b) `partOpenedByRecovery = resumedAfterError` right after '
                     f'OPEN_FILE reads resumingAfterError found {len(sets)}x, '
                     'expected 1 -- without it every empty part looks '
                     'session-opened and a failing card runs the counter up')
    resets = list(RESET.finditer(src))
    if len(resets) != 2:
        fails.append(f'(c) `resumingAfterError = false; partOpenedByRecovery = '
                     f'false;` found {len(resets)}x, expected 2 (init scrub and '
                     'DEINIT)')
    assigns = list(ASSIGN.finditer(src))
    known = ({m.start() + m.group(0).index(FIELD) for m in sets}
             | {m.start() + m.group(0).index(FIELD) for m in resets})
    for m in assigns:
        if m.start() not in known:
            line = src.count('\n', 0, m.start()) + 1
            fails.append(f'(c) unexpected assignment `{m.group(0).strip()}` at '
                         f'preprocessed line {line}')
    reads = [m for m in ANY.finditer(src)
             if not ASSIGN.match(src, m.start())]
    in_adv = {m.start() + m.group(0).index('!') for m in adv}
    for m in reads:
        before = src.rfind('!', 0, m.start())
        if before not in in_adv:
            line = src.count('\n', 0, m.start()) + 1
            fails.append(f'(d) partOpenedByRecovery read at preprocessed line '
                         f'{line}, outside the recovery advance')
    return fails


MUTANTS = [
    ('the advance reverts to bytes-only (the r41 defect)',
     '                    if ((gSDCardData.currentFileBytes > 0)\n'
     '                            || !gSDCardData.partOpenedByRecovery) {\n',
     '                    if (gSDCardData.currentFileBytes > 0) {\n'),
    ('the negation is dropped',
     '                            || !gSDCardData.partOpenedByRecovery) {\n',
     '                            || gSDCardData.partOpenedByRecovery) {\n'),
    ('|| becomes &&',
     '                            || !gSDCardData.partOpenedByRecovery) {\n',
     '                            && !gSDCardData.partOpenedByRecovery) {\n'),
    ('OPEN_FILE stops recording who opened the part',
     '                gSDCardData.partOpenedByRecovery = resumedAfterError;\n', ''),
    ('OPEN_FILE always records a recovery',
     '                gSDCardData.partOpenedByRecovery = resumedAfterError;\n',
     '                gSDCardData.partOpenedByRecovery = true;\n'),
    ('DEINIT keeps a stale flag',
     '            gSDCardData.resumingAfterError = false;\n'
     '            gSDCardData.partOpenedByRecovery = false;\n',
     '            gSDCardData.resumingAfterError = false;\n'),
    ('the init scrub keeps a stale flag',
     '        gSDCardData.resumingAfterError = false;\n'
     '        gSDCardData.partOpenedByRecovery = false;\n',
     '        gSDCardData.resumingAfterError = false;\n'),
]


def main():
    if len(sys.argv) == 3 and sys.argv[1] == '--self-test':
        raw = open(sys.argv[2], encoding='utf-8').read().replace('\r\n', '\n')
        base = checks(strip_comments(raw))
        if base:
            print('SELF-TEST: the unmutated source already fails:', *base, sep='\n  ')
            return 1
        bad = 0
        for name, old, new in MUTANTS:
            if raw.count(old) != 1:
                print(f'SELF-TEST: mutant "{name}": anchor found {raw.count(old)}x, '
                      'expected 1 -- source drifted')
                bad += 1
                continue
            if not checks(strip_comments(raw.replace(old, new))):
                print(f'SELF-TEST: mutant "{name}" SURVIVED')
                bad += 1
        print(f'check_1124_r42_empty_part self-test: {len(MUTANTS) - bad}/'
              f'{len(MUTANTS)} mutants killed')
        return 1 if bad else 0
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    raw = open(sys.argv[1], encoding='utf-8').read().replace('\r\n', '\n')
    fails = checks(strip_comments(raw))
    for f in fails:
        print('ERROR: #1124 r42 --', f)
    if not fails:
        print('check_1124_r42_empty_part: the recovery advances past an empty '
              'session-opened part once, bounded by partOpenedByRecovery')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
