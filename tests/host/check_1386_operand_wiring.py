#!/usr/bin/env python3
"""#1386: pin how the SD file operand is wired to Util/SdOperand.h.

test_1386_sd_operand.c tests the predicates. This checks the firmware runs
them where the guarantee depends on it:

  S  SCPI_StorageSDCrcStart, SCPI_StorageSDGetData, SCPI_StorageSDDelete each
     test SdOperand_ShapeOk(pBuff, fileLen) AFTER the configured-directory
     strip and BEFORE both the path rules (SD_ValidatePathParam) and the copy
     into opFile, and none of them still compares the operand against the old
     40-character SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX.
  G  SD:GET's shape refusal releases its claim and pushes -224 (it used to
     push nothing, leaving libscpi's generic -200).
  V  SD_ValidatePathParam is the header's SdOperand_ValidatePath and nothing
     else, so the host test compiles the rules the device runs.
  H  sd_card_manager.h sizes opFile with SD_OPERAND_MAX.
  M  sd_card_manager.c: the INIT name check lets an operand reach
     SD_OPERAND_MAX (a logging name keeps the 40 limit), and the constants
     SdOperand.h restates are _Static_assert-ed against the manager's own.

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
SHAPE = 'SdOperand_ShapeOk(pBuff, fileLen)'
STRIP = 'SD_StripConfiguredDir(pBuff, &fileLen'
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
        if b.count(SHAPE) != 1:
            errs.append(f'S: {name}: SdOperand_ShapeOk(pBuff, fileLen) is not tested exactly once')
            continue
        pos = {k: b.find(v) for k, v in (('strip', STRIP), ('shape', SHAPE),
                                          ('valid', VALID), ('copy', COPY))}
        if min(pos.values()) < 0:
            errs.append(f'S: {name}: missing one of the strip / shape / path rules / opFile copy')
        elif not (pos['strip'] < pos['shape'] < pos['valid'] < pos['copy']):
            errs.append(f'S: {name}: not strip, then shape, then path rules, then the opFile copy')
        if 'SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX' in re.sub(
                r'snprintf\(pSDCardRuntimeConfig->opFile[^;]*;', '', b):
            errs.append(f'S: {name}: still compares against the old 40-character limit')
        if not re.search(r'if \(!SdOperand_ShapeOk\(pBuff, fileLen\)\) \{', b):
            errs.append(f'S: {name}: the shape test is not a refusal branch')

    g = body(s, SITES['GET'])
    if g is not None:
        mm = re.search(r'if \(!SdOperand_ShapeOk\(pBuff, fileLen\)\) \{(.*?)goto __exit_point;', g, re.S)
        if not mm:
            errs.append('G: GET has no shape refusal that exits')
        else:
            br = mm.group(1)
            if 'sd_card_manager_ReleaseClaim();' not in br:
                errs.append('G: GET\'s shape refusal does not release its claim')
            if 'SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);' not in br:
                errs.append('G: GET\'s shape refusal does not push -224')

    v = body(s, 'static bool SD_ValidatePathParam(const char *p, size_t len, bool isFileName)')
    if v is None or re.sub(r'\s+', ' ', v).strip() != '{ return SdOperand_ValidatePath(p, len, isFileName); }':
        errs.append('V: SD_ValidatePathParam is not exactly SdOperand_ValidatePath')

    if not re.search(r'char opFile\[SD_OPERAND_MAX \+ 1\];', h):
        errs.append('H: opFile is not sized SD_OPERAND_MAX + 1')

    if not re.search(r'strlen\(opName\) <= \(isTransientOp\s*\?\s*\(size_t\)SD_OPERAND_MAX\s*'
                     r':\s*\(size_t\)SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX\)', m):
        errs.append('M: the INIT name check does not let an operand reach SD_OPERAND_MAX')
    for a in (r'SD_OPERAND_BUCKET_MAX == SD_CARD_MANAGER_MAX_BUCKET',
              r'SD_CARD_MANAGER_MAX_BUCKET <= 999u',
              r'SD_CARD_MANAGER_MAX_SPLIT_FILES <= 9999',
              r'SD_OPERAND_LEGACY_MAX == SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX'):
        if not re.search(r'_Static_assert\(' + re.escape(a), m):
            errs.append(f'M: missing _Static_assert({a}, ...)')
    return errs


MUTANTS = [
    # (label, file, old, new) -- each must make check() fail
    ('CRC drops the shape test', 'scpi',
     'if (!SdOperand_ShapeOk(pBuff, fileLen)) {\n        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);\n        return SCPI_RES_ERR;\n    }\n    if (!SD_ValidatePathParam(pBuff, fileLen, true)) {   /* #612: CRC',
     'if (fileLen == 0 || fileLen > SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX) {\n        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);\n        return SCPI_RES_ERR;\n    }\n    if (!SD_ValidatePathParam(pBuff, fileLen, true)) {   /* #612: CRC'),
    ('DELete reverts to the 40 limit', 'scpi',
     '    if (!SdOperand_ShapeOk(pBuff, fileLen)) {\n        LOG_E("SD:DELete',
     '    if (fileLen == 0 || fileLen > SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX) {\n        LOG_E("SD:DELete'),
    ('GET reverts to the 40 limit', 'scpi',
     '        if (!SdOperand_ShapeOk(pBuff, fileLen)) {\n            sd_card_manager_ReleaseClaim();',
     '        if (fileLen > SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX) {\n            sd_card_manager_ReleaseClaim();'),
    ('GET pushes no error', 'scpi',
     '(unsigned)fileLen, (unsigned)SD_OPERAND_MAX);\n            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);',
     '(unsigned)fileLen, (unsigned)SD_OPERAND_MAX);'),
    ('GET keeps the claim', 'scpi',
     '        if (!SdOperand_ShapeOk(pBuff, fileLen)) {\n            sd_card_manager_ReleaseClaim();  /* #829 release */',
     '        if (!SdOperand_ShapeOk(pBuff, fileLen)) {'),
    ('DELete tests the shape after the path rules', 'scpi',
     '    if (!SdOperand_ShapeOk(pBuff, fileLen)) {\n        LOG_E("SD:DELete',
     '    if (!SD_ValidatePathParam(pBuff, fileLen, true) && !SdOperand_ShapeOk(pBuff, fileLen)) {\n        LOG_E("SD:DELete'),
    ('the validator wrapper adds a rule', 'scpi',
     '    return SdOperand_ValidatePath(p, len, isFileName);',
     '    return (len <= 40u) && SdOperand_ValidatePath(p, len, isFileName);'),
    ('opFile back to 40', 'hdr',
     'char opFile[SD_OPERAND_MAX + 1];',
     'char opFile[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];'),
    ('INIT check back to 40', 'mgr',
     '? (size_t)SD_OPERAND_MAX',
     '? (size_t)SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX'),
    ('bucket assert dropped', 'mgr',
     '_Static_assert(SD_OPERAND_BUCKET_MAX == SD_CARD_MANAGER_MAX_BUCKET,',
     '_Static_assert(1,'),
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
