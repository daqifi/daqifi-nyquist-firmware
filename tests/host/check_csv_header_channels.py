#!/usr/bin/env python3
"""The CSV header names the channels the rows carry, on every board that builds.

The rows come from the channel mapping: channels that are enabled AND public.
The header used to test only the enable flag for board slots 0-15. On NQ1 the
always-enabled monitoring channels start at slot 16, so both agreed. On NQ3
they are slots 8-15, so the header named seven channels no row has, and a
reader that compares the field counts (daqifi-core's SD log import) dropped
every row.

This compiles the real csv_encoder.c (its project includes replaced by the
stubs below), the real channel selection and mapping functions of streaming.c,
and the real channel tables and runtime defaults of NQ1 and NQ3. It queues one
sample set per session, in raw mode, whose values name their board slot, and
parses what csv_Encode writes. For classic and compact CSV, with analog
channels, the digital port, or both, it requires:

  - the header has as many fields as the row
  - the header names exactly the selected user channels (and the digital port)
  - each value is under its own channel's name
  - the header for a split SD file is the same header

NQ2 is left out: it does not build (its AIn_AD7173 type is commented out).

--self-test puts the enable-flag test back into each layout's loop and
requires NQ3 to fail and NQ1 to pass.

Usage: check_csv_header_channels.py [--self-test]
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.normpath(os.path.join(HERE, '../../firmware/src'))
BOARDS = ('NQ1', 'NQ3')

# The hardware names the tables use; only their being distinct matters here.
DEFINITIONS_H = r'''
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef int GPIO_PIN;
typedef enum { %s } ADCHS_CHANNEL_NUM;
typedef enum { %s } ADCHS_MODULE_MASK;
'''

PRE = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "state/data/AInSample.h"
#include "state/runtime/AInRuntimeConfig.h"
#include "state/runtime/StreamingRuntimeConfig.h"
#include "Util/SampleEmit.h"

#define LOG_E(...) ((void)0)
#define LOG_E_SESSION(...) ((void)0)
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define DAQIFI_PRODUCT_NAME "Nyquist"

typedef struct { int unused; } tBoardData;
typedef struct { uint32_t Timestamp; uint32_t Values; } DIOSample;
typedef struct {
    AInArray AInChannels;
    struct { int TSTimerIndex; } StreamingConfig;
    const char* const* csvChannelHeadersFirst;
    const char* const* csvChannelHeadersSubsequent;
} tBoardConfig;
enum { BOARDCONFIG_ALL_CONFIG, BOARDCONFIG_VARIANT, BOARDCONFIG_SERIAL_NUMBER };
enum { BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE, BOARDRUNTIMECONFIG_AIN_CHANNELS,
       BOARDRUNTIME_STREAMING_CONFIGURATION };

static tBoardConfig board;
static AInRuntimeArray runtime;
static bool dioEnable;
static StreamingRuntimeConfig streamCfg;
static void *BoardConfig_Get(int which, uint8_t i) {
    (void)i;
    return which == BOARDCONFIG_ALL_CONFIG ? (void *)&board : NULL;
}
static void *BoardRunTimeConfig_Get(int which) {
    switch (which) {
    case BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE: return &dioEnable;
    case BOARDRUNTIMECONFIG_AIN_CHANNELS:      return &runtime;
    default:                                   return &streamCfg;
    }
}
static uint32_t TimerApi_FrequencyGet(int t) { (void)t; return 50000000u; }

/* Raw mode: no value is converted. */
static double ADC_ConvertToVoltageByIndex(uint8_t i, uint32_t v) { (void)i; (void)v; abort(); }

#define ENC_BUF 8192u
static uint32_t Streaming_GetEncoderBufferSize(void) { return ENC_BUF; }
static bool Streaming_DioInSet(void) { return dioEnable; }
static void Streaming_ReportEncoderSampleLoss(uint32_t n) { (void)n; abort(); }
static void Streaming_NoteAinEncoded(uint8_t e) { (void)e; }
static void Streaming_NoteDioEncoded(uint8_t e) { (void)e; }

static AInPublicSampleList_t *queued;     /* a queue of one set */
bool AInSampleList_PeekFront(AInPublicSampleList_t **p) { *p = queued; return queued != NULL; }
bool AInSampleList_PopFront(AInPublicSampleList_t **p) {
    *p = queued; queued = NULL; return *p != NULL; }
void AInSampleList_FreeToPool(AInPublicSampleList_t *p) { free(p); }
'''

MAIN = r'''
#define TS 777u
#define DIO_VAL 4242u
#define VAL(slot) (1000u + (slot))

static int fails;

static unsigned split(char *line, char **f, unsigned max) {
    unsigned n = 0;
    for (char *s = line; ; s++) {
        if (n < max) f[n] = s;
        n++;
        s = strchr(s, ',');
        if (s == NULL) return n;
        *s = '\0';
    }
}

/* One session: user channels `sel` on, the digital port as given. */
static void session(const char *name, const tBoardConfig *b, const AInRuntimeArray *defaults,
                    uint32_t sel, bool dio, StreamingEncoding enc) {
    const bool compact = enc == Streaming_CsvCompact;
    char what[96];
    snprintf(what, sizeof what, "%s %s sel=0x%04x dio=%d", name,
             compact ? "compact" : "classic", (unsigned)sel, dio);
    board = *b;
    runtime = *defaults;
    for (unsigned i = 0; i < 16; i++)
        if ((sel >> i) & 1u) runtime.Data[i].IsEnabled = true;
    dioEnable = dio;
    streamCfg.Encoding = enc;
    streamCfg.RawOutputMode = true;
    Streaming_BuildChannelMapping(&board, &runtime);
    csv_ResetEncoder();

    const AInChannelMapping *m = Streaming_GetChannelMapping();
    queued = calloc(1, sizeof *queued + (m->count + 1u) * sizeof(uint32_t));
    queued->Timestamp = TS;
    queued->channelCount = m->count;
    queued->validMask = (uint16_t)((1u << m->count) - 1u);
    for (unsigned j = 0; j < m->count; j++) queued->Values[j] = VAL(m->configIndices[j]);
    if (dio) *AInSample_DioSlot(queued) = AInSample_PackDio(0xFFFFu, DIO_VAL);

    static char out[ENC_BUF], again[ENC_BUF];
    static tBoardData data;
    const size_t len = csv_Encode(&data, NULL, (uint8_t *)out, sizeof out);
    const size_t splitLen = csv_GenerateHeaderToBuffer(again, sizeof again);
    if (splitLen == 0 || splitLen >= len || memcmp(out, again, splitLen) != 0) {
        printf("FAIL %s: the split-file header is not the session's header\n", what);
        fails++;
    }

    /* The column line is the first without '#'; the row follows it. */
    char *cols = out;
    while (*cols == '#') cols = strchr(cols, '\n') + 1;
    char *row = strchr(cols, '\n');
    *row++ = '\0';
    char *end = strchr(row, '\n');
    if (end == NULL || end + 1 != out + len) {
        printf("FAIL %s: not one row after the header\n", what);
        fails++;
        return;
    }
    *end = '\0';

    /* What both lines must be, from the selection alone. */
    char wantCols[512] = "", wantRow[512] = "";
    size_t c = 0, r = 0;
    if (compact) {
        c += (size_t)sprintf(wantCols + c, ",timestamp");
        r += (size_t)sprintf(wantRow + r, ",%u", TS);
    }
    for (unsigned i = 0; i < 16; i++) {
        if (!((sel >> i) & 1u)) continue;
        if (!compact) {
            c += (size_t)sprintf(wantCols + c, ",ain%u_ts", i);
            r += (size_t)sprintf(wantRow + r, ",%u", TS);
        }
        c += (size_t)sprintf(wantCols + c, ",ain%u_val", i);
        r += (size_t)sprintf(wantRow + r, ",%u", VAL(i));
    }
    if (dio) {
        sprintf(wantCols + c, ",dio_ts,dio_val");
        sprintf(wantRow + r, ",%u,%u", TS, DIO_VAL);
    }
    const bool colsOk = strcmp(cols, wantCols + 1) == 0;
    const bool rowOk = strcmp(row, wantRow + 1) == 0;
    if (!colsOk || !rowOk) {
        char colsText[1024];
        snprintf(colsText, sizeof colsText, "%s", cols);
        char *f[64];
        const unsigned nc = split(cols, f, 64), nr = split(row, f, 64);
        printf("FAIL %s: header %u fields, row %u fields%s\n  header: %s\n  want:   %s\n",
               what, nc, nr, rowOk ? "" : " (and the row is wrong)", colsText, wantCols + 1);
        fails++;
    }
}

int main(void) {
    static const struct { uint32_t sel; bool dio; } S[] = {
        { 0x0001u, false }, { 0x00A4u, false },   /* analog only */
        { 0x0000u, true },                        /* digital only */
        { 0x0008u, true }, { 0x00FFu, true },     /* both */
    };
    for (unsigned k = 0; k < sizeof S / sizeof S[0]; k++)
        for (unsigned e = 0; e < 2; e++)
            session(BOARD_NAME, &boardTable, &runtimeTable, S[k].sel, S[k].dio,
                    e ? Streaming_CsvCompact : Streaming_Csv);
    /* NQ1 has 16 user channels. */
    if (AInChannel_IsPublic(&boardTable.AInChannels.Data[15]))
        for (unsigned e = 0; e < 2; e++)
            session(BOARD_NAME, &boardTable, &runtimeTable, 0xFFFFu, true,
                    e ? Streaming_CsvCompact : Streaming_Csv);
    return fails ? 1 : 0;
}
'''


def read(rel):
    with open(os.path.join(SRC, rel), encoding='utf-8', newline='') as f:
        return f.read().replace('\r\n', '\n')


def one(rel, pattern):
    """The single match of `pattern` in the file, or exit with the reason."""
    found = [m.group(m.lastindex or 0)
             for m in re.finditer(pattern, read(rel), re.M | re.S)]
    if len(found) != 1:
        sys.exit('check_csv_header_channels: %s: %r found %d times, not once'
                 % (rel, pattern, len(found)))
    return found[0]


def streaming_code():
    """streaming.c's channel mapping: its state and the functions on it."""
    rel = 'services/streaming.c'
    return ''.join(one(rel, p) for p in (
        r'^static AInChannelMapping gChannelMapping = [^\n]*\n',
        r'^static uint64_t gChannelMappingSelection = [^\n]*\n',
        r'^static bool gChannelMappingDio = [^\n]*\n',
        r'^uint64_t Streaming_ComputeChannelSelection\(.*?^\}\n',
        r'^uint8_t Streaming_BuildChannelMapping\(.*?^\}\n',
        r'^const AInChannelMapping\* Streaming_GetChannelMapping\(void\) \{.*?^\}\n',
        r'^uint64_t Streaming_GetChannelMappingSelection\(void\) \{.*?^\}\n'))


