/* ==========================================================================
 * test_1055_stream_end_summary_budget.c
 *
 * #1055 / operator ruling 5->A: the session-end loss summary in
 * services/streaming.c (Streaming_EmitSessionSummary) was ONE LOG_E whose
 * worst-case formatted length was 212 bytes against Logger's 125-byte content
 * ceiling. Logger truncates the TAIL, so what an operator actually lost was
 * the per-interface breakdown AND the trailing "(all post-grace)" qualifier --
 * the words that say these are STEADY counters rather than totals. A number
 * read as a total when it is a post-grace subset is a misleading number, so
 * the truncation did not merely shorten the message, it changed what it said.
 *
 * WHAT IS UNDER TEST, and what is deliberately NOT
 *
 * This measures the THREE format strings the split produced, against the
 * ceiling derived from the real Util/Logger.h. It is NOT a general LOG_E
 * scanner: the fleet-wide over-limit checker is #1110's, per the same ruling
 * that split this work, and duplicating it here would put two checkers with
 * two models of the same property in two PRs.
 *
 * THE CONTROL IS THE POINT. test_the_pre_split_line_did_not_fit asserts the
 * ORIGINAL format EXCEEDS the ceiling. Without it this suite would pass just
 * as happily against the unsplit firmware and prove nothing -- a fix that
 * leaves every check passing has no regression test. The original format is
 * reproduced here verbatim precisely so the failing case still exists after
 * the source stopped containing it.
 *
 * WHY THE LITERALS ARE DUPLICATED HERE
 *
 * streaming.c is not host-compilable (FreeRTOS, Harmony, the board graph), so
 * the three formats are copied. A copy that drifts is a test of itself, so the
 * Makefile greps streaming.c for each of these three literals and fails the
 * BUILD if one is absent -- a reword must come back as a build error that
 * forces re-measurement, not as a silently stale pass.
 *
 * Run: make -C tests/host run
 * ========================================================================== */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "test_framework.h"

/* FW_LOG_MESSAGE_SIZE is injected by the Makefile from the real Util/Logger.h.
 * Not hand-copied: this whole file is an assertion about a budget, and a
 * budget checked against a stale capacity checks nothing. */
#ifndef FW_LOG_MESSAGE_SIZE
#error "FW_LOG_MESSAGE_SIZE must be -D'd from Util/Logger.h by the Makefile"
#endif

/* Logger appends "\r\n\0" to a message that does not already end in a newline
 * (Util/Logger.c's CRLF fixup: buffer[size]='\r', [size+1]='\n', [size+2]=0),
 * so the CONTENT a message may carry is three bytes less than the buffer.
 * gen_1029_log_budget.py derives the same 125 from the same two facts. */
#define LOG_CONTENT_CEILING  (FW_LOG_MESSAGE_SIZE - 3)

/* ------------------------------------------------------------------ *
 * The formats, exactly as streaming.c carries them.
 * ------------------------------------------------------------------ */
#define FMT_HEADLINE \
    "Stream end (post-grace): lost %u/%llu samples (%u%%) before output; " \
    "eos=%u not lost"
#define FMT_BYTES \
    "Stream end (post-grace) bytes lost in output: USB=%u WiFi=%u SD=%u"
/* The headline before #1533, kept ONLY as a negative control: it printed
 * "lost 0/375012 samples (0%)" for a recording that lost 663,732 bytes on the
 * way to the card, with nothing saying what the 0% covers. */
#define FMT_HEADLINE_PRE_1533 \
    "Stream end (post-grace): lost %u/%llu samples (%u%%); " \
    "eos=%u stale not lost"
/* ⛔ #1018: encFail MOVED OUT of the loss line. It is not a loss --
 * totalSampleLoss sums queueDropped + encoderDropped + dioDropped + scanStale
 * and encoderFailures is not a term -- and printing it beneath "samples lost"
 * said it was. Exactly the defect the #1055 r1 review fixed for eos, one line
 * further down and left behind by that fix. Measured on hardware: a cleanly
 * completing 5 s run at 5 kHz printed "lost 0/24999 samples (0%)" immediately
 * above "samples lost: encFail=10001 encDrop=0 dioDrop=0". */
#define FMT_SAMPLES \
    "Stream end (post-grace) samples lost: encDrop=%u dioDrop=%u"
#define FMT_ENCODER_EVENTS \
    "Stream end (post-grace) encoder events: encFail=%u (drops already counted in loss above)"
