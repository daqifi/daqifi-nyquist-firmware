#!/usr/bin/env python3
"""A host turns an AD7609 raw code into the voltage the device itself computes.

The stream sends raw codes, and a host scales them by the wire contract in
DaqifiOutMessage.proto: raw / analog_in_res * analog_in_port_range, where the
range of a bipolar input is the whole span, -(range/2) to +(range/2). The
module Range is the +/- full scale (10 for +/-10 V) and used to be sent as the
span, so every NQ3 sample came out at half its voltage on the host, while
MEASure and the CSV and JSON logs were right. CONF:CAP:JSON? halved the same
Range and advertised +/-5 V.

NanoPB_Encoder.c and SCPIInterface.c are not host-compilable, so this takes the
encoder's range and resolution cases and EmitAinChannelJson() out of them
verbatim, runs them for an NQ3 and an NQ1 with the resolution and Range of the
shipped tables, and compares the result with the device's own conversion: the
real AD7609Scale.h, and for the MC12b the numbers as they were.

Usage:  check_ad7609_host_scale.py [--self-test]
"""
import os
import re
import subprocess
import sys
import tempfile

SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../firmware/src')
ENCODER = 'services/DaqifiPB/NanoPB_Encoder.c'
SCPI = 'services/SCPI/SCPIInterface.c'
CASES = ('analog_in_port_range', 'analog_in_port_range_priv', 'analog_in_res',
         'analog_in_res_priv')

PRE = r'''
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "HAL/ADC/AD7609Scale.h"
typedef enum { AIn_MC12bADC, AIn_AD7609 } AInType;
typedef struct {
    uint8_t DaqifiAdcChannelId;
    AInType Type;
    struct {
        struct { bool IsPublic, IsTemperatureSensor, AllowDifferential; int ChannelType; } MC12b;
        struct { bool IsPublic; } AD7609;
    } Config;
} AInChannel;
#define AInChannel_IsPublic(c) ((c)->Type == AIn_MC12bADC ? (c)->Config.MC12b.IsPublic \
                                                          : (c)->Config.AD7609.IsPublic)
typedef struct { double CalM, CalB; } AInRuntimeConfig;
static struct {
    int BoardVariant;
    struct { AInChannel Data[2]; uint32_t Size; } AInChannels;
    struct { struct { struct { struct { uint32_t Resolution; } MC12b, AD7609; } Config; } Data[2]; } AInModules;
} board, *pBoardConfig = &board;
static struct { struct { double Range; } Data[2]; } modules, *pRuntimeAInModules = &modules;
static struct {
    float analog_in_port_range[16], analog_in_port_range_priv[8];
    uint32_t analog_in_port_range_count, analog_in_port_range_priv_count;
    uint32_t analog_in_res, analog_in_res_priv;
} message;
enum { DaqifiOutMessage_analog_in_port_range_tag, DaqifiOutMessage_analog_in_port_range_priv_tag,
       DaqifiOutMessage_analog_in_res_tag, DaqifiOutMessage_analog_in_res_priv_tag };
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
typedef struct { char out[1024]; } scpi_t;
static void scpi_printf(scpi_t *c, const char *fmt, ...) {
    size_t n = strlen(c->out);
    va_list a;
    va_start(a, fmt);
    vsnprintf(c->out + n, sizeof c->out - n, fmt, a);
    va_end(a);
}
static void CapJsonDouble(char *out, size_t n, double v) { snprintf(out, n, "%g", v); }
'''

