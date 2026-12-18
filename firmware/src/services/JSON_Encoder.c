#define LOG_LVL LOG_LEVEL_DEBUG
#define LOG_MODULE LOG_MODULE_ENCODER
/*! @file JSON_Encoder.c
 *
 * This file implements the functions to manage the JSON encoder
 */

#include <string.h>

#include "../services/DaqifiPB/DaqifiOutMessage.pb.h"
#include "state/data/BoardData.h"
#include "state/board/BoardConfig.h"
#include "state/runtime/BoardRuntimeConfig.h"
#include "Util/StringFormatters.h"
#include "Util/FixedPointFmt.h"
#include "Util/IntFmt.h"
#include "Util/SampleEmit.h"   /* #1199 non-finite guard */
#include "Util/Logger.h"
#include "encoder.h"
#include "JSON_Encoder.h"
#include "../HAL/ADC.h"
#include "../HAL/TimerApi/TimerApi.h"
#include "streaming.h"
#include "services/daqifi_settings.h"
#include "JSON_StringEscape.h"

#ifndef max
#define max(x,y) x >= y ? x : y
#endif // min

//! Size of temporal buffer used for JSON encoding purposes
#define TMP_MAX_LEN                                 64
//! Temporal buffer used for JSON encoding purposes
static char tmp[ TMP_MAX_LEN ];

/* #164: the literals every closer emits, and -- for the "di" array only -- the
 * byte counts reserved against them. These replace the old ">= 65" magic
 * pre-check, which reserved a byte count with no relationship to anything it
 * was protecting.
 *
 * #164 (audit r3): an earlier revision of this comment claimed that deriving
 * each reserve from sizeof() its literal meant "a reservation and its literal
 * can never drift apart". That is FALSE, and the drift it missed is not
 * between a reserve and its literal -- it is between a reserve and the CODE it
 * predicts. The object close-out at the bottom of Json_Encode() STRIPS a
 * trailing ",\n" before writing JSON_OBJ_CLOSE, so reserving
 * JSON_OBJ_CLOSE_LEN after the ",\n"-terminated JSON_AI_CLOSE over-charged the
 * ADC commit site by exactly those 2 bytes and permanently dropped samples
 * that fit. sizeof() cannot catch that class; only having ONE implementation
 * can. The ai/object pair therefore no longer predicts -- it calls
 * json_CloseObject() in trial mode and observes the real answer.
 *
 * JSON_OBJ_CLOSE_LEN survives as a RESERVATION only inside the "di" block,
 * where the same 2-byte conservatism is harmless both times it appears: in the
 * element loop a rejected element was only peeked, so it stays queued for the
 * next call, and at the array closer the element loop has already guaranteed
 * >= 8 bytes remain, so the over-tight branch there is unreachable. Neither
 * feeds a permanent-drop decision, unlike the ADC loop's `sampleDidNotFit`. */
#define JSON_OBJ_CLOSE      "\n}\n"
#define JSON_OBJ_CLOSE_LEN  (sizeof(JSON_OBJ_CLOSE) - 1u)   /* 3 */
#define JSON_DI_CLOSE       "],\n"
#define JSON_DI_CLOSE_LEN   (sizeof(JSON_DI_CLOSE) - 1u)    /* 3 */
#define JSON_AI_CLOSE       "\n],\n"
#define JSON_AI_CLOSE_LEN   (sizeof(JSON_AI_CLOSE) - 1u)    /* 4 */

/* #959: the widest "ts" field either timestamp can produce -- "\"ts\":%u,\n"
 * with a full uint32_t. A RESERVATION only, and only inside the "di" element
 * loop, where over-reserving is harmless for the reason given above (a
 * rejected element was only peeked and stays queued). The write it reserves
 * for -- the trigger-stamp fallback after the ADC block -- does not trust it:
 * it asks json_CloseObject() in trial mode, so a drift here can cost that one
 * field, never the object. */
#define JSON_TS_FIELD_MAX       "\"ts\":4294967295,\n"
#define JSON_TS_FIELD_MAX_LEN   (sizeof(JSON_TS_FIELD_MAX) - 1u)   /* 17 */

// Track whether JSON header has been sent (reset when streaming stops)
static bool jsonHeaderSent = false;

/* #164 (audit): one-call DIO deferral -- see the note beside `deferDio` in
 * Json_Encode. Set when an ADC sample failed to fit a max-room call ONLY
 * because a committed "di":[...] had already taken room ahead of it, which is
 * the one shape that leaves the permanence test at the end of the ADC loop
 * unable to fire. It makes the next max-room call skip the DIO block so that
 * test gets the whole-buffer measurement it needs, and is spent by that call
 * whether or not it changed the answer, so it can never latch DIO off.
 * Written and read only on streaming_Task inside Json_Encode, and cleared
 * below on the SCPI task at session start -- the same single-writer plus
 * quiescent-reset discipline jsonHeaderSent already relies on there
 * (streaming.c, beside csv_ResetEncoder()). */
static bool jsonDioDeferred = false;

/* #1569: set by json_EncodeOne whenever it consumes an analog set (committed,
 * all-invalid, or dropped as oversize), so Json_Encode can tell an object that
 * consumed a set but wrote no bytes from one that found nothing to do. Same
 * single-writer discipline as the two flags above. */
static bool jsonSetConsumed = false;

/**
 * @brief Reset JSON encoder state (call when streaming stops)
 */
void json_ResetEncoder(void) {
    jsonHeaderSent = false;
    jsonDioDeferred = false;
    jsonSetConsumed = false;
}

/**
 * @brief Generate JSON metadata header with device info (sent once per session)
 *
 * Outputs a JSON object containing device metadata similar to CSV header:
 * {"meta":{"dev":"Nyquist NQ1","sn":"0123456789ABCDEF","tick_hz":1000000,"units":"V"}}
 *
 * @param out      Output buffer
 * @param buffSize Size of output buffer
 * @return Bytes written (0 on failure)
 */
static size_t generateJsonHeader(char *out, size_t buffSize) {
    if (!out || buffSize == 0) {
        return 0;
    }

    const tBoardConfig* boardConfig = (const tBoardConfig*)BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
    if (!boardConfig) {
        LOG_E("[JSON] Board config is NULL, cannot generate header");
        return 0;
    }

    uint8_t variant = 0;
    uint64_t serialNum = 0;
    void* pVar = BoardConfig_Get(BOARDCONFIG_VARIANT, 0);
    void* pSer = BoardConfig_Get(BOARDCONFIG_SERIAL_NUMBER, 0);
    if (pVar) variant = *(uint8_t*)pVar;
    if (pSer) serialNum = *(uint64_t*)pSer;

    // Get timestamp tick rate (0 = timer not initialized, indicates config problem)
    uint32_t tickRate = TimerApi_FrequencyGet(boardConfig->StreamingConfig.TSTimerIndex);

    // #1179: unit of the analog values, so a reader need not infer it.
    const StreamingRuntimeConfig *pUnitsCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    const char *units = sample_units_name(
            (pUnitsCfg != NULL) ? pUnitsCfg->RawOutputMode : false,
            (pUnitsCfg != NULL) ? pUnitsCfg->VoltagePrecision : 4);

    // Determine required size dynamically (avoids hardcoded buffer size)
    int need = snprintf(NULL, 0,
        "{\"meta\":{\"dev\":\"%s %u\",\"sn\":\"%016llX\",\"tick_hz\":%u,\"units\":\"%s\"}}\n",
        DAQIFI_PRODUCT_NAME,
        variant,
        (unsigned long long)serialNum,
        tickRate,
        units);
    if (need < 0) {
        return 0;
    }
    size_t required = (size_t)need + 1; // +1 for null terminator
    if (required > buffSize) {
        return 0;
    }

    // Generate compact JSON metadata object
    int written = snprintf(out, buffSize,
        "{\"meta\":{\"dev\":\"%s %u\",\"sn\":\"%016llX\",\"tick_hz\":%u,\"units\":\"%s\"}}\n",
        DAQIFI_PRODUCT_NAME,
        variant,
        (unsigned long long)serialNum,
        tickRate,
        units);

    if (written < 0 || (size_t)written >= buffSize) {
        return 0;
    }

    return (size_t)written;
}

bool json_IsHeaderSent(void) {
    return jsonHeaderSent;
}

size_t json_GenerateHeaderToBuffer(char* buffer, size_t size) {
    if (!buffer || size == 0) return 0;
    return generateJsonHeader(buffer, size);
}

