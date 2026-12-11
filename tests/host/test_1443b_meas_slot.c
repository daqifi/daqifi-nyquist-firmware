/*
 * test_1443b_meas_slot.c -- #1443 part (b): what MEAS:VOLT:DC? reports for
 * one analog slot.
 *
 * Compiles the REAL firmware/src/Util/MeasSlot.h, which MeasEmitSlot
 * (SCPIADC.c) calls for BOTH the single- and the all-channel form.
 * check_1443b_meas_slot_wiring.py (run in this binary's recipe) pins that:
 *   - both forms go through MeasEmitSlot, and the handler no longer tests a
 *     slot's Timestamp;
 *   - "converted" is set only by BoardData_Set(BOARDDATA_AIN_LATEST), inside
 *     the same critical section as the sample copy, in both the ISR and the
 *     task branch, and is cleared only at init.
 *
 * WHAT THIS CANNOT SEE: the reply on a device. The bench companion in
 * daqifi-python-test-suite covers that end to end, must-fail on main.
 */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "test_framework.h"
#include "MeasSlot.h"

TEST(test_disabled_is_zero_whatever_the_slot_holds) {
    /* Unchanged wire behaviour: a disabled channel answers 0, converted or
     * not. (Returning an error instead is a separate, out-of-scope question.) */
    ASSERT_EQ(MEAS_SLOT_ZERO, MeasSlot_Decide(false, false));
    ASSERT_EQ(MEAS_SLOT_ZERO, MeasSlot_Decide(false, true));
}

TEST(test_enabled_never_converted_is_nan) {
    ASSERT_EQ(MEAS_SLOT_NAN, MeasSlot_Decide(true, false));
}

TEST(test_enabled_converted_is_its_value) {
    ASSERT_EQ(MEAS_SLOT_VALUE, MeasSlot_Decide(true, true));
}

TEST(test_nan_text_is_the_scpi_value_and_parses) {
    /* SCPI-99 not-a-number: 9.91E37. Every client float parser must read the
     * text as a number (not "nan", not "NAN"), equal to 9.91e37. */
    ASSERT_TRUE(strcmp(MEAS_NAN_TEXT, "9.91E+37") == 0);
    char *end = NULL;
    double v = strtod(MEAS_NAN_TEXT, &end);
    ASSERT_TRUE(end != NULL && *end == '\0');
    ASSERT_TRUE(v == 9.91e37);
}

/* Finding B (#1443, PR #1444 HW): the old all-channel test was
 * `!enabled || Timestamp < 1 -> 0`. Idle results carry the stream timer as
 * their stamp, which is 0 before the first stream, so a REAL idle conversion
 * read as 0. Model both rules on the slot states that matter. */
typedef struct { bool enabled; bool converted; unsigned stamp; } Slot;

static MeasSlotKind old_all_channel_rule(Slot s) {
    return (!s.enabled || s.stamp < 1u) ? MEAS_SLOT_ZERO : MEAS_SLOT_VALUE;
}

TEST(test_idle_conversion_before_any_stream_is_reported) {
    Slot idle = { true, true, 0u };          /* converted at idle, stamp 0 */
    ASSERT_EQ(MEAS_SLOT_VALUE, MeasSlot_Decide(idle.enabled, idle.converted));
    /* CONTROL: the old rule hides it -- the defect this replaces. */
    ASSERT_EQ(MEAS_SLOT_ZERO, old_all_channel_rule(idle));
}

TEST(test_session_invalidated_stamp_still_reports_the_value) {
    /* Streaming_Start zeroes LATEST stamps (#533) for priming. A slot that
     * was converted keeps reporting its last value then: stale, not absent
     * ("inform on stale data"). */
    Slot primed = { true, true, 0u };
    ASSERT_EQ(MEAS_SLOT_VALUE, MeasSlot_Decide(primed.enabled, primed.converted));
}

TEST(test_never_converted_with_a_stray_stamp_is_still_nan) {
    /* The flag, not the stamp, decides: a non-zero stamp on a slot no
     * conversion ever wrote cannot make it look real. */
    Slot ghost = { true, false, 123u };
    ASSERT_EQ(MEAS_SLOT_NAN, MeasSlot_Decide(ghost.enabled, ghost.converted));
}

int main(void) {
    printf("\n=== #1443(b) MEAS slot reporting ===\n");
    RUN(test_disabled_is_zero_whatever_the_slot_holds);
    RUN(test_enabled_never_converted_is_nan);
    RUN(test_enabled_converted_is_its_value);
    RUN(test_nan_text_is_the_scpi_value_and_parses);
    RUN(test_idle_conversion_before_any_stream_is_reported);
    RUN(test_session_invalidated_stamp_still_reports_the_value);
    RUN(test_never_converted_with_a_stray_stamp_is_still_nan);
    return TEST_SUMMARY();
}
