#!/usr/bin/env python3
"""#1569 / #1570: a JSON client gets every sample set, also after a backlog,
and each tick's digital value in the object of its own set.

#1569: when more than one sample set was queued at an encode, Json_Encode
wrote all of them into ONE object as repeated "ts"/"ai" keys. A JSON parser
keeps only the last value of a repeated key (Python's json.loads does), so
every sample set but the last in that object was lost to the client.

#1570: a tick's digital sample now rides IN its analog set (AInSample_DioSlot)
when the session has the digital port on, and the encoder writes it into the
set's own object as a one-element "di" aged 0. There is no digital queue and
no pairing left to get wrong.

This takes Json_Encode, json_EncodeOne and their helpers out of JSON_Encoder.c
verbatim, plus AInSample.h's slot accessors, compiles them against a stub set
queue, and plays sessions in the shape of streaming.c's batch loop (at most
STREAMING_BATCH_MAX calls a pass, none after the first once less than
STREAMING_BATCH_MIN_ROOM is left; both read out of streaming.c). The output is
parsed as a stream of JSON objects, the way daqifi-core's SD log reader does,
with every repeated key reported, and compared tick by tick. Every object
carries ONE tick with its own "ts": its analog set ("ai") when it has a valid
channel, and its digital sample ("di", one element aged 0) when the session
carries one -- never another tick's.

The only text cut out of Json_Encode is the switch cases for fields the
streaming path never asks for (IP and MAC address, host name, SSID, TCP port,
security mode, friendly name), which need the WiFi settings. Both halves of
that are checked, not assumed: the cut text must hold exactly those cases,
and streaming.c's batch loop must set no field tag but the four this keeps.

Sessions, all in raw mode (codes, not volts: the question is which sample
goes where):
  steady     one tick per pass, no backlog, digital port off. Every object
             must be exactly {"ts":t,"ai":[...]} in the bytes the encoder has
             always written: the wire without a backlog does not change
  backlog    40 sets queued before the first pass, then a tick per pass.
             Every set exactly once, in order, its own stamp and values, and
             no object with a repeated key
  digital    the same with the digital port on: every set once, and every
             tick's digital value once, in its own set's object
  tight      the port on, the smallest encoder buffer the firmware allows
             (ENCODER_BUFFER_MIN, read from StreamingBufferPool.h), ONE wake
             per tick, as the producer notifies. Two ticks queued first. The
             backlog must drain: one that does not grows until the pool is
             full and the stream stalls (#1569 audit rounds 2 and 3)
  oversize   the port on, a buffer too small for any set's object: every set
             must be dropped by the oversize recovery, not left queued, and
             booked as TWO lost samples (the set and the digital value in it)
  invalid    as "digital", but every 7th tick's set has no valid channel (an
             ARDY miss): no "ai" for it, its digital value still in an object
             of its own stamped with its tick
  dioonly    as "digital", but every set is empty, as a digital-only session
             queues them: no "ai" at all, every digital value at its tick
  race       the port on, and the next tick lands just after the encoder
             finds the queue empty, as the higher-priority producer can
             (#1569 audit round 5): every set once, every digital value at
             its tick

Usage:  check_1569_json_backlog.py <JSON_Encoder.c>
        check_1569_json_backlog.py --self-test <JSON_Encoder.c>
"""
import json
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.join(HERE, '..', '..', 'firmware', 'src')
PB_DIR = os.path.join(FW, 'services', 'DaqifiPB')
NANOPB = os.path.join(FW, 'libraries', 'nanopb')
STREAMING_C = os.path.join(FW, 'services', 'streaming.c')
POOL_H = os.path.join(FW, 'Util', 'StreamingBufferPool.h')
AINSAMPLE_H = os.path.join(FW, 'state', 'data', 'AInSample.h')

NCH = 5
TICKS = 60
BACKLOG = 40
TIGHT_BACKLOG = 2
OVERSIZE_BUF = 120   # under one set's object (143 B, ~185 B with its "di")
LATEST_DIO = 0x5A5A  # the port's latest value: no object may carry it

