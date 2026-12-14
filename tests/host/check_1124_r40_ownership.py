#!/usr/bin/env python3
"""#1124 r40 finding 1: pin the structure the gate model's
`ownershipOutlivesHandle` rests on, against the REAL sd_card_manager.c.

The model (test_1124_overwrite_gate.c) asserts what the gate DECIDES for a
session continuing after #1031's error recovery. These checks assert that the
firmware still has the shape that model describes:

  1. the gate claims an owned manifest AFTER the stat, by SIZE, and before the
     not-ours refusal and the stale-manifest removal -- so an owned manifest is
     never removed, and an unreadable name still fails closed first. Since
     #1422 (operator ruling 2026-12-11) the size claimed is "no LONGER than our
     own writes can have left it" (manifestBytesClaim), or any size while
     nothing is durable yet: a shorter file is what a card drop leaves. A
     longer one, once something is durable, still refuses before the grant can
     remove it;
  2. ownership is set only by a successful CREATE in sd_OpenSessionManifest;
  3. ownership is cleared at exactly the places manifestOpenAttempted is;
  4. the recovery reopen opens WRITE (which truncates) only when nothing of
     the manifest is durable yet, and READ_PLUS otherwise (#1422: every record
     since is held for the rewrite); it checks the size against the durable
     boundary and the most our own writes can have left (manifestBytesClaim);
  5. recovery arms the reopen, and the reopen has exactly one call site;
  6. both manifest write paths count the bytes that landed (since #1422 they
     live in sd_WriteManifestRecord, which the append and the rewrite share).

Usage: check_1124_r40_ownership.py SOURCE      -- the gate
       check_1124_r40_ownership.py --self-test SOURCE
                                               -- prove each check fails on a
                                                  mutant of SOURCE
Comments are stripped by the C preprocessor (cc -fpreprocessed -E), the same
way the Makefile's pins read the source, so prose cannot satisfy a check.
"""
import subprocess
import sys


def strip_comments(text):
    r = subprocess.run(['cc', '-fpreprocessed', '-E', '-x', 'c', '-'],
                       input=text, capture_output=True, text=True)
    if r.returncode != 0 or not r.stdout.strip():
        sys.exit('check_1124_r40_ownership: could not preprocess the source')
    return r.stdout


def body(src, signature):
    i = src.find(signature)
    if i < 0:
        return None
    j = src.find('{', i)
    depth = 0
    for k in range(j, len(src)):
        if src[k] == '{':
            depth += 1
        elif src[k] == '}':
            depth -= 1
            if depth == 0:
                return src[j:k + 1]
    return None


