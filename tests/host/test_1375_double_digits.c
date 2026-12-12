/* ==========================================================================
 * test_1375_double_digits.c -- Util/DoubleFmt.h writes CORRECT digits
 *
 * #1375: CONF:ADC:CHANCALM?/CHANCALB? answered coefficients needing 16-17
 * digits 1-2 ULP off. The separating experiment (issue comment, 2026-12-11)
 * showed the device's PARSE was correct and its PRINT was not: XC32's musl
 * `%g` writes a wrong last digit for most values needing 16 or 17 digits.
 * DoubleFmt.h now takes its digits from the vendored Ryu printer instead.
 *
 * Two halves:
 *   - the TESTs below pin literal texts, computed independently (Python's
 *     repr / "%.17g", not this code), at the edges the coordinator listed:
 *     +-0, subnormals, +-DBL_MAX, DBL_MIN, values needing exactly 17 digits,
 *     the %g style boundaries, and the power-of-two family where the wire
 *     policy differs from #1156's;
 *   - `--stdin` turns this binary into a driver: one hex bit pattern per
 *     line in, one rendering per line out. check_1375_vs_python.py feeds it
 *     more than a million seeded values and compares every line with
 *     Python's correctly rounded formatting. It runs in this binary's
 *     Makefile recipe, so the two halves cannot be separated.
 *
 * This links Util/DoubleFmtRyu.c, the same unit the firmware builds, with
 * the same settings.
 * ========================================================================== */
#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_framework.h"
#include "DoubleFmt.h"

#define ASSERT_STR_EQ(got, want) do {                                       \
    const char *_g = (got), *_w = (want);                                   \
    g_asserts++;                                                            \
    if (strcmp(_g, _w) != 0) {                                              \
        g_current_failed++;                                                 \
        printf("    ASSERT FAILED [%s:%d]: got \"%s\" want \"%s\"\n",       \
               __func__, __LINE__, _g, _w);                                 \
    }                                                                       \
} while (0)

typedef struct {
    double v;
    const char *want;
} Known;

static void check_known(const Known *k, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        char buf[64];
        char *end = NULL;
        size_t len = daqifi_double_to_str(k[i].v, buf, sizeof buf);

        ASSERT_EQ((long long) len, (long long) strlen(k[i].want));
        ASSERT_STR_EQ(buf, k[i].want);
        ASSERT_TRUE(daqifi_double_text_is_number(buf));
        /* reads back exactly, all of it (-0 is the one documented exception:
         * "0" reads back as +0, which compares equal) */
        ASSERT_TRUE(strtod(buf, &end) == k[i].v && *end == '\0');
    }
}

TEST(the_issues_device_errors_now_render_correctly)
{
    /* Values the device rendered wrongly (simulator + board, 2026-12-11),
     * with the correct text. The device's text is in the comment. */
    static const Known k[] = {
        { 0.010000000000000002, "0.010000000000000002" }, /* dev "0.01"  */
        { 0.30000000000000004,  "0.30000000000000004" },  /* dev ...002  */
        { 2.718281828459045,    "2.718281828459045" },    /* dev ...04   */
        { 0.09,                 "0.09" },        /* dev %.17g "0.09/9.." */
        { 0.5,                  "0.5" },
    };
    check_known(k, sizeof k / sizeof k[0]);
}

TEST(the_range_ends_render_to_their_exact_shortest_text)
{
    /* The device answered DBL_MAX as "1.797693134862316e+308", ABOVE
     * DBL_MAX, which a correct parser reads as infinity; and DBL_MIN as
     * "2.2250738585071969e-308", ~2e-15 low. */
    static const Known k[] = {
        { DBL_MAX,  "1.7976931348623157e+308" },
        { -DBL_MAX, "-1.7976931348623157e+308" },
        { DBL_MIN,  "2.2250738585072014e-308" },
        { -DBL_MIN, "-2.2250738585072014e-308" },
    };
    check_known(k, sizeof k / sizeof k[0]);
}

TEST(zero_of_either_sign_answers_0)
{
    /* Coordinator ruling on #1375: keep "0" for -0, as the device always
     * answered. Decided by the BITS: a test of `v == 0.0` would also catch
     * a subnormal on the device, where FS=1 flushes the comparison. */
    static const Known k[] = {
        { 0.0,  "0" },
        { -0.0, "0" },
    };
    check_known(k, sizeof k / sizeof k[0]);
}

TEST(subnormals_render_as_their_shortest_exact_text)
{
    /* Out of scope for the device's parse (its strtod flushes these to 0),
     * but the printer is integer-only, so it must still be right, and it
     * must not mistake a subnormal for zero. */
    static const Known k[] = {
        { 5e-324,                  "5e-324" },
        { -5e-324,                 "-5e-324" },
        { 1e-310,                  "1e-310" },
        { 2.225073858507201e-308,  "2.225073858507201e-308" },
    };
    check_known(k, sizeof k / sizeof k[0]);
}