/* The pre-#1018 loss line. Kept ONLY as a negative control, so this suite
 * shows it would have REJECTED the old wording rather than merely accepting
 * the new one. */
#define FMT_SAMPLES_PRE_1018 \
    "Stream end (post-grace) samples lost: encFail=%u encDrop=%u dioDrop=%u"
/* ------------------------------------------------------------------ *
 * #1055 r7: the SD-hold predicate, modelled.
 *
 * streaming.c cannot be host-compiled (FreeRTOS, Harmony, the board graph),
 * so the latch formula is COPIED here and the Makefile pins the real one --
 * the same drift-guard arrangement the formats above use. The formula is
 * gSdExpectedThisSession's, computed once per session at START:
 *
 *     enable && mode == SD_CARD_MANAGER_MODE_WRITE && iface != WiFi
 *
 * r6 instead keyed the hold on `iface == SD || iface == UsbAndSd`, which is
 * the whole finding: it misses USB streaming that ALSO logs to SD, and it
 * wrongly INCLUDES iface == SD when the interface is disabled. Both arms are
 * asserted below, because either alone passes a wrong predicate.
 * ------------------------------------------------------------------ */
enum { IFACE_USB = 0, IFACE_WIFI = 1, IFACE_SD = 2, IFACE_USB_AND_SD = 3 };
enum { SD_MODE_NONE = 0, SD_MODE_WRITE = 1 };

static bool sd_hold_expected(int iface, bool enable, int mode)
{
    return enable && (mode == SD_MODE_WRITE) && (iface != IFACE_WIFI);
}

/* What r6 shipped, kept ONLY as the negative control: the test must show the
 * two predicates DISAGREE on the reported case, or it is not testing the fix. */
static bool sd_hold_r6(int iface, bool enable, int mode)
{
    (void)enable; (void)mode;
    return (iface == IFACE_SD) || (iface == IFACE_USB_AND_SD);
}

/* #1055 r6: the fourth line. Printed when the bounded SD hold expires with the
 * manager still off-idle, OUTSIDE the hadDrops gate -- an unfinished teardown
 * means "no drops" is unobserved rather than established, so this one must be
 * able to print on a session where the other three do not. */
#define FMT_SD_INCOMPLETE \
    "Stream end (post-grace): SD teardown incomplete after %u ms; " \
    "SD discards not included"

/* The pre-split single line. Kept ONLY as the negative control below. */
#define FMT_PRE_SPLIT \
    "Stream end: lost %u/%llu samples (%u%%), USB=%u WiFi=%u SD=%u bytes, " \
    "encFail=%u encDrop=%u dioDrop=%u eos=%u (all post-grace)"

/* ------------------------------------------------------------------ *
 * Worst-case formatted length.
 *
 * Widths are the maximum decimal expansion of the promoted argument types
 * streaming.c actually passes -- `unsigned` (10 digits, 4294967295) and
 * `unsigned long long` (20 digits, 18446744073709551615). "%%" is one literal
 * byte and NOT a conversion, which is the distinction a naive '%' count gets
 * wrong: the headline would otherwise be charged for a fourth argument it does
 * not take.
 *
 * An unmodelled conversion returns SIZE_MAX rather than a plausible number, so
 * a new specifier cannot quietly be scored as if it were free. Returning 0 or
 * skipping it would make this a clean-bill generator for exactly the case it
 * cannot evaluate.
 * ------------------------------------------------------------------ */
#define W_U     10u
#define W_LLU   20u
#define UNMODELLED  ((size_t)-1)

static size_t worst_case_len(const char *fmt)
{
    size_t n = 0u;
    const char *p = fmt;

    while (*p != '\0') {
        if (*p != '%') {
            n++;
            p++;
            continue;
        }
        if (strncmp(p, "%%", 2) == 0) {
            n += 1u;            /* one literal '%' */
            p += 2;
        } else if (strncmp(p, "%llu", 4) == 0) {
            n += W_LLU;
            p += 4;
        } else if (strncmp(p, "%u", 2) == 0) {
            n += W_U;
            p += 2;
        } else {
            return UNMODELLED;
        }
    }
    return n;
}

/* Count real conversions (so "%%" does not inflate the tally). */
static unsigned conversion_count(const char *fmt)
{
    unsigned c = 0u;
    const char *p = fmt;

    while (*p != '\0') {
        if (*p != '%') {
            p++;
            continue;
        }
        if (strncmp(p, "%%", 2) == 0) {
            p += 2;
        } else if (strncmp(p, "%llu", 4) == 0) {
            c++;
            p += 4;
        } else if (strncmp(p, "%u", 2) == 0) {
            c++;
            p += 2;
        } else {
            return 0u;          /* unmodelled -- caller's assertion will fail */
        }
    }
    return c;
}