/**
 * @brief Close the enclosing JSON object -- the ONE implementation of that
 *        sequence, used both to write the real closer and to ask whether it
 *        would still fit.
 *
 * #164 (audit r3). Rounds 1 and 2 of this PR each patched arithmetic that
 * PREDICTED this sequence's cost from the ADC commit site, and each got it
 * wrong in the direction of silent data loss. That prediction was a second,
 * independently-maintained implementation of what this function does, and it
 * never modelled the comma strip below -- so it over-charged the commit by 2
 * bytes. There is now nothing to keep in sync: the commit site runs THIS code,
 * in trial mode, and believes the answer.
 *
 * @param charBuffer  output buffer
 * @param buffSize    its total size
 * @param endIndex    index just past the object's last committed byte.
 *                    PRECONDITION endIndex <= buffSize: every caller reaches
 *                    it from a successful snprintf, which by its own
 *                    `written < size` test leaves the index inside the buffer.
 * @param trial       when true every byte this function touched is restored
 *                    before returning, so the buffer is left byte-for-byte as
 *                    it was found and the call answers only "would it fit?"
 * @param pOutIndex   may be NULL. On success set to the index just past the
 *                    closer; on failure to the POST-strip index -- which is
 *                    where the close-out's failure path has always placed its
 *                    NUL, so factoring it out preserves that shape exactly.
 * @return true if the closer fit.
 *
 * Runs on streaming_Task (task context, never an ISR). No allocation, no
 * floating point; `saved` is a 4-byte fixed local, so the added frame is
 * negligible against that task's 1392-word stack (692 measured peak).
 */
static bool json_CloseObject(char *charBuffer, size_t buffSize,
        size_t endIndex, bool trial, size_t *pOutIndex) {
    /* Every record this object can end with -- a channel entry, a DI element,
     * the array closers "\n],\n" / "],\n", or #959's fallback "ts" field --
     * ends in ",\n". Strip that comma so the object closes after the last
     * real value. */
    if (endIndex >= 2 && charBuffer[endIndex - 2] == ',') {
        endIndex -= 2;
    }
    size_t room = buffSize - endIndex;
    /* snprintf writes at most `room` bytes, and at most JSON_OBJ_CLOSE_LEN + 1
     * (the closer plus its NUL); saving the smaller of the two covers
     * everything it can modify without reading past buffSize. */
    char saved[JSON_OBJ_CLOSE_LEN + 1u] = {0};
    size_t savedLen = 0;
    size_t k;
    if (trial) {
        savedLen = (room < sizeof(saved)) ? room : sizeof(saved);
        for (k = 0; k < savedLen; k++) {
            saved[k] = charBuffer[endIndex + k];
        }
    }
    int written = snprintf(charBuffer + endIndex, room, JSON_OBJ_CLOSE);
    bool fits = !(written < 0 || written >= (int) room);
    if (trial) {
        for (k = 0; k < savedLen; k++) {
            charBuffer[endIndex + k] = saved[k];
        }
    }
    if (pOutIndex != NULL) {
        *pOutIndex = fits ? (endIndex + (size_t) written) : endIndex;
    }
    return fits;
}

/* Building blocks for the per-sample text, instead of snprintf (#1550). A NULL
 * position means "did not fit" and is passed on, so only the end is checked. */
static inline char *json_PutText(char *p, const char *end, const char *text) {
    size_t len = strlen(text);
    if (p == NULL || len > (size_t) (end - p)) {
        return NULL;
    }
    memcpy(p, text, len);
    return p + len;
}

static inline char *json_PutUint(char *p, const char *end, uint32_t value) {
    return (p == NULL) ? NULL : uint32_to_str(value, p, (size_t) (end - p));
}

/* The result snprintf would give: the length, or `room` if the text and its NUL
 * did not fit. */
static inline int json_PutEnd(char *out, size_t room, char *p) {
    if (p == NULL || p == out + room) {
        return (int) room;
    }
    *p = '\0';
    return (int) (p - out);
}

/**
 * @brief Write  "ts":<timestamp>,\n"ai":[\n , which starts a sample's values.
 * @return the length written. A result of @p room or more means it did not fit
 *         (snprintf's rule: one byte is needed for the NUL).
 */
static int json_WriteAinHead(char *out, size_t room, uint32_t timestamp) {
    const char *end = out + room;
    char *p = json_PutText(out, end, "\"ts\":");
    p = json_PutUint(p, end, timestamp);
    p = json_PutText(p, end, ",\n\"ai\":[\n");
    return json_PutEnd(out, room, p);
}

/**
 * @brief Write one channel as  {"ch":<ch>, "val":<volts>},\n  with
 *        @p precision decimals (1 or more).
 *
 * Same bytes and same result as the snprintf at the end, which costs too much
 * per channel and sample (#1550). That snprintf stays for the values
 * Util/FixedPointFmt.h does not cover.
 *
 * @param volts must be finite.
 * @return as json_WriteAinHead().
 */
static int json_WriteVolts(char *out, size_t room, uint8_t ch,
        uint8_t precision, double volts) {
    if (fixedfmt_can_format(volts, precision)) {
        const char *end = out + room;
        char *p = json_PutText(out, end, "{\"ch\":");
        p = json_PutUint(p, end, ch);
        p = json_PutText(p, end, ", \"val\":");
        if (p != NULL) {
            p = fixedfmt_to_str(volts, precision, p, (size_t) (end - p));
        }
        p = json_PutText(p, end, "},\n");
        return json_PutEnd(out, room, p);
    }
    return snprintf(out, room, "{\"ch\":%u, \"val\":%.*f},\n",
            ch, (int) precision, volts);
}

/* Writes ONE JSON object, carrying at most one analog sample set (after the
 * metadata header, on a session's first call). Json_Encode, below, is the
 * entry point and calls this until the buffer or the queues run out. */
