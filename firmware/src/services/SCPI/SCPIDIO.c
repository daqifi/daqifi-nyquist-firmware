#define LOG_LVL LOG_LEVEL_SCPI
#define LOG_MODULE LOG_MODULE_SCPI
#include "SCPIDIO.h"
#include "SCPIInterface.h"

// General
#include <stdlib.h>
#include <string.h>

// Harmony
#include "configuration.h"
#include "definitions.h"

// Project
#include "Util/StringFormatters.h"
#include "Util/Logger.h"
#include "state/data/BoardData.h"
#include "state/board/BoardConfig.h"
#include "HAL/UserClock/UserClock.h"   // #668: REFCLKO clock outputs
#include "HAL/UserEdge/UserEdge.h"     // #667: edge events + pulse totalizers
#include "HAL/UserIC/UserIC.h"         // #666: input-capture measurements
#include "state/runtime/BoardRuntimeConfig.h"
#include "HAL/DIO.h"
#include "../../HAL/TimerApi/TimerApi.h"
#include "../streaming.h"      // #1005: Streaming_BeginConfigChange claim
/**
 * Sets the GPIO direction for a single pin
 * @param id The id of the pin to change
 * @param isInput Indicates whether the value is an input
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
static scpi_result_t SCPI_GPIOSingleDirectionSet(uint8_t id, bool isInput);

/**
 * Sets the GPIO direction for all pins
 * @param mask A mask where each bit corresponds to the pin with the given id (BIT(1) == PIN(1))
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
static scpi_result_t SCPI_GPIOMultiDirectionSet(scpi_t * context, uint32_t mask);

/**
 * Gets the direction of a single GPIO pin
 * @param id The id of the pin
 * @param result [out] The direction of the pin
 * @return A boolean indicating whether the pin is an output (true) or input (false)
 */
static scpi_result_t SCPI_GPIOSingleDirectionGet(uint8_t id, bool* result);

/**
 * Gets the direction of all GPIO pins
 * @param mask [out] A mask where each bit corresponds to the pin with the given id (BIT(1) == PIN(1))
 * @return A value indicating successfullness of the operation
 */
static scpi_result_t SCPI_GPIOMultiDirectionGet(uint32_t* mask);

/**
 * Sets the GPIO value for a single (output) pin
 * @param id The id of the pin to change
 * @param value The new value of the pin
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
static scpi_result_t SCPI_GPIOSingleStateSet(uint8_t id, bool value);

/**
 * Sets the value (high/low) for all pins
 * @param mask A mask where each bit corresponds to the pin with the given id (BIT(1) == PIN(1))
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
static scpi_result_t SCPI_GPIOMultiStateSet(scpi_t * context, uint32_t mask);

/**
 * Gets the value of a single GPIO pin
 * @param id The id of the pin
 * @param result [out] The direction of the pin
 * @return A boolean indicating whether the pin is an output (true) or input (false)
 */
static scpi_result_t SCPI_GPIOSingleStateGet(uint8_t id, bool* result);

/**
 * Gets the value (high/low) of all GPIO pins
 * @return A mask where each bit corresponds to the pin with the given id (BIT(1) == PIN(1))
 */
static scpi_result_t SCPI_GPIOMultiStateGet(uint32_t* result);

/**
 * Enables the 
 * @param mask A mask where each bit corresponds to the pin with the given id (BIT(1) == PIN(1))
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
static scpi_result_t SCPI_PWMSingleStateSet(uint8_t id, bool value);

// #671: validate a single-channel index at the SCPI boundary, on the FULL
// parsed value, BEFORE it is narrowed to uint8_t. The outer setters cast
// (uint8_t)param1 to call the inner single-channel helpers, so an index like
// 256 wraps to 0 and aliases a nonexistent channel onto a valid one — slipping
// past the inner id>=Size guard with no error. Reject out-of-range indices
// (including negatives) here, surfacing a specific SCPI_ERROR_DATA_OUT_OF_RANGE
// + LOG_E so the failure is discoverable via SYST:ERR? / SYST:LOG? (standing
// error-visibility rule) rather than a bare generic -200. DIO channel ids are
// dense 0 .. Size-1 (no monitoring gap), so the logged range is exact.
static bool DIO_SingleChannelIndexValid(scpi_t *context, int channel)
{
    DIORuntimeArray * pRunTimeDIOChannels =
            BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_CHANNELS);
    if ((channel >= 0) && ((size_t)channel < (size_t)pRunTimeDIOChannels->Size)) {
        return true;
    }
    LOG_E("DIO: channel %d out of range (valid 0..%u)",
          channel, (unsigned)(pRunTimeDIOChannels->Size - 1));
    SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
    return false;
}

/* If @p channel is owned by the DIO probe or claimed by a peripheral
 * (SPI/I2C/UART/...), push a SCPI execution error naming the owner and
 * return true. The caller should then return SCPI_RES_ERR. Returns false
 * if the channel is free for normal DIO/PWM control. (#664 ownership) */
