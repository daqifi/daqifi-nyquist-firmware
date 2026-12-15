#!/usr/bin/env python3
"""#1386: pin how the SD file operand is wired to Util/SdOperand.h.

test_1386_sd_operand.c tests the limit and the path rules against the real
naming code. This checks the firmware applies them where the guarantee
depends on it:

  S  SCPI_StorageSDCrcStart, SCPI_StorageSDGetData, SCPI_StorageSDDelete each
     refuse `fileLen > SdOperand_Limit(rooted)` AFTER the operand resolution
     (#1387 SD_ResolveOperand: the configured-directory strip, or the
     rooted form) and BEFORE both the path rules (SD_ValidatePathParam) and the copy into
     opFile, and none of them still compares the operand against the old
     40-character SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX.
  G  SD:GET's length refusal releases its claim and pushes -224 (it used to
     push nothing, leaving libscpi's generic -200).
  V  SD_ValidatePathParam is the header's SdOperand_ValidatePath and nothing
     else, so the host test compiles the rules the device runs.
  H  sd_card_manager.h sizes opFile with SD_OPERAND_ROOTED_MAX (#1387).
  M  sd_card_manager.c: the INIT name check lets an operand reach
     SdOperand_Limit(opRooted) (a logging name keeps the 40 limit), and the constants
     SdOperand.h restates are _Static_assert-ed against the manager's own.

#1387 (the root-anchored "/<path>" operand) adds the R rows:

  R1 each of the three sites writes `opRooted = rooted` right after its opFile
     copy, and SD:GET's no-operand path (the logging target) writes
     `opRooted = false`, so a rooted operand cannot leak into the next op.
  R2 SD_ResolveOperand: a rooted operand drops ONE '/' and sets *pRooted;
     anything else gets the #747 strip.
  R3 sd_card_manager.c builds the READ/CRC and the DELETE paths through
     sd_OperandPath (twice, nowhere else), whose rooted branch uses opFile
     alone, and no snprintf there still joins `directory` with `opFile`.
  R4 SD:FILE refuses (-224) a rooted path that does not name the configured
     directory, instead of re-resolving it.
  R5 SD:GET refuses (-224) a bare "/" (a rooted operand that is empty after
     its '/') before anything else, instead of taking the no-operand fallback
     that reads the configured logging file (#1387 audit r1).

Textual, like the other check_*.py pins: it can be fooled by a deliberate
rewrite, and is here to catch an honest edit that drops a call. --self-test
proves each pin fails when its line is changed in the real source.
"""
import os
import re
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
SCPI = os.path.join(ROOT, 'firmware', 'src', 'services', 'SCPI', 'SCPIStorageSD.c')
MGR = os.path.join(ROOT, 'firmware', 'src', 'services', 'sd_card_services', 'sd_card_manager.c')
HDR = os.path.join(ROOT, 'firmware', 'src', 'services', 'sd_card_services', 'sd_card_manager.h')

SITES = {
    'CRC': 'scpi_result_t SCPI_StorageSDCrcStart(scpi_t * context)',
    'GET': 'scpi_result_t SCPI_StorageSDGetData(scpi_t * context)',
    'DELete': 'scpi_result_t SCPI_StorageSDDelete(scpi_t * context)',
}
LIMIT = 'fileLen > SdOperand_Limit(rooted)'
STRIP = 'SD_ResolveOperand(pBuff, &fileLen'
VALID = 'SD_ValidatePathParam(pBuff, fileLen, true)'
COPY = 'memcpy(pSDCardRuntimeConfig->opFile, pBuff, fileLen)'


def read(p):
    with open(p, encoding='utf-8', newline='') as f:
        return f.read().replace('\r\n', '\n')


def strip_comments(t):
    t = re.sub(r'/\*.*?\*/', lambda m: '\n' * m.group(0).count('\n'), t, flags=re.S)
    return re.sub(r'//[^\n]*', '', t)


def body(text, signature):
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


