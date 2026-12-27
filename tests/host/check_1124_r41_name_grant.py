#!/usr/bin/env python3
"""#1124 r41: every write of the SD logging target NAME decides the overwrite
grant in the SAME critical section.

The r40 audit found SYST:STOR:SD:BENCHmark replacing the target name without
clearing a ",1" staged for the previous name, so the grant transferred to a
file nobody authorised (the benchmark's own name). SD:DIRectory has withdrawn
the grant on a directory change since r19; SD:FILE sets it with the name it
qualifies. The rule all three now follow, and that this pins for every writer
present and future, is: wherever SCPIStorageSD.c copies a name into
`<settings>->file`, the enclosing taskENTER_CRITICAL()/taskEXIT_CRITICAL()
span also assigns `<settings>->overwriteExisting`. No site is exempted by
name, so a new writer that forgets the grant fails here.

A name write is a memcpy / memmove / strcpy / strncpy / snprintf whose
DESTINATION is `X->file` (the first argument), on comment-stripped source
(cc -fpreprocessed -E), so prose cannot satisfy or trip the check.

Usage: check_1124_r41_name_grant.py SOURCE
       check_1124_r41_name_grant.py --self-test SOURCE
"""
import re
import subprocess
import sys

WRITE = re.compile(r'\b(memcpy|memmove|strcpy|strncpy|snprintf)\s*\(\s*(\w+)\s*->\s*file\s*,')
ENTER = 'taskENTER_CRITICAL();'
EXIT = 'taskEXIT_CRITICAL();'


def strip_comments(text):
    r = subprocess.run(['cc', '-fpreprocessed', '-E', '-x', 'c', '-'],
                       input=text, capture_output=True, text=True)
    if r.returncode != 0 or not r.stdout.strip():
        sys.exit('check_1124_r41_name_grant: could not preprocess the source')
    return r.stdout


def checks(src):
    """Return (number of name writes, list of failure strings)."""
    fails = []
    sites = list(WRITE.finditer(src))
    if not sites:
        return 0, ['no write of <settings>->file found (NOT EVALUATED) -- '
                   'the source or this pattern drifted']
    for m in sites:
        line = src.count('\n', 0, m.start()) + 1
        enter = src.rfind(ENTER, 0, m.start())
        last_exit = src.rfind(EXIT, 0, m.start())
        if enter < 0 or last_exit > enter:
            fails.append(f'name write at preprocessed line {line} '
                         f'({m.group(0)}...) is not inside a critical section')
            continue
        end = src.find(EXIT, m.end())
        if end < 0:
            fails.append(f'name write at preprocessed line {line}: no '
                         'taskEXIT_CRITICAL() after it')
            continue
        span = src[enter:end]
        grant = re.search(r'\b' + re.escape(m.group(2)) +
                          r'\s*->\s*overwriteExisting\s*=[^=]', span)
        if not grant:
            fails.append(f'name write at preprocessed line {line} '
                         f'({m.group(0)}...) does not decide '
                         f'{m.group(2)}->overwriteExisting in the same critical '
                         'section -- a ",1" staged for the previous name would '
                         'transfer to this one (the r40 SD:BENCHmark HIGH)')
    return len(sites), fails


MUTANTS = [
    ('benchmark swap keeps the grant (the r40 defect)',
     '    pSDCardRuntimeConfig->overwriteExisting = false;\n    taskEXIT_CRITICAL();\n'
     '    logFileClobbered = true;',
     '    taskEXIT_CRITICAL();\n    logFileClobbered = true;'),
    ('benchmark clears the grant OUTSIDE the critical section',
     '    pSDCardRuntimeConfig->overwriteExisting = false;\n    taskEXIT_CRITICAL();\n'
     '    logFileClobbered = true;',
     '    taskEXIT_CRITICAL();\n    pSDCardRuntimeConfig->overwriteExisting = false;\n'
     '    logFileClobbered = true;'),
    ('exit restore drops its clear',
     '            /* #1124 r41: the restored name carries no grant (see the swap). */\n'
     '            pSDCardRuntimeConfig->overwriteExisting = false;\n', ''),
    # The named form's grant (the bare form also writes overwriteAsked, so the
    # anchor carries the comment line above the named form's write; #1629).
    ('SD:FILE stops setting the grant with the name',
     'must be one write. */\n'
     '            pSDCardRuntimeConfig->overwriteExisting = overwriteAsked;\n        }\n',
     'must be one write. */\n        }\n'),
    ('a comparison is not an assignment',
     '    pSDCardRuntimeConfig->overwriteExisting = false;\n    taskEXIT_CRITICAL();\n'
     '    logFileClobbered = true;',
     '    (void)(pSDCardRuntimeConfig->overwriteExisting == false);\n'
     '    taskEXIT_CRITICAL();\n    logFileClobbered = true;'),
]


def main():
    if len(sys.argv) == 3 and sys.argv[1] == '--self-test':
        raw = open(sys.argv[2], encoding='utf-8').read().replace('\r\n', '\n')
        n, base = checks(strip_comments(raw))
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
            if not checks(strip_comments(raw.replace(old, new)))[1]:
                print(f'SELF-TEST: mutant "{name}" SURVIVED')
                bad += 1
        print(f'check_1124_r41_name_grant self-test: {len(MUTANTS) - bad}/'
              f'{len(MUTANTS)} mutants killed')
        return 1 if bad else 0
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    n, fails = checks(strip_comments(open(sys.argv[1], encoding='utf-8').read()))
    for f in fails:
        print('ERROR: #1124 r41 --', f)
    if not fails:
        print(f'check_1124_r41_name_grant: all {n} target-name writes decide the '
              'overwrite grant in the same critical section')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