TEST(values_needing_exactly_17_digits)
{
    static const Known k[] = {
        { 1.0000000000000002,   "1.0000000000000002" },
        { 0.9999999999999999,   "0.9999999999999999" },   /* 16 */
        { 123456789.12345679,   "123456789.12345679" },
        { 0.1 + 0.7,            "0.7999999999999999" },   /* 16 */
        { 1.0 / 3.0,            "0.3333333333333333" },   /* 16 */
        { 2.0 / 3.0,            "0.6666666666666666" },   /* 16 */
        /* 15 significant digits, so P = 15 and x = 15 >= P: exponent form,
         * exactly as "%.15g" (which reads back) has always written it. */
        { 9007199254740990.0,   "9.00719925474099e+15" },
        { 4.35,                 "4.35" },
        { 4.3500000000000005,   "4.3500000000000005" },
    };
    check_known(k, sizeof k / sizeof k[0]);
}

TEST(the_g_style_boundaries_match_c)
{
    /* %g switches to exponent form when the decimal exponent x < -4 or
     * x >= P, with P = max(15, digits). Each side of each switch. */
    static const Known k[] = {
        { 1e-4,  "0.0001" },
        { 1e-5,  "1e-05" },
        { 1.5e-5, "1.5e-05" },
        { 1e14,  "100000000000000" },
        { 1e15,  "1e+15" },
        { 1e16,  "1e+16" },
        { 1234567890123456.0, "1234567890123456" },   /* x=15 < P=16 */
        { 12345678901234568.0, "12345678901234568" },  /* x=16 < P=17 */
        { 1e23,  "1e+23" },
        { 1e100, "1e+100" },
        { 1.5e-300, "1.5e-300" },
        { 123456.0, "123456" },
        { 0.25, "0.25" },
    };
    check_known(k, sizeof k / sizeof k[0]);
}

TEST(the_power_of_two_family_takes_the_shorter_exact_text)
{
    /* The one family where the wire policy differs from #1156's "narrowest
     * of 15..17 whose correctly rounded %g reads back" (DoubleFmt.h, THE
     * WIRE POLICY). The old policy's 17-digit text is in the comment; both
     * read back exactly. check_1375_vs_python.py pins all 46 exponents. */
    static const Known k[] = {
        { 0x1p-24,  "5.960464477539063e-08" },   /* old 5.9604644775390625e-08 */
        { 0x1p89,   "6.189700196426902e+26" },   /* old 6.1897001964269013e+26 */
        { -0x1p-24, "-5.960464477539063e-08" },
    };
    check_known(k, sizeof k / sizeof k[0]);
}

TEST(the_widest_rendering_fits_the_minimum_buffer_exactly)
{
    /* 24 characters + NUL = DAQIFI_DOUBLE_FMT_MIN_BUFFER: one byte less and
     * the answer must be empty, never truncated. */
    char buf[DAQIFI_DOUBLE_FMT_MIN_BUFFER];
    const double v = -2.2250738585072014e-308;      /* 24 chars */

    ASSERT_EQ((long long) daqifi_double_to_str(v, buf, sizeof buf), 24LL);
    ASSERT_STR_EQ(buf, "-2.2250738585072014e-308");
    ASSERT_EQ((long long) daqifi_double_to_str(v, buf, sizeof buf - 1), 0LL);
    ASSERT_STR_EQ(buf, "");
}

/* --stdin: "%016" PRIx64 bit patterns in, renderings out. A line that does
 * not parse ends the run with exit status 2, so the checker cannot mistake a
 * short read for agreement. */
static int drive_stdin(void)
{
    char line[64];
    char out[64];
    unsigned long long count = 0;

    while (fgets(line, sizeof line, stdin) != NULL) {
        char *end = NULL;
        uint64_t bits = strtoull(line, &end, 16);
        double v;

        if (end == line || (*end != '\n' && *end != '\0')) {
            fprintf(stderr, "bad input line %llu\n", count + 1);
            return 2;
        }
        memcpy(&v, &bits, sizeof v);
        daqifi_double_to_str(v, out, sizeof out);
        fputs(out, stdout);
        fputc('\n', stdout);
        count++;
    }
    fprintf(stderr, "rendered %llu\n", count);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--stdin") == 0) {
        return drive_stdin();
    }
    printf("Util/DoubleFmt.h -- #1375 correct digits (Ryu)\n");
    printf("==============================================\n");
    RUN(the_issues_device_errors_now_render_correctly);
    RUN(the_range_ends_render_to_their_exact_shortest_text);
    RUN(zero_of_either_sign_answers_0);
    RUN(subnormals_render_as_their_shortest_exact_text);
    RUN(values_needing_exactly_17_digits);
    RUN(the_g_style_boundaries_match_c);
    RUN(the_power_of_two_family_takes_the_shorter_exact_text);
    RUN(the_widest_rendering_fits_the_minimum_buffer_exactly);
    return TEST_SUMMARY();
}
