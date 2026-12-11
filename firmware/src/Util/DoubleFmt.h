/*
 * DoubleFmt.h — shortest decimal rendering of a double that reads back
 * EXACTLY, for libscpi's SCPIDEFINE_doubleToStr (#1156) and for the
 * calibration numbers in CONF:CAP:JSON? (CapJsonDouble, #1364). Through
 * SCPI_ResultDouble it is also the text of every double-valued SCPI reply:
 * CONF:ADC:CHANCALM?/CHANCALB? and the DIO:MEAS frequency, period, pulse
 * width and duty replies.
 *
 * THE FIRST DEFECT (#1156). libscpi formatted every double with "%.15lg". A
 * double carries up to 17 significant digits, so a coefficient needing 16 or
 * 17 could not be read back: `CONFigure:ADC:CHANCALM?` answered a ROUNDED
 * value, the error queue stayed clean, and nothing said so — which makes any
 * read-modify-write of calibration silently lossy. A client verifying its own
 * restore compares rounded against rounded, so that check cannot fail.
 *
 * WHY NOT JUST "%.17lg". It would make every ordinary value ugly — 0.1 would
 * answer 0.10000000000000001. The policy is the shortest text that reads back
 * exactly, but never fewer than 15 significant digits' worth of layout, so
 * output stays BYTE-IDENTICAL to the old "%.15lg" wherever 15 digits already
 * sufficed (see THE WIRE POLICY below).
 *
 * THE SECOND DEFECT (#1375): THE DEVICE'S `%g` IS WRONG AT 16-17 DIGITS. The
 * firmware links XC32's musl (`pic32mx/lib/fpu64/libc-musl.a`), and its `%g`
 * writes a wrong last digit for most values needing 16 or 17 digits, and
 * sometimes text that is not a number at all ('0' - 1 = '/', so 0.09 came out
 * "0.09/99999999999999", #1364). Measured by running that exact library in
 * the MPLAB simulator on 319 values: `%.16g` wrong for 97 normal values plus 6
 * malformed, `%.17g` wrong for 236 plus 16 malformed, and even `%.15g` wrong
 * for DBL_MAX ("9.99999999999999e+309") and e. 319 of 319 board read-backs
 * matched the simulator. The same library's `strtod` was correct for every
 * normal value, so the stored coefficient was right and only its TEXT was
 * wrong. Microchip's library reference (DS-50003209C, §6.19) promises no
 * correctly rounded conversion, so there was no vendor path to switch to.
 *
 * So the digits no longer come from `%g`. They come from Ryu (Ulf Adams,
 * PLDI 2018), vendored unmodified in third_party/ryu and built by
 * Util/DoubleFmtRyu.c. Ryu computes the shortest decimal that reads back as
 * exactly `v` (and of those, the one nearest `v`), using integer arithmetic
 * only, so neither the libc nor the FPU mode (XC32's startup code sets FCSR
 * FS=1, flush-to-zero) is involved. This file only lays those digits out the
 * way `%g` would, which is ordinary string handling that the host tests check
 * against Python's correctly rounded formatting over more than a million
 * values.
 *
 * THE WIRE POLICY, and where it differs from the old one. Let d be Ryu's shortest
 * digits for `v`, k their count and x the decimal exponent of the first digit.
 * The text is `d` laid out as C's "%.Pg" would lay out a P-digit number, with
 * P = max(15, k), trailing zeros removed as %g removes them. The old policy
 * (#1156) was "the narrowest P in 15..17 whose correctly rounded %.Pg reads
 * back exactly". The two agree everywhere except one family:
 *   - k <= 15: d is within half an ulp of v, and half an ulp (~1.1e-16
 *     relative) is far below half a step of the 15-digit grid (>= 5e-16
 *     relative), so the correctly rounded 15-digit value IS d, zero-padded.
 *     Both give P = 15 and the same text.
 *   - k = 17: correctly rounded 17-digit text always reads back, and Ryu picks
 *     the nearest 17-digit decimal that reads back, so both give it.
 *   - k = 16: the same argument holds unless the nearest 16-digit decimal lies
 *     OUTSIDE the round-trip interval while Ryu's (a farther one) lies inside.
 *     That needs a lopsided interval, which only exact powers of two have.
 *     Exhaustively: 46 of the 2046 positive normal powers of two (92 with
 *     sign), spread from 2^-1017 to 2^976 and including ordinary magnitudes
 *     (2^-24 = 5.9604644775390625e-08 is one), where the old policy fell
 *     through to 17 digits and this gives Ryu's 16 ("5.960464477539063e-08").
 *     Here the two policies give DIFFERENT text, so "equals the old policy"
 *     is NOT true for these 92 values. Both texts read back exactly; this one
 *     is shorter. On the device's own strtod both the 16-digit and the old
 *     17-digit text of all 92 were written through CHANCALB and read back
 *     bit-exact (NQ1, 2026-12-11). tests/host pins the set, member by member.
 *   - Subnormals: the k <= 15 argument needs a full 53-bit significand, which
 *     a subnormal does not have, so the old policy would print 15 digits
 *     where Ryu prints fewer (5e-324, not 4.94065645841247e-324). See
 *     DELIBERATE EXCEPTIONS.
 *
 * DELIBERATE EXCEPTIONS:
 *   - -0 renders as "0", which is what the device has always answered (musl's
 *     `%g` drops the sign of zero). Calibration uses v*M + B, where -0 and 0
 *     are the same; a "-0" would be a wire change with no numeric effect.
 *   - Subnormals now render as their shortest exact digits ("5e-324"; the
 *     device used to answer "0"). The device's `strtod`
 *     flushes subnormal INPUT to 0 (FS=1), so a client cannot store one
 *     through a setter, and arithmetic under FS=1 does not produce them. Out
 *     of scope for #1375; recorded there.
 *   - Zero and the sign test go by the bits, not by `v == 0.0`: under FS=1 a
 *     subnormal compares equal to zero on the device and not on the host, and
 *     this file must give one answer on both.
 *
 * ⚠ IT NEVER EMITS A TRUNCATED NUMERAL. A numeral cut off by a short buffer
 * is a CORRUPT value, strictly worse than a rounded one — 1.2345e+10 truncated
 * to "1.2345e+1" is wrong by a factor of 10^9. If the rendering does not fit,
 * the empty string and 0 are returned. Before #1375 a narrower, INEXACT width
 * could be returned instead when the exact one did not fit; that is gone,
 * because inexact text is the defect this file exists to prevent. It is only
 * reachable through `SCPI_NumberToStr`, which has no caller in
 * `firmware/src`: SCPI_ResultDouble's buffer is 32 bytes, CapJsonDouble's is
 * at least CAPJSON_DOUBLE_MIN, and the widest rendering is 24 characters.
 *
 * ⛔ AND A RENDERING THAT IS NOT A NUMBER IS NEVER RETURNED FOR A FINITE VALUE
 * (#1364). Finite values no longer pass through `%g` at all, and every text
 * this file builds matches `daqifi_double_text_is_number` (the JSON number
 * grammar). The host tests assert both: a finite value never reaches the
 * snprintf seam, and every output parses as a number in full.
 *
 * Non-finite values still render through snprintf, unchanged ("inf", "nan"):
 * they are the SCPI layer's concern (#1149), and CapJsonDouble maps them to
 * null before calling here.
 *
 * Header-only apart from Util/DoubleFmtRyu.c (Ryu plus the layout below),
 * for the same reason as FixedPointFmt.h and SampleEmit.h beside it: the
 * behaviour can be checked exhaustively on a host with no stubs, provided the
 * host build links that one unit. It is
 * reached from the vendored libscpi config.h by an include RELATIVE TO THAT
 * FILE -- the project-rooted `"Util/DoubleFmt.h"` form resolves for the
 * firmware build but NOT for the host tests, which compile libscpi with only
 * their own stub directories on the include path. That is also why Ryu's
 * prototype is declared below rather than included.
 */
