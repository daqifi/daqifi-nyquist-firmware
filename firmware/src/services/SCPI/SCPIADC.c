#define LOG_LVL LOG_LEVEL_SCPI
#define LOG_MODULE LOG_MODULE_SCPI
#include "SCPIADC.h"
#include "SCPIInterface.h"

// General
#include <stdlib.h>
#include <string.h>
#include <math.h>   /* #1154: isfinite, for AdcCalCoefficientFinite below */

// Harmony
#include "configuration.h"
#include "definitions.h"

// Project
#include "Util/StringFormatters.h"
#include "Util/Logger.h"
#include "Util/AdcEnableMask.h"   /* #1427 */
#include "Util/MeasSlot.h"        /* #1443(b) */
#include "state/data/BoardData.h"
#include "state/board/BoardConfig.h"
#include "HAL/ADC/MC12bADC.h"
#include "HAL/ADC/AdcThreshold.h"
#include "state/runtime/BoardRuntimeConfig.h"
#include "HAL/ADC.h"
#include "HAL/Power/PowerApi.h"   /* #1485: Power_StandbyHealthSample */
#include "../daqifi_settings.h"
#include "HAL/TimerApi/TimerApi.h"
#include "../streaming.h"

// FreeRTOS
#include "FreeRTOS.h"
#include "task.h"

// #877: reject a channel argument that a (uint8_t) cast would TRUNCATE --
// i.e. one outside [0,255] -- BEFORE the cast, so it cannot alias mod-256
// onto a channel that exists: 256 -> 0, 257 -> 1, and -1 -> 255 (a
// monitoring id on NQ1). ADC_FindChannelIndex then RESOLVES that aliased
// channel, so the #630 resolved-index guard downstream passes and the
// command reads or writes the wrong channel while returning OK.
//
// The range is the truncation range ONLY -- the #682 narrowing. Values in
// [0,255] are not truncated and fall through to the resolved-index guard,
// which handles the sparse id space -- AdcChannelResolve below, which #888
// made the one owner of that second test (it was open-coded, three different
// ways, at all nine sites). That space is sparse on BOTH variants: user ids
// 0..15 on NQ1 and 0..7 on NQ3, plus the monitoring block 248..255 on each
// (ADC_CHANNEL_3_3V .. ADC_CHANNEL_5VREF, AInConfig.h:240-247, pulled in by
// COMMON_MONITORING_CHANNELS_BOARDCONFIG). Widening this test to the
// per-variant user maximum would usurp that handling, which is the regression
// #682 had to undo.
//
// Kept as one helper rather than a copy per call site so the invariant is
// greppable. Two sites carried this test inline before #877 and NEITHER was
// propagated: SCPI_ADCVoltageGet's predates #678 entirely, and #678 itself
// (1c5f5ef2) added exactly one, in SCPI_ADCChanEnableSet -- as
// `> maxUserChannel`, which #682 then had to narrow to `> 255`. Nine other
// call sites went on casting unchecked, which is what #877 is.
//
// SCPIDIO.c solves the same problem, but it does NOT need this shape, and the
// difference is the sparse id space. DIO ids are dense 0..Size-1, so a single
// `index >= Size` test on an UNSIGNED comparison bounds both ends at once: its
// getters compare an `int` against a `size_t` Size, which promotes the int, so
// -1 becomes 0xFFFFFFFF and is rejected by the same test that rejects 256
// (verified on the bench 2026-08-25 -- `PWM:CHannel:ENable? -1` answers no
// value and queues an error, while `? 0` answers 0). #671's
// DIO_SingleChannelIndexValid is that one test factored out, not a separate
// range check. Here the id space is sparse, so a resolved-index test cannot
// bound the ARGUMENT and this range test has to exist in its own right.
//
// The message is short on purpose: the log buffer is 128 B wide and a longer
// line loses its tail. That is what the PRE-#682 form of this guard did --
// its text ran past the width and hid the hint, regressing test_630 -- and
// narrowing the guard is what fixed it.
//
// WHAT THIS DOES NOT COVER, and cannot: a token libscpi lexes as a DECIMAL
// number is already TRUNCATED to an integer by the time it arrives, so
// `CONF:ADC:SINGleend -0.5,1` hands this function 0 -- in range, and it
// writes channel 0. Measured on the bench 2026-08-25 (`SYST:ERR?` reads
// `0,"No error"` and channel 0's state changes), while the integer `-1` on
// the same command is correctly refused with -222. That is a parser-level
// class affecting EVERY integer channel parameter in the firmware, not just
// the ones cast to uint8_t, and is tracked as #880 -- no range test placed
// here could see it.
static bool AdcChannelArgInRange(scpi_t * context, int channel, const char * cmd)
{
    if (channel >= 0 && channel <= 255) {
        return true;
    }
    LOG_E("%s: channel %d out of range (max 255)", cmd, channel);
    SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
    return false;
}

/* #888: the SECOND half of every channel-argument check in this file. Where
 * AdcChannelArgInRange above bounds the ARGUMENT (the truncation range, so the
 * (uint8_t) cast below cannot alias), this resolves the bounded argument to a
 * table slot and rejects the ids that have no slot. Call them in that order:
 * this function casts, so the range test has to have run first.
 *
 * The reachable band is "in range for the cast but absent from the board's
 * channel table" -- on a 16-channel NQ1 every id from 16 to 255 except the
 * monitoring block 248..255. `CONF:ADC:chanCALM 99,1.0` is in it, and so is
 * whatever a client written against an NQ2/NQ3 channel count sends to an NQ1,
 * or any `range(0, 32)` sweep sends to all of them.
 *
 * Before this helper the file had THREE behaviours at this one bound, and the
 * spread is the whole reason #888 exists:
 *
 *   * SEVEN sites returned SCPI_RES_ERR having queued nothing themselves, so
 *     libscpi's processCommand supplied its generic -200 Execution error
 *     (`if (!context->cmd_error) SCPI_ErrorPush(... EXECUTION_ERROR)`). Not
 *     silent -- UNSPECIFIC, and with SYST:LOG? empty nothing named the channel;
 *   * MEASure:VOLTage:DC? pushed a BARE -222 with no log, so it classified
 *     correctly and still named nothing;
 *   * the two-arg CONFigure:ADC:CHANnel pushed -222 AND logged the channel.
 *
 * The third is the target shape and this helper is it. Routing the two already
 * correct sites through it too is deliberate: leaving them open-coded is what
 * lets the file drift back apart, which it has done four times (#630, #678 /
 * #682, #720, #877 -- each pass fixing the sites in its own scope).
 *
 * `hint` appends a per-command remedy and is NULL at eight of the nine sites.
 * It exists so CONFigure:ADC:CHANnel keeps the text #1039 sized for it: that
 * command's two-arg and one-arg (mask) forms are told apart by argument COUNT,
 * so a client that meant a mask lands on this bound and the remedy naming both
 * forms is the actionable half of the message. Converging the file onto one
 * behaviour must not silently delete it.
 *
 * Log budget (the #1000 class -- Logger's effective ceiling is 125 bytes:
 * LOG_MESSAGE_SIZE 128 less vsnprintf's 2-byte and the clamp's 3-byte
 * reservation, Logger.c:292,299). Without a hint the worst case is the longest
 * cmd (19, "CONF:ADC:SINGleend?") + 26 fixed + 11 for a 32-bit %d = 56. With
 * CONFigure:ADC:CHANnel's hint it is 21 + 26 + 11 + 62 = 120, margin 5 -- the
 * same total #1039 computed, because the emitted bytes are unchanged there.
 *
 * Do NOT add a numeric valid range to this message. Size is the array entry
 * count (user + monitoring), not the settable channel-id range, which is
 * sparse and per-variant (NQ1 user 0..15 + monitoring 248..255; NQ3 0..7), so
 * any number printed here is wrong on some board (#630 review).
 */
static bool AdcChannelResolve(scpi_t * context, int channel, const char * cmd,
                              const char * hint, size_t * index)
{
    const AInArray * pBoardConfigAInChannels = BoardConfig_Get(
            BOARDCONFIG_AIN_CHANNELS,
            0);
    size_t resolved = ADC_FindChannelIndex((uint8_t) channel);

    /* Size is already size_t (ArrayWrapper.h:20), so no cast: both operands
     * are unsigned and (size_t)-1, what ADC_FindChannelIndex returns for an id
     * with no entry, is the largest representable value and fails this test. */
    if (resolved < pBoardConfigAInChannels->Size) {
        *index = resolved;
        return true;
    }

    /* log_budget: max=21,62 -- the two %s, in order. `cmd` is the longest
     * spelling any of the nine callers passes, CONFigure:ADC:CHANnel (21);
     * `hint` is the one non-NULL argument, CONFigure:ADC:CHANnel's remedy
     * (62). 21 + 62 + 26 fixed + 11 for a 32-bit %d = 120, margin 5, the
     * same total the sizing above derives. */
    LOG_E("%s: channel %d not addressable%s", cmd, channel,
          (hint != NULL) ? hint : "");
    SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
    return false;
}

// #1154: CONFigure:ADC:chanCALM / chanCALB took ANY double for the
// calibration coefficient, including one that overflows to +-inf --
// `CONF:ADC:chanCALB 0,1e400` stored `inf` and SYST:ERR? read
// 0,"No error" (measured on an NQ1, serial 7E2837886201026A). volts =
// m*counts + b is then not computable and nothing tells the client.
//
// SCOPE: #1154 is a decision ticket and deliberately declines to set a
// magnitude bound -- what the legitimate coefficient range is, and whether
// USECal 2 (raw) or the factory-vs-user split narrows it further, is left
// open for a future ticket. This guard answers only the one question the
// ticket itself already settles: "at minimum, non-finite should be
// rejected -- there is no calibration workflow that wants inf, and it is
// the case with no defensible reading." A finite value, however large, is
// accepted exactly as before this fix.
//
// -222 (SCPI_ERROR_DATA_OUT_OF_RANGE) matches AdcChannelArgInRange above,
// the other bounded-argument guard this pair of setters already has.
//
// SETTER-SIDE ONLY, on purpose: daqifi_settings_LoadADCCalSettings
// (daqifi_settings.c) copies NVM straight into the runtime array with a
// plain field assignment and never calls this helper or
// ADCChanCalmSetClaimed/ADCChanCalbSetClaimed -- so a board that already
// has inf stored (from before this fix, or from #908's boot re-stamping
// path, tracked as its own ticket/PR at #1077) keeps LOADing it exactly as
// before. Checked by reading daqifi_settings.c, not assumed: neither
// LoadADCCalSettings nor SaveADCCalSettings references this function or
// either ...Claimed callback. A setter-side-only guard therefore cannot
// make an already-stored out-of-range value unloadable, which answers
// #1154's third open question (does rejecting break SAVEcal/LOADcal
// round-trip?) -- no, because the load path never runs through here.
//
// Deliberately NOT the same fix as #1149/#1144's CapJsonDouble
// (SCPIInterface.c), which spells a non-finite calibration double as JSON
// null in CONF:CAP:JSON? rather than refusing it -- that emitter-side fix
// is not made redundant by this one, since #908's boot re-stamping path can
// still put inf into CalM/CalB with no setter call at all, so the emitter
// still has to stay robust regardless of this guard.
static bool AdcCalCoefficientFinite(scpi_t * context, double value, const char * cmd)
{
    if (isfinite(value)) {
        return true;
    }
    /* log_budget: max=40 -- `cmd` is a string literal naming the command
     * that refused. Both call sites pass "CONF:ADC:chanCALM" / "chanCALB"
     * (17 bytes); the longest it could become is the full registered
     * spelling CONFigure:ADC:CHANCALM (22, SCPIInterface.c:9316), so 40
     * carries both -- 46 fixed + 40 = 86, margin 39.
     *
     * BOUNDED, NOT SHORTENED, deliberately. The message's whole value is
     * naming WHICH coefficient was refused, so trading that for bytes
     * would swap one observability defect for another; at margin 39 there
     * is nothing to buy. Annotating also leaves the emitted message
     * byte-identical, which keeps this a comment-only change. */
    LOG_E("%s: coefficient is not finite (NaN/inf rejected)", cmd);
    SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
    return false;
}

/* #1443(b): one slot of a MEAS:VOLT:DC? reply, for both the single- and the
 * all-channel form, so the two cannot disagree about a slot:
 *   disabled                      -> 0 (unchanged);
 *   enabled, not converted since  -> MEAS_NAN_TEXT, the SCPI not-a-number
 *   boot or the last power-up        value, at every precision;
 *   enabled and converted         -> the latest conversion.
 * "Converted" is BoardData_AInLatestConverted, never the slot's Timestamp:
 * idle results are stamped with the stream timer, which is 0 until the first
 * stream, so the old `Timestamp < 1` test in the all-channel form reported a
 * real idle conversion as 0. */
static void MeasEmitSlot(scpi_t * context, bool enabled, size_t index,
        uint8_t precision) {
    const AInSample * pAInLatest = BoardData_Get(BOARDDATA_AIN_LATEST, index);
    if (pAInLatest != NULL) {
        switch (MeasSlot_Decide(enabled, BoardData_AInLatestConverted(index))) {
            case MEAS_SLOT_NAN:
                SCPI_ResultCharacters(context, MEAS_NAN_TEXT,
                        sizeof (MEAS_NAN_TEXT) - 1u);
                return;
            case MEAS_SLOT_VALUE:
                SCPI_ResultVoltage(context, ADC_ConvertToVoltage(pAInLatest),
                        precision);
                return;
            case MEAS_SLOT_ZERO:
            default:
                break;
        }
    }
    SCPI_ResultVoltage(context, 0.0, precision);
}

scpi_result_t SCPI_ADCVoltageGet(scpi_t * context) {
    int channel;
    uint32_t *pAInLatestSize;
    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);
    StreamingRuntimeConfig *pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    uint8_t precision = (pStreamCfg != NULL) ? pStreamCfg->VoltagePrecision : 4;

    // #874: ABSENT selects the all-channel form; PRESENT-but-unparseable must
    // not -- see SCPI_OptionalParamInt32 (SCPIInterface.h) for the contract.
    // `MEAS:VOLT:DC? BANANA` used to answer with every channel's voltage,
    // which a client reading one value parses as its channel's.
    SCPI_OptionalParam chanOpt = SCPI_OptionalParamInt32(context, &channel);
    if (chanOpt == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (chanOpt == SCPI_OPT_PRESENT) {
        // Get single
        // #877: same truncation test as before, now via the shared helper so
        // every site in this file is found by one grep. It also gains the
        // LOG_E the bare push did not emit (standing rule: the reason for a
        // SCPI error is retrievable through SYST:LOG?).
        if (!AdcChannelArgInRange(context, channel, "MEAS:VOLT:DC?")) {
            return SCPI_RES_ERR;
        }
        uint8_t ch = (uint8_t)channel;
        // #888: was a BARE -222 with no log -- it classified correctly and
        // still named nothing, so SYST:LOG? was empty. Same code now, plus the
        // log, from the one helper every site in this file shares.
        size_t index;
        if (!AdcChannelResolve(context, channel, "MEAS:VOLT:DC?", NULL,
                               &index)) {
            return SCPI_RES_ERR;
        }

        // Monitoring channels (ID >= 248) are not being refreshed when
        // OBDiag is disabled during active streaming — return an error so
        // the user knows the reading would be stale/meaningless. Gate on
        // Running (actual hardware state) rather than IsEnabled (user
        // intent) so the guard lifts the instant Streaming_Stop re-enables
        // the EOS interrupt, even if IsEnabled is still mid-reconfig.
        if (ch >= ADC_CHANNEL_3_3V &&
            pStreamCfg->Running && !pStreamCfg->OnboardDiagEnabled) {
            LOG_E("MEAS:VOLT:DC? ch%d: monitoring disabled (OBDiag=0 during streaming)", (int)ch);
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        }

        /* #1485: in standby the stored values are frozen and have no age, and
         * a frozen value presented as a measurement is exactly what the
         * standby rule forbids. A user input is not measured there, so it
         * refuses, enabled or not. A monitoring channel answers a fresh value
         * (Power_StandbyHealthSample) or refuses. The 10V monitor refuses
         * outright -- it does not follow its rail (10.69-11.22 V read with
         * the rail off, one NQ1, 2026-12-14). */
        const tPowerData *pPower = BoardData_Get(BOARDDATA_POWER_DATA, 0);
        if (pPower != NULL && pPower->powerState == STANDBY) {
            if (ch < ADC_CHANNEL_3_3V) {
                LOG_E("MEAS:VOLT:DC? ch%d: inputs are not measured in standby (#1485)",
                      (int)ch);
                SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
                return SCPI_RES_ERR;
            }
            if (ch == ADC_CHANNEL_10V) {
                LOG_E("MEAS:VOLT:DC? ch%d: 10V monitor not available in standby (#1485)",
                      (int)ch);
                SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
                return SCPI_RES_ERR;
            }
            if (!Power_StandbyHealthSample()) {
                LOG_E("MEAS:VOLT:DC? ch%d: no fresh reading in standby (#1485)",
                      (int)ch);
                SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
                return SCPI_RES_ERR;
            }
        }

        MeasEmitSlot(context,
                pRuntimeAInChannels->Data[index].IsEnabled, index, precision);
    } else {
        // Get all
        size_t i = 0;

        pAInLatestSize = BoardData_Get(
                BOARDDATA_AIN_LATEST_SIZE,
                0);

        /* #1485 r2: the monitoring slots follow the single-channel contract
         * in standby (fw#1499 r1 audit): a fresh sample first, or -200 when
         * none can be taken. A list has no per-slot error, so what the
         * single form refuses answers the SCPI not-a-number value here: the
         * 10V monitor and every enabled user input. */
        const tPowerData *pPowerAll = BoardData_Get(BOARDDATA_POWER_DATA, 0);
        const bool standbyAll = (pPowerAll != NULL) &&
                                (pPowerAll->powerState == STANDBY);
        const AInArray *pAInConfig = BoardConfig_Get(BOARDCONFIG_AIN_CHANNELS, 0);
        if (standbyAll && !Power_StandbyHealthSample()) {
            LOG_E("MEAS:VOLT:DC?: no fresh monitor reading in standby (#1485)");
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        }

        for (i = 0; i<*pAInLatestSize; ++i) {
            if (standbyAll && pAInConfig != NULL &&
                pRuntimeAInChannels->Data[i].IsEnabled &&
                i < pAInConfig->Size &&
                (pAInConfig->Data[i].DaqifiAdcChannelId < ADC_CHANNEL_3_3V ||
                 pAInConfig->Data[i].DaqifiAdcChannelId == ADC_CHANNEL_10V)) {
                SCPI_ResultCharacters(context, MEAS_NAN_TEXT,
                        sizeof (MEAS_NAN_TEXT) - 1u);
                continue;
            }
            MeasEmitSlot(context,
                    pRuntimeAInChannels->Data[i].IsEnabled, i, precision);
        }
    }

    return SCPI_RES_OK;
}

