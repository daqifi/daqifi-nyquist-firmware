/*! @file AD7609.h 
 * 
 * This file implements the functions to manage the ADC module
 */

#pragma once

#include "state/board/AInConfig.h"
#include "state/runtime/AInRuntimeConfig.h"
#include "state/data/AInSample.h"
#include "AD7609Scale.h"


#ifdef	__cplusplus
extern "C" {
#endif

// AD7609 Hardware Constants
#define AD7609_NUM_CHANNELS      8       // 8 simultaneous sampling input channels (0-7)
#define AD7609_BITS_PER_CHANNEL  18      // 18-bit resolution per channel
#define AD7609_TOTAL_BITS        144     // Total bitstream: 8 × 18 = 144 bits
#define AD7609_BUFFER_BYTES      18      // 144 bits = 18 bytes

// AD7609_MAX_VALUE / AD7609_SIGN_BIT / AD7609_SIGN_EXTEND, and the pure
// code -> volts arithmetic that uses them, live in AD7609Scale.h (included
// above) so they can be host-tested without this header's Harmony
// dependencies. Consumers of AD7609.h see them exactly as before.

/*!
 * Performs board initialization
 * @param[in] pBoardConfigInit The module configuration
 */
bool AD7609_InitHardware(const AD7609ModuleConfig* pBoardConfigInit);

/*!
 * Updates the module state based on the provided config
 * param[in] isPowered      Indicate if the module is powered 
 */
bool AD7609_WriteModuleState(bool isPowered); 

/**
 * Updates the state for a single ADC channel
 */
bool AD7609_WriteStateSingle(                                               \
        AInModuleRuntimeConfig* moduleRuntimeConfig,
        const AD7609ChannelConfig* channelConfig,
        AInRuntimeConfig* channelRuntimeConfig);


/*!
 * Verifies AD7609 is initialized. AD7609 has no per-channel hardware enable
 * (it's a simultaneous 8-ch ADC), so this doesn't apply any per-channel
 * state — the "enabled" flag is a software concept the streaming engine
 * uses to filter samples. Returns false if the module isn't initialized
 * (i.e. 10 V rail wasn't powered when ADC_InitHardware last ran).
 */
bool AD7609_WriteStateAll(void);
    

    
/*!
 * Populates the sample array using data in the board config
 * @param[in/out] samples The array to populate
 * @param channelConfig The static channel configuration for the board
 * @param channelRuntimeConfig The runtime channel configuration for the board
 * @param triggerTimeStamp The timestamp when the module was most recently triggered to convert
 */
bool AD7609_ReadSamples(AInSampleArray* samples,                            \
                        const AInArray* channelConfigList,                  \
                        AInRuntimeArray* channelRuntimeConfigList,          \
                        uint32_t triggerTimeStamp);
    
/*!
 * Triggers a conversion
 * @param moduleConfig Describes the hardware configuration
 * @return true on success, false otherwise
 */
bool AD7609_TriggerConversion(const AD7609ModuleConfig* moduleConfig);

/* #1443: result of AD7609_TriggerConversionQuiet (no logging inside). */
typedef enum {
    AD7609_TRIG_STARTED = 0,   /* CONVST pulsed: a conversion is in flight */
    AD7609_TRIG_BUSY,          /* BSY high: previous conversion not done, nothing started */
    AD7609_TRIG_NO_CONFIG      /* module not initialised, nothing started */
} AD7609TrigStatus;
AD7609TrigStatus AD7609_TriggerConversionQuiet(void);
    
/*!
 * Calculates a voltage based on the given sample, applying the channel's
 * user calibration (CalM / CalB) the same way MC12b_ConvertToVoltage does.
 * NOTE: This is NOT safe to call in an ISR
 * @param[in] runtimeConfig Runtime channel information; supplies CalM / CalB
 * @param[in] rawValue Raw 18-bit ADC code
 * @return The converted voltage
 */
double AD7609_ConvertToVoltage(
                        const AInRuntimeConfig* runtimeConfig,
                        uint32_t rawValue);

/*!
 * AD7609 deferred interrupt task (handles SPI read after BSY interrupt)
 * This function is called by FreeRTOS task scheduler
 */
void AD7609_DeferredInterruptTask(void);

/*!
 * AD7609 BSY pin interrupt callback (called from GPIO ISR)
 * @param[in] pin The GPIO pin that triggered the interrupt
 * @param[in] context User context (unused)
 */
void AD7609_BSY_InterruptCallback(GPIO_PIN pin, uintptr_t context);

/*!
 * Returns the task handle for the AD7609 deferred interrupt task
 * @return Task handle pointer (volatile to ensure ISR/task synchronization)
 */
volatile void* AD7609_GetTaskHandle(void);

#ifdef	__cplusplus
}
#endif


