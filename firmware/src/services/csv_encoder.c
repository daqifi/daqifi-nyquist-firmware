#define LOG_LVL LOG_LEVEL_DEBUG
#define LOG_MODULE LOG_MODULE_ENCODER
/*! @file csv_encoder.c
 * @brief CSV encoder for streaming analog and digital samples.
 *
 * Encodes sample data into a human-readable CSV format optimized for:
 * - Only outputs enabled channels (reduces file size dramatically)
 * - Self-documenting header with device info and column names
 * - Per-channel timestamps for accurate timing analysis
 * - Calibrated millivolt values for immediate use
 *
 * Uses fast integer-to-string conversion to avoid snprintf overhead
 * in the hot path (data rows). Header generation uses snprintf for
 * simplicity since it runs only once per session.
 */

#include "../services/DaqifiPB/DaqifiOutMessage.pb.h"
#include "state/data/BoardData.h"
#include "state/board/BoardConfig.h"
#include "state/runtime/BoardRuntimeConfig.h"
#include "Util/StringFormatters.h"
#include "Util/SampleEmit.h"   /* #1199 non-finite guard */
#include "Util/Logger.h"  // For LOG_E
#include "encoder.h"
#include "csv_encoder.h"
#include "../HAL/ADC.h"
#include "../HAL/TimerApi/TimerApi.h"
#include "streaming.h"
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <limits.h>  // For INT_MIN
#include <string.h>  // For strlen
#include "Util/FixedPointFmt.h"   /* #250: fast %.*f replacement */

// =============================================================================
// Fast Integer Formatting (avoids snprintf overhead in hot path)
// =============================================================================
#define MAX_UINT32_STR_LEN 11  // Max digits for uint32_t (4294967295) + null

/**
 * @brief Converts uint32 to string without snprintf overhead.
 *
 * @param value  The value to convert
 * @param buf    Output buffer pointer
 * @param rem    Remaining space in buffer
 * @return Updated buffer pointer, or NULL if insufficient space
 */
static inline char* uint32_to_str(uint32_t value, char* buf, size_t rem) {
    if (rem == 0) {
        return NULL;  // No space - signal error
    }

    if (value == 0) {
        *buf++ = '0';
        return buf;
    }

    char temp[MAX_UINT32_STR_LEN];
    int len = 0;
    while (value > 0) {
        temp[len++] = '0' + (value % 10);
        value /= 10;
    }

    // Check if we have enough space
    if ((size_t)len > rem) {
        return NULL;  // Not enough space - signal error
    }

    while (len > 0) {
        *buf++ = temp[--len];
    }

    return buf;
}

/**
 * @brief Converts signed int to string, handles INT_MIN edge case.
 *
 * @param value  The value to convert
 * @param buf    Output buffer pointer
 * @param rem    Remaining space in buffer
 * @return Updated buffer pointer, or NULL if insufficient space
 */
static inline char* int_to_str(int value, char* buf, size_t rem) {
    // Handle INT_MIN special case (-2147483648 cannot be negated safely)
    if (value == INT_MIN) {
        const char* str = "-2147483648";
        size_t len = strlen(str);  // Calculate length programmatically
        if (len > rem) {
            return NULL;  // Not enough space - signal error
        }
        while (*str) {
            *buf++ = *str++;
        }
        return buf;
    }

    if (value < 0) {
        if (rem == 0) {
            return NULL;  // No space for minus sign - signal error
        }
        *buf++ = '-';
        rem--;
        value = -value;
    }
    return uint32_to_str((uint32_t)value, buf, rem);  // Can return NULL
}

// Track whether CSV header has been sent (reset when streaming stops)
static bool csvHeaderSent = false;

// =============================================================================
// Pre-computed CSV Header Strings (stored in program memory for fast access)
// =============================================================================
// Avoids snprintf overhead during header generation - critical for minimizing
// file rotation pause at high sample rates (15kHz+).

// Metadata header prefixes
static const char CSV_HEADER_DEVICE_PREFIX[] = "# Device: ";
static const char CSV_HEADER_TICKRATE_PREFIX[] = "# Timestamp Tick Rate: ";
static const char CSV_HEADER_HZ_SUFFIX[] = " Hz\n";
static const char CSV_HEADER_UNITS_PREFIX[] = "# Units: ";   /* #1179 */

// Channel header strings are now stored in board config (csvChannelHeadersFirst/Subsequent)
// This allows board-specific naming conventions (e.g., "ain" vs "ch" prefix)

// DIO header strings
/* #619: leading single-timestamp column for the compact CSV encoding. DIO keeps
 * its OWN ts column -- a DIO sample carries an independent timestamp, so folding
 * it into the analog one would misreport it. Only the per-analog-channel columns
 * are redundant (they share one sample-set timestamp since the #115 pool). */