def check(scpi_text, mgr_text, hdr_text):
    errs = []
    s = strip_comments(scpi_text)
    m = strip_comments(mgr_text)
    h = strip_comments(hdr_text)

    for name, sig in SITES.items():
        b = body(s, sig)
        if b is None:
            errs.append(f'S: {name}: function not found')
            continue
        if b.count(LIMIT) != 1:
            errs.append(f'S: {name}: {LIMIT} is not tested exactly once')
            continue
        pos = {k: b.find(v) for k, v in (('strip', STRIP), ('limit', LIMIT),
                                          ('valid', VALID), ('copy', COPY))}
        if min(pos.values()) < 0:
            errs.append(f'S: {name}: missing one of the strip / limit / path rules / opFile copy')
        elif not (pos['strip'] < pos['limit'] < pos['valid'] < pos['copy']):
            errs.append(f'S: {name}: not strip, then limit, then path rules, then the opFile copy')
        if 'SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX' in re.sub(
                r'snprintf\(pSDCardRuntimeConfig->opFile[^;]*;', '', b):
            errs.append(f'S: {name}: still compares against the old 40-character limit')
        if not re.search(r'if \((?:fileLen == 0 \|\| )?fileLen > SdOperand_Limit\(rooted\)\) \{', b):
            errs.append(f'S: {name}: the length test is not a refusal branch')

    g = body(s, SITES['GET'])
    if g is not None:
        mm = re.search(r'if \(fileLen > SdOperand_Limit\(rooted\)\) \{(.*?)goto __exit_point;', g, re.S)
        if not mm:
            errs.append('G: GET has no length refusal that exits')
        else:
            br = mm.group(1)
            if 'sd_card_manager_ReleaseClaim();' not in br:
                errs.append('G: GET\'s length refusal does not release its claim')
            if 'SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);' not in br:
                errs.append('G: GET\'s length refusal does not push -224')

    v = body(s, 'static bool SD_ValidatePathParam(const char *p, size_t len, bool isFileName)')
    if v is None or re.sub(r'\s+', ' ', v).strip() != '{ return SdOperand_ValidatePath(p, len, isFileName); }':
        errs.append('V: SD_ValidatePathParam is not exactly SdOperand_ValidatePath')

    if not re.search(r'char opFile\[SD_OPERAND_ROOTED_MAX \+ 1\];', h):
        errs.append('H: opFile is not sized SD_OPERAND_ROOTED_MAX + 1')

    if not re.search(r'strlen\(opName\) <= \(isTransientOp\s*\?\s*SdOperand_Limit\(gpSDCardSettings->opRooted\)\s*'
                     r':\s*\(size_t\)SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX\)', m):
        errs.append('M: the INIT name check does not let an operand reach SdOperand_Limit(opRooted)')
    # ---- #1387 R rows ----
    for name, sig in SITES.items():
        b = body(s, sig)
        if b is None:
            continue
        ci = b.find(COPY)
        ri = b.find('pSDCardRuntimeConfig->opRooted = rooted;')
        if b.count('pSDCardRuntimeConfig->opRooted = rooted;') != 1 or ri < ci:
            errs.append(f'R1: {name}: opRooted is not written once, after the opFile copy')
    g = body(s, SITES['GET'])
    if g is not None and 'pSDCardRuntimeConfig->opRooted = false;' not in g:
        errs.append('R1: GET\'s no-operand path does not clear opRooted')
    r = body(s, 'static const char* SD_ResolveOperand(const char *p, size_t *pLen,')
    if r is None:
        errs.append('R2: SD_ResolveOperand not found')
    else:
        rr = re.sub(r'\s+', ' ', r)
        if ('*pRooted = SdOperand_IsRooted(p, *pLen);' not in rr
                or 'if (*pRooted) { (*pLen)--; return p + 1; }' not in rr
                or 'return SD_StripConfiguredDir(p, pLen, directory);' not in rr):
            errs.append('R2: SD_ResolveOperand is not "drop one /, else the strip"')
    op = body(m, 'static int sd_OperandPath(char *out, size_t outLen,')
    if op is None or 'if (cfg->opRooted) { return snprintf(out, outLen, "%s", cfg->opFile); }' \
            not in re.sub(r'\s+', ' ', op):
        errs.append('R3: sd_OperandPath has no rooted branch that uses opFile alone')
    if m.count('sd_OperandPath(gSDCardData.filePath,') != 2:
        errs.append('R3: the READ/CRC and DELETE paths are not both built by sd_OperandPath')
    if re.search(r'snprintf\([^;]*gpSDCardSettings->opFile', m):
        errs.append('R3: a path is still joined from directory and opFile by hand')
    f = body(s, 'scpi_result_t SCPI_StorageSDLoggingSet(scpi_t * context)')
    if f is None or not re.search(
            r'if \(staged == afterRoot\) \{[^}]*SCPI_ErrorPush\(context, '
            r'SCPI_ERROR_ILLEGAL_PARAMETER_VALUE\);[^}]*goto __exit_point;', f):
        errs.append('R4: SD:FILE does not refuse a rooted path outside SD:DIRectory')
    g = body(s, 'scpi_result_t SCPI_StorageSDGetData(scpi_t * context)')
    if g is None or not re.search(
            r'SD_ResolveOperand\(pBuff, &fileLen, pSDCardRuntimeConfig->directory, &rooted\);\s*'
            r'if \(rooted && fileLen == 0u\) \{\s*SCPI_ErrorPush\(context, '
            r'SCPI_ERROR_ILLEGAL_PARAMETER_VALUE\);\s*result = SCPI_RES_ERR;\s*goto __exit_point;', g):
        errs.append('R5: SD:GET does not refuse a bare "/" before its no-operand fallback')

    for a in (r'SD_CARD_MANAGER_MAX_BUCKET <= 999999u',
              r'SD_CARD_MANAGER_MAX_SPLIT_FILES <= 9999',
              r'SD_OPERAND_LEGACY_MAX == SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX',
              r'SD_OPERAND_DIR_MAX == SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX'):
        if not re.search(r'_Static_assert\(' + re.escape(a), m):
            errs.append(f'M: missing _Static_assert({a}, ...)')
    return errs


