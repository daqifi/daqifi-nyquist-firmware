/* ==========================================================================
 * test_1364_double_text.c -- Util/DoubleFmt.h never returns mangled text
 *
 * #1364: CONF:CAP:JSON? rendered calibration coefficients with a fixed
 * "%.17g", and this toolchain's `%g` dropped a borrow in its digit
 * generation. Measured on an NQ1: 0.09 came out as "0.09/99999999999999"
 * ('/' is '0' - 1), and so did 0.13, 0.16 and 0.5. 0.11 came out as
 * "0.10999999999999999", which is well formed but a different double. The
 * fix routes CapJsonDouble through daqifi_double_to_str. That function's
 * round-trip check used `strtod(s, NULL) == v`, and that check ACCEPTED the
 * mangled text: strtod stops at the '/', and the prefix it read is exactly
 * 0.09.
 *
 * The host libc's `%g` is correct, so the defect cannot happen here
 * naturally. This test defines DAQIFI_DOUBLE_FMT_SNPRINTF (the header's seam)
 * to a conversion that writes, for chosen values and widths, EXACTLY what the
 * device wrote. Every other call goes to the real vsnprintf.
 *
 * #1375 changed the mechanism under these tests. The device's `%g` turned out
 * to be wrong for most values needing 16-17 digits, not only mangled, so a
 * finite value no longer goes through `%g` at all: its digits come from the
 * vendored Ryu printer. The seam is now reached by non-finite values only.
 * So each test below keeps its CONTROL (the pre-#1364 loop, through the same
 * fake, still emits the device's text) and now asserts that the finite path
 * never consults the conversion (`g_finite_calls == 0`), which is what makes
 * the device's mangling unreachable rather than merely filtered.
 *
 * The companion device test, in daqifi-python-test-suite, writes 0.09 and
 * parses CAP:JSON?. This file proves the DECISION. check_1364_capjson_wiring.py
 * (run in this binary's recipe) proves CapJsonDouble REACHES it.
 * ========================================================================== */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_framework.h"

/* ---- the fake conversion ------------------------------------------------ */

typedef struct {
    double v;
    int digits;
    const char *text;           /* what the conversion writes for (v, digits) */
} Mangle;

static const Mangle *g_mangles = NULL;
static size_t g_n_mangles = 0;
static int g_mangled_calls = 0;
static int g_finite_calls = 0;     /* "%.*lg" calls made for a finite value */

static int fake_snprintf(char *out, size_t len, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    if (strcmp(fmt, "%.*lg") == 0) {
        va_list cp;
        int digits;
        double v;
        size_t i;

        va_copy(cp, ap);
        digits = va_arg(cp, int);
        v = va_arg(cp, double);
        va_end(cp);
        if (isfinite(v)) {
            g_finite_calls++;
        }
        for (i = 0; i < g_n_mangles; i++) {
            if (g_mangles[i].digits == digits && g_mangles[i].v == v) {
                g_mangled_calls++;
                va_end(ap);
                return snprintf(out, len, "%s", g_mangles[i].text);
            }
        }
    }
    n = vsnprintf(out, len, fmt, ap);
    va_end(ap);
    return n;
}

#define DAQIFI_DOUBLE_FMT_SNPRINTF fake_snprintf
#include "DoubleFmt.h"

#define USE_MANGLES(table) do {                                             \
    g_mangles = (table);                                                    \
    g_n_mangles = sizeof(table) / sizeof((table)[0]);                       \
    g_mangled_calls = 0;                                                    \
    g_finite_calls = 0;                                                     \
} while (0)

static void no_mangles(void)
{
    g_mangles = NULL;
    g_n_mangles = 0;
    g_mangled_calls = 0;
    g_finite_calls = 0;
}

#define ASSERT_STR_EQ(got, want) do {                                       \
    const char *_g = (got), *_w = (want);                                   \
    g_asserts++;                                                            \
    if (strcmp(_g, _w) != 0) {                                              \
        g_current_failed++;                                                 \
        printf("    ASSERT FAILED [%s:%d]: got \"%s\" want \"%s\"\n",       \
               __func__, __LINE__, _g, _w);                                 \
    }                                                                       \
} while (0)

/* The pre-#1364 decision, reproduced exactly (the loop as it was, through the
 * same fake), so "this would have failed before" is MEASURED here rather than
 * asserted from the issue text. */
static size_t old_double_to_str(double v, char *s, size_t len)
{
    int digits;
    size_t best = 0;

    s[0] = '\0';
    for (digits = 15; digits <= 17; digits++) {
        char probe[40];
        int n = fake_snprintf(probe, sizeof probe, "%.*lg", digits, v);

        if (n < 0 || (size_t) n >= sizeof probe || (size_t) n >= len) {
            continue;
        }
        memcpy(s, probe, (size_t) n + 1u);
        best = (size_t) n;
        if (strtod(s, NULL) == v) {
            break;
        }
    }
    return best;
}

/* ---------------------------------------------------------------------- */

