/* #1550: the JSON stream writes its numbers without snprintf. The output must
 * stay what snprintf wrote: same bytes, same length, and the same answer to
 * "does it fit?" at every buffer size. The functions under test are cut out of
 * JSON_Encoder.c; the snprintf calls they replaced are the reference. */
#include <float.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "FixedPointFmt.h"
#include "IntFmt.h"
static long slowCalls;      /* the firmware's calls of snprintf */
#define snprintf(...) (slowCalls++, snprintf(__VA_ARGS__))
#include "gen_1550_json_fmt.h"
#undef snprintf

#define MAX_PRECISION 10u   /* one above what the fixed-point code covers */
#define GUARD 0x5A

static long checks, failures;
static long fast, fallback;

static void fail(const char *what, double v, unsigned p, unsigned ch, size_t room) {
    if (++failures <= 10) {
        printf("  FAIL %s: %.17g, precision %u, channel %u, room %zu\n",
               what, v, p, ch, room);
    }
}

/* Compare one result with the reference. `got` is a buffer of `room` bytes
 * followed by guard bytes. */
static void compare(const char *ref, int len, const char *got, int n, size_t room,
                    double v, unsigned p, unsigned ch) {
    checks++;
    bool fits = (size_t) len < room;
    if (fits && (n != len || memcmp(got, ref, (size_t) len + 1u) != 0)) {
        fail("other bytes", v, p, ch, room);
    }
    if (!fits && n >= 0 && (size_t) n < room) {
        fail("claims to fit", v, p, ch, room);
    }
    for (size_t k = 0; k < 8; k++) {
        if (got[room + k] != GUARD) {
            fail("wrote past the buffer", v, p, ch, room);
            break;
        }
    }
}

static void volts_in_room(double v, unsigned p, unsigned ch, const char *ref,
                          int len, size_t room) {
    static char got[512];
    memset(got, GUARD, room + 8);
    slowCalls = 0;
    int n = json_WriteVolts(got, room, (uint8_t) ch, (uint8_t) p, v);
    compare(ref, len, got, n, room, v, p, ch);
    if (slowCalls != !fixedfmt_can_format(v, p)) {
        fail("snprintf although not needed", v, p, ch, room);
    }
}

static void volts(double v, unsigned p, unsigned ch, bool everyRoom) {
    static char ref[512];
    int len = snprintf(ref, sizeof(ref), "{\"ch\":%u, \"val\":%.*f},\n",
                       ch, (int) p, v);
    if (fixedfmt_can_format(v, p)) fast++; else fallback++;
    size_t first = everyRoom ? 0 : (size_t) len - 3;
    for (size_t room = first; room <= (size_t) len + 3; room++) {
        volts_in_room(v, p, ch, ref, len, room);
    }
    volts_in_room(v, p, ch, ref, len, 500);
}

static void head(uint32_t timestamp) {
    static char ref[64], got[128];
    int len = snprintf(ref, sizeof(ref), "\"ts\":%u,\n" "\"ai\":[\n", timestamp);
    for (size_t room = 0; room <= (size_t) len + 3; room++) {
        memset(got, GUARD, room + 8);
        int n = json_WriteAinHead(got, room, timestamp);
        compare(ref, len, got, n, room, timestamp, 0, 0);
    }
}

int main(void) {
    /* Timestamps around every change in length, and the largest. */
    head(0);
    for (uint64_t ten = 1; ten <= UINT32_MAX; ten *= 10) {
        for (uint32_t k = 0; k < 10; k++) {
            head((uint32_t) (ten * k));
            head((uint32_t) (ten * k - 1));
        }
    }
    head(UINT32_MAX);
    head(1234567890u);

    /* NQ1: every code, plain and with ordinary calibrations. Resolution is
     * 4096, so exact rounding ties occur. */
    static const double nq1[][2] = {
        { 5.0, 0.0 }, { 3.3, 0.0 }, { 10.0, 0.0 }, { -5.0, 0.0 },
        { 5.0 * 1.0021734, -0.0037219 }, { 5.0 * 0.9987361, 0.0011947 },
    };
    for (size_t s = 0; s < sizeof(nq1) / sizeof(nq1[0]); s++) {
        for (int code = 0; code < 4096; code++) {
            double v = nq1[s][0] * code / 4096.0 + nq1[s][1];
            for (unsigned p = 1; p <= MAX_PRECISION; p++) {
                volts(v, p, (unsigned) code % 16u, false);
            }
        }
    }
    /* NQ3: 18 bits with sign, stepped (a prime, so all low bits occur). */
    for (int code = -131072; code < 131072; code += 37) {
        double v = 10.0 * code / 262144.0;
        for (unsigned p = 1; p <= MAX_PRECISION; p++) {
            volts(v, p, (unsigned) (code & 15), false);
        }
    }
    /* Every channel and every buffer size, including none at all. */
    static const double edge[] = {
        0.0, -0.0, 0.15625, -0.15625, 0.9999999999, -0.9999999999, 0.00004,
        -0.00004, 4.99951171875, -10.0, 123456.789, 999999999.0, -999999999.0,
        1.0e9, -1.0e9, 4294967296.0, 1.0e15, 1.0e300, -1.0e300, DBL_MAX, DBL_MIN,
    };
    for (size_t i = 0; i < sizeof(edge) / sizeof(edge[0]); i++) {
        for (unsigned p = 1; p <= MAX_PRECISION; p++) {
            for (unsigned ch = 0; ch < 16; ch++) {
                volts(edge[i], p, ch, true);
            }
            volts(edge[i], p, 255u, true);
        }
    }

    if (fast == 0 || fallback == 0) {
        printf("  FAIL one of the two ways was never taken\n");
        failures++;
    }
    printf("#1550 JSON numbers: %ld comparisons with snprintf (%ld values fixed-point, "
           "%ld snprintf), %ld failures\n", checks, fast, fallback, failures);
    return failures ? 1 : 0;
}
