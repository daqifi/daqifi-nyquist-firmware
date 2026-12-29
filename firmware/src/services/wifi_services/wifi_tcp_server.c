#define LOG_LVL LOG_LEVEL_WIFI
#define LOG_MODULE LOG_MODULE_WIFI
#include "wifi_tcp_server.h"
#include "services/SCPI/SCPIInterface.h"
#include "Util/Logger.h"
#include "Util/StreamingBufferPool.h"
#include "services/streaming.h"  // #1353: Streaming_BeginWifiErrorEcho
#include "socket.h"

// #1428: defined in the vendored WINC socket.c (its RECV discard branch).
extern volatile uint32_t gu32DaqifiRecvSessionDiscards;
extern uint8_t socketDaqifiRecvPendingAtAccept(SOCKET sock);   // #1418, socket.c
extern void socketDaqifiForget(SOCKET sock);                   // #1407, socket.c
extern uint16_t socketDaqifiSessionId(SOCKET sock);             // #1492, socket.c
extern int16_t socketDaqifiSendOnSession(SOCKET sock, void *pvSendBuffer, uint16_t u16SendLength,
                                         uint16_t flags, uint16_t u16Expected);   // #1492, socket.c

#ifndef min
#define min(x,y) x <= y ? x : y
#endif // min

#ifndef max
#define max(x,y) x >= y ? x : y
#endif // min

#define UNUSED(x) (void)(x)
//! Timeout for waiting when WiFi device is full and returning EWOULDBLOCK error
#define TCPSERVER_EWOULDBLOCK_ERROR_TIMEOUT         1
wifi_tcp_server_context_t *gpServerData;
//// Function Prototypes

/**
 * @brief Initializes the Wi-Fi TCP server.
 *
 * This function sets up the server context, initializes the console,
 * SCPI context, and circular buffer for data transmission.
 * It should be called once before using other server functions.
 *
 * @param pServerData Pointer to the Wi-Fi TCP server context data structure.
 */
void wifi_tcp_server_Initialize(wifi_tcp_server_context_t *pServerData);

/**
 * @brief Transmits any buffered data over the TCP connection.
 *
 * If there is data available in the write circular buffer,
 * this function will process and send it over the TCP connection.
 *
 * @return True if the function executes successfully.
 */
bool wifi_tcp_server_TransmitBufferedData(void);

/**
 * @brief Retrieves the amount of free space in the write buffer.
 *
 * This function returns the number of bytes available in the write circular buffer,
 * which can be used to determine how much data can be written without blocking.
 *
 * @return The number of bytes available in the write buffer.
 *         Returns 0 if the client socket is not connected.
 */
size_t wifi_tcp_server_GetWriteBuffFreeSize(void);

/**
 * @brief Writes data to the server's write buffer.
 *
 * This function attempts to write the specified data to the server's write circular buffer.
 * If the buffer does not have enough free space, the function will block until space becomes available.
 *
 * @param data Pointer to the data to write.
 * @param len Length of the data to write.
 *
 * @return The number of bytes actually written to the buffer.
 *         Returns 0 if the client socket is not connected or if an error occurs.
 */
size_t wifi_tcp_server_WriteBuffer(const char* data, size_t len);

/**
 * @brief Closes the server and client sockets and resets the server state.
 *
 * This function shuts down the server and client sockets, resets the server context,
 * and clears any pending data in the buffers.
 */
void wifi_tcp_server_CloseSocket(void);

/**
 * @brief Opens the server socket on the specified port.
 *
 * This function creates a TCP server socket and binds it to the specified port,
 * allowing it to accept incoming client connections.
 *
 * @param port The port number on which to open the server socket.
 */
void wifi_tcp_server_OpenSocket(uint16_t port);

/**
 * @brief Processes received data from the client.
 *
 * This function processes the data received in the client's read buffer,
 * passing each character to the console input handler.
 *
 * @return True if the data is processed successfully.
 */
bool wifi_tcp_server_ProcessReceivedBuff(void);

/**
 * @brief Closes the client socket and resets the client state.
 *
 * This function shuts down the client socket, resets client-related data,
 * and clears any pending data in the client's buffers.
 */
void wifi_tcp_server_CloseClientSocket(void);
static bool TcpServerFlush(void) {
    int16_t sockRet;
    bool funRet = false;
    if (gpServerData->client.clientSocket < 0) {
        LOG_D("TCP flush: no client connected");
        return false;
    }
    if (gpServerData->client.writeBufferLength >WIFI_WBUFFER_SIZE) {
        gpServerData->client.writeBufferLength = WIFI_WBUFFER_SIZE;
    } else if (gpServerData->client.writeBufferLength == 0) {
        return true;
    }

    // #956: THE authoritative WIFI_TCP_MAX_IN_FLIGHT check.  It used to live
    // only in our two callers (wifi_tcp_server_WriteBuffer and
    // wifi_tcp_server_TransmitBufferedData), as plain unlocked reads taken
    // before either of them acquired wMutex — so two producers could both
    // observe tcpInFlight == 3, both proceed, and both push, lapping
    // inflightHead past inflightTail and mis-pairing every later completion.
    // Those pre-checks remain, but purely as a fast path; correctness is
    // decided here and nowhere else.
    //
    // Ordering — variant (a) of the two candidates: check BEFORE send(), not in
    // the critical section that already wraps the post-send push.  Re-validating
    // after send() would be unsound, because a send() already on the wire cannot
    // be undone: discovering the cap was blown at that point leaves no correct
    // action (dropping the push under-counts tcpInFlight and loses the size
    // forever; pushing anyway is the very overflow being guarded).  Refusing
    // before the send costs nothing — the bytes are still in wCirbuf and the
    // next drain retries them, exactly as SOCK_ERR_BUFFER_FULL already does.
    //
    // Why a snapshot taken here and used by the push a few lines below is not
    // itself a TOCTOU:
    //   * Producers are already mutually exclusive.  TcpServerFlush has exactly
    //     one live caller — CircularBufferToTcpWrite, the wCirbuf process
    //     callback — and that only runs from inside
    //     wifi_tcp_server_TransmitBufferedData's wMutex region.  So no second
    //     task can push between this check and the push.
    //   * The only other writer of tcpInFlight is the SOCKET_MSG_SEND consumer,
    //     which exclusively DECREMENTS.  It can therefore only free capacity we
    //     already decided we had — never consume it.  A refusal that races a
    //     completion is merely conservative and is retried.
    // Task context only (streaming_Task pri 6, app_WifiTask pri 2,
    // lWDRV_WINC_Tasks pri 1 — no ISR reaches here), so taskENTER_CRITICAL and
    // not the _FROM_ISR variant is correct.
    {
        bool ringFull;
        taskENTER_CRITICAL();
        ringFull = (gpServerData->client.tcpInFlight >= WIFI_TCP_MAX_IN_FLIGHT);
        if (ringFull) {
            gpServerData->client.wifiTcpInflightOverflow++;
        }
        taskEXIT_CRITICAL();
        if (ringFull) {
            // Back-pressure, not an error: leave writeBufferLength intact so the
            // retry re-sends the same bytes, and report failure so
            // CircularBuf_ProcessBytes consumes nothing.
            //
            // NOTE this is a real behaviour change, not only an accounting one.
            // Pre-fix, the racing 5th send still WENT OUT — only the ring slot
            // it overwrote was corrupted — so the old cap leaked transient
            // bursts above WIFI_TCP_MAX_IN_FLIGHT.  It is now actually enforced.
            // The WiFi transport ceilings were fitted against the leaky cap, so
            // re-validate them at-cap on hardware before trusting them.
            return false;
        }
    }

    // Non-blocking send: try once, return immediately if WINC buffer is full
    // This prevents the streaming task from blocking for multiple milliseconds
    // during high-rate streaming when WiFi bandwidth is saturated
    // #1492: these bytes may go only to the connection they were queued for.
    // The WINC can give its number to a new client at any point, including
    // while this task holds wMutex. From the driver's session store on, the
    // ORDER closes every interleaving, whatever the task priorities: an adoption
    // that finds wMutex held sets pendingBufferReset, then publishes the new
    // session. So a new session copied here comes with the flag set, and an old
    // one is refused. Sends made before that store: see WriteStream's header.
    const uint16_t session = gpServerData->client.sessionId;
    if (gpServerData->client.pendingBufferReset) {
        return false;   // the next wMutex holder discards the old client's bytes
    }
    sockRet = socketDaqifiSendOnSession(gpServerData->client.clientSocket,
                                        (char*) gpServerData->client.writeBuffer,
                                        gpServerData->client.writeBufferLength, 0, session);

    if (sockRet == SOCK_ERR_CONN_ABORTED) {
        static uint32_t refusedCount = 0;
        if ((refusedCount++ % 100) == 0) {
            LOG_E("TcpServerFlush: send refused, the client was replaced (#1492, count=%u)",
                  (unsigned)refusedCount);
        }
        funRet = false;
    } else if (sockRet == SOCK_ERR_NO_ERROR) {
        // Update stats, ring slot, and inflight counter atomically so
        // the SOCKET_MSG_SEND callback reads consistent values if it
        // fires immediately on the WiFi task as soon as we exit.
        taskENTER_CRITICAL();
        gpServerData->client.inflightSizes[gpServerData->client.inflightHead] =
            gpServerData->client.writeBufferLength;
        gpServerData->client.inflightHead =
            (gpServerData->client.inflightHead + 1) % WIFI_TCP_MAX_IN_FLIGHT;
        gpServerData->client.wifiTcpBytesSent += gpServerData->client.writeBufferLength;
        gpServerData->client.tcpInFlight++;
        gpServerData->client.sendsHanded++;   // #1492
        taskEXIT_CRITICAL();
        gpServerData->client.writeBufferLength = 0;
        gpServerData->client.lastActivityTick = xTaskGetTickCount(); // #663: TX keeps a streaming client non-idle
        funRet = true;
    } else if (sockRet == SOCK_ERR_BUFFER_FULL) {
        // WINC module buffer full - return false without blocking
        // Data remains in writeBuffer and will be retried on next TransmitBufferedData call
        funRet = false;
    } else {
        // Other error - log for debugging
        static uint32_t errorCount = 0;
        if ((++errorCount % 100) == 0) {
            LOG_E("TcpServerFlush: send() returned error %d (count=%u)", sockRet, (unsigned)errorCount);
        }
        funRet = false;
    }

    return funRet;
}

/**
 * Gets the TcpClientData associated with the SCPI context
 * @param context The context to lookup
 * @return A pointer to the data, or NULL if the context is not bound to a TCP client
 */
