#!/usr/bin/env python3
"""#1526: a session that records to SD alone waits for the card.

The encoder used to throw a packet away as soon as the SD ring had under 128
bytes free, so a card that paused for longer than the ring covers cost data
while the sample queue behind it stood empty.

streaming.c is not host-compilable, so this takes the functions that decide it
out of the file verbatim, compiles them against stubs and runs them: who waits,
what ends a wait, that a STOP is never booked as a loss, and which queue loss
is put down to the card. A second program plays whole pauses at several rates:
with the digital port on, the wait's backstop never costs digital samples
(no session with the digital port on waits; see Streaming_SdWaits). The two places that decide hasSD and the three
callers are checked as text.

Usage:  check_1526_sd_only_waits.py <streaming.c>
        check_1526_sd_only_waits.py --self-test <streaming.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

PARTS = (
    ('Streaming_SdWaits', r'^#define STREAM_SD_RING_TAIL_MAX.*?^\}\n'),
    ('Streaming_SdTakesPacket', r'^static inline bool Streaming_SdTakesPacket\(.*?^\}\n'),
    ('Streaming_SdMayWait', r'^#define STREAM_SD_WAIT_DIO_LIMIT.*?^\}\n'),
    ('the write results', r'^#define STREAM_WRITE_RETURN_TIMEOUT.*?^#define STREAM_WRITE_RETURN_STOPPED[^\n]*\n'),
    ('Streaming_WriteWithRetry',
     r'^typedef bool \(\*StreamMayWaitFn\)\(void\);.*?^static size_t Streaming_WriteWithRetry\(.*?^\}\n'),
    ('Streaming_NoteSdWait', r'^/\* #1526: what Streaming_NoteSdWait remembers.*?^static void Streaming_NoteSdWait\(.*?^\}\n'),
    ('the wait helpers',
     r'^/\* #1526: during a wait, any sample lost.*?^static bool Streaming_SdWaitTransportDead\(.*?^\}\n'),
)
TEXT = (
    (2, 'hasSD = Streaming_SdTakesPacket(sdWaits, sdAccepting, sdSize);'),
    (1, 'const bool sdWaits = Streaming_SdWaits(\n                pRunTimeStreamConf->ActiveInterface,\n                pRunTimeStreamConf->Encoding, gChannelMappingDio,\n                Streaming_RingCapacity(StreamingBufferPool_SdCircularSize(),\n                                       sdSize),\n                (size_t)bufferSize);'),
    (0, 'hasSD = (sdSize'),
    (1, 'packetSize, usbCap, NULL);'),
    (1, 'packetSize, wifiCap,\n                    NULL);'),
    # Only a session that waits asks; any other keeps main's 10 s retry.
    (1, 'sdCap, sdWaits ? Streaming_SdMayWait : NULL);\n                    Streaming_NoteSdWait('),
    # Boot and Streaming_ClearStats (inside its critical section) zero the
    # note together with the counter.
    (2, 'memset((void*)&gStreamStats, 0, sizeof(gStreamStats));\n    memset(&gSdWaitNote, 0, sizeof(gSdWaitNote));'),
)

PRE = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef enum { StreamingInterface_USB = 0, StreamingInterface_WiFi = 1,
               StreamingInterface_SD = 2, StreamingInterface_UsbAndSd = 3 } StreamingInterface;
typedef enum { Streaming_ProtoBuffer = 0, Streaming_Json = 1, Streaming_Csv = 2,
               Streaming_CsvCompact = 3, Streaming_Encoding_COUNT } StreamingEncoding;
static bool Streaming_EncodingIsCsv(StreamingEncoding e)
{ return (e == Streaming_Csv) || (e == Streaming_CsvCompact); }
typedef uint32_t TickType_t;
typedef struct { bool IsEnabled; } StreamingRuntimeConfig;
typedef size_t (*StreamWriteFn)(const char *, size_t);
#define MAX_DIO_SAMPLE_COUNT 256
#define STREAM_WRITE_TIMEOUT_MS 10000
#define pdMS_TO_TICKS(x) (x)
#define pdTICKS_TO_MS(x) (x)
#define QUES_BIT_SD_OVERFLOW (1u << 10)
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define LOG_E(...) ((void)0)
#define LOG_E_SESSION(id, fmt, ms, n) (logs++, loggedMs = (ms), loggedLost = (n))
static StreamingRuntimeConfig cfgStore = { true }, *gpRuntimeConfigStream = &cfgStore;
static struct { uint32_t queueDroppedSamples; } gStreamStats;
static uint32_t gQuesBits, now, roomAt, refuseAt, stopAt, dioFrom;
static uint32_t deadAt = 0xFFFFFFFFu, lossAt = 0xFFFFFFFFu, quesAtRoom;
/* Every time below is counted from t0, the tick the wait starts at. */
static uint32_t t0;
static unsigned logs, loggedMs, loggedLost;
/* The #397 check: every configured transport down past its grace window. */
static bool Streaming_AllConfiguredTransportsDead(StreamingRuntimeConfig *c)
{ (void)c; return now - t0 >= deadAt; }
static TickType_t xTaskGetTickCount(void) { return now; }
static void vTaskDelay(TickType_t t) {
    now += t; if (now - t0 >= stopAt) cfgStore.IsEnabled = false;
    if (now - t0 >= lossAt) gStreamStats.queueDroppedSamples = 1u;  /* the queue overflows */
}
/* As in the firmware: the stop ends the SD session too. */
static bool sd_card_manager_IsBufferAccepting(void) { return now - t0 < refuseAt && now - t0 < stopAt; }
static size_t DIOSampleList_Size(void *l) { (void)l; return now - t0 >= dioFrom ? 192u : 191u; }  /* at and just below the limit */
static size_t wr(const char *b, size_t n) {
    (void)b;
    if (now - t0 < roomAt) return 0u;
    quesAtRoom = gQuesBits; return n; }
'''

MAIN = r'''
static int bad;
static uint32_t gStart;   /* the tick a wait starts at */
#define NEVER 0xFFFFFFFFu
#define EXPECT(c) do { if (!(c)) { printf("%s: %s\n", what, #c); bad = 1; } } while (0)
static size_t go(uint32_t room, uint32_t refuse, uint32_t stop, uint32_t dio,
                 size_t cap, StreamMayWaitFn f) {
    static const uint8_t buf[200];
    now = t0 = gStart; roomAt = room; refuseAt = refuse; stopAt = stop; dioFrom = dio;
    cfgStore.IsEnabled = true;
    return Streaming_WriteWithRetry(wr, buf, sizeof buf, cap, f);
}
int main(void) {
    const char *what = "who waits";
    for (int e = 0; e <= Streaming_Encoding_COUNT; e++)
        for (int d = 0; d < 2; d++) {
            /* SD alone waits with CSV and protobuf, the digital port off.
             * Not JSON (#1569), not the digital port on (#1567, #1570), not
             * an encoding nobody has checked (COUNT stands in for one added
             * later). */
            const bool w = !d && (e == Streaming_Csv || e == Streaming_CsvCompact
                                  || e == Streaming_ProtoBuffer);
            EXPECT(Streaming_SdWaits(StreamingInterface_SD, (StreamingEncoding)e, d, 32768, 8192) == w);
            /* The SD task leaves up to 511 bytes in the ring (whole sectors only). */
            EXPECT(Streaming_SdWaits(StreamingInterface_SD, (StreamingEncoding)e, d, 8192 + 511, 8192) == w);
            EXPECT(!Streaming_SdWaits(StreamingInterface_SD, (StreamingEncoding)e, d, 8192 + 510, 8192));
            EXPECT(!Streaming_SdWaits(StreamingInterface_SD, (StreamingEncoding)e, d, 8192, 8192));
            EXPECT(!Streaming_SdWaits(StreamingInterface_SD, (StreamingEncoding)e, d, 4096, 4096));
            /* a ring smaller than the encoder buffer never waits (#1568) */
            EXPECT(!Streaming_SdWaits(StreamingInterface_SD, (StreamingEncoding)e, d, 8191, 8192));
            EXPECT(!Streaming_SdWaits(StreamingInterface_SD, (StreamingEncoding)e, d, 4096, 8192));
            for (int i = 0; i < 4; i++)
                if (i != StreamingInterface_SD)
                    EXPECT(!Streaming_SdWaits((StreamingInterface)i, (StreamingEncoding)e, d, 65536, 8192));
        }
    what = "who takes a packet";
    EXPECT(Streaming_SdTakesPacket(true, true, 0));
    EXPECT(!Streaming_SdTakesPacket(true, false, 4096));
    EXPECT(!Streaming_SdTakesPacket(false, true, 127));
    EXPECT(Streaming_SdTakesPacket(false, true, 128));
    EXPECT(!Streaming_SdTakesPacket(false, false, 128));
    what = "stall of 400 ms";
    EXPECT(go(400, NEVER, NEVER, NEVER, 4096, Streaming_SdMayWait) == 200 && now == 400);
    what = "card hangs but accepts";
    EXPECT(go(NEVER, NEVER, NEVER, NEVER, 4096, Streaming_SdMayWait)
           == STREAM_WRITE_RETURN_TIMEOUT && now >= 10000 && now < 10100);
    what = "SD stops accepting";
    for (uint32_t t = 20; t < 400; t += 300)
        EXPECT(go(NEVER, t, NEVER, NEVER, 4096, Streaming_SdMayWait)
               == STREAM_WRITE_RETURN_TIMEOUT && now == t);
    what = "digital queue nearly full";
    for (uint32_t t = 0; t < 400; t += 300)
        EXPECT(go(NEVER, NEVER, NEVER, t, 4096, Streaming_SdMayWait)
               == STREAM_WRITE_RETURN_TIMEOUT && now == t);
    what = "STOP during the wait";
    for (uint32_t t = 20; t < 400; t += 300)
        EXPECT(go(NEVER, NEVER, t, NEVER, 4096, Streaming_SdMayWait)
               == STREAM_WRITE_RETURN_STOPPED && now == t);
    what = "STOP in the same moment the digital queue is nearly full";
    for (uint32_t t = 20; t < 400; t += 300)
        EXPECT(go(NEVER, NEVER, t, t, 4096, Streaming_SdMayWait)
               == STREAM_WRITE_RETURN_STOPPED && now == t);
    what = "packet larger than the ring";
    EXPECT(go(0, NEVER, NEVER, NEVER, 100, Streaming_SdMayWait)
           == STREAM_WRITE_RETURN_TIMEOUT && now == 0);
    what = "USB and WiFi are not affected";
    EXPECT(go(400, 5, NEVER, 5, 4096, NULL) == 200 && now == 400);
    what = "a stall of 400 ms across the tick wrap";
    gStart = 0xFFFFFFFFu - 1000u;
    EXPECT(go(400, NEVER, NEVER, NEVER, 4096, Streaming_SdMayWait) == 200 && now - gStart == 400);
    what = "a hung card across the tick wrap still waits the full 10 s";
    EXPECT(go(NEVER, NEVER, NEVER, NEVER, 4096, Streaming_SdMayWait)
           == STREAM_WRITE_RETURN_TIMEOUT && now - gStart >= 10000 && now - gStart < 10100);
    gStart = 0;
    what = "every transport dead during the wait (#397 auto-stop)";
    for (uint32_t t = 20; t < 400; t += 300) {
        deadAt = t;
        EXPECT(go(NEVER, NEVER, NEVER, NEVER, 4096, Streaming_SdMayWait)
               == STREAM_WRITE_RETURN_TIMEOUT && now == t);
    }
    what = "STOP in the same moment every transport is dead";
    deadAt = 20;
    EXPECT(go(NEVER, NEVER, 20, NEVER, 4096, Streaming_SdMayWait)
           == STREAM_WRITE_RETURN_STOPPED && now == 20);
    deadAt = NEVER;
    what = "queue loss during a wait shows in QUES before the write returns";
    gQuesBits = 0; lossAt = 100;
    EXPECT(go(400, NEVER, NEVER, NEVER, 4096, Streaming_SdMayWait) == 200
           && quesAtRoom == QUES_BIT_SD_OVERFLOW);
    what = "no queue loss during a wait, no bit";
    gQuesBits = 0; lossAt = NEVER; gStreamStats.queueDroppedSamples = 0;
    EXPECT(go(400, NEVER, NEVER, NEVER, 4096, Streaming_SdMayWait) == 200 && quesAtRoom == 0);
    what = "loss counted before a clear is not shown after it";
    gStreamStats.queueDroppedSamples = 0; memset(&gSdWaitNote, 0, sizeof(gSdWaitNote));
    gQuesBits = 0;
    EXPECT(Streaming_SdMayWait() && gQuesBits == 0);
    gStreamStats.queueDroppedSamples = 0; gQuesBits = 0; gSdWriteWaited = false;
    memset(&gSdWaitNote, 0, sizeof(gSdWaitNote));

    what = "queue loss without a wait";
    gSdWriteWaited = false;
    gStreamStats.queueDroppedSamples = 0; Streaming_NoteSdWait(0); Streaming_NoteSdWait(0);
    gStreamStats.queueDroppedSamples = 7; Streaming_NoteSdWait(1);
    EXPECT(logs == 0 && gQuesBits == 0);
    what = "wait without queue loss";
    gSdWriteWaited = true; Streaming_NoteSdWait(400);
    EXPECT(logs == 0 && gQuesBits == 0);
    what = "loss just after the wait";
    gStreamStats.queueDroppedSamples = 10; Streaming_NoteSdWait(0);
    EXPECT(logs == 1 && gQuesBits == QUES_BIT_SD_OVERFLOW && loggedMs == 400 && loggedLost == 3);
    what = "later loss is not the card's";
    gStreamStats.queueDroppedSamples = 20; Streaming_NoteSdWait(0);
    EXPECT(logs == 1);
    what = "loss during the wait, statistics cleared before";
    gStreamStats.queueDroppedSamples = 0; memset(&gSdWaitNote, 0, sizeof(gSdWaitNote));
    gStreamStats.queueDroppedSamples = 5; gSdWriteWaited = true; Streaming_NoteSdWait(900);
    EXPECT(logs == 2 && loggedMs == 900 && loggedLost == 5);
    what = "cleared, then exactly as many lost again";
    gStreamStats.queueDroppedSamples = 0; memset(&gSdWaitNote, 0, sizeof(gSdWaitNote));
    gStreamStats.queueDroppedSamples = 5; gSdWriteWaited = true; Streaming_NoteSdWait(700);
    EXPECT(logs == 3 && loggedMs == 700 && loggedLost == 5);
    return bad;
}
'''

# Whole pauses. One step is 1 ms: samples arrive in both queues, and the card
# takes whole sectors unless it pauses. The encoder is the loop in main().
PAUSE_PRE = PRE[:PRE.index('static void vTaskDelay')] + r'''
static unsigned ring, aq, dq, rate, pause, lostAnalog, lostDigital, acc;
static void step(void) {
    now++;
    for (acc += rate; acc >= 1000u; acc -= 1000u) {
        if (aq < 1100u) aq++; else lostAnalog++;
        if (dq < MAX_DIO_SAMPLE_COUNT) dq++; else lostDigital++;
    }
    if (now < 500u || now >= 500u + pause) ring %= 512u;
}
static void vTaskDelay(TickType_t t) { while (t--) step(); }
static bool sd_card_manager_IsBufferAccepting(void) { return true; }
static size_t DIOSampleList_Size(void *l) { (void)l; return dq; }
static size_t wr(const char *b, size_t n) {
    (void)b;
    if (32768u - ring < n) return 0u;
    ring += n; return n; }
'''
PAUSE_MAIN = r'''
int main(void) {
    /* rate, bytes per row, how long the ring and 192 digital samples last */
    static const unsigned CASES[][3] = { { 1285, 220, 264 }, { 1800, 108, 274 },
                                         { 5000, 30, 256 }, { 6227, 30, 206 } };
    static const uint8_t buf[8 * 220];
    int bad = 0;
    for (unsigned k = 0; k < 4; k++)
        for (pause = 100; pause <= 1500; pause += 50)
            for (unsigned start = 0; start < 512u; start += 16u) {
                unsigned lost = 0;
                rate = CASES[k][0]; ring = start;
                now = aq = dq = acc = lostAnalog = lostDigital = 0;
                while (now < pause + 3000u) {
                    step();
                    while (aq) {
                        unsigned n = aq < 8u ? aq : 8u;
                        size_t len = n * CASES[k][1];
                        aq -= n; dq -= n;
                        if (!Streaming_SdTakesPacket(true, true, 32768u - ring)
                            || Streaming_WriteWithRetry(wr, buf, len, 32768u, Streaming_SdMayWait) != len)
                            lost += n;
                    }
                }
                /* A pause the ring and the queue cover loses nothing; a longer
                 * one loses whole rows, at most what came after that. */
                unsigned over = pause + 10u > CASES[k][2] ? pause + 10u - CASES[k][2] : 0u;
                if (lostAnalog || lostDigital || lost > over * rate / 1000u + 16u) {
                    printf("%u Hz, pause %u ms, ring %u: %u rows, %u analog, %u digital lost\n",
                           rate, pause, start, lost, lostAnalog, lostDigital);
                    bad = 1;
                }
            }
    return bad;
}
'''


def check(src):
    """'' when every case behaves, else what went wrong."""
    src = src.replace('\r\n', '\n')
    code = ''
    for name, pattern in PARTS:
        found = re.findall(pattern, src, re.M | re.S)
        if len(found) != 1:
            return '%s found %d times, not once' % (name, len(found))
        code += found[0]
    why = run_c(PRE + code + MAIN) or run_c(PAUSE_PRE + code + PAUSE_MAIN)
    if why:
        return why
    for want, text in TEXT:
        if src.count(text) != want:
            return 'wrong behaviour: %r is there %d times, not %d' % (text, src.count(text), want)
    return ''


MUTANTS = (
    ('SD alone needs room again', 'return accepting && (waits || (freeBytes >= 128u));',
     'return accepting && (freeBytes >= 128u);'),
    ('USB+SD waits too', '    return (active == StreamingInterface_SD) && backlogSafe &&',
     '    return backlogSafe &&'),
    ('the digital port no longer matters', '    const bool backlogSafe = !dioLogged &&\n', '    const bool backlogSafe = true &&\n'),
    ('CSV with the digital port waits', '    const bool backlogSafe = !dioLogged &&\n            (Streaming_EncodingIsCsv(encoding) ||',
     '    const bool backlogSafe = Streaming_EncodingIsCsv(encoding) || !dioLogged &&\n            (Streaming_EncodingIsCsv(encoding) ||'),
    ('JSON waits', '            (Streaming_EncodingIsCsv(encoding) ||\n', '            (Streaming_EncodingIsCsv(encoding) || encoding == Streaming_Json ||\n'),
    ('an unchecked encoding waits', '            (Streaming_EncodingIsCsv(encoding) ||\n', '            (encoding != Streaming_Json ||\n'),
    ('CSV does not wait', '            (Streaming_EncodingIsCsv(encoding) ||\n', '            (false ||\n'),
    ('protobuf never waits', '             (encoding == Streaming_ProtoBuffer));', '             false);'),
    ('a small ring waits', '           (sdCap >= encoderBuffer + STREAM_SD_RING_TAIL_MAX);', '           true;'),
    ('the sector tail is forgotten', '(sdCap >= encoderBuffer + STREAM_SD_RING_TAIL_MAX)', '(sdCap >= encoderBuffer)'),
    ('a ring just big enough does not wait', '(sdCap >= encoderBuffer + STREAM_SD_RING_TAIL_MAX)', '(sdCap > encoderBuffer + STREAM_SD_RING_TAIL_MAX)'),
    ('the tail is one byte short', '#define STREAM_SD_RING_TAIL_MAX 511U', '#define STREAM_SD_RING_TAIL_MAX 510U'),
    ('the rule judges the free space', '                Streaming_RingCapacity(StreamingBufferPool_SdCircularSize(),\n                                       sdSize),',
     '                sdSize,'),
    ('waits although SD does not accept', 'return sd_card_manager_IsBufferAccepting() &&\n',
     'return true &&\n'),
    ('ignores the digital queue', '(DIOSampleList_Size(NULL) < (size_t)STREAM_SD_WAIT_DIO_LIMIT)',
     'true'),
    ('waits until the digital queue is full', '(MAX_DIO_SAMPLE_COUNT - 64)', '(MAX_DIO_SAMPLE_COUNT + 1)'),
    ('gives up one sample early', 'STREAM_SD_WAIT_DIO_LIMIT);', 'STREAM_SD_WAIT_DIO_LIMIT - 1);'),
    ('never gives up the wait', '    return refused;', '    return false;'),
    ('a stop is booked as a loss', '    if (cfg && !cfg->IsEnabled) {\n        *result = STREAM_WRITE_RETURN_STOPPED;\n        return true;',
     '    if (cfg && !cfg->IsEnabled) {\n        *result = STREAM_WRITE_RETURN_TIMEOUT;\n        return true;'),
    ('loss after the wait is missed', 'blamed = waited || gSdWaitNote.waitedBefore;',
     'blamed = waited;'),
    ('any queue loss is blamed on SD', 'blamed = waited || gSdWaitNote.waitedBefore;',
     'blamed = true;'),
    ('a clear is not seen', 'memset((void*)&gStreamStats, 0, sizeof(gStreamStats));\n    memset(&gSdWaitNote, 0, sizeof(gSdWaitNote));  // #1526: zeroed with the counter\n    Streaming_EpochHorizonResetIfIdle();',
     'memset((void*)&gStreamStats, 0, sizeof(gStreamStats));\n    Streaming_EpochHorizonResetIfIdle();'),
    ('a wait counts for ever', '    gSdWriteWaited = false;\n    if ((lost', '    if ((lost'),
    ('no status bit', '    if ((lost != 0U) && blamed) {\n        gQuesBits |= QUES_BIT_SD_OVERFLOW;\n    }\n', ''),
    ('the write does not ask', 'sdCap, sdWaits ? Streaming_SdMayWait : NULL);', 'sdCap, NULL);'),
    ('the 10 s deadline wraps', '    const TickType_t phase3Start = xTaskGetTickCount();\n    while ((TickType_t)(xTaskGetTickCount() - phase3Start) <\n           pdMS_TO_TICKS(STREAM_WRITE_TIMEOUT_MS)) {',
     '    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(STREAM_WRITE_TIMEOUT_MS);\n    while (xTaskGetTickCount() < deadline) {'),
    ('a session that does not wait asks too', 'sdCap, sdWaits ? Streaming_SdMayWait : NULL);',
     'sdCap, Streaming_SdMayWait);'),
    ('no live status bit during a wait', '    Streaming_NoteSdWaitLossLive();\n', ''),
    ('a live bit for any count', 'if (gStreamStats.queueDroppedSamples != gSdWaitNote.lostSeen) {',
     'if (true) {'),
    ('the wait hides a dead transport', '    if (Streaming_SdWaitTransportDead()) {\n        return false;\n    }\n', ''),
    ('one hasSD keeps the old rule', '                hasSD = Streaming_SdTakesPacket(sdWaits, sdAccepting, sdSize);\n                break;',
     '                hasSD = (sdSize >= 128);\n                break;'),
    ('the rule is told the wrong encoding', '                pRunTimeStreamConf->Encoding, gChannelMappingDio,',
     '                Streaming_Csv, gChannelMappingDio,'),
)

if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: SD alone waits for the card, USB+SD does not'))
