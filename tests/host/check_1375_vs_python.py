#!/usr/bin/env python3
"""check_1375_vs_python.py -- compare Util/DoubleFmt.h with Python, at scale.

#1375: the device's `%g` wrote wrong digits, so DoubleFmt.h now takes its
digits from the vendored Ryu printer and lays them out as `%g` would. A
formatter is only trustworthy at scale, so this feeds the test binary's
`--stdin` driver well over a million values (seeded, reproducible) and
compares every rendering with an oracle built from Python.

THE ORACLE, in two independent steps:

  1. spec(v) -- Python's repr(v) gives the shortest digits that read back as
     v (David Gay's algorithm, a different implementation from Ryu). spec()
     lays them out as C's "%.Pg" with P = max(15, len(digits)), the wire
     policy stated in DoubleFmt.h. -0 and +0 are "0" (coordinator ruling).
     EVERY rendering must equal spec(v), and must read back as exactly v.

  2. spec(v) is then checked against #1156's policy computed with Python's
     correctly rounded "%.Pg" -- "the narrowest P in 15..17 whose text reads
     back exactly" -- for every NORMAL value. They must agree except at the
     powers of two listed in POW2_EXCEPTIONS, and there they must disagree.
     That list is a LITERAL here, and is also recomputed over all 2046
     exponents, so a change in either direction fails.

Exit status 0 only if every comparison passed.

Usage: check_1375_vs_python.py ./run_1375_tests [--count N] [--seed S]
"""
import argparse
import math
import random
import struct
import subprocess
import sys
from decimal import Decimal

# 2^e for these e: #1156's policy gives 17 digits, the shortest is 16. See
# DoubleFmt.h, THE WIRE POLICY. Computed 2026-12-11 by exhaustive search.
POW2_EXCEPTIONS = (
    -1017, -1007, -957, -921, -808, -791, -788, -778, -705, -695, -662,
    -652, -549, -509, -496, -489, -383, -366, -296, -140, -97, -77, -44,
    -24, 89, 122, 132, 172, 182, 275, 305, 345, 378, 398, 405, 481, 534,
    544, 554, 574, 594, 710, 803, 863, 896, 976,
)


def bits_of(v):
    return struct.unpack('<Q', struct.pack('<d', v))[0]


def from_bits(b):
    return struct.unpack('<d', struct.pack('<Q', b))[0]


def spec(v):
    if v == 0:
        return '0'
    d = Decimal(repr(v))
    sign, digs, _ = d.as_tuple()
    digits = ''.join(map(str, digs)).rstrip('0')
    k = len(digits)
    x = d.adjusted()
    width = max(15, k)
    neg = '-' if sign else ''
    if x < -4 or x >= width:
        mant = digits[0] + ('.' + digits[1:] if k > 1 else '')
        return '%s%se%s%02d' % (neg, mant, '-' if x < 0 else '+', abs(x))
    if x >= 0:
        ip = (digits + '0' * (x + 1))[:x + 1]
        fr = digits[x + 1:]
        return neg + ip + ('.' + fr if fr else '')
    return neg + '0.' + '0' * (-x - 1) + digits


def policy_1156(v):
    """#1156's intended policy, with a CORRECT %g."""
    if v == 0:
        return '0'
    for p in (15, 16, 17):
        s = '%.*g' % (p, v)
        if float(s) == v:
            return s
    raise AssertionError('17 digits did not read back: %r' % v)


def is_normal(v):
    return v != 0 and math.isfinite(v) and abs(v) >= sys.float_info.min


def neighbours(v):
    return (math.nextafter(v, -math.inf), v, math.nextafter(v, math.inf))