static wifi_tcp_server_clientContext_t* SCPI_TCP_GetClient(scpi_t * context) {
    return &gpServerData->client;
}

/**
 * Callback from libscpi: Implements the write operation
 * @param context The scpi context
 * @param data The data to write
 * @param len The length of 'data'
 * @return The number of characters written
 */
bool wifi_tcp_server_ContextIsTcp(const scpi_t* context) {
    // #598: identify the TCP SCPI context by its user_context (set in
    // CreateSCPIContext below to the TCP client context). USB's context
    // carries &gRunTimeUsbSttings instead.
    return (gpServerData != NULL) &&
           (context != NULL) &&
           (context->user_context == (void*)&gpServerData->client);
}

bool wifi_tcp_server_ConnIsCurrent(uint32_t generation) {
    // #599: the originating connection still owns the single TCP slot only if
    // a client is currently connected (clientSocket >= 0) AND its generation
    // is unchanged.  A disconnect (clientSocket -> -1) or a different client
    // taking the slot (generation bumped in SOCKET_MSG_ACCEPT) both fail this.
    //
    // #1073: a two-sided publication protocol, and the ORDER is the guarantee.
    //   writer (wifi_tcp_server_PublishAccepted): generation++, THEN socket.
    //   reader (here):                            socket,     THEN generation.
    // Every close stores -1 and the only non-negative store is that publish,
    // made only while the slot is empty (the accept handler refuses a second
    // client without touching either field), so between a close and the next
    // accept the socket reads -1.  A reader that sees a live socket therefore
    // either reads it before that close -- and then a generation read later
    // than an accept is already the successor's -- or reads the successor's
    // socket, published after its generation.  Either way an old generation
    // never matches on the successor's socket.  Reading the generation first
    // breaks this: old generation, preempted by close + accept, then the
    // successor's live socket.  Both fields are volatile so the compiler keeps
    // both orders, and each is a single aligned load or store, atomic on this
    // MCU (docs/MCU_REFERENCE.md, "Atomicity & Concurrency Rules"); the
    // generation's ++ is a read-modify-write, safe only because the accept
    // handler is its single writer.
    if (gpServerData == NULL) {
        return false;
    }
    if (gpServerData->client.clientSocket < 0) {
        return false;
    }
    return gpServerData->client.connGeneration == generation;
}

/* #1418: armed by an adoption whose predecessor had no receive outstanding at
 * the WiFi module (E, 2026-12-13: every adopted client's first receive then
 * returned SOCK_ERR_CONN_ABORTED, under its own session, ~36 ms after the
 * accept, with no data). Nothing in that reply tells the old connection's
 * reset from the new one's -- it answers the new client's own receive -- so
 * the rule is bounded instead: one such reply, before any data, is skipped
 * and the receive re-armed; any other reply, and any later error, is handled
 * as before. Set by AdmitAccepted; cleared by the first data, by the skip,
 * and by any other error. WINC task only (SocketEventCallback), so the flag
 * needs no critical section; the skip COUNTER does (STATS:CLEar). */
static volatile bool gLatchedAbortExpected = false;

bool wifi_tcp_server_TakeAdoptedLatchedAbort(SOCKET sock, int16_t status) {
    bool take;
    taskENTER_CRITICAL();
    take = gLatchedAbortExpected && (status == SOCK_ERR_CONN_ABORTED) &&
           (sock == gpServerData->client.clientSocket);
    gLatchedAbortExpected = false;   // one chance only, taken or not
    if (take) {
        gpServerData->adoptLatchedAbortSkips++;   // STATS:CLEar zeroes it from SCPI
    }
    taskEXIT_CRITICAL();
    return take;
}

void wifi_tcp_server_NoteRecvData(void) {
    gLatchedAbortExpected = false;   // aligned store: atomic
}

/* #1790: an adopted connection whose FIRST receive reply is data while the
 * #1418 skip is still armed. With no receive outstanding at the accept, the
 * module reports what it still holds for the old connection first: its end
 * (-12) in the everyday case, which the #1418 skip takes, or -- when the old
 * client stopped reading and its commands stayed queued at the module -- those
 * commands. Data before the old end is therefore the old client's, and running
 * it would answer the new client with another client's replies and leave every
 * later client one connection behind. Take it: count it, and close the client
 * through the ordinary close (CloseClientSocket logs a refused close, #1734).
 * The caller discards the data, so none of it reaches the console.
 * One chance only, as the #1418 skip: any reply clears the flag.
 * Residual, the #1407 class: the close names only the number. If this client
 * ended and the number was reused before the close reaches the module, the
 * close would end that next client. Not reproduced.
 * WINC task only (SocketEventCallback), like the arming in AdmitAccepted. */
bool wifi_tcp_server_TakeAdoptedLeftoverData(SOCKET sock) {
    bool take;
    taskENTER_CRITICAL();
    take = gLatchedAbortExpected && (sock == gpServerData->client.clientSocket);
    gLatchedAbortExpected = false;
    if (take) {
        gpServerData->clientForceClosed++;   // STATS:CLEar zeroes it from SCPI
    }
    taskEXIT_CRITICAL();
    if (take) {
        LOG_I("TCP: adopted sock=%d: first receive was the old client's data; "
              "dropped, client closed (#1790)", (int) sock);
        wifi_tcp_server_CloseClientSocket();
    }
    return take;
}

void wifi_tcp_server_PublishAccepted(SOCKET sock) {
    // #676: stamp the idle clock BEFORE publishing the socket.  The watchdog
    // gates on HasActiveClient (clientSocket >= 0); a live socket must always
    // carry a fresh tick, never the previous connection's stale one.
    gpServerData->client.lastActivityTick = xTaskGetTickCount();
    // #599/#1073: the generation BEFORE the socket -- the writer half of the
    // protocol in wifi_tcp_server_ConnIsCurrent.  Publishing the socket first
    // left a window in which a writer still holding the previous connection's
    // generation saw it current on this socket and queued into its ring.
    gpServerData->client.sessionId = socketDaqifiSessionId(sock);   // #1492: TcpServerFlush
    gpServerData->client.connGeneration++;
    gpServerData->client.clientSocket = sock;
}

bool wifi_tcp_server_AdmitAccepted(SOCKET sock) {
    // #1428 r2 audit: read the held number, decide, and release an adopted
    // slot in ONE critical section. This runs on the WINC task (pri 1); the
    // idle watchdog's CloseClientSocket runs on WifiTask (pri 2), which
    // preempts it. Between a plain read and the clear, the watchdog could
    // shutdown(<number>) -- now the NEW connection's -- and the adoption
    // below would then republish that dead number with a fresh activity
    // stamp, holding the slot until the next watchdog period. With the slot
    // cleared atomically, a watchdog that runs afterwards sees no client.
    // A watchdog that runs BEFORE this accept is handled still closes the
    // reused number, and the empty-slot path publishes it -- as on main; that
    // twin is recorded beside the #1433 chip-side remainder in
    // docs/BUILD_AND_TOOLCHAIN.md.
    // Task context only, nothing blocking inside: taskENTER_CRITICAL.
    SOCKET held;
    bool adopt;
    // #1428 (a): adoption DISCARDS whatever received bytes WifiTask has not
    // yet consumed -- they may be the old client's or the new one's first
    // bytes, and nothing on our side can tell which. They are taken and
    // zeroed inside the critical section below, so the logged count is
    // exact: WifiTask's drain (ProcessReceivedBuff) reads, copies and zeroes
    // the length without blocking, and this task cannot run in the middle
    // of it, so a byte is either consumed there or counted here, never both.
    size_t discarded = 0;
    bool closeAdopted = false;   // #1790
    // #1428 r9 audit: the adoption is COUNTED inside this section too.
    // STATS:CLEar zeroes acceptAdopted from the higher-priority SCPI task, so
    // a plain ++ outside it could be preempted between its load and store and
    // undo that clear (docs/MCU_REFERENCE.md: a read-modify-write needs a
    // critical section).
    taskENTER_CRITICAL();
    held = gpServerData->client.clientSocket;
    adopt = (held >= 0 && held == sock);
    if (adopt) {
        gpServerData->client.clientSocket = -1;
        discarded = gpServerData->client.readBufferLength;
        gpServerData->client.readBufferLength = 0;
        gpServerData->acceptAdopted++;
        // #1790: a receive was outstanding at the module for the old
        // connection. The module answers it with an old event that the driver
        // drops on the session check, and the host cannot tell which event it
        // was. If it was not the old end, that end arrives later, unskipped,
        // and every later client is one connection behind (E: RC2, a pending
        // reply of the old client's data, then -12). Close the new connection
        // at the accept; the client reconnects onto an empty slot.
        closeAdopted = (socketDaqifiRecvPendingAtAccept(sock) != 0U);
        if (closeAdopted) {
            gpServerData->clientForceClosed++;   // STATS:CLEar zeroes it from SCPI
        }
    }
    taskEXIT_CRITICAL();
    if (adopt) {
        // #1410: the WINC reused the number we hold, so that connection is
        // gone at the chip. The slot is already clear, so CloseClientSocket
        // resets the buffers without calling shutdown() on the number the new
        // connection now owns.
        LOG_I("TCP: accept reused held sock=%d: old client gone, adopting; "
              "%u rx bytes discarded (#1410)",
              (int) sock, (unsigned) discarded);
        wifi_tcp_server_CloseClientSocket();
        if (closeAdopted) {
            // The slot is empty and nothing was published, so this number has
            // no state on our side: its synchronous shutdown is safe, as for
            // a refused second client below.
            LOG_I("TCP: adopted sock=%d had a receive pending at the module: "
                  "closed at the accept (#1790)", (int) sock);
            gLatchedAbortExpected = false;
            int8_t rc = shutdown(sock);
            if (rc != SOCK_ERR_NO_ERROR) {
                LOG_E("TCP: shutdown(adopted sock=%d) failed rc=%d",
                      (int) sock, (int) rc);
            }
            return false;
        }
    } else if (held >= 0) {
        // One client per port: refuse the just-accepted socket, NOT the
        // active client's. Shutting down the streaming socket from this
        // WDRV_WINC_Tasks callback while the streaming task is mid-send()
        // corrupted the WINC (#452); the just-accepted socket has no state on
        // our side, so its synchronous shutdown is safe.
        LOG_I("TCP: refusing 2nd client on listen socket (one-client policy, #452)");
        gpServerData->acceptRefused++;  // #560 Opt 0: climbing = PATH-2 zombie churn
        int8_t rc = shutdown(sock);
        if (rc != SOCK_ERR_NO_ERROR) {
            // WINC shutdown() clears local socket state even on HIF send
            // failure (winc/drv/socket/socket.c:1012), so we cannot retry --
            // the WINC side may hold the refused-client socket resource until
            // next reset.
            LOG_E("TCP: shutdown(refused 2nd client sock=%d) failed rc=%d",
                  (int) sock, (int) rc);
        }
        return false;
    }
    // #1418: an adopted connection whose predecessor had no receive at the
    // WiFi module inherits that predecessor's undelivered reset -- the module
    // reports it to the first receive on the reused number. A fresh accept
    // inherits nothing. WINC task, like every other access to the flag.
    gLatchedAbortExpected = adopt && (socketDaqifiRecvPendingAtAccept(sock) == 0U);
    wifi_tcp_server_PublishAccepted(sock);
    return true;
}

