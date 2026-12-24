#include "BoardConfig.h"
#include "CommonBoardPinDefs.h"
#include "CommonBoardConfig.h"
#include "CommonMonitoringChannels.h"
#include "../../HAL/TimerApi/TimerApi.h"

// CSV column headers now in CommonBoardConfig.c


// The board configuration
// TODO: It would be handy if this was at a special place in memory so we could flash just the board config (vs recompiling the firmware w/ a different configuration)

// Common port definitions and PORTS_REMAP_OUTPUT_PIN enum now in CommonBoardPinDefs.h

const tBoardConfig NQ1BoardConfig = {
    .BoardVariant = 1,
    // DIO channels - common config but can't extract #ifdef to macro
    .DIOChannels =
    {
        .Data = COMMON_DIO_CHANNELS_CONFIG_DATA,
#ifdef DIO_TIMING_TEST
        .Size = 15,
#else
        .Size = 16,
#endif
    },
    .AInModules =
    {
        .Data =
        {
            {
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    { .Resolution = 4096}},
                .Size = 16
            },
        },
        .Size = 1
    },
    .AInChannels =
    {
        // Differential is disabled on every channel.  NQ1 board routing
        // does not present a working differential path on this hardware
        // revision (2.0.0); enabling the firmware flag would have the
        // device advertise a capability it cannot deliver.  Re-enable
        // per-channel after a future hardware revision validates
        // differential measurement on the affected pins.
        .Data =
        {
            // Internal ADC
            // Internal scale = (R1Ain+R2Ain)/(R2Ain) * ((R1+R2)/(R2))
            // where RAin is the resistor divider for the 16 RAin channels
            // and R is the resistor divider for the internal channels

            {
                .DaqifiAdcChannelId = 0,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {.AllowDifferential = false, .ChannelId = ADCHS_CH11, .ModuleId = ADCHS_MODULE7_MASK, .ChannelType = 2, .IsPublic = true, .InternalScale = 1}}
            },
            {
                .DaqifiAdcChannelId = 1,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH24, ADCHS_MODULE7_MASK, 2, true, 1}}
            },
            {
                .DaqifiAdcChannelId = 2,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH25, ADCHS_MODULE7_MASK, 2, true, 1}}
            },
            {
                .DaqifiAdcChannelId = 3,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH26, ADCHS_MODULE7_MASK, 2, true, 1}}
            },
            {
                .DaqifiAdcChannelId = 4,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH4, ADCHS_MODULE4_MASK, 1, true, 1}} // Type 1
            },
            {
                .DaqifiAdcChannelId = 5,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH39, ADCHS_MODULE7_MASK, 2, true, 1}}
            },
            {
                .DaqifiAdcChannelId = 6,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH38, ADCHS_MODULE7_MASK, 2, true, 1}}
            },
            {
                .DaqifiAdcChannelId = 7,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH27, ADCHS_MODULE7_MASK, 2, true, 1}}
            },
            {
                .DaqifiAdcChannelId = 8,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH0, ADCHS_MODULE0_MASK, 1, true, 1}} //Ch 0 using alternate pin AN45 - Type 1 (differential off, see top of AInChannels)
            },
            {
                .DaqifiAdcChannelId = 9,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH5, ADCHS_MODULE7_MASK, 2, true, 1}}
            },
            {
                .DaqifiAdcChannelId = 10,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH1, ADCHS_MODULE1_MASK, 1, true, 1}} //Ch 1 using alternate pin AN46 - Type 1 (differential off, see top of AInChannels)
            },
            {
                .DaqifiAdcChannelId = 11,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH6, ADCHS_MODULE7_MASK, 2, true, 1}}
            },
            {
                .DaqifiAdcChannelId = 12,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH2, ADCHS_MODULE2_MASK, 1, true, 1}} //Ch 2 using alternate pin AN47 - Type 1 (differential off, see top of AInChannels)
            },
            {
                .DaqifiAdcChannelId = 13,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH7, ADCHS_MODULE7_MASK, 2, true, 1}}
            },
            {
                .DaqifiAdcChannelId = 14,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH3, ADCHS_MODULE3_MASK, 1, true, 1}} //Ch 3 using alternate pin AN48 - Type 1 (differential off, see top of AInChannels)
            },
            {
                .DaqifiAdcChannelId = 15,
                .Type = AIn_MC12bADC,
                .Config =
                {.MC12b =
                    {false, ADCHS_CH8, ADCHS_MODULE7_MASK, 2, true, 1}}
            },

            // Internal monitoring channels (from CommonMonitoringChannels.h)
            COMMON_MONITORING_CHANNELS_BOARDCONFIG
        },
        .Size = 24
    },
    .PowerConfig = COMMON_POWER_CONFIG(true),
    .UIConfig = COMMON_UI_CONFIG,
    .StreamingConfig = COMMON_STREAMING_CONFIG,
    .csvChannelHeadersFirst = COMMON_CSV_CHANNEL_HEADERS_FIRST,
    .csvChannelHeadersSubsequent = COMMON_CSV_CHANNEL_HEADERS_SUBSEQUENT,
    .DefaultVoltagePrecision = 4,  // 12-bit ADC (MC12bADC): LSB = 1.22mV
    /* Placeholder until the worst-case test in #344 runs. Based on
     * Session 20/21 data, SD CSV at 16 public channels zero-drops
     * at ~1 kHz; adding DIO streaming + OBDiag + concurrent USB is
     * unmeasured — pick 500 Hz to leave headroom until measured. */
    .CapabilitiesFlags = COMMON_CAPABILITIES_FLAGS(500)
};

/*! This function is used for getting a board configuration parameter
 * @return Pointer to Board Configuration structure
 */
const void *NqBoardConfig_Get(void) {
    return &NQ1BoardConfig;
}