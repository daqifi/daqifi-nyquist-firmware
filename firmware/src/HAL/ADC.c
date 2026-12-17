#define LOG_LVL LOG_LEVEL_ADC
#define LOG_MODULE LOG_MODULE_ADC
/*! @file ADC.c
 *
 * This file implements the functions to manage the module ADC.
 */

#include "ADC.h"

#include "ADC/AD7609.h"
//#include "ADC/AD7173.h"
#include "ADC/MC12bADC.h"
#include "ADC/AdcThreshold.h"
#include "DIO.h"
#include "DioProbe.h"
#include "Util/Logger.h"
#include "Util/AdcIdleRearm.h"   /* #1443 */
#include "services/streaming.h"
#include "FreeRTOS.h"
#include "task.h"

#define UNUSED(x) (void)(x)

//! Pointer to the board configuration data structure to be set in initialization
static tBoardConfig *gpBoardConfig;
//! Pointer to the board runtime configuration data structure, to be set 
// !in initialization
static tBoardRuntimeConfig *gpBoardRuntimeConfig;
// Pointer to the BoardData data structure, to be set in initialization
static tBoardData* gpBoardData;
static TaskHandle_t gADCInterruptHandle;

// FreeRTOS tick count of the last successful monitoring channel read.
// Updated only when MC12bADC_EosInterruptTask actually reads private
// (non-public) channels.  Used by SCPI info commands to detect stale data.
static volatile uint32_t gLastDiagScanTick = 0;

/* #1443: idle re-arm bookkeeping (see Util/AdcIdleRearm.h for the rule).
 * Completion sequences: ONE writer each, both tasks, never an ISR --
 *   gMc12bConvDoneSeq  MC12bADC_EosInterruptTask, after its result reads;
 *   gAd7609ConvDoneSeq ADC_HandleAD7609Interrupt (its deferred task).
 * The `++` is a read-modify-write, safe only because each has one writer.
 * ADC_Tasks reads them with a plain aligned 32-bit load (atomic on PIC32MZ).
 * gIdleTrigSeq/gIdleTrigTick are written only by ADC_Tasks, together with
 * gIdlePending, inside the idle-admission critical section; ADC_DrainIdle
 * (a SCPI or the streaming task) reads the pair and clears gIdlePending in
 * critical sections too, so it never sees a torn pair.
 * gIdleRearmTimeouts and gIdleDrainTimeouts have no reader in code: they are
 * for a debugger, and each event also logs (outside any critical section).
 * All are (re)set in ADC_Init: retained .bss is not zeroed on every reset
 * (#409), and the sequences only ever matter by difference anyway. */
static volatile uint32_t gMc12bConvDoneSeq;
static volatile uint32_t gAd7609ConvDoneSeq;
static uint32_t gIdleTrigSeq[MAX_AIN_MOD];
static uint32_t gIdleTrigTick[MAX_AIN_MOD];
static bool gIdlePending[MAX_AIN_MOD];  /* last idle trigger started a conversion */
static uint32_t gIdleRearmTimeouts;
static uint32_t gIdleDrainTimeouts;
static bool gIdleNoCfgLogged;

/* #1485: while a standby health scan is in flight, no user-channel result is
 * stored and no threshold event acts. The shared-core scan that scan uses
 * also converts the user inputs in its scan list; storing those would change
 * user values in standby, which the health read must not do.
 *
 * r3: keyed on the scan itself, NOT on powerState == STANDBY. The power task
 * publishes STANDBY BEFORE it finishes a running stream (the DO_POWER_DOWN
 * common handler, and the low-battery path, both publish first and drain
 * later), so a powerState gate discarded the draining stream's real samples
 * and real threshold crossings (fw#1499 r2 audit, blind leg).
 *
 * Written only by the power task: set immediately before the trigger, cleared
 * when the scan's results have been stored. A scan that TIMES OUT keeps it set
 * -- its results could still land late -- and Power_Up() releases it, before
 * any stream can start (a START is refused in STANDBY). An aligned bool load:
 * atomic on PIC32MZ, safe in an ISR. */
static volatile bool gHealthScanHold;

static inline bool ADC_HealthScanHeld(void) {
    return gHealthScanHold;
}

/* #1443: no completion within this bound -> re-arm anyway (counted). The bound
 * runs from the moment the trigger was issued (the tick is read inside the
 * admission section), and a trigger that starts nothing leaves the module
 * IDLE. So the fallback fires only when a conversion that DID start has not
 * been stored 50 ms later: a lost end-of-scan, or a completion task starved
 * for 50 ms. An idle scan of the full idle list takes ~216 us at the boot
 * config (MC12bADC.c) and the EOS task runs at priority 9. The FRM gives no
 * scan-in-progress bit to check before this retrigger: EOSRDY is cleared by
 * reading ADCCON2<31:24>, which the EOS ISR does (Register 22-2), and UPDRDY
 * is defined only while TRGSUSP is set, as "no running conversions", not
 * "scan complete" (Register 22-3). ADC_DrainIdle uses the same bound for each
 * START/STOP wait. */
#define ADC_IDLE_REARM_TIMEOUT_MS 50u

