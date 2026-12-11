#!/usr/bin/env python3
"""#1426: pin how SD:FILE and SD:FILE? carry the default-name mode.

test_1366_default_name.c proves SdFile_DefaultRestorable accepts exactly the
names the default-name walk can commit (with either overwrite value). It
cannot prove the firmware ASKS it, with the right arguments, before anything
is committed, or that the getter reports the flag. So this checks:

  in SCPIStorageSD.c, SCPI_StorageSDLoggingSet --
  D1  refuses with `if (defaultAsked && !SdFile_DefaultRestorable(pBuff,
      fileLen, SD_CARD_MANAGER_DEFAULT_FILE,
      sd_card_manager_DefaultNameCount()))`, whose block ends in
      `goto __exit_point;` -- the post-strip operand, the
      walk's own base and bound;
  D2  that refusal comes before the first taskENTER_CRITICAL, so a refused
      command commits nothing;
  D3  `fileIsDefault` is assigned exactly once, `= defaultAsked;`, inside the
      critical section that copies the name (memcpy to ->file), so no reader
      sees the new name with the old mode;
  D4  defaultAsked is `(defaultParam == 1)` and defaultParam is refused unless
      it is 0 or 1;

  in SCPI_StorageSDLoggingGet --
  D5  `isDefault = pSDCardRuntimeConfig->fileIsDefault;` is read inside the
      same critical section as the name, and
  D6  `SCPI_ResultInt32(context, isDefault ? 1 : 0)` follows EVERY overwrite
      result, in both reply branches;

  in sd_card_manager.c --
  D7  sd_card_manager_DefaultNameCount returns SD_CARD_MANAGER_DEFAULT_NAME_MAX,
      the bound sd_ChooseSessionName's walk uses, so the setter accepts
      exactly the names the walk can commit;

  in SCPI_StorageSDLoggingSet again --
  D8  each optional SCPI_ParamInt32 (overwrite, default) that returns false
      is followed by `if (SCPI_ParamErrorOccurred(context))` whose block ends
      in `goto __exit_point;`: a MALFORMED flag ("ON", a quoted "1") fails
      the parse too, and must not be read as an omitted one and committed;

  in sd_card_manager.c, sd_ChooseSessionName --
  D9  inside the critical section that commits the walked name (the memcpy
      to gpSDCardSettings->file), and before that memcpy, a name change
      clears gpSDCardSettings->overwriteExisting: an SD:FILE that committed
      during the open staged a grant for the name being walked AWAY from
      (r2 audit), and it must not ride onto the walked name.

Comments are removed by a small C lexer before anything is matched: these
functions' comments name every identifier above.

Runs inside the host test binary's Makefile recipe, so the behaviour test and
this pin cannot be skipped separately.

    python3 check_1426_sdfile_default_wiring.py
    python3 check_1426_sdfile_default_wiring.py --self-test

Exit 0 = wired. Exit 1 = a finding, printed.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.join(HERE, '..', '..', 'firmware', 'src', 'services')
SCPI_SRC = os.path.join(FW, 'SCPI', 'SCPIStorageSD.c')
MGR_SRC = os.path.join(FW, 'sd_card_services', 'sd_card_manager.c')

SETTER = 'SCPI_StorageSDLoggingSet'
GETTER = 'SCPI_StorageSDLoggingGet'
REFUSAL = re.compile(
    r'if\s*\(\s*defaultAsked\s*&&\s*!\s*SdFile_DefaultRestorable\s*\(\s*pBuff'
    r'\s*,\s*fileLen\s*,\s*SD_CARD_MANAGER_DEFAULT_FILE'
    r'\s*,\s*sd_card_manager_DefaultNameCount\s*\(\s*\)\s*\)\s*\)\s*\{'
    r'([^{}]*)\}')
CRIT_IN = re.compile(r'\btaskENTER_CRITICAL\s*\(\s*\)\s*;')
CRIT_OUT = re.compile(r'\btaskEXIT_CRITICAL\s*\(\s*\)\s*;')


def strip_comments(text):
    """Blank C comments, keeping newlines, leaving literals intact."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c in '"\'':
            q = c
            out.append(c)
            i += 1
            while i < n and text[i] != q:
                if text[i] == '\\' and i + 1 < n:
                    out.append(text[i:i + 2])
                    i += 2
                    continue
                out.append(text[i])
                i += 1
            if i < n:
                out.append(text[i])
                i += 1
        elif text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append('\n' * text.count('\n', i, j))
            i = j
        elif text.startswith('//', i):
            j = text.find('\n', i)
            i = n if j < 0 else j
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def function_body(code, name):
    """The body text of the DEFINITION of `name`, by brace matching."""
    m = re.search(r'\b%s\s*\([^;{]*\)\s*\{' % re.escape(name), code)
    if not m:
        return None
    depth, i = 1, m.end()
    while i < len(code) and depth:
        if code[i] == '{':
            depth += 1
        elif code[i] == '}':
            depth -= 1
        i += 1
    return code[m.end():i - 1]


