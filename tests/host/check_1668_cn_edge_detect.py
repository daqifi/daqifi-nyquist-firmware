#!/usr/bin/env python3
"""#1668: every change-notice port runs in EDGE-DETECT mode.

GPIO_PinIntEnable() sets a falling edge by clearing CNENx and setting CNNEx
for the pin, and a rising edge the other way round (plib_gpio.c). The FRM
says CNNEx only does anything when the port's CNCONx.EDGEDETECT is set: with
it clear, CNENx alone enables a mismatch interrupt and CNNEx is ignored
(DS60001120F, Section 12, "Change Notification": CNENx/CNNEx and the CNCONx
register's EDGEDETECT bit). Port B was left in mismatch mode, so the NQ3's
AD7609 BSY pin (RB3, armed for a falling edge in AD7609.c) never raised an
interrupt and no AD7609 conversion was ever stored (#1668).

Checks, all read from the sources:
  1. plib_gpio.c: for every port with a CHANGE_NOTICE_<X>_InterruptHandler,
     GPIO_Initialize() sets CNCON<X> with _CNCON<X>_EDGEDETECT_MASK, and the
     handler takes its events from CNF<X> (the edge flags), clears CNF<X>,
     and does not read CNSTAT<X> or mask with CNEN<X> (mismatch-mode shapes:
     masking with CNEN<X> drops exactly the falling-edge pins, whose CNEN<X>
     bit is clear).
  2. core.yml (the MCC project the file is generated from): each such port
     has SYS_PORT_<X>_CN_STYLE set 'true', so a regeneration reproduces the
     fix instead of reverting it.
Then requires each mutant to fail with its own expected message.

Usage: check_1668_cn_edge_detect.py
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, '..', '..'))
PLIB = os.path.join(ROOT, 'firmware', 'src', 'config', 'default', 'peripheral',
                    'gpio', 'plib_gpio.c')
CORE = os.path.join(ROOT, 'firmware', 'daqifi.X', 'daqifi_default', 'components',
                    'core.yml')

HANDLER_RE = re.compile(
    r'void\s+__attribute__\s*\(\(\s*used\s*\)\)\s+CHANGE_NOTICE_([A-K])_InterruptHandler'
    r'\s*\(\s*void\s*\)\s*\{(.*?)\n\}', re.S)


def strip_comments(src):
    src = re.sub(r'/\*.*?\*/', ' ', src, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', src)


def cn_style_true(yml, port):
    """True when core.yml sets SYS_PORT_<port>_CN_STYLE to 'true'."""
    m = re.search(r'\n    SYS_PORT_%s_CN_STYLE:\n(.*?)\n    \S' % port, yml + '\n    X', re.S)
    return bool(m) and re.search(r"value:\s*'true'", m.group(1)) is not None


def check(plib, yml):
    """-> list of problems (empty when every CN port is edge-detect)."""
    src = strip_comments(plib)
    handlers = HANDLER_RE.findall(src)
    if not handlers:
        return ['no CHANGE_NOTICE_<X>_InterruptHandler found in plib_gpio.c']
    init = re.search(r'void\s+GPIO_Initialize\s*\(\s*void\s*\)\s*\{(.*?)\n\}', src, re.S)
    if init is None:
        return ['GPIO_Initialize() not found in plib_gpio.c']
    out = []
    for port, body in handlers:
        sets = re.findall(r'CNCON%sSET\s*=\s*([^;]*);' % port, init.group(1))
        if not any('_CNCON%s_EDGEDETECT_MASK' % port in s for s in sets):
            out.append('port %s: GPIO_Initialize does not set CNCON%s.EDGEDETECT '
                       '(mismatch mode ignores CNNE%s, so a falling edge never '
                       'interrupts)' % (port, port, port))
        if not re.search(r'\bstatus\s*=\s*CNF%s\s*;' % port, body):
            out.append('port %s: the handler does not take its events from CNF%s'
                       % (port, port))
        if not re.search(r'\bCNF%s\s*=\s*0U?\s*;' % port, body):
            out.append('port %s: the handler does not clear CNF%s' % (port, port))
        if re.search(r'\bCNSTAT%s\b' % port, body) or re.search(r'&=\s*CNEN%s\b' % port, body):
            out.append('port %s: the handler uses the mismatch-mode CNSTAT%s / CNEN%s '
                       'mask, which drops every falling-edge pin' % (port, port, port))
        if not cn_style_true(yml, port):
            out.append('port %s: core.yml has no SYS_PORT_%s_CN_STYLE: true, so an MCC '
                       'regeneration puts the port back in mismatch mode' % (port, port))
    return out


def mutants(plib, yml):
    """(name, plib, yml, expected substring) -- each must be refused."""
    edge_b = 'CNCONBSET = _CNCONB_EDGEDETECT_MASK | _CNCONB_ON_MASK;'
    style_b = re.search(r'\n    SYS_PORT_B_CN_STYLE:\n.*?(?=\n    \S)', yml, re.S)
    return [
        ('init back to mismatch', plib.replace(edge_b, 'CNCONBSET = _CNCONB_ON_MASK;'),
         yml, 'port B: GPIO_Initialize does not set CNCONB.EDGEDETECT'),
        ('handler reads CNSTATB', plib.replace('status  = CNFB;', 'status  = CNSTATB;'),
         yml, 'port B: the handler does not take its events from CNFB'),
        ('handler masks with CNENB',
         plib.replace('status  = CNFB;', 'status  = CNFB;\n    status &= CNENB;'),
         yml, 'port B: the handler uses the mismatch-mode'),
        ('CNFB never cleared', plib.replace('    CNFB = 0U;\n', ''),
         yml, 'port B: the handler does not clear CNFB'),
        ('core.yml without the style', plib,
         yml.replace(style_b.group(0), '') if style_b else yml,
         'port B: core.yml has no SYS_PORT_B_CN_STYLE'),
        ('core.yml style false', plib,
         yml.replace(style_b.group(0), style_b.group(0).replace("'true'", "'false'"))
         if style_b else yml, 'port B: core.yml has no SYS_PORT_B_CN_STYLE'),
        ('comment does not count',
         plib.replace(edge_b, 'CNCONBSET = _CNCONB_ON_MASK; /* _CNCONB_EDGEDETECT_MASK */'),
         yml, 'port B: GPIO_Initialize does not set CNCONB.EDGEDETECT'),
    ]


def main():
    plib = open(PLIB, encoding='utf-8', errors='replace').read().replace('\r\n', '\n')
    yml = open(CORE, encoding='utf-8', errors='replace').read().replace('\r\n', '\n')
    probs = check(plib, yml)
    for p in probs:
        print('FAIL: ' + p)
    ports = [p for p, _b in HANDLER_RE.findall(strip_comments(plib))]
    bad = 0
    for name, mp, my, want in mutants(plib, yml):
        got = check(mp, my)
        if (mp, my) == (plib, yml) or not any(want in g for g in got):
            print('MUTANT SURVIVED: %s (got %r)' % (name, got))
            bad += 1
    if probs or bad:
        return 1
    print('check_1668_cn_edge_detect: OK -- CN ports %s all edge-detect in the init, '
          'the handler and core.yml; %d mutants refused' % (','.join(ports), len(mutants(plib, yml))))
    return 0


if __name__ == '__main__':
    sys.exit(main())
