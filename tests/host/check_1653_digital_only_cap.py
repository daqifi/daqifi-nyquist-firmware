#!/usr/bin/env python3
"""#1653: a digital-only session is capped as one channel.

With no analog channel and the digital port on, the cap computation counted 0
channels. The transport term reads 0 as "no bound" (STREAMING_ISR_MAX_HZ), and
the NQ1 SD writer term ran only with an analog channel, so a digital-only
session was admitted at the legacy 16000 Hz (8788 with OBDiag on) on every
interface. On the bench, SD protobuf at 16000 Hz lost 26.5 MB in 120 s and
USB+SD CSV at 8788 Hz lost 2.7 MB; SD JSON at 3750 and USB+SD CSV at 6500 ran
clean.

The fix: Streaming_CapChannelCount (streaming.h, static inline) gives the
channel count the transport and SD writer terms are taken at, 1 for a
digital-only session. The ADC slot (legacy and scan bounds) and the precision
scaling keep the analog count: a digital set does no ADC work and has no
voltage text.

This cuts Streaming_CapChannelCount, the transport, SD-predicate and SD writer
functions and the constants they read out of streaming.h verbatim, compiles
them, and requires:

  - the count is 1 for a digital-only session and the analog count otherwise;
  - for every interface x format x board variant x log flag, the digital-only
    transport term equals that interface's 1-channel term with the port on,
    and is at or below what the session got before (n = 0);
  - the NQ1 digital-only cap, composed as the cap computation composes it, is
    the table below for every interface, format and OBDiag setting -- and the
    bench cells hold: the two lossy ones are now below the rate that lost data,
    the two clean ones are at or below the rate that ran clean.

Then it checks the wiring in streaming.c, and finally that every mutant fails,
the first ones being main's code.

Usage: check_1653_digital_only_cap.py [--self-test]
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

FN_NAMES = ('Streaming_CapChannelCount', 'Streaming_TransportMaxFreq',
            'Streaming_SdLoggingFor', 'Streaming_SdAdditiveApplies',
            'Streaming_SessionTransportMaxFreq', 'Streaming_SdAdditiveCap_NQ1')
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
static uint32_t mn(uint32_t a, uint32_t b) { return a < b ? a : b; }
/* The legacy ADC slot at 0 analog channels, and the OBDiag scan bound the
 * board reports for the monitoring-only scan (8788, TAD 105 ns). */
#define LEGACY_0CH 16000u
#define SCAN_OBD    8788u
/* The NQ1 digital-only cap, composed as Streaming_ComputeMaxFreqTermsForConfigIface
 * composes it in its zero-analog branch (the wiring check pins that code). */
static uint32_t dig_cap(StreamingInterface i, bool lg, StreamingEncoding e, int obd) {
    uint32_t cc = Streaming_CapChannelCount(0u, 1u);
    uint32_t cap = obd ? mn(LEGACY_0CH, SCAN_OBD) : LEGACY_0CH;
    if (cc > 0u && Streaming_SdAdditiveApplies(i, lg))
        cap = mn(cap, Streaming_SdAdditiveCap_NQ1(cc, 0u, obd ? 8u : 0u,
                                                  e == Streaming_ProtoBuffer));
    return mn(cap, Streaming_SessionTransportMaxFreq(i, lg, e, cc, 1u, 1u));
}
int main(void) {
    const StreamingInterface ifs[] = { StreamingInterface_USB, StreamingInterface_WiFi,
        StreamingInterface_SD, StreamingInterface_UsbAndSd };
    const StreamingEncoding encs[] = { Streaming_ProtoBuffer, Streaming_Json,
        Streaming_Csv, Streaming_CsvCompact };
    const uint32_t chans[] = { 1, 2, 3, 5, 8, 10, 16 };
    CHECK(Streaming_CapChannelCount(0u, 1u) == 1u, "digital-only counts as one channel");
    CHECK(Streaming_CapChannelCount(0u, 0u) == 0u, "no input stays 0");
    for (unsigned c = 0; c < sizeof chans / sizeof chans[0]; c++)
    for (uint32_t dio = 0; dio < 2; dio++)
        CHECK(Streaming_CapChannelCount(chans[c], dio) == chans[c],
              "analog %u dio %u: count changed", chans[c], dio);
    for (unsigned a = 0; a < 4; a++)
    for (unsigned b = 0; b < 4; b++)
    for (uint32_t nq1 = 0; nq1 < 2; nq1++)
    for (int lg = 0; lg < 2; lg++) {
        StreamingInterface i = ifs[a]; StreamingEncoding e = encs[b];
        uint32_t cc = Streaming_CapChannelCount(0u, 1u);
        uint32_t now = Streaming_SessionTransportMaxFreq(i, lg, e, cc, nq1, 1u);
        uint32_t one = Streaming_SessionTransportMaxFreq(i, lg, e, 1u, nq1, 1u);
        uint32_t was = Streaming_SessionTransportMaxFreq(i, lg, e, 0u, nq1, 1u);
        CHECK(now == one, "iface %d enc %d nq1 %u log %d: %u, not the 1-channel %u",
              i, e, nq1, lg, now, one);
        /* The change bites where the loss was: off plain USB (WiFi, or any
         * session writing SD) the digital-only transport term is strictly
         * below the old n=0 term, which is the 22 kHz ISR bound (no limit).
         * Plain USB PB/CSV on NQ1 keep a one-channel term at or above 16000,
         * so their composite is unchanged; on NQ2/NQ3 that term is 15000, so
         * a digital-only session there drops from the legacy 16000 to 15000. */
        if (i != StreamingInterface_USB || lg)
            CHECK(was == STREAMING_ISR_MAX_HZ && now < was,
                  "iface %d enc %d nq1 %u log %d: n=0 term %u, digital-only %u",
                  i, e, nq1, lg, was, now);
        else if (e != Streaming_Json)
            CHECK(nq1 ? now >= 16000u : now == 15000u,
                  "plain USB enc %d nq1 %u: digital-only term %u", e, nq1, now);
    }
    /* NQ1, [iface][enc][obd]; a session on SD or USB+SD writes the log. */
    static const uint32_t want[4][4][2] = {
        /* USB    */ { {16000, 8788}, {6021, 6021}, {16000, 8788}, {16000, 8788} },
        /* WiFi   */ { { 8000, 8000}, {2337, 2337}, { 4675, 4675}, { 4675, 4675} },
        /* SD     */ { { 7900, 6061}, {3750, 3750}, { 7500, 7500}, { 7500, 7500} },
        /* USB+SD */ { { 7900, 6061}, {3250, 3250}, { 6500, 6500}, { 6500, 6500} },
    };
    for (unsigned a = 0; a < 4; a++)
    for (unsigned b = 0; b < 4; b++)
    for (int obd = 0; obd < 2; obd++) {
        StreamingInterface i = ifs[a];
        bool lg = (i == StreamingInterface_SD || i == StreamingInterface_UsbAndSd);
        uint32_t got = dig_cap(i, lg, encs[b], obd);
        CHECK(got == want[a][b][obd], "iface %d enc %d obd %d: %u, want %u",
              i, encs[b], obd, got, want[a][b][obd]);
    }
    /* USB with an SD log takes the USB+SD cell (#1628). */
    for (unsigned b = 0; b < 4; b++)
    for (int obd = 0; obd < 2; obd++)
        CHECK(dig_cap(StreamingInterface_USB, true, encs[b], obd)
              == want[3][b][obd], "USB+log enc %d obd %d", encs[b], obd);
    /* The bench cells (NQ1, 120 s). */
    CHECK(dig_cap(StreamingInterface_SD, true, Streaming_ProtoBuffer, 0) < 16000u,
          "SD PB, OBDiag off: lost 26.5 MB at 16000");
    CHECK(dig_cap(StreamingInterface_UsbAndSd, true, Streaming_Csv, 1) < 8788u,
          "USB+SD CSV, OBDiag on: lost 2.7 MB at 8788");
    CHECK(dig_cap(StreamingInterface_SD, true, Streaming_Json, 1) <= 3750u,
          "SD JSON, OBDiag on: clean at 3750");
    CHECK(dig_cap(StreamingInterface_UsbAndSd, true, Streaming_Csv, 1) <= 6500u,
          "USB+SD CSV, OBDiag on: clean at 6500");
    if (fails) return 1;
    printf("ok\n");
    return 0;
}
'''


def _fn(src, name):
    return re.findall(r'^static inline \w+ ' + name + r'\(.*?^\}\n', src, re.M | re.S)


def extract(hdr_text):
    """(code, '') -- the constants and the functions verbatim -- or (None, why)."""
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


def wiring_ok(csrc):
    """'' when the cap computation uses the count where it must, else why."""
    fn = _cap_fn(csrc)
    if fn is None:
        return 'streaming.c: Streaming_ComputeMaxFreqTermsForConfigIface not found'
    need = {
        'the count from the helper':
            r'const uint32_t capChannels = Streaming_CapChannelCount\(total, dioOn\);',
        'the transport term at the count': (
            r'Streaming_SessionTransportMaxFreq\(\s*iface, sdLogging, enc, capChannels,'),
        'the precision scaling at the ANALOG count': (
            r'Streaming_PrecisionScaledByteTerm\(transportMax, enc, total,'),
        'the NQ1 additive at the analog counts':
            r'Streaming_AdcAdditiveCap_NQ1\(\s*type1, userT2, nMon,',
    }
    for what, pat in need.items():
        if len(re.findall(pat, fn)) != 1:
            return 'streaming.c cap computation: %s not found exactly once' % what
    other = re.search(r'\n    \} else \{\n(.*?)\n    \}\n', fn, re.S)
    if other is None:
        return 'streaming.c cap computation: the zero-analog branch not found'
    body = other.group(1)
    sd = re.search(r'if \(bc != NULL && bc->BoardVariant == 1u && capChannels > total\s*'
                   r'&& Streaming_SdAdditiveApplies\(iface, sdLogging\)\) \{\n(.*?)\n        \}',
                   body, re.S)
    if sd is None:
        return ('streaming.c cap computation: the zero-analog branch has no NQ1 SD writer '
                'term gated on a digital-only session and the SD predicate')
    blk = sd.group(1)
    if not re.search(r'Streaming_SdAdditiveCap_NQ1\(\s*capChannels, 0u, nMon,', blk):
        return 'streaming.c cap computation: the digital-only SD term is not taken at nT1 = capChannels'
    if not re.search(r'if \(sdMax < maxFreq\) maxFreq = sdMax;', blk) or 'termSd = sdMax;' not in blk:
        return 'streaming.c cap computation: the digital-only SD term is not applied and published'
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


COUNT = 'return (totalAnalog == 0u && dioOn != 0u) ? 1u : totalAnalog;'
FN_MUTANTS = (
    ('main: a digital-only session counts 0', lambda c: sub(c, COUNT, 'return totalAnalog;')),
    ('the port adds a channel to analog sessions too',
     lambda c: sub(c, COUNT, 'return totalAnalog + (dioOn != 0u ? 1u : 0u);')),
    ('no input counts as one channel', lambda c: sub(c, COUNT, 'return totalAnalog == 0u ? 1u : totalAnalog;')),
    ('digital-only counts as two', lambda c: sub(c, COUNT, 'return (totalAnalog == 0u && dioOn != 0u) ? 2u : totalAnalog;')),
)

SD_OPEN = '        if (bc != NULL && bc->BoardVariant == 1u && capChannels > total\n'
C_MUTANTS = (
    ('main: the transport term at the analog count',
     lambda c: sub(c, 'Streaming_SessionTransportMaxFreq(\n            iface, sdLogging, enc, capChannels,',
                   'Streaming_SessionTransportMaxFreq(\n            iface, sdLogging, enc, total,')),
    ('main: no SD writer term for a digital-only session',
     lambda c: sub(c, SD_OPEN, '        if (0 && bc != NULL && bc->BoardVariant == 1u && capChannels > total\n')),
    ('the precision scaling at the digital-only count',
     lambda c: sub(c, 'Streaming_PrecisionScaledByteTerm(transportMax, enc, total,',
                   'Streaming_PrecisionScaledByteTerm(transportMax, enc, capChannels,')),
    ('the SD writer term on NQ2/NQ3 too',
     lambda c: sub(c, SD_OPEN, '        if (bc != NULL && capChannels > total\n')),
    ('the SD writer term at nT1 = 0',
     lambda c: sub(c, 'Streaming_SdAdditiveCap_NQ1(\n                    capChannels, 0u, nMon,',
                   'Streaming_SdAdditiveCap_NQ1(\n                    total, 0u, nMon,')),
    ('the count ignores the port',
     lambda c: sub(c, 'Streaming_CapChannelCount(total, dioOn);', 'Streaming_CapChannelCount(total, 0u);')),
)


def read(p):
    with open(p, encoding='utf-8', newline='') as f:
        return f.read().replace('\r\n', '\n')


def check(hdr, csrc, quiet=False):
    """0 when the firmware passes and every mutant fails, else 1."""
    say = (lambda *_: None) if quiet else print
    code, why = extract(hdr)
    if why:
        say('check_1653_digital_only_cap: ' + why)
        return 1
    ok, out = run(code)
    if ok is not True:
        say('check_1653_digital_only_cap: the firmware fails:\n' + out)
        return 1
    why = wiring_ok(csrc)
    if why:
        say('check_1653_digital_only_cap: ' + why)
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
        mc = mutate(csrc)
        if mc is None or mc == csrc:
            bad.append('%s: does not apply' % name)
        elif not wiring_ok(mc):
            bad.append('%s: SURVIVED' % name)
    if bad:
        say('check_1653_digital_only_cap: mutants:\n  ' + '\n  '.join(bad))
        return 1
    say('check_1653_digital_only_cap: OK (%d mutants killed)' % (len(FN_MUTANTS) + len(C_MUTANTS)))
    return 0


def self_test():
    """The checker fails on inputs it must refuse."""
    hdr, csrc = read(HDR), read(CFILE)
    fails = 0
    gone = re.sub(r'^static inline uint32_t Streaming_CapChannelCount\(.*?^\}\n', '', hdr,
                  flags=re.M | re.S)
    if check(gone, csrc, quiet=True) == 0:
        print('self-test FAIL: a header without Streaming_CapChannelCount passed'); fails += 1
    if check(hdr, csrc.replace('enc, capChannels,', 'enc, total,', 1), quiet=True) == 0:
        print('self-test FAIL: a transport term at the analog count passed'); fails += 1
    if check(hdr.replace('#define STREAMING_JSON_DIO_1CH_FIT_PCT  70ULL',
                         '#define STREAMING_JSON_DIO_1CH_FIT_PCT  90ULL', 1), csrc, quiet=True) == 0:
        print('self-test FAIL: a USB JSON digital-only cap above 6021 passed'); fails += 1
    print('check_1653_digital_only_cap self-test: %d failed' % fails)
    return 1 if fails else 0


def main():
    if '--self-test' in sys.argv[1:]:
        return self_test()
    return check(read(HDR), read(CFILE))


if __name__ == '__main__':
    sys.exit(main())