static size_t json_EncodeOne(tBoardData* state,
        NanopbFlagsArray* fields,
        uint8_t* pBuffer, size_t buffSize) {
    int tmpLen = 0;
    char* charBuffer = (char*) pBuffer;
    size_t startIndex = 0;
    size_t initialOffsetIndex = 0;
    size_t objStart = 0;
    size_t i = 0;
    bool encodeDIO = false;
    bool encodeADC = false;
    /* #164: set only when an ARRAY of samples has been committed into THIS
     * object and not subsequently rolled back -- a "di":[...] that closed, or
     * an "ai":[...] whose sample was popped. Deliberately NOT set by the
     * scalar fields above: when the digital_data tag is absent the ADC block
     * rewinds over every one of them (see the guard after that block). */
    bool objHasPayload = false;

    if (pBuffer == NULL) {
        return 0; // Return 0 if buffer is NULL
    }

    if (buffSize < 10) {
        return 0;  // Minimum buffer size check
    }

    // Generate metadata header on first call (once per streaming session)
    if (!jsonHeaderSent) {
        size_t headerLen = generateJsonHeader(charBuffer, buffSize);
        if (headerLen == 0) {
            // Not enough space for header
            if (buffSize > 0) {
                charBuffer[0] = '\0';
            }
            return 0;
        }
        startIndex = headerLen;
        initialOffsetIndex = startIndex;
        jsonHeaderSent = true;

        // If no room left to start an object, send header now and return
        if (buffSize - startIndex <= 3) {  // Need at least "{\n" (3 bytes)
            if (buffSize > 0) {
                size_t term = startIndex < buffSize ? startIndex : (buffSize - 1);
                charBuffer[term] = '\0';
            }
            return startIndex;  // Return header bytes (valid data)
        }
    }

    // Start JSON sample object (write at current offset)
    /* #164: rollback point for the object as a whole. Any failure that would
     * leave this object open must restore startIndex to here -- never emit a
     * bare "{\n" and call it a return value. */
    objStart = startIndex;
    int objWritten = snprintf(charBuffer + startIndex, buffSize - startIndex, "{\n");
    if (objWritten < 0 || objWritten >= (int)(buffSize - startIndex)) {
        // Could not start a new JSON object; return what we have (e.g., header)
        if (buffSize > 0) {
            size_t term = startIndex < buffSize ? startIndex : (buffSize - 1);
            charBuffer[term] = '\0';
        }
        return startIndex;  // Return already-written bytes (e.g., header)
    }
    startIndex += objWritten;
    initialOffsetIndex = startIndex;

    /* #959 (adversarial audit of #1076, round 1): read the ISR-written trigger
     * stamp ONCE per call. Streaming_TimerHandler rewrites StreamTrigStamp on
     * every tick (streaming.c, via BoardData_Set) and nothing masks the timer
     * across this encode, so reading it at each use let the "di" elements'
     * ages and the "ts" they are measured back from straddle a tick. Every
     * field below that derives from the trigger stamp uses this copy. An
     * aligned 32-bit load is atomic on the PIC32MZ, so the copy cannot tear. */
    const uint32_t trigStamp = state->StreamTrigStamp;

    /* #959: whether this call asked for ADC data, needed BEFORE the fields
     * loop below: msg_time_stamp_tag is always first (streaming.c), so the
     * loop reaches the timestamp before analog_in_data_tag sets encodeADC.
     * Holds the same predicate encodeADC ends up holding. */
    bool adcRequested = false;
    bool dioRequested = false;
    for (i = 0; i < fields->Size; ++i) {
        if (fields->Data[i] == DaqifiOutMessage_analog_in_data_tag) {
            adcRequested = true;
        } else if (fields->Data[i] == DaqifiOutMessage_digital_data_tag) {
            dioRequested = true;
        }
    }

    /* #1569: which digital samples this object carries, and the stamp their
     * "di" ages are measured back from. A client times a "di" element as
     * object.ts - age, so that stamp must be the one the object's "ts"
     * carries.
     *
     * An object carries at most one analog set (the ADC block below), the
     * front of the queue, peeked here; this task is the queue's only consumer,
     * so the ADC block sees the same set. Its "ts" is that set's own stamp.
     * The "di" block takes only the front digital sample whose stamp EQUALS
     * that set's: the set's own tick. #1571 queues a tick whole or not at
     * all, analog set first, so any other front sample belongs to a set still
     * queued behind this one (this set's own was dropped on a full digital
     * queue) and waits for that set's object, as the PB encoder pairs them
     * (#1567). No set leaves without its own queued sample: one that does not
     * fit holds the set back (adcHold), an all-invalid set carries it in a
     * "di"-only object, and the DIO deferral below re-tries the very set
     * whose sample the previous call already wrote.
     * Only EQUALITY of stamps is used, never their order: a 32-bit stamp
     * cannot order samples more than half its range apart (audit round 4,
     * 51 s at the 42 MHz stamp).
     *
     * Json_Encode asks for analog_in_data and digital_data by what the two
     * queues hold when each object starts (audit round 6), and this task is
     * their only consumer, so: an object that asks for analog data finds a
     * set at this peek; and a set's own digital sample, queued with it in
     * the same producer run, is queued whenever the set is -- so an object
     * that asks for analog data and not digital has no queued digital sample
     * for its set to leave behind.
     *
     * An object that does not ask for analog data is digital-only, as before
     * #1569: the queued digital samples, aged from the trigger stamp. The
     * producer runs above this task and can land a tick mid-object (audit
     * round 5); its set is not taken here (no analog data was asked for), and
     * the "di" loop re-peeks the set queue and stops at the sample whose
     * stamp equals the front set's, as the PB encoder does ("its set landed
     * meanwhile", #1567). Every earlier digital sample belongs to a set
     * already consumed, so it goes now.
     *
     * Audit rounds 1-4 are why it is done this way. Ages measured from the
     * trigger stamp put every digital sample off by the analog backlog
     * (round 1). Digital-only objects while sets wait took no set, so at one
     * call per tick the backlog only grew (round 2). Splitting them off
     * defeated the oversize-sample recovery (round 3). Ordering by stamp
     * misread samples over 51 s old and starved the digital queue (round 4). */
    uint32_t diRef = trigStamp;
    bool diHaveSet = false;
    if (adcRequested && dioRequested) {
        AInPublicSampleList_t *pFront = NULL;
        if (AInSampleList_PeekFront(&pFront) && pFront != NULL) {
            diRef = pFront->Timestamp;
            diHaveSet = true;
        }
    }
    /* Set when the digital sample this object should carry did not fit (the
     * "di" block below): the set then waits with it, so no set leaves without
     * its own queued sample. */
    bool adcHold = false;

    for (i = 0; i < fields->Size; ++i) {
        switch (fields->Data[i]) {
            case DaqifiOutMessage_msg_time_stamp_tag:
            {
                /* #959: when analog_in_data is requested, the object's one
                 * "ts" is the ADC sample's own (#144's intent) and the ADC
                 * block writes it -- so this trigger stamp is not written at
                 * all. It used to be written here and rewound over later,
                 * which only works while nothing sits after it: a rewind can
                 * forget a TAIL, never a middle. A committed "di":[...] (its
                 * elements already popped) moved initialOffsetIndex past
                 * itself, the rewind stopped there, and this field survived
                 * as a second "ts" key that json.loads() silently drops.
                 * ADC-only output is byte-identical (the field was always
                 * rewound over). DIO-only is untouched: the field is still
                 * written, and it is the stamp the "di" elements' "ts" ages
                 * are measured back from (StreamTrigStamp - data.Timestamp,
                 * below). A call whose ADC block then commits nothing gets it
                 * back at the tail -- see the fallback after the ADC loop. */
                if (adcRequested) {
                    break;
                }
                int written = snprintf(charBuffer + startIndex,
                        buffSize - startIndex,
                        "\"ts\":%u,\n",
                        trigStamp);
                if (written < 0 || written >= (int)(buffSize - startIndex)) {
                    /* #164: this used to `return startIndex`, which emitted a
                     * bare "{\n" -- an object opened and never closed. Roll the
                     * object back and return only bytes that are complete on
                     * their own (the metadata header, or nothing at all). */
                    startIndex = objStart;
                    if (buffSize > 0) {
                        size_t term = startIndex < buffSize ? startIndex : (buffSize - 1);
                        charBuffer[term] = '\0';
                    }
                    return startIndex;
                }
                startIndex += written;
                break;
            }
            case DaqifiOutMessage_analog_in_data_tag:
                encodeADC = true;
                break;
            case DaqifiOutMessage_digital_data_tag:
                encodeDIO = true;
                break;
            case DaqifiOutMessage_device_status_tag:
                //TODO: message.device_status;
                break;
            case DaqifiOutMessage_batt_status_tag:
                //TODO: message.bat_level;
                break;
            case DaqifiOutMessage_pwr_status_tag:
                //TODO:  message.pwr_status;
                break;
            case DaqifiOutMessage_temp_status_tag:
                //TODO:  message.temp_status;
                break;
            case DaqifiOutMessage_analog_out_data_tag:
                //TODO:  message.analog_out_data[8];
                break;
            case DaqifiOutMessage_ip_addr_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                inet_ntop(AF_INET, &wifiSettings->ipAddr.Val, tmp, TMP_MAX_LEN);
                tmpLen = strlen(tmp);
                if (tmpLen > 0) {
                    /* Fixed-format dotted quad from inet_ntop() -- no character
                     * outside [0-9.] can occur, so no escaping is needed. */
                    int written = snprintf(charBuffer + startIndex,
                            buffSize - startIndex,
                            "\"ip\":\"%s\",\n",
                            tmp);
                    if (written < 0 || written >= (int)(buffSize - startIndex)) {
                        // Optional field - skip on buffer full, continue processing
                        break;
                    }
                    startIndex += written;
                }
                break;
            }
            case DaqifiOutMessage_host_name_tag:
            {
                //                WifiSettings* wifiSettings =                                
                //                        &state->wifiSettings;
                //                tmpLen = min(                                               
                //                        strlen(wifiSettings->hostName),                     
                //                        WIFI_MANAGER_DNS_CLIENT_MAX_HOSTNAME_LEN);
                //                
                //                if (tmpLen > 0)
                //                {
                //                    startIndex += snprintf(                                 
                //                        charBuffer + startIndex,                            
                //                        JSON_ENCODER_BUFFER_SIZE - startIndex,              
                //                        " \"host\"=\"%s\",\n\r",                            
                //                        wifiSettings->hostName);
                //                }

                break;
            }
            case DaqifiOutMessage_mac_addr_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                tmpLen = MacAddr_ToString(wifiSettings->macAddr.addr, tmp, TMP_MAX_LEN);
                if (tmpLen > 0) {
                    /* Fixed-format hex-and-colons from MacAddr_ToString() -- no
                     * character needing an escape can occur. */
                    int written = snprintf(charBuffer + startIndex,
                            buffSize - startIndex,
                            "\"mac\":\"%s\",\n",
                            tmp);
                    if (written < 0 || written >= (int)(buffSize - startIndex)) {
                        // Optional field - skip on buffer full, continue processing
                        break;
                    }
                    startIndex += written;
                }
                break;
            }
            case DaqifiOutMessage_ssid_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                /* #164 (Qodo catch): strlen() must not run on ssid before it
                 * is bounded -- ssid is a fixed-size field written by
                 * SCPI_SafeParamString(), which is NUL-terminating in the
                 * normal write path, but nothing here may assume that holds
                 * for every possible source (a boot-time / NVM-loaded value
                 * that never went through that setter). Calling strlen()
                 * FIRST and clamping the result SECOND still reads past the
                 * field if no NUL exists anywhere in it -- the exact
                 * over-read this fix exists to close. Scan bounded by
                 * WDRV_WINC_MAX_SSID_LEN from the start, matching the bound
                 * escape_json_string() itself already enforces on inLen. */
                tmpLen = 0;
                while (tmpLen < (int)WDRV_WINC_MAX_SSID_LEN
                        && wifiSettings->ssid[tmpLen] != '\0') {
                    tmpLen++;
                }
                if (tmpLen > 0) {
                    /* #164: the SSID is free-form. SCPI_LANSsidSet() ->
                     * SCPI_SafeParamString() does a bare memcpy with NO
                     * character validation, so a '"' or '\' in the SSID landed
                     * verbatim in the output and produced invalid JSON.
                     *
                     * Escape into the existing `tmp` scratch buffer (already
                     * used by the ip/mac cases above) rather than a new
                     * stack-local: this file's `Json_Encode` runs only on
                     * streaming_Task, whose measured peak (692 words) already
                     * sits right at the documented 2x-of-1392 margin, so ANY
                     * new stack frame narrows it (Qodo catch). TMP_MAX_LEN
                     * (64) is smaller than the theoretical worst case
                     * JSON_ESC_MAX_LEN (193, every one of 32 SSID bytes
                     * needing a full \u00XX) -- that only matters if this
                     * field is ever wired into the streaming path (it is not
                     * today, see the module-level note above) AND carries a
                     * pathological SSID; the fallback there is the same
                     * "does not fit escaped -- omit" path every optional
                     * field in this encoder already takes. */
                    size_t escLen = escape_json_string(wifiSettings->ssid,
                            (size_t)tmpLen, tmp, TMP_MAX_LEN);
                    if (escLen == 0) {
                        // Does not fit escaped - omit the optional field
                        break;
                    }
                    int written = snprintf(charBuffer + startIndex,
                            buffSize - startIndex,
                            "\"ssid\":\"%s\",\n",
                            tmp);
                    if (written < 0 || written >= (int)(buffSize - startIndex)) {
                        // Optional field - skip on buffer full, continue processing
                        break;
                    }
                    startIndex += written;
                }
                break;
            }
            case DaqifiOutMessage_digital_port_dir_tag:
                //TODO:  message.digital_port_dir;
                break;
            case DaqifiOutMessage_analog_in_port_rse_tag:
                //TODO:  message.analog_in_port_rse;
                break;
            case DaqifiOutMessage_analog_in_port_enabled_tag:
                //TODO:  message.analog_in_port_enabled;
                break;
            case DaqifiOutMessage_analog_in_port_range_tag:
                //TODO:  message.analog_in_port_range;
                break;
            case DaqifiOutMessage_analog_in_res_tag:
                //TODO:  message.analog_in_res;
                break;
            case DaqifiOutMessage_analog_out_res_tag:
                //TODO:  message.analog_out_res;
                break;
            case DaqifiOutMessage_device_pn_tag:
            {
                //TODO:  message.device_pn[32];
                break;
            }
            case DaqifiOutMessage_device_port_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                int written = snprintf(charBuffer + startIndex,
                        buffSize - startIndex,
                        "\"port\":%u,\n",
                        wifiSettings->tcpPort);
                if (written < 0 || written >= (int)(buffSize - startIndex)) {
                    // Optional field - skip on buffer full, continue processing
                    break;
                }
                startIndex += written;
                break;
            }
            case DaqifiOutMessage_wifi_security_mode_tag:
            {
                wifi_manager_settings_t* wifiSettings = &state->wifiSettings;
                int written = snprintf(charBuffer + startIndex,
                        buffSize - startIndex,
                        "\"sec\":%u,\n",
                        (unsigned int)wifiSettings->securityMode);
                if (written < 0 || written >= (int)(buffSize - startIndex)) {
                    // Optional field - skip on buffer full, continue processing
                    break;
                }
                startIndex += written;
                break;
            }
            case DaqifiOutMessage_friendly_device_name_tag:
            {
                // #14: emit the user-defined friendly name when set.
                const char* friendlyName = daqifi_settings_GetFriendlyName();
                if (friendlyName[0] == '\0') {
                    break;  // unset — omit the field
                }
                /* #164: defence in depth, in two parts.
                 *
                 * (a) daqifi_settings_FriendlyNameIsValid() (#625) already
                 * rejects '"', '\' and every byte outside 0x20..0x7E, and
                 * SetFriendlyName() clears the cache when that check fails --
                 * so nothing reaching here needs ESCAPING today. The encoder
                 * must not depend on a validator in another module staying
                 * that strict, and routing both free-form fields through one
                 * helper is what keeps them from diverging.
                 *
                 * (b) bound the length SCAN itself, mirroring the ssid_tag
                 * fix above (Qodo catch on an earlier version of this
                 * comment: it cited "CLAUDE.md #409" for a BSS-init claim
                 * that section does not make -- verified against the actual
                 * file, not memory, before rewriting this). The scan is
                 * bounded on its own merits, independent of any reset-path
                 * claim: gFriendlyDeviceName is declared as a fixed
                 * FRIENDLY_DEVICE_NAME_SIZE array, and a read of it must
                 * respect that declared bound rather than trust every
                 * possible producer of its contents to have NUL-terminated
                 * it -- the same discipline escape_json_string() itself
                 * already applies via its own inLen parameter.
                 *
                 * `tmp` (64 bytes, shared with the ip/mac/ssid cases -- see
                 * the ssid_tag comment above) is far more than the max
                 * FRIENDLY_DEVICE_NAME_SIZE-1 (31) unescaped chars this field
                 * can ever hold. */
                size_t friendlyNameLen = 0;
                while (friendlyNameLen < (size_t)(FRIENDLY_DEVICE_NAME_SIZE - 1)
                        && friendlyName[friendlyNameLen] != '\0') {
                    friendlyNameLen++;
                }
                size_t escLen = escape_json_string(friendlyName,
                        friendlyNameLen, tmp, TMP_MAX_LEN);
                if (escLen == 0) {
                    // Does not fit escaped - omit the optional field
                    break;
                }
                int written = snprintf(charBuffer + startIndex,
                        buffSize - startIndex,
                        "\"friendlyName\":\"%s\",\n",
                        tmp);
                if (written < 0 || written >= (int)(buffSize - startIndex)) {
                    // Optional field - skip on buffer full, continue processing
                    break;
                }
                startIndex += written;
                break;
            }
            default:
                // Skip unknown fields
                break;
        }
    }

    /* #164 (audit): half the proof that a "did not fit" is PERMANENT and not
     * merely "full right now". streaming.c hands us `bufferSize - packetSize`
     * and resets packetSize to 0 before every packet-build loop, so its
     * batchIdx == 0 call -- which runs on EVERY encoder wake while the AIN
     * queue is non-empty -- passes the whole encoder buffer, and no call can
     * ever pass more. Equality therefore means "this call already offered the
     * most room that will ever exist"; anything less is a partially-filled
     * buffer a later call will beat, and must keep today's retry-forever
     * behaviour. Read through the accessor rather than assumed, so a
     * non-streaming caller with a buffer of its own simply never satisfies it
     * and stays on the old, non-consuming path. The other half is at the ADC
     * loop's end; this is declared above the DIO block because the deferral
     * immediately below needs it too. */
    const bool fullCapacityCall =
            (buffSize == (size_t) Streaming_GetEncoderBufferSize());

    /* #164 (audit): the permanence test needs the largest room that will ever
     * exist, which means BOTH a full-capacity call AND nothing committed
     * ahead of the ADC block in this object. A committed "di":[...] breaks
     * the second half, and DIO_StreamingTrigger() (DIO.c) pushes one DIO
     * sample per streaming tick whenever DIOGlobalEnable is set, so in a
     * DIO-co-streaming session that can hold on every wake -- leaving a
     * sample that fits NO buffer stalled at the head of the AIN queue
     * forever, which is exactly the defect the test exists to break.
     *
     * Nothing inside a single call can tell that apart from an honestly-full
     * buffer, and no bound on the DI array's share exists to test against:
     * its worst case is MAX_DIO_SAMPLE_COUNT (256, DIOConfig.h) elements of
     * ~50 B, past even the 65536 B maximum encoder buffer, and 21 of them
     * already exceed the 1024 B ENCODER_BUFFER_MIN.
     *
     * So rather than guess, ARRANGE for the measurement: skip the DIO block
     * for exactly one max-room call. Nothing is lost -- DI elements are
     * popped only inside that block, so a skipped call leaves all of them
     * queued for the next one, and an object carrying "ai" but no "di" while
     * digital_data was requested is the same shape this encoder already
     * emits whenever the DI array rolls back (see that path below). The skip
     * is gated on encodeADC so a DIO-only message can never be turned into a
     * payload-free object, and on the same fullCapacityCall/objStart == 0
     * pair the test itself requires, so the latch is spent only on a call
     * that can actually settle the question. */
    const bool deferDio = jsonDioDeferred && encodeADC && fullCapacityCall
            && objStart == 0;
    if (encodeADC && fullCapacityCall && objStart == 0) {
        jsonDioDeferred = false;
    }

    // Encode DIO if needed
    if (encodeDIO && !deferDio) {
        size_t diStart = startIndex;

        int written = snprintf(charBuffer + startIndex,
                buffSize - startIndex,
                "\"di\":[");
        if (written < 0 || written >= (int)(buffSize - startIndex)) {
            /* #164: was `return startIndex`, i.e. a bare "{\n". Roll the object
             * back instead -- if six bytes will not fit, nothing else will. */
            startIndex = objStart;
            if (buffSize > 0) {
                size_t term = startIndex < buffSize ? startIndex : (buffSize - 1);
                charBuffer[term] = '\0';
            }
            return startIndex;
        }
        startIndex += written;

        size_t diElementsStart = startIndex;

        /* #164: the ">= 65" pre-check is gone. A DIO element is popped as soon
         * as it is written and cannot be put back, so instead of a magic
         * margin each element reserves exactly what must still fit after it:
         * this array's "],\n", the enclosing object's "\n}\n" and -- when
         * analog_in_data is also requested (#959) -- one "ts" field, for the
         * trigger-stamp fallback after the ADC block. That is what makes the
         * two failure branches below unreachable rather than merely unlikely,
         * and the fallback deterministic rather than room-dependent. */
        const size_t diReserve = JSON_DI_CLOSE_LEN + JSON_OBJ_CLOSE_LEN
                + (adcRequested ? JSON_TS_FIELD_MAX_LEN : 0u);
        while (!DIOSampleList_IsEmpty(&state->DIOSamples)) {
            DIOSample data;
            // Peek first to avoid data loss if write fails
            if (!DIOSampleList_PeekFront(&state->DIOSamples, &data)) break;

            size_t elemRoom = buffSize - startIndex;
            if (elemRoom <= diReserve) {
                break;  // no room for an element plus what it owes after it
            }
            elemRoom -= diReserve;

            /* #1569: with a set, only that set's own sample (see diRef); any
             * other belongs to a set still queued and waits for its object.
             * Without one, every sample but that of a set landed meanwhile. */
            if (diHaveSet) {
                if (data.Timestamp != diRef) {
                    break;
                }
            } else {
                AInPublicSampleList_t *pLanded = NULL;
                if (AInSampleList_PeekFront(&pLanded) && pLanded != NULL
                        && pLanded->Timestamp == data.Timestamp) {
                    break;
                }
            }

            /* The element's "ts" is an AGE measured back from diRef, the
             * stamp this object's "ts" carries (#1569, at diRef). Before
             * #1569 it was measured from the trigger stamp, which a combined
             * object does not carry, so object.ts - age was off by the analog
             * backlog (#959, audit of #1076). */
            int elemWritten = snprintf(charBuffer + startIndex,
                    elemRoom,
                    "{\"ts\":%u, \"mask\":%u, \"val\":%u},",
                    diRef - data.Timestamp,
                    data.Mask,
                    data.Values);
            if (elemWritten < 0 || elemWritten >= (int)elemRoom) {
                break;  // Keep sample for next attempt
            }

            /* #970: COMMIT ONLY ON A SUCCESSFUL POP, mirroring the ADC loop
             * below. The return was discarded here, so startIndex advanced past
             * bytes whose source element this call had not consumed -- the twin
             * of the site #164 fixed in the ADC loop, left behind.
             *
             * Reachable, not theoretical: Streaming_DrainSessionSampleQueues()
             * (streaming.c) empties BOTH sample queues, and it runs from
             * Streaming_Stop/Start on the SCPI task -- app_USBDeviceTask at
             * priority 7, above streaming_Task's 6 -- so a SYST:STR:STOP
             * landing between the snprintf above and this pop drains the
             * element we just wrote. That is the same #484 shutdown race
             * streaming.c's encoded == 0 arm names.
             *
             * What a false return means TODAY: DIOSampleList_PopFront is a
             * 0-tick xQueueReceive with no NULL-handle guard (DIOSample.c), so
             * false == "queue empty" == the element is gone and will NOT be
             * re-encoded. Shipping its bytes anyway is therefore not a
             * double-transmit yet -- it is a commit of output the call did not
             * consume. It BECOMES a double-transmit the moment that function
             * grows the NULL-handle guard AInSampleList_PopFront already has,
             * where false means "torn-down queue, element still owned by it".
             * Either way the invariant is the one #164 gave the ADC loop:
             * output bytes commit only for elements this call actually took.
             *
             * Rollback is free here -- unlike the ADC loop there is no separate
             * staging offset to restore, because not advancing startIndex IS
             * the rollback; the bytes stay unreferenced past startIndex and are
             * overwritten or NUL-terminated by the close-out. If this was the
             * first element, the `startIndex == diElementsStart` test below
             * then rolls back the "di":[ opener, exactly as it does for a
             * buffer-full break. `data` is reused as the pop destination: it is
             * dead after the snprintf, and the pop rewrites it with the element
             * actually removed, so nothing stale is used. */
            if (!DIOSampleList_PopFront(&state->DIOSamples, &data)) {
                break;
            }
            startIndex += elemWritten;
            Streaming_NoteDioEncoded(data.statsEpoch);  // #1390: committed to the packet
        }

        if (startIndex == diElementsStart) {
            // No elements were written; roll back emission of "di":[
            startIndex = diStart;
        } else {
            // Remove trailing comma and close array
            if (startIndex > 0 && charBuffer[startIndex - 1] == ',') {
                startIndex -= 1;
            }
            /* Reserve the object closer here too: the elements above are
             * already popped, so a `return 0` at the bottom of this function
             * would destroy them. The element reservation guarantees this
             * branch cannot be taken; it rolls back rather than emitting an
             * unclosed array if that guarantee is ever broken. */
            size_t closeRoom = buffSize - startIndex;
            if (closeRoom <= JSON_OBJ_CLOSE_LEN) {
                startIndex = diStart;
            } else {
                closeRoom -= JSON_OBJ_CLOSE_LEN;
                int closeWritten = snprintf(charBuffer + startIndex,
                        closeRoom,
                        JSON_DI_CLOSE);
                if (closeWritten < 0 || closeWritten >= (int)closeRoom) {
                    startIndex = diStart;
                } else {
                    startIndex += closeWritten;
                    /* Committed and closed. Nothing after this point rolls it
                     * back: the ADC block rewinds only as far as
                     * initialOffsetIndex, which is set to this post-DIO
                     * position immediately below. */
                    objHasPayload = true;
                }
            }
        }

        /* #1569: a sample this object should carry is still queued, so it did
         * not fit; hold the set back with it rather than send the set alone.
         * Nothing is consumed, and a call with the whole buffer fits both. */
        if (diHaveSet) {
            DIOSample next;
            if (DIOSampleList_PeekFront(&state->DIOSamples, &next)
                    && next.Timestamp == diRef) {
                adcHold = true;
            }
        }

        initialOffsetIndex = startIndex; // so that analog data can be appended
    }

    // Encode ADC if needed
    if (encodeADC) {
        /* #959: rewinds over any scalar field the loop above wrote (none on
         * the streaming path). It no longer removes a message-level "ts": that
         * field is not written at all when analog_in_data is requested. */
        startIndex = initialOffsetIndex;

        uint32_t qSize = adcHold ? 0u : AInSampleList_Size();   /* #1569 */
        AInPublicSampleList_t *pPublicSampleList;
        // Cache mapping pointer and fields in locals (#269)
        const AInChannelMapping* mapping = Streaming_GetChannelMapping();
        const uint8_t mapCount = mapping->count;
        const uint8_t* mapChannelIds = mapping->channelIds;
        const uint8_t* mapConfigIdx = mapping->configIndices;
        // Hoist runtime config lookup out of the per-sample loop (#269)
        StreamingRuntimeConfig *pStreamCfg = BoardRunTimeConfig_Get(
                BOARDRUNTIME_STREAMING_CONFIGURATION);
        uint8_t precision = (pStreamCfg != NULL) ? pStreamCfg->VoltagePrecision : 4;
        bool rawMode = (pStreamCfg != NULL) ? pStreamCfg->RawOutputMode : false;   /* #158/#270 */
        /* #164: the ">= 65" pre-check is gone; the loop now ends when a sample
         * does not fit, which the per-sample rollback below makes safe. */
        /* #164 (audit): `fullCapacityCall`, declared above the DIO block, is
         * half the proof that a "did not fit" is PERMANENT rather than merely
         * "full right now". The other half is at this loop's end. */
        bool sampleDidNotFit = false;
        while (qSize > 0) {
            /* #164: PEEK -- never pop -- until this sample's whole block is on
             * the wire, exactly as csv_encoder.c's tryWriteRow() has always
             * done. The old code did PopFront() up front and FreeToPool() at
             * the bottom, so a buffer-full part way through the channel loop
             * destroyed a sample that had only been partly encoded. */
            if (!AInSampleList_PeekFront(&pPublicSampleList)) {
                break;
            }
            if (pPublicSampleList == NULL)
                break;

            /* Rollback point for this sample's atomic unit, which is the whole
             * of  "ts":<t>,\n"ai":[\n <channels> \n],\n  -- not just one
             * snprintf. The old code advanced startIndex past "ts":<t>,\n and
             * only then tried "ai":[\n; on failure it left the timestamp
             * committed, and the close-out below then stripped the ",\n" and
             * appended "\n],\n", emitting a ']' that closes nothing. */
            size_t sampleStart = startIndex;
            bool sampleOk = true;
            bool timestampAdded = false;
            // Clamp to the sample's own channelCount in case the mapping and
            // the sample fall out of sync. Defensive — they should always match.
            uint8_t chCount = mapCount;
            if (pPublicSampleList->channelCount < chCount) {
                chCount = (uint8_t)pPublicSampleList->channelCount;
            }
            for (uint8_t j = 0; j < chCount; j++) {
                if (!(pPublicSampleList->validMask & (1U << j)))
                    continue;

                uint8_t channelId = mapChannelIds[j];
                uint32_t rawValue = pPublicSampleList->Values[j];

                if (!timestampAdded) {
                    int written = json_WriteAinHead(charBuffer + startIndex,
                            buffSize - startIndex,
                            pPublicSampleList->Timestamp);
                    if (written < 0 || written >= (int)(buffSize - startIndex)) {
                        sampleOk = false;
                        break;
                    }
                    startIndex += written;
                    timestampAdded = true;
                }

                // #158/#270: raw mode emits the ADC code directly (no cal /
                // no voltage conversion / no double math).
                int written;
                if (rawMode) {
                    // #620: AD7609 (18-bit bipolar) negative codes are
                    // sign-extended two's-complement int32 (e.g. -4096 =
                    // 0xFFFFF000); emit SIGNED (%d) to match the PB sint32
                    // raw path (unsigned misprinted negatives as ~4.29e9).
                    written = snprintf(charBuffer + startIndex,
                            buffSize - startIndex,
                            "{\"ch\":%u, \"val\":%d},\n",
                            channelId,
                            (int32_t)rawValue);
                } else
                // Convert raw ADC value to voltage by board config index
                // directly (#268/#269). Skips O(N) channel-ID search.
                if (precision == 0) {
                    // Integer millivolts (backwards compatible)
                    double voltage_mv = ADC_ConvertToVoltageByIndex(
                        mapConfigIdx[j], rawValue) * 1000.0;
                    // #1199: the clamp this replaces let NaN through to the
                    // cast (every comparison with NaN is false), which is UB.
                    // sample_emit_to_int32 tests finiteness FIRST.
                    int32_t mv;
                    if (sample_emit_to_int32(voltage_mv, &mv)) {
                        written = snprintf(charBuffer + startIndex,
                                buffSize - startIndex,
                                "{\"ch\":%u, \"val\":%d},\n",
                                channelId,
                                (int)mv);
                    } else {
                        written = snprintf(charBuffer + startIndex,
                                buffSize - startIndex,
                                "{\"ch\":%u, \"val\":null},\n",
                                channelId);
                    }
                } else {
                    // Volts with N decimal places
                    double voltage = ADC_ConvertToVoltageByIndex(
                        mapConfigIdx[j], rawValue);
                    // #1199: "%.*f" of inf/nan emits `inf`/`nan`, which are
                    // not JSON literals -- one bad sample made the whole
                    // message unparseable for every client, not just this
                    // channel. `null` is the only valid stand-in.
                    if (sample_emit_is_numeric(voltage)) {
                        written = json_WriteVolts(charBuffer + startIndex,
                                buffSize - startIndex,
                                channelId, precision, voltage);
                    } else {
                        written = snprintf(charBuffer + startIndex,
                                buffSize - startIndex,
                                "{\"ch\":%u, \"val\":null},\n",
                                channelId);
                    }
                }
                if (written < 0 || written >= (int)(buffSize - startIndex)) {
                    sampleOk = false;
                    break;
                }
                startIndex += written;
            }

            if (!sampleOk) {
                /* Buffer filled part way through this sample. Discard the
                 * fragment and LEAVE the sample queued -- the next encoder
                 * call re-encodes it whole. Nothing has been popped. */
                startIndex = sampleStart;
                sampleDidNotFit = true;   /* #164 audit -- see loop end */
                break;
            }

            if (!timestampAdded) {
                /* validMask selected no channel: the sample is real but
                 * carries nothing to emit. Consume it and move on to the
                 * NEXT queued sample rather than ending the batch here --
                 * this branch writes nothing to charBuffer, so there is
                 * nothing to close and no reason to stop draining the
                 * queue. (Qodo catch: an earlier version of this fix used
                 * `break`, which -- unlike the old `startIndex ==
                 * initialOffsetIndex` first-iteration check it replaced --
                 * could stall an entire encoder call on a single
                 * all-invalid tick, one sample per call, while the queue
                 * behind it kept growing.) */
                if (AInSampleList_PopFront(&pPublicSampleList)) {
                    jsonSetConsumed = true;                 // #1569
                    AInSampleList_FreeToPool(pPublicSampleList);
                }
                /* #1569: one set per object, this one included: the "di"
                 * block above was chosen for THIS set's stamp, so the next set
                 * starts its own object. Json_Encode continues with it, since
                 * a set was consumed (jsonSetConsumed), so this no longer ends
                 * the call the way the Qodo note above warns of. */
                break;
            }

            // Remove trailing comma and close adc array
            size_t closeIndex = startIndex;
            if (closeIndex >= 2 && charBuffer[closeIndex - 2] == ',') {
                closeIndex -= 2; // Remove trailing comma
            }
            /* #164 (audit r3): ATTEMPT the object closer, do not RESERVE it.
             *
             * A sample may only commit if the object can still be closed after
             * it: otherwise the close-out at the bottom of this function
             * returns 0, discarding every sample this call already popped, not
             * just the one that did not fit. Rounds 1 and 2 each expressed that
             * requirement as arithmetic here, predicting what the close-out
             * would consume; both were wrong, both toward silent loss. The
             * prediction missed that the close-out STRIPS the ",\n" that
             * JSON_AI_CLOSE writes, so it charged this commit 8 bytes where 6
             * suffice -- and the rejection is not a retry, it feeds
             * `sampleDidNotFit` and from there the permanent-drop arm at this
             * loop's end.
             *
             * So write the array closer for real, then ask json_CloseObject()
             * -- the close-out's own code -- whether the object still closes.
             * In trial mode it restores every byte it touched, so a successful
             * trial leaves the buffer byte-identical and nothing on the wire
             * changes. There is no threshold left to keep in sync: this test
             * and the real close ARE the same function.
             *
             * The invariant it establishes -- "the object is closeable at
             * startIndex" -- carries inductively across the loop: the next
             * sample either commits under its own trial, or rolls back to this
             * sample's already-proven position. So the close-out below cannot
             * fail on any path that popped a sample. */
            size_t aiRoom = buffSize - closeIndex;
            int closeWritten = snprintf(charBuffer + closeIndex,
                    aiRoom,
                    JSON_AI_CLOSE);
            if (closeWritten < 0 || closeWritten >= (int)aiRoom) {
                startIndex = sampleStart;   // whole block rolls back
                sampleDidNotFit = true;     /* #164 audit -- see loop end */
                break;
            }
            size_t afterAiClose = closeIndex + (size_t) closeWritten;
            if (!json_CloseObject(charBuffer, buffSize, afterAiClose,
                    true /* trial -- restores the buffer */, NULL)) {
                startIndex = sampleStart;   // whole block rolls back
                sampleDidNotFit = true;     /* #164 audit -- see loop end */
                break;
            }
            /* Committed: only now is it safe to consume the queue entry. Do
             * NOT advance startIndex past the write yet -- PopFront is
             * documented fallible (queue teardown / a torn-down receive
             * mid-encode), and if it returns false the entry we just wrote
             * is STILL queued. Returning those bytes anyway would let the
             * same sample be encoded and transmitted again on the next
             * call (Qodo catch). Only commit startIndex and free the pool
             * entry once the pop actually succeeds. */
            if (!AInSampleList_PopFront(&pPublicSampleList)) {
                startIndex = sampleStart;
                break;
            }
            startIndex = afterAiClose;
            objHasPayload = true;
            Streaming_NoteAinEncoded(pPublicSampleList->statsEpoch);  // #1390: committed
            jsonSetConsumed = true;                                     // #1569
            AInSampleList_FreeToPool(pPublicSampleList);
            /* #1569: ONE sample set per object. A second one would go into
             * this object as a repeated "ts" / "ai" key, and a JSON parser
             * keeps only the last value of a repeated key (json.loads does),
             * so every sample set but the last was lost to the client while
             * the firmware counted it delivered. Ending here closes the
             * object below; Json_Encode then starts the next object for the
             * next set while there is room, and streaming.c's batch loop
             * calls again for what is left. Without
             * a backlog nothing changes on the wire: a call found one sample
             * set and wrote one object before as well. */
            break;
        }

        /* #164 (audit, CONFIRMED HIGH): break the head-of-line block that a
         * sample which can NEVER fit would otherwise create.
         *
         * The rollback sites above leave the sample queued. That is right for
         * "the buffer is full right now" and is an infinite stall for "this
         * sample does not fit even an EMPTY buffer": the queue is FIFO and
         * drained only from the front, so such a sample is re-peeked, fails
         * and is rolled back on every call, forever, taking every sample
         * behind it with it -- the stream simply stops carrying ADC data with
         * no error raised. main's loop popped up front, so it LOST the sample
         * but the queue advanced; this PR's peek-before-pop plus the object
         * rollback removed the only thing that was advancing it. Reachable on
         * legal SCPI: CONFigure:ADC:chanCALB accepts any finite double, so a
         * value like 1e300 makes "%.*f" emit ~324 bytes for ONE channel and a
         * few channels then exceed a 1024-byte encoder buffer (the accepted
         * ENCODER_BUFFER_MIN, i.e. SYST:MEM:ENC:BUFfer 1024). It fails toward
         * silence, the direction CLAUDE.md's SCPI visibility principle calls
         * out as the worst one.
         *
         * Each condition is load-bearing:
         *
         *   sampleDidNotFit  -- set ONLY by the three room failures, never by
         *      the PopFront arm (a queue teardown, where consuming the sample
         *      is the double-transmit bug that arm exists to prevent).
         *   fullCapacityCall -- no future call can offer more room; see its
         *      definition above. Excludes streaming.c's batchIdx > 0 calls,
         *      which ARE partially-filled buffers and must keep retrying.
         *   objStart == 0    -- no metadata header sits ahead of this object.
         *      True on every call but the session's first; excluding that one
         *      costs a tick and keeps the header's bytes out of the bound
         *      below (it also has no accounting: that call returns headerLen,
         *      not 0, so streaming.c would book nothing).
         *   !objHasPayload   -- nothing else in this object committed. This
         *      SUBSUMES "this was the first sample the ADC section tried":
         *      inside the loop startIndex advances only at the commit that
         *      sets objHasPayload (the all-invalid-validMask path consumes
         *      its sample without writing a byte), so !objHasPayload means
         *      sampleStart was still initialOffsetIndex. It also means no
         *      "di":[...] committed ahead of the ADC block and ate room --
         *      without it a DIO-co-streaming session would drop samples a
         *      DIO-free call could have carried, and DIO_StreamingTrigger()
         *      pushes one sample per streaming tick, so that is the norm, not
         *      a corner case.
         *
         * The bound this buys: the room the sample got was
         * buffSize - initialOffsetIndex, and on this arm initialOffsetIndex is
         * always 2. Since #959 the message-level "ts" is never written when
         * analog_in_data is requested, so nothing precedes the ADC block but
         * "{\n" -- whether the digital_data tag was absent, skipped by the
         * deferral above (which forces this case for one call when a committed
         * DI array was what stood in the way), or present with the DI array
         * rolled back without committing (diStart is then 2 as well). That is
         * exactly the ceiling any call can ever offer, buffSize - 2.
         *
         * So when the DI array did not commit, this call measured the sample
         * against the largest room that will ever exist -- and, since #164
         * audit r3, measured it with the same code that would have emitted it:
         * the commit site above ATTEMPTS json_CloseObject() instead of
         * predicting its cost, so a "did not fit" here cannot disagree with
         * what an emission would have done. Until r3 the two disagreed by 2
         * bytes and this arm dropped samples that fit; there is now no margin
         * in either direction.
         *
         * Read that as a claim about ROOM, and only about room: it says no
         * future call can offer more space, NOT that the sample's encoded SIZE
         * is fixed. Size also depends on precision, rawMode, the channel
         * mapping and the calibration coefficients -- and the reachable trigger
         * named above (CONFigure:ADC:chanCALB 1e300) is itself one of those
         * inputs, which an operator can set back afterwards. A sample dropped
         * here was unencodable under the settings in force when it was
         * measured; that is the strongest statement this test supports.
         *
         * No residual shape is left. Until #959 the tag-requested,
         * array-rolled-back shape measured up to 17 bytes short of that
         * ceiling (the message-level "ts" sat ahead of diStart); #959 stopped
         * writing that field whenever analog_in_data is requested, which
         * closed the gap. The case that IS a stall -- a DI array that
         * committed -- routes to the deferral arm below, which re-runs this
         * test one call later at buffSize - 2.
         *
         * Action: consume the sample so the queue head advances, BOOK the loss,
         * and say so once per session. #970: the loss is booked HERE, via
         * Streaming_ReportEncoderSampleLoss(). This comment previously said the
         * opposite -- that nothing books it here, because streaming.c's
         * `encoded == 0` arm books exactly one dropped sample and a dedicated
         * Streaming_Report* entry point would double-count against it. That was
         * true of THIS path in isolation and false of the arm: the same zero
         * return is also produced with 0 pops (buffer merely full -- nothing
         * lost, retried next call) and with N (all-invalid validMask --
         * consumed, carrying no channel data), so the arm's "one" was a guess
         * that happened to be right only on this path and wrong on the common
         * ones. #970 removed the guess; the double-count objection went with
         * its premise, and the entry point it argued against is now the only
         * booking this loss has. PopFront's return is honoured rather than
         * assumed -- it rewrites pPublicSampleList with the real head, so
         * nothing stale is ever freed, and the booking sits inside that branch.
         *
         * LOG_E_SESSION, not LOG_E: one line per streaming session (the bit is
         * cleared by Streaming_ClearStats() at start), on a path that runs at
         * most once per encoder call, on streaming_Task (1392 words, 692 peak)
         * -- the same task that already carries streaming.c's LOG_E_SESSION
         * vsnprintf frames. */
        if (sampleDidNotFit && fullCapacityCall && objStart == 0) {
            if (!objHasPayload) {
                if (AInSampleList_PopFront(&pPublicSampleList)) {
                    jsonSetConsumed = true;                         // #1569
                    AInSampleList_FreeToPool(pPublicSampleList);
                    /* #970: this arm is the one place an encoder knowingly
                     * destroys a sample, so it books it -- inside the
                     * successful-pop branch, because a failed pop consumed
                     * nothing. See the rewritten paragraph above. */
                    Streaming_ReportEncoderSampleLoss(1);
                }
                LOG_E_SESSION(LOG_SESSION_JSON_SAMPLE_TOO_LARGE,
                        "JSON: sample (%u ch) does not fit a %u B encoder "
                        "buffer at precision %u - dropped",
                        (unsigned) mapCount, (unsigned) buffSize,
                        (unsigned) precision);
            } else if (startIndex == initialOffsetIndex) {
                /* #164 (audit): the DIO-blocked shape, and the reason the
                 * `!objHasPayload` arm above stays exact instead of becoming
                 * a residual. This call offered the most room that will ever
                 * exist; the ADC block committed nothing into it (startIndex
                 * never left initialOffsetIndex -- inside the loop it advances
                 * only at the commit that also sets objHasPayload, and the
                 * all-invalid-validMask path writes no bytes); yet
                 * objHasPayload is set, so the payload can only be a
                 * "di":[...] that took room ahead of us. Whether the sample is
                 * oversized or the DI array merely happened to be large this
                 * tick is not decidable here, so decide nothing: ask the next
                 * max-room call to skip the DIO block and re-run the test
                 * against the whole buffer. Bounded -- that call spends the
                 * latch and either fits the sample or takes the drop arm
                 * above -- so this cannot itself become a new unbounded
                 * retry. */
                jsonDioDeferred = true;
            }
        }

        /* #959: the trigger-stamp fallback. The message-level "ts" was skipped
         * on the promise that an ADC sample would supply the object's one
         * "ts"; when the ADC block committed nothing while a "di":[...] did,
         * nothing kept that promise. Same inference as the deferral arm
         * above: objHasPayload set while startIndex never left
         * initialOffsetIndex means the payload is a DI array. Write the stamp
         * at the TAIL, where writing needs no erase, so the object carries
         * exactly what a DIO-only message does -- one "ts", the stamp the
         * elements' "ts" ages are measured back from -- instead of a "di"
         * array no reader can place in time. Ordinary co-streaming reaches
         * this: a DIO backlog can fill the buffer ahead of the first ADC
         * sample (the DIO-blocked shape above), a sample whose validMask
         * selected no channel commits nothing, and PopFront can fail on a
         * teardown.
         *
         * The "di" element loop reserved JSON_TS_FIELD_MAX_LEN for this write,
         * so it fits; it is still checked, and against the object closer
         * (json_CloseObject() in trial mode, as at the ADC commit site),
         * because the DI elements are already popped -- a "ts" that left the
         * object unclosable would make the close-out return 0 and destroy
         * them. If it does not fit, the field is omitted, never the object.
         *
         * Must stay BELOW the permanence block: its deferral arm reads
         * `startIndex == initialOffsetIndex`, which this write changes. */
        if (encodeDIO && objHasPayload && startIndex == initialOffsetIndex) {
            /* #1569: diRef, not the trigger stamp: it is what the elements'
             * ages were measured back from. */
            int written = snprintf(charBuffer + startIndex,
                    buffSize - startIndex,
                    "\"ts\":%u,\n",
                    diRef);
            if (written >= 0 && written < (int)(buffSize - startIndex)
                    && json_CloseObject(charBuffer, buffSize,
                            startIndex + (size_t) written,
                            true /* trial -- restores the buffer */, NULL)) {
                startIndex += (size_t) written;
            }
        }
    }

    /* #164: an object that committed no sample payload must not ship at all.
     *
     * Every rollback above restores startIndex to the start of the unit that
     * failed -- the DIO element run, or ONE ADC sample -- which is correct for
     * that unit and says nothing about the enclosing object. When the failed
     * unit was the first thing this object would have carried, the close-out
     * below appends "\n}\n" and returns a NON-ZERO byte count for a record
     * with no measurement in it: `{\n"ts":1000\n}\n` when only digital_data
     * was requested (it strips the message-level timestamp's trailing ",\n"),
     * or the empty `{\n\n}\n` whenever analog_in_data was requested, since
     * the message-level "ts" is then never written at all (#959). Both are
     * well-formed JSON records carrying no measurement, reported to the
     * caller as bytes successfully encoded.
     *
     * Checked ONCE here rather than at each `startIndex = sampleStart` site:
     * none of those can tell on its own whether the object still holds DIO
     * elements committed before the ADC block ran, and an object with
     * "di":[...] and no "ai" is a legitimate partial record that must ship.
     * objHasPayload records exactly that distinction.
     *
     * Scoped to messages that ASKED for sample data: a caller requesting only
     * scalar fields is entitled to an object built from them. streaming.c is
     * the sole caller today and always sets at least one of the two tags (it
     * breaks out of its batch loop when both queues are empty), so the scope
     * is about not making the rule wider than the defect.
     *
     * Rolls back to objStart -- not to sampleStart -- so the object never
     * exists, and returns the same two values the msg_time_stamp failure path
     * above can return: the metadata header this call just wrote, or nothing.
     * No sample is lost by returning here. A sample that did not fit is still
     * queued (nothing was popped), and a sample whose validMask selected no
     * channel was consumed deliberately, having nothing to emit either way.
     * Returning 0 makes streaming.c book one encoder FAILURE and no sample
     * count at all (#970): nothing is lost on this path -- a sample that did
     * not fit is still queued, and an all-invalid-validMask sample was consumed
     * deliberately having nothing to emit -- so there is nothing for it to
     * book. The #707/#745 note at streaming.c's dry-tick gate records what the
     * old behaviour cost: "why every clean session reported one phantom drop".
     * The drop arm above (the oversize-sample case) is the one path here that
     * IS a loss, and it books itself via Streaming_ReportEncoderSampleLoss(). */
    if ((encodeADC || encodeDIO) && !objHasPayload) {
        startIndex = objStart;
        if (buffSize > 0) {
            size_t term = startIndex < buffSize ? startIndex : (buffSize - 1);
            charBuffer[term] = '\0';
        }
        return startIndex;
    }

    /* Close the JSON object. #164 (audit r3): the strip-then-write sequence
     * that used to be spelled out here now lives in json_CloseObject(), and
     * the ADC commit site calls that same function in trial mode -- one
     * implementation, so the two can no longer drift. The helper reports the
     * POST-strip index on failure, which is where this path has always placed
     * its NUL. */
    size_t closedIndex = startIndex;
    if (!json_CloseObject(charBuffer, buffSize, startIndex,
            false /* commit */, &closedIndex)) {
        // Truncated or error; incomplete JSON is invalid, signal failure
        startIndex = closedIndex;
        if (buffSize > 0) {
            size_t term = (startIndex < buffSize) ? startIndex : (buffSize - 1);
            charBuffer[term] = '\0';
        }
        return 0;  // Invalid/incomplete JSON - return failure
    }
    startIndex = closedIndex;

    // Ensure safe null-termination without exceeding buffer
    if (buffSize > 0) {
        charBuffer[startIndex < buffSize ? startIndex : (buffSize - 1)] = '\0';
    }
    return startIndex; // Return the number of bytes written
}

