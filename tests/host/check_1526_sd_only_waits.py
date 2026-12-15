#!/usr/bin/env python3
"""#1526: a session that records to SD alone waits for the card.

The encoder used to throw a packet away as soon as the SD ring had under 128
bytes free, so a card that paused for longer than the ring covers cost data
while the sample queue behind it stood empty.

streaming.c is not host-compilable, so this takes the functions that decide it
out of the file verbatim, compiles them against stubs and runs them: who waits,
what ends a wait, that a STOP is never booked as a loss, and which queue loss
is put down to the card. The two places that decide hasSD and the three
callers are checked as text.

Usage:  check_1526_sd_only_waits.py <streaming.c>
        check_1526_sd_only_waits.py --self-test <streaming.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

PARTS = (
    ('Streaming_SdTakesPacket', r'^static inline bool Streaming_SdTakesPacket\(.*?^\}\n'),
    ('Streaming_SdMayWait', r'^#define STREAM_SD_WAIT_DIO_LIMIT.*?^\}\n'),
    ('the write results', r'^#define STREAM_WRITE_RETURN_TIMEOUT.*?^#define STREAM_WRITE_RETURN_STOPPED[^\n]*\n'),
    ('Streaming_WriteWithRetry',
     r'^typedef bool \(\*StreamMayWaitFn\)\(void\);.*?^static size_t Streaming_WriteWithRetry\(.*?^\}\n'),
    ('Streaming_NoteSdWait', r'^static void Streaming_NoteSdWait\(.*?^\}\n'),
)
TEXT = (
    (2, 'hasSD = Streaming_SdTakesPacket('),
    (0, 'hasSD = (sdSize'),
    (1, 'packetSize, usbCap, NULL);'),
    (1, 'packetSize, wifiCap,\n                    NULL);'),
    (1, 'sdCap, Streaming_SdMayWait);\n                    Streaming_NoteSdWait('),
)

PRE = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
typedef enum { StreamingInterface_USB = 0, StreamingInterface_WiFi = 1,
               StreamingInterface_SD = 2, StreamingInterface_UsbAndSd = 3 } StreamingInterface;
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
static unsigned logs, loggedMs, loggedLost;
static TickType_t xTaskGetTickCount(void) { return now; }
static void vTaskDelay(TickType_t t) { now += t; if (now >= stopAt) cfgStore.IsEnabled = false; }
/* As in the firmware: the stop ends the SD session too. */
static bool sd_card_manager_IsBufferAccepting(void) { return now < refuseAt && now < stopAt; }
static size_t DIOSampleList_Size(void *l) { (void)l; return now >= dioFrom ? 200u : 100u; }
static size_t wr(const char *b, size_t n) { (void)b; return now >= roomAt ? n : 0u; }
'''

MAIN = r'''
static int bad;
#define NEVER 0xFFFFFFFFu
#define EXPECT(c) do { if (!(c)) { printf("%s: %s\n", what, #c); bad = 1; } } while (0)
static size_t go(uint32_t room, uint32_t refuse, uint32_t stop, uint32_t dio,
                 size_t cap, StreamMayWaitFn f) {
    static const uint8_t buf[200];
    now = 0; roomAt = room; refuseAt = refuse; stopAt = stop; dioFrom = dio;
    cfgStore.IsEnabled = true;
    return Streaming_WriteWithRetry(wr, buf, sizeof buf, cap, f);
}
int main(void) {
    const char *what = "who takes a packet";
    EXPECT(Streaming_SdTakesPacket(StreamingInterface_SD, true, 0));
    EXPECT(!Streaming_SdTakesPacket(StreamingInterface_SD, false, 4096));
    for (int i = 0; i < 4; i += 3) {
        EXPECT(!Streaming_SdTakesPacket((StreamingInterface)i, true, 127));
        EXPECT(Streaming_SdTakesPacket((StreamingInterface)i, true, 128));
        EXPECT(!Streaming_SdTakesPacket((StreamingInterface)i, false, 128));
    }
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
    what = "packet larger than the ring";
    EXPECT(go(0, NEVER, NEVER, NEVER, 100, Streaming_SdMayWait)
           == STREAM_WRITE_RETURN_TIMEOUT && now == 0);
    what = "USB and WiFi are not affected";
    EXPECT(go(400, 5, NEVER, 5, 4096, NULL) == 200 && now == 400);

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
    gStreamStats.queueDroppedSamples = 5; gSdWriteWaited = true; Streaming_NoteSdWait(900);
    EXPECT(logs == 2 && loggedMs == 900 && loggedLost == 5);
    return bad;
}
'''


def check(src):
    """'' when every case behaves, else what went wrong."""
    src = src.replace('\r\n', '\n')
    code = PRE
    for name, pattern in PARTS:
        found = re.findall(pattern, src, re.M | re.S)
        if len(found) != 1:
            return '%s found %d times, not once' % (name, len(found))
        code += found[0]
    why = run_c(code + MAIN)
    if why:
        return why
    for want, text in TEXT:
        if src.count(text) != want:
            return 'wrong behaviour: %r is there %d times, not %d' % (text, src.count(text), want)
    return ''


MUTANTS = (
    ('SD alone needs room again', '((active == StreamingInterface_SD) || (freeBytes >= 128u))',
     '(freeBytes >= 128u)'),
    ('USB+SD waits too', '((active == StreamingInterface_SD) || (freeBytes >= 128u))', 'true'),
    ('waits although SD does not accept', 'return sd_card_manager_IsBufferAccepting() &&\n',
     'return true &&\n'),
    ('ignores the digital queue', '(DIOSampleList_Size(NULL) < (size_t)STREAM_SD_WAIT_DIO_LIMIT)',
     'true'),
    ('never gives up the wait', '    return refused;', '    return false;'),
    ('a stop is booked as a loss', '    if (cfg && !cfg->IsEnabled) {\n        *result = STREAM_WRITE_RETURN_STOPPED;\n        return true;',
     '    if (cfg && !cfg->IsEnabled) {\n        *result = STREAM_WRITE_RETURN_TIMEOUT;\n        return true;'),
    ('loss after the wait is missed', 'const bool blamed = waited || waitedBefore;',
     'const bool blamed = waited;'),
    ('any queue loss is blamed on SD', 'const bool blamed = waited || waitedBefore;',
     'const bool blamed = true;'),
    ('a wait counts for ever', '    gSdWriteWaited = false;\n    if ((lost', '    if ((lost'),
    ('no status bit', '    gQuesBits |= QUES_BIT_SD_OVERFLOW;\n    taskEXIT_CRITICAL();\n    LOG_E_SESSION(LOG_SESSION_SD_WAIT',
     '    taskEXIT_CRITICAL();\n    LOG_E_SESSION(LOG_SESSION_SD_WAIT'),
    ('the write does not ask', 'sdCap, Streaming_SdMayWait);', 'sdCap, NULL);'),
    ('one hasSD keeps the old rule', '                hasSD = Streaming_SdTakesPacket(\n                        pRunTimeStreamConf->ActiveInterface, sdAccepting, sdSize);\n                break;',
     '                hasSD = (sdSize >= 128);\n                break;'),
)

if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: SD alone waits for the card, USB+SD does not'))