static const char CSV_COMPACT_TS_HEADER[] = "timestamp";
static const char CSV_DIO_HEADER_FIRST[] = "dio_ts,dio_val\n";
static const char CSV_DIO_HEADER_SUBSEQUENT[] = ",dio_ts,dio_val\n";

/**
 * @brief Fast string copy from flash to RAM (inline for zero call overhead).
 *
 * Optimized for copying static strings from program memory. Avoids strlen()
 * overhead by copying until null terminator.
 *
 * @param dst Destination pointer
 * @param src Source string (typically from flash)
 * @return Updated destination pointer
 */
static inline char* fast_strcpy(char* dst, const char* src) {
    while (*src) {
        *dst++ = *src++;
    }
    return dst;
}

static inline char* fast_strcpy_bounded(char* dst, size_t* prem, const char* src) {
    while (*src && *prem > 0) {
        *dst++ = *src++;
        (*prem)--;
    }
    return dst;
}

/*
 * CSV Format (optimized - header with metadata + enabled channels only):
 *
 * Header (sent once per session):
 * # Device: Nyquist NQ1
 * # Sample Rate: 100 Hz
 * # Units: V
 * ch0_ts,ch0_val,ch4_ts,ch4_val,ch7_ts,ch7_val,dio_ts,dio_val
 *
 * Data rows (only enabled channels):
 * 798519461,2773,798519465,2801,798519469,2795,798520000,15
 *
 * Benefits:
 * - Only outputs enabled channels (not all 16)
 * - Self-documenting with device info and sample rate
 * - Column names identify channel mapping
 * - Dramatically smaller files (e.g., 1 channel = 4 fields vs 34 fields)
 * - Per-channel timestamps for accuracy
 *
 * Examples:
 *
 * 1. Single channel (ch4) enabled at 100Hz:
 *    # Device: Nyquist NQ1
 *    # Sample Rate: 100 Hz
 *    ch4_ts,ch4_val,dio_ts,dio_val
 *    798519461,2773,,
 *
 * 2. Multiple channels (ch0,4,7) at 5000Hz:
 *    # Device: Nyquist NQ1
 *    # Sample Rate: 5000 Hz
 *    ch0_ts,ch0_val,ch4_ts,ch4_val,ch7_ts,ch7_val,dio_ts,dio_val
 *    798519461,2773,798519465,2801,798519469,2795,798520000,15
 *
 */

/**
 * @brief Reset CSV encoder state (call when streaming stops)
 */
void csv_ResetEncoder(void) {
    csvHeaderSent = false;
}

/**
 * @brief Generate CSV header with device metadata and column names (optimized)
 *
 * Uses pre-computed strings from flash to minimize file rotation latency.
 * Critical for maintaining data continuity at high sample rates (15kHz+).
 */
