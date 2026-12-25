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
the 2^32 wrap, interrupts masked over chosen windows, an ISR entry clearing the
flag, and every match that lands on a pending flag counted as lost. It checks:
  - no masking, with entry latency jitter up to half a period: 0 lost;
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
ANCHOR = re.compile(r'^\s*const uint32_t since = .*?gTimerNextDue = rawTMR - sinceTs \+ gStreamPeriodTicks;\n',
                    re.M | re.S)

M32 = 0xFFFFFFFF
R = 4            # TMR6 ticks per streaming-timer cycle (1:2 against 1:8)
LAT = 40         # ordinary ISR entry latency, TMR6 ticks


def simulate(period, n, windows, jitter=0, first_lat=LAT):
    """ISR entries (raw TMR6, since-count at entry) and the lost count.

    Matches at t0 + k*period; a match that lands while the flag is pending is
    lost; the ISR enters LAT (plus jitter) after the oldest pending match, or
    LAT after the end of a masked window covering that moment."""
    t0 = (1 << 32) - 5 * period + 123          # the run crosses the 2^32 wrap
    entries, lost, k = [], 0, 0
    cum = []
    while k < n:
        m = t0 + k * period
        lat = first_lat if k == 0 else LAT + (jitter * (k * 7919 % 97) // 97)
        e = m + lat
        for a, b in windows:
            if t0 + a <= e < t0 + b:
                e = t0 + b + LAT
        merged = 0
        j = k + 1
        while t0 + j * period < e:
            merged += 1
            j += 1
        lost += merged
        since = ((e - t0) % period) // R
        entries.append((e & M32, since))
        cum.append(lost)
        k = j
    return entries, cum


def case(name, period, entries, cum):
    raws = ', '.join('0x%08Xu' % r for r, _ in entries)
    wants = ', '.join('%du' % c for c in cum)
    return ('    { static const uint32_t raw[] = { %s };\n'
            '      static const uint32_t want[] = { %s };\n'
            '      bad |= run("%s", %du, raw, want, %d, %du); }\n'
            % (raws, wants, name, period, len(entries), entries[0][1]))


PRE = r'''
#include <stdint.h>
#include <stdio.h>
static uint32_t gStreamPeriodTicks, gTimerNextDue, gSinceStub;
static struct { int TimerIndex; } streamingConfig, *gpStreamingConfig = &streamingConfig;
static struct { uint32_t ClockPeriod; } runtime, *gpRuntimeConfigStream = &runtime;
static uint32_t TimerApi_CounterGet(int index) { (void)index; return gSinceStub; }
'''

RUN = r'''
static void anchor(uint32_t rawTMR) {
%s}
static int run(const char *name, uint32_t period, const uint32_t *raw, const uint32_t *want,
               int n, uint32_t since0) {
    gStreamPeriodTicks = period;
    runtime.ClockPeriod = period / 4u - 1u;
    gSinceStub = since0;
    anchor(raw[0]);
    uint32_t lost = 0;
    for (int i = 1; i < n; i++) {
        lost += TimerLostTicksStep(raw[i], period, &gTimerNextDue);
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
    q = 4 * 15820                                 # a slow rate, longer period
    out.append(('a slow rate, a window of 2.5 periods', q, *simulate(q, 120, [(30 * q + 3, 30 * q + 3 + 5 * q // 2)])))
    return out


WIRING = (
    ('Streaming_TimerHandler',
     ('gTimerNextDue = rawTMR - sinceTs + gStreamPeriodTicks;',
      'TimerLostTicksStep(rawTMR, gStreamPeriodTicks, &gTimerNextDue)',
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
    steps, anchors = STEP.findall(src), ANCHOR.findall(src)
    if len(steps) != 1:
        return 'TimerLostTicksStep() found %d times, not once' % len(steps)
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
    scpi = os.path.join(os.path.dirname(os.path.abspath(ARGPATH[0])), 'SCPI', 'SCPIInterface.c')
    with open(scpi, encoding='utf-8', errors='replace') as f:
        if '"TimerTicksLost=%u\\r\\n", (unsigned)s.timerTicksLost' not in f.read():
            return 'wrong behaviour:\nSYSTem:STReam:STATS? does not print TimerTicksLost'
    cases = ''.join(case(n, p, e, cum) for n, p, e, cum in scenarios())
    return run_c(PRE + steps[0] + RUN % (anchors[0], cases))


MUTANTS = (
    ('one loss per late entry, however late', 'lost = late / period;', 'lost = 1u;'),
    ('the schedule not moved past the lost ticks', '        *nextDue += lost * period;\n', ''),
    ('a loss counted only when two periods late', 'late >= period &&', 'late >= 2u * period &&'),
    ('the anchor on the late entry, not the exact match',
     '(uint32_t)(((uint64_t)since * gStreamPeriodTicks) / cycles);',
     '0u; (void)since; (void)cycles;'),
    ('the schedule advanced twice per entry', '    *nextDue += period;\n    return lost;',
     '    *nextDue += 2u * period;\n    return lost;'),
    ('the result not added', 'gTimerTicksLost += lost;', '(void)lost;'),
    ('not cleared with the stats',
     '    gTimerTicksLost = 0;          // #1723: the schedule (gTimerNextDue) keeps running\n', ''),
    ('not in the snapshot', '    out->timerTicksLost = gTimerTicksLost;  // #1723\n', ''),
)

ARGPATH = [a for a in sys.argv[1:] if a != '--self-test'] or ['']

if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: TimerTicksLost counts every period match that got no timer ISR'))