/* #1443: one idle trigger, issued only if no session owns the ADC. Called
 * INSIDE ADC_Tasks' admission critical section: SFR/GPIO writes only -- no
 * LOG, printf, FP or blocking call. MC12b: the T1 RQCNVRT writes and GSWTRG
 * (MC12b_TriggerConversion; PLIB bitfield writes, plib_adchs.c), bounded by
 * the channel count. AD7609: BSY read + a 200 ns CONVST pulse. Returns true
 * when a conversion was started; *pNoCfg reports an uninitialised AD7609 so
 * the caller can log it outside. Unpowered: nothing, for every module type --
 * the same gate ADC_TriggerConversion_Generic applies (main never triggers in
 * STANDBY, and neither does this). */
static bool ADC_IdleTriggerLocked(const AInModule* m, bool powered,
                                  bool* pNoCfg) {
    *pNoCfg = false;
    if (!powered) {
        return false;
    }
    switch (m->Type) {
        case AIn_MC12bADC:
            return MC12b_TriggerConversion(&gpBoardRuntimeConfig->AInChannels,
                    &gpBoardConfig->AInChannels, MC12B_ADC_TYPE_ALL);
        case AIn_AD7609: {
            AD7609TrigStatus s = AD7609_TriggerConversionQuiet();
            *pNoCfg = (s == AD7609_TRIG_NO_CONFIG);
            return s == AD7609_TRIG_STARTED;
        }
        default:
            return false;
    }
}

/*!
 * Retrieves the index of a module
 * @param[in] pModule Pointer to the module to search for
 * @return The index of the module in the array
 */
static uint8_t ADC_FindModuleIndex(const AInModule* pModule);



/**
 * Updates the state of a single module
 * @param[in] moduleId ID of the module to use
 * @param[in] powerState Power state tp write in the module, @ref POWER_STATE
 */
static bool ADC_WriteModuleState(
        size_t moduleId,
        POWER_STATE powerState);

/*! This function initialice the hardware neccesary for ADC
 * @param[in] pBoardAInModule Pointer to analog input module configuration
 */
static bool ADC_InitHardware(AInModule* pBoardAInModule);

/*!
 * Handles AD7609 data acquisition from deferred interrupt task
 * Called when BSY pin interrupt signals conversion complete
 */
void ADC_HandleAD7609Interrupt(void) {
    AInSample sample;
    AInSampleArray samples;
    uint32_t *valueTMR = (uint32_t*) BoardData_Get(BOARDDATA_STREAMING_TIMESTAMP, 0);

    samples.Size = 8;

    // Ensure timestamp pointer is valid; use 0 as safe fallback
    uint32_t timestamp = (valueTMR != NULL) ? *valueTMR : 0;

    // Read all AD7609 channels (polls BSY internally for safety)
    if (AD7609_ReadSamples(&samples, &gpBoardConfig->AInChannels,
                          &gpBoardRuntimeConfig->AInChannels, timestamp)) {

        // Store each sample to BoardData at its array index
        for (size_t s = 0; s < samples.Size; s++) {
            // Find the array index for this channel
            uint8_t channelId = samples.Data[s].Channel;
            for (size_t i = 0; i < gpBoardConfig->AInChannels.Size; i++) {
                if (gpBoardConfig->AInChannels.Data[i].Type == AIn_AD7609 &&
                    gpBoardConfig->AInChannels.Data[i].DaqifiAdcChannelId == channelId) {

                    sample.Timestamp = samples.Data[s].Timestamp;
                    sample.Channel = channelId;
                    sample.Value = samples.Data[s].Value;
                    BoardData_Set(BOARDDATA_AIN_LATEST, i, &sample);
                    break;
                }
            }
        }
    }
    /* #1443: this conversion is done (read or not), so ADC_Tasks may start
     * the next idle one. Sole writer of gAd7609ConvDoneSeq. */
    gAd7609ConvDoneSeq++;
}

