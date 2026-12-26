#define LOG_LVL LOG_LEVEL_WIFI
#define LOG_MODULE LOG_MODULE_WIFI
#include "wifi_manager.h"
#include "Util/SpiBusHealth.h"
#include "services/streaming.h"
#include "wdrv_winc_client_api.h"
#include "Util/Logger.h"
#include "wifi_tcp_server.h"
#include "services/SCPI/SCPICmdGate.h"
#include "state/data/BoardData.h"
#include "state/runtime/BoardRuntimeConfig.h"
#include "wifi_serial_bridge.h"
#include "wifi_serial_bridge_interface.h"
#include "iperf2/iperf2.h"
#include "mdns_responder.h"                    // #345 mDNS/DNS-SD responder
#include "state/board/BoardConfig.h"           // #345 identity: serial/variant/revs
#include "services/daqifi_settings.h"          // #345 friendly name
#include "driver/winc/include/drv/common/nm_common.h"  // nm_reset (canonical WINC reset pulse)
#include "wdrv_winc_gpio.h"  // WDRV_WINC_GPIOChipEnable*/Reset* (#334 deep power-down)
#include "semphr.h"
#include "driver/winc/include/drv/driver/m2m_wifi.h"
#include "driver/winc/include/drv/driver/m2m_hif.h"  // hif_rx_reset_requests (#881)

#define UNUSED(x) (void)(x)
/* WIFI_MANAGER_UDP_LISTEN_PORT moved to wifi_manager.h so the
 * capability rollup can reference it without duplication. */

// Standard IPv4 address string length (xxx.xxx.xxx.xxx + null = 16)
#ifndef INET_ADDRSTRLEN
#define INET_ADDRSTRLEN 16
#endif

typedef enum {
    WIFI_MANAGER_EVENT_ENTRY,
    WIFI_MANAGER_EVENT_EXIT,
    WIFI_MANAGER_EVENT_INIT,
    WIFI_MANAGER_EVENT_WIFI_FW_UPDATE_INIT,
    WIFI_MANAGER_EVENT_WIFI_FW_UPDATE_READY,
    WIFI_MANAGER_EVENT_REINIT,
    WIFI_MANAGER_EVENT_DEINIT,
    WIFI_MANAGER_EVENT_STA_CONNECTED,
    WIFI_MANAGER_EVENT_STA_DISCONNECTED,
    WIFI_MANAGER_EVENT_UDP_SOCKET_CONNECTED,
    WIFI_MANAGER_EVENT_ERROR,
    // #1060: a station associated to OUR soft-AP, queued by ApEventCallback.
    // Handled by the STA_CONNECTED code and sets the same flag; a separate
    // event only so that handler knows which mode flag its producer checked.
    // Appended, not inserted, so the numbers SendEvent's "event=%u" log lines
    // print for the existing events do not change.
    WIFI_MANAGER_EVENT_AP_CLIENT_CONNECTED,
    // #1583: an STA disconnect that StaEventCallback classified as an APPLY
    // teardown's own.  Handled by the STA_DISCONNECTED code minus the ERROR
    // it queues.  The classification travels WITH the event: the ERROR
    // handler re-reads the teardown window when it runs, and by then a new
    // link's CONNECTED may have ended it, which would turn the teardown into
    // a recovery request (a REINIT, and a HardReset of the healthy new link).
    // Appended for the same reason as the one above.
    WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED,
    // #1583 r2: an ERROR raised by a link or socket EVENT (the WINC's
    // callbacks, and the ERROR a non-teardown disconnect queues), which an
    // APPLY teardown can itself cause.  Handled by the ERROR code, and the
    // ONLY kind the teardown window may drop.  A plain ERROR is raised
    // synchronously by this task's own setup code (INIT, the STA restart
    // path, the HardReset divert); a teardown never causes one, and it is
    // always handled.  Keyed on origin, not time: the restart path fails
    // inside the window by construction (it connects ~500 ms after arming
    // it).  Appended for the same reason as the ones above.
    WIFI_MANAGER_EVENT_LINK_ERROR,
} wifi_manager_event_t;

typedef struct {

    enum app_eventFlag {
        WIFI_MANAGER_STATE_FLAG_INITIALIZED = 1 << 0,
        WIFI_MANAGER_STATE_FLAG_AP_STARTED = 1 << 1,
        WIFI_MANAGER_STATE_FLAG_STA_STARTED = 1 << 2,
        WIFI_MANAGER_STATE_FLAG_STA_CONNECTED = 1 << 3,
        WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN = 1 << 4,
        WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN = 1 << 5,
        WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_CONNECTED = 1 << 6,
        WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_CONNECTED = 1 << 7,
        WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED = 1 << 8,  // WiFi firmware update requested but not yet initialized
        WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY = 1 << 9,      // WiFi firmware update initialized and active
        /* ⛔ #1060 r3: THE CHIP MAY STILL HOLD AN ASSOCIATION, because a
         * disconnect this driver issued never reached it.
         *
         * A DEDICATED flag, and the dedication is the point. r2 restored the
         * lost recovery by BOUNDING a retry, and the audit was right that
         * bounding is not enough: before this PR the stale STA_CONNECTED
         * routed every ERROR -> REINIT through STA reconfiguration, which
         * retried the disconnect INDEFINITELY and so self-healed whenever the
         * transport eventually did. The subtraction removed an UNBOUNDED
         * retry; a bounded one still turns a transient fault into a permanent
         * one, only later.
         *
         * Re-setting STA_CONNECTED would restore the retry AND restore the
         * wrong link-state report this PR exists to fix -- one flag answering
         * two questions, which is how the original defect worked. This flag
         * answers only "is a teardown outstanding?", so GetLinkState() is
         * untouched and the retry is driven by the fact that governs it.
         *
         * Set on exhaustion, cleared the moment a disconnect reaches the chip,
         * re-attempted on EVERY REINIT pass while set -- the unbounded
         * behaviour restored without a deinit, so the AP->STA branch's "don't
         * deinitialize" constraint still holds. */
        WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING = 1 << 10,
    } flag;
    uint16_t value;
} wifi_manager_stateFlag_t;

typedef enum {
    WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_HANDLED,
    WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_IGNORED,
    WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_TRAN,
} wifi_manager_stateMachineReturnStatus_t;

typedef struct stateMachineInst stateMachineInst_t;
typedef wifi_manager_stateMachineReturnStatus_t(*stateMachineHandle_t)(stateMachineInst_t * const instance, uint16_t event);

struct stateMachineInst {
    stateMachineHandle_t active;
    stateMachineHandle_t nextState;
    wifi_manager_stateFlag_t eventFlags;
    wifi_manager_settings_t *pWifiSettings;
    DRV_HANDLE wdrvHandle;
    WDRV_WINC_ASSOC_HANDLE assocHandle;  // Store association handle for RSSI queries
    SOCKET udpServerSocket;
    wifi_tcp_server_context_t *pTcpServerContext;
    WDRV_WINC_BSS_CONTEXT bssCtx;
    WDRV_WINC_AUTH_CONTEXT authCtx;
    wifi_serial_bridge_context_t serialBridgeContext;
    tstrM2mRev wifiFirmwareVersion;
    TaskHandle_t fwUpdateTaskHandle;
    uint8_t staReconnectAttempts;  // Track STA reconnection attempts
    TickType_t retryAfterTick;     // Earliest tick the next REINIT attempt is allowed (#416 round 2)
};
//===============Private Function Declrations================
static void __attribute__((unused)) SetEventFlag(wifi_manager_stateFlag_t *pEventFlagState, uint16_t flag);
static void __attribute__((unused)) ResetEventFlag(wifi_manager_stateFlag_t *pEventFlagState, uint16_t flag);
static uint8_t __attribute__((unused)) GetEventFlagStatus(wifi_manager_stateFlag_t eventFlagState, uint16_t flag);
/* ⛔ #1060 r2: the AP->STA settle wait, SLICED so a failed BSSDisconnect can be
 * re-attempted WITHIN it rather than after it. The product is the 500 ms this
 * branch has always spent letting the AP stop -- expressed as a product so a
 * change to either factor cannot silently alter the settle time that the
 * "Let AP fully stop" comment depends on. 5 x 100 ms gives the transport five
 * further chances to recover at no added cost. */
#define WIFI_MANAGER_APSTA_SETTLE_SLICES   5u
#define WIFI_MANAGER_APSTA_SETTLE_SLICE_MS 100u

static bool SendEvent(wifi_manager_event_t event);
static wifi_manager_stateMachineReturnStatus_t MainState(stateMachineInst_t * const pInstance, uint16_t event);
static void ApplyPowerSavePolicy(stateMachineInst_t * const pInstance);

extern bool wifi_tcp_server_TransmitBufferedData();
extern size_t wifi_tcp_server_WriteBuffer(const char* data, size_t len);
extern size_t wifi_tcp_server_GetWriteBuffFreeSize();
extern void wifi_tcp_server_OpenSocket(uint16_t port);
extern void wifi_tcp_server_CloseSocket();
extern void wifi_tcp_server_CloseClientSocket();
extern bool wifi_tcp_server_ProcessReceivedBuff();
extern void wifi_tcp_server_Initialize(wifi_tcp_server_context_t *pServerData);
//===========================================================
//=====================Private Variables=====================
static stateMachineInst_t gStateMachineContext;
static QueueHandle_t gEventQH = NULL;
//(TODO(Daqifi):Remove from here
static wifi_tcp_server_context_t gTcpServerContext;

// Volatile flags for on-demand RSSI queries
static volatile bool gRssiUpdatePending = false;

// #475 step 3 — tracks when the TCP listen socket transitioned to OPEN.
// Set when WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN is asserted (STA-mode
// or AP-mode connect path); cleared to 0 at every site that resets the
// flag.  Exposed via wifi_manager_GetListenSocketUptimeSec() for the
// SCPI STATS response — gives observers a measurable for "how long has
// this listen socket been continuously open?", which is the prerequisite
// for the eventual periodic-recycle policy (#475 step 3 next iteration).
//
// 32-bit volatile read/write is atomic on PIC32MZ — no critical section
// needed.  Single writer (wifi_manager_ProcessState on app_WifiTask pri 2).
static volatile TickType_t gListenSocketOpenTick = 0;

// #475 step 3 — paired reset of the TCP_SOCKET_OPEN flag + the open-tick
// tracker.  Wrapping the 5 reset sites in a helper keeps them in sync if
// future code adds another reset path.
#define RESET_TCP_SOCKET_OPEN(pInstance)                                    \
    do {                                                                    \
        ResetEventFlag(&(pInstance)->eventFlags,                            \
                       WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN);            \
        gListenSocketOpenTick = 0;                                          \
    } while (0)

// #475 step 3 — anchor the tick to xTaskGetTickCount(). 0 means "closed",
// so a socket that opens at tick 0 (the 32-bit counter wraps every ~50 days
// at 1 kHz) stores the tick BEFORE it, (TickType_t)-1, never the one after.
// #1656: storing 1 put the anchor ahead of now, so an uptime read in that
// same tick computed 0 - 1, which wraps to ~4,294,967 s. With -1 the
// reading is at most one tick high. Same fix as #1654's down-since trackers.
#define ANCHOR_LISTEN_SOCKET_OPEN_TICK()                                    \
    do {                                                                    \
        TickType_t _t = xTaskGetTickCount();                                \
        gListenSocketOpenTick = (_t == 0) ? (TickType_t)-1 : _t;            \
    } while (0)

// #353 Option 2: decouple SCPI dispatch from WINC callback context.
// SOCKET_MSG_RECV fires on WDRV_WINC_Tasks (the WINC driver's task). Prior
// to this change, the handler ran the whole microrl + libscpi + SCPI handler
// chain inline on that task's stack — which caused #347 v2 (stack overflow
// on SCPI handlers with large locals). PR #354 fixed the specific overflow;
// this decouples the dispatch path entirely so the next SCPI handler with a
// fat stack frame can't cause a similar crash.
//
// Flow: SOCKET_MSG_RECV stores size + sets flag + returns (no ProcessRx,
// no recv re-arm). WifiTask's wifi_manager_ProcessState() picks up the flag,
// runs wifi_tcp_server_ProcessReceivedBuff on WifiTask's stack, then re-arms
// recv. WINC buffers inbound TCP while we process (per WINC docs).
static volatile bool gTcpRxPending = false;

// #29 dynamic WiFi power-save.  Power-save intent (default on) has a SINGLE
// source of truth: the runtime-config copy's inverted powerSaveDisabled bit
// (BOARDRUNTIME_WIFI_SETTINGS — persisted by LAN:SAVE, survives Deinit, the
// #656 authority pattern).  There is deliberately NO cached bool: every reader
// derives from that copy via wifiPowerSaveEnabled() so no code path can leave a
// stale mirror.  (Adversarial-gate rounds 1-4 for #642 were ALL variants of a
// cached flag diverging from the runtime copy across the setter / boot /
// standby-reinit / bare-LOAD/FACRESET / APPLY writers; removing the cache
// removes the entire class.)  A one-cycle-stale read is harmless — the policy
// re-evaluates every 5 ms ProcessState iteration on app_WifiTask.
//
// gAppliedPsMode is the last mode we actually pushed to the WINC — tracked so
// the policy only issues a WDRV_WINC_PowerSaveSetMode HIF transaction on a
// real transition, not every loop.  Owned exclusively by app_WifiTask.  The
// idle mode is AUTO_MED_POWER (M2M_PS_H_AUTOMATIC): the WINC still wakes each
// DTIM to receive beacons/broadcasts, so device discovery and inbound SCPI
// keep working with only the ~100-300 ms wake latency documented in #29 —
// deliberately NOT the deeper AUTO_LOW_POWER, which trades more latency for
// marginal extra savings and is riskier for the control plane.
static WDRV_WINC_PS_MODE gAppliedPsMode = WDRV_WINC_PS_MODE_OFF;

// #29: the single power-save-intent read. Derives from the runtime-config copy
// (never NULL — indexes a static boot-init array); no cached flag to go stale.
static bool wifiPowerSaveEnabled(void) {
    wifi_manager_settings_t *pRt =
            BoardRunTimeConfig_Get(BOARDRUNTIME_WIFI_SETTINGS);
    return (pRt != NULL) && !pRt->powerSaveDisabled;
}

// Deadline (in ticks) at which wifi_manager_ProcessState should queue
// the deferred WIFI_MANAGER_EVENT_INIT after a HardReset.  0 = none
// pending.  32-bit reads/writes are atomic on PIC32MZ (see docs/MCU_REFERENCE.md
// concurrency rules).  Marked volatile because it's set from any task
// calling HardReset/Deinit and read every tick from app_WifiTask.
static volatile TickType_t gWifiReinitDeadlineTick = 0;

// #663: TCP console idle-timeout deadline, in ticks. A connected client with
// no RX or TX for this long is closed (connect-and-never-send DoS; #387/#560
// listener-wedge class). Default 300 s — generous, since a legitimate headless
// logger streams (constant TX → never idle) or polls; a pure-idle console with
// no traffic for minutes is the DoS case. 0 = disabled. Runtime-only (resets
// to default on reboot). 32-bit reads/writes atomic on PIC32MZ; written from a
// SCPI task, read every WifiTask iteration.
#define WIFI_CONSOLE_IDLE_TIMEOUT_DEFAULT_SEC 300u
static volatile TickType_t gConsoleIdleDeadlineTicks =
        WIFI_CONSOLE_IDLE_TIMEOUT_DEFAULT_SEC * configTICK_RATE_HZ;

// #334: deep power-down latch. When true the user has requested that the
// WINC1500 chip be held in full shutdown (CHIP_EN driven LOW) for battery
// savings — distinct from a plain Deinit, which leaves nm_reset's final
// CHIP_EN HIGH so the chip stays powered but idle. The DEINIT event handler
// consults this to drive CHIP_EN/RESET_N LOW after teardown; the INIT
// success path clears it (any bring-up implies the chip is powered again).
// Runtime-only, scrubbed in wifi_manager_BootInit (#409). 32-bit/bool
// reads/writes are atomic on PIC32MZ; volatile because it is written from a
// SCPI task and read from app_WifiTask.
static volatile bool gWincDeepPowerOff = false;

// #881: the last WINC reset request from the HIF layer (hif_rx_reset_requests())
// that is served or superseded. A request is superseded by any teardown the
// user asked for (wifi_manager_Deinit, which PowerOff also runs): the next
// bring-up re-initialises the WINC anyway, and serving the request after a
// teardown would power the WINC back up against an explicit LAN:POWer 0.
// Read and written only inside critical sections.
static uint32_t gRxResetHandled = 0;

// #1592: zero-address TX buffer grants. A WINC that has lost its TX buffers
// answers every request with address 0, and stays so until it is reset; see
// MaybeResetWincForZeroGrants(). The counts below are since boot or the last
// STATS:CLEar (the HIF's own total is never cleared, so a base is kept).
// Written on app_WifiTask; read by the SCPI tasks (aligned 32-bit).
// The backstop's window (see MaybeResetWincForZeroGrants()): over the last
// WINDOW_MS, at least MIN grants of address 0, at least PERCENT of all
// grants, and the newest under FRESH_MS old.
#define WINC_ZERO_GRANT_WINDOW_MS  5000U
#define WINC_ZERO_GRANT_SLOT_MS    500U    // the window slides in these steps
#define WINC_ZERO_GRANT_MIN        100U
#define WINC_ZERO_GRANT_PERCENT    95U
#define WINC_ZERO_GRANT_FRESH_MS   1000U
#define WINC_ZERO_GRANT_SNAPS      (WINC_ZERO_GRANT_WINDOW_MS / WINC_ZERO_GRANT_SLOT_MS + 1U)
// HIF grant totals sampled every SLOT_MS: a ring, oldest first from
// gZgSnapNext once full. Restarted at a WINC (de)init and after a decision.
static uint32_t gZgSnapZero[WINC_ZERO_GRANT_SNAPS];
static uint32_t gZgSnapReal[WINC_ZERO_GRANT_SNAPS];
static TickType_t gZgSnapTick[WINC_ZERO_GRANT_SNAPS];
static uint32_t gZgSnapNext;               // where the next sample goes
static uint32_t gZgSnapCount;              // samples held
static uint32_t gZgEpoch;                  // HIF (de)init count, last pass
static uint32_t gZgZeroSeen;               // HIF zero-grant total, last pass
static TickType_t gZgFreshTick;            // when that total last advanced
static void ZeroGrantWindowRestart(void);
static volatile uint32_t gZeroGrantsBase;
static volatile uint32_t gWincZeroGrantResets;

// #1602: a WINC init that fails latches the WINC driver in an error state
// (WDRV_WINC_Tasks: a failed m2m_wifi_init_hold(), a wrong chip ID, ...). Its
// error case does nothing, WDRV_WINC_Initialize() hands back the latched
// descriptor, and only WDRV_WINC_Deinitialize() -- a DEINIT -- resets it. So
// MaybeResetWincForInitFault() issues that DEINIT through the hard-reset path,
// with the deferred INIT's delay doubling from MIN to MAX across one episode.
// A reset retries the init; it does not clear what the vendor driver caches.
// nmi_get_chipid() (nmasic.c) keeps the first non-zero chip ID it reads in a
// function static, so a misread chip ID fails every retry until a reboot.
// An episode opens at its first such reset and ends when an init succeeds, the
// user turns WiFi off (wifi_manager_Deinit), an APPLY takes over
// (wifi_manager_UpdateNetworkSettings) or a WiFi firmware update is requested
// (wifi_manager_RequestWifiFirmwareUpdate; the escalation then stands down
// until the update's APPLY or reboot). Backoff: 2, 4, 8, 16, 32, 60, 60 ... s.
// Resets run only while WiFi is enabled: an APPLY does not recover an init
// fault that latched while WiFi was disabled; LAN:POWer 0/1, standby, HRESet or
// a reboot do.
#define WINC_INIT_FAULT_BACKOFF_MIN_MS  2000U
#define WINC_INIT_FAULT_BACKOFF_MAX_MS  60000U
// Read without a lock by wifi_manager_InitFaultEpisodeOpen() (CONnected?): a
// one-byte aligned load is atomic, and volatile makes every read reload it.
static volatile bool gWincInitFaultEpisode;  // a reset for a failed init is open
static uint32_t gWincInitFaultBackoffMs;    // the next reset's delay; 0 = MIN
static volatile uint32_t gWincInitFaultResets;  // since boot / STATS:CLEar
static bool MaybeResetWincForInitFault(void);
static void WincInitFaultEpisodeEndLocked(void);
static bool StandbyReinitRequestLocked(bool userEnabled);
static void ColdInitAdoptRuntimeSettings(wifi_manager_settings_t *pLive);

// #881: outcome of arming a hard reset; see HardResetImpl().
typedef enum {
    HARD_RESET_QUEUED,       // armed, DEINIT queued
    HARD_RESET_REFUSED,      // WiFi is off by request: nothing armed
    HARD_RESET_QUEUE_FAILED, // armed, but DEINIT could not be queued
} hard_reset_result_t;
static hard_reset_result_t HardResetImpl(void);



// Recursive mutex serializing wifi_manager_ProcessState across callers.
// Today app_WifiTask is the primary owner; SCPI_Reset's active pump
// (SYSTem:REboot path) also enters from the SCPI dispatch task.  Without
// the mutex, the body's xQueueReceive + state-machine update on shared
// gStateMachineContext could corrupt under any future priority change
// that lets the two callers interleave.
//
// Recursive: TCP-SCPI dispatch nests ProcessState → wifi_tcp_server callback
// → SCPI_Reset → active pump → ProcessState.  Same task takes the mutex
// twice on that path; recursive avoids self-deadlock.  Requires
// configUSE_RECURSIVE_MUTEXES=1 in FreeRTOSConfig.h.  Created in
// wifi_manager_Init.
static StaticSemaphore_t gProcessStateMutexBuf;
static SemaphoreHandle_t gProcessStateMutex = NULL;
static volatile bool gRssiUpdateComplete = false;
static volatile uint8_t gLastRssiPercentage = 0;

// Associated-AP BSSID retrieval (mirrors the RSSI async pattern). The
// gLastBssid is the cached AP MAC, published by BssidEventCallback under a
// critical section. It is primed by the STA_CONNECTED prefetch (the sole caller
// of WDRV_WINC_AssocPeerAddressGet, which runs in the ProcessState-serialized
// task context) and cleared on disconnect. wifi_manager_GetBSSID is a pure,
// non-blocking critical-section read of this cache — no WINC call, no lock — so
// it is safe to call on app_WifiTask (TCP-SCPI) without stalling the state machine.
static volatile bool gBssidUpdateComplete = false;
static volatile uint8_t gLastBssid[WDRV_WINC_MAC_ADDR_LEN] = {0};

// #382 sub-bug 1 — STA_CONNECTED reconciliation.
// The flag is event-driven (set by StaEventCallback on CONN_STATE_CHANGED).
// If the chip silently re-associates (AP rekey, brief deauth handled
// internally) without firing a CONN_STATE_CHANGED up to our callback,
// the flag stays cleared while the TCP stack is healthy — user sees
// "Disconnected" / SSIDStr=0 even though pings + iperf2 work fine.
// Every ~5 s, when the flag looks drifted (STA_STARTED set, valid
// assocHandle, but STA_CONNECTED cleared), fire an async RSSI probe.
// If the chip responds, the RssiEventCallback signals via
// gStaReconcilePending and the next ProcessStateImpl pump applies
// SetEventFlag(STA_CONNECTED) from task context — same writer as
// every other eventFlags mutation (Qodo data-race finding).
// No work happens when the flag is in sync, so the overhead is zero
// in the healthy case.
#define WIFI_STA_RECONCILE_PERIOD_TICKS  pdMS_TO_TICKS(5000)
static volatile TickType_t gStaReconcileLastTick = 0;
static volatile bool gStaReconcilePending = false;
// Captured at the same moment as gStaReconcilePending in RssiEventCallback.
// Phase 1 of MaybeReconcileStaConnected validates that the live
// gStateMachineContext.assocHandle still equals this snapshot before
// setting STA_CONNECTED — guards against the disconnect race where
// StaEventCallback clears assocHandle between the RSSI callback and
// the next ProcessState pump.  Without this check, a stale repair
// could promote a now-disconnected chip back to CONNECTED state
// (Qodo #451 pass 3 finding, observed on bench 2026-05-13 as
// "ADDR=192.168.1.160 RSSI=92 but device unreachable from network").
static volatile WDRV_WINC_ASSOC_HANDLE gStaReconcilePendingHandle = WDRV_WINC_ASSOC_HANDLE_INVALID;

// Apply-in-progress gate (#425).
// Set true under taskENTER_CRITICAL by wifi_manager_UpdateNetworkSettings
// when a REINIT is about to be queued; cleared when the state machine
// reaches a steady state (STA_CONNECTED, AP_STARTED, or FW_UPDATE_READY)
// or the safety deadline elapses.
//
// Test-and-set is atomic so concurrent SCPI callers (USB pri 7 + WifiTask
// TCP-SCPI pri 2) can't both pass the gate and stack REINIT events faster
// than the state machine can drain them.  Without this gate, the second-
// and-later REINIT enters INIT processing while the WINC chip is still
// tearing down the prior attempt, WDRV_WINC_IPUseDHCPSet returns
// WDRV_WINC_STATUS_REQUEST_ERROR (8), and the manager spins on
// WIFI_MANAGER_EVENT_ERROR until power-cycle.
//
// volatile because cleared from WifiTask (pri 2 — steady-state events,
// safety deadline) but set from any task that calls UpdateNetworkSettings
// (USB SCPI pri 7, TCP SCPI on WifiTask itself).
static volatile bool gApplyInProgress = false;
// Safety deadline: clear gApplyInProgress unconditionally if the state
// machine hasn't reached steady state within ~30 s (e.g. unreachable AP,
// stuck WINC).  Without this, a stuck transition could permanently lock
// out further APPLYs.  0 = no deadline armed.  Read from
// wifi_manager_ProcessState every tick when gApplyInProgress is true.
// Computed deadline is bumped from 0 to 1 to keep the sentinel reliable
// across tick wraparound.
#define WIFI_APPLY_GATE_TIMEOUT_MS 30000u
static volatile TickType_t gApplyInProgressDeadlineTick = 0;

// #1580: STA link-loss episodes, reported in SYSTem:STReam:STATS?.
//
// A link is ESTABLISHED when it holds a DHCP lease (STA is DHCP-only):
// DhcpEventCallback in STA mode sets `linkUp`.  A connected callback alone is
// not enough: the WINC can report CONNECTED during the 4-way handshake and
// then fail it (a wrong passphrase, #467), and such an attempt never gets a
// lease (r1 audit).
//
// An episode OPENS when the WINC reports the end of an ESTABLISHED link
// outside an APPLY teardown: the LOG_E branch of StaEventCallback, with
// `linkUp` set.  Every non-stale disconnect clears `linkUp`, so a connect
// attempt that fails, however far it got, opens nothing.  Each connect request
// issued while an episode is open counts as an attempt.  The episode CLOSES
// when the link is established again (the next STA lease), which counts a
// reconnect, records its duration and logs one LOG_E line (the WIFI module's
// default level is ERROR, so a LOG_I would never reach a field log).
// Open and close both run in WINC driver callbacks, so they follow the WINC's
// own event order: closing on the app task's queued STA_CONNECTED instead would
// let a second drop, arriving before that event is processed, open over the
// first episode and then be closed by the stale event while the link is down.
// A
// DEINIT (standby, reboot, WINC hard reset including the lost-transfer reset,
// WiFi firmware update) or an accepted settings update (APPLY, also one that
// does not reinit) ABANDONS it, uncounted: what follows is a fresh start, not
// the recovery of that link.  Every abandon advances `gen`; the callback reads
// `gen` before it decides, and opens or closes only if no abandon came in
// between, so a callback preempted across an abandon cannot undo it.
//
// Writers: StaEventCallback (open) and DhcpEventCallback (established, close)
// on WDRV_WINC_Tasks, app_WifiTask
// (attempt; abandon at the start and end of DEINIT) and a SCPI task (abandon
// at APPLY; clear at STATS:CLEar).  The WINC task runs below app_WifiTask
// (priority 1 vs 2), so a callback can be preempted mid-decision.  So not one
// writer task: every read-modify-write runs in a critical section, and the
// reader copies the counters in one.  Zeroed in wifi_manager_BootInit
// (#409) and by STATS:CLEar; NOT at stream START (device health, like the
// listener counters).  A clear during an open episode RE-COUNTS it: the
// counters restart as if that episode had begun after the clear (one
// disconnect, its attempts so far, its start tick kept), so Reconnects never
// exceeds Disconnects and its close still logs the line that pairs with the
// already-logged disconnect.
typedef struct {
    uint32_t disconnects;
    uint32_t reconnectAttempts;
    uint32_t reconnects;
    uint32_t lastReconnectMs;
    TickType_t episodeStartTick;
    uint32_t episodeAttempts;
    uint32_t gen;            // advanced by every abandon
    bool episodeOpen;
    bool linkUp;             // an established link: an STA lease since the last disconnect
} sta_link_state_t;
static sta_link_state_t gStaLink;

// Read before the callback decides anything; pass to Open/Close.
static uint32_t StaLinkGen(void) {
    taskENTER_CRITICAL();
    const uint32_t gen = gStaLink.gen;
    taskEXIT_CRITICAL();
    return gen;
}

// The link went down (any non-stale disconnect).  Opens an episode only for a
// genuine loss (not an APPLY teardown's own disconnect) of an ESTABLISHED link;
// always clears `linkUp`.
static void StaLinkEpisodeOpen(uint32_t genAtDecision, bool genuineLoss) {
    taskENTER_CRITICAL();
    if (genuineLoss && gStaLink.linkUp && gStaLink.gen == genAtDecision) {
        gStaLink.disconnects++;
        gStaLink.episodeOpen = true;
        gStaLink.episodeStartTick = xTaskGetTickCount();
        gStaLink.episodeAttempts = 0;
    }
    gStaLink.linkUp = false;
    taskEXIT_CRITICAL();
}

static void StaLinkNoteAttempt(void) {
    taskENTER_CRITICAL();
    if (gStaLink.episodeOpen) {
        gStaLink.reconnectAttempts++;
        gStaLink.episodeAttempts++;
    }
    taskEXIT_CRITICAL();
}

static void StaLinkEpisodeAbandon(void) {
    taskENTER_CRITICAL();
    gStaLink.episodeOpen = false;
    gStaLink.linkUp = false;
    gStaLink.gen++;
    taskEXIT_CRITICAL();
}

// The link is established (an STA lease).  If no abandon came after
// genAtDecision, marks it so; and if an episode was open, closes and counts it
// and returns true, with *attempts and *ms describing it.  Unsigned tick
// subtraction is wrap-safe.
static bool StaLinkEpisodeClose(uint32_t genAtDecision, uint32_t *attempts, uint32_t *ms) {
    bool closed = false;
    taskENTER_CRITICAL();
    if (gStaLink.gen == genAtDecision) {
        gStaLink.linkUp = true;
    }
    if (gStaLink.episodeOpen && gStaLink.gen == genAtDecision) {
        gStaLink.episodeOpen = false;
        gStaLink.reconnects++;
        gStaLink.lastReconnectMs = (uint32_t)((xTaskGetTickCount() -
                gStaLink.episodeStartTick) * portTICK_PERIOD_MS);
        *attempts = gStaLink.episodeAttempts;
        *ms = gStaLink.lastReconnectMs;
        closed = true;
    }
    taskEXIT_CRITICAL();
    return closed;
}

// #423 round-3: bounded window opened immediately before each APPLY-
// driven BSSDisconnect / HardReset call site.  The async WINC disconnect
// callback that ensues should be demoted (deliberate teardown, not a
// real failure) — but ONLY for the ~callback-arrival window.  Past the
// window, fresh BSSConnect failures (wrong password, scan miss, etc.)
// still surface as LOG_E.  This outlives gApplyInProgress and
// STA_CONNECTED across the HardReset cycle (which clears both), which
// the round-2 (gApplyInProgress && STA_CONNECTED) check could not.
//
// Round-4: store the *start* tick and compare elapsed `(now - start)`
// against the window.  Unsigned subtraction handles FreeRTOS tick wrap
// (TickType_t rolls over after ~50 days at 1 kHz), which `now < deadline`
// would silently mis-classify.  Sentinel 0 = disarmed.  A start that lands
// on tick 0 is stored as the tick BEFORE it, (TickType_t)-1, never as 1:
// #1656's sibling -- an anchor of 1 is one tick ahead of now, so a check in
// that same tick computed 0 - 1 = 0xFFFFFFFF, read the window as expired
// and disarmed it for the rest of the teardown.  With -1 the window closes
// at most one tick early.
#define WIFI_APPLY_TEARDOWN_WINDOW_MS 2000u
static volatile TickType_t gApplyTeardownStartTick = 0;