/**
 * Encode the queued streaming data into pBuffer as a run of JSON objects, each
 * carrying at most one analog sample set (#1569), written by json_EncodeOne.
 *
 * #1569 (audit round 3): one object per call was not enough. streaming.c makes
 * a further call in a wake only while STREAMING_BATCH_MIN_ROOM (1024 B) is
 * left, so with the smallest encoder buffer (ENCODER_BUFFER_MIN, the same
 * 1024 B) a wake makes ONE call, and the producer wakes the encoder once per
 * tick. A call that took one set per tick could never drain a backlog: every
 * tick whose call wrote nothing (a full transport ring) left one more set
 * queued for good, until the sample pool was full and the producer stopped
 * notifying. Before #1569 one call put every set that fit into one object, so
 * it drained; this writes them as separate objects instead.
 *
 * Only an object started before anything was written is offered the whole
 * buffer, so only it can take json_EncodeOne's oversize-sample drop or
 * digital-deferral arms (both need a call with the whole buffer). A set that
 * does not fit what is left after earlier objects stays queued for the next
 * call, as it always has.
 *
 * The caller's analog_in_data, digital_data and digital_port_dir tags are not
 * used as given: each object asks for them by what the queues hold when it
 * starts (audit round 6, below). Its other tags are kept, in order.
 *
 * Ends when both queues are empty, or an object neither writes bytes nor
 * consumes a set (nothing fits). An object can consume a set and write nothing (a
 * set whose channels were all invalid, or the oversize drop); the run goes on
 * after it, or with every set oversized the digital samples drained at half
 * the tick rate and overflowed their queue (audit round 4). At most one object
 * per set queued at entry, plus one tick landing mid-call and one digital-only
 * object: a call never chases the producer (the PB encoder's bound, #1567).
 *
 * @return total bytes written
 */