// #1073: the connection whose commands are executing (set by
// ProcessReceivedBuff before it feeds a chunk to the console).  Command output
// and console echo go only to that connection: since recv() is re-armed before
// the chunk runs, the client can be closed mid-command, and a client accepted
// while the command is still retrying a write must not receive the rest of the
// old client's reply.
static uint32_t gExecGeneration = 0;

uint32_t wifi_tcp_server_GetIssuerGeneration(void) {
    return gExecGeneration;
}

static size_t ExecWrite(const char* data, size_t len) {
    size_t n = wifi_tcp_server_WriteBufferFor(gExecGeneration, data, len);
    /* #1689 drain-on-refusal, the WiFi twin of UsbCdc_ScpiWrite's #572 pump.
     * A refused write starts no send (WriteBufferChecked returns before its
     * flush), and while a command runs the WifiTask -- whose ProcessState
     * loop is the ring's other regular sender -- is inside it. Bytes left in
     * the ring with no send in flight then wait the whole ~1 s retry budget:
     * an unsent residue of up to WIFI_WBUFFER_SIZE*3/10, or a send that
     * failed (TcpServerFlush on SOCK_ERR_BUFFER_FULL leaves its bytes queued
     * and tcpInFlight unchanged). So start one here, before the retry
     * sleeps. TransmitBufferedData() itself refuses at
     * WIFI_TCP_MAX_IN_FLIGHT -- then completions are owed and will chain the
     * next send -- and does nothing on an empty ring. The reply path only:
     * the stream (wifi_tcp_server_WriteStream) and the SD replies do not
     * come through here, and nothing about write atomicity changes. */
    if ((n == 0u) && (len > 0u)) {
        (void) wifi_tcp_server_TransmitBufferedData();
    }
    return n;
}

static size_t SCPI_TCP_Write(scpi_t * context, const char* data, size_t len) {
    // Skip the retry loop when the executing client is gone — no progress possible
    if (!wifi_tcp_server_ConnIsCurrent(gExecGeneration)) {
        return 0;
    }
    /* #1073 x #1115 merge: every write below goes through ExecWrite, the
     * issuer-generation gate, never the raw wifi_tcp_server_WriteBuffer --
     * a flushed ';' is command output like any other, and written raw it
     * would reach a client accepted while this command still runs. */
    /* #1003/#1010: flush a compound-message ';' armed by libscpi
     * (SCPI_FlushPendingDelimiter, SCPIInterface.c) ahead of this unit's
     * own output, whether that output is about to arrive via
     * SCPI_ResultXxx() or straight through this call, as several
     * registered query callbacks (SYST:LOG?, ...) do. #1115: SYSTem:
     * STORage:SD:LISt? is NOT covered here -- its payload bypasses this
     * function entirely (sd_card_manager_DataReadyCB(), app_freertos.c,
     * writes straight into wifi_tcp_server_WriteBuffer()); SCPI_
     * StorageSDListDir() (SCPIStorageSD.c) calls SCPI_FlushPendingDelimiter()
     * itself instead. */
    /* #1003/#1010 round 1, #1115 round 3: SCPI_TransportWrite() then
     * records whether the wire now ends in a line terminator, for the error
     * callback below. #1403: it also drops framing (terminator, lead, a bare
     * ';') while the WiFi stream runs and the message has no payload.
     * #1073 x #1403 merge: its writer is ExecWrite, the issuer-generation
     * gate, not the raw wifi_tcp_server_WriteBuffer -- so EVERY write the
     * funnel makes (owed ';', flushed delimiter, payload) is bound to the
     * issuing connection, and #1403 still decides framing vs payload. */
    return SCPI_TransportWrite(context, ExecWrite,
                               Streaming_BeginWifiFraming, data, len);
}

/**
 * Callback from libscpi: Implements the flush operation
 * @param context The scpi context
 * @return always SCPI_RES_OK
 */
static scpi_result_t SCPI_TCP_Flush(scpi_t * context) {

    wifi_tcp_server_clientContext_t* client = SCPI_TCP_GetClient(context);
    UNUSED(client);
    return SCPI_RES_OK;
    //    if(client==NULL){
    //        return SCPI_RES_ERR;
    //    }
    //    if (TcpServerFlush(client)) {
    //        return SCPI_RES_OK;
    //    } else {
    //        return SCPI_RES_ERR;
    //    }
}

/**
 * Callback from libscpi: Implements the error operation
 * @param context The scpi context
 * @param err The scpi error code
 * @return always 0
 */
static int SCPI_TCP_Error(scpi_t * context, int_fast16_t err) {
    char ip[100];
    if (err != 0) {
        const char *err_str = SCPI_ErrorTranslate(err);
        if (err_str == NULL) {
            err_str = "Unknown";
        }
        /* #1353: the WiFi twin of SCPI_USB_Error's rule -- while the line
         * could land inside a WiFi stream, the error stays on the queue and is
         * not echoed into the data; otherwise the write is counted in flight
         * so a START cannot arm under it. See SCPI_USB_Error. */
        /* #1003/#1010: close an earlier unit's still-open value first, in
         * BOTH branches -- see SCPI_ErrorLineLead() (SCPIInterface.h). */
        const char *lead = SCPI_ErrorLineLead(context);
        bool counted = false;
        if (!Streaming_BeginWifiErrorEcho(&counted)) {
            /* #1403: framing, see SCPI_USB_Error (UsbCdc.c). */
            if (lead[0] != '\0') {
                (void) SCPI_WriteFraming(context, lead, strlen(lead));
            }
            LOG_E_SESSION(LOG_SESSION_INBAND_ERROR_QUIET,
                          "SCPI Error %d: %.48s (not echoed: WiFi carries the stream)",
                          (int32_t) err, err_str);
            return 0;
        }
        snprintf(ip, sizeof(ip), "%s**ERROR: %d, \"%s\"\r\n", lead, (int32_t) err, err_str);
        context->interface->write(context, ip, strlen(ip));
        if (counted) {
            Streaming_ExitGatedCommand();
        }
        // Also log to our Logger so errors appear in SYST:LOG?
        LOG_E("SCPI Error %d: %s\r\n", (int32_t) err, err_str);
    }
    return 0;
}

/**
 * Callback from libscpi: Implements the control operation
 * @param context The scpi context
 * @param ctrl The control name
 * @param val The new value for the control
 * @return alwasy SCPI_RES_OK
 */
static scpi_result_t SCPI_TCP_Control(scpi_t * context, scpi_ctrl_name_t ctrl, scpi_reg_val_t val) {
    UNUSED(context);
    UNUSED(val);
    if (SCPI_CTRL_SRQ == ctrl) {
        //fprintf(stderr, "**SRQ: 0x%X (%d)\r\n", val, val);
    } else {
        //fprintf(stderr, "**CTRL %02x: 0x%X (%d)\r\n", ctrl, val, val);
    }
    return SCPI_RES_OK;
}
static scpi_interface_t scpi_interface = {
    .write = SCPI_TCP_Write,
    .error = SCPI_TCP_Error,
    .reset = NULL,
    .control = SCPI_TCP_Control,
    .flush = SCPI_TCP_Flush,
};

/* #999: this transport's own SCPI parse buffer + error queue. Must NOT be
 * shared with UsbCdc.c's -- see ScpiContextStorage in SCPIInterface.h for
 * why sharing corrupts both transports' commands and errors. */
static ScpiContextStorage gTcpScpiStorage;

/**
 * Gets the TcpClientData associated with the microrl context
 * @param context The context to lookup
 * @return A pointer to the data, or NULL if the context is not bound to a TCP client
 */
static wifi_tcp_server_clientContext_t* microrl_GetClient(microrl_t* context) {
    return &gpServerData->client;
}

/**
 * Called to echo commands to the console
 * @param context The console theat made this call
 * @param textLen The length of the text to echo
 * @param text The text to echo
 */
static void microrl_echo(microrl_t* context, size_t textLen, const char* text) {
    //TcpClientData* client = microrl_GetClient(context);
    ExecWrite(text, textLen);  // #1073: only to the client whose input is executing
}

/**
 * Called to process a completed command
 * @param context The console theat made this call
 * @param commandLen The length of the command
 * @param command The command to process
 * @return The result of processing the command, or -1 if the command is invalid;
 */
static int microrl_commandComplete(microrl_t* context, size_t commandLen, const char* command) {
    wifi_tcp_server_clientContext_t* client = microrl_GetClient(context);

    if (client == NULL) {
        SYS_DEBUG_MESSAGE(SYS_ERROR_ERROR, "Could not find client for provided console.");
        return -1;
    }

    if (command != NULL && commandLen > 0) {
        // #914: drain any deferred SD-task failure into THIS context before
        // dispatching the next command -- must run before SCPI_Input (see
        // SCPI_DrainDeferredSdError's own comment for why the ordering
        // matters).
        SCPI_DrainDeferredSdError(&client->scpiContext);
        return SCPI_Input(&client->scpiContext, command, commandLen);
    }

    SYS_DEBUG_MESSAGE(SYS_ERROR_ERROR, "NULL or zero length command.");
    return -1;
}

/**
 * fw#1265 round 4: the command line is over -- microrl has run the line's
 * execute callback and written the next prompt. TCP prints the prompt too
 * (echoOn is 0, and the prompt gate is `echoOn > -1`, microrl.c
 * terminal_print_line), so this is the same release point as USB's. Releases
 * a TAGGED SD:GET that armed as pending on this line.
 */
static void microrl_lineDone(microrl_t* context) {
    wifi_tcp_server_clientContext_t* client = microrl_GetClient(context);
    if (client != NULL) {
        SCPI_StorageSDGetLineEnd(&client->scpiContext);
    }
}