// ADC EOS deferred task: reads monitoring channels, plus T1 user channels
// when NOT streaming.
//
// #292 moved T1 (dedicated) result reads here from ADC_DATA3_Handler,
// eliminating ~5μs ISR entry/exit overhead per streaming tick — but tied
// T1 freshness to the end-of-scan interrupt, which only fires on FULL-scan
// completion and stops firing entirely when the scan is retriggered while
// in progress (#539, out-of-spec per FRM DS60001344E §22.3.2).  #541 D-A
// therefore moved STREAMING T1 reads into the deferred streaming task
// (direct ADCDATAx read gated on per-input ARDY — fresh per tick, no EOS
// dependency).  This task keeps the IDLE T1 reads so MEAS:VOLT:DC? and the
// LATEST cache stay live between sessions.  T2 (shared) user channels stay
// on their priority-1 ADC_DATAx ISRs — adding them here would double-write
// AInLatest and regress T2 ceilings (confirmed empirically, #292).
// Monitoring gating: when streaming with OBDiag=0, MODULE7 monitoring
// results are stale — skip those reads so gLastDiagScanTick goes stale for
// SYST:INFo? reporting.
void MC12bADC_EosInterruptTask(void) {
    const TickType_t xBlockTime = portMAX_DELAY;

    while (1) {
        // pdTRUE clears all pending notifications and returns the count.
        // If count > 1, intermediate EOS interrupts fired while we were
        // busy — those ADC result registers were overwritten before we
        // could read them. Count these as result overruns (#295).
        uint32_t notifCount = ulTaskNotifyTake(pdTRUE, xBlockTime);
        DioProbe_Toggle(5);  /* probe 5: EOS task wake rate */
        if (notifCount > 1) {
            // #525 ROOT CAUSE: do NOT call LOG_E_SESSION / LogMessage / vsnprintf
            // here. This is a pri-9 deferred-interrupt task with a small stack;
            // vsnprintf's float-printf frame needs far more stack than this task
            // has and OVERFLOWED into the adjacent heap TCB (the encoder's),
            // NULLing its ready-list link → vTaskSwitchContext TLBL → CDC-dead
            // wedge under USB host-stall (stochastic, one-shot LOG gated; caught
            // by a vTaskSwitchContext integrity trap = "MC12bADC EOS", 2026-06-18).
            // The overrun is still COUNTED here (eosOverruns, queryable via
            // SYST:STR:STATS?); the per-occurrence log is intentionally dropped on
            // this tiny-stack path rather than risk the stack frame.
            Streaming_IncrEosOverruns(notifCount - 1);
        }

        DioProbe_PulseStart(6);  /* probe 6: result read loop duration */
        AInSample sample;
        int i = 0;
        uint32_t adcval;
        bool anyMonitorRead = false;
        uint32_t *valueTMR = (uint32_t*) BoardData_Get(BOARDDATA_STREAMING_TIMESTAMP, 0);
        uint32_t timestamp = (valueTMR != NULL) ? *valueTMR : 0;

        bool streamingActive = gpBoardRuntimeConfig->StreamingConfig.Running;
        bool diagScanning = !streamingActive ||
                            gpBoardRuntimeConfig->StreamingConfig.OnboardDiagEnabled;

        for (i = 0; i < gpBoardConfig->AInChannels.Size; i++) {
            const AInChannel* cfg = &gpBoardConfig->AInChannels.Data[i];
            if (cfg->Type != AIn_MC12bADC) continue;
            if (gpBoardRuntimeConfig->AInChannels.Data[i].IsEnabled != 1) continue;

            bool isMonitoring = (cfg->Config.MC12b.IsPublic != 1);
            bool isType1User = (!isMonitoring && cfg->Config.MC12b.ChannelType == 1);

            if (isMonitoring && !diagScanning) continue;
            if (!isMonitoring && !isType1User) continue; // T2 user → pri-1 ISRs
            if (!isMonitoring && ADC_HealthScanHeld()) continue;   // #1485
            // #541 D-A/D-E: while streaming, T1 user results are read
            // directly by the deferred streaming task via per-input ARDY.
            // Reading them here too would clear ARDY before that task gets
            // to it (ADCDATAx read clears the flag) — idle-only.
            if (isType1User && streamingActive) continue;

            if (!MC12b_ReadResult(cfg->Config.MC12b.ChannelId, &adcval)) continue;

            sample.Timestamp = timestamp;
            sample.Channel = cfg->DaqifiAdcChannelId;
            sample.Value = adcval;
            BoardData_Set(BOARDDATA_AIN_LATEST, i, &sample);

            if (isMonitoring) anyMonitorRead = true;
        }

        if (anyMonitorRead) {
            gLastDiagScanTick = xTaskGetTickCount();
        }
        /* #1443: the results of this scan have been read, so ADC_Tasks may
         * start the next idle one. Sole writer of gMc12bConvDoneSeq; one
         * integer increment, nothing else, on this small stack (#525). */
        gMc12bConvDoneSeq++;
        DioProbe_PulseEnd(6);
    }
}

// Legacy wrapper for backward compatibility
void ADC_EosInterruptTask(void) {
    MC12bADC_EosInterruptTask();
}

void ADC_Init(
        const tBoardConfig * pBoardConfigADCInit,
        const tBoardRuntimeConfig* pBoardRuntimeConfigADCInit,
        const tBoardData* pBoardDataADCInit) {
    gpBoardConfig = (tBoardConfig *) pBoardConfigADCInit;
    gpBoardRuntimeConfig =
            (tBoardRuntimeConfig *) pBoardRuntimeConfigADCInit;
    gpBoardData = (tBoardData *) pBoardDataADCInit;
    /* #1443: before the EOS task exists, so no writer races these. */
    gMc12bConvDoneSeq = 0;
    gAd7609ConvDoneSeq = 0;
    gIdleRearmTimeouts = 0;
    gIdleDrainTimeouts = 0;
    gIdleNoCfgLogged = false;
    for (size_t m = 0; m < MAX_AIN_MOD; m++) {
        gIdleTrigSeq[m] = 0;
        gIdleTrigTick[m] = 0;
        gIdlePending[m] = false;
    }
    BaseType_t result = xTaskCreate((TaskFunction_t) MC12bADC_EosInterruptTask,
            "MC12bADC EOS",
            256, NULL, 9, &gADCInterruptHandle);  // Profiled: 80 words peak. 3x margin.
            // #525: was 160 (#230 cut from 2048). The notifCount>1 path used to
            // call LOG_E_SESSION→vsnprintf here, which needs >>160 words and
            // overflowed into the adjacent heap encoder TCB → scheduler TLBL →
            // CDC-dead wedge. That call is removed (overrun stays counted in
            // stats); 256 keeps margin against any future LOG creep on this path.
    if (result != pdPASS) {
        LOG_E("FATAL: Failed to create MC12bADC_EosInterruptTask\r\n");
    }

    // Register ADC EOS interrupt callback using Harmony's callback mechanism
    ADCHS_EOSCallbackRegister(ADC_EOSInterruptCB, 0);

    // #670: park the digital-comparator threshold units (interrupts off, priority
    // set). No thresholds are armed until CONF:ADC:THREshold configures one.
    AdcThreshold_Initialize();

    // Note: AD7609 initialization happens later when 10V rail is powered up
}