PARTS = (
    ('the closer defines', r'^#define JSON_OBJ_CLOSE .*?^#define JSON_TS_FIELD_MAX_LEN[^\n]*\n'),
    ('jsonSetConsumed', r'^static bool jsonSetConsumed = false;\n'),
    ('json_CloseObject', r'^static bool json_CloseObject\(.*?^\}\n'),
    ('json_PutText', r'^static inline char \*json_PutText\(.*?^\}\n'),
    ('json_PutUint', r'^static inline char \*json_PutUint\(.*?^\}\n'),
    ('json_PutEnd', r'^static inline int json_PutEnd\(.*?^\}\n'),
    ('json_WriteAinHead', r'^static int json_WriteAinHead\(.*?^\}\n'),
    ('json_WriteVolts', r'^static int json_WriteVolts\(.*?^\}\n'),
    ('json_EncodeOne', r'^static size_t json_EncodeOne\(.*?^\}\n'),
    ('Json_Encode', r'^size_t Json_Encode\(.*?^\}\n'),
)

# The field cases cut out of Json_Encode, and the tags the streaming path sets.
CUT = (('            case DaqifiOutMessage_ip_addr_tag:\n',
        '            case DaqifiOutMessage_digital_port_dir_tag:\n'),
       ('            case DaqifiOutMessage_device_port_tag:\n',
        '            default:\n'))
CUT_CASES = {'ip_addr', 'host_name', 'mac_addr', 'ssid', 'device_port',
             'wifi_security_mode', 'friendly_device_name'}
STREAMING_TAGS = {'msg_time_stamp', 'analog_in_data', 'digital_data',
                  'digital_port_dir'}

PRE = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "DaqifiOutMessage.pb.h"
#include "Util/IntFmt.h"

#define NCH 5
#define ENC_BUF 8192u   /* the default encoder buffer */
#define TMP_MAX_LEN 64
static char tmp[TMP_MAX_LEN];

typedef struct { size_t Size; uint8_t Data[65]; } NanopbFlagsArray;
typedef struct { uint32_t Timestamp; uint8_t statsEpoch; uint32_t Mask; uint32_t Values; } DIOSample;
/* DIOLatest: the port's latest reading. The encoder must not read it: each
 * tick's value is the one in its set. */
typedef struct { DIOSample DIOLatest; uint32_t StreamTrigStamp; } tBoardData;
typedef struct { uint32_t Timestamp; uint16_t validMask; uint8_t channelCount;
                 uint8_t statsEpoch; uint32_t Values[]; } AInPublicSampleList_t;
typedef struct { uint8_t count; uint8_t channelIds[16]; uint8_t configIndices[16]; } AInChannelMapping;
typedef struct { uint8_t VoltagePrecision; bool RawOutputMode; } StreamingRuntimeConfig;
enum { BOARDRUNTIME_STREAMING_CONFIGURATION };
#define LOG_E_SESSION(...) ((void)0)

static bool jsonHeaderSent = true;     /* the metadata header is not under test */
static size_t generateJsonHeader(char *o, size_t n) { (void)o; (void)n; abort(); }

static StreamingRuntimeConfig streamCfg = { 4, true };
static AInChannelMapping mapping = { NCH, {0, 1, 2, 3, 4}, {0} };
static void *BoardRunTimeConfig_Get(int which) { (void)which; return &streamCfg; }
static const AInChannelMapping *Streaming_GetChannelMapping(void) { return &mapping; }
static size_t encBuf = ENC_BUF;   /* "tight": ENCODER_BUFFER_MIN */
static uint32_t Streaming_GetEncoderBufferSize(void) { return (uint32_t)encBuf; }
static unsigned lostReported;
static void Streaming_ReportEncoderSampleLoss(uint32_t n) { lostReported += n; }
static void Streaming_NoteAinEncoded(uint8_t e) { (void)e; }
static void Streaming_NoteDioEncoded(uint8_t e) { (void)e; }
/* Volts are never formatted: the sessions run in raw mode. */
static double ADC_ConvertToVoltageByIndex(uint8_t i, uint32_t v) { (void)i; (void)v; abort(); }
static bool sample_emit_to_int32(double d, int32_t *o) { (void)d; (void)o; abort(); }
static bool sample_emit_is_numeric(double d) { (void)d; abort(); }
static bool fixedfmt_can_format(double d, unsigned p) { (void)d; (void)p; abort(); }
static char *fixedfmt_to_str(double d, unsigned p, char *b, size_t n) { (void)d; (void)p; (void)b; (void)n; abort(); }