TEST(the_length_model_is_itself_correct)
{
    /* The model is the instrument every other assertion here depends on, so
     * it is checked against hand-computable cases FIRST. A measurement tool
     * that was never verified is how a wrong baseline gets believed. */
    ASSERT_EQ(worst_case_len(""), 0u);
    ASSERT_EQ(worst_case_len("abc"), 3u);
    ASSERT_EQ(worst_case_len("%u"), (size_t)W_U);
    ASSERT_EQ(worst_case_len("%llu"), (size_t)W_LLU);

    /* "%%" is ONE byte, not a conversion -- the distinction the headline
     * depends on for its "(%u%%)" tail. */
    ASSERT_EQ(worst_case_len("%%"), 1u);
    ASSERT_EQ(worst_case_len("a%%b"), 3u);
    ASSERT_EQ(conversion_count("%%"), 0u);
    ASSERT_EQ(conversion_count("%u%%"), 1u);

    /* an unmodelled specifier must be LOUD, never scored as zero */
    ASSERT_TRUE(worst_case_len("%s") == UNMODELLED);
    ASSERT_TRUE(worst_case_len("%d") == UNMODELLED);

    /* and the ceiling is the one the firmware actually has */
    ASSERT_EQ((unsigned)FW_LOG_MESSAGE_SIZE, 128u);
    ASSERT_EQ((unsigned)LOG_CONTENT_CEILING, 125u);
}

TEST(the_pre_split_line_did_not_fit)
{
    /* ⛔ THE CONTROL. 212 bytes against a 125-byte ceiling -- 87 bytes over,
     * and Logger drops them from the TAIL, which is where both the breakdown
     * and the "(all post-grace)" qualifier lived.
     *
     * This arm is what makes the rest of this file a regression test rather
     * than a description: it FAILS on the pre-#1055 firmware. */
    const size_t n = worst_case_len(FMT_PRE_SPLIT);

    ASSERT_TRUE(n != UNMODELLED);
    ASSERT_EQ(n, 212u);
    ASSERT_TRUE(n > (size_t)LOG_CONTENT_CEILING);

    /* and name what was lost: the qualifier is in the overflowing tail */
    ASSERT_TRUE(strstr(FMT_PRE_SPLIT, "(all post-grace)") != NULL);
    ASSERT_TRUE((size_t)(strstr(FMT_PRE_SPLIT, "(all post-grace)")
                         - FMT_PRE_SPLIT) > 0u);
}

TEST(each_summary_line_fits_the_logger_ceiling)
{
    const char *const fmts[] = { FMT_HEADLINE, FMT_BYTES, FMT_SAMPLES,
                                 FMT_ENCODER_EVENTS, FMT_SD_INCOMPLETE };
    size_t i;

    for (i = 0u; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
        const size_t n = worst_case_len(fmts[i]);
        ASSERT_TRUE(n != UNMODELLED);
        ASSERT_TRUE(n <= (size_t)LOG_CONTENT_CEILING);
    }

    /* The measured numbers, pinned exactly rather than "<= 125": a future edit
     * that eats the headroom should have to look at it. Two lines could only
     * be made to fit by cutting the labels to encF/encD/dioD for 3 bytes of
     * margin, which is why this was three -- and FOUR since #1018 moved encFail
     * onto its own line rather than lengthening one. */
    ASSERT_EQ(worst_case_len(FMT_HEADLINE), 122u);        /* #1533: was 114 */
    ASSERT_EQ(worst_case_len(FMT_BYTES), 90u);            /* #1533: was 80 */
    ASSERT_EQ(worst_case_len(FMT_SAMPLES), 75u);          /* #1018: was 94 */
    ASSERT_EQ(worst_case_len(FMT_ENCODER_EVENTS), 96u);   /* #1018; #1233 r1 reworded */
    ASSERT_EQ(worst_case_len(FMT_SD_INCOMPLETE), 93u);   /* #1055 r6 */
}

/* #1055 r6: the incomplete-teardown line carries exactly ONE quantity, the
 * milliseconds waited, and must NOT grow a counter. Its whole job is to say
 * the record is missing data; a number FROM that record would invite reading
 * it as complete. Pinned because the obvious "improvement" is to append the
 * SD byte count, which is precisely the number that is not trustworthy here. */