bool ADC_WriteChannelStateAll(void) {
    // Pass global config pointers directly to per-ADC writers (#353). Earlier
    // code stack-allocated AInArray + AInRuntimeArray (~5 KB) and memcpy'd
    // the globals into them before calling. The callers never filtered by
    // module — they just scanned the full list and skipped entries by Type —
    // so the copy was pure overhead. On the WDRV_WINC_Tasks stack (4 KB)
    // this overran and triggered vApplicationStackOverflowHook (#347 v2).
    size_t i;
    bool result = true;
    const AInArray* pChannels = &gpBoardConfig->AInChannels;
    AInRuntimeArray* pRuntime = &gpBoardRuntimeConfig->AInChannels;

    // MC12b_WriteStateAll / AD7609_WriteStateAll iterate pChannels->Size and
    // index pRuntime->Data[i] in lock-step. Sizes should match by
    // construction; bail out with a log if they don't rather than risk a
    // mis-indexed runtime access.
    if (pChannels->Size != pRuntime->Size) {
        LOG_E("ADC_WriteChannelStateAll: channel size mismatch cfg=%u rt=%u",
              (unsigned)pChannels->Size, (unsigned)pRuntime->Size);
        return false;
    }

    // Post-#353 the writers scan the global channel list and filter by Type
    // themselves, so each needs to run at most once regardless of how many
    // AInModule entries declare that Type. Detect which types are present,
    // then invoke each writer exactly once.
    bool hasMc12b = false;
    bool hasAd7609 = false;
    for (i = 0; i < gpBoardConfig->AInModules.Size; ++i) {
        switch (gpBoardConfig->AInModules.Data[i].Type) {
            case AIn_MC12bADC: hasMc12b = true; break;
            case AIn_AD7609:   hasAd7609 = true; break;
            default: break;
        }
    }

    if (hasMc12b) {
        result &= MC12b_WriteStateAll(pChannels, pRuntime);
    }
    if (hasAd7609) {
        // AD7609_WriteStateAll short-circuits to false + LOG_E when the chip
        // isn't initialized (pModuleConfigAD7609 == NULL), which happens
        // whenever the board hasn't been powered up yet. Without this gate,
        // any ENAble:VOLTage:DC call on an NQ3 booted unpowered would fail
        // — even for MC12b-only enables — because AD7609's false would
        // propagate up. Skip the call here when unpowered; the runtime
        // config still holds the desired state, and AD7609_InitHardware
        // will honor it once power comes on.
        POWER_STATE powerState = gpBoardData->PowerData.powerState;
        bool isPowered = (powerState == POWERED_UP ||
                          powerState == POWERED_UP_EXT_DOWN);
        if (isPowered) {
            result &= AD7609_WriteStateAll();
        }
    }

    return result;
}

// Generic ADC trigger dispatcher - delegates to specific ADC drivers
bool ADC_TriggerConversion_Generic(const AInModule* module, MC12b_adcType_t adcChannelType) {
    AInTaskState_t state;
    uint8_t moduleId = ADC_FindModuleIndex(module);
    POWER_STATE powerState = gpBoardData->PowerData.powerState;
    const AInModuleRuntimeConfig* moduleRuntime =
            &gpBoardRuntimeConfig->AInModules.Data[moduleId];

    bool isPowered = (powerState == POWERED_UP ||                    
                 powerState == POWERED_UP_EXT_DOWN);
    bool isEnabled = isPowered && moduleRuntime->IsEnabled;
    bool result = false;

    if (!isEnabled) {
        return false;
    }

    state = AINTASK_CONVSTART;
    BoardData_Set(
            BOARDDATA_AIN_MODULE,
            moduleId,
            &state);

    switch (module->Type) {
        case AIn_MC12bADC:
            result &= MC12b_TriggerConversion(&gpBoardRuntimeConfig->AInChannels, &gpBoardConfig->AInChannels, adcChannelType);
            break;
        case AIn_AD7609:
            result &= AD7609_TriggerConversion(&module->Config.AD7609);
            break;
        default:
            // Not implemented yet
            break;
    }

    state = AINTASK_BUSY;
    BoardData_Set(
            BOARDDATA_AIN_MODULE,
            moduleId,
            &state);

    return result;
}

// Legacy wrapper for backward compatibility
bool ADC_TriggerConversion(const AInModule* module, MC12b_adcType_t adcChannelType) {
    return ADC_TriggerConversion_Generic(module, adcChannelType);
}

// Specific trigger functions for clarity
bool MC12bADC_TriggerConversion_Deferred(const AInModule* module) {
    return ADC_TriggerConversion_Generic(module, MC12B_ADC_TYPE_ALL);
}

bool AD7609_TriggerConversion_Deferred(const AInModule* module) {
    return ADC_TriggerConversion_Generic(module, MC12B_ADC_TYPE_ALL); // adcChannelType not used for AD7609
}