static scpi_result_t ADCChanEnableSetClaimed(scpi_t * context);

/* #1427: how many slots the enable QUERY reports -- one bit per slot of the
 * first analog module's span. The ONE source of that width: the query's mask
 * loop and the setter's range check both call this, so a mask the query can
 * return is always a mask the setter accepts (Util/AdcEnableMask.h). On NQ1
 * the span is the 16 user channels; on NQ3 Data[0] is the MC12b module, so
 * the span is the 8 AD7609 user channels plus 8 always-on monitoring channels
 * (NQ3BoardConfig.c), and the query reports those as bits 8-15. */
static size_t AdcEnableMaskWidth(const tBoardConfig * pBoardConfig) {
    return pBoardConfig->AInModules.Data[0].Size;
}

/* #1112 round 3: the widest user-channel span the one-argument mask form can
 * touch. maxUserChannel below is 7 (NQ3) or 15 (every other variant), so 16
 * entries is the hard ceiling on how many per-channel writes ONE
 * CONF:ADC:CHANnel <mask> can stage -- and the staging arrays are sized from
 * this, so the loop bound and the array capacity cannot drift apart. */
#define ADC_MASK_MAX_USER_CHANNELS 16u

/* #847: the claim is taken HERE and released on the single path out, so no
 * error return inside the body can leak it. The body is 259 lines with twelve
 * returns; wrapping it is what makes the release provably unconditional.
 *
 * The claim replaces the old inline stream-state guard, in the same position,
 * so the order in which this command reports its errors is unchanged. */
scpi_result_t SCPI_ADCChanEnableSet(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:ADC:CHANnel");
    }
    scpi_result_t result = ADCChanEnableSetClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t ADCChanEnableSetClaimed(scpi_t * context) {
    int param1, param2;
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    const tBoardConfig * pBoardConfig = BoardConfig_Get(
            BOARDCONFIG_ALL_CONFIG, 0);
    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);
    AInArray * pBoardConfigAInChannels = BoardConfig_Get(
            BOARDCONFIG_AIN_CHANNELS,
            0);

    // The stream-state rejection for this command is in the WRAPPER above, not
    // here: Streaming_BeginConfigChange() performs it and takes the claim in
    // one critical section (#847). The rationale it enforces is #116's, and is
    // kept here because it is about THIS body:
    //
    // #116: reject channel enable/disable while streaming is active. The sample
    // pool element stride is fixed at StartStreamData for the then-current channel
    // count (AInSampleList_InitializeExternal is only called at stream start, never
    // mid-stream), so changing the channel set live would desync the pool layout
    // from the ISR write width. The old behavior here silently re-capped the
    // frequency (LOG_I only) without re-partitioning the pool — unsound and
    // invisible to the client. The contract is: stop streaming, reconfigure,
    // restart -- the same one every SYST:MEM:* command states, and since #857
    // they reach it through this same claim. (This sentence used to say "mirror
    // SCPI_MemRejectIfStreaming", which #857 deleted; that guard was also the
    // one hand-rolling the && form this comment goes on to warn against, so it
    // was the wrong thing to point at even while it existed.)
    // Rejecting BEFORE ADC_WriteChannelStateAll() leaves both
    // runtime config and ADC hardware untouched (no snapshot/rollback needed).
    //
    // The claim tests IsEnabled || Running -- never && -- because the two flags
    // are set/cleared in separate steps at stream start/stop (StartStreaming
    // arms IsEnabled, then Streaming_UpdateState flips Running; stop clears
    // them in turn), so an && test would read false for the whole interval
    // between them and a concurrent SCPI session (USB pri 7 vs WiFi pri 2)
    // could slip a channel change through after the pool/mapping was sized.

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    // #874: this is THE bug the issue was filed for. ABSENT selects the
    // one-argument MASK form; PRESENT-but-unparseable must not -- see
    // SCPI_OptionalParamInt32 (SCPIInterface.h). Before this guard,
    // `CONF:ADC:CHAN 0,BANANA` (and the same command's other spelling,
    // `ENAble:VOLTage:DC 0,BANANA`) queued -104 and then ran the mask form
    // with param1 as the mask -- mask 0 disables EVERY analog channel, and the
    // client was never told its channel configuration had been replaced.
    // Measured on hardware: mask 7 -> `CONF:ADC:CHAN 0,BANANA` -> mask 0.
    SCPI_OptionalParam stateOpt = SCPI_OptionalParamInt32(context, &param2);
    if (stateOpt == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (stateOpt == SCPI_OPT_PRESENT) {
        // Single-channel form: (channel, state). NOT a bitmask — the one-arg
        // form CONF:ADC:CHAN <mask> is the bitmask path (see #630).

        // #678: reject a channel value that would be TRUNCATED by the (uint8_t)
        // cast below — i.e. outside [0,255] — BEFORE the cast, so a value >= 256
        // cannot alias mod-256 onto a valid user channel (256->0, 257->1, ...
        // 271->15), which the old code silently enabled/disabled returning OK.
        // Scope the guard to the truncation range ONLY (> 255): values in
        // [0,255] are NOT truncated and fall through to the existing #630
        // resolved-index guard + variant switch, which reject non-settable ids
        // (16..255) with their own "not addressable" message. Narrowing to > 255
        // (was `> maxUserChannel`, #678 follow-up) keeps this guard from usurping
        // #630's gap-id handling — the broader form intercepted 16..255 and
        // replaced #630's message, and its longer text truncated past the 128 B
        // log-buffer width, hiding the hint (regressed test_630). Message kept
        // short so the hint survives untruncated.
        // #877: deliberately NOT AdcChannelArgInRange -- this is the one site
        // whose hint is worth its own text, because the two-arg and one-arg
        // (mask) forms are told apart by the argument COUNT, so a client that
        // meant a mask lands here. Same predicate, same -222.
        if (param1 < 0 || param1 > 255) {
            LOG_E("CONF:ADC:CHAN: channel %d out of range (max 255); use one-arg "
                  "<mask> to enable by bitmask", param1);
            SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
            return SCPI_RES_ERR;
        }

        // #630: bounds-check BEFORE dereferencing. ADC_FindChannelIndex returns
        // (size_t)-1 for an id not present in the channel table (e.g.
        // CONF:ADC:CHAN 16,1 on NQ1, or 65535,1 → id 255), and the old code
        // read channel->Type at Data[(size_t)-1] — a wild OOB read — before the
        // range check caught it. Guard first, then it is safe to index.
        //
        /* #888: this site's -222-plus-LOG_E is the shape the other eight were
         * converged onto, so it now calls the shared helper rather than
         * open-coding the behaviour it donated. The EMITTED BYTES are
         * unchanged -- the text below is the same message #1039 sized, moved
         * into the helper's `hint` argument, which is why that analysis is
         * restated on AdcChannelResolve rather than dropped:
         *
         * #1039 (#1000 class): the old text was 170 fixed bytes plus one %d
         * (11 at the 32-bit worst case, "-2147483648"), a 181-byte worst case
         * against Logger's 125-byte effective ceiling (LOG_MESSAGE_SIZE 128,
         * minus vsnprintf's 2-byte and the clamp's 3-byte reservation in
         * LogMessageFormatImpl) -- so the tail was cut on every firing, and
         * the tail was the remedy naming the one-arg <mask> form. The text
         * here is 109 fixed bytes, worst case 109+11 = 120, margin 5.
         *
         * What was dropped is the parenthetical gloss "(not a settable analog
         * channel)", which restates "not addressable"; both legal argument
         * forms -- the actionable half -- are kept. The command path is
         * spelled out in full, CONFigure:ADC:CHANnel, copied verbatim from its
         * registration (SCPIInterface.c:8768) rather than printed as the short
         * form CONF:ADC:CHAN this message used to carry: both are legal
         * spellings a device accepts (utils.c's matchPattern/compareStr), but
         * a diagnostic whose text differs from the registered string cannot be
         * kept in sync with a later rename mechanically -- only a verbatim
         * copy can (PR #1110 review item 5, worker ruling 2026-09-16).
         *
         * The helper prints "<cmd>: channel %d not addressable" and appends
         * the hint, so cmd + hint below reproduce those 109 bytes exactly. Do
         * NOT report a numeric valid range -- see AdcChannelResolve. */
        size_t channelIndex;
        if (!AdcChannelResolve(context, param1, "CONFigure:ADC:CHANnel",
                               "; two-arg form is <channel>,<state>, "
                               "one-arg form is a <mask>.",
                               &channelIndex)) {
            return SCPI_RES_ERR;
        }

        AInRuntimeConfig* channelRuntimeConfig =
                &pRuntimeAInChannels->Data[channelIndex];
        AInChannel* channel = &pBoardConfigAInChannels->Data[channelIndex];
        const AInModule* module = ADC_FindModule(channel->Type);

        // Board variant-aware channel enable logic
        uint8_t boardVariant = pBoardConfig->BoardVariant;
        uint8_t channelId = (uint8_t) param1;
        
        switch (boardVariant) {
            case 1: // NQ1: User channels 0-15 (MC12bADC), monitoring channels always on
                if (channelId <= 15) {
                    if (module->Type == AIn_MC12bADC && channel->Config.MC12b.IsPublic) {
                        channelRuntimeConfig->IsEnabled = (param2 > 0);
                    } else {
                        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
                        return SCPI_RES_ERR; // Private or wrong type
                    }
                } else {
                    // #682 gate: monitoring-channel ids (248..255) resolve to a valid
                    // table index — so the #630 guard above does NOT fire — but are
                    // not user-settable. Push the specific error so they reject with
                    // -222 like the gap-ids, not libscpi's default -200 (the narrowed
                    // #678 guard newly lets these reach this branch).
                    SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
                    return SCPI_RES_ERR; // Monitoring channels not user-controllable
                }
                break;
                
            case 3: // NQ3: User channels 0-7 (AD7609), monitoring channels always on
                if (channelId <= 7) {
                    if (module->Type == AIn_AD7609) {
                        channelRuntimeConfig->IsEnabled = (param2 > 0);
                    } else {
                        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
                        return SCPI_RES_ERR; // Wrong type for NQ3 user channels
                    }
                } else {
                    // #682 gate: monitoring ids reject with -222 (not default -200).
                    SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
                    return SCPI_RES_ERR; // Monitoring channels not user-controllable
                }
                break;
                
            default: // NQ2 or unknown variants
                // Legacy behavior for compatibility
                if (module->Type == AIn_MC12bADC) {
                    if (channel->Config.MC12b.IsPublic) {
                        channelRuntimeConfig->IsEnabled = (param2 > 0);
                    } else {
                        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
                        return SCPI_RES_ERR; // Private channel — not settable
                    }
                } else {
                    channelRuntimeConfig->IsEnabled = (param2 > 0);
                }
                break;
        }
    } else {
        // Channel mask - board variant-aware bulk enable
        uint8_t boardVariant = pBoardConfig->BoardVariant;
        uint8_t maxUserChannel = (boardVariant == 3) ? 7 : 15; // NQ3: 0-7, others: 0-15

        /* #1427: refuse a mask the enable query could never report -- a
         * negative value, or any bit at or above the query's width -- BEFORE
         * anything is staged, so a refused command changes nothing. The loop
         * below reads only bits 0..maxUserChannel, so such bits used to be
         * dropped without a word: 65536 disabled every analog channel and
         * answered OK, and -1 enabled every one. The width is the QUERY's,
         * not maxUserChannel, so a saved query reply always round-trips; on
         * NQ3 that keeps bits 8-15 (always-on monitoring channels) accepted
         * and ignored, as before. See Util/AdcEnableMask.h. */
        const size_t queryWidth = AdcEnableMaskWidth(pBoardConfig);
        if (!AdcEnableMask_InRange(param1, queryWidth)) {
            LOG_E("CONFigure:ADC:CHANnel: mask %d has bits beyond the %u "
                  "channels ENAble:VOLTage:DC? reports",
                  param1, (unsigned) queryWidth);
            SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
            return SCPI_RES_ERR;
        }

        /* #1112 round 3 -- STAGE THE MASK, THEN APPLY IT ATOMICALLY.
         *
         * Each IsEnabled is a properly-aligned bool, so one store is already
         * atomic on PIC32MZ (CLAUDE.md atomicity rules) -- which is why the
         * single-channel branch above needs no section. What is NOT atomic is
         * this COMMAND: the mask form writes up to 16 of them in ascending
         * channel order, and the enabled-set the operator asked for exists only
         * once the last one has landed. Preempted mid-loop, the array holds an
         * intermediate that was never commanded -- `CONF:ADC:CHAN 1` followed by
         * `CONF:ADC:CHAN 2` passes through {0}, {}, {1}, and
         * `CONF:ADC:CHAN 3` -> `CONF:ADC:CHAN 514` passes through {0,1}, {1},
         * ..., {1,9}. A reader on the OTHER SCPI transport that samples there
         * describes a device configuration that never existed as a commanded
         * one: CONF:CAP:JSON? reports a scan list, and per-channel
         * scan_offset_ticks derived from it, for the intermediate.
         *
         * MC12b_ComputeScanList (HAL/ADC/MC12bADC.c) is that reader, and #1112
         * round 3 gives it its own critical section so its <=48 flag reads are
         * one snapshot. That half alone only NARROWS this window -- it stops
         * the reader STRADDLING this loop, not the reader landing inside it --
         * so both halves ship together, the same pairing #1048/#1054 make for
         * CalM/CalB and #1086 makes for the AD7609 Range (ADCChanRangeSetClaimed
         * / SCPI_ADCChanRangeGet below): neither half is sufficient alone.
         *
         * The resolve pass keeps ADC_FindChannelIndex/ADC_FindModule and the
         * variant switch OUTSIDE the section, so what runs with interrupts
         * masked is <=16 byte stores -- not ~16 table searches. The arms below
         * are otherwise untouched: each one's `channelRuntimeConfig->IsEnabled =
         * value;` became `maskTargets[index] = channelRuntimeConfig;`, so which
         * channels a variant may write is decided by exactly the same code as
         * before. A NULL slot means "this variant does not write this channel".
         *
         * The claim the wrapper holds does not substitute for this. It keeps a
         * STREAM out; it does not keep out the readers that deliberately take no
         * claim and reach this array from the other transport -- CONF:CAP:JSON?,
         * SYST:SYSInfoPB?, and the streaming-cap terms. */
        AInRuntimeConfig* maskTargets[ADC_MASK_MAX_USER_CHANNELS] = { NULL };
        bool maskValues[ADC_MASK_MAX_USER_CHANNELS] = { false };

        for (size_t index = 0; index <= maxUserChannel; ++index) {
            size_t channelIndex = ADC_FindChannelIndex((uint8_t) index);
            if (channelIndex < pBoardConfigAInChannels->Size) {
                AInRuntimeConfig* channelRuntimeConfig =
                        &pRuntimeAInChannels->Data[channelIndex];
                AInChannel* channel = &pBoardConfigAInChannels->Data[channelIndex];
                const AInModule* module = ADC_FindModule(channel->Type);
                bool value = (bool) ((param1 & (1 << index)) > 0);

                maskValues[index] = value;

                switch (boardVariant) {
                    case 1: // NQ1: MC12bADC user channels 0-15
                        if (module->Type == AIn_MC12bADC && channel->Config.MC12b.IsPublic) {
                            maskTargets[index] = channelRuntimeConfig;
                        }
                        break;

                    case 3: // NQ3: AD7609 user channels 0-7
                        if (module->Type == AIn_AD7609) {
                            maskTargets[index] = channelRuntimeConfig;
                        }
                        break;

                    default: // NQ2 or legacy
                        if (module->Type == AIn_MC12bADC) {
                            if (channel->Config.MC12b.IsPublic) {
                                maskTargets[index] = channelRuntimeConfig;
                            }
                        } else {
                            maskTargets[index] = channelRuntimeConfig;
                        }
                        break;
                }
            }
        }

        /* Holds the stores and nothing else -- no lookup, no logging, no
         * blocking call, the constraint #1086's section states in full. Task
         * context only: this is a SCPI callback. */
        taskENTER_CRITICAL();
        for (size_t index = 0; index <= maxUserChannel; ++index) {
            if (maskTargets[index] != NULL) {
                maskTargets[index]->IsEnabled = maskValues[index];
            }
        }
        taskEXIT_CRITICAL();
        // Note: Monitoring channels (>maxUserChannel) are always enabled and not user-controllable
    }
    uint16_t activeType1ChannelCount = 0;
    uint16_t totalEnabledPublicChannels = 0;
    Streaming_CountActiveChannels(&activeType1ChannelCount,
                                  &totalEnabledPublicChannels,
                                  NULL);
    uint64_t freq = pRunTimeStreamConfig->Frequency;
    uint32_t clkFreq = TimerApi_FrequencyGet(pBoardConfig->StreamingConfig.TimerIndex);

    // Frequency capping (see streaming.h) — includes the WiFi wire-rate term
    // when ActiveInterface==WiFi on top of the ADC/ISR/tick constraints (#522).
    {
        uint32_t maxFreq = Streaming_ComputeMaxFreqForConfig();
        if (freq > maxFreq) {
            LOG_I("Frequency capped: %u Hz -> %u Hz (%u ch, %u type1)",
                  (unsigned)freq, (unsigned)maxFreq,
                  (unsigned)totalEnabledPublicChannels,
                  (unsigned)activeType1ChannelCount);
            freq = maxFreq;
        }
    }

    // CRITICAL: Always call ADC_WriteChannelStateAll() to enable/disable channel interrupts
    // This must happen even when streaming is off, so channels are ready when streaming starts
    if (!ADC_WriteChannelStateAll()) {
        return SCPI_RES_ERR;
    }

    // If streaming is globally disabled, channel states updated but no timer
    // recalculation needed.
    //
    // #847: this is now the branch taken on every normal path. The wrapper
    // holds the config-change claim for the whole of this function, and
    // SCPI_StartStreaming's arm-time critical section refuses to publish
    // IsEnabled while it is held -- so START can no longer flip it under us.
    //
    // That matters because of what the fall-through DID: before #847 it was
    // reachable ONLY through the race (the guard at entry rejects when
    // IsEnabled is already set), and there it overwrote ClockPeriod,
    // Frequency, TSClockPeriod and ChannelScanFreqDiv on the session START had
    // just armed -- a channel-enable command silently re-rating a live stream
    // to its own locally-capped freq. It is kept as a defensive path rather
    // than deleted because "unreachable" here rests on every arm site
    // observing the claim, which is an invariant across three call sites in
    // another file rather than something this function can enforce.
    if (!pRunTimeStreamConfig->IsEnabled) {
        return SCPI_RES_OK;
    }

    // Individual channel frequencies default to 0 - use 1kHz as reasonable default
    // This maintains Arghya's original design for individual channel frequency control
    if (freq == 0) {
        freq = 1000; // Default to 1kHz for individual channel sampling
    }

    // Guard against invalid timer configuration returning 0 clock frequency
    if (clkFreq == 0) {
        LOG_E("SCPI_ADCChanEnableSet: Invalid timer clock frequency (timer index %u)",
              pBoardConfig->StreamingConfig.TimerIndex);
        return SCPI_RES_ERR;
    }

    // PIC32MZ type-B timer counts 0..PR inclusive (PR+1 cycles per match).
    {
        uint32_t periodCycles = (clkFreq + freq - 1) / freq;
        if (periodCycles < 2) periodCycles = 2;
        pRunTimeStreamConfig->ClockPeriod = periodCycles - 1;
        Streaming_NoteRateConfigured();   /* #730 */
    }
    pRunTimeStreamConfig->Frequency = freq;
    pRunTimeStreamConfig->TSClockPeriod = 0xFFFFFFFF;
    // #107: Type-2 (muxed) channels scan every tick at the full rate (not the old
    // freq/1000 throttle that pinned them to 1 kHz). Mirrors SCPI_StartStreaming.
    pRunTimeStreamConfig->ChannelScanFreqDiv = 1;

    return SCPI_RES_OK;
}