static bool SCPI_DioChannelBlocked(scpi_t * context, int channel, const char * op)
{
    const char* owner = DIO_ChannelBlockedReason((uint8_t)channel);
    if (owner == NULL) {
        return false;
    }
    char msg[64];
    snprintf(msg, sizeof(msg), "%s: DIO ch %d in use by %s", op, channel, owner);
    SCPI_ExecutionError(context, msg);
    return true;
}

scpi_result_t SCPI_GPIODirectionSet(scpi_t * context)
{
    int param1, param2;
    if (!SCPI_ParamInt32(context, &param1, TRUE))
    {
        return SCPI_RES_ERR;
    }

    // #874: ABSENT selects the one-argument MASK form; PRESENT-but-unparseable
    // must not -- see SCPI_OptionalParamInt32 (SCPIInterface.h).
    // `DIO:PORt:DIRection 3,BANANA` used to queue -104 and then set the
    // direction of EVERY DIO line from ~3, which can turn a pin driving
    // external hardware into an input (or the reverse).
    SCPI_OptionalParam dirOpt = SCPI_OptionalParamInt32(context, &param2);
    if (dirOpt == SCPI_OPT_BAD)
    {
        return SCPI_RES_ERR;
    }
    if (dirOpt == SCPI_OPT_ABSENT)
    {
        return SCPI_GPIOMultiDirectionSet(context, (uint32_t)~param1); // Interpret the input as a bit mask (invert because 1=output but we use isInput as the test)
    }
    else
    {
        if (!DIO_SingleChannelIndexValid(context, param1)) {
            return SCPI_RES_ERR; // #671: reject before (uint8_t) truncation
        }
        if (SCPI_DioChannelBlocked(context, param1, "DIO:DIR")) {
            return SCPI_RES_ERR;
        }
        return SCPI_GPIOSingleDirectionSet((uint8_t)param1, !(bool)param2); // Interpret the input as a bit/direction pair (invert because 1=output but we use isInput as the test)
    }
}

scpi_result_t SCPI_GPIODirectionGet(scpi_t * context)
{
    scpi_result_t retCode = SCPI_RES_OK;
    
    int param1;
    int converted = 0;
    // #874: a malformed channel argument must not silently answer with the
    // whole port mask instead -- see SCPI_OptionalParamInt32
    // (SCPIInterface.h).
    SCPI_OptionalParam chanOpt = SCPI_OptionalParamInt32(context, &param1);
    if (chanOpt == SCPI_OPT_BAD)
    {
        return SCPI_RES_ERR;
    }
    if (chanOpt == SCPI_OPT_ABSENT)
    {
        uint32_t result = 0;
        if (SCPI_GPIOMultiDirectionGet(&result) == SCPI_RES_ERR)
        {
            retCode = SCPI_RES_ERR;
        }
        else
        {
            converted = (int)result;
        }
    }
    else
    {
        bool result = false;
        /* Reject a read of an owned pin the same way the setter dispatch does —
         * consistent with SCPI_GPIODirectionSet (see SCPI_GPIOStateGet). */
        if (!DIO_SingleChannelIndexValid(context, param1) ||  // #671: reject before truncation
            SCPI_DioChannelBlocked(context, param1, "DIO:DIR?") ||
            SCPI_GPIOSingleDirectionGet((uint8_t)param1, &result) == SCPI_RES_ERR)
        {
            retCode = SCPI_RES_ERR;
        }
        else
        {
            converted = (int)result;
        }
    }

    if (retCode == SCPI_RES_OK)
    {
        SCPI_ResultInt32(context, converted);
    }
    
    return retCode;
}

scpi_result_t SCPI_GPIOStateSet(scpi_t * context)
{
    int param1, param2;
    if (!SCPI_ParamInt32(context, &param1, TRUE))
    {
        return SCPI_RES_ERR;
    }

    // #874: ABSENT selects the one-argument MASK form; PRESENT-but-unparseable
    // must not -- see SCPI_OptionalParamInt32 (SCPIInterface.h).
    // `DIO:PORt:STATe 3,BANANA` used to queue -104 and then drive EVERY DIO
    // output from the mask 3.
    SCPI_OptionalParam stateOpt = SCPI_OptionalParamInt32(context, &param2);
    if (stateOpt == SCPI_OPT_BAD)
    {
        return SCPI_RES_ERR;
    }
    if (stateOpt == SCPI_OPT_ABSENT)
    {
        return SCPI_GPIOMultiStateSet(context, (uint32_t)param1); // Interpret the input as a bit mask
    }
    else
    {
        if (!DIO_SingleChannelIndexValid(context, param1)) {
            return SCPI_RES_ERR; // #671: reject before (uint8_t) truncation
        }
        if (SCPI_DioChannelBlocked(context, param1, "DIO:STATE")) {
            return SCPI_RES_ERR;
        }
        return SCPI_GPIOSingleStateSet((uint8_t)param1, (bool)param2); // Interpret the input as a bit/direction pair
    }
}