const AInModule* ADC_FindModule(AInType moduleType) {
    size_t moduleIndex = 0;

    for (moduleIndex = 0;
            moduleIndex < gpBoardConfig->AInModules.Size;
            ++moduleIndex) {
        const AInModule* module =
                &gpBoardConfig->AInModules.Data[moduleIndex];
        if (module->Type == moduleType) {
            return module;
        }
    }

    return NULL;
}

void ADC_Tasks(void) {
    // Uses global config pointers directly (#353). See ADC_WriteChannelStateAll
    // for rationale — eliminates ~5 KB of stack use per call.
    size_t moduleIndex;
    POWER_STATE powerState = gpBoardData->PowerData.powerState;
    bool isPowered = (powerState == POWERED_UP ||
             powerState == POWERED_UP_EXT_DOWN);
    const AInArray* pChannels = &gpBoardConfig->AInChannels;
    AInRuntimeArray* pRuntime = &gpBoardRuntimeConfig->AInChannels;

    // MC12b_WriteStateAll below indexes pRuntime->Data[i] for i < pChannels->Size.
    // Catch any mismatch here rather than in the writer, same as
    // ADC_WriteChannelStateAll's guard.
    if (pChannels->Size != pRuntime->Size) {
        LOG_E("ADC_Tasks: channel size mismatch cfg=%u rt=%u",
              (unsigned)pChannels->Size, (unsigned)pRuntime->Size);
        return;
    }

    // Use min(config, runtime, state) so a size mismatch across any of the
    // three parallel arrays (their compile-time MAX_AIN_MOD vs
    // MAX_AIN_RUNTIME_MOD vs the AInState array differ) can't produce an
    // out-of-bounds access. On current NQ1/NQ3 all three .Size fields
    // agree; this is defensive.
    size_t moduleCount = gpBoardRuntimeConfig->AInModules.Size;
    if (gpBoardConfig->AInModules.Size < moduleCount) {
        moduleCount = gpBoardConfig->AInModules.Size;
    }
    if (gpBoardData->AInState.Size < moduleCount) {
        moduleCount = gpBoardData->AInState.Size;
    }

    for (moduleIndex = 0; moduleIndex < moduleCount; ++moduleIndex) {
        AInModule* module = &gpBoardConfig->AInModules.Data[moduleIndex];
        const AInModuleRuntimeConfig* moduleRuntime =
                &gpBoardRuntimeConfig->AInModules.Data[moduleIndex];

        // Outer gate: only mark DISABLED when the user has actually disabled
        // the module (IsEnabled=false). Don't confuse "unpowered right now"
        // with "disabled" — an AD7609 with IsEnabled=true but no 10 V rail
        // should stay in AINTASK_INITIALIZING so it initializes when power
        // returns. canInit below handles the real power-gate for init.
        if (!moduleRuntime->IsEnabled) {
            gpBoardData->AInState.Data[moduleIndex].AInTaskState =
                    AINTASK_DISABLED;
            continue;
        }
        // AD7609 without power can't do anything meaningful this tick; skip
        // the init/trigger machinery but leave state untouched so it resumes
        // as soon as power returns.
        if (module->Type == AIn_AD7609 && !isPowered) {
            continue;
        }

        if (gpBoardData->AInState.Data[moduleIndex].AInTaskState ==
                AINTASK_INITIALIZING) {
            // MC12bADC can init anytime, AD7609 requires isPowered (needs 10V rail)
            bool canInit = (module->Type == AIn_MC12bADC) || (module->Type == AIn_AD7609 && isPowered);
            bool initialized = false;

            if (canInit) {
                if (ADC_InitHardware(module)) {
                    if (module->Type == AIn_MC12bADC) {
                        MC12b_WriteStateAll(pChannels, pRuntime);
                    }
                    ADC_WriteModuleState(moduleIndex, powerState);
                    gpBoardData->AInState.Data[moduleIndex].AInTaskState =
                            AINTASK_IDLE;
                    initialized = true;
                }
            }

            if (!initialized) {
                SYS_DEBUG_PRINT(
                        SYS_ERROR_FATAL,
                        "\nCannot Initialize ADC index=%d type=%d.\n",
                        moduleIndex,
                        module->Type);
            }
        }
    }
    if (!gpBoardRuntimeConfig->StreamingConfig.IsEnabled) {
        for (size_t i = 0; i < moduleCount; i++) {
            const AInModule* m = &gpBoardConfig->AInModules.Data[i];
            const AInModuleRuntimeConfig* mr =
                    &gpBoardRuntimeConfig->AInModules.Data[i];

            // Mirror the outer gate plus runtime IsEnabled.
            bool enabled = ((m->Type == AIn_MC12bADC) ||
                            (m->Type == AIn_AD7609 && isPowered)) &&
                           mr->IsEnabled;
            if (!enabled) {
                continue;
            }

            // Only trigger on a module whose init completed and whose last
            // conversion is done (#354's gate). #1443: before #1443 nothing
            // moved a module from BUSY back to IDLE, so this fired once per
            // power-up; AdcIdle_Decide now re-arms an in-flight module once
            // its conversion completed (or the bounded fallback expires).
            // INITIALIZING / DISABLED are still never triggered here.
            //
            // ADMISSION IS ATOMIC (fw#1444 audit r1). This task runs at
            // priority 1, so a SCPI task can preempt it anywhere. The session
            // check, the decision, the trigger and the bookkeeping therefore
            // share ONE critical section: a START either finds our conversion
            // already in flight and drains it (ADC_DrainIdle, before it
            // touches the cache), or we see IsEnabled and do nothing. Inside:
            // field reads, the pure decision, SFR/GPIO writes -- no LOG,
            // printf, FP or blocking call.
            const uint32_t timeoutTicks =
                    (uint32_t)pdMS_TO_TICKS(ADC_IDLE_REARM_TIMEOUT_MS);
            bool noCfg = false;
            taskENTER_CRITICAL();
            // The tick is read INSIDE the section (fw#1444 audit r2): read
            // before it, a preemption longer than the bound would stamp a
            // fresh trigger with a stale tick, and the next pass would take
            // the fallback and retrigger a scan still in progress (FRM
            // DS60001344 sec. 22.3.2). A plain load here: this port's tick is
            // 32-bit with portTICK_TYPE_IS_ATOMIC 1 (portmacro.h), so
            // xTaskGetTickCount takes no critical section of its own.
            uint32_t now = (uint32_t)xTaskGetTickCount();
            bool sessionActive =
                    gpBoardRuntimeConfig->StreamingConfig.IsEnabled ||
                    gpBoardRuntimeConfig->StreamingConfig.Running;
            AInTaskState_t st = gpBoardData->AInState.Data[i].AInTaskState;
            AdcIdleKind kind =
                    (st == AINTASK_IDLE) ? ADC_IDLE_KIND_IDLE :
                    (st == AINTASK_CONVSTART || st == AINTASK_BUSY) ?
                            ADC_IDLE_KIND_IN_FLIGHT : ADC_IDLE_KIND_OTHER;
            // Read BEFORE the trigger (lost-wakeup ordering, AdcIdleRearm.h).
            uint32_t doneSeq = (m->Type == AIn_AD7609) ?
                    gAd7609ConvDoneSeq : gMc12bConvDoneSeq;
            AdcIdleDecision d = AdcIdle_Decide(kind, sessionActive,
                    doneSeq, gIdleTrigSeq[i], now, gIdleTrigTick[i],
                    timeoutTicks);
            if (d != ADC_IDLE_HOLD) {
                bool fired = ADC_IdleTriggerLocked(m, isPowered, &noCfg);
                // Not started (unpowered, AD7609 busy or uninitialised): stay
                // IDLE so
                // the next pass retries, instead of waiting out the bound.
                gpBoardData->AInState.Data[i].AInTaskState =
                        fired ? AINTASK_BUSY : AINTASK_IDLE;
                gIdleTrigSeq[i] = doneSeq;
                gIdleTrigTick[i] = now;
                gIdlePending[i] = fired;
            }
            taskEXIT_CRITICAL();

            if (d == ADC_IDLE_TRIGGER_AFTER_TIMEOUT) {
                gIdleRearmTimeouts++;
                // LOG_E_ONCE takes no arguments (its ISR branch passes fmt
                // alone); "50 ms" is ADC_IDLE_REARM_TIMEOUT_MS.
                LOG_E_ONCE(LOG_ONCE_ADC_IDLE_REARM_TIMEOUT,
                        "ADC: idle conversion not done in 50 ms; re-armed anyway (#1443)");
            }
            // Latched: with continuous re-arm this would otherwise log on
            // every ~1 ms pass. gIdleNoCfgLogged: single writer, this task.
            if (noCfg && !gIdleNoCfgLogged) {
                gIdleNoCfgLogged = true;
                LOG_E("ADC: idle trigger skipped - AD7609 not initialised (#1443)");
            }
        }
    }
}