scpi_result_t SCPI_ADCChanEnableGet(scpi_t * context) {
    int param1;

    // BOARDCONFIG_ALL_CONFIG, not BOARDCONFIG_VARIANT: the latter returns
    // &boardConfig.BoardVariant -- a uint8_t*, widened to void* so nothing
    // diagnoses it -- and every `pBoardConfig->` below then reads at a member
    // offset from THAT byte's address. It resolves correctly today only
    // because BoardVariant happens to be the first member of tBoardConfig, so
    // the two addresses coincide; reordering the struct would silently
    // mis-resolve these loops. ALL_CONFIG returns &boardConfig, which is what
    // the declared type says -- the idiom already used earlier in this file.
    tBoardConfig * pBoardConfig = BoardConfig_Get(
            BOARDCONFIG_ALL_CONFIG,
            0);

    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);

    // #874: a malformed channel argument must not silently answer with the
    // whole enable MASK instead -- see SCPI_OptionalParamInt32
    // (SCPIInterface.h). A client asking for one channel and parsing "7" as
    // that channel's state is the failure this prevents.
    SCPI_OptionalParam chanOpt = SCPI_OptionalParamInt32(context, &param1);
    if (chanOpt == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (chanOpt == SCPI_OPT_PRESENT) {
        // Single channel
        // #877: reject before the (uint8_t) narrowing -- see
        // AdcChannelArgInRange.
        if (!AdcChannelArgInRange(context, param1, "CONF:ADC:CHAN?")) {
            return SCPI_RES_ERR;
        }
        // TODO: This function should be able to read which version of the board we are using and assign the ADC channels associated that version
        // #888: was a bare `return SCPI_RES_ERR` -- libscpi then supplied its
        // generic -200 and nothing named the channel. Now -222 plus the log.
        size_t index;
        if (!AdcChannelResolve(context, param1, "CONF:ADC:CHAN?", NULL,
                               &index)) {
            return SCPI_RES_ERR;
        }

        if (pRuntimeAInChannels->Data[index].IsEnabled) {
            SCPI_ResultInt32(context, 1);
        } else {
            SCPI_ResultInt32(context, 0);
        }
    } else {
        uint32_t mask = 0;
        size_t i = 0;
        // TODO: This function should be able to read which version of the board we are using and report the ADC channels associated that version
        /* #1427: the width the setter's range check also uses -- see
         * AdcEnableMaskWidth. */
        const size_t width = AdcEnableMaskWidth(pBoardConfig);
        for (i = 0; i < width; ++i) {
            if (pRuntimeAInChannels->Data[i].IsEnabled) {
                mask |= (1 << i);
            }
        }
        SCPI_ResultInt32(context, mask);
    }

    return SCPI_RES_OK;
}

static scpi_result_t ADCChanSingleEndSetClaimed(scpi_t * context);

/* #885: this setter had NO stream guard of any kind -- not even the
 * Running-only test #873 replaced. It writes AInRuntime.Data[i].IsDifferential
 * and then pushes the whole channel state to the ADC SFRs via
 * ADC_WriteChannelStateAll(), so a mid-session call re-runs the whole-board
 * ADC state write (ADC_WriteChannelStateAll, HAL/ADC.c:218) under a running
 * acquisition AND invalidates the description of the stream that the client
 * is already holding.
 *
 * What that write does NOT do is move a multiplexer. An earlier revision of
 * this comment said it "re-wires the input multiplexer"; that is false on
 * both variants this repo builds. MC12b_WriteStateAll
 * (HAL/ADC/MC12bADC.c:161-206) never reads IsDifferential -- it clears
 * gpModuleRuntimeConfigMC12->IsEnabled for the duration, calls
 * MC12b_WriteStateSingle for each MC12b entry it iterates
 * (ADCHS_ModulesEnable / ADCHS_ModulesDisable), rebuilds gType1EnabledMask,
 * and re-issues ADCHS_ChannelResultInterruptDisable for every Type-1 channel
 * and for CH3. The only code that turns IsDifferential into a mux setting is
 * AD7173_WriteStateSingle (HAL/ADC/AD7173.c:227), which
 * ADC_WriteChannelStateAll cannot reach: it dispatches only to
 * MC12b_WriteStateAll and to AD7609_WriteStateAll, and the latter is a NULL
 * check and nothing else (HAL/ADC/AD7609.c:327). AD7173.c is excluded from
 * BOTH build configurations, and there are only two -- `default` and `Nq3`
 * (firmware/daqifi.X/nbproject/configurations.xml). The mid-session hazard is
 * therefore the stale description plus a whole-list ADC re-write during
 * acquisition, not a mux change.
 *
 * That description is `analog_in_port_rse` -- one bit per channel, built from
 * IsDifferential (NanoPB_Encoder.c). Exactly two statements about it are
 * load-bearing here, and both were checked rather than assumed:
 *
 *   * it is NOT in the streaming field set -- the per-sample flags built in
 *     streaming.c are msg_time_stamp / analog_in_data / digital_data /
 *     digital_port_dir, and rse is in neither those nor the SD file header;
 *   * the only path that encodes it is the on-demand SYST:SYSInfoPB? reply
 *     (fields_info -> SCPI_SysInfoGet, SCPIInterface.c).
 *
 * So a client that read the channel map before START and then flipped a
 * channel to differential at sample 10,000 gets samples whose meaning no
 * longer matches the map it parsed, with nothing in the stream marking where
 * it changed. (Deliberately NOT claimed here: anything about what the CSV and
 * JSON encoders put at the head of a session. They do each emit a header, on
 * every interface, and neither carries rse -- but that is a second subject and
 * this comment does not need it to be true.)
 *
 * Earlier revisions of this comment claimed a protobuf field
 * `is_differential`, which does not exist anywhere in the tree (grep finds
 * only the comment), and `analog_in_int_scale_m`, which is read from BOARD
 * CONFIG (NanoPB_Encoder.c) and so cannot be moved by this setter. Both are
 * corrected here rather than quietly dropped, because the pattern -- a
 * justification asserting more than anyone checked -- is what this comment now
 * deliberately keeps narrow.
 *
 * Same shape as SCPI_ADCChanEnableSet above, and for the same two reasons: the
 * body has six returns so the release must be unconditional, and the claim is
 * the FIRST statement so the refusal does not depend on the arguments (#862's
 * ordering contract on SCPI_RejectCfgClaim, SCPIInterface.h). That ordering
 * matters more here than usual: the body's #874 optional-argument branch picks
 * the MASK form vs the single-channel form from the arguments, so a guard
 * placed after the parse would answer a different error for the two forms of
 * the same mid-stream call. */
scpi_result_t SCPI_ADCChanSingleEndSet(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:ADC:SINGleend");
    }
    scpi_result_t result = ADCChanSingleEndSetClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

/* #1434: the bits the no-argument CONF:ADC:SINGleend? query can report --
 * bit i for each user channel id i (0..7 on NQ3, 0..15 on every other
 * variant) that has a board-table entry. The ONE source of that set: the
 * query's mask loop and the setter's mask branch both iterate it, and the
 * setter refuses any mask with a bit outside it, so a reply the query gives
 * is always a mask the setter accepts, and the setter never silently drops a
 * bit the query could not have reported. Bit 31 is never in the set, so every
 * negative mask is refused (Util/AdcEnableMask.h). Being <= 16 bits also
 * keeps every `1u << i` below defined. Unlike ENAble:VOLTage:DC?
 * (AdcEnableMaskWidth), this query reports no monitoring channels, so on NQ3
 * the set is 8 bits wide. */
static uint32_t AdcSingleEndReportableMask(const tBoardConfig * pBoardConfig,
                                           const AInArray * pBoardConfigAInChannels) {
    const size_t maxUserChannel = (pBoardConfig->BoardVariant == 3) ? 7u : 15u;
    uint32_t reportable = 0u;
    size_t i;
    for (i = 0; i <= maxUserChannel; ++i) {
        if (ADC_FindChannelIndex((uint8_t) i) <
                (size_t) pBoardConfigAInChannels->Size) {
            reportable |= (1u << i);
        }
    }
    return reportable;
}