def critical_sections(body):
    """[(start, end)] of each taskENTER_CRITICAL ... taskEXIT_CRITICAL."""
    out = []
    for m in CRIT_IN.finditer(body):
        e = CRIT_OUT.search(body, m.end())
        if e:
            out.append((m.end(), e.start()))
    return out


def inside(pos, spans):
    return any(a <= pos < b for a, b in spans)


def check(scpi_text, mgr_text):
    findings = []
    code = strip_comments(scpi_text)
    sbody = function_body(code, SETTER)
    gbody = function_body(code, GETTER)
    mcode = strip_comments(mgr_text)
    count = function_body(mcode, 'sd_card_manager_DefaultNameCount')
    walk = function_body(mcode, 'sd_ChooseSessionName')
    for name, body in ((SETTER, sbody), (GETTER, gbody),
                       ('sd_card_manager_DefaultNameCount', count),
                       ('sd_ChooseSessionName', walk)):
        if body is None:
            findings.append('%s: definition not found' % name)
    if findings:
        return findings

    # D1
    refusals = list(REFUSAL.finditer(sbody))
    if len(refusals) != 1:
        findings.append('D1: %d refusal(s) of the form "if (defaultAsked && '
                        '!SdFile_DefaultRestorable(pBuff, fileLen, '
                        'SD_CARD_MANAGER_DEFAULT_FILE, '
                        'sd_card_manager_DefaultNameCount()))" -- want 1'
                        % len(refusals))
    elif not re.search(r'\bgoto\s+__exit_point\s*;\s*$',
                       refusals[0].group(1)):
        findings.append('D1: the refusal block does not end in '
                        '"goto __exit_point;"')
    if len(re.findall(r'\bSdFile_DefaultRestorable\s*\(', sbody)) != 1:
        findings.append('D1: %s must call SdFile_DefaultRestorable exactly '
                        'once' % SETTER)

    # D2
    crit = CRIT_IN.search(sbody)
    if crit is None:
        findings.append('D2: no taskENTER_CRITICAL in %s' % SETTER)
    elif refusals and refusals[0].start() > crit.start():
        findings.append('D2: the default-flag refusal comes after the first '
                        'critical section')

    # D3
    sets = list(re.finditer(r'->\s*fileIsDefault\s*=\s*([^;=][^;]*);', sbody))
    spans = critical_sections(sbody)
    name_copy = [s for s in spans
                 if re.search(r'\bmemcpy\s*\(\s*pSDCardRuntimeConfig\s*->\s*'
                              r'file\s*,', sbody[s[0]:s[1]])]
    if len(sets) != 1 or sets[0].group(1).strip() != 'defaultAsked':
        findings.append('D3: fileIsDefault must be assigned exactly once, '
                        '"= defaultAsked;" (found %s)'
                        % [m.group(1).strip() for m in sets])
    elif not inside(sets[0].start(), name_copy):
        findings.append('D3: fileIsDefault is not written in the critical '
                        'section that copies the name')

    # D4
    if not re.search(r'\bconst\s+bool\s+defaultAsked\s*=\s*\(\s*defaultParam'
                     r'\s*==\s*1\s*\)\s*;', sbody):
        findings.append('D4: defaultAsked is not "(defaultParam == 1)"')
    if not re.search(r'if\s*\(\s*defaultParam\s*!=\s*0\s*&&\s*defaultParam'
                     r'\s*!=\s*1\s*\)\s*\{[^{}]*goto\s+__exit_point\s*;',
                     sbody):
        findings.append('D4: defaultParam outside 0/1 is not refused')

    # D5
    reads = list(re.finditer(r'\bisDefault\s*=\s*pSDCardRuntimeConfig\s*->'
                             r'\s*fileIsDefault\s*;', gbody))
    gspans = [s for s in critical_sections(gbody)
              if re.search(r'\bmemcpy\s*\(\s*snapshot\s*,',
                           gbody[s[0]:s[1]])]
    if len(reads) != 1 or not inside(reads[0].start(), gspans):
        findings.append('D5: the getter does not read fileIsDefault once, in '
                        'the critical section that snapshots the name')

    # D6
    ow = list(re.finditer(r'SCPI_ResultInt32\s*\(\s*context\s*,\s*overwrite'
                          r'\s*\?\s*1\s*:\s*0\s*\)\s*;', gbody))
    dflt = re.compile(r'\s*SCPI_ResultInt32\s*\(\s*context\s*,\s*isDefault'
                      r'\s*\?\s*1\s*:\s*0\s*\)\s*;')
    if len(ow) != 2:
        findings.append('D6: expected the overwrite result in 2 reply '
                        'branches, found %d' % len(ow))
    for m in ow:
        if not dflt.match(gbody, m.end()):
            line = gbody.count('\n', 0, m.start())
            findings.append('D6: an overwrite result (body line %d) is not '
                            'followed by the isDefault result' % line)

    # D7
    if not re.fullmatch(r'\s*return\s*\(\s*unsigned\s*\)\s*'
                        r'SD_CARD_MANAGER_DEFAULT_NAME_MAX\s*;\s*', count):
        findings.append('D7: sd_card_manager_DefaultNameCount does not return '
                        'SD_CARD_MANAGER_DEFAULT_NAME_MAX')
    if not re.search(r'\bSdDefName_WalkSequence\s*\(\s*base\s*,\s*'
                     r'SD_CARD_MANAGER_DEFAULT_NAME_MAX\s*,', walk):
        findings.append('D7: the walk no longer bounds by '
                        'SD_CARD_MANAGER_DEFAULT_NAME_MAX')

    # D9
    choose = walk
    if True:
        cp = re.search(r'\bmemcpy\s*\(\s*gpSDCardSettings\s*->\s*file\s*,'
                       r'\s*chosen\b', choose)
        if cp is None:
            findings.append('D9: the walk\'s commit memcpy was not found')
        else:
            sect = choose[:cp.start()]
            cin = list(CRIT_IN.finditer(sect))
            sect = sect[cin[-1].end():] if cin else ''
            if not cin or CRIT_OUT.search(sect):
                findings.append('D9: the commit memcpy is not inside a '
                                'critical section')
            elif not re.search(
                    r'if\s*\(\s*strncmp\s*\(\s*gpSDCardSettings\s*->\s*file'
                    r'\s*,\s*chosen\s*,[^;{}]*\)\s*!=\s*0\s*\)\s*\{\s*'
                    r'gpSDCardSettings\s*->\s*overwriteExisting\s*=\s*false'
                    r'\s*;\s*\}', sect):
                findings.append('D9: the walk does not withdraw a staged '
                                'grant when it commits a different name, '
                                'before the memcpy, in its section')

    # D8
    for var in ('overwriteParam', 'defaultParam'):
        guard = re.search(
            r'if\s*\(\s*!\s*SCPI_ParamInt32\s*\(\s*context\s*,\s*&\s*'
            + var + r'\s*,\s*FALSE\s*\)\s*\)\s*\{\s*'
            r'if\s*\(\s*SCPI_ParamErrorOccurred\s*\(\s*context\s*\)\s*\)'
            r'\s*\{([^{}]*)\}', sbody)
        if guard is None:
            findings.append('D8: the %s parse does not exit on '
                            'SCPI_ParamErrorOccurred before defaulting' % var)
        elif not re.search(r'\bgoto\s+__exit_point\s*;\s*$', guard.group(1)):
            findings.append('D8: the %s malformed-flag block does not end in '
                            '"goto __exit_point;"' % var)
    return findings


