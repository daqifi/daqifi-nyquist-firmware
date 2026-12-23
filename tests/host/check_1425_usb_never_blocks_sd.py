#!/usr/bin/env python3
"""#1425: USB must not hold up a session that also records to SD.

With INTerface 0 and SD logging on, the encoder used to wait up to 10 s for a
host that does not read USB, and the recording lost the samples of that time.
It may wait only when USB is the session's one output.

With two outputs, what happens to a packet is booked once, after both writes:
USB refused and SD took it, or SD's loss was counted: UsbDroppedBytes. USB
refused and STOP landed before SD could take it: StopDiscardedSamples only.

streaming.c is not host-compilable, so this takes the output writes and their
bookkeeping, with Streaming_UsbMayWait(), out of it verbatim, compiles them
against stubs and runs every output / SD state, with each ring taking the packet
or full, and STOP never, before, between or during the writes. The code must be
found exactly once; a check over nothing fails.

Usage:  check_1425_usb_never_blocks_sd.py <streaming.c>
        check_1425_usb_never_blocks_sd.py --self-test <streaming.c>
"""
import os
import re
import subprocess
import sys
import tempfile

HELPER = re.compile(r'^static inline bool Streaming_UsbMayWait\(.*?^\}\n', re.M | re.S)
BLOCK = 'bool usbRefused = false, sdTook = false, sdDropCounted = false;'
END = '                Streaming_BookAbandonedPacket();\n            }\n'

PRE = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef enum { StreamingInterface_USB = 0, StreamingInterface_WiFi = 1,
               StreamingInterface_SD = 2, StreamingInterface_UsbAndSd = 3 } StreamingInterface;
typedef struct { StreamingInterface ActiveInterface; volatile bool IsEnabled; } Conf;
enum { PKT_FATE_NONE, PKT_FATE_WRITTEN, PKT_FATE_DROPPED };
#define STREAM_WRITE_RETURN_TIMEOUT ((size_t)0)
#define STREAM_WRITE_RETURN_STOPPED (SIZE_MAX)
#define QUES_BIT_USB_OVERFLOW (1u << 8)
#define QUES_BIT_WIFI_OVERFLOW (1u << 9)
#define QUES_BIT_SD_OVERFLOW (1u << 10)
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define LOG_E_SESSION(id, ...) ((void)0)
#define DioProbe_PulseStart(n) ((void)0)
typedef struct { uint32_t usbDroppedBytes, usbDroppedBytesSteady, wifiDroppedBytes,
                          wifiDroppedBytesSteady, sdDroppedBytes, stopDiscardedSamples; } Stats;
static Stats gStreamStats;
static uint32_t gQuesBits;
static bool gSdExpectedThisSession, gSdFirstFileHeaderPending;
static Conf conf;
enum { NEVER, BEFORE, AFTER_USB, IN_SD, STOPS };   /* when STOP lands */
static int stopAt, waits, tries;
static bool usbFull, sdFull, sdHasIt;
static bool Streaming_PastStartupGrace(void) { return true; }
static size_t Streaming_UsbWrite(const char *b, size_t n) {
    (void)b; tries++;
    if (stopAt == AFTER_USB) conf.IsEnabled = false;
    return usbFull ? 0u : n; }
static size_t wifi_manager_WriteToBuffer(const char *b, size_t n) { (void)b; return n; }
static size_t sd_card_manager_WriteToBuffer(const char *b, size_t n) {
    (void)b;
    if (stopAt == IN_SD) conf.IsEnabled = false;
    if (sdFull) return 0u;
    sdHasIt = true; return n; }
typedef size_t (*WriteFn)(const char *, size_t);
static size_t Streaming_WriteWithRetry(WriteFn f, const uint8_t *b, size_t n, size_t cap,
                                       bool (*mayWait)(void)) {
    (void)cap; (void)mayWait;
    if (f == Streaming_UsbWrite) waits++;
    if (f((const char *)b, n) == n) return n;
    return conf.IsEnabled ? STREAM_WRITE_RETURN_TIMEOUT : STREAM_WRITE_RETURN_STOPPED; }
static void Streaming_CountSdDrop(size_t n) {
    gStreamStats.sdDroppedBytes += n; gQuesBits |= QUES_BIT_SD_OVERFLOW; }
