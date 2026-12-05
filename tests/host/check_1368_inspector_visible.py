#!/usr/bin/env python3
"""#1368: the stale-manifest inspector refuses a first line it could not see.

sd_InspectManifestPathOverwritable() decides whether the file at a session's
own manifest path is "one of ours" (CLEAR: remove it before the stream file is
truncated), "something else" (HAZARD: leave it), or "could not tell" (FAULT:
refuse). It classified only the first SD_MANIFEST_LINE_MAX (136) bytes and
never asked whether the first line ended inside them, so a manifest whose
first record is longer read as HAZARD, was left in place, and the stream file
was truncated beside a record still asserting the old size and CRC32.

The fix reads SD_MANIFEST_PEEK_CHUNK (256) bytes and returns FAULT when
SdManifest_FirstLineFullyVisible() says the first line did not end inside a
full read. SdManifest_FirstLineFullyVisible's outcomes are tested in
test_924_sd_manifest.c; this pins the WIRING in the real source, on
comment-stripped text (cc -fpreprocessed -E, line markers dropped), so prose
cannot satisfy or trip it. Inside the body of sd_InspectManifestPathOverwritable:

  (a) the peek buffer is declared `SD_TASK_SCRATCH char peek[SD_MANIFEST_PEEK_CHUNK];`
      exactly once, and no buffer is sized SD_MANIFEST_LINE_MAX. At
      SD_MANIFEST_LINE_MAX a maximum-length record WE wrote would sit at the
      buffer's edge and the FAULT below would refuse an ordinary card; the
      _Static_assert SD_MANIFEST_LINE_MAX < SD_MANIFEST_PEEK_CHUNK is what
      rules that out, and only for this buffer size.
  (b) the read is `SYS_FS_FileRead(probeHandle, peek, sizeof(peek))`, so the
      capacity the check is given is the capacity that was read into.
  (c) `if (!SdManifest_FirstLineFullyVisible(peek, peekRead, sizeof(peek))) {
      ... return SD_INSPECT_FAULT; }` appears exactly once, AFTER the
      `peekRead == (size_t)-1` read-failure return (which it must not mask)
      and BEFORE the SdManifest_FirstLineLooksLikeManifest classification
      (whose HAZARD it exists to pre-empt), and its block contains no other
      return.

Usage: check_1368_inspector_visible.py SOURCE
       check_1368_inspector_visible.py --self-test SOURCE
"""
import re
import subprocess
import sys

FUNC = 'sd_InspectManifestPathOverwritable'
DECL_CHUNK = re.compile(
    r'SD_TASK_SCRATCH\s+char\s+peek\s*\[\s*SD_MANIFEST_PEEK_CHUNK\s*\]\s*;')
DECL_LINE_MAX = re.compile(r'\[\s*SD_MANIFEST_LINE_MAX\s*\]')
READ = re.compile(
    r'peekRead\s*=\s*SYS_FS_FileRead\s*\(\s*probeHandle\s*,\s*peek\s*,'
    r'\s*sizeof\s*\(\s*peek\s*\)\s*\)\s*;')
READ_FAIL = re.compile(
    r'if\s*\(\s*peekRead\s*==\s*\(\s*size_t\s*\)\s*-\s*1\s*\)\s*\{[^{}]*'
    r'return\s+SD_INSPECT_FAULT\s*;\s*\}')
VISIBLE = re.compile(
    r'if\s*\(\s*!\s*SdManifest_FirstLineFullyVisible\s*\(\s*peek\s*,\s*'
    r'peekRead\s*,\s*sizeof\s*\(\s*peek\s*\)\s*\)\s*\)\s*\{([^{}]*)\}')
ANY_VISIBLE = re.compile(r'SdManifest_FirstLineFullyVisible\s*\(')
CLASSIFY = re.compile(r'SdManifest_FirstLineLooksLikeManifest\s*\(\s*peek\s*,')


def strip_comments(text):
    r = subprocess.run(['cc', '-fpreprocessed', '-E', '-x', 'c', '-'],
                       input=text, capture_output=True, text=True)
    if r.returncode != 0 or not r.stdout.strip():
        sys.exit('check_1368_inspector_visible: could not preprocess the source')
    return re.sub(r'^#.*$', '', r.stdout, flags=re.M)


def function_body(src):
    """The brace-matched body of FUNC's DEFINITION, or None."""
    m = re.search(r'static\s+sd_InspectResult\s+' + FUNC +
                  r'\s*\(\s*const\s+char\s*\*\s*path\s*\)\s*\{', src)
    if not m:
        return None
    depth, i = 1, m.end()
    while i < len(src) and depth:
        if src[i] == '{':
            depth += 1
        elif src[i] == '}':
            depth -= 1
        i += 1
    return src[m.end():i - 1] if depth == 0 else None


