/* ==========================================================================
 * FixedPointFmt.h — decimal formatting for the CSV (#250) and JSON (#1550)
 * streaming hot paths
 *
 * Replaces snprintf("%.*f", p, v) for the value column. That call is the
 * measured bottleneck on the path every NQ1 ships with: at 5 channels, CSV to
 * SD, 6 kHz, NOCAP, precision 0 (which already takes an integer fast path)
 * streams every sample at ~500 KB/s while precision 4 -- the NQ1 default --
 * drops 42% and achieves only ~300 KB/s. NQ3's default of 6 drops 54%.
 * Bandwidth is excluded as the cause: the fast arm pushes the MOST bytes per
 * second, and bytes/sample rises only ~17% across the range while loss goes
 * 0% -> 54%. Full method and figures on issue #250.
 *
 * Header-only and dependency-free ON PURPOSE. The correctness bar here is
 * byte-identity with a CORRECTLY ROUNDED snprintf (glibc's, which is also what
 * a PC prints), which is only credible if it can be checked exhaustively on a
 * host; keeping this out of csv_encoder.c (which pulls in the board config, ADC
 * and FreeRTOS) lets tests/host include it directly with no stubs. See
 * tests/host/test_fixedpointfmt.c.
 *
 * ONE KNOWN DIFFERENCE FROM THE DEVICE'S OWN snprintf (#1748). XC32's snprintf
 * is not correctly rounded: at an EXACT tie it rounds toward zero (0.46875 at
 * precision 4 gives "0.4687"; its own %.17g prints 0.75 as
 * 0.74999999999999996). At an exact tie both candidates are equally far from
 * the true value, so neither digit is wrong; this formatter takes
 * half-to-even, because it is the IEEE 754 default, it is what a PC prints,
 * it has no bias toward zero, and it needs no special case. Exact ties are
 * formatted here, so the wire differs from XC32's snprintf by one step in the
 * last digit on exactly those values. Uncalibrated NQ1, of 4096 codes: 8 at
 * precision 4, 256 at 9 and 512 at 10 on a 5 V full scale; 16 / 512 /
 * 1024 on 10 V; 64 / 0 / 0 on 24 V. Rarely on a calibrated board. Every
 * other value matched XC32's snprintf across 285,871 on-target comparisons
 * (NQ1 and NQ3 ranges, uncalibrated and calibrated, precision 1-10).
 *
 * SCOPE: this is NOT a general printf replacement. It handles finite values at
 * a precision the caller has already validated; the caller keeps snprintf for
 * everything else (see FIXEDFMT_MAX_PRECISION and fixedfmt_can_format).
 * ========================================================================== */
#ifndef FIXEDPOINTFMT_H
#define FIXEDPOINTFMT_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <math.h>
#include <float.h>
#include <string.h>

/* Highest precision this formatter is allowed to handle.
 *
 * Not an arbitrary cap. The scaled intermediate is v * 10^p, and the rounding
 * must land on the same decimal digit snprintf would choose from the double's
 * exact binary value. The higher p goes, the closer that multiply runs to the
 * ~15-17 significant decimal digits a double actually carries, and the more
 * likely scale-then-round disagrees with a correctly-rounded conversion.
 *
 * The value here is set from the exhaustive host differential in
 * tests/host/test_fixedpointfmt.c -- raise it only if that test still passes.
 * 10 is the highest precision the setter accepts, so nothing a user can
 * choose falls back to snprintf for precision alone (#1748: at 10 the
 * fallback was the #250 slow path, under a cap that did not allow for it).
 * The shipped defaults are NQ1 4, NQ3 6, NQ2 7. */
#define FIXEDFMT_MAX_PRECISION 10u

/* Largest magnitude accepted. Beyond this the scaled value risks exceeding
 * the uint64 intermediate at high precision, and the integer part stops being
 * exactly representable anyway. Real channel voltages are single/double digit;
 * this is a guard, not a working range. */
#define FIXEDFMT_MAX_ABS 1.0e9

/**
 * @brief True if fixedfmt_to_str can be trusted for this value/precision.
 *
 * The caller MUST consult this and fall back to snprintf when it returns
 * false. NaN and infinity are rejected here rather than mishandled: printf
 * spells them "nan"/"inf" and reproducing that is not this function's job.
 */
