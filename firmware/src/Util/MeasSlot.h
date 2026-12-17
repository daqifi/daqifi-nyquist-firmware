/* MeasSlot.h -- what MEAS:VOLT:DC? reports for one analog slot (#1443 part b).
 *
 * A slot is reported as one of three things:
 *   - ZERO   the channel is disabled. Unchanged wire behaviour: 0.
 *   - NAN    the channel is enabled but its slot has not held a real
 *            conversion since boot or the last power-up (#1485). Reported as
 *            the SCPI not-a-number value (MEAS_NAN_TEXT), so a reading that
 *            does not exist yet can no longer be mistaken for 0 V.
 *   - VALUE  the slot's latest conversion.
 *
 * "Converted" is a per-slot flag set by the one writer of conversion results
 * (BoardData_Set(BOARDDATA_AIN_LATEST)), never by a timestamp. The all-channel
 * form used to test `Timestamp < 1`, but idle results are stamped with the
 * stream timer, which is 0 until the first stream -- so a real idle conversion
 * read as 0 there. The flag does not depend on streaming at all.
 *
 * Pure and header-only so the host tests compile it directly. */
#ifndef MEAS_SLOT_H
#define MEAS_SLOT_H

#include <stdbool.h>

typedef enum {
    MEAS_SLOT_ZERO = 0,
    MEAS_SLOT_NAN,
    MEAS_SLOT_VALUE
} MeasSlotKind;

/* The SCPI-99 not-a-number value, as text: emitted the same way at every
 * VoltagePrecision (precision 0 would otherwise clamp it to INT32_MAX mV). */
#define MEAS_NAN_TEXT "9.91E+37"

static inline MeasSlotKind MeasSlot_Decide(bool enabled, bool converted) {
    if (!enabled) {
        return MEAS_SLOT_ZERO;
    }
    if (!converted) {
        return MEAS_SLOT_NAN;
    }
    return MEAS_SLOT_VALUE;
}

#endif /* MEAS_SLOT_H */