static size_t generateHeader(char *out, size_t rem, AInRuntimeArray* channelConfig,
                             bool dioEnabled, bool compact) {
    char *q = out;

    // Get board config early with NULL check
    const tBoardConfig* boardConfig = (const tBoardConfig*)BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
    if (!boardConfig) {
        LOG_E("[CSV] Board config is NULL, cannot generate header");
        return 0;  // Cannot generate header without board config
    }

    // Get variant and serial number with NULL checks
    uint8_t variant = 0;
    uint64_t serialNum = 0;
    void* pVar = BoardConfig_Get(BOARDCONFIG_VARIANT, 0);
    void* pSer = BoardConfig_Get(BOARDCONFIG_SERIAL_NUMBER, 0);
    if (pVar) variant = *(uint8_t*)pVar;
    if (pSer) serialNum = *(uint64_t*)pSer;

    if (rem < 2) return 0; // minimal safety

    // Line 1: Device name
    q = fast_strcpy_bounded(q, &rem, CSV_HEADER_DEVICE_PREFIX);
    q = fast_strcpy_bounded(q, &rem, DAQIFI_PRODUCT_NAME);
    if (rem == 0) return 0;
    *q++ = ' '; rem--;

    char* before = q;
    q = uint32_to_str(variant, q, rem);
    if (q == NULL) return 0;
    size_t written = q - before;
    if (written > rem) return 0;  // Safety check
    rem -= written;

    if (rem == 0) return 0;
    *q++ = '\n'; rem--;

    // Line 2: Serial number
    int w = snprintf(q, rem, "# Serial Number: %016llX\n", (unsigned long long)serialNum);
    if (w < 0 || (size_t)w >= rem) return 0;
    q += w; rem -= (size_t)w;

    // Line 3: Timestamp tick rate
    uint32_t tickRate = TimerApi_FrequencyGet(boardConfig->StreamingConfig.TSTimerIndex);

    q = fast_strcpy_bounded(q, &rem, CSV_HEADER_TICKRATE_PREFIX);

    before = q;
    q = uint32_to_str(tickRate, q, rem);
    if (q == NULL) return 0;
    written = q - before;
    if (written > rem) return 0;  // Safety check
    rem -= written;

    q = fast_strcpy_bounded(q, &rem, CSV_HEADER_HZ_SUFFIX);

    // Line 4 (#1179): the unit of the analog values -- raw ADC codes, integer
    // millivolts or decimal volts -- so a reader parses by declaration instead
    // of guessing from the presence of a decimal point. Same decision the row
    // emitter makes (sample_units_name mirrors its branch order).
    {
        StreamingRuntimeConfig *pUnitsCfg = BoardRunTimeConfig_Get(
                BOARDRUNTIME_STREAMING_CONFIGURATION);
        bool unitsRaw = (pUnitsCfg != NULL) ? pUnitsCfg->RawOutputMode : false;
        uint8_t unitsPrec = (pUnitsCfg != NULL) ? pUnitsCfg->VoltagePrecision : 4;
        q = fast_strcpy_bounded(q, &rem, CSV_HEADER_UNITS_PREFIX);
        q = fast_strcpy_bounded(q, &rem, sample_units_name(unitsRaw, unitsPrec));
        q = fast_strcpy_bounded(q, &rem, "\n");
    }

    // Line 5: Column headers
    const char* const* headerFirst = boardConfig->csvChannelHeadersFirst;
    const char* const* headerSubsequent = boardConfig->csvChannelHeadersSubsequent;
    if (!headerFirst || !headerSubsequent) {
        LOG_E("[CSV] Board config missing CSV column header arrays");
        return 0;  // Safety check - arrays must be initialized
    }

    bool firstCol = true;
    if (compact) {
        /* #619: one leading timestamp column, then value-only names. The
         * per-channel name is derived from the existing array rather than
         * duplicating a second 16-entry table per board variant: the entries
         * are "ain<N>_ts,ain<N>_val" (and the subsequent form only adds a
         * leading comma), so the text after the LAST comma is exactly the
         * value column name. One source of truth for channel naming. */
        q = fast_strcpy_bounded(q, &rem, CSV_COMPACT_TS_HEADER);
        firstCol = false;
        for (int i = 0; i < MAX_AIN_PUBLIC_CHANNELS; i++) {
            if (channelConfig->Data[i].IsEnabled) {
                const char* valName = strrchr(headerFirst[i], ',');
                if (valName == NULL) {
                    LOG_E("[CSV] Malformed channel header at %d", i);
                    return 0;
                }
                q = fast_strcpy_bounded(q, &rem, ",");
                q = fast_strcpy_bounded(q, &rem, valName + 1);
            }
        }
    } else {
        for (int i = 0; i < MAX_AIN_PUBLIC_CHANNELS; i++) {
            if (channelConfig->Data[i].IsEnabled) {
                const char* header = firstCol ? headerFirst[i] : headerSubsequent[i];
                q = fast_strcpy_bounded(q, &rem, header);
                firstCol = false;
            }
        }
    }

    if (dioEnabled) {
        const char* dio_header = firstCol ? CSV_DIO_HEADER_FIRST
                                          : CSV_DIO_HEADER_SUBSEQUENT;
        q = fast_strcpy_bounded(q, &rem, dio_header);
    } else {
        if (rem == 0) return 0;
        *q++ = '\n'; rem--;
    }

    return (size_t)(q - out);
}

bool csv_IsHeaderSent(void) {
    return csvHeaderSent;
}

size_t csv_GenerateHeaderToBuffer(char* buffer, size_t size) {
    if (!buffer || size < 2) return 0;
    AInRuntimeArray* channelConfig = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);
    if (!channelConfig) return 0;
    bool* pDioEnable = (bool*)BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE);
    bool dioEnabled = (pDioEnable && *pDioEnable);
    StreamingRuntimeConfig *pHdrCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    bool compact = (pHdrCfg != NULL) && (pHdrCfg->Encoding == Streaming_CsvCompact);
    size_t len = generateHeader(buffer, size - 1, channelConfig, dioEnabled, compact);
    if (len > 0 && len < size) buffer[len] = '\0';
    return len;
}

