#!/usr/bin/env python3
"""#1569 (A): the 1-channel JSON-over-USB cap with the digital port on.

With the digital port on, a single NQ1 channel's JSON over USB is capped at
70 % of the 8602 Hz cap; the basis is in streaming.h at the define. On the
shipped encoder (two objects per tick with the port on) 70 % = 6021 Hz and
75 % = 6451 Hz both fit and the operator kept 70 %; the 75 % drops were an
earlier encoder's, which put digital samples inside the set's object. So
Streaming_TransportMaxFreq takes a dioOn argument, and with it the USB/NQ1 JSON
single becomes 800e6 / (93001 * 100 / 70) = 6021 Hz, derived from the same
period the additive branch uses for 8602.

This cuts Streaming_TransportMaxFreq and the two constants it reads out of
streaming.h verbatim, compiles them, and requires:

  port on, 1 channel, USB, NQ1, JSON     6021
  port off, same                         11000 (unchanged; the additive binds at 8602)
  port on, 16 channels / 2 channels      the A/(B+n) curve, unchanged
  port on, CSV / PB / WiFi / SD / USB+SD / NQ2-NQ3 JSON   unchanged

and that streaming.c passes the port's runtime flag, not a constant, then runs
the same on mutants, the first being main's function, and requires each to fail.

Usage: check_1569_dio_json_cap.py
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

FN_RE = r'^static inline uint32_t Streaming_TransportMaxFreq\(.*?^\}\n'
DEF_RE = r'^#define (STREAMING_JSON_1T1_PERIOD_NS|STREAMING_JSON_DIO_1CH_FIT_PCT)\s+\S+.*\n'
# The call site: the last argument must be the flag read from the runtime
# config, and that flag must be read from the DIO global-enable slot.
# #1628: the call goes through Streaming_SessionTransportMaxFreq (the SD-log
# composite), which forwards the flag to every Streaming_TransportMaxFreq it
# takes the min of; check_1628_sd_logging_cap.py pins that forwarding.
# #1653: the channel argument is capChannels (1 for a digital-only session).
CALL_RE = (r'Streaming_SessionTransportMaxFreq\(\s*iface, sdLogging, enc, capChannels,\s*'
           r'\(bc != NULL && bc->BoardVariant == 1u\) \? 1u : 0u, dioOn\);')
READ_RE = (r'const bool\* pDio = BoardRunTimeConfig_Get\(BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE\);\n'
           r'\s*uint32_t dioOn = \(pDio != NULL && \*pDio\) \? 1u : 0u;')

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
static void expect(const char *what, StreamingInterface i, StreamingEncoding e,
                   uint32_t n, uint32_t nq1, uint32_t dio, uint32_t want) {
    uint32_t got = Streaming_TransportMaxFreq(i, e, n, nq1, dio);
    if (got != want) { printf("FAIL %s: %u, want %u\n", what, got, want); fails++; }
}
int main(void) {
    const StreamingInterface U = StreamingInterface_USB, W = StreamingInterface_WiFi,
        S = StreamingInterface_SD, US = StreamingInterface_UsbAndSd;
    const StreamingEncoding J = Streaming_Json, C = Streaming_Csv,
        CC = Streaming_CsvCompact, P = Streaming_ProtoBuffer;
    /* the decision */
    expect("port on, 1ch USB NQ1 JSON", U, J, 1, 1, 1, 6021);
    /* everything else is unchanged */
    expect("port off, 1ch USB NQ1 JSON", U, J, 1, 1, 0, 11000);
    expect("port on, 2ch USB NQ1 JSON", U, J, 2, 1, 1, 8000);
    expect("port off, 2ch USB NQ1 JSON", U, J, 2, 1, 0, 8000);
    expect("port on, 16ch USB NQ1 JSON", U, J, 16, 1, 1, 1777);
    expect("port on, 1ch USB NQ1 CSV", U, C, 1, 1, 1, 20000);
    expect("port on, 1ch USB NQ1 CSV compact", U, CC, 1, 1, 1, 20000);
    expect("port on, 1ch USB NQ1 PB", U, P, 1, 1, 1, 22000);
    expect("port on, 1ch USB NQ2/3 JSON", U, J, 1, 0, 1, 7500);
    expect("port on, 1ch WiFi NQ1 JSON", W, J, 1, 1, 1, 2337);
    expect("port on, 1ch SD NQ1 JSON", S, J, 1, 1, 1, 3750);
    expect("port on, 1ch USB+SD NQ1 JSON", US, J, 1, 1, 1, 3250);
    expect("port on, 0ch (DIO only)", U, J, 0, 1, 1, 22000);
    /* any non-zero flag is "on" */
    expect("port flag 7, 1ch USB NQ1 JSON", U, J, 1, 1, 7, 6021);
    if (fails) return 1;
    printf("ok\n");
    return 0;
}
'''


def extract():
    """(code, '') -- the defines and the function verbatim, LF -- or (None, why)."""
    with open(HDR, encoding='utf-8', newline='') as f:
        src = f.read().replace('\r\n', '\n')
    defs = re.findall(DEF_RE, src, re.M)
    if len(defs) != 2:
        return None, 'streaming.h: the two #1569 constants found %d times, not twice' % len(defs)
    full = [m.group(0) for m in re.finditer(DEF_RE, src, re.M)]
    fn = re.findall(FN_RE, src, re.M | re.S)
    if len(fn) != 1:
        return None, 'streaming.h: Streaming_TransportMaxFreq found %d times, not once' % len(fn)
    return ''.join(full) + fn[0], ''


def call_site_ok(csrc):
    """The cap computation passes the port flag, read from the DIO slot."""
    return (len(re.findall(CALL_RE, csrc)) == 1
            and len(re.findall(READ_RE, csrc)) == 1)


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
        r = subprocess.run([exe], capture_output=True, text=True, timeout=30)
        return r.returncode == 0, r.stdout


DIO_IF = '                if (dioOn != 0u) {\n'


def sub(code, old, new):
    return code.replace(old, new, 1) if code.count(old) == 1 else None


def to_main(code):
    """main's function: no dioOn branch (the flag is still accepted, unused)."""
    m = re.search(r'\n                /\* #1569 \(A\).*?\n                \}\n', code, re.S)
    if not m:
        return None
    return code[:m.start()] + '\n                (void)dioOn;\n' + code[m.end():]