MUTANTS = [
    # (label, file, old, new) -- each must make check() fail
    ('CRC reverts to the 40 limit', 'scpi',
     '    if (fileLen == 0 || fileLen > SdOperand_Limit(rooted)) {\n        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);\n        return SCPI_RES_ERR;',
     '    if (fileLen == 0 || fileLen > SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX) {\n        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);\n        return SCPI_RES_ERR;'),
    ('DELete reverts to the 40 limit', 'scpi',
     '    if (fileLen == 0 || fileLen > SdOperand_Limit(rooted)) {\n        LOG_E("SD:DELete',
     '    if (fileLen == 0 || fileLen > SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX) {\n        LOG_E("SD:DELete'),
    ('GET reverts to the 40 limit', 'scpi',
     '        if (fileLen > SdOperand_Limit(rooted)) {\n            sd_card_manager_ReleaseClaim();',
     '        if (fileLen > SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX) {\n            sd_card_manager_ReleaseClaim();'),
    ('GET pushes no error', 'scpi',
     '(unsigned)fileLen, (unsigned)SdOperand_Limit(rooted));\n            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);',
     '(unsigned)fileLen, (unsigned)SdOperand_Limit(rooted));'),
    ('GET keeps the claim', 'scpi',
     '        if (fileLen > SdOperand_Limit(rooted)) {\n            sd_card_manager_ReleaseClaim();  /* #829 release */',
     '        if (fileLen > SdOperand_Limit(rooted)) {'),
    ('DELete tests the length after the path rules', 'scpi',
     '    if (fileLen == 0 || fileLen > SdOperand_Limit(rooted)) {\n        LOG_E("SD:DELete',
     '    if (!SD_ValidatePathParam(pBuff, fileLen, true) && (fileLen == 0 || fileLen > SdOperand_Limit(rooted))) {\n        LOG_E("SD:DELete'),
    ('the validator wrapper adds a rule', 'scpi',
     '    return SdOperand_ValidatePath(p, len, isFileName);',
     '    return (len <= 40u) && SdOperand_ValidatePath(p, len, isFileName);'),
    ('opFile back to 40', 'hdr',
     'char opFile[SD_OPERAND_ROOTED_MAX + 1];',
     'char opFile[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];'),
    ('INIT check back to 40', 'mgr',
     '? SdOperand_Limit(gpSDCardSettings->opRooted)',
     '? (size_t)SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX'),
    ('bucket assert dropped', 'mgr',
     '_Static_assert(SD_CARD_MANAGER_MAX_BUCKET <= 999999u,',
     '_Static_assert(1,'),
    ('#1387 CRC forgets opRooted', 'scpi',
     '    pSDCardRuntimeConfig->opFile[fileLen] = \'\\0\';\n    pSDCardRuntimeConfig->opRooted = rooted;   /* #1387 */\n    /* Suspension',
     '    pSDCardRuntimeConfig->opFile[fileLen] = \'\\0\';\n    /* Suspension'),
    ('#1387 GET legacy path keeps a stale opRooted', 'scpi',
     '        pSDCardRuntimeConfig->opRooted = false;\n', ''),
    ('#1387 resolution re-resolves a rooted operand', 'scpi',
     '    if (*pRooted) {\n        (*pLen)--;\n        return p + 1;\n    }\n', ''),
    ('#1387 rooted path built under the directory', 'mgr',
     '        return snprintf(out, outLen, "%s", cfg->opFile);',
     '        return snprintf(out, outLen, "%.*s/%s", 0, "", cfg->opFile);'),
    ('#1387 DELETE builds its own path', 'mgr',
     '                int pathLen = sd_OperandPath(gSDCardData.filePath,\n                        SD_CARD_MANAGER_FILE_PATH_LEN_MAX, gpSDCardSettings);',
     '                int pathLen = snprintf(gSDCardData.filePath, SD_CARD_MANAGER_FILE_PATH_LEN_MAX, "%s/%s",\n                        gpSDCardSettings->directory, gpSDCardSettings->opFile);'),
    ('#1387 SD:FILE re-resolves a foreign rooted path', 'scpi',
     '        if (staged == afterRoot) {',
     '        if (staged == afterRoot && 0) {'),
    ('#1387 GET "/" falls to the no-operand fallback', 'scpi',
     '    if (rooted && fileLen == 0u) {\n        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);\n        result = SCPI_RES_ERR;\n        goto __exit_point;\n    }\n', ''),
    ('#1387 GET "/" refused only when unrooted', 'scpi',
     '    if (rooted && fileLen == 0u) {', '    if (!rooted && fileLen == 0u) {'),
    ('split assert dropped', 'mgr',
     '_Static_assert(SD_CARD_MANAGER_MAX_SPLIT_FILES <= 9999,',
     '_Static_assert(1,'),
]


def self_test(texts):
    ok = True
    base = check(*texts)
    if base:
        print('self-test: the real source does not pass:', *base, sep='\n  ')
        return False
    idx = {'scpi': 0, 'mgr': 1, 'hdr': 2}
    for label, which, old, new in MUTANTS:
        t = list(texts)
        if t[idx[which]].count(old) != 1:
            print(f'self-test: mutant "{label}": anchor not found exactly once')
            ok = False
            continue
        t[idx[which]] = t[idx[which]].replace(old, new)
        if not check(*t):
            print(f'self-test: mutant "{label}" was NOT caught')
            ok = False
    print(f'self-test: {"PASS" if ok else "FAIL"} ({len(MUTANTS)} mutants)')
    return ok


def main():
    texts = (read(SCPI), read(MGR), read(HDR))
    if '--self-test' in sys.argv[1:]:
        return 0 if self_test(texts) else 1
    errs = check(*texts)
    for e in errs:
        print('check_1386_operand_wiring:', e)
    if not errs:
        print('check_1386_operand_wiring: OK')
    return 1 if errs else 0


if __name__ == '__main__':
    sys.exit(main())