def build_cases(count, seed):
    """(family, value) pairs. Every family is deterministic given seed."""
    rnd = random.Random(seed)
    cases = []

    # The separating experiment's 319-value set: k/100 and its neighbours,
    # plus the edges posted on the issue.
    for k in range(1, 100):
        for v in neighbours(k / 100):
            cases.append(('sweep', v))
    for v in (0.0, -0.0, 5e-324, 2.5e-323, 1e-310, 2.2250738585072011e-308,
              2.2250738585072014e-308, sys.float_info.max, -sys.float_info.max,
              0.25, 1 / 3, 2 / 3, 0.1, 1e23, 8.98846567431158e307,
              9007199254740993.0, 9007199254740991.0, 0.30000000000000004,
              1.0000000000000002, 0.9999999999999999, 123456789.12345679,
              -0.010000000000000002, 6.02214076e23, math.e, math.pi):
        cases.append(('sweep', v))

    # Powers of two, the whole range including subnormal ones, both signs,
    # with their neighbours.
    for e in range(-1074, 1024):
        for v in neighbours(math.ldexp(1.0, e)):
            if math.isfinite(v):
                cases.append(('pow2', v))
                cases.append(('pow2', -v))

    # Powers of ten (nearest double), both signs, with neighbours.
    for e in range(-323, 309):
        for v in neighbours(float('1e%d' % e)):
            if math.isfinite(v) and v != 0:
                cases.append(('pow10', v))
                cases.append(('pow10', -v))

    # Near-halfway: the decimal midpoint between two adjacent P-digit
    # numbers, converted to the nearest double, for P = 15, 16, 17. These sit
    # where a printer that rounds wrongly at digit P gets caught.
    for p in (15, 16, 17):
        for _ in range(20000):
            m = rnd.randrange(10 ** (p - 1), 10 ** p)
            e = rnd.randrange(-40, 40)
            v = float('%d5e%d' % (m, e))
            for w in neighbours(v):
                cases.append(('halfway', w))

    # Random bit patterns over the whole finite range (normal and subnormal).
    added = 0
    while added < count:
        b = rnd.getrandbits(64)
        if (b >> 52) & 0x7ff == 0x7ff:
            continue
        cases.append(('random', from_bits(b)))
        added += 1

    # Calibration-shaped values: slopes near 1, offsets near 0, readings.
    for _ in range(200000):
        cases.append(('calib', rnd.uniform(-12.0, 12.0)))
        cases.append(('calib', 1.0 + rnd.uniform(-1e-3, 1e-3)))
    return cases


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('binary')
    ap.add_argument('--count', type=int, default=1000000,
                    help='random bit patterns (default 1,000,000)')
    ap.add_argument('--seed', type=int, default=1375)
    a = ap.parse_args()

    # The literal exception list must equal a fresh exhaustive search.
    found = tuple(e for e in range(-1022, 1024)
                  if spec(math.ldexp(1.0, e)) != policy_1156(math.ldexp(1.0, e)))
    if found != POW2_EXCEPTIONS:
        print('FAIL: the power-of-two exception set changed:\n  literal %s\n'
              '  search  %s' % (POW2_EXCEPTIONS, found))
        return 1
    pow2_exc = set()
    for e in POW2_EXCEPTIONS:
        pow2_exc.add(math.ldexp(1.0, e))
        pow2_exc.add(-math.ldexp(1.0, e))

    cases = build_cases(a.count, a.seed)
    stdin = ''.join('%016x\n' % bits_of(v) for _, v in cases)
    run = subprocess.run([a.binary, '--stdin'], input=stdin,
                         capture_output=True, text=True)
    if run.returncode != 0:
        print('FAIL: driver exited %d: %s' % (run.returncode, run.stderr))
        return 1
    out = run.stdout.split('\n')
    if out and out[-1] == '':
        out.pop()
    if len(out) != len(cases):
        print('FAIL: %d renderings for %d inputs' % (len(out), len(cases)))
        return 1

    fails = 0
    per = {}
    policy_diffs = 0
    exc_seen = set()
    for (family, v), got in zip(cases, out):
        tot = per.setdefault(family, [0, 0])
        tot[0] += 1
        want = spec(v)
        ok = got == want and float(got) == v
        if ok and is_normal(v):
            if want != policy_1156(v):
                policy_diffs += 1
                if v in pow2_exc:
                    exc_seen.add(v)
                else:
                    ok = False
                    print('FAIL: spec differs from #1156 policy off the '
                          'pinned set: %r spec %s policy %s'
                          % (v, want, policy_1156(v)))
            elif v in pow2_exc:
                ok = False
                print('FAIL: pinned exception %r agrees with #1156 policy' % v)
        if not ok:
            tot[1] += 1
            fails += 1
            if fails <= 20:
                print('FAIL: %s %r (bits %016x): got %r want %r'
                      % (family, v, bits_of(v), got, want))

    for family in sorted(per):
        print('  %-8s %8d values, %d wrong' % (family, per[family][0],
                                              per[family][1]))
    print('  total    %8d values, %d wrong; %d of the %d pinned power-of-two '
          'exceptions exercised' % (len(cases), fails, len(exc_seen),
                                    len(pow2_exc)))
    if len(exc_seen) != len(pow2_exc):
        print('FAIL: not every pinned exception was exercised')
        return 1
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