scpi_result_t SCPI_GPIOStateGet(scpi_t * context)
{
    scpi_result_t retCode = SCPI_RES_OK;
    
    int param1;
    int converted = 0;
    // #874: a malformed channel argument must not silently answer with the
    // whole port mask instead -- see SCPI_OptionalParamInt32
    // (SCPIInterface.h).
    SCPI_OptionalParam chanOpt = SCPI_OptionalParamInt32(context, &param1);
    if (chanOpt == SCPI_OPT_BAD)
    {
        return SCPI_RES_ERR;
    }
    if (chanOpt == SCPI_OPT_ABSENT)
    {
        uint32_t result = 0;
        if (SCPI_GPIOMultiStateGet(&result) == SCPI_RES_ERR)
        {
            retCode = SCPI_RES_ERR;
        }
        else
        {
            converted = (int)result;
        }
    }
    else
    {
        bool result = false;
        /* Reject a read of an owned pin (SPI/probe/...) the same way the setter
         * dispatch does — an owned bus line has no meaningful DIO logic level,
         * and the read path strips it to 0, misreporting a driven-high pin
         * (e.g. an idle-high CS) as 0. Error + name the owner (a config problem,
         * per the SCPI data-visibility rule), consistent with SCPI_GPIOStateSet. */
        if (!DIO_SingleChannelIndexValid(context, param1) ||  // #671: reject before truncation
            SCPI_DioChannelBlocked(context, param1, "DIO:STATE?") ||
            SCPI_GPIOSingleStateGet((uint8_t)param1, &result) == SCPI_RES_ERR)
        {
            retCode = SCPI_RES_ERR;
        }
        else
        {
            converted = (int)result;
        }
    }

    if (retCode == SCPI_RES_OK)
    {
        SCPI_ResultInt32(context, converted);
    }
    
    return retCode;
}

static scpi_result_t GPIOEnableSetClaimed(scpi_t * context);

/* #1005 (#885 family): this setter changes whether the CSV encoder emits DIO
 * columns at all -- csv_encoder.c reads BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE
 * LIVE on every row (tryWriteRow's `dioEnabled`), while the header that
 * declares the column count is written exactly ONCE, on the session's first
 * encode call (generateHeader). Left unguarded, `DIO:PORt:ENAble` mid-session
 * changes the column count of every subsequent row against a header that will
 * never be rewritten -- silent, undetectable misparse downstream (SDK CSV
 * parsers, analyze_split_files.py). It is the only DIO setter that reaches
 * anything the encoder reads for row shape: the PWM/clock/event/counter
 * setters in this file (DIO:CLOCk:*, DIO:EVENt:*, DIO:COUNter:*, DIO:PWM:*)
 * are read back only through their own dedicated queries, never through
 * csv_encoder/JSON_Encoder/NanoPB_Encoder, so they carry no equivalent hazard
 * and are deliberately left unguarded here.
 *
 * Guarded with the same Streaming_BeginConfigChange()/EndConfigChange() claim
 * as #116's CONF:ADC:CHANnel and the #844 cap-input setters (refuse while
 * IsEnabled || Running -- never &&, see SCPIADC.c's ADCChanEnableSetClaimed
 * for why). Per the #862 ordering contract the claim is taken BEFORE the
 * argument is parsed, so a refused call never consumes -- and never applies --
 * its parameter. */
scpi_result_t SCPI_GPIOEnableSet(scpi_t * context)
{
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context, claim == STREAM_CFG_CLAIM_BUSY,
                                   "DIO:PORt:ENAble");
    }
    scpi_result_t result = GPIOEnableSetClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t GPIOEnableSetClaimed(scpi_t * context)
{
    bool * pRunTimeDIOGlobalEnable = BoardRunTimeConfig_Get(
                        BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE);
    bool enable = false;
    int param1;
    if (!SCPI_ParamInt32(context, &param1, TRUE))
    {
        return SCPI_RES_ERR;
    }
    enable = param1>0;
    memcpy(pRunTimeDIOGlobalEnable, &enable, sizeof(bool));
    return SCPI_RES_OK;
}

scpi_result_t SCPI_GPIOEnableGet(scpi_t * context)
{
    bool * pRunTimeDIOGlobalEnable = BoardRunTimeConfig_Get(                
                        BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE);
    SCPI_ResultInt32(context, *pRunTimeDIOGlobalEnable);
    return SCPI_RES_OK;
}


