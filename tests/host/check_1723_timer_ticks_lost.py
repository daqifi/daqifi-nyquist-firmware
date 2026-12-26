#!/usr/bin/env python3
"""#1723: TimerTicksLost counts every period match that got no timer ISR.

The streaming timer's interrupt is one flag. While interrupts stay masked for
longer than a sample period, a second period match lands on the still-pending
flag and the two share one ISR: that sample is never taken, and every later
stamp (base + tickIndex * period) is one period early. Nothing else counts it.

Every timer ISR entry reads TMR6 (the free-running timestamp timer), then the
streaming timer's own count (which resets at each match), then the timer's
interrupt flag. TMR6 minus the count is the newest match; rounding its distance
from the last match accounted for to whole periods gives how many matches this
entry saw, and the flag says whether the newest one landed after the plib's
flag clear and so has an ISR of its own (TimerLostTicksStep).

streaming.c is not host-compilable, so this takes TimerLostTicksStep,
TimerSinceMatchTs and tick 0's starting point out of it verbatim and drives
them with ISR entries from an event model of a one-flag timer: matches every P
TMR6 ticks starting just below the 2^32 wrap, interrupts masked over chosen
windows, and every match that lands on a pending flag counted as lost. An entry
is four instants, as in the firmware: the plib clears the flag, the callback
reads TMR6, then the count, then the flag; a match between the clear and the
flag read sets the flag again and is served by the next entry. The two read
gaps vary per entry. It checks, with the exact-ratio path and the divide path:
  - no masking, with entry latency jitter up to half a period: 0 lost;
  - masked windows of 0.9, 1.89, 2.5 and 11.3 periods: the model's count;
  - a match at each gap of an entry (clear / TMR6 read / count read / flag
    read / just after), later and on tick 0, each followed by a real loss
    that must still count;
  - fuzz: random windows and random read gaps per entry, against the model;
  - edge cases: an entry behind the last match counts nothing; a skip of
    1000 periods counts 999;
  - the wiring: the three reads back to back, once each and in order,
    TimerApi_InterruptPending(4) reading T5IF, the step on every tick with
    tick 0 starting at its newest match, the exact ratio set at Start, the counter
    cleared in Streaming_Init and Streaming_ClearStats, copied into the stats
    snapshot, and printed by SYSTem:STReam:STATS? as TimerTicksLost.

Usage:  check_1723_timer_ticks_lost.py <streaming.c>
        check_1723_timer_ticks_lost.py --self-test <streaming.c>
"""
import os
import random
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

STEP = re.compile(r'^static inline uint32_t TimerLostTicksStep\(.*?^\}\n', re.M | re.S)
SINCE = re.compile(r'^static inline uint32_t TimerSinceMatchTs\(.*?^\}\n', re.M | re.S)
SEED = re.compile(r'^static inline uint32_t TimerSeedMatch\(.*?^\}\n', re.M | re.S)

M32 = 0xFFFFFFFF
R = 4            # TMR6 ticks per streaming-timer cycle (1:2 against 1:8)
LAT = 40         # ordinary ISR entry latency, TMR6 ticks
D = 12           # flag clear -> TMR6 read
G1 = 8           # TMR6 read -> count read (default)
G2 = 8           # count read -> flag read (default)
ISR_LEN = 200    # one ISR, entry to exit


def simulate(period, n, windows, jitter=0, first_lat=LAT, gaps=None):
    """ISR entries (raw TMR6, flag at read-back, count) and the running lost
    count after each entry.

    Matches at t0 + k*period. An entry for the oldest unserved match comes LAT
    (plus jitter) after it, or LAT after the end of a masked window covering
    that moment, and never before the previous ISR has returned. At entry e the
    flag is cleared: every later match up to e shared this ISR and is lost.
    TMR6 is read at e+D, the count g1 later, the flag g2 after that (`gaps(k)`
    -> (g1, g2), default (G1, G2)); a match in (e, flag read] set the flag again
    and is served next."""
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
        g1, g2 = gaps(k) if gaps else (G1, G2)
        raw, s_at, f_at = e + D, e + D + g1, e + D + g1 + g2
        pend = t0 + j * period <= f_at
        since = ((s_at - t0) % period) // R
        entries.append((raw & M32, 1 if pend else 0, since))
        cum.append(lost)
        k, free_at = j, e + ISR_LEN
    return entries, cum


