/*
 * DoubleFmtRyu.c -- the one compilation unit that builds the vendored Ryu
 * shortest-round-trip printer (third_party/ryu, Boost Software License 1.0)
 * for Util/DoubleFmt.h (#1375), and DoubleFmt.h's layout of Ryu's digits,
 * which is here rather than inline so the image carries one copy of it.
 *
 * WHY A WRAPPER rather than adding third_party/ryu/ryu/d2s.c to the project
 * directly: the two settings below are part of what was measured and tested,
 * and a wrapper keeps them in source next to the reason, instead of in
 * per-file MPLAB properties that a project regeneration can drop. The
 * vendored files are unmodified (docs/BUILD_AND_TOOLCHAIN.md, vendored list).
 *
 * - RYU_OPTIMIZE_SIZE: Ryu's small tables (~1 KB of tables, ~9.5 KB total
 *   with this compiler) instead of the full ones (~19 KB total). The output is
 *   identical; the small tables compute the same 128-bit powers on the fly.
 *   d2s_full_table.h is deliberately NOT vendored, so building without this
 *   define fails to compile rather than silently costing ~9 KB.
 * - NDEBUG: Ryu's asserts check its own internal invariants; upstream ships
 *   with them compiled out. They would add their message strings and an
 *   abort path to the image for nothing a test here can reach.
 */
#ifndef RYU_OPTIMIZE_SIZE
#define RYU_OPTIMIZE_SIZE 1
#endif
#ifndef NDEBUG
#define NDEBUG 1
#endif

#include "ryu/d2s.c"

/* Both declarations of d2s_buffered_n in one unit: if DoubleFmt.h's copy ever
 * stops matching ryu/ryu.h's, this file fails to compile ("conflicting
 * types"), in the firmware build and in the host tests alike. */
#include "ryu/ryu.h"
#include "DoubleFmt.h"

/* See DoubleFmt.h, THE WIRE POLICY, for what this lays out and why. */
size_t daqifi_double_fmt_layout(double v, char *out)
{
    char ryu[DAQIFI_DOUBLE_FMT_RYU_BUFFER];
    char digits[DAQIFI_DOUBLE_FMT_MAX_DIGITS];
    int n = d2s_buffered_n(v, ryu);
    int i = 0, nd = 0, x = 0, width, j;
    bool neg = false, xneg = false;
    char *p = out;

    if (n <= 0 || n > (int) sizeof ryu) {
        return 0;
    }
    if (ryu[i] == '-') {
        neg = true;
        i++;
    }
    /* Mantissa: one digit, then optionally '.' and more. Ryu writes no
     * trailing zeros, so these are exactly the significant digits. */
    for (; i < n && ryu[i] != 'E'; i++) {
        if (ryu[i] == '.' && nd == 1) {
            continue;
        }
        if (ryu[i] < '0' || ryu[i] > '9' || nd == (int) sizeof digits) {
            return 0;
        }
        digits[nd++] = ryu[i];
    }
    if (nd == 0 || i >= n - 1) {        /* no digits, or no exponent digits */
        return 0;
    }
    i++;                                /* past 'E' */
    if (ryu[i] == '-') {
        xneg = true;
        i++;
    }
    for (; i < n; i++) {
        if (ryu[i] < '0' || ryu[i] > '9' || x > 999) {
            return 0;
        }
        x = x * 10 + (ryu[i] - '0');
    }
    if (xneg) {
        x = -x;
    }

    /* C's %g: exponent style if x < -4 or x >= P, else fixed, then trailing
     * zeros (and a bare '.') removed. P = max(15, k): see THE WIRE POLICY. */
    width = nd < DAQIFI_DOUBLE_FMT_MIN_DIGITS ? DAQIFI_DOUBLE_FMT_MIN_DIGITS : nd;
    if (neg) {
        *p++ = '-';
    }
    if (x < -4 || x >= width) {
        int ax = x < 0 ? -x : x;

        *p++ = digits[0];
        if (nd > 1) {
            *p++ = '.';
            memcpy(p, digits + 1, (size_t) (nd - 1));
            p += nd - 1;
        }
        *p++ = 'e';
        *p++ = x < 0 ? '-' : '+';
        if (ax >= 100) {
            *p++ = (char) ('0' + ax / 100);
        }
        *p++ = (char) ('0' + (ax / 10) % 10);      /* %e: at least 2 digits */
        *p++ = (char) ('0' + ax % 10);
    } else if (x >= 0) {
        /* x < width <= 17: the integer part is x+1 digits, padded with zeros
         * past the significant ones (1e14 -> "100000000000000"). */
        for (j = 0; j <= x; j++) {
            *p++ = j < nd ? digits[j] : '0';
        }
        if (nd > x + 1) {
            *p++ = '.';
            memcpy(p, digits + x + 1, (size_t) (nd - x - 1));
            p += nd - x - 1;
        }
    } else {
        /* -4 <= x <= -1: "0." then -x-1 zeros, then the digits. */
        *p++ = '0';
        *p++ = '.';
        for (j = 0; j < -x - 1; j++) {
            *p++ = '0';
        }
        memcpy(p, digits, (size_t) nd);
        p += nd;
    }
    *p = '\0';
    return (size_t) (p - out);
}
