#!/usr/bin/env python3
"""#1569: a JSON client gets every sample set, also after a backlog.

When more than one sample set was queued at an encode, Json_Encode wrote all
of them into ONE object as repeated "ts"/"ai" keys. A JSON parser keeps only
the last value of a repeated key (Python's json.loads does), so every sample
set but the last in that object was lost to the client, while the firmware
counted it as delivered.

This takes Json_Encode, json_EncodeOne and their helpers out of JSON_Encoder.c
verbatim, compiles them against stub sample queues, and plays sessions in the
shape of streaming.c's batch loop (at most STREAMING_BATCH_MAX calls a pass,
none after the first once less than STREAMING_BATCH_MIN_ROOM is left; both
read out of streaming.c). The output is parsed as a stream of JSON objects,
the way daqifi-core's SD log reader does, with every repeated key reported,
and compared tick by tick. Every object must carry ONE sample with its own
"ts": an analog set ("ts", "ai") or a digital sample ("ts", and a "di" of one
element aged 0), never both (audit rounds 1-7).

The only text cut out of Json_Encode is the switch cases for fields the
streaming path never asks for (IP and MAC address, host name, SSID, TCP port,
security mode, friendly name), which need the WiFi settings. Both halves of
that are checked, not assumed: the cut text must hold exactly those cases,
and streaming.c's batch loop must set no field tag but the four this keeps.

Sessions, all in raw mode (codes, not volts: the question is which sample
goes where):
  steady     one tick per pass, no backlog. Every object must be exactly
             {"ts":t,"ai":[...]} in the bytes the encoder has always written:
             the wire a client sees without a backlog does not change
  backlog    40 samples queued before the first pass, then a tick per pass.
             Every sample set exactly once, in order, its own timestamp and
             values, and no object with a repeated key
  digital    the same with the digital port on: every analog sample set
             once and every digital sample once, no repeated key, and every
             digital sample timed (object "ts" minus its age) at its own tick,
             in an object of its own
  tight      the port on, the smallest encoder buffer the firmware allows
             (ENCODER_BUFFER_MIN, read from StreamingBufferPool.h), so a
             wake makes one encoder call, and ONE wake per tick, as the
             producer notifies. Two ticks queued first. The analog backlog
             must drain: one that does not, grows by every tick whose call
             wrote nothing, until the sample pool is full, and then the
             producer stops notifying and the stream stalls for good (audit
             rounds 2 and 3). Then as "digital"
  oversize   the port on, a buffer too small for any analog set: every set
             must be dropped by the oversize recovery (a call with the whole
             buffer, the digital sample deferred), not left queued, and every
             digital sample delivered and timed at its own tick, including
             in the objects whose set did not fit (audit round 3). One wake
             per tick, and the digital queue may not build up: it did when an
             object that dropped a set ended the call (audit round 4)
  invalid    as "digital", but every 7th tick's set has no valid channel (an
             ARDY miss): no "ai" for it, and every digital sample still timed
             at its own tick (audit round 4)
  dioonly    as "digital", but every set is empty, as a digital-only session
             queues them: no "ai" at all, every digital sample timed
  race       the port on, and the next tick lands just after the encoder
             finds the analog queue empty, as the higher-priority producer
             can (audit round 5): every set once, every digital sample timed
  stale      tick 0's set is queued with no digital sample (as the DIO
             deferral used to leave it), so a call asks for no digital data,
             and each next tick lands just after the encoder pops a set
             (audit round 6)
  crowded    the port on, a buffer an analog set fits only alone (one set's
             object and one digital sample's do not fit together), one wake
             per tick, CROWD_TICKS ticks: the digital queue must not overflow
             (audit round 7: one digital sample got out per two wakes). The
             analog backlog may grow here, as it does on main

Every session runs the digital queue at its real depth (MAX_DIO_SAMPLE_COUNT,
read from DIOConfig.h), and a sample it would have dropped fails the session.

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
DIOCFG_H = os.path.join(FW, 'state', 'board', 'DIOConfig.h')

NCH = 5
TICKS = 60
BACKLOG = 40
TIGHT_BACKLOG = 2
OVERSIZE_BUF = 120   # under one analog set's object (143 B) with no digital element
CROWD_BUF = 170      # one set's object (143-144 B) alone, or two digital objects (~56 B)
CROWD_TICKS = 600    # one digital sample per two wakes overflows a 256-deep queue by ~512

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
typedef struct { int unused; } DIOSampleList;
typedef struct { DIOSampleList DIOSamples; uint32_t StreamTrigStamp; } tBoardData;
typedef struct { uint32_t Timestamp; uint16_t validMask; uint8_t channelCount;
                 uint8_t statsEpoch; uint32_t Values[]; } AInPublicSampleList_t;
typedef struct { uint8_t count; uint8_t channelIds[16]; uint8_t configIndices[16]; } AInChannelMapping;
typedef struct { uint8_t VoltagePrecision; bool RawOutputMode; } StreamingRuntimeConfig;
enum { BOARDRUNTIME_STREAMING_CONFIGURATION };
#define LOG_E_SESSION(...) ((void)0)

static bool jsonHeaderSent = true;     /* the metadata header is not under test */
static bool jsonDioDeferred = false;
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
static bool dioOn;
static unsigned invalidEvery;   /* "invalid": every Nth tick's set has no valid channel */
static bool emptySets;          /* "dioonly": every set is empty */
static unsigned dioDropped;     /* digital samples the real-depth queue would drop */
static bool tick0Sent;          /* "stale": tick 0's digital sample went out before */
static AInPublicSampleList_t *aq[QCAP];
static unsigned aHead, aLen;
static DIOSample dq[QCAP];
static unsigned dHead, dLen;
/* The producer runs above the encoder, so a tick can land at any point in an
 * encoder call. raceArm lands the next tick (nextK) just after the encoder
 * finds the analog queue empty ("race"); popArm, just after it pops a set
 * ("stale"). */
static bool raceArm, popArm;
static unsigned nextK;
static void tick(unsigned k);
static unsigned ticks = TICKS;  /* "crowded": CROWD_TICKS */
static void land(bool *arm) {
    if (*arm && nextK < ticks) { *arm = false; tick(nextK++); }
}
static bool AInSampleList_PeekFront(AInPublicSampleList_t **p) {
    if (!aLen) { *p = NULL; land(&raceArm); return false; }
    *p = aq[aHead]; return true; }
static bool AInSampleList_PopFront(AInPublicSampleList_t **p) {
    if (!aLen) { *p = NULL; return false; }
    *p = aq[aHead]; aHead = (aHead + 1) % QCAP; aLen--; land(&popArm); return true; }
static void AInSampleList_FreeToPool(AInPublicSampleList_t *p) { free(p); }
static uint32_t AInSampleList_Size(void) {
    const uint32_t n = aLen;
    if (!n) land(&raceArm);
    return n; }
static bool DIOSampleList_IsEmpty(DIOSampleList *l) { (void)l; return dLen == 0; }
static size_t DIOSampleList_Size(DIOSampleList *l) { (void)l; return dLen; }
static bool DIOSampleList_PeekFront(DIOSampleList *l, DIOSample *s) {
    (void)l; if (!dLen) return false; *s = dq[dHead]; return true; }
static bool DIOSampleList_PopFront(DIOSampleList *l, DIOSample *s) {
    (void)l; if (!dLen) return false; *s = dq[dHead]; dHead = (dHead + 1) % QCAP; dLen--; return true; }

static tBoardData board;
/* What tick k produced: every field differs from every other tick's. */
static uint32_t TS(unsigned k) { return 1000u + 37u * k; }
static uint32_t VAL(unsigned k, unsigned j) { return 100000u * (j + 1u) + k; }
static uint32_t DIO(unsigned k) { return (k * 2654435761u) & 0xFFFFu; }
static void tick(unsigned k) {
    AInPublicSampleList_t *s = malloc(sizeof *s + NCH * sizeof(uint32_t));
    s->Timestamp = TS(k); s->validMask = (1u << NCH) - 1u; s->channelCount = NCH;
    if (emptySets || (invalidEvery && k % invalidEvery == 3u)) s->validMask = 0;
    if (emptySets) s->channelCount = 0;
    s->statsEpoch = 0;
    for (unsigned j = 0; j < NCH; j++) s->Values[j] = VAL(k, j);
    aq[(aHead + aLen++) % QCAP] = s;
    if (dioOn && !(tick0Sent && k == 0u)) {
        DIOSample d = { TS(k), 0, 0xFFFFu, DIO(k) };
        if (dLen >= MAX_DIO_SAMPLE_COUNT) dioDropped++;
        else dq[(dHead + dLen++) % QCAP] = d;
    }
    board.StreamTrigStamp = TS(k);
}
'''

MAIN = r'''
static uint8_t out[1u << 20];
static size_t outLen;
static unsigned deepest;   /* most samples queued at any encode call */

/* One pass of streaming.c's batch loop, in its shape. */
static void pass(void) {
    static uint8_t buf[ENC_BUF + 1];
    size_t used = 0;
    for (unsigned b = 0; b < STREAMING_BATCH_MAX; b++) {
        const bool ainNow = aLen > 0, dioNow = dLen > 0;
        if (aLen > deepest) deepest = aLen;
        if (!ainNow && !dioNow) break;
        if (b > 0 && encBuf - used < STREAMING_BATCH_MIN_ROOM) break;
        NanopbFlagsArray f = { 0, {0} };
        f.Data[f.Size++] = DaqifiOutMessage_msg_time_stamp_tag;
        if (ainNow) f.Data[f.Size++] = DaqifiOutMessage_analog_in_data_tag;
        if (dioNow) {
            f.Data[f.Size++] = DaqifiOutMessage_digital_data_tag;
            f.Data[f.Size++] = DaqifiOutMessage_digital_port_dir_tag;
        }
        size_t n = Json_Encode(&board, &f, buf + used, encBuf - used);
        if (n == 0) break;
        used += n;
    }
    memcpy(out + outLen, buf, used); outLen += used;
}

/* argv[1]: steady | backlog | digital | tight. Writes the encoder's output to
 * stdout, then on stderr: deepest queue, samples left queued, samples reported
 * lost, and the analog backlog after the last one-wake-per-tick pass. */
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const bool steady = !strcmp(argv[1], "steady");
    const bool tight = !strcmp(argv[1], "tight");
    const bool oversize = !strcmp(argv[1], "oversize");
    const bool crowded = !strcmp(argv[1], "crowded");
    if (!strcmp(argv[1], "invalid")) invalidEvery = 7;
    if (!strcmp(argv[1], "dioonly")) emptySets = true;
    dioOn = !strcmp(argv[1], "digital") || tight || oversize || crowded
            || invalidEvery || emptySets;
    if (tight) encBuf = ENCODER_BUFFER_MIN;
    if (oversize) encBuf = OVERSIZE_BUF;
    if (crowded) { encBuf = CROWD_BUF; ticks = CROWD_TICKS; }
    unsigned k = 0;
    const bool stale = !strcmp(argv[1], "stale");
    if (stale) tick0Sent = true;
    const bool race = !strcmp(argv[1], "race") || stale;
    if (!steady && !oversize && !crowded && !race)
        for (; k < (tight ? TIGHT_BACKLOG : BACKLOG); k++) tick(k);
    if (race) {
        dioOn = true;
        while (nextK < ticks) {
            if (!aLen) tick(nextK++);
            if (stale) popArm = true; else raceArm = true;
            pass();
        }
        k = ticks;
    }
    for (; k < ticks; k++) { tick(k); pass(); }
    const unsigned grew = aLen, dgrew = dLen;
    for (int i = 0; i < 2000 && (aLen || dLen); i++) pass();
    fwrite(out, 1, outLen, stdout);
    fprintf(stderr, "%u %u %u %u %u %u %u %u\n", deepest, aLen, dLen, lostReported, grew,
            dgrew, dioDropped, ticks);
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


def dio_depth():
    """DIOConfig.h's MAX_DIO_SAMPLE_COUNT define, verbatim, or None."""
    with open(DIOCFG_H, encoding='utf-8', newline='') as f:
        src = f.read().replace('\r\n', '\n')
    found = re.findall(r'^\s*#define MAX_DIO_SAMPLE_COUNT\s+\d+', src, re.M)
    return found[0].strip() + '\n' if len(found) == 1 else None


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
    depth = dio_depth()
    if depth is None:
        return 'DIOConfig.h: MAX_DIO_SAMPLE_COUNT is not found once'
    tags = streaming_tags()
    if not tags or not tags <= STREAMING_TAGS:
        return ('streaming.c sets field tags %s; this test covers only %s'
                % (sorted(tags), sorted(STREAMING_TAGS)))
    code, why = extract(src.replace('\r\n', '\n'))
    if why:
        return why
    c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
    with open(c, 'w') as f:
        f.write(depth + '#define BACKLOG %du\n#define TICKS %du\n#define TIGHT_BACKLOG %du\n'
                '#define OVERSIZE_BUF %du\n#define CROWD_BUF %du\n#define CROWD_TICKS %du\n'
                % (BACKLOG, TICKS, TIGHT_BACKLOG, OVERSIZE_BUF, CROWD_BUF, CROWD_TICKS)
                + PRE + defs + code + MAIN)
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