def checks(src):
    body = function_body(src)
    if body is None:
        return [f'{FUNC} definition not found (NOT EVALUATED) -- renamed, '
                'retyped or removed']
    fails = []
    decls = DECL_CHUNK.findall(body)
    if len(decls) != 1:
        fails.append(f'(a) `SD_TASK_SCRATCH char peek[SD_MANIFEST_PEEK_CHUNK];` '
                     f'found {len(decls)}x, expected 1')
    if DECL_LINE_MAX.search(body):
        fails.append('(a) a buffer sized SD_MANIFEST_LINE_MAX is back in the '
                     'inspector -- a maximum-length record of ours would sit at '
                     'its edge and the visibility FAULT would refuse it (r21)')
    if len(READ.findall(body)) != 1:
        fails.append('(b) `peekRead = SYS_FS_FileRead(probeHandle, peek, '
                     'sizeof(peek));` not found exactly once')
    vis = list(VISIBLE.finditer(body))
    if len(vis) != 1:
        fails.append(f'(c) `if (!SdManifest_FirstLineFullyVisible(peek, peekRead, '
                     f'sizeof(peek))) {{ ... }}` found {len(vis)}x, expected 1 -- '
                     'an over-long first line reads as HAZARD and the truncation '
                     'proceeds beside a stale record (#1368)')
    if len(ANY_VISIBLE.findall(body)) != len(vis):
        fails.append('(c) SdManifest_FirstLineFullyVisible is called with '
                     'arguments other than (peek, peekRead, sizeof(peek))')
    if len(vis) == 1:
        block = vis[0].group(1)
        rets = re.findall(r'return\s+([A-Za-z_]+)\s*;', block)
        if rets != ['SD_INSPECT_FAULT']:
            fails.append(f'(c) the visibility block returns {rets or "nothing"}, '
                         'expected exactly `return SD_INSPECT_FAULT;`')
        rf = READ_FAIL.search(body)
        cl = CLASSIFY.search(body)
        if not rf:
            fails.append('(c) the `peekRead == (size_t)-1` FAULT return is missing')
        elif rf.start() > vis[0].start():
            fails.append('(c) the visibility check runs BEFORE the read-failure '
                         'return -- a failed read would be judged as a short one')
        if not cl:
            fails.append('(c) the SdManifest_FirstLineLooksLikeManifest '
                         'classification is missing')
        elif cl.start() < vis[0].start():
            fails.append('(c) the visibility check runs AFTER the classification '
                         '-- it can no longer pre-empt the HAZARD verdict')
    return fails


ORIG_DECL = '    SD_TASK_SCRATCH char peek[SD_MANIFEST_PEEK_CHUNK];\n'
ORIG_CALL = ('    if (!SdManifest_FirstLineFullyVisible(peek, peekRead, '
             'sizeof(peek))) {\n')
ORIG_RET = ('              (unsigned)sizeof(peek));\n'
            '        return SD_INSPECT_FAULT;\n')
MUTANTS = [
    ('the buffer reverts to SD_MANIFEST_LINE_MAX',
     ORIG_DECL, '    SD_TASK_SCRATCH char peek[SD_MANIFEST_LINE_MAX];\n'),
    ('the visibility check is dropped (condition never true)',
     ORIG_CALL, '    if (0) {\n'),
    ('the check is given SD_MANIFEST_LINE_MAX as the capacity',
     ORIG_CALL, '    if (!SdManifest_FirstLineFullyVisible(peek, peekRead, '
                'SD_MANIFEST_LINE_MAX)) {\n'),
    ('the check returns HAZARD (the pre-#1368 verdict)',
     ORIG_RET, '              (unsigned)sizeof(peek));\n'
               '        return SD_INSPECT_HAZARD;\n'),
    ('the check returns CLEAR',
     ORIG_RET, '              (unsigned)sizeof(peek));\n'
               '        return SD_INSPECT_CLEAR;\n'),
    ('the read uses a literal capacity',
     '    peekRead = SYS_FS_FileRead(probeHandle, peek, sizeof(peek));\n',
     '    peekRead = SYS_FS_FileRead(probeHandle, peek, 136u);\n'),
]


def main():
    if len(sys.argv) == 3 and sys.argv[1] == '--self-test':
        raw = open(sys.argv[2], encoding='utf-8').read().replace('\r\n', '\n')
        base = checks(strip_comments(raw))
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
            if not checks(strip_comments(raw.replace(old, new))):
                print(f'SELF-TEST: mutant "{name}" SURVIVED')
                bad += 1
        # Order mutant: the check moved after the classification. Done on the
        # stripped text so it is a pure reordering of the two statements.
        src = strip_comments(raw)
        body = function_body(src)
        vis = VISIBLE.search(body)
        cl = re.search(r'return\s+SdManifest_FirstLineLooksLikeManifest[^;]*;',
                       body)
        if vis and cl:
            moved = (body[:vis.start()] + body[vis.end():cl.end()]
                     + vis.group(0) + body[cl.end():])
            if not checks(src.replace(body, moved)):
                print('SELF-TEST: mutant "the check moves after the '
                      'classification" SURVIVED')
                bad += 1
        else:
            print('SELF-TEST: order mutant could not be built -- source drifted')
            bad += 1
        total = len(MUTANTS) + 1
        print(f'check_1368_inspector_visible self-test: {total - bad}/{total} '
              'mutants killed')
        return 1 if bad else 0
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    raw = open(sys.argv[1], encoding='utf-8').read().replace('\r\n', '\n')
    fails = checks(strip_comments(raw))
    for f in fails:
        print('ERROR: #1368 --', f)
    if not fails:
        print('check_1368_inspector_visible: the inspector peeks '
              'SD_MANIFEST_PEEK_CHUNK and refuses a first line it could not see')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
