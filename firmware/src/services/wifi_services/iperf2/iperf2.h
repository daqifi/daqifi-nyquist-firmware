#ifndef IPERF2_H
#define IPERF2_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "socket.h"

#ifdef __cplusplus
extern "C" {
#endif

// iperf2 wire protocol — see avrxml/asf WINC1500 iperf_server_example
// (module mode) and the original iperf source.  These structs are the
// on-the-wire format and are NOT subject to local style rules.

#define IPERF2_HEADER_VERSION1   0x80000000U

// UDP datagram header — first 12 bytes of every UDP iperf2 packet.
// Negative `id` marks the last packet (end-of-test signal).
typedef struct {
    int32_t  id;
    uint32_t tv_sec;
    uint32_t tv_usec;
} Iperf2_PktInfo;

// server → client at end of test (sent over the same connection)
typedef struct {
    uint32_t flags;
    uint32_t total_len1;
    uint32_t total_len2;
    uint32_t stop_sec;
    uint32_t stop_usec;
    uint32_t error_cnt;
    uint32_t outorder_cnt;
    uint32_t datagrams;
    uint32_t jitter1;
    uint32_t jitter2;
} Iperf2_ServerHdr;

// client → server at start of test (sent as first 24 bytes)
typedef struct {
    uint32_t flags;
    uint32_t numThreads;
    uint32_t mPort;
    uint32_t bufferlen;
    uint32_t mWinBand;
    uint32_t mAmount;
} Iperf2_ClientHdr;

typedef enum {
    IPERF2_MODE_IDLE = 0,
    IPERF2_MODE_TCP_SERVER,
    IPERF2_MODE_TCP_CLIENT,
    IPERF2_MODE_UDP_SERVER,
    IPERF2_MODE_UDP_CLIENT,
    IPERF2_MODE_TX_BLAST       // listen+accept, blast TX for duration (#399 workaround)
} Iperf2_Mode;

typedef struct {
    Iperf2_Mode mode;
    uint64_t bytes_transferred;
    uint32_t duration_ms;
    uint32_t kbps;          // computed at end of test
    // UDP-specific (zero for TCP modes):
    uint32_t udp_total_pkt;
    uint32_t udp_lost_pkt;
    uint32_t udp_outoforder;
    bool     active;
    bool     completed;
} Iperf2_Stats;

// Diagnostic snapshot for #399 investigation — visibility into WINC HIF
// state across iperf2 sessions.  Populated by Iperf2_GetDiag().
typedef struct {
    Iperf2_Mode  mode;             // current mode
    int16_t      data_sock;        // current/last data socket descriptor
    int16_t      listen_sock;      // current/last listen socket descriptor
    uint8_t      pending_tx;       // m2m_send calls not yet ACKed
    bool         abort_pending;    // deferred-abort flag
    uint64_t     bytes_confirmed;  // current/last session
    int16_t      last_send_rc;     // most recent send() return value
    uint8_t      send_err_count;   // sticky count of negative send rcs since last reset
    uint8_t      winc_state;       // m2m_wifi_get_state()
    uint8_t      free_tcp_sockets; // probed: socket()/shutdown() loop, max 7
    uint8_t      free_udp_sockets; // probed: socket()/shutdown() loop, max 4
} Iperf2_Diag;

// Default iperf2 port (matches `iperf -s` default)
#define IPERF2_DEFAULT_PORT  5001

/**
 * Initialize the iperf2 module.  Call once at boot after wifi_manager init.
 * Does not open any sockets.
 */
void Iperf2_Initialize(void);

/**
 * Start an iperf2 TCP server on `port`.  Returns true if the listening
 * socket was opened.  Refuses if streaming is active.
 */
bool Iperf2_StartTcpServer(uint16_t port);

/**
 * Start an iperf2 UDP server on `port`.  Counts received bytes/datagrams,
 * tracks sequence/loss, detects end-of-test via negative ID.
 */
bool Iperf2_StartUdpServer(uint16_t port);

/**
 * Start an iperf2 TCP client connecting to `remote_ip:remote_port`,
 * sending for `duration_sec` seconds.  Returns true if connect issued.
 */
bool Iperf2_StartTcpClient(const char* remote_ip, uint16_t remote_port,
                           uint32_t duration_sec);

/**
 * Start an iperf2 UDP client sending to `remote_ip:remote_port` for
 * `duration_sec` seconds.  Sends 1470-byte datagrams (matches
 * IPERF2_UDP_BUF_SIZE) with monotonic sequence IDs.  Final 10
 * packets carry negated ID for end-of-test.
 */
bool Iperf2_StartUdpClient(const char* remote_ip, uint16_t remote_port,
                           uint32_t duration_sec);

/**
 * TX-blast mode (#399 workaround for repeated throughput testing).
 * Listen+accept on `port`, on first connection blast 1400-byte chunks
 * for `duration_sec` then close.  Uses listen+accept (not connect)
 * so it avoids WINC's outbound-TCP state bug — back-to-back sessions
 * stay clean without HRESet between.  PC connects with any TCP client
 * (e.g. `iperf -c <ip> -p <port>` or `nc <ip> <port> > /dev/null`)
 * and measures bytes received as the device's TX throughput.
 */
bool Iperf2_StartTxBlast(uint16_t port, uint32_t duration_sec);

/**
 * Cancel the in-flight iperf2 session (closes sockets, finalizes stats).
 */
void Iperf2_Stop(void);

/**
 * #29: true while any iperf2 session is in flight (mode != IDLE).
 * Consumed by the WiFi power-save policy: iperf2 rides raw WINC sockets
 * (not wifi_tcp_server), so without this predicate the WINC would stay in
 * 802.11 power-save during a measurement and silently corrupt it.
 */
bool Iperf2_IsActive(void);

/**
 * #1506: Iperf2_IsActive(), or a session end still between publishing IDLE
 * and arming its auto-reset. The session-start guard uses this, so that a run
 * ending on its own cannot let a stream start just before its WiFi reset.
 */
bool Iperf2_IsBusy(void);

/**
 * Snapshot the current stats — safe to call at any time.  Stats reflect
 * the most recent completed test until a new one starts.
 */
void Iperf2_GetStats(Iperf2_Stats* out);

/**
 * Override IPERF2_MAX_PENDING_TX at runtime (1-4, or 0 for compile-time
 * default).  Lower values throttle TX rate as a workaround for #399 — N=3
 * yields ~75% of peak, N=2 ~50%.  Takes effect on the next iperf2 run.
 */
void Iperf2_SetMaxPending(uint8_t n);
uint8_t Iperf2_GetMaxPending(void);

/**
 * Auto-HRESet on iperf2 session end (#399 workaround).  When true,
 * Iperf2 fires wifi_manager_HardReset() after FinalizeStats/CloseAll/
 * ResetContext.  Costs ~12 s WiFi reassoc per session but ensures every
 * subsequent iperf2 starts from clean WINC state (no multi-session
 * degradation).  Default true for iperf2 since it's a debug tool.
 */
void Iperf2_SetAutoReset(bool enable);
bool Iperf2_GetAutoReset(void);

/**
 * Diagnostic snapshot for #399 investigation.  Probes WINC's free socket
 * slots (opens up to TCP_SOCK_MAX/UDP_SOCK_MAX, counts successes, closes
 * them) — refuses if iperf2 is currently running (would steal the running
 * session's resources).  Otherwise reads internal context state into out.
 */
void Iperf2_GetDiag(Iperf2_Diag* out);

/**
 * Hook into wifi_manager's SocketEventCallback dispatcher.  Returns true
 * if the socket belongs to iperf2 and was handled here.  Wifi_manager
 * calls this as the first step in its dispatch.
 */
bool Iperf2_HandleSocketEvent(SOCKET sock, uint8_t msg_type, void* pMessage);

/**
 * Driver-task hook: must be called periodically when iperf2 is in *_CLIENT
 * mode.  Drives the TX deadline + send loop.  No-op in IDLE / *_SERVER
 * modes (servers are purely callback-driven).
 *
 * Called from the dedicated Iperf2 task at adaptive cadence (2 ms when
 * active, 50 ms idle).
 */
void Iperf2_Tasks(void);

/**
 * Create the dedicated iperf2 FreeRTOS task.  Call once at boot, after
 * Iperf2_Initialize().  Task self-paces: 2 ms tick during active client
 * mode, 50 ms tick when idle/server (cheap).
 *
 * Task priority is 5 (above WifiTask 2, SD 5; below encoder 6, USB SCPI 7).
 */
void Iperf2_StartTask(void);

#ifdef __cplusplus
}
#endif

#endif  // IPERF2_H