scpi_result_t SCPI_PWMChannelEnableSet (scpi_t * context){
    int param1, param2;
    if (!SCPI_ParamInt32(context, &param1, TRUE))
    {
        return SCPI_RES_ERR;
    }

    if (!SCPI_ParamInt32(context, &param2, TRUE))
    {
        return SCPI_RES_ERR;
    }

    if (!DIO_SingleChannelIndexValid(context, param1)) {
        return SCPI_RES_ERR; // #671: reject before (uint8_t) truncation
    }
    if (SCPI_DioChannelBlocked(context, param1, "DIO:PWM:ENA")) {
        return SCPI_RES_ERR;
    }

    return SCPI_PWMSingleStateSet((uint8_t)param1, (bool)param2);
}
scpi_result_t SCPI_PWMChannelEnableGet(scpi_t * context){
    int param1;
    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(         
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);
    if (!SCPI_ParamInt32(context, &param1, TRUE))
    {
        return SCPI_RES_ERR;
    }
    
    if(param1>=pRunTimeDIOChannels->Size){
        return SCPI_RES_ERR;
    }
    uint32_t pwmEnable=pRunTimeDIOChannels->Data[param1].IsPwmActive;
    SCPI_ResultUInt32(context,pwmEnable);
    return SCPI_RES_OK;
}
scpi_result_t SCPI_PWMChannelFrequencySet(scpi_t * context){
    uint32_t param1,param2;
    uint32_t timerClock=TimerApi_PeripheralClockHz();   /* #716: real clock, not built-for */
    if (!SCPI_ParamUInt32(context, &param1, FALSE))
    {
        return SCPI_RES_ERR;
    }
    if (!SCPI_ParamUInt32(context, &param2, TRUE))
    {
        return SCPI_RES_ERR;
    }
    if(param2>timerClock || param2<=0)
    {
        return SCPI_RES_ERR;
    }
    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);
    // #671: FREQ Set was the 7th single-channel callback and had NO index
    // bound at all — param1 flowed unbounded into DIO_PWMFrequencySet, which then
    // read Data[param1].PwmFrequency (OOB) and divided the timebase by it
    // (a device-resetting divide-by-zero on indices landing on a 0 dword).
    // Validate at the boundary like the other single-channel callbacks.
    if (param1 >= (uint32_t)pRunTimeDIOChannels->Size) {
        LOG_E("DIO:PWM:FREQ: channel %u out of range (valid 0..%u)",
              (unsigned)param1, (unsigned)(pRunTimeDIOChannels->Size - 1));
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    if (SCPI_DioChannelBlocked(context, param1, "DIO:PWM:FREQ")) {
        return SCPI_RES_ERR;
    }
    /* #902: below the floor the TMR3 period does not fit in 16 bits. Refuse
     * with the reason; DIO_PWMFrequencySet would refuse it too. */
    uint32_t minHz = DIO_PwmMinFrequencyHz();
    if (param2 < minHz) {
        LOG_E("DIO:PWM:FREQ: %u Hz is below the %u Hz minimum (16-bit TMR3 at /256)",
              (unsigned)param2, (unsigned)minHz);
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    // TMR3 drives every PWM pin, so this sets the frequency of all channels.
    uint8_t dutyChannel = 0;
    DioPwmResult_t result = DIO_PWMFrequencySet(param2, &dutyChannel);
    if (result == DIO_PWM_OK) {
        return SCPI_RES_OK;
    }
    if (result == DIO_PWM_DUTY_TOO_FINE) {
        LOG_E("DIO:PWM:FREQ: %u Hz is too fast for the duty set on DIO %u",
              (unsigned)param2, (unsigned)dutyChannel);
    } else {
        LOG_E("DIO:PWM:FREQ: TMR3 cannot generate %u Hz", (unsigned)param2);
    }
    SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
    return SCPI_RES_ERR;
}
scpi_result_t SCPI_PWMChannelFrequencyGet(scpi_t * context){
    int param1;
    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(         \
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);
    if (!SCPI_ParamInt32(context, &param1, TRUE))
    {
        return SCPI_RES_ERR;
    }
    
    if(param1>=pRunTimeDIOChannels->Size){
        return SCPI_RES_ERR;
    }
    uint32_t freq=pRunTimeDIOChannels->Data[param1].PwmFrequency;
    SCPI_ResultUInt32(context,freq);
    return SCPI_RES_OK;
}
scpi_result_t SCPI_PWMChannelDUTYSet(scpi_t * context){
    
    uint32_t param1, param2;
    const DIORuntimeArray * pRunTimeDIOChannels;
    if (!SCPI_ParamUInt32(context, &param1, TRUE))
    {
        return SCPI_RES_ERR;
    }
    
    if (!SCPI_ParamUInt32(context, &param2, TRUE))
    {
        return SCPI_RES_ERR;
    }
    pRunTimeDIOChannels = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_CHANNELS);
    if(param1>=pRunTimeDIOChannels->Size){
        return SCPI_RES_ERR;
    }
    if(param2>100){
        return SCPI_RES_ERR;
    }
    if (SCPI_DioChannelBlocked(context, param1, "DIO:PWM:DUTY")) {
        return SCPI_RES_ERR;
    }

    DioPwmResult_t result = DIO_PWMDutyCycleSet((uint8_t)param1, (uint16_t)param2);
    if (result == DIO_PWM_OK) {
        return SCPI_RES_OK;
    }
    if (result == DIO_PWM_DUTY_TOO_FINE) {
        LOG_E("DIO:PWM:DUTY: %u %% on DIO %u is too fine for the PWM frequency",
              (unsigned)param2, (unsigned)param1);
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
    } else {
        LOG_E("DIO:PWM:DUTY: DIO %u has no PWM", (unsigned)param1);
    }
    return SCPI_RES_ERR;
}
scpi_result_t SCPI_PWMChannelDUTYGet(scpi_t * context){
    int param1;
    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(         \
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);
    if (!SCPI_ParamInt32(context, &param1, TRUE))
    {
        return SCPI_RES_ERR;
    }
    
    if(param1>=pRunTimeDIOChannels->Size){
        return SCPI_RES_ERR;
    }
    uint32_t duty=pRunTimeDIOChannels->Data[param1].PwmDutyCycle;
    SCPI_ResultUInt32(context,duty);
    return SCPI_RES_OK;

}

