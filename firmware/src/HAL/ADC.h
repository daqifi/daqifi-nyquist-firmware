/*! @file ADC.h 
 * 
 * This file implements the interface to functions to manage the module ADC. 
 */

#pragma once

#include "state/board/BoardConfig.h"
#include "state/runtime/BoardRuntimeConfig.h"
#include "state/data/BoardData.h"
#include "ADC/MC12bADC.h"
#ifdef	__cplusplus
extern "C" {
#endif

/*! This function is used for initializing ADC firmware layer, setting the 
 * board config and board runtime config data structure pointers.
 * @param[in] pInitBoardConfig Pointer to the BoardConfig data structure
 * which will be used the next times any function of ADC layer is called.
 * @param[in] pInitBoardRuntimeConfig Pointer to the BoardRuntimeConfig
 * data structure which will be used the next times any function of ADC
 * layer is called.
 * @param[in] pInitBoardData Pointer to the BoardData data structure, which
 * will be used when needed the next times any function of ADC layer is
 * called */
void ADC_Init(                                                              
                    const tBoardConfig * pBoardConfigADCInit,               
                    const tBoardRuntimeConfig* pBoardRuntimeConfigADCInit,  
                    const tBoardData* pBoardDataADCInit);

 
/*! Sets the state for all ADC channels
 */
bool ADC_WriteChannelStateAll( void );

/*! Triggers a conversion for the specified module
 * @param[in] module Hardware information for the module to trigger
 * return true on success, false otherwise
 */
bool ADC_TriggerConversion(const AInModule* module,MC12b_adcType_t adcChannelType);
    
/*! Locates the first module of the given type
 * @param moduleType The module to locate
 * @return A const pointer to a module
 */
const AInModule* ADC_FindModule( AInType moduleType);
    
/*! Interrupt callback when an ADC conversion has completed
 * the function must check which conversion has completed.
 * @param[in] moduleID Module number for which an ADC conversion
 *                     has been completed.
 */
void ADC_ConversionComplete(const AInModule* module);
    
/*! Performs periodic tasks for ADC
 */
void ADC_Tasks( void );
    
/*! Locates an index for the given channel id
 * @param[in] channelId The Channel id to search for
 * @return The index of the channel
 */
size_t ADC_FindChannelIndex(uint8_t channelId);
    
/*! Converts the given sample to a voltage
 * NOTE: This is NOT safe to call in an ISR
 * @param sample The sample to convert
 * @return The converted voltage
 */
double ADC_ConvertToVoltage(const AInSample* sample);

/*! Converts a raw ADC value to voltage using the board config index directly.
 * Skips the O(N) channel-ID-to-index linear search that ADC_ConvertToVoltage
 * performs internally — use this in streaming hot paths where the board config
 * index is already known (e.g., from AInChannelMapping.configIndices[]).
 * @param channelIndex Board config array index (NOT the DaqifiAdcChannelId)
 * @param rawValue     Raw ADC code
 * @return The converted voltage, or 0.0 if channelIndex is out of range
 */
double ADC_ConvertToVoltageByIndex(size_t channelIndex, uint32_t rawValue);

bool ADC_ReadADCSampleFromISR(uint32_t value,uint8_t bufferIndex);

/*! Function to be called from the ISR for deferring the ADC interrupt */
void ADC_EOSInterruptCB(uintptr_t context);

/*! Returns the FreeRTOS tick count of the last successful monitoring channel
 *  read by the EOS deferred task.  Returns 0 if no monitoring data has been
 *  read yet.  Use with xTaskGetTickCount() to compute stale age. */
uint32_t ADC_GetLastDiagScanTick(void);

/*!
 * #1485: one scan of the shared-core inputs for the power task's standby
 * health read, then wait (at most timeoutMs) for the end-of-scan task to
 * store it. Power task only, in STANDBY with no power change pending, with
 * the ADC reference already settled. Refuses (returns false, no trigger) while
 * any stream is enabled. The idle scan does not run in standby (measured:
 * DIAG:ADC? AGE climbs there on main), so the scan does not collide with one.
 * While it is in flight a hold (ADC_IsHealthScanHeld) keeps user-channel
 * results out of both result paths and threshold events from acting, so only
 * the monitoring channels change. Returns true when a monitor result was
 * stored, i.e. ADC_GetLastDiagScanTick() moved.
 */
bool ADC_StandbyMonitorScan(uint32_t timeoutMs);

/*!
 * #1485: true while a standby health scan is in flight (or timed out and has
 * not been released). ISR-safe. A consumer of conversion EVENTS (the threshold
 * comparators) uses this so a health scan never acts on user state. It is NOT
 * "in standby": a stream still draining after STANDBY is published is real
 * data and must not be gated.
 */
bool ADC_IsHealthScanHeld(void);

/*!
 * #1485: release a hold left by a timed-out health scan. Power task only,
 * called from Power_Up() before any stream can start.
 */
void ADC_ReleaseHealthScanHold(void);

/* #1443: wait (bounded) until no idle conversion is in flight; Streaming_Start
 * calls it before invalidating LATEST, Streaming_Stop before clearing Running.
 * False if a wait expired (the caller logs and proceeds). Task context only. */
bool ADC_DrainIdle(void);

/*!
 * Handles AD7609 data acquisition from deferred interrupt task
 * Called when BSY pin interrupt signals conversion complete
 */
void ADC_HandleAD7609Interrupt(void);

#ifdef	__cplusplus
}
#endif