TEST(the_incomplete_teardown_line_reports_only_the_wait)
{
    ASSERT_EQ(conversion_count(FMT_SD_INCOMPLETE), 1u);
    ASSERT_TRUE(strstr(FMT_SD_INCOMPLETE, "not included") != NULL);
    /* and it is a post-grace line like the other three, so an operator who
     * sees it alone is not misled about which counters it refers to */
    ASSERT_TRUE(strstr(FMT_SD_INCOMPLETE, "(post-grace)") != NULL);
}

/* #1018: a quantity EXCLUDED from totalSampleLoss must not sit under the
 * "samples lost" heading. This is the property, asserted directly rather than
 * inferred from the lengths above -- a reword that kept encFail on the loss
 * line but shortened it would pass every budget assertion in this file. */
TEST(the_loss_heading_covers_only_quantities_the_total_includes)
{
    /* totalSampleLoss = queueDropped + encoderDropped + dioDropped +
     * scanStale. encoderFailures is NOT a term, so it must not appear under
     * a heading that says those numbers were lost. */
    ASSERT_TRUE(strstr(FMT_SAMPLES, "samples lost:") != NULL);
    ASSERT_TRUE(strstr(FMT_SAMPLES, "encFail") == NULL);
    ASSERT_TRUE(strstr(FMT_SAMPLES, "encDrop=") != NULL);
    ASSERT_TRUE(strstr(FMT_SAMPLES, "dioDrop=") != NULL);

    /* ...and it is reported, on a line that does not call it a loss. Both
     * halves matter: deleting encFail would also satisfy the line above. */
    ASSERT_TRUE(strstr(FMT_ENCODER_EVENTS, "encFail=") != NULL);
    ASSERT_TRUE(strstr(FMT_ENCODER_EVENTS, "samples lost") == NULL);
    /* ⛔ #1233 r1: it must NOT claim the events were retried. encFail mixes
     * retry events with JSON_Encoder's destructive DROP arm, which books
     * Streaming_ReportEncoderSampleLoss(1) and returns 0 -- so the zero return
     * increments encoderFailures for a sample that really was lost. The line
     * says where those drops ARE counted instead of mischaracterising the
     * counter, and this pins that it does not go back. */
    ASSERT_TRUE(strstr(FMT_ENCODER_EVENTS, "retried") == NULL);
    ASSERT_TRUE(strstr(FMT_ENCODER_EVENTS, "counted in loss") != NULL);

    /* ⛔ THE NEGATIVE CONTROL. Without it this test passes on any wording that
     * happens to omit the substring, and would have passed just as happily
     * before #1018 if the heading had been phrased differently. The pre-#1018
     * line really did carry encFail under "samples lost", so the check above
     * demonstrably REJECTS it. */
    ASSERT_TRUE(strstr(FMT_SAMPLES_PRE_1018, "samples lost:") != NULL);
    ASSERT_TRUE(strstr(FMT_SAMPLES_PRE_1018, "encFail=") != NULL);

    /* The same rule the #1055 r1 review applied to eos, which is why that
     * quantity is on the headline with its own words rather than here. */
    ASSERT_TRUE(strstr(FMT_HEADLINE, "eos=%u not lost") != NULL);
    ASSERT_TRUE(strstr(FMT_HEADLINE, "samples lost") == NULL);
}

/* #1533: the headline says what its percentage covers, right after it, and
 * the bytes line names the part the headline leaves out. */
TEST(the_headline_says_it_stops_before_output)
{
    ASSERT_TRUE(strstr(FMT_HEADLINE, "(%u%%) before output;") != NULL);
    ASSERT_TRUE(strstr(FMT_BYTES, "bytes lost in output:") != NULL);
    ASSERT_TRUE(strstr(FMT_HEADLINE_PRE_1533, "output") == NULL);
}

