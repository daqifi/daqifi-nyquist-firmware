#!/usr/bin/env python3
"""#1723: TimerTicksLost counts every period match that got no timer ISR.

The streaming timer's interrupt is one flag. While interrupts stay masked for
longer than a sample period, a second period match lands on the still-pending
flag and the two share one ISR: that sample is never taken, and every later
stamp (base + tickIndex * period) is one period early. Nothing else counts it.
The timer ISR now counts it against the free-running TMR6 timestamp counter
(TimerLostTicksStep), on a schedule anchored on the first tick's exact match.

streaming.c is not host-compilable, so this takes TimerLostTicksStep and the
tick-0 anchor out of it verbatim and drives them with ISR entry times from an
event model of a one-flag timer: matches every P TMR6 ticks starting just below
the 2^32 wrap, interrupts masked over chosen windows, and every match that lands
on a pending flag counted as lost. An ISR entry is three instants, as in the
firmware: the plib clears the flag, the callback reads TMR6 (and, on tick 0,
the streaming timer's count), then reads the flag back. A match between the
clear and the read-back sets the flag again and gets its own ISR. It checks:
  - no masking, with entry latency jitter up to half a period: 0 lost;
  - a match landing between the clear and the TMR6 read, or between that read
    and the flag read-back: 0 lost, and a real loss after it still counts
    (the schedule did not run a period ahead);
  - the same three placements on tick 0, which anchors the schedule;
  - a window shorter than a period (a late ISR, nothing lost): 0;
  - windows of 1.89, 11.3 and several periods: exactly the model's count;
  - a late first tick followed by a loss: the anchor on the exact match
    (not on the late entry) is what makes that loss count;
  - the wiring: the ISR anchors on tick 0 and steps on every later tick with
    the raw (unclamped) TMR6 reading, and adds the result; the counter is
    cleared in Streaming_Init and Streaming_ClearStats, copied into the stats
    snapshot, and printed by SYSTem:STReam:STATS? as TimerTicksLost.

Usage:  check_1723_timer_ticks_lost.py <streaming.c>
        check_1723_timer_ticks_lost.py --self-test <streaming.c>
"""
import os
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

STEP = re.compile(r'^static inline uint32_t TimerLostTicksStep\(.*?^\}\n', re.M | re.S)
ANCHOR_FN = re.compile(r'^static inline uint32_t TimerAnchorNextDue\(.*?^\}\n', re.M | re.S)
ANCHOR = re.compile(r'^\s*const uint32_t cycles = .*?gTimerNextDue = TimerAnchorNextDue\(rawTMR, sinceTs, '
                    r'gStreamPeriodTicks, tickPendingAgain\);\n', re.M | re.S)

M32 = 0xFFFFFFFF
R = 4            # TMR6 ticks per streaming-timer cycle (1:2 against 1:8)
LAT = 40         # ordinary ISR entry latency, TMR6 ticks
D = 12           # flag clear -> TMR6 read
G = 8            # TMR6 read -> streaming-timer count (tick 0) -> flag read, each
ISR_LEN = 200    # one ISR, entry to exit