def judge(kind, raw, tail):
    """'' when the session is right, else what is wrong."""
    deepest, aleft, dleft, lost, grew, dgrew, ddrop, nticks = (int(x) for x in tail.split())
    if ddrop:
        return ('%d digital samples dropped at the real queue depth: the digital '
                'queue is not drained' % ddrop)
    if kind == 'oversize' and dgrew > 1:
        return ('one wake per tick left %d digital samples queued after %d ticks: '
                'the digital queue builds up until it drops' % (dgrew, nticks))
    if kind == 'oversize' and grew > 1:
        return ('one wake per tick left %d analog sets queued after %d ticks: '
                'oversized sets are not dropped as they arrive' % (grew, nticks))
    if kind == 'tight' and grew:
        return ('one wake per tick left %d analog sample sets queued after %d '
                'ticks, from %d: a backlog that does not drain grows with every '
                'tick whose call writes nothing, until the pool is full and '
                'nothing wakes the encoder' % (grew, TICKS - TIGHT_BACKLOG,
                                               TIGHT_BACKLOG))
    if kind in ('backlog', 'digital', 'invalid', 'dioonly') and deepest < BACKLOG:
        return 'the deepest queue at an encode was %d, under the %d backlog' % (deepest, BACKLOG)
    if aleft or dleft:
        return '%d analog and %d digital samples never encoded' % (aleft, dleft)
    if kind == 'oversize':
        if lost != nticks:
            return ('%d samples reported lost; every one of the %d sets is too '
                    'big for the buffer' % (lost, nticks))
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
    if kind in ('digital', 'tight', 'oversize', 'invalid', 'dioonly', 'race', 'stale',
                'crowded'):
        vals = sorted(e['val'] for o, _t, _d in objs for e in o.get('di', []))
        sent = [k for k in range(nticks) if not (kind == 'stale' and k == 0)]
        if vals != sorted(dio(k) for k in sent):
            return '%d digital samples parsed, %d sent' % (len(vals), len(sent))
        # A "di" element's "ts" is an age; a client times it as the object's
        # "ts" minus that age. Every digital sample must come out at the tick
        # that produced it (each tick's value is distinct).
        when = {dio(k): ts(k) for k in range(nticks)}
        bad = [(o['ts'] - e['ts'], e['val']) for o, _t, _d in objs
               for e in o.get('di', []) if o['ts'] - e['ts'] != when[e['val']]]
        if bad:
            t, v = bad[0]
            return ('%d digital samples time out wrong (object ts - age); first: '
                    'at %d, sampled at %d' % (len(bad), t, when[v]))
    # One sample per object, with its own "ts": an analog set, or a digital
    # sample aged 0 (#1569: no object pairs a set with a digital sample).
    for n, (o, t, _d) in enumerate(objs):
        di = o.get('di')
        if 'ai' in o and di is None:
            continue
        if di is not None and 'ai' not in o and len(di) == 1 and di[0]['ts'] == 0:
            continue
        return ('object %d is not one analog set or one digital sample of its own: '
                '%r' % (n, t[:120]))
    return ''