// Arm the teardown-demotion window unconditionally.  #945 r1: the disable
// branch's stop is queued WITHOUT the APPLY gate, so the gated arm below did
// nothing for it, and its own disconnect then logged LOG_E and started the
// reconnect backoff for a radio the user turned off.  An ENAbled 1 + APPLY
// inside the window is the same case as an APPLY reconfigure's: its connect
// failing with a nonzero code, or connecting, ends the window early (#1583,
// StaEventCallback), so only the teardown's own code-0 disconnect is demoted.
// Aligned 32-bit store: also safe from the WINC callback (task context).
static inline void ArmTeardownWindow(void) {
    TickType_t start = xTaskGetTickCount();
    if (start == 0) {
        start = (TickType_t)-1;  // 0 is the disarmed sentinel; never ahead of now (#1656)
    }
    gApplyTeardownStartTick = start;
    StaLinkEpisodeAbandon();  // #1580: new settings, not a recovery
}

// Arm the teardown-demotion window iff an APPLY is in flight; called
// immediately before any BSSDisconnect / HardReset on an APPLY path.
static inline void ArmApplyTeardownDeadline(void) {
    if (gApplyInProgress) {
        ArmTeardownWindow();
    }
}

// True iff we're still inside the teardown-demotion window.  Wrap-safe
// via unsigned subtraction.  On window-expiry detection, also clears the
// start tick to avoid a long-uptime + no-APPLY false-positive: if the
// device never APPLYs for ~50 days (unlikely but reachable), the tick
// counter wraps back near the stored start value and `elapsed` would
// collapse to near-zero — putting us spuriously back "inside the
// window."  Self-disarming closes that hole.
static inline bool IsWithinApplyTeardownWindow(void) {
    TickType_t start = gApplyTeardownStartTick;
    if (start == 0) {
        return false;
    }
    TickType_t elapsed = xTaskGetTickCount() - start;
    if (elapsed >= pdMS_TO_TICKS(WIFI_APPLY_TEARDOWN_WINDOW_MS)) {
        gApplyTeardownStartTick = 0;  // disarm; prevents post-wrap false positive
        return false;
    }
    return true;
}

// #1580/#1583: end the APPLY teardown window, unless a newer teardown armed
// it after `seen` was read.  Compare and clear are one critical section, so
// an arm on app_WifiTask cannot land between them.
static void EndApplyTeardownWindowIfUnchanged(TickType_t seen) {
    taskENTER_CRITICAL();
    if (gApplyTeardownStartTick == seen) {
        gApplyTeardownStartTick = 0;
    }
    taskEXIT_CRITICAL();
}

// #1583 r2: whether the ERROR handler drops this ERROR as an APPLY teardown's
// own cascade.  Origin first (see WIFI_MANAGER_EVENT_LINK_ERROR), then the
// window: a synchronous ERROR from a restart path is never dropped, so a
// failure of the new connect's setup is retried rather than leaving the STA
// down with nothing left to retry it.
static bool IsApplyTeardownCascadeError(uint16_t event) {
    return (WIFI_MANAGER_EVENT_LINK_ERROR == event) &&
           IsWithinApplyTeardownWindow();
}

//===========================================================
//=====================Private Callbacks=====================

static void RssiEventCallback(DRV_HANDLE handle, WDRV_WINC_ASSOC_HANDLE assocHandle, int8_t rssi) {
    // In ISR/callback context - keep this minimal
    // Validate association handle is valid and matches our current association
    taskENTER_CRITICAL();
    if (assocHandle == WDRV_WINC_ASSOC_HANDLE_INVALID ||
        assocHandle != gStateMachineContext.assocHandle) {
        taskEXIT_CRITICAL();
        return;
    }
    
    // Convert RSSI (dBm) to a 0-100 scale for compatibility
    // RSSI typically ranges from -100 dBm (poor) to -30 dBm (excellent)
    int signalStrength;
    if (rssi >= -30) {
        signalStrength = 100;
    } else if (rssi <= -100) {
        signalStrength = 0;
    } else {
        // Linear scale from -100 to -30
        signalStrength = ((rssi + 100) * 100) / 70;
    }
    
    // Update all shared state atomically within critical section
    gLastRssiPercentage = (uint8_t)signalStrength;
    if (gStateMachineContext.pWifiSettings != NULL) {
        gStateMachineContext.pWifiSettings->rssi_percent = (uint8_t)signalStrength;
    }
    if (gRssiUpdatePending) {
        gRssiUpdateComplete = true;
        gRssiUpdatePending = false;
    }
    // #382 sub-bug 1: chip confirmed it's associated to the BSS we know
    // about (assocHandle matched above) — signal the next ProcessState
    // pump to repair STA_CONNECTED if it drifted.  Don't touch
    // eventFlags here: this callback runs from WDRV_WINC_Tasks
    // (priority 2, same as app_WifiTask, time-sliced), so it only records
    // the request; the next ProcessState pump applies it (Qodo #451 review).
    //
    // Capture the assocHandle alongside the pending flag so Phase 1
    // can detect a disconnect race: if StaEventCallback clears
    // gStateMachineContext.assocHandle between this point and the
    // next ProcessState pump, the snapshot vs live compare in Phase 1
    // will mismatch and the repair will be skipped (Qodo #451 pass 3
    // "Stale reconcile sets connected" finding).
    gStaReconcilePendingHandle = assocHandle;
    gStaReconcilePending = true;
    taskEXIT_CRITICAL();
    // No logging in ISR/callback context - keep it minimal
}

// Association-info callback for wifi_manager_GetBSSID. Runs in
// WDRV_WINC_Tasks context (same priority as app_WifiTask) — keep minimal,
// no logging. Captures the peer (AP) MAC into gLastBssid.
static void BssidEventCallback(DRV_HANDLE handle, WDRV_WINC_ASSOC_HANDLE assocHandle,
                               const WDRV_WINC_SSID *const pSSID,
                               const WDRV_WINC_MAC_ADDR *const pPeerAddress,
                               WDRV_WINC_AUTH_TYPE authType, int8_t rssi) {
    taskENTER_CRITICAL();
    if (assocHandle == WDRV_WINC_ASSOC_HANDLE_INVALID ||
        assocHandle != gStateMachineContext.assocHandle ||
        pPeerAddress == NULL) {
        taskEXIT_CRITICAL();
        return;
    }
    memcpy((void *) gLastBssid, pPeerAddress->addr, WDRV_WINC_MAC_ADDR_LEN);
    gBssidUpdateComplete = true;
    taskEXIT_CRITICAL();
}

static void DhcpEventCallback(DRV_HANDLE handle, uint32_t ipAddress) {
    char s[INET_ADDRSTRLEN] = {0};
    UNUSED(s);
    const uint32_t linkGen = StaLinkGen();  // #1580: before anything is decided

    // Validate we have an active association before processing DHCP
    if (gStateMachineContext.assocHandle == WDRV_WINC_ASSOC_HANDLE_INVALID) {
        return;
    }

    if (GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED)) {
        // In AP mode, this callback is triggered when DHCP assigns an IP to a client
        LOG_D("AP Mode: DHCP assigned IP %s to a client\r\n", inet_ntop(AF_INET, &ipAddress, s, sizeof (s)));
    } else if (GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED)) {
        // In STA mode, this is our IP address from the DHCP server
        gStateMachineContext.pWifiSettings->ipAddr.Val = ipAddress;
        mdns_responder_UpdateIp(ipAddress);  // #345: A record valid once lease known
        LOG_D("STA Mode: Station IP address is %s\r\n", inet_ntop(AF_INET, &ipAddress, s, sizeof (s)));
        // #1580: the link is established; close the link-loss episode, if
        // one is open, with one line that pairs with its "STA Disconnected"
        // LOG_E.
        uint32_t episodeAttempts = 0;
        uint32_t episodeMs = 0;
        if (StaLinkEpisodeClose(linkGen, &episodeAttempts, &episodeMs)) {
            LOG_E("WiFi STA link restored: re-associated after %lu attempts, %lu ms",
                  (unsigned long)episodeAttempts, (unsigned long)episodeMs);
        }
    }
}

// Invalidate every STA link-derived cached value (#517).  Called from each
// teardown path — disconnect, disable, Deinit (POW:STAT 0 / reboot), and
// hard reset — so:
//   1. SYST:COMM:LAN:RSSI / ADDRess? (and BSSID? once #516 lands) can't
//      report a link that no longer exists.  assocHandle == INVALID is the
//      first gate both wifi_manager_GetRSSI and #516's _GetBSSID check, so
//      clearing it here is the load-bearing fix that makes those queries
//      fail cleanly; ipAddr separately feeds ADDRess?.
//   2. A stale assocHandle can't make a later WDRV_WINC_IPUseDHCPSet observe
//      isConnected==true and return REQUEST_ERROR (the #467/#425 re-enable
//      wedge class).
// Previously assocHandle was cleared ONLY by the async StaEventCallback on a
// WINC-reported disconnect — never on Deinit/power-down/disable, so the
// cached values survived the radio going down.  Idempotent and safe to call
// from any task context (USB pri 7 or WifiTask pri 2).
static void InvalidateStaLinkState(void) {
    // Act only on a genuine STA-link teardown — never while an AP is up.
    //
    // !AP_STARTED is the hard guard: while an AP is actually running, ipAddr
    // holds the AP's OWN IP (read at AP start, ~line 1069) and assocHandle is
    // irrelevant, so we must not touch STA link state.  This matters because
    // STA_DISCONNECTED also fires for AP-client disconnects (ApEventCallback).
    //
    // The STA-context predicate is an OR of the configured mode and the
    // runtime flags, because each covers a blind spot of the other and BOTH
    // are needed:
    //   - networkMode==STA catches the disable path (and Deinit/HardReset from
    //     STA): those reset STA_STARTED/STA_CONNECTED *before* calling this
    //     helper (~line 1331), so a runtime-flag-only gate would early-return
    //     and skip the clear — re-introducing the #467 re-enable wedge.
    //   - STA_STARTED || STA_CONNECTED catches a STA->AP APPLY, which flips
    //     networkMode to AP synchronously while STA is still tearing down; a
    //     networkMode-only gate would skip and leak the stale STA assocHandle.
    // (Qodo /agentic_review pass 1 + /improve passes 2-3.)
    if (gStateMachineContext.pWifiSettings == NULL) {
        return;
    }
    // Take a SINGLE coherent snapshot of the state-flag bitmask and mode, then
    // make all gate decisions against the snapshot.  This helper can run on the
    // USB task (Deinit/HardReset) while the WifiTask mutates the flags, so
    // reading them separately for each of the three checks below could straddle
    // a concurrent flip and observe an inconsistent AP/STA combination.
    // Snapshot the uint16_t .value field specifically — that is the atomic unit
    // (wifi_manager_stateFlag_t is a struct, so copying the whole struct would
    // be a multi-word, non-atomic copy).  A single 16-bit load is atomic on
    // PIC32MZ; no critical section needed (Qodo /agentic_review pass 4 +
    // /improve pass 5).
    const uint16_t flags = gStateMachineContext.eventFlags.value;
    const wifi_manager_networkMode_t mode = gStateMachineContext.pWifiSettings->networkMode;
    if (flags & WIFI_MANAGER_STATE_FLAG_AP_STARTED) {
        return;
    }
    const bool staContext =
        (mode == WIFI_MANAGER_NETWORK_MODE_STA) ||
        (0u != (flags & WIFI_MANAGER_STATE_FLAG_STA_STARTED)) ||
        (0u != (flags & WIFI_MANAGER_STATE_FLAG_STA_CONNECTED));
    if (!staContext) {
        return;
    }
    // assocHandle == INVALID is the load-bearing fix: both GetRSSI and #516's
    // GetBSSID gate on it, and it stops a later IPUseDHCPSet from observing a
    // stale isConnected==true (#467/#425 re-enable wedge class).
    gStateMachineContext.assocHandle = WDRV_WINC_ASSOC_HANDLE_INVALID;
    gStateMachineContext.pWifiSettings->ipAddr.Val = 0;
    // Also clear the USER-FACING RSSI cache: SCPI_LANSsidStrengthGet (SSIDSTR?)
    // returns pWifiSettings->rssi_percent as a fallback when a fresh GetRSSI
    // fails, so without this a stale RSSI survives a teardown where the
    // STA_DISCONNECTED handler (which already zeroes rssi_percent) doesn't run
    // — e.g. Deinit/HardReset/disable.  Matches the STA_DISCONNECTED handler
    // (Qodo /agentic_review pass 6).
    gStateMachineContext.pWifiSettings->rssi_percent = 0;
    // Clear the internal RSSI state tuple (pending + complete + value) as one
    // coherent snapshot under the same critical section the query path
    // (GetRSSI) uses, so a concurrent reader never sees a mixed state.
    taskENTER_CRITICAL();
    gRssiUpdatePending = false;
    gRssiUpdateComplete = false;
    gLastRssiPercentage = 0;
    // Clear the BSSID cache too (#516). GetBSSID gates on assocHandle (cleared
    // above), but on re-association the handle goes valid again before the new
    // STA_CONNECTED prefetch completes — without this, a stale prior-AP BSSID
    // could be returned in that window. Mirrors the RSSI clear.
    gBssidUpdateComplete = false;
    memset((void *) gLastBssid, 0, sizeof(gLastBssid));
    taskEXIT_CRITICAL();
}

// #1583: the STA link-state clear for a queued disconnect event.
//
// A teardown's own disconnect can be HANDLED after the new link's CONNECTED
// callback has stored the new association: both callbacks can land between
// two WifiTask iterations.  StaEventCallback clears assocHandle for the old
// link when it queues a disconnect, so a valid handle here, on a teardown
// event, is the NEW link's.  Keep it and its address (a DHCP callback rejects
// an invalid handle, so erasing it left the new link without an address,
// RSSI or BSSID until another connection cycle); the CONNECTED callback
// cleared any older address, so the address kept is the new lease or 0.
// Clear only the old link's cached RSSI/BSSID.  A plain STA_DISCONNECTED is unchanged.  One critical
// section, so a Deinit on a higher-priority task cannot clear the handle
// between the read and the restore and have it put back.
static void InvalidateStaLinkStateForDisconnect(uint16_t event) {
    taskENTER_CRITICAL();
    const WDRV_WINC_ASSOC_HANDLE current = gStateMachineContext.assocHandle;
    const bool newerLink =
            (WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED == event) &&
            (WDRV_WINC_ASSOC_HANDLE_INVALID != current) &&
            (NULL != gStateMachineContext.pWifiSettings);
    const uint32_t ip = newerLink ? gStateMachineContext.pWifiSettings->ipAddr.Val : 0u;
    InvalidateStaLinkState();
    if (newerLink) {
        gStateMachineContext.assocHandle = current;
        gStateMachineContext.pWifiSettings->ipAddr.Val = ip;
    }
    taskEXIT_CRITICAL();
}

static void ApEventCallback(DRV_HANDLE handle, WDRV_WINC_ASSOC_HANDLE assocHandle, WDRV_WINC_CONN_STATE currentState, WDRV_WINC_CONN_ERROR errorCode) {
    // Validate this callback is for a valid association and we're in AP mode
    if (assocHandle == WDRV_WINC_ASSOC_HANDLE_INVALID) {
        return;
    }
    if (!GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED)) {
        return;  // Ignore callbacks when not in AP mode (e.g., during mode switching)
    }

    if (WDRV_WINC_CONN_STATE_CONNECTED == currentState) {
        LOG_D("AP mode: Station connected\r\n");
        // Its own event type, not STA_CONNECTED: the handler re-checks
        // AP_STARTED -- the flag tested above -- when it consumes this (#1060).
        SendEvent(WIFI_MANAGER_EVENT_AP_CLIENT_CONNECTED);
    } else if (WDRV_WINC_CONN_STATE_DISCONNECTED == currentState) {
        LOG_D("AP mode: Station disconnected\r\n");
        SendEvent(WIFI_MANAGER_EVENT_STA_DISCONNECTED);
    }
}

static void StaEventCallback(DRV_HANDLE handle, WDRV_WINC_ASSOC_HANDLE assocHandle, WDRV_WINC_CONN_STATE currentState, WDRV_WINC_CONN_ERROR errorCode) {
    if (WDRV_WINC_CONN_STATE_CONNECTED == currentState) {
        // #1580/#1583: read first.  Every teardown clears STA_STARTED before
        // it arms, so a callback preempted before this read fails the check
        // below; one preempted after it sees a changed window.
        const TickType_t windowAtEntry = gApplyTeardownStartTick;
        // Validate we're in STA mode before accepting connection
        if (!GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED)) {
            /* #945 r1: a connect that was still in flight when WiFi was
             * disabled. The disable's BSSDisconnect could not cancel it: the
             * driver refuses it while isConnected is false
             * (wdrv_winc_sta.c, REQUEST_ERROR), and the m2m layer documents a
             * disconnect outside the connected state as having no effect
             * (m2m_wifi.h, m2m_wifi_disconnect @pre). So the chip associates
             * now, after the disable; drop it here. The driver set
             * isConnected before this callback (wdrv_winc.c,
             * M2M_WIFI_RESP_CON_STATE_CHANGED), and m2m_hif.c releases the
             * HIF semaphore before it dispatches callbacks, so the request can
             * be issued from here. The window demotes the code-0 disconnect
             * it causes. Only while disabled: a mode switch or reconfigure
             * that clears STA_STARTED issues its own disconnect or connect. */
            if ((NULL != gStateMachineContext.pWifiSettings) &&
                !gStateMachineContext.pWifiSettings->isEnabled) {
                ArmTeardownWindow();
                if (WDRV_WINC_STATUS_OK == WDRV_WINC_BSSDisconnect(handle)) {
                    LOG_I("WiFi: dropped an association completed after disable (#945)");
                }
            }
            return;  // Ignore callbacks when not in STA mode (e.g., during mode switching)
        }
        LOG_D("STA mode: Station connected\r\n");
        // #1580/#1583: the new connect completed, so the APPLY teardown it
        // belongs to is over.  End its window, so losing THIS association is
        // a genuine link loss, not the teardown's own disconnect.  Only if no
        // teardown was armed since this callback began: one preempted across
        // a newer APPLY must not end that APPLY's window.
        EndApplyTeardownWindowIfUnchanged(windowAtEntry);
        // #1583: a new association has no lease yet (STA is DHCP-only, and
        // DhcpEventCallback sets the address after this callback), so in STA
        // mode an address still here is an older link's. Clearing it means a
        // queued teardown handled after this callback keeps only the new
        // link's. Only while the configured mode is STA and no AP is up: the
        // field is also the AP's address, and an APPLY to AP copies its
        // settings in before its REINIT runs (audit r4). That copy runs on a
        // higher-priority task, so the mode is read and the field cleared in
        // one critical section.
        taskENTER_CRITICAL();
        if (!GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED) &&
            (NULL != gStateMachineContext.pWifiSettings) &&
            (WIFI_MANAGER_NETWORK_MODE_STA == gStateMachineContext.pWifiSettings->networkMode)) {
            gStateMachineContext.pWifiSettings->ipAddr.Val = 0;
        }
        taskEXIT_CRITICAL();
        gStateMachineContext.assocHandle = assocHandle;  // Store association handle for RSSI queries
        // #1580: an association is not yet a link; the episode closes at the
        // lease (DhcpEventCallback).
        SendEvent(WIFI_MANAGER_EVENT_STA_CONNECTED);
    } else if (WDRV_WINC_CONN_STATE_DISCONNECTED == currentState && errorCode != WDRV_WINC_CONN_ERROR_INPROGRESS) {
        // #1583: read first, before STA_STARTED is (see the CONNECTED branch).
        const TickType_t windowAtEntry = gApplyTeardownStartTick;
        // Only process disconnect for our current connection or if already invalid
        if (assocHandle != gStateMachineContext.assocHandle &&
            gStateMachineContext.assocHandle != WDRV_WINC_ASSOC_HANDLE_INVALID) {
            return;  // Stale disconnect callback from previous connection
        }
        // #1580: whether an ESTABLISHED link ended is decided by `linkUp`
        // (an STA lease), not by the handle: the WINC can report CONNECTED
        // during a handshake it then fails.  The generation is read first, so
        // an abandon after this point wins.
        const uint32_t linkGen = StaLinkGen();
        const char *reason =
              (errorCode == WDRV_WINC_CONN_ERROR_AUTH) ? "Auth Failed" :
              (errorCode == WDRV_WINC_CONN_ERROR_ASSOC) ? "Association Failed" :
              (errorCode == WDRV_WINC_CONN_ERROR_SCAN) ? "Scan Failed" :
              (errorCode == WDRV_WINC_CONN_ERROR_NOCRED) ? "No Credentials" :
              "Unknown";
        // #423: demote LOG_E only when the disconnect callback arrives
        // within the short window after an APPLY-driven teardown was
        // initiated (ArmApplyTeardownDeadline, called at each call site).
        // This decouples the demotion decision from gApplyInProgress /
        // STA_CONNECTED, both of which are cleared synchronously by the
        // REINIT and HardReset paths before the async callback fires
        // (Qodo round-2 finding #1).
        //
        // #1583: but a fresh BSSConnect can fail INSIDE the window: the
        // STA restart path connects ~500 ms after arming it, and an absent
        // AP fails the scan ~1.5 s later.  Demoted, its ERROR then dropped
        // the retry and the STA never reconnected.  A nonzero code is a
        // connect attempt failing (scan/join/auth/assoc, m2m_types.h); the
        // disconnect a teardown requests reports 0.  STA_STARTED set means
        // the teardown already issued its new connect.  Both, read here at
        // the callback (by the time the queued ERROR runs, a REINIT may
        // have changed the flags), mean the teardown is over: end the
        // window, so this logs as LOG_E and the ERROR takes the normal
        // backoff retry.
        const bool connectFailed =
                (0 != (int) errorCode) &&
                GetEventFlagStatus(gStateMachineContext.eventFlags,
                                   WIFI_MANAGER_STATE_FLAG_STA_STARTED);
        if (connectFailed) {
            EndApplyTeardownWindowIfUnchanged(windowAtEntry);
        }
        bool isApplyTeardown = IsWithinApplyTeardownWindow();
        if (isApplyTeardown) {
            LOG_I("WiFi STA Disconnected during APPLY teardown - errorCode=%d (%s)\r\n",
                  errorCode, reason);
        } else {
            LOG_E("WiFi STA Disconnected - Error Code: %d, Time: %u ticks, Reason: %s\r\n",
                  errorCode, (unsigned int)xTaskGetTickCount(), reason);
        }
        StaLinkEpisodeOpen(linkGen, !isApplyTeardown);  // #1580: also ends `linkUp`
        gStateMachineContext.assocHandle = WDRV_WINC_ASSOC_HANDLE_INVALID;  // Clear association handle
        SendEvent(isApplyTeardown ? WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED
                                  : WIFI_MANAGER_EVENT_STA_DISCONNECTED);
    }
}

#define UDP_BUFFER_SIZE 1460

static void SocketEventCallback(SOCKET socket, uint8_t messageType, void *pMessage) {
    static uint8_t udpBuffer[UDP_BUFFER_SIZE];

    // #377: iperf2 first claim — when an iperf benchmark is running it owns
    // its own listen + data sockets and dispatches the full state machine
    // here.  Skip the wifi_tcp_server / UDP-discovery cases below if iperf2
    // handles the event.
    if (Iperf2_HandleSocketEvent(socket, messageType, pMessage)) {
        return;
    }

    /* #345: the mDNS responder owns its own UDP socket; let it claim its own
     * BIND/RECVFROM/SENDTO events before the discovery/TCP handling below.
     * OwnsSocket is false unless mDNS is active AND this is its socket, so the
     * discovery/TCP paths are unaffected. */
    if (mdns_responder_OwnsSocket(socket)) {
        mdns_responder_HandleSocketEvent(socket, messageType, pMessage);
        return;
    }

    switch (messageType) {
        case SOCKET_MSG_BIND:
        {
            tstrSocketBindMsg *pBindMessage = (tstrSocketBindMsg*) pMessage;
            if ((NULL != pBindMessage) && (0 == pBindMessage->status)) {
                if (socket == gStateMachineContext.udpServerSocket) {
                    LOG_D("UDP socket bind successful (socket=%d), starting recvfrom on port %d\r\n", socket, WIFI_MANAGER_UDP_LISTEN_PORT);
                    recvfrom(socket, udpBuffer, UDP_BUFFER_SIZE, 0);
                    SendEvent(WIFI_MANAGER_EVENT_UDP_SOCKET_CONNECTED);
                } else if (gStateMachineContext.pTcpServerContext != NULL &&
                           socket == gStateMachineContext.pTcpServerContext->serverSocket) {
                    listen(gStateMachineContext.pTcpServerContext->serverSocket, 0);
                }
            } else {
                LOG_E("Socket bind failed (socket=%d, status=%d)", socket,
                      (pBindMessage != NULL) ? pBindMessage->status : -1);
                // Close failed socket to clean up resources
                if (socket >= 0) {
                    shutdown(socket);
                }
                if (socket == gStateMachineContext.udpServerSocket) {
                    gStateMachineContext.udpServerSocket = -1;
                } else if (gStateMachineContext.pTcpServerContext != NULL &&
                           socket == gStateMachineContext.pTcpServerContext->serverSocket) {
                    gStateMachineContext.pTcpServerContext->serverSocket = -1;
                    // #560 Opt 0: socketOpenFails is also written from
                    // wifi_tcp_server_OpenSocket (app_WifiTask) — guard the
                    // cross-task RMW (this runs on the WINC driver task).
                    taskENTER_CRITICAL();
                    gStateMachineContext.pTcpServerContext->socketOpenFails++;
                    taskEXIT_CRITICAL();
                }
                SendEvent(WIFI_MANAGER_EVENT_LINK_ERROR);  // #1583 r2: a socket event
            }
            break;
        }
        case SOCKET_MSG_LISTEN:
        {
            tstrSocketListenMsg *pListenMessage = (tstrSocketListenMsg*) pMessage;

            if ((NULL != pListenMessage) && (0 == pListenMessage->status) && (socket == gStateMachineContext.pTcpServerContext->serverSocket)) {
                accept(gStateMachineContext.pTcpServerContext->serverSocket, NULL, NULL);
            } else {
                // #475: include status + socket fd so the listen failure is
                // diagnosable from SYST:LOG? — previously this said only
                // "Error Socket Listen" with no detail, so the heap-pressure
                // hypothesis couldn't be confirmed from the captured logs.
                LOG_E("TCP: listen() failed sock=%d expected=%d status=%d",
                      socket,
                      (gStateMachineContext.pTcpServerContext != NULL)
                          ? gStateMachineContext.pTcpServerContext->serverSocket : -1,
                      (pListenMessage != NULL) ? pListenMessage->status : -1);
                if (gStateMachineContext.pTcpServerContext != NULL) {
                    gStateMachineContext.pTcpServerContext->listenFails++;  // #560 Opt 0
                }
                SendEvent(WIFI_MANAGER_EVENT_LINK_ERROR);  // #1583 r2: a socket event
            }
            break;
        }
        case SOCKET_MSG_ACCEPT:
        {
            tstrSocketAcceptMsg *pAcceptMessage = (tstrSocketAcceptMsg*) pMessage;

            if (NULL != pAcceptMessage) {
                char s[20];
                (void)s;  // May be unused when LOG_D is disabled
                // One client per port (#452), and a reused number adopts
                // (#1410): wifi_tcp_server_AdmitAccepted holds the whole
                // decision, including why the refusal shuts down the NEW
                // socket and never the active client's.
                if (!wifi_tcp_server_AdmitAccepted(pAcceptMessage->sock)) {
                    break;
                }
                // #1428 r7: a RECV notification still pending here belongs to
                // the previous connection (CloseClientSocket zeroed its
                // length on both the adopt and the empty-slot path). Left
                // set, WifiTask would consume it and run a zero-length
                // ProcessReceivedBuff -- which writes readBuffer[0] -- while
                // the recv() armed below may be copying the new client's
                // first chunk into that buffer. WifiTask (higher priority)
                // checks and clears the flag with nothing blocking between,
                // so it is never mid-consume when this task runs.
                gTcpRxPending = false;
                LOG_D("Connection from %s:%d\r\n", inet_ntop(AF_INET, &pAcceptMessage->strAddr.sin_addr.s_addr, s, sizeof (s)), pAcceptMessage->strAddr.sin_port);
                // A failed arm must close, as the #1418 re-arm below does: a
                // refused request (SOCK_ERR_BUFFER_FULL) leaves nothing
                // pending at the module, and this handler does not retry, so
                // kept open the client is published but deaf -- connected,
                // never answered -- until the idle watchdog frees the slot.
                // (The vendored recv() also used to leave its pending flag set
                // on a refusal, making every later recv() a silent no-op; the
                // #1733 patch clears it on a refusal.) Closed, the slot is free for the next
                // accept, and the host sees the end unless the close request
                // is refused as well.
                if (recv(gStateMachineContext.pTcpServerContext->client.clientSocket, gStateMachineContext.pTcpServerContext->client.readBuffer, WIFI_RBUFFER_SIZE, 0) != SOCK_ERR_NO_ERROR) {
                    LOG_E("TCP: accept recv arm failed sock=%d; closing the client",
                          (int)pAcceptMessage->sock);
                    wifi_tcp_server_CloseClientSocket();
                }

            } else {
                // #475: accept() arriving with a NULL message indicates a
                // WINC SDK / HIF state break.  Log the callback-provided
                // socket arg directly — for SOCKET_MSG_ACCEPT, WINC passes
                // sListenSock (winc/drv/socket/socket.c:227-254), which is
                // the authoritative listen-socket fd at the moment the
                // failure occurred.  pTcpServerContext->serverSocket could
                // be -1 already if a concurrent error path reset it.
                LOG_E("TCP: accept() failed listen-sock=%d (NULL msg)", socket);
                if (gStateMachineContext.pTcpServerContext != NULL) {
                    gStateMachineContext.pTcpServerContext->acceptFails++;  // #560 Opt 0
                }
                SendEvent(WIFI_MANAGER_EVENT_LINK_ERROR);  // #1583 r2: a socket event
            }
            break;
        }
        case SOCKET_MSG_RECV:
        {
            tstrSocketRecvMsg *pRecvMessage = (tstrSocketRecvMsg*) pMessage;

            if ((NULL != pRecvMessage) && (pRecvMessage->s16BufferSize > 0)) {
                // #353 Option 2: defer ProcessReceivedBuff + recv re-arm to
                // WifiTask context. See gTcpRxPending comment above. The
                // WINC driver buffers subsequent TCP data internally until
                // we call recv() again, so missing this tick's re-arm is
                // safe.
                gStateMachineContext.pTcpServerContext->client.readBufferLength = pRecvMessage->s16BufferSize;
                gStateMachineContext.pTcpServerContext->client.lastActivityTick = xTaskGetTickCount(); // #663: RX activity resets the idle clock
                gTcpRxPending = true;
                wifi_tcp_server_NoteRecvData();   // #1418

            } else if ((NULL != pRecvMessage) &&
                       wifi_tcp_server_TakeAdoptedLatchedAbort(socket, pRecvMessage->s16BufferSize)) {
                // #1418: the predecessor's reset, reported to this client's
                // first receive. The driver cleared its pending flag on this
                // reply; the same recv() call as the accept arm. A re-arm that
                // fails would leave nothing pending -- no data and no reset
                // would ever be reported, and only the idle watchdog would
                // free the slot -- so close instead, as before #1418.
                LOG_I("TCP: adopted sock=%d's first receive aborted; taken as the old "
                      "connection's reset, re-armed once (#1418)", (int)socket);
                if (recv(gStateMachineContext.pTcpServerContext->client.clientSocket, gStateMachineContext.pTcpServerContext->client.readBuffer, WIFI_RBUFFER_SIZE, 0) != SOCK_ERR_NO_ERROR) {
                    LOG_E("TCP: #1418 re-arm failed; closing the adopted client");
                    wifi_tcp_server_CloseClientSocket();
                }
            } else if ((NULL != pRecvMessage) &&
                       ((pRecvMessage->s16BufferSize == SOCK_ERR_NO_ERROR) ||
                        (pRecvMessage->s16BufferSize == SOCK_ERR_CONN_ABORTED))) {
                // #1381: the peer ended the session. socket.h documents 0 as
                // "connection closed" and SOCK_ERR_CONN_ABORTED (-12) as
                // "closed (reset) by the peer"; on this module an ordinary
                // FIN also arrives as -12 (measured, #1381), so the host
                // cannot tell a FIN from an RST. Either way it is the end of
                // a session, not a device fault: close at INFO, with the code.
                LOG_I("TCP: client sock=%d closed by the peer (recv status %d)",
                      (int)socket, (int)pRecvMessage->s16BufferSize);
                if (pRecvMessage->s16BufferSize == SOCK_ERR_CONN_ABORTED) {
                    wifi_tcp_server_ClientGone(socket);   // #1407: no close to the module
                } else {
                    wifi_tcp_server_CloseClientSocket();
                }
            } else {
                // A NULL message, or any other negative status: a receive
                // error. Keep the error, and say which one (#1381).
                LOG_E("TCP: recv failed sock=%d status %d; closing the client",
                      (int)socket,
                      (NULL != pRecvMessage) ? (int)pRecvMessage->s16BufferSize : 0);
                wifi_tcp_server_CloseClientSocket();
            }
            break;
        }
        case SOCKET_MSG_RECVFROM:
        {
            tstrSocketRecvMsg *pstrRx = (tstrSocketRecvMsg*) pMessage;
            if (pstrRx->s16BufferSize > 0 && socket == gStateMachineContext.udpServerSocket) {
                //get the remote host address and port number
                uint16_t u16port = _htons(pstrRx->strRemoteAddr.sin_port);
                uint32_t strRemoteHostAddr = pstrRx->strRemoteAddr.sin_addr.s_addr;
                char s[20];
                inet_ntop(AF_INET, &strRemoteHostAddr, s, sizeof (s));
                (void)s; (void)u16port;  // May be unused when LOG_D is disabled
                LOG_D("\r\nUDP Discovery: Received frame with size=%d\r\nHost address=%s\r\nPort number = %d\r\n", pstrRx->s16BufferSize, s, u16port);
                LOG_D("UDP Discovery: Frame Data : %.*s\r\n", pstrRx->s16BufferSize, (char*) pstrRx->pu8Buffer);
                uint16_t announcePacktLen = UDP_BUFFER_SIZE;
                wifi_manager_FormUdpAnnouncePacketCB(gStateMachineContext.pWifiSettings, udpBuffer, &announcePacktLen);
                struct sockaddr_in addr;
                addr.sin_family = AF_INET;
                // Always respond to sender's source port (standard UDP behavior)
                addr.sin_port = pstrRx->strRemoteAddr.sin_port;
                addr.sin_addr.s_addr = pstrRx->strRemoteAddr.sin_addr.s_addr;
                LOG_D("UDP Discovery: Sending response to %s:%d (packet size: %d, socket=%d)\r\n", s, _htons(addr.sin_port), announcePacktLen, socket);
                // Use the socket parameter, not gStateMachineContext.udpServerSocket
                sendto(socket, udpBuffer, announcePacktLen, 0, (struct sockaddr*) &addr, sizeof (struct sockaddr_in));
                recvfrom(socket, udpBuffer, UDP_BUFFER_SIZE, 0);
            } else if (pstrRx->s16BufferSize > 0) {
                LOG_D("UDP packet received on unexpected socket %d (expected %d)\r\n", socket, gStateMachineContext.udpServerSocket);
            }
        }
            break;

        case SOCKET_MSG_SENDTO:
        {
            LOG_D("UDP Send Success\r\n");
            break;
        }
        case SOCKET_MSG_SEND:
        {
            // #956 hardening (defense in depth — NOT a proven live bug): only
            // the streaming client's own socket may move the in-flight ring or
            // the send counters.  Today nothing else can reach here — iperf2 and
            // the mDNS responder claim their sockets at the top of this callback
            // and UDP discovery arrives as SOCKET_MSG_SENDTO, a different message
            // type — so this has never been observed to fire.  But nothing
            // structurally prevents a future socket from aliasing the handler,
            // and if one did it would pop a ring slot it never pushed, which is
            // precisely the mis-pairing #956 exists to eliminate.  Note this also
            // skips for clientSocket == -1 (no client), where a completion cannot
            // belong to us by definition.
            if (gStateMachineContext.pTcpServerContext != NULL && pMessage != NULL &&
                socket == gStateMachineContext.pTcpServerContext->client.clientSocket) {
                // #1388: the ring pop, the counters and the re-arm live in
                // wifi_tcp_server_SendCompleted, next to the other writers of
                // tcpInFlight and the snapshot that reads it.
                wifi_tcp_server_SendCompleted(*(int16_t*)pMessage);
            }
        }
            break;
        default:
        {
            break;
        }
    }
}
//===========================================================
//=====================Private Functions=====================