////////
// Internal Implementation
////////

static scpi_result_t SCPI_GPIOSingleDirectionSet(uint8_t id, bool isInput)
{
    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(         
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);
    
    if ( id >= pRunTimeDIOChannels->Size)
    {
        return SCPI_RES_ERR;
    }
    /* Pure writer: ownership is enforced by both callers (see
     * SCPI_GPIOSingleStateSet) — a blocked channel never reaches here. */
    pRunTimeDIOChannels->Data[id].IsInput = isInput;
    if (!DIO_WriteStateSingle(id))
    {
        return SCPI_RES_ERR;
    }

    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GPIOMultiDirectionSet(scpi_t * context, uint32_t mask)
{
    size_t i = 0;
    scpi_result_t result = SCPI_RES_OK;
    uint32_t blockedMask = 0;

    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);

    // Obviously, this breaks down if we have more than 32 channels
    for (i=0; i<pRunTimeDIOChannels->Size; ++i)
    {
        /* Skip probe/peripheral-owned pins (see SCPI_GPIOMultiStateSet) — never
         * stomp an owner's direction, and report the skip rather than silently
         * succeeding. */
        if (DIO_ChannelBlocked(i))
        {
            blockedMask |= (uint32_t)(1u << i);
            continue;
        }
        bool isInput = (mask & (1 << i));
        if (SCPI_GPIOSingleDirectionSet(i, isInput) == SCPI_RES_ERR)
        {
            result = SCPI_RES_ERR;
        }
    }

    if (blockedMask != 0)
    {
        /* Name the ACTUAL owner of the first skipped channel (registry has
         * SPI/I2C/UART/1-Wire/... + probe) rather than a fixed string. */
        uint8_t firstCh = (uint8_t)__builtin_ctz(blockedMask);
        const char* owner = DIO_ChannelBlockedReason(firstCh);
        char msg[112];
        snprintf(msg, sizeof(msg),
                 "DIO:DIR mask: skipped owned channels 0x%04X (ch %u in use by %s)",
                 (unsigned)blockedMask, (unsigned)firstCh,
                 owner ? owner : "peripheral/probe");
        SCPI_ExecutionError(context, msg);
        result = SCPI_RES_ERR;
    }

    return result;
}

static scpi_result_t SCPI_GPIOSingleDirectionGet(uint8_t id, bool* result)
{
    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(         
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);
    
    if ( id >= pRunTimeDIOChannels->Size)
    {
        return SCPI_RES_ERR;
    }
    
    (*result)=!pRunTimeDIOChannels->Data[id].IsInput;

    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GPIOMultiDirectionGet(uint32_t* mask)
{
    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(         
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);
    
    scpi_result_t result = SCPI_RES_OK;
    (*mask) = 0;
    int i;
    // Obviously, this breaks down if we have more than 32 channels
    for (i=0; i<pRunTimeDIOChannels->Size; ++i) 
    {
        bool channelResult;
        if (SCPI_GPIOSingleDirectionGet(i, &channelResult) == SCPI_RES_ERR)
        {
            result = SCPI_RES_ERR;
            continue;
        }
        
        if (channelResult)
        {
            (*mask) |= (1 << i);
        }
        
    }
    
    return result;
}

static scpi_result_t SCPI_GPIOSingleStateSet(uint8_t id, bool value)
{
    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);

    if ( id >= pRunTimeDIOChannels->Size)
    {
        return SCPI_RES_ERR;
    }
    /* Pure writer: ownership is enforced by both callers — the single form
     * (SCPI_GPIOStateSet) rejects blocked channels upstream and names the
     * owner; the mask form (SCPI_GPIOMultiStateSet) skips them before calling
     * here. So a blocked channel never reaches this point. */
    pRunTimeDIOChannels->Data[id].Value = value;
    if (!DIO_WriteStateSingle(id))
    {
        return SCPI_RES_ERR;
    }

    return SCPI_RES_OK;
}
 