static scpi_result_t ADCChanSingleEndSetClaimed(scpi_t * context) {
    int param1, param2;
    AInArray * pBoardConfigAInChannels = BoardConfig_Get(
            BOARDCONFIG_AIN_CHANNELS,
            0);

    // BOARDCONFIG_ALL_CONFIG, not BOARDCONFIG_VARIANT: the latter returns
    // &boardConfig.BoardVariant -- a uint8_t*, widened to void* so nothing
    // diagnoses it -- and every `pBoardConfig->` below then reads at a member
    // offset from THAT byte's address. It resolves correctly today only
    // because BoardVariant happens to be the first member of tBoardConfig, so
    // the two addresses coincide; reordering the struct would silently
    // mis-resolve these loops. ALL_CONFIG returns &boardConfig, which is what
    // the declared type says -- the idiom already used earlier in this file.
    tBoardConfig * pBoardConfig = BoardConfig_Get(
            BOARDCONFIG_ALL_CONFIG,
            0);

    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    // #874: ABSENT selects the one-argument MASK form; PRESENT-but-unparseable
    // must not -- see SCPI_OptionalParamInt32 (SCPIInterface.h).
    // `CONF:ADC:SINGleend 0,BANANA` used to rewrite the single-ended /
    // differential state of EVERY channel -- and from the UNINITIALIZED param2
    // at that, which is the separate defect fixed below.
    SCPI_OptionalParam stateOpt = SCPI_OptionalParamInt32(context, &param2);
    if (stateOpt == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (stateOpt == SCPI_OPT_PRESENT) {
        // Single channel
        // #877: reject before the (uint8_t) narrowing -- see
        // AdcChannelArgInRange.
        if (!AdcChannelArgInRange(context, param1, "CONF:ADC:SINGleend")) {
            return SCPI_RES_ERR;
        }
        // #888: was a bare `return SCPI_RES_ERR` -- see AdcChannelResolve.
        size_t index;
        if (!AdcChannelResolve(context, param1, "CONF:ADC:SINGleend", NULL,
                               &index)) {
            return SCPI_RES_ERR;
        }

        pRuntimeAInChannels->Data[index].IsDifferential = (param2 == 0);
    } else {
        // Bounded to the USER channels, variant-aware, exactly as the mask
        // branch of SCPI_ADCChanEnableSet above does -- that command is the
        // authority on what a channel mask addresses, and these two must not
        // disagree.
        //
        // It used to run to BOARDDATA_AIN_LATEST_SIZE, which is
        // MAX_AIN_CHANNEL (48): more slots than the mask has bits, and more
        // than any board has user channels. Two defects came out of that
        // (#875 pre-merge audit): `1 << i` for i >= 32 is undefined in C --
        // on MIPS32 `sll` takes only the low five bits of the shift count, so
        // slots 32..47 aliased back onto bits 0..15 -- and the write reached
        // monitoring and nonexistent slots that no mask bit is supposed to
        // address. An intermediate revision bounded by
        // `AInModules.Data[0].Size`, which is what the sibling
        // SCPI_ADCChanEnableGet uses; that is 16 even on an NQ3, because
        // Data[0] there is the MC12b MONITORING module and the AD7609 user
        // channels are Data[1] (NQ3BoardConfig.c). The variant test below is
        // the bound that is actually right on both boards, and being <= 16 it
        // makes the shift safe by construction. That bound now lives in
        // AdcSingleEndReportableMask, which the query shares (#1434).
        const uint32_t reportable =
                AdcSingleEndReportableMask(pBoardConfig, pBoardConfigAInChannels);

        /* #1434: refuse a mask with any bit the query could never report -- a
         * negative value, or a bit past the last user channel -- BEFORE any
         * channel is written and before ADC_WriteChannelStateAll(), so a
         * refused command changes nothing. Such bits used to be dropped
         * without a word: 65536 made every user channel differential and
         * answered OK, and -1 made every one single-ended. Same rule as
         * #1427's ENAble:VOLTage:DC <mask>. */
        if (!AdcEnableMask_WithinBits(param1, reportable)) {
            LOG_E("CONFigure:ADC:SINGleend: mask %d has bits outside the "
                  "0x%04lX CONF:ADC:SINGleend? reports",
                  param1, (unsigned long) reportable);
            SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
            return SCPI_RES_ERR;
        }

        size_t i = 0;
        for (i = 0; i < 32u; ++i) {
            if ((reportable & (1u << i)) == 0u) {
                continue;
            }
            // Bit i addresses CHANNEL i, which is not necessarily runtime
            // slot i, so resolve the id the way every other path in this file
            // resolves it rather than indexing Data[i] directly.
            //
            // Be precise about what this does and does not fix. On BOTH
            // shipping variants the mapping is currently the IDENTITY, so
            // this is behaviour-neutral today, not a bug fix: NQ1's
            // AInChannels holds DaqifiAdcChannelId 0..15 at indices 0..15 in
            // order (the 8 monitoring entries follow at 16..23, ids 248..255
            // -- NQ1BoardConfig.c, AInConfig.h), and NQ3's holds ids 0..7 at
            // indices 0..7. An earlier revision of this comment claimed NQ1's
            // table was sparse with the public channels "at indices 8..15,
            // interleaved"; that is false, and so was the matching claim that
            // the old Data[i] form addressed a different channel. It did not.
            //
            // It is kept because the id->slot mapping is ADC_FindChannelIndex's
            // to define, not this loop's to assume, and because the sibling
            // paths (the two-argument form and the enable mask) already
            // resolve it -- a future variant whose table is not ordered would
            // break exactly the paths that open-code the identity. An id with
            // no table entry is skipped rather than failing the whole command,
            // matching the enable-mask branch.
            size_t channelIndex = ADC_FindChannelIndex((uint8_t) i);
            if (channelIndex >= (size_t) pBoardConfigAInChannels->Size) {
                continue;
            }
            // The mask is param1 -- the ONE argument this branch was given.
            // It read param2, which a failed optional parse leaves
            // uninitialized (ParamSignUInt32 does not write *value when it
            // fails), so the legal one-argument form
            // `CONF:ADC:SINGleend <mask>` wrote every channel's
            // IsDifferential from an indeterminate stack value. Mirrors the
            // mask branch of SCPI_ADCChanEnableSet above, which uses param1.
            pRuntimeAInChannels->Data[channelIndex].IsDifferential =
                    ((uint32_t)param1 & (1u << i)) == 0u;
        }
    }

    if (ADC_WriteChannelStateAll()) {
        return SCPI_RES_OK;
    } else {
        return SCPI_RES_ERR;
    }
}

scpi_result_t SCPI_ADCChanSingleEndGet(scpi_t * context) {
    int param1;
    AInArray * pBoardConfigAInChannels = BoardConfig_Get(
            BOARDCONFIG_AIN_CHANNELS,
            0);
    // BOARDCONFIG_ALL_CONFIG, not BOARDCONFIG_VARIANT: the latter returns
    // &boardConfig.BoardVariant -- a uint8_t*, widened to void* so nothing
    // diagnoses it -- and every `pBoardConfig->` below then reads at a member
    // offset from THAT byte's address. It resolves correctly today only
    // because BoardVariant happens to be the first member of tBoardConfig, so
    // the two addresses coincide; reordering the struct would silently
    // mis-resolve these loops. ALL_CONFIG returns &boardConfig, which is what
    // the declared type says -- the idiom already used earlier in this file.
    tBoardConfig * pBoardConfig = BoardConfig_Get(
            BOARDCONFIG_ALL_CONFIG,
            0);
    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);
    // #874: a malformed channel argument must not silently answer with the
    // whole mask instead -- see SCPI_OptionalParamInt32 (SCPIInterface.h).
    SCPI_OptionalParam chanOpt = SCPI_OptionalParamInt32(context, &param1);
    if (chanOpt == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (chanOpt == SCPI_OPT_PRESENT) {
        // Single channel
        // #877: reject before the (uint8_t) narrowing -- see
        // AdcChannelArgInRange.
        if (!AdcChannelArgInRange(context, param1, "CONF:ADC:SINGleend?")) {
            return SCPI_RES_ERR;
        }
        // #888: was a bare `return SCPI_RES_ERR` -- see AdcChannelResolve.
        size_t index;
        if (!AdcChannelResolve(context, param1, "CONF:ADC:SINGleend?", NULL,
                               &index)) {
            return SCPI_RES_ERR;
        }

        if (pRuntimeAInChannels->Data[index].IsDifferential) {
            SCPI_ResultInt32(context, 0);
        } else {
            SCPI_ResultInt32(context, 1);
        }
    } else {
        uint32_t mask = 0;
        size_t i = 0;

        // Same variant-aware user-channel bound as SCPI_ADCChanSingleEndSet's
        // mask branch -- see the comment there for why it is not the module
        // size. Reporting slots past the user channels set bits for channels
        // the board does not have (every unused slot is zero-initialised, so
        // IsDifferential reads false and the bit went UP), on top of the
        // undefined shift past bit 31. #1434: the set of channels it reports
        // is AdcSingleEndReportableMask's, shared with the setter, which
        // refuses any bit outside it.
        const uint32_t reportable =
                AdcSingleEndReportableMask(pBoardConfig, pBoardConfigAInChannels);
        for (i = 0; i < 32u; ++i) {
            if ((reportable & (1u << i)) == 0u) {
                continue;
            }
            // Channel i, not slot i -- see SCPI_ADCChanSingleEndSet's mask
            // branch. A channel with no table entry contributes no bit, which
            // is the honest answer for a channel the board does not have.
            size_t channelIndex = ADC_FindChannelIndex((uint8_t) i);
            if (channelIndex >= (size_t) pBoardConfigAInChannels->Size) {
                continue;
            }
            if (!pRuntimeAInChannels->Data[channelIndex].IsDifferential) {
                mask |= (1u << i);
            }
        }
        // The mask was computed and then discarded: the no-argument form of
        // this query answered NOTHING while returning OK, so a client waiting
        // on `CONF:ADC:SINGleend?` waited for its read timeout. Emit it, the
        // way the sibling getter SCPI_ADCChanEnableGet does.
        SCPI_ResultInt32(context, (int32_t) mask);
    }

    return SCPI_RES_OK;
}

static scpi_result_t ADCChanRangeSetClaimed(scpi_t * context);

/* #873: converted to the claim-in-wrapper shape the nine already-converted
 * setters use. Those nine are cap INPUTS -- they move the rate the session was
 * admitted under -- and this one is not: Range feeds the voltage CONVERSION,
 * not Streaming_ComputeMaxFreq. The exclusion it needs against an arm is the
 * same one, for a different reason, which is why it takes the same claim.
 *
 * It closes three separate defects at once, and the claim is what closes all
 * three:
 *
 *  1. It took NO claim, so SCPI_StartStreaming's arm-time observation of
 *     Streaming_ConfigChangeInProgress() could not see it (#847 class). A range
 *     change on one SCPI transport could pass its guard and then land on a
 *     session the other transport armed.
 *  2. Its guard read `Running` ALONE. The two flags move in separate steps at
 *     start/stop, so that test reads false for the whole interval between them
 *     -- it refused only the fully-established middle of a session and admitted
 *     both ends (#857/#844 class). Streaming_BeginConfigChange performs
 *     `IsEnabled || Running` inside one critical section instead.
 *  3. It parsed and range-checked BEFORE it guarded, so mid-stream
 *     `CONF:ADC:RANGe 5` answered -224 about the argument -- and an unparseable
 *     token -104 -- where every converted setter answers -200 about the stream
 *     (#862 class). Taking the
 *     claim as the first statement makes the refusal independent of the
 *     argument -- see the ordering contract on SCPI_RejectCfgClaim.
 *
 * The window this closes is milliseconds wide, not instruction-narrow: the body
 * holds an explicit vTaskDelay(2ms) for AD7609 analog settling BETWEEN the
 * hardware pin write and the runtime store, and that is a guaranteed yield
 * point. Holding the claim across it is correct and is the reason the exclusion
 * is a flag rather than a critical section (streaming.h, StreamingCfgClaim):
 * nothing blocks on the flag, so a START that lands inside those 2 ms is
 * refused with -200 instead of arming onto a range change that has written the
 * pin but not yet stored the scale. This is the first holder that yields, so it
 * is also the first for which a concurrent config setter on the other transport
 * can see STREAM_CFG_CLAIM_BUSY for a bounded couple of milliseconds; that is
 * the intended cost, and it is reported rather than silent.
 *
 * Range is read live per conversion by MC12b_ConvertToVoltage (MC12bADC.c:248-
 * 258) and its AD7609 counterpart, so the unguarded store rescaled a
 * running session's samples on a header already emitted -- and the pin moved
 * under a live acquisition. AD7609/NQ3-only in EFFECT (ADC_FindModule returns
 * NULL on NQ1, below), but the refusal semantics above are variant-independent.
 */
scpi_result_t SCPI_ADCChanRangeSet(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:ADC:RANGe");
    }
    scpi_result_t result = ADCChanRangeSetClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t ADCChanRangeSetClaimed(scpi_t * context) {
    int32_t rangeParam;

    // Get range parameter (0=±5V, 1=±10V)
    //
    // #885: no second SCPI_ErrorPush here. The -109 that used to sit here
    // queued a SECOND and usually WRONG code on top of the one libscpi had
    // already pushed: `CONF:ADC:RANGe BANANA` reported -104 followed by a
    // spurious -109 "Missing parameter", and bare `CONF:ADC:RANGe` reported
    // -109 TWICE. A client draining the queue saw two errors for one command
    // and the last one it read was the wrong one. Returning the error
    // unmodified is what every peer setter in this file does
    // (ADCOnboardDiagSetClaimed, SamcSetCommonClaimed). It is a DIFFERENT
    // remedy from PR #882's in SCPI_StartStreaming: there the push was KEPT
    // and made conditional on !SCPI_ParamErrorOccurred(context), because that
    // site tests `!SCPI_ParamIsNumber(...) || !SCPI_ParamToInt32(...)`
    // (SCPIInterface.c) and the first disjunct queues nothing at all --
    // SCPI_ParamIsNumber is a pure type predicate (parser.c:757-769) -- so
    // deleting the push there would have left a genuinely silent failure.
    // Here the push is deleted outright, which is safe only because the one
    // callee, SCPI_ParamInt32 -> ParamSignUInt32, is established below to
    // queue on every reachable failure exit.
    //
    // REMOVING a push is only safe if the callee ALWAYS queues, so that claim
    // is established here rather than asserted. Walking libscpi from this call
    // site (parser.c), SCPI_ParamInt32 -> ParamSignUInt32 has exactly these
    // exits, and every REACHABLE one queues:
    //
    //   absent + mandatory      -109  SCPI_Parameter, missing-parameter arm
    //   bad separator           -103  SCPI_Parameter, comma arm
    //   unusable token type     -151  SCPI_Parameter, DEFAULT arm -- reached by
    //                                 e.g. `#H` with no digits, which the lexer
    //                                 types SCPI_TOKEN_UNKNOWN
    //   not a number at all     -104  ParamSignUInt32 else-arm
    //   number with a suffix    -138  ParamSignUInt32
    //   partial decimal token   -104  DaqifiIntTokenFullyConsumed (#880)
    //   value == NULL           -310  (we pass &rangeParam, so unreachable)
    //
    // The -151 row and the -103 code are BOTH corrections. An earlier revision
    // omitted the default arm entirely and numbered the separator error -115
    // (it is -103 -- error.h). Neither changes the conclusion, because both of
    // those exits QUEUE and queueing is the whole property being established --
    // but a proof presented as exhaustive has to BE exhaustive, or the next
    // reader trusts a list nobody checked (codex pre-merge audit re-walked it
    // and found both).
    //
    // THREE exits queue NOTHING, and all three are unreachable BY CONSTRUCTION
    // rather than by luck. The first two are held dead by libscpi internals, so
    // they are what a future libscpi bump could break; the third is held dead by
    // this call site's own argument:
    //
    //   * ParamSignToUInt32's HEXNUM/OCTNUM/BINNUM arms (:827-831) return
    //     FALSE when zero characters convert. scpiLex_NondecimalNumericData
    //     (lexer.c:597-627) only ASSIGNS those token types when it consumed at
    //     least one digit -- otherwise the token becomes SCPI_TOKEN_UNKNOWN --
    //     so a token of that type always has a digit at ptr[0] and the
    //     conversion always consumes it.
    //   * ParamSignToUInt32's `default:` arm (:842) returns FALSE silently.
    //     ParamSignUInt32 only calls it when SCPI_ParamIsNumber(param, FALSE)
    //     is true, and that function (:757-769) returns TRUE for exactly the
    //     four token types the switch enumerates.
    //
    // If a libscpi upgrade adds a numeric token type, or lets the lexer emit a
    // digitless HEXNUM, that `default:` becomes live -- and this command would
    // then report only libscpi's GENERIC -200 instead of the specific parameter
    // error, which is a real loss of diagnosability but is NOT a silent
    // failure. processCommand queues -200 for any callback that returns non-OK
    // with cmd_error unset, and it clears cmd_error on entry (parser.c). An
    // earlier revision of this comment said "NO error queued at all", which
    // contradicts both that code and this file's own correct account of the
    // same mechanism in SCPI_ADCChanCalmSet below. Re-check this list at that
    // point.
    //
    //   * SCPI_Parameter's non-mandatory absent arm (:714-716) sets the token
    //     type and returns FALSE without calling SCPI_ErrorPush at all. It is
    //     reachable only when `mandatory` is FALSE; this call site passes
    //     SCPI_ParamInt32(context, &rangeParam, TRUE), and that TRUE threads
    //     unchanged through ParamSignUInt32 (:1073) into SCPI_Parameter, so the
    //     arm cannot execute here. No libscpi change can make it live -- only
    //     changing that argument, in this file.
    if (!SCPI_ParamInt32(context, &rangeParam, TRUE)) {
        return SCPI_RES_ERR;
    }

    // Validate range value
    if (rangeParam != 0 && rangeParam != 1) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    // Find the AD7609 module
    const AInModule* module = ADC_FindModule(AIn_AD7609);
    if (module == NULL) {
        SCPI_ExecutionError(context, "CONF:ADC:RANG: AD7609 module not found");
        return SCPI_RES_ERR;
    }

    // Get runtime modules configuration
    AInModRuntimeArray* pRuntimeModules = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_MODULES);
    uint8_t moduleIndex = AIn_AD7609;  // Use module type as index

    // Validate runtime configuration and module index
    if (pRuntimeModules == NULL || moduleIndex >= pRuntimeModules->Size) {
        SCPI_ExecutionError(context, "CONF:ADC:RANG: runtime module index invalid");
        return SCPI_RES_ERR;
    }

    // The stream-state test that used to sit here is gone deliberately: the
    // wrapper's Streaming_BeginConfigChange() performs it (IsEnabled || Running,
    // atomically with taking the claim) and holds the exclusion across
    // everything below, including the vTaskDelay. A second test here would be
    // dead code AND would re-answer -200 from inside the claim, where the
    // wrapper has already decided the session state.

    // Convert parameter to voltage range
    double rangeVoltage = (rangeParam == 1) ? 10.0 : 5.0;
    bool range10V = (rangeParam == 1);

    // Ensure Range_Pin is configured as output before writing
    GPIO_PinOutputEnable(module->Config.AD7609.Range_Pin);

    // Update hardware pin (Range_Pin: LOW=±10V, HIGH=±5V)
    GPIO_PinWrite(module->Config.AD7609.Range_Pin, !range10V);

    // Wait for AD7609 analog circuitry to settle after range change
    // Datasheet specifies settling time; conservative 2ms delay ensures stability
    vTaskDelay(pdMS_TO_TICKS(2));

    // Store range value after hardware has settled
    //
    // #1086 (the Range half of #904): Range is a 64-bit double, so this
    // store is two 32-bit stores on PIC32MZ (CLAUDE.md atomicity rules). A
    // writer preempted between them leaves a torn value sitting in memory,
    // and a reader -- critical section or not -- then reads that torn value
    // back faithfully. Closing the hazard needs BOTH halves: each reader's
    // own section stops it being preempted mid-read, and this one stops the
    // writer being preempted mid-store. Same shape as PR #1048's
    // chanCALM/chanCALB stores, for the one 64-bit AIn field that neither
    // #904 nor #1054 covered.
    //
    // The claim the wrapper holds does not substitute for it. The claim
    // keeps a stream's conversions out, but not the readers that
    // deliberately take no claim, reachable from the OTHER SCPI transport:
    // CONF:ADC:RANGe? (SCPI_ADCChanRangeGet below), MEAS:VOLT:DC?
    // (SCPI_ADCVoltageGet -> AD7609_ConvertToVoltage), SYST:SYSInfoPB?
    // (the NanoPB range metadata) and CONF:CAP:JSON?.
    //
    // Latent rather than live today: the only values ever stored here are
    // 5.0 (0x40140000_00000000) and 10.0 (0x40240000_00000000), whose low
    // words are identical, so even a torn access yields the old or the new
    // value. The section keeps that true for any range value stored later.
    //
    // It holds the store and nothing else. It must NOT widen back over the
    // vTaskDelay above, because blocking inside a critical section is
    // forbidden, and the LOG_I below stays outside it too. Task context
    // only: this is a SCPI callback.
    taskENTER_CRITICAL();
    pRuntimeModules->Data[moduleIndex].Range = rangeVoltage;
    taskEXIT_CRITICAL();

    LOG_I("AD7609 module range set to +/-%.1fV", rangeVoltage);

    return SCPI_RES_OK;
}