/* #1182: eventFlags.value is ONE 16-bit word written by more than one task
 * (app_WifiTask, and the SCPI/USB task via ProcessStateNoTcpRx and
 * wifi_manager_RequestWifiFirmwareUpdate). `|=` and `&= ~` are load/modify/
 * store, so a write from another task landing between the load and the store
 * is silently erased. The critical section is therefore taken INSIDE the
 * primitives, so no caller has to remember it.
 *
 * Task context only: taskENTER_CRITICAL is illegal in an ISR. No ISR reaches
 * these (the WINC callbacks deliberately do not write eventFlags -- see the
 * note by gStaReconcilePending). Nesting inside a caller's own critical
 * section is legal in task context. The section holds the flag word ONLY: no
 * logging, allocation or SendEvent inside it. */
static void __attribute__((unused)) SetEventFlag(wifi_manager_stateFlag_t *pEventFlagState, uint16_t flag) {
    taskENTER_CRITICAL();
    pEventFlagState->value = pEventFlagState->value | flag;
    taskEXIT_CRITICAL();
}

static void __attribute__((unused)) ResetEventFlag(wifi_manager_stateFlag_t *pEventFlagState, uint16_t flag) {
    taskENTER_CRITICAL();
    pEventFlagState->value = pEventFlagState->value & (~flag);
    taskEXIT_CRITICAL();
}

/* #1182: clear every flag EXCEPT those in keepMask, as ONE atomic step, and
 * return what is left. MainState ENTRY used to read the flags it wanted to
 * keep into locals, memset the whole word, and re-set them: a flag another
 * task set between the read and the memset was erased, and the restore was a
 * second, separate write. Returning the surviving value lets the caller act on
 * exactly what is stored after the reset. */
static uint16_t __attribute__((unused)) ResetEventFlagsExcept(wifi_manager_stateFlag_t *pEventFlagState, uint16_t keepMask) {
    uint16_t remaining;
    taskENTER_CRITICAL();
    pEventFlagState->value = pEventFlagState->value & keepMask;
    remaining = pEventFlagState->value;
    taskEXIT_CRITICAL();
    return remaining;
}

static uint8_t __attribute__((unused)) GetEventFlagStatus(wifi_manager_stateFlag_t eventFlagState, uint16_t flag) {
    if (eventFlagState.value & flag)
        return 1;
    else
        return 0;
}

/**
 * Helper function to properly reset the WINC module after deinit.
 * This works around a bug in the Microchip WINC driver where WDRV_WINC_Deinitialize
 * leaves the module in reset state by asserting reset but never deasserting it.
 */
static void wifi_manager_FixWincResetState(void) {
    // Run Microchip's canonical WINC1500 power-cycle pulse (nm_reset, in
    // drv/common/nm_common.c).  Sequence + timing:
    //
    //   CHIP_EN low + RESET_N low   (held in full reset)
    //   sleep 100 ms
    //   CHIP_EN high                (power on)
    //   sleep 10 ms                 (rail settle)
    //   RESET_N high                (release from reset; chip starts boot)
    //   sleep 10 ms                 (boot before next SPI access)
    //
    // Earlier this function only did a half-reset — Assert(CHIP_EN) +
    // Deassert(RESET_N) — which left the chip "powered but undefined"
    // between Deinit and the next Init.  Across multiple POW:STAT or
    // HRESet cycles, the chip would accumulate stuck state that no
    // amount of partial GPIO toggling could recover (#400 multi-cycle
    // wedge).  The full nm_reset pulse is what Microchip's own driver
    // (nmbus.c:66, nm_common.c:56) uses internally and what their
    // wdrv_winc.c Deinit ends with — aligning ours fixes the
    // unrecoverable-soft-wedge class.
    nm_reset();
}

static bool CloseUdpSocket(SOCKET *pSocket) {
    if (*pSocket != -1) {
        // The WINC driver's shutdown() automatically closes the socket
        shutdown(*pSocket);
    }
    *pSocket = -1;
    return true;
}

static bool OpenUdpSocket(SOCKET *pSocket) {
    bool returnStatus = false;
    *pSocket = socket(AF_INET, SOCK_DGRAM, 0);
    if (*pSocket >= 0) {
        LOG_D("UDP socket created successfully (socket=%d)\r\n", *pSocket);
        struct sockaddr_in addr;
        addr.sin_family = AF_INET;
        addr.sin_port = _htons(WIFI_MANAGER_UDP_LISTEN_PORT);
        addr.sin_addr.s_addr = 0;  // Listen on all interfaces (same as INADDR_ANY)
        int bindResult = bind(*pSocket, (struct sockaddr*) &addr, sizeof (struct sockaddr_in));
        (void)bindResult;  // May be unused when LOG_D is disabled
        LOG_D("UDP socket bind result: %d\r\n", bindResult);
        returnStatus = true;
    } else {
        LOG_E("Failed to create UDP socket\r\n");
    }
    return returnStatus;
}

/**
 * #1351: the MAC suffix ("-95A7") the WINC gives the default name, kept from
 * the first ApplyDefaultSuffixAndDeviceName since boot. The MAC is the WINC's
 * own and does not change, so the suffix stays valid after the WINC is closed:
 * a runtime SSID or host name of exactly "DAQiFi" is given this suffix at the
 * next Wi-Fi start, whenever it got there (LAN:SSID, FACRESET, LOAD). Reporters
 * derive the name from the value through wifi_manager_ReportedName rather than
 * remembering that a suffix was once applied, which went stale the moment the
 * bare default was written back while Wi-Fi was up (#1266 had a flag here).
 * Writers: the WiFi task (ApplyDefaultSuffixAndDeviceName, under a critical
 * section) and wifi_manager_BootInit before the scheduler starts (retained RAM
 * across MCLR, #409). Readers on the USB/TCP SCPI tasks copy both under a
 * critical section, so a suffix is never read half-written.
 */
static char gDefaultNameSuffix[6];
static volatile bool gDefaultNameSuffixKnown = false;

const char *wifi_manager_ReportedName(const char *name, char *buf, size_t bufLen) {
    if (name == NULL) {
        return "";
    }
    if (strcmp(name, "DAQiFi") != 0) {
        return name;
    }
    char suffix[sizeof(gDefaultNameSuffix)];
    bool known;
    taskENTER_CRITICAL();
    known = gDefaultNameSuffixKnown;
    memcpy(suffix, gDefaultNameSuffix, sizeof(suffix));
    taskEXIT_CRITICAL();
    if (!known || buf == NULL || bufLen < WIFI_MANAGER_REPORTED_NAME_LEN) {
        // The MAC has not been read since boot: the name is not known yet.
        return "";
    }
    snprintf(buf, bufLen, "DAQiFi%s", suffix);
    return buf;
}

/**
 * Appends the last 4 hex digits of the MAC address to the default SSID and
 * hostname ("DAQiFi" → "DAQiFi-95A7") so multiple devices are distinguishable.
 * Also syncs the result to the runtime config and sets the WINC device name.
 * The strcmp guard prevents double-appending on repeated calls.
 *
 * #1585: runs on every INIT and REINIT, and a failed connect's retry is a
 * REINIT.  The runtime config is the STAGING copy that LAN:SSID writes and
 * APPLY/SAVE read, so syncing it unconditionally put back the SSID in use
 * over a value the user had staged but not yet applied, and the next APPLY
 * re-applied the old one.  A field is synced only when this call appended
 * the suffix AND the staged value is still the bare default it came from,
 * which is the one case the sync exists for.
 */
static void ApplyDefaultSuffixAndDeviceName(stateMachineInst_t *pInstance) {
    char macSuffix[6];
    uint8_t *mac = pInstance->pWifiSettings->macAddr.addr;
    snprintf(macSuffix, sizeof(macSuffix), "-%02X%02X", mac[4], mac[5]);

    bool ssidSuffixed = false;
    bool hostNameSuffixed = false;
    if (strcmp(pInstance->pWifiSettings->ssid, "DAQiFi") == 0) {
        strncat(pInstance->pWifiSettings->ssid, macSuffix,
                WDRV_WINC_MAX_SSID_LEN - strlen(pInstance->pWifiSettings->ssid));
        ssidSuffixed = true;
    }
    if (strcmp(pInstance->pWifiSettings->hostName, "DAQiFi") == 0) {
        strncat(pInstance->pWifiSettings->hostName, macSuffix,
                WIFI_MANAGER_DNS_CLIENT_MAX_HOSTNAME_LEN - strlen(pInstance->pWifiSettings->hostName));
        hostNameSuffixed = true;
    }

    // Sync the runtime (staging) copy so SCPI queries reflect the suffixed
    // values -- only for a field suffixed just now whose staged value is
    // still the bare default (#1585, see above).
    wifi_manager_settings_t *pRtWifi = BoardRunTimeConfig_Get(
            BOARDRUNTIME_WIFI_SETTINGS);
    if (pRtWifi != NULL) {
        taskENTER_CRITICAL();
        if (ssidSuffixed && (strcmp(pRtWifi->ssid, "DAQiFi") == 0)) {
            strncpy(pRtWifi->ssid, pInstance->pWifiSettings->ssid,
                    WDRV_WINC_MAX_SSID_LEN);
            pRtWifi->ssid[WDRV_WINC_MAX_SSID_LEN] = '\0';
        }
        if (hostNameSuffixed && (strcmp(pRtWifi->hostName, "DAQiFi") == 0)) {
            strncpy(pRtWifi->hostName, pInstance->pWifiSettings->hostName,
                    WIFI_MANAGER_DNS_CLIENT_MAX_HOSTNAME_LEN);
            pRtWifi->hostName[WIFI_MANAGER_DNS_CLIENT_MAX_HOSTNAME_LEN] = '\0';
        }
        taskEXIT_CRITICAL();
    }
    taskENTER_CRITICAL();
    memcpy(gDefaultNameSuffix, macSuffix, sizeof(gDefaultNameSuffix));
    gDefaultNameSuffixKnown = true;
    taskEXIT_CRITICAL();

    // Set DHCP hostname (truncated to WINC limit)
    if (pInstance->wdrvHandle != DRV_HANDLE_INVALID) {
        char devName[M2M_DEVICE_NAME_MAX];
        strncpy(devName, pInstance->pWifiSettings->hostName, sizeof(devName) - 1);
        devName[sizeof(devName) - 1] = '\0';
        if (WDRV_WINC_STATUS_OK != WDRV_WINC_InfoDeviceNameSet(pInstance->wdrvHandle, devName)) {
            LOG_E("[%s:%d]Warning: Could not set device name", __FILE__, __LINE__);
        }
    }
}

static bool SendEvent(wifi_manager_event_t event) {
    if (gEventQH == NULL) {
        // Init hasn't run yet — caller is misusing the API.  Surface as
        // an error rather than silently succeeding.
        LOG_E("WiFi SendEvent: queue not initialized (event=%u)",
              (unsigned)event);
        return false;
    }

    // Bounded timeout: SendEvent can be called from inside
    // wifi_manager_ProcessState (state-machine handlers, deferred-INIT
    // path).  ProcessState holds gProcessStateMutex AND is the
    // queue-drainer.  A blocking portMAX_DELAY send on a full queue
    // would deadlock — the same task can't drain.
    //
    // Detect "I'm already the holder" via xSemaphoreGetMutexHolder and
    // use timeout=0 in that case: waiting can't possibly help when
    // we're the only drainer.  Otherwise 20 ms — long enough for a
    // higher-priority drainer (USB SCPI pump path) to clear room,
    // short enough not to wedge the calling task.
    TickType_t timeout = pdMS_TO_TICKS(20);
    if (gProcessStateMutex != NULL) {
        if (xSemaphoreGetMutexHolder(gProcessStateMutex) ==
            xTaskGetCurrentTaskHandle()) {
            timeout = 0;
        }
    }
    if (xQueueSend(gEventQH, &event, timeout) == pdPASS) {
        return true;
    }

    // DEINIT/INIT are lifecycle-critical: the manager can wedge if these
    // are dropped.  If the queue is full enough that we couldn't even
    // wait 20 ms, something has already gone wrong; drain the queue
    // and force the event in.  Pending stale events would have been
    // invalidated by the lifecycle transition anyway.
    //
    // Use xQueueReceive(timeout=0) drain instead of xQueueReset:
    // FreeRTOS docs warn xQueueReset is unsafe if any task is blocked
    // on the queue (would leave it in inconsistent state).  In our
    // case the only drainer is ProcessState's xQueueReceive(timeout=1)
    // which doesn't block long, but the drain-loop approach is
    // safer-by-construction.
    if (event == WIFI_MANAGER_EVENT_DEINIT ||
        event == WIFI_MANAGER_EVENT_INIT ||
        event == WIFI_MANAGER_EVENT_REINIT) {
        LOG_E("WiFi SendEvent: queue full, draining for lifecycle event=%u",
              (unsigned)event);
        wifi_manager_event_t drop;
        while (xQueueReceive(gEventQH, &drop, 0) == pdPASS) {
            /* drop stale events */
        }
        if (xQueueSend(gEventQH, &event, 0) == pdPASS) {
            return true;
        }
    }
    LOG_E("WiFi SendEvent: queue full (event=%u)", (unsigned)event);
    return false;
}