/* #1443: a session boundary waits here until no idle conversion of ours is
 * in flight. Called by Streaming_Start (IsEnabled already true, so ADC_Tasks
 * admits nothing new) BEFORE it invalidates the LATEST cache and resets the
 * priming sequence, and by Streaming_Stop (timer already stopped) BEFORE it
 * clears Running. Task context only; never inside a critical section.
 *   1. MC12b: the FRM online-update wait (MC12b_DrainConversions,
 *      MC12B_UPDRDY_SPIN_BOUND, the bound MC12b_ApplyScanList already used):
 *      no scan of any kind -- idle or the session's last -- is converting.
 *   2. Each module whose last idle trigger started a conversion: wait for its
 *      completion sequence to move, i.e. for the EOS task / AD7609 handler to
 *      have stored the result, polling with vTaskDelay(1) -- not a spin: the
 *      AD7609 handler takes an SPI mutex, and a spinning waiter above it
 *      could starve the holder. Bound ADC_IDLE_REARM_TIMEOUT_MS, the same
 *      "no completion means lost" bound the idle re-arm uses.
 * Returns false if either wait expired. The boundary then PROCEEDS (it must
 * not leave IsEnabled/Running half-set); the caller logs, outside any critical
 * section. gIdleDrainTimeouts counts it. Blocking here has precedent:
 * Streaming_Stop already polls with vTaskDelay(1) for encoder quiescence
 * (#1390), bounded the same way. */
