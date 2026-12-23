/*
 * #1353: the mid-stream gate's one VALUE-checked exemption.
 *
 * SYSTem:POWer:STATe is tagged SCPI_TAG_STANDBY. Mid-stream it passes the gate
 * only with the value 0 (standby ends the session, like a stop); 1 and 2 are
 * treated as an untagged row and refused with -221. This compiles the REAL
 * decision -- SCPIGateValue.h is included as-is, not copied -- and drives it
 * with each value, the spellings that must not slip through, and the other
 * tags. SCPI_DispatchEnter and SCPI_DispatchExit both call
 * SCPI_GatePassesUncounted; tools/lint/scpi_stream_gate.py pins that they do,
 * and that they pass it the start of the program data.
 *
 * "uncounted" == passes mid-stream regardless of the session; "counted" ==
 * goes through Streaming_TryEnterGatedCommand, which refuses while a session
 * is live.
 */
#include <stdio.h>
#include <string.h>
#include "test_framework.h"
#include "../../firmware/src/services/SCPI/SCPIGateValue.h"

static bool passes(int32_t tag, const char *text) {
    return SCPI_GatePassesUncounted(tag, text, strlen(text));
}

/* The three legal values of SYSTem:POWer:STATe, one test each. */
TEST(standby_value_0_passes_mid_stream)
{
    ASSERT_TRUE(passes(SCPI_TAG_STANDBY, "0"));
}

TEST(standby_value_1_is_refused_mid_stream)
{
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "1"));
}

TEST(standby_value_2_is_refused_mid_stream)
{
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "2"));
}

/* Spellings of zero that the parser would also read as 0, and are allowed. */
TEST(standby_zero_spellings_that_pass)
{
    ASSERT_TRUE(passes(SCPI_TAG_STANDBY, " 0"));
    ASSERT_TRUE(passes(SCPI_TAG_STANDBY, "0 "));
    ASSERT_TRUE(passes(SCPI_TAG_STANDBY, "+0"));
    ASSERT_TRUE(passes(SCPI_TAG_STANDBY, "00"));
    ASSERT_TRUE(passes(SCPI_TAG_STANDBY, "0\r\n"));
}

/* Everything else is refused: the exemption is narrow on purpose. A prefix
 * test would let "01" and "0,1" through, and a missing value is not 0. */
TEST(standby_non_zero_or_odd_spellings_are_refused)
{
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, ""));
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "   "));
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "01"));
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "10"));
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "0,1"));
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "-0"));
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "0.0"));
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "#H0"));
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "MIN"));
    ASSERT_FALSE(passes(SCPI_TAG_STANDBY, "+"));
    ASSERT_FALSE(SCPI_GatePassesUncounted(SCPI_TAG_STANDBY, NULL, 0u));
}

/* The length bounds the read: libscpi's program data is not NUL-terminated,
 * and the bytes after it belong to the next command. */
TEST(standby_reads_only_len_bytes)
{
    const char buf[] = "0;SYST:POW:STAT 1";
    ASSERT_TRUE(SCPI_GatePassesUncounted(SCPI_TAG_STANDBY, buf, 1u));
    ASSERT_FALSE(SCPI_GatePassesUncounted(SCPI_TAG_STANDBY, buf, 3u));
}

/* The zero exemption belongs to the STANDBY tag only: an untagged row with
 * value 0 is still counted (refused mid-stream). */
TEST(zero_on_an_untagged_row_is_counted)
{
    ASSERT_FALSE(passes(0, "0"));
    ASSERT_FALSE(passes(0, "1"));
}

/* STREAM_OK and SESSION pass whatever the value. */
TEST(stream_ok_and_session_pass_regardless_of_value)
{
    ASSERT_TRUE(passes(SCPI_TAG_STREAM_OK, "1"));
    ASSERT_TRUE(passes(SCPI_TAG_STREAM_OK, ""));
    ASSERT_TRUE(passes(SCPI_TAG_SESSION, "5000"));
    ASSERT_TRUE(passes(SCPI_TAG_SESSION, ""));
}

/* fw#1635: SYSTem:ECHO passes mid-session only for a plain -1, decided on the
 * program data before parsing (SCPI_SetEcho). Same narrow shape as zero. */
static bool minus_one(const char *text) {
    return SCPI_GateProgramDataIsMinusOne(text, strlen(text));
}

TEST(echo_minus_one_spellings_that_pass)
{
    ASSERT_TRUE(minus_one("-1"));
    ASSERT_TRUE(minus_one(" -1"));
    ASSERT_TRUE(minus_one("-1 "));
    ASSERT_TRUE(minus_one("-01"));
    ASSERT_TRUE(minus_one("-1\r\n"));
}

TEST(echo_other_values_and_odd_spellings_are_gated)
{
    ASSERT_FALSE(minus_one(""));
    ASSERT_FALSE(minus_one("   "));
    ASSERT_FALSE(minus_one("0"));
    ASSERT_FALSE(minus_one("1"));
    ASSERT_FALSE(minus_one("2"));
    ASSERT_FALSE(minus_one("-"));
    ASSERT_FALSE(minus_one("-0"));
    ASSERT_FALSE(minus_one("-2"));
    ASSERT_FALSE(minus_one("-02"));
    ASSERT_FALSE(minus_one("-1x"));
    ASSERT_FALSE(minus_one("-10"));
    ASSERT_FALSE(minus_one("-11"));
    ASSERT_FALSE(minus_one("--1"));
    ASSERT_FALSE(minus_one("+-1"));
    ASSERT_FALSE(minus_one("-1.0"));
    ASSERT_FALSE(minus_one("-1,0"));
    ASSERT_FALSE(minus_one("- 1"));
    ASSERT_FALSE(SCPI_GateProgramDataIsMinusOne(NULL, 2));
}

TEST(echo_minus_one_reads_only_len_bytes)
{
    /* "-1" followed by a second unit the lexer did not hand over. */
    ASSERT_TRUE(SCPI_GateProgramDataIsMinusOne("-1;:SYST:ECHO 0", 2));
    ASSERT_FALSE(SCPI_GateProgramDataIsMinusOne("-1", 1));
}

int main(void)
{
    printf("#1353 standby value gate\n");
    RUN(standby_value_0_passes_mid_stream);
    RUN(standby_value_1_is_refused_mid_stream);
    RUN(standby_value_2_is_refused_mid_stream);
    RUN(standby_zero_spellings_that_pass);
    RUN(standby_non_zero_or_odd_spellings_are_refused);
    RUN(standby_reads_only_len_bytes);
    RUN(zero_on_an_untagged_row_is_counted);
    RUN(stream_ok_and_session_pass_regardless_of_value);
    RUN(echo_minus_one_spellings_that_pass);
    RUN(echo_other_values_and_odd_spellings_are_gated);
    RUN(echo_minus_one_reads_only_len_bytes);
    return TEST_SUMMARY();
}