def case(name, period, entries, cum):
    raws = ', '.join('0x%08Xu' % r for r, _, _ in entries)
    pends = ', '.join('%d' % p for _, p, _ in entries)
    sinces = ', '.join('%du' % s for _, _, s in entries)
    wants = ', '.join('%du' % c for c in cum)
    return ('    { static const uint32_t raw[] = { %s };\n'
            '      static const bool pend[] = { %s };\n'
            '      static const uint32_t since[] = { %s };\n'
            '      static const uint32_t want[] = { %s };\n'
            '      bad |= run("%s", %du, raw, pend, since, want, %d); }\n'
            % (raws, pends, sinces, wants, name, period, len(entries)))


PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
static uint32_t gStreamPeriodTicks, gTimerLastMatch, gStreamTsPerCycle;
static int gExact;
static struct { uint32_t ClockPeriod; } runtime, *gpRuntimeConfigStream = &runtime;
'''

RUN = r'''
static uint32_t seed(uint32_t rawTMR, uint32_t sinceMatch, bool pendingAgain) {
    const uint32_t sinceTs = TimerSinceMatchTs(sinceMatch);
    return TimerSeedMatch(rawTMR - sinceTs, sinceTs, gStreamPeriodTicks, pendingAgain);
}
static int run(const char *name, uint32_t period, const uint32_t *raw, const bool *pend,
               const uint32_t *since, const uint32_t *want, int n) {
    gStreamPeriodTicks = period;
    runtime.ClockPeriod = period / 4u - 1u;
    gStreamTsPerCycle = gExact ? 4u : 0u;
    if (want[0] != 0u) {
        printf("%%s: the model loses a tick on tick 0, which nothing can see\n", name);
        return 1;
    }
    uint32_t lost = 0;
    for (int i = 0; i < n; i++) {
        const uint32_t sinceTs = TimerSinceMatchTs(since[i]);
        if (i == 0) {
            gTimerLastMatch = seed(raw[0], since[0], pend[0]);
        }
        lost += TimerLostTicksStep(raw[i] - sinceTs, sinceTs, period, pend[i], &gTimerLastMatch);
        if (lost != want[i]) {
            printf("%%s (%%s path): %%u lost ticks counted by entry %%d, the model says %%u\n",
                   name, gExact ? "exact-ratio" : "divide", lost, i, want[i]);
            return 1;
        }
    }
    return 0;
}
static int edges(void) {
    const uint32_t p = 4920u;
    gStreamPeriodTicks = p;
    gTimerLastMatch = 1000u;
    if (TimerLostTicksStep(1000u - 3u, 3u, p, false, &gTimerLastMatch) != 0u || gTimerLastMatch != 1000u
        || TimerLostTicksStep(1000u - 2u * p, 3u, p, false, &gTimerLastMatch) != 0u || gTimerLastMatch != 1000u) {
        printf("an entry behind the last match counted a loss or moved the reckoning\n");
        return 1;
    }
    if (TimerLostTicksStep(1000u + 1000u * p + 5u, 9u, p, false, &gTimerLastMatch) != 999u) {
        printf("a skip of 1000 periods did not count 999\n");
        return 1;
    }
    return 0;
}
int main(void) {
    int bad = edges();
    for (int pass = 0; pass < 2 && !bad; pass++) {
        gExact = (pass == 0);
%s    }
    return bad;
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
    out.append(('a loss on tick 1', p, *simulate(p, 100, [(p + 10, p + 10 + 15 * p // 10)])))
    out.append(('a loss on tick 1, late first tick', p,
                *simulate(p, 100, [(p + 10, p + 10 + 22 * p // 10)], first_lat=p // 3)))
    out.append(('a late first tick, then a loss', p,
                *simulate(p, 200, [(0, 6 * p // 10), (80 * p + 10, 80 * p + 10 + 15 * p // 10)],
                          first_lat=6 * p // 10 + LAT)))
    j = 50
    real = (120 * p + 10, 120 * p + 10 + 15 * p // 10)
    # the entry for match j-1 delayed so that match j (or j+1, after a real
    # loss) lands at each gap of the entry
    for where, off in (('the flag clear and the TMR6 read', 5),
                       ('the TMR6 read and the count read', D + 4),
                       ('the count read and the flag read', D + G1 + 4),
                       ('just after the flag read', D + G1 + G2 + 3)):
        out.append(('match j between %s, then a real loss' % where, p,
                    *simulate(p, 200, [((j - 1) * p + 10, j * p - off - LAT), real])))
        out.append(('a real loss, match j+1 between %s' % where, p,
                    *simulate(p, 200, [((j - 1) * p + 10, (j + 1) * p - off - LAT), real])))
    late_loss = [(80 * p + 10, 80 * p + 10 + 15 * p // 10)]
    for where, lat0 in (('the clear and the TMR6 read', p - 5),
                        ('the TMR6 read and the count read', p - D - 4),
                        ('the count read and the flag read', p - D - G1 - 4)):
        out.append(('tick 0: match 1 between %s, then a real loss' % where, p,
                    *simulate(p, 200, late_loss, first_lat=lat0)))
        # ...and the loss on the very next entry: match 1's ISR is held past
        # match 2 (pin3 round 3 on #1725)
        out.append(('tick 0: match 1 between %s, then match 2 lost at once' % where, p,
                    *simulate(p, 100, [(p + 10, p + 10 + 15 * p // 10)], first_lat=lat0)))
    q = 4 * 15820                                 # a slow rate, longer period
    out.append(('a slow rate, a window of 2.5 periods', q, *simulate(q, 120, [(30 * q + 3, 30 * q + 3 + 5 * q // 2)])))
    # fuzz: random masked windows, ending anywhere inside a period, and random
    # read gaps per entry (each 1..40 TMR6 ticks, independently)
    rng = random.Random(1723)
    for f in range(40):
        per = 4 * rng.choice((1230, 1500, 2532, 15820))
        wins, at = [], 20 * per
        for _ in range(6):
            at += rng.randrange(5 * per, 30 * per)
            length = rng.randrange(per // 10, 4 * per)
            wins.append((at, at + length))
            at += length
        gap_rng = random.Random(f)
        gl = [(gap_rng.randrange(1, 41), gap_rng.randrange(1, 41)) for _ in range(400)]
        out.append(('fuzz %d' % f, per, *simulate(per, 300, wins, jitter=per // 3,
                                                   gaps=lambda k, gl=gl: gl[k])))
    # targeted fuzz: windows that end just before a match, so the entry's
    # clear and reads straddle it (the flag set again), with random read gaps
    for f in range(30):
        per = 4 * rng.choice((1230, 2532, 15820))
        wins, at = [], 20 * per
        for _ in range(8):
            k0 = at // per + rng.randrange(5, 25)
            span = rng.randrange(0, 3)
            end = (k0 + span + 1) * per - LAT - rng.randrange(0, D + 2 * 40 + 8)
            wins.append((k0 * per + 10, end))
            at = (k0 + span + 2) * per
        gap_rng = random.Random(100 + f)
        gl = [(gap_rng.randrange(1, 41), gap_rng.randrange(1, 41)) for _ in range(400)]
        out.append(('straddle fuzz %d' % f, per, *simulate(per, 300, wins, gaps=lambda k, gl=gl: gl[k])))
    return out


WIRING = (
    ('Streaming_TimerHandler',
     ('TimerLostTicksStep(newest, sinceTs, gStreamPeriodTicks,',
      'tickPendingAgain, &gTimerLastMatch);',
      'const uint32_t newest = rawTMR - sinceTs;',
      'gTimerTicksLost += lost;')),
    ('Streaming_ClearStats', ('gTimerTicksLost = 0;',)),
    ('Streaming_Init', ('gTimerTicksLost = 0;', 'gTimerLastMatch = 0;', 'gStreamTsPerCycle = 0;')),
    ('Streaming_GetStats', ('out->timerTicksLost = gTimerTicksLost;',)),
)


def body(src, name):
    m = re.search(r'^(?:static )?void %s\([^)]*\) \{.*?^\}\n' % name, src, re.M | re.S)
    return m.group(0) if m else None


def check(src):
    src = src.replace('\r\n', '\n')
    steps, sinces, seeds = STEP.findall(src), SINCE.findall(src), SEED.findall(src)
    if len(steps) != 1:
        return 'TimerLostTicksStep() found %d times, not once' % len(steps)
    if len(sinces) != 1:
        return 'TimerSinceMatchTs() found %d times, not once' % len(sinces)
    if len(seeds) != 1:
        return 'TimerSeedMatch() found %d times, not once' % len(seeds)
    for fn, needles in WIRING:
        b = body(src, fn)
        if b is None:
            return '%s() not found' % fn
        for nd in needles:
            if nd not in b:
                return 'wrong behaviour:\n%s() lacks: %s' % (fn, nd)
    h = body(src, 'Streaming_TimerHandler')
    seed_at = h.find('gTimerLastMatch = TimerSeedMatch(newest, sinceTs, gStreamPeriodTicks,\n'
                     '                                             tickPendingAgain);')
    if not (h.index('gStreamTSSeeded = 1u;') < seed_at < h.index('TimerLostTicksStep(')):
        return "wrong behaviour:\ntick 0's starting point is not set in the seed block, before the step"
    newest_at = h.find('const uint32_t sinceTs = TimerSinceMatchTs(sinceMatch);\n'
                       '        const uint32_t newest = rawTMR - sinceTs;\n')
    if (h.count('TimerSinceMatchTs(') != 1 or not 0 <= newest_at < h.index('if (!gStreamTSSeeded)')
            or 'TimerLostTicksStep(newest, sinceTs, gStreamPeriodTicks,' not in h):
        return ("wrong behaviour:\nthe seed and the step do not share one newest match, "
                "computed once before the seed block")
    # the three reads, back to back and in order: TMR6, the count, the flag
    reads = re.search(r'const uint32_t rawTMR = TimerApi_CounterGet\(gpStreamingConfig->TSTimerIndex\);\n'
                      r'(?:\s*/\*.*?\*/\n)?'
                      r'\s*const uint32_t sinceMatch = TimerApi_CounterGet\(gpStreamingConfig->TimerIndex\);\n'
                      r'\s*const bool tickPendingAgain = TimerApi_InterruptPending\(gpStreamingConfig->TimerIndex\);\n',
                      h, re.S)
    if not reads or h.count('TimerApi_InterruptPending(') != 1 or h.count('TimerApi_CounterGet(') != 2:
        return ('wrong behaviour:\nthe ISR does not read TMR6, the streaming timer\'s count and the flag '
                'back to back, once each, in that order')
    if not re.search(r'gStreamTsPerCycle = \(\(gStreamPeriodTicks % cycles\) == 0u\)\s*'
                     r'\? \(gStreamPeriodTicks / cycles\) : 0u;', src):
        return 'wrong behaviour:\nStart does not set gStreamTsPerCycle to the exact ratio (or 0)'
    here = os.path.dirname(os.path.abspath(ARGPATH[0]))
    tapi = os.path.join(here, '..', 'HAL', 'TimerApi', 'TimerApi.c')
    with open(tapi, encoding='utf-8', errors='replace') as f:
        m = re.search(r'^bool TimerApi_InterruptPending\(uint8_t index\) \{.*?^\}\n',
                      f.read().replace('\r\n', '\n'), re.M | re.S)
    if 'case 4:\n            return EVIC_SourceStatusGet(INT_SOURCE_TIMER_5);' not in (m.group(0) if m else ''):
        return ('wrong behaviour:\nTimerApi_InterruptPending(4) does not read T5IF, the flag of the '
                'TMR4/5 pair')
    with open(os.path.join(here, 'SCPI', 'SCPIInterface.c'), encoding='utf-8', errors='replace') as f:
        if '"TimerTicksLost=%u\\r\\n", (unsigned)s.timerTicksLost' not in f.read():
            return 'wrong behaviour:\nSYSTem:STReam:STATS? does not print TimerTicksLost'
    cases = ''.join(case(n, p, e, cum) for n, p, e, cum in scenarios())
    return run_c(PRE + sinces[0] + seeds[0] + steps[0] + RUN % cases)


MUTANTS = (
    ('floor, not rounding, of the distance to whole periods',
     'n = (diff + half) / period;', 'n = diff / period;'),
    ('the flag ignored', 'if (n != 0u && pendingAgain && sinceTs < half) {', 'if (0) {'),
    ('any set flag taken as "newest has its own ISR"', 'if (n != 0u && pendingAgain && sinceTs < half) {',
     'if (n != 0u && pendingAgain) {'),
    ('the reckoning not moved on', '        *lastMatch = newest;\n', ''),
    ('a stray entry behind the last match counted as a skip', 'if (diff >= 0x80000000u) {', 'if (0) {'),
    ('one loss per entry, however many skipped', 'return (n > 1u) ? n - 1u : 0u;', 'return (n > 1u) ? 1u : 0u;'),
    ('the exact ratio ignored (count taken as TMR6 ticks)', 'return since * perCycle;', 'return since;'),
    ('the divide path ignoring the period', '(uint32_t)(((uint64_t)since * gStreamPeriodTicks)',
     '(uint32_t)(((uint64_t)since * 1u)'),
    ('tick 0 starts the reckoning a period late',
     '? newest - period : newest;', '? newest - period : newest + period;'),
    ('tick 0 starts on a match that has its own ISR coming (the round-3 shape)',
     'return (pendingAgain && sinceTs < period / 2u) ? newest - period : newest;',
     'return newest;'),
    ('the count read on tick 0 only (the round-1 shape)',
     'const uint32_t sinceMatch = TimerApi_CounterGet(gpStreamingConfig->TimerIndex);',
     'const uint32_t sinceMatch = gStreamTSSeeded ? 0u : TimerApi_CounterGet(gpStreamingConfig->TimerIndex);'),
    ('the flag read before TMR6',
     '    const uint32_t rawTMR = TimerApi_CounterGet(gpStreamingConfig->TSTimerIndex);\n',
     '    const bool earlyFlag = TimerApi_InterruptPending(gpStreamingConfig->TimerIndex);\n'
     '    const uint32_t rawTMR = TimerApi_CounterGet(gpStreamingConfig->TSTimerIndex);\n'),
    ('the result not added', 'gTimerTicksLost += lost;', '(void)lost;'),
    ('not cleared with the stats',
     '    gTimerTicksLost = 0;          // #1723: gTimerLastMatch keeps running\n', ''),
    ('not in the snapshot', '    out->timerTicksLost = gTimerTicksLost;  // #1723\n', ''),
)

ARGPATH = [a for a in sys.argv[1:] if a != '--self-test'] or ['']

if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: TimerTicksLost counts every period match that got no timer ISR'))
