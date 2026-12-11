/*
 * AdcEnableMask.h -- #1427: which values the one-argument mask form of
 * ENAble:VOLTage:DC / CONFigure:ADC:CHANnel accepts; #1434: the same rule for
 * CONFigure:ADC:SINGleend, whose query reports an explicit set of bits.
 *
 * THE RULE: a mask is accepted iff every set bit is one the enable QUERY can
 * report, which also refuses every negative value. The query
 * (SCPI_ADCChanEnableGet) reports one bit per slot of the first analog
 * module's table span, and the setter passes that SAME width here, so "anything the query returns, the setter
 * accepts" holds by construction. A host that saves the query's reply and
 * sends it back later (a test's snapshot/restore) is never refused.
 *
 * Why not "every set bit is a user channel": on NQ3 the query's 16 slots are
 * the 8 AD7609 user channels followed by 8 always-on monitoring channels, so
 * a read-back such as 0xFF01 carries bits 8-15. A user-width rule would
 * refuse the device's own reply. Those bits stay accepted and ignored, as
 * before: the channels they name are always on and cannot be switched.
 *
 * Before #1427 nothing was checked: bits above the last user channel were
 * dropped, so 65536 disabled every analog channel and answered OK, and -1
 * enabled every one.
 *
 * Pure and header-only so tests/host/test_1427_adc_mask_range.c compiles the
 * exact code the device runs.
 */
#ifndef ADC_ENABLE_MASK_H
#define ADC_ENABLE_MASK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The bits a mask of `width` reportable slots can carry. NEVER bit 31: the
 * query answers with SCPI_ResultInt32, so a reply can never be negative, and
 * capping here is what refuses every negative mask below -- a negative int32_t
 * always has bit 31 set. The cap also means no shift by 31 or more. */
static inline uint32_t AdcEnableMask_ReportableBits(size_t width) {
    if (width >= 31u) {
        return 0x7FFFFFFFu;
    }
    return (1u << width) - 1u;
}

/* #1434: THE RULE itself, for a query whose reportable bits are an explicit
 * set rather than a width: true iff `mask` sets no bit outside `reportable`.
 * A caller whose set never includes bit 31 refuses every negative mask here,
 * for the reason given above. */
static inline bool AdcEnableMask_WithinBits(int32_t mask, uint32_t reportable) {
    return ((uint32_t) mask & ~reportable) == 0u;
}

/* True iff `mask` may be applied: no bit outside the `width` slots the enable
 * query reports. That refuses every negative mask too (bit 31; see above), so
 * -1 can no longer mean "every channel". */
static inline bool AdcEnableMask_InRange(int32_t mask, size_t width) {
    return AdcEnableMask_WithinBits(mask, AdcEnableMask_ReportableBits(width));
}

#endif /* ADC_ENABLE_MASK_H */
