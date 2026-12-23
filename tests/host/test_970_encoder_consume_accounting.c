/* ==========================================================================
 * test_970_encoder_consume_accounting.c -- issue #970
 *
 * WHAT IS UNDER TEST
 *
 * Two related defects, both in the encoder <-> streaming.c contract:
 *
 * PART 1 -- streaming.c's `encoded == 0` booking arm (Streaming_Tasks,
 * services/streaming.c). Pre-fix it read (paraphrased):
 *
 *     if (encoded == 0) {
 *         gStreamStats.encoderFailures++;
 *         gStreamStats.encoderDroppedSamples++;   // "each encode pops
 *                                                  // exactly one, #297"
 *         ...
 *     }
 *
 * That comment is false for csv_Encode and Json_Encode: an encode call that
 * returns 0 bytes can have popped ZERO samples (buffer momentarily full --
 * the sample is still queued and is retried, successfully, on a later call)
 * just as often as it popped one. The pre-fix arm booked "1 dropped" on
 * EVERY zero return regardless, so a sustained buffer-full condition that
 * never actually lost a sample still made EncoderDroppedSamples climb
 * without bound, once per retry.
 *
 * The fix (this PR) removes the encoderDroppedSamples++ from the arm
 * entirely -- it now books only the EVENT (encoderFailures, a byte count of
 * zero, nothing else) -- and gives encoders a new, narrow entry point,
 * Streaming_ReportEncoderSampleLoss(n), that ONLY a site which has already
 * popped-and-will-not-emit a sample may call. Json_Encode's one genuine
 * loss site (the oversize-sample drop arm, JSON_Encoder.c) now calls it.
 *
 * PART 2 (RETIRED by #1570) -- JSON_Encoder.c's DIO element loop, which
 * committed output only for elements it had popped from the digital queue.
 * #1570 retired that queue: a tick's digital value rides in its analog set
 * and is written inside the set's own object, which is committed only after
 * the set's successful pop (the #164 treatment). There is no separate digital
 * pop left to test; git history holds the old cases.
 *
 * HOW IT IS TESTED
 *
 * Neither streaming.c nor JSON_Encoder.c is a host-test candidate --
 * streaming.c pulls FreeRTOS, libscpi and the whole board/driver graph;
 * JSON_Encoder.c pulls state/board/BoardConfig.h -> Harmony's
 * configuration.h/definitions.h (see tests/host/README.md's note on
 * JSON_StringEscape.h having been split OUT of this same file for exactly
 * this reason). So, like test_943_bench_stall_bound.c, this file
 * RE-IMPLEMENTS the two relevant loop SHAPES (old vs new) against injected
 * mocks and compares their verdicts on identical inputs. The Makefile
 * target greps the real sources and fails the build if the guarantees this
 * file's re-implementation depends on have drifted -- see the Makefile for
 * exactly what is pinned and why.
 *
 * FIDELITY -- what is and is not modelled
 *
 * Part 1's mock reduces each encode call to the three facts streaming.c's
 * arm and the encoder's own report call actually depend on: the byte count
 * returned, and (for the encoder's own internal bookkeeping) how many
 * samples it knowingly destroyed this call. It does not model buffer
 * layout, snprintf, or any encoding format.
 * ========================================================================== */

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdbool.h>
#include "test_framework.h"

/* ==========================================================================
 * PART 1 -- streaming.c's `encoded == 0` booking arm
 * ========================================================================== */

typedef struct {
    size_t   bytesReturned;    /* what the encode call returned this tick */
    uint32_t samplesDestroyed; /* what the encoder itself knows it consumed
                                 * and will never emit -- 0 for every branch
                                 * except Json_Encode's oversize-drop arm */
} EncodeCallOutcome;

typedef struct {
    uint32_t encoderFailures;
    uint32_t encoderDroppedSamples;
} MockStreamStats;

/* Pre-fix streaming.c: assumed the return value alone determines cardinality
 * ("each encode pops exactly one, #297"). Mirrors the deleted
 * `gStreamStats.encoderDroppedSamples++` inside the `encoded == 0` arm. */
static void old_shape_process_call(MockStreamStats *stats, EncodeCallOutcome call) {
    if (call.bytesReturned == 0) {
        stats->encoderFailures++;
        stats->encoderDroppedSamples++;
    }
}

/* Post-fix streaming.c + the encoder's own Streaming_ReportEncoderSampleLoss
 * call. The report happens as a side effect of the encoder call itself (it
 * runs from inside Json_Encode, before Json_Encode returns) -- modelled here
 * as unconditional on `bytesReturned`, because in the one real branch that
 * uses it (JSON_Encoder.c's oversize-drop arm) the report and the eventual
 * zero return both originate in the same encoder call, but are two
 * independent facts about it. The `encoded == 0` arm itself never touches
 * encoderDroppedSamples any more. */