static wifi_manager_stateMachineReturnStatus_t MainState(stateMachineInst_t * const pInstance, uint16_t event) {
    wifi_manager_stateMachineReturnStatus_t returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_HANDLED;
    switch (event) {
        case WIFI_MANAGER_EVENT_ENTRY:
            returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_HANDLED;
            pInstance->pTcpServerContext = &gTcpServerContext;
            wifi_tcp_server_Initialize(pInstance->pTcpServerContext);
            memset(&pInstance->wifiFirmwareVersion, 0, sizeof (tstrM2mRev));

            /* #1182: ONE atomic step clears every flag except the two that
             * must outlive a state reset, and the firmware-update request is
             * read from what that step left behind. Reading each into a local
             * first and re-setting it afterwards left a window in which a flag
             * set by another task was erased by the memset.
             *
             * WIFI_FW_UPDATE_REQUESTED is a mode request the user made
             * (SYST:COMM:LAN:FWUpdate, set from the SCPI task).
             *
             * TEARDOWN_PENDING (#1060 r4) records a fact about the CHIP -- "a
             * disconnect we issued never reached it" -- that no state
             * transition on our side makes false, so it may be cleared ONLY by
             * a disconnect that reached the chip. A fresh-init fall-through
             * re-enters this ENTRY, and erasing it here ended the unbounded
             * retry after one failed attempt. */
            const uint16_t keptFlags = ResetEventFlagsExcept(&pInstance->eventFlags,
                    WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED |
                    WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
            const bool wifiFwUpdateRequested =
                    (0u != (keptFlags & WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED));
            // #475 step 3 — bulk-clear includes TCP_SOCKET_OPEN flag, so
            // pair it with the matching tick clear to keep observable in
            // sync.
            gListenSocketOpenTick = 0;
            pInstance->udpServerSocket = -1;
            pInstance->wdrvHandle = DRV_HANDLE_INVALID;
            pInstance->assocHandle = WDRV_WINC_ASSOC_HANDLE_INVALID;
            // Clear any retry-backoff deadline carried over from a previous
            // ERROR cycle.  ENTRY also fires on transitions back to
            // MainState (FW-update divert, fresh-init fallback at the
            // bottom of MainState, #437b HardReset re-entry), where a
            // stale deadline would unnecessarily delay the next REINIT
            // attempt by up to 30 s.  Qodo round-3 finding (medium).
            pInstance->retryAfterTick = 0;

            if (wifiFwUpdateRequested) {
                SendEvent(WIFI_MANAGER_EVENT_WIFI_FW_UPDATE_INIT);
            }
            else if (pInstance->pWifiSettings->isEnabled) {
                SendEvent(WIFI_MANAGER_EVENT_INIT);
            }
            break;
        case WIFI_MANAGER_EVENT_WIFI_FW_UPDATE_INIT:
        {
            returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_HANDLED;
            // Bounded BUSY wait (#WINC-recovery): give an in-flight driver
            // init a few seconds to settle, then proceed regardless. On a
            // board whose module firmware doesn't boot, the driver never
            // leaves BUSY/ERROR cleanly, and this used to ping-pong events
            // forever — the bridge (raw nm layer) doesn't need the driver.
            // Tick-deadline budget with hot re-queue (Qodo #592 pass-2:
            // sleeping in the handler holds gProcessStateMutex for up to
            // 3 s, stalling other ProcessState callers such as USB SCPI).
            // The event-loop round trip paces the retries instead; wrap-safe
            // (now - start) < window arithmetic.
            static TickType_t sFwUpdInitSince = 0;
            static bool sFwUpdInitWaiting = false;
            if (WDRV_WINC_Status(sysObj.drvWifiWinc) == SYS_STATUS_BUSY) {
                if (!sFwUpdInitWaiting) {
                    sFwUpdInitWaiting = true;
                    sFwUpdInitSince = xTaskGetTickCount();
                }
                if ((xTaskGetTickCount() - sFwUpdInitSince) < pdMS_TO_TICKS(3000)) {
                    SendEvent(WIFI_MANAGER_EVENT_WIFI_FW_UPDATE_INIT);
                    break;
                }
                LOG_E("FW-update entry: driver still BUSY after 3 s - arming bridge anyway");
            }
            sFwUpdInitWaiting = false;
            sysObj.drvWifiWinc = WDRV_WINC_Initialize(0, NULL);
            SendEvent(WIFI_MANAGER_EVENT_WIFI_FW_UPDATE_READY);
            break;
        }
        case WIFI_MANAGER_EVENT_WIFI_FW_UPDATE_READY:
        {
            SYS_STATUS wincStatus = WDRV_WINC_Status(sysObj.drvWifiWinc);
            // #1602 (fw#1605 final gate): UNINITIALIZED here means the
            // Initialize() in FW_UPDATE_INIT returned a descriptor whose
            // teardown was still pending: after a DEINIT the object is
            // INVALID, so WDRV_WINC_Tasks() returns early and cannot run the
            // UNINITIALIZED case that clears isInit, and Initialize() returns
            // an isInit descriptor unchanged. The driver task tears it down as
            // soon as the object is valid again -- SPI included -- so the
            // bridge would then run against a closed SPI. Re-initialise, as
            // MainState's INIT case does for an UNINITIALIZED object, and wait
            // under the same budget as BUSY. Reachable with a hard reset or a
            // failed-init backoff pending when the update is requested.
            // The object is invalidated first: Initialize() sets isInit before
            // it sets BUSY, and a driver task that ran between the two would
            // see isInit with UNINITIALIZED and tear the new init down.
            //
            // A re-init is a FULL driver init, so READY then waits for it to
            // finish, not 3 s (fw#1605 re-gate 2): a failing init ends in
            // nm_drv_init_start()'s error path, whose nm_spi_deinit() deletes
            // the SPI mutex, and the bridge must not be running when it does.
            // Its bounded waits are up to TIMEOUT (0x2000) x 1 ms for the boot ROM and
            // x 2 ms for firmware start (nmasic.c), ~24.6 s, so the budget is 30 s from
            // the last re-init; the efuse wait before them has no bound (#1611). Only
            // this state takes it; the base's 3 s for an init already in flight is unchanged.
            static TickType_t sFwUpdReadySince = 0;
            static bool sFwUpdReadyWaiting = false;
            static bool sFwUpdReadyReinit = false;
            if (wincStatus == SYS_STATUS_UNINITIALIZED) {
                sysObj.drvWifiWinc = SYS_MODULE_OBJ_INVALID;
                sysObj.drvWifiWinc = WDRV_WINC_Initialize(0, NULL);
                wincStatus = WDRV_WINC_Status(sysObj.drvWifiWinc);
                sFwUpdReadyReinit = true;
                sFwUpdReadyWaiting = true;
                sFwUpdReadySince = xTaskGetTickCount();
            }
            // Same tick-deadline hot re-queue as the INIT wait above; still
            // re-queues READY, not INIT (Qodo #592 imp-0: re-entering INIT
            // re-runs Initialize and compounds the waits into minutes).
            if (wincStatus == SYS_STATUS_BUSY || wincStatus == SYS_STATUS_UNINITIALIZED) {
                if (!sFwUpdReadyWaiting) {
                    sFwUpdReadyWaiting = true;
                    sFwUpdReadySince = xTaskGetTickCount();
                }
                if ((xTaskGetTickCount() - sFwUpdReadySince) <
                        pdMS_TO_TICKS(sFwUpdReadyReinit ? 30000U : 3000U)) {
                    SendEvent(WIFI_MANAGER_EVENT_WIFI_FW_UPDATE_READY);
                    break;
                }
                if (sFwUpdReadyReinit) {
                    LOG_E("FW-update entry: driver re-init still BUSY after 30 s - arming bridge anyway");
                }
            }
            sFwUpdReadyWaiting = false;
            sFwUpdReadyReinit = false;
            SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_INITIALIZED);
            // Failures below used to be completely silent — the FW-update
            // bridge then ran against an unreachable chip and the PC-side
            // programmer saw only bogus chip IDs and NACKs (#WINC-recovery).
            if (wincStatus == SYS_STATUS_READY) {
                int8_t verRet = m2m_wifi_get_firmware_version(&pInstance->wifiFirmwareVersion);
                if (verRet != M2M_SUCCESS) {
                    LOG_E("FW-update entry: WINC version read failed (ret=%d)", (int)verRet);
                    memset(&pInstance->wifiFirmwareVersion, 0, sizeof (tstrM2mRev));
                }
            } else {
                LOG_E("FW-update entry: WINC driver not ready (status=%d)", (int)wincStatus);
            }
            wifi_serial_bridge_Init(&pInstance->serialBridgeContext);
            SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY);
            // Reached steady state for FW-update mode — release APPLY gate (#425).
            // Without this, FW-update mode never clears the gate (no STA_CONNECTED
            // / AP_STARTED in this lifecycle), so APPLY is locked out for 30 s
            // and a misleading "safety release" log fires every FW-update cycle.
            // Reverse store order — see AP_STARTED comment.
            gApplyInProgressDeadlineTick = 0;
            gApplyInProgress = false;
            vTaskResume(pInstance->fwUpdateTaskHandle);
        }
            break;
        case WIFI_MANAGER_EVENT_INIT:
            returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_HANDLED;

            static bool initErrorLogged = false;
            
            // Check if we're already initialized (mode switch without deinit)
            bool alreadyInitialized = GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_INITIALIZED);
            
            if (!alreadyInitialized) {
                if (sysObj.drvWifiWinc == SYS_MODULE_OBJ_INVALID || 
                    WDRV_WINC_Status(sysObj.drvWifiWinc) == SYS_STATUS_UNINITIALIZED) {
                    sysObj.drvWifiWinc = WDRV_WINC_Initialize(0, NULL);
                }

                SYS_STATUS wincStatus = WDRV_WINC_Status(sysObj.drvWifiWinc);
                // #589: episode trackers for the not-ready retry loop. If the
                // driver stays not-ready for several seconds, check whether the
                // shared SPI4 bus is electrically jammed (sick SD card holding
                // MISO) — probe, one release attempt, then quarantine the SD
                // subsystem so it stops driving the bus.
                static TickType_t sInitFailSince = 0;
                static bool sInitFailTracking = false;
                static bool sJamCheckDone = false;
                if (wincStatus != SYS_STATUS_READY) {
                    // Log error only once when entering error state
                    if (!initErrorLogged) {
                        LOG_E("WiFi driver not ready (status=%d), retrying...\r\n", wincStatus);
                        initErrorLogged = true;
                    }
                    if (!sInitFailTracking) {
                        sInitFailSince = xTaskGetTickCount();
                        sInitFailTracking = true;
                    }
                    if (!sJamCheckDone &&
                        ((xTaskGetTickCount() - sInitFailSince) > pdMS_TO_TICKS(8000))) {
                        sJamCheckDone = true;  // one-shot per failure episode
                        SpiBusHealthResult_t busState = SPI_BUS_BUSY;
                        // Retry through BUSY: the init churn asserts the WINC CS
                        // in bursts, and a one-shot probe can land inside one.
                        for (uint8_t attempt = 0; (attempt < 5U) && (busState == SPI_BUS_BUSY); attempt++) {
                            busState = SpiBusHealth_ProbeJam();
                            if (busState == SPI_BUS_CLEAR) {
                                // idle-clear does not prove transfer-clear (#589 Tier 1b)
                                busState = SpiBusHealth_ProbeActive();
                            }
                            if (busState == SPI_BUS_BUSY) {
                                vTaskDelay(pdMS_TO_TICKS(100));
                            }
                        }
                        if (busState == SPI_BUS_CLEAR) {
                            extern bool DRV_SDSPI_IsCardAttached(SYS_MODULE_OBJ object);
                            if (DRV_SDSPI_IsCardAttached(sysObj.drvSDSPI0)) {
                                // #589: proof-grade class (bench 2026-07-05): a card
                                // whose DAT0 driver never tri-states crushes the
                                // WINC's replies to mid-rail - invisible to every
                                // probe, cured only by removal.
                                /* #1039 (#1000 class): 139 fixed bytes with NO
                                 * substitutions against Logger's 125-byte
                                 * effective ceiling (LOG_MESSAGE_SIZE 128,
                                 * minus vsnprintf's 2-byte and the clamp's
                                 * 3-byte reservation in LogMessageFormatImpl).
                                 * With nothing interpolated there is no input
                                 * that makes it fit, so it truncated
                                 * IDENTICALLY on every firing, always cutting
                                 * the "(wiki: SD-Card-Compatibility)" pointer
                                 * that tells the operator where to check the
                                 * card. Now 120 fixed bytes, worst case 120,
                                 * margin 5. */
                                LOG_E("WiFi down and an SD card IS present on the shared bus - likely bus-incompatible; remove it (wiki: SD-Card-Compatibility)");
                            } else {
                                /* #1039 twin of the arm above: also 139 fixed
                                 * bytes with no substitutions, so also cut
                                 * every firing -- losing the clause that says
                                 * the interference is invisible to the probe,
                                 * i.e. the reason to pull a card the probe
                                 * just called clean. Now 107 fixed bytes,
                                 * worst case 107, margin 18. */
                                LOG_E("WiFi down but SPI4 probes read CLEAR - remove any SD card; transfer-speed interference is not probe-visible");
                            }
                        }
                        if (busState == SPI_BUS_JAMMED) {
                            LOG_E("WiFi init failing with SPI4 bus JAMMED - suspect SD card; attempting release");
                            if (SpiBusHealth_TryRelease() == SPI_BUS_JAMMED) {
                                SpiBusHealth_SetSdQuarantine(true);
                                Streaming_QuesExternalSet(STREAMING_QUES_SPI_BUS_FAULT);
                                LOG_E("SPI4 still jammed after release - SD quarantined; remove the SD card if WiFi stays down");
                            }
                        }
                    }
                    // #1602: a driver latched in an error state never leaves
                    // it on its own, so re-queueing INIT would spin here for as
                    // long as the board is powered. Reset the WINC instead; its
                    // deferred INIT re-enters this case, so queue nothing.
                    if (MaybeResetWincForInitFault()) {
                        break;
                    }
                    // fw#1605 re-gate 2: the escalation resets only while WiFi
                    // is enabled. Disabled, a latched driver would re-queue
                    // INIT here forever, so the loop stops. An APPLY does not
                    // recover such a fault (its REINIT does not re-enter
                    // INIT); LAN:POWer 0/1, standby, HRESet or a reboot do.
                    if (wincStatus < SYS_STATUS_UNINITIALIZED &&
                        !pInstance->pWifiSettings->isEnabled) {
                        LOG_I("WiFi: init failed with WiFi disabled - not retrying");
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(10));  // pace the retry loop
                    //wait for initialization to complete
                    SendEvent(WIFI_MANAGER_EVENT_INIT);
                    break;
                }
                sInitFailTracking = false;
                sJamCheckDone = false;
                {   // #1602: an init succeeded -- a failed-init episode is over
                    bool wasFault;
                    taskENTER_CRITICAL();
                    wasFault = gWincInitFaultEpisode;
                    WincInitFaultEpisodeEndLocked();
                    taskEXIT_CRITICAL();
                    if (wasFault) {
                        LOG_I("WiFi: WINC init succeeded after a failed init");
                    }
                }
                // #334: the chip is powered and reachable again — clear any
                // stale deep-power-down latch so SYST:COMM:LAN:POWer? reports
                // the true state (covers bring-up via APPLY/ENAbled, not just
                // the dedicated PowerOn path).
                // #637: but only on a genuine bring-up (isEnabled==1). A
                // concurrent SYST:COMM:LAN:POWer 0 on the higher-priority USB
                // SCPI task sets the latch and isEnabled=0, then queues DEINIT
                // behind this in-flight INIT; clearing unconditionally here
                // would clobber that request so the trailing DEINIT skips the
                // CHIP_EN/RESET_N deassert and the WINC stays powered.
                if (pInstance->pWifiSettings->isEnabled) {
                    gWincDeepPowerOff = false;
                }
                // Reset error flag on success
                if (initErrorLogged) {
                    LOG_D("WiFi driver initialization succeeded\r\n");
                    initErrorLogged = false;
                }
            }
            // #1602 (fw#1605 final gate): WiFi was disabled while this init
            // ran -- ENAbled 0 + APPLY (whose #945 stop REINIT runs after
            // this), or a reset armed meanwhile. Starting the AP or STA now would bring the radio
            // up against that request, and nothing would stop it. Leave the
            // driver initialised and the radio unstarted; the next INIT (a
            // deferred one, PowerOn(), or an enabled APPLY's REINIT) starts it.
            // INITIALIZED stays clear so that INIT takes the full path.
            if (!pInstance->pWifiSettings->isEnabled) {
                LOG_I("WiFi: disabled during its init - radio not started");
                break;
            }
            SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_INITIALIZED);
            if (m2m_wifi_get_firmware_version(&pInstance->wifiFirmwareVersion) != M2M_SUCCESS) {
                memset(&pInstance->wifiFirmwareVersion, 0, sizeof (tstrM2mRev));
            }
            
            // Only open driver handle if not already open
            if (pInstance->wdrvHandle == DRV_HANDLE_INVALID) {
                pInstance->wdrvHandle = WDRV_WINC_Open(0, 0);
                // #29: a freshly-opened WINC boots with power-save OFF —
                // resync our tracker so the policy re-applies from a known
                // baseline (a stale MED tracker would otherwise skip the
                // first re-engage after a reconnect).
                gAppliedPsMode = WDRV_WINC_PS_MODE_OFF;
                WDRV_WINC_EthernetAddressGet(pInstance->wdrvHandle, pInstance->pWifiSettings->macAddr.addr);
                if (pInstance->wdrvHandle == DRV_HANDLE_INVALID) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
            }
            // Apply MAC suffix to default SSID/hostname and set WINC device name
            ApplyDefaultSuffixAndDeviceName(pInstance);
            if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetDefaults(&pInstance->bssCtx)) {
                SendEvent(WIFI_MANAGER_EVENT_ERROR);
                LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                break;
            }
            if (pInstance->pWifiSettings->networkMode == WIFI_MANAGER_NETWORK_MODE_STA) {
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetSSID(&pInstance->bssCtx, (uint8_t*) pInstance->pWifiSettings->ssid, strlen(pInstance->pWifiSettings->ssid))) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetChannel(&pInstance->bssCtx, WDRV_WINC_CID_ANY)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
                if (pInstance->pWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_OPEN) {
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_AuthCtxSetOpen(&pInstance->authCtx)) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                        break;
                    }
                } else if (pInstance->pWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE) {
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_AuthCtxSetWPA(&pInstance->authCtx, (uint8_t*) pInstance->pWifiSettings->passKey, pInstance->pWifiSettings->passKeyLength)) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                        break;
                    }

                } else {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_IPUseDHCPSet(pInstance->wdrvHandle, &DhcpEventCallback)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
                // IMPORTANT: Register socket callback BEFORE connecting
                // This ensures we're ready for socket events when connection succeeds
                WDRV_WINC_SocketRegisterEventCallback(pInstance->wdrvHandle, &SocketEventCallback);
                
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSConnect(pInstance->wdrvHandle, &pInstance->bssCtx, &pInstance->authCtx, &StaEventCallback)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
                SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED);
                StaLinkNoteAttempt();  // #1580: counts only inside an episode (one of the two connect sites)

            } else {
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetSSID(&pInstance->bssCtx, (uint8_t*) pInstance->pWifiSettings->ssid, strlen(pInstance->pWifiSettings->ssid))) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetChannel(&pInstance->bssCtx, WDRV_WINC_CID_2_4G_CH1)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
                // #45: apply AP SSID visibility (hidden = cloaked, not broadcast in beacons)
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetSSIDVisibility(&pInstance->bssCtx, !pInstance->pWifiSettings->ssidHidden)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
                if (pInstance->pWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_OPEN) {
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_AuthCtxSetOpen(&pInstance->authCtx)) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("Error setting Open auth context\r\n");
                        break;
                    }
                } else if (pInstance->pWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE) {
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_AuthCtxSetWPA(&pInstance->authCtx, (uint8_t*) pInstance->pWifiSettings->passKey, pInstance->pWifiSettings->passKeyLength)) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("Error setting WPA auth context\r\n");
                        break;
                    }
                } else {
                    // Add this block to handle errors
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("AP Mode: Unsupported security mode: %d\r\n", pInstance->pWifiSettings->securityMode);
                    break;
                }
                // Use runtime configured IP address for AP mode instead of hardcoded default
                // Validate IP address - if it's 0.0.0.0, use the gateway address
                uint32_t apIpAddr = pInstance->pWifiSettings->ipAddr.Val;
                if (apIpAddr == 0 || apIpAddr == inet_addr("0.0.0.0")) {
                    LOG_E("Invalid AP IP address 0.0.0.0, using gateway address instead\r\n");
                    apIpAddr = pInstance->pWifiSettings->gateway.Val;
                    if (apIpAddr == 0 || apIpAddr == inet_addr("0.0.0.0")) {
                        LOG_E("Gateway also invalid, using default 192.168.1.1\r\n");
                        apIpAddr = inet_addr("192.168.1.1");
                    }
                }
                
                LOG_D("Configuring AP DHCP server with IP: %d.%d.%d.%d, Mask: %d.%d.%d.%d\r\n",
                    ((uint8_t*)&apIpAddr)[0], ((uint8_t*)&apIpAddr)[1],
                    ((uint8_t*)&apIpAddr)[2], ((uint8_t*)&apIpAddr)[3],
                    pInstance->pWifiSettings->ipMask.v[0], pInstance->pWifiSettings->ipMask.v[1],
                    pInstance->pWifiSettings->ipMask.v[2], pInstance->pWifiSettings->ipMask.v[3]);
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_IPDHCPServerConfigure(pInstance->wdrvHandle, 
                    apIpAddr, 
                    pInstance->pWifiSettings->ipMask.Val, 
                    &DhcpEventCallback)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
                // Small delay to ensure BSS context is fully processed before starting AP
                vTaskDelay(pdMS_TO_TICKS(100));
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_APStart(pInstance->wdrvHandle, &pInstance->bssCtx, &pInstance->authCtx, NULL, &ApEventCallback)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }

                SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED);
                // Reached steady state — release APPLY gate (#425).
                // Order: deadline first, flag second.  If a higher-priority
                // SCPI APPLY preempts between the two stores, it enters
                // UpdateNetworkSettings's critical section and sees flag=true
                // (still set by us) — so it cleanly rejects with -200.
                // Original order (flag first) would let the preempting arm
                // observe flag=false, set its own deadline+flag, and then
                // we'd resume to overwrite its deadline with 0 — causing
                // the safety release to fire prematurely against the
                // newly-armed gate.
                gApplyInProgressDeadlineTick = 0;
                gApplyInProgress = false;

                // IMPORTANT: Register socket callback BEFORE opening sockets
                // This ensures we don't miss the SOCKET_MSG_BIND event
                WDRV_WINC_SocketRegisterEventCallback(pInstance->wdrvHandle, &SocketEventCallback);
                
                // Open UDP socket for discovery in AP mode
                if (!GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN)) {
                    if (!OpenUdpSocket(&pInstance->udpServerSocket)) {
                        LOG_E("Failed to open UDP socket in AP mode\r\n");
                    } else {
                        SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN);
                        LOG_D("UDP discovery socket opened in AP mode on port %d\r\n", WIFI_MANAGER_UDP_LISTEN_PORT);
                    }
                }
                
                // Open TCP server socket in AP mode
                if (!GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN)) {
                    wifi_tcp_server_OpenSocket(pInstance->pWifiSettings->tcpPort);
                    if (pInstance->pTcpServerContext->serverSocket < 0) {
                        LOG_E("Failed to open TCP server socket in AP mode\r\n");
                    } else {
                        SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN);
                        // #475 step 3: anchor open-time for uptime tracking
                        ANCHOR_LISTEN_SOCKET_OPEN_TICK();
                        LOG_D("TCP server socket opened in AP mode on port %d\r\n", pInstance->pWifiSettings->tcpPort);
                    }
                }
            }
            // #1602 (fw#1605 re-gate): the check above runs before the start,
            // and an ENAbled 0 + APPLY can land while the start runs (the AP
            // path sleeps 100 ms before APStart). That APPLY queued no REINIT,
            // so nothing would stop the radio. Re-check now that it is
            // started and queue the REINIT the disable did not: its
            // !isEnabled branch stops the AP or the STA. Since #945 that
            // APPLY queues its own stop (UpdateNetworkSettings), so this is a
            // second witness; a duplicate REINIT finds the radio stopped.
            if (!pInstance->pWifiSettings->isEnabled) {
                LOG_I("WiFi: disabled while it started - stopping it");
                SendEvent(WIFI_MANAGER_EVENT_REINIT);
            }
            break;
        case WIFI_MANAGER_EVENT_AP_CLIENT_CONNECTED:
        case WIFI_MANAGER_EVENT_STA_CONNECTED:
            returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_HANDLED;
            // #1060: re-check, when the event is CONSUMED, the flag its
            // producer checked when it was QUEUED. ApEventCallback queues
            // AP_CLIENT_CONNECTED only while AP_STARTED is set, and
            // StaEventCallback queues STA_CONNECTED only while STA_STARTED is
            // set, but the event runs later, on this task. A mode switch,
            // disable or teardown handled in between clears that flag, and
            // the association the event reports went with it: setting
            // STA_CONNECTED from it would report a peer that is not there
            // (#1060's failure, reached through the queue instead of through
            // an uncleared flag), and the rest of this handler would release
            // the APPLY gate before the new mode is up and open sockets for a
            // mode that is gone. So drop it.
            //
            // Keyed on the producer's OWN flag rather than on "either mode is
            // up": an AP-client event consumed after an AP->STA switch's INIT
            // has set STA_STARTED would pass the looser test. A same-mode
            // restart, which clears and re-sets the flag inside ONE handler,
            // is invisible to any flag test -- see
            // wifi_manager_GetLinkState() for the path that leaves open.
            {
                const uint16_t producerFlag =
                    (WIFI_MANAGER_EVENT_AP_CLIENT_CONNECTED == event)
                        ? WIFI_MANAGER_STATE_FLAG_AP_STARTED
                        : WIFI_MANAGER_STATE_FLAG_STA_STARTED;
                if (!GetEventFlagStatus(pInstance->eventFlags, producerFlag)) {
                    LOG_I("WiFi: dropped stale association event %u, its mode is no longer up (#1060)",
                          (unsigned)event);
                    break;
                }
            }
            SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);
            // Reached steady state — release APPLY gate (#425).  Reverse
            // store order (deadline first, flag second) — see AP_STARTED
            // comment for why.
            gApplyInProgressDeadlineTick = 0;
            gApplyInProgress = false;

            // Reset reconnect attempts on successful connection
            pInstance->staReconnectAttempts = 0;
            LOG_D("STA connection successful, reset reconnect counter\r\n");
            
            // Request initial RSSI after connection
            if (pInstance->assocHandle != WDRV_WINC_ASSOC_HANDLE_INVALID) {
                int8_t rssi;
                WDRV_WINC_STATUS status = WDRV_WINC_AssocRSSIGet(pInstance->assocHandle, &rssi, RssiEventCallback);
                if (status == WDRV_WINC_STATUS_OK) {
                    // RSSI was cached, update immediately
                    RssiEventCallback(pInstance->wdrvHandle, pInstance->assocHandle, rssi);
                }
                // else if status == WDRV_WINC_STATUS_RETRY_REQUEST, callback will be called later
            }

            // Prime the BSSID cache here (task context) so the first BSSID? query
            // returns the AP MAC without the non-blocking getter having to issue
            // the request itself (#516). Mirrors the RSSI prefetch above:
            // BssidEventCallback populates gLastBssid — synchronously if the WINC
            // already has the association info, otherwise via the async callback.
            if (pInstance->assocHandle != WDRV_WINC_ASSOC_HANDLE_INVALID) {
                WDRV_WINC_MAC_ADDR peerMac;
                WDRV_WINC_STATUS bstatus = WDRV_WINC_AssocPeerAddressGet(
                    pInstance->assocHandle, &peerMac, BssidEventCallback);
                if (bstatus == WDRV_WINC_STATUS_OK) {
                    // authType/rssi are ignored by BssidEventCallback (it reads
                    // only pPeerAddress) — pass any valid enum value.
                    BssidEventCallback(pInstance->wdrvHandle, pInstance->assocHandle,
                                       NULL, &peerMac, WDRV_WINC_AUTH_TYPE_OPEN, 0);
                }
                // else RETRY_REQUEST: BssidEventCallback fires later with the MAC.
            }

            if (!GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN)) {
                if (!OpenUdpSocket(&pInstance->udpServerSocket)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
            }
            if (!GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN)) {
                wifi_tcp_server_OpenSocket(pInstance->pWifiSettings->tcpPort);
                if (pInstance->pTcpServerContext->serverSocket < 0) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("[%s:%d]Error WiFi init", __FILE__, __LINE__);
                    break;
                }
                // #475 step 3: anchor open-time ONLY when we actually open
                // the socket.  This handler runs both for STA-mode connect
                // and for AP-mode client station connect (ApEventCallback's
                // AP_CLIENT_CONNECTED); unconditional anchoring outside the
                // if-block would reset the uptime every time an AP client
                // associated.
                ANCHOR_LISTEN_SOCKET_OPEN_TICK();
            }
            SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN);
            SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN);
            /* #345: advertise via mDNS in STA mode only (this handler also runs
             * for AP-client associations — never advertise there). The DHCP
             * lease arrives later (DhcpEventCallback -> mdns_responder_UpdateIp),
             * so the A record stays silent until the station IP is known. */
            if (pInstance->pWifiSettings->networkMode == WIFI_MANAGER_NETWORK_MODE_STA) {
                const tBoardConfig *pBcfg =
                        (const tBoardConfig *) BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);
                uint64_t sn = (pBcfg != NULL) ? pBcfg->boardSerialNumber : 0u;
                char snStr[20], pnStr[8];
                snprintf(snStr, sizeof(snStr), "%08lX%08lX",
                         (unsigned long)(sn >> 32), (unsigned long)(sn & 0xFFFFFFFFu));
                snprintf(pnStr, sizeof(pnStr), "Nq%d",
                         (pBcfg != NULL) ? pBcfg->BoardVariant : 1);
                mdns_identity_t mid;
                memset(&mid, 0, sizeof(mid));
                memcpy(mid.mac, pInstance->pWifiSettings->macAddr.addr, sizeof(mid.mac));
                mid.ipAddr       = pInstance->pWifiSettings->ipAddr.Val;
                mid.serialNumber = snStr;
                mid.partNumber   = pnStr;
                mid.fwRev        = (pBcfg != NULL) ? pBcfg->boardFirmwareRev : "";
                mid.hwRev        = (pBcfg != NULL) ? pBcfg->boardHardwareRev : "";
                mid.friendlyName = daqifi_settings_GetFriendlyName();
                if (!mdns_responder_Start(&mid)) {
                    LOG_E("[mDNS] responder start failed");
                }
            }
            break;
        case WIFI_MANAGER_EVENT_STA_DISCONNECTED:
        case WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED:
            returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_HANDLED;
            ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);
            // #517: clear cached RSSI/IP/assocHandle -- but never a newer
            // link's handle and address (#1583, see the helper).
            InvalidateStaLinkStateForDisconnect(event);
            CloseUdpSocket(&pInstance->udpServerSocket);
            mdns_responder_Stop();     // #345: leave the mDNS group + close socket
            wifi_tcp_server_CloseSocket();
            RESET_TCP_SOCKET_OPEN(pInstance);
            ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN);
            
            // Clear signal strength on disconnect
            if (pInstance->pWifiSettings != NULL) {
                pInstance->pWifiSettings->rssi_percent = 0;
            }
            
            // Only increment attempts if we're in STA mode
            if (pInstance->pWifiSettings->networkMode == WIFI_MANAGER_NETWORK_MODE_STA) {
                pInstance->staReconnectAttempts++;
                LOG_D("STA reconnect attempt #%d\r\n", pInstance->staReconnectAttempts);
            }
            
            // #1583: a teardown's own disconnect queues no ERROR (see the
            // event's comment); the teardown issues its own connect, and a
            // new link that already connected keeps its state (above).
            if (WIFI_MANAGER_EVENT_STA_TEARDOWN_DISCONNECTED == event) {
                break;
            }
            SendEvent(WIFI_MANAGER_EVENT_LINK_ERROR);  // #1583 r2: a link event
            break;
        case WIFI_MANAGER_EVENT_REINIT:
            // #416 / #446: deadline-based retry backoff.  The ERROR
            // handler sets retryAfterTick on STA failure; honor it by
            // polling at 50 ms (same pattern as the BUSY case below)
            // instead of holding the state-machine mutex for up to 30 s.
            //
            // Round-5: gate on STA mode.  If the user APPLY'd a mode
            // change mid-backoff (STA→AP, FW-update entry, etc.), the
            // STA-side deadline becomes stale — clear it instead of
            // delaying the unrelated reinit path.
            if (pInstance->retryAfterTick != 0) {
                if (pInstance->pWifiSettings->networkMode != WIFI_MANAGER_NETWORK_MODE_STA) {
                    pInstance->retryAfterTick = 0;
                } else {
                    TickType_t now = xTaskGetTickCount();
                    if ((int32_t)(pInstance->retryAfterTick - now) > 0) {
                        vTaskDelay(pdMS_TO_TICKS(50));
                        SendEvent(WIFI_MANAGER_EVENT_REINIT);
                        break;
                    }
                    pInstance->retryAfterTick = 0;  // deadline reached
                }
            }
            if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY)) {
                //If WiFi firmware update is running and again initialized, then deinit WiFi firmware update
                ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY);
                ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED);
                wifi_serial_bridge_interface_DeInit();

                // Use DEINIT event for proper cleanup instead of manual reset
                // DEINIT will Close handle, Deinitialize driver, fix reset state, then transition to MainState
                SendEvent(WIFI_MANAGER_EVENT_DEINIT);
                break;
            }
            // If WiFi firmware update requested, transition to MainState which
            // will route to WIFI_FW_UPDATE_INIT. Checked BEFORE the driver-BUSY
            // gate (#WINC-recovery): on a board whose WiFi module firmware
            // doesn't boot, the driver init loop keeps the status BUSY/ERROR
            // near-continuously, and gating the FW-update entry on !BUSY makes
            // the rescue path — the only way to REFLASH that module — almost
            // unreachable. The bridge talks to the chip below the driver, so
            // it doesn't need the driver settled.
            if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED)) {
                LOG_D("WiFi firmware update mode requested - transitioning to MainState\r\n");
                returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_TRAN;
                pInstance->nextState = MainState;
                break;
            }

            if (WDRV_WINC_Status(sysObj.drvWifiWinc) == SYS_STATUS_BUSY) {
                vTaskDelay(pdMS_TO_TICKS(50)); // Add a small delay to prevent busy-looping
                SendEvent(WIFI_MANAGER_EVENT_REINIT);
                break;
            }

            /* ⛔ #1060 r3: FINISH AN OUTSTANDING TEARDOWN BEFORE RE-INITIALISING.
             *
             * This is the unbounded retry the stale STA_CONNECTED used to
             * provide by accident, now driven by a flag that means exactly
             * that and nothing else. While it is set the chip may still hold
             * an association, and the fresh-init arm below cannot clear it:
             * WDRV_WINC_Initialize and WDRV_WINC_Open both return early for an
             * instance that is still initialised and open, so
             * wincResetCtrlDcpt never runs and every IPUseDHCPSet is refused.
             *
             * Placed AFTER the BUSY check so the driver is quiescent, and
             * BEFORE any re-init work so a success here is visible to it. On
             * the passes where nothing is outstanding this costs one flag
             * test, not a call.
             *
             * No deinit, deliberately: the AP->STA branch's "the driver gets
             * into a bad state (-1) after deinit" observation still stands, so
             * recovery is one more attempt at the thing that failed rather
             * than a heavier reset. */
            if (GetEventFlagStatus(pInstance->eventFlags,
                                   WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING)) {
                const WDRV_WINC_STATUS retryStatus =
                        WDRV_WINC_BSSDisconnect(pInstance->wdrvHandle);
                if ((WDRV_WINC_STATUS_OK == retryStatus) ||
                    (WDRV_WINC_STATUS_REQUEST_ERROR == retryStatus)) {
                    /* #1060 r4 critical section, kept unchanged (redundant
                     * for atomicity since #1182). The LOG_I stays OUTSIDE
                     * it -- logging from a critical section is its own
                     * hazard. */
                    taskENTER_CRITICAL();
                    ResetEventFlag(&pInstance->eventFlags,
                            WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
                    taskEXIT_CRITICAL();
                    LOG_I("WiFi: outstanding teardown completed (#1060)");
                }
                /* Still failing: the flag stays set and the next REINIT tries
                 * again. No log on failure -- a REINIT loop would spam it, and
                 * the exhaustion that set the flag already reported once. */
            }

            // IMPORTANT: Do NOT use WDRV_WINC_Deinitialize for runtime reconfiguration!
            // The Microchip driver has a bug where it asserts reset but never deasserts it,
            // leaving the WINC1500 in a permanent reset state. Instead, we perform a soft
            // restart by stopping and restarting AP/STA mode with new settings.
            
            // Settings have been updated - check if we need to stop WiFi operations
            // If WiFi is disabled, we should stop operations but still accept the settings update
            if (!pInstance->pWifiSettings->isEnabled) {
                // #945 r1: which APPLY claim (if any) holds the gate as this
                // teardown starts; released below only if still that one.
                const TickType_t gateAtEntry = gApplyInProgressDeadlineTick;
                LOG_D("WiFi disabled - stopping active operations but keeping settings\r\n");
                
                // Reset reconnect counter when WiFi is disabled
                pInstance->staReconnectAttempts = 0;
                
                // Stop AP if running
                if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED)) {
                    // Close sockets before stopping AP
                    CloseUdpSocket(&pInstance->udpServerSocket);
                    wifi_tcp_server_CloseSocket();
                    RESET_TCP_SOCKET_OPEN(pInstance);
                    ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN);
                    
                    WDRV_WINC_APStop(pInstance->wdrvHandle);
                    ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED);
                }
                
                // Disconnect STA if connected — or even just started.
                // Same #467 reasoning as the STA reconfigure paths below:
                // the WINC driver's pCtrl->isConnected can be stuck true
                // after a failed prior association (e.g. bad-password
                // retry).  Without this disconnect on the disable path,
                // a later re-enable goes through INIT which calls
                // WDRV_WINC_IPUseDHCPSet, sees isConnected==true, and
                // returns REQUEST_ERROR — recreating the same wedge the
                // STA-reconfigure fix is designed to prevent.  Found by
                // Qodo /agentic_review pass 1.
                // Disconnect is unconditional — Qodo /improve pass 4
                // finding (importance 7): defensive against any state
                // where our flags are 0 but the driver's pCtrl->isConnected
                // is stuck true (chip ↔ driver state-flag desync).
                // BSSDisconnect returns REQUEST_ERROR harmlessly when
                // isConnected is already false.
                //
                // LOG_I_ONCE uses a static string (no format args) because
                // the ONCE macro's ISR-safe branch can't carry varargs —
                // pre-existing limitation of Logger.h.  Resets on
                // SYST:LOG?/CLEAR so each diagnostic session still sees
                // the event (#467 pass 3).
                LOG_I_ONCE(LOG_ONCE_WIFI_DISCONNECT_DISABLE,
                           "WiFi: forcing BSS disconnect on disable");
                /* #945 r1: a STA that was started but not yet connected has a
                 * connect in flight, which the disconnect below cannot cancel
                 * (REQUEST_ERROR) -- see StaEventCallback. */
                const bool staConnectWasStarted =
                        GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED) &&
                        !GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);
                ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);
                ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED);
                // #423 window, armed WITHOUT the gate (#945 r1): the #945 stop
                // and #1602's re-check reach here ungated.
                ArmTeardownWindow();
                {
                    // Log unexpected return values (Qodo /improve pass 5
                    // importance 6).  REQUEST_ERROR is the harmless
                    // "isConnected already false" case; OK is success.
                    // Anything else (INVALID_ARG, NOT_OPEN, DISCONNECT_FAIL)
                    // indicates a deeper driver/chip issue worth recording.
                    /* ⛔⛔ #1060 r8: THIS SITE GETS THE RECOVERY ARM TOO, AND MY
                     * r7 SCOPE CALL WAS WRONG.
                     *
                     * I classified this site and the STA->AP one as
                     * PRE-EXISTING and left them alone, on the grounds that
                     * their log-only handling is older than this PR -- which is
                     * true of the CODE and is the wrong test. r7's own audit
                     * then showed what the right one is: on origin/main a failed
                     * disconnect here was recovered because the queued
                     * STA_CONNECTED re-set the flag and the next enable+APPLY
                     * retried, and THIS PR's stale-event drop removes that
                     * route. So main recovers in this scenario and r7 did not.
                     * The regression is INTRODUCED even though the line is old.
                     *
                     * ⭐ The lesson, recorded because I already had it written
                     * down and still got it backwards: introduced-vs-pre-existing
                     * is keyed on whether THIS CHANGE MADE THE OUTCOME WORSE,
                     * not on the age of the lines involved. Line ancestry is not
                     * defect ancestry.
                     *
                     * Same arm as the AP->STA and STA-reconfigure sites, for the
                     * same reason and in the same shape -- see the
                     * TEARDOWN_PENDING consumer for why the fresh-init arm
                     * cannot clear a stuck isConnected by itself. */
                    /* #945: only on an OPEN driver handle. A disable APPLY now
                     * queues this branch whenever the applied copy was
                     * enabled, which includes an INIT that never reached
                     * WDRV_WINC_Open (driver BUSY or failed, or #1602's
                     * disabled-during-init break), and MainState ENTRY resets
                     * the handle to invalid. There BSSDisconnect returns
                     * INVALID_ARG (wdrv_winc_sta.c) and this site would arm
                     * TEARDOWN_PENDING and LOG_E for an association that
                     * cannot exist: without an open handle we never connected.
                     * TEARDOWN_PENDING is left exactly as it was. */
                    if (DRV_HANDLE_INVALID != pInstance->wdrvHandle) {
                        const WDRV_WINC_STATUS discStatus = WDRV_WINC_BSSDisconnect(pInstance->wdrvHandle);
                        const bool reachedChip =
                            ((WDRV_WINC_STATUS_OK == discStatus) ||
                             (WDRV_WINC_STATUS_REQUEST_ERROR == discStatus));
                        /* #945 r1: REQUEST_ERROR with a connect in flight did
                         * NOT reach the chip -- nothing was sent, and the chip
                         * may still associate. Keep the teardown outstanding,
                         * so the next REINIT (a re-enable) retries the
                         * disconnect before it re-initialises. No LOG_E: this
                         * is expected, not a fault. */
                        const bool connectInFlight =
                            staConnectWasStarted &&
                            (WDRV_WINC_STATUS_REQUEST_ERROR == discStatus);
                        taskENTER_CRITICAL();
                        if (reachedChip && !connectInFlight) {
                            ResetEventFlag(&pInstance->eventFlags,
                                           WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
                        } else {
                            SetEventFlag(&pInstance->eventFlags,
                                         WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
                        }
                        taskEXIT_CRITICAL();
                        if (!reachedChip) {
                            LOG_E("WiFi: BSS disconnect failed on disable (status=%d)", (int)discStatus);
                        }
                    }
                }
                // #517: invalidate synchronously here, not just via the async
                // StaEventCallback — BSSDisconnect's disconnect callback can
                // no-op when isConnected is stuck (#467), leaving the cached
                // link state alive after the user disabled WiFi.
                InvalidateStaLinkState();

                // Close sockets
                if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN)) {
                    CloseUdpSocket(&pInstance->udpServerSocket);
                }
                if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN)) {
                    wifi_tcp_server_CloseSocket();
                }
                
                LOG_D("WiFi operations stopped, settings updated\r\n");
                // #945 r1: the radio is down -- a steady state, like
                // wifi_manager_Deinit's. Release the APPLY gate here: a stop
                // that lands while an earlier APPLY holds it would otherwise
                // strand it (that APPLY's AP_STARTED / STA_CONNECTED can no
                // longer arrive) and refuse the next APPLY with -200 for up
                // to 30 s. Reverse store order, as at AP_STARTED. Only the
                // claim seen at entry: an ENAbled 1 + APPLY from the
                // higher-priority SCPI task may claim it during this
                // teardown, and its REINIT is still queued.
                taskENTER_CRITICAL();
                if (gApplyInProgressDeadlineTick == gateAtEntry) {
                    gApplyInProgressDeadlineTick = 0;
                    gApplyInProgress = false;
                }
                taskEXIT_CRITICAL();
                // Settings have been updated even though WiFi is disabled
                // This allows the desktop app to configure WiFi while it's off
                break;
            }
            
            // Simple mode-based logic - let MainState handle initialization
            // Just clean up the current mode if we're switching
            if (pInstance->pWifiSettings->networkMode == WIFI_MANAGER_NETWORK_MODE_AP) {
                // Switching to AP mode - disconnect STA if connected
                if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED) ||
                    GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED)) {
                    LOG_D("Switching from STA to AP mode\r\n");

                    // Reset reconnect counter when switching modes
                    pInstance->staReconnectAttempts = 0;

                    // Disconnect if connected — or even just started.  A
                    // previous association attempt (e.g. bad-password retry
                    // cycle) may leave the WINC driver's pCtrl->isConnected
                    // stuck true even after our STA_CONNECTED flag was
                    // cleared by the STA_DISCONNECTED handler — observed
                    // when WINC emits CONNECTED briefly during 4-way
                    // handshake then auth-fail DISCONNECTED.  Without
                    // this disconnect the next WDRV_WINC_IPUseDHCPSet
                    // below returns REQUEST_ERROR and the manager wedges
                    // into "Error setting DHCP" -> ERROR -> REINIT loop
                    // recoverable only by SYST:POW:STAT 0/1 (#467).
                    // BSSDisconnect returns REQUEST_ERROR harmlessly when
                    // isConnected is already false; we ignore the return.
                    // Snapshot flags and clear before disconnect so the
                    // async DISCONNECTED callback sees consistent torn-
                    // down state (Qodo /improve pass 2 finding).
                    // Disconnect unconditionally — see pass 4 note in
                    // the disable path for the rationale.
                    LOG_I_ONCE(LOG_ONCE_WIFI_DISCONNECT_STA2AP,
                               "WiFi: forcing BSS disconnect on STA->AP mode switch");
                    ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);
                    ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED);
                    ArmApplyTeardownDeadline();  // #423
                    {
                        /* ⛔ #1060 r8: the recovery arm, for the reason spelled
                         * out at the DISABLE site above -- r7's blind audit
                         * showed main recovers a failed teardown here via the
                         * queued STA_CONNECTED and this PR's drop removes that,
                         * so the regression is introduced here too. Fourth and
                         * last site; after this no BSSDisconnect in this file
                         * fails without recording that the chip may still hold
                         * an association. */
                        const WDRV_WINC_STATUS discStatus = WDRV_WINC_BSSDisconnect(pInstance->wdrvHandle);
                        const bool reachedChip =
                            ((WDRV_WINC_STATUS_OK == discStatus) ||
                             (WDRV_WINC_STATUS_REQUEST_ERROR == discStatus));
                        taskENTER_CRITICAL();
                        if (reachedChip) {
                            ResetEventFlag(&pInstance->eventFlags,
                                           WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
                        } else {
                            SetEventFlag(&pInstance->eventFlags,
                                         WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
                        }
                        taskEXIT_CRITICAL();
                        if (!reachedChip) {
                            LOG_E("WiFi: BSS disconnect failed on STA->AP (status=%d)", (int)discStatus);
                        }
                    }

                    // Don't deinitialize - the driver gets into a bad state after deinit
                    // Instead, just wait for STA to disconnect and then configure for AP mode
                    vTaskDelay(pdMS_TO_TICKS(500));  // Let STA fully disconnect
                    
                    // Now configure for AP mode using the existing driver handle
                    // The INIT event will reconfigure for AP without reinitializing
                    SendEvent(WIFI_MANAGER_EVENT_INIT);
                    break;
                }
            }
            else if (pInstance->pWifiSettings->networkMode == WIFI_MANAGER_NETWORK_MODE_STA) {
                // Switching to STA mode - stop AP if running
                if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED)) {
                    LOG_D("Switching from AP to STA mode\r\n");
                    
                    // Close sockets before stopping AP
                    CloseUdpSocket(&pInstance->udpServerSocket);
                    wifi_tcp_server_CloseSocket();
                    RESET_TCP_SOCKET_OPEN(pInstance);
                    ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN);

                    // #1060: clear the STA flags too, mirroring the STA->AP
                    // branch above, and BEFORE APStop below -- not after --
                    // so nothing in this branch can observe them set once
                    // teardown has started. STA_CONNECTED is not STA-only: a
                    // station associating to OUR soft-AP makes
                    // ApEventCallback queue AP_CLIENT_CONNECTED, whose
                    // handler (shared with STA_CONNECTED) sets this same
                    // flag. Nothing else clears it here -- the client's own
                    // disconnect callback arrives after AP_STARTED goes clear
                    // below and ApEventCallback drops it -- so GetLinkState(),
                    // which tests this flag before AP_STARTED, would report
                    // CONNECTED through the 500 ms settle and the STA
                    // bring-up that follows, with no link. An association
                    // event already QUEUED when this runs is consumed only
                    // after this handler returns, when AP_STARTED is clear,
                    // so that handler's producer-flag check drops it rather
                    // than setting the flag again.
                    // STA_STARTED should already be clear here in the common
                    // case (only the STA INIT and STA-reconfigure paths set
                    // it, and AP mode is neither), so clearing it is
                    // defensive rather than a behavior change: it keeps
                    // MaybeReconcileStaConnected()'s Phase-1 repair, which is
                    // gated on STA_STARTED but not on the APPLY-in-progress
                    // gate, from re-setting STA_CONNECTED out from under this
                    // switch. INIT below sets STA_STARTED again once it
                    // reaches BSSConnect.
                    //
                    // Critical section: the two clears are ONE step, so no
                    // other task sees STA_CONNECTED clear while STA_STARTED
                    // is still set (or the reverse).  Each clear is atomic
                    // on its own since #1182; this keeps the pair together.
                    taskENTER_CRITICAL();
                    ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);
                    ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED);
                    taskEXIT_CRITICAL();

                    WDRV_WINC_APStop(pInstance->wdrvHandle);
                    ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED);

                    // #1060: disconnect unconditionally, mirroring what the
                    // STA->AP branch above and the WiFi-disable path both
                    // already do after their own APStop/APStop-equivalent.
                    // A soft-AP client association also sets the WINC
                    // driver's own internal isConnected, which APStop does
                    // not clear; before this fix, the (buggy) still-set
                    // STA_CONNECTED flag routed a subsequent DHCP failure's
                    // ERROR/REINIT retry into the STA-reconfigure path,
                    // whose own BSSDisconnect happened to clear isConnected
                    // and let the #467 DHCP-wedge retry recover. With the
                    // flag now correctly clear, that retry would instead
                    // take the fresh-init path, which does not touch
                    // isConnected -- so without this disconnect, fixing the
                    // status-reporting defect could reopen the #467 wedge
                    // for exactly the client-was-attached case this ticket
                    // is about. BSSDisconnect returns REQUEST_ERROR
                    // harmlessly when isConnected is already false (the
                    // common case), matching the STA->AP branch's own
                    // comment on the identical call.
                    //
                    // Any OTHER status is only logged, as at the STA->AP,
                    // disable and STA-reconfigure sites. DISCONNECT_FAIL (the
                    // m2m_wifi_disconnect request failing) leaves isConnected
                    // set, and the retry path does not clear it: with every
                    // mode flag clear, ERROR -> REINIT takes the fresh-init
                    // path, where WDRV_WINC_Initialize and WDRV_WINC_Open both
                    // return early for an instance that is still initialised
                    // and open (wdrv_winc.c), so wincResetCtrlDcpt never runs
                    // and each INIT's IPUseDHCPSet is refused again. The three
                    // older sites already had this log-only handling; closing
                    // it for all four needs a recovery path (a DEINIT, whose
                    // WDRV_WINC_Close clears isConnected, is one), not a
                    // per-site patch.
                    /* ⛔ #1060 r2: RE-ATTEMPT A FAILED DISCONNECT ACROSS THE
                     * SETTLE DELAY THIS BRANCH ALREADY SPENDS.
                     *
                     * The r1 audit's scenario is a TRANSPORT failure that then
                     * RECOVERS: hif_send returns M2M_ERR_BUS_FAIL for both the
                     * AP-disable and the disconnect, so neither request reaches
                     * the chip and the driver's isConnected stays true. One
                     * attempt that is only logged therefore loses the single
                     * thing that would have cleared it -- and because this
                     * branch has (correctly) cleared every mode flag by now,
                     * ERROR -> REINIT takes the fresh-init arm, where
                     * WDRV_WINC_Initialize and WDRV_WINC_Open both return the
                     * existing instance without running wincResetCtrlDcpt, so
                     * isConnected is never cleared and every later
                     * WDRV_WINC_IPUseDHCPSet is refused -- for ever, after the
                     * transport is healthy again.
                     *
                     * ⭐ THE DEFECT IS NEW BY SUBTRACTION, which is what makes a
                     * retry the right instance fix. Nothing added here
                     * misbehaves; the stale STA_CONNECTED this PR removes was
                     * ACCIDENTALLY routing ERROR -> REINIT into the arm that
                     * retried the disconnect. That protection was real while
                     * the flag was wrong. Re-setting the flag to get it back
                     * would reinstate the wrong link-state report this PR
                     * exists to fix, so the recovery is restored where it
                     * belongs instead: by making this call succeed.
                     *
                     * ⚠ NOT a copy of the three older log-only sites (:1695 and
                     * the disable / STA-reconfigure paths). Those are the
                     * PRE-EXISTING instances of this class, and copying their
                     * shape is what produced this one.
                     *
                     * COSTS NO WALL CLOCK. The branch already waits 500 ms for
                     * the AP to stop; the attempts are spread across that same
                     * wait rather than added to it, so the common case (the
                     * first attempt succeeds, or returns the harmless
                     * REQUEST_ERROR for an already-disconnected chip) is
                     * unchanged in both behaviour and timing.
                     *
                     * RESIDUAL, stated rather than implied: if EVERY attempt
                     * fails the wedge remains. That is the pre-existing class
                     * shared with the three older sites; it needs a recovery
                     * path (a DEINIT, whose WDRV_WINC_Close clears
                     * isConnected) rather than a per-site patch, and it is
                     * ticketed as the #1060 design item. This closes the
                     * instance this PR introduced, which is the scope ruled. */
                    {
                        WDRV_WINC_STATUS discStatus =
                                WDRV_WINC_BSSDisconnect(pInstance->wdrvHandle);
                        unsigned attempt = 0u;
                        /* Don't deinitialize - the driver gets into a bad state
                         * (-1) after deinit. Instead wait for the AP to stop,
                         * re-attempting the disconnect while we wait. */
                        while (attempt < WIFI_MANAGER_APSTA_SETTLE_SLICES) {
                            vTaskDelay(pdMS_TO_TICKS(
                                    WIFI_MANAGER_APSTA_SETTLE_SLICE_MS));
                            attempt++;
                            if ((WDRV_WINC_STATUS_OK == discStatus) ||
                                (WDRV_WINC_STATUS_REQUEST_ERROR == discStatus)) {
                                continue;   /* done; just finish settling */
                            }
                            discStatus = WDRV_WINC_BSSDisconnect(
                                    pInstance->wdrvHandle);
                        }
                        /* #1060 r4 critical section, kept unchanged. Since
                         * #1182 the single Set/ResetEventFlag inside it is
                         * atomic on its own, so the section is no longer what
                         * protects the flag word. */
                        taskENTER_CRITICAL();
                        if ((WDRV_WINC_STATUS_OK == discStatus) ||
                            (WDRV_WINC_STATUS_REQUEST_ERROR == discStatus)) {
                            /* Reached the chip: nothing is outstanding. */
                            ResetEventFlag(&pInstance->eventFlags,
                                    WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
                        } else {
                            /* #1060 r3: the retry is EXHAUSTED, not finished.
                             * Mark the teardown outstanding so every later
                             * REINIT pass re-attempts it until it lands. */
                            SetEventFlag(&pInstance->eventFlags,
                                    WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
                        }
                        taskEXIT_CRITICAL();
                        if ((WDRV_WINC_STATUS_OK != discStatus) &&
                            (WDRV_WINC_STATUS_REQUEST_ERROR != discStatus)) {
                            /* ⛔ SHORTENED TWICE, AND THE SECOND TIME BY THE
                             * GATE RATHER THAN BY ME. log_budget computes the
                             * worst case from each specifier's MAXIMUM WIDTH
                             * (10 for %u, 11 for %d), not from the values
                             * actually passed -- which is correct, and is why
                             * my own arithmetic said 111 while the real worst
                             * case was 127. Dropping the attempt count removed
                             * a 10-byte specifier whose value is a
                             * compile-time constant anyway; it is in the
                             * source, in this comment and in the pin, so the
                             * log is the one place it adds nothing.
                             *
                             * The remedy is written LAST, so the remedy is
                             * what a 125-byte clamp eats -- which is the whole
                             * reason this message is kept short rather than
                             * waived. */
                            LOG_E("WiFi: AP->STA disconnect failed (status=%d)"
                                  " - DHCP refused until a reinit clears "
                                  "isConnected (#1060)",
                                  (int)discStatus);
                        }
                    }
                    
                    // Now configure for STA mode using the existing driver handle
                    // The INIT event will reconfigure for STA without reinitializing
                    SendEvent(WIFI_MANAGER_EVENT_INIT);
                    break;
                }
            }
            
            // Now handle reconfiguration within the same mode.
            // Apply MAC suffix first — same-mode paths bypass the INIT handler.
            ApplyDefaultSuffixAndDeviceName(pInstance);

            if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED) &&
                pInstance->pWifiSettings->networkMode == WIFI_MANAGER_NETWORK_MODE_AP)
            {
                LOG_D("Restarting Soft AP mode with new settings...\r\n");
                
                // Close sockets before stopping AP
                CloseUdpSocket(&pInstance->udpServerSocket);
                wifi_tcp_server_CloseSocket();
                RESET_TCP_SOCKET_OPEN(pInstance);
                ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN);
                
                // Stop current AP
                WDRV_WINC_APStop(pInstance->wdrvHandle);
                ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED);
                
                // Wait for stop to complete
                vTaskDelay(pdMS_TO_TICKS(500));
                
                // Reconfigure with new settings
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetDefaults(&pInstance->bssCtx)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("Error resetting BSS context\r\n");
                    break;
                }
                
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetSSID(&pInstance->bssCtx, 
                    (uint8_t*) pInstance->pWifiSettings->ssid, 
                    strlen(pInstance->pWifiSettings->ssid))) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("Error setting new SSID\r\n");
                    break;
                }
                
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetChannel(&pInstance->bssCtx, WDRV_WINC_CID_2_4G_CH1)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("Error setting channel\r\n");
                    break;
                }

                // #45: apply AP SSID visibility (hidden = cloaked, not broadcast in beacons)
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetSSIDVisibility(&pInstance->bssCtx, !pInstance->pWifiSettings->ssidHidden)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("Error setting SSID visibility\r\n");
                    break;
                }

                // Set auth mode
                if (pInstance->pWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_OPEN) {
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_AuthCtxSetOpen(&pInstance->authCtx)) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("Error setting Open auth context\r\n");
                        break;
                    }
                } else if (pInstance->pWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE) {
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_AuthCtxSetWPA(&pInstance->authCtx, 
                        (uint8_t*) pInstance->pWifiSettings->passKey, 
                        pInstance->pWifiSettings->passKeyLength)) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("Error setting WPA auth context\r\n");
                        break;
                    }
                }
                
                // Reconfigure DHCP server with updated IP settings
                // Validate IP address - if it's 0.0.0.0, use the gateway address
                uint32_t apIpAddr = pInstance->pWifiSettings->ipAddr.Val;
                if (apIpAddr == 0 || apIpAddr == inet_addr("0.0.0.0")) {
                    LOG_E("Invalid AP IP address 0.0.0.0, using gateway address instead\r\n");
                    apIpAddr = pInstance->pWifiSettings->gateway.Val;
                    if (apIpAddr == 0 || apIpAddr == inet_addr("0.0.0.0")) {
                        LOG_E("Gateway also invalid, using default 192.168.1.1\r\n");
                        apIpAddr = inet_addr("192.168.1.1");
                    }
                }
                
                LOG_D("Reconfiguring AP DHCP server with IP: %d.%d.%d.%d, Mask: %d.%d.%d.%d\r\n",
                    ((uint8_t*)&apIpAddr)[0], ((uint8_t*)&apIpAddr)[1],
                    ((uint8_t*)&apIpAddr)[2], ((uint8_t*)&apIpAddr)[3],
                    pInstance->pWifiSettings->ipMask.v[0], pInstance->pWifiSettings->ipMask.v[1],
                    pInstance->pWifiSettings->ipMask.v[2], pInstance->pWifiSettings->ipMask.v[3]);
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_IPDHCPServerConfigure(pInstance->wdrvHandle, 
                    apIpAddr, 
                    pInstance->pWifiSettings->ipMask.Val, 
                    &DhcpEventCallback)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("Error reconfiguring DHCP server\r\n");
                    break;
                }
                
                // Restart AP with new settings
                // Small delay to ensure BSS context is fully processed before starting AP
                vTaskDelay(pdMS_TO_TICKS(100));
                if (WDRV_WINC_STATUS_OK != WDRV_WINC_APStart(pInstance->wdrvHandle, 
                    &pInstance->bssCtx, &pInstance->authCtx, NULL, &ApEventCallback)) {
                    SendEvent(WIFI_MANAGER_EVENT_ERROR);
                    LOG_E("Error restarting AP\r\n");
                    break;
                }
                
                SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED);
                LOG_D("AP restarted with new settings\r\n");
                
                // Re-register socket callback after AP restart
                WDRV_WINC_SocketRegisterEventCallback(pInstance->wdrvHandle, &SocketEventCallback);
                
                // Recreate UDP socket with new IP address
                // Socket was closed before AP restart, need to create new one
                if (!GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN)) {
                    LOG_D("Creating new UDP socket after IP change\r\n");
                    if (!OpenUdpSocket(&pInstance->udpServerSocket)) {
                        LOG_E("Failed to recreate UDP socket after IP change\r\n");
                    } else {
                        SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN);
                        LOG_D("UDP socket recreated successfully\r\n");
                    }
                }
            }
            else if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED) ||
                     GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED))
            {
                // Currently in STA mode and need to update STA settings
                if (pInstance->pWifiSettings->networkMode == WIFI_MANAGER_NETWORK_MODE_STA) {
                    LOG_D("Restarting STA mode with new settings...\r\n");

                    // #435: if a TCP socket is active when APPLY hits, the
                    // WINC chip's internal socket table retains stale state
                    // through soft reconfigure and the new association
                    // oscillates (8+ CONNECT→DISCONNECT cycles before
                    // settling).  Bench-confirmed via instrumentation.  Soft
                    // reconfigure of just the BSS context isn't enough — we
                    // need a full chip reset to clear the socket table.
                    //
                    // Divert to HardReset (DEINIT → 2 s settle → INIT) which
                    // pulls RESET_N + CHIP_EN low and brings the chip back
                    // up clean.  The deferred-INIT path in ProcessState
                    // picks up the new settings on its way back up.
                    // Divert to HardReset whenever ANY socket is bound on
                    // the chip (server-listening counts).  Bench evidence
                    // (#437b regression, 2026-05-09) showed that even a
                    // bare listening server socket retains stale state
                    // across BSSDisconnect+BSSConnect and produces the
                    // same flap-every-1.5 s symptom as the active-client
                    // case (#435).  The earlier #438 round-3 narrowing
                    // to HasActiveClient() was based on Qodo's "too broad"
                    // critique but was disproven by bench storm-after-bind
                    // testing — soft-reconfigure cannot fully clear the
                    // chip's per-association socket table without RESET_N.
                    //
                    // Cost: ~30 s HardReset cycle on every APPLY in normal
                    // STA operation (server is bound throughout).  Soft-
                    // reconfigure was ~10-25 s anyway, so the practical
                    // difference is minor; reliability beats speed.
                    if (wifi_tcp_server_HasActiveClient() ||
                        GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN) ||
                        GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN)) {
                        LOG_E("STA reconfig with bound socket - diverting to HardReset (#435/#437b)");
                        wifi_tcp_server_CloseSocket();
                        if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN)) {
                            CloseUdpSocket(&pInstance->udpServerSocket);
                        }
                        // Clear socket + STA state flags so callers that
                        // check status during the chip-reset window (~2 s)
                        // don't observe stale "connected" state.  Each
                        // Set/ResetEventFlag is atomic (#1182), so a
                        // SYST:COMM:LAN:FWUpdate request from another task
                        // cannot be lost between these clears.  They are
                        // still separate steps, so a reader can see some of
                        // them done and not others.
                        //
                        // Also clear UDP_SOCKET_CONNECTED so it doesn't
                        // outlast UDP_SOCKET_OPEN.
                        RESET_TCP_SOCKET_OPEN(pInstance);
                        ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN);
                        ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_CONNECTED);
                        ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);
                        ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED);
                        // wifi_manager_HardReset arms the deferred-INIT
                        // deadline and queues DEINIT.  isEnabled was just
                        // set to 1 by UpdateNetworkSettings (since this
                        // REINIT was queued) — HardReset will clear it
                        // for the DEINIT path, then ProcessState's
                        // deferred-INIT branch flips it back and queues
                        // INIT once the 2 s settle elapses.  If the DEINIT
                        // event can't be queued, propagate the failure as
                        // an ERROR event so the manager retries instead of
                        // silently leaving the chip in a half-reset state.
                        ArmApplyTeardownDeadline();  // #423: HardReset triggers an async disconnect callback during deinit
                        // #881: REFUSED means a LAN:POWer 0 / disable got in
                        // first; that teardown is already queued, so there
                        // is nothing to retry.
                        if (HardResetImpl() == HARD_RESET_QUEUE_FAILED) {
                            LOG_E("HardReset divert failed to queue DEINIT");
                            // Try ERROR fallback so the manager retries; if
                            // *that* enqueue also fails, the queue is wedged
                            // and the only recovery is SYST:REBoot — log
                            // explicitly so the user sees it in SYST:LOG?.
                            if (!SendEvent(WIFI_MANAGER_EVENT_ERROR)) {
                                LOG_E("HardReset divert: ERROR fallback also failed; manager may be stuck - SYST:REBoot");
                            }
                        }
                        break;
                    }

                    // Disconnect if connected — or even just started.  A
                    // previous association attempt (e.g. bad-password retry
                    // cycle) may leave the WINC driver's pCtrl->isConnected
                    // stuck true even after our STA_CONNECTED flag was
                    // cleared by the STA_DISCONNECTED handler — observed
                    // when WINC emits CONNECTED briefly during 4-way
                    // handshake then auth-fail DISCONNECTED.  Without
                    // this disconnect the next WDRV_WINC_IPUseDHCPSet
                    // below returns REQUEST_ERROR and the manager wedges
                    // into "Error setting DHCP" -> ERROR -> REINIT loop
                    // recoverable only by SYST:POW:STAT 0/1 (#467).
                    // BSSDisconnect returns REQUEST_ERROR harmlessly when
                    // isConnected is already false; we ignore the return.
                    // Disconnect unconditionally — see pass 4 note in
                    // the disable path for the rationale.
                    LOG_I_ONCE(LOG_ONCE_WIFI_DISCONNECT_STA2STA,
                               "WiFi: forcing BSS disconnect on STA reconfigure");
                    ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);
                    ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED);
                    ArmApplyTeardownDeadline();  // #423
                    /* ⛔⛔ #1060 r7: RECORD AN OUTSTANDING TEARDOWN HERE TOO.
                     *
                     * This site used to be log-only, and that was survivable
                     * for one reason that THIS PR removed: a failed disconnect
                     * left the chip associated, the association event queued
                     * behind our REINIT re-set STA_CONNECTED, and the next
                     * APPLY therefore came back through STA reconfiguration
                     * and tried again. r6's blind audit found that the new
                     * stale-event drop (see the producerFlag check in the
                     * association handler) removes that accidental route
                     * WITHOUT transferring it here -- so a bus fault on this
                     * BSSDisconnect left isConnected true, every later
                     * IPUseDHCPSet refused, and a bare APPLY unable to
                     * recover, where main could.
                     *
                     * ⭐ The replacement mechanism already exists in this PR
                     * and this site simply did not call it: TEARDOWN_PENDING
                     * means "a disconnect we issued never reached the chip",
                     * and the MainState re-init path retries it until it lands
                     * (see its consumer, which explains why the fresh-init arm
                     * cannot clear isConnected by itself). Mirrors the AP->STA
                     * exhaustion arm exactly rather than inventing a second
                     * shape for the same fact.
                     *
                     * The write sits in a critical section kept from #1060
                     * r4; since #1182 each flag write is atomic on its own, so
                     * the section is no longer what protects the word.
                     *
                     * ⚠ Still log-only in the DIAGNOSTIC sense -- the LOG_E
                     * stays, outside the lock, because logging from a critical
                     * section is its own hazard. */
                    {
                        const WDRV_WINC_STATUS discStatus = WDRV_WINC_BSSDisconnect(pInstance->wdrvHandle);
                        const bool reachedChip =
                            ((WDRV_WINC_STATUS_OK == discStatus) ||
                             (WDRV_WINC_STATUS_REQUEST_ERROR == discStatus));
                        taskENTER_CRITICAL();
                        if (reachedChip) {
                            /* Reached the chip: nothing is outstanding. */
                            ResetEventFlag(&pInstance->eventFlags,
                                           WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
                        } else {
                            /* Never reached it: mark the teardown outstanding
                             * so every later REINIT pass re-attempts it. */
                            SetEventFlag(&pInstance->eventFlags,
                                         WIFI_MANAGER_STATE_FLAG_TEARDOWN_PENDING);
                        }
                        taskEXIT_CRITICAL();
                        if (!reachedChip) {
                            LOG_E("WiFi: BSS disconnect failed on STA reconfigure (status=%d)", (int)discStatus);
                        }
                    }

                    // Wait for disconnect
                    vTaskDelay(pdMS_TO_TICKS(500));
                    
                    // Reconfigure BSS context for STA mode
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetDefaults(&pInstance->bssCtx)) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("Error resetting BSS context\r\n");
                        break;
                    }
                    
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetSSID(&pInstance->bssCtx, 
                        (uint8_t*) pInstance->pWifiSettings->ssid, 
                        strlen(pInstance->pWifiSettings->ssid))) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("Error setting SSID for STA\r\n");
                        break;
                    }
                    
                    // Set channel to ANY for STA mode
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSCtxSetChannel(&pInstance->bssCtx, WDRV_WINC_CID_ANY)) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("Error setting channel for STA\r\n");
                        break;
                    }
                    
                    // Set auth mode
                    if (pInstance->pWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_OPEN) {
                        if (WDRV_WINC_STATUS_OK != WDRV_WINC_AuthCtxSetOpen(&pInstance->authCtx)) {
                            SendEvent(WIFI_MANAGER_EVENT_ERROR);
                            LOG_E("Error setting Open auth context\r\n");
                            break;
                        }
                    } else if (pInstance->pWifiSettings->securityMode == WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE) {
                        if (WDRV_WINC_STATUS_OK != WDRV_WINC_AuthCtxSetWPA(&pInstance->authCtx, 
                            (uint8_t*) pInstance->pWifiSettings->passKey, 
                            pInstance->pWifiSettings->passKeyLength)) {
                            SendEvent(WIFI_MANAGER_EVENT_ERROR);
                            LOG_E("Error setting WPA auth context\r\n");
                            break;
                        }
                    }
                    
                    // Set DHCP
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_IPUseDHCPSet(pInstance->wdrvHandle, &DhcpEventCallback)) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("Error setting DHCP\r\n");
                        break;
                    }
                    
                    // Register socket callback before reconnecting
                    WDRV_WINC_SocketRegisterEventCallback(pInstance->wdrvHandle, &SocketEventCallback);
                    
                    // Connect to network
                    if (WDRV_WINC_STATUS_OK != WDRV_WINC_BSSConnect(pInstance->wdrvHandle,
                        &pInstance->bssCtx, &pInstance->authCtx, &StaEventCallback)) {
                        SendEvent(WIFI_MANAGER_EVENT_ERROR);
                        LOG_E("Error connecting to network\r\n");
                        break;
                    }

                    SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED);
                    StaLinkNoteAttempt();  // #1580: the reconnect after a link drop issues here
                    LOG_D("STA mode connection initiated\r\n");
                }
            }
            else
            {
                // If not currently connected, transition to MainState for fresh init
                // Reset driver object to force complete reinitialization
                // This is especially important after WiFi firmware update mode exit
                sysObj.drvWifiWinc = SYS_MODULE_OBJ_INVALID;
                returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_TRAN;
                pInstance->nextState = MainState;
            }

            break;
        case WIFI_MANAGER_EVENT_DEINIT:
            // #1580: a restart, not a recovery (standby, reboot, hard reset).
            // Abandoned FIRST, before anything here can yield: a lease
            // callback preempted after reading the generation then fails
            // its close instead of counting a reconnect mid-reset.
            StaLinkEpisodeAbandon();
            if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY)) {
                //If WiFi firmware update is running and again initialized, then deinit WiFi firmware update
                ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY);
                wifi_serial_bridge_interface_DeInit();
            }
            if (WDRV_WINC_Status(sysObj.drvWifiWinc) == SYS_STATUS_BUSY) {
                SendEvent(WIFI_MANAGER_EVENT_DEINIT);
                break;
            }
            returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_TRAN;
            pInstance->nextState = MainState;
            mdns_responder_Stop();       // #345: full teardown — free the mDNS socket
            if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN))
                CloseUdpSocket(&pInstance->udpServerSocket);
            if (GetEventFlagStatus(pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN)) {
                wifi_tcp_server_CloseSocket();
                // #475 step 3 — flag is reset by the downstream MainState
                // ENTRY path (via ResetEventFlagsExcept), but clear the tick
                // here too so the observable doesn't lag behind the actual
                // close.
                gListenSocketOpenTick = 0;
            }
            if (WDRV_WINC_Status(sysObj.drvWifiWinc) != SYS_STATUS_UNINITIALIZED) {
                WDRV_WINC_Close(pInstance->wdrvHandle);
                pInstance->wdrvHandle = DRV_HANDLE_INVALID;
                WDRV_WINC_Deinitialize(sysObj.drvWifiWinc);
                sysObj.drvWifiWinc = SYS_MODULE_OBJ_INVALID;  // Reset system object for clean reinit
                
                // Fix the WINC reset state after deinit
                wifi_manager_FixWincResetState();
                
                ResetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_INITIALIZED);
                LOG_D("WiFi de-initialized and taken out of reset\r\n");
            }
            // #334: honor a deep power-down request. wifi_manager_FixWincResetState
            // (nm_reset) above leaves CHIP_EN HIGH — chip powered but idle. For a
            // true low-power shutdown, override that and hold CHIP_EN + RESET_N LOW
            // so the WINC draws only its shutdown-mode current. Done unconditionally
            // when latched (even if the driver was never initialized) so the chip
            // reaches the same state regardless of prior WiFi activity. Power-up
            // (INIT via the driver's nm_reset) drives both lines back HIGH.
            if (gWincDeepPowerOff) {
                WDRV_WINC_GPIOChipEnableDeassert();  // CHIP_EN LOW  (full shutdown)
                WDRV_WINC_GPIOResetAssert();         // RESET_N LOW
                LOG_I("WiFi: WINC held in deep power-down (CHIP_EN low)");
            }
            // #1580: and again LAST. Closing the driver does not stop a
            // callback that was already running; one that opened an episode
            // during the yields above must not leave it open.
            StaLinkEpisodeAbandon();
            break;
        case WIFI_MANAGER_EVENT_UDP_SOCKET_CONNECTED:
            SetEventFlag(&pInstance->eventFlags, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_CONNECTED);
            break;
        case WIFI_MANAGER_EVENT_EXIT:
            xQueueReset(gEventQH);
            returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_HANDLED;
            break;
        case WIFI_MANAGER_EVENT_ERROR:
        case WIFI_MANAGER_EVENT_LINK_ERROR:
            {
                static bool errorLogged = false;
                static int consecutiveErrors = 0;

                // #423: when this ERROR is the cascade from an APPLY-
                // triggered teardown (#440 HardReset divert path or
                // BSSDisconnect-then-reconfig), demote the log and don't
                // bump the consecutive-error counter — those events are
                // intentional, not faults.  Short-circuit the rest of the
                // recovery pipeline as well: the existing power-efficient
                // reconnect logic below would otherwise queue a REINIT that
                // restarts the STA in the middle of the teardown.
                //
                // #1583: only a LINK_ERROR (a link or socket event) can be
                // that cascade, and only inside the window
                // (IsApplyTeardownCascadeError).  Every other failure is
                // retried:
                //  - a connect the WINC reports failed after the teardown
                //    issued it ends the window in StaEventCallback;
                //  - a synchronous failure of a restart path's own setup
                //    (INIT, the STA restart's context/DHCP/connect calls,
                //    the HardReset divert) is a plain ERROR, which this
                //    branch never drops.  It lands inside the window by
                //    construction, and STA_STARTED/STA_CONNECTED are clear
                //    by then, so dropping it left nothing to retry it.
                if (IsApplyTeardownCascadeError(event)) {
                    LOG_I("WiFi event ERROR during APPLY teardown\r\n");
                    returnStatus = WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_HANDLED;
                    break;
                }

                consecutiveErrors++;
                // Only log error on first occurrence or every 10th error.
                if (!errorLogged || (consecutiveErrors % 10 == 0)) {
                    LOG_E("[%s:%d]WiFi error occurred (count: %d)\r\n",
                          __FILE__, __LINE__, consecutiveErrors);
                    errorLogged = true;
                }

                // Implement power-efficient reconnect logic for STA mode.
                // #416: applies to BOTH initial-association failures (the
                // configured AP isn't reachable yet) AND reconnect-after-
                // disconnect, not just post-STA_STARTED.  Previously the
                // STA_STARTED gate let the else branch below hammer the
                // WINC at ~30/sec on unreachable APs (200 Hz state-machine
                // dispatch × ~30 ms per failed BSSConnect cycle) — measured
                // 18,920 retries in 10 min in the field.
                if (pInstance->pWifiSettings->networkMode == WIFI_MANAGER_NETWORK_MODE_STA) {

                    // Snapshot the counter BEFORE the increment so the
                    // delay/log decisions reflect the attempt that JUST
                    // failed.  Without the snapshot, the increment below
                    // would bump it to 1 on the first failure and the
                    // `attempt == 0` log branch would never fire (Qodo
                    // round-2 suggestion on PR #446).
                    uint8_t attempt = pInstance->staReconnectAttempts;

                    // For initial-association failures, STA_DISCONNECTED
                    // never fires (we never connected), so its attempt-
                    // counter increment at line ~969 is skipped — bump it
                    // here in that case so backoff escalates the same way
                    // it does after a disconnect.  Clamp to prevent the
                    // uint8_t from wrapping to 0 on long-running failures
                    // (#446 Qodo round 1 finding 3).
                    if (!GetEventFlagStatus(pInstance->eventFlags,
                                            WIFI_MANAGER_STATE_FLAG_STA_STARTED)) {
                        if (pInstance->staReconnectAttempts < 200) {
                            pInstance->staReconnectAttempts++;
                        }
                    }

                    uint32_t delayMs;
                    if (attempt < 5) {
                        // First 5 attempts: 1 second delay
                        delayMs = 1000;
                        if (attempt == 0) {  // Only log first attempt
                            LOG_D("STA reconnect attempt %u/5 with 1s delay\r\n",
                                  (unsigned)(attempt + 1));
                        }
                    } else {
                        // After 5 attempts: 30 second delay to save power
                        delayMs = 30000;
                        if (attempt == 5) {  // Only log when switching to power save
                            LOG_D("Switching to power save mode - reconnect attempts with 30s delay\r\n");
                        }
                    }

                    // Set a deadline and let the REINIT handler poll the
                    // BUSY/RETRY-wait path that's already there (50 ms
                    // vTaskDelay + re-queue).  Without this, we'd hold
                    // the state-machine mutex during the 30 s delay,
                    // blocking SCPI active-pump commands (#446 Qodo
                    // round 1 finding 2).
                    //
                    // Sentinel-collision guard: `0` means "no deadline";
                    // if the tick arithmetic happens to land on 0 (rare
                    // at 32-bit wrap), bump to 1 so the REINIT handler's
                    // `retryAfterTick != 0` check still trips.
                    //
                    // Round-5: keep the earliest existing deadline if one
                    // is already armed.  A burst of ERROR events (e.g.
                    // queued faster than REINIT drains) would otherwise
                    // each push the deadline forward, starving the retry.
                    TickType_t newDeadline = xTaskGetTickCount() + pdMS_TO_TICKS(delayMs);
                    if (newDeadline == 0) {
                        newDeadline = 1;
                    }
                    if (pInstance->retryAfterTick == 0 ||
                        (int32_t)(pInstance->retryAfterTick - newDeadline) > 0) {
                        pInstance->retryAfterTick = newDeadline;
                    }
                    SendEvent(WIFI_MANAGER_EVENT_REINIT);
                } else {
                    // For AP mode or other errors, reinit immediately
                    SendEvent(WIFI_MANAGER_EVENT_REINIT);
                }
            }
            break;
        default:
            break;
    }
    return returnStatus;
}

