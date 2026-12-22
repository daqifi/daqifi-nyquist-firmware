#ifndef _WIFI_MANAGER_H
#define	_WIFI_MANAGER_H

#include <stdlib.h>
#include <string.h>

// Harmony
#include "configuration.h"
#include "definitions.h"
#include "wifi_tcp_server.h"
#ifdef	__cplusplus
extern "C" {
#endif
#define WIFI_MANAGER_DNS_CLIENT_MAX_HOSTNAME_LEN HOSTNAME_MAX_SIZE
#define WIFI_MANAGER_CHIP_INFO_FW_VERSION_MAX_SIZE 20
#define WIFI_MANAGER_CHIP_INFO_FW_BUILD_DATE

    /* UDP port the device listens on for discovery broadcasts.
     * Used by the capability rollup so clients know where to send
     * announce packets without hardcoding the value themselves. */
#define WIFI_MANAGER_UDP_LISTEN_PORT             ((uint16_t)30303)

    typedef enum {
        WIFI_MANAGER_NETWORK_MODE_STA = 1,
        WIFI_MANAGER_NETWORK_MODE_AP = 4
    } wifi_manager_networkMode_t;

    typedef enum {
        // DAQiFi defines 0 = OPEN
        WIFI_MANAGER_SECURITY_MODE_OPEN,
        // DAQiFi defines 1 = WEP_40 which is now deprecated
        WIFI_MANAGER_SECURITY_MODE_WEP_40,
        // DAQiFi defines 2 = WEP_104 which is now deprecated
        WIFI_MANAGER_SECURITY_MODE_WEP_104,
        // DAQiFi defines 3 = WPA_AUTO_WITH_PASS_PHRASE
        WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE,
        // DAQiFi defines 4 = WIFI_API_SEC_WPA_DEPRECATED - keeping for backwards compatibility
        WIFI_MANAGER_SECURITY_MODE_WPA_DEPRECATED,
        // DAQiFi defines 5 = 802_1X
        WIFI_MANAGER_SECURITY_MODE_802_1X,
        // DAQiFi defines 6 = SECURITY_WPS_PUSH_BUTTON which is now deprecated
        WIFI_MANAGER_SECURITY_MODE_WPS_PUSH_BUTTON,
        // DAQiFi defines 7 = SECURITY_WPS_PIN which is now deprecated
        WIFI_MANAGER_SECURITY_MODE_SEC_WPS_PIN,
        // DAQiFi defines 8 = WDRV_WINC_AUTH_TYPE_802_1X_MSCHAPV2
        WIFI_MANAGER_SECURITY_MODE_SEC_802_1X_MSCHAPV2,
        // DAQiFi defines 9 = WDRV_WINC_AUTH_TYPE_802_1X_TLS
        WIFI_MANAGER_SECURITY_MODE_SEC_802_1X_TLS
    } wifi_manager_securityMode_t;

    typedef union {
        uint32_t Val;
        uint16_t w[2];
        uint8_t v[4];
    } wifi_manager_ipv4Addr_t;

    /**
     * Stores the wifi settings
     */
    typedef struct sWifiSettings {
        /**
         * Toggles the power mode
         */
        bool isEnabled;
        /**
         * #29: user's WiFi power-save opt-out, persisted with the LAN settings
         * (SYST:COMM:LAN:SAVE memcpys this whole struct to NVM). INVERTED so
         * the NVM default (0/false — also the only value pre-#29 firmware ever
         * wrote in this slot) means power-save ENABLED: the feature ships
         * default-on with zero NVM migration.
         *
         * REPURPOSES the deprecated isWifiFirmwareUpdateModeEnabled slot (same
         * offset/size — NVM layout unchanged). That flag was dead: FW-update
         * mode moved to state-machine flags and boot forced it false since.
         */
        bool powerSaveDisabled;
        /**
         * One of:
         *  WIFI_MANAGER_NETWORK_MODE_STA = 1,
         *  WIFI_MANAGER_NETWORK_MODE_AP = 4
         */
        wifi_manager_networkMode_t networkMode;

        /**
         * The network ssid
         */
        char ssid[WDRV_WINC_MAX_SSID_LEN + 1];

        /**
         * The board hostname
         */
        char hostName[WIFI_MANAGER_DNS_CLIENT_MAX_HOSTNAME_LEN + 1];

        /**
         * The network signal strength (RSSI as percentage 0-100)
         */
        uint8_t rssi_percent;

        /**
         * One of:
         * 
         * WIFI_MANAGER_SECURITY_MODE_OPEN,
         * WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE,
         *  
         */
        wifi_manager_securityMode_t securityMode;

        /**
         * The length of the passkey
         */
        uint8_t passKeyLength;

        /**
         * The passkey for the given security type
         */
        uint8_t passKey[WDRV_WINC_PSK_LEN + 1];

        /**
         * The MAX Address
         */
        WDRV_WINC_MAC_ADDR macAddr;

        /**
         * The ip address
         */
        wifi_manager_ipv4Addr_t ipAddr;

        /**
         * The ip mask
         */
        wifi_manager_ipv4Addr_t ipMask;

        /**
         * The ip gateway
         */
        wifi_manager_ipv4Addr_t gateway;

        /**
         * The port to open for incoming TCP connections
         */
        uint16_t tcpPort;

        /**
         * AP-mode SSID visibility (#45). When true the soft-AP SSID is
         * hidden/cloaked (not broadcast in beacons); when false (default)
         * the SSID is broadcast normally. Appended at the end of the struct
         * to preserve the NVM offsets of the existing fields.
         */
        bool ssidHidden;

    } wifi_manager_settings_t;

    typedef struct {
        uint32_t chipID;
        char frimwareVersion[WIFI_MANAGER_CHIP_INFO_FW_VERSION_MAX_SIZE + 1];
        char BuildDate[sizeof (__DATE__)];
        char BuildTime[sizeof (__TIME__)];
    } wifi_manager_chipInfo_t;

    /**
     * WiFi module status enumeration
     */
    typedef enum {
        WIFI_STATUS_DISABLED = 0,   // WiFi disabled/not initialized
        WIFI_STATUS_DISCONNECTED,    // WiFi enabled but not connected
        WIFI_STATUS_CONNECTED        // WiFi connected and active
    } wifi_status_t;

    /**
     * @brief Get the current WiFi module status
     * 
     * Returns the current state of the WiFi module including whether it's
     * disabled, disconnected, or connected.
     * 
     * @return wifi_status_t indicating current WiFi state
     */
    wifi_status_t wifi_manager_GetWiFiStatus(void);

    /**
     * @brief Check if WiFi is currently connected
     * 
     * @return true if WiFi is in CONNECTED state, false otherwise
     */
    bool wifi_manager_IsWiFiConnected(void);

    /** Buffer size wifi_manager_ReportedName needs: "DAQiFi-XXXX" + NUL. */
#define WIFI_MANAGER_REPORTED_NAME_LEN 12

    /**
     * @brief The name to report for a runtime SSID or host name (#1351).
     *
     * A value of exactly the default "DAQiFi" is never what the WINC uses: its
     * next start appends the MAC suffix. It is reported as that name,
     * "DAQiFi-XXXX", written to @p buf, or as "" while the MAC has not been
     * read since boot (#1266). Any other value is returned unchanged.
     *
     * @param buf    at least WIFI_MANAGER_REPORTED_NAME_LEN bytes; used only
     *               for the suffixed form
     * @return @p name, @p buf or "" -- never NULL
     */
    const char *wifi_manager_ReportedName(const char *name, char *buf, size_t bufLen);

    /**
     * Fine-grained WiFi link state (#951).
     *
     * A strict REFINEMENT of wifi_status_t, not a replacement. DISABLED and
     * CONNECTED mean exactly what wifi_manager_GetWiFiStatus() means by
     * WIFI_STATUS_DISABLED / WIFI_STATUS_CONNECTED; the four remaining values
     * subdivide the single WIFI_STATUS_DISCONNECTED bucket, which used to
     * collapse "the WINC never finished bring-up" onto "the soft-AP is up and
     * beaconing, just idle" -- indistinguishable on the SCPI surface until now.
     *
     * wifi_manager_GetWiFiStatus() is implemented as a projection OF this enum
     * (see the mapping in wifi_manager.c), so the two surfaces cannot drift.
     *
     * Published on the wire, as a bare mnemonic, by
     * SYSTem:COMMunicate:LAN:CONnected? (SCPILAN.c SCPI_LANConnectedGet) --
     * except WIFI_LINK_STATE_DISABLED, which that query refuses with -200
     * rather than reporting, the same as every other LAN getter.
     */
    typedef enum {
        /** WiFi off in settings, or the driver is deinitialised
         *  (WIFI_STATE_DEINIT / unknown m2m state). */
        WIFI_LINK_STATE_DISABLED = 0,
        /** WIFI_STATE_INIT and the WINC driver's own status is not an error:
         *  bring-up is in progress and still expected to make progress. */
        WIFI_LINK_STATE_INIT,
        /** A VALID module object whose WDRV_WINC_Status() is negative (any
         *  negative status, not just SYS_STATUS_ERROR). Raised from TWO m2m
         *  states: WIFI_STATE_INIT, and WIFI_STATE_START with neither
         *  connection flag set -- the latter is where a LATE
         *  m2m_wifi_init_start() failure lands, because that function assigns
         *  START before the firmware-version read. Either way the chip answers
         *  SPI (nm_drv_init_hold succeeded) but m2m_wifi_init_start never
         *  completed, so the manager's INIT handler re-queues
         *  WIFI_MANAGER_EVENT_INIT roughly every 10 ms for as long as the board
         *  is powered, never starting AP or STA. This does NOT self-clear.
         *
         *  Validity is load-bearing: the status call also reports an error for
         *  an INVALID object, and both REINIT and the FW-update teardown park
         *  one briefly on a healthy board. */
        WIFI_LINK_STATE_INIT_FAULT,
        /** WIFI_STATE_START with neither an AP started nor a STA association:
         *  a STA that has not associated yet, or an AP whose WDRV_WINC_APStart
         *  has not (or will never) complete. */
        WIFI_LINK_STATE_NO_LINK,
        /** WIFI_STATE_START, AP_STARTED set, and NEITHER a recorded station
         *  association NOR a connected TCP client: the soft-AP is up and
         *  beaconing, with nobody on it.
         *
         *  An earlier revision of this comment said only "no TCP client".
         *  That was wrong and an adversarial audit of PR #1044 caught it: a
         *  station that merely ASSOCIATES to our soft-AP raises
         *  WIFI_MANAGER_STATE_FLAG_STA_CONNECTED (ApEventCallback runs only
         *  in AP mode, and the handler for the event it queues sets that
         *  same flag), which GetLinkState tests first -- so an
         *  associated station reads CONNECTED, not AP_IDLE, with no TCP
         *  session anywhere. The flag behaviour predates #951; the promise
         *  did not, which is why the promise is what changed. */
        WIFI_LINK_STATE_AP_IDLE,
        /** A peer is attached: a STA association to an AP, or a station
         *  associated to our soft-AP. An active TCP client on our soft-AP
         *  also reaches this through the AP branch's own fallback, which is
         *  reachable when the association flag is clear (the association
         *  event is queued and its enqueue result is not checked, while the
         *  accepted socket is published independently).
         *
         *  Deliberately NOT "an AP client has opened TCP": see AP_IDLE above.
         *  Identical condition to WIFI_STATUS_CONNECTED.
         *
         *  CAVEAT, #1060: can still read CONNECTED with no peer attached,
         *  because the association flag behind it is event-latched rather
         *  than a live measurement. Closed: the AP->STA APPLY path #1060 was
         *  filed for (that branch now resets the flag before tearing the AP
         *  down), and a stale association event queued across a mode switch
         *  or teardown (dropped when consumed, instead of re-setting the
         *  flag). Still open, by code reading: an in-place soft-AP restart
         *  never clears the flag, so a station that was associated before it
         *  and does not come back leaves CONNECTED standing -- see
         *  wifi_manager_GetLinkState(). Keep the caveat until no such path is
         *  left. */
        WIFI_LINK_STATE_CONNECTED
    } wifi_link_state_t;

    /**
     * @brief Get the fine-grained WiFi link state (#951).
     *
     * Read-only and strictly non-blocking (no WINC round-trip, no wait): safe
     * from the USB SCPI task (priority 7) and from app_WifiTask itself (TCP
     * SCPI) -- the same contexts wifi_manager_GetWiFiStatus() already serves.
     *
     * @return wifi_link_state_t describing the current state
     */
    wifi_link_state_t wifi_manager_GetLinkState(void);

    /** Returned by wifi_manager_GetActiveNetworkMode() when no mode is up.
     *  Deliberately 0: SCPI_LANNetModeSet accepts only 1 (STA) and 4 (AP) and
     *  rejects everything else with -224, so 0 cannot collide with a mode a
     *  client could ever have staged. */
#define WIFI_MANAGER_NETWORK_MODE_NONE  ((wifi_manager_networkMode_t) 0)

    /**
     * @brief Get the network mode the radio is ACTUALLY running (#1186).
     *
     * SYSTem:COMMunicate:LAN:NETType? reports the STAGED runtime setting --
     * what APPLY would bring up next -- so it cannot answer "is this board an
     * AP or a STA right now?". This answers that.
     *
     * ⭐ DERIVED LIVE FROM TWO SOURCES, WITH NO CACHED MODE STATE OF OUR OWN:
     * the board power state, and the vendor driver's own
     * WDRV_WINC_OperatingModeGet(). Nothing here is maintained by this module,
     * so there is nothing that can fall out of step with the radio.
     *
     * ⛔ That is a deliberate replacement, not the original design. Revisions
     * r1-r5 derived this from the AP_STARTED/STA_STARTED bring-up flags plus a
     * latch tracking "a teardown is pending", and FIVE audit rounds found five
     * different ways for that latch to desynchronise -- the last of them
     * fatal to the whole approach, because a teardown already dequeued and
     * running is not IN the queue being tracked. The implementation comment
     * lists all five. Do not reintroduce a cached mode bit here.
     *
     * @return WIFI_MANAGER_NETWORK_MODE_AP, WIFI_MANAGER_NETWORK_MODE_STA, or
     *         WIFI_MANAGER_NETWORK_MODE_NONE when nothing is up. Callers must
     *         handle NONE rather than folding it into either mode.
     *
     * ⚠ Two readings worth knowing, both documented at the implementation:
     * a STA that cannot associate reads STA for as long as it retries (which
     * is true -- it is configured for STA and retrying), and ~100 ms of AP
     * bring-up reads STA before the driver's own flag flips (the one false
     * reading, bounded and self-correcting).
     *
     * Read-only and strictly non-blocking -- one BoardData read and one
     * vendor call, no WINC round-trip and no lock, the same contract as
     * wifi_manager_GetLinkState().
     */
    wifi_manager_networkMode_t wifi_manager_GetActiveNetworkMode(void);

    /**
     * @brief Initializes the WiFi manager and its state machine.
     * 
     * Sets up the event queue, initializes WiFi settings, and prepares the system to handle WiFi events.
     * 
     * @param[in] pSettings Pointer to the WifiSettings structure containing network configuration.
     * 
     * @return True if initialization is successful, false otherwise.
     */
    bool wifi_manager_Init(wifi_manager_settings_t* settings);

    /**
     * @brief Boot-time defensive zero-init of file-static module state.
     *
     * Called once from app_freertos.c BEFORE the scheduler starts and
     * before the WiFi task can run. Zeroes module-level state (state
     * machine context, FreeRTOS handles, RSSI flags, etc.) so retained
     * RAM (kseg0 best-fit `.bss.*` outside `_bss_begin..end`) cannot
     * leak across MCLR / IPE flash. See #409.
     *
     * Distinct from `wifi_manager_Init`, which is re-entrant and runs
     * after the scheduler is up.
     */
    void wifi_manager_BootInit(void);
    /**
     * @brief Reads the Wi-Fi chip information and populates the provided structure.
     *
     * This function retrieves the chip ID, firmware version, build date, and build time
     * from the Wi-Fi firmware and stores them into the `wifi_manager_chipInfo_t` structure
     * pointed to by `pChipInfo`.
     *
     * @param[out] pChipInfo Pointer to a `wifi_manager_chipInfo_t` structure where the chip information will be stored.
     *
     * @return `true` if the chip information was successfully read and stored; `false` otherwise.
     *
     * @note This function will return `false` if the Wi-Fi manager has not been initialized
     *       or if `pChipInfo` is `NULL`.
     */
    bool wifi_manager_GetChipInfo(wifi_manager_chipInfo_t *pChipInfo);
    /**
     * @brief Deinitializes the WiFi manager.
     * 
     * Disables WiFi operations and cleans up resources. Ensures the board is powered on before deinitializing.
     * 
     * @return True if deinitialization is successful, false otherwise.
     */
    bool wifi_manager_Deinit();

    /**
     * @brief #334: Deep power-down the WINC1500 chip for battery savings.
     *
     * Unlike wifi_manager_Deinit (which leaves the chip powered-but-idle
     * because nm_reset ends with CHIP_EN HIGH), this drives CHIP_EN and
     * RESET_N LOW so the WINC enters shutdown mode drawing only its
     * quiescent current. Only the WINC is affected — USB/SD streaming, ADC
     * and power management continue running. Reverse with
     * wifi_manager_PowerOn. Non-blocking (queues the DEINIT event).
     *
     * @return True on success, false if WiFi settings not initialized.
     */
    bool wifi_manager_PowerOff(void);

    /**
     * @brief #334: Bring the WINC1500 back up after wifi_manager_PowerOff.
     *
     * Clears the deep-power-down latch, re-enables WiFi and queues INIT; the
     * driver's own init path drives CHIP_EN/RESET_N back HIGH. Full bring-up
     * (re-init + reassoc + DHCP) takes ~1-2 s+.
     *
     * @return True on success, false if WiFi settings not initialized.
     */
    bool wifi_manager_PowerOn(void);

    /**
     * @brief #334: Query the WINC deep-power-down state.
     *
     * @return True if the WINC is held in deep power-down (CHIP_EN low),
     *         false if it is powered/available.
     */
    bool wifi_manager_IsPoweredOff(void);

    /**
     * @brief #334: Query whether WiFi is currently enabled (user setting).
     *
     * Reads the live pWifiSettings->isEnabled. Used by the power-state
     * machine to remember whether to bring WiFi back up when the device
     * leaves STANDBY (it is captured BEFORE the deep-power-down teardown,
     * which clears isEnabled in wifi_manager_Deinit).
     *
     * @return True if WiFi is enabled, false if disabled or not yet init.
     */
    bool wifi_manager_IsEnabled(void);

    /**
     * @brief Hardware reset the WINC chip (true GPIO reset).
     *
     * Disables WiFi and queues the DEINIT event (toggles CHIP_EN /
     * RESET_N GPIOs via wifi_manager_FixWincResetState).  After 2 s
     * settle, wifi_manager_ProcessState re-enables and queues INIT —
     * see gWifiReinitDeadlineTick.
     *
     * Non-blocking — works whether called from app_WifiTask itself
     * (TCP SCPI dispatch path post-#353) or from another task.
     *
     * This is the only software path that drives a real WINC hardware
     * reset. APPLY's REINIT path is a soft restart only (see comment
     * near wifi_manager.c:867 explaining the Microchip driver bug).
     *
     * Use to recover a wedged outbound TCP stack (#383): symptoms are
     * ICMP ping still works but TCP connect() from MCU times out.
     *
     * Returns immediately. Full recovery (DEINIT + 2 s settle +
     * reassoc + DHCP) takes ~20 s — poll SYST:COMM:LAN:ADDR? to
     * confirm.
     *
     * Refused while WiFi is off by request -- powered off (LAN:POWer 0)
     * or disabled with no reset already in flight -- so no caller can
     * bring WiFi back against an explicit power-off (#881).
     *
     * @return True when the reset is armed and queued; false if WiFi
     *         settings are not initialized, WiFi is off by request, or
     *         DEINIT could not be queued.
     */
    bool wifi_manager_HardReset(void);

    /**
     * @brief Updates the WiFi network settings.
     * 
     * Changes the current WiFi configuration and reinitializes the WiFi manager with the updated settings.
     * 
     * @param[in] pSettings Pointer to the updated WifiSettings structure.
     * 
     * @return True if the settings update is successful, false otherwise.
     */
    bool wifi_manager_UpdateNetworkSettings(wifi_manager_settings_t* pSettings);


    /**
     * @brief Processes the current state of the WiFi manager.
     *
     * Handles queued events and processes the WiFi state machine, including TCP and UDP operations,
     * and serial bridge communication if WiFi firmware update mode is active.
     */
    void wifi_manager_ProcessState();

    /**
     * @brief Same as wifi_manager_ProcessState, but skips draining
     *        deferred TCP rx (SCPI dispatch).
     *
     * For use ONLY from inside a SCPI handler that needs to actively
     * pump WiFi lifecycle (e.g. drive WIFI_MANAGER_EVENT_DEINIT
     * forward without deadlocking the WifiTask).  Skipping the TCP
     * rx drain prevents nested SCPI_Input() on the same scpiContext
     * when the outer SCPI command itself arrived over TCP.  Queued
     * TCP rx remains pending and is drained by the next normal
     * WifiTask iteration after the SCPI handler returns.
     */
    void wifi_manager_ProcessStateNoTcpRx(void);

    /**
     * @brief Gets the available free size in the write buffer.
     * 
     * Checks the buffer size in the TCP server for free space available to write.
     * 
     * @return The number of bytes available in the write buffer.
     */
    size_t wifi_manager_GetWriteBuffFreeSize();

    /**
     * @brief Writes data to the TCP server buffer.
     * 
     * Adds data to the TCP server buffer for transmission to connected clients.
     * 
     * @param[in] pData Pointer to the data to write.
     * @param[in] len Length of the data to write.
     * 
     * @return The number of bytes successfully written.
     */
    size_t wifi_manager_WriteToBuffer(const char* data, size_t len);
    /**
     * @brief Retrieves the TCP server Context.
     * 
     * Provides access to the TCP server Context structure for further configuration or inspection.
     * 
     * @return Pointer to the TcpServerContext structure.
     */
    wifi_tcp_server_context_t* wifi_manager_GetTcpServerContext();

    /**
     * Returns the number of seconds the TCP listen socket has been
     * continuously open, or 0 if it is currently closed.  Set when
     * WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN is asserted; cleared via
     * the internal RESET_TCP_SOCKET_OPEN helper at every site that
     * resets the flag.
     *
     * Observable prerequisite for the eventual #475 step 3 periodic-
     * recycle watchdog — lets operators spot a stuck listen socket
     * even when other SCPI fields report healthy state.
     */
    uint32_t wifi_manager_GetListenSocketUptimeSec(void);

    /**
     * @brief #1324: record an M2M_WIFI_RESP_IP_CONFLICT event from the WINC.
     * Emits one LOG_E and increments the counter.  Called from the WINC event
     * callback (wdrv_winc.c), i.e. on app_WifiTask.
     */
    void wifi_manager_NoteIpConflict(void);

    /** @brief #1324: IP-conflict events since boot or the last STATS:CLEar. */
    uint32_t wifi_manager_GetIpConflicts(void);

    /** @brief #1324: zero the IP-conflict counter (STATS:CLEar). */
    void wifi_manager_ClearIpConflicts(void);

    /**
     * @brief #1592: TX buffer grants of address 0 from the WINC (it had no
     * buffer), since boot or the last STATS:CLEar.  WincZeroGrants.
     */
    uint32_t wifi_manager_GetWincZeroGrants(void);

    /**
     * @brief #1592: WINC resets made because every TX buffer grant was
     * address 0 for seconds on end, since boot or the last STATS:CLEar.
     * WincZeroGrantResets; non-zero also sets STAT:QUES bit 7.
     */
    uint32_t wifi_manager_GetWincZeroGrantResets(void);

    /** @brief #1592: zero both counters above (STATS:CLEar). */
    void wifi_manager_ClearWincZeroGrantStats(void);

    /**
     * @brief #1602: WINC resets made because a WINC init failed and latched
     * the driver in an error state, since boot or the last STATS:CLEar.
     * WincInitFaultResets in SYST:STR:STATS?.
     */
    uint32_t wifi_manager_GetWincInitFaultResets(void);

    /** @brief #1602: zero the counter above (STATS:CLEar). */
    void wifi_manager_ClearWincInitFaultResets(void);

    /**
     * @brief #1602: true while the WINC is being reset and retried because
     * an init failed -- from the first such reset until an init succeeds,
     * WiFi is turned off (wifi_manager_Deinit) or an applied update takes
     * over. CONnected? answers INITFAULT for the whole of it, including the
     * backoff, when the link state itself reads DISABLED.
     */
    bool wifi_manager_InitFaultEpisodeOpen(void);

    /**
     * @brief #1580: STA link-loss counters, since boot or the last
     * STATS:CLEar (not zeroed at stream START).  A disconnect is the WINC
     * ending an established link (one that got a DHCP lease) outside an
     * APPLY; an attempt is a connect request issued before the link is back;
     * a reconnect is the new lease that ends it.  A WiFi module reset in between (standby,
     * reboot, hard reset, WiFi firmware update) or an accepted settings update
     * (APPLY, including one that does not reinit) abandons the episode
     * uncounted.
     */
    typedef struct {
        uint32_t disconnects;        /* WifiStaDisconnects */
        uint32_t reconnectAttempts;  /* WifiStaReconnectAttempts */
        uint32_t reconnects;         /* WifiStaReconnects */
        uint32_t lastReconnectMs;    /* WifiStaLastReconnectMs, 0 = none yet */
    } wifi_manager_sta_link_stats_t;

    /** @brief #1580: copy the STA link-loss counters (one critical section). */
    void wifi_manager_GetStaLinkStats(wifi_manager_sta_link_stats_t *out);

    /**
     * @brief #1580: zero the STA link-loss counters (STATS:CLEar).  An
     * episode still open re-counts as one disconnect with its attempts so far,
     * so Reconnects never exceeds Disconnects.
     */
    void wifi_manager_ClearStaLinkStats(void);

    /**
     * @brief Formats a UDP announcement packet with the provided WiFi settings.
     * 
     * This callback function prepares a UDP packet containing relevant network information, such as IP address,
     * device name, or other WiFi settings, for broadcasting or responding to discovery requests on the network.
     * The packet is written to the provided buffer, and its length is set through the packet length parameter.
     * 
     * @param[in] pWifiSettings Pointer to the WifiSettings structure holding the current network configuration.
     * @param[out] pBuffer Pointer to the buffer where the UDP announcement packet will be formatted.
     * @param[in,out] pPacketLen Pointer to a variable holding the length of the buffer. On return, this variable
     *                           will contain the length of the formatted announcement packet.
     */
    void wifi_manager_FormUdpAnnouncePacketCB(const wifi_manager_settings_t *pWifiSettings, uint8_t *pBuffer, uint16_t *pPacketLen);

    /**
     * @brief Request WiFi firmware update mode.
     *
     * Sets the WIFI_FW_UPDATE_REQUESTED flag in the state machine. On next UpdateNetworkSettings,
     * the state machine will transition to WiFi firmware update mode instead of reconfiguring WiFi.
     */
    void wifi_manager_RequestWifiFirmwareUpdate(void);

    /**
     * @brief Check if WiFi firmware update mode is currently active.
     *
     * @return true if WiFi firmware update mode is active, false otherwise.
     */
    bool wifi_manager_IsWifiFirmwareUpdateActive(void);

    /**
     * @brief Queries the current RSSI value on-demand with timeout.
     *
     * Attempts to get the current RSSI value from the WiFi module. Will wait up to
     * the specified timeout for a fresh value if the cached value is stale.
     *
     * @param[out] pRssi Pointer to store the RSSI value (in percentage 0-100).
     * @param[in] timeoutMs Maximum time to wait for fresh RSSI in milliseconds.
     *
     * @return true if RSSI was successfully retrieved, false otherwise.
     */
    bool wifi_manager_GetRSSI(uint8_t *pRssi, uint32_t timeoutMs);

    /**
     * @brief Retrieves the BSSID (MAC) of the currently associated AP.
     *
     * Only valid while connected as a STA. NON-BLOCKING: the WINC returns the
     * peer MAC synchronously when association info is cached (the common case);
     * otherwise it issues an async request and this call returns the last
     * callback-populated BSSID if available, else false (the caller should retry
     * — the WINC serves it synchronously once cached). It never blocks, so it is
     * safe to call on app_WifiTask (TCP-SCPI) without stalling the WiFi state
     * machine.
     *
     * @param[out] pBssid Buffer of at least 6 bytes to receive the AP MAC.
     *
     * @return true if a BSSID was returned, false if not associated, not yet
     *         cached, or the serialization lock was momentarily busy (retry).
     */
    bool wifi_manager_GetBSSID(uint8_t *pBssid);

    /**
     * @brief Enable or disable automatic WiFi power-save (#29).
     *
     * When enabled (default), the WiFi manager automatically requests the
     * WINC1500's light auto power-save mode while WiFi is associated as a
     * STA but idle (no TCP control-plane client and not the active
     * streaming interface), and restores full power the instant WiFi is
     * needed for a TCP client or WiFi streaming.  Power-save is never
     * engaged in soft-AP mode (the AP must beacon continuously) nor while
     * streaming over WiFi.
     *
     * The policy is applied from app_WifiTask (which owns the WINC client
     * handle); this setter only flips the intent flag — the actual
     * WDRV_WINC_PowerSaveSetMode call happens on the next ProcessState
     * iteration.  Runtime-only, not persisted to NVM.
     *
     * @param[in] enabled true to allow automatic power-save, false to force
     *            full power at all times.
     */
    void wifi_manager_SetPowerSaveEnabled(bool enabled);

    /**
     * @brief Query whether automatic WiFi power-save is enabled (#29).
     *
     * @return true if the automatic power-save policy is allowed to engage.
     */
    bool wifi_manager_GetPowerSaveEnabled(void);

    /** #663/#676: max settable console idle timeout (seconds). Bounds the
     *  SCPI setter so seconds * configTICK_RATE_HZ cannot overflow 32-bit
     *  ticks. 24 h is far beyond any real idle-timeout need; 0 = off. */
    #define SYST_LAN_IDLE_TIMEOUT_MAX_SEC 86400u

    /**
     * @brief Set the TCP console idle timeout (#663). A connected client with
     *        no RX or TX for this long is closed (connect-and-never-send DoS).
     * @param seconds Idle deadline in seconds (0 = off, max
     *        SYST_LAN_IDLE_TIMEOUT_MAX_SEC). Runtime-only (resets on reboot).
     */
    void wifi_manager_SetConsoleIdleTimeout(uint32_t seconds);

    /** @brief Query the TCP console idle timeout in seconds (0 = disabled). */
    uint32_t wifi_manager_GetConsoleIdleTimeout(void);

    /**
     * @brief Query the WINC power-save mode currently applied (#29).
     *
     * @return The applied WDRV_WINC_PS_MODE value as an int
     *         (WDRV_WINC_PS_MODE_OFF == 0 at full power), or -1 if the WiFi
     *         driver handle is not open.
     */
    int wifi_manager_GetPowerSaveMode(void);

#ifdef	__cplusplus
}
#endif

#endif	/* _WIFI_MANAGER_H */