MAIN = r'''
static int bad;
static void Expect(bool ok, const char *what, double got, double want) {
    if (ok) return;
    printf("%s: %.6f, expected %.6f\n", what, got, want);
    bad = 1;
}
static void ExpectJson(const AInChannel *ch, double range, const char *want) {
    static const AInRuntimeConfig cal = { 1.0, 0.0 };
    scpi_t c = { "" };
    EmitAinChannelJson(&c, ch, &cal, range, 0);
    if (strstr(c.out, want)) return;
    char *got = strstr(c.out, "\"ranges\"");
    printf("CONF:CAP:JSON? has %.44s, expected %s\n", got ? got : "no ranges", want);
    bad = 1;
}
static void Encode(void) {
    memset(&message, 0, sizeof message);
    for (int tag = 0; tag < 4; tag++) EncodeTag(tag);
}
int main(void) {
    static const int32_t codes[] = { 131071, 65536, 1, 0, -1, -65536, -131071, -131072 };
    char json[64];

    /* NQ3: channel 0 on the AD7609, and the private monitoring input behind it. */
    board.BoardVariant = 3;
    board.AInChannels.Size = 2;
    board.AInChannels.Data[0] = (AInChannel){ .Type = AIn_AD7609, .Config.AD7609.IsPublic = true };
    board.AInChannels.Data[1] = (AInChannel){ .Type = AIn_MC12bADC };
    board.AInModules.Data[AIn_MC12bADC].Config.MC12b.Resolution = MC12B_RESOLUTION;
    board.AInModules.Data[AIn_AD7609].Config.AD7609.Resolution = AD7609_RESOLUTION;
    modules.Data[AIn_MC12bADC].Range = MC12B_RANGE;
    modules.Data[AIn_AD7609].Range = AD7609_RANGE;
    for (int pass = 0; pass < 2; pass++) {
        double range = modules.Data[AIn_AD7609].Range;
        /* The device divides by 131071, a host by 131072 a side: 1 LSB apart at full scale. */
        double lsb = range / AD7609_MAX_VALUE;
        Encode();
        Expect(message.analog_in_port_range_count == 1, "NQ3 public ranges",
               message.analog_in_port_range_count, 1);
        for (unsigned i = 0; i < sizeof codes / sizeof codes[0]; i++) {
            double host = (double)codes[i] / message.analog_in_res * message.analog_in_port_range[0];
            double device = AD7609_ScaleToVolts(codes[i], range, 1.0, 0.0);
            char what[80];
            snprintf(what, sizeof what, "NQ3 +/-%g V, code %d, volts on the host", range, (int)codes[i]);
            Expect(fabs(host - device) <= lsb + 1e-9, what, host, device);
        }
        Expect(message.analog_in_port_range_priv_count == 1
               && message.analog_in_port_range_priv[0] == (float)MC12B_RANGE,
               "NQ3 private MC12b range", message.analog_in_port_range_priv[0], MC12B_RANGE);
        snprintf(json, sizeof json, "\"ranges\":[{\"min\":%.3f,\"max\":%.3f}]", -range, range);
        ExpectJson(&board.AInChannels.Data[0], range, json);
        board.AInChannels.Data[0].Config.AD7609.IsPublic = false;   /* a private AD7609 input too */
        board.AInChannels.Data[1].Config.MC12b.IsPublic = true;
        Encode();
        Expect(message.analog_in_port_range_priv[0] == (float)(2.0 * range), "NQ3 private AD7609 range",
               message.analog_in_port_range_priv[0], 2.0 * range);
        board.AInChannels.Data[0].Config.AD7609.IsPublic = true;
        board.AInChannels.Data[1].Config.MC12b.IsPublic = false;
        modules.Data[AIn_AD7609].Range = 5.0;                       /* what a client can store */
    }

    /* NQ1: 0 to Range, one public and one private input, unchanged to the bit. */
    board.BoardVariant = 1;
    board.AInChannels.Data[0] = (AInChannel){ .Type = AIn_MC12bADC, .Config.MC12b.IsPublic = true };
    Encode();
    Expect(message.analog_in_res == MC12B_RESOLUTION && message.analog_in_res_priv == MC12B_RESOLUTION,
           "NQ1 resolution", message.analog_in_res, MC12B_RESOLUTION);
    Expect(message.analog_in_port_range_count == 1 && message.analog_in_port_range[0] == (float)MC12B_RANGE,
           "NQ1 public range", message.analog_in_port_range[0], MC12B_RANGE);
    Expect(message.analog_in_port_range_priv_count == 1
           && message.analog_in_port_range_priv[0] == (float)MC12B_RANGE,
           "NQ1 private range", message.analog_in_port_range_priv[0], MC12B_RANGE);
    snprintf(json, sizeof json, "\"ranges\":[{\"min\":0.000,\"max\":%.3f}]", MC12B_RANGE);
    ExpectJson(&board.AInChannels.Data[0], MC12B_RANGE, json);
    return bad;
}
'''