scpi_result_t SCPI_ADCChanRangeGet(scpi_t * context) {
    // Find the AD7609 module
    const AInModule* module = ADC_FindModule(AIn_AD7609);
    if (module == NULL) {
        SCPI_ExecutionError(context, "CONF:ADC:RANG?: AD7609 module not found");
        return SCPI_RES_ERR;
    }

    // AD7609 is module index 1 in NQ3 board
    AInModRuntimeArray* pRuntimeModules = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_MODULES);
    uint8_t moduleIndex = AIn_AD7609;  // Use module type as index

    // Get range and convert to 0/1 format
    //
    // #1086 (the Range half of #904): Range is a 64-bit double, so a bare
    // read is two 32-bit loads on PIC32MZ (CLAUDE.md atomicity rules), and a
    // CONF:ADC:RANGe setter on the OTHER SCPI transport can land between
    // them. Copy under a critical section, then classify the local outside
    // it. That section closes only the direction where THIS READER is
    // preempted mid-read; the direction where the WRITER is preempted
    // mid-store is closed by the matching section in ADCChanRangeSetClaimed
    // above, and neither half is sufficient alone. Do NOT take the streaming
    // config-change claim here: a pure query reads and cannot corrupt
    // anything, so the claim would only refuse it mid-stream -- the same
    // exemption PR #1048 gives the chanCALM?/chanCALB? getters.
    taskENTER_CRITICAL();
    double rangeVoltage = pRuntimeModules->Data[moduleIndex].Range;
    taskEXIT_CRITICAL();
    int32_t rangeParam = (rangeVoltage >= 9.0) ? 1 : 0;  // >=9V means 10V range

    SCPI_ResultInt32(context, rangeParam);

    return SCPI_RES_OK;
}

static scpi_result_t ADCChanCalmSetClaimed(scpi_t * context);

/* #885: CalM/CalB are read PER CONVERSION by MC12b_ConvertToVoltage
 * (HAL/ADC/MC12bADC.c), so a cal write that lands on a running session
 * rescales every sample from that instant on -- inside a stream whose header
 * was already emitted, and with no marker in the data saying where the scale
 * changed. That is the same consequence #873 describes for the AD7609 Range
 * pin, except this pair is reachable on the NQ1 this bench has.
 *
 * That was an MC12b-path fact when this paragraph was first written: an
 * earlier revision had extended it with "and by AD7609_ConvertToVoltage",
 * which was FALSE at the time -- that function opened by discarding its
 * runtimeConfig parameter and read only the module Range, so for NQ3's eight
 * AD7609 USER channels these coefficients never reached the conversion, and
 * the guard was defensive there rather than load-bearing. #889 -- fixed by
 * #941 (merged e309cb945) -- closed that gap: AD7609_ConvertToVoltage now
 * applies runtimeConfig->CalM/CalB on every call, via AD7609_ScaleToVolts
 * (HAL/ADC/AD7609.c:547-548; the arithmetic is AD7609Scale.h:86-87,
 * `scaled * calM + calB`). The
 * parameter-discarding statement is gone -- HAL/ADC/AD7609.c:517 is a
 * comment line now -- so as of #941 the guard IS load-bearing for those
 * eight channels too, the same as it always was for the MC12b path.
 *
 * ADC_ConvertToVoltageByIndex still switches on the PER-CHANNEL Type, not on
 * the board (HAL/ADC.c:479), and NQ3BoardConfig.c:122 splices the same
 * COMMON_MONITORING_CHANNELS_BOARDCONFIG entries -- all eight
 * .Type = AIn_MC12bADC -- into AInChannels, so NQ3's other eight channels
 * convert through MC12b_ConvertToVoltage and read CalM/CalB
 * (MC12bADC.c:255,258), exactly as on NQ1. Post-#941 the two paths agree:
 * every channel either board exposes through this pair now rescales a
 * running stream, AD7609 USER channels included. These setters reach them:
 * ids 248-255 (AInConfig.h) pass AdcChannelArgInRange, and MEAS:VOLT:DC?
 * converts them by the same dispatch.
 *
 * The pre-#941 wrong claim mattered anyway: it WAS the stated justification
 * for refusing the command during an AD7609 stream (codex pre-merge audit).
 * The guard here is taken unconditionally, before any channel-type
 * inspection (SCPI_ADCChanCalmSet below), so that refusal was correct by
 * accident of the guard's unconditional scope even while the stated reason
 * was false -- #941 has since made the reason true too.
 *
 * Note what this ALSO changes: CONF:ADC:SAVEcal / SAVEFcal take the claim too,
 * through CalSaveCommon below. Not for the reason this pair does -- they mutate
 * nothing the conversion path reads, so they cannot rescale a running stream --
 * but because the per-channel copy into NVM can be torn by a concurrent write
 * from the other transport. That function's own comment has the argument.
 *
 * The claim is the first statement (#862 ordering contract, SCPIInterface.h),
 * so `CONF:ADC:chanCALM 300,1.0` mid-stream answers -200 like every other
 * converted setter rather than the -222 AdcChannelArgInRange would give.
 * (300, not 99, because the two take DIFFERENT guards: 300 is outside [0,255]
 * so AdcChannelArgInRange rejects it, while 99 is <= 255, passes that guard,
 * and fails the resolve bound instead -- AdcChannelResolve, which #888 made
 * the single owner of that bound.
 *
 * #888 closed what this paragraph used to describe as an open defect, and the
 * description is kept because it is the reason the helper exists. Before it,
 * the resolve bound returned SCPI_RES_ERR having queued nothing ITSELF at
 * SEVEN of its nine sites, so libscpi supplied its generic -200 --
 * processCommand does `if (!context->cmd_error) SCPI_ErrorPush(...
 * EXECUTION_ERROR)`. Not literally silent: UNSPECIFIC, -200 where two
 * siblings pushed a specific -222 at the very same bound (MEASure:VOLTage:DC?
 * and the two-arg CONFigure:ADC:CHANnel), and with SYST:LOG? empty nothing
 * named the channel. Of those two only CONFigure:ADC:CHANnel also LOG_Ed it;
 * MEAS:VOLT:DC? pushed a BARE -222 (SCPI_ErrorPush passes a NULL info
 * string). All nine now route through AdcChannelResolve and emit
 * CONFigure:ADC:CHANnel's logged form -- both already-correct sites included,
 * because leaving them open-coded is what lets the file drift apart again.
 *
 * The scope rule that got there was "grep the bound", not a counted list: a
 * counted list is how this repo gets "fixed one site, left the twin". The
 * grep is `ADC_FindChannelIndex` in this file -- nine argument sites plus
 * three loops that SKIP an unresolvable id rather than rejecting a command,
 * and the loops are correctly not in scope.
 *
 * Successive revisions of this paragraph have said "without pushing anything
 * at all", called it a silent-error path, called MEASure:VOLTage:DC? the one
 * site that gets it right, said that site names the channel, and put the
 * affected-site count at four. All five were wrong, and every correction came
 * from a pre-merge audit rather than from a reader trusting the paragraph --
 * which is the argument for the narrower wording above, not against writing
 * the rationale down.) */
scpi_result_t SCPI_ADCChanCalmSet(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:ADC:CHANCALM");
    }
    scpi_result_t result = ADCChanCalmSetClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t ADCChanCalmSetClaimed(scpi_t * context) {
    int param1;
    double param2;

    AInRuntimeArray * pRunTimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);


    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    if (!SCPI_ParamDouble(context, &param2, TRUE)) {
        return SCPI_RES_ERR;
    }

    // #1154: reject a non-finite coefficient before it reaches the runtime
    // array -- see AdcCalCoefficientFinite.
    if (!AdcCalCoefficientFinite(context, param2, "CONF:ADC:chanCALM")) {
        return SCPI_RES_ERR;
    }

    // #877: reject before the (uint8_t) narrowing -- see
    // AdcChannelArgInRange.
    if (!AdcChannelArgInRange(context, param1, "CONF:ADC:CHANCALM")) {
        return SCPI_RES_ERR;
    }
    // #888: was a bare `return SCPI_RES_ERR` -- see AdcChannelResolve. This is
    // the site the ticket's worked example names: `CONF:ADC:chanCALM 99,1.0`
    // on a 16-channel NQ1 now answers -222 and logs the channel, where it used
    // to answer libscpi's generic -200 with SYST:LOG? empty.
    size_t index;
    if (!AdcChannelResolve(context, param1, "CONF:ADC:chanCALM", NULL,
                           &index)) {
        return SCPI_RES_ERR;
    }

    /* #904: the reader's critical section cannot make this store safe on its
     * own. A 64-bit store is two 32-bit stores on PIC32MZ (CLAUDE.md
     * atomicity rules), so a writer preempted between them leaves a torn
     * value sitting in memory, and a reader -- critical section or not --
     * then reads that torn value back faithfully. Closing the hazard the
     * getter documents therefore needs BOTH halves: the getter's section
     * stops a reader being preempted mid-read, this one stops a writer being
     * preempted mid-write.
     *
     * The claim the caller holds does not substitute for it. That claim
     * serialises this setter against the other cal writers; it does not make
     * the store atomic against the readers that deliberately take no claim
     * -- SCPI_ADCChanCalmGet below, MC12b_ConvertToVoltage's per-conversion
     * read, and the protobuf system message.
     *
     * All three of those readers are already closed -- #1054, the read half
     * of #904, is in the tree. An atomic store stops a reader seeing a
     * HALF-WRITTEN coefficient; it does not stop a reader that straddles a
     * COMPLETED one, loading the old low half and then the new high half, so
     * each reader needs its own section too, and each has one:
     *
     *   - the getters below;
     *   - MC12b_ConvertToVoltage (MC12bADC.c) and the AD7609 twin
     *     (AD7609.c), which copy CalM, CalB and the module Range together
     *     under ONE section and scale outside it;
     *   - the protobuf system message (NanoPB_Encoder.c).
     *
     * ⚠ With one difference worth keeping straight, because "guarded" is not
     * one property here. The two conversion paths snapshot the PAIR, so they
     * see slope and offset at a single instant. The encoder takes a separate
     * section per coefficient, which closes the torn-double read but NOT a
     * straddle across a bulk load: a message can still carry CalM from
     * before a LOADcal/USECal and CalB from after it. That is a pair-
     * coherence gap, not a torn 64-bit value, and it is not this store's to
     * close -- this comment used to assert the per-conversion reader was
     * unguarded and the fix was deferred for hot-path reasons, which was
     * simply out of date: #1054 landed it, holding only the loads inside the
     * section, which is what made the per-sample cost acceptable.
     *
     * Task context only, which every caller satisfies: the SCPI callbacks,
     * and LOADcal's boot-time twin in daqifi_settings_LoadADCCalSettings,
     * which runs inside the priority-1 APP_FREERTOS_Tasks task. */
    /* ⚠ GENERATION BRACKET OUTSIDE, CRITICAL SECTION INSIDE -- the same
     * nesting as the bank load in daqifi_settings.c, for the same two
     * reasons. The generation spans the whole logical write so a reader
     * cannot sample an even generation mid-write; the critical section is the
     * innermost thing around the 64-bit store so the store cannot tear.
     *
     * #908 (codex-r8) on the bracket: it stops a concurrent
     * CONF:CAP:JSON? identity scan splicing this write together with another
     * setter's into a composite that never existed. One setter alone yields a
     * genuine before-or-after; two do not.
     *
     * ⚠ Neither guard set can see this nesting on its own -- cal_order_904's
     * extractor emits no token for BeginCalWrite, and #908's own check only
     * asked that the bracket be PRESENT. The order guard added to
     * tests/host/Makefile in this commit is what pins it.
     */
    daqifi_settings_BeginCalWrite();
    taskENTER_CRITICAL();
    pRunTimeAInChannels->Data[index].CalM = param2;
    taskEXIT_CRITICAL();
    daqifi_settings_EndCalWrite();
    return SCPI_RES_OK;
}

static scpi_result_t ADCChanCalbSetClaimed(scpi_t * context);

/* #885: the offset half of the pair above -- see the comment on
 * SCPI_ADCChanCalmSet for why a live cal write is a stream-integrity defect,
 * and CalSaveCommon below for why the SAVE commands are claimed too. */
scpi_result_t SCPI_ADCChanCalbSet(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:ADC:CHANCALB");
    }
    scpi_result_t result = ADCChanCalbSetClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t ADCChanCalbSetClaimed(scpi_t * context) {
    int param1;
    double param2;

    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    if (!SCPI_ParamDouble(context, &param2, TRUE)) {
        return SCPI_RES_ERR;
    }

    // #1154: reject a non-finite coefficient before it reaches the runtime
    // array -- see AdcCalCoefficientFinite.
    if (!AdcCalCoefficientFinite(context, param2, "CONF:ADC:chanCALB")) {
        return SCPI_RES_ERR;
    }

    // #877: reject before the (uint8_t) narrowing -- see
    // AdcChannelArgInRange.
    if (!AdcChannelArgInRange(context, param1, "CONF:ADC:CHANCALB")) {
        return SCPI_RES_ERR;
    }
    // #888: was a bare `return SCPI_RES_ERR` -- see AdcChannelResolve.
    size_t index;
    if (!AdcChannelResolve(context, param1, "CONF:ADC:chanCALB", NULL,
                           &index)) {
        return SCPI_RES_ERR;
    }

    /* #904: same torn-WRITE hazard as ADCChanCalmSetClaimed above, same fix
     * -- see that function's comment for why the reader-side section and the
     * streaming claim both fail to cover this store. */
    /* Same nesting as ADCChanCalmSetClaimed above -- generation outside,
     * critical section inside. See that function for why. */
    daqifi_settings_BeginCalWrite();
    taskENTER_CRITICAL();
    pRuntimeAInChannels->Data[index].CalB = param2;
    taskEXIT_CRITICAL();
    daqifi_settings_EndCalWrite();
    return SCPI_RES_OK;
}

scpi_result_t SCPI_ADCChanCalmGet(scpi_t * context) {
    int param1;
    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    // #877: reject before the (uint8_t) narrowing -- see
    // AdcChannelArgInRange.
    if (!AdcChannelArgInRange(context, param1, "CONF:ADC:CHANCALM?")) {
        return SCPI_RES_ERR;
    }
    // #888: was a bare `return SCPI_RES_ERR` -- see AdcChannelResolve. Only
    // the BOUND CHECK changes here. The unsynchronised `double` read below is
    // the torn-read defect #904 / PR #1048 owns and is deliberately left
    // exactly as it was, so that PR lands on an unmodified line.
    size_t index;
    if (!AdcChannelResolve(context, param1, "CONF:ADC:chanCALM?", NULL,
                           &index)) {
        return SCPI_RES_ERR;
    }

    // #904: CalM is a 64-bit double, so a bare read is two 32-bit loads on
    // PIC32MZ (CLAUDE.md atomicity rules) and a concurrent setter on the
    // OTHER SCPI transport (chanCALM/LOADcal/LOADFcal/USECal, all claim-
    // guarded against each other but not against this reader) can land
    // between them and hand back a value that existed in neither the old
    // nor the new coefficient. Copy under a critical section, then format
    // the local outside it. That section closes only the direction where
    // THIS READER is preempted mid-read; the direction where the WRITER is
    // preempted mid-store is closed by the matching sections on the setters
    // above and in daqifi_settings_LoadADCCalSettings, and neither half is
    // sufficient alone. Do NOT take the streaming config-change claim
    // here, which would gratuitously refuse this query mid-stream for no
    // corruption risk (queries read and cannot corrupt a partition; see the
    // comment on CalSaveCommon below for why the SAVE/LOAD commands that
    // mutate this array do take the claim while this pure reader does not).
    taskENTER_CRITICAL();
    double calM = pRuntimeAInChannels->Data[index].CalM;
    taskEXIT_CRITICAL();
    SCPI_ResultDouble(context, calM);
    return SCPI_RES_OK;
}

scpi_result_t SCPI_ADCChanCalbGet(scpi_t * context) {
    int param1;
    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    // #877: reject before the (uint8_t) narrowing -- see
    // AdcChannelArgInRange.
    if (!AdcChannelArgInRange(context, param1, "CONF:ADC:CHANCALB?")) {
        return SCPI_RES_ERR;
    }
    // #888: was a bare `return SCPI_RES_ERR` -- see AdcChannelResolve. As with
    // the CalM getter above, only the BOUND CHECK changes; the unsynchronised
    // `double` read below belongs to #904 / PR #1048.
    size_t index;
    if (!AdcChannelResolve(context, param1, "CONF:ADC:chanCALB?", NULL,
                           &index)) {
        return SCPI_RES_ERR;
    }

    // #904: same torn-read hazard as SCPI_ADCChanCalmGet above, same fix --
    // see that function's comment for the full reasoning (64-bit read on
    // PIC32MZ, exempt from the streaming claim as a pure query).
    taskENTER_CRITICAL();
    double calB = pRuntimeAInChannels->Data[index].CalB;
    taskEXIT_CRITICAL();
    SCPI_ResultDouble(context, calB);
    return SCPI_RES_OK;
}

