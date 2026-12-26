/*
 * test_1748_precision_cap.c -- StreamingPrecisionCap.h (#1748).
 *
 * The transport cap term was fitted at the board's default precision. These cases pin how a byte-bound term is scaled above it:
 * unchanged at or below the reference, never over, and the worked values the
 * issue quotes (NQ1 16-channel CSV to SD: 1,285 Hz -> 1,005 at 9, 963 at 10).
 */
#include <stdio.h>
#include <stdint.h>
#include "test_framework.h"
#include "StreamingPrecisionCap.h"

static const StreamingRowKind kKinds[] = {
    STREAMING_ROW_CSV, STREAMING_ROW_CSV_COMPACT, STREAMING_ROW_JSON
};
/* NQ1 4, NQ3 6, NQ2 7 (BoardConfig DefaultVoltagePrecision). */
static const uint32_t kRefs[] = { 4u, 6u, 7u };

TEST(value_chars_match_the_encoders) {
    ASSERT_EQ(StreamingPrec_ValueChars(0u), 4u);    /* "4999" mV */
    ASSERT_EQ(StreamingPrec_ValueChars(4u), 6u);    /* "4.9988" */
    ASSERT_EQ(StreamingPrec_ValueChars(10u), 12u);  /* "4.9987792969" */
}

TEST(row_bytes_match_the_measured_row) {
    /* 30-minute NQ1 run, 16-channel CSV at precision 4: 283.77 B/row with
     * timestamps averaging ~9.75 digits; the longest row is 16 x 18. */
    ASSERT_EQ(StreamingPrec_RowBytes(STREAMING_ROW_CSV, 16u, 4u), 288u);
    ASSERT_EQ(StreamingPrec_RowBytes(STREAMING_ROW_CSV, 16u, 10u), 384u);
    /* compact: 10-digit timestamp + 16 x ("," + 6) + newline. */
    ASSERT_EQ(StreamingPrec_RowBytes(STREAMING_ROW_CSV_COMPACT, 16u, 4u), 123u);
    /* JSON: "{\n" 2 + "\"ts\":" 5 + T 10 + ",\n\"ai\":[\n" 9 + 16 x 25
     * - 2 (last ",\n") + "\n]" 2 + "\n}\n" 3. */
    ASSERT_EQ(StreamingPrec_RowBytes(STREAMING_ROW_JSON, 16u, 4u), 429u);
}

TEST(one_channel_compact_row_is_the_csv_row) {
    /* With one channel the two encodings write the same bytes, "T,V\n"
     * (fw#1755 audit r2: the compact model was one byte short of this). */
    for (uint32_t p = 0u; p <= 10u; p++)
        ASSERT_EQ(StreamingPrec_RowBytes(STREAMING_ROW_CSV_COMPACT, 1u, p),
                  StreamingPrec_RowBytes(STREAMING_ROW_CSV, 1u, p));
}

TEST(unchanged_at_or_below_the_reference) {
    for (size_t r = 0; r < sizeof(kRefs) / sizeof(kRefs[0]); r++)
        for (size_t k = 0; k < sizeof(kKinds) / sizeof(kKinds[0]); k++)
            for (uint32_t n = 1u; n <= 24u; n++)
                for (uint32_t p = 0u; p <= kRefs[r]; p++)
                    ASSERT_EQ(StreamingPrec_ScaleByteTerm(1285u, kKinds[k], n, p, kRefs[r]),
                              1285u);
}

TEST(worked_values_from_the_issue) {
    /* NQ1 16-channel CSV, SD transport term 1,285 Hz. */
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(1285u, STREAMING_ROW_CSV, 16u, 9u, 4u), 1005u);
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(1285u, STREAMING_ROW_CSV, 16u, 10u, 4u), 963u);
    /* USB CSV transport term 5,294 Hz: 5294 x 288 / 384. */
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(5294u, STREAMING_ROW_CSV, 16u, 10u, 4u), 3970u);
    /* USB JSON 1,777 Hz: 1777 x 429 / 525. */
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(1777u, STREAMING_ROW_JSON, 16u, 10u, 4u), 1452u);
}

TEST(compact_is_scaled_against_the_full_csv_row) {
    /* 16 channels: a compact row at 10 (219 B) is still shorter than the full
     * CSV row the term was fitted on (288 B), so nothing changes. */
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(1285u, STREAMING_ROW_CSV_COMPACT, 16u, 10u, 4u),
              1285u);
    /* 1 channel: 24 B against 18 B, so it is scaled: 7500 x 18 / 24, the
     * same as full CSV, because the bytes are the same. */
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(7500u, STREAMING_ROW_CSV_COMPACT, 1u, 10u, 4u),
              5625u);
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(7500u, STREAMING_ROW_CSV, 1u, 10u, 4u), 5625u);
    /* 2 channels: 37 B against 36 B, so it IS scaled (7500 x 36 / 37). One
     * byte short, the model said 36 and left the term unscaled. */
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(7500u, STREAMING_ROW_CSV_COMPACT, 2u, 10u, 4u),
              7297u);
}

TEST(never_over_and_never_rising_with_precision) {
    for (size_t r = 0; r < sizeof(kRefs) / sizeof(kRefs[0]); r++)
        for (size_t k = 0; k < sizeof(kKinds) / sizeof(kKinds[0]); k++)
            for (uint32_t n = 1u; n <= 24u; n++) {
                uint32_t prev = 20000u;
                for (uint32_t p = kRefs[r] + 1u; p <= 10u; p++) {
                    uint32_t got = StreamingPrec_ScaleByteTerm(20000u, kKinds[k], n, p,
                                                               kRefs[r]);
                    ASSERT_TRUE(got <= 20000u);
                    ASSERT_TRUE(got <= prev);
                    /* modelled bytes per second at the scaled rate never exceed
                     * what the term allowed at the reference precision */
                    StreamingRowKind fk = (kKinds[k] == STREAMING_ROW_CSV_COMPACT)
                                          ? STREAMING_ROW_CSV : kKinds[k];
                    ASSERT_TRUE((uint64_t)got * StreamingPrec_RowBytes(kKinds[k], n, p)
                                <= (uint64_t)20000u * StreamingPrec_RowBytes(fk, n, kRefs[r]));
                    prev = got;
                }
            }
}

TEST(degenerate_inputs) {
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(0u, STREAMING_ROW_CSV, 16u, 10u, 4u), 0u);
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(1u, STREAMING_ROW_CSV, 16u, 10u, 4u), 1u);
    ASSERT_EQ(StreamingPrec_ScaleByteTerm(1285u, STREAMING_ROW_CSV, 0u, 10u, 4u), 1285u);
}

int main(void) {
    printf("test_1748_precision_cap\n");
    RUN(value_chars_match_the_encoders);
    RUN(row_bytes_match_the_measured_row);
    RUN(unchanged_at_or_below_the_reference);
    RUN(worked_values_from_the_issue);
    RUN(one_channel_compact_row_is_the_csv_row);
    RUN(compact_is_scaled_against_the_full_csv_row);
    RUN(never_over_and_never_rising_with_precision);
    RUN(degenerate_inputs);
    return TEST_SUMMARY();
}
