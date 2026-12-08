#pragma once

#include "BoardRuntimeConfig.h"
#include "HAL/BQ24297/BQ24297.h"
#include "services/sd_card_services/sd_card_manager.h"
#include <string.h>

/**
 * @file CommonRuntimeDefaults.h
 * @brief Common runtime default configurations shared across all Nyquist board variants
 *
 * This file provides macros for configuration sections that are identical across NQ1, NQ2, NQ3.
 * Reduces duplication and ensures consistency when updating defaults.
 */

#ifdef __cplusplus
extern "C" {
#endif

// Compile-time assertions to ensure WiFi string constants fit within their buffers
// (Shared across all variants)
_Static_assert(sizeof(DEFAULT_WIFI_AP_SSID) <= WDRV_WINC_MAX_SSID_LEN + 1, "WiFi SSID too long");
_Static_assert(sizeof(DEFAULT_WIFI_WPA_PSK_PASSKEY) <= WDRV_WINC_PSK_LEN + 1, "WiFi passkey too long");
_Static_assert(sizeof(DEFAULT_NETWORK_HOST_NAME) <= WIFI_MANAGER_DNS_CLIENT_MAX_HOSTNAME_LEN + 1, "Hostname too long");

/**
 * Common DIO channel runtime defaults (16 channels, all configured as inputs)
 * Identical across all board variants
 */
#define COMMON_DIO_RUNTIME_DEFAULTS \
    .DIOChannels = { \
        .Data = { \
            {.IsInput = true, .IsReadOnly = false, .Value = false, .IsPwmActive=false, .PwmFrequency=0, .PwmDutyCycle=0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
            {true, false, false, false, 0, 0}, \
        }, \
        .Size = 16, \
    }, \
    .DIOGlobalEnable = false

/**
 * Common power configuration defaults
 * Identical across all board variants
 */
#define COMMON_POWER_RUNTIME_DEFAULTS \
    .PowerWriteVars = { \
       .EN_3_3V_Val = true,     /* 3.3V rail on */ \
       .EN_5_10V_Val = false,   /* 5V rail off initially */ \
       .EN_12V_Val = true,      /* 12V rail on (NQ3 supports 12V, NQ1 has inverse logic) */ \
       .EN_Vref_Val = false,    /* Vref rail off initially */ \
       /* BQ24297 Default Configuration (All Variants): \
        * These values are currently unused - actual OTG/CE control is done directly: \
        * - OTG: Controlled via GPIO (BATT_MAN_OTG/RK5) - DEFAULTS TO OFF on all boards \
        *        Hardware init sets LOW (disabled) to allow charging \
        *        Can be enabled via SCPI: SYST:BATT:OTG ON \
        * - CE: Controlled via I2C register REG01 bit 4 - defaults to enabled \
        */ \
       .BQ24297WriteVars = { \
           .OTG_Val = false,  /* OTG OFF by default - enables battery charging */ \
           .CE_Val = false,   /* Reserved/unused (charge enable via I2C only) */ \
       }, \
    }

/**
 * Common UI configuration defaults
 * Identical across all board variants
 */
#define COMMON_UI_RUNTIME_DEFAULTS \
    .UIWriteVars = { \
        .LED1 = false, \
        .LED2 = false, \
    }

/**
 * Common streaming configuration defaults
 * Identical across all board variants
 */
#define COMMON_STREAMING_RUNTIME_DEFAULTS \
    .StreamingConfig = { \
        .IsEnabled = false, \
        .Running = false, \
        /* #732: these two describe ONE rate and must agree. They did not: 130
         * implies 10.5e6/(130+1) = 80,153 Hz at 252 MHz while Frequency said
         * 30,000, and both were above STREAMING_ISR_MAX_HZ, so neither was a
         * rate SYST:STR:START would accept. ClockPeriod is clock-dependent
         * (PBCLK3/8 = 10.5 MHz at 252 MHz, 12.5 MHz at 200 MHz), so no literal
         * is right for both builds — Streaming_Init recomputes it from the live
         * timer clock. The literal below is the 252 MHz value and only covers
         * the window before that runs.
         *
         * 1 Hz rather than a "typical" rate: this is consumed ONLY by a
         * no-argument SYST:STR:START, and it must be accepted in every
         * interface/format/channel combination. It is not enough to be under
         * the common caps: USB+SD CSV (15000/(0+n), streaming.h) is already
         * down to 937 Hz at 16 channels, and JSON takes the CSV coefficients
         * and halves them (streaming.h "JSON uses the CSV coefficient family,
         * then a /2 derate"), so USB+SD JSON at 16 channels is lower still
         * (~468 Hz). A 1 kHz default would be rejected -222 in both. Rather
         * than track whichever combination is currently lowest — that floor
         * moves every time the caps are refit — 1 Hz is below every cap by
         * construction; the only floor in SCPI_StartStreaming is
         * freq < 1. It also matches the 1 Hz convention already used for the
         * monitoring channels (CommonMonitoringChannels.h) and for NQ3's
         * AD7609-only override. A client that wants a real rate passes one,
         * which overwrites both fields. */ \
        .ClockPeriod = 10499999, /* 1 Hz at PBCLK3/8 = 10.5 MHz; see Streaming_Init */ \
        .Frequency = 1,       /* 1 Hz: the only rate legal in EVERY config */ \
        .ChannelScanFreqDiv = 1, /* All channels scan together */ \
        .Encoding = Streaming_ProtoBuffer, \
        .TSClockPeriod = 0xFFFFFFFF,   /* maximum */ \
        .ActiveInterface = StreamingInterface_USB,  /* Default: stream to single interface (USB) */ \
        .VoltagePrecision = 4,  /* Initial default; overridden by board config at boot */ \
        .OnboardDiagEnabled = true, /* MODULE7 scans diag channels during streaming */ \
        .RawOutputMode = false, /* #158/#270: emit calibrated volts by default */ \
    }

/**
 * Common WiFi settings defaults
 * Identical across all board variants
 */
#define COMMON_WIFI_RUNTIME_DEFAULTS \
    .wifiSettings = { \
        .isEnabled = true, \
        .powerSaveDisabled = false, /* #29: power-save on by default */ \
        .networkMode = DEFAULT_WIFI_NETWORK_MODE, \
        .securityMode = DEFAULT_WIFI_AP_SECURITY_MODE, \
        .ssid = DEFAULT_WIFI_AP_SSID, \
        .passKey = DEFAULT_WIFI_WPA_PSK_PASSKEY, \
        .passKeyLength = strlen(DEFAULT_WIFI_WPA_PSK_PASSKEY), \
        .hostName = DEFAULT_NETWORK_HOST_NAME, \
        .tcpPort = DEFAULT_TCP_PORT, \
        .rssi_percent = 0, \
        .macAddr = {{0}}, \
        .ipAddr = {.Val = 0}, \
        .ipMask = {.Val = 0}, \
        .gateway = {.Val = 0}, \
        .ssidHidden = false, \
    }

/**
 * Common SD card configuration defaults
 * Identical across all board variants
 */
#define COMMON_SDCARD_RUNTIME_DEFAULTS \
    .sdCardConfig = { \
        .enable = false, \
        .directory = "DAQiFi", \
        .file = SD_CARD_MANAGER_DEFAULT_FILE, \
        .mode = SD_CARD_MANAGER_MODE_NONE, \
        .maxFileSizeBytes = SD_CARD_MANAGER_FAT32_SAFE_MAX_FILE_SIZE, \
        .minFreeBytes = 0,  /* #498: 0 = pre-start disk-full gate disabled */ \
        .uniqueTarget = false,  /* #958: only SD:BENCHmark's scratch name sets this */ \
        .overwriteExisting = false,  /* #1124 L=C: refuse an existing target unless asked */ \
        .fileIsDefault = true,  /* #1366: on the boot default until an SD:FILE commits a name */ \
        .crcProtect = false,  /* #1217: SD:PROTect, fast by default (#1234); must match DRV_SDSPI_Initialize's crcRequested */ \
    }

/**
 * Common dynamic memory configuration defaults.
 * Runtime-only (not persisted to NVM). Reset on reboot.
 * 0 = use compile-time defaults for that buffer.
 */
#define COMMON_MEMORY_RUNTIME_DEFAULTS \
    .memoryConfig = { \
        .sdCircularBufSize  = 0, \
        .wifiCircularBufSize = 0, \
        .usbCircularBufSize = 0, \
        .encoderBufSize     = 0, \
        .samplePoolCount    = 0, \
    }

#ifdef __cplusplus
}
#endif