void fwUpdateTask(void *pvParameters) {
    while (1) {
        if (GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY))
            wifi_serial_bridge_Process(&gStateMachineContext.serialBridgeContext);
        else {
            vTaskSuspend(NULL);
        }
    }
}

void wifi_manager_BootInit(void) {
    /* Defensive zero-init of every file-static in this module so retained
     * RAM doesn't leak across MCLR / IPE flash (#409). Must run BEFORE
     * the scheduler starts and BEFORE wifi_manager_Init can be called.
     * No locking needed — pre-scheduler, single-threaded. */
    memset(&gStateMachineContext, 0, sizeof(gStateMachineContext));
    memset(&gTcpServerContext, 0, sizeof(gTcpServerContext));
    memset(&gProcessStateMutexBuf, 0, sizeof(gProcessStateMutexBuf));
    gEventQH = NULL;
    gProcessStateMutex = NULL;
    gRssiUpdatePending = false;
    gRssiUpdateComplete = false;
    gTcpRxPending = false;
    gLastRssiPercentage = 0;
    gWifiReinitDeadlineTick = 0;
    gWincDeepPowerOff = false;  // #334 — retained-RAM scrub
    memset(&gStaLink, 0, sizeof(gStaLink));  // #1580
    {   // #1592 -- retained-RAM scrub; the HIF totals are only ever differenced
        uint32_t zero, real, epoch;
        hif_boot_scrub();   // retained counts must not arm the backstop
        hif_grant_counts(&zero, &real, &epoch);
        gZeroGrantsBase = zero;
        gZgEpoch = epoch;
        gZgZeroSeen = zero;
        gZgFreshTick = 0;
        ZeroGrantWindowRestart();
        gWincZeroGrantResets = 0;
    }
    gWincInitFaultEpisode = false;    // #1602 -- retained-RAM scrub
    gWincInitFaultBackoffMs = 0;
    gWincInitFaultResets = 0;
    gApplyInProgress = false;
    gApplyInProgressDeadlineTick = 0;
    gApplyTeardownStartTick = 0;
    gListenSocketOpenTick = 0;  // #475 step 3 — retained-RAM scrub
    gDefaultNameSuffixKnown = false;  // #1351 — retained-RAM scrub
    memset(gDefaultNameSuffix, 0, sizeof(gDefaultNameSuffix));
    // BSSID cache — scrub retained RAM (#516).
    gBssidUpdateComplete = false;
    memset((void *) gLastBssid, 0, sizeof(gLastBssid));
}