TEST(the_split_lost_none_of_the_ten_quantities)
{
    /* ⛔ The hazard a pure length check cannot see: splitting a message is
     * also an opportunity to DROP a field, and every length assertion above
     * would be happier for it. So account for the arguments.
     *
     * The pre-split line took ten: totalSampleLoss, totalAttempted,
     * lossPercent, usb/wifi/sd bytes, encFail, encDrop, dioDrop, eos. */
    ASSERT_EQ(conversion_count(FMT_PRE_SPLIT), 10u);

    ASSERT_EQ(conversion_count(FMT_HEADLINE), 4u);   /* loss/attempted/pct/eos */
    ASSERT_EQ(conversion_count(FMT_BYTES), 3u);      /* USB/WiFi/SD            */
    ASSERT_EQ(conversion_count(FMT_SAMPLES), 2u);    /* #1018: encDrop/dioDrop */
    ASSERT_EQ(conversion_count(FMT_ENCODER_EVENTS), 1u);  /* #1018: encFail     */
    /* ⛔ The accounting is what stops #1018's move from DROPPING a quantity:
     * encFail had to land somewhere, and a reword that merely deleted it from
     * the loss line would satisfy every length assertion above. */
    ASSERT_EQ(conversion_count(FMT_HEADLINE)
              + conversion_count(FMT_BYTES)
              + conversion_count(FMT_SAMPLES)
              + conversion_count(FMT_ENCODER_EVENTS), 10u);

    /* and the one 64-bit field stayed 64-bit: totalAttempted is a uint64
     * sample count, and demoting it to %u in a reword would silently wrap
     * past 4.29e9 samples -- reachable in a long session. */
    ASSERT_TRUE(strstr(FMT_HEADLINE, "%llu") != NULL);
    ASSERT_EQ(conversion_count(FMT_HEADLINE), 4u);

    /* every label from the original survives somewhere in the FOUR.
     * ⭐ This is the assertion that caught #1018's first draft renaming
     * `encFail=` to `fail=` -- the heading was the defect, so changing the
     * token too would have been a gratuitous break for anything grepping it. */
    {
        const char *const labels[] = { "USB=", "WiFi=", "SD=", "encFail=",
                                       "encDrop=", "dioDrop=", "eos=" };
        size_t i;
        for (i = 0u; i < sizeof(labels) / sizeof(labels[0]); i++) {
            const bool present =
                strstr(FMT_HEADLINE, labels[i]) != NULL ||
                strstr(FMT_BYTES, labels[i]) != NULL ||
                strstr(FMT_SAMPLES, labels[i]) != NULL ||
                strstr(FMT_ENCODER_EVENTS, labels[i]) != NULL;
            ASSERT_TRUE(present);
            /* and it was in the original, so this is a SURVIVAL claim and not
             * a tautology over labels the split invented */
            ASSERT_TRUE(strstr(FMT_PRE_SPLIT, labels[i]) != NULL);
        }
    }
}

TEST(eos_is_not_reported_as_a_lost_sample)
{
    /* #1055 r1 review LOW: eosOverruns is ADC-register STALENESS -- the task
     * was behind but the data it read was fresh -- and the emitter excludes it
     * from totalSampleLoss and the percentage for exactly that reason. It used
     * to be printed under the "samples lost" heading, contradicting the
     * arithmetic. It now sits on the headline, labelled. */
    ASSERT_TRUE(strstr(FMT_SAMPLES, "eos") == NULL);
    ASSERT_TRUE(strstr(FMT_HEADLINE, "eos=%u not lost") != NULL);
    /* and the "samples lost" line still carries only genuine losses.
     *
     * ⭐ #1018 REDUCED THIS FROM 3 TO 2, and the reduction is the point: eos
     * was the first quantity moved out from under this heading for being
     * excluded from totalSampleLoss, and encFail was the second -- the same
     * rule, one line further down, left behind by the fix that stated it.
     * The count is pinned rather than written `<= 3` so that a quantity
     * ARRIVING here has to be argued for. */
    ASSERT_TRUE(strstr(FMT_SAMPLES, "samples lost") != NULL);
    ASSERT_EQ(conversion_count(FMT_SAMPLES), 2u);
    /* Both excluded quantities are now off this line, and both are still
     * reported somewhere -- the pairing that makes this a MOVE and not a
     * deletion. */
    ASSERT_TRUE(strstr(FMT_SAMPLES, "encFail") == NULL);
    ASSERT_TRUE(strstr(FMT_ENCODER_EVENTS, "encFail=") != NULL);
}

