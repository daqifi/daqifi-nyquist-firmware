#!/usr/bin/env python3
"""#1425: USB must not hold up a session that also records to SD.

With INTerface 0 and SD logging on, the encoder used to wait up to 10 s for a
host that does not read USB, and the recording lost the samples of that time.
It may wait only when USB is the session's one output.

streaming.c is not host-compilable, so this takes the USB write block and
Streaming_UsbMayWait() out of it verbatim, compiles them against stubs and runs
every output / SD state, with a USB ring that takes the packet and one that is
full. The block must be found exactly once; a check over nothing fails.

Usage:  check_1425_usb_never_blocks_sd.py <streaming.c>
        check_1425_usb_never_blocks_sd.py --self-test <streaming.c>
"""
import os
import re
import subprocess
import sys
import tempfile

HELPER = re.compile(r'^static inline bool Streaming_UsbMayWait\(.*?^\}\n', re.M | re.S)
BLOCK = 'if (Streaming_UsbMayWait('
END = '// #371: ActiveInterface == WiFi means'

PRE = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
typedef enum { StreamingInterface_USB = 0, StreamingInterface_WiFi = 1,
               StreamingInterface_SD = 2, StreamingInterface_UsbAndSd = 3 } StreamingInterface;
typedef struct { StreamingInterface ActiveInterface; } Conf;
enum { PKT_FATE_NONE, PKT_FATE_WRITTEN, PKT_FATE_DROPPED };
#define STREAM_WRITE_RETURN_TIMEOUT ((size_t)0)
#define QUES_BIT_USB_OVERFLOW (1u << 8)
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define LOG_E_SESSION(id, ...) ((void)0)
static struct { uint32_t usbDroppedBytes, usbDroppedBytesSteady; } gStreamStats;
static uint32_t gQuesBits;
static bool gSdExpectedThisSession, ringFull;
static int waits, tries;
static bool Streaming_PastStartupGrace(void) { return true; }
static size_t Streaming_UsbWrite(const char *b, size_t n) {
    (void)b; tries++; return ringFull ? 0u : n; }
typedef size_t (*WriteFn)(const char *, size_t);
static size_t Streaming_WriteWithRetry(WriteFn f, const uint8_t *b, size_t n, size_t cap,
                                       bool (*mayWait)(void)) {
    (void)f; (void)b; (void)cap; (void)mayWait; waits++; return ringFull ? STREAM_WRITE_RETURN_TIMEOUT : n; }
'''

MAIN = r'''
static int bad;
static void one(StreamingInterface itf, bool sdExpected, bool hasSD, bool full) {
    static const uint8_t buffer[64];
    Conf conf = { itf }, *pRunTimeStreamConf = &conf;
    const size_t packetSize = 64, usbCap = 4096;
    uint8_t pktFate = PKT_FATE_NONE;
    gStreamStats.usbDroppedBytes = gStreamStats.usbDroppedBytesSteady = 0;
    gQuesBits = 0; waits = tries = 0;
    gSdExpectedThisSession = sdExpected; ringFull = full;
    (void)hasSD;
%s
    bool usb = itf == StreamingInterface_USB || itf == StreamingInterface_UsbAndSd;
    bool alone = itf == StreamingInterface_USB && !sdExpected;
    int wantWaits = alone ? 1 : 0, wantTries = (usb && !alone) ? 1 : 0;
    uint32_t wantDrop = (usb && full) ? 64u : 0u;
    int wantFate = !usb ? PKT_FATE_NONE : full ? PKT_FATE_DROPPED : PKT_FATE_WRITTEN;
    if (waits != wantWaits || tries != wantTries || gStreamStats.usbDroppedBytes != wantDrop
        || gStreamStats.usbDroppedBytesSteady != wantDrop || pktFate != wantFate
        || (gQuesBits != 0u) != (wantDrop != 0u)) {
        printf("interface %%d, SD expected %%d, SD room %%d, USB full %%d: waits %%d tries %%d "
               "dropped %%u fate %%d\n", (int)itf, sdExpected, hasSD, full, waits, tries,
               (unsigned)gStreamStats.usbDroppedBytes, (int)pktFate);
        bad = 1;
    }
}
int main(void) {
    for (int itf = 0; itf < 4; itf++)
        for (int m = 0; m < 8; m++)
            one((StreamingInterface)itf, m & 1, m & 2, m & 4);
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
        return None, 'the USB write block starts %d times, not once' % src.count(BLOCK)
    start = src.index(BLOCK)
    end = src.find(END, start)
    if end < 0:
        return None, 'the end of the USB write block was not found'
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
)


def self_test(src, check, mutants):
    src = src.replace('\r\n', '\n')
    failed = []
    control = check(src)
    if control:
        failed.append('the unchanged source fails: ' + control)
    for name, old, new in mutants:
        if old not in src:
            failed.append('%s: nothing to change' % name)
            continue
        why = check(src.replace(old, new))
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
                      'ok: USB waits only when it is the one output'))