#ifndef DAQIFI_UTIL_DOUBLEFMT_H
#define DAQIFI_UTIL_DOUBLEFMT_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 15 is what libscpi used and the layout floor (THE WIRE POLICY above); 17 is
 * the most a double can ever need (DBL_DECIMAL_DIG), and the most Ryu emits. */
#define DAQIFI_DOUBLE_FMT_MIN_DIGITS 15
#define DAQIFI_DOUBLE_FMT_MAX_DIGITS 17

/* "-d.<16 digits>e-308" = 24 chars + NUL. libscpi's SCPI_ResultDouble gives
 * this a 32-byte buffer, so the widest rendering always fits there. */
#define DAQIFI_DOUBLE_FMT_MIN_BUFFER 25

/* Ryu's own output, "-d.<16 digits>E-324" at the widest: 24 chars, no NUL. */
#define DAQIFI_DOUBLE_FMT_RYU_BUFFER 25

/* The conversion used for NON-FINITE values only. A seam for the host tests:
 * test_1364 substitutes a counting fake to prove a finite value never reaches
 * it. The firmware never defines it. */
#ifndef DAQIFI_DOUBLE_FMT_SNPRINTF
#define DAQIFI_DOUBLE_FMT_SNPRINTF snprintf
#endif

/* Ryu (third_party/ryu/ryu/ryu.h): the shortest round-trip decimal of `f`,
 * written as [-]d[.ddd]E[-]x without a NUL; returns its length. Declared here
 * rather than included, so this header needs no extra include path (see the
 * last paragraph above). Util/DoubleFmtRyu.c includes both declarations, so a
 * mismatch fails to compile. */
