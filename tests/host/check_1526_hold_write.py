#!/usr/bin/env python3
"""#1526: SYST:STOR:SD:FAILNext 5 holds the first write after 64 KiB LANDED.

The hook counts a live session's bytes and holds the first write once 64 KiB
of them are on the card. It used to count the bytes a write ASKED for, before
the write: near a full card a short write counted bytes that never landed, so
the hold fired on the retry of the remainder (audit r6). The count is now
taken after the write, by what landed.

sd_card_manager.c is not host-compilable, so this takes the two hook
functions out of it verbatim, compiles them against stubs and drives them the
way SDCardWrite does (decide, write, count what landed); and it checks that
SDCardWrite really calls them in that order, the count inside the
"something landed" branch and with the folded length.

#1649: the per-file header a stream file gets at its open is written straight
into the file, not through SDCardWrite, so its bytes were not counted and it
was never held: with a small MAXSize the hold came late or not at all. The
header write now decides and counts as SDCardWrite does; this drives a split
recording (a header, then data, per part) and checks the header site decides
before its write and counts hdrWritten inside its landed branch. Both source
checks ignore code disabled by a block OR a line comment, and require each of
the four calls (decide and count, at both sites) to be a plain statement of
its block: one placed under an `if`, an `else` or a `&&`, or inside a nested
block, is not taken as called.

Usage:  check_1526_hold_write.py <sd_card_manager.c>
        check_1526_hold_write.py --self-test <sd_card_manager.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

PARTS = (
    ('the byte threshold',
     r'^#define SD_FAILNEXT_HOLD_WRITE_AFTER_BYTES .*?\n'),
    ('the consume', r'^static void sd_FailNextHoldWrite\(void\) \{.*?^\}\n'),
    ('the count', r'^static void sd_FailNextHoldWriteCount\(uint32_t written\) \{.*?^\}\n'),
)
WRITE = re.compile(r'^static int SDCardWrite\(\) \{.*?^\}\n', re.M | re.S)

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t TickType_t;
typedef enum { SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE = 1,
               SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK = 2,
               SD_CARD_MANAGER_PROCESS_STATE_DEINIT = 3 } State;
static struct { State currentProcessState; } gSDCardData;
static volatile uint32_t gFailNextHoldWriteMs;
static uint32_t gHoldWriteBytesSeen;
static uint32_t held;              /* ms of the last hold, 0 = none */
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define LOG_E(...) ((void)0)
#define pdMS_TO_TICKS(x) (x)
static void vTaskDelay(TickType_t t) { held = t; }
'''

MAIN = r'''
static int bad;
/* One SDCardWrite: decide, write `ask` bytes of which `lands` land, count. */
static uint32_t wr(uint32_t ask, int lands) {
    held = 0;
    sd_FailNextHoldWrite();
    if (lands > 0) sd_FailNextHoldWriteCount((uint32_t)lands < ask ? (uint32_t)lands : ask);
    return held;
}
#define EXPECT(cond, ...) do { if (!(cond)) { printf(__VA_ARGS__); printf("\n"); bad = 1; } } while (0)
static void arm(uint32_t ms) { gFailNextHoldWriteMs = ms; gHoldWriteBytesSeen = 0; }
int main(void) {
    const uint32_t K = 1024u;
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE;

    /* full writes: 8 x 8 KiB land, the 9th write is held, once */
    arm(3000);
    for (int i = 0; i < 8; i++) EXPECT(wr(8 * K, 8 * K) == 0, "held at write %d, before 64 KiB", i + 1);
    EXPECT(wr(8 * K, 8 * K) == 3000, "the first write after 64 KiB was not held");
    EXPECT(wr(8 * K, 8 * K) == 0, "held twice");
    EXPECT(gFailNextHoldWriteMs == 0, "still armed after the hold");

    /* the audit's case: 56 KiB landed, a 12 KiB write lands 4 KiB (card
     * full); 60 KiB are on the card, so the retry of the rest is NOT held */
    arm(3000);
    for (int i = 0; i < 7; i++) wr(8 * K, 8 * K);
    EXPECT(wr(12 * K, 4 * K) == 0, "held before 64 KiB");
    EXPECT(wr(8 * K, 8 * K) == 0, "the retry was held with 60 KiB on the card");
    EXPECT(wr(8 * K, 8 * K) == 3000, "not held after 68 KiB landed");

    /* a failed write counts nothing */
    arm(400);
    for (int i = 0; i < 8; i++) wr(8 * K, -1);
    EXPECT(wr(8 * K, 8 * K) == 0, "failed writes counted");

    /* only a live session's writes count, and only they are held */
    arm(400);
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK;
    for (int i = 0; i < 16; i++) EXPECT(wr(8 * K, 8 * K) == 0, "a teardown write was held");
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE;
    EXPECT(gHoldWriteBytesSeen == 0, "teardown writes counted");

    /* not armed: nothing counts */
    gFailNextHoldWriteMs = 0; gHoldWriteBytesSeen = 0;
    for (int i = 0; i < 16; i++) EXPECT(wr(8 * K, 8 * K) == 0, "held while not armed");
    EXPECT(gHoldWriteBytesSeen == 0, "counted while not armed");

    /* #1649: a split recording. Each part's open writes a 1 KiB header (the
     * header site decides and counts as wr() does, the source check pins
     * that) and then 7 KiB of data: 8 parts land 64 KiB, so the first write
     * after them is held. Counting data only (56 KiB) holds nothing. */
    arm(3000);
    for (int i = 0; i < 8; i++) {
        EXPECT(wr(1 * K, 1 * K) == 0, "header of part %d held, before 64 KiB", i + 1);
        EXPECT(wr(7 * K, 7 * K) == 0, "held in part %d, before 64 KiB", i + 1);
    }
    /* the 64 KiB end with part 8: the next part's header is the held write */
    EXPECT(wr(1 * K, 1 * K) == 3000, "the header after 64 KiB was not held");
    /* an aborted open writes its header in DEINIT: neither held nor counted */
    arm(400);
    gHoldWriteBytesSeen = 64 * K;
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_DEINIT;
    EXPECT(wr(1 * K, 1 * K) == 0, "an aborted open's header was held");
    EXPECT(gHoldWriteBytesSeen == 64 * K, "an aborted open's header was counted");
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE;

    /* the count saturates instead of wrapping back under the threshold */
    arm(400);
    gHoldWriteBytesSeen = UINT32_MAX - 10u;
    sd_FailNextHoldWriteCount(100u);
    EXPECT(gHoldWriteBytesSeen == UINT32_MAX, "the count wrapped");
    return bad;
}
'''


def order(src):
    """'' when SDCardWrite decides before the write and counts what landed."""
    bodies = WRITE.findall(src)
    if len(bodies) != 1:
        return 'SDCardWrite() found %d times, not once' % len(bodies)
    body = code_of(bodies[0])
    decide, write = body.find(HDR_DECIDE), body.find('SYS_FS_FileWrite(')
    if decide < 0 or write < 0 or decide > write or not plain(body, body.find('{'), decide):
        return 'wrong behaviour:\nSDCardWrite does not decide the hold before the write'
    landed = block_after(body, 'if (writeLen > 0) {', write)
    count = 'sd_FailNextHoldWriteCount((uint32_t)folded);'
    if (body.count('sd_FailNextHoldWriteCount(') != 1 or landed is None
            or not plain(body, landed, body.find(count, landed))):
        return 'wrong behaviour:\nSDCardWrite does not count what landed, once, after the write'
    return header_site(src)


HDR_DECIDE = 'sd_FailNextHoldWrite();'
HDR_COUNT = 'sd_FailNextHoldWriteCount((uint32_t)hdrWritten);'
HDR_OPEN = 'if (hdrLen > 0u && hdr != NULL) {'
HDR_LANDED = 'if (hdrWritten > 0) {'
LITERAL = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])\'')


def code_of(src):
    """`src` without block or line comments, whitespace collapsed: a call
    disabled by either kind of comment is not code."""
    src = re.sub(r'/\*.*?\*/', '', src, flags=re.S)
    src = re.sub(r'//[^\n]*', '', src)
    return re.sub(r'\s+', ' ', src)


def block_after(code, opener, at):
    """Index of the `{` that ends the first `opener` at or after `at`, or None."""
    i = code.find(opener, at)
    return None if i < 0 else i + len(opener) - 1


def plain(code, open_at, call):
    """True when the call at `call` is a plain statement of the block whose
    `{` is at `open_at`: no unclosed `{` between them (braces inside string
    and character literals do not count), and the code just before it ends a
    statement or a block. A call under `if (...)`, `else` or `&&`, or inside
    a nested block, runs only sometimes, so it is not one."""
    if open_at < 0 or call < 0 or call <= open_at or code[open_at] != '{':
        return False
    seg, depth = LITERAL.sub('""', code[open_at + 1:call]), 0
    for ch in seg:
        depth += (ch == '{') - (ch == '}')
        if depth < 0:
            return False
    last = seg.rstrip()[-1:]
    return depth == 0 and (last == '' or last in ';{}')


def header_site(src):
    """'' when the header write decides before it writes and counts what
    landed, once, in its landed branch (#1649)."""
    code = code_of(src)
    if code.count(HDR_DECIDE) != 2:      # SDCardWrite and the header
        return ('wrong behaviour:\nsd_FailNextHoldWrite() is called %d times, not twice '
                '(SDCardWrite and the header write)' % code.count(HDR_DECIDE))
    if code.count('sd_FailNextHoldWriteCount(') != 3:   # definition, SDCardWrite, header
        return ('wrong behaviour:\nsd_FailNextHoldWriteCount is called %d times outside '
                'its definition and SDCardWrite, not once (the header write)'
                % (code.count('sd_FailNextHoldWriteCount(') - 2))
    if code.count(HDR_OPEN) != 1:
        return 'the header write was found %d times, not once' % code.count(HDR_OPEN)
    opened = block_after(code, HDR_OPEN, 0)
    decide = code.find(HDR_DECIDE, opened)
    write = code.find('SYS_FS_FileWrite(', opened)
    if decide < 0 or write < 0 or decide > write or not plain(code, opened, decide):
        return 'wrong behaviour:\nthe header write does not decide the hold before it writes'
    landed = block_after(code, HDR_LANDED, write)
    if landed is None or not plain(code, landed, code.find(HDR_COUNT, landed)):
        return ('wrong behaviour:\nthe header write does not count the header bytes that '
                'landed (#1649)')
    return ''


def check(src):
    """'' when the hook behaves, else what went wrong."""
    src = src.replace('\r\n', '\n')
    got = []
    for name, rx in PARTS:
        found = re.findall(rx, src, re.M | re.S)
        if len(found) != 1:
            return '%s found %d times, not once' % (name, len(found))
        got.append(found[0])
    return order(src) or run_c(PRE + ''.join(got) + MAIN)


COUNT = 'sd_FailNextHoldWriteCount((uint32_t)folded);         /* #1526 */'
HDR_SITE_COUNT = 'sd_FailNextHoldWriteCount((uint32_t)hdrWritten); /* #1649 */'
HDR_SITE_DECIDE = '                        sd_FailNextHoldWrite();'
MUTANTS = (
    ('counts what was asked for',
     COUNT, 'sd_FailNextHoldWriteCount((uint32_t)gSDCardData.writeBufferLength);'),
    ('counts before the write',
     '    sd_FailNextHoldWrite();  /* #1526 */',
     '    sd_FailNextHoldWrite(); sd_FailNextHoldWriteCount((uint32_t)gSDCardData.writeBufferLength);'),
    ('never counts', COUNT, ''),
    ('decides after the write',
     '    sd_FailNextHoldWrite();  /* #1526 */', ''),
    ('holds one write early',
     '(gHoldWriteBytesSeen >= SD_FAILNEXT_HOLD_WRITE_AFTER_BYTES)',
     '(gHoldWriteBytesSeen + 8192U >= SD_FAILNEXT_HOLD_WRITE_AFTER_BYTES)'),
    ('stays armed after the hold', 'holdMs = gFailNextHoldWriteMs;\n        gFailNextHoldWriteMs = 0U;',
     'holdMs = gFailNextHoldWriteMs;'),
    ('counts teardown writes',
     '    if ((gFailNextHoldWriteMs != 0U) && (gSDCardData.currentProcessState ==\n'
     '            SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE)) {\n        uint32_t seen',
     '    if (gFailNextHoldWriteMs != 0U) {\n        uint32_t seen'),
    ('the header is not counted (#1649)', HDR_SITE_COUNT, ''),
    ('the header counts what was asked for',
     HDR_SITE_COUNT, 'sd_FailNextHoldWriteCount((uint32_t)hdrLen);'),
    ('the header count is disabled by a line comment', HDR_SITE_COUNT, '// ' + HDR_SITE_COUNT),
    ('the header is not held (#1649)', HDR_SITE_DECIDE, ''),
    ('the header hold is disabled by a line comment', HDR_SITE_DECIDE, '// ' + HDR_SITE_DECIDE),
    ('the header decides after its write',
     HDR_SITE_DECIDE + '\n                        TickType_t hdrStart = xTaskGetTickCount();\n'
     '                        int hdrWritten = (int)SYS_FS_FileWrite(\n'
     '                                gSDCardData.fileHandle, (const void*)hdr,\n'
     '                                hdrLen);',
     '\n                        TickType_t hdrStart = xTaskGetTickCount();\n'
     '                        int hdrWritten = (int)SYS_FS_FileWrite(\n'
     '                                gSDCardData.fileHandle, (const void*)hdr,\n'
     '                                hdrLen); ' + HDR_SITE_DECIDE),
    ('the header count runs only on an aborted open (r2 audit)',
     HDR_SITE_COUNT, 'if (openAborted) ' + HDR_SITE_COUNT),
    ('the header count runs only in a nested block',
     HDR_SITE_COUNT, 'if (openAborted) { ' + HDR_SITE_COUNT + ' }'),
    ('the header count runs only after an &&',
     HDR_SITE_COUNT, 'openAborted && ' + HDR_SITE_COUNT),
    ('the header hold runs only on an aborted open',
     HDR_SITE_DECIDE, '                        if (openAborted)' + HDR_SITE_DECIDE),
    ('SDCardWrite counts only under a condition',
     COUNT, 'if (injectWriteFailure) ' + COUNT),
    ('SDCardWrite counts only in a nested block',
     COUNT, 'if (injectWriteFailure) { ' + COUNT + ' }'),
    ('SDCardWrite decides only under a condition',
     '    sd_FailNextHoldWrite();  /* #1526 */', '    if (injectWriteFailure) sd_FailNextHoldWrite();  /* #1526 */'),
    ('SDCardWrite decides in a line comment',
     '    sd_FailNextHoldWrite();  /* #1526 */', '    // sd_FailNextHoldWrite();  /* #1526 */'),
    ('the count wraps',
     'gHoldWriteBytesSeen = (seen < gHoldWriteBytesSeen) ? UINT32_MAX : seen;',
     'gHoldWriteBytesSeen = seen;'),
)


if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: FAILNext 5 holds the first write after 64 KiB landed'))