bool ADC_DrainIdle(void) {
    bool ok = MC12b_DrainConversions();
    const uint32_t boundTicks =
            (uint32_t)pdMS_TO_TICKS(ADC_IDLE_REARM_TIMEOUT_MS);
    size_t n = gpBoardConfig->AInModules.Size;
    if (n > MAX_AIN_MOD) {
        n = MAX_AIN_MOD;
    }
    for (size_t i = 0; i < n; i++) {
        bool isAd7609 = (gpBoardConfig->AInModules.Data[i].Type == AIn_AD7609);
        uint32_t waited = 0;
        bool expired = false;
        for (;;) {
            // The pair is written together inside ADC_Tasks' admission
            // critical section; read it the same way so it is never torn.
            taskENTER_CRITICAL();
            bool pending = gIdlePending[i];
            uint32_t trigSeq = gIdleTrigSeq[i];
            taskEXIT_CRITICAL();
            uint32_t doneSeq = isAd7609 ? gAd7609ConvDoneSeq : gMc12bConvDoneSeq;
            AdcDrainStep s = AdcIdle_DrainStep(pending, doneSeq, trigSeq,
                                               waited, boundTicks);
            if (s == ADC_DRAIN_EXPIRED) {
                expired = true;
                ok = false;
            }
            if (s != ADC_DRAIN_WAIT) {
                break;
            }
            vTaskDelay(1);
            waited++;
        }
        // Hand the module back FRESH: nothing of ours is pending, and an
        // in-flight state left by this boundary's predecessor (an idle
        // trigger, or the session's own triggers) is not ours to wait out,
        // so the first idle pass after the session triggers at once instead
        // of taking the 50 ms fallback. Safe for AD7609 even if a session
        // conversion is still converting: the idle trigger reads BSY first.
        // The SCPI transports are not serialized (SCPIInterface.c, #852), so
        // two boundaries can drain at once: the counter's ++ is a
        // read-modify-write and shares this section.
        taskENTER_CRITICAL();
        if (expired) {
            gIdleDrainTimeouts++;
        }
        gIdlePending[i] = false;
        AInTaskState_t st = gpBoardData->AInState.Data[i].AInTaskState;
        if (st == AINTASK_CONVSTART || st == AINTASK_BUSY) {
            gpBoardData->AInState.Data[i].AInTaskState = AINTASK_IDLE;
        }
        taskEXIT_CRITICAL();
    }
    return ok;
}

size_t ADC_FindChannelIndex(uint8_t channelId) {
    size_t i = 0;
    for (i = 0; i < gpBoardConfig->AInChannels.Size; ++i) {
        if (gpBoardConfig->AInChannels.Data[i].DaqifiAdcChannelId == channelId) {
            return i;
        }
    }
    return (size_t) - 1;
}

double ADC_ConvertToVoltageByIndex(size_t channelIndex, uint32_t rawValue) {
    if (channelIndex >= gpBoardConfig->AInChannels.Size) {
        return 0.0;
    }

    const AInChannel* channelConfig =
            &gpBoardConfig->AInChannels.Data[channelIndex];
    const AInRuntimeConfig* pRuntimeConfig =
            &gpBoardRuntimeConfig->AInChannels.Data[channelIndex];

    switch (channelConfig->Type) {
        case AIn_MC12bADC:
            return MC12b_ConvertToVoltage(
                    &channelConfig->Config.MC12b,
                    pRuntimeConfig,
                    rawValue);
        case AIn_AD7609:
            return AD7609_ConvertToVoltage(pRuntimeConfig, rawValue);
        default:
            return 0.0;
    }
}

double ADC_ConvertToVoltage(const AInSample* sample) {
    size_t channelIndex = ADC_FindChannelIndex(sample->Channel);
    // ADC_ConvertToVoltageByIndex re-checks this identical bound (#64 audit) --
    // no behavior change, one fewer redundant comparison per sample.
    return ADC_ConvertToVoltageByIndex(channelIndex, sample->Value);
}

static uint8_t ADC_FindModuleIndex(const AInModule* pModule) {
    size_t moduleIndex = 0;
    for (moduleIndex = 0;
            moduleIndex < gpBoardConfig->AInModules.Size;
            ++moduleIndex) {
        if (pModule == &gpBoardConfig->AInModules.Data[moduleIndex]) {
            return moduleIndex;
        }
    }

    return (uint8_t) - 1;
}


bool ADC_ReadADCSampleFromISR(uint32_t value, uint8_t bufferIndex) {

    AInSample sample;
    bool status = false;
    int i = 0;
    if (ADC_HealthScanHeld()) {
        return false;          /* #1485: see gHealthScanHold */
    }
    sample.Value = value;
    uint32_t *valueTMR = (uint32_t*) BoardData_Get(BOARDDATA_STREAMING_TIMESTAMP, 0);
    for (i = 0; i < gpBoardConfig->AInChannels.Size; i++) {
        /* #139: gate Config.MC12b access on Type so AD7609 channels
         * (NQ3) don't read garbage from the wrong union member.  NQ1/NQ2
         * only have MC12b channels so this branch always passed before;
         * NQ3 needs the explicit type check. */
        if (gpBoardConfig->AInChannels.Data[i].Type == AIn_MC12bADC
                && gpBoardConfig->AInChannels.Data[i].Config.MC12b.ChannelId == bufferIndex
                && gpBoardRuntimeConfig->AInChannels.Data[i].IsEnabled == 1) {

            sample.Timestamp = *valueTMR;
            sample.Channel =gpBoardConfig->AInChannels.Data[i].DaqifiAdcChannelId ;
            BoardData_Set(
                    BOARDDATA_AIN_LATEST,
                    i,
                    &sample);

            status = true;
            break;

        }
    }
    
    return status;
}