int d2s_buffered_n(double f, char *result);

/**
 * Is `s` a plain decimal number, the whole string and nothing else?
 *
 * The grammar is JSON's (RFC 8259 section 6):
 * `-? (0 | [1-9][0-9]*) (\.[0-9]+)? ([eE][+-]?[0-9]+)?`. Every finite value
 * a correct `%g` writes matches it. So does every value a SCPI client can
 * parse. "inf", "nan", "0x1p3", " 1" and "0.09/9" do not.
 */
static inline bool daqifi_double_text_is_number(const char *s)
{
    if (s == NULL) {
        return false;
    }
    if (*s == '-') {
        s++;
    }
    if (*s == '0') {
        s++;
    } else if (*s >= '1' && *s <= '9') {
        while (*s >= '0' && *s <= '9') {
            s++;
        }
    } else {
        return false;
    }
    if (*s == '.') {
        s++;
        if (!(*s >= '0' && *s <= '9')) {
            return false;
        }
        while (*s >= '0' && *s <= '9') {
            s++;
        }
    }
    if (*s == 'e' || *s == 'E') {
        s++;
        if (*s == '+' || *s == '-') {
            s++;
        }
        if (!(*s >= '0' && *s <= '9')) {
            return false;
        }
        while (*s >= '0' && *s <= '9') {
            s++;
        }
    }
    return *s == '\0';
}

/**
 * Lay out a finite, nonzero `v` as THE WIRE POLICY above describes, into
 * `out` (at least DAQIFI_DOUBLE_FMT_MIN_BUFFER bytes). Returns the length
 * written (NUL-terminated, the NUL not counted), or 0 if Ryu's output was not
 * the shape expected. Defined in Util/DoubleFmtRyu.c, not inline here: at -O3
 * an inline copy landed in each caller (~1.1 KB each, two callers).
 */
size_t daqifi_double_fmt_layout(double v, char *out);

/**
 * Render `v` into `s` as the shortest text that reads back as exactly `v`,
 * laid out as THE WIRE POLICY above describes, if it fits in `len`.
 *
 * For a finite `v`, the result is always a plain decimal number
 * (`daqifi_double_text_is_number`) or the empty string. It is never
 * truncated, and never text a conversion mangled (#1364).
 *
 * @return strlen of what was written (0 if nothing could be).
 */
static inline size_t daqifi_double_to_str(double v, char *s, size_t len)
{
    char text[DAQIFI_DOUBLE_FMT_MIN_BUFFER];
    uint64_t bits;
    size_t n;

    if (s == NULL || len == 0) {
        return 0;
    }
    s[0] = '\0';

    if (!isfinite(v)) {
        /* "inf" and "nan" are not numbers by the grammar above. Rendered
         * exactly as "%.15lg" rendered them before #1156. The SCPI layer's
         * non-finite handling is #1149's, not this file's. */
        char probe[DAQIFI_DOUBLE_FMT_MIN_BUFFER + 8];
        int pn = DAQIFI_DOUBLE_FMT_SNPRINTF(probe, sizeof probe, "%.*lg",
                                            DAQIFI_DOUBLE_FMT_MIN_DIGITS, v);

        if (pn < 0 || (size_t) pn >= sizeof probe || (size_t) pn >= len) {
            return 0;
        }
        memcpy(s, probe, (size_t) pn + 1u);
        return (size_t) pn;
    }

    memcpy(&bits, &v, sizeof bits);
    if ((bits << 1) == 0u) {
        /* +0 and -0 both answer "0": see DELIBERATE EXCEPTIONS. */
        memcpy(text, "0", 2);
        n = 1;
    } else {
        n = daqifi_double_fmt_layout(v, text);
        if (n == 0) {
            return 0;
        }
    }

    if (n >= len) {
        return 0;                       /* never a truncated numeral */
    }
    memcpy(s, text, n + 1u);
    return n;
}

/**
 * Does `v` survive a text round trip through daqifi_double_to_str?
 *
 * Exists so a test can ASSERT which values this platform carries exactly
 * rather than assume all of them do. On a host every finite value does; on
 * the device a subnormal does not, because the device's strtod flushes it to
 * zero (see DELIBERATE EXCEPTIONS). Not used by the SCPI path.
 */
static inline bool daqifi_double_round_trips(double v)
{
    char buf[DAQIFI_DOUBLE_FMT_MIN_BUFFER + 8];

    if (daqifi_double_to_str(v, buf, sizeof buf) == 0) {
        return false;
    }
    return strtod(buf, NULL) == v;
}

#endif /* DAQIFI_UTIL_DOUBLEFMT_H */
