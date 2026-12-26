#!/usr/bin/env python3
"""#1726: after a lost timer tick, the stamps show the gap and stay true.

A tick lost to masked interrupts (#1723) is counted by the timer ISR at the
entry that serves the match AFTER the gap. Stamps are computed later, by the
deferred task, as base + (tickIndex + offset) * period. The ISR records
{dispatch, lost} in a small ring (StreamGapPush) before it notifies the task;
the task, on reaching that dispatch, adds `lost` to the offset
(StreamGapTake). The stream then shows one step of lost+1 periods at the gap,
and every later stamp is on the true schedule.

The point everything rests on: from the second sample after a gap on, every
stamp sits on the true schedule, whichever match's data the first sample
held. This pins it.

streaming.c is not host-compilable, so this takes the ring type, its size and
the two functions out of it verbatim and drives them from a model: dispatches
in order, each with the ticks lost just before it, the ISR pushing as it
goes and the task taking dispatches in batches behind it (it can lag). For
every processed dispatch the stamp index must equal the true schedule slot
(the dispatch number plus every tick lost up to and including it). Cases:
  - no loss: stamps are the dispatch numbers;
  - one tick lost: one step of two periods, and the second sample after the
    gap and every later one on the schedule;
  - several ticks lost at once, and losses in consecutive dispatches;
  - two and five losses pushed before the task reaches the first;
  - a full ring: the excess goes into the newest entry, so those ticks show
    a few dispatches early, and every stamp from the last loss's dispatch on
    is true;
  - dispatch numbers and stamps across the 2^32 wrap;
  - a dispatch the task skips: its loss is placed at the next one;
  - a new session (ring and offset reset) carries nothing over.
And the wiring in streaming.c:
  - the ISR numbers every enabled dispatch, and pushes in the lost branch
    with that number, before it notifies the task;
  - the task takes before it stamps, at gStreamTickIndex, and the stamp
    adds the offset;
  - Streaming_Start resets the counter, both indexes and the offset with
    gStreamTickIndex, in the same critical section; Streaming_Init too.

Usage:  check_1726_stamps_after_lost_tick.py <streaming.c>
        check_1726_stamps_after_lost_tick.py --self-test <streaming.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

SIZE = re.compile(r'^#define STREAM_GAP_RING_SIZE .*\n', re.M)
TYPE = re.compile(r'^typedef struct \{\n    uint32_t dispatch;.*?^\} StreamGapEvent;\n',
                  re.M | re.S)
PUSH = re.compile(r'^static inline void StreamGapPush\(.*?^\}\n', re.M | re.S)
TAKE = re.compile(r'^static inline uint32_t StreamGapTake\(.*?^\}\n', re.M | re.S)

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
'''

RUN = r'''
static StreamGapEvent ring[STREAM_GAP_RING_SIZE];
static volatile uint32_t head, tail;
static uint32_t offset;

static void session(void) { memset(ring, 0, sizeof ring); head = tail = 0; offset = 0; }

/* Dispatches d0 .. d0+n-1; lost[i] ticks were lost just before dispatch d0+i.
 * The task processes every `batch` dispatches (the last one included), and
 * skips dispatch d0+skip if skip >= 0. A processed dispatch's stamp index must
 * be its true slot, except in (lateFrom, lateTo) where a full ring places the
 * merged ticks early; from lateTo on it must be true again. */
static int run(const char *name, uint32_t d0, int n, const uint32_t *lost, int batch,
               int skip, int lateFrom, int lateTo) {
    uint32_t cum = 0;            /* model: lost through the dispatch being processed */
    uint32_t pushedCum[64];
    int next = 0;                /* the next dispatch the task processes, as i */
    for (int i = 0; i < n; i++) {
        if (lost[i] != 0u) {
            StreamGapPush(ring, &tail, head, d0 + (uint32_t)i, lost[i]);
        }
        pushedCum[i] = (i ? pushedCum[i - 1] : 0u) + lost[i];
        if ((i + 1) % batch != 0 && i != n - 1) {
            continue;
        }
        for (; next <= i; next++) {
            cum = pushedCum[next];
            if (next == skip) {
                continue;        /* the task never sees this dispatch */
            }
            const uint32_t t = d0 + (uint32_t)next;
            const uint32_t gapTail = tail;
            if (gapTail != head) {
                offset += StreamGapTake(ring, &head, gapTail, t);
            }
            const uint32_t stamp = t + offset;
            const uint32_t truth = t + cum;
            const bool late = next > lateFrom && next < lateTo;
            if (stamp != truth && !late) {
                printf("%s: dispatch %d stamped at slot %u, the schedule says %u\n",
                       name, next, stamp, truth);
                return 1;
            }
        }
    }
    return 0;
}

int main(void) {
    int bad = 0;
    uint32_t l[64];

    session(); memset(l, 0, sizeof l);
    bad |= run("no loss", 0u, 40, l, 1, -1, -1, -1);

    /* one tick lost before dispatch 10: 9 -> 10 is two periods, and the
     * second sample after the gap (11) and every later one is on schedule */
    session(); memset(l, 0, sizeof l); l[10] = 1u;
    bad |= run("one lost tick, task in step", 0u, 40, l, 1, -1, -1, -1);
    session();
    bad |= run("one lost tick, task 7 behind", 0u, 40, l, 7, -1, -1, -1);

    session(); memset(l, 0, sizeof l); l[5] = 11u; l[6] = 1u; l[30] = 3u;
    bad |= run("11 at once, then consecutive, then 3", 0u, 40, l, 1, -1, -1, -1);

    session(); memset(l, 0, sizeof l); l[3] = 1u; l[4] = 2u;
    bad |= run("two losses before the task wakes", 0u, 20, l, 12, -1, -1, -1);

    session(); memset(l, 0, sizeof l); l[2] = 1u; l[4] = 1u; l[6] = 2u; l[8] = 1u; l[9] = 5u;
    bad |= run("five losses in one task backlog", 0u, 30, l, 25, -1, -1, -1);

    /* ten losses before the task processes any: the first eight entries
     * exact, the last two merged into the eighth (dispatch 8): stamps 8 and 9
     * show those two ticks early, from 10 on they must be true */
    session(); memset(l, 0, sizeof l);
    for (int i = 1; i <= 10; i++) l[i] = 1u;
    bad |= run("full ring", 0u, 30, l, 30, -1, 7, 10);

    session(); memset(l, 0, sizeof l); l[6] = 2u; l[17] = 1u; l[18] = 4u;
    bad |= run("across the 2^32 wrap", 0xFFFFFFF4u, 40, l, 5, -1, -1, -1);

    session(); memset(l, 0, sizeof l); l[12] = 3u;
    bad |= run("a skipped dispatch carries its loss to the next", 0u, 30, l, 1, 12, -1, -1);
    session(); memset(l, 0, sizeof l); l[12] = 3u; l[13] = 1u;
    bad |= run("a skipped dispatch: its loss and the next one's, both placed", 0u, 30, l, 1, 12, -1, -1);

    /* a new session after losses: nothing carried over */
    session(); memset(l, 0, sizeof l); l[4] = 2u;
    bad |= run("session 1", 0u, 10, l, 3, -1, -1, -1);
    session(); memset(l, 0, sizeof l);
    bad |= run("session 2 after a lossy session 1", 0u, 20, l, 3, -1, -1, -1);

    return bad;
}
'''


def build(src):
    parts = []
    for name, rx in (('STREAM_GAP_RING_SIZE', SIZE), ('StreamGapEvent', TYPE),
                     ('StreamGapPush', PUSH), ('StreamGapTake', TAKE)):
        found = rx.findall(src)
        if len(found) != 1:
            return None, '%s: found %d times, expected once' % (name, len(found))
        parts.append(found[0])
    return PRE + ''.join(parts) + RUN, ''


def wiring(src):
    """'' when streaming.c wires the ring in as described, else why not."""
    isr = re.search(r'^static void Streaming_TimerHandler\(.*?^\}\n', src, re.M | re.S)
    if not isr:
        return 'Streaming_TimerHandler not found'
    body = isr.group(0)
    m = re.search(r'const uint32_t d = gStreamDispatchIdx;\n\s*gStreamDispatchIdx = d \+ 1u;\n'
                  r'\s*if \(lost != 0u\) \{\n\s*gTimerTicksLost \+= lost;\n(?:\s*/\*.*?\*/\n)?'
                  r'\s*StreamGapPush\(gStreamGapRing, &gStreamGapTail, gStreamGapHead, d, lost\);',
                  body, re.S)
        # numbered on every enabled dispatch, pushed in the lost branch with it
    if not m:
        return 'the ISR does not number every dispatch and push d in the lost branch'
    defer = body.find('Streaming_Defer_Interrupt();')
    if defer < 0 or defer < m.end():
        return 'the ISR notifies the task before it pushes the loss'
    enabled = body.find('gpRuntimeConfigStream->IsEnabled')
    if enabled < 0 or not enabled < m.start():
        return 'the dispatch counter is not inside the IsEnabled branch'
    stamp = re.search(r'const uint32_t gapTail = gStreamGapTail;\n\s*if \(gapTail != gStreamGapHead\) \{\n'
                      r'\s*gStreamStampOffset \+= StreamGapTake\(gStreamGapRing, &gStreamGapHead,\n'
                      r'\s*gapTail, gStreamTickIndex\);\n\s*\}\n\s*\}\n'
                      r'\s*uint32_t trigStamp = gStreamBaseTS\n'
                      r'\s*\+ \(gStreamTickIndex \+ gStreamStampOffset\) \* gStreamPeriodTicks;', src)
    if not stamp:
        return 'the task does not take at gStreamTickIndex and add the offset to the stamp'
    tickInc = src.find('gStreamTickIndex++;', stamp.end())
    if tickInc < 0:
        return 'gStreamTickIndex++ not found after the stamp'
    reset = re.search(r'gStreamTSSeeded = 0u;\n\s*gStreamTickIndex = 0;\n(?:\s*/\*.*?\*/\n)?'
                      r'\s*gStreamDispatchIdx = 0u;\n\s*gStreamGapHead = 0u;\n'
                      r'\s*gStreamGapTail = 0u;\n\s*gStreamStampOffset = 0u;\n\s*taskEXIT_CRITICAL\(\);',
                      src, re.S)
    if not reset:
        return 'Streaming_Start does not reset the ring and offset with gStreamTickIndex'
    init = re.search(r'gStreamTickIndex = 0;[^\n]*\n\s*gStreamDispatchIdx = 0u;[^\n]*\n'
                     r'\s*gStreamGapHead = 0u;\n\s*gStreamGapTail = 0u;\n\s*gStreamStampOffset = 0u;', src)
    if not init:
        return 'Streaming_Init does not clear the ring and offset'
    return ''


def check(src):
    src = src.replace('\r\n', '\n')
    why = wiring(src)
    if why:
        return 'wrong behaviour: ' + why
    prog, why = build(src)
    return why if prog is None else run_c(prog)


MUTANTS = (
    ('loss recorded one dispatch late',
     'gStreamGapHead, d, lost);', 'gStreamGapHead, d + 1u, lost);'),
    ('loss placed one dispatch late by the task',
     '- tickIndex) <= 0) {', '- tickIndex) < 0) {'),
    ('full ring drops the loss',
     '].lost += lost;\n        return;', '].lost += 0u;\n        return;'),
    ('full ring overwrites the oldest entry',
     'if ((t - head) >= STREAM_GAP_RING_SIZE) {', 'if (false) {'),
    ('take stops after one entry',
     '        h++;\n    }\n    *head = h;', '        h++;\n        break;\n    }\n    *head = h;'),
    ('stamp without the offset',
     '+ (gStreamTickIndex + gStreamStampOffset) * gStreamPeriodTicks;',
     '+ (gStreamTickIndex + 0u) * gStreamPeriodTicks;'),
    ('offset not reset at Start',
     '            gStreamGapTail = 0u;\n            gStreamStampOffset = 0u;\n            taskEXIT_CRITICAL();',
     '            gStreamGapTail = 0u;\n            taskEXIT_CRITICAL();'),
    ('push after the notify',
     'StreamGapPush(gStreamGapRing, &gStreamGapTail, gStreamGapHead, d, lost);\n            }\n        }\n        Streaming_Defer_Interrupt();',
     '}\n        }\n        Streaming_Defer_Interrupt();\n        StreamGapPush(gStreamGapRing, &gStreamGapTail, gStreamGapHead, d, lost);'),
    ('dispatches numbered only on a loss',
     '            const uint32_t d = gStreamDispatchIdx;\n            gStreamDispatchIdx = d + 1u;\n            if (lost != 0u) {\n',
     '            const uint32_t d = gStreamDispatchIdx;\n            if (lost != 0u) {\n                gStreamDispatchIdx = d + 1u;\n'),
)


if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: after a lost tick the stamps show the gap, and from the second '
                      'sample after it every stamp is on the true schedule'))