FN_MUTANTS = (
    ("main: no port term", to_main),
    ("75 % step", lambda c: sub(c, '#define STREAMING_JSON_DIO_1CH_FIT_PCT  70ULL',
                               '#define STREAMING_JSON_DIO_1CH_FIT_PCT  75ULL')),
    ("literal 8602 base", lambda c: sub(c, 'single = (uint32_t)(800000000ULL /\n'
                                           '                            ((STREAMING_JSON_1T1_PERIOD_NS * 100ULL)\n'
                                           '                             / STREAMING_JSON_DIO_1CH_FIT_PCT));',
                                        'single = 8602u;')),
    ("port term on every channel count", lambda c: sub(
        c, DIO_IF, '                if (dioOn != 0u) { A = A * 70u / 100u; }\n' + DIO_IF)),
    ("port term ignores the flag", lambda c: sub(c, DIO_IF, '                if (1) {\n')),
    ("port term on every interface", lambda c: sub(
        c, '    uint32_t hz = single;\n',
        '    if (dioOn != 0u && json) single = 6021u;\n    uint32_t hz = single;\n')),
    ("port flag tested as == 1", lambda c: sub(c, DIO_IF, '                if (dioOn == 1u) {\n')),
)

C_MUTANTS = (
    ("call passes 0u", lambda s: sub(s, '? 1u : 0u, dioOn);', '? 1u : 0u, 0u);')),
    ("flag read from the wrong slot", lambda s: sub(
        s, 'BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE);\n    uint32_t dioOn',
        'BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_STREAMING_CONFIGURATION);\n    uint32_t dioOn')),
)


def main():
    code, why = extract()
    if why:
        print('check_1569_dio_json_cap: ' + why)
        return 1
    ok, out = run(code)
    if ok is not True:
        print('check_1569_dio_json_cap: the firmware fails:\n' + out)
        return 1
    with open(CFILE, encoding='utf-8', newline='') as f:
        csrc = f.read().replace('\r\n', '\n')
    if not call_site_ok(csrc):
        print('check_1569_dio_json_cap: streaming.c does not pass the port flag '
              'read from BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE')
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
        m = mutate(csrc)
        if m is None or m == csrc:
            bad.append('%s: does not apply' % name)
        elif call_site_ok(m):
            bad.append('%s: SURVIVED' % name)
    if bad:
        print('check_1569_dio_json_cap: mutants:\n  ' + '\n  '.join(bad))
        return 1
    print('check_1569_dio_json_cap: OK (%d mutants killed)' % (len(FN_MUTANTS) + len(C_MUTANTS)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