static int CircularBufferToTcpWrite(uint8_t* buf, uint32_t len) {
    // Validate context pointer to prevent null dereference
    if (gpServerData == NULL) {
        LOG_E("TCP: server context NULL");
        return -1;  // Not initialized
    }

    // Validate buffer pointer to prevent null dereference
    if (buf == NULL) {
        LOG_E("TCP: write with NULL buffer");
        return -1;
    }

    // Validate length against buffer size to prevent overflow
    if (len > sizeof(gpServerData->client.writeBuffer)) {
        LOG_E("TCP: write length %lu exceeds buffer", (unsigned long)len);
        return -1;  // Error
    }
    /* #1727: copy once per send. A refused send (the in-flight cap, a full
     * WINC buffer, a replaced session) keeps its bytes staged here with
     * writeBufferLength set, and the ring consumes nothing, so this call is
     * offered the same head again. Re-send the staged copy rather than copy
     * it out of the ring again: in the WiFi-only text layout the ring is
     * uncached coherent memory, and a stalled link retries many times.
     *
     * A non-zero writeBufferLength always describes the ring's current head:
     * every path that drains or resets the ring outside this callback also
     * zeroes it (wifi_tcp_server_Initialize, the two close paths,
     * DrainPendingBufferReset, and the #1223 swap's Begin and Set). More may
     * have been queued since; only the staged prefix is consumed now and the
     * rest goes on the next call. A staged length longer than this offer
     * cannot happen (the head and its chunk boundary are unchanged), but if it
     * did the copy is simply taken again. */
    uint32_t staged = gpServerData->client.writeBufferLength;
    if (staged == 0u || staged > len) {
        memcpy(gpServerData->client.writeBuffer, buf, len);
        gpServerData->client.writeBufferLength = len;
        staged = len;
    }

    // Return number of bytes written on success, negative on error
    // Circular buffer expects this API: return >= 0 (bytes written) or < 0 (error)
    bool flushResult = TcpServerFlush();
    return flushResult ? (int)staged : -1;
}
//==========================External Apis==========================

// Puts the TCP console in its power-on state: empty line, no history, echo on.  Called
// at init, and by ProcessReceivedBuff when a new connection's first bytes find
// a partial line left by the previous connection (#1073).
static void ConsoleInit(void) {
    microrl_init(&gpServerData->client.console, microrl_echo);
    // 0 = echo ON for microrl (only -1 disables; gates test echoOn > -1, microrl.c:290/:624/:766).
    // Kept at 0, not removed: SYSTem:ECHO? reports echoOn verbatim and TCP hosts read 0.
    // Passing -1 would disable echo, a wire change for every TCP host (#1268).
    microrl_set_echo(&gpServerData->client.console, 0);
    microrl_set_execute_callback(&gpServerData->client.console, microrl_commandComplete);
    microrl_set_line_done_callback(&gpServerData->client.console, microrl_lineDone);
}

void wifi_tcp_server_Initialize(wifi_tcp_server_context_t *pServerData) {
    static bool isInitDone = false;
    if (!isInitDone) {
        gpServerData = pServerData;
        gpServerData->client.readBufferLength = 0;
        gpServerData->client.writeBufferLength = 0;
        gpServerData->serverSocket = -1;
        gpServerData->client.clientSocket = -1;
        gpServerData->client.tcpInFlight = 0;
        gpServerData->client.pendingBufferReset = false;
        gpServerData->client.wifiPartialBytesMissing = 0;
        gpServerData->client.wifiTcpOverBytesExtra = 0;      // #956
        gpServerData->client.wifiTcpInflightOverflow = 0;    // #956
        gpServerData->client.wifiWriteBufferRejectedCalls = 0;
        gpServerData->client.wifiWriteBufferRejectedBytes = 0;
        gpServerData->client.inflightHead = 0;
        gpServerData->client.inflightTail = 0;
        gpServerData->client.sendsHanded = 0;       // #1492
        gpServerData->client.sendsConfirmed = 0;    // #1492
        gpServerData->client.connGeneration = 0;
        gpServerData->client.lastActivityTick = xTaskGetTickCount(); // #663 (idleClosed persists across connections — not reset)
        for (uint8_t i = 0; i < WIFI_TCP_MAX_IN_FLIGHT; i++) {
            gpServerData->client.inflightSizes[i] = 0;
        }
        ConsoleInit();
        gpServerData->client.scpiContext = CreateSCPIContext(&scpi_interface,
                                                             &gpServerData->client,
                                                             &gTcpScpiStorage);
        {
            uint8_t* buf; uint32_t len;
            StreamingBufferPool_GetWifi(&buf, &len);
            CircularBuf_InitExternal(&gpServerData->client.wCirbuf,
                CircularBufferToTcpWrite, buf, len);
        }
        gpServerData->client.wMutex = xSemaphoreCreateMutex();
        xSemaphoreGive(gpServerData->client.wMutex);
        isInitDone = true;
    }
}

void wifi_tcp_server_OpenSocket(uint16_t port) {
    // Init server params
    if (gpServerData->serverSocket == -1) {
        gpServerData->serverSocket = socket(AF_INET, SOCK_STREAM, SOCKET_CONFIG_SSL_OFF);
        if (gpServerData->serverSocket >= 0) {
            struct sockaddr_in addr;
            addr.sin_family = AF_INET;
            addr.sin_port = _htons(port);
            addr.sin_addr.s_addr = 0;
            int8_t bindRc = bind(gpServerData->serverSocket, (struct sockaddr*) &addr, sizeof (struct sockaddr_in));
            if (bindRc != SOCK_ERR_NO_ERROR) {
                // bind() is async over HIF — non-zero return means the HIF
                // command itself failed (e.g. chip busy, command-queue full).
                // The bind STATUS comes back via SOCKET_MSG_BIND and is
                // handled there — but on HIF failure that callback never
                // fires, so we must clean up here or the WINC-side socket
                // resource leaks until the next reset.  #475: surface the
                // sync-side failure and release the descriptor.
                LOG_E("TCP: bind() HIF send failed sock=%d port=%u rc=%d",
                      gpServerData->serverSocket, (unsigned)port, bindRc);
                // #560 Opt 0: socketOpenFails is also written from
                // SocketEventCallback (WINC driver task) — guard the cross-task RMW.
                taskENTER_CRITICAL();
                gpServerData->socketOpenFails++;  // listener could not bind
                taskEXIT_CRITICAL();
                int8_t shutdownRc = shutdown(gpServerData->serverSocket);
                if (shutdownRc != SOCK_ERR_NO_ERROR) {
                    // If bind's HIF send failed, the chip is likely still
                    // mid-failure, so shutdown's HIF send can fail too.  WINC
                    // shutdown() clears LOCAL socket bookkeeping even on
                    // HIF send failure (winc/drv/socket/socket.c:1012), so
                    // we cannot retry — the WINC-side socket resource may
                    // remain allocated until the next chip reset.  Surface
                    // the cleanup failure so the leak is at least logged.
                    LOG_E("TCP: shutdown(failed-bind sock=%d) failed rc=%d",
                          gpServerData->serverSocket, shutdownRc);
                }
                gpServerData->serverSocket = -1;
            }
        } else {
            // #475: socket() returning negative is silent socket-table
            // exhaustion (WINC max 7 TCP sockets) or HIF send failure.
            // Caller checks serverSocket < 0 and emits its own error,
            // but the root-cause distinction (socket vs bind vs listen)
            // matters for diagnosing the heap-pressure case in #475.
            LOG_E("TCP: socket(AF_INET,SOCK_STREAM) failed rc=%d",
                  gpServerData->serverSocket);
            // #560 Opt 0: cross-task RMW (also written from SocketEventCallback) — guard.
            taskENTER_CRITICAL();
            gpServerData->socketOpenFails++;  // nonzero = WINC TCP-table exhaustion (H2 smoking gun)
            taskEXIT_CRITICAL();
            // Normalize to -1 so callers' `< 0` check is consistent even
            // if WINC starts returning a different negative sentinel.
            gpServerData->serverSocket = -1;
        }
    }
}

// #517-class fix (stale-global audit): reset the in-flight send-size ring so
// inflightHead/inflightTail/inflightSizes never survive a client teardown
// desynced.  Always paired with tcpInFlight=0 in the same wMutex-held region,
// so the invariant "tcpInFlight==0 ⇒ head==tail" holds across every reverse
// transition.  Without it, a disconnect mid-send (head advanced, SOCKET_MSG_SEND
// not yet fired) leaves head!=tail, and the partial-send consumer then reads the
// wrong inflightSizes[] slot on the next connection — mis-attributing
// wifiTcpPartialSends / wifiPartialBytesMissing for the rest of the session.
// Caller must hold client.wMutex.
static inline void ResetInflightRing(void) {
    gpServerData->client.inflightHead = 0;
    gpServerData->client.inflightTail = 0;
    for (uint8_t i = 0; i < WIFI_TCP_MAX_IN_FLIGHT; i++) {
        gpServerData->client.inflightSizes[i] = 0;
    }
}


void wifi_tcp_server_CloseSocket() {
    // The WINC driver's shutdown() automatically closes the socket
    if (gpServerData->client.clientSocket != -1) {
        shutdown(gpServerData->client.clientSocket);
        gpServerData->client.clientSocket = -1;
    }

    if (gpServerData->serverSocket != -1) {
        shutdown(gpServerData->serverSocket);
        gpServerData->serverSocket = -1;
    }

    // Read buffer fields are owned by WifiTask drain — no wMutex needed.
    gpServerData->client.readBufferLength = 0;
    // wCirbuf reset must hold wMutex.  Try non-blocking — if a writer
    // currently holds the mutex, defer the reset to the next wMutex
    // holder via pendingBufferReset.  Never block CloseSocket because
    // it may be called from REINIT paths that need to make progress.
    if (gpServerData->client.wMutex != NULL &&
        xSemaphoreTake(gpServerData->client.wMutex, 0) == pdTRUE) {
        gpServerData->client.writeBufferLength = 0;
        gpServerData->client.tcpInFlight = 0;
        ResetInflightRing();  // #517-class: keep send-size ring in sync with tcpInFlight on teardown
        CircularBuf_Reset(&gpServerData->client.wCirbuf);
        gpServerData->client.pendingBufferReset = false;
        xSemaphoreGive(gpServerData->client.wMutex);
    } else {
        // Defer: next wMutex holder drains the flag (#437).
        gpServerData->client.pendingBufferReset = true;
    }
}