/* Deliberately sized BY THE INITIALIZER (empty brackets), not by the macro.
 * With an explicit [FIXEDFMT_MAX_PRECISION + 1] the array would be padded with
 * zeros to whatever the macro says and sizeof would agree with it by
 * construction -- so the assertion below could never fail, which is worse than
 * no assertion. Letting the initializer set the size is what makes the count
 * check real. (Verified by mutation: raising the ceiling without adding an
 * entry must break the build.) */
static const uint64_t kFixedFmtPow10[] = {
    1ull, 10ull, 100ull, 1000ull, 10000ull, 100000ull,
    1000000ull, 10000000ull, 100000000ull, 1000000000ull, 10000000000ull
};

/* Raising FIXEDFMT_MAX_PRECISION without extending the table above would
 * zero-fill the new entries, and a zero would flow straight into `scale` and
 * into `divisor` -- a division by zero reached only at the new precision, with
 * nothing at the edit site to say so. Make that impossible at build time
 * rather than discoverable at runtime. */
_Static_assert(sizeof(kFixedFmtPow10) / sizeof(kFixedFmtPow10[0])
                   == (size_t)FIXEDFMT_MAX_PRECISION + 1u,
               "kFixedFmtPow10 must have exactly FIXEDFMT_MAX_PRECISION + 1 "
               "entries -- extend the initializer when raising the ceiling");
_Static_assert(FIXEDFMT_MAX_PRECISION >= 1u,
               "precision 0 is the caller's integer fast path; the table and "
               "the divisor index (precision - 1) assume at least 1");

/* #1748: largest odd significand m for which m * 5^p < 2^53, i.e.
 * floor(2^53 / 5^p). Indexed by precision, sized by the initializer like
 * kFixedFmtPow10 and pinned against it below; tests/host checks each entry. */
static const uint64_t kFixedFmtExactOddMax[] = {
    9007199254740992ull, 1801439850948198ull, 360287970189639ull,
    72057594037927ull, 14411518807585ull, 2882303761517ull,
    576460752303ull, 115292150460ull, 23058430092ull, 4611686018ull,
    922337203ull
};
_Static_assert(sizeof(kFixedFmtExactOddMax) == sizeof(kFixedFmtPow10),
               "kFixedFmtExactOddMax needs one entry per kFixedFmtPow10 entry");

/**
 * @brief True if v * 10^precision is EXACT in double arithmetic (#1748).
 *
 * v = m * 2^e with m odd, so v * 10^p = (m * 5^p) * 2^(e + p): exact when
 * m * 5^p fits the 53-bit significand. Then the rounded product IS the true
 * scaled value, and an exact tie in it is a true tie, which nearbyint rounds
 * half-to-even exactly as a correctly rounded printf does. No division: one
 * count of trailing zero bits and one compare against a table.
 */
static inline bool fixedfmt_product_is_exact(double v, unsigned precision) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    uint64_t m = bits & ((1ull << 52) - 1u);
    if (((bits >> 52) & 0x7FFu) != 0u) {
        m |= (1ull << 52);              /* normal: implicit leading 1 */
    }
    if (m == 0u) {
        return true;                    /* +/-0 */
    }
    m >>= __builtin_ctzll(m);           /* odd part of the significand */
    return m <= kFixedFmtExactOddMax[precision];
}

