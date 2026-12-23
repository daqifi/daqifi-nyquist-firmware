#!/usr/bin/env python3
"""#1526: the encodings an SD-only session waits with encode a backlog right.

A wait leaves a backlog in the sample queues, and the next encode drains it.
Streaming_SdWaits lets a session wait only with CSV (both layouts) and with
protobuf while the digital port is off. This proves those encoders put out
every backlogged sample as itself: its own timestamp, its own values and, for
CSV, its own digital word -- nothing merged, dropped or repeated.

The encoders are taken out of the firmware verbatim (csv_Encode and
tryWriteRow; Nanopb_EncodeStreamingFast with the message writer, the
standalone digital message and the nanopb field encoder), compiled against stub sample queues, and linked with
the real nanopb and the real generated DaqifiOutMessage.pb.c, so the protobuf
side is read back with the real decoder. A session is played: a 40-sample
backlog builds, then 60 ticks each followed by an encode pass in the shape of
streaming.c's batch loop (a full-buffer call, then calls with what is left),
then the queues drain. The output is decoded and compared sample by sample.

Also played, and required to decode right: protobuf WITH the digital port.
#1567 (fixed on main) pairs each set with its own tick's digital sample, so a
backlog no longer moves digital values to later timestamps. That session still
does not wait in this PR; the result is recorded for that later decision.

The stub queues are checked to be empty at the end of every session, so
nothing is left unencoded and silently uncounted. The CSV-with-digital-port
controls (#1570) must FAIL; see main() below.

Values are written in raw mode (codes, not volts): the question is which
sample goes where, not how a code becomes a voltage.

Usage:  check_1526_backlog_encoders.py <csv_encoder.c> <NanoPB_Encoder.c>
        check_1526_backlog_encoders.py --self-test <csv_encoder.c> <NanoPB_Encoder.c>
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.join(HERE, '..', '..', 'firmware', 'src')
PB_DIR = os.path.join(FW, 'services', 'DaqifiPB')
NANOPB = os.path.join(FW, 'libraries', 'nanopb')

CSV_PARTS = (
    ('tryWriteRow', r'^static size_t tryWriteRow\(.*?^\}\n'),
    ('csv_Encode', r'^size_t csv_Encode\(.*?^\}\n'),
)
PB_PARTS = (
    ('the size defines', r'^#define PB_VARINT32_MAX.*?^\)\n'),
    ('encode_streaming_fields', r'^static bool encode_streaming_fields\(.*?^\}\n'),
    ('encode_streaming_msg_delimited', r'^static size_t encode_streaming_msg_delimited\(.*?^\}\n'),
    ('encode_dio_standalone', r'^static bool encode_dio_standalone\(.*?^\}\n'),
    ('Nanopb_EncodeStreamingFast', r'^size_t Nanopb_EncodeStreamingFast\(.*?^\}\n'),
)

PRE = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pb_encode.h"
#include "pb_decode.h"
#include "DaqifiOutMessage.pb.h"
#include "Util/IntFmt.h"

#define MAX_AIN_PUBLIC_CHANNELS 16
#define MAX_DIO_CHANNEL 16
#define NCH 5
#define ENC_BUF 8192u   /* the default encoder buffer */
#define TICKS 100u
#define BACKLOG 40u
#define DQ_LIMIT 256u   /* the digital queue: MAX_DIO_SAMPLE_COUNT */

typedef struct { size_t Size; uint8_t Data[65]; } NanopbFlagsArray;
typedef struct { uint32_t Timestamp; uint8_t statsEpoch; uint32_t Values; } DIOSample;
typedef struct { int unused; } DIOSampleList;
typedef struct { DIOSampleList DIOSamples; uint32_t StreamTrigStamp; } tBoardData;
typedef struct { uint32_t Timestamp; uint16_t validMask; uint8_t channelCount;
                 uint8_t statsEpoch; uint32_t Values[]; } AInPublicSampleList_t;
typedef struct { uint8_t count; uint8_t channelIds[16]; uint8_t configIndices[16];
                 uint16_t t1DirectMask; uint8_t hwChannelIds[16]; } AInChannelMapping;
typedef struct { int unused; } AInRuntimeArray;
typedef enum { Streaming_ProtoBuffer = 0, Streaming_Json = 1, Streaming_Csv = 2,
               Streaming_CsvCompact = 3 } StreamingEncoding;
typedef struct { uint8_t VoltagePrecision; StreamingEncoding Encoding; bool RawOutputMode; } StreamingRuntimeConfig;
typedef struct { struct { bool IsInput; } Data[16]; } DIORuntimeArray;
typedef struct { struct { size_t Size; } DIOChannels; } tBoardConfig;
enum { BOARDRUNTIMECONFIG_AIN_CHANNELS, BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE,
       BOARDRUNTIME_STREAMING_CONFIGURATION, BOARDRUNTIMECONFIG_DIO_CHANNELS,
       BOARDCONFIG_ALL_CONFIG };
#define LOG_E(...) ((void)0)
#define LOG_I(...) ((void)0)
#define LOG_E_SESSION(...) ((void)0)

/* ---- the session's settings ---- */
static AInRuntimeArray ainCfg;
static bool dioOn;
static StreamingRuntimeConfig streamCfg = { 4, Streaming_Csv, true };
static DIORuntimeArray dioCfg;
static tBoardConfig boardCfg = { { 16 } };
static AInChannelMapping mapping = { NCH, {0}, {0}, 0, {0} };
static void *BoardRunTimeConfig_Get(int which) {
    switch (which) {
    case BOARDRUNTIMECONFIG_AIN_CHANNELS: return &ainCfg;
    case BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE: return &dioOn;
    case BOARDRUNTIME_STREAMING_CONFIGURATION: return &streamCfg;
    case BOARDRUNTIMECONFIG_DIO_CHANNELS: return &dioCfg;
    }
    return NULL;
}
static const tBoardConfig *BoardConfig_Get(int which, int i) { (void)which; (void)i; return &boardCfg; }
static const AInChannelMapping *Streaming_GetChannelMapping(void) { return &mapping; }
static uint32_t Streaming_GetEncoderBufferSize(void) { return ENC_BUF; }
static unsigned lostReported;
static void Streaming_ReportEncoderSampleLoss(uint32_t n) { lostReported += n; }
static void Streaming_NoteAinEncoded(uint8_t e) { (void)e; }
static void Streaming_NoteDioEncoded(uint8_t e) { (void)e; }
/* Volts are never formatted: the session runs in raw mode. */
static double ADC_ConvertToVoltageByIndex(uint8_t i, uint32_t v) { (void)i; (void)v; abort(); }
static bool sample_emit_to_int32(double d, int32_t *o) { (void)d; (void)o; abort(); }
static bool sample_emit_is_numeric(double d) { (void)d; abort(); }
static bool fixedfmt_can_format(double d, unsigned p) { (void)d; (void)p; abort(); }
static char *fixedfmt_to_str(double d, unsigned p, char *b, size_t n) { (void)d; (void)p; (void)b; (void)n; abort(); }

/* ---- the two sample queues: FIFOs of what one tick produced. Full, each
 * drops the NEWEST sample, as the firmware's do (DIOSampleList_PushBack is an
 * xQueueSend with no wait; the analog pool refuses an allocation). ---- */
#define QCAP 4096u
static unsigned aLimit = 1100u;            /* the analog pool */
static unsigned dropA = ~0u, dropD = ~0u;  /* a tick whose analog / digital sample is lost */
static AInPublicSampleList_t *aq[QCAP];
static unsigned aHead, aLen;
static DIOSample dq[QCAP];
static unsigned dHead, dLen;
static bool AInSampleList_PeekFront(AInPublicSampleList_t **p) {
    if (!aLen) { *p = NULL; return false; } *p = aq[aHead]; return true; }
static bool AInSampleList_PopFront(AInPublicSampleList_t **p) {
    if (!aLen) { *p = NULL; return false; }
    *p = aq[aHead]; aHead = (aHead + 1) % QCAP; aLen--; return true; }
static void AInSampleList_FreeToPool(AInPublicSampleList_t *p) { free(p); }
static uint32_t AInSampleList_Size(void) { return aLen; }
static bool DIOSampleList_PeekFront(DIOSampleList *l, DIOSample *s) {
    (void)l; if (!dLen) return false; *s = dq[dHead]; return true; }
static bool DIOSampleList_PopFront(DIOSampleList *l, DIOSample *s) {
    (void)l; if (!dLen) return false; *s = dq[dHead]; dHead = (dHead + 1) % QCAP; dLen--; return true; }

/* What tick k produced: every field differs from every other tick's. */
static uint32_t TS(unsigned k) { return 1000u + 37u * k; }
static uint32_t VAL(unsigned k, unsigned j) { return 100000u * (j + 1u) + k; }
static uint32_t DIO(unsigned k) { return (k * 2654435761u) & 0xFFFFu; }
static void tick(unsigned k) {
    if (aLen < aLimit && k != dropA) {
        AInPublicSampleList_t *s = malloc(sizeof *s + NCH * sizeof(uint32_t));
        s->Timestamp = TS(k); s->validMask = (1u << NCH) - 1u; s->channelCount = NCH;
        s->statsEpoch = 0;
        for (unsigned j = 0; j < NCH; j++) s->Values[j] = VAL(k, j);
        aq[(aHead + aLen++) % QCAP] = s;
    }
    if (dioOn && dLen < DQ_LIMIT && k != dropD) {
        DIOSample d = { TS(k), 0, DIO(k) };
        dq[(dHead + dLen++) % QCAP] = d;
    }
}
'''

CSV_PRE = r'''
static bool csvHeaderSent = true;   /* the header is not under test */
static size_t generateHeader(char *o, size_t r, AInRuntimeArray *c, bool d, bool k) {
    (void)o; (void)r; (void)c; (void)d; (void)k; return 0; }
'''

MAIN = r'''
typedef size_t (*EncFn)(tBoardData *, NanopbFlagsArray *, uint8_t *, size_t);
static size_t pbEnc(tBoardData *s, NanopbFlagsArray *f, uint8_t *b, size_t n) {
    return Nanopb_EncodeStreamingFast(s, f, b, n); }
static size_t csvEnc(tBoardData *s, NanopbFlagsArray *f, uint8_t *b, size_t n) {
    return csv_Encode(s, f, b, n); }

static uint8_t out[1u << 20];
static size_t outLen;
static tBoardData board;

/* One pass of streaming.c's batch loop (streaming_Task), in its shape: at
 * most STREAMING_BATCH_MAX calls; stop when both queues are empty; after the
 * first call, stop below STREAMING_BATCH_MIN_ROOM; the fields of each call
 * name the queues that hold data at that moment. Both constants are read out
 * of streaming.c by the Makefile target, so they cannot drift from it. */
static unsigned deepest;   /* most samples queued at any encode call */
static void pass(EncFn enc) {
    static uint8_t buf[ENC_BUF + 1];
    size_t used = 0;
    for (unsigned b = 0; b < STREAMING_BATCH_MAX; b++) {
        const bool ainNow = aLen > 0, dioNow = dLen > 0;
        if (aLen > deepest) deepest = aLen;
        if (!ainNow && !dioNow) break;
        if (b > 0 && ENC_BUF - used < STREAMING_BATCH_MIN_ROOM) break;
        NanopbFlagsArray f = { 0, {0} };
        f.Data[f.Size++] = DaqifiOutMessage_msg_time_stamp_tag;
        if (ainNow) f.Data[f.Size++] = DaqifiOutMessage_analog_in_data_tag;
        if (dioNow) {
            f.Data[f.Size++] = DaqifiOutMessage_digital_data_tag;
            f.Data[f.Size++] = DaqifiOutMessage_digital_port_dir_tag;
        }
        size_t n = enc(&board, &f, buf + used, ENC_BUF - used);
        if (n == 0) break;
        used += n;
    }
    memcpy(out + outLen, buf, used); outLen += used;
}

static unsigned backlog = BACKLOG;
static void session(EncFn enc) {
    outLen = 0; lostReported = 0; deepest = 0;
    unsigned k = 0;
    for (; k < backlog; k++) tick(k);              /* the wait */
    for (; k < backlog + TICKS - BACKLOG; k++) { tick(k); pass(enc); }
    for (int i = 0; i < 1000 && (aLen || dLen); i++) pass(enc);
}

static const char *what;
static int bad;
#define FAILS(...) do { printf("%s: ", what); printf(__VA_ARGS__); printf("\n"); return 1; } while (0)

/* Decode the CSV and compare row r with tick r. 0 when every row is right. */
static int checkCsv(bool compact) {
    char *p = (char *)out, *end = (char *)out + outLen;
    unsigned r = 0;
    *end = 0;
    while (p < end) {
        char *nl = strchr(p, '\n');
        if (!nl) FAILS("row %u has no end", r);
        *nl = 0;
        uint32_t f[2 * NCH + 2]; unsigned n = 0;
        for (char *q = p; n < 2 * NCH + 2; n++) {
            char *e; f[n] = (uint32_t)strtoul(q, &e, 10);
            if (e == q) FAILS("row %u field %u is empty: '%s'", r, n, p);
            if (*e != ',') { n++; break; }
            q = e + 1;
        }
        const unsigned want = (compact ? 1 + NCH : 2 * NCH) + (dioOn ? 2 : 0);
        if (n != want) FAILS("row %u has %u fields, not %u: '%s'", r, n, want, p);
        unsigned i = 0;
        if (compact && f[i++] != TS(r)) FAILS("row %u carries timestamp %u, not %u", r, f[0], TS(r));
        for (unsigned j = 0; j < NCH; j++) {
            if (!compact && f[i++] != TS(r)) FAILS("row %u ch %u timestamp %u, not %u", r, j, f[i - 1], TS(r));
            if (f[i++] != VAL(r, j)) FAILS("row %u ch %u value %u, not %u", r, j, f[i - 1], VAL(r, j));
        }
        if (dioOn) {
            if (f[i++] != TS(r)) FAILS("row %u digital timestamp %u, not %u", r, f[i - 1], TS(r));
            if (f[i++] != DIO(r)) FAILS("row %u digital word %u, not %u", r, f[i - 1], DIO(r));
        }
        r++; p = nl + 1;
    }
    if (r != TICKS) FAILS("%u rows, not %u", r, TICKS);
    return 0;
}

/* Pairing only, for the CSV controls: rows may be missing (a dropped sample),
 * but every row's values and digital word must be its own tick's. The tick is
 * read from the row's analog timestamp. 0 when every row is paired right. */
static int checkCsvPairing(void) {
    char *p = (char *)out, *end = (char *)out + outLen;
    unsigned r = 0;
    *end = 0;
    while (p < end) {
        char *nl = strchr(p, '\n');
        if (!nl) FAILS("row %u has no end", r);
        *nl = 0;
        uint32_t f[2 * NCH + 2]; unsigned n = 0;
        for (char *q = p; n < 2 * NCH + 2; n++) {
            char *e; f[n] = (uint32_t)strtoul(q, &e, 10);
            if (e == q) { n = 0; break; }              /* an empty field: not a full row */
            if (*e != ',') { n++; break; }
            q = e + 1;
        }
        if (n == 2 * NCH + 2) {
            const unsigned k = (f[0] - 1000u) / 37u;
            if (f[0] != TS(k) || f[1] != VAL(k, 0)) FAILS("row %u: analog %u/%u is no tick's", r, f[0], f[1]);
            if (f[2 * NCH] != TS(k) || f[2 * NCH + 1] != DIO(k))
                FAILS("row %u: tick %u's analog sample carries digital word %u at %u, not %u at %u",
                      r, k, f[2 * NCH + 1], f[2 * NCH], DIO(k), TS(k));
        }
        r++; p = nl + 1;
    }
    return 0;
}

/* Decode the protobuf stream; every tick's sample once, with its own
 * timestamp and values, and its digital word with its own timestamp. */
static int checkPb(void) {
    pb_istream_t s = pb_istream_from_buffer(out, outLen);
    unsigned a = 0, d = 0;
    while (s.bytes_left) {
        DaqifiOutMessage m = DaqifiOutMessage_init_zero;
        if (!pb_decode_delimited(&s, DaqifiOutMessage_fields, &m)) FAILS("message %u does not decode", a + d);
        if (m.analog_in_data_count) {
            if (m.msg_time_stamp != TS(a)) FAILS("sample %u has timestamp %u, not %u", a, m.msg_time_stamp, TS(a));
            if (m.analog_in_data_count != NCH) FAILS("sample %u has %u values", a, (unsigned)m.analog_in_data_count);
            for (unsigned j = 0; j < NCH; j++)
                if ((uint32_t)m.analog_in_data[j] != VAL(a, j))
                    FAILS("sample %u ch %u value %u, not %u", a, j, (uint32_t)m.analog_in_data[j], VAL(a, j));
            a++;
        }
        if (m.digital_data.size) {
            if (!dioOn) FAILS("a digital word with the digital port off");
            uint32_t w = 0; memcpy(&w, m.digital_data.bytes, m.digital_data.size < 4 ? m.digital_data.size : 4);
            if (m.msg_time_stamp != TS(d) || w != DIO(d))
                FAILS("digital word %u (%u) went out at timestamp %u, not %u", d, w, m.msg_time_stamp, TS(d));
            d++;
        }
    }
    if (a != TICKS) FAILS("%u analog samples, not %u", a, TICKS);
    if (dioOn && d != TICKS) FAILS("%u digital words, not %u", d, TICKS);
    return 0;
}

static int end(void) {
    /* A session whose encoder never met a backlog tests nothing. */
    if (deepest < BACKLOG) FAILS("the deepest queue at an encode was %u, under the %u backlog", deepest, BACKLOG);
    if (aLen || dLen) FAILS("%u analog and %u digital samples never encoded", aLen, dLen);
    if (lostReported) FAILS("%u samples reported lost", lostReported);
    return 0;
}

int main(void) {
    for (int dio = 0; dio < 1; dio++)             /* the digital port off only: see the controls */
        for (int c = 0; c < 2; c++) {
            dioOn = dio; streamCfg.Encoding = c ? Streaming_CsvCompact : Streaming_Csv;
            what = c ? (dio ? "compact CSV, digital on" : "compact CSV, digital off")
                     : (dio ? "CSV, digital on" : "CSV, digital off");
            session(csvEnc);
            bad |= checkCsv(c) | end();
        }
    dioOn = false; streamCfg.Encoding = Streaming_ProtoBuffer;
    what = "protobuf, digital off"; session(pbEnc);
    bad |= checkPb() | end();

    /* Protobuf with the digital port: #1567 (fixed on main) pairs each set
     * with the digital sample of its own tick, so a backlog decodes right.
     * Recorded here for the later decision to let these sessions wait; they
     * do NOT wait in this PR (Streaming_SdWaits keeps main's rule). */
    dioOn = true;
    what = "protobuf, digital on (does not wait in this PR)"; session(pbEnc);
    bad |= checkPb() | end();

    /* Controls: CSV with the digital port on pairs the two queues by order,
     * so any sample one queue loses and the other keeps shifts every later
     * pair. A wait makes that routine. Each must fail the pairing check.
     *
     * A full analog pool is covered by the single-loss rows, not by a run of
     * losses: in the firmware the encoder drains while ticks keep arriving,
     * so a full pool loses one sample at a time between pops. A run of losses
     * with nothing arriving during the drain (what this session would play)
     * comes out as digital-only rows and pairs right, which says nothing about
     * the board. */
    static const struct { const char *name; unsigned backlog, aLimit, dropA, dropD; } C[] = {
        { "CSV, digital on, a backlog longer than the digital queue", 300, 1100, ~0u, ~0u },
        { "CSV, digital on, one analog sample lost", BACKLOG, 1100, 10, ~0u },
        { "CSV, digital on, one digital sample lost", BACKLOG, 1100, ~0u, 10 },
    };
    dioOn = true; streamCfg.Encoding = Streaming_Csv;
    for (unsigned i = 0; i < sizeof C / sizeof C[0]; i++) {
        what = C[i].name; backlog = C[i].backlog; aLimit = C[i].aLimit; dropA = C[i].dropA; dropD = C[i].dropD;
        session(csvEnc);
        if (!checkCsvPairing()) { printf("control '%s' passed: this test cannot see the pairing defect\n", what); bad = 1; }
        else printf("  (control '%s' failed as it must)\n", what);
        while (aLen) { AInPublicSampleList_t *p; AInSampleList_PopFront(&p); free(p); }
        dLen = 0;
    }
    /* And the same session with nothing lost pairs right: the controls fail
     * for the loss, not for the long backlog or the check itself. */
    what = "CSV, digital on, nothing lost"; backlog = BACKLOG; aLimit = 1100; dropA = dropD = ~0u;
    session(csvEnc);
    bad |= checkCsvPairing();
    return bad;
}
'''


def extract(src, parts):
    code = ''
    for name, pattern in parts:
        found = re.findall(pattern, src, re.M | re.S)
        if len(found) != 1:
            return None, '%s found %d times, not once' % (name, len(found))
        code += found[0]
    return code, ''


STREAMING_C = os.path.join(FW, 'services', 'streaming.c')


def batch_defines():
    """streaming.c's two batch-loop constants, verbatim."""
    with open(STREAMING_C, encoding='utf-8', newline='') as f:
        src = f.read().replace('\r\n', '\n')
    out = ''
    for name in ('STREAMING_BATCH_MAX', 'STREAMING_BATCH_MIN_ROOM'):
        found = re.findall(r'^#define %s\s+\d+u?\s*$' % name, src, re.M)
        if len(found) != 1:
            return None
        out += found[0] + '\n'
    return out