def board_code(board):
    """The board's channel table, runtime defaults and CSV column names."""
    table = r'^    \.AInChannels =\s*(\{.*?^        \.Size = \d+,?\n    \})'
    monitoring = re.sub(r'^#(?:include|pragma)[^\n]*\n', '',
                        read('state/board/CommonMonitoringChannels.h'), flags=re.M)
    names = ''.join(
        'static ' + one('state/board/CommonBoardConfig.c',
                        r'^const char\* const COMMON_CSV_CHANNEL_HEADERS_%s\[16\] = \{.*?^\};\n' % which)
        for which in ('FIRST', 'SUBSEQUENT'))
    return ('%s\n%s#define BOARD_NAME "%s"\n'
            'static const tBoardConfig boardTable = {\n    .AInChannels = %s,\n'
            '    .csvChannelHeadersFirst = COMMON_CSV_CHANNEL_HEADERS_FIRST,\n'
            '    .csvChannelHeadersSubsequent = COMMON_CSV_CHANNEL_HEADERS_SUBSEQUENT,\n};\n'
            'static const AInRuntimeArray runtimeTable = %s;\n'
            % (monitoring, names, board,
               one('state/board/%sBoardConfig.c' % board, table),
               one('state/runtime/%sRuntimeDefaults.c' % board, table)))