static inline bool fixedfmt_can_format(double v, unsigned precision) {
    if (precision == 0u || precision > FIXEDFMT_MAX_PRECISION) {
        return false;
    }
    if (!isfinite(v)) {
        return false;
    }
    if (!(fabs(v) < FIXEDFMT_MAX_ABS)) {
        return false;
    }

    /* Reject values this method cannot DECIDE, and let the caller's snprintf
     * settle them.
     *
     * The fast path rounds `v * 10^p`, but that product is ITSELF a rounded
     * double carrying up to half an ULP of error. A true value sitting just
     * below a tie can be lifted exactly ONTO one -- 0.28359374999999998 at
     * p=7 becomes ...37.5 -- and then no tie rule recovers the right answer:
     * printf rounds the true value down, any rounding of the product goes up.
     * Capping FIXEDFMT_MAX_PRECISION does not help; measured against snprintf
     * this bites at EVERY precision from 1 upward, just more often as p grows.
     *
     * So the envelope is defined by decidability, not by precision alone. If
     * the product's fractional part lies within a few ULP of 0.5, the true
     * value's side of that boundary is unknowable from the product and we
     * defer -- unless the product is EXACT (#1748), in which case there is no
     * rounding error to be unsure about and an exact tie is a true tie.
     * Anything further from 0.5 is provably on the side the product shows.
     *
     * That exception matters on an UNCALIBRATED NQ1, whose values are exact
     * dyadics (k * 5 / 4096) and land on true ties often: deferring them sent
     * 16/4096 values to snprintf at precision 4, 512/4096 at 9 and 1024/4096
     * at 10 (measured on target, #1748), at about 13x the fast path's cost
     * per value. Taking them here is also where the output departs from
     * XC32's snprintf, by design -- see the header note. */
    /* Same signed-then-magnitude form as fixedfmt_to_str below, deliberately:
     * if these two computed the scaled value differently, can_format could
     * accept a value that to_str then renders from a different number. One
     * expression, one answer. */
    const double scaled = fabs(v * (double)kFixedFmtPow10[precision]);
    if (!isfinite(scaled)) {
        return false;
    }
    double ipart;
    const double frac = modf(scaled, &ipart);

    /* Margin sizing, stated honestly.
     *
     * Detecting an EXACT tie (margin 0) is what the evidence shows to be
     * load-bearing: across ~4.96M host comparisons -- uncalibrated NQ1, three
     * calibrated NQ1 gain/offset pairs, and the full 18-bit NQ3 range --
     * `margin = 0.0` produces zero mismatches, and that is the mutation the
     * test actually proves. The theory agrees: k+0.5 is exactly representable
     * below 2^52, so round-to-nearest maps a near-tie product ONTO k+0.5
     * (deferred) or leaves it strictly on the side printf would choose.
     *
     * The few ULP of headroom is therefore NOT claimed as proven-necessary.
     * It is deliberate insurance for the gap between oracle and target: the
     * differential test compares against the HOST's snprintf (glibc), while
     * the device links XC32's musl on a MIPS FPU. Byte-identity is proven
     * against glibc; a hair of margin covers a boundary that a different libm
     * or different codegen might place a hair differently. It defers ~0.004%
     * of additional values, which costs nothing measurable. */
    const double margin = scaled * (DBL_EPSILON * 4.0) + DBL_MIN;
    if (fabs(frac - 0.5) > margin) {
        return true;
    }
    return fixedfmt_product_is_exact(v, precision);   /* #1748 */
}

/**
 * @brief Formats @p v with exactly @p precision decimals, like "%.*f".
 *
 * Writes without a NUL terminator (the encoders append their own separators)
 * and returns the new write pointer, or NULL if @p rem is too small -- the same
 * contract as uint32_to_str/int_to_str in IntFmt.h.
 *
 * Rounding is half-to-EVEN on the scaled value (nearbyint under the default
 * FE_TONEAREST), which is what a correctly rounded printf does (XC32's does
 * not, at exact ties -- see the header note). Exact ties are the only place the
 * two rounding rules can differ, and the ADC generates them routinely because
 * its conversion divides by a power of two -- so this is not a corner case,
 * it is ordinary traffic. See the note at the nearbyint() call.
 *
 * @pre fixedfmt_can_format(v, precision) is true.
 */