static scpi_result_t SCPI_GPIOMultiStateSet(scpi_t * context, uint32_t mask)
{
    size_t i = 0;
    scpi_result_t result = SCPI_RES_OK;
    uint32_t blockedMask = 0;

    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);

    // Obviously, this breaks down if we have more than 32 channels
    for (i=0; i<pRunTimeDIOChannels->Size; ++i)
    {
        /* The mask form bypasses the per-channel ownership guard the single
         * form applies upstream. Skip probe/peripheral-owned pins (SPI/#665) so
         * we never stomp their runtime Value, but record them — the command
         * must NOT silently succeed while ignoring claimed pins (contract:
         * DIO:PORt setters reject claimed channels). */
        if (DIO_ChannelBlocked(i))
        {
            blockedMask |= (uint32_t)(1u << i);
            continue;
        }
        bool value = (mask & (1 << i));
        if (SCPI_GPIOSingleStateSet(i, value) == SCPI_RES_ERR)
        {
            result = SCPI_RES_ERR;
        }
    }

    if (blockedMask != 0)
    {
        /* Push ONE execution error per command (not per channel) naming the
         * skipped pins — surfaces via SYST:ERR? like the single form, and can't
         * flood the log on a repeated mask poll. */
        /* Name the ACTUAL owner of the first skipped channel (registry has
         * SPI/I2C/UART/1-Wire/... + probe) rather than a fixed string;
         * blockedMask lists every skipped channel for follow-up. */
        uint8_t firstCh = (uint8_t)__builtin_ctz(blockedMask);
        const char* owner = DIO_ChannelBlockedReason(firstCh);
        char msg[112];
        snprintf(msg, sizeof(msg),
                 "DIO:STATE mask: skipped owned channels 0x%04X (ch %u in use by %s)",
                 (unsigned)blockedMask, (unsigned)firstCh,
                 owner ? owner : "peripheral/probe");
        SCPI_ExecutionError(context, msg);
        result = SCPI_RES_ERR;
    }

    return result;
}