def simulate(period, n, windows, jitter=0, first_lat=LAT):
    """ISR entries (raw TMR6, flag at read-back, since-count) and the running
    lost count after each entry.

    Matches at t0 + k*period. An entry for the oldest unserved match comes LAT
    (plus jitter) after it, or LAT after the end of a masked window covering
    that moment, and never before the previous ISR has returned. At entry e the
    flag is cleared: every later match up to e shared this ISR and is lost.
    TMR6 is read at e+D, the streaming timer's count at e+D+G, the flag at
    e+D+2G; a match in (e, e+D+2G] set the flag again and is served next."""
    t0 = (1 << 32) - 5 * period + 123          # the run crosses the 2^32 wrap
    entries, cum, lost, k, free_at = [], [], 0, 0, None
    while k < n:
        m = t0 + k * period
        lat = first_lat if k == 0 else LAT + (jitter * (k * 7919 % 97) // 97)
        e = m + lat
        for a, b in windows:
            if t0 + a <= e < t0 + b:
                e = t0 + b + LAT
        if free_at is not None and e < free_at:
            e = free_at
        j = k + 1
        while t0 + j * period <= e:            # landed on the pending flag
            lost += 1
            j += 1
        raw, s_at, f_at = e + D, e + D + G, e + D + 2 * G
        pend = t0 + j * period <= f_at
        since = ((s_at - t0) % period) // R
        entries.append((raw & M32, 1 if pend else 0, since))
        cum.append(lost)
        k, free_at = j, e + ISR_LEN
    return entries, cum


def case(name, period, entries, cum):
    raws = ', '.join('0x%08Xu' % r for r, _, _ in entries)
    pends = ', '.join('%d' % p for _, p, _ in entries)
    wants = ', '.join('%du' % c for c in cum)
    return ('    { static const uint32_t raw[] = { %s };\n'
            '      static const bool pend[] = { %s };\n'
            '      static const uint32_t want[] = { %s };\n'
            '      bad |= run("%s", %du, raw, pend, want, %d, %du); }\n'
            % (raws, pends, wants, name, period, len(entries), entries[0][2]))


PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
static uint32_t gStreamPeriodTicks, gTimerNextDue, gSinceStub;
static struct { int TimerIndex; } streamingConfig, *gpStreamingConfig = &streamingConfig;
static struct { uint32_t ClockPeriod; } runtime, *gpRuntimeConfigStream = &runtime;
static uint32_t TimerApi_CounterGet(int index) { (void)index; return gSinceStub; }
'''

RUN = r'''
static void anchor(uint32_t rawTMR, bool tickPendingAgain) {
    const uint32_t sinceMatch = gSinceStub;
%s}
static int run(const char *name, uint32_t period, const uint32_t *raw, const bool *pend,
               const uint32_t *want, int n, uint32_t since0) {
    gStreamPeriodTicks = period;
    runtime.ClockPeriod = period / 4u - 1u;
    gSinceStub = since0;
    anchor(raw[0], pend[0]);
    if (want[0] != 0u) {
        printf("%%s: the model loses a tick on tick 0, which the anchor cannot see\n", name);
        return 1;
    }
    uint32_t lost = 0;
    for (int i = 1; i < n; i++) {
        lost += TimerLostTicksStep(raw[i], period, pend[i], &gTimerNextDue);
        if (lost != want[i]) {
            printf("%%s: %%u lost ticks counted by entry %%d, the model says %%u\n", name, lost, i, want[i]);
            return 1;
        }
    }
    return 0;
}
int main(void) {
    int bad = 0;
%s    return bad;
}
'''


def scenarios():
    p = 4 * 1230                                  # 8533 Hz-like: 4920 TMR6 ticks
    out = []
    out.append(('no masking, jitter to half a period', p, *simulate(p, 400, [], jitter=p // 2)))
    out.append(('a window of 0.9 periods', p, *simulate(p, 200, [(50 * p + 10, 50 * p + 10 + 9 * p // 10)])))
    out.append(('a window of 1.89 periods', p, *simulate(p, 200, [(50 * p + p // 2, 50 * p + p // 2 + 189 * p // 100)])))
    out.append(('a window of 11.3 periods', p, *simulate(p, 300, [(60 * p + 300, 60 * p + 300 + 113 * p // 10)])))
    out.append(('three windows', p, *simulate(p, 600, [(40 * p + 5, 43 * p + 900), (200 * p + 77, 202 * p),
                                                          (400 * p + 1, 404 * p + 4000)])))
    # a late first tick (0.6 periods), then a loss: anchoring on the late entry
    # instead of the exact match would see the 1.5-period entry as 0.9 late
    out.append(('a late first tick, then a loss', p,
                *simulate(p, 200, [(0, 6 * p // 10), (80 * p + 10, 80 * p + 10 + 15 * p // 10)],
                          first_lat=6 * p // 10 + LAT)))
    # the audit's race: the entry for match j-1 clears the flag 5 ticks before
    # match j and reads TMR6 after it, a full period late with nothing lost
    j = 50
    clear_before = [((j - 1) * p + 10, j * p - 5 - LAT)]
    out.append(('a match between the flag clear and the TMR6 read, then a real 1.5-period loss', p,
                *simulate(p, 200, clear_before + [(120 * p + 10, 120 * p + 10 + 15 * p // 10)])))
    out.append(('a match between the TMR6 read and the flag read-back, then a real loss', p,
                *simulate(p, 200, [((j - 1) * p + 10, j * p - D - 4 - LAT),
                                   (120 * p + 10, 120 * p + 10 + 15 * p // 10)])))
    out.append(('a real loss, and the next match between the clear and the read', p,
                *simulate(p, 200, [((j - 1) * p + 10, (j + 1) * p - 5 - LAT),
                                   (120 * p + 10, 120 * p + 10 + 15 * p // 10)])))
    # 14 ticks after the TMR6 read: past the anchor's own early bias (the count
    # is read G after TMR6 on tick 0), so the step does NOT count it, yet it is
    # before the flag read-back and the flag is set. Taking the set flag alone
    # as "the newest counted match has its own ISR" would cancel the real loss.
    out.append(('a real loss, and the next match between the TMR6 read and the flag read-back', p,
                *simulate(p, 200, [((j - 1) * p + 10, (j + 1) * p - D - 14 - LAT),
                                   (120 * p + 10, 120 * p + 10 + 15 * p // 10)])))
    # tick 0 entered almost a period late, with match 1 at each of the three gaps
    late_loss = [(80 * p + 10, 80 * p + 10 + 15 * p // 10)]
    for name, lat0 in (('tick 0: match 1 between the clear and the TMR6 read', p - 5),
                       ('tick 0: match 1 between the TMR6 read and the count', p - D - 4),
                       ('tick 0: match 1 between the count and the flag read-back', p - D - G - 4)):
        out.append((name + ', then a real loss', p, *simulate(p, 200, late_loss, first_lat=lat0)))
    q = 4 * 15820                                 # a slow rate, longer period
    out.append(('a slow rate, a window of 2.5 periods', q, *simulate(q, 120, [(30 * q + 3, 30 * q + 3 + 5 * q // 2)])))
    return out


WIRING = (
    ('Streaming_TimerHandler',
     ('gTimerNextDue = TimerAnchorNextDue(rawTMR, sinceTs, gStreamPeriodTicks, tickPendingAgain);',
      'TimerLostTicksStep(rawTMR, gStreamPeriodTicks, tickPendingAgain,',
      'gTimerTicksLost += lost;')),
    ('Streaming_ClearStats', ('gTimerTicksLost = 0;',)),
    ('Streaming_Init', ('gTimerTicksLost = 0;',)),
    ('Streaming_GetStats', ('out->timerTicksLost = gTimerTicksLost;',)),
)


def body(src, name):
    m = re.search(r'^(?:static )?void %s\([^)]*\) \{.*?^\}\n' % name, src, re.M | re.S)
    return m.group(0) if m else None


def check(src):
    src = src.replace('\r\n', '\n')
    steps, anchors, afns = STEP.findall(src), ANCHOR.findall(src), ANCHOR_FN.findall(src)
    if len(steps) != 1:
        return 'TimerLostTicksStep() found %d times, not once' % len(steps)
    if len(afns) != 1:
        return 'TimerAnchorNextDue() found %d times, not once' % len(afns)
    if len(anchors) != 1:
        return 'the tick-0 anchor found %d times, not once' % len(anchors)
    for fn, needles in WIRING:
        b = body(src, fn)
        if b is None:
            return '%s() not found' % fn
        for nd in needles:
            if nd not in b:
                return 'wrong behaviour:\n%s() lacks: %s' % (fn, nd)
    h = body(src, 'Streaming_TimerHandler')
    if h.index('TimerLostTicksStep(') < h.index('gStreamTSSeeded = 1u;'):
        return 'wrong behaviour:\nthe ISR steps before it anchors'
    # the three reads, back to back and in order: TMR6, the count, the flag
    reads = re.search(r'const uint32_t rawTMR = TimerApi_CounterGet\(gpStreamingConfig->TSTimerIndex\);\n'
                      r'(?:\s*/\*.*?\*/\n)?'
                      r'\s*const uint32_t sinceMatch = gStreamTSSeeded \? 0u\n'
                      r'\s*: TimerApi_CounterGet\(gpStreamingConfig->TimerIndex\);\n'
                      r'\s*const bool tickPendingAgain = TimerApi_InterruptPending\(gpStreamingConfig->TimerIndex\);\n',
                      h, re.S)
    if not reads or h.count('TimerApi_InterruptPending(') != 1:
        return ('wrong behaviour:\nthe ISR does not read TMR6, the streaming timer\'s count and the flag '
                'back to back in that order')
    tapi = os.path.join(os.path.dirname(os.path.abspath(ARGPATH[0])), '..', 'HAL', 'TimerApi', 'TimerApi.c')
    with open(tapi, encoding='utf-8', errors='replace') as f:
        m = re.search(r'^bool TimerApi_InterruptPending\(uint8_t index\) \{.*?^\}\n',
                      f.read().replace('\r\n', '\n'), re.M | re.S)
        tb = m.group(0) if m else ''
    if 'case 4:\n            return EVIC_SourceStatusGet(INT_SOURCE_TIMER_5);' not in tb:
        return ('wrong behaviour:\nTimerApi_InterruptPending(4) does not read T5IF, the flag of the '
                'TMR4/5 pair')
    scpi = os.path.join(os.path.dirname(os.path.abspath(ARGPATH[0])), 'SCPI', 'SCPIInterface.c')
    with open(scpi, encoding='utf-8', errors='replace') as f:
        if '"TimerTicksLost=%u\\r\\n", (unsigned)s.timerTicksLost' not in f.read():
            return 'wrong behaviour:\nSYSTem:STReam:STATS? does not print TimerTicksLost'
    cases = ''.join(case(n, p, e, cum) for n, p, e, cum in scenarios())
    return run_c(PRE + steps[0] + afns[0] + RUN % (anchors[0], cases))


MUTANTS = (
    ('one loss per late entry, however late', 'lost = late / period;', 'lost = 1u;'),
    ('the schedule not moved past the lost ticks', '        *nextDue += lost * period;\n', ''),
    ('a loss counted only when two periods late', 'late >= period &&', 'late >= 2u * period &&'),
    ('the anchor on the late entry, not the exact match',
     '(uint32_t)(((uint64_t)sinceMatch * gStreamPeriodTicks) / cycles);',
     '0u; (void)sinceMatch; (void)cycles;'),
    ('the schedule advanced twice per entry', '    *nextDue += period;\n    return lost;',
     '    *nextDue += 2u * period;\n    return lost;'),
    ('the flag read-back ignored in the step', '            lost--;', '            (void)0;'),
    ('the step decrements on any set flag, however far the newest match is from the read',
     'if (pendingAgain && (late - lost * period) < period / 2u) {', 'if (pendingAgain) {'),
    ('the flag read-back ignored at tick 0',
     'return (pendingAgain && sinceTs < period / 2u) ? match : match + period;', 'return match + period;'),
    ('tick 0 waits on any set flag', 'return (pendingAgain && sinceTs < period / 2u) ? match : match + period;',
     'return pendingAgain ? match : match + period;'),
    ('the flag read before TMR6',
     '    const uint32_t rawTMR = TimerApi_CounterGet(gpStreamingConfig->TSTimerIndex);\n',
     '    const bool tickPendingAgain = TimerApi_InterruptPending(gpStreamingConfig->TimerIndex);\n'
     '    const uint32_t rawTMR = TimerApi_CounterGet(gpStreamingConfig->TSTimerIndex);\n'),
    ('the flag not read (taken as clear)',
     '    const bool tickPendingAgain = TimerApi_InterruptPending(gpStreamingConfig->TimerIndex);\n',
     '    const bool tickPendingAgain = false;\n'),
    ('the result not added', 'gTimerTicksLost += lost;', '(void)lost;'),
    ('not cleared with the stats',
     '    gTimerTicksLost = 0;          // #1723: the schedule (gTimerNextDue) keeps running\n', ''),
    ('not in the snapshot', '    out->timerTicksLost = gTimerTicksLost;  // #1723\n', ''),
)

ARGPATH = [a for a in sys.argv[1:] if a != '--self-test'] or ['']

if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: TimerTicksLost counts every period match that got no timer ISR'))