bool wifi_manager_Init(wifi_manager_settings_t * pSettings) {

    // Init order matters: mutex first (so ProcessState calls before queue
    // creation are still safe), then queue.  If queue already exists, we
    // were already initialized — bail.
    if (gProcessStateMutex == NULL) {
        gProcessStateMutex = xSemaphoreCreateRecursiveMutexStatic(&gProcessStateMutexBuf);
    }

    if (gEventQH == NULL) {
        gEventQH = xQueueCreate(20, sizeof (wifi_manager_event_t));
        if (gEventQH == NULL) {
            LOG_E("WiFi Init: failed to create event queue");
            return false;
        }
    } else {
        // Re-init path: queue already exists from a prior Init.  Previously
        // this short-circuited with `return true`, but that path leaves the
        // state machine stuck in DEINIT after a POW:STAT 0 → 1 cycle (queue
        // and FSM state survive but the chip was reset by Deinit) — the
        // chip never gets driven back through INIT.  Instead, re-arm
        // isEnabled and queue a fresh INIT event to walk the state machine
        // back up to MAIN.  Mirrors the deferred-INIT branch in
        // wifi_manager_ProcessState.
        if (pSettings != NULL) {
            gStateMachineContext.pWifiSettings = pSettings;
        }
        /* #656: honor the user's enable setting on the standby->powered
         * re-init.  The state-machine copy (gpBoardData->wifiSettings) had its
         * isEnabled zeroed by the standby Deinit, so the authoritative
         * "user wants WiFi" bit is the runtime-config copy — written by the
         * ENAbled setter / NVM boot-load, untouched by Deinit.  Only re-arm and
         * drive the FSM back through INIT when WiFi is actually enabled; a
         * user-disabled device then stays quiet across the power cycle.  Cancel
         * any pending deferred-INIT regardless (matches the existing teardown
         * semantics).
         * #945: this re-init adopts ONLY the enable bit; the other fields keep
         * the state-machine copy, which an APPLY in standby does update here
         * (the pointer is set by then). The cold path below is NOT the same:
         * an earlier revision of this note said it matched "the cold-boot
         * ENTRY gate", but that gate read the state-machine copy, which an
         * ENAbled 0 + SAVE in standby never reaches, and the first power-up
         * started WiFi anyway (bench, #945). See ColdInitAdoptRuntimeSettings. */
        wifi_manager_settings_t *pRtWifi =
                BoardRunTimeConfig_Get(BOARDRUNTIME_WIFI_SETTINGS);
        bool userEnabled = (pRtWifi != NULL && pRtWifi->isEnabled);
        // #29: no power-save seed here either — the policy reads the runtime
        // copy directly, so a standby->powered re-init already preserves it.
        bool bringUp;
        taskENTER_CRITICAL();
        bringUp = StandbyReinitRequestLocked(userEnabled);
        taskEXIT_CRITICAL();
        if (bringUp) {
            SendEvent(WIFI_MANAGER_EVENT_INIT);
        }
        return true;
    }
    // #945: before ENTRY decides from this copy whether to queue INIT.
    ColdInitAdoptRuntimeSettings(pSettings);
    if (pSettings != NULL) {
        gStateMachineContext.pWifiSettings = pSettings;
    }
    // #29: no power-save seed here — the policy reads the runtime-config copy
    // directly (wifiPowerSaveEnabled()), which boot already loaded from NVM.
    if (gStateMachineContext.fwUpdateTaskHandle == NULL) {
        BaseType_t result = xTaskCreate(fwUpdateTask, "fwUpdateTask", 1024, NULL, 2, &gStateMachineContext.fwUpdateTaskHandle);  // Keep original — FW flash path not fully profiled
        if (result != pdPASS) {
            LOG_E("Failed to create fwUpdateTask (1024 bytes)\r\n");
            gStateMachineContext.fwUpdateTaskHandle = NULL;
        }
    }
    gStateMachineContext.active = MainState;
    gStateMachineContext.active(&gStateMachineContext, WIFI_MANAGER_EVENT_ENTRY);
    gStateMachineContext.nextState = NULL;

    // #377: iperf2 module — initialize once at boot.  Doesn't open any
    // sockets until SYST:WIFI:IPERF:* is invoked.
    Iperf2_Initialize();

    return true;
}

bool wifi_manager_GetChipInfo(wifi_manager_chipInfo_t *pChipInfo) {
    if (!GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_INITIALIZED)) {
        LOG_D("WiFi GetChipInfo: not initialized");
        return false;
    }
    if (pChipInfo == NULL) {
        LOG_E("WiFi GetChipInfo: NULL pointer");
        return false;
    }
    memset(pChipInfo, 0, sizeof (wifi_manager_chipInfo_t));
    pChipInfo->chipID = gStateMachineContext.wifiFirmwareVersion.u32Chipid;
    snprintf(pChipInfo->frimwareVersion, WIFI_MANAGER_CHIP_INFO_FW_VERSION_MAX_SIZE, "%d.%d.%d", gStateMachineContext.wifiFirmwareVersion.u8FirmwareMajor,
            gStateMachineContext.wifiFirmwareVersion.u8FirmwareMinor,
            gStateMachineContext.wifiFirmwareVersion.u8FirmwarePatch);
    strncpy(pChipInfo->BuildDate,
            (const char*)gStateMachineContext.wifiFirmwareVersion.BuildDate,
            sizeof(pChipInfo->BuildDate) - 1);
    pChipInfo->BuildDate[sizeof(pChipInfo->BuildDate) - 1] = '\0';
    strncpy(pChipInfo->BuildTime,
            (const char*)gStateMachineContext.wifiFirmwareVersion.BuildTime,
            sizeof(pChipInfo->BuildTime) - 1);
    pChipInfo->BuildTime[sizeof(pChipInfo->BuildTime) - 1] = '\0';
    return true;
}

wifi_manager_networkMode_t wifi_manager_GetActiveNetworkMode(void) {
    /* ⛔⛔⛔ #1186 r6: DERIVED LIVE. THERE IS NO CACHED MODE STATE, BY DESIGN.
     *
     * r1-r5 answered this from the AP_STARTED/STA_STARTED flags plus a
     * gWincDeinitQueued latch tracking "a teardown is pending". FIVE audit
     * rounds found FIVE ways for that latch to desynchronise:
     *   r3  a bring-up cleared it, erasing a teardown NEWER than itself
     *   r4  SendEvent could fail, leaving it set with no teardown coming
     *   r5a the full-queue fallback DISCARDED an already-queued DEINIT, so a
     *       SUCCESSFUL send's event never arrived
     *   r5b a teardown already DEQUEUED and running is not IN the queue, so
     *       "queue empty" cleared it mid-nm_reset
     * r5b is why no amount of queue-tracking could work: the fact being
     * cached is not a property of the queue. Patching instance n produced
     * instance n+1 four times, so the mechanism is replaced, not fixed again.
     *
     * TWO LIVE SOURCES, NEITHER OF THEM OURS TO KEEP IN SYNC:
     *
     * 1. The board power state, read the way this file already reads it for
     *    the APPLY gate. This closes the window the latch was originally
     *    added for: a long-press power-down cuts the rail while a queued
     *    teardown may never be processed, so the DRIVER's own view goes
     *    stale. Power is the fact that is true regardless.
     *
     * 2. WDRV_WINC_OperatingModeGet(), the vendor's own query. UNKNOWN covers
     *    an invalid handle, which also covers every reset window: the DEINIT
     *    handler invalidates wdrvHandle BEFORE calling
     *    wifi_manager_FixWincResetState(), and that function has exactly one
     *    caller, so no reset path runs with a valid handle. isAP is written
     *    only by the vendor driver (APStart / APStop / its control-descriptor
     *    reset) and never by us -- we cannot desynchronise what we do not
     *    write, which is the whole point.
     *
     * ⚠ TWO READINGS TO KNOW ABOUT, both verified by reading the paths:
     *
     * (a) A STA that cannot associate reports 1 for as long as it retries
     *     (ERROR -> backoff -> REINIT re-queues itself without closing the
     *     handle; the backoff escalates 1 s -> 30 s over up to 200 attempts).
     *     That is CORRECT, not a defect: the radio is configured for STA and
     *     actively retrying, so "STA, not associated" is a true description.
     *     Requiring association instead would report 0 for a STA that is up,
     *     the worse answer, AND would need a cached bit to produce.
     *
     * ⛔ r7 CORRECTION: an earlier revision of this comment said there was no
     *    state with the driver open and neither mode intended, "ruled out by
     *    predicate". Two exist; see the STA case below. The enumeration that
     *    produced that claim covered INIT and ERROR and skipped REINIT.
     *
     * (b) The one genuinely false reading is ~100 ms of AP bring-up: between
     *     WDRV_WINC_Open and WDRV_WINC_APStart the driver's isAP is still
     *     false, so this says 1 while an AP comes up. Bounded by the
     *     BSSCtx/AuthCtx setup plus the 100 ms vTaskDelay before APStart,
     *     self-correcting, and it cannot stick. Accepted deliberately: every
     *     defect the latch produced was a STUCK wrong value, which this shape
     *     cannot produce at all.
     *
     * Non-blocking: one BoardData read and one pointer-dereferencing vendor
     * call -- no WINC round-trip, no lock. Same contract as
     * wifi_manager_GetLinkState(). */
    const tPowerData *pPowerState = (tPowerData *) BoardData_Get(BOARDDATA_POWER_DATA, 0);
    if (pPowerState == NULL ||
        (pPowerState->powerState != POWERED_UP &&
         pPowerState->powerState != POWERED_UP_EXT_DOWN)) {
        return WIFI_MANAGER_NETWORK_MODE_NONE;
    }

    switch (WDRV_WINC_OperatingModeGet(gStateMachineContext.wdrvHandle)) {
        case WDRV_WINC_OP_MODE_AP:
        case WDRV_WINC_OP_MODE_PROV_AP:
            return WIFI_MANAGER_NETWORK_MODE_AP;
        case WDRV_WINC_OP_MODE_STA:
            /* ⛔⛔ #1186 r7: STA IS THE VENDOR'S *DEFAULT*, NOT A SIGNAL, so it
             * needs positive corroboration. OperatingModeGet returns STA
             * whenever isAP is false -- including with the driver open and
             * NOTHING running.
             *
             * r6's comment claimed no such steady state existed, "ruled out by
             * predicate". That was WRONG: I enumerated INIT's post-Open breaks
             * and the ERROR handler and never looked at REINIT's own branches.
             * Two steady states exist, both found by the r6 audit:
             *   (a) REINIT's `!isEnabled` branch (APPLY;ENAbled 0;APPLY) calls
             *       WDRV_WINC_APStop and clears the flags but KEEPS wdrvHandle
             *       -- APStop sets the driver's isAP false, so this read STA
             *       indefinitely with WiFi stopped;
             *   (b) a failed AP start (e.g. a 1-character WPA key that
             *       m2m_validate_ap_parameters rejects) leaves a valid handle
             *       with isAP false, reading STA through repeated AP attempts.
             *
             * STA_STARTED is the corroboration, and it is ONE bit on ONE axis
             * rather than a return to the cache that was just deleted: it is
             * SET only after a successful WDRV_WINC_BSSConnect (two sites) and
             * CLEARED only on REINIT's teardown paths (five, including (a)'s
             * at the APStop above), so it tracks the work that actually
             * happened. It is consulted ONLY as a conjunct, after the power
             * check and after the vendor call -- never as the answer.
             *
             * Reading it here: a STA that came up and is now retrying reads 1
             * (true -- it is configured for STA and retrying); a STA that has
             * never come up reads 0. Under-reporting is the safe direction. */
            if (GetEventFlagStatus(gStateMachineContext.eventFlags,
                                   WIFI_MANAGER_STATE_FLAG_STA_STARTED)) {
                return WIFI_MANAGER_NETWORK_MODE_STA;
            }
            return WIFI_MANAGER_NETWORK_MODE_NONE;
        default:
            /* UNKNOWN: invalid handle / no control block -- nothing is up. */
            return WIFI_MANAGER_NETWORK_MODE_NONE;
    }
}

wifi_link_state_t wifi_manager_GetLinkState(void) {
    // #951. Single decision point for "what is the WiFi link actually doing".
    // wifi_manager_GetWiFiStatus() below is a pure projection of this result,
    // so the 3-value and 6-value surfaces cannot disagree.

    // First check if WiFi is enabled in settings
    if (gStateMachineContext.pWifiSettings == NULL ||
            !gStateMachineContext.pWifiSettings->isEnabled) {
        return WIFI_LINK_STATE_DISABLED;
    }

    // Check the actual WiFi driver state
    uint8_t wifiState = m2m_wifi_get_state();

    // Take a SINGLE coherent snapshot of the state-flag bitmask, then decide
    // against the snapshot. This can run on the USB SCPI task (priority 7)
    // while the WifiTask mutates the flags, so reading them separately per
    // check could straddle a concurrent flip and observe an inconsistent
    // AP/STA combination. The uint16_t .value field is the atomic unit (a
    // single aligned 16-bit load is atomic on PIC32MZ); copying the whole
    // wifi_manager_stateFlag_t struct would be a multi-word, non-atomic copy.
    // Same reasoning as InvalidateStaLinkState() above.
    const uint16_t flags = gStateMachineContext.eventFlags.value;

    switch (wifiState) {
        case WIFI_STATE_START:
            // WiFi is active, check connection status

            // A peer is attached. Despite the flag's name this is NOT
            // STA-only: ApEventCallback runs only in AP mode and, on a plain
            // station ASSOCIATION to our soft-AP, queues
            // WIFI_MANAGER_EVENT_AP_CLIENT_CONNECTED, whose handler (shared
            // with STA_CONNECTED) sets this same flag. So in AP mode an
            // associated station reaches CONNECTED here, before the AP branch
            // below, and AP_IDLE is unreachable while any station is
            // associated.
            //
            // That is the CONTRACT, not an accident to be reordered around.
            // An adversarial audit of PR #1044 proposed testing AP_STARTED
            // first so AP mode could decide on the TCP socket. That would
            // flip wifi_manager_GetWiFiStatus() -- a pure projection of this
            // function -- to DISCONNECTED for an associated-but-no-TCP
            // station, and two consumers act on exactly that value:
            // iperf2's RequireWifiConnected refuses a client start unless the
            // status is exactly CONNECTED, and
            // Streaming_AllConfiguredTransportsDead would start the #397
            // transport-down timer and auto-stop a running AP-mode WiFi
            // session after the grace window (60 s by default). Both are far
            // outside 'add a query', so the documentation was corrected to
            // what these flags can support instead. Changing the flag itself
            // is a separate state-machine change with its own blast radius.
            //
            // RESIDUAL, #1060: this flag is EVENT-LATCHED, not a live
            // measurement. The WINC callbacks queue association events that
            // this task consumes later, and ApEventCallback drops a client's
            // DISCONNECT while AP_STARTED is clear, so the flag can describe
            // a state that has already ended. Nothing re-derives it from the
            // chip in AP mode: the periodic reconciler only ever SETS it, and
            // only while STA_STARTED is set.
            //
            // Two paths are closed. The AP->STA APPLY branch (#1060's repro)
            // resets the flag before it stops the AP, mirroring the STA->AP
            // branch. And an association event still queued from before a
            // mode switch, a disable or a teardown no longer re-sets it: the
            // handler drops an event whose producer's mode flag (AP_STARTED
            // for a soft-AP client, STA_STARTED for a STA link) is clear by
            // the time it is consumed.
            //
            // One path is still open, found by reading the code and not
            // reproduced: a REINIT that restarts the soft-AP in place (an
            // AP-mode APPLY, or the AP-mode ERROR retry) stops and restarts
            // the AP inside ONE handler and never clears this flag. A station
            // associated before the restart can have its disconnect dropped
            // while AP_STARTED is clear -- the mechanism #1060 describes --
            // so if it does not re-associate (for example because the APPLY
            // changed the SSID) CONNECTED stays up with nobody attached, with
            // no time bound. The consume-time check cannot see it, because
            // AP_STARTED is set again before anything is consumed. This is
            // the set found so far, not a proof that there are no others.
            if (0u != (flags & WIFI_MANAGER_STATE_FLAG_STA_CONNECTED)) {
                return WIFI_LINK_STATE_CONNECTED;
            }

            // AP mode with no association recorded. The TCP-client test below
            // is NOT dead code, though it is shadowed in settled operation:
            // the association event is queued and its enqueue result is not
            // checked, while an accepted client socket is published
            // independently, so AP_STARTED && !STA_CONNECTED && clientSocket
            // >= 0 is reachable.
            if (0u != (flags & WIFI_MANAGER_STATE_FLAG_AP_STARTED)) {
                // Check if we have an active TCP client connection
                if (gStateMachineContext.pTcpServerContext &&
                        gStateMachineContext.pTcpServerContext->client.clientSocket >= 0) {
                    return WIFI_LINK_STATE_CONNECTED;  // Client connected to our AP
                }
                // AP is running but no clients connected
                return WIFI_LINK_STATE_AP_IDLE;
            }

            // Before calling this "radio up, no link", check the driver. A
            // LATE failure inside m2m_wifi_init_start() leaves gu8WifiState at
            // WIFI_STATE_START -- it is assigned before hif_init() and before
            // nm_get_firmware_full_info(), and only the hif_init failure path
            // winds it back to DEINIT. So a blank/mismatched WINC firmware
            // (reg==0 -> M2M_ERR_FAIL, or M2M_ERR_FW_VER_MISMATCH) returns an
            // error with the state still reading START, WDRV_WINC_Tasks latches
            // SYS_STATUS_ERROR, and wifi_manager re-queued its INIT event about
            // every 10 ms forever without ever starting AP or STA. (#1602: it
            // now resets the WINC and retries with a backoff instead; see
            // MaybeResetWincForInitFault().)
            //
            // That is exactly what INITFAULT was added for, and without this
            // test it could never be reported for it: the m2m state reads START,
            // not INIT, so the INIT arm below is never entered and a permanently
            // wedged driver answered NOLINK -- indistinguishable from an ordinary
            // STA that simply has not associated yet. Found by the adversarial
            // audit of PR #1044; the new value was failing at the one case it
            // exists to name.
            //
            // Placed HERE, after the CONNECTED and AP branches, deliberately: a
            // link that is actually up keeps its answer whatever the driver
            // status says, so this can only ever refine "no link" into "no link,
            // and the driver is why". The 3-value projection is unchanged either
            // way -- INIT_FAULT and NO_LINK both map to WIFI_STATUS_DISCONNECTED
            // -- so no existing consumer can observe this.
            // The module object must be VALID for a negative status to mean a
            // fault HERE. WDRV_WINC_Status() returns SYS_STATUS_ERROR for an
            // invalid object, and REINIT deliberately parks one: its
            // not-currently-connected path assigns SYS_MODULE_OBJ_INVALID to
            // force a clean re-init, then only QUEUES the INIT event -- so the
            // object stays invalid across at least one app_WifiTask iteration
            // while m2m still reports START. Without this guard an ordinary
            // ENAbled 1 + APPLY made CONnected? answer INITFAULT for a few
            // milliseconds on a perfectly healthy board, contradicting the
            // contract's own promise that INITFAULT does not self-clear. Found
            // by the adversarial audit of PR #1044, in the fix for the round
            // before it.
            //
            // The WIFI_STATE_INIT arm below carries the IDENTICAL test. An
            // earlier revision of this comment said the two deliberately
            // differed and told the reader not to harmonise them; that was
            // wrong, and the FW-update path in that arm's comment is why.
            //
            // A re-initialising driver with a VALID object cannot trip this
            // either: WDRV_WINC_Initialize sets sysStat to SYS_STATUS_BUSY
            // (+1). Only a latched error is negative, and the driver's ERROR
            // case is terminal, so a negative status with a valid object is
            // exactly the wedge this test exists to name.
            if ((SYS_MODULE_OBJ_INVALID != sysObj.drvWifiWinc) &&
                (WDRV_WINC_Status(sysObj.drvWifiWinc) < SYS_STATUS_UNINITIALIZED)) {
                return WIFI_LINK_STATE_INIT_FAULT;
            }

            // Radio is up but there is no link at all: a STA that has not
            // associated yet, or an AP whose WDRV_WINC_APStart did not complete.
            return WIFI_LINK_STATE_NO_LINK;

        case WIFI_STATE_INIT:
            // #951: the condition the 3-value surface could not express. Split
            // a transient bring-up from a hard fault using the WINC DRIVER's
            // own status, the same value the INIT retry handler reads.
            //
            // Every SYS_STATUS error code is negative (SYS_STATUS_ERROR = -1,
            // SYS_STATUS_ERROR_EXTENDED = -10; system_module.h), while
            // UNINITIALIZED / BUSY / READY are >= 0 and mean the retry is still
            // expected to make progress. Testing "!= SYS_STATUS_READY" instead
            // would report the normal couple-of-seconds post-power-up window as
            // a fault, which is a false alarm, not observability.
            //
            // The module object must be VALID, exactly as in the START arm.
            // Two earlier revisions of this comment claimed no such guard was
            // needed here, on the premise that nothing parks an invalid object
            // while m2m reports INIT. That premise is FALSE and an adversarial
            // audit of PR #1044 produced the path: the WiFi serial bridge calls
            // m2m_wifi_download_mode(), which sets gu8WifiState to
            // WIFI_STATE_INIT, and the FW-update exit queues DEINIT, which
            // parks sysObj.drvWifiWinc at SYS_MODULE_OBJ_INVALID before its
            // ~120 ms reset. Nothing restores the m2m state in that window, so
            // an ordinary SYST:COMM:LAN:FWUpdate exit reported INITFAULT on a
            // healthy board -- the same false alarm the START arm was fixed for.
            //
            // Both arms now carry the SAME test, deliberately. The asymmetry
            // was the defect: it rested on a claim about what cannot happen,
            // and that claim was wrong twice. A negative status counts as a
            // fault only when there is a real driver instance behind it, in
            // every state -- which needs no claim about the world at all.
            //
            // WDRV_WINC_Status() reads driver state WITHOUT synchronization
            // while the WINC task writes it -- both fields are plain, not
            // volatile (`bool isInit;` / `SYS_STATUS sysStat;`, wdrv_winc.h)
            // -- and it reads sysStat TWICE, once in its UNINITIALIZED test
            // and again in its return (wdrv_winc.c). A review of this PR
            // raised that as able to invert INIT and INITFAULT. It cannot,
            // and the reason is the SIGN test below rather than any locking:
            //
            //   - It returns BUSY (+1) only on the arm that already tested
            //     `sysStat == UNINITIALIZED`, so a stale or torn isInit can
            //     only move the answer between 0 and +1. Both are >= 0, so
            //     both classify INIT.
            //   - Otherwise it returns sysStat itself. Whichever of the two
            //     loads wins, the value returned IS a real sysStat from some
            //     instant in the call, and a single aligned 32-bit load is
            //     atomic on PIC32MZ -- it cannot tear into or out of a
            //     negative value.
            //
            // So a negative result always means sysStat really was negative at
            // some instant during the call. The residual effect is TEMPORAL,
            // not an inversion: a query issued just before the driver latches
            // an error answers INIT and the next one answers INITFAULT, which
            // is the ordinary cost of polling a state that is still moving. It
            // reaches no control path either -- wifi_manager_GetWiFiStatus()
            // maps INIT and INIT_FAULT to the same DISCONNECTED value.
            if ((SYS_MODULE_OBJ_INVALID != sysObj.drvWifiWinc) &&
                (WDRV_WINC_Status(sysObj.drvWifiWinc) < SYS_STATUS_UNINITIALIZED)) {
                return WIFI_LINK_STATE_INIT_FAULT;
            }
            return WIFI_LINK_STATE_INIT;

        case WIFI_STATE_DEINIT:
        default:
            // WiFi is not initialized
            return WIFI_LINK_STATE_DISABLED;
    }
}

wifi_status_t wifi_manager_GetWiFiStatus(void) {
    // The 3-value contract is UNCHANGED (#951). Callers depend on the exact
    // 3-way split (SCPI_LANRequireWiFiReady, wifi_manager_IsWiFiConnected and
    // through it streaming.c's transport-health check, BSSID?'s gating,
    // iperf2), so this is a pure projection of wifi_manager_GetLinkState():
    //
    //     DISABLED                                  -> WIFI_STATUS_DISABLED
    //     CONNECTED                                 -> WIFI_STATUS_CONNECTED
    //     INIT / INIT_FAULT / NO_LINK / AP_IDLE     -> WIFI_STATUS_DISCONNECTED
    //
    // Deriving it rather than duplicating the decision tree is what keeps the
    // two surfaces from drifting apart: exactly one place decides.
    //
    // There is deliberately no `default:` arm. Every enumerator is listed, so
    // -Wswitch (an error here, the build runs -Wall -Werror) forces whoever
    // adds a wifi_link_state_t value to classify it rather than have it fall
    // silently into DISCONNECTED.
    switch (wifi_manager_GetLinkState()) {
        case WIFI_LINK_STATE_DISABLED:
            return WIFI_STATUS_DISABLED;
        case WIFI_LINK_STATE_CONNECTED:
            return WIFI_STATUS_CONNECTED;
        case WIFI_LINK_STATE_INIT:
        case WIFI_LINK_STATE_INIT_FAULT:
        case WIFI_LINK_STATE_NO_LINK:
        case WIFI_LINK_STATE_AP_IDLE:
            break;
    }
    return WIFI_STATUS_DISCONNECTED;
}

bool wifi_manager_IsWiFiConnected(void) {
    return (wifi_manager_GetWiFiStatus() == WIFI_STATUS_CONNECTED);
}

void wifi_manager_SetPowerSaveEnabled(bool enabled) {
    // #29: write the SINGLE authority — the runtime-config copy's (inverted)
    // powerSaveDisabled bit. The policy on app_WifiTask reads this same copy
    // every ~5 ms and re-applies the mode (disabling forces full power back on
    // within one loop); SYST:COMM:LAN:SAVE persists this copy to NVM. Plain
    // aligned bool store (atomic on PIC32MZ; no RMW, no critical section).
    // Also mirror into the state-machine copy so the two structs stay coherent
    // for whole-struct memcpys, though nothing reads it for power-save intent.
    wifi_manager_settings_t *pRtWifi =
            BoardRunTimeConfig_Get(BOARDRUNTIME_WIFI_SETTINGS);
    if (pRtWifi != NULL) {
        pRtWifi->powerSaveDisabled = !enabled;
    }
    if (gStateMachineContext.pWifiSettings != NULL) {
        gStateMachineContext.pWifiSettings->powerSaveDisabled = !enabled;
    }
}

bool wifi_manager_GetPowerSaveEnabled(void) {
    return wifiPowerSaveEnabled();  // #29: single authority = runtime-config copy
}

int wifi_manager_GetPowerSaveMode(void) {
    if (gStateMachineContext.wdrvHandle == DRV_HANDLE_INVALID) {
        return -1;
    }
    // Report the mode we last applied rather than round-tripping to the WINC,
    // so the query is non-blocking and safe from the USB SCPI task.
    return (int)gAppliedPsMode;
}

bool wifi_manager_Deinit() {
    if (gStateMachineContext.pWifiSettings == NULL) return false;
    // Tear down iperf2 sockets before the WINC GPIO toggle — otherwise
    // the dedicated Iperf2 task could call send() against an
    // already-deinitialized chip and wedge the HIF queue.
    Iperf2_Stop();
    // Cancel any pending deferred-INIT and clear isEnabled atomically —
    // without the critical section, a higher-priority caller of Deinit
    // could race ProcessState's deferred-INIT branch and end up with
    // isEnabled=1 even though the user requested Deinit.
    taskENTER_CRITICAL();
    gWifiReinitDeadlineTick = 0;
    gStateMachineContext.pWifiSettings->isEnabled = 0;
    // #881: a pending HIF reset request must not re-power the WINC after this.
    gRxResetHandled = hif_rx_reset_requests();
    // #1592: and its send-side reason goes with it, or a later, unrelated
    // RX-side reset would be logged with it.
    (void)hif_take_send_reset_reason();
    // #1602: WiFi is off by request, so a failed-init episode is over.
    WincInitFaultEpisodeEndLocked();
    // Explicit teardown — release APPLY gate so a follow-up APPLY isn't
    // blocked by the 30 s safety timeout.  Reverse store order (#425).
    gApplyInProgressDeadlineTick = 0;
    gApplyInProgress = false;
    taskEXIT_CRITICAL();
    // #517: clear cached link state immediately.  The DEINIT event's
    // ResetEventFlagsExcept can be deferred (BUSY re-queue, or app_WifiTask not
    // scheduled while the board powers down), so relying on it to clear
    // STA_STARTED/assocHandle leaves BSSID?/RSSI/ADDR? reporting the dead
    // link.  Doing it here makes the query gates trip the moment Deinit runs.
    InvalidateStaLinkState();
    return SendEvent(WIFI_MANAGER_EVENT_DEINIT);
}

// #334: Full deep power-down of the WINC1500 chip for battery savings.
//
// A plain wifi_manager_Deinit() tears down the driver but nm_reset (run at
// the tail of the DEINIT event) leaves CHIP_EN HIGH, so the chip stays
// powered and continues drawing its idle current. PowerOff sets the
// deep-power-down latch first, then drives the same Deinit teardown; the
// DEINIT event handler sees the latch and holds CHIP_EN + RESET_N LOW,
// putting the WINC in shutdown mode (minimal quiescent current).
//
// The rest of the device (USB/SD streaming, ADC, power management) is
// unaffected — this only touches the WINC. Reverse with wifi_manager_PowerOn.
//
// Non-blocking: queues the DEINIT event. Works whether called from
// app_WifiTask (TCP SCPI) or another task (USB CDC SCPI). The caller may
// actively pump wifi_manager_ProcessState[NoTcpRx] to force completion, the
// same pattern SCPI_SetPowerState uses.
bool wifi_manager_PowerOff(void) {
    if (gStateMachineContext.pWifiSettings == NULL) return false;
    gWincDeepPowerOff = true;
    LOG_I("WiFi: deep power-down requested (WINC shutdown)");
    return wifi_manager_Deinit();
}