/**
 * @brief Attempts to write one data row to the output buffer.
 *
 * Writes timestamp,value pairs for all enabled analog channels and DIO.
 * Uses peek-before-pop strategy: peeks queues first to check data availability,
 * writes the row, then caller pops if successful.
 *
 * @param out           Output buffer
 * @param rem           Remaining space in buffer
 * @param state         Board data state (for DIO samples)
 * @param channelConfig Channel enable configuration
 * @param dioEnabled    Whether DIO output is enabled
 * @param hadAIN        [out] True if analog samples were available
 * @param hadDIO        [out] True if DIO samples were available
 * @return Bytes written (0 if no data or insufficient space)
 */
static size_t tryWriteRow(
    char       *out,
    size_t      rem,
    tBoardData *state,
    AInRuntimeArray* channelConfig,
    bool        dioEnabled,
    bool       *hadAIN,
    bool       *hadDIO,
    uint8_t     voltagePrecision,
    bool        rawMode,             /* #158/#270: emit raw ADC codes */
    bool        compact              /* #619: one leading ts, not one per channel */
) {
    // 1) peek queues
    AInPublicSampleList_t *ainPeek = NULL;
    *hadAIN = AInSampleList_PeekFront(&ainPeek);

    DIOSample dioPeek = {0};
    *hadDIO = DIOSampleList_PeekFront(&state->DIOSamples, &dioPeek);

    if (!*hadAIN && !*hadDIO) {
        return 0;
    }

    char *q = out;
    int   w;
    bool firstField = true;

    // Write channel timestamp,value pairs using compact channel mapping (#177).
    // Packed index j matches CSV header column order (both built from same
    // board config iteration in SCPI_StartStreaming).
    // Cache mapping pointer and fields in locals to avoid repeated global
    // pointer dereferences in the hot loop (#269).
    const AInChannelMapping* mapping = Streaming_GetChannelMapping();
    const uint8_t mapCount = mapping->count;
    const uint8_t* mapConfigIdx = mapping->configIndices;
    (void)channelConfig;  // No longer needed — mapping drives iteration

    // Clamp to the sample's own channelCount in case the mapping and the
    // sample fall out of sync (e.g. mid-session reconfig). Defensive — they
    // should always match in practice. Matches the NanoPB encoder pattern.
    uint8_t chCount = mapCount;
    if (*hadAIN && ainPeek && ainPeek->channelCount < chCount) {
        chCount = (uint8_t)ainPeek->channelCount;
    }

    /* #619: in compact mode the sample-set timestamp is written ONCE, ahead of
     * the values. Every ain<N>_ts column carried this same value (the #115 pool
     * shares one timestamp per set), so N-1 of them were pure duplication --
     * ~9 bytes x 15 channels on a 16-channel row. Written even when no analog
     * sample is present (as an empty field) so the column count per row stays
     * fixed, which is what keeps the output parseable. */
    if (compact) {
        char* p = q;
        size_t space = rem;
        if (*hadAIN && ainPeek) {
            p = uint32_to_str(ainPeek->Timestamp, p, space);
            if (p == NULL) return 0;
        }
        w = p - q;
        if (w < 0 || (size_t)w >= rem) return 0;
        q += w; rem -= w;
        firstField = false;
    }

    for (uint8_t j = 0; j < chCount; j++) {
        bool valid = *hadAIN && ainPeek && (ainPeek->validMask & (1U << j));

        if (valid) {
            // First field has no leading comma
            char* p = q;
            size_t space = rem;
            if (!firstField) {
                if (space == 0) return 0;  // Buffer exhausted
                *p++ = ',';
                space--;
            }
            if (!compact) {
                p = uint32_to_str(ainPeek->Timestamp, p, space);
                if (p == NULL) return 0;  // Buffer exhausted
                size_t used = p - q;
                space = (used < rem) ? rem - used : 0;
                if (space == 0) return 0;  // Buffer exhausted
                *p++ = ',';
                space--;
            }

            // #158/#270: raw mode emits the ADC code directly - no cal,
            // no voltage conversion, no double math (fastest path; also the
            // uncalibrated high-speed-streaming path #158 asked for).
            if (rawMode) {
                // #620: AD7609 (18-bit bipolar) negative codes are
                // sign-extended two's-complement int32 (e.g. -4096 =
                // 0xFFFFF000); emit SIGNED to match the PB sint32 raw path
                // (unsigned would misprint negatives as ~4.29e9).
                p = int_to_str((int32_t)ainPeek->Values[j], p, space);
                if (p == NULL) return 0;
            } else
            // Convert raw ADC value to voltage using the board config index
            // directly (#268/#269). Skips the O(N) channel-ID-to-index linear
            // search that ADC_ConvertToVoltage performs internally.
            if (voltagePrecision == 0) {
                // Integer millivolts (shorter output strings)
                double voltage_mv = ADC_ConvertToVoltageByIndex(
                    mapConfigIdx[j], ainPeek->Values[j]) * 1000.0;
                // #1199: the clamp this replaces let NaN reach the cast (every
                // comparison with NaN is false), which is UB.
                // sample_emit_to_int32 tests finiteness FIRST; a non-finite
                // value leaves `p` where it is, which emits an EMPTY value
                // field -- the same shape the !valid arm below already uses,
                // and the separators for this field are already written.
                int32_t mv;
                if (sample_emit_to_int32(voltage_mv, &mv)) {
                    p = int_to_str(mv, p, space);
                    if (p == NULL) return 0;
                }
            } else {
                // Volts with N decimal places.
                //
                // #250: snprintf("%.*f") here was the streaming bottleneck on
                // the path every NQ1 ships with. Measured 5ch CSV to SD at
                // 6 kHz NOCAP: precision 0 (the integer fast path above)
                // streamed every sample at ~500 KB/s, while precision 4 -- the
                // NQ1 default -- dropped 42% and managed ~300 KB/s, and NQ3's
                // default of 6 dropped 54%. Bandwidth was excluded as the
                // cause: the fast arm pushed the MOST bytes/s, and B/sample
                // rose only ~17% across the range while loss went 0% -> 54%.
                //
                // fixedfmt_to_str is byte-identical to snprintf over the whole
                // achievable domain -- tests/host/test_fixedpointfmt.c compares
                // the two exhaustively across every NQ1 code and stepped NQ3,
                // 821,880 comparisons, zero mismatches. snprintf remains the
                // fallback for anything outside that proven envelope (precision
                // above FIXEDFMT_MAX_PRECISION, out-of-range), so behaviour is
                // unchanged there rather than approximated.
                //
                // #1199: "non-finite" USED to be in that fallback list, and is
                // not any more -- it is rejected before either formatter runs.
                // fixedfmt_can_format() still returns false for it, so without
                // this guard a non-finite value fell through to snprintf and
                // printed `inf`/`nan` into the CSV. An empty field says
                // "no reading" in a format that has no literal for it.
                double voltage_v = ADC_ConvertToVoltageByIndex(
                    mapConfigIdx[j], ainPeek->Values[j]);
                if (!sample_emit_is_numeric(voltage_v)) {
                    /* Leave `p` -- empty value field, separators already
                     * written. Same shape as the !valid arm below. */
                } else
                if (fixedfmt_can_format(voltage_v, (unsigned)voltagePrecision)) {
                    /* Not named `q`: the enclosing scope already has one,
                     * and it is read as `p - q` just below. */
                    char* endp = fixedfmt_to_str(voltage_v,
                                                 (unsigned)voltagePrecision,
                                                 p, space);
                    if (endp == NULL) return 0;
                    p = endp;
                } else {
                    int n = snprintf(p, space, "%.*f", (int)voltagePrecision, voltage_v);
                    if (n < 0 || (size_t)n >= space) return 0;
                    p += n;
                }
            }

            w = p - q;
            firstField = false;
        } else {
            // No valid sample for this channel: emit empty ts,val pair
            char* p = q;
            size_t space = rem;

            if (!firstField) {
                if (space == 0) return 0;  // Buffer exhausted
                *p++ = ',';  // separator before empty ts
                space--;
            }
            if (!compact) {
                if (space < 1) return 0;  // Buffer exhausted
                *p++ = ',';  // separator between empty ts and empty val
            }

            w = p - q;
            firstField = false;
        }
        if (w < 0 || (size_t)w >= rem) return 0;
        q += w; rem -= w;
    }

    // Write DIO timestamp,value pair only if DIO is enabled
    if (dioEnabled) {
        if (*hadDIO) {
            char* p = q;
            size_t space = rem;

            if (!firstField) {
                if (space == 0) return 0;
                *p++ = ',';
                space--;
            }
            p = uint32_to_str(dioPeek.Timestamp, p, space);
            if (p == NULL) return 0;
            space = rem - (size_t)(p - q);
            if (space == 0) return 0;
            *p++ = ',';
            space--;
            p = uint32_to_str(dioPeek.Values, p, space);
            if (p == NULL) return 0;

            w = (int)(p - q);
            firstField = false;
        } else {
            // Empty DIO: emit two empty fields (ts,val) to match header columns
            char* p = q;
            if (firstField) {
                if (rem < 1) return 0;
                *p++ = ',';
            } else {
                if (rem < 2) return 0;
                *p++ = ',';
                *p++ = ',';
            }
            w = (int)(p - q);
            firstField = false;
        }
        if (w < 0 || (size_t)w >= rem) return 0;
        q += w; rem -= w;
    }
    // If DIO disabled, don't output DIO columns at all

    if (rem < 1) return 0;
    *q++ = '\n';

    return (size_t)(q - out);
}