void wifi_tcp_server_CloseClientSocket() {
    if (gpServerData->client.clientSocket != -1) {
        const SOCKET sock = gpServerData->client.clientSocket;
        const int8_t rc = shutdown(sock);
        gpServerData->client.clientSocket = -1;
        if (rc != SOCK_ERR_NO_ERROR) {
            // #1734: the WINC driver's shutdown() clears its own entry for the
            // socket even when the close request fails, so the close cannot be
            // retried; the module keeps the connection until its next reset.
            // Same as the refused-second-client close above. Say so, and still
            // free the slot, so the next client is not refused.
            LOG_E("TCP: close of client sock=%d failed rc=%d", (int) sock, (int) rc);
        }
    }
    gpServerData->client.readBufferLength = 0;
    // #437: deferred-reset pattern — never block the WINC driver task
    // (which calls us from SocketEventCallback on ACCEPT/RECV(0)
    // events).  Try non-blocking; on miss, set pendingBufferReset and
    // let the next wMutex holder reset the buffer under lock.  This
    // closes both the original race (Reset without mutex) AND the
    // "blocks WINC callback for 100 ms" issue.  Future writers bail
    // early on clientSocket == -1 (we just set it), so no new writer
    // will start before the deferred reset drains.
    if (gpServerData->client.wMutex != NULL &&
        xSemaphoreTake(gpServerData->client.wMutex, 0) == pdTRUE) {
        gpServerData->client.writeBufferLength = 0;
        gpServerData->client.tcpInFlight = 0;
        ResetInflightRing();  // #517-class: keep send-size ring in sync with tcpInFlight on teardown
        CircularBuf_Reset(&gpServerData->client.wCirbuf);
        gpServerData->client.pendingBufferReset = false;
        xSemaphoreGive(gpServerData->client.wMutex);
    } else {
        gpServerData->client.pendingBufferReset = true;
    }
}

/* #1407: the WiFi module reported SOCK_ERR_CONN_ABORTED for `sock`. It has then
 * already freed that number and may have given it to the next client, whose
 * accept we have not been told of yet. SOCKET_CMD_CLOSE names only the number
 * in effect -- the module ignores the session ID in it -- so a close sent now
 * ends the NEW client. E, one board, 2026-12-15: 287 of 1660 immediate
 * reconnects were ended that way, 1 of 1660 without the close. So send none,
 * against socket.h's advice for this status; only our own state is cleared.
 * Any other end still closes, as before.
 * WINC task only (SocketEventCallback), like every accept. The slot is taken in
 * a critical section because the idle watchdog on WifiTask closes it too. */
void wifi_tcp_server_ClientGone(SOCKET sock) {
    bool held;
    taskENTER_CRITICAL();
    held = (sock >= 0) && (gpServerData->client.clientSocket == sock);
    if (held) {
        gpServerData->client.clientSocket = -1;
    }
    taskEXIT_CRITICAL();
    if (held) {
        socketDaqifiForget(sock);
    }
    // Resets the buffers; sends a close only if another number is held.
    wifi_tcp_server_CloseClientSocket();
}

// #437: helper called at the start of every wMutex critical section.
// Drains a deferred CircularBuf_Reset that CloseClientSocket /
// CloseSocket couldn't perform from a non-blocking context.  Caller
// must hold gpServerData->client.wMutex.
static inline void DrainPendingBufferReset(void) {
    if (gpServerData->client.pendingBufferReset) {
        gpServerData->client.writeBufferLength = 0;
        gpServerData->client.tcpInFlight = 0;
        ResetInflightRing();  // #517-class: keep send-size ring in sync with tcpInFlight on teardown
        CircularBuf_Reset(&gpServerData->client.wCirbuf);
        gpServerData->client.pendingBufferReset = false;
    }
}

// #331: used by the WINC idle-gate to back off pacing when a TCP client
// is actively connected. Returns true when a client socket is open.
bool wifi_tcp_server_HasActiveClient(void) {
    return (gpServerData != NULL) && (gpServerData->client.clientSocket >= 0);
}

// #367 diagnostics: bytes queued in the WiFi TCP write circular buffer
// that haven't been drained to send() yet. Streaming_Stop snapshots this
// to reconcile the accounting gap.
uint32_t wifi_tcp_server_GetCircularBufferAvailable(void) {
    if (gpServerData == NULL) return 0;
    return CircularBuf_NumBytesAvailable(&gpServerData->client.wCirbuf);
}

// #1279: bytes queued in the write circular buffer that a write-buffer swap
// would have to stage (and may drop, #1223).  Unlike
// wifi_tcp_server_GetCircularBufferAvailable this reads under wMutex (so it is
// never torn against a producer or the drain) and counts only DELIVERABLE
// bytes: with no client connected, or a disconnect's reset still deferred
// (pendingBufferReset), the bytes can never be sent -- the close path discards
// them anyway -- so they count as 0 rather than make an idle re-partition wait
// on a ring nobody can drain.
uint32_t wifi_tcp_server_PendingWriteBytes(void) {
    if (gpServerData == NULL || gpServerData->client.wMutex == NULL ||
        gpServerData->client.clientSocket < 0) {
        return 0u;
    }
    xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);
    DrainPendingBufferReset();
    uint32_t n = (gpServerData->client.clientSocket >= 0)
            ? CircularBuf_NumBytesAvailable(&gpServerData->client.wCirbuf) : 0u;
    xSemaphoreGive(gpServerData->client.wMutex);
    return n;
}

uint32_t wifi_tcp_server_WriteBufferSize(void) {
    /* Lock-free: an aligned 32-bit load (atomic on PIC32MZ). The size changes
     * only in wifi_tcp_server_SetWriteBuffer, which runs under the stream
     * config claim, so no stream reads it mid-change.
     * Before the server is initialized (a board still in STANDBY since boot)
     * there is no ring yet: report the pool's WiFi slice, the ring that
     * wifi_tcp_server_Initialize will install. 0 would read as a partition
     * failure (SCPI_GetMemSdBuf, #494) on every freshly booted board
     * (fw#1741 final-gate finding). */
    return (gpServerData != NULL) ? gpServerData->client.wCirbuf.buf_size
                                  : StreamingBufferPool_WifiSize();
}

const uint8_t* wifi_tcp_server_WriteBufferRegion(uint32_t* pSize) {
    if (gpServerData == NULL || gpServerData->client.wMutex == NULL) {
        if (pSize != NULL) *pSize = 0u;
        return NULL;
    }
    /* Under wMutex, so the pointer and the size come from one install. */
    xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);
    const uint8_t* base = gpServerData->client.wCirbuf.buf_ptr;
    uint32_t size = gpServerData->client.wCirbuf.buf_size;
    xSemaphoreGive(gpServerData->client.wMutex);
    if (pSize != NULL) *pSize = size;
    return base;
}

size_t wifi_tcp_server_GetWriteBuffFreeSize() {
    if (gpServerData->client.clientSocket < 0) {
        return 0;
    }

    // Must protect circular buffer access with mutex
    xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);
    DrainPendingBufferReset();
    size_t freeSize = CircularBuf_NumBytesFree(&gpServerData->client.wCirbuf);
    xSemaphoreGive(gpServerData->client.wMutex);

    return freeSize;
}

// pGeneration NULL: any connected client (the device-wide stream). Otherwise
// only the connection it names, checked UNDER wMutex and after the deferred
// ring reset is drained (#1073): a close after this check either resets the
// ring itself or leaves pendingBufferReset set, which the next wMutex holder
// drains before anything is sent, so bytes queued here for a closed connection
// never reach its successor. A check outside the lock would not be enough: a
// writer retrying a full ring can pass it, lose the CPU to the close and the
// next accept, and then queue into the successor's fresh ring.
static size_t WriteBufferChecked(const uint32_t* pGeneration, const char* data, size_t len) {
    size_t bytesAdded = 0;

    if (gpServerData->client.clientSocket < 0) {
        return 0;
    }

    if (len == 0)return 0;

    // Non-blocking check for buffer space
    // If buffer is full, return 0 immediately instead of blocking
    // This prevents the streaming task from stalling for 10-60ms
    xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);
    DrainPendingBufferReset();
    if (pGeneration != NULL) {
        if (!wifi_tcp_server_ConnIsCurrent(*pGeneration)) {
            xSemaphoreGive(gpServerData->client.wMutex);
            return 0;
        }
    }
    if (CircularBuf_NumBytesFree(&gpServerData->client.wCirbuf) < len) {
        // #371: count rejections to verify wifiDroppedBytes accounting is working.
        gpServerData->client.wifiWriteBufferRejectedCalls++;
        gpServerData->client.wifiWriteBufferRejectedBytes += (uint32_t)len;
        xSemaphoreGive(gpServerData->client.wMutex);
        return 0;  // No space available - return immediately
    }
    bytesAdded = CircularBuf_AddBytes(&gpServerData->client.wCirbuf, (uint8_t*) data, len);

    // Proactive flush at 30% of send buffer size (~420 bytes).
    // With callback-driven sends, a higher threshold lets more data
    // accumulate per send while the callback chains the next immediately.
    // Benchmarked: 30% optimal with callback sends (125 KB/s PB16@3k,
    // lowest drops at ceiling). Was 10% before callback optimization.
    size_t bytesInBuffer = CircularBuf_NumBytesAvailable(&gpServerData->client.wCirbuf);
    bool shouldFlush = (bytesInBuffer > (WIFI_WBUFFER_SIZE * 3 / 10));
    xSemaphoreGive(gpServerData->client.wMutex);

    // Trigger flush outside mutex to avoid blocking other writers.
    // #362 Step C: drain when WINC has any free in-flight slot, not just
    // when zero in-flight. Lets streaming task queue a 2nd send while the
    // first is still being radio-TXed by WINC, instead of waiting for
    // SOCKET_MSG_SEND callback delivery latency between every packet.
    // #956: unlocked read, kept only as a fast path — it avoids taking wMutex
    // when the ring is obviously full.  It is NOT load-bearing for correctness
    // any more; TcpServerFlush re-checks the cap under taskENTER_CRITICAL and
    // refuses for real.  A stale `true` here costs one wasted mutex round-trip.
    if (shouldFlush && gpServerData->client.tcpInFlight < WIFI_TCP_MAX_IN_FLIGHT) {
        wifi_tcp_server_TransmitBufferedData();
    }

    return bytesAdded;
}

size_t wifi_tcp_server_WriteBuffer(const char* data, size_t len) {
    return WriteBufferChecked(NULL, data, len);
}