TEST(the_number_grammar_accepts_what_a_correct_g_writes)
{
    static const char *const ok[] = {
        "0", "-0", "1", "-1", "0.09", "0.10000000000000001", "1e+300",
        "1E-05", "9.999999999999998e+299", "1.7976931348623157e+308",
        "-2.2250738585072014e-308", "9007199254740991", "123.456789"
    };
    size_t i;

    for (i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        if (!daqifi_double_text_is_number(ok[i])) {
            printf("    rejected a number: \"%s\"\n", ok[i]);
        }
        ASSERT_TRUE(daqifi_double_text_is_number(ok[i]));
    }
}

TEST(the_number_grammar_rejects_the_devices_mangled_text_and_non_numbers)
{
    /* The first two are verbatim from the device (#1364). The rest are
     * text strtod would accept, wholly or in part, that is not a plain
     * decimal number. */
    static const char *const bad[] = {
        "0.09/99999999999999", "0.5/999999999999997", "0.0:", "1:5",
        "inf", "-inf", "nan", "0x1p3", " 1", "1 ", "+1", ".5", "5.",
        "01", "1e", "1e+", "-", "", "1.0.0", "--1", "1e5.0"
    };
    size_t i;

    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (daqifi_double_text_is_number(bad[i])) {
            printf("    accepted a non-number: \"%s\"\n", bad[i]);
        }
        ASSERT_FALSE(daqifi_double_text_is_number(bad[i]));
    }
    ASSERT_FALSE(daqifi_double_text_is_number(NULL));
}

TEST(mangled_text_at_the_narrowest_width_whose_PREFIX_is_exact_is_refused)
{
    /* The loophole itself. At 15 digits the conversion writes 0.09 as
     * "0.09/9999999999". strtod reads "0.09" and stops, so a prefix check
     * says the text is exact and stops searching. */
    static const Mangle m[] = {
        { 0.09, 15, "0.09/9999999999" },
    };
    char now[40], before[40];

    USE_MANGLES(m);
    old_double_to_str(0.09, before, sizeof before);
    /* CONTROL: the old decision emitted the mangled text. If it did not,
     * this test would pass against the defect it exists to catch. */
    ASSERT_STR_EQ(before, "0.09/9999999999");
    ASSERT_TRUE(strtod(before, NULL) == 0.09);

    /* CONTROL for the counter: the old loop called the conversion with a
     * finite value, and the counter saw it. Without this, every
     * `g_finite_calls == 0` below could be a counter that never counts. */
    ASSERT_TRUE(g_finite_calls > 0);

    g_mangled_calls = 0;
    g_finite_calls = 0;
    ASSERT_TRUE(daqifi_double_to_str(0.09, now, sizeof now) > 0);
    ASSERT_TRUE(g_finite_calls == 0);   /* #1375: %g is not consulted */
    ASSERT_TRUE(daqifi_double_text_is_number(now));
    ASSERT_STR_EQ(now, "0.09");
}

TEST(a_value_needing_17_digits_gets_them_even_when_the_17_digit_g_is_mangled)
{
    /* A value that needs 17 digits, so 15 and 16 do not round-trip and the
     * old loop kept whatever 17 wrote. The 17-digit text is in the device's
     * shape: a dropped borrow written as '/'. Between #1364 and #1375 the
     * answer was the widest WELL-FORMED width, "0.3" -- grammatical but a
     * different double. Now the digits do not come from %g, so the exact
     * 17-digit text is returned. */
    const double v = 0.30000000000000004;
    static const Mangle m[] = {
        { 0.30000000000000004, 17, "0.3/000000000000004" },
    };
    char now[40], before[40];

    USE_MANGLES(m);
    old_double_to_str(v, before, sizeof before);
    ASSERT_STR_EQ(before, "0.3/000000000000004");   /* CONTROL */

    g_mangled_calls = 0;
    g_finite_calls = 0;
    ASSERT_TRUE(daqifi_double_to_str(v, now, sizeof now) > 0);
    ASSERT_TRUE(g_finite_calls == 0);
    ASSERT_TRUE(daqifi_double_text_is_number(now));
    ASSERT_STR_EQ(now, "0.30000000000000004");
    ASSERT_TRUE(daqifi_double_round_trips(v));
}

TEST(a_well_formed_but_wrong_17_digit_text_is_never_reached_for_0_11)
{
    /* Device: "%.17g" of 0.11 wrote "0.10999999999999999", a valid number
     * that is a DIFFERENT double. The narrowest-width search never gets
     * there, because "0.11" at 15 digits already reads back exactly. That is
     * the property CAP:JSON? gains by leaving a fixed "%.17g". */
    static const Mangle m[] = {
        { 0.11, 17, "0.10999999999999999" },
    };
    char now[40];

    USE_MANGLES(m);
    ASSERT_TRUE(strtod("0.10999999999999999", NULL) != 0.11);
    ASSERT_TRUE(daqifi_double_to_str(0.11, now, sizeof now) > 0);
    ASSERT_STR_EQ(now, "0.11");
    ASSERT_TRUE(g_mangled_calls == 0);
    ASSERT_TRUE(g_finite_calls == 0);
}