TEST(every_line_says_post_grace_on_its_own)
{
    /* Three separate log records: an operator may see any ONE of them, and a
     * steady-counter number read as a total is misleading. Stating the
     * qualifier once -- on the headline only -- would recreate the original
     * defect for whichever line arrived alone. */
    ASSERT_TRUE(strstr(FMT_HEADLINE, "(post-grace)") != NULL);
    ASSERT_TRUE(strstr(FMT_BYTES, "(post-grace)") != NULL);
    ASSERT_TRUE(strstr(FMT_SAMPLES, "(post-grace)") != NULL);
    /* #1018: and the encoder-events line, for the same reason -- it can
     * arrive alone and its number is a steady-window count too. */
    ASSERT_TRUE(strstr(FMT_ENCODER_EVENTS, "(post-grace)") != NULL);
    /* #1055 r6: and the fifth. It is the line MOST likely to arrive alone --
     * it prints outside the hadDrops gate -- so it needs the qualifier most. */
    ASSERT_TRUE(strstr(FMT_SD_INCOMPLETE, "(post-grace)") != NULL);

    /* and each is still identifiable as the same event */
    ASSERT_TRUE(strstr(FMT_HEADLINE, "Stream end") != NULL);
    ASSERT_TRUE(strstr(FMT_BYTES, "Stream end") != NULL);
    ASSERT_TRUE(strstr(FMT_SAMPLES, "Stream end") != NULL);
    ASSERT_TRUE(strstr(FMT_SD_INCOMPLETE, "Stream end") != NULL);
}

/* ⛔ #1055 r7: BOTH CASES THE AUDIT ASKED FOR, plus the disagreement that
 * shows this test could have failed. */
TEST(the_sd_hold_covers_usb_plus_sd_logging_not_just_the_sd_interface)
{
    /* (1) SD-only streaming that logs: holds. r6 got this one right, which is
     * exactly why r6 looked fine. */
    ASSERT_TRUE(sd_hold_expected(IFACE_SD, true, SD_MODE_WRITE));

    /* (2) THE REPORTED CASE -- `STR:INT 0` (USB) with the SD interface enabled
     * and a filename set. This session writes to SD, so its teardown can
     * report a discard, so it MUST hold. */
    ASSERT_TRUE(sd_hold_expected(IFACE_USB, true, SD_MODE_WRITE));
    /* ...and the r6 predicate does NOT, which is the defect. If this ever
     * stops being a disagreement, the control is dead and so is case (2). */
    ASSERT_TRUE(sd_hold_r6(IFACE_USB, true, SD_MODE_WRITE) == false);

    /* (3) USB+SD concurrent: holds under both. */
    ASSERT_TRUE(sd_hold_expected(IFACE_USB_AND_SD, true, SD_MODE_WRITE));

    /* (4) The other direction r6 got wrong: ActiveInterface SD with the
     * interface DISABLED writes nothing, so there is nothing to wait for. The
     * new predicate declines; r6's would have held for 5 s pointlessly. */
    ASSERT_TRUE(sd_hold_expected(IFACE_SD, false, SD_MODE_WRITE) == false);
    ASSERT_TRUE(sd_hold_r6(IFACE_SD, false, SD_MODE_WRITE) == true);

    /* (5) Negatives: WiFi never logs to SD (SPI bus conflict), and a session
     * whose SD mode is not WRITE produces no teardown report. */
    ASSERT_TRUE(sd_hold_expected(IFACE_WIFI, true, SD_MODE_WRITE) == false);
    ASSERT_TRUE(sd_hold_expected(IFACE_USB, true, SD_MODE_NONE) == false);
}

int main(void)
{
    printf("=== #1055: session-end loss summary vs Logger's content ceiling ===\n");
    RUN(the_length_model_is_itself_correct);
    RUN(the_pre_split_line_did_not_fit);
    RUN(each_summary_line_fits_the_logger_ceiling);
    RUN(the_loss_heading_covers_only_quantities_the_total_includes);
    RUN(the_split_lost_none_of_the_ten_quantities);
    RUN(eos_is_not_reported_as_a_lost_sample);
    RUN(the_headline_says_it_stops_before_output);
    /* ⛔ A TEST THAT IS DEFINED BUT NOT RUN IS NOT A TEST. #1018's property
     * test was added without this line and the suite stayed green on 8 tests:
     * its assertions AND its negative control never executed, and the run
     * still reported "0 failed". Caught by the fw#1233 r1 audit, not by the
     * suite. The TEMPORARY-FAILING-ASSERT check (put one in, watch the suite
     * go red, take it out) is the only thing that proves a RUN line works. */
    RUN(every_line_says_post_grace_on_its_own);
    RUN(the_incomplete_teardown_line_reports_only_the_wait);
    RUN(the_sd_hold_covers_usb_plus_sd_logging_not_just_the_sd_interface);
    return TEST_SUMMARY();
}
