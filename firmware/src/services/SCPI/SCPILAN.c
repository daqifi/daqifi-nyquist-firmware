#define LOG_LVL LOG_LEVEL_SCPI
#define LOG_MODULE LOG_MODULE_SCPI

#include "SCPILAN.h"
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
//#include "state/board/BoardConfig.h"
#include "state/runtime/BoardRuntimeConfig.h"
#include "wdrv_winc_client_api.h"
#include "services/daqifi_settings.h"
#include "services/wifi_services/wifi_manager.h"
#include "Util/WifiSettingsStage.h"                  // #1347: LOAD 1 / FACRESET 1 runtime staging
#include "services/wifi_services/mdns_responder.h"   // #58: mDNS diagnostics
#include "services/SCPI/SCPIInterface.h"              // #58: shared response buffer
#include "HAL/UserSpi/UserSpi.h"                      // #665: user SPI1 master
#include "HAL/UserUart/UserUart.h"                    // #16: user UART
#include "HAL/UserOneWire/UserOneWire.h"              // #669: user 1-Wire master
#include "HAL/UserI2c/UserI2c.h"                      // #15: user I2C hub
#include "services/sd_card_services/sd_card_manager.h"


// WiFi status functions have been moved to wifi_manager

/**
 * Check if WiFi is powered and ready. Returns true if WiFi GET commands
 * should proceed, false if they should fail with execution error.
 */
static bool SCPI_LANRequireWiFiReady(scpi_t* context) {
    wifi_status_t status = wifi_manager_GetWiFiStatus();
    if (status == WIFI_STATUS_DISABLED) {
        SCPI_ExecutionError(context, "SYST:COMM:LAN: WiFi not ready (device powered up?)");
        return false;
    }
    return true;
}

/**
 * Encodes the given ip multi-address as a scpi string
 * @param context The scpi context
 * @param ipv6 Indicates whether the address is expected to be an ipv6 address
 * @param address The address to encode
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
static scpi_result_t SCPI_LANAddrGetImpl(scpi_t * context, wifi_manager_ipv4Addr_t* pIpAddress);

/**
 * Decodes the given string into am ip multi-address
 * @param context The scpi context
 * @param ipv6 Indicates whether the address is expected to be an ipv6 address
 * @param address The address to populate
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
static scpi_result_t SCPI_LANAddrSetImpl(scpi_t * context, wifi_manager_ipv4Addr_t* pIpAddress);
//
/**
 * Adds a string to the SCPI result
 * @param context The scpi context
 * @param string The string to send
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
static scpi_result_t SCPI_LANStringGetImpl(scpi_t * context, const char* string);

/**
 * #1395: TRUE when the command carries no parameter after the one(s) already
 * read. A credential setter checks this BEFORE it stages anything, because
 * libscpi reports an unread parameter (-108) only after the callback has
 * returned (processCommand, parser.c), by which time the value is staged.
 * FALSE with the error pushed: -108 for a further parameter, or libscpi's own
 * error for one that does not lex.
 */
static bool SCPI_LANNoFurtherParameter(scpi_t * context);

/**
 * A safe version of SCPI_ParamString that reads the value into a provided buffer and null terminates it
 * @param context The SCPI context
 * @param value The buffer to populate
 * @param maxLength The max length of actual data in the buffer (minus the null tuerminator)
 * @param mandatory Indicates whether the value is mandatory
 * @return The size of the data in 'value'
 */
static size_t SCPI_SafeParamString(scpi_t * context, char* value, const size_t maxLength, scpi_bool_t mandatory);

////////
// Private implementations
////////

static scpi_result_t SCPI_LANAddrGetImpl(scpi_t * context, wifi_manager_ipv4Addr_t* pIpAddress) {
    char buffer[MAX_TCPIPV4_STR_LEN + 1];
    memset(buffer, 0, sizeof (buffer));
    inet_ntop(AF_INET, &pIpAddress->Val, buffer, MAX_TCPIPV4_STR_LEN);
    SCPI_LANStringGetImpl(context, buffer);
    return SCPI_RES_OK;
}

static scpi_result_t SCPI_LANAddrSetImpl(scpi_t * context, wifi_manager_ipv4Addr_t* pIpAddress) {
    char buffer[MAX_TCPIPV4_STR_LEN + 1];
    memset(buffer, 0, sizeof (buffer));
    size_t len = SCPI_SafeParamString(context, buffer, MAX_TCPIPV4_STR_LEN, TRUE);
    if (len < 1) {
        return SCPI_RES_ERR;
    }

    pIpAddress->Val = inet_addr(buffer);

    return SCPI_RES_OK;
}

static scpi_result_t SCPI_LANStringGetImpl(scpi_t * context, const char* string) {
    if (string == NULL) {
        return SCPI_RES_ERR;
    }

    SCPI_ResultMnemonic(context, string);
    return SCPI_RES_OK;
}

static bool SCPI_LANNoFurtherParameter(scpi_t * context) {
    scpi_parameter_t extra;
    if (SCPI_Parameter(context, &extra, FALSE)) {
        SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);
        return false;
    }
    /* FALSE with the token UNKNOWN: a further parameter that would not lex,
     * and libscpi has already pushed its error. FALSE with any other type is
     * the absent case (parser.c, SCPI_Parameter's end-of-buffer branch). */
    return extra.type != SCPI_TOKEN_UNKNOWN;
}

static size_t SCPI_SafeParamString(scpi_t * context, char* value, const size_t maxLength, scpi_bool_t mandatory) {
    const char* buffer;
    size_t len;
    if (!SCPI_ParamCharacters(context, &buffer, &len, mandatory)) {
        // Return 0 on parse failure, not SCPI_RES_ERR (= -1). This function
        // returns size_t, and (size_t)-1 is a huge positive number that
        // bypasses `if (len < 1)` checks in callers. 0 makes "failure" and
        // "empty" indistinguishable at the type level, but every caller
        // treats both the same way ("nothing usable was parsed") and the
        // parser separately raises an SCPI error for the client.
        return 0;
    }

    if (len > 0) {
        if (len > maxLength) {
            return 0;
        }

        memcpy(value, buffer, len);
        value[len] = '\0';
    }

    return len;
}

/**
 * SCPI Callback: Get the Enabled/Disabled status of LAN
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANEnabledGet(scpi_t * context) {
    wifi_manager_settings_t * pWifiSettings = BoardRunTimeConfig_Get(BOARDRUNTIME_WIFI_SETTINGS);
    bool enabled = pWifiSettings->isEnabled;
    // LOG_D("SCPI_LANEnabledGet: Runtime enabled=%d\r\n", enabled);
    SCPI_ResultInt32(context, (int) enabled);

    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Set the Enabled/Disabled status of LAN
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANEnabledSet(scpi_t * context) {
    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    scpi_result_t result;
    int param1;
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    // Simple enable/disable - no mutex blocking for concurrent operations
    // SPI coordination handled at operation level, not enable level
    pRunTimeWifiSettings->isEnabled = (bool) param1;
    // LOG_D("WiFi enabled set to %d in runtime config\r\n", param1);
    
    result = SCPI_RES_OK;
__exit_point:
    return result;
}

/**
 * SCPI Callback: Query WINC deep-power-down state (#334).
 * Returns 1 if the WINC is powered/available, 0 if held in deep
 * power-down (CHIP_EN low).
 */
