#!/usr/bin/env python3
"""#1628: a USB stream that also logs to SD is capped for the SD log too.

START logs to SD on any non-WiFi interface when SD is enabled and a file is
named, but the cap added SD terms only for the SD interface. A USB stream with
logging on was admitted at the USB cap, and at 5 channels of CSV the log lost
about three quarters of its data (47.6 MB dropped, 16.2 MB written, in 120 s).

The fix has three parts in streaming.h, all `static inline` so this check
compiles the real code:

  Streaming_SdLoggingFor            the one predicate START and the cap share
  Streaming_SdAdditiveApplies       the NQ1 SD writer term: SD, or USB / USB+SD + log
  Streaming_SessionTransportMaxFreq USB + log takes the USB+SD curve

This cuts those three functions, Streaming_TransportMaxFreq and the constants it
reads out of streaming.h verbatim, compiles them, and requires, for EVERY
interface x format x channel count (0, 1, 2, 3, 5, 8, 10, 16) x board variant x
digital-port flag:

  - without a log, the session term equals the interface's own term (unchanged);
  - USB with a log equals the USB+SD term: the same workload gets the same
    cap under either spelling, and it is the curve measured on it (#719);
  - that term is at or below USB's own in every cell, so adding a log can only
    lower a USB session's cap;
  - SD, USB+SD and WiFi are unchanged with or without the flag;
  - the predicate is false for WiFi and true elsewhere only with SD enabled and
    a file named; the SD writer term applies to SD always, to USB and USB+SD
    only with a log, never to WiFi;
  - the issue's cell (USB, CSV, 5 channels, NQ1, log on) is at or below
    3475 Hz, the highest rate measured clean there.

Then it checks the wiring: the cap computation derives `sdLogging` from that
predicate with the SD settings' enable flag and file name, passes it to both
helpers, calls no bare Streaming_TransportMaxFreq, and applies the SD writer
term only inside the NQ1 additive branch, which needs an analog channel (a
session with no analog channel gets no SD term: a known, unmeasured gap,
#1653); START derives
`sdLoggingRequested` from the same predicate. Finally it requires every mutant
to fail, the first ones being main's code.

Usage: check_1628_sd_logging_cap.py [--self-test]
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.normpath(os.path.join(HERE, '../../firmware/src'))
HDR = os.path.join(SRC, 'services/streaming.h')
CFILE = os.path.join(SRC, 'services/streaming.c')
SCPI = os.path.join(SRC, 'services/SCPI/SCPIInterface.c')

FN_NAMES = ('Streaming_TransportMaxFreq', 'Streaming_SdLoggingFor',
            'Streaming_SdAdditiveApplies', 'Streaming_SessionTransportMaxFreq')
DEF_RE = r'^#define (STREAMING_JSON_1T1_PERIOD_NS|STREAMING_JSON_DIO_1CH_FIT_PCT)\s+\S+.*\n'

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define STREAMING_ISR_MAX_HZ 22000
typedef enum { Streaming_ProtoBuffer = 0, Streaming_Json = 1, Streaming_Csv = 2,
               Streaming_CsvCompact = 3, Streaming_Encoding_COUNT } StreamingEncoding;
typedef enum { StreamingInterface_USB = 0, StreamingInterface_WiFi = 1,
               StreamingInterface_SD = 2, StreamingInterface_UsbAndSd = 3 } StreamingInterface;
'''

MAIN = r'''
static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL "); printf(__VA_ARGS__); \
                              printf("\n"); fails++; } } while (0)
int main(void) {
    const StreamingInterface ifs[] = { StreamingInterface_USB, StreamingInterface_WiFi,
        StreamingInterface_SD, StreamingInterface_UsbAndSd };
    const StreamingEncoding encs[] = { Streaming_ProtoBuffer, Streaming_Json,
        Streaming_Csv, Streaming_CsvCompact };
    const uint32_t chans[] = { 0, 1, 2, 3, 5, 8, 10, 16 };
    for (unsigned a = 0; a < 4; a++)
    for (unsigned b = 0; b < 4; b++)
    for (unsigned c = 0; c < sizeof chans / sizeof chans[0]; c++)
    for (uint32_t nq1 = 0; nq1 < 2; nq1++)
    for (uint32_t dio = 0; dio < 2; dio++) {
        StreamingInterface i = ifs[a]; StreamingEncoding e = encs[b]; uint32_t n = chans[c];
        uint32_t own  = Streaming_TransportMaxFreq(i, e, n, nq1, dio);
        uint32_t both = Streaming_TransportMaxFreq(StreamingInterface_UsbAndSd, e, n, nq1, dio);
        uint32_t off  = Streaming_SessionTransportMaxFreq(i, false, e, n, nq1, dio);
        uint32_t on   = Streaming_SessionTransportMaxFreq(i, true, e, n, nq1, dio);
        CHECK(off == own, "iface %d enc %d n %u nq1 %u dio %u: no log %u != own %u",
              i, e, n, nq1, dio, off, own);
        if (i == StreamingInterface_USB) {
            CHECK(on == both, "USB+log enc %d n %u nq1 %u dio %u: %u != USB+SD %u",
                  e, n, nq1, dio, on, both);
            CHECK(on <= own, "USB+log enc %d n %u nq1 %u dio %u: %u above USB alone %u",
                  e, n, nq1, dio, on, own);
        } else {
            CHECK(on == own, "iface %d enc %d n %u: flag changed it %u -> %u", i, e, n, own, on);
        }
    }
    for (unsigned a = 0; a < 4; a++)
    for (int en = 0; en < 2; en++)
    for (int named = 0; named < 2; named++) {
        StreamingInterface i = ifs[a];
        bool want = (i != StreamingInterface_WiFi) && en && named;
        CHECK(Streaming_SdLoggingFor(i, en, named) == want, "SdLoggingFor(%d,%d,%d)", i, en, named);
    }
    for (int lg = 0; lg < 2; lg++) {
        CHECK(Streaming_SdAdditiveApplies(StreamingInterface_SD, lg), "SD term, SD, log %d", lg);
        CHECK(Streaming_SdAdditiveApplies(StreamingInterface_USB, lg) == (bool)lg, "SD term, USB, log %d", lg);
        CHECK(!Streaming_SdAdditiveApplies(StreamingInterface_WiFi, lg), "SD term, WiFi, log %d", lg);
        CHECK(Streaming_SdAdditiveApplies(StreamingInterface_UsbAndSd, lg) == (bool)lg,
              "SD term, USB+SD, log %d", lg);
    }
    /* the issue's cell: USB, CSV, 5 ch, NQ1, log on; clean at 3475, lossy at 3975 */
    uint32_t cell = Streaming_SessionTransportMaxFreq(StreamingInterface_USB, true,
                                                      Streaming_Csv, 5, 1, 0);
    CHECK(cell <= 3475u, "issue cell: %u > 3475 (the highest rate measured clean)", cell);
    /* #719: USB+SD CSV 2 ch was walk-down validated clean at 7500 Hz */
    uint32_t v2 = Streaming_SessionTransportMaxFreq(StreamingInterface_USB, true,
                                                    Streaming_Csv, 2, 1, 0);
    CHECK(v2 == 7500u, "USB+log CSV 2 ch: %u, not the 7500 Hz validated on USB+SD", v2);
    if (fails) return 1;
    printf("ok\n");
    return 0;
}
'''


def _fn(src, name):
    m = re.findall(r'^static inline \w+ ' + name + r'\(.*?^\}\n', src, re.M | re.S)
    return m


def extract(hdr_text):
    """(code, '') -- the constants and the four functions verbatim -- or (None, why)."""
    src = hdr_text.replace('\r\n', '\n')
    full = [m.group(0) for m in re.finditer(DEF_RE, src, re.M)]
    if len(full) != 2:
        return None, 'streaming.h: the two transport constants found %d times, not twice' % len(full)
    parts = []
    for name in FN_NAMES:
        fn = _fn(src, name)
        if len(fn) != 1:
            return None, 'streaming.h: %s found %d times, not once' % (name, len(fn))
        parts.append(fn[0])
    return ''.join(full) + ''.join(parts), ''


def _cap_fn(csrc):
    m = re.search(r'^uint32_t Streaming_ComputeMaxFreqTermsForConfigIface\(.*?^\}\n', csrc, re.M | re.S)
    return m.group(0) if m else None


def wiring_ok(csrc, ssrc):
    """'' when the call sites use the shared predicate and helpers, else why."""
    fn = _cap_fn(csrc)
    if fn is None:
        return 'streaming.c: Streaming_ComputeMaxFreqTermsForConfigIface not found'
    need = {
        'settings read': r'BoardRunTimeConfig_Get\(BOARDRUNTIME_SD_CARD_SETTINGS\);',
        'sdLogging from the predicate': (
            r'bool sdLogging = Streaming_SdLoggingFor\(iface,\s*pSd != NULL && pSd->enable,'
            r"\s*pSd != NULL && pSd->file\[0\] != '\\0'\);"),
        'SD term gated by the helper': r'if \(Streaming_SdAdditiveApplies\(iface, sdLogging\)\) \{',
        'session transport': (r'Streaming_SessionTransportMaxFreq\(\s*iface, sdLogging, enc, total,'
                              r'\s*\(bc != NULL && bc->BoardVariant == 1u\) \? 1u : 0u, dioOn\);'),
    }
    for what, pat in need.items():
        if len(re.findall(pat, fn)) != 1:
            return 'streaming.c cap computation: %s not found exactly once' % what
    # #1653: the SD writer term sits only in the NQ1 additive branch, which runs
    # only with at least one analog channel, so a session with no analog channel
    # gets no SD term. That is a known, unmeasured gap (with OBDiag on such a
    # session still arms the scan), not a sound exemption. This pins today's
    # placement so that closing the gap is a deliberate change that updates this
    # check and the docs together, with a measured term.
    branch = re.search(r'if \(bc != NULL && bc->BoardVariant == 1u && total > 0u\) \{\n(.*?)\n    \} else \{',
                       fn, re.S)
    if branch is None:
        return 'streaming.c cap computation: the NQ1 additive branch guarded by total > 0u not found'
    if 'Streaming_SdAdditiveApplies(iface, sdLogging)' not in branch.group(1):
        return ('streaming.c cap computation: the SD writer term moved outside the NQ1 additive '
                'branch; closing #1653 needs a measured term and updated docs')
    if re.search(r'\bStreaming_TransportMaxFreq\(', fn):
        return 'streaming.c cap computation: a bare Streaming_TransportMaxFreq call bypasses the log'
    if re.search(r'iface == StreamingInterface_SD\)', fn):
        return 'streaming.c cap computation: an SD-interface-only gate is still present'
    start = (r'bool sdLoggingRequested = Streaming_SdLoggingFor\(\s*ifaceForStart,'
             r'\s*pSDCardSettings != NULL && pSDCardSettings->enable,'
             r"\s*pSDCardSettings != NULL && pSDCardSettings->file\[0\] != '\\0'\);")
    if len(re.findall(start, ssrc)) != 1:
        return 'SCPIInterface.c: START does not derive sdLoggingRequested from Streaming_SdLoggingFor'
    return ''


def run(code):
    """(ok, output). A compile failure is reported as such, never as a pass."""
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
        with open(c, 'w') as f:
            f.write(PRE + code + MAIN)
        r = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall', '-Werror',
                            '-Wno-unused-function', '-o', exe, c],
                           capture_output=True, text=True)
        if r.returncode:
            return None, 'does not compile:\n' + r.stderr
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        return r.returncode == 0, r.stdout


def sub(text, old, new):
    return text.replace(old, new, 1) if text.count(old) == 1 else None


USB_LOG = '    if (iface == StreamingInterface_USB && sdLogging) {\n'
ADD = ('((iface == StreamingInterface_USB ||\n'
       '             iface == StreamingInterface_UsbAndSd) && sdLogging);')
FN_MUTANTS = (
    ("main: no log term (session = the interface's own)",
     lambda c: sub(c, USB_LOG, '    if (0) {\n')),
    ("the SD interface's curve instead of USB+SD's",
     lambda c: sub(c, '        iface = StreamingInterface_UsbAndSd;\n',
                   '        iface = StreamingInterface_SD;\n')),
    ("log term ignores the flag", lambda c: sub(c, USB_LOG, '    if (iface == StreamingInterface_USB) {\n')),
    ("log term on every interface", lambda c: sub(c, USB_LOG, '    if (sdLogging) {\n')),
    ("predicate lets WiFi log",
     lambda c: sub(c, 'return (iface != StreamingInterface_WiFi) && sdEnabled && fileNamed;',
                   'return sdEnabled && fileNamed;')),
    ("predicate ignores the file name",
     lambda c: sub(c, 'return (iface != StreamingInterface_WiFi) && sdEnabled && fileNamed;',
                   'return (iface != StreamingInterface_WiFi) && sdEnabled;')),
    ("main: SD writer term for SD only", lambda c: sub(c, ADD, 'false;')),
    ("SD writer term for USB+SD left out",
     lambda c: sub(c, ADD, '(iface == StreamingInterface_USB && sdLogging);')),
    ("SD writer term for USB / USB+SD without a log",
     lambda c: sub(c, ADD, '(iface == StreamingInterface_USB ||\n'
                           '             iface == StreamingInterface_UsbAndSd);')),
    ("SD writer term for WiFi with the flag", lambda c: sub(c, ADD, 'sdLogging;')),
)

def _move_sd_gate(c):
    """Cut the SD-term block out of the NQ1 branch and apply it after the
    if/else, so it would also bind a DIO-only session."""
    m = re.search(r'\n        if \(Streaming_SdAdditiveApplies\(iface, sdLogging\)\) \{\n.*?\n        \}\n', c, re.S)
    if m is None:
        return None
    c = c[:m.start()] + '\n' + c[m.end():]
    anchor = '    /* Per-interface, per-format TRANSPORT cap'
    if c.count(anchor) != 1:
        return None
    return c.replace(anchor, m.group(0).replace('\n        ', '\n    ').lstrip('\n') + anchor, 1)


C_MUTANTS = (
    ("main: the bare transport call",
     lambda c, s: (sub(c, 'Streaming_SessionTransportMaxFreq(\n            iface, sdLogging, enc, total,',
                       'Streaming_TransportMaxFreq(\n            iface, enc, total,'), s)),
    ("main: SD-interface-only gate",
     lambda c, s: (sub(c, 'if (Streaming_SdAdditiveApplies(iface, sdLogging)) {',
                       'if (iface == StreamingInterface_SD) {'), s)),
    ("sdLogging hard-coded false",
     lambda c, s: (sub(c, 'bool sdLogging = Streaming_SdLoggingFor(iface,',
                       'bool sdLogging = false && Streaming_SdLoggingFor(iface,'), s)),
    ("cap reads the ACTIVE interface, not the one asked about",
     lambda c, s: (sub(c, 'bool sdLogging = Streaming_SdLoggingFor(iface,',
                       'bool sdLogging = Streaming_SdLoggingFor(sc->ActiveInterface,'), s)),
    ("NQ1 additive branch (and its SD term) taken with no analog channel",
     lambda c, s: (sub(c, 'if (bc != NULL && bc->BoardVariant == 1u && total > 0u) {',
                       'if (bc != NULL && bc->BoardVariant == 1u) {'), s)),
    ("SD writer term moved out of the scan-armed branch",
     lambda c, s: (_move_sd_gate(c), s)),
    ("main: START keeps its own copy of the predicate",
     lambda c, s: (c, sub(s, 'bool sdLoggingRequested = Streaming_SdLoggingFor(\n            ifaceForStart,',
                          'bool sdLoggingRequested = (ifaceForStart != StreamingInterface_WiFi) && Streaming_SdLoggingFor(\n            ifaceForStart,'))),
)


def read(p):
    with open(p, encoding='utf-8', newline='') as f:
        return f.read().replace('\r\n', '\n')


def check(hdr, csrc, ssrc, quiet=False):
    """0 when the firmware passes and every mutant fails, else 1."""
    say = (lambda *_: None) if quiet else print
    code, why = extract(hdr)
    if why:
        say('check_1628_sd_logging_cap: ' + why)
        return 1
    ok, out = run(code)
    if ok is not True:
        say('check_1628_sd_logging_cap: the firmware fails:\n' + out)
        return 1
    why = wiring_ok(csrc, ssrc)
    if why:
        say('check_1628_sd_logging_cap: ' + why)
        return 1
    bad = []
    for name, mutate in FN_MUTANTS:
        m = mutate(code)
        if m is None or m == code:
            bad.append('%s: does not apply' % name)
            continue
        mok, mout = run(m)
        if mok is None:
            bad.append('%s: %s' % (name, mout))
        elif mok:
            bad.append('%s: SURVIVED' % name)
    for name, mutate in C_MUTANTS:
        mc, ms = mutate(csrc, ssrc)
        if mc is None or ms is None or (mc == csrc and ms == ssrc):
            bad.append('%s: does not apply' % name)
        elif not wiring_ok(mc, ms):
            bad.append('%s: SURVIVED' % name)
    if bad:
        say('check_1628_sd_logging_cap: mutants:\n  ' + '\n  '.join(bad))
        return 1
    say('check_1628_sd_logging_cap: OK (%d mutants killed)' % (len(FN_MUTANTS) + len(C_MUTANTS)))
    return 0


def self_test():
    """The checker fails on inputs it must refuse: a missing function, and
    wiring that START and the cap do not share."""
    hdr, csrc, ssrc = read(HDR), read(CFILE), read(SCPI)
    fails = 0
    gone = re.sub(r'^static inline bool Streaming_SdLoggingFor\(.*?^\}\n', '', hdr, flags=re.M | re.S)
    if check(gone, csrc, ssrc, quiet=True) == 0:
        print('self-test FAIL: a header without Streaming_SdLoggingFor passed'); fails += 1
    if check(hdr, csrc.replace('Streaming_SessionTransportMaxFreq(', 'Streaming_TransportMaxFreq(', 1),
             ssrc, quiet=True) == 0:
        print('self-test FAIL: a cap computation without the session helper passed'); fails += 1
    if check(hdr, csrc, ssrc.replace('Streaming_SdLoggingFor(\n            ifaceForStart',
                                     'Streaming_SdLoggingFor(\n            StreamingInterface_SD', 1),
             quiet=True) == 0:
        print('self-test FAIL: START asking about the wrong interface passed'); fails += 1
    print('check_1628_sd_logging_cap self-test: %d failed' % fails)
    return 1 if fails else 0


def main():
    if '--self-test' in sys.argv[1:]:
        return self_test()
    return check(read(HDR), read(CFILE), read(SCPI))


if __name__ == '__main__':
    sys.exit(main())