static void new_shape_process_call(MockStreamStats *stats, EncodeCallOutcome call) {
    if (call.samplesDestroyed > 0) {
        stats->encoderDroppedSamples += call.samplesDestroyed; /* Streaming_ReportEncoderSampleLoss */
    }
    if (call.bytesReturned == 0) {
        stats->encoderFailures++;
        /* #970: no encoderDroppedSamples++ here. */
    }
}

/* Sustained buffer-full: K consecutive zero-byte, zero-destroyed calls (the
 * common CSV/JSON case -- the sample never fits THIS call's room, but is
 * still queued and is not lost). Old shape must have fabricated K drops for
 * zero real loss; new shape must report exactly zero. */
TEST(test_accounting_buffer_full_no_fabrication) {
    const int K = 7;
    MockStreamStats oldStats = {0}, newStats = {0};
    EncodeCallOutcome bufferFull = { .bytesReturned = 0, .samplesDestroyed = 0 };

    for (int i = 0; i < K; i++) {
        old_shape_process_call(&oldStats, bufferFull);
        new_shape_process_call(&newStats, bufferFull);
    }

    /* Both shapes correctly see K failure EVENTS -- that part was never wrong. */
    ASSERT_EQ(oldStats.encoderFailures, K);
    ASSERT_EQ(newStats.encoderFailures, K);

    /* This is the #970 defect: the old shape claims K samples were lost when
     * NONE were (the sample is still queued and gets encoded once room
     * frees up -- modelled by the eventual real send below). The new shape
     * must not fabricate any loss. */
    ASSERT_EQ(oldStats.encoderDroppedSamples, K);
    ASSERT_EQ(newStats.encoderDroppedSamples, 0);

    /* The retained sample is finally encoded successfully -- confirms it was
     * never actually gone, which is what makes the old shape's K wrong
     * rather than merely a different valid interpretation. */
    EncodeCallOutcome finallySent = { .bytesReturned = 42, .samplesDestroyed = 0 };
    old_shape_process_call(&oldStats, finallySent);
    new_shape_process_call(&newStats, finallySent);
    ASSERT_EQ(oldStats.encoderFailures, K);      /* unchanged: non-zero return */
    ASSERT_EQ(newStats.encoderFailures, K);
    ASSERT_EQ(oldStats.encoderDroppedSamples, K); /* still wrong -- never corrected */
    ASSERT_EQ(newStats.encoderDroppedSamples, 0); /* still right */
}

/* Json_Encode's ONE genuine loss site (oversize sample that can never fit
 * any buffer -- the drop arm pops+frees it and returns 0). Both shapes must
 * report exactly 1 here: the fix must not silently stop counting real
 * losses along with the fabricated ones. */
TEST(test_accounting_oversize_drop_preserved) {
    MockStreamStats oldStats = {0}, newStats = {0};
    EncodeCallOutcome oversizeDrop = { .bytesReturned = 0, .samplesDestroyed = 1 };

    old_shape_process_call(&oldStats, oversizeDrop);
    new_shape_process_call(&newStats, oversizeDrop);

    ASSERT_EQ(oldStats.encoderFailures, 1);
    ASSERT_EQ(newStats.encoderFailures, 1);
    ASSERT_EQ(oldStats.encoderDroppedSamples, 1); /* right by coincidence pre-fix */
    ASSERT_EQ(newStats.encoderDroppedSamples, 1); /* right because the encoder said so */
}

/* ==========================================================================
 * PART 3 -- #991 falsifier 5: a DIO+PB session with a genuine encode failure.
 *
 * Operator ruling 2026-10-25 item 6 -> A: falsifier 5 is covered here, and
 * falsifier 6 is documented unreachable in the PR body.
 *
 * THE FALSIFIER. Part 1 shows the pre-fix arm FABRICATED drops on retries, and
 * the fix removes the generic `encoderDroppedSamples++`. The obvious worry is
 * that the fix traded fabricated drops for MISSED REAL ones: if a protobuf
 * encode failure destroys samples and nothing books them, the removal has
 * hidden a real loss. So this drives the DIO+PB booking arm with a genuine
 * encode failure and asserts the loss is counted.
 *
 * IT IS NOT A HYPOTHETICAL. NanoPB_Encoder.c has two reporting arms, and the
 * numbers below are read from them, not invented:
 *
 *   :1662  AIN message encode failure. Its own comment: "exactly one AIN
 *          sample dies here -- plus the DIO sample when this is the message
 *          carrying it (dioS > 0)". So it reports (dioS > 0) ? 2u : 1u.
 *   :1688  standalone DIO message encode failure -- reports 1u. Its comment
 *          records that "this arm previously had no else at all: no counter,
 *          no log."
 *
 * ⛔ AND THE PRE-FIX ARM COULD NOT HAVE COVERED THIS, which is the point the
 * :1662 comment makes and this test turns into an assertion: that function
 * "returns a NON-ZERO bufferOffset whenever an earlier message succeeded, so
 * streaming.c's `encoded == 0` arm is not even reached." When an earlier
 * message in the same batch encoded successfully, bytesReturned > 0, and the
 * pre-fix arm books NOTHING -- the loss was not understated, it was INVISIBLE.
 * The removed increment was never a substitute for reporting at the encoder.
 * ========================================================================== */