scpi_result_t SCPI_LANPowerGet(scpi_t * context) {
    SCPI_ResultInt32(context, wifi_manager_IsPoweredOff() ? 0 : 1);
    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Deep power-down / power-up the WINC1500 chip (#334).
 *
 * SYST:COMM:LAN:POWer 0  -> hold WINC in shutdown (CHIP_EN low) for
 *                           battery savings; the rest of the device
 *                           (USB/SD streaming, ADC) keeps running.
 * SYST:COMM:LAN:POWer 1  -> bring the WINC back up (re-init).
 *
 * Distinct from SYST:POWer:STATe, which standbys the *whole* device.
 * Distinct from SYST:COMM:LAN:ENAbled, which only toggles the runtime
 * enable flag and leaves the chip powered/idle.
 *
 * The deep-power-down teardown is queued via wifi_manager_PowerOff and
 * completed by app_WifiTask; PowerOn re-inits asynchronously (~1-2 s).
 */
scpi_result_t SCPI_LANPowerSet(scpi_t * context) {
    int param1;
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (param1 != 0 && param1 != 1) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    bool ok = (param1 == 0) ? wifi_manager_PowerOff()
                            : wifi_manager_PowerOn();
    if (!ok) {
        SCPI_ExecutionError(context,
                "SYST:COMM:LAN:POWer: WiFi manager not ready");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

/* #1186. Selector for the optional argument. 0 (or no argument at all) keeps
 * the original meaning -- the STAGED runtime setting, what APPLY would bring
 * up next. 1 asks what the radio is ACTUALLY running. The no-argument form is
 * byte-for-byte what it was before #1186, so every existing client is
 * unaffected. */
#define LAN_NETMODE_QUERY_STAGED  0
#define LAN_NETMODE_QUERY_ACTIVE  1

scpi_result_t SCPI_LANNetModeGet(scpi_t * context) {
    int32_t which = LAN_NETMODE_QUERY_STAGED;

    /* Optional argument, read through the #874 helper rather than
     * SCPI_ParamInt32(..., FALSE): that idiom reports ABSENT and
     * PRESENT-BUT-UNPARSEABLE as the same FALSE, so `NETType? BANANA` would
     * silently answer the STAGED value instead of rejecting -- the client
     * being told its request was replaced only by a -104 it has to go looking
     * for. The contract is written out once at SCPI_OptionalParamInt32 in
     * SCPIInterface.h: short form on ABSENT only, reject on BAD. */
    switch (SCPI_OptionalParamInt32(context, &which)) {
        case SCPI_OPT_ABSENT:
            which = LAN_NETMODE_QUERY_STAGED;
            break;
        case SCPI_OPT_PRESENT:
            if (which != LAN_NETMODE_QUERY_STAGED &&
                which != LAN_NETMODE_QUERY_ACTIVE) {
                /* A number we do not define. Refuse rather than falling back
                 * to the staged value: a client that mistyped the selector
                 * must not be handed a reading it did not ask for. */
                SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
                return SCPI_RES_ERR;
            }
            break;
        case SCPI_OPT_BAD:
        default:
            /* An error is already queued -- libscpi's -104, or the helper's
             * own where libscpi queued nothing. */
            return SCPI_RES_ERR;
    }

    if (which == LAN_NETMODE_QUERY_ACTIVE) {
        /* 0 when neither mode is up. Deliberately not folded into STA or AP:
         * see wifi_manager_GetActiveNetworkMode(). */
        SCPI_ResultInt32(context, (int) wifi_manager_GetActiveNetworkMode());
        return SCPI_RES_OK;
    }

    wifi_manager_settings_t * pWifiSettings = BoardRunTimeConfig_Get(BOARDRUNTIME_WIFI_SETTINGS);
    uint8_t type = pWifiSettings->networkMode;
    SCPI_ResultInt32(context, (int) type);

    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Set the type of LAN network
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANNetModeSet(scpi_t * context) {
    int param1;

    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    // Validate network mode: 1 = STA, 4 = AP
    switch (param1) {
        case WIFI_MANAGER_NETWORK_MODE_STA:  // 1
        case WIFI_MANAGER_NETWORK_MODE_AP:   // 4
            break;
        default:
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            return SCPI_RES_ERR;
    }

    // Check if already in the requested mode - no-op if so
    if (pRunTimeWifiSettings->networkMode == (uint8_t)param1) {
        // Already in requested mode, nothing to do
        return SCPI_RES_OK;
    }

    pRunTimeWifiSettings->networkMode = (uint8_t) param1;
    // LOG_D("WiFi mode set to %d\r\n", param1);
    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Get the AP-mode SSID hidden/cloaked flag (#45)
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANHiddenGet(scpi_t * context) {
    wifi_manager_settings_t * pWifiSettings = BoardRunTimeConfig_Get(BOARDRUNTIME_WIFI_SETTINGS);
    SCPI_ResultInt32(context, (int) pWifiSettings->ssidHidden);

    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Set the AP-mode SSID hidden/cloaked flag (#45)
 * 1 = SSID hidden (not broadcast in beacons), 0 = SSID visible (default).
 * Takes effect at the next LAN:APPLY / AP (re)start.
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANHiddenSet(scpi_t * context) {
    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    int param1;

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    if (param1 != 0 && param1 != 1) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    pRunTimeWifiSettings->ssidHidden = (bool) param1;
    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Get the Ip address of the device
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANAddrGet(scpi_t * context) {
    if (!SCPI_LANRequireWiFiReady(context)) return SCPI_RES_ERR;
    wifi_manager_settings_t * pWifiSettings = BoardData_Get(
            BOARDDATA_WIFI_SETTINGS, 0);

    return SCPI_LANAddrGetImpl(
            context,
            &pWifiSettings->ipAddr);
}

scpi_result_t SCPI_LANConfAddrGet(scpi_t * context) {
    wifi_manager_settings_t * pWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    return SCPI_LANAddrGetImpl(context, &pWifiSettings->ipAddr);
}

/**
 * SCPI Callback: Set the IP address of the device
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANAddrSet(scpi_t * context) {
    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);

    return SCPI_LANAddrSetImpl(
            context,
            &pRunTimeWifiSettings->ipAddr);
}

/**
 * SCPI Callback: Get the Ip mask of the device
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANMaskGet(scpi_t * context) {
    if (!SCPI_LANRequireWiFiReady(context)) return SCPI_RES_ERR;
    wifi_manager_settings_t * pWifiSettings = BoardData_Get(
            BOARDDATA_WIFI_SETTINGS, 0);

    return SCPI_LANAddrGetImpl(
            context,
            &pWifiSettings->ipMask);
}

scpi_result_t SCPI_LANConfMaskGet(scpi_t * context) {
    wifi_manager_settings_t * pWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    return SCPI_LANAddrGetImpl(context, &pWifiSettings->ipMask);
}

/**
 * SCPI Callback: Set the IP mask of the device
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANMaskSet(scpi_t * context) {
    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    return SCPI_LANAddrSetImpl(
            context,
            &pRunTimeWifiSettings->ipMask);
}

/**
 * SCPI Callback: Get the Ip address of the device
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANGatewayGet(scpi_t * context) {
    if (!SCPI_LANRequireWiFiReady(context)) return SCPI_RES_ERR;
    wifi_manager_settings_t * pWifiSettings = BoardData_Get(
            BOARDDATA_WIFI_SETTINGS, 0);
    return SCPI_LANAddrGetImpl(
            context,
            &pWifiSettings->gateway);
}

scpi_result_t SCPI_LANConfGatewayGet(scpi_t * context) {
    wifi_manager_settings_t * pWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    return SCPI_LANAddrGetImpl(context, &pWifiSettings->gateway);
}

/**
 * SCPI Callback: Set the IP address of the device
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANGatewaySet(scpi_t * context) {
    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    return SCPI_LANAddrSetImpl(
            context,
            &pRunTimeWifiSettings->gateway);
}

/**
 * SCPI Callback: Get the mac address of the device
 * @return SCPI_RES_OK on success SCPI_RES_ERR on error
 */
scpi_result_t SCPI_LANMacGet(scpi_t * context) {
    if (!SCPI_LANRequireWiFiReady(context)) return SCPI_RES_ERR;
    char buffer[MAX_MAC_ADDR_STR_LEN];

    wifi_manager_settings_t * pWifiSettings = BoardData_Get(
            BOARDDATA_WIFI_SETTINGS,0);
    if (MacAddr_ToString(pWifiSettings->macAddr.addr,
            buffer,
            MAX_MAC_ADDR_STR_LEN) < 1) {
        return SCPI_RES_ERR;
    }

    SCPI_LANStringGetImpl(context, buffer);
    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANSsidGet(scpi_t * context) {
    wifi_manager_settings_t * pWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);

    // #1266: report nothing rather than the unsuffixed default while the MAC
    // suffix is pending.
    return SCPI_LANStringGetImpl(
            context,
            wifi_manager_IsDefaultSsidSuffixPending(pWifiSettings->ssid) ?
                    "" : pWifiSettings->ssid);
}

scpi_result_t SCPI_LANSsidSet(scpi_t * context) {
    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    /* #1395: parse into a local and stage only a value that is the command's
     * ONLY parameter. Parsing straight into the runtime SSID staged a value
     * the parser then rejected (-108 for `"lab","x"`), and the next SAVE or
     * APPLY used it. Callers' buffers are maxLen + 1 (see SCPI_SafeParamString). */
    char value[WDRV_WINC_MAX_SSID_LEN + 1];
    size_t len = SCPI_SafeParamString(context, value, WDRV_WINC_MAX_SSID_LEN, TRUE);
    if (len < 1) {
        return SCPI_RES_ERR;
    }
    if (!SCPI_LANNoFurtherParameter(context)) {
        return SCPI_RES_ERR;
    }
    memcpy(pRunTimeWifiSettings->ssid, value, len + 1);    /* with its NUL */
    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANSsidStrengthGet(scpi_t * context) {
    if (!SCPI_LANRequireWiFiReady(context)) return SCPI_RES_ERR;
    uint8_t rssiPercentage = 0;
    
    // Only attempt fresh RSSI read when connected (avoids 1s blocking timeout)
    if (wifi_manager_GetWiFiStatus() == WIFI_STATUS_CONNECTED &&
        wifi_manager_GetRSSI(&rssiPercentage, 1000)) {
        // Successfully got fresh RSSI
        SCPI_ResultInt32(context, (int) rssiPercentage);
    } else {
        // Failed to get fresh RSSI, return last known value from BoardData
        wifi_manager_settings_t * pWifiSettings = BoardData_Get(
                BOARDDATA_WIFI_SETTINGS, 0);
        if (pWifiSettings != NULL) {
            SCPI_ResultInt32(context, (int) pWifiSettings->rssi_percent);
        } else {
            // No valid settings, return 0
            SCPI_ResultInt32(context, 0);
        }
    }
    
    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANSecurityGet(scpi_t * context) {
    wifi_manager_settings_t * pWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    
    // Normalize mode 4 (deprecated WPA) to mode 3 for consistency
    int32_t mode = pWifiSettings->securityMode;
    if (mode == WIFI_MANAGER_SECURITY_MODE_WPA_DEPRECATED) {
        mode = WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE;
    }
    
    SCPI_ResultInt32(context, mode);
    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANSecuritySet(scpi_t * context) {
    int param1;
    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }

    // Validate security mode and handle supported/unsupported modes
    switch (param1) {
        case WIFI_MANAGER_SECURITY_MODE_OPEN: // 0 = SECURITY_OPEN
            // Check if already in OPEN mode
            if (pRunTimeWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_OPEN) {
                return SCPI_RES_OK;  // No change needed
            }
            pRunTimeWifiSettings->securityMode = WIFI_MANAGER_SECURITY_MODE_OPEN;
            break;
        case WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE: // 3 = SECURITY_WPA_AUTO_WITH_PASS_PHRASE
        case WIFI_MANAGER_SECURITY_MODE_WPA_DEPRECATED: // 4 = WPA_DEPRECATED - keeping for backwards compatibility
            // Both modes 3 and 4 normalize to mode 3 (WPA_AUTO_WITH_PASS_PHRASE)
            // Check if already in WPA mode (stored as mode 3)
            if (pRunTimeWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE ||
                pRunTimeWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_WPA_DEPRECATED) {
                // Already in WPA mode (could be stored as 3 or 4 from legacy code)
                // Normalize to mode 3 if it's currently 4
                if (pRunTimeWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_WPA_DEPRECATED) {
                    pRunTimeWifiSettings->securityMode = WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE;
                }
                return SCPI_RES_OK;  // No change needed
            }
            pRunTimeWifiSettings->securityMode = WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE;
            break;
        
        // Deprecated/unsupported modes
        case WIFI_MANAGER_SECURITY_MODE_WEP_40: // 1 = WEP_40 (deprecated)
        case WIFI_MANAGER_SECURITY_MODE_WEP_104: // 2 = WEP_104 (deprecated)
        case WIFI_MANAGER_SECURITY_MODE_802_1X: // 5 = 802.1X (not implemented)
        case WIFI_MANAGER_SECURITY_MODE_SEC_802_1X_MSCHAPV2: // 6 = 802.1X_MSCHAPV2 (not implemented)
        case WIFI_MANAGER_SECURITY_MODE_WPS_PUSH_BUTTON: // 7 = WPS_PUSH_BUTTON (deprecated)
        case WIFI_MANAGER_SECURITY_MODE_SEC_WPS_PIN: // 8 = WPS_PIN (deprecated)
        case WIFI_MANAGER_SECURITY_MODE_SEC_802_1X_TLS: // 9 = 802.1X_TLS (not implemented)
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            return SCPI_RES_ERR;
            
        default:
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            return SCPI_RES_ERR;
    }

    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANPasskeySet(scpi_t * context) {
    char value[WDRV_WINC_PSK_LEN + 1];
    size_t len = SCPI_SafeParamString(
            context,
            value,
            WDRV_WINC_PSK_LEN, TRUE);

    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);

    if (len < 1) {
        return SCPI_RES_ERR;
    }
    if (!SCPI_LANNoFurtherParameter(context)) {     /* #1395: see the helper */
        return SCPI_RES_ERR;
    }

    switch (pRunTimeWifiSettings->securityMode) {
        case WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE:
            break;
        case WIFI_MANAGER_SECURITY_MODE_OPEN: // No Key
        default:
            return SCPI_RES_ERR;
    }

    /* #1395: a WPA key the WINC cannot join with is refused HERE, before it is
     * staged, so SAVE and APPLY never see it. A passphrase is at least
     * M2M_MIN_PSK_LEN - 1 = 8 characters (m2m_types.h: the constant is one more
     * than the minimum). The driver's STA connect hands a key of exactly
     * WDRV_WINC_PSK_LEN (64) characters over as a RAW PSK, anything shorter as
     * a passphrase (wdrv_winc_sta.c), and m2m_wifi_connect_psk() refuses a raw
     * PSK that is not hex (hexstr_2_bytes, m2m_wifi.c). Longer than 64 never
     * reaches here: SCPI_SafeParamString returns 0 for it. */
    bool keyOk = (len >= (size_t) (M2M_MIN_PSK_LEN - 1)) &&
                 (len <= (size_t) WDRV_WINC_PSK_LEN);
    if (keyOk && len == (size_t) WDRV_WINC_PSK_LEN) {
        for (size_t i = 0; i < len; i++) {
            const char c = value[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F'))) {
                keyOk = false;
                break;
            }
        }
    }
    if (!keyOk) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    memcpy(pRunTimeWifiSettings->passKey, value, len);
    pRunTimeWifiSettings->passKeyLength = len;
    pRunTimeWifiSettings->passKey[len] = '\0';

    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANPasskeyGet(scpi_t * context) {
    char value[WDRV_WINC_PSK_LEN + 1];
    size_t len = SCPI_SafeParamString(
            context,
            value,
            WDRV_WINC_PSK_LEN, TRUE);
    wifi_manager_settings_t * pWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    if (len < 1) {
        return SCPI_RES_ERR;
    }

    if (pWifiSettings->passKeyLength != len) {
        SCPI_ResultInt32(context, 0);
    } else if (len > 0 &&
            memcmp(pWifiSettings->passKey, value, len) != 0) {
        SCPI_ResultInt32(context, 0);
    } else {
        SCPI_ResultInt32(context, 1);
    }

    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANBssidGet(scpi_t * context) {
    // Gate on WiFi-ready FIRST, same as ADDRess?/SSIDStr? -- without this, BSSID?
    // would return a stale cached MAC after the link is disabled/torn down (the
    // wifi_manager precheck alone wasn't cleared on the ENA 0 + APPLY path).
    if (!SCPI_LANRequireWiFiReady(context)) return SCPI_RES_ERR;
    uint8_t bssid[6];
    // Strictly non-blocking (safe on app_WifiTask via TCP-SCPI). The cache is
    // primed at association, so this returns the AP MAC immediately.
    if (!wifi_manager_GetBSSID(bssid)) {
        // GetBSSID returns false for two distinct reasons -- report each accurately
        // so the client knows whether retrying helps:
        //   - not connected as STA (AP mode / not associated) -> retry won't help
        //   - connected but the STA_CONNECTED prefetch hasn't published yet -> retry
        if (wifi_manager_GetWiFiStatus() != WIFI_STATUS_CONNECTED) {
            SCPI_ExecutionError(context, "SYST:COMM:LAN:BSSID?: not connected as STA");
        } else {
            SCPI_ExecutionError(context, "SYST:COMM:LAN:BSSID?: BSSID not available yet (retry)");
        }
        return SCPI_RES_ERR;
    }
    char buf[18]; // "XX:XX:XX:XX:XX:XX\0"
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
    // A MAC (colon-separated hex) is arbitrary string data, not a SCPI keyword
    // mnemonic -- return it as a quoted SCPI string (Qodo). BSSID? is new in this
    // PR so quoting it correctly costs no client compatibility. (ADDR? above keeps
    // SCPI_ResultMnemonic intentionally -- it ships, and changing its wire format
    // would break existing clients that parse the bare value.)
    SCPI_ResultText(context, buf);
    return SCPI_RES_OK;
}

/**
 * SYSTem:COMMunicate:LAN:CONnected? (#951).
 *
 * VALUE CONTRACT -- a bare SCPI mnemonic (IEEE 488.2 character-data response,
 * unquoted, like ADDRess?). Compare it WHOLE; do not prefix-match, because
 * INIT and INITFAULT share a prefix and mean opposite things.
 *
 *   INIT       WIFI_STATE_INIT and the WINC driver status is not an error --
 *              bring-up in progress (normal for a couple of seconds after
 *              power-up / APPLY). Expect it to clear; poll again.
 *   INITFAULT  The WINC driver has a VALID module object whose
 *              WDRV_WINC_Status() is negative (any negative status, not just
 *              SYS_STATUS_ERROR). Raised from TWO m2m states, not one:
 *                - WIFI_STATE_INIT, the ordinary "bring-up failed" case; and
 *                - WIFI_STATE_START with neither connection flag set, which
 *                  is where a LATE m2m_wifi_init_start() failure lands --
 *                  the state is assigned before the firmware-version read, so
 *                  a blank or mismatched WINC leaves START behind while the
 *                  driver latches the error.
 *              Either way the chip answers SPI, m2m_wifi_init_start never
 *              completed, and wifi_manager re-queues its INIT event roughly
 *              every 10 ms for as long as the board is powered without ever
 *              starting AP or STA. This does NOT self-clear -- treat it as
 *              "the module is down" and reset/reflash.
 *              The module-object validity requirement is not a detail: the
 *              status call reports an error for an INVALID object too, and
 *              REINIT and the FW-update teardown both park one briefly on a
 *              healthy board. Without it an ordinary APPLY reported a
 *              permanent fault.
 *   NOLINK     Radio up, but no link: a STA that has not associated yet, or an
 *              AP whose WDRV_WINC_APStart has not (or will never) completed.
 *   APIDLE     The soft-AP is up and BEACONING with NOBODY ON IT -- neither a
 *              recorded station association nor a connected TCP client. This
 *              is the value that says "the module is live" without requiring a
 *              peer, which is the distinction #951 exists to make.
 *   CONNECTED  A peer is attached: a STA association to an AP, or a station
 *              associated to our soft-AP. An active TCP client on our soft-AP
 *              also reaches this. Exactly the condition
 *              wifi_manager_GetWiFiStatus() reports as WIFI_STATUS_CONNECTED.
 *
 *
 *              CAVEAT, #1060: CONNECTED can still be reported with no peer
 *              attached, because the association flag behind it is
 *              event-latched rather than a live measurement, and not every
 *              path that can leave it stale is closed. Do not treat CONNECTED
 *              as proof that a peer is attached now.
 *
 *              Closed: #1060's AP->STA APPLY path (that branch now resets the
 *              flag before tearing the AP down, mirroring the STA->AP branch),
 *              and a stale association event still queued across a mode
 *              switch, disable or teardown (the handler now drops an event
 *              whose mode is no longer up, instead of re-setting the flag).
 *              Still open, by code reading: an in-place soft-AP restart never
 *              clears the flag, so a station that was associated before it
 *              and does not come back leaves CONNECTED standing -- see
 *              wifi_manager_GetLinkState(). This command is what newly
 *              PUBLISHES "a peer is attached", so the caveat stays with the
 *              promise until no such path is left.
 *              APIDLE and CONNECTED are deliberately NOT split on "has a TCP
 *              client". An adversarial audit of PR #1044 showed that they
 *              cannot be: a station that merely associates to our soft-AP
 *              raises the same state flag a STA association does, and
 *              GetLinkState tests it first -- so APIDLE is unreachable while
 *              any station is associated, TCP session or not. Splitting them
 *              on TCP would mean reordering that test, which would flip
 *              wifi_manager_GetWiFiStatus() to DISCONNECTED for the same case
 *              and reach consumers well outside this query: iperf2 refuses a
 *              client start unless the status is exactly CONNECTED, and
 *              Streaming_AllConfiguredTransportsDead would start the #397
 *              transport-down timer and auto-stop an AP-mode WiFi session
 *              after the grace window. The contract is written to what the
 *              state flags can actually support; the flag behaviour itself is
 *              older than this command and is left alone here.
 *
 * WiFi disabled / deinitialised is NOT a reply value -- it is refused with
 * -200, the same as every other LAN getter (ADDRess?, MASK?, MAC?, BSSID? ...)
 * and with the same message SCPI_LANRequireWiFiReady() uses. This command
 * enforces that from its OWN single read rather than from the shared gate: a
 * separate gate call plus a separate dispatch read are two independent reads
 * of manager state, and the other SCPI transport (USB CDC at priority 7
 * preempts TCP SCPI on app_WifiTask at priority 2) can commit ENAbled 0 +
 * APPLY between them -- which would land the dispatch on DISABLED and emit a
 * sixth reply value this contract says cannot occur. One read cannot
 * disagree with itself.
 *
 * Strictly non-blocking (no WINC round-trip), so it is safe on app_WifiTask
 * via TCP SCPI as well as on the USB SCPI task.
 */
scpi_result_t SCPI_LANConnectedGet(scpi_t * context) {
    // ONE read of the single decision point, then dispatch on it -- not
    // SCPI_LANRequireWiFiReady() followed by a second, independent read (see
    // the race explained in the contract above). wifi_manager_GetWiFiStatus()
    // is itself a pure projection of this same enum (wifi_manager.c), so
    // WIFI_LINK_STATE_DISABLED is exactly the condition the shared gate
    // refuses -- the settled-state behavior (and error text) is unchanged.
    //
    // No `default:` arm, deliberately, matching wifi_manager_GetWiFiStatus():
    // -Wswitch (an error under this build's -Wall -Werror) forces whoever
    // adds a wifi_link_state_t value to classify it here. Every live-value
    // arm returns immediately, so there is no local left uninitialized, and
    // an out-of-range/DISABLED value falls through to the refusal below.
    switch (wifi_manager_GetLinkState()) {
        case WIFI_LINK_STATE_CONNECTED:
            SCPI_ResultMnemonic(context, "CONNECTED");
            return SCPI_RES_OK;
        case WIFI_LINK_STATE_AP_IDLE:
            SCPI_ResultMnemonic(context, "APIDLE");
            return SCPI_RES_OK;
        case WIFI_LINK_STATE_NO_LINK:
            SCPI_ResultMnemonic(context, "NOLINK");
            return SCPI_RES_OK;
        case WIFI_LINK_STATE_INIT_FAULT:
            SCPI_ResultMnemonic(context, "INITFAULT");
            return SCPI_RES_OK;
        case WIFI_LINK_STATE_INIT:
            SCPI_ResultMnemonic(context, "INIT");
            return SCPI_RES_OK;
        case WIFI_LINK_STATE_DISABLED:
            break;  // fall out to the shared refusal below
    }

    // DISABLED, or a future value nobody classified above: refuse with the
    // same -200 and the same text every other LAN getter uses, instead of
    // reporting a link state that is no longer (or not yet) true.
    SCPI_ExecutionError(context, "SYST:COMM:LAN: WiFi not ready (device powered up?)");
    return SCPI_RES_ERR;
}

scpi_result_t SCPI_LANSettingsApply(scpi_t * context) {
    bool saveSettings = false;
    int param1;
    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);

    // LOG_D("SCPI_LANSettingsApply called - WiFi enabled=%d, mode=%d\r\n", 
    //       pRunTimeWifiSettings->isEnabled, pRunTimeWifiSettings->networkMode);

    /* #876: a present-but-unparseable argument (`APPLY BANANA`) must reject
     * BEFORE anything is applied -- contract at SCPI_OptionalParamInt32. */
    switch (SCPI_OptionalParamInt32(context, &param1)) {
        case SCPI_OPT_BAD:
            return SCPI_RES_ERR;
        case SCPI_OPT_PRESENT:
            saveSettings = (bool) param1;
            break;
        case SCPI_OPT_ABSENT:
        default:
            break;
    }

    // Concurrent WiFi and SD card operations now supported with enhanced SPI coordination

    // #425: apply first so a gate rejection (REINIT in flight) doesn't leave
    // the rejected settings persisted in NVM after we tell the client the
    // call failed.  The gate is centralized inside UpdateNetworkSettings
    // (atomic test-and-set); false return = surface as -200.
    if (!wifi_manager_UpdateNetworkSettings(pRunTimeWifiSettings)) {
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    if (saveSettings) {
        DaqifiSettings daqifiSettings;
        WifiSettingsStage_Snapshot(&daqifiSettings.settings.wifi, pRunTimeWifiSettings);  // #1347
        daqifiSettings.type = DaqifiSettings_Wifi;
        if (!daqifi_settings_SaveToNvm(&daqifiSettings)) {
            // Apply already succeeded and REINIT may already be in flight.
            // Returning -200 here would mislead the client into thinking
            // the apply itself failed (#425 r4 Qodo bug 5).  Instead push
            // an error so SYST:ERR? reports the persistence failure, but
            // return OK because the apply itself succeeded.  Settings will
            // revert to NVM contents on next boot.
            LOG_E("WiFi APPLY: settings applied, but NVM save failed");
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_OK;
        }
    }
    // Note: WiFi firmware update mode request (if set via FWUPDATE) is handled by the WiFi state machine.
    // The REQUESTED flag will be checked and cleared in ENTRY event handler.
    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANHardReset(scpi_t * context) {
    if (!wifi_manager_HardReset()) {
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANFwUpdate(scpi_t * context) {
    // Block if SD card is actively logging (shared SPI bus)
    if (sd_card_manager_IsBusy()) {
        LOG_E("Cannot start WiFi firmware update while SD card is busy (SPI bus conflict)");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }

    // Request WiFi firmware update mode via state machine flag
    // On next APPLY, state machine will transition to WiFi firmware update mode instead of reconfiguring WiFi
    wifi_manager_RequestWifiFirmwareUpdate();
    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANGetChipInfo(scpi_t * context) {
    char jsonChar[100];
    wifi_manager_chipInfo_t chipInfo;
    if (wifi_manager_GetChipInfo(&chipInfo) == false)
        return SCPI_RES_ERR;
    snprintf(jsonChar, sizeof(jsonChar), "{\"ChipId\":%u,\"FwVersion\":\"%s\",\"BuildDate\":\"%s\"}\n",
            chipInfo.chipID, chipInfo.frimwareVersion, chipInfo.BuildDate);
    return SCPI_LANStringGetImpl(
            context,
            jsonChar);
}

/* #58: mDNS responder diagnostics. Reports whether the responder is still
 * receiving/answering queries (recvArmed + rx/match/resp counters) and how many
 * times the self-heal has re-opened a deaf socket (armFail/heal) -- answerable
 * on-device, independent of host-side mDNS tooling (unreliable on multi-homed
 * hosts). Uses the shared response buffer (JSON can approach 256 B). */
scpi_result_t SCPI_LANMdnsDiagGet(scpi_t * context) {
    mdns_diag_t d;
    mdns_responder_GetDiag(&d);
    char *buf = (char *)SCPI_ResponseBuf_Take();
    if (buf == NULL) {
        return SCPI_RES_ERR;
    }
    snprintf(buf, 512,
             "{\"Active\":%d,\"RecvArmed\":%d,\"Rx\":%lu,\"Match\":%lu,\"Resp\":%lu,"
             "\"ArmFail\":%lu,\"Heal\":%lu,\"LastArmRc\":%d,"
             "\"Instance\":\"%s\",\"Host\":\"%s\"}\n",
             (int)d.active, (int)d.recvArmed,
             (unsigned long)d.rxCount, (unsigned long)d.matchCount,
             (unsigned long)d.respCount, (unsigned long)d.armFailCount,
             (unsigned long)d.healCount, (int)d.lastArmRc,
             d.instance, d.host);
    scpi_result_t r = SCPI_LANStringGetImpl(context, buf);
    SCPI_ResponseBuf_Give();
    return r;
}

// =========================================================================
// User SPI1 master (#665, epic #664) -- SYST:COMM:SPI:*
// =========================================================================

/* Map a signed SCPI pin argument to a DIO channel or the "none" sentinel.
 * Negative = unused line; anything > 15 is rejected by the caller to avoid
 * a uint8_t truncation-alias (cf. #678). */
static uint8_t spi_ScpiPinToDio(int32_t v) {
    return (v < 0) ? USER_SPI_PIN_NONE : (uint8_t)v;
}

/* True if the SCPI line has an unconsumed trailing token after the expected
 * parameters -- a real extra parameter (comma-separated: SCPI_Parameter returns
 * TRUE) or an invalid separator (space-separated: SCPI_Parameter returns FALSE
 * but queues an error). libscpi only flags a trailing token AFTER the callback
 * returns, so every SPI SETTER must call this and bail BEFORE applying any side
 * effect (pin claims, PPS/PMD, clocking, config store) -- a rejected command
 * must not leave hardware or config changed (e.g. `SPI:ENA 1,0` would otherwise
 * leave SPI enabled). Pushes an execution error for the extra-parameter case;
 * SCPI_Parameter already queued one for the invalid-separator case. */
static bool spi_RejectTrailingParam(scpi_t* context) {
    scpi_parameter_t extra;
    if (SCPI_Parameter(context, &extra, FALSE)) {
        SCPI_ExecutionError(context, "unexpected trailing parameter");
        return true;
    }
    return SCPI_ParamErrorOccurred(context);
}

scpi_result_t SCPI_SpiConfigSet(scpi_t * context) {
    int32_t mosi, miso, cs, baud, mode;
    int32_t order = 0;   /* optional, default MSB-first */

    if (!SCPI_ParamInt32(context, &mosi, TRUE) ||
        !SCPI_ParamInt32(context, &miso, TRUE) ||
        !SCPI_ParamInt32(context, &cs,   TRUE) ||
        !SCPI_ParamInt32(context, &baud, TRUE) ||
        !SCPI_ParamInt32(context, &mode, TRUE)) {
        return SCPI_RES_ERR;   /* libscpi already pushed a parse error */
    }
    /* Optional order param: if it is SUPPLIED it must be a valid integer, else
     * reject the whole config. The old (void)SCPI_ParamInt32 discarded the
     * parse result, so a bad 6th token (e.g. ...,0,BOGUS) pushed a DATA_TYPE
     * error yet still committed the config with the default order. Mirror the
     * SCPI_Parameter(FALSE)+SCPI_ParamToInt32 idiom used elsewhere. */
    scpi_parameter_t orderParam;
    if (SCPI_Parameter(context, &orderParam, FALSE)) {
        if (!SCPI_ParamToInt32(context, &orderParam, &order)) {
            return SCPI_RES_ERR;   /* present but not an integer (error already pushed) */
        }
    }
    /* else: absent -> keep the MSB-first default (order = 0). */

    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;   /* a rejected CONFig must not store the config */
    }

    /* Reject out-of-range pin indices before the uint8_t narrowing so a
     * value like 258 can't alias onto DIO2. Negative = unused line. */
    if (mosi > 15 || miso > 15 || cs > 15) {
        SCPI_ExecutionError(context, "SPI pin index out of range (-1..15)");
        return SCPI_RES_ERR;
    }
    if (mode < 0 || mode > 3) {
        SCPI_ExecutionError(context, "SPI mode must be 0..3");
        return SCPI_RES_ERR;
    }

    UserSpiConfig_t cfg;
    cfg.mosiDio  = spi_ScpiPinToDio(mosi);
    cfg.misoDio  = spi_ScpiPinToDio(miso);
    cfg.csDio    = spi_ScpiPinToDio(cs);
    cfg.baudHz   = (baud <= 0) ? USER_SPI_DEFAULT_BAUD_HZ : (uint32_t)baud;  /* 0/neg = safe default */
    cfg.mode     = (uint8_t)mode;
    cfg.lsbFirst = (order != 0);

    const char* err = NULL;
    if (!UserSpi_Configure(&cfg, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "invalid SPI config");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_SpiConfigGet(scpi_t * context) {
    UserSpiConfig_t cfg;
    if (!UserSpi_GetConfig(&cfg)) {
        SCPI_ExecutionError(context, "no SPI config set");
        return SCPI_RES_ERR;
    }
    char *buf = (char *)SCPI_ResponseBuf_Take();
    if (buf == NULL) {
        return SCPI_RES_ERR;
    }
    int mosi = (cfg.mosiDio == USER_SPI_PIN_NONE) ? -1 : (int)cfg.mosiDio;
    int miso = (cfg.misoDio == USER_SPI_PIN_NONE) ? -1 : (int)cfg.misoDio;
    int cs   = (cfg.csDio   == USER_SPI_PIN_NONE) ? -1 : (int)cfg.csDio;
    snprintf(buf, SCPI_RESPONSE_BUF_SIZE,
             "{\"Sck\":0,\"Mosi\":%d,\"Miso\":%d,\"Cs\":%d,\"Baud\":%lu,"
             "\"Mode\":%d,\"LsbFirst\":%d,\"Enabled\":%d,\"ActualBaud\":%lu}\n",
             mosi, miso, cs, (unsigned long)cfg.baudHz,
             (int)cfg.mode, (int)cfg.lsbFirst,
             (int)UserSpi_IsEnabled(), (unsigned long)UserSpi_GetActualBaud());
    /* SCPI_ResultMnemonic emits the JSON raw (no SCPI string-quoting), so
     * clients get parseable JSON -- matching the mDNS diagnostic convention. */
    SCPI_ResultMnemonic(context, buf);
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

scpi_result_t SCPI_SpiEnableSet(scpi_t * context) {
    int32_t on;
    if (!SCPI_ParamInt32(context, &on, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;   /* a rejected ENAble must not claim pins / power SPI1 */
    }
    const char* err = NULL;
    bool ok = (on != 0) ? UserSpi_Enable(&err) : UserSpi_Disable();
    if (!ok) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "SPI enable failed");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_SpiEnableGet(scpi_t * context) {
    SCPI_ResultInt32(context, UserSpi_IsEnabled() ? 1 : 0);
    return SCPI_RES_OK;
}

/* Parse a hex byte string (tolerant of quotes, spaces, commas, underscores
 * and an optional 0x prefix) into @p out. Requires an even, non-zero count
 * of hex digits and at most @p maxOut bytes. */
static bool spi_ParseHex(const char* p, size_t len, uint8_t* out,
                         uint16_t maxOut, uint16_t* nOut) {
    uint16_t n = 0;
    int hi = -1;   /* pending high nibble, -1 = none */
    size_t i = 0;
    if (len >= 2u && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        i = 2u;
    }
    for (; i < len; ++i) {
        char c = p[i];
        if (c == ' ' || c == '\t' || c == '_' || c == ',' || c == '"') {
            continue;
        }
        int v;
        if (c >= '0' && c <= '9')      { v = c - '0'; }
        else if (c >= 'a' && c <= 'f') { v = c - 'a' + 10; }
        else if (c >= 'A' && c <= 'F') { v = c - 'A' + 10; }
        else { return false; }
        if (hi < 0) {
            hi = v;
        } else {
            if (n >= maxOut) { return false; }
            out[n++] = (uint8_t)(((uint8_t)hi << 4) | (uint8_t)v);
            hi = -1;
        }
    }
    if (hi >= 0 || n == 0u) {
        return false;   /* odd nibble count or empty */
    }
    *nOut = n;
    return true;
}

/* #695: the 256 B HAL scratch (USER_SPI_MAX_FRAME) is more than one SCPI
 * command can carry -- the hex payload plus the command framing + CRLF must fit
 * SCPI_INPUT_BUFFER_LENGTH (512). Bench-measured single-command ceiling is
 * 237 B (long command form; the abbreviated form reaches 243) -- see
 * USER_SPI_MAX_FRAME's comment. A larger request is rejected as
 * INPUT_BUFFER_OVERRUN by libscpi before this callback runs; clients split
 * frames >237 B. */
scpi_result_t SCPI_SpiTransfer(scpi_t * context) {
    const char* p = NULL;
    size_t len = 0;
    if (!SCPI_ParamCharacters(context, &p, &len, TRUE)) {
        return SCPI_RES_ERR;
    }
    /* Exactly one (quoted) hex arg -- reject any trailing token (comma- OR
     * space-separated) BEFORE we clock anything, else a truncated frame reaches
     * the slave before the error surfaces. The documented form is one quoted
     * token, e.g. "9F0000" (spi_ParseHex tolerates commas inside it). */
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;
    }
    if (!UserSpi_IsEnabled()) {
        SCPI_ExecutionError(context, "SPI not enabled");
        return SCPI_RES_ERR;
    }

    /* Carve tx/rx/out regions out of the shared 2048B response buffer so we
     * never put a >=256B scratch array on the (small) WifiTask stack. */
    uint8_t *buf = SCPI_ResponseBuf_Take();
    if (buf == NULL) {
        return SCPI_RES_ERR;
    }
    uint8_t *tx  = buf;             /* [0..255]   */
    uint8_t *rx  = buf + 256;       /* [256..511] */
    char    *out = (char *)(buf + 512);  /* [512..2047] */

    uint16_t n = 0;
    if (!spi_ParseHex(p, len, tx, 256u, &n)) {
        SCPI_ResponseBuf_Give();
        SCPI_ExecutionError(context, "SPI:TRAN: bad hex (even digits; <=237 bytes/command, split larger frames)");
        return SCPI_RES_ERR;
    }
    if (!UserSpi_Transfer(tx, rx, n)) {
        SCPI_ResponseBuf_Give();
        SCPI_ExecutionError(context, "SPI transfer timeout");
        return SCPI_RES_ERR;
    }

    static const char hexd[] = "0123456789ABCDEF";
    for (uint16_t i = 0; i < n; ++i) {
        out[2 * i]     = hexd[(rx[i] >> 4) & 0x0Fu];
        out[2 * i + 1] = hexd[rx[i] & 0x0Fu];
    }
    out[2 * n] = '\0';

    /* Raw hex, no SCPI quoting, so the client parses MISO bytes directly. */
    SCPI_ResultMnemonic(context, out);
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

// *****************************************************************************
// Section: user 1-Wire master (#669, epic #664) -- SYST:COMM:OWIRe:*
// Bit-banged open-drain via the DIO buffer OE. Byte I/O uses the same quoted-hex
// convention as SPI. Firmware = mechanism; CRC / DS18B20 decode are client-side.
// *****************************************************************************

scpi_result_t SCPI_OneWireEnableSet(scpi_t * context) {
    int32_t dio, on;
    if (!SCPI_ParamInt32(context, &dio, TRUE) ||
        !SCPI_ParamInt32(context, &on, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;   /* a rejected ENAble must not claim the pin */
    }
    if (dio < 0 || dio > 15) {
        SCPI_ExecutionError(context, "OWIRE: channel out of range (0..15)");
        return SCPI_RES_ERR;
    }
    const char* err = NULL;
    if (!UserOneWire_Enable((uint8_t)dio, on != 0, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "OWIRE enable failed");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_OneWireEnableGet(scpi_t * context) {
    uint8_t dio = 0xFFu;
    bool en = UserOneWire_IsEnabled(&dio);
    /* Channel (0..15) if enabled, else -1. */
    SCPI_ResultInt32(context, en ? (int32_t)dio : -1);
    return SCPI_RES_OK;
}

scpi_result_t SCPI_OneWireReset(scpi_t * context) {
    bool present = false; const char* err = NULL;
    if (!UserOneWire_Reset(&present, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "OWIRE reset failed");
        return SCPI_RES_ERR;
    }
    SCPI_ResultInt32(context, present ? 1 : 0);   /* 1 = presence detected */
    return SCPI_RES_OK;
}

// SYST:COMM:OWIRe:TRANsfer? <hexWrite>,<nRead> -> hex of nRead read bytes.
scpi_result_t SCPI_OneWireTransfer(scpi_t * context) {
    const char* p = NULL; size_t len = 0;
    int32_t nRead = 0;
    if (!SCPI_ParamCharacters(context, &p, &len, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (!SCPI_ParamInt32(context, &nRead, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;   /* a trailing junk param must not clock a partial frame */
    }
    if (nRead < 0 || nRead > 256) {
        SCPI_ExecutionError(context, "OWIRE:TRAN: nRead out of range (0..256)");
        return SCPI_RES_ERR;
    }
    uint8_t *buf = SCPI_ResponseBuf_Take();
    if (buf == NULL) { return SCPI_RES_ERR; }
    uint8_t *tx  = buf;                   /* [0..255]   */
    uint8_t *rx  = buf + 256;             /* [256..511] */
    char    *out = (char *)(buf + 512);   /* [512..2047] */

    uint16_t nw = 0;
    if (!spi_ParseHex(p, len, tx, 256u, &nw)) {
        SCPI_ResponseBuf_Give();
        SCPI_ExecutionError(context, "OWIRE:TRAN: bad hex (even digits, <=256 bytes)");
        return SCPI_RES_ERR;
    }
    const char* err = NULL;
    if (!UserOneWire_Transfer(tx, nw, rx, (size_t)nRead, &err)) {
        SCPI_ResponseBuf_Give();
        SCPI_ExecutionError(context, (err != NULL) ? err : "OWIRE transfer failed");
        return SCPI_RES_ERR;
    }
    static const char hexd[] = "0123456789ABCDEF";
    for (int32_t i = 0; i < nRead; ++i) {
        out[2 * i]     = hexd[(rx[i] >> 4) & 0x0Fu];
        out[2 * i + 1] = hexd[rx[i] & 0x0Fu];
    }
    out[2 * nRead] = '\0';
    SCPI_ResultMnemonic(context, out);
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

// SYST:COMM:OWIRe:SEARch? -> comma-separated 64-bit ROM ids (16 hex chars each).
scpi_result_t SCPI_OneWireSearch(scpi_t * context) {
    uint8_t *buf = SCPI_ResponseBuf_Take();
    if (buf == NULL) { return SCPI_RES_ERR; }
    uint8_t *roms = buf;                            /* MAX*8 bytes */
    char    *out  = (char *)(buf + 512);            /* room for the hex list */
    uint8_t count = 0; const char* err = NULL;
    if (!UserOneWire_Search(roms, USER_OWIRE_MAX_DEVICES, &count, &err)) {
        SCPI_ResponseBuf_Give();
        SCPI_ExecutionError(context, (err != NULL) ? err : "OWIRE search failed");
        return SCPI_RES_ERR;
    }
    static const char hexd[] = "0123456789ABCDEF";
    int o = 0;
    for (uint8_t d = 0; d < count; ++d) {
        if (d > 0) { out[o++] = ','; }
        for (uint8_t b = 0; b < USER_OWIRE_ROM_BYTES; ++b) {
            uint8_t v = roms[d * USER_OWIRE_ROM_BYTES + b];
            out[o++] = hexd[(v >> 4) & 0x0Fu];
            out[o++] = hexd[v & 0x0Fu];
        }
    }
    out[o] = '\0';
    SCPI_ResultMnemonic(context, (count > 0) ? out : "");
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

// *****************************************************************************
// Section: user UART (#16, epic #664) -- SYST:COMM:UART:*
//
// Reuses spi_ScpiPinToDio (-1 -> 0xFF, same sentinel) and spi_RejectTrailingParam.
// *****************************************************************************

/* Read an optional integer parameter: if SUPPLIED it must be a valid int (sets
 * *ok=false, leaving a queued DATA_TYPE error), else returns @p dflt. Avoids the
 * "invalid optional token commits anyway" class. */
static int32_t uart_ScpiOptInt(scpi_t* context, int32_t dflt, bool* ok) {
    scpi_parameter_t p;
    *ok = true;
    if (SCPI_Parameter(context, &p, FALSE)) {
        int32_t v;
        if (!SCPI_ParamToInt32(context, &p, &v)) { *ok = false; return dflt; }
        return v;
    }
    return dflt;
}

scpi_result_t SCPI_UartConfigSet(scpi_t * context) {
    int32_t rx, tx, baud;
    if (!SCPI_ParamInt32(context, &rx,   TRUE) ||
        !SCPI_ParamInt32(context, &tx,   TRUE) ||
        !SCPI_ParamInt32(context, &baud, TRUE)) {
        return SCPI_RES_ERR;   /* libscpi already pushed a parse error */
    }
    bool ok;
    int32_t data   = uart_ScpiOptInt(context, 8, &ok); if (!ok) return SCPI_RES_ERR;
    int32_t parity = uart_ScpiOptInt(context, 0, &ok); if (!ok) return SCPI_RES_ERR;
    int32_t stop   = uart_ScpiOptInt(context, 1, &ok); if (!ok) return SCPI_RES_ERR;
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;   /* rejected CONFig must not store the config */
    }
    if (rx < -1 || rx > 15 || tx < -1 || tx > 15) {
        /* Only -1 (unused) is a valid negative; reject other negatives rather
         * than silently folding them to "unused". */
        SCPI_ExecutionError(context, "UART pin index out of range (-1..15)");
        return SCPI_RES_ERR;
    }
    if (baud < 0) {
        SCPI_ExecutionError(context, "UART baud must be >= 0 (0 = default)");
        return SCPI_RES_ERR;
    }
    /* Validate data/parity/stop on the FULL int32 value, before the uint8_t
     * narrowing below -- else an out-of-range arg (e.g. parity 258) truncates
     * into a legal value (258&0xFF=2=ODD) and slips past uart_ConfigureLocked's
     * range check, silently applying the wrong setting (the #678 alias class). */
    if (data != 8 || parity < 0 || parity > 2 || (stop != 1 && stop != 2)) {
        SCPI_ExecutionError(context, "UART requires data=8, parity 0/1/2, stop 1/2");
        return SCPI_RES_ERR;
    }
    UserUartConfig_t cfg;
    cfg.rxDio    = spi_ScpiPinToDio(rx);
    cfg.txDio    = spi_ScpiPinToDio(tx);
    cfg.baudHz   = (baud == 0) ? USER_UART_DEFAULT_BAUD_HZ : (uint32_t)baud;
    cfg.dataBits = (uint8_t)data;
    cfg.parity   = (uint8_t)parity;
    cfg.stopBits = (uint8_t)stop;
    cfg.rxInv    = false;   /* set via SYST:COMM:UART:INVert */
    cfg.txInv    = false;
    const char* err = NULL;
    if (!UserUart_Configure(&cfg, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "invalid UART config");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_UartConfigGet(scpi_t * context) {
    UserUartConfig_t cfg;
    if (!UserUart_GetConfig(&cfg)) {
        SCPI_ExecutionError(context, "no UART config set");
        return SCPI_RES_ERR;
    }
    /* #948 lock order -- the UserUart_GetConfig above MUST stay ahead of this
     * take. It waits portMAX_DELAY on the UART mutex, and a concurrent
     * UART:WRITE on the OTHER transport can hold that mutex for the whole of
     * uart_WriteLocked's ~15 s low-baud timeout. Taking the 2048B shared
     * response buffer first would pin it -- and with it every other SCPI
     * command on both USB and WiFi -- for that same ~15 s: exactly the stall
     * SCPI_UartWrite below is written to avoid, reached through a peer.
     * Never wait on the UART mutex while holding the shared buffer.
     * (UserUart_IsEnabled / UserUart_GetActualBaud in the snprintf are plain
     * reads of gEnabled / gActualBaud and take no mutex, so they are safe to
     * call from under the buffer.) */
    char *buf = (char *)SCPI_ResponseBuf_Take();
    if (buf == NULL) { return SCPI_RES_ERR; }
    int rx = (cfg.rxDio == USER_UART_PIN_NONE) ? -1 : (int)cfg.rxDio;
    int tx = (cfg.txDio == USER_UART_PIN_NONE) ? -1 : (int)cfg.txDio;
    snprintf(buf, SCPI_RESPONSE_BUF_SIZE,
             "{\"Rx\":%d,\"Tx\":%d,\"Baud\":%lu,\"Data\":%d,\"Parity\":%d,"
             "\"Stop\":%d,\"RxInv\":%d,\"TxInv\":%d,\"Enabled\":%d,\"ActualBaud\":%lu}\n",
             rx, tx, (unsigned long)cfg.baudHz, (int)cfg.dataBits, (int)cfg.parity,
             (int)cfg.stopBits, (int)cfg.rxInv, (int)cfg.txInv,
             (int)UserUart_IsEnabled(), (unsigned long)UserUart_GetActualBaud());
    SCPI_ResultMnemonic(context, buf);
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

scpi_result_t SCPI_UartEnableSet(scpi_t * context) {
    int32_t on;
    if (!SCPI_ParamInt32(context, &on, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;   /* rejected ENAble must not claim pins / power the UART */
    }
    const char* err = NULL;
    bool ok = (on != 0) ? UserUart_Enable(&err) : UserUart_Disable();
    if (!ok) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "UART enable failed");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_UartEnableGet(scpi_t * context) {
    SCPI_ResultInt32(context, UserUart_IsEnabled() ? 1 : 0);
    return SCPI_RES_OK;
}

scpi_result_t SCPI_UartInvertSet(scpi_t * context) {
    int32_t rxInv, txInv;
    if (!SCPI_ParamInt32(context, &rxInv, TRUE) ||
        !SCPI_ParamInt32(context, &txInv, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;
    }
    if (!UserUart_SetInvert(rxInv != 0, txInv != 0)) {
        SCPI_ExecutionError(context, "no UART config set");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_UartInvertGet(scpi_t * context) {
    UserUartConfig_t cfg;
    if (!UserUart_GetConfig(&cfg)) {
        SCPI_ExecutionError(context, "no UART config set");
        return SCPI_RES_ERR;
    }
    /* #948 lock order -- UserUart_GetConfig above stays ahead of this take for
     * the same reason as SCPI_UartConfigGet: never wait on the UART mutex
     * (portMAX_DELAY, up to a concurrent UART:WRITE's ~15 s) while holding the
     * shared response buffer. Do not reorder. */
    char *buf = (char *)SCPI_ResponseBuf_Take();
    if (buf == NULL) { return SCPI_RES_ERR; }
    snprintf(buf, SCPI_RESPONSE_BUF_SIZE, "{\"RxInv\":%d,\"TxInv\":%d}\n",
             (int)cfg.rxInv, (int)cfg.txInv);
    SCPI_ResultMnemonic(context, buf);
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

scpi_result_t SCPI_UartWrite(scpi_t * context) {
    const char* p = NULL;
    size_t len = 0;
    if (!SCPI_ParamCharacters(context, &p, &len, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;
    }
    if (!UserUart_IsEnabled()) {
        SCPI_ExecutionError(context, "UART not enabled");
        return SCPI_RES_ERR;
    }
    /* Parse into a small stack local, NOT the shared 2048B SCPI response buffer:
     * UserUart_Write can block for seconds at low baud (yielding), and holding
     * the global scratch mutex across it would stall every OTHER SCPI command
     * on both USB and WiFi. 128 bytes stays well under the WifiTask stack budget
     * (the ">=256B must use the shared buffer" rule) -- split larger frames. */
    uint8_t tx[128];
    uint16_t n = 0;
    if (!spi_ParseHex(p, len, tx, sizeof(tx), &n)) {
        SCPI_ExecutionError(context, "UART:WRITE: bad hex (even digits, <=128 bytes)");
        return SCPI_RES_ERR;
    }
    if (!UserUart_Write(tx, n)) {
        SCPI_ExecutionError(context, "UART write timeout (TX not configured?)");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_UartRead(scpi_t * context) {
    int32_t maxN;
    if (!SCPI_ParamInt32(context, &maxN, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;
    }
    if (!UserUart_IsEnabled()) {
        SCPI_ExecutionError(context, "UART not enabled");
        return SCPI_RES_ERR;
    }
    /* #948: read into a stack local FIRST and take the shared response buffer
     * only afterwards, for the hex expansion. UserUart_Read waits
     * portMAX_DELAY on the UART mutex, and a concurrent UART:WRITE on the
     * OTHER transport can hold that mutex for the whole of uart_WriteLocked's
     * ~15 s low-baud timeout. Reading into the shared buffer (as this used to)
     * meant holding the 2048B scratch across that wait, stalling every other
     * SCPI command on both USB and WiFi -- the read-side twin of the hazard
     * SCPI_UartWrite above avoids by parsing into its own 128 B local.
     *
     * Stack budget for the 256 B local. The #347 rule ("a SCPI callback
     * needing >=256 B of scratch uses the shared buffer, not a stack local")
     * sits exactly at this size, so the math is stated rather than assumed.
     * The smaller of the two tasks that dispatch SCPI is app_WifiTask: 1500
     * words = 6000 B, measured peak 780 words = 3120 B, so ~2880 B of
     * headroom; 256 B + frame is ~9 % of that (new worst case ~850 of 1500
     * words). app_USBDeviceTask (3072 words, peak 1290) is unaffected. For
     * scale, SCPI_LANSettingsSave/Load in this same file already place an
     * ~800 B DaqifiSettings local on those same stacks. What the #347 rule
     * actually targets -- the response-sized allocation, here the
     * 2*256+1 = 513 B hex expansion and the 2048B buffer behind it -- still
     * lives in the shared buffer. Do not grow this local: the clamp below is
     * tied to sizeof(rx), and uart_ReadLocked bounds its writes by the maxLen
     * it is handed, so `got <= sizeof(rx)` holds by construction. */
    uint8_t rx[256];
    if (maxN < 0) { maxN = 0; }
    if (maxN > (int32_t)sizeof(rx)) { maxN = (int32_t)sizeof(rx); }
    uint16_t got = UserUart_Read(rx, (uint16_t)maxN);
    char *out = (char *)SCPI_ResponseBuf_Take();
    if (out == NULL) { return SCPI_RES_ERR; }
    static const char hexd[] = "0123456789ABCDEF";
    for (uint16_t i = 0; i < got; ++i) {
        out[2 * i]     = hexd[(rx[i] >> 4) & 0x0Fu];
        out[2 * i + 1] = hexd[rx[i] & 0x0Fu];
    }
    out[2 * got] = '\0';
    SCPI_ResultMnemonic(context, out);          /* raw hex of the RX bytes */
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

scpi_result_t SCPI_UartCount(scpi_t * context) {
    /* #948: sample both counters BEFORE taking the shared response buffer.
     * UserUart_RxPending waits portMAX_DELAY on the UART mutex, and a
     * concurrent UART:WRITE on the OTHER transport can hold that mutex for the
     * whole of uart_WriteLocked's ~15 s low-baud timeout -- calling it from
     * inside the snprintf below held the 2048B shared scratch across that
     * wait, stalling every other SCPI command on both USB and WiFi. Never wait
     * on the UART mutex while holding the shared buffer.
     * (UserUart_RxOverflowCount is a plain 32-bit read and takes no mutex; it
     * is hoisted alongside its pair only to keep the two samples adjacent --
     * argument evaluation order inside the old snprintf was unspecified
     * anyway, so nothing about the reported pair changes.) */
    unsigned      pending  = (unsigned)UserUart_RxPending();
    unsigned long overflow = (unsigned long)UserUart_RxOverflowCount();
    char *buf = (char *)SCPI_ResponseBuf_Take();
    if (buf == NULL) { return SCPI_RES_ERR; }
    snprintf(buf, SCPI_RESPONSE_BUF_SIZE, "{\"Pending\":%u,\"Overflow\":%lu}\n",
             pending, overflow);
    SCPI_ResultMnemonic(context, buf);
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

// *****************************************************************************
// Section: user I2C (#15, epic #664) -- SYST:COMM:I2C:*
//
// PCA9516A hub on I2C2 (RA2/RA3); segments land on DIO8-11. Reuses
// spi_ParseHex / spi_RejectTrailingParam and the shared response buffer.
// *****************************************************************************

scpi_result_t SCPI_I2cEnableSet(scpi_t * context) {
    int32_t en;
    if (!SCPI_ParamInt32(context, &en, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;
    }
    const char* err = NULL;
    bool ok = (en != 0) ? UserI2c_Enable(&err) : UserI2c_Disable();
    if (!ok) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "I2C enable failed");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_I2cEnableGet(scpi_t * context) {
    SCPI_ResultInt32(context, UserI2c_IsEnabled() ? 1 : 0);
    return SCPI_RES_OK;
}

scpi_result_t SCPI_I2cSegmentSet(scpi_t * context) {
    int32_t seg, on;
    if (!SCPI_ParamInt32(context, &seg, TRUE) ||
        !SCPI_ParamInt32(context, &on, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;
    }
    if (seg < 1 || seg > (int32_t)USER_I2C_SEGMENT_COUNT) {
        SCPI_ExecutionError(context, "I2C segment must be 1 or 2");
        return SCPI_RES_ERR;
    }
    const char* err = NULL;
    if (!UserI2c_SetSegment((uint8_t)seg, on != 0, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "I2C segment set failed");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_I2cSegmentGet(scpi_t * context) {
    int32_t seg;
    if (!SCPI_ParamInt32(context, &seg, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;
    }
    bool on = false;
    if (seg < 1 || seg > (int32_t)USER_I2C_SEGMENT_COUNT ||
        !UserI2c_GetSegment((uint8_t)seg, &on)) {
        SCPI_ExecutionError(context, "I2C segment must be 1 or 2");
        return SCPI_RES_ERR;
    }
    SCPI_ResultInt32(context, on ? 1 : 0);
    return SCPI_RES_OK;
}

scpi_result_t SCPI_I2cFreqSet(scpi_t * context) {
    int32_t hz;
    if (!SCPI_ParamInt32(context, &hz, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;
    }
    if (hz < 0) {
        SCPI_ExecutionError(context, "I2C frequency must be > 0");
        return SCPI_RES_ERR;
    }
    const char* err = NULL;
    if (!UserI2c_SetFrequency((uint32_t)hz, &err)) {
        SCPI_ExecutionError(context, (err != NULL) ? err : "I2C frequency rejected");
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_I2cFreqGet(scpi_t * context) {
    char *buf = (char *)SCPI_ResponseBuf_Take();
    if (buf == NULL) { return SCPI_RES_ERR; }
    snprintf(buf, SCPI_RESPONSE_BUF_SIZE, "{\"Freq\":%lu,\"ActualFreq\":%lu}\n",
             (unsigned long)UserI2c_GetFrequency(),
             (unsigned long)UserI2c_GetActualFrequency());
    SCPI_ResultMnemonic(context, buf);
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

scpi_result_t SCPI_I2cScan(scpi_t * context) {
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;
    }
    if (!UserI2c_IsEnabled()) {
        SCPI_ExecutionError(context, "I2C not enabled");
        return SCPI_RES_ERR;
    }
    uint8_t *buf = SCPI_ResponseBuf_Take();
    if (buf == NULL) { return SCPI_RES_ERR; }
    uint8_t *alist = buf;                          /* [0..127]    */
    char    *out   = (char *)(buf + 128);          /* [128..2047] */
    uint8_t n = UserI2c_Scan(alist, USER_I2C_MAX_SCAN_DEVICES);
    int off = 0;
    out[0] = '\0';
    for (uint8_t i = 0; i < n; ++i) {
        off += snprintf(out + off, (SCPI_RESPONSE_BUF_SIZE - 128) - off,
                        "%s0x%02X", (i > 0) ? "," : "", (unsigned)alist[i]);
    }
    /* Raw comma list (empty if nothing ACKed) -- the client parses it directly. */
    SCPI_ResultMnemonic(context, out);
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

scpi_result_t SCPI_I2cTransfer(scpi_t * context) {
    int32_t addr, nread;
    const char* wp = NULL;
    size_t wplen = 0;
    if (!SCPI_ParamInt32(context, &addr, TRUE) ||
        !SCPI_ParamCharacters(context, &wp, &wplen, TRUE) ||
        !SCPI_ParamInt32(context, &nread, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (spi_RejectTrailingParam(context)) {
        return SCPI_RES_ERR;
    }
    if (addr < 0 || addr > 0x7F) {
        SCPI_ExecutionError(context, "I2C address must be 0..0x7F");
        return SCPI_RES_ERR;
    }
    if (nread < 0 || nread > 256) {
        SCPI_ExecutionError(context, "I2C nRead must be 0..256");
        return SCPI_RES_ERR;
    }
    if (!UserI2c_IsEnabled()) {
        SCPI_ExecutionError(context, "I2C not enabled");
        return SCPI_RES_ERR;
    }
    uint8_t *buf = SCPI_ResponseBuf_Take();
    if (buf == NULL) { return SCPI_RES_ERR; }
    uint8_t *wbuf = buf;                    /* [0..255]    */
    uint8_t *rbuf = buf + 256;              /* [256..511]  */
    char    *out  = (char *)(buf + 512);    /* [512..2047] */
    uint16_t wn = 0;
    /* An empty write ("") is a pure read; non-empty must be valid hex. */
    if (wplen > 0u && !spi_ParseHex(wp, wplen, wbuf, 256u, &wn)) {
        SCPI_ResponseBuf_Give();
        SCPI_ExecutionError(context, "I2C:TRAN: bad hex write (even digits, <=256 bytes)");
        return SCPI_RES_ERR;
    }
    const char* err = NULL;
    if (!UserI2c_Transfer((uint8_t)addr, (wn > 0u) ? wbuf : NULL, wn,
                          (nread > 0) ? rbuf : NULL, (uint16_t)nread, &err)) {
        SCPI_ResponseBuf_Give();
        SCPI_ExecutionError(context, (err != NULL) ? err : "I2C transfer failed");
        return SCPI_RES_ERR;
    }
    static const char hexd[] = "0123456789ABCDEF";
    for (int32_t i = 0; i < nread; ++i) {
        out[2 * i]     = hexd[(rbuf[i] >> 4) & 0x0Fu];
        out[2 * i + 1] = hexd[rbuf[i] & 0x0Fu];
    }
    out[2 * nread] = '\0';
    SCPI_ResultMnemonic(context, out);
    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANSettingsSave(scpi_t * context) {
    wifi_manager_settings_t * pWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    DaqifiSettings daqifiSettings;
    WifiSettingsStage_Snapshot(&daqifiSettings.settings.wifi, pWifiSettings);  // #1347
    daqifiSettings.type = DaqifiSettings_Wifi;
    if (!daqifi_settings_SaveToNvm(&daqifiSettings)) {
        return SCPI_RES_ERR;
    }

    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANSettingsLoad(scpi_t * context) {
    bool applySettings = false;
    int param1;
    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    /* #876: reject an unparseable argument before any NVM read or apply --
     * contract at SCPI_OptionalParamInt32. */
    switch (SCPI_OptionalParamInt32(context, &param1)) {
        case SCPI_OPT_BAD:
            return SCPI_RES_ERR;
        case SCPI_OPT_PRESENT:
            applySettings = (bool) param1;
            break;
        case SCPI_OPT_ABSENT:
        default:
            break;
    }

    DaqifiSettings daqifiSettings;
    daqifiSettings.type = DaqifiSettings_Wifi;
    if (!daqifi_settings_LoadFromNvm(
            daqifiSettings.type,
            &daqifiSettings)) {
        return SCPI_RES_ERR;
    }

    if (applySettings) {
        // #425: the gated update (and REINIT) is wifi_manager_UpdateNetworkSettings'.
        // It writes only the LIVE copy; #1347: stage the same struct into the
        // RUNTIME copy (getters, APPLY, SAVE) once the update returned true, from
        // this handler's own struct (the WiFi task can rewrite LIVE ssid/host),
        // keeping runtime's MAC. A rejected/rolled-back call leaves runtime as is.
        // Whole against the other protected copies only, not the setters; APPLY's
        // runtime->live copy in UpdateNetworkSettings stays unprotected (see header).
        if (!WifiSettingsStage_ApplyThenStage(pRunTimeWifiSettings,
                &daqifiSettings.settings.wifi,
                wifi_manager_UpdateNetworkSettings)) {
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        }
    } else {
        // No apply requested -- just stage in runtime so callers can inspect /
        // edit before a future APPLY.
        WifiSettingsStage_Overwrite(pRunTimeWifiSettings, &daqifiSettings.settings.wifi);
    }

    return SCPI_RES_OK;
}

scpi_result_t SCPI_LANSettingsFactoryLoad(scpi_t * context) {
    bool applySettings = false;
    int param1;
    wifi_manager_settings_t * pRunTimeWifiSettings = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    /* #876: reject an unparseable argument before any NVM read or apply --
     * contract at SCPI_OptionalParamInt32. */
    switch (SCPI_OptionalParamInt32(context, &param1)) {
        case SCPI_OPT_BAD:
            return SCPI_RES_ERR;
        case SCPI_OPT_PRESENT:
            applySettings = (bool) param1;
            break;
        case SCPI_OPT_ABSENT:
        default:
            break;
    }

    DaqifiSettings daqifiSettings;
    memset(&daqifiSettings, 0, sizeof daqifiSettings);  /* #1347: LoadFactoryDeafult leaves some fields unset */
    daqifiSettings.type = DaqifiSettings_Wifi;
    if (!daqifi_settings_LoadFactoryDeafult(
            daqifiSettings.type,
            &daqifiSettings)) {
        return SCPI_RES_ERR;
    }

    if (applySettings) {
        // #425/#1347: see SCPI_LANSettingsLoad -- gated update, then stage runtime.
        if (!WifiSettingsStage_ApplyThenStage(pRunTimeWifiSettings,
                &daqifiSettings.settings.wifi,
                wifi_manager_UpdateNetworkSettings)) {
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            return SCPI_RES_ERR;
        }
    } else {
        WifiSettingsStage_Overwrite(pRunTimeWifiSettings, &daqifiSettings.settings.wifi);
    }

    return SCPI_RES_OK;
}


scpi_result_t SCPI_LANHostnameGet(scpi_t * context) {
    wifi_manager_settings_t *pWifi = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    const char *host = (pWifi != NULL && pWifi->hostName[0] != '\0')
            ? pWifi->hostName
            : DEFAULT_NETWORK_HOST_NAME;
    SCPI_LANStringGetImpl(context, host);
    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Enable/disable automatic WiFi power-save (#29).
 *
 * `SYST:COMM:LAN:PSave <0|1>` -- 1 lets the WiFi manager drop the WINC into
 * its light auto power-save mode while associated as a STA but idle; 0
 * forces full power at all times.  Runtime-only (not persisted to NVM).
 */
scpi_result_t SCPI_LANPowerSaveSet(scpi_t * context) {
    int param1;
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (param1 != 0 && param1 != 1) {
        /* Match the LAN sibling setters (POWer/HIDden): documented 0|1 only. */
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    wifi_manager_SetPowerSaveEnabled(param1 != 0);
    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Query WiFi power-save state (#29).
 *
 * Returns "<enabled>,<appliedMode>" where enabled is 0/1 and appliedMode is
 * the WDRV_WINC_PS_MODE value currently in force (0 = full power / OFF, or
 * -1 when the WiFi driver is not open).
 */
scpi_result_t SCPI_LANPowerSaveGet(scpi_t * context) {
    SCPI_ResultInt32(context, wifi_manager_GetPowerSaveEnabled() ? 1 : 0);
    SCPI_ResultInt32(context, wifi_manager_GetPowerSaveMode());
    return SCPI_RES_OK;
}

/**
 * SCPI Callback: Set the TCP console idle timeout in seconds (#663).
 *
 * A connected TCP console client with no RX or TX for this long is closed
 * (connect-and-never-send DoS guard). 0 disables the watchdog. Runtime-only.
 * A streaming client is continuously TX-active, so it is never idle and is
 * never torn down by this timeout.
 */
scpi_result_t SCPI_LANIdleTimeoutSet(scpi_t * context) {
    int param1;
    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    // #676 gate: bound the range. seconds * configTICK_RATE_HZ (1000) is a
    // 32-bit tick multiply, so values >= ~4.29M s silently wrap (and multiples
    // of 2^29 s wrap to exactly 0 = "disabled", inverting the query). Cap at a
    // generous 24 h -- far beyond any real console idle timeout -- mirroring the
    // bounded SCPI_SetTransportGrace setter. 0 = off.
    if (param1 < 0 || param1 > SYST_LAN_IDLE_TIMEOUT_MAX_SEC) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    wifi_manager_SetConsoleIdleTimeout((uint32_t)param1);
    return SCPI_RES_OK;
}

/** SCPI Callback: Query the TCP console idle timeout in seconds (0=off, #663). */
scpi_result_t SCPI_LANIdleTimeoutGet(scpi_t * context) {
    SCPI_ResultUInt32(context, wifi_manager_GetConsoleIdleTimeout());
    return SCPI_RES_OK;
}