/**
 * @file StreamingPrecisionCap.h
 * @brief Scale a byte-bound streaming cap term for the voltage precision (#1748).
 *
 * The transport cap term carries no precision input. On NQ1 it was fitted at
 * the board's default precision, 4. NQ2 and NQ3 reuse NQ1's CSV/JSON curves,
 * unmeasured on those boards, and are scaled here from their own default (NQ3
 * 6, NQ2 7), so at high precision they are under-corrected (#1759; the
 * over-admission there predates #1748, which only lowers caps). A higher
 * precision makes every CSV or JSON row longer, so the same sample rate puts
 * more bytes on the path than the term was fitted for. NQ1 16-channel CSV to SD
 * at precision 10 writes rows about 33% longer than at precision 4 under the
 * same 1,285 Hz cap (#1748).
 *
 * These helpers scale ONLY the term that stands for bytes on a path. The ADC
 * and scan terms do not depend on row length, so where one of them binds the
 * cap is left as high as it was. The SD-writer term is not scaled either: it is
 * fitted only for protobuf, which carries no formatted text, and for CSV/JSON
 * it is the ISR ceiling, a placeholder the transport term always binds under.
 * At or below the reference precision nothing changes, and in raw output mode
 * (CONF:ADC:USECal 2, integer codes) precision does not change the row at all.
 *
 * Row lengths assume 10-digit timestamps and a one-digit integer part, from
 * csv_encoder.c and JSON_Encoder.c:
 *   value     precision 0: integer millivolts, at most 4 characters;
 *             precision p >= 1: volts as "d." plus p digits, p + 2 characters
 *   CSV       n x (timestamp "," value ","), the last "," a newline
 *                                                     = n x (12 + v)
 *   compact   timestamp, n x ("," value), newline     = 11 + n x (1 + v)
 *             (so a 1-channel compact row is the 1-channel CSV row)
 *   JSON      "{\n" "\"ts\":" T ",\n\"ai\":[\n" (26 with T), n channels
 *             of {"ch":NN, "val":V},\n (19 + v), the last ",\n" stripped,
 *             then "\n]" and "\n}\n" (JSON_Encoder.c: json_WriteAinHead,
 *             json_WriteVolts, JSON_AI_CLOSE, JSON_OBJ_CLOSE)
 *                                                     = 29 + n x (19 + v)
 *   Each counts every byte the encoder writes for the row, newline included
 *   (fw#1755 audit r2: compact had left out its newline, and JSON's fixed
 *   part was 2 over). An over-count of a fixed part is not conservative: it
 *   moves the ratio toward 1 and so admits a little MORE.
 * The ratio is an estimate, not a bound, in both directions:
 *   - a wider integer part (NQ1's 24 V scale "23.99...", NQ3's sign) makes the
 *     real ratio HIGHER, so the scaled cap is a little low there;
 *   - a shorter timestamp makes it LOWER: 16-channel CSV at precision 10 with
 *     9-digit timestamps needs 1.5% less than this scales to. The 30-minute
 *     NQ1 run at precision 4 averaged 9.75 digits.
 * The on-target run at the scaled cap is the check (#1748), as it is for the
 * fitted terms themselves.
 * Compact rows are scaled against the FULL-CSV row at the reference precision,
 * because the CSV transport coefficients it shares were fitted on full rows
 * (#619).
 *
 * Header-only and dependency-free so tests/host can include it directly.
 */
#ifndef STREAMING_PRECISION_CAP_H
#define STREAMING_PRECISION_CAP_H

#include <stdint.h>

typedef enum {
    STREAMING_ROW_CSV = 0,
    STREAMING_ROW_CSV_COMPACT,
    STREAMING_ROW_JSON,
} StreamingRowKind;

/** Widest value text at @p precision: integer mV at 0, else "d." + digits. */
static inline uint32_t StreamingPrec_ValueChars(uint32_t precision) {
    return (precision == 0u) ? 4u : precision + 2u;
}

/** Longest row, in bytes, for @p n channels at @p precision. */
static inline uint32_t StreamingPrec_RowBytes(StreamingRowKind kind, uint32_t n,
                                              uint32_t precision) {
    uint32_t v = StreamingPrec_ValueChars(precision);
    switch (kind) {
        case STREAMING_ROW_CSV_COMPACT: return 11u + n * (1u + v);
        case STREAMING_ROW_JSON:        return 29u + n * (19u + v);
        case STREAMING_ROW_CSV:
        default:                        return n * (12u + v);
    }
}

/**
 * Scale a byte-bound cap term @p hz for @p precision.
 *
 * Returns @p hz unchanged when @p precision <= @p refPrecision or @p n is 0.
 * Otherwise returns hz x row(ref) / row(precision), rounded down, where
 * row(ref) is the row the term was fitted on (full CSV for compact); never
 * more than @p hz, and never 0 for a non-zero @p hz.
 */
static inline uint32_t StreamingPrec_ScaleByteTerm(uint32_t hz, StreamingRowKind kind,
                                                   uint32_t n, uint32_t precision,
                                                   uint32_t refPrecision) {
    if (precision <= refPrecision || n == 0u || hz == 0u) {
        return hz;
    }
    StreamingRowKind fittedKind =
        (kind == STREAMING_ROW_CSV_COMPACT) ? STREAMING_ROW_CSV : kind;
    uint64_t fitted = StreamingPrec_RowBytes(fittedKind, n, refPrecision);
    uint64_t now    = StreamingPrec_RowBytes(kind, n, precision);
    if (now <= fitted) {
        return hz;
    }
    uint64_t scaled = ((uint64_t)hz * fitted) / now;
    return (scaled == 0u) ? 1u : (uint32_t)scaled;
}

#endif /* STREAMING_PRECISION_CAP_H */