def check(src):
    """'' when every session is right, else what went wrong."""
    with tempfile.TemporaryDirectory() as tmp:
        exe = build(src, tmp)
        if not os.path.isabs(exe):
            return exe
        for kind in ('steady', 'backlog', 'digital', 'tight', 'oversize', 'invalid',
                     'dioonly', 'race', 'stale', 'crowded'):
            r = subprocess.run([exe, kind], capture_output=True, timeout=60)
            if r.returncode:
                return '%s: the program failed (%d)' % (kind, r.returncode)
            why = judge(kind, r.stdout, r.stderr.decode())
            if why:
                return '%s: %s' % (kind, why)
    return ''


# (name, old, new). Each must make the check FAIL.
MUTANTS = (
    ('main: every queued sample set into one object',
     '            /* #1569: ONE sample set per object.',
     '            qSize--; if (0) /* #1569: ONE sample set per object.'),
    ('round 3: one object per call',
     '        written += n;\n',
     '        written += n;\n        break;\n'),
    ('a sample set is popped twice',
     '            startIndex = afterAiClose;\n',
     '            startIndex = afterAiClose;\n'
     '            if (AInSampleList_PopFront(&pPublicSampleList)) { AInSampleList_FreeToPool(pPublicSampleList); qSize--; }\n'),
    ('a sample set carries the next one\'s timestamp',
     '                            pPublicSampleList->Timestamp);',
     '                            pPublicSampleList->Timestamp + 37u);'),
    ('pairing: every object asks for both kinds, as the caller did',
     '        NanopbFlagsArray now = base;\n        if (analog) {',
     '        NanopbFlagsArray now = *fields;\n        if (0) {'),
    ('two digital samples in one object',
     '                break;      /* #1569: one digital sample per object */',
     '                ;'),
    ('digital ages measured from the trigger stamp',
     '                    diStamp - data.Timestamp,',
     '                    trigStamp - data.Timestamp,'),
    ('a digital object is stamped with the trigger stamp',
     '                        diStamp);     /* #1569: the sample\'s own, see diStamp */',
     '                        trigStamp);'),
    ('round 4: an object that consumed a set but wrote nothing blocks its kind',
     '        if (n == 0 && !jsonSetConsumed) {',
     '        if (n == 0) {'),
    ('round 7: a blocked set ends the call for digital samples too',
     '                analogBlocked = true;\n',
     '                analogBlocked = digitalBlocked = true;\n'),
    ('round 7: a set blocked behind sets starts the next call',
     '                if (digitalAhead) {',
     '                if (1) {'),
    ('round 3: a set blocked behind digital objects never gets the whole buffer',
     '                    jsonDioDeferred = true;     /* start the next call with it */',
     '                    ;'),
    ('every call starts with a set',
     '    bool analogNext = jsonDioDeferred;',
     '    bool analogNext = true;'),
    ('a digital sample is not consumed',
     '            if (!DIOSampleList_PopFront(&state->DIOSamples, &data)) {\n                break;\n            }\n            startIndex += elemWritten;',
     '            if (!DIOSampleList_PeekFront(&state->DIOSamples, &data)) {\n                break;\n            }\n            startIndex += elemWritten;'),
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