/* A PB batch outcome: bytes already emitted by EARLIER messages in the same
 * call, plus what this message's failure destroyed. The existing
 * EncodeCallOutcome models exactly this pair -- samplesDestroyed is
 * independent of bytesReturned, which is the property under test. */
TEST(test_part3_dio_pb_encode_failure_loss_is_counted) {
    struct {
        const char *what;
        EncodeCallOutcome call;
        uint32_t expectNew;   /* post-fix: exactly what died */
        uint32_t expectOld;   /* pre-fix: what the generic increment booked */
    } cases[] = {
        /* AIN-only failure, nothing emitted earlier: dioS == 0 -> reports 1.
         * The one case the pre-fix arm happened to get right. */
        { "AIN fail, first message",
          { .bytesReturned = 0, .samplesDestroyed = 1 }, 1u, 1u },

        /* ⛔ AIN+DIO failure, nothing emitted earlier: dioS > 0 -> reports 2.
         * Pre-fix books ONE for TWO destroyed samples -- understated. */
        { "AIN+DIO fail, first message",
          { .bytesReturned = 0, .samplesDestroyed = 2 }, 2u, 1u },

        /* ⛔⛔ AIN+DIO failure AFTER an earlier message succeeded. bufferOffset
         * is non-zero, so streaming.c's `encoded == 0` arm is never reached:
         * pre-fix books ZERO for two destroyed samples. INVISIBLE, not merely
         * wrong. This row is falsifier 5's core. */
        { "AIN+DIO fail, earlier message emitted",
          { .bytesReturned = 64, .samplesDestroyed = 2 }, 2u, 0u },

        /* ⛔ standalone DIO failure after an AIN message succeeded -- the
         * :1688 arm, which pre-fix had no else for at all. */
        { "standalone DIO fail, earlier message emitted",
          { .bytesReturned = 48, .samplesDestroyed = 1 }, 1u, 0u },
    };
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        MockStreamStats newStats = {0}, oldStats = {0};

        new_shape_process_call(&newStats, cases[i].call);
        old_shape_process_call(&oldStats, cases[i].call);

        /* THE FALSIFIER'S QUESTION: is the real loss counted after the fix? */
        ASSERT_EQ(newStats.encoderDroppedSamples, cases[i].expectNew);
        /* and what the pre-fix arm would have said about the same event */
        ASSERT_EQ(oldStats.encoderDroppedSamples, cases[i].expectOld);
    }

    /* ⭐ THE SUMMARY CLAIM, asserted rather than left to the reader: across a
     * DIO+PB batch where every failure is a genuine multi-sample loss, the
     * post-fix total is EXACT and the pre-fix total is short. If the fix had
     * hidden a real loss this sum would be the other way round. */
    {
        MockStreamStats newTotal = {0}, oldTotal = {0};
        uint32_t destroyed = 0;
        size_t j;

        for (j = 0; j < sizeof(cases) / sizeof(cases[0]); j++) {
            new_shape_process_call(&newTotal, cases[j].call);
            old_shape_process_call(&oldTotal, cases[j].call);
            destroyed += cases[j].call.samplesDestroyed;
        }
        ASSERT_EQ(newTotal.encoderDroppedSamples, destroyed);  /* 6 */
        ASSERT_TRUE(oldTotal.encoderDroppedSamples < destroyed);
        ASSERT_EQ(oldTotal.encoderDroppedSamples, 2u);          /* 2 of 6 */

        /* encoderFailures is unchanged by #970 and still moves on every zero
         * return -- the failure stays VISIBLE even where no sample is lost,
         * which is the half Part 1 must not have broken. */
        ASSERT_EQ(newTotal.encoderFailures, 2u);
        ASSERT_EQ(oldTotal.encoderFailures, 2u);
    }
}

int main(void) {
    RUN(test_accounting_buffer_full_no_fabrication);
    RUN(test_accounting_oversize_drop_preserved);
    RUN(test_part3_dio_pb_encode_failure_loss_is_counted);
    return TEST_SUMMARY();
}
