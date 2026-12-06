#!/usr/bin/env python3
"""#1365: #1031's error recovery honours the rotation ceiling.

Rotation opens a next part only while
`fileCounter < SD_CARD_MANAGER_MAX_SPLIT_FILES`. Recovery advanced with no
bound, so past part 10063 it opened indices the part-suffix parser cannot
represent (#1124 Residual 9; the foreign-record check that parser served was
later removed by #1367). The fix ends the session when a failure lands at or
past the ceiling. test_1124_overwrite_gate.c models the sequence; this pins
the firmware to that model, in the comment-stripped source:

  (a) right after `errorRemountPending = false;`, and right before the
      `if (continueSession) {` block, there is exactly one
      `if (continueSession && gSDCardData.fileCounter >=
      SD_CARD_MANAGER_MAX_SPLIT_FILES) { ... }` whose body sets
      `gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;` (without it INIT
      remounts and restarts at part 0) and `continueSession = false;`;
  (b) rotation's `willRotate` compares against the SAME macro, so the two
      ceilings cannot drift apart;
  (c) the macro's value equals the model's MODEL_MAX_SPLIT_FILES.

Usage: check_1365_recovery_ceiling.py SOURCE MODEL
       check_1365_recovery_ceiling.py --self-test SOURCE MODEL
"""
import re
import subprocess
import sys

MACRO = 'SD_CARD_MANAGER_MAX_SPLIT_FILES'
CAP = re.compile(
    r'gSDCardData\.errorRemountPending\s*=\s*false\s*;\s*'
    r'if\s*\(\s*continueSession\s*&&\s*gSDCardData\.fileCounter\s*>=\s*'
    + MACRO + r'\s*\)\s*\{(?P<body>[^{}]*)\}\s*'
    r'if\s*\(\s*continueSession\s*\)\s*\{')
MODE_NONE = re.compile(
    r'gpSDCardSettings\s*->\s*mode\s*=\s*SD_CARD_MANAGER_MODE_NONE\s*;')
DISARM = re.compile(r'\bcontinueSession\s*=\s*false\s*;')
ROTATE = re.compile(
    r'willRotate\s*=\s*\(\s*gSDCardData\.fileCounter\s*<\s*' + MACRO + r'\s*\)\s*;')
SRC_VALUE = re.compile(r'^\s*#\s*define\s+' + MACRO + r'\s+(\d+)u?\s*$', re.M)
MODEL_VALUE = re.compile(r'^\s*#\s*define\s+MODEL_MAX_SPLIT_FILES\s+(\d+)u?\s*$',
                         re.M)


def strip_comments(text):
    r = subprocess.run(['cc', '-fpreprocessed', '-E', '-x', 'c', '-'],
                       input=text, capture_output=True, text=True)
    if r.returncode != 0 or not r.stdout.strip():
        sys.exit('check_1365_recovery_ceiling: could not preprocess the source')
    return re.sub(r'^# .*$', '', r.stdout, flags=re.M)


def checks(raw, model):
    src = strip_comments(raw)
    fails = []
    caps = list(CAP.finditer(src))
    if len(caps) != 1:
        fails.append(f'(a) the recovery ceiling stop `if (continueSession && '
                     f'fileCounter >= {MACRO})` between `errorRemountPending = '
                     f'false;` and `if (continueSession)` found {len(caps)}x, '
                     'expected 1 -- recovery would advance past the rotation '
                     'ceiling and out of the part-suffix parser\'s range')
    else:
        body = caps[0].group('body')
        if not MODE_NONE.search(body):
            fails.append('(a) the ceiling stop does not set mode = '
                         'SD_CARD_MANAGER_MODE_NONE -- INIT would remount and '
                         'restart the session at part 0')
        if not DISARM.search(body):
            fails.append('(a) the ceiling stop does not set continueSession = '
                         'false -- the session would continue past the ceiling')
    rot = list(ROTATE.finditer(src))
    if len(rot) != 1:
        fails.append(f'(b) rotation `willRotate = (fileCounter < {MACRO})` found '
                     f'{len(rot)}x, expected 1 -- the two ceilings must be the '
                     'same macro')
    sv = SRC_VALUE.findall(raw)
    mv = MODEL_VALUE.findall(model)
    if len(sv) != 1 or len(mv) != 1 or sv[0] != mv[0]:
        fails.append(f'(c) {MACRO} = {sv} in the firmware but '
                     f'MODEL_MAX_SPLIT_FILES = {mv} in the model -- '
                     'test_1124_overwrite_gate.c no longer describes the '
                     'firmware')
    return fails


MUTANTS = [
    ('the ceiling stop is deleted',
     '                    continueSession = false;\n', ''),
    ('>= becomes >',
     '                        && gSDCardData.fileCounter >= '
     'SD_CARD_MANAGER_MAX_SPLIT_FILES) {\n',
     '                        && gSDCardData.fileCounter > '
     'SD_CARD_MANAGER_MAX_SPLIT_FILES) {\n'),
    ('the stop forgets mode = NONE (INIT would restart at part 0)',
     '                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n'
     '                    continueSession = false;\n',
     '                    continueSession = false;\n'),
    ('rotation compares against a literal instead of the macro',
     '(gSDCardData.fileCounter < SD_CARD_MANAGER_MAX_SPLIT_FILES);',
     '(gSDCardData.fileCounter < 9999u);'),
    ('the ceiling moves without the model',
     '#define SD_CARD_MANAGER_MAX_SPLIT_FILES    9999\n',
     '#define SD_CARD_MANAGER_MAX_SPLIT_FILES    5000\n'),
]


def main():
    if len(sys.argv) == 4 and sys.argv[1] == '--self-test':
        raw = open(sys.argv[2], encoding='utf-8').read().replace('\r\n', '\n')
        model = open(sys.argv[3], encoding='utf-8').read()
        base = checks(raw, model)
        if base:
            print('SELF-TEST: the unmutated source already fails:', *base,
                  sep='\n  ')
            return 1
        bad = 0
        for name, old, new in MUTANTS:
            if raw.count(old) != 1:
                print(f'SELF-TEST: mutant "{name}": anchor found '
                      f'{raw.count(old)}x, expected 1 -- source drifted')
                bad += 1
                continue
            if not checks(raw.replace(old, new), model):
                print(f'SELF-TEST: mutant "{name}" SURVIVED')
                bad += 1
        print(f'check_1365_recovery_ceiling self-test: {len(MUTANTS) - bad}/'
              f'{len(MUTANTS)} mutants killed')
        return 1 if bad else 0
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    raw = open(sys.argv[1], encoding='utf-8').read().replace('\r\n', '\n')
    model = open(sys.argv[2], encoding='utf-8').read()
    fails = checks(raw, model)
    for f in fails:
        print('ERROR: #1365 --', f)
    if not fails:
        print('check_1365_recovery_ceiling: recovery ends the session at the '
              'rotation ceiling, and the model matches the firmware')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
