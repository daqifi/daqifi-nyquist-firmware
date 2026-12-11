/*
 * test_1427_adc_mask_range.c -- #1427: the one-argument mask form of
 * ENAble:VOLTage:DC / CONFigure:ADC:CHANnel refuses a mask the enable query
 * could never report, and accepts every mask the query CAN report.
 *
 * Compiles the REAL firmware/src/Util/AdcEnableMask.h, which
 * ADCChanEnableSetClaimed (SCPIADC.c) calls with AdcEnableMaskWidth() -- the
 * same width SCPI_ADCChanEnableGet reports. check_1427_mask_width_wiring.py
 * (run in this binary's recipe) pins that both of them use that one helper.
 *
 * Widths are the query's, per variant (BoardConfig AInModules.Data[0].Size):
 * 16 on NQ1/NQ2 (the user channels), and 16 on NQ3 too -- there Data[0] is
 * the MC12b module, so the 16 slots are 8 AD7609 user channels plus 8
 * always-on monitoring channels, reported as bits 8-15.
 *
 * WHAT THIS CANNOT SEE: that the refusal pushes -222 and leaves the channel
 * set unchanged on a device. The bench companion test in
 * daqifi-python-test-suite covers that end to end.
 */
#include <stdint.h>
#include "test_framework.h"
#include "AdcEnableMask.h"

#define QUERY_WIDTH_NQ1 16u   /* NQ1BoardConfig.c AInModules.Data[0].Size */
#define QUERY_WIDTH_NQ3 16u   /* NQ3BoardConfig.c AInModules.Data[0].Size */
#define USER_WIDTH_NQ3   8u   /* AD7609 user channels -- NOT the query width */

/* The query's mask for a set of enabled slots, built the way
 * SCPI_ADCChanEnableGet builds it. */
static int32_t query_reply(size_t width, const int *enabled, size_t n) {
    uint32_t mask = 0u;
    for (size_t i = 0; i < width; ++i) {
        for (size_t k = 0; k < n; ++k) {
            if ((size_t) enabled[k] == i) {
                mask |= (1u << i);
            }
        }
    }
    return (int32_t) mask;
}

TEST(accepts_every_mask_the_query_can_report_nq1) {
    ASSERT_TRUE(AdcEnableMask_InRange(0, QUERY_WIDTH_NQ1));
    ASSERT_TRUE(AdcEnableMask_InRange(1, QUERY_WIDTH_NQ1));
    ASSERT_TRUE(AdcEnableMask_InRange(255, QUERY_WIDTH_NQ1));
    ASSERT_TRUE(AdcEnableMask_InRange(43759, QUERY_WIDTH_NQ1));   /* test_1179 */
    ASSERT_TRUE(AdcEnableMask_InRange(0x8000, QUERY_WIDTH_NQ1));  /* bit 15 */
    ASSERT_TRUE(AdcEnableMask_InRange(0xFFFF, QUERY_WIDTH_NQ1));  /* all 16 */
}

TEST(refuses_bits_beyond_the_query_width) {
    ASSERT_FALSE(AdcEnableMask_InRange(0x10000, QUERY_WIDTH_NQ1));  /* #1427: 65536 */
    ASSERT_FALSE(AdcEnableMask_InRange(0x10001, QUERY_WIDTH_NQ1));  /* 65537 */
    ASSERT_FALSE(AdcEnableMask_InRange(0x1FFFF, QUERY_WIDTH_NQ1));
    ASSERT_FALSE(AdcEnableMask_InRange(0x40000000, QUERY_WIDTH_NQ1));
    ASSERT_FALSE(AdcEnableMask_InRange(INT32_MAX, QUERY_WIDTH_NQ1));
    ASSERT_FALSE(AdcEnableMask_InRange(0x10000, QUERY_WIDTH_NQ3));
}