// #334: Bring the WINC1500 back up after a PowerOff. Clears the
// deep-power-down latch, re-enables WiFi, and queues INIT — the driver's
// own init path (nm_reset in nm_drv_init) drives CHIP_EN/RESET_N back HIGH
// and re-syncs the chip, so no explicit GPIO wake is needed here. Full
// bring-up (re-init + STA reassoc + DHCP) takes ~1-2 s+; poll
// SYST:COMM:LAN:ADDR? to confirm association.
bool wifi_manager_PowerOn(void) {
    if (gStateMachineContext.pWifiSettings == NULL) return false;
    // #637: idempotent. If the WINC is already powered and up, POWer 1 is a
    // no-op. Re-sending INIT here would fall through the INIT handler's
    // alreadyInitialized path and re-run WDRV_WINC_BSSConnect/APStart on the
    // live, socket-bound chip — bypassing the #435/#437b HardReset divert
    // (which only guards the APPLY/UpdateNetworkSettings REINIT path) and
    // dropping/oscillating the active link. Only proceed with the re-init
    // when the chip is actually down: deep-power-down latched, or
    // initialized-but-not-yet-started.
    if (!gWincDeepPowerOff &&
        GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_INITIALIZED) &&
        (GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED) ||
         GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED))) {
        LOG_I("WiFi: power-up requested but WINC already powered/up - no-op (#637)");
        return true;
    }
    taskENTER_CRITICAL();
    gWincDeepPowerOff = false;
    gWifiReinitDeadlineTick = 0;  // cancel any pending deferred-INIT
    gStateMachineContext.pWifiSettings->isEnabled = 1;
    taskEXIT_CRITICAL();
    LOG_I("WiFi: power-up requested (WINC re-init)");
    return SendEvent(WIFI_MANAGER_EVENT_INIT);
}

// #334: query the deep-power-down latch. true = WINC is (or is being) held
// in deep power-down; false = powered/available.
bool wifi_manager_IsPoweredOff(void) {
    return gWincDeepPowerOff;
}

// #334: report the live enabled state. Read a plain aligned bool — atomic
// on PIC32MZ; no critical section needed for a single-field read.
bool wifi_manager_IsEnabled(void) {
    if (gStateMachineContext.pWifiSettings == NULL) return false;
    return gStateMachineContext.pWifiSettings->isEnabled != 0;
}

// True hardware reset of the WINC chip: disable -> DEINIT (toggles
// CHIP_EN/RESET_N GPIOs via wifi_manager_FixWincResetState) -> after
// 2 s settle, re-enable -> REINIT to bring the chip back up.
//
// This is the only path that recovers a wedged outbound TCP stack
// (#383). APPLY's REINIT path explicitly skips Deinitialize because
// of a Microchip driver bug (see comment near line 867), so APPLY
// alone never drives the WINC reset GPIOs.
//
// Returns immediately — the deferred-INIT runs from
// wifi_manager_ProcessState's deadline check, so this works
// correctly whether HardReset is called from app_WifiTask itself
// (TCP SCPI dispatch path, post-#353) or from another task (USB
// CDC).  Full recovery (DEINIT settle + STA reassoc + DHCP)
// typically takes ~20 s; poll SYST:COMM:LAN:ADDR? to confirm.
bool wifi_manager_HardReset(void) {
    return HardResetImpl() == HARD_RESET_QUEUED;
}

// #881: arm a hard reset, inside the caller's critical section. EVERY path
// that arms the deferred INIT comes through here -- wifi_manager_HardReset()
// (SCPI LAN:HRESet, the APPLY divert in ProcessState, iperf2's auto-reset on
// every session end), MaybeResetWincForRxDone() and, without the latch test,
// MaybeResetWincForInitFault() -- so the power-off rule lives in one place.
//
// Refuses while WiFi is off by request: the deep-power-down latch is set
// (LAN:POWer 0; ArmHardResetLocked() only), or WiFi is disabled with no reset
// in flight (Deinit: user disable, standby). Arming then would bring WiFi back 2 s later against the
// user's explicit request -- e.g. iperf2's auto-reset firing after a LAN:POWer
// 0 that preempted Iperf2_Stop() (codex r5 on #1259). A disabled WiFi WITH a
// deadline pending is a reset in flight; re-arming it only restarts its 2 s.
//
// The deadline is never stored as 0, the "unarmed" sentinel: a tick count
// that wraps to exactly 0 would otherwise leave the deferred INIT unscheduled
// and WiFi off for good. Same rule as the APPLY gate's deadline. Expiry is
// tested with the wrap-safe signed difference in ProcessState, so a deadline
// of 1 instead of 0 is one tick late, nothing more.
//
// #1602: the deferred INIT runs delayMs after the arm. Every caller but
// MaybeResetWincForInitFault() (its backoff) takes 2 s, via ArmHardResetLocked().
//
// ArmHardResetForLocked() does NOT test the deep-power-down latch;
// ArmHardResetLocked() does, for every caller but the failed-init escalation
// (fw#1605 final gate: the latch outlives an APPLY/ENAbled bring-up after
// LAN:POWer 0, so honouring it there left a failed init unreset forever).
static bool ArmHardResetForLocked(uint32_t delayMs) {
    TickType_t deadline;
    if (!gStateMachineContext.pWifiSettings->isEnabled && gWifiReinitDeadlineTick == 0) {
        return false;
    }
    deadline = xTaskGetTickCount() + pdMS_TO_TICKS(delayMs);
    if (deadline == 0) {
        deadline = 1;
    }
    gStateMachineContext.pWifiSettings->isEnabled = 0;
    gWifiReinitDeadlineTick = deadline;
    // Explicit teardown — release APPLY gate (#425).  Reverse store order.
    gApplyInProgressDeadlineTick = 0;
    gApplyInProgress = false;
    return true;
}

static bool ArmHardResetLocked(void) {
    if (gWincDeepPowerOff) {
        return false;
    }
    return ArmHardResetForLocked(2000U);
}

static hard_reset_result_t HardResetImpl(void) {
    bool armed;
    if (gStateMachineContext.pWifiSettings == NULL) return HARD_RESET_QUEUE_FAILED;
    // Tear down iperf2 sockets before the WINC GPIO toggle (same reason
    // as wifi_manager_Deinit). Its auto-reset re-enters here; the guard
    // below is what keeps that nested call from undoing a power-off.
    Iperf2_Stop();
    // Check and arm atomically so a concurrent Deinit lands wholly before
    // (refused) or wholly after (it cancels the deadline), never between.
    taskENTER_CRITICAL();
    armed = ArmHardResetLocked();
    taskEXIT_CRITICAL();
    if (!armed) {
        LOG_I("WiFi: hard reset refused - WiFi is off by request");
        return HARD_RESET_REFUSED;
    }
    LOG_I("WiFi: hard reset (DEINIT -> REINIT in 2 s)");
    InvalidateStaLinkState();  // #517: same rationale as wifi_manager_Deinit
    return SendEvent(WIFI_MANAGER_EVENT_DEINIT) ? HARD_RESET_QUEUED : HARD_RESET_QUEUE_FAILED;
}

bool wifi_manager_UpdateNetworkSettings(wifi_manager_settings_t * pSettings) {

    // Always allow settings to be updated regardless of power state
    // This allows configuration while the device is off or WiFi is disabled

    if (pSettings == NULL || gStateMachineContext.pWifiSettings == NULL) {
        // Caller programming error — surface as -200 rather than silently
        // pretending success.
        LOG_E("WiFi UpdateNetworkSettings: NULL settings pointer");
        return false;
    }

    // Decide up front whether this call would queue a REINIT.  If yes, the
    // gate must be claimed atomically before we touch runtime state — see
    // #425 bugs 2 & 3: a check-then-act window let two concurrent SCPI
    // tasks (USB pri 7 + WifiTask TCP-SCPI) both pass the check and stack
    // REINIT events, AND callers other than SCPI APPLY (LANSettingsLoad,
    // LANSettingsFactoryLoad) bypassed the gate entirely.  Centralizing
    // the gate here protects every caller automatically.
    const tPowerData *pPowerState = (tPowerData *) BoardData_Get(BOARDDATA_POWER_DATA, 0);
    bool isPowered = (pPowerState != NULL &&
                     (pPowerState->powerState == POWERED_UP ||
                      pPowerState->powerState == POWERED_UP_EXT_DOWN));
    bool wifiFwUpdateRequested = GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED);
    bool willReinit = (pSettings->isEnabled || wifiFwUpdateRequested) && isPowered;
    // #945: a powered disable of a radio that was enabled must STOP it. It
    // used to queue nothing: this function copied isEnabled=0 into the live
    // copy, so every status getter reported DISABLED while the AP or STA kept
    // running and kept its TCP sessions (bench, issue #945). The stop is the
    // REINIT handler's !isEnabled branch, the one #1602's re-check also uses.
    //
    // WHEN: keyed on the previously APPLIED copy having been enabled, not on
    // the radio flags. The flags are clear in windows where a radio is still
    // coming up: a same-mode AP or STA restart clears its flag, waits about
    // 600 ms and sets it again, and the STA hard-reset divert clears them
    // before it arms the reset, which a disabled update then refuses (so no
    // DEINIT and no disconnect would follow). The applied copy is 1 in every
    // one of those. Where it is 0 the radio is off or already going down: a
    // hard reset zeroes it with its DEINIT queued, and so does Deinit. A
    // disable of a radio that was already disabled queues nothing.
    //
    // UNGATED, like #1602's re-check: the APPLY gate is released only by a
    // steady state (AP up, STA connected, FW update ready, and since #945 r1
    // the REINIT's disable branch) or its 30 s deadline; claiming it here
    // would refuse the next APPLY until the stop ran. A disable may therefore
    // land while another APPLY holds the gate; its REINIT runs after that
    // APPLY's, reads isEnabled when it runs, and releases the gate once the
    // radio is down.
    //
    // A WiFi module update is excluded by !willReinit: LAN:FWUpdate sets
    // FW_UPDATE_REQUESTED before its reply, and only the REINIT's READY
    // branch clears it, so both the APPLY that enters the bridge and the one
    // that leaves it are the single gated REINIT above, ENAbled 0 or not; a
    // stop would be a second REINIT behind the leave's DEINIT.
    //
    // LIMIT: a disable sent OVER the WiFi session it disables loses its reply
    // when the radio stops. The disable still happens.
    bool willStop = isPowered && !willReinit &&
                    gStateMachineContext.pWifiSettings->isEnabled;

    if (willReinit) {
        TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(WIFI_APPLY_GATE_TIMEOUT_MS);
        // 0 is the "unarmed" sentinel — bump to 1 so a wraparound landing
        // exactly on 0 doesn't disable the safety release.
        if (deadline == 0) {
            deadline = 1;
        }
        // Atomic test-and-set.  Without the critical section, two SCPI
        // contexts can both observe gApplyInProgress=false and both
        // proceed to set it true and queue REINIT — defeating the gate.
        taskENTER_CRITICAL();
        if (gApplyInProgress) {
            taskEXIT_CRITICAL();
            return false;  // gate engaged — caller translates to -200
        }
        gApplyInProgress = true;
        gApplyInProgressDeadlineTick = deadline;
        taskEXIT_CRITICAL();
    }

    // Preserve the MAC address before copying new settings
    WDRV_WINC_MAC_ADDR savedMacAddr;
    memcpy(&savedMacAddr, &gStateMachineContext.pWifiSettings->macAddr, sizeof(WDRV_WINC_MAC_ADDR));

    // Snapshot prior settings so we can roll back on REINIT enqueue failure
    // (#425 round 3 / Qodo), or on the #945 stop's.  When neither is queued we
    // don't need this — there's no failure path that mutates between this
    // point and return.
    wifi_manager_settings_t prevSettings;
    if (willReinit || willStop) {
        memcpy(&prevSettings, gStateMachineContext.pWifiSettings, sizeof(prevSettings));
    }

    // Copy new settings
    memcpy(gStateMachineContext.pWifiSettings, pSettings, sizeof (wifi_manager_settings_t));

    // Restore the MAC address
    memcpy(&gStateMachineContext.pWifiSettings->macAddr, &savedMacAddr, sizeof(WDRV_WINC_MAC_ADDR));

    // Also update BoardData so the app task sees the changes
    BoardData_Set(BOARDDATA_WIFI_SETTINGS, 0, gStateMachineContext.pWifiSettings);

    if (willReinit) {
        if (!SendEvent(WIFI_MANAGER_EVENT_REINIT)) {
            // Queue full or queue not initialized — REINIT won't fire.
            // Roll back the settings copy so a "false" return cleanly means
            // "no state changed", and release the gate (reverse store order).
            memcpy(gStateMachineContext.pWifiSettings, &prevSettings, sizeof(prevSettings));
            BoardData_Set(BOARDDATA_WIFI_SETTINGS, 0, gStateMachineContext.pWifiSettings);
            taskENTER_CRITICAL();
            gApplyInProgressDeadlineTick = 0;
            gApplyInProgress = false;
            taskEXIT_CRITICAL();
            LOG_E("WiFi REINIT enqueue failed; settings + APPLY gate rolled back");
            return false;
        }
    } else if (willStop) {
        if (!SendEvent(WIFI_MANAGER_EVENT_REINIT)) {
            // #945: same contract as above -- a false return means no state
            // changed, so the radio keeps running with the settings it runs
            // with. No gate to release: the stop never claimed it.
            memcpy(gStateMachineContext.pWifiSettings, &prevSettings, sizeof(prevSettings));
            BoardData_Set(BOARDDATA_WIFI_SETTINGS, 0, gStateMachineContext.pWifiSettings);
            LOG_E("WiFi disable: stop enqueue failed; settings rolled back (#945)");
            return false;
        }
    }
    // #1602: the update is applied, so it supersedes a hard reset still
    // waiting for its deferred INIT. A reset for a failed init waits up to
    // WINC_INIT_FAULT_BACKOFF_MAX_MS, and its deferred INIT sets isEnabled
    // unconditionally: left armed, it would turn WiFi back on after an
    // ENAbled 0 + APPLY, or queue a second INIT behind the REINIT this APPLY
    // just queued (re-running BSSConnect on a live chip, #637). The REINIT
    // brings WiFi up when it is enabled; when it is not, WiFi stays off. Not
    // on the failure returns above: a rolled-back update leaves the reset armed.
    taskENTER_CRITICAL();
    gWifiReinitDeadlineTick = 0;
    WincInitFaultEpisodeEndLocked();
    taskEXIT_CRITICAL();
    // #1580: new settings end any link-loss episode, whether or not this
    // reinits (WiFi disabled, or no power).  Only once nothing can roll the
    // update back (r1 audit): a false return means no state changed.  An
    // APPLY's teardown abandons again at each of its sites
    // (ArmApplyTeardownDeadline), so the new connect still cannot count
    // against the old episode.
    StaLinkEpisodeAbandon();
    // #29: LAN:LOAD 1 / FACRESET 1 pass a fresh NVM/factory struct that this
    // function memcpys into the state-machine (BoardData) copy — propagate its
    // powerSaveDisabled to the RUNTIME-CONFIG copy, the single authority the
    // power-save policy reads. LAN:APPLY passes the runtime copy itself
    // (self-copy, no-op). No live-flag write needed — the policy derives
    // intent from the runtime copy directly (wifiPowerSaveEnabled()). The
    // REINIT-rollback path above returns before here, so a rolled-back apply
    // leaves the runtime copy untouched.
    {
        wifi_manager_settings_t *pRtWifi =
                BoardRunTimeConfig_Get(BOARDRUNTIME_WIFI_SETTINGS);
        if (pRtWifi != NULL) {
            pRtWifi->powerSaveDisabled =
                    gStateMachineContext.pWifiSettings->powerSaveDisabled;
        }
    }
    return true;
}

size_t wifi_manager_GetWriteBuffFreeSize() {
    return wifi_tcp_server_GetWriteBuffFreeSize();
}

size_t wifi_manager_WriteToBuffer(const char* pData, size_t len) {
    /* #1492: the stream writer, which honours a FINd? sweep's binding to the
     * TCP client that issued it. Unbound it is wifi_tcp_server_WriteBuffer. */
    return wifi_tcp_server_WriteStream(pData, len);
}

// #382 sub-bug 1: periodically reconcile STA_CONNECTED with chip reality.
// Fires an async RSSI probe at most once per WIFI_STA_RECONCILE_PERIOD_TICKS
// when STA is started, an association handle is valid, but our flag says
// disconnected.  The RssiEventCallback repairs the flag on a successful
// response (chip confirms it knows about this assocHandle).  No-op when
// the flag is in sync (the common case) — zero cost on a healthy link.
// #881: the WINC HIF layer asks for a WINC reset when it drops a message it
// could not read (the layers above may be waiting for it), or cannot confirm
// that an RX done reached the WINC after a bus error and must not write it
// twice (m2m_hif.c). Perform it here, on the WifiTask, outside an APPLY.
// Requests that arrive before one is served are served by one reset.
//
// Only while WiFi is enabled: a request is consumed, not served, when the
// user has turned WiFi off (ArmHardResetLocked refuses; wifi_manager_Deinit
// also consumes it) or a reset is already in flight (its deferred INIT
// re-initialises the WINC). Consuming and arming share one critical section.
// A LAN:POWer 0 that lands after it cancels the deferred INIT, and any
// nested reset after that -- iperf2's auto-reset inside Iperf2_Stop() below
// -- is refused by ArmHardResetLocked().
static void MaybeResetWincForRxDone(void) {
    bool doReset = false;
    const char *why;
    if (hif_rx_reset_requests() == gRxResetHandled) {
        return;
    }
    if (gApplyInProgress || IsWithinApplyTeardownWindow()) {
        return;  // APPLY's own teardown resets the WINC; retry after it
    }
    if (gStateMachineContext.pWifiSettings == NULL) {
        return;
    }
    taskENTER_CRITICAL();
    gRxResetHandled = hif_rx_reset_requests();
    if (gStateMachineContext.pWifiSettings->isEnabled) {
        doReset = ArmHardResetLocked();
    }
    taskEXIT_CRITICAL();
    // #1592: a send-side request carries its reason (the HIF formats nothing;
    // see hif_take_send_reset_reason()); RX-side ones log at the source. Taken
    // whether or not this request is served, so it is never logged later
    // against a different one.
    why = hif_take_send_reset_reason();
    if (!doReset) {
        return;
    }
    Iperf2_Stop();
    if (why != NULL) {
        /* log_budget: max=20 */
        LOG_E("WiFi: WINC buffer handshake lost (%s); resetting the WINC", why);
    }
    LOG_I("WiFi: hard reset for the WINC HIF layer (DEINIT -> REINIT in 2 s)");
    InvalidateStaLinkState();
    if (!SendEvent(WIFI_MANAGER_EVENT_DEINIT)) {
        LOG_E("WiFi: WINC reset for the HIF layer failed to queue");
    }
}

// #1592: the backstop. A WINC that answers TX buffer requests with address 0
// has lost its buffers -- to a host that gave up on a grant, or any cause not
// yet found -- and nothing short of a reset gives them back: measured, WiFi
// then stays dead (every send fails, mDNS storms rc=-9) until APPLY.
//
// It is judged on a window, not a run: over the last WINC_ZERO_GRANT_WINDOW_MS,
// at least WINC_ZERO_GRANT_MIN zero grants making up at least
// WINC_ZERO_GRANT_PERCENT of all grants. A drained WINC still frees the odd
// buffer -- measured on the bench, ~1 real grant/s among ~165 zero grants/s --
// so a rule of N in a row restarted at every real grant and fired only on a
// chance gap (8 resets, 1 miss in 9 runs, #1597). A healthy WINC under load
// answers 0 only while its buffers are in flight, with real grants between;
// a client that stops reading produced no zero grants at all (the TCP server
// caps itself at 4 sends in flight).
//
// The newest zero grant must also be under WINC_ZERO_GRANT_FRESH_MS old, so
// a WINC nobody is sending to is not reset on old evidence; once someone
// sends, the grants are fresh and the reset follows. (A full window holds
// at least MIN zero grants, each of which refreshes that time, so a time
// from before the window restarted can never pass.)
//
// Samples are taken every WINC_ZERO_GRANT_SLOT_MS, so the window is between
// WINDOW_MS and WINDOW_MS + SLOT_MS + one pass of this loop (~5 ms) long. The
// window restarts at a WINC (de)init -- an APPLY, or any reset -- and after
// each decision, so a refused reset is not retried every pass and evidence
// from before a reset is never counted after it. Same rules as
// MaybeResetWincForRxDone(): not inside an APPLY, only while WiFi is
// enabled, and a reset already in flight is not re-armed.
static void ZeroGrantWindowRestart(void) {
    gZgSnapNext = 0;
    gZgSnapCount = 0;
}

static void MaybeResetWincForZeroGrants(void) {
    uint32_t zero, real, epoch, oldest, newest, dZero, dReal;
    bool doReset = false;
    const TickType_t now = xTaskGetTickCount();

    hif_grant_counts(&zero, &real, &epoch);
    if (epoch != gZgEpoch) {
        gZgEpoch = epoch;
        gZgZeroSeen = zero;
        ZeroGrantWindowRestart();
    }
    if (zero != gZgZeroSeen) {
        gZgZeroSeen = zero;
        gZgFreshTick = now;
    }
    newest = (gZgSnapNext + WINC_ZERO_GRANT_SNAPS - 1U) % WINC_ZERO_GRANT_SNAPS;
    if (gZgSnapCount == 0U ||
        (now - gZgSnapTick[newest]) >= pdMS_TO_TICKS(WINC_ZERO_GRANT_SLOT_MS)) {
        gZgSnapZero[gZgSnapNext] = zero;
        gZgSnapReal[gZgSnapNext] = real;
        gZgSnapTick[gZgSnapNext] = now;
        gZgSnapNext = (gZgSnapNext + 1U) % WINC_ZERO_GRANT_SNAPS;
        if (gZgSnapCount < WINC_ZERO_GRANT_SNAPS) {
            gZgSnapCount++;
        }
    }
    oldest = (gZgSnapCount < WINC_ZERO_GRANT_SNAPS) ? 0U : gZgSnapNext;
    if ((now - gZgSnapTick[oldest]) < pdMS_TO_TICKS(WINC_ZERO_GRANT_WINDOW_MS)) {
        return;   // the window is not full yet
    }
    dZero = zero - gZgSnapZero[oldest];
    dReal = real - gZgSnapReal[oldest];
    if (dZero < WINC_ZERO_GRANT_MIN ||
        (uint64_t)dZero * 100U < (uint64_t)WINC_ZERO_GRANT_PERCENT * ((uint64_t)dZero + dReal) ||
        (now - gZgFreshTick) >= pdMS_TO_TICKS(WINC_ZERO_GRANT_FRESH_MS)) {
        return;
    }
    if (gApplyInProgress || IsWithinApplyTeardownWindow()) {
        return;
    }
    if (gStateMachineContext.pWifiSettings == NULL) {
        return;
    }
    taskENTER_CRITICAL();
    if (gStateMachineContext.pWifiSettings->isEnabled) {
        doReset = ArmHardResetLocked();
    }
    if (doReset) {
        gWincZeroGrantResets++;   // RMW; STATS:CLEar writes it from SCPI
    }
    taskEXIT_CRITICAL();
    ZeroGrantWindowRestart();     // decided either way: judge a fresh window
    if (!doReset) {
        return;
    }
    Iperf2_Stop();
    LOG_E("WiFi: WINC has no TX buffers (%lu of %lu grants were address 0); resetting the WINC",
          (unsigned long)dZero, (unsigned long)(dZero + dReal));
    InvalidateStaLinkState();
    if (!SendEvent(WIFI_MANAGER_EVENT_DEINIT)) {
        LOG_E("WiFi: WINC reset for the HIF layer failed to queue");
    }
}

uint32_t wifi_manager_GetWincZeroGrants(void) {
    uint32_t zero, real, epoch;
    hif_grant_counts(&zero, &real, &epoch);
    return zero - gZeroGrantsBase;
}

uint32_t wifi_manager_GetWincZeroGrantResets(void) {
    return gWincZeroGrantResets;
}

void wifi_manager_ClearWincZeroGrantStats(void) {
    uint32_t zero, real, epoch;
    hif_grant_counts(&zero, &real, &epoch);
    gZeroGrantsBase = zero;
    gWincZeroGrantResets = 0;
}

// #656: the standby->powered re-init's bring-up request, under the caller's
// critical section. Cancels any pending deferred INIT; when the user has WiFi
// enabled, re-arms isEnabled and -> true (the caller queues INIT).
// #1602 (fw#1605 audit round 2): and clears the deep-power-down latch the
// standby's wifi_manager_PowerOff() set, as wifi_manager_PowerOn() does.
// Left set, the escalation refused as it then did under the latch, so if this
// bring-up's init failed nothing reset the WINC and WiFi stayed down (bench:
// 2 of 2). The escalation no longer honours the latch (final gate), and this
// clear keeps SYST:COMM:LAN:POWer? truthful, as after PowerOn(). A successful
// init clears the latch anyway (MainState's INIT case). This runs on the WiFi
// task after the standby teardown, so it cannot land between a concurrent
// LAN:POWer 0's latch and its Deinit.
static bool StandbyReinitRequestLocked(bool userEnabled) {
    gWifiReinitDeadlineTick = 0;  // cancel any pending deferred-INIT
    if (gStateMachineContext.pWifiSettings == NULL || !userEnabled) {
        return false;
    }
    gStateMachineContext.pWifiSettings->isEnabled = 1;
    gWincDeepPowerOff = false;
    return true;
}

// #945: the FIRST power-up (wifi_manager_Init's cold path) adopts the WHOLE
// runtime WiFi copy into the state-machine copy, before MainState ENTRY reads
// its isEnabled to decide whether to queue INIT. Boot seeds both copies from
// NVM (app_SystemInit); the LAN: setters write only the runtime copy, and an
// APPLY in standby before this point is refused (the state-machine pointer is
// still NULL), so ENAbled 0 + SAVE in standby left the state-machine copy
// enabled and the first power-up started the AP anyway (bench, #945).
//
// WHOLE, not just isEnabled: an enable bit alone would bring up the radio
// that ENAbled 1 asked for with the name, security and password NVM held
// rather than the ones set beside it -- possibly an open AP where the user
// set WPA. Clean because before this call nothing but boot has written the
// state-machine copy: every other writer goes through
// gStateMachineContext.pWifiSettings, which is NULL until the caller sets
// it. So no field exists only there, and the copy holds no live status yet.
// The MAC is kept, as wifi_manager_UpdateNetworkSettings keeps it; INIT then
// reads the WINC's own MAC into it.
//
// One critical section holds the copy and nothing else (no log, no call),
// like WifiSettingsStage_Snapshot: whole against the other whole-struct
// copies of the runtime struct, not against a single LAN: setter.
static void ColdInitAdoptRuntimeSettings(wifi_manager_settings_t *pLive) {
    const wifi_manager_settings_t *pRt =
            BoardRunTimeConfig_Get(BOARDRUNTIME_WIFI_SETTINGS);
    WDRV_WINC_MAC_ADDR liveMac;
    if (pLive == NULL || pRt == NULL || pRt == pLive) {
        return;
    }
    taskENTER_CRITICAL();
    memcpy(&liveMac, &pLive->macAddr, sizeof(liveMac));
    memcpy(pLive, pRt, sizeof(*pLive));
    memcpy(&pLive->macAddr, &liveMac, sizeof(liveMac));
    taskEXIT_CRITICAL();
}

// #1602: called by MainState's INIT case while the driver is not READY. If the
// driver is latched in an error state (a VALID object whose status is negative,
// the same test as the INIT_FAULT link state), reset the WINC: arm a hard reset
// whose deferred INIT runs after the episode's backoff, and queue DEINIT, which
// is what calls WDRV_WINC_Deinitialize(). Returns true when the caller must not
// re-queue INIT: a reset is now armed, or one already was (its deferred INIT
// re-enters INIT; re-queueing would race the DEINIT and double the reset).
//
// Same rules as MaybeResetWincForRxDone(): not inside an APPLY (the caller
// keeps re-queueing INIT, and the next pass after the APPLY gate drops tries
// again), and only while WiFi is enabled. Logs once per episode.
//
// Unlike the other resets it does NOT honour the deep-power-down latch
// (fw#1605 final gate). Only a successful init clears it after an APPLY or
// ENAbled bring-up that follows LAN:POWer 0, so honouring it here left a
// failed init there unreset. Ignoring it cannot override a power-off: the
// isEnabled test below runs in the same critical section as the arm, and
// wifi_manager_Deinit() (which PowerOff() runs right after setting the
// latch) zeroes isEnabled and cancels the deadline in one critical section.
// So an arm after that Deinit is refused, and one before it is cancelled by
// it, and the DEINIT then honours the latch.
static bool MaybeResetWincForInitFault(void) {
    SYS_STATUS status;
    uint32_t delayMs = 0;
    bool armed = false;
    bool inFlight = false;
    bool first = false;

    if (SYS_MODULE_OBJ_INVALID == sysObj.drvWifiWinc) {
        return false;
    }
    status = WDRV_WINC_Status(sysObj.drvWifiWinc);
    if (status >= SYS_STATUS_UNINITIALIZED) {
        return false;   // UNINITIALIZED / BUSY: the init is still moving
    }
    if (gApplyInProgress || IsWithinApplyTeardownWindow()) {
        return false;
    }
    if (gStateMachineContext.pWifiSettings == NULL) {
        return false;
    }
    taskENTER_CRITICAL();
    if (GetEventFlagStatus(gStateMachineContext.eventFlags,
            WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED) ||
        GetEventFlagStatus(gStateMachineContext.eventFlags,
            WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY)) {
        // fw#1605 re-gate 2: a WiFi firmware update owns the chip once it is
        // requested. This reset's DEINIT would carry MainState's ENTRY into
        // the bridge before the update's APPLY (USB goes transparent), so it
        // stands down; the APPLY takes the rescue path. Tested in the same
        // critical section as the request's (wifi_manager_Request...).
    } else if (gWifiReinitDeadlineTick != 0) {
        inFlight = true;
    } else if (gStateMachineContext.pWifiSettings->isEnabled) {
        delayMs = (gWincInitFaultBackoffMs == 0U) ?
                WINC_INIT_FAULT_BACKOFF_MIN_MS : gWincInitFaultBackoffMs;
        armed = ArmHardResetForLocked(delayMs);
        if (armed) {
            first = !gWincInitFaultEpisode;
            gWincInitFaultEpisode = true;
            gWincInitFaultResets++;   // RMW; STATS:CLEar writes it from SCPI
            gWincInitFaultBackoffMs =
                    (delayMs >= WINC_INIT_FAULT_BACKOFF_MAX_MS / 2U) ?
                    WINC_INIT_FAULT_BACKOFF_MAX_MS : delayMs * 2U;
        }
    }
    taskEXIT_CRITICAL();
    if (inFlight) {
        return true;
    }
    if (!armed) {
        return false;
    }
    Iperf2_Stop();
    if (first) {
        LOG_E("WiFi: WINC init failed (driver status %d); resetting the WINC, retrying with backoff",
              (int)status);
    }
    LOG_I("WiFi: hard reset for a failed WINC init (DEINIT -> INIT in %lu ms)",
          (unsigned long)delayMs);
    InvalidateStaLinkState();
    if (!SendEvent(WIFI_MANAGER_EVENT_DEINIT)) {
        LOG_E("WiFi: WINC reset for a failed init failed to queue");
    }
    return true;
}

// #1602: end a failed-init episode; the next one starts at the minimum
// backoff. The caller holds a critical section: the WifiTask and the SCPI
// tasks both reach this.
static void WincInitFaultEpisodeEndLocked(void) {
    gWincInitFaultEpisode = false;
    gWincInitFaultBackoffMs = 0U;
}

uint32_t wifi_manager_GetWincInitFaultResets(void) {
    return gWincInitFaultResets;
}

bool wifi_manager_InitFaultEpisodeOpen(void) {
    return gWincInitFaultEpisode;
}

void wifi_manager_ClearWincInitFaultResets(void) {
    gWincInitFaultResets = 0;
}

