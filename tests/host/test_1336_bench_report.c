/*
 * #1336: SYSTem:STORage:SD:BENCHmark? 1 reports the file the benchmark wrote.
 *
 * Compiles the REAL Util/SdBenchReport.h -- the reply formatter, the own-file
 * test and the part arithmetic that SCPIStorageSD.c calls. The wiring into the
 * query and the benchmark is pinned by check_1336_bench_wiring.py, which runs
 * in this binary's recipe.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "test_framework.h"
#include "SdBenchReport.h"

/* The pre-#1336 reply, exactly as SCPI_StorageSDBenchmarkQuery built it. */
static size_t old_reply(char *out, size_t outLen, uint32_t b, uint32_t m, uint32_t s)
{
    snprintf(out, outLen, "%u,%u,%u\r\n", (unsigned)b, (unsigned)m, (unsigned)s);
    return strlen(out);
}

static size_t fmt(char *out, bool detail, uint32_t b, uint32_t m, uint32_t s,
                  const char *path, uint32_t parts)
{
    return SdBenchReport_Format(out, SD_BENCH_REPLY_MAX, b, m, s, detail, path, parts);
}

/* ---- the no-argument reply is byte-identical ------------------------------ */

TEST(plain_reply_is_byte_identical)
{
    static const uint32_t v[] = { 0U, 1U, 9U, 10U, 512U, 1048576U, 4294967295U };
    char a[SD_BENCH_REPLY_MAX], b[SD_BENCH_REPLY_MAX];
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++)
        for (size_t j = 0; j < sizeof v / sizeof v[0]; j++)
            for (size_t k = 0; k < sizeof v / sizeof v[0]; k++) {
                memset(a, 0x5A, sizeof a);
                memset(b, 0xA5, sizeof b);
                size_t na = old_reply(a, sizeof a, v[i], v[j], v[k]);
                /* path and parts must not leak into the plain form */
                size_t nb = fmt(b, false, v[i], v[j], v[k], "D/x.dat", 3U);
                ASSERT_EQ(na, nb);
                ASSERT_TRUE(memcmp(a, b, na + 1U) == 0);
            }
}

TEST(no_result_plain_is_the_old_literal)
{
    /* Before #1336 the no-result branch wrote the literal "0,0,0\r\n", 7 bytes. */
    char out[SD_BENCH_REPLY_MAX];
    ASSERT_EQ(fmt(out, false, 0, 0, 0, NULL, 0), 7U);
    ASSERT_TRUE(memcmp(out, "0,0,0\r\n", 7) == 0);
}

/* ---- the four edge cases: "" and 0, never a path -------------------------- */

TEST(edge_no_run_yet)
{
    /* No result: the query reports zeros and no path (with the -200). */
    char out[SD_BENCH_REPLY_MAX];
    size_t n = fmt(out, true, 0, 0, 0, "", 0);
    ASSERT_TRUE(strcmp(out, "0,0,0,\"\",0\r\n") == 0);
    ASSERT_EQ(n, strlen(out));
}

TEST(edge_failed_before_open_and_958_refusal)
{
    /* Both end before the file opens: the start of the run cleared the path
     * and resultAvailable, so the query sees the no-result state above. The
     * formatter must also refuse a path paired with 0 parts, which is what a
     * run that never reached its open leaves behind. */
    char out[SD_BENCH_REPLY_MAX];
    fmt(out, true, 0, 0, 0, "DAQiFi/benchmark_1_1.dat", 0);
    ASSERT_TRUE(strcmp(out, "0,0,0,\"\",0\r\n") == 0);
}

TEST(edge_path_that_would_not_fit)
{
    char out[SD_BENCH_REPLY_MAX];
    char path[200];
    /* Widest numbers, then find the longest path that still fits and check
     * that one more byte flips the reply to "" -- never a cut path. */
    const uint32_t big = 4294967295U;
    size_t fits = 0;
    for (size_t len = 1; len < sizeof path - 1; len++) {
        memset(path, 'a', len);
        path[len] = '\0';
        fmt(out, true, big, big, big, path, 9999U);
        if (strstr(out, path) != NULL) {
            fits = len;
        } else {
            ASSERT_TRUE(strstr(out, ",\"\",0\r\n") != NULL);
            break;
        }
    }
    /* "4294967295," x3 = 33, '"' path '"' ',' "9999" "\r\n" NUL = 10 */
    ASSERT_EQ(fits, (size_t)(SD_BENCH_REPLY_MAX - 33U - 10U));
    /* and never longer than the reply buffer, whatever the input */
    memset(path, 'b', sizeof path - 1);
    path[sizeof path - 1] = '\0';
    size_t n = fmt(out, true, big, big, big, path, 1U);
    ASSERT_TRUE(n < SD_BENCH_REPLY_MAX);
    ASSERT_TRUE(strstr(out, "bbbb") == NULL);
}