/**
 * @brief Main CSV encoder - encodes all available samples into buffer.
 *
 * Encodes analog and DIO samples into CSV format. On first call, outputs
 * a header with device metadata and column names. Subsequent calls output
 * data rows only.
 *
 * @param state     Board data state (for DIO samples)
 * @param fields    Unused (for API compatibility with other encoders)
 * @param pBuffer   Output buffer
 * @param buffSize  Size of output buffer
 * @return Bytes written (excluding null terminator)
 */
size_t csv_Encode(
    tBoardData*       state,
    NanopbFlagsArray* fields,
    uint8_t*          pBuffer,
    size_t            buffSize
) {
    // Need at least room for '\n' + '\0'
    if (!pBuffer || buffSize < 2) {
        return 0;
    }

    // Get channel enable configuration
    AInRuntimeArray* channelConfig = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);
    if (!channelConfig) {
        return 0;
    }

    // Get DIO enable state
    bool* pDioEnable = (bool*)BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE);
    bool dioEnabled = (pDioEnable && *pDioEnable);

    // Hoist voltage precision lookup (was per-channel per-row, now once per call)
    StreamingRuntimeConfig *pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    uint8_t voltagePrecision = (pStreamCfg != NULL) ? pStreamCfg->VoltagePrecision : 4;
    /* #619: opt-in compact layout (SYST:STR:FORmat 3). Read once per call, not
     * per row. Defaults to the classic layout if the config is unavailable. */
    bool compact = (pStreamCfg != NULL) && (pStreamCfg->Encoding == Streaming_CsvCompact);

    char   *p     = (char*)pBuffer;
    const size_t maxRoom = buffSize - 1;  // reserve 1 byte up front for '\0'
    size_t  rem   = maxRoom;
    size_t  total = 0;

    /* #978 (csv_encoder twin of #164/#961's JSON fix): a call is handed the
     * FULL configured encoder buffer only when streaming.c's batch-build loop
     * is on batchIdx==0 -- packetSize resets to 0 immediately before that
     * loop, and every batchIdx>0 call passes bufferSize-packetSize with
     * packetSize already > 0 (streaming.c ~3288-3345, a zero-byte encode
     * breaks the batch). Equality with the accessor therefore means THIS
     * call already offered the most room any call will EVER offer; a
     * non-streaming caller with its own arbitrary buffer simply never
     * satisfies this and keeps today's retry-forever behaviour. Mirrors
     * JSON_Encoder.c's `fullCapacityCall` exactly -- read through the
     * accessor rather than assumed, same reasoning as there. */
    const bool fullCapacityCall =
            (buffSize == (size_t) Streaming_GetEncoderBufferSize());

    // Generate header on first call
    if (!csvHeaderSent) {
        size_t headerLen = generateHeader(p, rem, channelConfig, dioEnabled, compact);
        if (headerLen == 0) {
            // Not enough space to write header; don't emit partial data
            *p = '\0';
            return 0;
        }
        p += headerLen;
        rem -= headerLen;
        total += headerLen;
        csvHeaderSent = true;
    }

    while (1) {
        bool hadAIN = false, hadDIO = false;
        // attempt to write the next row in-place
        bool rawMode = (pStreamCfg != NULL) ? pStreamCfg->RawOutputMode : false;
        size_t rowLen = tryWriteRow(p, rem, state, channelConfig, dioEnabled, &hadAIN, &hadDIO, voltagePrecision, rawMode, compact);
        if (rowLen == 0 || rowLen > rem) {
            /* #978: distinguish "doesn't fit the room LEFT in this call"
             * (keep retrying, unchanged -- a later call gets a fresh, full
             * buffer) from "doesn't fit ANY buffer, ever, at these settings"
             * (evict it so the FIFO queue head advances instead of stalling
             * the whole CSV stream forever with no error raised).
             *
             * `rem == maxRoom` is the literal claim: this attempt already
             * had the largest room -- buffSize-1, reserving the trailing
             * '\0' -- that any call will EVER hand tryWriteRow(). Testing
             * `rem` itself (not a proxy like "nothing written yet this
             * call") leaves nothing here that could drift out of sync with
             * rem's own bookkeeping a few lines below -- the #961 round-2
             * lesson (a SEPARATE predicted threshold silently disagreed
             * with the real code by 2 bytes) does not apply to a test
             * phrased against the same variable the room actually is.
             * Unlike JSON, a CSV row has no wrapping wrapper/closer to
             * predict the cost of -- tryWriteRow() either writes the whole
             * self-contained row (including its trailing '\n') or commits
             * nothing at all, so this is the only test needed.
             *
             * The ANALOG inputs that change a row's encoded size -- voltage
             * precision, USECal/raw mode, CSV encoding/compact, and
             * chanCALM/chanCALB themselves (#885) -- are rejected
             * mid-session (SCPIInterface.c / SCPIADC.c claim-path guards),
             * so an analog row that fails this test cannot become encodable
             * later in the same session.
             *
             * The DIGITAL input is guarded too, as of #1005. This comment
             * previously recorded SCPI_GPIOEnableSet() as unguarded -- it wrote
             * BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE with a bare memcpy, took no
             * claim, and did not test whether a stream was running, while
             * csv_Encode() re-reads that flag live on every call (the
             * dioEnabled local below). PR #1011 (d71147e31) closed that:
             * SCPIDIO.c:324-334 now takes Streaming_BeginConfigChange() BEFORE
             * parsing its argument, which refuses while IsEnabled || Running
             * (streaming.c:4038-4042) and pushes SCPI_ERROR_EXECUTION_ERROR
             * (SCPIInterface.h:376). So DIO inclusion can no longer change
             * mid-session either, and a row that fails this test cannot become
             * encodable later in the session by any guarded input.
             *
             * Evicting would still be the right call even without that guard --
             * the row does not fit the configuration in force, and waiting for
             * an operator who may never disable DIO is precisely the #978
             * stall -- so this fix does not depend on the guard.
             *
             * Evict every queue head the discarded row was built from --
             * AIN, DIO, or both -- exactly as the success path consumes
             * them. A DIO row is at most ~22 bytes (two uint32_t fields) so
             * DIO is never the reachable CAUSE of an oversized row (an
             * oversized CONFigure:ADC:chanCALB value is, via tryWriteRow's
             * %.*f fallback), but it can still be a COMPONENT of one, and
             * leaving it queued re-pairs it with the next analog sample.
             *
             * KNOWN LIMIT (authority: streaming.c's `encoded == 0` arm --
             * line 3353 when read at head 495836d57, now line 3538 after
             * this PR's base refresh onto main shifted it; tracked by #970 /
             * PR #991, which replaces this accounting). It is per-CALL, not
             * per-SAMPLE: that arm increments unconditionally,
             * on the premise stated in its own comment that "each encode
             * pops exactly one". A deferred unfittable row breaks that
             * premise by popping ZERO, so a non-evicting zero-return can
             * precede the evicting one and the same discarded sample is
             * counted twice. The reachable case is the session's first
             * call, where generateHeader() has already consumed room, so
             * `rem != maxRoom` defers the eviction by one wake; it also
             * recurs whenever a fitting row precedes an oversized one
             * inside a batch. The error is ALWAYS an over-count of the
             * diagnostic EncoderDroppedSamples/EncoderFailures counters --
             * never an under-count, never an extra destroyed sample, and
             * the FIFO head still advances -- so it cannot mask loss.
             * It is NOT fixable here: the accounting lives in streaming.c
             * and is exactly what #970 / PR #991 is replacing with an
             * explicit Streaming_ReportEncoderSampleLoss(). When that
             * lands, this site must call it and the premise above should
             * be re-read. Do NOT "fix" it by evicting on fullCapacityCall
             * alone: on the header call a row that WOULD fit an empty
             * buffer can fail against the post-header remainder, so that
             * trades a counter over-count for real data loss. */
            if ((hadAIN || hadDIO) && fullCapacityCall && rem == maxRoom) {
                /* Consume EXACTLY what the success path consumes, with the
                 * same two independent `if`s (see "consume the queues"
                 * below). tryWriteRow() peeks both queues independently and
                 * writes both heads into ONE row, so both are components of
                 * the row being discarded and both must go.
                 *
                 * An earlier revision of this fix used `if (hadAIN) ... else
                 * ...`, which evicted only the analog head when a row
                 * carried both. The digital head then survived and was
                 * paired with the NEXT analog sample, shifting queue pairing
                 * for every subsequent row of the session -- silent output
                 * corruption. It was written that way to keep one row from
                 * booking two drops against streaming.c's counter; that is
                 * the wrong trade (a diagnostic over-count is recoverable,
                 * mispaired exported data is not) and the premise was wrong
                 * anyway, since that counter is per-CALL, as the comment
                 * above now records.
                 *
                 * ⛔ #1200: this used to say "one discarded row books one drop
                 * here regardless of how many queue heads composed it", and
                 * that was wrong against the contract it was citing. Each
                 * POPPED QUEUE ENTRY is a destroyed sample -- see the
                 * parameter name and doc on Streaming_ReportEncoderSampleLoss
                 * ("report samples an encoder CONSUMED and then destroyed ...
                 * a site that has already popped the queue entry"). A row
                 * carrying AIN+DIO destroys TWO samples, and the PB encoder
                 * books exactly that for the same row
                 * (`(dioS > 0) ? 2u : 1u`, NanoPB_Encoder.c). Booking one
                 * made CSV under-report against the other two encoders.
                 *
                 * Both pops discard their return deliberately, matching the
                 * success path: a failed pop (queue torn down concurrently)
                 * means nothing was evicted, which is benign -- the row was
                 * never written either, so the sample stays queued for a
                 * normal retry rather than being mis-reported as gone. */
                /* #1200: a COUNT, not a flag. Each successful pop destroyed
                 * one queued sample, and the counter's unit is samples. */
                uint32_t evictedSamples = 0u;
                if (hadAIN) {
                    AInPublicSampleList_t *evicted = NULL;
                    if (AInSampleList_PopFront(&evicted)) {
                        AInSampleList_FreeToPool(evicted);
                        evictedSamples++;
                    }
                }
                if (hadDIO) {
                    DIOSample evictedDio;
                    if (DIOSampleList_PopFront(&state->DIOSamples,
                                               &evictedDio)) {
                        evictedSamples++;
                    }
                }
                /* #970 / PR #991 (audit round 1, both legs): BOOK THE LOSS
                 * HERE. This is the call the comment above asked for -- it
                 * said "when that lands, this site must call it", and #991
                 * removed the caller-side increment in streaming.c on the
                 * premise that "an encoder that KNOWS it destroyed a sample
                 * now books it itself". This site destroys one and did not
                 * book it, so EncoderDroppedSamples and its Steady subset
                 * read ZERO through repeated real destruction -- a counter
                 * reading zero while the thing it counts is happening.
                 *
                 * ⛔ #1200: ONE PER POPPED ENTRY, not one per row. The
                 * previous revision booked one per row and said so here; the
                 * contract it cited counts SAMPLES, so a row carrying AIN+DIO
                 * destroys two and must book two. The PB encoder already does
                 * exactly that for the same row, and JSON books per entry, so
                 * CSV was the only one under-reporting -- the three now agree.
                 *
                 * GATED ON a non-zero count, so a failed pop books nothing (it
                 * never increments). The
                 * comment above is explicit that a pop failing (queue torn
                 * down concurrently) means nothing was evicted and the sample
                 * stays queued for a normal retry -- reporting there would
                 * over-count, which is the error class that comment spent
                 * its length warning about. The DIO pop's return was
                 * previously discarded with `(void)`; it is now read for
                 * exactly this decision, which is the same intent the
                 * discard had. */
                if (evictedSamples > 0u) {
                    Streaming_ReportEncoderSampleLoss(evictedSamples);
                }
                LOG_E_SESSION(LOG_SESSION_CSV_SAMPLE_TOO_LARGE,
                        "CSV: row (%u ch) does not fit a %u B encoder "
                        "buffer at precision %u - dropped",
                        (unsigned) Streaming_GetChannelMapping()->count,
                        (unsigned) buffSize, (unsigned) voltagePrecision);
            }
            break;  // no data left, row won't fit, or was just evicted
        }

        // now that it's safely written, consume the queues:
        if (hadAIN) {
            AInPublicSampleList_t *tmp = NULL;
            /* #970: fallible -- see JSON_Encoder.c's DIO loop for the reachable
             * path (a cross-task session drain on the pri-7 SCPI task). Nothing
             * has been committed yet at this point, so break: the row's bytes
             * stay unreferenced past `p`, `total` does not advance, and the row
             * is re-encoded next call. */
            if (!AInSampleList_PopFront(&tmp)) {
                break;
            }
            Streaming_NoteAinEncoded(tmp->statsEpoch);  // #1390: the row is committed
            AInSampleList_FreeToPool(tmp);  // Use object pool instead of vPortFree
        }
        if (hadDIO) {
            DIOSample tmpD;
            /* #970: deliberately NOT a rollback, and the asymmetry with the AIN
             * pop above is the reason. By here the AIN sample has already been
             * consumed and cannot be put back, so discarding the row would
             * destroy it -- a worse outcome than the one this guards. A false
             * return from the 0-tick receive means the DIO element is already
             * gone from the queue, so committing the row ships it once and
             * loses nothing. The return is read only to tell #1390 that the
             * element went into this row; a false return still commits it. */
            if (DIOSampleList_PopFront(&state->DIOSamples, &tmpD)) {
                Streaming_NoteDioEncoded(tmpD.statsEpoch);  // #1390: the row is committed
            }
        }

    
        p     += rowLen;
        rem   -= rowLen;
        total += rowLen;
    }

 
    *p = '\0';
    return total;
}