size_t wifi_tcp_server_WriteBufferFor(uint32_t generation, const char* data, size_t len) {
    return WriteBufferChecked(&generation, data, len);
}

/* #1492: the stream's binding. Written only by the binder, which holds the
 * #850 session claim. It binds before its first arm, and unbinds after its last
 * teardown and a bounded wait for the encoder to go quiescent, so no stream
 * runs while either changes -- except that a wait that times out (200 ms) is
 * logged and released anyway, so a packet then still being written may go to
 * the client holding the slot. Generation first, then the
 * flag (and the flag cleared alone), so a reader that sees the flag set reads
 * the generation it was set with. Each is one aligned store, atomic on this
 * MCU (docs/MCU_REFERENCE.md). */
static volatile uint32_t gStreamBoundGeneration = 0u;
static volatile bool gStreamBound = false;

void wifi_tcp_server_BindStream(uint32_t generation) {
    gStreamBoundGeneration = generation;
    gStreamBound = true;
}

void wifi_tcp_server_UnbindStream(void) {
    gStreamBound = false;
}

size_t wifi_tcp_server_WriteStream(const char* data, size_t len) {
    if (gStreamBound) {
        return wifi_tcp_server_WriteBufferFor(gStreamBoundGeneration, data, len);
    }
    return wifi_tcp_server_WriteBuffer(data, len);
}

// #1073: the chunk being executed.  readBuffer is where the WINC delivers the
// NEXT chunk, so the current one is copied out before recv() is re-armed.
static uint8_t gRxProcessBuffer[WIFI_RBUFFER_SIZE];
// #1073: the connection whose partial line the console holds.
static uint32_t gConsoleGeneration = 0;

// Executes the chunk the last SOCKET_MSG_RECV delivered, and requests the recv()
// re-arm BEFORE executing it, so a recv is pending for the whole time the
// commands run.  #1428 r4: the WINC task performs the re-arm (the mailbox
// above); the WINC task runs whenever WifiTask blocks, as it must for any TCP
// byte to move, so the receive is outstanding while the commands run.
//
// #1073: a client that resets the connection while its commands are running
// must free the slot.  The only report of that reset is an error completion of
// a PENDING recv (SOCKET_MSG_RECV with s16BufferSize <= 0, which closes the
// client in wifi_manager.c).  Re-arming only after the batch ran meant no recv
// was pending when the RST arrived; it was never reported, the four in-flight
// sends never completed either, and the slot was held until the 300 s idle
// watchdog, refusing every reconnect in between.
//
// Back-pressure is kept: the WINC fills readBuffer at most once while this
// chunk runs, and is not re-armed again until that chunk is drained.
//
// When the connection is closed or replaced mid-chunk, the rest of the chunk
// still executes, as it did when recv() was re-armed only after the chunk: the
// host cannot tell a reset from an orderly close (the WINC firmware reports a
// FIN, half-close included, as SOCK_ERR_CONN_ABORTED, not SOCK_ERR_NO_ERROR --
// measured, PR #1406), and a client that half-closes has finished SENDING, not
// withdrawn what it sent.  None of that output reaches a newer client: every
// write is bound to the connection that issued it (ExecWrite, the SD reply's
// replyGeneration), and refused once that connection is gone.  The partial
// line left in the console is discarded when the next connection's bytes
// arrive; otherwise the
// new client's first command would be appended to it.  The console is reset
// ONLY then: a reset zeroes microrl's terminal position, so the next echo
// reprints the prompt first (microrl.c, the terminalPos == 0 redraw), and a
// connection that follows a clean line boundary must see the same bytes as
// before.
// #1428 r4: the receive re-arm mailbox.  recv() on the client socket used to
// be called here, from WifiTask (pri 2), which preempts the WINC task (pri 1)
// that runs the accept handler.  A re-arm landing inside that handler -- after
// the WINC reused the socket number, before the host entry carried the new
// session -- armed a receive with the OLD session ID, whose completion the
// driver discards, leaving the adopted connection unserved (#1428 r1 audit).
// So every recv() on the client socket now runs on the WINC task: WifiTask
// posts the generation it wants re-armed, and the WINC task services it after
// WDRV_WINC_Tasks, between driver events, never inside the accept handler.
//
// One slot, and a second request OVERWRITES the first: only the latest
// generation can still be current, and a re-arm for an older one is dropped
// by the ConnIsCurrent check anyway.  Both fields are written together in a
// critical section and taken (read + cleared) together in another, so the
// service never pairs one request's flag with another's generation.
//
// A request posts nothing to the driver, so the WINC task must come back on
// its own to service it: in the READY state WDRV_WINC_Tasks waits at most
// DAQIFI_WINC_READY_PEND_MS for a driver event (wdrv_winc.c, #1428 r5 -- the
// r4 audit found it blocked forever, leaving a split command's tail unread
// until an unrelated interrupt), and WincIdleGate_ComputeDelay returns 0
// while a request is pending, so the gate does not pace it either. And the
// service never arms over a delivery WifiTask has not consumed yet.
static volatile bool gRearmPending = false;
static volatile uint32_t gRearmGeneration = 0;

// #1733: a re-arm the WiFi module refuses is tried again, and only after
// REARM_MAX_TRIES refusals in a row is the client closed. The usual refusal is
// a zero grant -- the module has no free TX buffer at that moment, and the
// request never reached it -- which a busy link produces in bursts (E, #1640:
// 110-228 zero grants per 120 s stream at 8 sends in flight). Closing on the
// first one would end a recording client's connection over a brief stall.
// The spacing keeps the retries clear of the zero-grant backstop
// (wifi_manager.c MaybeResetWincForZeroGrants: a WINC reset at
// WINC_ZERO_GRANT_MIN (100) zero grants, 95 % of all grants, measured against
// snapshots 500 ms apart, so over up to 5.5 s), because a reset is worse than
// the close. Each client costs 17 tries plus its close (the close needs the
// same TX buffers, so it can be one more zero grant): 18 in at least 16 x
// 100 ms = 1.6 s. The server holds one client at a time (WIFI_MAX_CLIENT, one
// slot), so failing clients can only follow one another; with each successor
// accepted at once, a 5.5 s window holds at most four clients' worth, 72. The
// host pin (the_retries_alone_never_reach_the_zero_grant_backstop) runs 12
// such clients back to back against the backstop's own constants: worst 63;
// at the earlier 60 ms it was 104. More than one client slot would multiply
// this, hence the assert. Only the WINC task writes these; RearmPending reads
// the count.
_Static_assert(WIFI_MAX_CLIENT == 1,
               "#1733: re-derive REARM_RETRY_MS against the zero-grant backstop for concurrent clients");
#define REARM_RETRY_MS  100U
#define REARM_MAX_TRIES  17U
static volatile uint32_t gRearmFailures = 0;    // refusals in a row; 0 = none
static uint32_t gRearmRetryGeneration = 0;
static TickType_t gRearmFailedAt = 0;

void wifi_tcp_server_RequestRearm(uint32_t generation) {
    taskENTER_CRITICAL();
    gRearmGeneration = generation;
    gRearmPending = true;
    taskEXIT_CRITICAL();
}

bool wifi_tcp_server_RearmPending(void) {
    return gRearmPending || (gRearmFailures != 0U);
}

void wifi_tcp_server_ServiceRearm(void) {
    uint32_t generation;
    bool pending;
    taskENTER_CRITICAL();
    pending = gRearmPending;
    generation = gRearmGeneration;
    gRearmPending = false;
    taskEXIT_CRITICAL();
    if (pending) {
        // #1733: a fresh request supersedes a retry. WifiTask posts one only
        // after consuming a delivery, which needs an armed receive, or for a
        // new connection.
        gRearmFailures = 0U;
    } else if ((gRearmFailures != 0U) &&
               ((TickType_t)(xTaskGetTickCount() - gRearmFailedAt) >=
                pdMS_TO_TICKS(REARM_RETRY_MS))) {
        generation = gRearmRetryGeneration;
    } else {
        return;
    }
    if (!wifi_tcp_server_ConnIsCurrent(generation)) {
        gRearmFailures = 0U;
        return;
    }
    if (gpServerData->client.readBufferLength != 0U) {
        // #1428 r5: a delivery WifiTask has not consumed is waiting -- e.g. an
        // adopted client's first chunk, delivered by the WDRV_WINC_Tasks pass
        // that ran after this request was posted. Arming now would let the
        // next receive overwrite it. WifiTask consumes it and posts a fresh
        // request. The RECV callback that sets the length runs on this task
        // too, so the check cannot race it.
        return;
    }
    // Only this task publishes a socket (the accept handler), so the number
    // read here is still `generation`'s or, if the idle watchdog closed it
    // meanwhile, -1 -- which recv() refuses, and which is not worth a log.
    int16_t rc = recv(gpServerData->client.clientSocket,
                      gpServerData->client.readBuffer, WIFI_RBUFFER_SIZE, 0);
    if (rc == SOCK_ERR_NO_ERROR) {
        if (gRearmFailures != 0U) {
            LOG_I("TCP: recv re-arm armed after %u refusals (#1733)",
                  (unsigned)gRearmFailures);
        }
        gRearmFailures = 0U;    // separate brief refusals never add up
        return;
    }
    if (!wifi_tcp_server_ConnIsCurrent(generation)) {
        gRearmFailures = 0U;
        return;
    }
    if (rc != SOCK_ERR_BUFFER_FULL) {
        // #1733: not a refusal. The patched recv() returns SOCK_ERR_BUFFER_FULL
        // only when the module refused the request (a zero grant). Anything
        // else left the request's fate unknown, with the socket's pending flag
        // still set, so a retry would send nothing, report success, and leave
        // the client deaf. Close it now; shutdown() clears the entry.
        gRearmFailures = 0U;
        LOG_E("TCP: recv re-arm failed rc=%d, not a refusal; closing the client",
              (int)rc);
        wifi_tcp_server_CloseClientSocket();
        return;
    }
    // #1733: refused. The patched recv() cleared the socket's pending flag
    // (socket.c, upstream wireless_wifi#9), so the next try sends a request.
    if (++gRearmFailures < REARM_MAX_TRIES) {
        if (gRearmFailures == 1U) {
            LOG_I("TCP: recv re-arm refused rc=%d; retrying every %u ms (#1733)",
                  (int)rc, (unsigned)REARM_RETRY_MS);
        }
        gRearmRetryGeneration = generation;
        gRearmFailedAt = xTaskGetTickCount();
        return;
    }
    // Still refused after about 1.6 s: close the client, as the #1418 re-arm
    // does (the accept arm's close is #1732). Kept, it could only be freed by
    // the idle watchdog, which does not run during a WiFi stream, so a
    // streaming client could not even send STOP. The close frees the slot for
    // a new connection, a sweep bound to this one (#1492) ends, and a
    // device-wide stream rides the transport grace. Telling the client is best
    // effort: the close request needs the same TX buffers and can be refused
    // too, and then the module keeps the connection until the client gives up
    // or the next WINC reset (CloseClientSocket, #1734). Only this task
    // accepts, so the slot holds `generation` or -1 here, never a successor.
    gRearmFailures = 0U;
    LOG_E("TCP: recv re-arm refused %u times, last rc=%d; closing the client",
          (unsigned)REARM_MAX_TRIES, (int)rc);
    wifi_tcp_server_CloseClientSocket();
}