def check(csv_src, pb_src):
    """'' when every session decodes right, else what went wrong."""
    defs = batch_defines()
    if defs is None:
        return 'streaming.c: the batch-loop constants are not found once each'
    csv_code, why = extract(csv_src.replace('\r\n', '\n'), CSV_PARTS)
    if why:
        return why
    pb_code, why = extract(pb_src.replace('\r\n', '\n'), PB_PARTS)
    if why:
        return why
    prog = PRE + defs + CSV_PRE + csv_code + pb_code + MAIN
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
        with open(c, 'w') as f:
            f.write(prog)
        r = subprocess.run(
            [os.environ.get('CC', 'gcc'), '-std=c11', '-Wall', '-Wno-unused-function',
             '-I' + NANOPB, '-I' + PB_DIR, '-I' + FW, '-o', exe, c,
             os.path.join(PB_DIR, 'DaqifiOutMessage.pb.c'),
             os.path.join(NANOPB, 'pb_encode.c'), os.path.join(NANOPB, 'pb_decode.c'),
             os.path.join(NANOPB, 'pb_common.c')],
            capture_output=True, text=True)
        if r.returncode:
            return 'does not compile:\n' + r.stderr
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        return '' if r.returncode == 0 else 'wrong behaviour:\n' + r.stdout