SPAN = '(float) (2.0 * pRuntimeAInModules->Data[AIn_AD7609].Range)'
HALF = '(float) pRuntimeAInModules->Data[AIn_AD7609].Range'
UNIPOLAR = '(float) pRuntimeAInModules->Data[AIn_MC12bADC].Range'
MUTANTS = (
    ('the public range is the half span, as before the fix', ENCODER,
     'range[chan++] =\n                                    ' + SPAN,
     'range[chan++] =\n                                    ' + HALF),
    ('the private range is the half span', ENCODER,
     'range_priv[chan++] =\n                                    ' + SPAN,
     'range_priv[chan++] =\n                                    ' + HALF),
    ('the MC12b range is doubled too', ENCODER, UNIPOLAR,
     '(float) (2.0 * pRuntimeAInModules->Data[AIn_MC12bADC].Range)'),
    ('the capability range is halved, as before the fix', SCPI,
     'rangeMin = -moduleRange;\n        rangeMax =  moduleRange;',
     'rangeMin = -moduleRange / 2.0;\n        rangeMax =  moduleRange / 2.0;'),
)


def one(pattern, text, what):
    hits = re.findall(pattern, text, re.M | re.S)
    if len(hits) != 1:
        sys.exit('%s: found %d times, not once' % (what, len(hits)))
    return hits[0]


def read(path):
    with open(os.path.join(SRC, path), encoding='utf-8') as f:
        return f.read()


def shipped_numbers():
    """The resolution and Range each module ships with, as C defines."""
    board, defaults = read('state/board/NQ3BoardConfig.c'), read('state/runtime/NQ3RuntimeDefaults.c')
    out = []
    for name, res in (('MC12B', r'\{ \.Resolution = (\d+)\}'),
                      ('AD7609', r'\.OSMode = \d+,\s*\.Resolution = (\d+)')):
        rng = r'\.Range = ([\d.]+)\},\s*// %s' % ('MC12bADC' if name == 'MC12B' else name)
        out.append('#define %s_RESOLUTION %su' % (name, one(res, board, name + ' resolution')))
        out.append('#define %s_RANGE %s' % (name, one(rng, defaults, name + ' range')))
    return '\n'.join(out) + '\n'


def check(sources):
    """'' when host and device agree, else what went wrong."""
    code = 'static void EncodeTag(int tag) {\n    switch (tag) {\n'
    for case in CASES:
        code += one(r'^ {12}case DaqifiOutMessage_%s_tag:\n {12}\{.*?^ {12}\}\n' % case,
                    sources[ENCODER], case + ' case')
    code += '    }\n}\n' + one(r'^static void EmitAinChannelJson\(.*?^\}\n', sources[SCPI],
                               'EmitAinChannelJson()')
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
        with open(c, 'w', encoding='utf-8') as f:
            f.write(PRE + shipped_numbers() + code + MAIN)
        r = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall', '-I', SRC, '-o', exe, c, '-lm'],
                           capture_output=True, text=True)
        if r.returncode:
            return 'does not compile:\n' + r.stderr
        r = subprocess.run([exe], capture_output=True, text=True)
        return '' if r.returncode == 0 else 'wrong values:\n' + r.stdout


def self_test(sources):
    control = check(sources)
    failed = ['the unchanged source fails: ' + control] if control else []
    for name, path, old, new in MUTANTS:
        if old not in sources[path]:
            why = 'nothing to change'
        else:
            why = check({**sources, path: sources[path].replace(old, new)})
        # Only wrong values count: a mutant that does not build proves nothing.
        if not why.startswith('wrong values'):
            failed.append('%s: %s' % (name, why or 'not caught'))
    for line in failed:
        print('FAIL', line)
    print('self-test: %d mutants, %d problems' % (len(MUTANTS), len(failed)))
    return 1 if failed else 0


def main(argv):
    if argv not in ([], ['--self-test']):
        print(__doc__)
        return 2
    sources = {path: read(path) for path in (ENCODER, SCPI)}
    if argv:
        return self_test(sources)
    why = check(sources)
    print('FAIL ' + why if why else 'ok: a host scales an AD7609 code to the voltage the device reads')
    return 1 if why else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