/* #885 follow-up (pre-merge audit on this PR): SAVEcal / SAVEFcal are the
 * read side of the same cal store the five setters this PR converts write, and
 * they were the last commands that MUTATE PERSISTENT STATE from CalM/CalB with
 * no claim at all.
 *
 * Not "the last commands touching CalM/CalB" -- an earlier revision of this
 * comment said that and it is false. SCPI_ADCChanCalmGet / ChanCalbGet read the
 * same 64-bit doubles with no claim either, and a concurrent setter on the
 * other transport can tear either read (Qodo, this PR). Those are QUERIES: they
 * corrupt nothing, they are exempt from the claim by the family's own
 * convention (tools/lint/scpi_claim_path.py exempts trailing-? commands), and
 * the failure is a garbled reply rather than a bad NVM image -- a real but
 * different defect, filed rather than widened into this PR.
 *
 * The defect is NOT the one the five setters have -- these two mutate nothing
 * the conversion path reads, so they cannot rescale a running stream. It is a
 * torn READ, and it needs the claim for two reasons:
 *
 *  1. The copy loop in daqifi_settings_SaveADCCalSettings walks every channel
 *     and copies two `double`s per channel out of the live runtime array. Every
 *     OTHER command that writes that array -- chanCALM, chanCALB, LOADcal,
 *     LOADFcal, USECal -- now holds the claim while it writes, and the two SCPI
 *     transports run as separate preemptible tasks at different priorities.
 *     Read those priorities from the RUNTIME, not from xTaskCreate: SCPI over
 *     USB runs on app_USBDeviceTask, which is created at 2 and BOOSTS ITSELF to
 *     7 immediately after UsbCdc_Initialize() (app_freertos.c, "Boost priority
 *     after initialization complete"), while SCPI over TCP is dispatched on
 *     app_WifiTask at 2. A reader who checks only the creation call sees 2 and
 *     2 and concludes there is no asymmetry (Qodo raised exactly that), so the
 *     boost is named here. Nothing in this fix depends on WHICH is higher --
 *     two preemptible tasks are enough. Without the claim a write from the
 *     other transport can land
 *     mid-copy, so the image persisted to NVM is a MIX of pre- and post-write
 *     channels; and because CalM/CalB are 64-bit, a single channel's value can
 *     itself be torn (docs/MCU_REFERENCE.md: 64-bit ops always need a
 *     critical section).
 *     Taking the claim makes the concurrent writer lose the race visibly, with
 *     -200 and STREAM_CFG_CLAIM_BUSY, instead of silently interleaving.
 *  2. It closes the same START race as the rest of the family (#844/#857): the
 *     body reaches daqifi_settings_SaveToNvm, so a session could be armed while
 *     a flash write is in flight.
 *
 * Refusing while streaming is a behaviour change and is the point: persisting
 * a calibration snapshot taken from an array nobody is allowed to modify is
 * the only way the saved image can be known to be self-consistent.
 *
 * No `...Claimed` split, for the reason CalLoadCommon gives below: this body is
 * one call whose boolean result maps to OK/ERR, so a ternary makes it a single
 * path out and the wrapper would add indirection without adding a guarantee.
 * One claim, one release, one return.
 *
 * The two commands share this helper but each names ITSELF in the refusal --
 * distinct commands selecting distinct NVM banks, exactly as LOADcal/LOADFcal
 * do. Boot's first-run factory save (app_freertos.c) calls
 * daqifi_settings_SaveADCCalSettings directly, never through these callbacks,
 * so it cannot meet the claim. */
/* #908 (r13): set factory_present from the PAGE, not from whoever last wrote
 * it. The ONLY writer of that flag outside boot, so both the save and the load
 * path go through here and cannot disagree about how it is derived.
 *
 * daqifi_settings_ValidateADCCalBank does a CRC-validated LoadFromNvm into its
 * own frame and installs no coefficients, so this answers "is the committed
 * factory record valid right now?" without disturbing the live runtime array
 * and without a scratch buffer on the caller's stack. */
static void RefreshFactoryCalPresence(void) {
    const bool valid =
        daqifi_settings_ValidateADCCalBank(DaqifiSettings_FactAInCalParams);
    /* #1185: factory_slot follows the page too (blank / valid / invalid).
     * Both are derived FIRST and published in ONE store (r1), so a
     * concurrent CONF:CAP:JSON? never sees a new factory_present beside a
     * stale factory_slot. */
    const DaqifiFactorySlotState slot = daqifi_settings_ClassifyFactoryCalSlot();
    daqifi_settings_PublishFactoryCal(!valid, slot);
}

static scpi_result_t CalSaveCommon(scpi_t * context,
                                   DaqifiSettingsType type,
                                   const char * what) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   what);
    }
    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);
    bool saved = daqifi_settings_SaveADCCalSettings(type, pRuntimeAInChannels);
    /* #908 (r13): the flag is derived by ASKING THE MEDIUM, never from the
     * save's return value.
     *
     * ⛔ WHY NOT `saved`. factory_present is a claim about what is ON THE
     * PAGE, and the writer's return value is a claim about the WRITE. Those
     * come apart: #1153's pre-existing race (LAN:SAVE takes no claim and
     * shares gTempFflashBuffer) lets SaveADCCalSettings return true over a
     * corrupt factory slot, or false over an intact one. Either way the flag
     * is then wrong and STAYS wrong. The #1153 race itself is out of scope
     * here; trusting the return value was this PR's own choice, and that is
     * what changes.
     *
     * An earlier revision of this comment argued the opposite -- that marking
     * missing on a failed save was "the fail-safe direction deliberately",
     * rather than re-validating, because re-validating "costs a second
     * AInRuntimeArray-sized scratch buffer on this task's stack". That
     * objection is answered and the reasoning is deleted rather than amended
     * around: daqifi_settings_ValidateADCCalBank (added by #1152) does a
     * CRC-validated LoadFromNvm into ITS OWN frame and installs nothing, so
     * the caller's runtime array is untouched and this task's stack pays
     * nothing extra. And "fail-safe" was the wrong frame regardless: a flag
     * that is wrong in the SAFE direction over an intact bank still reports a
     * calibrated board as uncalibrated, permanently.
     *
     * Called on the LOAD path too -- see CalLoadCommon. A successful LOADFcal
     * PROVES the page is valid, and before r13 nothing on the load path
     * cleared the flag, so a stale "missing" survived the one operation that
     * demonstrates the opposite. */
    if (type == DaqifiSettings_FactAInCalParams) {
        RefreshFactoryCalPresence();
    }
    scpi_result_t result = saved ? SCPI_RES_OK : SCPI_RES_ERR;
    Streaming_EndConfigChange();
    return result;
}

scpi_result_t SCPI_ADCCalSave(scpi_t * context) {
    return CalSaveCommon(context, DaqifiSettings_UserAInCalParams,
                         "CONF:ADC:SAVEcal");
}

scpi_result_t SCPI_ADCCalFSave(scpi_t * context) {
    return CalSaveCommon(context, DaqifiSettings_FactAInCalParams,
                         "CONF:ADC:SAVEFcal");
}

/* #885: LOADcal / LOADFcal overwrite EVERY channel's CalM and CalB from NVM,
 * so this is the whole-board version of the single-channel write
 * SCPI_ADCChanCalmSet / SCPI_ADCChanCalbSet perform above -- a load landing
 * mid-session would overwrite every entry daqifi_settings_LoadADCCalSettings
 * iterates (channelRuntimeConfig->Size, services/daqifi_settings.c:304, loop
 * at :333), monitoring channels included: 24 on NQ1 (16 user + 8 monitoring,
 * state/runtime/NQ1RuntimeDefaults.c:49) and 16 on NQ3 (8 user + 8 monitoring,
 * state/runtime/NQ3RuntimeDefaults.c:41) -- per-variant, and never just the
 * user-channel count. An earlier revision said "all sixteen channels at once":
 * that is NQ1's USER count, not its bound of 24, and NQ3's sixteen is 8 user
 * plus 8 monitoring, not the sixteen user channels that revision meant.
 *
 * That store overwrite reaches every entry the loop counts, regardless of
 * channel type, and -- since #889, fixed by #941 (merged e309cb945) -- so
 * does the conversion-side rescale: CalM/CalB are now read per conversion on
 * both paths, MC12b (MC12b_ConvertToVoltage, HAL/ADC/MC12bADC.c:255,258;
 * dispatch is per-channel Type, ADC_ConvertToVoltageByIndex, HAL/ADC.c:479)
 * and AD7609 (AD7609_ConvertToVoltage, HAL/ADC/AD7609.c:547-548, via
 * AD7609_ScaleToVolts, AD7609Scale.h:86-87). That is all 24 NQ1 entries and all
 * 16 NQ3 entries -- 8 monitoring (NQ3BoardConfig.c:122 splices them in as
 * .Type = AIn_MC12bADC) plus the 8 AD7609 USER channels that used to be a
 * carve-out here: before #941 AD7609_ConvertToVoltage discarded
 * runtimeConfig outright, so those 8 entries got the store overwrite from
 * this load but no conversion-side rescale from it. #941 closed that gap
 * (see the comment on SCPI_ADCChanCalmSet above), so the carve-out this
 * paragraph used to describe no longer exists.
 *
 * It is also the exact mutation CONF:ADC:USECal performs at values 0/1
 * (ADCUseCalSetClaimed -> daqifi_settings_LoadADCCalSettings, below; value 2
 * returns before that call). That path was already claimed by #847 while this
 * one was not: one store, reached by commands that did not agree on the guard.
 * Taking the claim here is what makes them agree.
 *
 * No `...Claimed` split here, unlike the setters above. That split exists to
 * make the release unconditional across a body with many returns; this body is
 * one call and has a single path out, so the wrapper would add indirection
 * without adding a guarantee. One claim, one release, one return.
 *
 * The two commands share this helper but each names ITSELF in the refusal --
 * they are distinct commands selecting distinct NVM banks, and the LOG_E line
 * says which one was refused. Contrast SamcSetCommon below:
 * CONFigure:ADC:SAMC:DEDicated and CONFigure:ADC:SAMC:SHARed are equally
 * distinct commands -- two registered patterns with two callbacks
 * (SCPIInterface.c) -- but that helper passes the literal "CONF:ADC:SAMC" for
 * both, so its log line does not say which was refused, and that string is not
 * itself a registered pattern. (An earlier revision of this comment called
 * those two "two spellings of one node". They are not: a spelling in this
 * tree's sense is the full-vs-truncated form of ONE node -- CLAUDE.md's SCPI
 * abbreviation rule.) */
static scpi_result_t CalLoadCommon(scpi_t * context,
                                   DaqifiSettingsType type,
                                   const char * what) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   what);
    }
    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);
    scpi_result_t result = daqifi_settings_LoadADCCalSettings(
            type, pRuntimeAInChannels) ? SCPI_RES_OK : SCPI_RES_ERR;
    /* #908 (r13): re-derive factory_present here too.
     *
     * Before r13 this path never touched the flag, so a stale "missing"
     * survived a SUCCESSFUL LOADFcal -- the one operation that demonstrates
     * the page is readable and valid. Combined with a save whose return value
     * had lied, the board could report itself uncalibrated indefinitely while
     * applying real factory coefficients to every reading.
     *
     * Derived the same way as on the save path rather than from `result`: the
     * load's outcome is a claim about this call, and the flag is a claim about
     * the page. Unconditional for the factory type, not gated on success,
     * because a FAILED load is exactly when the page's state is most in
     * question. */
    if (type == DaqifiSettings_FactAInCalParams) {
        RefreshFactoryCalPresence();
    }
    Streaming_EndConfigChange();
    return result;
}

scpi_result_t SCPI_ADCCalLoad(scpi_t * context) {
    return CalLoadCommon(context, DaqifiSettings_UserAInCalParams,
                         "CONF:ADC:LOADcal");
}

scpi_result_t SCPI_ADCCalFLoad(scpi_t * context) {
    return CalLoadCommon(context, DaqifiSettings_FactAInCalParams,
                         "CONF:ADC:LOADFcal");
}

static scpi_result_t ADCUseCalSetClaimed(scpi_t * context);

/* #847: wrapped for the same reason as SCPI_ADCChanEnableSet -- the body has
 * nine returns and its "store" reaches an NVM save, which cannot run inside a
 * critical section. One claim, one release, no path that skips it. */