# (name, 'csv' or 'pb', old, new). Each must make the run FAIL.
MUTANTS = (
    ('CSV: a row takes two analog samples', 'csv',
     '            AInSampleList_FreeToPool(tmp);  // Use object pool instead of vPortFree\n',
     '            AInSampleList_FreeToPool(tmp);  // Use object pool instead of vPortFree\n'
     '            if (AInSampleList_PopFront(&tmp)) AInSampleList_FreeToPool(tmp);\n'),
    ('CSV: the digital word is not consumed', 'csv',
     'if (DIOSampleList_PopFront(&state->DIOSamples, &tmpD)) {\n                Streaming_NoteDioEncoded',
     'if (false) {\n                Streaming_NoteDioEncoded'),
    ('CSV: a row takes two digital words', 'csv',
     'if (DIOSampleList_PopFront(&state->DIOSamples, &tmpD)) {\n                Streaming_NoteDioEncoded',
     'if (DIOSampleList_PopFront(&state->DIOSamples, &tmpD) && DIOSampleList_PopFront(&state->DIOSamples, &tmpD)) {\n                Streaming_NoteDioEncoded'),
    ('CSV: the digital word goes out with the wrong timestamp', 'csv',
     'p = uint32_to_str(dioPeek.Timestamp, p, space);',
     'p = uint32_to_str(ainPeek ? ainPeek->Timestamp + 1u : 0u, p, space);'),
    ('PB: the samples of one call share the first timestamp (merged)', 'pb',
     '        uint32_t timestamp = pPublicSampleList->Timestamp;\n',
     '        static uint32_t firstTs;\n'
     '        if (bufferOffset == 0) firstTs = pPublicSampleList->Timestamp;\n'
     '        uint32_t timestamp = firstTs;\n'),
    ('PB: a sample is dropped after the first of a call', 'pb',
     '        if (!AInSampleList_PopFront(&pPublicSampleList)) break;\n',
     '        if (!AInSampleList_PopFront(&pPublicSampleList)) break;\n'
     '        if (bufferOffset > 0 && queueSize > 1) { AInSampleList_FreeToPool(pPublicSampleList);'
     ' if (!AInSampleList_PopFront(&pPublicSampleList)) break; queueSize--; }\n'),
    ('PB: values shifted by one channel', 'pb',
     'values[count] = pPublicSampleList->Values[j];',
     'values[count] = pPublicSampleList->Values[j ? j - 1u : 0u];'),
)