void wifi_tcp_server_ClearRecvSessionDiscards(void) {
    // A plain store, as STATS:CLEar does for the accept-path counters: a ++
    // on the WINC task racing this clear can lose the clear or one count.
    gu32DaqifiRecvSessionDiscards = 0;
}

bool wifi_tcp_server_ProcessReceivedBuff() {
    // Generation first: CloseClientSocket clears readBufferLength, and a new
    // client can only be accepted after that close, so a chunk read below
    // always belongs to this generation or is empty.
    uint32_t generation = gpServerData->client.connGeneration;
    size_t len = gpServerData->client.readBufferLength;
    if (len > WIFI_RBUFFER_SIZE) {
        len = WIFI_RBUFFER_SIZE;
    }
    memcpy(gRxProcessBuffer, gpServerData->client.readBuffer, len);
    gpServerData->client.readBufferLength = 0;
    gpServerData->client.readBuffer[0] = '\0';

    if (generation != gConsoleGeneration) {
        // A new connection must not inherit anything a closed client left in
        // the console, which is one microrl instance shared by every
        // connection:
        //  - a partial line, which the next client's first command would be
        //    appended to;
        //  - an unfinished escape sequence (ESC, or ESC '['), which would
        //    swallow the next client's first byte even with an empty line;
        //  - its command history, which the next client's up-arrow would
        //    recall, echo and run (#1411).
        // The full reset runs only for the first two: microrl_init zeroes the
        // terminal position, which makes the next echo reprint the prompt, so
        // a connection after a clean line boundary keeps byte-identical output
        // and loses only the history.  microrl_init leaves the escape parser
        // and lastChar alone, so they are cleared here.  A reconnecting user
        // loses their own history too, by design: a returning client cannot be
        // told from a new one.
        bool partial = (gpServerData->client.console.cmdlen > 0);
#ifdef _USE_ESC_SEQ
        if (gpServerData->client.console.escape != 0) {
            partial = true;
        }
#endif
        if (partial) {
            // SYSTem:ECHO's setting outlives a connection (it always has: the
            // console is shared), so it survives the reset too.
            int echoOn = gpServerData->client.console.echoOn;
            ConsoleInit();
#ifdef _USE_ESC_SEQ
            gpServerData->client.console.escape = 0;
            gpServerData->client.console.escape_seq = 0;
#endif
            gpServerData->client.console.lastChar = 0;
            microrl_set_echo(&gpServerData->client.console, echoOn);
        }
        microrl_clear_history(&gpServerData->client.console);
        // #1713: nor the SCPI error queue, which belongs to the one TCP context
        // every connection shares. What a departed client left there (a cut
        // reply's -400, the -200 of a reply whose issuer had gone) is nobody's
        // to read. Cleared here, before this chunk's first command runs, so an
        // error that command raises is kept. The queue only: the status and
        // event registers stay as they are (SCPI_ErrorClear also drops the
        // status byte's queue-not-empty bit, which only mirrors the queue, and
        // its error callback, SCPI_TCP_Error, does nothing for 0). Same task
        // as every push into this queue. USB has its own context, untouched.
        SCPI_ErrorClear(&gpServerData->client.scpiContext);
        gConsoleGeneration = generation;
    }

    // #1428 r4: the chunk has been copied out, so readBuffer is free for the
    // next receive -- but WifiTask does not arm it. The WINC task does, in
    // wifi_tcp_server_ServiceRearm; see the mailbox above it.
    wifi_tcp_server_RequestRearm(generation);

    gExecGeneration = generation;
    for (size_t j = 0; j < len; ++j) {
        microrl_insert_char(&gpServerData->client.console, gRxProcessBuffer[j]);
    }
    return true;
}

bool wifi_tcp_server_TransmitBufferedData() {
    int ret;
    UNUSED(ret);
    // #362 Step C: bail when WINC's HIF queue is at our cap.  Re-entry
    // (from streaming_Task WriteBuffer trigger or WDRV_WINC_Tasks
    // SOCKET_MSG_SEND chain) drains one packet per call and increments
    // tcpInFlight in TcpServerFlush — the callback is what decrements it.
    // #956: as in wifi_tcp_server_WriteBuffer, this unlocked read is a fast path
    // only.  TcpServerFlush owns the authoritative check.
    if (gpServerData->client.tcpInFlight >= WIFI_TCP_MAX_IN_FLIGHT) {
        return false;
    }

    // Check if data available with mutex protection
    xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);
    DrainPendingBufferReset();
    bool hasData = (CircularBuf_NumBytesAvailable(&gpServerData->client.wCirbuf) > 0);
    if (hasData) {
        CircularBuf_ProcessBytes(&gpServerData->client.wCirbuf, NULL, WIFI_WBUFFER_SIZE, &ret);
    }
    xSemaphoreGive(gpServerData->client.wMutex);
    return true;
}

void wifi_tcp_server_SendCompleted(int16_t sentBytes) {
    if (gpServerData == NULL) return;
    wifi_tcp_server_clientContext_t* client = &gpServerData->client;

    // #362 Step C: consume one ring slot per callback so partial-send
    // accounting matches the actual send size, not the most-recently-
    // queued one.
    uint16_t sendSize = 0;
    uint32_t errorCount, partialCount;
    bool isPartial = false;
    bool isError = false;

    // #1388: the pop and the counter updates share ONE critical section.  A
    // STATS? snapshot taken between the decrement and the Confirmed update
    // read the send as neither in flight nor confirmed, which looks drained
    // with bytes missing.  The re-arm below used to sit in that gap.
    taskENTER_CRITICAL();
    if (client->tcpInFlight > 0) {
        client->tcpInFlight--;
        sendSize = client->inflightSizes[client->inflightTail];
        client->inflightTail =
            (client->inflightTail + 1) % WIFI_TCP_MAX_IN_FLIGHT;
    }
    if (sentBytes > 0) {
        client->sendsConfirmed++;   // #1492
    }
    if (sentBytes >= 0) {
        client->wifiTcpBytesConfirmed += (uint16_t)sentBytes;
        if (sendSize > 0 && (uint16_t)sentBytes < sendSize) {
            client->wifiTcpPartialSends++;
            // #367 diag: track cumulative shortfall to test the
            // partial-send-loss hypothesis as the gap source.
            client->wifiPartialBytesMissing +=
                (uint32_t)(sendSize - (uint16_t)sentBytes);
            isPartial = true;
        } else if ((uint16_t)sentBytes > sendSize) {
            // #956: the arithmetically-impossible direction.  A
            // completion cannot confirm more bytes than its own send
            // offered, so any accrual here means this completion was
            // paired with the wrong ring slot (or, at sendSize == 0,
            // with no slot at all — either the ring was reset out from
            // under an outstanding send, or tcpInFlight was 0 so
            // nothing was popped).
            //
            // Deliberately NOT guarded on sendSize > 0, unlike the
            // partial arm above.  That guard is a no-op there anyway
            // (an unsigned `sentBytes < 0` can never hold), while here
            // it would discard exactly the not-in-flight case — and
            // discarding it would break the identity this counter
            // exists to restore:
            //     BytesSent - BytesConfirmed
            //         == PartialBytesMissing - OverBytesExtra
            // which needs every confirmed byte to be matched against
            // whatever sendSize was popped, zero included.
            client->wifiTcpOverBytesExtra +=
                (uint32_t)((uint16_t)sentBytes - sendSize);
        }
    } else {
        // The popped sendSize is deliberately charged to NOTHING
        // here, so it stays in wifiTcpBytesSent with nothing on the
        // other side.  That is why the identity above holds only
        // when wifiTcpSendErrors == 0.  See wifiTcpOverBytesExtra in
        // wifi_tcp_server.h for the full statement and for why it
        // is not charged to wifiPartialBytesMissing.
        client->wifiTcpSendErrors++;
        isError = true;
    }
    errorCount = client->wifiTcpSendErrors;
    partialCount = client->wifiTcpPartialSends;
    taskEXIT_CRITICAL();

    // Re-arm AFTER popping sendSize from the ring tail — otherwise the new
    // send writes to head, which can alias tail when the ring is full at cap.
    wifi_tcp_server_TransmitBufferedData();

    // Log outside critical section using snapshotted counts
    if (isPartial && partialCount == 1) {
        LOG_I("WiFi TCP partial send: %d/%u bytes (~23-26 KB/s band expected #500; shortfall not resent, loss status open #935)", (int)sentBytes, (unsigned)sendSize);
    } else if (isError && errorCount == 1) {
        LOG_E("WiFi TCP send error: %d", (int)sentBytes);
    }
}

void wifi_tcp_server_GetSendProgress(wifi_tcp_server_sendProgress_t* out) {
    memset(out, 0, sizeof(*out));
    if (gpServerData == NULL) return;
    taskENTER_CRITICAL();
    out->handed = gpServerData->client.sendsHanded;
    out->confirmed = gpServerData->client.sendsConfirmed;
    out->inFlight = gpServerData->client.tcpInFlight;
    taskEXIT_CRITICAL();
}