scpi_result_t SCPI_ADCUseCalSet(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:ADC:USECal");
    }
    scpi_result_t result = ADCUseCalSetClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t ADCUseCalSetClaimed(scpi_t * context) {
    int param1;
    DaqifiSettings tmpTopLevelSettings;
    AInRuntimeArray * pRuntimeAInChannels = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_CHANNELS);
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);

    // #158/#270: this command also switches the encoder output format
    // (value 2 = raw codes), so changing it mid-stream would alter the wire
    // format under an active session. Rejecting while streaming (mirrors the
    // CONF:ADC:CHANnel #116 guard) also protects the mid-stream cal
    // coefficient reload for values 0/1. The test now lives in the wrapper's
    // Streaming_BeginConfigChange() (#847), which performs it and takes the
    // claim in one critical section.

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    // #620: reject an out-of-range value BEFORE any state mutation. Before
    // that guard existed, the code below cleared RawOutputMode, assigned
    // calVals (a bool, so e.g. 7 -> 1) and reached SaveToNvm before the
    // switch's default ever rejected the value — a command that returns an
    // error would otherwise persist a wrong calibration selection (loaded as
    // USER cal on the next reboot).
    //
    // #1148 extends that promise to a value that IS in range but names a
    // calibration bank that will not load; see the block below.
    if (param1 < 0 || param1 > 2) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }

    // #158/#270: value 2 = no calibration -> raw ADC-code output (CSV/JSON
    // emit the integer code, skipping cal + voltage conversion; PB is
    // already raw). Runtime-only streaming mode: it does NOT touch the NVM
    // calVals coefficient selection, so switching back to 0/1 or rebooting
    // restores the persisted factory/user cal choice.
    if (param1 == 2) {
        pRunTimeStreamConfig->RawOutputMode = true;
        return SCPI_RES_OK;
    }

    /* #1152 round 8, operator ruling 9=A: USECal 0 and USECal 1 ALWAYS leave
     * raw mode, and leaving raw mode is an INDEPENDENT result from whether
     * the bank load below succeeds. Cleared here -- immediately after the
     * raw-mode branch above and before any step that can fail -- rather
     * than at the end of this function, which is where every prior round
     * (through #1148) left it; see the end of this function for what used
     * to be here and why this replaces it.
     *
     * Hardware repro cited by Ruling 9=A (board with blank cal banks):
     * USECal 2 (raw on) -> USECal 0 against a blank Factory bank -> -200
     * reported -- and the device was STILL in raw mode afterward. The only
     * documented way out of raw mode is USECal 0/1, and on a board with no
     * populated bank THAT COMMAND CANNOT SUCCEED, so the
     * old "clear on success only" design left raw mode permanently sticky
     * for exactly the boards most likely to need to leave it (a blank User
     * bank is the common case right after a factory reset or before the
     * first CONF:ADC:SAVEcal). Ruling 9=A: a caller sending USECal 0/1 is
     * asking to stop seeing raw codes, and granting that must not depend on
     * whether a cal bank happens to be populated.
     *
     * Accepted consequence: if the bank load below then fails, the device
     * reports volts computed from whichever coefficients were live BEFORE
     * this call (the previous selection -- possibly the factory/identity
     * default from boot), not the bank the caller just asked for, and not
     * raw codes either. That is weaker than "this command either fully
     * succeeds or has no visible effect" -- which is what the pre-round-8
     * placement bought -- but Ruling 9=A judges a stale-but-calibrated
     * reading preferable to leaving the caller stuck in a wire format they
     * asked to leave. The failure is still reported as -200 and the reason
     * is still retrievable through SYST:LOG?; only the output format
     * silently reverts to volts rather than staying raw. */
    pRunTimeStreamConfig->RawOutputMode = false;

    /* Values 0/1 select the calibration coefficient set and emit calibrated
     * volts (leaving raw mode, now unconditionally handled above).
     *
     * #1148: ordered validate -> apply -> persist, so every step that can
     * fail runs before the step that cannot be undone. The pre-#1148 order
     * was persist -> reload, and a reload that failed left the selector
     * already written: `USECal 1` against a blank or corrupt User AIn-cal
     * bank returned -200 AND made `USECal?` answer 1, while every channel
     * still held the factory coefficients the reload never replaced (bench,
     * board 7E2898F46200E8A7, 2026-09-21). That lie outlives the session --
     * boot's calVals branch discards the return value of
     * daqifi_settings_LoadADCCalSettings (app_freertos.c:1035-1039), so every
     * later boot silently falls back to factory while the getter goes on
     * answering 1.
     *
     * Nothing depended on the old order. The reload reads a DIFFERENT NVM
     * bank (FAINCAL/UAINCAL) from the one the save writes (TOP_LEVEL), so the
     * persisted selector is not an input to the reload; and no other CLAIMED
     * writer can observe the gap between them, because the wrapper's claim
     * (#847) excludes the other SCPI transport and a session START across
     * this whole body. It does NOT exclude a writer that never takes the
     * claim: SCPI_SaveAutoPowerOnUsb, SCPI_SaveDataPrecision and
     * SCPI_SaveDeviceName (SCPIInterface.c) each do LoadFromNvm -> modify ->
     * SaveToNvm on this same TOP_LEVEL record with no
     * Streaming_BeginConfigChange() call, so they can interleave with this
     * body on either transport; that gap is the pre-existing #1153 residual,
     * not something closed here.
     *
     * The reorder is a real gate and not just two equally destructive steps
     * swapped: daqifi_settings_LoadADCCalSettings validates before it copies
     * -- its daqifi_settings_LoadFromNvm call checks the CRC32 (with the
     * legacy-MD5 fallback) and returns false at daqifi_settings.c:341-342,
     * well before the per-channel copy loop further down that function -- so
     * a failed reload provably leaves pRuntimeAInChannels untouched. (The
     * loop's own line number is deliberately not cited: #1048 wraps it in a
     * critical section and would shift it. Nothing here depends on that
     * hunk, and that hunk does not touch this early return.)
     *
     * ⛔ THIS PARAGRAPH PREVIOUSLY CLAIMED A PROTECTION THAT DOES NOT EXIST,
     * and the claim is recorded here because it is the reason the save now
     * happens BEFORE the install rather than after. It said a failed save
     * leaves the TOP_LEVEL record CRC-invalid, so SCPI_ADCUseCalGet's own
     * LoadFromNvm fails the same checksum and USECal? answers -200 rather than
     * a stale selection -- i.e. that the split state was self-reporting. Two
     * independent audit legs disproved it:
     *
     *   1. A WRITE-PROTECTED page leaves the OLD record INTACT AND VALID.
     *      nvm_ErasePage returned true even when the erase was refused, and
     *      the row write then failed its readback comparison. (#1206: the
     *      erase now reports false and SaveToNvm skips the row write -- the
     *      old record still survives intact.) Nothing is
     *      CRC-invalid, so USECal? cheerfully reports the OLD selector while
     *      acquisition runs the NEW coefficients. The getter does not expose
     *      the divergence; it conceals it.
     *   2. Even when the record IS left invalid, the indication is erasable by
     *      ordinary use. The next CONF:VOLT:SAVE (SCPI_SaveDataPrecision)
     *      loads the invalid record, falls back to factory defaults
     *      (calVals = 0) and persists them SUCCESSFULLY -- without touching
     *      the runtime coefficients. USECal? then reports 0 while the user
     *      bank is live, reporting twice the factory-calibrated voltage.
     *
     * So a save failure after an install was silent wrong DATA, not a
     * self-reporting residual. The order below (validate -> save -> install)
     * removes the state rather than reporting it: every failure before the
     * save leaves BOTH the runtime array and NVM untouched. A rollback was the
     * other candidate and was rejected because it only TRADES the defect --
     * the runtime array is not a copy of any NVM bank (CONF:ADC:chanCALM /
     * chanCALB edit it in place), so re-loading the old bank would discard
     * uncommitted per-channel edits, silently, and a faithful snapshot costs
     * MAX_AIN_RUNTIME_CHANNEL*2 doubles (768 B) on this callback's stack on
     * every call, successful ones included. Validating first costs neither:
     * the scratch record lives in daqifi_settings_ValidateADCCalBank's own
     * frame, which is sequential with the install's, so the peak is max() and
     * not sum().
     *
     * Each of the three failures below gets its own LOG_E because all three
     * surface to the caller as the same bare -200 (libscpi pushes
     * SCPI_ERROR_EXECUTION_ERROR for any SCPI_RES_ERR that pushed nothing --
     * parser.c:144-146), and the standing rule is that the reason for a SCPI
     * error is retrievable through SYST:LOG?. The -222 path above is left
     * alone: its error code already says what happened. */
    /* #1153: lock across the WHOLE load -> normalize -> validate -> save
     * span below, so a concurrent transport's own TopLevelSettings
     * load-modify-save (SCPI_SaveAutoPowerOnUsb / SCPI_SaveDataPrecision /
     * SCPI_SaveDeviceName, or another daqifi_settings_Update() caller)
     * cannot load a stale copy in between and revert the calVals this
     * call is about to persist. Not routed through daqifi_settings_Update()
     * itself: this sequence is interleaved with a second NVM read
     * (daqifi_settings_ValidateADCCalBank) and, below, a #1152
     * readback-recovery path that must run AFTER the save but OUTSIDE
     * this lock, which does not fit that helper's single load-modify-save
     * shape -- and tests/host's run_1152_tests pins this function's
     * existing call sites and their order by exact text, so this uses the
     * same nvm.c mutex directly (daqifi_settings_Lock/Unlock) around the
     * unchanged sequence rather than restructuring it. */
    daqifi_settings_Lock();
    if (!daqifi_settings_LoadFromNvm(DaqifiSettings_TopLevelSettings,
            &tmpTopLevelSettings)) {
        daqifi_settings_Unlock();
        LOG_E("CONF:ADC:USECal %d: top-level settings NVM read failed; "
              "selection unchanged", param1);
        return SCPI_RES_ERR;
    }

    /* #1152: the payload checksum (daqifi_settings.c LoadFromNvm / SaveToNvm)
     * covers settings.settings.* ONLY -- settings.type sits outside it and is
     * copied verbatim from whatever bytes are physically at the TOP_LEVEL
     * address. A record can therefore carry an out-of-enum type with a
     * payload that still validates. daqifi_settings_SaveToNvm below switches
     * on settings->type and hits `default: return false` for a value it does
     * not recognize -- so reached from tmpTopLevelSettings.type as LOADED, an
     * out-of-enum stored type makes every save against that record fail, and
     * an in-enum-but-wrong one erases and rewrites a DIFFERENT page (the WiFi
     * settings, or a calibration bank) and returns OK. Normalizing removes
     * both.
     *
     * This normalization is now belt AND braces with respect to the runtime
     * array: because the save happens BEFORE the install below, a save that
     * failed on a bad stored type would return with nothing installed anyway.
     * It is still required -- without it the command fails on a record whose
     * payload is perfectly good, permanently, and the in-enum case still
     * corrupts another page -- but it is no longer the only thing standing
     * between a corrupt type byte and silently live coefficients.
     *
     * Trust the type WE asked for, not the type NVM claims to hold -- we
     * requested DaqifiSettings_TopLevelSettings above, so that is what
     * SaveToNvm's switch must see. This is not a new pattern: it is the same
     * one SCPI_SaveAutoPowerOnUsb, SCPI_SaveDataPrecision and
     * SCPI_SaveDeviceName (SCPIInterface.c) already follow whenever they
     * reuse a LoadFromNvm'd struct for a save -- each sets `.type =
     * DaqifiSettings_TopLevelSettings` right after the load. This call site
     * had simply omitted it.
     *
     * Two rollback designs were considered for the post-install save failure
     * and both were rejected, because each TRADES the defect rather than
     * removing it. RE-LOADING the old bank discards uncommitted
     * CONF:ADC:chanCALM/chanCALB edits, silently -- the runtime array is not a
     * copy of any NVM bank. SNAPSHOTTING the array first preserves those
     * edits, but costs MAX_AIN_RUNTIME_CHANNEL*2 doubles (768 B) on this
     * callback's stack on every call including successful ones, and both share
     * the deeper problem that a restore path can itself fail, leaving a third
     * state nobody has reasoned about.
     *
     * Validating before persisting removes the state instead of repairing it,
     * and costs neither: see daqifi_settings_ValidateADCCalBank, whose scratch
     * record lives in its own frame. Ordering is therefore load -> normalize ->
     * validate -> save -> install, and the tests/host guard pins exactly that
     * sequence by line number rather than by presence, because a validate that
     * drifted below the save, or an install that drifted above it, would each
     * satisfy a bare grep while reopening the window. */
    tmpTopLevelSettings.type = DaqifiSettings_TopLevelSettings;

    DaqifiSettingsType calType;
    switch (param1) {
        case 0:
            calType = DaqifiSettings_FactAInCalParams;
            break;
        case 1:
            calType = DaqifiSettings_UserAInCalParams;
            break;
        default:
            // Unreachable: the range test above admits only 0, 1 and 2, and 2
            // returned. Kept rather than folded into a ternary so that
            // widening that test later cannot silently route a new value to
            // the factory bank.
            //
            // #1153: unlock before this return too. Unreachable today, but
            // an unconditional-unlock-then-branch shape (like the save
            // below) was not available here because calType still needs
            // computing after it -- so every exit out of this switch must
            // carry its own unlock, and this is the one exit that pre-#1153
            // had no lock to release at all.
            daqifi_settings_Unlock();
            LOG_E("CONF:ADC:USECal %d: no calibration bank for this value",
                  param1);
            return SCPI_RES_ERR;
    }

    /* VALIDATE the bank without installing it. This keeps #1148's guarantee --
     * never persist a selector whose bank cannot be loaded -- while leaving the
     * runtime array untouched, so the one remaining fallible step below cannot
     * find anything to leave half-applied. */
    if (!daqifi_settings_ValidateADCCalBank(calType)) {
        daqifi_settings_Unlock();
        LOG_E("CONF:ADC:USECal %d: %s cal bank failed validation "
              "(blank or corrupt); selection unchanged", param1,
              (param1 == 1) ? "user" : "factory");
        return SCPI_RES_ERR;
    }

    //  Persist the selector the validation has proved loadable
    tmpTopLevelSettings.settings.topLevelSettings.calVals = param1;
    /* #1153: the save is the end of the locked span opened above -- unlock
     * right after it resolves, before any of the #1152 recovery logic
     * below, which re-reads NVM independently and does not need this
     * lock. */
    bool saveOk = daqifi_settings_SaveToNvm(&tmpTopLevelSettings);
    daqifi_settings_Unlock();
    if (!saveOk) {
        /* A reported save failure does NOT mean the write failed. SaveToNvm
         * stages into the shared global gTempFflashBuffer and
         * nvm_WriteRowtoAddr's success test is a READBACK COMPARISON against
         * that same buffer (nvm.c:132), so a concurrent settings writer on
         * another transport -- SCPI_LANSettingsSave takes no config claim --
         * can corrupt the comparison over a write that LANDED. So when
         * SaveToNvm reports FAILURE, verify against the medium rather than
         * trusting that return value -- this re-read runs ONLY on this
         * (false) branch; nothing re-checks a reported TRUE.
         *
         * ⚠ SCOPE, and do not let this comment grow past it: this closes the
         * ONE demonstrated interleaving. It is NOT transaction safety. Another
         * top-level writer can overwrite after the check; a save prepared
         * elsewhere can land after this command returns; the install below
         * still re-reads the cal bank; a save that HANGS never reaches here
         * at all; AND a save that reports TRUE is trusted OUTRIGHT, with NO
         * re-read at all -- including a TRUE returned over the WRONG record
         * (an unclaimed CONFigure:VOLTage:SAVE swapping this same staging
         * buffer in between), which is #1153, not this fix. The
         * settings-layer transaction, an NVM HAL that can report an erase
         * failure, and a claim discipline over every settings writer are
         * tracked separately -- see the row. */
        if (!daqifi_settings_TopLevelMatchesCommitted(&tmpTopLevelSettings)) {
            /* #1152 round 9: round 8 installed the just-validated bank on
             * EVERY mismatch here, on the premise that "the erase above has
             * already run either way, so the stored selector is damaged
             * either way". That premise is FALSE, and an adversarial audit
             * demonstrated it without any hardware fault:
             *
             * [#1206 changed the next sentence's premise: nvm_ErasePage now
             * returns FALSE for a refused erase and SaveToNvm then skips the
             * row write. The outcome this paragraph relies on -- the OLD,
             * checksum-valid record survives a write-protected page -- is
             * unchanged.]
             * nvm_ErasePage (HAL/NVM/nvm.c ~:14-54) reads the target word
             * back and returns TRUE on BOTH branches -- the erased case and
             * the WRITE-PROTECTED, erase-refused case (whose only other
             * action is a commented-out log). So a write-protected page is
             * never actually erased: the OLD, checksum-valid record survives
             * completely intact, selector and all, and the row write that
             * follows then fails ITS OWN readback (nvm.c ~:132) against that
             * unmolested page. Round 8 still ran its install here, over live
             * coefficients that already matched the surviving OLD selector --
             * manufacturing the exact divergence this whole recovery exists
             * to prevent, rather than any longer-standing one. Bench repro:
             * write-protect TOP_LEVEL, `USECal 1` -> erase refused (reports
             * success), row write fails its readback, the old record
             * (selector 0) survives valid; USECal? then reads 0 while round
             * 8 had just installed the USER slope underneath it -- doubled
             * readings, with no error state.
             *
             * So the committed record's OWN content decides whether
             * installing is safe here, not the bare fact that it differs
             * from what this call intended. Read it again, independently of
             * the match test above -- same technique as
             * daqifi_settings_TopLevelMatchesCommitted itself: a fresh
             * LoadFromNvm into a LOCAL, never the shared gTempFflashBuffer
             * whose corruption is what made THIS SaveToNvm call report
             * failure in the first place. */
            DaqifiSettings committedSettings;
            memset(&committedSettings, 0, sizeof(committedSettings));
            bool committedReadable = daqifi_settings_LoadFromNvm(
                    DaqifiSettings_TopLevelSettings, &committedSettings) &&
                    committedSettings.type == DaqifiSettings_TopLevelSettings;

            /* #1152 round 10: classify THIS read by selector too, exactly as
             * daqifi_settings_TopLevelMatchesCommitted's own read (the `if`
             * above) already does. Round 9 classified by `committedReadable`
             * alone and asserted, in a comment, that a valid record reaching
             * this point "names a selector OTHER than the one intended" --
             * that was NEVER CHECKED, and it is not established by the match
             * test above having failed: TopLevelMatchesCommitted
             * (daqifi_settings.c:397) and this read are two SEPARATE calls to
             * daqifi_settings_LoadFromNvm, a few instructions apart, with no
             * claim held across the gap. (The round 9 comment also blamed
             * this on the shared gTempFflashBuffer; that is wrong too --
             * LoadFromNvm reads flash directly via PA_TO_KVA1
             * (daqifi_settings.c:95) and never touches that buffer, which is
             * why TopLevelMatchesCommitted's own doc comment above calls its
             * read "independent". The real hazard is ordinary task
             * concurrency: CONF:VOLT:SAVE / SCPI_SaveDataPrecision
             * (SCPIInterface.c:7201) writes this exact TopLevelSettings
             * record and takes no claim at all -- see the same threat model
             * cited at daqifi_settings.c:427-428 -- so the two reads are not
             * guaranteed to agree.) So this read must derive its own answer
             * rather than inherit the first read's verdict. */
            bool committedMatchesIntended = committedReadable &&
                    committedSettings.settings.topLevelSettings.calVals ==
                    tmpTopLevelSettings.settings.topLevelSettings.calVals;

            if (!committedMatchesIntended) {
                if (committedReadable) {
                    /* A VALID record is committed and its OWN calVals, just
                     * compared above, differs from the one this call
                     * intended: the write-protected-page repro above, or any
                     * other writer whose record landed in place of ours.
                     * Either way the committed selector and the live
                     * coefficients (still whatever was loaded before this
                     * call -- the install below has not run) already AGREE
                     * with each other; only the caller's request did not
                     * land. Installing here would break that agreement
                     * instead of restoring it, so this returns without
                     * touching the runtime array -- the pre-round-8 shape,
                     * now reached for the right reason. */
                    LOG_E("CONF:ADC:USECal %d: selection unchanged - prior "
                          "record intact, see USECal?", param1);
                } else {
                    /* No valid record survives at all -- the erase genuinely ran
                     * and the replacement never landed (or landed corrupt), so
                     * the selector is unreadable rather than merely stale. This is
                     * WHY that is reachable at all: daqifi_settings_SaveToNvm
                     * always calls daqifi_settings_ClearNvm (daqifi_settings.c:
                     * 293), which erases the TOP_LEVEL page UNCONDITIONALLY via
                     * nvm_ErasePage (daqifi_settings.c:334; since #1206 it
                     * returns false when the erase did not take, and SaveToNvm
                     * then stops before writing) BEFORE the row
                     * write (daqifi_settings.c:310, nvm_WriteRowtoAddr) whose own
                     * readback comparison (nvm.c:132) is what can then fail -- so
                     * a failed persist can destroy the old record outright, not
                     * merely leave it stale. There is no previous selection left
                     * here to protect, but neither
                     * is there any proof the NEW one landed, so this still does
                     * not install. The same unreadable record makes app_freertos
                     * .c's own TopLevelSettings load (~:916-919) fail the same
                     * way on the next boot, which falls back to
                     * daqifi_settings_LoadFactoryDeafult and persists calVals=0
                     * -- i.e. a reboot settles on factory. (If the record is
                     * instead checksum-valid but type-mismatched, boot's
                     * existing calVals-gated reload at app_freertos.c:1035-1039
                     * discards daqifi_settings_LoadADCCalSettings's return value,
                     * so that path's worst case is no better than factory-live
                     * either.) */
                    LOG_E("CONF:ADC:USECal %d: selection unreadable - reboot "
                          "loads factory, see USECal?", param1);
                }
                return SCPI_RES_ERR;
            }
            /* committedMatchesIntended: the write LANDED and only the
             * readback comparison that made SaveToNvm report failure was
             * corrupted. Do not return -- fall through to the shared
             * "continuing" log and the install below, exactly like the
             * direct match this whole `if` exists to re-derive. */
        }
        /* The intended record IS committed -- either daqifi_settings_
         * TopLevelMatchesCommitted said so directly above, or (on a genuine
         * mismatch of that check) this block's own re-read just derived the
         * same answer. Fall through and install, so the live coefficients
         * and the stored selector agree. Logged because a save that reports
         * failure and is then found to have succeeded is evidence of a
         * competing writer, which is worth retrieving later through
         * SYST:LOG? even though this command now succeeds.
         *
         * LOG_E kept remedy-first ("continuing") and under the 125-byte
         * usable payload (LOG_MESSAGE_SIZE 128, Logger.h:361; clamped to
         * LOG_MESSAGE_SIZE-3 in LogMessageFormatImpl, Logger.c:398,405,
         * with the tail silently dropped past that) -- this message was
         * 171 bytes before round 9 and its explanation ("corrupted the
         * readback comparison") never reached a log reader. The full
         * explanation lives in the comment above instead, which has no
         * length limit. */
        LOG_E("CONF:ADC:USECal %d: continuing - committed rec matches "
              "intended; concurrent writer likely corrupted readback",
              param1);
    }

    /* ⛔ DO NOT RESTORE THE PREVIOUS CLAIM HERE. This block used to assert
     * that "no failure above can leave the runtime coefficients and the
     * persisted selector disagreeing". That is FALSE, and the r2 adversarial
     * audit demonstrated it without any hardware fault:
     *
     *   daqifi_settings_SaveToNvm stages the record into the SHARED global
     *   gTempFflashBuffer (daqifi_settings.c:305) and then calls
     *   nvm_WriteRowtoAddr, whose success test is a READBACK COMPARISON
     *   against that same buffer (nvm.c:132). A concurrent configuration
     *   writer on another transport -- SCPI_LANSettingsSave is a real one, and
     *   it takes no config claim -- can overwrite gTempFflashBuffer between
     *   the memcpy and the comparison. The flash write LANDED; only the
     *   comparison failed. So SaveToNvm returns false -- which is exactly why
     *   the recovery just above does not trust that return value outright:
     *   it re-reads the committed record into a local snapshot and installs
     *   (below) only when that snapshot carries the intended selector --
     *   true here, since the write actually landed (round 10's case (b)).
     *   When the re-read instead shows a record that does NOT carry the
     *   intended selector, or is unreadable, the install is skipped and this
     *   call returns -200 without it. Ordinary concurrent USB/WiFi
     *   configuration reaches this path; no flash fault is required.
     *
     * nvm_ErasePage reports an unsuccessful erase since #1206 (before it,
     * both branches returned true), but that only stops SaveToNvm from
     * writing over an un-erased page; it does not make the replacement
     * failure-safe.
     *
     * The ordering below is therefore NOT a fix for the divergence; it moves
     * which side goes stale. A correct fix is failure-safe replacement in the
     * settings layer -- retain the committed record until its replacement
     * verifies -- plus (now present, #1206) an NVM HAL that can report an
     * erase failure, plus a
     * claim discipline covering every settings writer. All three are outside
     * this PR; see the row for the parked transaction question. What this
     * ordering does buy is that the common case -- a bank that fails
     * validation -- still touches no NVM and no calibration coefficients.
     * It is NOT true, since Ruling 9=A, that this case touches nothing at
     * all: `RawOutputMode` is cleared unconditionally right after the
     * `param1 == 2` branch above, before validation runs, so a validation
     * failure has already left raw mode by the time it is reported.
     *
     * LOG_E kept remedy-first ("reboot or re-select") and under the
     * 125-byte usable payload (see the byte-budget note at the mismatch
     * branch above for the LOG_MESSAGE_SIZE/Logger.c citations) -- this
     * message was 217 bytes before this round, and its entire reason for
     * existing, "USECal? and acquisition DISAGREE until the next boot",
     * sat past byte 125 and never reached a log reader. That consequence
     * is preserved below in short form; the full explanation stays in the
     * comment block above, which has no length limit. */
    if (!daqifi_settings_LoadADCCalSettings(calType, pRuntimeAInChannels)) {
        LOG_E("CONF:ADC:USECal %d: reboot or re-select - bank re-read "
              "failed; USECal? disagrees w/ live coeffs till then", param1);
        return SCPI_RES_ERR;
    }

    /* #1152 round 8: RawOutputMode is NOT cleared here any more. This used
     * to be the last line of this function, with a comment arguing the
     * clear belonged here because "clearing it first would have made a
     * command that returns -200 switch the wire format anyway" -- true, and
     * Ruling 9=A (see the comment right after the `param1 == 2` branch
     * above) knowingly accepts exactly that trade: USECal 0/1 now leaves raw
     * mode unconditionally, before this point, independent of whether the
     * bank load below succeeds. A board with no populated cal bank could
     * otherwise never leave raw mode at all, which is the hardware repro
     * Ruling 9=A cites (USECal 2 -> USECal 0 -> -200, still raw) and which
     * this round's own tests reproduce in the fake-NVM model. The accepted
     * consequence lives in that earlier comment:
     * after a failed USECal 0/1 the device reports volts from the PREVIOUS
     * (possibly factory/identity) coefficients rather than staying raw. */
    return SCPI_RES_OK;
}