#define QCAP 4096u
static bool dioOn;              /* the session's sets carry the digital slot */
static bool Streaming_DioInSet(void) { return dioOn; }
static unsigned invalidEvery;   /* "invalid": every Nth tick's set has no valid channel */
static bool emptySets;          /* "dioonly": every set is empty */
static AInPublicSampleList_t *aq[QCAP];
static unsigned aHead, aLen;
/* The producer runs above the encoder, so a tick can land at any point in an
 * encoder call. raceArm lands the next tick (nextK) just after the encoder
 * finds the queue empty ("race"). */
static bool raceArm;
static unsigned nextK;
static void tick(unsigned k);
static unsigned ticks = TICKS;
static void land(bool *arm) {
    if (*arm && nextK < ticks) { *arm = false; tick(nextK++); }
}
static bool AInSampleList_PeekFront(AInPublicSampleList_t **p) {
    if (!aLen) { *p = NULL; land(&raceArm); return false; }
    *p = aq[aHead]; return true; }
static bool AInSampleList_PopFront(AInPublicSampleList_t **p) {
    if (!aLen) { *p = NULL; return false; }
    *p = aq[aHead]; aHead = (aHead + 1) % QCAP; aLen--; return true; }
static void AInSampleList_FreeToPool(AInPublicSampleList_t *p) { free(p); }
static uint32_t AInSampleList_Size(void) {
    const uint32_t n = aLen;
    if (!n) land(&raceArm);
    return n; }
@@SLOT@@
static tBoardData board;
/* What tick k produced: every field differs from every other tick's. */
static uint32_t TS(unsigned k) { return 1000u + 37u * k; }
static uint32_t VAL(unsigned k, unsigned j) { return 100000u * (j + 1u) + k; }
static uint32_t DIO(unsigned k) { return (k * 2654435761u) & 0xFFFFu; }
/* One tick, as streaming.c queues it: the set, with the tick's digital
 * sample written into its slot when the session carries one. */
static void tick(unsigned k) {
    AInPublicSampleList_t *s = malloc(sizeof *s + (NCH + 1) * sizeof(uint32_t));
    s->Timestamp = TS(k); s->validMask = (1u << NCH) - 1u; s->channelCount = NCH;
    if (emptySets || (invalidEvery && k % invalidEvery == 3u)) s->validMask = 0;
    if (emptySets) s->channelCount = 0;
    s->statsEpoch = 0;
    for (unsigned j = 0; j < NCH; j++) s->Values[j] = VAL(k, j);
    if (dioOn) *AInSample_DioSlot(s) = AInSample_PackDio(0xFFFFu, DIO(k));
    aq[(aHead + aLen++) % QCAP] = s;
    board.StreamTrigStamp = TS(k);
}
'''

MAIN = r'''
static uint8_t out[1u << 20];
static size_t outLen;
static unsigned deepest;   /* most sets queued at any encode call */

/* One pass of streaming.c's batch loop, in its shape: the analog tag always,
 * the digital tags when the session's sets carry the slot. */
static void pass(void) {
    static uint8_t buf[ENC_BUF + 1];
    size_t used = 0;
    for (unsigned b = 0; b < STREAMING_BATCH_MAX; b++) {
        if (aLen > deepest) deepest = aLen;
        if (!aLen) break;
        if (b > 0 && encBuf - used < STREAMING_BATCH_MIN_ROOM) break;
        NanopbFlagsArray f = { 0, {0} };
        f.Data[f.Size++] = DaqifiOutMessage_msg_time_stamp_tag;
        f.Data[f.Size++] = DaqifiOutMessage_analog_in_data_tag;
        if (Streaming_DioInSet()) {
            f.Data[f.Size++] = DaqifiOutMessage_digital_data_tag;
            f.Data[f.Size++] = DaqifiOutMessage_digital_port_dir_tag;
        }
        size_t n = Json_Encode(&board, &f, buf + used, encBuf - used);
        if (n == 0) break;
        used += n;
    }
    memcpy(out + outLen, buf, used); outLen += used;
}