TEST(path_max_is_the_largest_that_can_ever_fit)
{
    /* SD_BENCH_PATH_MAX is derived from the smallest possible prefix. */
    char out[SD_BENCH_REPLY_MAX];
    char path[SD_BENCH_PATH_MAX + 2U];
    memset(path, 'p', SD_BENCH_PATH_MAX);
    path[SD_BENCH_PATH_MAX] = '\0';
    fmt(out, true, 0, 0, 0, path, 1U);
    ASSERT_TRUE(strstr(out, path) != NULL);
    memset(path, 'p', SD_BENCH_PATH_MAX + 1U);
    path[SD_BENCH_PATH_MAX + 1U] = '\0';
    fmt(out, true, 0, 0, 0, path, 1U);
    ASSERT_TRUE(strcmp(out, "0,0,0,\"\",0\r\n") == 0);
}

/* ---- the detail reply ----------------------------------------------------- */

TEST(detail_reply_shape)
{
    char out[SD_BENCH_REPLY_MAX];
    size_t n = fmt(out, true, 65536U, 120U, 546133U, "DAQiFi/P001/benchmark_5000_1.dat", 1U);
    ASSERT_TRUE(strcmp(out, "65536,120,546133,\"DAQiFi/P001/benchmark_5000_1.dat\",1\r\n") == 0);
    ASSERT_EQ(n, strlen(out));
    /* the first three fields are the plain reply's, unchanged */
    char plain[SD_BENCH_REPLY_MAX];
    fmt(plain, false, 65536U, 120U, 546133U, NULL, 0);
    ASSERT_TRUE(strncmp(out, plain, strlen(plain) - 2U) == 0);
    ASSERT_TRUE(out[strlen(plain) - 2U] == ',');
}

TEST(ieee4882_quote_doubling)
{
    char out[SD_BENCH_REPLY_MAX];
    fmt(out, true, 1, 2, 3, "D/a\"b.dat", 2U);
    ASSERT_TRUE(strcmp(out, "1,2,3,\"D/a\"\"b.dat\",2\r\n") == 0);
    fmt(out, true, 1, 2, 3, "\"", 1U);   /* " -> open, doubled, close */
    ASSERT_TRUE(strcmp(out, "1,2,3,\"\"\"\",1\r\n") == 0);
    ASSERT_EQ(SdBenchReport_QuotedLen("a\"b"), 6U);
    ASSERT_EQ(SdBenchReport_QuotedLen(""), 2U);
}

TEST(doubling_counts_toward_fit)
{
    /* A path that fits raw but not once its quotes are doubled is withdrawn. */
    char out[SD_BENCH_REPLY_MAX];
    char path[SD_BENCH_PATH_MAX + 1U];
    memset(path, '"', SD_BENCH_PATH_MAX);
    path[SD_BENCH_PATH_MAX] = '\0';
    fmt(out, true, 0, 0, 0, path, 1U);
    ASSERT_TRUE(strcmp(out, "0,0,0,\"\",0\r\n") == 0);
}

TEST(tiny_buffer_never_overruns)
{
    char out[16];
    memset(out, 0x77, sizeof out);
    size_t n = SdBenchReport_Format(out, 8U, 1048576U, 1U, 1U, true, "x", 1U);
    ASSERT_EQ(n, 0U);
    ASSERT_TRUE(out[0] == '\0');
    for (size_t i = 8; i < sizeof out; i++) ASSERT_TRUE((unsigned char)out[i] == 0x77);
}

/* ---- whose file it is ------------------------------------------------------ */