bool ADC_WriteModuleState(size_t moduleId, POWER_STATE powerState) {
    const AInModule* currentModule =
            &gpBoardConfig->AInModules.Data[moduleId];
    bool result = true;

    switch (currentModule->Type) {
        case AIn_MC12bADC:
            result &= MC12b_WriteModuleState();
            break;
        case AIn_AD7609:
            result &= AD7609_WriteModuleState(powerState == POWERED_UP || powerState == POWERED_UP_EXT_DOWN);
            break;
        default:
            // Not implemented yet
            break;
    }
    return result;
}

static bool ADC_InitHardware(AInModule* pBoardAInModule) {
    bool result = false;

    switch (pBoardAInModule->Type) {
        case AIn_MC12bADC: {
            // Use the module's position in AInModules, NOT its enum Type, to
            // index AInModulesRuntimeConfig. Type-as-index happens to work when
            // board config order matches enum order but is a latent bug.
            uint8_t moduleIndex = ADC_FindModuleIndex(pBoardAInModule);
            if (moduleIndex == (uint8_t)-1) {
                LOG_E("ADC_InitHardware: MC12b module not found in config");
                break;
            }
            if (moduleIndex >= gpBoardRuntimeConfig->AInModules.Size) {
                LOG_E("ADC_InitHardware: MC12b runtime index OOB idx=%u size=%u",
                      (unsigned)moduleIndex,
                      (unsigned)gpBoardRuntimeConfig->AInModules.Size);
                break;
            }
            result = MC12b_InitHardware(
                    &pBoardAInModule->Config.MC12b,
                    &gpBoardRuntimeConfig->AInModules.Data[moduleIndex]);
            break;
        }
        case AIn_AD7609:
            result = AD7609_InitHardware(&pBoardAInModule->Config.AD7609);
            break;
        default:
            break;
    }

    return result;
}

void ADC_EOSInterruptCB(uintptr_t context) {
    (void)context; // Unused
    DioProbe_Toggle(1);  /* probe 1: EOS ISR entry rate */

    // #557: mark the shared scan as completed this interval. The streaming
    // timer ISR checks this at the next scan trigger; if it's still clear, the
    // scan didn't complete (scan-busy) and that tick is counted as a drop.
    Streaming_NoteEosFired();

    // Guard against NULL task handle (if task creation failed during init)
    if (gADCInterruptHandle != NULL) {
        BaseType_t xHigherPriorityTaskWoken = pdFALSE;
        vTaskNotifyGiveFromISR(gADCInterruptHandle, &xHigherPriorityTaskWoken);
        portEND_SWITCHING_ISR(xHigherPriorityTaskWoken);
    }
    // If task creation failed, interrupt still clears but no notification sent
}

bool ADC_IsHealthScanHeld(void) {
    return ADC_HealthScanHeld();
}

void ADC_ReleaseHealthScanHold(void) {
    gHealthScanHold = false;
}

bool ADC_StandbyMonitorScan(uint32_t timeoutMs) {
    /* Completion is the EOS task's sequence moving, not the diag tick: the
     * sequence advances on every stored scan, so a scan that stored no
     * monitor (none enabled) still ends the wait, and is then reported as a
     * failure by the tick comparison below. */
    /* Never while a stream is enabled: its user results must be stored, and
     * the hold below would discard them. The caller already requires STANDBY
     * with no power change pending, where no stream runs; this keeps that
     * true by construction rather than by the caller's ordering. */
    if (Streaming_IsActiveOnNonWifiInterface() ||
        Streaming_IsActiveOnWifiInterface()) {
        return false;
    }
    const uint32_t seqBefore = gMc12bConvDoneSeq;
    const uint32_t tickBefore = gLastDiagScanTick;
    /* Critical section, as for the idle trigger: GSWTRG is set by a
     * read-modify-write of ADCCON3, which also holds the module enables that
     * CONF:ADC:CHANnel writes. A SCPI task of equal priority running between
     * the read and the write would have its enable undone. */
    taskENTER_CRITICAL();
    gHealthScanHold = true;
    (void)MC12b_TriggerConversion(&gpBoardRuntimeConfig->AInChannels,
            &gpBoardConfig->AInChannels, MC12B_ADC_TYPE_SHARED);
    taskEXIT_CRITICAL();
    const TickType_t t0 = xTaskGetTickCount();
    while (gMc12bConvDoneSeq == seqBefore) {
        if ((xTaskGetTickCount() - t0) > pdMS_TO_TICKS(timeoutMs)) {
            return false;      /* hold KEPT: see gHealthScanHold */
        }
        vTaskDelay(1);
    }
    gHealthScanHold = false;   /* the EOS task stored this scan's results */
    return gLastDiagScanTick != tickBefore;
}

uint32_t ADC_GetLastDiagScanTick(void) {
    return gLastDiagScanTick;   // 32-bit read is atomic on PIC32MZ
}