def _read(path):
    with open(path, encoding='utf-8', errors='replace', newline='') as f:
        return f.read()


def self_test():
    """The real sources pass; each mutant fails."""
    scpi, mgr = _read(SCPI_SRC), _read(MGR_SRC)
    ok = True
    real = check(scpi, mgr)
    if real:
        print('SELF-TEST: the real source fails: %s' % real)
        return False
    call = ('SdFile_DefaultRestorable(pBuff, fileLen,')
    commit = 'pSDCardRuntimeConfig->fileIsDefault = defaultAsked;'
    read = 'isDefault = pSDCardRuntimeConfig->fileIsDefault;'
    res = 'SCPI_ResultInt32(context, isDefault ? 1 : 0);'
    ask = 'const bool defaultAsked = (defaultParam == 1);'
    rng = 'if (defaultParam != 0 && defaultParam != 1) {'
    cnt = 'return (unsigned)SD_CARD_MANAGER_DEFAULT_NAME_MAX;'
    for anchor, src in ((call, scpi), (commit, scpi), (read, scpi),
                        (res, scpi), (ask, scpi), (rng, scpi), (cnt, mgr)):
        if anchor not in src:
            print('SELF-TEST: anchor not in the source: %r' % anchor)
            return False
    s = {}
    s['refusal removed'] = scpi.replace(
        'if (defaultAsked\r\n            && !SdFile_DefaultRestorable',
        'if (false\r\n            && !SdFile_DefaultRestorable').replace(
        'if (defaultAsked\n            && !SdFile_DefaultRestorable',
        'if (false\n            && !SdFile_DefaultRestorable')
    err = 'if (SCPI_ParamErrorOccurred(context)) {'
    if scpi.count(err) != 2:
        print('SELF-TEST: want 2 SCPI_ParamErrorOccurred guards, found %d'
              % scpi.count(err))
        return False
    first = scpi.find(err)
    s['overwrite malformed-flag guard removed'] = (
        scpi[:first] + 'if (false) {' + scpi[first + len(err):])
    second = scpi.find(err, first + 1)
    s['default malformed-flag guard removed'] = (
        scpi[:second] + 'if (false) {' + scpi[second + len(err):])
    s['raw operand, not the stripped one'] = scpi.replace(
        call, call.replace('pBuff, fileLen', 'pBuff, 0'))
    s['commit forces false'] = scpi.replace(commit,
                                            commit.replace('defaultAsked',
                                                           'false'))
    s['commit forces true'] = scpi.replace(commit,
                                           commit.replace('defaultAsked',
                                                          'true'))
    s['commit duplicated'] = scpi.replace(commit, commit + ' ' + commit)
    s['getter stops reporting'] = scpi.replace(res, '', 1)
    s['getter reports overwrite twice'] = scpi.replace(
        res, 'SCPI_ResultInt32(context, overwrite ? 1 : 0);')
    s['getter reads outside the section'] = scpi.replace(
        '    ' + read, '').replace(
        'snapshot[sizeof(snapshot) - 1u] = \'\\0\';',
        'snapshot[sizeof(snapshot) - 1u] = \'\\0\'; ' + read, 1)
    s['any value accepted'] = scpi.replace(ask, 'const bool defaultAsked = '
                                           '(defaultParam != 0);')
    s['range refusal removed'] = scpi.replace(rng, 'if (false) {')
    for name, src in s.items():
        if src == scpi:
            print('SELF-TEST: mutant %r did not change the source' % name)
            ok = False
        elif not check(src, mgr):
            print('SELF-TEST: mutant %r PASSED the pin' % name)
            ok = False
    m = {'count returns another bound': mgr.replace(cnt, 'return 999u;')}
    clr = 'gpSDCardSettings->overwriteExisting = false;'
    if mgr.count(clr) < 1 or 'chosen,\n' not in mgr.replace('\r\n', '\n'):
        print('SELF-TEST: D9 anchors not in sd_card_manager.c')
        return False
    m['walk keeps the grant'] = mgr.replace(
        clr, 'gpSDCardSettings->overwriteExisting = true;', 1) \
        if mgr.find(clr) > mgr.find('sd_ChooseSessionName') else mgr
    nl = '\r\n' if '\r\n' in mgr else '\n'
    cmp_ = 'if (strncmp(gpSDCardSettings->file, chosen,'
    i = mgr.find(cmp_)
    j = mgr.find('}', i) + 1
    k = mgr.find(nl, mgr.find('committed = true;', j))
    m['grant cleared at the end of the commit'] = (
        mgr[:i] + mgr[j:k] + nl + mgr[i:j] + mgr[k:]) if i > 0 else mgr
    m['grant cleared after the memcpy'] = (
        mgr[:i] + mgr[j:mgr.find(nl, mgr.find('memcpy(gpSDCardSettings->file, '
                                              'chosen', j))]
        + nl + mgr[i:j]
        + mgr[mgr.find(nl, mgr.find('memcpy(gpSDCardSettings->file, chosen',
                                    j)):]) if i > 0 else mgr
    m['walk bound changed'] = re.sub(
        r'(SdDefName_WalkSequence\(\s*base,\s*)SD_CARD_MANAGER_DEFAULT_NAME_MAX',
        r'\g<1>8u', mgr)
    for name, src in m.items():
        if src == mgr:
            print('SELF-TEST: mutant %r did not change the source' % name)
            ok = False
        elif not check(scpi, src):
            print('SELF-TEST: mutant %r PASSED the pin' % name)
            ok = False
    # The refusal moved after the commit's critical section.
    body_start = scpi.find('int defaultParam = 0;')
    blk_start = scpi.find('    if (defaultAsked', body_start)
    blk_end = scpi.find('}', scpi.find('goto __exit_point;', blk_start)) + 1
    commit_crit = scpi.find('taskENTER_CRITICAL();', blk_end)
    if min(body_start, blk_start, commit_crit) < 0:
        print('SELF-TEST: could not build the moved-refusal mutant')
        ok = False
    else:
        block = scpi[blk_start:blk_end]
        moved = (scpi[:blk_start] + scpi[blk_end:commit_crit + 21]
                 + '\n' + block + scpi[commit_crit + 21:])
        s['refusal after the critical section'] = moved
        if check(moved, mgr) == []:
            print('SELF-TEST: mutant "refusal after the critical section" '
                  'PASSED the pin')
            ok = False
    total = len(s) + len(m)
    print('SELF-TEST: %s (%d mutants)' % ('OK' if ok else 'FAILED', total))
    return ok


def main(argv):
    if argv[1:] == ['--self-test']:
        return 0 if self_test() else 1
    findings = check(_read(SCPI_SRC), _read(MGR_SRC))
    for x in findings:
        print('check_1426: ' + x)
    if not findings:
        print('check_1426: wired (D1-D9)')
    return 1 if findings else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