size_t Json_Encode(tBoardData* state,
        NanopbFlagsArray* fields,
        uint8_t* pBuffer, size_t buffSize) {
    size_t written = 0;
    uint32_t objects = AInSampleList_Size() + 2u;
    /* The caller's field list without the three queue-driven tags; each
     * object adds them back from the queues as they are when it starts. */
    NanopbFlagsArray base;
    const size_t baseMax = (sizeof(base.Data) / sizeof(base.Data[0])) - 3u;
    base.Size = 0;
    for (size_t f = 0; f < fields->Size && base.Size < baseMax; ++f) {
        if (fields->Data[f] != DaqifiOutMessage_analog_in_data_tag &&
            fields->Data[f] != DaqifiOutMessage_digital_data_tag &&
            fields->Data[f] != DaqifiOutMessage_digital_port_dir_tag) {
            base.Data[base.Size++] = fields->Data[f];
        }
    }
    while (written < buffSize && objects-- > 0u) {
        /* #1569 (audit round 6): streaming.c asks for analog_in_data and
         * digital_data by whether each queue held anything when it made this
         * call; a tick can land since. Each object asks the queues again, as
         * streaming.c does, so a tick that landed mid-call is offered whole
         * -- set and digital sample in one object -- never its set alone. */
        NanopbFlagsArray now = base;
        if (AInSampleList_Size() > 0u) {
            now.Data[now.Size++] = DaqifiOutMessage_analog_in_data_tag;
        }
        if (!DIOSampleList_IsEmpty(&state->DIOSamples)) {
            now.Data[now.Size++] = DaqifiOutMessage_digital_data_tag;
            now.Data[now.Size++] = DaqifiOutMessage_digital_port_dir_tag;
        }
        if (now.Size == base.Size) {
            break;          /* both queues empty: nothing for an object */
        }
        jsonSetConsumed = false;
        size_t n = json_EncodeOne(state, &now, pBuffer + written,
                buffSize - written);
        written += n;
        if (n == 0 && !jsonSetConsumed) {
            break;
        }
    }
    return written;
}