/* Every negative mask is refused, whatever the width: a negative int32_t has
 * bit 31 set, and AdcEnableMask_ReportableBits never includes bit 31. At a
 * width of 31 or more the low bits are all reportable, so the cap is the ONLY
 * thing refusing -1 and INT32_MIN there -- the last two asserts kill a mutant
 * that lets the cap return 0xFFFFFFFF. */
TEST(refuses_every_negative_mask) {
    ASSERT_FALSE(AdcEnableMask_InRange(-1, QUERY_WIDTH_NQ1));
    ASSERT_FALSE(AdcEnableMask_InRange(-2, QUERY_WIDTH_NQ1));
    ASSERT_FALSE(AdcEnableMask_InRange(-65536, QUERY_WIDTH_NQ1));
    ASSERT_FALSE(AdcEnableMask_InRange(INT32_MIN, QUERY_WIDTH_NQ1));
    ASSERT_FALSE(AdcEnableMask_InRange(INT32_MIN, 31u));
    ASSERT_FALSE(AdcEnableMask_InRange(-1, 64u));
}

/* Kills a mutant that bounds NQ3 by its USER width (8): the device's own
 * reply on NQ3 carries the always-on monitoring channels at bits 8-15, and
 * sending that reply back (a test's snapshot/restore) must be accepted. */
TEST(nq3_query_reply_round_trips) {
    const int ch0_and_monitoring[] = { 0, 8, 9, 10, 11, 12, 13, 14, 15 };
    const int32_t reply = query_reply(QUERY_WIDTH_NQ3, ch0_and_monitoring, 9u);
    ASSERT_EQ(reply, 0xFF01);
    ASSERT_TRUE(AdcEnableMask_InRange(reply, QUERY_WIDTH_NQ3));
    ASSERT_TRUE(AdcEnableMask_InRange(0xFF00, QUERY_WIDTH_NQ3));  /* all user off */
    ASSERT_FALSE(AdcEnableMask_InRange(reply, USER_WIDTH_NQ3));   /* the mutant */
}

TEST(every_query_reply_round_trips) {
    /* Every value the query can produce, for both widths, is accepted. */
    for (uint32_t v = 0u; v <= 0xFFFFu; ++v) {
        if (!AdcEnableMask_InRange((int32_t) v, QUERY_WIDTH_NQ1)
                || !AdcEnableMask_InRange((int32_t) v, QUERY_WIDTH_NQ3)) {
            ASSERT_TRUE(0 && "a reportable mask was refused");
            break;
        }
    }
    ASSERT_TRUE(AdcEnableMask_InRange(0xFFFF, QUERY_WIDTH_NQ3));
}

TEST(reportable_bits_edges) {
    ASSERT_EQ(AdcEnableMask_ReportableBits(0u), 0u);
    ASSERT_EQ(AdcEnableMask_ReportableBits(1u), 1u);
    ASSERT_EQ(AdcEnableMask_ReportableBits(16u), 0xFFFFu);
    ASSERT_EQ(AdcEnableMask_ReportableBits(30u), 0x3FFFFFFFu);
    ASSERT_EQ(AdcEnableMask_ReportableBits(31u), 0x7FFFFFFFu);
    ASSERT_EQ(AdcEnableMask_ReportableBits(48u), 0x7FFFFFFFu);  /* no shift overflow */
    ASSERT_TRUE(AdcEnableMask_InRange(0, 0u));
    ASSERT_FALSE(AdcEnableMask_InRange(1, 0u));
    ASSERT_TRUE(AdcEnableMask_InRange(INT32_MAX, 31u));
}

int main(void) {
    printf("#1427 ADC enable-mask range\n");
    RUN(accepts_every_mask_the_query_can_report_nq1);
    RUN(refuses_bits_beyond_the_query_width);
    RUN(refuses_every_negative_mask);
    RUN(nq3_query_reply_round_trips);
    RUN(every_query_reply_round_trips);
    RUN(reportable_bits_edges);
    return TEST_SUMMARY();
}