TEST(leaf_is_own)
{
    const char *leaf = "benchmark_5000_1.dat";
    ASSERT_TRUE(SdBenchReport_LeafIsOwn("DAQiFi/benchmark_5000_1.dat", leaf));
    ASSERT_TRUE(SdBenchReport_LeafIsOwn("DAQiFi/P003/benchmark_5000_1.dat", leaf));
    ASSERT_TRUE(SdBenchReport_LeafIsOwn("DAQiFi/benchmark_5000_1-7.dat", leaf));
    ASSERT_TRUE(SdBenchReport_LeafIsOwn("benchmark_5000_1-12.dat", leaf));
    /* another session's file, or another run's */
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("DAQiFi/log.bin", leaf));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("DAQiFi/benchmark_5000_2.dat", leaf));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("DAQiFi/benchmark_5000_10.dat", leaf));
    /* shapes that only resemble a part */
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("DAQiFi/benchmark_5000_1-.dat", leaf));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("DAQiFi/benchmark_5000_1-7x.dat", leaf));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("DAQiFi/benchmark_5000_1-7.bin", leaf));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("DAQiFi/benchmark_5000_1.dat.mfst", leaf));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("DAQiFi/benchmark_5000_1.dat/", leaf));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("DAQiFi/xbenchmark_5000_1.dat", leaf));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("", leaf));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn(NULL, leaf));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("DAQiFi/x", ""));
    /* a leaf with no extension */
    ASSERT_TRUE(SdBenchReport_LeafIsOwn("D/run-3", "run"));
    ASSERT_FALSE(SdBenchReport_LeafIsOwn("D/run-3.dat", "run"));
}

/* ---- how many files -------------------------------------------------------- */

TEST(parts_need_exactly_one_session_end)
{
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 5U, 6U, 9U, 9U, 64U, 64U), 1U);     /* unsplit */
    /* #1451 r1: a moved counter is never vouched for -- a collision skip
     * (another capture's -1), a bucket change, or a rotation target that
     * never opened all move it. */
    ASSERT_EQ(SdBenchReport_Parts(0U, 3U, 5U, 6U, 9U, 9U, 64U, 64U), 0U);     /* rotated */
    ASSERT_EQ(SdBenchReport_Parts(0U, 1U, 5U, 6U, 9U, 9U, 64U, 64U), 0U);     /* pending rotation */
    ASSERT_EQ(SdBenchReport_Parts(0U, 2U, 5U, 6U, 9U, 9U, 64U, 64U), 0U);     /* walked past a foreign -1 */
    ASSERT_EQ(SdBenchReport_Parts(2U, 2U, 5U, 6U, 9U, 9U, 64U, 64U), 1U);     /* first file was -2 */
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 5U, 5U, 9U, 9U, 64U, 64U), 0U);     /* not ended (idle timeout) */
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 5U, 7U, 9U, 9U, 64U, 64U), 0U);     /* another session too */
    ASSERT_EQ(SdBenchReport_Parts(3U, 1U, 5U, 6U, 9U, 9U, 64U, 64U), 0U);     /* not this run's counter */
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 0xFFFFFFFFU, 0U, 9U, 9U, 64U, 64U), 1U); /* generation wraps */
    /* #1451 r2: another write armed between the run's arm and the end of
     * the session -- e.g. a STR:START under the still-staged scratch name. */
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 5U, 6U, 9U, 10U, 64U, 64U), 0U);
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 5U, 6U, 9U, 8U, 64U, 64U), 0U);
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 5U, 6U, 0xFFFFFFFFU, 0xFFFFFFFFU, 64U, 64U), 1U);

    /* #1451 r4: another producer's bytes reached the session -- a START that
     * armed before the benchmark and adopted its file (no new arm). */
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 5U, 6U, 9U, 9U, 84U, 64U), 0U);
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 5U, 6U, 9U, 9U, 65U, 64U), 0U);  /* one byte */
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 5U, 6U, 9U, 9U, 63U, 64U), 0U);  /* fewer: not ours */
    ASSERT_EQ(SdBenchReport_Parts(0U, 0U, 5U, 6U, 9U, 9U, 0U, 0U), 1U);    /* empty run */
}

int main(void)
{
    printf("#1336: SD:BENCHmark? 1 reports the file\n");
    RUN(plain_reply_is_byte_identical);
    RUN(no_result_plain_is_the_old_literal);
    RUN(edge_no_run_yet);
    RUN(edge_failed_before_open_and_958_refusal);
    RUN(edge_path_that_would_not_fit);
    RUN(path_max_is_the_largest_that_can_ever_fit);
    RUN(detail_reply_shape);
    RUN(ieee4882_quote_doubling);
    RUN(doubling_counts_toward_fit);
    RUN(tiny_buffer_never_overruns);
    RUN(leaf_is_own);
    RUN(parts_need_exactly_one_session_end);
    return TEST_SUMMARY();
}