static void MaybeReconcileStaConnected(void) {
    // Phase 1: apply any pending repair signaled by RssiEventCallback.
    // Snapshot+clear pending state + handle atomically under a critical
    // section.  The handle snapshot guards against the disconnect race:
    // if StaEventCallback cleared assocHandle between the RSSI callback
    // and now, the snapshot won't match the live handle and we skip
    // the repair (otherwise we'd set STA_CONNECTED on a disconnected
    // chip, misreporting status to userspace).  Gate on STA_STARTED so
    // an out-of-mode signal can't promote into AP mode where AP_STARTED
    // is the active flag.
    //
    // The SetEventFlag call is wrapped in a critical section kept from
    // Qodo #451 pass 3; since #1182 SetEventFlag is atomic on its own, so the
    // wrap is redundant.
    bool repairPending;
    WDRV_WINC_ASSOC_HANDLE pendingHandle;
    taskENTER_CRITICAL();
    repairPending = gStaReconcilePending;
    pendingHandle = gStaReconcilePendingHandle;
    gStaReconcilePending = false;
    gStaReconcilePendingHandle = WDRV_WINC_ASSOC_HANDLE_INVALID;
    taskEXIT_CRITICAL();
    if (repairPending &&
        pendingHandle != WDRV_WINC_ASSOC_HANDLE_INVALID &&
        gStateMachineContext.assocHandle == pendingHandle &&
        GetEventFlagStatus(gStateMachineContext.eventFlags,
                           WIFI_MANAGER_STATE_FLAG_STA_STARTED) &&
        !GetEventFlagStatus(gStateMachineContext.eventFlags,
                            WIFI_MANAGER_STATE_FLAG_STA_CONNECTED)) {
        taskENTER_CRITICAL();
        SetEventFlag(&gStateMachineContext.eventFlags,
                     WIFI_MANAGER_STATE_FLAG_STA_CONNECTED);
        taskEXIT_CRITICAL();
    }

    // Phase 2: probe the chip if the flag still looks drifted.
    // Skip the probe during APPLY/REINIT teardown: the flag-clear sequence
    // in the divert-to-HardReset path (STA_CONNECTED before STA_STARTED)
    // is preemptable at a tick boundary, so we could observe STA_STARTED
    // still set with a stale gStateMachineContext.assocHandle.  Driving a
    // WDRV_WINC_AssocRSSIGet against a handle the driver no longer
    // recognises could trigger an assertion in the chip-state machine
    // (Qodo #451 pass 2 finding, importance 8).
    if (gApplyInProgress || IsWithinApplyTeardownWindow()) {
        return;
    }
    if (gStateMachineContext.assocHandle == WDRV_WINC_ASSOC_HANDLE_INVALID) {
        return;
    }
    if (!GetEventFlagStatus(gStateMachineContext.eventFlags,
                            WIFI_MANAGER_STATE_FLAG_STA_STARTED)) {
        return;
    }
    if (GetEventFlagStatus(gStateMachineContext.eventFlags,
                           WIFI_MANAGER_STATE_FLAG_STA_CONNECTED)) {
        return;  // flag is in sync — nothing to do
    }
    TickType_t now = xTaskGetTickCount();
    // Rate-limit using elapsed delta, not absolute compare — avoids tick
    // wraparound bugs (~50 days on 1 kHz tick, but a robust pattern is
    // cheap and matches the deadline math used elsewhere in this file).
    if ((TickType_t)(now - gStaReconcileLastTick) < WIFI_STA_RECONCILE_PERIOD_TICKS) {
        return;
    }
    gStaReconcileLastTick = now;
    // Fire-and-forget probe.  If the chip responds (cached or retry-
    // request), RssiEventCallback runs and sets STA_CONNECTED.  If the
    // chip is genuinely disconnected, the driver call may return an
    // error or simply never fire the callback — both leave the flag
    // cleared, which is the correct state.
    int8_t rssi;
    (void)WDRV_WINC_AssocRSSIGet(gStateMachineContext.assocHandle, &rssi,
                                 RssiEventCallback);
}

// #1407: after the WINC leaves power save, unicast traffic to it was held for
// seconds until the board itself transmitted (measurements on #1407/#1717).
// Our inference is that the AP keeps buffering for a station it still believes
// is dozing; the driver offers no null-frame or wake call.  One small datagram
// of our own ends it.
//
// When: every change from a saving mode to OFF, in STA mode.  Whatever caused
// the change -- a TCP client, a WiFi stream starting, an iperf run starting --
// is NOT taken as proof that the board will transmit soon: a stream with no
// client sends nothing, and the iperf server and TX-blast roles only listen
// (#1721).  The change only ever happens at the START of one of those, so the
// frame can never land inside a live stream or a running measurement.
//
// The frame: 1 byte from the discovery UDP socket (owned by this task, already
// used for sendto by the discovery reply) to the limited broadcast, port 9
// (discard).  Not 30303: other DAQiFi boards answer any datagram there.  The
// payload is a 2-byte array sent with length 1: the WINC write path widens a
// 1-byte block write to 2 bytes (nmspi.c, nm_spi_write_block, "single byte
// transfers" workaround), so a 1-byte object would be read one byte past its
// end.  Flash residency is fine: the WINC SPI layer copies the payload into its
// own aligned buffer before any DMA (wdrv_winc_spi.c, SPISend).
//
// Failure is harmless -- the outcome is only the pre-#1407 behaviour:
//   - socket not open (udpServerSocket < 0): nothing is sent, no retry;
//   - no IP address yet: nothing is sent, no retry (DHCP will transmit anyway);
//   - sendto() refused (e.g. SOCK_ERR_BUFFER_FULL, which an iperf client that
//     is already sending can cause): one retry on the next pass of this ~5 ms
//     loop, then give up with one LOG_I for the streak.  LOG_I, not LOG_E:
//     the board is about to transmit in that case anyway, so nothing is wrong.
static bool gPsWakeRetry = false;

static bool PowerSaveWakeFrameSend(const stateMachineInst_t * const pInstance) {
    static const uint8_t wakePayload[2] = {0, 0};  // 2 bytes, sent as 1: see above
    struct sockaddr_in addr;

    addr.sin_family = AF_INET;
    addr.sin_port = _htons(9);
    addr.sin_addr.s_addr = 0xFFFFFFFFu;  // 255.255.255.255
    return sendto(pInstance->udpServerSocket, (void *)wakePayload, 1, 0,
                  (struct sockaddr *)&addr, sizeof (struct sockaddr_in)) == SOCK_ERR_NO_ERROR;
}

// Called once per change from a saving mode to OFF (first == true), and once
// more on the next pass if that send was refused (first == false).
static void PowerSaveWakeFrame(const stateMachineInst_t * const pInstance, bool first) {
    static bool wakeFailLogged = false;

    gPsWakeRetry = false;
    if (pInstance->udpServerSocket < 0 ||
        !WDRV_WINC_IPLinkActive(pInstance->wdrvHandle)) {
        return;
    }
    if (PowerSaveWakeFrameSend(pInstance)) {
        wakeFailLogged = false;
        return;
    }
    if (first) {
        gPsWakeRetry = true;          // one bounded retry, next pass
    } else if (!wakeFailLogged) {
        wakeFailLogged = true;
        LOG_I("WiFi power-save wake frame not sent, socket busy (harmless, #1407)");
    }
}

// Internal worker for both ProcessState entry points.  drainTcpRx=true
// is the normal WifiTask path (drains deferred TCP rx and re-arms recv).
// drainTcpRx=false is the SCPI active-pump path: it drives WiFi
// lifecycle/event-queue work without dispatching new TCP-arrived SCPI,
// to prevent re-entrant SCPI_Input() on the same scpiContext when the
// outer SCPI command itself arrived over TCP.
// #29 dynamic WiFi power-save policy.  Runs on app_WifiTask (the owner of
// the WINC client handle) once per normal ProcessState iteration.  Computes
// the desired power-save mode from live WiFi + streaming state and pushes it
// to the WINC only on a transition, so the common steady state issues no HIF
// traffic at all.
//
// Full power (OFF) is the conservative default.  The light auto power-save
// mode is requested only when EVERY one of these holds:
//   - the feature is enabled (wifiPowerSaveEnabled() — runtime-config copy),
//   - we are associated as a STA (soft-AP must keep beaconing for its
//     clients, so it must never sleep),
//   - no TCP control-plane client is connected,
//   - WiFi is not the active streaming interface, and
//   - no iperf2 session is in flight (raw WINC sockets — invisible to
//     wifi_tcp_server; a dozing STA would corrupt the measurement).
// A WiFi stream and TCP-SCPI both run over the TCP client socket, so
// wifi_tcp_server_HasActiveClient() alone would force full power during
// either; the explicit Streaming_IsActiveOnWifiInterface() check is a
// belt-and-suspenders backstop and the concrete "wire into streaming
// start/stop" hook — a stream start/stop flips these predicates and the
// next 5 ms iteration re-applies the correct mode.
static void ApplyPowerSavePolicy(stateMachineInst_t * const pInstance) {
    // Tracks whether we have already logged the current failure streak so a
    // persistently-rejecting WINC can't flood the log at the 5 ms loop rate.
    static bool psSetFailedLogged = false;

    if (pInstance == NULL || pInstance->wdrvHandle == DRV_HANDLE_INVALID) {
        return;
    }

    // #1407: the one bounded retry of a refused wake frame.  Dropped if power
    // save has re-engaged since.
    if (gPsWakeRetry) {
        if (gAppliedPsMode == WDRV_WINC_PS_MODE_OFF) {
            PowerSaveWakeFrame(pInstance, false);
        } else {
            gPsWakeRetry = false;
        }
    }

    WDRV_WINC_PS_MODE desired = WDRV_WINC_PS_MODE_OFF;

    bool staConnected =
        (GetEventFlagStatus(pInstance->eventFlags,
                            WIFI_MANAGER_STATE_FLAG_STA_CONNECTED) != 0);
    bool apStarted =
        (GetEventFlagStatus(pInstance->eventFlags,
                            WIFI_MANAGER_STATE_FLAG_AP_STARTED) != 0);

    if (wifiPowerSaveEnabled() && staConnected && !apStarted &&
        !wifi_tcp_server_HasActiveClient() &&
        !Streaming_IsActiveOnWifiInterface() &&
        !Iperf2_IsActive()) {
        // Iperf2_IsActive: iperf2 rides raw WINC sockets (own task, never
        // wifi_tcp_server), so HasActiveClient() can't see it — without this
        // predicate the WINC dozes through a link measurement and silently
        // corrupts it (adversarial-gate finding, #642).
        desired = WDRV_WINC_PS_MODE_AUTO_MED_POWER;
    }

    if (desired == gAppliedPsMode) {
        return;  // no change — no HIF transaction needed
    }

    // #29 fix: keep BROADCAST reception enabled under power-save.
    // WDRV_WINC_PowerSaveSetMode has no bcast parameter -- it derives the
    // WINC broadcast-reception flag from powerSaveDTIMInterval
    // (m2m_wifi_set_sleep_mode's BcastEn = interval ? 1 : 0), and that field
    // defaults to 0 -> BcastEn=0.  Per the WINC docs BcastEn=0 tells the
    // module NOT to wake at the DTIM beacon, so an idle STA stops receiving
    // BROADCAST traffic, blinding the device to broadcast UDP discovery
    // (contrary to the "discovery stays responsive" contract).  Force a
    // non-zero DTIM listen interval (1 = wake every DTIM beacon) before we
    // sleep, so the SetMode call below transmits BcastEn=1.  Idempotent: the
    // driver early-returns once the interval already matches (no repeat HIF);
    // on failure we retry next loop rather than enter power-save blind.
    if (desired != WDRV_WINC_PS_MODE_OFF &&
        WDRV_WINC_STATUS_OK !=
            WDRV_WINC_PowerSaveSetBeaconInterval(pInstance->wdrvHandle, 1)) {
        if (!psSetFailedLogged) {
            psSetFailedLogged = true;
            LOG_E("WiFi power-save DTIM interval set rejected by WINC");
        }
        return;  // never enter power-save with broadcast reception disabled
    }

    if (WDRV_WINC_STATUS_OK ==
            WDRV_WINC_PowerSaveSetMode(pInstance->wdrvHandle, desired)) {
        bool leftPowerSave = (gAppliedPsMode != WDRV_WINC_PS_MODE_OFF) &&
                             (desired == WDRV_WINC_PS_MODE_OFF);
        gAppliedPsMode = desired;
        // #1407: STA only (an AP beacons, and its clients reach it anyway),
        // whatever the reason for full power -- see PowerSaveWakeFrame.
        if (leftPowerSave && staConnected && !apStarted) {
            PowerSaveWakeFrame(pInstance, true);
        }
        psSetFailedLogged = false;
        LOG_I("WiFi power-save mode -> %d", (int)desired);
    } else if (!psSetFailedLogged) {
        // Leave gAppliedPsMode unchanged so the next iteration retries.
        psSetFailedLogged = true;
        LOG_E("WiFi power-save set mode %d rejected by WINC", (int)desired);
    }
}

// #663: TCP console idle-timeout watchdog. Runs once per normal WifiTask
// ProcessState iteration (under gProcessStateMutex, drainTcpRx path only).
// Closes a client that has had no RX or TX for gConsoleIdleDeadlineTicks —
// the connect-and-never-send DoS. Safe against the #452 close-races-streaming
// hazard two ways: (1) a streaming client is continuously TX-active so its
// lastActivityTick keeps advancing → never idle; (2) the explicit
// !Streaming_IsActiveOnWifiInterface() gate. Closing sets clientSocket=-1 and
// the still-listening serverSocket auto-accepts the next client (same path as
// a normal disconnect — no manual re-listen).
static void wifi_manager_ServiceConsoleIdleTimeout(void)
{
    // #677: snapshot the volatile deadline ONCE so the disabled-guard and the
    // deadline compare below both use a single consistent value. Reading the
    // global twice let a concurrent SYST:COMM:LAN:IDLEtimeout 0 (SCPI on USB
    // pri 7, preempting this WiFi-task pri 2 code) land between the two reads:
    // pass the disabled-guard while it was still e.g. 300s, then compare `idle`
    // against a freshly-stored 0 and close a console the operator just disabled
    // the watchdog for — the opposite of intent. The aligned 32-bit TickType_t
    // load is atomic (no torn read), so this is a double-read TOCTOU, not a
    // tear; caching in a local resolves it. Consistent with the #676 hardening.
    const TickType_t deadline = gConsoleIdleDeadlineTicks;      // single read
    if (deadline == 0) return;                                  // disabled
    if (gStateMachineContext.pTcpServerContext == NULL) return;
    if (!wifi_tcp_server_HasActiveClient()) return;             // no client
    if (Streaming_IsActiveOnWifiInterface()) return;            // never touch a live stream

    // #676 gate: capture lastActivityTick FIRST, then read the current tick, so
    // the elapsed subtraction can never underflow. If we read `now` first and a
    // concurrent RX/TX (WINC driver or send path) stamped a newer tick before
    // we read lastActivityTick, `now - last` would wrap to ~0xFFFFFFFF and
    // spuriously close a just-active client. Reading `last` first guarantees
    // now >= last (ticks are monotonic), so `idle` is a true non-negative
    // elapsed (correct across the 32-bit rollover, the standard FreeRTOS idiom).
    TickType_t last = gStateMachineContext.pTcpServerContext->client.lastActivityTick;
    TickType_t idle = xTaskGetTickCount() - last;
    // #676 Qodo: re-read lastActivityTick and only close if it is UNCHANGED
    // since our snapshot (optimistic concurrency). An RX/TX from the WINC driver
    // / send path stamps a newer tick; if one landed between the snapshot and
    // here, the client just became active — skip the close so a near-boundary
    // active client is not falsely disconnected. The residual window (a stamp
    // after this re-read) is a couple of instructions and self-heals via the
    // client's immediate reconnect. The read is a 32-bit aligned atomic.
    if (idle > deadline &&
        gStateMachineContext.pTcpServerContext->client.lastActivityTick == last) {
        LOG_I("TCP: console idle %us > %us deadline - closing (connect-and-never-send guard, #663)",
              (unsigned)(idle / configTICK_RATE_HZ),
              (unsigned)(deadline / configTICK_RATE_HZ));
        gStateMachineContext.pTcpServerContext->client.idleClosed++;
        wifi_tcp_server_CloseClientSocket();
    }
}

// #663: runtime setter/getter for the console idle timeout (seconds; 0=off).
void wifi_manager_SetConsoleIdleTimeout(uint32_t seconds)
{
    gConsoleIdleDeadlineTicks = (TickType_t)seconds * configTICK_RATE_HZ;
}
uint32_t wifi_manager_GetConsoleIdleTimeout(void)
{
    return (uint32_t)(gConsoleIdleDeadlineTicks / configTICK_RATE_HZ);
}

static void wifi_manager_ProcessStateImpl(bool drainTcpRx) {
    wifi_manager_event_t event;
    wifi_manager_stateMachineReturnStatus_t ret;
    while (gEventQH == NULL) {
        return;
    }

    // Serialize re-entrant callers (app_WifiTask + SCPI active-pump
    // paths, and any future call site).  Recursive — same task can
    // re-enter (TCP SCPI nests ProcessState inside ProcessState); see
    // gProcessStateMutex declaration for the rationale.
    //
    // Bounded 250 ms timeout (instead of portMAX_DELAY): if the holder
    // is genuinely wedged, the caller must be able to bail and return
    // — otherwise SCPI active pumps would hang and the device could
    // never reboot.  250 ms must exceed the worst-case in-mutex delay,
    // which is nm_reset()'s ~120 ms during DEINIT (CHIP_EN/RESET_N
    // pulse with vTaskDelays).  Normal body completes in <10 ms, so
    // 250 ms gives generous headroom for healthy operation while
    // failing fast on actual stalls.  Skipped iterations recover
    // naturally on the next invocation.
    if (gProcessStateMutex != NULL) {
        if (xSemaphoreTakeRecursive(gProcessStateMutex,
                                    pdMS_TO_TICKS(250)) != pdTRUE) {
            LOG_E("WiFi ProcessState: mutex timeout - skipping iteration");
            return;
        }
    }

    // Deferred-INIT after wifi_manager_HardReset(): once the 2 s settle
    // window has elapsed, re-enable WiFi and queue INIT.  See HardReset
    // for why we can't just vTaskDelay(2000) — the calling task may be
    // app_WifiTask itself (TCP SCPI dispatch path post-#353), and that
    // task is what drains gEventQH.
    //
    // Double-checked under a critical section: a concurrent Deinit could
    // clear gWifiReinitDeadlineTick between the outer check and the
    // isEnabled write, leaving us with isEnabled=1 even though the user
    // called Deinit.  Re-check while holding the lock so only one of
    // (Deinit, deferred-INIT) wins atomically.  SendEvent runs outside
    // the critical section because it can take a queue mutex.
    bool doInit = false;
    if (gWifiReinitDeadlineTick != 0 &&
        (int32_t)(xTaskGetTickCount() - gWifiReinitDeadlineTick) >= 0) {
        taskENTER_CRITICAL();
        if (gWifiReinitDeadlineTick != 0 &&
            (int32_t)(xTaskGetTickCount() - gWifiReinitDeadlineTick) >= 0) {
            gWifiReinitDeadlineTick = 0;
            // #1602 (fw#1605 re-gate): a WiFi firmware update owns the chip
            // once it is requested. A reset's DEINIT can carry MainState's
            // ENTRY into the bridge before the update's APPLY, and an INIT
            // queued now would run against the chip in download mode (or,
            // before the bridge, fail and reset again). The update's APPLY or
            // its reboot brings WiFi back, so the deferred INIT stands down.
            if (GetEventFlagStatus(gStateMachineContext.eventFlags,
                    WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED) ||
                GetEventFlagStatus(gStateMachineContext.eventFlags,
                    WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY)) {
                /* stand down: nothing to queue */
            } else if (gStateMachineContext.pWifiSettings != NULL) {
                gStateMachineContext.pWifiSettings->isEnabled = 1;
                doInit = true;
            }
        }
        taskEXIT_CRITICAL();
    }
    if (doInit) {
        SendEvent(WIFI_MANAGER_EVENT_INIT);
    }

    // APPLY gate safety release (#425): drop gApplyInProgress if the state
    // machine hasn't reached steady state within the timeout.  Without this,
    // a stuck transition (e.g. unreachable AP) would lock out further SCPI
    // APPLYs permanently.  The arm path bumps the computed deadline from 0
    // to 1, so deadline is never 0 while armed — no separate sentinel check
    // needed (and dropping it lets us recover even if a race somehow leaves
    // flag=true with deadline=0).
    //
    // Critical section: between the condition check and the clear, a
    // preempting Deinit→APPLY sequence (USB SCPI pri 7 vs WifiTask pri 2)
    // could clear the gate then re-arm with a fresh deadline.  Without the
    // critical section, we would then stomp that new state and trigger a
    // spurious safety release.  Reverse store order is preserved inside.
    bool armed_release = false;
    taskENTER_CRITICAL();
    if (gApplyInProgress &&
        (int32_t)(xTaskGetTickCount() - gApplyInProgressDeadlineTick) >= 0) {
        gApplyInProgressDeadlineTick = 0;
        gApplyInProgress = false;
        armed_release = true;
    }
    taskEXIT_CRITICAL();
    if (armed_release) {
        // LOG_E does its own queue work — keep it outside the critical section.
        LOG_E("APPLY gate safety release after %u ms", (unsigned)WIFI_APPLY_GATE_TIMEOUT_MS);
    }

    // #382 sub-bug 1 — repair STA_CONNECTED flag if it drifted from chip
    // reality.  Runs at most every WIFI_STA_RECONCILE_PERIOD_TICKS.
    MaybeReconcileStaConnected();
    MaybeResetWincForRxDone();
    MaybeResetWincForZeroGrants();  // #1592

    wifi_tcp_server_TransmitBufferedData();

    // #377 iperf2 now runs in its own dedicated task with adaptive 2 ms
    // (active) / 50 ms (idle) cadence — see Iperf2_StartTask() in iperf2.c.
    // Removed from this task's loop so streaming + SCPI dispatch keep their
    // 5 ms cadence undisturbed.

    // #353 Option 2: drain any deferred TCP rx data on this task's stack.
    // SOCKET_MSG_RECV (WDRV_WINC_Tasks context) stored length + set the flag
    // but did NOT call ProcessReceivedBuff or re-arm recv — so all of that
    // runs here, on WifiTask's stack, with ~4 KB of headroom for the
    // microrl + libscpi + handler chain.
    //
    // Skipped on the SCPI active-pump path (drainTcpRx=false) so we
    // don't re-enter SCPI_Input() on the same scpiContext when the
    // outer command itself arrived over TCP.  TCP rx remains queued
    // (gTcpRxPending stays set) and gets drained by the normal
    // WifiTask loop after the SCPI handler returns.
    //
    // Always clear the flag under the socket-valid guard, so a RECV that
    // arrived just before the client disconnected doesn't leave stale data
    // queued for the next client.
    // #1279: deferred (gTcpRxPending stays set, recv not re-armed) while an idle
    // SD-buffer restore on the USB task holds the SCPI command gate.
    if (drainTcpRx && gTcpRxPending && ScpiCmdGate_TryEnter(SCPI_CMD_GATE_TCP)) {
        gTcpRxPending = false;
        if (gStateMachineContext.pTcpServerContext != NULL &&
            gStateMachineContext.pTcpServerContext->client.clientSocket >= 0) {
            // Re-arms recv itself, before executing the chunk (#1073).
            wifi_tcp_server_ProcessReceivedBuff();
        }
        ScpiCmdGate_Exit(SCPI_CMD_GATE_TCP);
    }

    if (xQueueReceive(gEventQH, &event, 1) == pdPASS) {
        ret = gStateMachineContext.active(&gStateMachineContext, event);
        if (ret == WIFI_MANAGER_STATE_MACHINE_RETURN_STATUS_TRAN) {
            gStateMachineContext.active(&gStateMachineContext, WIFI_MANAGER_EVENT_EXIT);
            if (gStateMachineContext.nextState != NULL) {
                gStateMachineContext.active = gStateMachineContext.nextState;
                gStateMachineContext.active(&gStateMachineContext, WIFI_MANAGER_EVENT_ENTRY);
            } else {
                LOG_E("%s : %d : State Change Requested, but NextSate is NULL", __func__, __LINE__);
            }
        }
    }

    // #29: re-evaluate the dynamic WiFi power-save mode once per normal
    // WifiTask iteration.  Skipped on the nested SCPI active-pump path
    // (drainTcpRx == false) so we don't issue an extra HIF transaction in
    // the middle of a command dispatch — the outer loop applies it.
    if (drainTcpRx) {
        ApplyPowerSavePolicy(&gStateMachineContext);
        wifi_manager_ServiceConsoleIdleTimeout();  // #663: connect-and-never-send guard
        mdns_responder_ServiceHealth();            // #58: re-open a deaf mDNS socket
    }

    if (gProcessStateMutex != NULL) {
        xSemaphoreGiveRecursive(gProcessStateMutex);
    }
}

void wifi_manager_ProcessState() {
    wifi_manager_ProcessStateImpl(true);
}

void wifi_manager_ProcessStateNoTcpRx(void) {
    wifi_manager_ProcessStateImpl(false);
}

wifi_tcp_server_context_t* wifi_manager_GetTcpServerContext() {
    return gStateMachineContext.pTcpServerContext;
}

// #1324: count of M2M_WIFI_RESP_IP_CONFLICT events.  Two writers: the WINC
// event callback (WINC driver task, via m2m_wifi_handle_events) increments it,
// and SYST:STR:STATS:CLEar (USB or WiFi SCPI task, both higher priority) zeroes
// it.  ++ is a read-modify-write, so it runs in a critical section; otherwise a
// clear landing between its load and store is undone.  The 32-bit read and the
// clear's plain store are each atomic on PIC32MZ.
static volatile uint32_t gWifiIpConflicts = 0;

void wifi_manager_NoteIpConflict(void) {
    taskENTER_CRITICAL();
    gWifiIpConflicts++;
    taskEXIT_CRITICAL();
    LOG_E("WiFi: IP address conflict reported by WINC\r\n");
}

uint32_t wifi_manager_GetIpConflicts(void) {
    return gWifiIpConflicts;
}

void wifi_manager_ClearIpConflicts(void) {
    gWifiIpConflicts = 0;
}

void wifi_manager_GetStaLinkStats(wifi_manager_sta_link_stats_t *out) {
    if (out == NULL) {
        return;
    }
    taskENTER_CRITICAL();
    out->disconnects = gStaLink.disconnects;
    out->reconnectAttempts = gStaLink.reconnectAttempts;
    out->reconnects = gStaLink.reconnects;
    out->lastReconnectMs = gStaLink.lastReconnectMs;
    taskEXIT_CRITICAL();
}

void wifi_manager_ClearStaLinkStats(void) {
    taskENTER_CRITICAL();
    // An open episode is re-counted, not dropped (see sta_link_state_t).
    gStaLink.disconnects = gStaLink.episodeOpen ? 1u : 0u;
    gStaLink.reconnectAttempts = gStaLink.episodeOpen ? gStaLink.episodeAttempts : 0u;
    gStaLink.reconnects = 0;
    gStaLink.lastReconnectMs = 0;
    taskEXIT_CRITICAL();
}

uint32_t wifi_manager_GetListenSocketUptimeSec(void) {
    // #475 step 3: report seconds the TCP listen socket has been
    // continuously open.  Returns 0 when not open.  The prerequisite
    // observable for an eventual periodic-recycle watchdog (next iter).
    TickType_t openTick = gListenSocketOpenTick;
    if (openTick == 0) return 0;
    TickType_t elapsed = xTaskGetTickCount() - openTick;
    return (uint32_t)(elapsed / configTICK_RATE_HZ);
}

void wifi_manager_RequestWifiFirmwareUpdate(void) {
    // fw#1605 re-gate 2: the request also cancels a reset's deferred INIT and
    // ends a failed-init episode, in one critical section with the flag, so
    // the update's APPLY takes the rescue path with no reset racing it. The
    // escalation tests the flag in its own critical section.
    taskENTER_CRITICAL();
    SetEventFlag(&gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED);
    gWifiReinitDeadlineTick = 0;
    WincInitFaultEpisodeEndLocked();
    taskEXIT_CRITICAL();
}

bool wifi_manager_IsWifiFirmwareUpdateActive(void) {
    // REQUESTED counts too (#WINC-recovery): the SD task uses this to hand
    // over the shared SPI bus. Waiting for READY was too late — the FW-update
    // entry (fresh version read + download-mode chip reset) had already run,
    // colliding with SD attach-detect polling that holds the DRV_SPI
    // exclusive lock across iterations. Suspending SD as soon as the update
    // is requested (SYST:COMM:LAN:FWUpdate, before APPLY) means the bridge
    // comes up on a quiet bus. If the user never issues APPLY, SD stays
    // suspended until the next reinit clears the flag — acceptable for an
    // explicit maintenance mode.
    return GetEventFlagStatus(gStateMachineContext.eventFlags,
                              WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_READY) ||
           GetEventFlagStatus(gStateMachineContext.eventFlags,
                              WIFI_MANAGER_STATE_FLAG_WIFI_FW_UPDATE_REQUESTED);
}

bool wifi_manager_GetRSSI(uint8_t *pRssi, uint32_t timeoutMs) {
    // Check if we're connected as STA
    if (!GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED) ||
        gStateMachineContext.assocHandle == WDRV_WINC_ASSOC_HANDLE_INVALID) {
        // Not connected, return 0
        if (pRssi != NULL) {
            *pRssi = 0;
        }
        return false;
    }
    
    // Reset flags with critical section to prevent race conditions
    taskENTER_CRITICAL();
    gRssiUpdatePending = true;
    gRssiUpdateComplete = false;
    taskEXIT_CRITICAL();
    
    // Request RSSI from WiFi module
    int8_t rssi;
    WDRV_WINC_STATUS status = WDRV_WINC_AssocRSSIGet(gStateMachineContext.assocHandle, &rssi, RssiEventCallback);
    
    if (status == WDRV_WINC_STATUS_OK) {
        // RSSI was cached, callback was already called
        taskENTER_CRITICAL();
        if (pRssi != NULL) {
            *pRssi = gLastRssiPercentage;
        }
        gRssiUpdatePending = false;
        gRssiUpdateComplete = false;  // Clear for next call
        taskEXIT_CRITICAL();
        return true;
    } else if (status == WDRV_WINC_STATUS_RETRY_REQUEST) {
        // Need to wait for callback
        uint32_t startTime = SYS_TIME_CounterGet();
        uint32_t elapsed = 0;
        
        // Wait for callback or timeout
        bool updateComplete = false;
        while (!updateComplete && elapsed < timeoutMs) {
            vTaskDelay(pdMS_TO_TICKS(10)); // Check every 10ms
            
            taskENTER_CRITICAL();
            updateComplete = gRssiUpdateComplete;
            taskEXIT_CRITICAL();
            
            elapsed = SYS_TIME_CountToMS(SYS_TIME_CounterGet() - startTime);
        }
        
        taskENTER_CRITICAL();
        if (updateComplete) {
            if (pRssi != NULL) {
                *pRssi = gLastRssiPercentage;
            }
            // Clear flags for next call
            gRssiUpdatePending = false;
            gRssiUpdateComplete = false;
            taskEXIT_CRITICAL();
            return true;
        } else {
            // Timeout - return last known value if available
            gRssiUpdatePending = false;
            gRssiUpdateComplete = false;
            if (pRssi != NULL && gStateMachineContext.pWifiSettings != NULL) {
                *pRssi = gStateMachineContext.pWifiSettings->rssi_percent;
            }
            taskEXIT_CRITICAL();
            LOG_I("WiFi GetRSSI: timeout");
            return false;
        }
    } else {
        // Error getting RSSI
        taskENTER_CRITICAL();
        gRssiUpdatePending = false;
        gRssiUpdateComplete = false;  // Clear for next call
        if (pRssi != NULL && gStateMachineContext.pWifiSettings != NULL) {
            *pRssi = gStateMachineContext.pWifiSettings->rssi_percent; // Return last known value
        }
        taskEXIT_CRITICAL();
        LOG_E("WiFi GetRSSI: WINC driver error");
        return false;
    }
}

bool wifi_manager_GetBSSID(uint8_t *pBssid) {
    if (pBssid == NULL) {
        return false;
    }
    // Only meaningful while associated as STA.
    if (!GetEventFlagStatus(gStateMachineContext.eventFlags, WIFI_MANAGER_STATE_FLAG_STA_STARTED) ||
        gStateMachineContext.assocHandle == WDRV_WINC_ASSOC_HANDLE_INVALID) {
        return false;
    }

    // Pure cache read: no WINC driver call and no semaphore — just a brief
    // critical section for a coherent snapshot against BssidEventCallback's write.
    // gLastBssid is primed by the STA_CONNECTED prefetch (the sole
    // WDRV_WINC_AssocPeerAddressGet caller, serialized in the ProcessState task
    // context) and cleared on disconnect, so this query never re-enters the WINC
    // HIF and never blocks on a lock — safe to call on app_WifiTask via TCP-SCPI.
    // If the prefetch hasn't published a value yet, return false and let the client
    // retry.
    bool result;
    taskENTER_CRITICAL();
    result = gBssidUpdateComplete;
    if (result) {
        memcpy(pBssid, (const void *) gLastBssid, WDRV_WINC_MAC_ADDR_LEN);
    }
    taskEXIT_CRITICAL();
    return result;
}