void wifi_tcp_server_GetStats(wifi_tcp_server_stats_t* out) {
    memset(out, 0, sizeof(*out));
    if (gpServerData == NULL) return;

    // #1388: under wMutex, so the snapshot cannot fall inside a write-buffer
    // swap, whose staged bytes neither the ring nor tcpInFlight counts.  See
    // the header for the full argument.
    bool locked = (gpServerData->client.wMutex != NULL);
    if (locked) {
        xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);
        DrainPendingBufferReset();
    }

    // 64-bit counters are not atomic on the 32-bit PIC32MZ, and the WINC
    // driver task updates the send counters without wMutex, so the copy is
    // also one critical section.
    taskENTER_CRITICAL();
    out->bytesSent = gpServerData->client.wifiTcpBytesSent;
    out->bytesConfirmed = gpServerData->client.wifiTcpBytesConfirmed;
    out->inFlight = gpServerData->client.tcpInFlight;
    out->sendErrors = gpServerData->client.wifiTcpSendErrors;
    out->partialSends = gpServerData->client.wifiTcpPartialSends;
    out->partialMissing = gpServerData->client.wifiPartialBytesMissing;
    out->overBytesExtra = gpServerData->client.wifiTcpOverBytesExtra;      // #956
    out->inflightOverflow = gpServerData->client.wifiTcpInflightOverflow;  // #956
    out->rejectedCalls = gpServerData->client.wifiWriteBufferRejectedCalls;
    out->rejectedBytes = gpServerData->client.wifiWriteBufferRejectedBytes;
    out->cirbufProduced = gpServerData->client.wCirbuf.producedBytes;
    out->cirbufConsumed = gpServerData->client.wCirbuf.consumedBytes;
    out->cirbufBufSize = gpServerData->client.wCirbuf.buf_size;
    // #560/#475 Opt 0 — 32-bit reads (atomic on PIC32MZ), snapshotted
    // in the same critical section for a consistent view.
    out->socketOpenFails = gpServerData->socketOpenFails;
    out->listenFails = gpServerData->listenFails;
    out->acceptFails = gpServerData->acceptFails;
    out->acceptRefused = gpServerData->acceptRefused;
    out->acceptAdopted = gpServerData->acceptAdopted;          // #1428
    out->adoptLatchedAbortSkips = gpServerData->adoptLatchedAbortSkips;  // #1418
    out->recvSessionDiscards = gu32DaqifiRecvSessionDiscards;  // #1428
    out->clientForceClosed = gpServerData->clientForceClosed;
    out->listenReopens = gpServerData->listenReopens;
    out->listenHardResets = gpServerData->listenHardResets;
    out->idleClosed = gpServerData->client.idleClosed;  // #676
    out->listenState = (gpServerData->serverSocket >= 0) ? 1u : 0u;  // 0=closed, 1=open (2=suspect reserved for Opt 2 watchdog)
    taskEXIT_CRITICAL();

    if (locked) {
        xSemaphoreGive(gpServerData->client.wMutex);
    }
}

bool wifi_tcp_server_ResizeWriteBuffer(uint32_t newSize) {
    if (gpServerData == NULL) return false;
    if (newSize < WIFI_WBUFFER_SIZE) newSize = WIFI_WBUFFER_SIZE;
    if (gpServerData->client.wCirbuf.buf_size == newSize) return true;

    // Pool-managed — actual swap via wifi_tcp_server_SetWriteBuffer
    return true;
}

/* #1223: re-pointing the TX ring at a new pool slice must not discard what it
 * still holds.  It used to: the swap reset insert/remove and zeroed the
 * counters, so a reply, prompt or pushed `**ERROR` line queued on this
 * transport -- most visibly the echo of the very SYSTem:STReam:THRoughput /
 * WIFI:FINd? that asked for the swap -- never reached the client, and nothing
 * counted it.
 *
 * The swap is TWO calls with wMutex held between them, because the queued
 * bytes can only be read while the OLD slice is still intact:
 *
 *   * StreamingBufferPool_Partition only rewrites the pool's offsets
 *     (StreamingBufferPool.c), so until a subsystem is pointed at its new slice
 *     every user still writes inside its old, mutually disjoint, one.
 *   * The FIRST pointer PrepareStreamingBuffers installs is USB's.  A larger
 *     USB slice overlaps the start of the old WiFi slice, so once USB writes
 *     there the old WiFi bytes are gone -- and until USB is moved, a WiFi
 *     slice that now starts lower overlaps the region USB is still writing.
 *
 * So BeginWriteBufferSwap runs before the USB swap: it takes wMutex and moves
 * the queued bytes out of the pool into client.writeBuffer.  SetWriteBuffer
 * runs after it: it installs the new slice, re-queues those bytes ahead of
 * anything written later, and only then releases wMutex.  Every wCirbuf
 * producer and consumer takes wMutex, so none can touch the ring in between.
 *
 * client.writeBuffer is free to borrow while wMutex is held: its only reader
 * and writer is CircularBufferToTcpWrite -> TcpServerFlush, which runs only as
 * the ring's process callback inside TransmitBufferedData's wMutex region.
 * Since #1727 a refused send's copy does survive between calls, as the ring's
 * unconsumed head, and Begin's zeroing of writeBufferLength is what discards
 * it: the stage takes that head from the ring again.  send() does not keep the pointer -- hif_send copies the
 * payload to the WINC before returning (m2m_hif.c, nm_write_block).  It also
 * lives in gTcpServerContext, not in the pool, so no slice can overlap it.
 *
 * It holds WIFI_WBUFFER_SIZE bytes.  With more queued than that, the oldest
 * WIFI_WBUFFER_SIZE are kept and the rest dropped, as is anything a smaller
 * new ring cannot take; either way the count goes to LOG_E, never silently.
 *
 * Accessed only by the wMutex holder. */
static uint32_t gSwapStagedLen = 0;      /* bytes parked in client.writeBuffer */
static uint32_t gSwapDroppedBytes = 0;   /* queued bytes that did not fit it */
static uint32_t gSwapConnGeneration = 0; /* connection the staged bytes belong to */

/* Moves every queued byte of `ring` into `stage` (oldest first, at most `cap`)
 * and leaves the ring empty.  Returns the count staged; `*dropped` receives the
 * count that did not fit.  Pure: the caller provides the exclusion. */
static uint32_t TxSwap_Stage(CircularBuf_t* ring, uint8_t* stage, uint32_t cap,
                             uint32_t* dropped) {
    int err = 0;
    uint32_t pending = CircularBuf_NumBytesAvailable(ring);
    /* Copy mode stitches a wrapped ring into one linear run. */
    uint32_t staged = CircularBuf_ProcessBytes(ring, stage, cap, &err);
    *dropped = pending - staged;
    CircularBuf_Reset(ring);
    return staged;
}

/* Points `ring` at (buf, size), empty, then re-queues `staged` bytes of
 * `stage`.  Returns the count a smaller ring could not take.  The callback and
 * every other field are left as they are, as the swap always did.  Pure: the
 * caller provides the exclusion. */
static uint32_t TxSwap_Install(CircularBuf_t* ring, uint8_t* buf, uint32_t size,
                               uint8_t* stage, uint32_t staged) {
    ring->buf_ptr = buf;
    ring->buf_size = size;
    ring->insertPtr = buf;
    ring->removePtr = buf;
    ring->producedBytes = 0;
    ring->consumedBytes = 0;
    ring->_ownsMemory = false;
    uint32_t fit = (staged < size) ? staged : size;
    if (fit > 0) {
        (void)CircularBuf_AddBytes(ring, stage, fit);
    }
    return staged - fit;
}

void wifi_tcp_server_BeginWriteBufferSwap(void) {
    if (gpServerData == NULL || gpServerData->client.wMutex == NULL) return;

    // Wait for any in-flight TCP sends to drain before swapping buffers
    TickType_t start = xTaskGetTickCount();
    while (gpServerData->client.tcpInFlight) {
        if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(1000)) {
            LOG_E("WiFi buffer swap: TCP send stuck, proceeding anyway");
            break;
        }
        vTaskDelay(1);
    }

    xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);
    /* A close that could not take wMutex left its reset to us (#437).  Apply
     * it rather than clearing the flag: those bytes belong to a connection
     * that is gone, and the reset also zeroes tcpInFlight and the in-flight
     * ring, which merely clearing the flag -- as the swap used to -- did not. */
    DrainPendingBufferReset();
    gSwapConnGeneration = gpServerData->client.connGeneration;
    gSwapStagedLen = TxSwap_Stage(&gpServerData->client.wCirbuf,
                                  gpServerData->client.writeBuffer,
                                  WIFI_WBUFFER_SIZE, &gSwapDroppedBytes);
    gpServerData->client.writeBufferLength = 0;
    /* wMutex stays HELD: wifi_tcp_server_SetWriteBuffer releases it. */
}

void wifi_tcp_server_SetWriteBuffer(uint8_t* buf, uint32_t size) {
    if (gpServerData == NULL || gpServerData->client.wMutex == NULL) return;

    /* Reliable for "does the CALLING task hold it" (FreeRTOS API reference
     * for xSemaphoreGetMutexHolder), which is the only question asked. */
    bool begun = (xSemaphoreGetMutexHolder(gpServerData->client.wMutex) ==
                  xTaskGetCurrentTaskHandle());
    if (buf == NULL || size == 0) {
        if (!begun) return;
        /* Begun but nothing valid to install: keep the current slice, still
         * re-queue what was staged, and release wMutex. */
        buf = gpServerData->client.wCirbuf.buf_ptr;
        size = gpServerData->client.wCirbuf.buf_size;
    } else if (!begun) {
        wifi_tcp_server_BeginWriteBufferSwap();
    }

    /* A close during the swap could not take wMutex and deferred its reset;
     * a new connection bumps the generation.  Either way the staged bytes have
     * no recipient any more, so they are discarded, not lost. */
    bool connGone = gpServerData->client.pendingBufferReset ||
                    gpServerData->client.connGeneration != gSwapConnGeneration ||
                    gpServerData->client.clientSocket < 0;
    uint32_t staged = connGone ? 0u : gSwapStagedLen;

    uint32_t oldSize = gpServerData->client.wCirbuf.buf_size;
    uint32_t notRequeued = TxSwap_Install(&gpServerData->client.wCirbuf, buf, size,
                                          gpServerData->client.writeBuffer, staged);
    DrainPendingBufferReset();
    uint32_t dropped = connGone ? 0u : (gSwapDroppedBytes + notRequeued);
    uint32_t kept = staged - notRequeued;
    gSwapStagedLen = 0;
    gSwapDroppedBytes = 0;
    gpServerData->client.writeBufferLength = 0;

    xSemaphoreGive(gpServerData->client.wMutex);

    if (dropped > 0) {
        LOG_E("WiFi buffer swap: dropped %u of %u queued TCP bytes (#1223)",
              (unsigned)dropped, (unsigned)(dropped + kept));
    }
    LOG_I("WiFi circular buffer: %u -> %u bytes, %u queued kept",
          (unsigned)oldSize, (unsigned)size, (unsigned)kept);
}
