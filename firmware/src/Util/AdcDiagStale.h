/* AdcDiagStale.h -- when the onboard monitoring snapshot is stale (#1485).
 *
 * The monitoring channels (rails, references, battery) are scanned together,
 * and ADC_GetLastDiagScanTick() records when a scan last completed. Two
 * commands report that snapshot: SYSTem:DIAGnostic:ADC? (AGE=<s>,STALE=<0|1>)
 * and SYSTem:INFo? (its "* Stale: last update Ns ago" line). Both decide
 * staleness here, so they cannot disagree again.
 *
 * Stale means the values are not current, whatever the reason:
 *   - no scan has completed since boot (age -1): there is nothing current;
 *   - a stream with OBDiag=0 is running, which stops the monitoring reads;
 *   - the last scan is ADC_DIAG_STALE_AGE_SEC or more old. Idle and powered,
 *     a scan completes on every ADC_Tasks pass; streaming with OBDiag=1, on
 *     every tick, and the slowest stream is 1 Hz. So healthy data is never
 *     2 s old. In standby no idle scan is triggered, and the age only grows.
 *
 * Before #1485, SYSTem:DIAGnostic:ADC? set STALE only for the OBDiag=0 case,
 * so in standby it reported STALE=0 on values frozen for minutes while its
 * own AGE climbed (measured: AGE=394, STALE=0).
 *
 * Pure and header-only so the host tests compile it directly. */
#ifndef ADC_DIAG_STALE_H
#define ADC_DIAG_STALE_H

#include <stdbool.h>

/* The threshold SYSTem:INFo? has always used for its stale line. */
#define ADC_DIAG_STALE_AGE_SEC 2L

/* ageSec: whole seconds since the last completed monitoring scan, or -1 when
 * none has completed since boot. diagFrozen: a stream with OBDiag=0 is
 * running. */
static inline bool AdcDiag_IsStale(long ageSec, bool diagFrozen) {
    if (diagFrozen) {
        return true;
    }
    if (ageSec < 0) {
        return true;
    }
    return ageSec >= ADC_DIAG_STALE_AGE_SEC;
}

#endif /* ADC_DIAG_STALE_H */