def run(board, encoder):
    """(ok, output); ok is None when it does not compile."""
    tables = board_code(board)
    code = (PRE + tables + streaming_code()
            + re.sub(r'^#include "(?!Util/(?:IntFmt|FixedPointFmt)\.h")[^\n]*\n', '',
                     encoder, flags=re.M)
            + MAIN)
    enums = tuple(', '.join(sorted(set(re.findall(p, tables))))
                  for p in (r'\bADCHS_CH\d+\b', r'\bADCHS_MODULE\d_MASK\b'))
    with tempfile.TemporaryDirectory() as tmp:
        for name, text in (('uut.c', code), ('configuration.h', '#pragma once\n'),
                           ('definitions.h', DEFINITIONS_H % enums)):
            with open(os.path.join(tmp, name), 'w', encoding='utf-8') as f:
                f.write(text)
        exe = os.path.join(tmp, 'uut')
        r = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall',
                            '-Wno-unused-function', '-I' + tmp, '-I' + SRC,
                            '-o', exe, os.path.join(tmp, 'uut.c'), '-lm'],
                           capture_output=True, text=True)
        if r.returncode:
            return None, 'does not compile:\n' + r.stderr
        r = subprocess.run([exe], capture_output=True, text=True, timeout=30)
        return r.returncode == 0, r.stdout or 'exit %d\n' % r.returncode


def self_test(encoder):
    """The enable-flag test, back in one layout's loop at a time."""
    old = 'if ((selection & ((uint64_t)1u << i)) != 0u) {'
    new = ('if (((AInRuntimeArray*)BoardRunTimeConfig_Get('
           'BOARDRUNTIMECONFIG_AIN_CHANNELS))->Data[i].IsEnabled) {')
    parts = encoder.split(old)
    if len(parts) != 3:
        return ['the header loops are not where the mutants expect them']
    bad = []
    for name, mutant in (('compact', parts[0] + new + parts[1] + old + parts[2]),
                         ('classic', parts[0] + old + parts[1] + new + parts[2])):
        for board, want in (('NQ1', True), ('NQ3', False)):
            ok, out = run(board, mutant)
            if ok is not want or (not want and 'FAIL NQ3 ' + name not in out):
                bad.append('%s loop on the enable flag, %s: %s'
                           % (name, board, out if ok is not True else 'SURVIVED'))
    return bad


def main():
    encoder = read('services/csv_encoder.c')
    if sys.argv[1:] == ['--self-test']:
        bad = self_test(encoder)
        if bad:
            print('check_csv_header_channels: self-test:\n  ' + '\n  '.join(bad))
            return 1
        print('check_csv_header_channels: self-test OK (2 mutants killed)')
        return 0
    failed = False
    for board in BOARDS:
        ok, out = run(board, encoder)
        if ok:
            print('check_csv_header_channels: %s OK' % board)
        else:
            print('check_csv_header_channels: %s FAILED\n%s' % (board, out))
            failed = True
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
