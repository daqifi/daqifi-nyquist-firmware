/*
 * test_1485_diag_stale.c -- #1485: when the onboard monitoring snapshot is
 * stale.
 *
 * Compiles the REAL firmware/src/Util/AdcDiagStale.h, which both reporters of
 * that snapshot call: SCPI_DiagADCGet (SYSTem:DIAGnostic:ADC?, its STALE
 * field) and SCPI_SysInfoTextGet (SYSTem:INFo?, its stale line).
 * check_1485_diag_stale_wiring.py (run in this binary's recipe) pins that
 * both decide through it, and that neither keeps a private threshold.
 *
 * WHAT THIS CANNOT SEE: the reply on a device. The bench companion in
 * daqifi-python-test-suite covers that end to end (standby, AGE past the
 * threshold -> STALE=1), and it fails on the firmware before this change.
 */
#include <stdbool.h>
#include <stdio.h>
#include "test_framework.h"
#include "AdcDiagStale.h"

TEST(test_fresh_snapshot_is_not_stale) {
    ASSERT_FALSE(AdcDiag_IsStale(0L, false));
    ASSERT_FALSE(AdcDiag_IsStale(ADC_DIAG_STALE_AGE_SEC - 1L, false));
}

TEST(test_threshold_is_inclusive_and_is_infos_two_seconds) {
    /* SYSTem:INFo? has always printed its stale line at `ageSec >= 2`. */
    ASSERT_EQ(2L, ADC_DIAG_STALE_AGE_SEC);
    ASSERT_TRUE(AdcDiag_IsStale(ADC_DIAG_STALE_AGE_SEC, false));
}

TEST(test_standby_ages_are_stale) {
    /* The census on #1485 measured AGE=14..56 and AGE=394 in standby, each
     * reported with STALE=0. */
    ASSERT_TRUE(AdcDiag_IsStale(14L, false));
    ASSERT_TRUE(AdcDiag_IsStale(56L, false));
    ASSERT_TRUE(AdcDiag_IsStale(394L, false));
}

TEST(test_no_scan_since_boot_is_stale) {
    ASSERT_TRUE(AdcDiag_IsStale(-1L, false));
}

TEST(test_obdiag_off_stream_is_stale_at_any_age) {
    /* The one case STALE covered before #1485, kept. */
    ASSERT_TRUE(AdcDiag_IsStale(0L, true));
    ASSERT_TRUE(AdcDiag_IsStale(-1L, true));
    ASSERT_TRUE(AdcDiag_IsStale(394L, true));
}

/* CONTROL: main's rule for DIAG:ADC? (STALE only for the OBDiag=0 stream)
 * gets every standby case wrong; the new rule gets every one right. */
static bool old_diag_rule(long ageSec, bool diagFrozen) {
    (void)ageSec;
    return diagFrozen;
}

TEST(test_control_main_rule_misses_standby) {
    const long standby[] = { 2L, 14L, 56L, 394L, -1L };
    for (unsigned i = 0; i < sizeof(standby) / sizeof(standby[0]); i++) {
        ASSERT_FALSE(old_diag_rule(standby[i], false));
        ASSERT_TRUE(AdcDiag_IsStale(standby[i], false));
    }
}

int main(void) {
    printf("\n=== #1485 monitoring snapshot staleness ===\n");
    RUN(test_fresh_snapshot_is_not_stale);
    RUN(test_threshold_is_inclusive_and_is_infos_two_seconds);
    RUN(test_standby_ages_are_stale);
    RUN(test_no_scan_since_boot_is_stale);
    RUN(test_obdiag_off_stream_is_stale_at_any_age);
    RUN(test_control_main_rule_misses_standby);
    return TEST_SUMMARY();
}