static bool Streaming_WriteSdFirstFileHeader(size_t a, size_t b) { (void)a; (void)b; return true; }
static void Streaming_SdFirstDataWritten(size_t a, size_t b) { (void)a; (void)b; }
/* SD alone waits for the card (#1526); check_1526_sd_only_waits.py covers it. */
typedef uint32_t TickType_t;
static TickType_t xTaskGetTickCount(void) { return 0; }
static bool Streaming_SdMayWait(void) { return true; }
static void Streaming_NoteSdWait(TickType_t t) { (void)t; }
static void Streaming_BookAbandonedPacket(void) { gStreamStats.stopDiscardedSamples += 7u; }
'''

MAIN = r'''
static int bad;
/* sd: 0 takes the packet, 1 its write is refused, 2 no room or no file, so it
 * is not tried */
static void one(StreamingInterface itf, bool sdExpected, bool full, int sd, int stop) {
    static const uint8_t buffer[64];
    Conf *pRunTimeStreamConf = &conf;
    const size_t packetSize = 64, usbCap = 4096, wifiCap = 4096, sdCap = 4096, sdSize = 4096;
    uint8_t pktFate = PKT_FATE_NONE;
    bool hasSD = sd != 2;
    /* The SD-only write asks Streaming_SdMayWait only when the session waits
     * (#1526); that rule is check_1526_sd_only_waits.py's. Here it waits. */
    const bool sdWaits = true;
    memset(&gStreamStats, 0, sizeof gStreamStats);
    gQuesBits = 0; waits = tries = 0; sdHasIt = false;
    gSdExpectedThisSession = sdExpected; usbFull = full; sdFull = sd == 1; stopAt = stop;
    conf.ActiveInterface = itf; conf.IsEnabled = stop != BEFORE;
%s
    bool two = itf == StreamingInterface_UsbAndSd || sdExpected;
    /* Written down from the rule, not from the code. An untried SD write is
     * judged after USB's, so a stop "in" it never comes. */
    bool stoppedForSd = stop == BEFORE || stop == AFTER_USB || (stop == IN_SD && hasSD);
    Stats want = { 0 };
    uint32_t ques = 0;
    if (itf == StreamingInterface_SD) {
        /* A refused packet is a loss on SD, whatever ended the wait (#1526:
         * the digital queue too), unless it was the STOP. */
        if (sd != 0 && stoppedForSd) want.stopDiscardedSamples = 7u;
        else if (sd != 0) want.sdDroppedBytes = 64u;
    } else if (two) {
        bool sdCounted = sd != 0 && !stoppedForSd;
        if (sdCounted) want.sdDroppedBytes = 64u;
        if (full && (sd == 0 || sdCounted)) want.usbDroppedBytes = want.usbDroppedBytesSteady = 64u;
        if (full && sd != 0 && !sdCounted) want.stopDiscardedSamples = 7u;
    } else if (full) {
        if (stop == BEFORE || stop == AFTER_USB) want.stopDiscardedSamples = 7u;
        else want.usbDroppedBytes = want.usbDroppedBytesSteady = 64u;
    }
    if (want.usbDroppedBytes) ques |= QUES_BIT_USB_OVERFLOW;
    if (want.sdDroppedBytes) ques |= QUES_BIT_SD_OVERFLOW;
    if (waits != (two ? 0 : 1) || tries != (itf == StreamingInterface_SD ? 0 : 1) || memcmp(&want, &gStreamStats, sizeof want)
        || gQuesBits != ques || sdHasIt != (sd == 0)) {
        printf("interface %%d, SD expected %%d, USB full %%d, SD %%d, stop %%d: waits %%d tries %%d "
               "usb %%u/%%u sd %%u/%%u discarded %%u/%%u ques %%x/%%x (got/want)\n", (int)itf,
               sdExpected, full, sd, stop, waits, tries,
               (unsigned)gStreamStats.usbDroppedBytes, (unsigned)want.usbDroppedBytes,
               (unsigned)gStreamStats.sdDroppedBytes, (unsigned)want.sdDroppedBytes,
               (unsigned)gStreamStats.stopDiscardedSamples, (unsigned)want.stopDiscardedSamples,
               (unsigned)gQuesBits, (unsigned)ques);
        bad = 1;
    }
}
int main(void) {
    for (int full = 0; full < 2; full++)
        for (int stop = 0; stop < STOPS; stop++) {
            for (int sd = 0; sd < 3; sd++) {
                one(StreamingInterface_USB, true, full, sd, stop);
                one(StreamingInterface_UsbAndSd, true, full, sd, stop);
                /* SD alone: USB is never tried, so no stop after it. */
                if (stop != AFTER_USB) one(StreamingInterface_SD, true, full, sd, stop);
            }
            /* USB alone: SD is never tried. */
            one(StreamingInterface_USB, false, full, 2, stop);
        }
    return bad;
}
'''


def build(src):
    """(C program, '') from streaming.c's text, or (None, why)."""
    src = src.replace('\r\n', '\n')
    helpers = HELPER.findall(src)
    if len(helpers) != 1:
        return None, 'Streaming_UsbMayWait() found %d times, not once' % len(helpers)
    if src.count(BLOCK) != 1:
        return None, 'the output writes start %d times, not once' % src.count(BLOCK)
    start = src.index(BLOCK)
    end = src.find(END, start) + len(END)
    if src.count(END) != 1 or end < start + len(END):
        return None, 'the end of the output writes was not found once'
    return PRE + helpers[0] + MAIN % src[start:end], ''


def run_c(prog):
    """Compile and run. '' when it exits 0, else what went wrong."""
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
        with open(c, 'w') as f:
            f.write(prog)
        r = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall', '-o', exe, c],
                           capture_output=True, text=True)
        if r.returncode:
            return 'does not compile:\n' + r.stderr
        r = subprocess.run([exe], capture_output=True, text=True)
        return '' if r.returncode == 0 else 'wrong behaviour:\n' + r.stdout


def check(src):
    """'' when every state behaves, else what went wrong."""
    prog, why = build(src)
    return why if prog is None else run_c(prog)


MUTANTS = (
    ('waits although SD records too', '&& !sdExpected;', ';'),
    ('never waits', '&& !sdExpected;', '&& false;'),
    ('asks for SD room, not for the session',
     'gSdExpectedThisSession)) {', 'hasSD)) {'),
    ('USB with SD logging never written',
     'if (pRunTimeStreamConf->ActiveInterface == StreamingInterface_USB ||\n', 'if (false ||\n'),
    ('drop not counted', 'gStreamStats.usbDroppedBytes += packetSize;', ';'),
    ('a USB drop whatever SD did, as before the r2 fix',
     'if (usbRefused && (sdTook || sdDropCounted)) {', 'if (usbRefused) {'),
    ('no USB drop whenever stopped',
     'if (usbRefused && (sdTook || sdDropCounted)) {',
     'if (usbRefused && pRunTimeStreamConf->IsEnabled) {'),
    ('a USB drop only if SD took it',
     'if (usbRefused && (sdTook || sdDropCounted)) {', 'if (usbRefused && sdTook) {'),
    ('refused SD write not remembered',
     'sdDropCounted = true;\n                            Streaming_CountSdDrop',
     '\n                            Streaming_CountSdDrop'),
    ('untried SD write not remembered',
     'sdDropCounted = true;\n                        Streaming_CountSdDrop',
     '\n                        Streaming_CountSdDrop'),
    ('SD alone: a given-up packet is not counted',
     'pktFate = PKT_FATE_DROPPED;\n                        Streaming_CountSdDrop(packetSize);',
     'pktFate = PKT_FATE_DROPPED;'),
)


def self_test(src, check, mutants):
    src = src.replace('\r\n', '\n')
    failed = []
    control = check(src)
    if control:
        failed.append('the unchanged source fails: ' + control)
    # A mutant is (name, old, new), or (name, old1, new1, old2, new2, ...)
    # for a change that needs several edits (moving a call is two).
    for name, *edits in mutants:
        pairs = list(zip(edits[0::2], edits[1::2]))
        missing = [old for old, _new in pairs if old not in src]
        if len(edits) % 2 or missing:
            failed.append('%s: nothing to change' % name)
            continue
        mutated = src
        for old, new in pairs:
            mutated = mutated.replace(old, new)
        why = check(mutated)
        # Only wrong behaviour counts: a mutant that does not build proves nothing.
        if not why.startswith('wrong behaviour'):
            failed.append('%s: %s' % (name, why or 'not caught'))
    for line in failed:
        print('FAIL', line)
    print('self-test: %d mutants, %d problems' % (len(mutants), len(failed)))
    return 1 if failed else 0


def run_main(argv, usage, check, mutants, ok):
    selftest = '--self-test' in argv
    paths = [a for a in argv if a != '--self-test']
    if len(paths) != 1:
        print(usage)
        return 2
    with open(paths[0], encoding='utf-8', newline='') as f:
        src = f.read()
    if selftest:
        return self_test(src, check, mutants)
    why = check(src)
    print('FAIL ' + why if why else ok)
    return 1 if why else 0


if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: USB waits only when it is the one output, and '
                      'every packet is booked once'))