static inline char* fixedfmt_to_str(double v, unsigned precision,
                                    char* buf, size_t rem) {
    if (buf == NULL || precision == 0u || precision > FIXEDFMT_MAX_PRECISION) {
        return NULL;
    }

    /* Sign is taken from the value, not from the rounded result: -0.0004 at
     * precision 3 must print "-0.000", exactly as printf does. Rounding first
     * and testing the integer would lose that minus. */
    const bool neg = signbit(v);
    const uint64_t scale = kFixedFmtPow10[precision];

    /* nearbyint(), NOT round(). This is the whole correctness hinge.
     *
     * round() is half-AWAY-FROM-ZERO. printf("%.*f") is correctly rounded in
     * the current FP rounding mode, which is FE_TONEAREST by default, i.e.
     * half-to-EVEN. They agree everywhere except on an exact tie -- and the
     * ADC produces ties constantly, because MC12b_ConvertToVoltage divides by
     * the module Resolution (4096 on NQ1, MC12bADC.c:257), making every
     * converted voltage a DYADIC rational that can land exactly halfway.
     *
     * Concretely, with round(): raw code 128 at the shipped NQ1 default
     * precision 4 is 0.15625, which printed as "0.1563" where snprintf gives
     * "0.1562" -- one wrong digit, silently, on ~8 of every 4096 codes.
     * nearbyint() under FE_TONEAREST reproduces printf exactly.
     *
     * Found by adversarial audit on PR #819; the differential test missed it
     * because it swept scales over 4095 (adcMax) instead of 4096
     * (Resolution), and 1/4095 is not dyadic so it never generated a tie. The
     * test now uses the firmware's own divisor and carries explicit dyadic
     * tie cases of both parities. */
    /* Round the SIGNED product, then take the magnitude -- not the reverse.
     * Under the default FE_TONEAREST the two are identical, because ties-to-
     * even is symmetric about zero. They diverge under a DIRECTED mode
     * (FE_UPWARD/FE_DOWNWARD/FE_TOWARDZERO), where rounding a magnitude and
     * then negating rounds the wrong way: nearbyint(-1.5) is -1 under
     * FE_UPWARD, while -nearbyint(1.5) is -2. printf follows the mode too, so
     * rounding the signed value is what keeps byte-identity true under ANY
     * mode rather than only the default. Nothing in this firmware calls
     * fesetround today -- this costs nothing and removes the assumption. */
    const double scaledF = fabs(nearbyint(v * (double)scale));
    if (!(scaledF >= 0.0) || scaledF > 1.8e19) {   /* NaN-safe bound check */
        return NULL;
    }
    const uint64_t scaled = (uint64_t)scaledF;

    const uint64_t whole = scaled / scale;
    const uint64_t frac = scaled % scale;

    /* Both parts are rendered with 32-BIT division below. That is a real
     * saving on this target: MIPS32 has no 64-bit divide instruction, so every
     * `/ 10ull` compiles to a call into the __udivdi3 software routine, and
     * this runs once per value per channel per sample.
     *
     * The narrowing is only sound while both parts fit in 32 bits.
     * fixedfmt_can_format() bounds |v| < FIXEDFMT_MAX_ABS (1e9), which bounds
     * `whole`. The fraction is below `scale`, which is at most 1e9 up to
     * precision 9; at precision 10 it is split below before narrowing (#1748).
     * `whole` DOES get a check: this function is reachable directly, and
     * an unchecked cast would turn a precondition violation into a silently
     * truncated number instead of a clean failure. Failing closed sends the
     * caller to snprintf, which is exactly the fallback contract. */
    if (whole > 0xFFFFFFFFull) {
        return NULL;
    }

    /* Render the integer part into a scratch buffer first so the required
     * width is known before anything is written -- a partial write into the
     * caller's buffer would corrupt the row rather than cleanly failing.
     * 20 bytes is retained deliberately: it outlives any future widening of
     * the bound above, and a 10-digit uint32 cannot overrun it. */
    char digits[20];
    int wlen = 0;
    uint32_t w = (uint32_t)whole;
    if (w == 0u) {
        digits[wlen++] = '0';
    } else {
        while (w > 0u) {
            digits[wlen++] = (char)('0' + (int)(w % 10u));
            w /= 10u;
        }
    }

    const size_t need = (size_t)(neg ? 1 : 0) + (size_t)wlen + 1u
                      + (size_t)precision;
    if (need > rem) {
        return NULL;
    }

    if (neg) {
        *buf++ = '-';
    }
    while (wlen > 0) {
        *buf++ = digits[--wlen];
    }
    *buf++ = '.';

    /* Fractional digits, most significant first, zero-padded to `precision`
     * -- emitted by repeated division so a leading-zero fraction such as
     * 0.0004 keeps its zeros instead of printing as "4". */
    /* At precision 10 the fraction can reach 10^10, past 32 bits (#1748: the
     * plain narrowing printed -2.5 as "-2.0705032704"). Split off its last
     * digit with one 64-bit division, at precision 10 only, and render the
     * leading nine through the 32-bit loop as before. Precisions 1 to 9 take
     * exactly the old path. */
    uint64_t fr = frac;
    unsigned head = precision;
    int last = -1;
    if (precision > 9u) {
        last = (int)(fr % 10ull);
        fr /= 10ull;
        head = precision - 1u;
    }
    uint32_t f32 = (uint32_t)fr;
    /* kFixedFmtPow10[head - 1] rather than `scale / 10`: head >= 1 since
     * precision >= 1, so the index is in range, and it removes one more
     * 64-bit division from the hot path. */
    uint32_t divisor = (uint32_t)kFixedFmtPow10[head - 1u];
    for (unsigned i = 0u; i < head; i++) {
        *buf++ = (char)('0' + (int)((f32 / divisor) % 10u));
        divisor /= 10u;
    }
    if (last >= 0) {
        *buf++ = (char)('0' + last);
    }

    return buf;
}

#endif /* FIXEDPOINTFMT_H */