def main(argv):
    selftest = '--self-test' in argv
    paths = [a for a in argv if a != '--self-test']
    if len(paths) != 2:
        print(__doc__)
        return 2
    srcs = []
    for p in paths:
        with open(p, encoding='utf-8', newline='') as f:
            srcs.append(f.read().replace('\r\n', '\n'))
    csv_src, pb_src = srcs
    if not selftest:
        why = check(csv_src, pb_src)
        print('FAIL ' + why if why else
              'ok: CSV and protobuf without the digital port, and protobuf with it, encode a backlog sample by sample')
        return 1 if why else 0
    failed = []
    control = check(csv_src, pb_src)
    if control:
        failed.append('the unchanged source fails: ' + control)
    for name, which, old, new in MUTANTS:
        src = csv_src if which == 'csv' else pb_src
        if src.count(old) != 1:
            failed.append('%s: the text to change is there %d times' % (name, src.count(old)))
            continue
        mutated = src.replace(old, new)
        why = check(mutated, pb_src) if which == 'csv' else check(csv_src, mutated)
        if not why.startswith('wrong behaviour'):
            failed.append('%s: %s' % (name, why or 'not caught'))
    for line in failed:
        print('FAIL', line)
    print('self-test: %d mutants, %d problems' % (len(MUTANTS), len(failed)))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