TEST(the_devices_measured_values_render_as_numbers_that_read_back_exactly)
{
    /* The four values the device mangled at 17 digits, with the device's
     * text. None needs 17 digits, so the fix answers them at 15. */
    static const Mangle m[] = {
        { 0.09, 17, "0.09/99999999999999" },
        { 0.13, 17, "0.13/99999999999999" },
        { 0.16, 17, "0.16/99999999999999" },
        { 0.5,  17, "0.5/999999999999997" },
    };
    static const char *const want[] = { "0.09", "0.13", "0.16", "0.5" };
    size_t i;

    USE_MANGLES(m);
    for (i = 0; i < sizeof m / sizeof m[0]; i++) {
        char now[40];
        char *end = NULL;

        ASSERT_TRUE(daqifi_double_to_str(m[i].v, now, sizeof now) > 0);
        ASSERT_STR_EQ(now, want[i]);
        ASSERT_TRUE(strtod(now, &end) == m[i].v && *end == '\0');
    }
    ASSERT_TRUE(g_finite_calls == 0);
}

TEST(when_every_width_is_mangled_the_finite_answer_is_unaffected)
{
    /* Between #1364 and #1375 this was the "no eligible text" case: the
     * empty string, which CapJsonDouble maps to JSON null. Since #1375 a
     * finite value does not depend on %g at all, so the device's mangling
     * at every width changes nothing. */
    static const Mangle m[] = {
        { 0.25, 15, "0.2/5" },
        { 0.25, 16, "0.2/5" },
        { 0.25, 17, "0.2/5" },
    };
    char now[40] = "untouched";

    USE_MANGLES(m);
    ASSERT_EQ((long long) daqifi_double_to_str(0.25, now, sizeof now), 4LL);
    ASSERT_STR_EQ(now, "0.25");
    ASSERT_TRUE(g_mangled_calls == 0);
    ASSERT_TRUE(g_finite_calls == 0);
    ASSERT_TRUE(daqifi_double_round_trips(0.25));
}

TEST(non_finite_values_still_render_as_the_getters_always_did)
{
    /* inf/nan fail the number grammar by design. They must not lose their
     * old getter rendering because of it: CONF:ADC:CHANCALB? of a stored
     * inf has answered "inf" since #1149, and only CAP:JSON? (which tests
     * isfinite first) spells it null. */
    char now[40], ref[40];

    no_mangles();
    ASSERT_TRUE(daqifi_double_to_str((double) INFINITY, now, sizeof now) > 0);
    snprintf(ref, sizeof ref, "%.15lg", (double) INFINITY);
    ASSERT_STR_EQ(now, ref);
    ASSERT_TRUE(daqifi_double_to_str((double) -INFINITY, now, sizeof now) > 0);
    snprintf(ref, sizeof ref, "%.15lg", (double) -INFINITY);
    ASSERT_STR_EQ(now, ref);
    ASSERT_TRUE(daqifi_double_to_str((double) NAN, now, sizeof now) > 0);
    snprintf(ref, sizeof ref, "%.15lg", (double) NAN);
    ASSERT_STR_EQ(now, ref);
    /* and a buffer too short for "inf" gets nothing, not a truncation */
    ASSERT_EQ((long long) daqifi_double_to_str((double) INFINITY, now, 3), 0LL);
    ASSERT_STR_EQ(now, "");
}

TEST(every_finite_result_is_a_number_across_the_calibration_range)
{
    /* The PROPERTY, with a correct conversion: whatever is written for a
     * finite value is grammatical and reads back exactly. */
    int i;

    no_mangles();
    for (i = -2000; i <= 2000; i++) {
        double vs[3];
        size_t k;

        vs[0] = (double) i / 1000.0;
        vs[1] = nextafter(vs[0], 1.0);
        vs[2] = 1.0 + (double) i * 1e-6;
        for (k = 0; k < 3; k++) {
            char now[40];
            char *end = NULL;
            size_t n = daqifi_double_to_str(vs[k], now, sizeof now);

            ASSERT_TRUE(n > 0);
            ASSERT_TRUE(daqifi_double_text_is_number(now));
            ASSERT_TRUE(strtod(now, &end) == vs[k] && *end == '\0');
        }
    }
    ASSERT_TRUE(g_finite_calls == 0);   /* 12,003 finite values, no %g */
}

int main(void)
{
    printf("Util/DoubleFmt.h -- #1364 never return mangled number text\n");
    printf("==========================================================\n");
    RUN(the_number_grammar_accepts_what_a_correct_g_writes);
    RUN(the_number_grammar_rejects_the_devices_mangled_text_and_non_numbers);
    RUN(mangled_text_at_the_narrowest_width_whose_PREFIX_is_exact_is_refused);
    RUN(a_value_needing_17_digits_gets_them_even_when_the_17_digit_g_is_mangled);
    RUN(a_well_formed_but_wrong_17_digit_text_is_never_reached_for_0_11);
    RUN(the_devices_measured_values_render_as_numbers_that_read_back_exactly);
    RUN(when_every_width_is_mangled_the_finite_answer_is_unaffected);
    RUN(non_finite_values_still_render_as_the_getters_always_did);
    RUN(every_finite_result_is_a_number_across_the_calibration_range);
    return TEST_SUMMARY();
}