def checks(src):
    """Return a list of failure strings (empty = pass)."""
    fails = []
    gate = body(src, 'static bool sd_TargetSafeToOpenForWrite(const char *dataPath)')
    if gate is None:
        return ['1: sd_TargetSafeToOpenForWrite not found (NOT EVALUATED)']
    i_stat = gate.find('SYS_FS_FileStat(target, &mst)')
    i_own = gate.find('if (gSDCardData.manifestOwnedBySession)')
    i_size = gate.find('mst.fsize <= gSDCardData.manifestBytesClaim')
    i_notours = gate.find('if (!overwriteAsked)', i_stat if i_stat >= 0 else 0)
    i_rm = gate.find('sd_RemoveStaleManifestAt(target)')
    if min(i_stat, i_own, i_size, i_notours, i_rm) < 0 \
            or not (i_stat < i_own < i_size < i_notours < i_rm):
        fails.append('1: the gate no longer claims an OWNED manifest by size, '
                     'after the stat and before the not-ours refusal and the '
                     f'removal (offsets stat={i_stat} own={i_own} size={i_size} '
                     f'notours={i_notours} remove={i_rm})')
    elif 'return false;' not in gate[i_size:i_notours]:
        fails.append('1: an owned manifest LONGER than we wrote no longer '
                     'refuses before the grant can remove it')

    opener = body(src, 'static void sd_OpenSessionManifest(void)')
    if opener is None:
        fails.append('2: sd_OpenSessionManifest not found (NOT EVALUATED)')
    else:
        i_open = opener.find('SYS_FS_FileOpen(path, SYS_FS_FILE_OPEN_WRITE)')
        i_set = opener.find('gSDCardData.manifestOwnedBySession = true;')
        if i_open < 0 or i_set < i_open:
            fails.append('2: ownership is no longer set after the successful CREATE')
    if src.count('manifestOwnedBySession = true;') != 1:
        fails.append('2: ownership is set in %d places (expect 1, the create)'
                     % src.count('manifestOwnedBySession = true;'))

    n_own = src.count('gSDCardData.manifestOwnedBySession = false;')
    n_att = src.count('gSDCardData.manifestOpenAttempted = false;')
    if not (n_own == n_att == 2):
        fails.append(f'3: ownership cleared {n_own}x, manifestOpenAttempted '
                     f'cleared {n_att}x (expect 2 and 2, at the same places)')

    resume = body(src, 'sd_ResumeSessionManifest(void)')
    if resume is None:
        fails.append('4: sd_ResumeSessionManifest not found (NOT EVALUATED)')
    else:
        flat_r = ' '.join(resume.split())
        opener_r = ('SYS_FS_HANDLE h = SYS_FS_FileOpen(path, (durable == 0u) '
                    '? SYS_FS_FILE_OPEN_WRITE : SYS_FS_FILE_OPEN_READ_PLUS);')
        if opener_r not in flat_r or flat_r.count('SYS_FS_FILE_OPEN_WRITE') != 1:
            fails.append('4: the recovery reopen can TRUNCATE a manifest with '
                         'durable records (must open WRITE only when nothing '
                         'is durable, READ_PLUS otherwise)')
        if '((uint32_t)size <= gSDCardData.manifestBytesClaim)' not in flat_r \
                or '((uint32_t)size >= durable)' not in flat_r:
            fails.append('4: the recovery reopen no longer checks the size '
                         'against the durable boundary and manifestBytesClaim')

    flat = ' '.join(src.split())
    if 'gSDCardData.manifestResumePending = gSDCardData.manifestOwnedBySession;' not in flat:
        fails.append('5: recovery no longer arms the reopen from ownership')
    if src.count('sd_ResumeSessionManifest();') != 1:
        fails.append('5: sd_ResumeSessionManifest has %d call sites (expect 1)'
                     % src.count('sd_ResumeSessionManifest();'))

    app = body(src, 'bool countLine) {')
    if app is None:
        fails.append('6: sd_WriteManifestRecord not found (NOT EVALUATED)')
    elif app.count('gSDCardData.manifestBytes +=') != 2:
        fails.append('6: manifestBytes is counted at %d write sites (expect 2: '
                     'the record and its terminator)'
                     % app.count('gSDCardData.manifestBytes +='))
    return fails


MUTANTS = [
    ('own block removed',
     'if (gSDCardData.manifestOwnedBySession) {', 'if (0) {'),
    ('size not checked',
     '(mst.fsize <= gSDCardData.manifestBytesClaim)', '(1)'),
    ('wrong size falls through to the removal',
     'LOG_E("[SD1124] notours resumed \'%s\'", target);\n        return false;',
     'LOG_E("[SD1124] notours resumed \'%s\'", target);'),
    ('ownership never set',
     'gSDCardData.manifestOwnedBySession = true;', ';'),
    ('one ownership reset dropped',
     '                gSDCardData.manifestOwnedBySession = false;\n', ''),
    ('reopen truncates',
     ': SYS_FS_FILE_OPEN_READ_PLUS);', ': SYS_FS_FILE_OPEN_WRITE);'),
    ('reopen skips the size check',
     '&& ((uint32_t)size <= gSDCardData.manifestBytesClaim)', ''),
    ('reopen skips the durable check',
     '&& ((uint32_t)size >= durable)', ''),
    ('recreate when records are durable',
     'SYS_FS_FileOpen(path, (durable == 0u)', 'SYS_FS_FileOpen(path, (1)'),
    ('recovery does not arm the reopen',
     'gSDCardData.manifestResumePending =\n                            gSDCardData.manifestOwnedBySession;',
     'gSDCardData.manifestResumePending = false;'),
    ('terminator not counted',
     'gSDCardData.manifestBytes += (uint32_t)sizeof(nl);', ';'),
]


def main():
    if len(sys.argv) == 3 and sys.argv[1] == '--self-test':
        raw = open(sys.argv[2], encoding='utf-8').read()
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
        print(f'check_1124_r40_ownership self-test: {len(MUTANTS) - bad}/'
              f'{len(MUTANTS)} mutants killed')
        return 1 if bad else 0
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    fails = checks(strip_comments(open(sys.argv[1], encoding='utf-8').read()))
    for f in fails:
        print('ERROR: #1124 r40 finding 1 --', f)
    if not fails:
        print('check_1124_r40_ownership: 6 structural claims hold')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