static scpi_result_t SCPI_GPIOSingleStateGet(uint8_t id, bool* result)
{
    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(         
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);
    
    if ( id >= pRunTimeDIOChannels->Size)
    {
        return SCPI_RES_ERR;
    }
    
    DIOSample sample;
    uint32_t mask = (1 << id);
    if (!DIO_ReadSampleByMask(&sample,mask))
    {
        return SCPI_RES_ERR;
    }
    
    (*result)=(mask & sample.Values) != 0;
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_GPIOMultiStateGet(uint32_t* result)
{
    (*result) = 0;
    uint32_t channelMask = 0xFFFFFFFF;
    DIOSample sample;
    
    if (!DIO_ReadSampleByMask(&sample, channelMask))
    {
        return SCPI_RES_ERR;
    }
    
    (*result)=sample.Values;
    return SCPI_RES_OK;
}


static scpi_result_t SCPI_PWMSingleStateSet(uint8_t id, bool value)
{
    DIORuntimeArray * pRunTimeDIOChannels = BoardRunTimeConfig_Get(         
                        BOARDRUNTIMECONFIG_DIO_CHANNELS);
    
    if ( id >= pRunTimeDIOChannels->Size)
    {
        return SCPI_RES_ERR;
    }
    /* Snapshot so a blocked write rolls BOTH fields back to their pre-call
     * state (not just IsPwmActive). The whole transition — the transient
     * Value/IsPwmActive write, the hardware program, and any rollback — runs in
     * one critical section so a concurrent DIO_ClaimChannel on the other SCPI
     * interface (USB pri 7 can preempt WiFi pri 2 mid-sequence) can never
     * observe a transient IsPwmActive that this call later rolls back. Pairs
     * with the critical section in DIO_ClaimChannel to make SPI-vs-PWM
     * arbitration atomic in both directions (the fields are an RMW on a struct
     * that claim reads — the project atomicity rule requires the guard).
     * DIO_PWMWriteStateSingle is bounded register work (OCMP enable/disable +
     * PPS remap, no loops/delays), so the section stays short (~1-2 us). */
    taskENTER_CRITICAL();
    bool prevValue = pRunTimeDIOChannels->Data[id].Value;
    bool prevPwm   = pRunTimeDIOChannels->Data[id].IsPwmActive;
    pRunTimeDIOChannels->Data[id].Value       = value ? 1 : 0;
    pRunTimeDIOChannels->Data[id].IsPwmActive = value ? 1 : 0;
    bool applied = DIO_PWMWriteStateSingle(id);
    if (!applied) {
        /* Blocked — e.g. the pin was claimed by a peripheral (SPI) in a
         * concurrent cross-interface race, so DIO_PWMWriteStateSingle refused
         * to reprogram it. Roll BOTH runtime fields back: a lying IsPwmActive
         * would block the channel's DIO restore + later claims, and a stale
         * Value would drive an unintended static level once the block clears
         * and DIO_WriteStateSingle resumes for this channel. */
        pRunTimeDIOChannels->Data[id].Value       = prevValue;
        pRunTimeDIOChannels->Data[id].IsPwmActive = prevPwm;
    }
    taskEXIT_CRITICAL();
    return applied ? SCPI_RES_OK : SCPI_RES_ERR;
}

// *****************************************************************************
// Section: programmable clock outputs (#668, epic #664) — DIO:CLOCk:*
// REFCLKO on DIO 2/3/4/5/6/7/12/14/15; POSC source; achieved Hz reported.
// *****************************************************************************

scpi_result_t SCPI_DioClockConfig(scpi_t * context) {
    int32_t dio, hz;
    if (!SCPI_ParamInt32(context, &dio, TRUE) ||
        !SCPI_ParamInt32(context, &hz, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:CLOCK: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    if (hz < 0) {
        SCPI_ExecutionError(context, "DIO:CLOCK: frequency must be > 0");
        return SCPI_RES_ERR;
    }
    const char* err = NULL;
    /* Silent setter (SCPI convention: non-query commands emit no response).
     * The achieved (quantized) Hz is read back with DIO:CLOCk? once enabled. */
    if (!UserClock_Configure((uint8_t)dio, (uint32_t)hz, NULL, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "DIO:CLOCK: config rejected");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_DioClockEnable(scpi_t * context) {
    int32_t dio, on;
    if (!SCPI_ParamInt32(context, &dio, TRUE) ||
        !SCPI_ParamInt32(context, &on, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:CLOCK: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    const char* err = NULL;
    if (!UserClock_Enable((uint8_t)dio, on != 0, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "DIO:CLOCK: enable failed");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_DioClockGet(scpi_t * context) {
    int32_t dio;
    if (!SCPI_ParamInt32(context, &dio, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:CLOCK: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    SCPI_ResultUInt32(context, UserClock_GetActualHz((uint8_t)dio));   /* 0 = off */
    return SCPI_RES_OK;
}

/* --- edge events + pulse-count totalizers (#667, epic #664) --- */

scpi_result_t SCPI_DioEventEnable(scpi_t * context) {
    int32_t dio, mode;
    if (!SCPI_ParamInt32(context, &dio, TRUE) ||
        !SCPI_ParamInt32(context, &mode, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:EVENt: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    if (mode < 0 || mode > 3) {
        SCPI_ExecutionError(context, "DIO:EVENt: mode must be 0=off,1=rising,2=falling,3=both");
        return SCPI_RES_ERR;
    }
    const char* err = NULL;
    if (!UserEdge_EventEnable((uint8_t)dio, (uint8_t)mode, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "DIO:EVENt: enable rejected");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_DioEventEnableGet(scpi_t * context) {
    int32_t dio;
    if (!SCPI_ParamInt32(context, &dio, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:EVENt: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    /* 0 = off, 1/2/3 = armed & live, -1/-2/-3 = armed but storm-auto-muted. */
    SCPI_ResultInt32(context, UserEdge_EventMode((uint8_t)dio));
    return SCPI_RES_OK;
}

scpi_result_t SCPI_DioEventCount(scpi_t * context) {
    int32_t dio;
    if (!SCPI_ParamInt32(context, &dio, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:EVENt: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    SCPI_ResultUInt64(context, UserEdge_EventCount((uint8_t)dio));   /* 0 if not an event pin */
    return SCPI_RES_OK;
}

scpi_result_t SCPI_DioEventNext(scpi_t * context) {
    uint8_t dio = 0u, edge = 0u;
    uint32_t ts = 0u, dropped = 0u;
    if (UserEdge_EventNext(&dio, &ts, &edge, &dropped)) {
        SCPI_ResultUInt32(context, dio);
        SCPI_ResultUInt32(context, ts);
        SCPI_ResultUInt32(context, edge);
    } else {
        SCPI_ResultInt32(context, -1);   /* FIFO empty sentinel */
        SCPI_ResultUInt32(context, 0u);
        SCPI_ResultUInt32(context, 0u);
    }
    SCPI_ResultUInt32(context, dropped); /* cumulative FIFO drop-oldest losses (gap signal) */
    return SCPI_RES_OK;
}

scpi_result_t SCPI_DioCounterEnable(scpi_t * context) {
    int32_t dio, on;
    if (!SCPI_ParamInt32(context, &dio, TRUE) ||
        !SCPI_ParamInt32(context, &on, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:COUNter: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    const char* err = NULL;
    if (!UserEdge_CounterEnable((uint8_t)dio, on != 0, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "DIO:COUNter: enable rejected");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_DioCounterEnableGet(scpi_t * context) {
    int32_t dio;
    if (!SCPI_ParamInt32(context, &dio, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:COUNter: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    SCPI_ResultBool(context, UserEdge_CounterEnabled((uint8_t)dio));
    return SCPI_RES_OK;
}

scpi_result_t SCPI_DioCounterGet(scpi_t * context) {
    int32_t dio;
    if (!SCPI_ParamInt32(context, &dio, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:COUNter: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    SCPI_ResultUInt64(context, UserEdge_CounterGet((uint8_t)dio));   /* 0 if not armed */
    return SCPI_RES_OK;
}

scpi_result_t SCPI_DioCounterClear(scpi_t * context) {
    int32_t dio;
    if (!SCPI_ParamInt32(context, &dio, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:COUNter: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    if (!UserEdge_CounterClear((uint8_t)dio)) {
        SCPI_ExecutionError(context, "DIO:COUNter: no totalizer armed on this pin");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

/* --- input-capture measurements (#666, epic #664) — DIO:MEASure:* --- *
 * One-shot: claim pin + a reachable IC unit, measure, release. On no/too-slow
 * signal the query errors (pushed to the error queue) rather than returning a
 * fake value (project standing rule). */

/* DIO:MEASure:FREQuency? <dio>[,<gate_ms>] -> Hz (period-averaged). */
scpi_result_t SCPI_DioMeasFrequency(scpi_t * context) {
    int32_t dio, gate = 0;
    if (!SCPI_ParamInt32(context, &dio, TRUE)) {
        return SCPI_RES_ERR;
    }
    /* #876: SCPI_ParamErrorOccurred() alone is not a documented contract for
     * "was the token present-but-unparseable" -- it happens to work today
     * only because ParamSignToUInt32's DaqifiIntTokenFullyConsumed (#880)
     * pushes an error for every not-fully-consumed decimal token. Use the
     * explicit ABSENT/PRESENT/BAD helper instead so this site does not rely
     * on that converter-internal behavior, matching every other optional-arg
     * site in this file (SCPI_GPIODirectionSet et al.). See
     * SCPI_OptionalParamInt32's own doc comment (SCPIInterface.h). */
    SCPI_OptionalParam gateOpt = SCPI_OptionalParamInt32(context, &gate);
    if (gateOpt == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:MEAS: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    if (gate < 0) {
        SCPI_ExecutionError(context, "DIO:MEAS: gate_ms must be >= 0");
        return SCPI_RES_ERR;
    }
    double hz = 0.0; const char* err = NULL;
    if (!UserIC_MeasureFrequency((uint8_t)dio, (uint32_t)gate, &hz, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "DIO:MEAS:FREQ failed");
        return SCPI_RES_ERR;
    }
    SCPI_ResultDouble(context, hz);
    return SCPI_RES_OK;
}

/* DIO:MEASure:PERiod? <dio> -> microseconds (rising-to-rising). */
scpi_result_t SCPI_DioMeasPeriod(scpi_t * context) {
    int32_t dio;
    if (!SCPI_ParamInt32(context, &dio, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:MEAS: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    double us = 0.0; const char* err = NULL;
    if (!UserIC_MeasurePeriod((uint8_t)dio, &us, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "DIO:MEAS:PER failed");
        return SCPI_RES_ERR;
    }
    SCPI_ResultDouble(context, us);
    return SCPI_RES_OK;
}

/* DIO:MEASure:PWIDth? <dio>[,<pol>] -> microseconds; pol 1=high (default), 0=low. */
scpi_result_t SCPI_DioMeasPulseWidth(scpi_t * context) {
    int32_t dio, pol = 1;
    if (!SCPI_ParamInt32(context, &dio, TRUE)) {
        return SCPI_RES_ERR;
    }
    /* #876: same rationale as SCPI_DioMeasFrequency above -- see its
     * comment. Uses the explicit helper instead of relying on
     * SCPI_ParamErrorOccurred() happening to catch a malformed `pol`. */
    SCPI_OptionalParam polOpt = SCPI_OptionalParamInt32(context, &pol);
    if (polOpt == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:MEAS: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    if (pol != 0 && pol != 1) {
        SCPI_ExecutionError(context, "DIO:MEAS: polarity must be 0 (low) or 1 (high)");
        return SCPI_RES_ERR;
    }
    double us = 0.0; const char* err = NULL;
    if (!UserIC_MeasurePulseWidth((uint8_t)dio, (uint8_t)pol, &us, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "DIO:MEAS:PWID failed");
        return SCPI_RES_ERR;
    }
    SCPI_ResultDouble(context, us);
    return SCPI_RES_OK;
}

/* DIO:MEASure:DUTY? <dio> -> percent high (0..100). */
scpi_result_t SCPI_DioMeasDuty(scpi_t * context) {
    int32_t dio;
    if (!SCPI_ParamInt32(context, &dio, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "DIO:MEAS: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    double pct = 0.0; const char* err = NULL;
    if (!UserIC_MeasureDuty((uint8_t)dio, &pct, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "DIO:MEAS:DUTY failed");
        return SCPI_RES_ERR;
    }
    SCPI_ResultDouble(context, pct);
    return SCPI_RES_OK;
}