scpi_result_t SCPI_ADCUseCalGet(scpi_t * context) {
    DaqifiSettings tmpTopLevelSettings;
    StreamingRuntimeConfig * pRunTimeStreamConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);

    // #158/#270: raw mode (runtime-only) reports as 2, overriding the
    // persisted 0/1 coefficient selection.
    if (pRunTimeStreamConfig != NULL && pRunTimeStreamConfig->RawOutputMode) {
        SCPI_ResultInt32(context, 2);
        return SCPI_RES_OK;
    }
    if (daqifi_settings_LoadFromNvm(DaqifiSettings_TopLevelSettings, &tmpTopLevelSettings)) {
        SCPI_ResultInt32(context, tmpTopLevelSettings.settings.topLevelSettings.calVals);
        return SCPI_RES_OK;
    } else {
        return SCPI_RES_ERR;
    }
}

static scpi_result_t ADCOnboardDiagSetClaimed(scpi_t * context);

// #847: the claim performs the IsEnabled || Running test (the two flags
// transition in separate steps at start/stop, and a change slipped through
// that window would desync the session scan list -- #541 D-B builds ADCCSS
// from OnboardDiagEnabled at stream start) AND excludes a concurrent arm
// until the body's store has landed.
//
// #862: taken HERE, before SCPI_ParamInt32 runs, so the refusal does not
// depend on the argument -- see the ordering contract on SCPI_RejectCfgClaim
// (SCPIInterface.h). This setter used to validate first and so answered -222
// mid-stream where CONF:ADC:CHANnel answered -200.
scpi_result_t SCPI_ADCOnboardDiagSet(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:ADC:OBDiag");
    }
    scpi_result_t result = ADCOnboardDiagSetClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t ADCOnboardDiagSetClaimed(scpi_t * context) {
    int32_t val;
    if (!SCPI_ParamInt32(context, &val, TRUE)) return SCPI_RES_ERR;
    if (val < 0 || val > 1) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    StreamingRuntimeConfig *pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    pStreamCfg->OnboardDiagEnabled = (val != 0);
    LOG_I("Onboard diagnostics during streaming: %s", val ? "enabled" : "disabled");
    return SCPI_RES_OK;
}

scpi_result_t SCPI_ADCOnboardDiagGet(scpi_t * context) {
    StreamingRuntimeConfig *pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    SCPI_ResultInt32(context, pStreamCfg->OnboardDiagEnabled ? 1 : 0);
    return SCPI_RES_OK;
}

// --- #670: ADC hardware threshold alarms (ADCHS digital comparators) --------
// CONF:ADC:THREshold <ch>,<mode 0=off|1=below|2=above|3=inside|4=outside>,<lo>,<hi>
static scpi_result_t ADCThresholdSetClaimed(scpi_t * context);

// #862: the claim is taken HERE, before any parameter is read, so a mid-stream
// call is refused as streaming whatever its arguments -- see the ordering
// contract on SCPI_RejectCfgClaim (SCPIInterface.h). This is the setter with
// the most ways to escape the old ordering: SIX returns sat above where the
// claim used to be -- two parse failures, a libscpi param error, two range
// checks, and the "modes 1-4 require lo,hi" case. The last of those is the
// subtle one, because it DOES answer -200 -- via SCPI_ExecutionError with its
// own text -- so a client matching only the code would have called it
// compliant while the log said nothing about streaming.
//
// #847: via the claim rather than a bare read of the two flags, because
// AdcThreshold_Configure takes a FreeRTOS mutex with portMAX_DELAY -- it cannot
// share a critical section with the test, so the exclusion has to outlive one.
//
// The release moved out of the body with it, so it now also covers the
// `!configured` error return that it used to sit above.
scpi_result_t SCPI_ADCThresholdSet(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:ADC:THREshold");
    }
    scpi_result_t result = ADCThresholdSetClaimed(context);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t ADCThresholdSetClaimed(scpi_t * context) {
    int32_t ch, mode, lo = 0, hi = 0;
    if (!SCPI_ParamInt32(context, &ch, TRUE))   return SCPI_RES_ERR;
    if (!SCPI_ParamInt32(context, &mode, TRUE)) return SCPI_RES_ERR;
    // A malformed optional lo/hi (e.g. "...,banana", or ".5", which libscpi
    // queues NOTHING for) is a hard reject, not "absent", so a bad token can't
    // fall through to a mode-0 release or a partially-parsed arm (#876:
    // contract at SCPI_OptionalParamInt32).
    const SCPI_OptionalParam loState = SCPI_OptionalParamInt32(context, &lo);
    const SCPI_OptionalParam hiState = SCPI_OptionalParamInt32(context, &hi);
    if (loState == SCPI_OPT_BAD || hiState == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    const bool haveLo = (loState == SCPI_OPT_PRESENT);
    const bool haveHi = (hiState == SCPI_OPT_PRESENT);
    // Reject before the (uint8_t) narrowing so a value like 256 can't alias
    // onto a valid channel (#671 truncation-alias lesson).
    if (ch < 0 || ch > 255 || mode < 0 || mode > 4) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    if (mode != 0 && (!haveLo || !haveHi)) {
        SCPI_ExecutionError(context, "CONF:ADC:THRE: modes 1-4 require lo,hi");
        return SCPI_RES_ERR;
    }
    if ((haveLo && (lo < 0 || lo > (int32_t)ADC_THRESHOLD_MAX_CODE)) ||
        (haveHi && (hi < 0 || hi > (int32_t)ADC_THRESHOLD_MAX_CODE))) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    // The config change itself. Rejecting it while streaming (consistent with
    // the CONF:ADC family; the session scan is frozen at start, #116/#541) is
    // the WRAPPER's job now, not this body's -- see the comment on
    // SCPI_ADCThresholdSet above.
    const char* err = NULL;
    bool configured = AdcThreshold_Configure((uint8_t)ch, (AdcThresholdMode)mode,
                                             (uint16_t)lo, (uint16_t)hi, &err);
    if (!configured) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "CONF:ADC:THRE: rejected");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

// CONF:ADC:THREshold? <ch> -> mode,lo,hi,tripCount,latched (0s if none configured)
scpi_result_t SCPI_ADCThresholdGet(scpi_t * context) {
    int32_t ch;
    if (!SCPI_ParamInt32(context, &ch, TRUE)) return SCPI_RES_ERR;
    if (ch < 0 || ch > 255) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    AdcThresholdMode mode = ADC_THRESH_OFF;
    uint16_t lo = 0, hi = 0; uint32_t cnt = 0; bool latched = false;
    AdcThreshold_Query((uint8_t)ch, &mode, &lo, &hi, &cnt, &latched);
    SCPI_ResultUInt32(context, (uint32_t)mode);
    SCPI_ResultUInt32(context, (uint32_t)lo);
    SCPI_ResultUInt32(context, (uint32_t)hi);
    SCPI_ResultUInt32(context, cnt);
    SCPI_ResultUInt32(context, latched ? 1u : 0u);
    return SCPI_RES_OK;
}

// #918: deliberately NOT put on the streaming config-change claim, unlike
// SCPI_ADCThresholdSet above. AdcThreshold_Clear (HAL/ADC/AdcThreshold.c:275)
// zeroes a per-unit trip latch and counter and re-arms the unit's interrupt.
// It is not a conversion input and moves nothing the encoder or the cap
// depends on, so it does not share the reason the converted setters in this
// file are claimed.
//
// Refusing it mid-stream would remove the only re-arm path left during a run.
// A latched alarm outlives an unrelated stream by design -- the persistence
// contract in AdcThreshold_RevalidateForStream (HAL/ADC/AdcThreshold.c:302-309)
// names this command as the only thing that clears it -- and the other way to
// re-arm a unit, a reconfigure via CONF:ADC:THREshold, IS claimed and so is
// itself refused while streaming. Blocking this one too would make a tripped
// alarm permanent for the rest of the session.
//
// Known cost of leaving it unclaimed: AdcThreshold_Clear disables the unit's
// interrupt across the clear (thr_IntDisable -> zero tripCount/latched -> read
// CON to drop a pending DCMPED -> thr_IntClearFlag -> thr_IntEnable), so a trip
// asserting inside that window is dropped and uncounted. Bounded, not
// open-ended: the comparator is LEVEL-evaluated (see AdcThreshold_IsrTrip), so
// a condition still past the limit re-asserts on the next conversion and trips
// again once the interrupt is back on -- only an excursion that both starts and
// ends inside the window is lost. A dedicated dropped-trip counter would close
// even that; it is a separate feature, not this fix (#897 option 3).
//
// CONF:ADC:THREshold:CLEar [<ch>] -> clear latch+counter (no arg = all)
scpi_result_t SCPI_ADCThresholdClear(scpi_t * context) {
    int32_t ch;
    /* Only an ABSENT argument clears all -- a malformed token (`CLE ch5`, or
     * `.5`, which libscpi queues nothing for) must not trigger a destructive
     * clear-all of every unit (incl. an alarm on another ch). #876: contract
     * at SCPI_OptionalParamInt32. */
    const SCPI_OptionalParam chState = SCPI_OptionalParamInt32(context, &ch);
    if (chState == SCPI_OPT_BAD) {
        return SCPI_RES_ERR;
    }
    if (chState == SCPI_OPT_ABSENT) {
        AdcThreshold_Clear(ADC_THRESHOLD_ALL_CH);
        return SCPI_RES_OK;
    }
    if (ch < 0 || ch > 255) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    AdcThreshold_Clear((uint8_t)ch);
    return SCPI_RES_OK;
}

// --- #328 phase 1: ADC acquisition-time runtime control ------------------
// Wrapper that rejects SAMC writes while streaming is active. Calls into
// MC12b_SetAcquisitionSamc for the register work.
//
// SAMC feeds the live scan-rate bound (#541 D-C reads ADCCON2.SAMC), so a
// mid-stream change would invalidate the cap the session was admitted under.
// The claim performs the IsEnabled || Running test (#116 / OBDiag form) and
// holds the exclusion across the write (#847) -- which it must, because
// MC12b_SetAcquisitionSamc spins up to 2,000,000 poll iterations on
// ADCCON2bits.BGVRRDY and so cannot share a critical section with the test.
//
// #862: the claim is the first statement, ahead of SCPI_ParamInt32, so
// `CONF:ADC:SAMC:DEDicated 99999` mid-stream answers -200 like every other
// converted setter instead of -222 -- see the ordering contract on
// SCPI_RejectCfgClaim (SCPIInterface.h). Both registered commands --
// CONFigure:ADC:SAMC:DEDicated and CONFigure:ADC:SAMC:SHARed, two distinct
// patterns with two callbacks rather than two spellings of one node -- route
// through here, so both are fixed by the one wrapper.
//
// The refusal's LOG_E names "CONF:ADC:SAMC" whichever of the two was sent --
// an unregistered, ambiguous label, not "either spelling" of one node -- as it
// did before.
static scpi_result_t SamcSetCommonClaimed(scpi_t *context, bool isDedicated);

static scpi_result_t SamcSetCommon(scpi_t *context, bool isDedicated) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context,
                                   claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:ADC:SAMC");
    }
    scpi_result_t result = SamcSetCommonClaimed(context, isDedicated);
    Streaming_EndConfigChange();
    return result;
}

static scpi_result_t SamcSetCommonClaimed(scpi_t *context, bool isDedicated) {
    int32_t val;
    if (!SCPI_ParamInt32(context, &val, TRUE)) return SCPI_RES_ERR;
    if (val < 0 || val > (int32_t)MC12B_SAMC_MAX) {
        SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
        return SCPI_RES_ERR;
    }
    bool ok = isDedicated ? MC12b_SetAcquisitionSamc(val, -1)
                          : MC12b_SetAcquisitionSamc(-1, val);
    if (!ok) {
        SCPI_ExecutionError(context, "CONF:ADC:SAMC: set failed");
        return SCPI_RES_ERR;
    }
    // Acquisition = (SAMC+2) x TAD, TAD = 100 ns at the boot clock config
    // (TCLK 10 ns x (CONCLKDIV+1)=5 x 2xADCDIV=2 — DS60001320H Reg 28-2/3;
    // the old "50 MHz / 20 ns" figure here was a 5x divider misdecode).
    LOG_I("ADC SAMC %s = %ld (%ld ns acquisition @ TAD=100 ns)",
          isDedicated ? "dedicated" : "shared",
          (long)val, (long)((val + 2) * 100));
    return SCPI_RES_OK;
}

scpi_result_t SCPI_ADCSamcDedicatedSet(scpi_t *context) {
    return SamcSetCommon(context, true);
}

scpi_result_t SCPI_ADCSamcSharedSet(scpi_t *context) {
    return SamcSetCommon(context, false);
}

scpi_result_t SCPI_ADCSamcDedicatedGet(scpi_t *context) {
    uint16_t samc = 0;
    MC12b_GetAcquisitionSamc(&samc, NULL);
    SCPI_ResultInt32(context, (int32_t)samc);
    return SCPI_RES_OK;
}

scpi_result_t SCPI_ADCSamcSharedGet(scpi_t *context) {
    uint16_t samc = 0;
    MC12b_GetAcquisitionSamc(NULL, &samc);
    SCPI_ResultInt32(context, (int32_t)samc);
    return SCPI_RES_OK;
}