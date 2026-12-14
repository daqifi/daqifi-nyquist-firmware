#!/usr/bin/env python3
"""#1485: pin that both reporters of the monitoring snapshot decide staleness
through Util/AdcDiagStale.h, and that neither keeps a private rule.

test_1485_diag_stale.c proves AdcDiag_IsStale's rule. It cannot prove the
firmware asks it. This checks the real sources (comments stripped first,
with check_1427's lexer, so a check never passes on its own documentation):

  W1  SCPI_DiagADCGet (SYSTem:DIAGnostic:ADC?) assigns `stale` exactly once,
      from AdcDiag_IsStale(ageSec, diagFrozen), and prints that `stale` as
      the STALE field;
  W2  its `diagFrozen` is the OBDiag=0 stream condition:
      Running && !OnboardDiagEnabled;
  W3  SCPI_SysInfoTextGet (SYSTem:INFo?) guards its "* Stale:" line with
      AdcDiag_IsStale(...);
  W4  neither function compares an age against a numeric literal: the only
      threshold is ADC_DIAG_STALE_AGE_SEC;
  W5  ADC_DIAG_STALE_AGE_SEC is 2 (INFo?'s threshold before #1485), and
      SCPIInterface.c includes the header.

    python3 check_1485_diag_stale_wiring.py
    python3 check_1485_diag_stale_wiring.py --self-test

Exit 0 = wired. Exit 1 = a finding, printed.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                           function_span)

FW = os.path.join(HERE, '..', '..', 'firmware', 'src')
SCPI = os.path.join(FW, 'services', 'SCPI', 'SCPIInterface.c')
HDR = os.path.join(FW, 'Util', 'AdcDiagStale.h')

IS_STALE = r'AdcDiag_IsStale\s*\('
AGE_LITERAL = re.compile(r'\bage\w*\s*(?:>=|>|<=|<)\s*\(?\s*(?:\(\s*\w+\s*\)\s*)?\d')


def fn(code, name):
    span = function_span(code, name)
    return None if span is None else code[span[0]:span[1]]


def check(scpi_raw, hdr_raw):
    out = []
    code = strip_comments(scpi_raw)
    hdr = strip_comments(hdr_raw)

    diag = fn(code, 'SCPI_DiagADCGet')
    if diag is None:
        return ['W1: SCPI_DiagADCGet not found']
    assigns = re.findall(r'\bstale\s*=(?!=)\s*([^;]*);', diag)
    if len(assigns) != 1:
        out.append('W1: `stale` assigned %d times in SCPI_DiagADCGet, want 1'
                   % len(assigns))
    elif not re.fullmatch(IS_STALE + r'\s*ageSec\s*,\s*diagFrozen\s*\)\s*',
                          assigns[0]):
        out.append('W1: `stale` is not AdcDiag_IsStale(ageSec, diagFrozen): %r'
                   % assigns[0])
    if not re.search(r'"[^"]*STALE=%d[^"]*"\s*,[^;]*\bstale\s*\?\s*1\s*:\s*0',
                     diag):
        out.append('W1: the STALE field is not printed from `stale`')

    fz = re.search(r'\bdiagFrozen\s*=\s*([^;]*);', diag)
    if not fz:
        out.append('W2: diagFrozen not assigned in SCPI_DiagADCGet')
    else:
        e = fz.group(1)
        if not (re.search(r'->\s*Running\b', e)
                and re.search(r'!\s*\w+\s*->\s*OnboardDiagEnabled\b', e)):
            out.append('W2: diagFrozen is not Running && !OnboardDiagEnabled: %r' % e)

    info = fn(code, 'SCPI_SysInfoTextGet')
    if info is None:
        out.append('W3: SCPI_SysInfoTextGet not found')
    else:
        i = info.find('* Stale: last update')
        if i < 0:
            out.append('W3: the INFo? stale line is gone')
        else:
            guard = info.rfind('if', 0, i)
            seg = info[guard:i] if guard >= 0 else ''
            if not re.search(r'if\s*\(\s*' + IS_STALE, seg):
                out.append('W3: the INFo? stale line is not guarded by AdcDiag_IsStale')

    for name, body in (('SCPI_DiagADCGet', diag), ('SCPI_SysInfoTextGet', info)):
        if body and AGE_LITERAL.search(body):
            out.append('W4: %s compares an age against a literal: %r'
                       % (name, AGE_LITERAL.search(body).group(0)))

    m = re.search(r'#\s*define\s+ADC_DIAG_STALE_AGE_SEC\s+(\d+)L?\b', hdr)
    if not m or int(m.group(1)) != 2:
        out.append('W5: ADC_DIAG_STALE_AGE_SEC is not 2')
    if not re.search(r'#\s*include\s*"Util/AdcDiagStale\.h"', code):
        out.append('W5: SCPIInterface.c does not include Util/AdcDiagStale.h')
    return out


MUTANTS = [
    ('scpi', 'bool stale = AdcDiag_IsStale(ageSec, diagFrozen);',
     'bool stale = diagFrozen;', 'W1'),
    ('scpi', 'bool stale = AdcDiag_IsStale(ageSec, diagFrozen);',
     'bool stale = AdcDiag_IsStale(ageSec, false);', 'W1'),
    ('scpi', '"%sAGE=%ld,STALE=%d",\r\n                        (len > 0) ? "," : "", ageSec, stale ? 1 : 0);',
     '"%sAGE=%ld,STALE=%d",\r\n                        (len > 0) ? "," : "", ageSec, diagFrozen ? 1 : 0);', 'W1'),
    ('scpi', '!pStreamCfg->OnboardDiagEnabled;', 'pStreamCfg->OnboardDiagEnabled;', 'W2'),
    ('scpi', 'if (AdcDiag_IsStale((long)ageSec, false)) {', 'if (ageSec >= 2) {', 'W3'),
    ('scpi', 'if (AdcDiag_IsStale((long)ageSec, false)) {', 'if (ageSec >= 5) {', 'W4'),
    ('scpi', 'if (AdcDiag_IsStale((long)ageSec, false)) {',
     'if (AdcDiag_IsStale((long)ageSec, false) && ageSec >= 5) {', 'W4'),
    ('scpi', '#include "Util/AdcDiagStale.h"', '', 'W5'),
    ('hdr', '#define ADC_DIAG_STALE_AGE_SEC 2L', '#define ADC_DIAG_STALE_AGE_SEC 5L', 'W5'),
]


def self_test(scpi_raw, hdr_raw):
    bad = 0
    base = check(scpi_raw, hdr_raw)
    print('CONTROL (unmutated): %s' % ('PASS' if not base else base))
    bad += bool(base)
    for which, a, b, want in MUTANTS:
        src = scpi_raw if which == 'scpi' else hdr_raw
        a2, b2 = a, b
        if '\r\n' not in src:
            a2, b2 = a.replace('\r\n', '\n'), b.replace('\r\n', '\n')
        if src.count(a2) != 1:
            print('ANCHOR MISSING (%d): %r' % (src.count(a2), a2[:60]))
            bad += 1
            continue
        mut = src.replace(a2, b2)
        got = check(mut, hdr_raw) if which == 'scpi' else check(scpi_raw, mut)
        hit = any(f.startswith(want) for f in got)
        print('%-8s %-50s %s' % ('KILLED' if hit else 'SURVIVED', b2[:50].strip(),
                                 got[:1]))
        bad += not hit
    print('self-test: %d mutants, %s' % (len(MUTANTS), 'all killed' if not bad else '%d problem(s)' % bad))
    return 1 if bad else 0


def main():
    scpi_raw = open(SCPI, encoding='utf-8', newline='').read()
    hdr_raw = open(HDR, encoding='utf-8', newline='').read()
    if '--self-test' in sys.argv[1:]:
        return self_test(scpi_raw, hdr_raw)
    findings = check(scpi_raw, hdr_raw)
    for f in findings:
        print(f)
    print('check_1485: %s' % ('wired' if not findings else '%d finding(s)' % len(findings)))
    return 1 if findings else 0


if __name__ == '__main__':
    sys.exit(main())