/* argv[1]: the session. Writes the encoder's output to stdout, then on
 * stderr: deepest queue, sets left queued, samples reported lost, the
 * backlog after the last one-wake-per-tick pass, and the tick count. */
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const bool steady = !strcmp(argv[1], "steady");
    const bool tight = !strcmp(argv[1], "tight");
    const bool oversize = !strcmp(argv[1], "oversize");
    const bool race = !strcmp(argv[1], "race");
    if (!strcmp(argv[1], "invalid")) invalidEvery = 7;
    if (!strcmp(argv[1], "dioonly")) emptySets = true;
    dioOn = !strcmp(argv[1], "digital") || tight || oversize || race
            || invalidEvery || emptySets;
    board.DIOLatest.Mask = 0xFFFFu;
    board.DIOLatest.Values = LATEST_DIO;
    if (tight) encBuf = ENCODER_BUFFER_MIN;
    if (oversize) encBuf = OVERSIZE_BUF;
    unsigned k = 0;
    if (!steady && !oversize && !race)
        for (; k < (tight ? TIGHT_BACKLOG : BACKLOG); k++) tick(k);
    if (race) {
        while (nextK < ticks) {
            if (!aLen) tick(nextK++);
            raceArm = true;
            pass();
        }
        k = ticks;
    }
    for (; k < ticks; k++) { tick(k); pass(); }
    const unsigned grew = aLen;
    for (int i = 0; i < 2000 && aLen; i++) pass();
    fwrite(out, 1, outLen, stdout);
    fprintf(stderr, "%u %u %u %u %u\n", deepest, aLen, lostReported, grew, ticks);
    return 0;
}
'''


def batch_defines():
    """streaming.c's two batch-loop constants, verbatim, or None."""
    with open(STREAMING_C, encoding='utf-8', newline='') as f:
        src = f.read().replace('\r\n', '\n')
    out = ''
    for name in ('STREAMING_BATCH_MAX', 'STREAMING_BATCH_MIN_ROOM'):
        found = re.findall(r'^#define %s\s+\d+u?\s*$' % name, src, re.M)
        if len(found) != 1:
            return None
        out += found[0] + '\n'
    return out


def pool_min():
    """StreamingBufferPool.h's ENCODER_BUFFER_MIN define, verbatim, or None."""
    with open(POOL_H, encoding='utf-8', newline='') as f:
        src = f.read().replace('\r\n', '\n')
    found = re.findall(r'^#define ENCODER_BUFFER_MIN\s+\d+', src, re.M)
    return found[0] + '\n' if len(found) == 1 else None


def slot_accessors():
    """AInSample.h's four digital-slot accessors, verbatim, or None."""
    with open(AINSAMPLE_H, encoding='utf-8', newline='') as f:
        src = f.read().replace('\r\n', '\n')
    found = re.findall(r'^    static inline uint32_t AInSample_PackDio\(.*?'
                       r'return &set->Values\[set->channelCount\];\n    \}\n',
                       src, re.M | re.S)
    if len(found) != 1 or found[0].count('static inline') != 4:
        return None
    return found[0]


def streaming_tags():
    """The field tags streaming.c's encoder calls can carry."""
    with open(STREAMING_C, encoding='utf-8', newline='') as f:
        src = f.read()
    return set(re.findall(r'nanopbFlag\.Data\[nanopbFlag\.Size\+\+\]\s*=\s*'
                          r'DaqifiOutMessage_(\w+)_tag', src))


def extract(src):
    """(code, '') with the non-streaming field cases cut, or (None, why)."""
    code = ''
    for name, pattern in PARTS:
        found = re.findall(pattern, src, re.M | re.S)
        if len(found) != 1:
            return None, '%s found %d times, not once' % (name, len(found))
        code += found[0]
    cut = set()
    for start, stop in CUT:
        i = code.find(start)
        j = code.find(stop, i + 1)
        if i < 0 or j < 0 or code.count(start) != 1:
            return None, 'the field cases to cut are not where they were'
        cut |= set(re.findall(r'case DaqifiOutMessage_(\w+)_tag:', code[i:j]))
        code = code[:i] + code[j:]
    if cut != CUT_CASES:
        return None, 'the cut field cases are %s, not %s' % (sorted(cut), sorted(CUT_CASES))
    return code, ''


def build(src, tmp):
    """The path of the compiled program, or a string saying why not."""
    defs = batch_defines()
    if defs is None:
        return 'streaming.c: the batch-loop constants are not found once each'
    pmin = pool_min()
    if pmin is None:
        return 'StreamingBufferPool.h: ENCODER_BUFFER_MIN is not found once'
    defs += pmin
    slot = slot_accessors()
    if slot is None:
        return 'AInSample.h: the four digital-slot accessors are not found once'
    tags = streaming_tags()
    if not tags or not tags <= STREAMING_TAGS:
        return ('streaming.c sets field tags %s; this test covers only %s'
                % (sorted(tags), sorted(STREAMING_TAGS)))
    code, why = extract(src.replace('\r\n', '\n'))
    if why:
        return why
    c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
    with open(c, 'w') as f:
        f.write('#define BACKLOG %du\n#define TICKS %du\n#define TIGHT_BACKLOG %du\n'
                '#define OVERSIZE_BUF %du\n#define LATEST_DIO %du\n'
                % (BACKLOG, TICKS, TIGHT_BACKLOG, OVERSIZE_BUF, LATEST_DIO)
                + PRE.replace('@@SLOT@@', slot) + defs + code + MAIN)
    r = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall',
                        '-Wno-unused-function', '-Wno-unused-variable',
                        '-I' + NANOPB, '-I' + PB_DIR, '-I' + FW, '-o', exe, c],
                       capture_output=True, text=True)
    if r.returncode:
        return 'does not compile:\n' + r.stderr
    return exe


class Obj(dict):
    """A parsed JSON object, as a parser keeps it (the LAST value of a
    repeated key), plus the keys it repeated."""

    def __init__(self, pairs):
        super().__init__(pairs)
        keys = [k for k, _ in pairs]
        self.repeated = sorted({k for k in keys if keys.count(k) > 1})


def objects(text):
    """[(object, its text, repeated keys)] of a stream of JSON objects, as a
    parser reads them; raises ValueError on anything that is not one."""
    out, dec, i = [], json.JSONDecoder(object_pairs_hook=Obj), 0
    while True:
        while i < len(text) and text[i] in ' \r\n\t':
            i += 1
        if i == len(text):
            return out
        obj, j = dec.raw_decode(text, i)
        if not isinstance(obj, Obj):
            raise ValueError('not an object at %d' % i)
        out.append((obj, text[i:j], obj.repeated))
        i = j


def ts(k):
    return 1000 + 37 * k


def val(k, j):
    return 100000 * (j + 1) + k


def dio(k):
    return (k * 2654435761) & 0xFFFF


def steady_text(k):
    """The bytes Json_Encode writes for one sample set, as it always has."""
    return ('{\n"ts":%d,\n"ai":[\n' % ts(k)
            + ',\n'.join('{"ch":%d, "val":%d}' % (j, val(k, j)) for j in range(NCH))
            + '\n]\n}\n')


DIO_KINDS = ('digital', 'tight', 'oversize', 'invalid', 'dioonly', 'race')


def judge(kind, raw, tail):
    """'' when the session is right, else what is wrong."""
    deepest, aleft, lost, grew, nticks = (int(x) for x in tail.split())
    if kind == 'oversize' and grew > 1:
        return ('one wake per tick left %d sets queued after %d ticks: '
                'oversized sets are not dropped as they arrive' % (grew, nticks))
    if kind == 'tight' and grew:
        return ('one wake per tick left %d sample sets queued after %d '
                'ticks, from %d: a backlog that does not drain grows with every '
                'tick whose call writes nothing, until the pool is full and '
                'nothing wakes the encoder' % (grew, TICKS - TIGHT_BACKLOG,
                                               TIGHT_BACKLOG))
    if kind in ('backlog', 'digital', 'invalid', 'dioonly') and deepest < BACKLOG:
        return 'the deepest queue at an encode was %d, under the %d backlog' % (deepest, BACKLOG)
    if aleft:
        return '%d sets never encoded' % aleft
    if kind == 'oversize':
        if lost != 2 * nticks:
            return ('%d samples reported lost; every one of the %d sets is too '
                    'big for the buffer, and each carries a digital sample, so '
                    '%d' % (lost, nticks, 2 * nticks))
    elif lost:
        return '%d samples reported lost' % lost
    try:
        objs = objects(raw.decode('ascii'))
    except ValueError as e:
        return 'not a stream of JSON objects: %s' % e
    dup = [(n, d) for n, (_o, _t, d) in enumerate(objs) if d]
    if dup:
        n, d = dup[0]
        return ('%d of %d objects repeat a key (object %d: %s), so a parser keeps '
                'only the last' % (len(dup), len(objs), n, ', '.join(d)))
    got = [(o['ts'], o['ai']) for o, _t, _d in objs if 'ai' in o]
    want = [(ts(k), [{'ch': j, 'val': val(k, j)} for j in range(NCH)])
            for k in range(nticks)
            if kind == 'invalid' and k % 7 != 3 or kind not in ('invalid', 'oversize', 'dioonly')]
    if got != want:
        miss = [w[0] for w in want if w not in got]
        return ('%d analog sample sets parsed, %d sent; first missing or wrong at '
                'ts %s' % (len(got), len(want), miss[0] if miss else '?'))
    if kind == 'steady':
        want_text = ''.join(steady_text(k) for k in range(nticks)).encode('ascii')
        if raw != want_text:
            n = next(i for i in range(min(len(raw), len(want_text)) + 1)
                     if raw[i:i + 1] != want_text[i:i + 1])
            return ('the no-backlog bytes changed, first at byte %d: %r, not %r'
                    % (n, raw[n:n + 24], want_text[n:n + 24]))
    dioOn = kind in DIO_KINDS
    tick_of = {ts(k): k for k in range(nticks)}
    seen = []
    for n, (o, t, _d) in enumerate(objs):
        if set(o) - {'ts', 'ai', 'di'} or o.get('ts') not in tick_of:
            return 'object %d is not one tick with its own "ts": %r' % (n, t[:120])
        k = tick_of[o['ts']]
        di = o.get('di')
        if not dioOn:
            if di is not None or 'ai' not in o:
                return ('object %d: a session without the digital port wrote '
                        '%r' % (n, t[:120]))
            continue
        # #1570: the tick's digital sample, in its own set's object, aged 0.
        if (di is None or len(di) != 1 or di[0].get('ts') != 0
                or di[0].get('mask') != 0xFFFF):
            return ('object %d does not carry its tick\'s one digital sample '
                    'aged 0: %r' % (n, t[:160]))
        if di[0].get('val') != dio(k):
            return ('object %d (tick %d) carries digital value %r, not its '
                    'own %d%s' % (n, k, di[0].get('val'), dio(k),
                                  ' (the port\'s latest)' if di[0].get('val') == LATEST_DIO
                                  else ''))
        seen.append(k)
    if dioOn:
        sent = [] if kind == 'oversize' else list(range(nticks))
        if sorted(seen) != sent:
            return '%d digital samples parsed, %d sent' % (len(seen), len(sent))
    return ''


def check(src):
    """'' when every session is right, else what went wrong."""
    with tempfile.TemporaryDirectory() as tmp:
        exe = build(src, tmp)
        if not os.path.isabs(exe):
            return exe
        for kind in ('steady', 'backlog', 'digital', 'tight', 'oversize', 'invalid',
                     'dioonly', 'race'):
            r = subprocess.run([exe, kind], capture_output=True, timeout=60)
            if r.returncode:
                return '%s: the program failed (%d)' % (kind, r.returncode)
            why = judge(kind, r.stdout, r.stderr.decode())
            if why:
                return '%s: %s' % (kind, why)
    return ''


# (name, old, new). Each must make the check FAIL.
MUTANTS = (
    ('#1569 main: every queued sample set into one object',
     '            /* #1569: ONE sample set per object.',
     '            qSize--; if (0) /* #1569: ONE sample set per object.'),
    ('#1569 round 3: one object per call',
     '        written += n;\n',
     '        written += n;\n        break;\n'),
    ('a sample set is popped twice',
     '            startIndex = afterAiClose;\n',
     '            startIndex = afterAiClose;\n'
     '            if (AInSampleList_PopFront(&pPublicSampleList)) { AInSampleList_FreeToPool(pPublicSampleList); qSize--; }\n'),
    ('a sample set carries the next one\'s timestamp',
     '                            pPublicSampleList->Timestamp);',
     '                            pPublicSampleList->Timestamp + 37u);'),
    ('#1570: an object carries the port\'s latest value, not its set\'s',
     '"\\"di\\":[{\\"ts\\":0, \\"mask\\":%u, \\"val\\":%u}],\\n",\n'
     '                        (unsigned) AInSample_DioMask(dioSlot),\n'
     '                        (unsigned) AInSample_DioValues(dioSlot));',
     '"\\"di\\":[{\\"ts\\":0, \\"mask\\":%u, \\"val\\":%u}],\\n",\n'
     '                        (unsigned) AInSample_DioMask(dioSlot),\n'
     '                        (unsigned) state->DIOLatest.Values);'),
    ('#1570: a set with an analog value drops its digital sample',
     '            if (setDio) {\n                /* #1570: the tick\'s digital sample, in the same object',
     '            if (0) {\n                /* #1570: the tick\'s digital sample, in the same object'),
    ('#1570: a set with no analog value drops its digital sample',
     '            if (!timestampAdded && setDio) {',
     '            if (0) {'),
    ('#1570: a digital-only object is stamped with the trigger stamp',
     '                        (unsigned) pPublicSampleList->Timestamp,\n'
     '                        (unsigned) AInSample_DioMask(dioSlot),',
     '                        (unsigned) trigStamp,\n'
     '                        (unsigned) AInSample_DioMask(dioSlot),'),
    ('#1570: an oversize drop books only the set, not its digital sample',
     '                    Streaming_ReportEncoderSampleLoss(frontDio ? 2u : 1u);',
     '                    Streaming_ReportEncoderSampleLoss(1u);'),
    ('#1570: the encoder never asks for digital data',
     '    if (Streaming_DioInSet()) {\n        now.Data[now.Size++] = DaqifiOutMessage_digital_data_tag;',
     '    if (0) {\n        now.Data[now.Size++] = DaqifiOutMessage_digital_data_tag;'),
    ('#1570: the slot is read in a session that has none',
     '            const bool setDio = encodeDIO && Streaming_DioInSet();',
     '            const bool setDio = true;'),
    ('a field case the streaming path asks for is cut',
     '            case DaqifiOutMessage_ip_addr_tag:\n',
     '            case DaqifiOutMessage_ip_addr_tag:\n            case DaqifiOutMessage_analog_in_data_tag:\n'),
)


def self_test(src):
    s = src.replace('\r\n', '\n')
    problems = []
    why = check(s)
    if why:
        problems.append('the unmutated encoder fails: ' + why)
    for name, old, new in MUTANTS:
        if s.count(old) != 1:
            problems.append('mutant "%s": its anchor is found %d times' % (name, s.count(old)))
            continue
        if not check(s.replace(old, new)):
            problems.append('mutant "%s" passed' % name)
    # The parser this test reads with must see a repeated key.
    o = objects('{"ts":1,"ai":[],"ts":2,"ai":[]}\n')
    if o[0][2] != ['ai', 'ts']:
        problems.append('a repeated key went unseen')
    for p in problems:
        print('SELF-TEST FAIL: ' + p)
    print('SELF-TEST %s (%d mutants)' % ('FAIL' if problems else 'PASS', len(MUTANTS)))
    return 1 if problems else 0


def main(argv):
    if len(argv) == 3 and argv[1] == '--self-test':
        with open(argv[2], encoding='utf-8', newline='') as f:
            return self_test(f.read())
    if len(argv) != 2:
        print(__doc__)
        return 2
    with open(argv[1], encoding='utf-8', newline='') as f:
        why = check(f.read())
    print('check_1569_json_backlog: %s' % ('OK' if not why else 'FAIL: ' + why))
    return 1 if why else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
