/* ==========================================================================
 * test_1073_tcp_issuer.scaffold.c -- host stand-ins and cases for the REAL text
 * of the #1073 guards (PR #1406).
 *
 * NOT compiled directly. `check_1073_tcp_issuer.py` fills `@@FUNCS@@` with
 * functions EXTRACTED VERBATIM from wifi_tcp_server.c and SCPIInterface.c,
 * compiles and runs this, then does the same for each mutant of that text.
 *
 * WHY HOST CASES. recv() is re-armed before a received chunk executes (#1428
 * r4: requested by WifiTask, performed by the WINC task), so the
 * client can be closed -- and a successor accepted -- while its chunk is still
 * running. The rest of that chunk still runs, as on main (the host cannot tell
 * a half-close from a reset), so every byte it writes must be refused by the
 * write binding alone. A bench row cannot place a close at an exact access,
 * and loses sessions to an unrelated WINC effect; here a close is injected at
 * exactly the point each case names.
 *
 *   (a) ProcessReceivedBuff feeds the WHOLE chunk even once its connection is
 *       gone, as main does (the WINC reports an orderly close and a reset
 *       alike, so a half-closed client's commands must still run) -- and
 *       nothing that rest of the chunk writes reaches the successor;
 *   (b) ExecWrite (replies and echo) writes nothing for a gone connection, and
 *       SCPI_TCP_Write does not even enter the retry loop;
 *   (c) a closed connection's partial line and history are discarded when the next
 *       connection's bytes arrive, keeping the SYSTem:ECHO setting;
 *   (dispatch) SCPI_DispatchEnter does NOT refuse a TCP command whose issuer
 *       is gone: it runs, as on main. Output safety rests on the write binding
 *       alone, which the (b), (write) and (SD reply) cases pin with no input-
 *       side guard in front of them.
 *   (write) WriteBufferFor queues nothing for a connection that is gone,
 *       checked under the write mutex: a close that lands between a caller's
 *       own check and the lock cannot let its bytes into the successor's ring,
 *       and a close after the check leaves them to the deferred reset.
 *   (publication) the accept handler bumps the generation BEFORE publishing
 *       the socket, and ConnIsCurrent loads the socket BEFORE the generation,
 *       so a reader preempted anywhere in either sequence never sees an old
 *       generation current on its successor's socket. srv() below lets a
 *       case preempt at an exact field access.
 *   (c, escape) an unfinished escape sequence is partial input too: it is
 *       cleared with the line, so it cannot eat the next client's first byte.
 *   (SD reply) sd_card_manager_DataReadyCB re-checks the issuing connection
 *       before every write of a chunk, so a close during its retry wait ends
 *       the reply at once and never sends the rest to the successor (the
 *       bench row this answers: B received 3-6 KB of A's file).
 *
 * WHAT IT DOES NOT ESTABLISH: microrl itself (stand-in below), the WINC, the
 * order in which the WINC reports a reset and an accept -- that is hardware.
 * ========================================================================== */
#include "test_framework.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define STUB __attribute__((unused)) static

/* ---- minimal firmware / libscpi types ----------------------------------- */
#define TRUE 1
#define FALSE 0
typedef int scpi_bool_t;
typedef enum { SCPI_RES_OK = 1, SCPI_RES_ERR = -1 } scpi_result_t;
#define SCPI_ERROR_SETTINGS_CONFLICT (-221)
#define SCPI_ERROR_PARAMETER_NOT_ALLOWED (-108)
/* #1401: the real parameter-count predicate SCPI_DispatchEnter calls. A row
 * here carries tag 0 (no SCPI_MAXP), so it never refuses in these cases. */
#include "../../firmware/src/services/SCPI/SCPIGateValue.h"
typedef struct { const char *pattern; int32_t tag; } scpi_command_t;
typedef struct scpi_t {
    void *user_context;
    scpi_bool_t cmd_error;
    struct { const scpi_command_t *cmd; } param_list;
    struct { int numberOfParameters; } parser_state;
    /* #1403's funnel state, read and written by the real SCPI_TransportWrite */
    scpi_bool_t framing_write;
    scpi_bool_t msg_payload;
    scpi_bool_t pending_delimiter;
    unsigned owed_delimiters;
    scpi_bool_t reply_cut;        /* #1689 */
    scpi_bool_t line_open;        /* #1689 (PR #1715 r1): read at a cut */
    scpi_bool_t cut_line_open;    /* #1689 (PR #1715): message-scoped */
    scpi_bool_t cut_after_cr;
    scpi_bool_t cut_eol;
    scpi_bool_t cut_error_owed;
} scpi_t;
#define SCPI_LINE_ENDING "\r\n"
#define SCPI_ERROR_QUERY_ERROR (-400)
typedef size_t (*ScpiTransportWriteFn)(const char *data, size_t len);
typedef bool (*ScpiFramingGateFn)(bool *pCounted);
/* spliced from SCPIInterface.c below; declared here as its header does */
size_t SCPI_TransportWrite(scpi_t *context, ScpiTransportWriteFn writeFn,
                           ScpiFramingGateFn mayFrame,
                           const char *data, size_t len);

#define _USE_ESC_SEQ
typedef struct {
    char escape_seq;
    char escape;
    char lastChar;
    int cmdlen;
    int echoOn;
} microrl_t;
typedef int8_t SOCKET;

/* FreeRTOS + CircularBuffer stand-ins. The ring is MODELLED (gRing below):
 * what is in it when the successor is served is what the successor receives. */
typedef int SemaphoreHandle_t;
typedef int BaseType_t;
typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))   /* 1 kHz tick, as configTICK_RATE_HZ */
#define pdTRUE 1
#define portMAX_DELAY 0xFFFFFFFFu
typedef struct { int unused; } CircularBuf_t;

#define WIFI_RBUFFER_SIZE 699
#define WIFI_WBUFFER_SIZE 1400
#define WIFI_TCP_MAX_IN_FLIGHT 2
#define SOCK_ERR_NO_ERROR 0
#define SOCK_ERR_BUFFER_FULL (-14)   /* socket.h: what a failed recv() request returns */
typedef struct {
    volatile SOCKET clientSocket;
    volatile uint32_t connGeneration;
    volatile uint16_t sessionId;   /* #1492 */
    uint32_t lastActivityTick;
    size_t readBufferLength;
    uint8_t readBuffer[WIFI_RBUFFER_SIZE + 1];
    microrl_t console;
    scpi_t scpiContext;            /* #1713: its error queue is cleared */
    SemaphoreHandle_t wMutex;
    CircularBuf_t wCirbuf;
    bool pendingBufferReset;
    size_t writeBufferLength;
    uint32_t tcpInFlight;
    uint32_t wifiWriteBufferRejectedCalls;
    uint32_t wifiWriteBufferRejectedBytes;
} wifi_tcp_server_clientContext_t;
typedef struct {
    wifi_tcp_server_clientContext_t client;
} wifi_tcp_server_data_t;

static wifi_tcp_server_data_t gServer;

/* Every `gpServerData->field` access in the extracted text goes through srv(),
 * so a test can PREEMPT at an exact access: arm_preempt(n, hook) runs `hook`
 * just before the n-th access from now -- e.g. between two loads, or between
 * two stores, of the connection's (socket, generation) pair. */
static int gAccessCountdown;
static void (*gOnAccess)(void);
static wifi_tcp_server_data_t *srv(void) {
    if (gAccessCountdown > 0 && --gAccessCountdown == 0) {
        void (*h)(void) = gOnAccess;
        gOnAccess = NULL;
        if (h) {
            h();
        }
    }
    return &gServer;
}
static void arm_preempt(int nth, void (*hook)(void)) {
    gOnAccess = hook;
    gAccessCountdown = nth;
}
#define gpServerData (srv())

#define LOG_E(...) ((void) 0)
#define LOG_I(...) ((void) 0)
/* One host thread: a critical section is a no-op here; preemption is modelled
 * by the explicit hooks below, never by interleaving inside one. */
#define taskENTER_CRITICAL() ((void) 0)
#define taskEXIT_CRITICAL() ((void) 0)
#define LOG_E_SESSION(...) ((void) 0)
#define LOG_SESSION_MIDSTREAM_REFUSED 0
#define UNUSED(x) ((void) (x))

/* ---- recorded effects ----------------------------------------------------- */
static char gInserted[256];          /* every char fed to the console */
static size_t gInsertedLen;
static int gConsoleInits;
static int gWrites;                  /* CircularBuf_AddBytes calls (bytes queued) */
static char gRing[8192];             /* the client's TX ring, modelled */
static size_t gRingLen;
static size_t gRingCap;
static bool gMutexHeld;
static int gDelays, gAborts;
static int gRetryEntries;            /* SCPI_WriteWithRetry entered */
static int gRecvArms;
static void (*gOnRecv)(void);        /* #1733: runs inside the next recv() */
static void (*gOnRecvEvery)(void);   /* #1733: runs inside every recv() */
static int16_t gRecvRc;              /* #1733: what the next recv() returns */
static int gCloses;                  /* #1733: wifi_tcp_server_CloseClientSocket calls */
/* #1428 r4: the re-arm mailbox's state (file statics in wifi_tcp_server.c,
 * declared here because only the functions are extracted). */
static volatile bool gRearmPending = false;
static volatile uint32_t gRearmGeneration = 0;
static int gUncountedCalls, gGatedCalls, gErrorPushes;
static bool gUncountedAnswer;

/* A hook run when the console completes a line: the test injects the close
 * (and an accept) at exactly that point, as the WINC driver task can. */
static void (*gOnLine)(void);

/* Close points the WINC driver task can take, armed one-shot by a test. */
static void (*gOnTake)(void);        /* just before a writer gets wMutex */
static void (*gOnAdd)(void);         /* after a writer's check, under wMutex */
static void (*gOnDelay)(void);       /* during the SD reply's retry wait */

static void ring_reset(void) { gRingLen = 0; }

void wifi_tcp_server_PublishAccepted(SOCKET sock);   /* extracted, below */
static uint16_t socketDaqifiSessionId(SOCKET s) { (void) s; return 1; }   /* #1492 */

static void close_client(void) {
    /* CloseClientSocket: the ring is reset now if wMutex is free, else
     * deferred to the next holder (pendingBufferReset). */
    gServer.client.clientSocket = -1;
    if (!gMutexHeld) {
        ring_reset();
        gServer.client.pendingBufferReset = false;
    } else {
        gServer.client.pendingBufferReset = true;
    }
}

static void close_and_accept_successor(void) {
    close_client();
    /* SOCKET_MSG_ACCEPT: the REAL publication, in production's order. */
    wifi_tcp_server_PublishAccepted(1);
}

static void fire(void (**hook)(void)) {
    void (*h)(void) = *hook;
    *hook = NULL;
    if (h) {
        h();
    }
}

/* ---- stand-ins ------------------------------------------------------------- */
STUB BaseType_t xSemaphoreTake(SemaphoreHandle_t m, uint32_t t) {
    (void) m; (void) t;
    fire(&gOnTake);
    gMutexHeld = true;
    return pdTRUE;
}
STUB BaseType_t xSemaphoreGive(SemaphoreHandle_t m) { (void) m; gMutexHeld = false; return pdTRUE; }
STUB size_t CircularBuf_NumBytesFree(CircularBuf_t *b) { (void) b; return gRingCap - gRingLen; }
STUB size_t CircularBuf_NumBytesAvailable(CircularBuf_t *b) { (void) b; return gRingLen; }
STUB void CircularBuf_Reset(CircularBuf_t *b) { (void) b; ring_reset(); }
STUB size_t CircularBuf_AddBytes(CircularBuf_t *b, const uint8_t *d, size_t n) {
    (void) b;
    gWrites++;
    memcpy(gRing + gRingLen, d, n);
    gRingLen += n;
    fire(&gOnAdd);
    return n;
}
STUB void ResetInflightRing(void) { }
/* Sends nothing by default: the ring keeps it, so a case can read what a
 * successor would be served. #1718: with gTxSends set, a call with a send slot
 * free sends up to one WIFI_WBUFFER_SIZE and the host reads it at once (the
 * completion frees the slot again). gTransmits counts the calls. */
static bool gTxSends;
static int gTransmits;
static size_t gSentBytes;
STUB void wifi_tcp_server_TransmitBufferedData(void) {
    gTransmits++;
    if (gTxSends && gServer.client.tcpInFlight < WIFI_TCP_MAX_IN_FLIGHT) {
        size_t n = (gRingLen < WIFI_WBUFFER_SIZE) ? gRingLen : WIFI_WBUFFER_SIZE;
        memmove(gRing, gRing + n, gRingLen - n);
        gRingLen -= n;
        gSentBytes += n;
    }
}
STUB size_t SCPI_WriteWithRetry(size_t (*fn)(const char *, size_t),
                                const char *data, size_t len) {
    gRetryEntries++;
    return fn(data, len);
}
/* #1003/#1010 (merged in from main, #1115): SCPI_TCP_Write flushes a pending
 * compound-message ';' through the same writer as the reply, then records
 * whether the line is left open. Modelled: the ';' goes out through `fn`
 * exactly as the reply does, so a writer that is not ExecWrite is visible. */
static bool gPendingDelim;           /* a ';' armed by libscpi, not yet written */
static int gLineTracks;
STUB size_t SCPI_FlushPendingDelimiter(scpi_t *c,
                                       size_t (*fn)(const char *, size_t),
                                       size_t len) {
    (void) c; (void) len;
    if (!gPendingDelim) {
        return 0;
    }
    gPendingDelim = false;
    return fn(";", 1);
}
/* #1689: the funnel asks how long the owed separator is, to tell a short
 * separator write from a full one; modelled from the same flag as above. */
STUB size_t SCPI_PendingDelimiterLen(const scpi_t *c) {
    (void) c;
    return gPendingDelim ? 1u : 0u;
}
/* #1689: a short write cuts the reply. Nothing here writes short (the ring
 * accepts everything), so a call is a scaffold failure worth seeing. */
/* #1689 (PR #1715 option C): the line-end branch asks this; nothing here
 * sets cut_eol, so it is never reached (test_1003 pins it). */
STUB bool SCPI_ReplyIssuerLive(const scpi_t *c) { (void) c; return true; }
static int gReplyCuts;
STUB bool SCPI_IsLineEndOnly(const char *d, size_t n) { (void) d; (void) n; return false; }
STUB void SCPI_ReplyCutLoss(scpi_t *c) { (void) c; }
STUB void SCPI_ReplyCut(scpi_t *c, bool lineOpen, bool lineEndOnly) {
    (void) lineOpen;
    (void) lineEndOnly;
    c->reply_cut = TRUE;
    gReplyCuts++;
}
STUB void SCPI_TrackLineOpen(scpi_t *c, const char *data, size_t len,
                             scpi_bool_t delimiterFlushed) {
    (void) c; (void) data; (void) len; (void) delimiterFlushed;
    gLineTracks++;
}
/* #1403: the WiFi framing gate. No stream is armed in these cases, so framing
 * may go out; the funnel's drop branch is #1416's to test, not this file's. */
STUB bool Streaming_BeginWifiFraming(bool *pCounted) { *pCounted = false; return true; }
STUB void Streaming_ExitGatedCommand(void) { }
STUB int16_t recv(int8_t sock, void *buf, uint16_t len, uint32_t timeout) {
    (void) sock; (void) buf; (void) len; (void) timeout;
    gRecvArms++;
    fire(&gOnRecv);
    if (gOnRecvEvery) gOnRecvEvery();
    return gRecvRc;
}
/* #1733: the close a failed re-arm makes. Production's CloseClientSocket
 * shuts the socket and clears the slot and buffers; modelled by close_client. */
static void (*gOnClose)(void);        /* #1733: at each close, before it */
STUB void wifi_tcp_server_CloseClientSocket(void) {
    gCloses++;
    fire(&gOnClose);
    close_client();
}
STUB void microrl_set_echo(microrl_t *c, int echoOn) { c->echoOn = echoOn; }
static char gLine[64];               /* the line the console is building */
static char gLastLine[64];           /* the last line completed by CR */
static char gHist[64];               /* the history ring, one entry deep */
/* As the real microrl_init: the line, history and echo are reset, the escape
 * parser is NOT (microrl.c microrl_init touches neither escape nor
 * escape_seq). */
STUB void ConsoleInit(void) {
    gConsoleInits++;
    gServer.client.console.cmdlen = 0;
    gServer.client.console.echoOn = 0;
    gLine[0] = '\0';
    gHist[0] = '\0';
}
/* As the real microrl_clear_history (pinned on the real microrl.c by
 * test_1265_microrl_line_done.c): the history only. */
STUB void microrl_clear_history(microrl_t *c) {
    (void) c;
    gHist[0] = '\0';
}
STUB void microrl_insert_char(microrl_t *c, int ch) {
    if (gInsertedLen + 1 < sizeof gInserted) {
        gInserted[gInsertedLen++] = (char) ch;
        gInserted[gInsertedLen] = '\0';
    }
    if (c->escape) {                 /* microrl escape_process: ESC '[' x */
        if (ch == '[') {
            c->escape_seq = 1;
        } else {
            if (c->escape_seq && ch == 'A') {   /* up-arrow: recall history */
                memcpy(gLine, gHist, sizeof gLine);
                c->cmdlen = (int) strlen(gLine);
            }
            c->escape = 0;           /* the char is consumed by the sequence */
            c->escape_seq = 0;
        }
        return;
    }
    if (ch == 27) {
        c->escape = 1;
        return;
    }
    if (ch == '\r') {
        memcpy(gLastLine, gLine, sizeof gLine);
        if (gLine[0] != '\0') {
            memcpy(gHist, gLine, sizeof gLine);
        }
        c->cmdlen = 0;
        gLine[0] = '\0';
        if (gOnLine) {
            gOnLine();
        }
    } else {
        if (c->cmdlen + 1 < (int) sizeof gLine) {
            gLine[c->cmdlen] = (char) ch;
            gLine[c->cmdlen + 1] = '\0';
        }
        c->cmdlen++;
    }
}
STUB bool SCPI_DispatchUncounted(const scpi_t *context) {
    (void) context;
    gUncountedCalls++;
    return gUncountedAnswer;
}
STUB bool Streaming_TryEnterGatedCommand(void) { gGatedCalls++; return true; }
STUB void Streaming_NoteMidStreamRefusal(void) { }
/* #1713: the TCP context's error queue, reduced to its length. */
static int gQueueLen;
static int gClears;
static const scpi_t *gClearedCtx;
static size_t gClearAtInserted;
STUB void SCPI_ErrorPush(scpi_t *context, int err) { (void) context; (void) err; gErrorPushes++; gQueueLen++; }
STUB void SCPI_ErrorClear(scpi_t *c) {
    gClears++;
    gClearedCtx = c;
    gClearAtInserted = gInsertedLen;   /* how much input had reached the console */
    gQueueLen = 0;
}

/* SD reply (app_freertos.c) stand-ins */
typedef enum { SD_CARD_MANAGER_MODE_READ = 2, SD_CARD_MANAGER_MODE_LIST_DIRECTORY = 4 } sd_card_manager_mode_t;
typedef enum { SD_CARD_REPLY_USB = 0, SD_CARD_REPLY_WIFI_TCP = 1 } sd_card_manager_reply_target_t;
typedef struct {
    sd_card_manager_reply_target_t replyTarget;
    uint32_t replyGeneration;
} sd_card_manager_settings_t;
#define BOARDRUNTIME_SD_CARD_SETTINGS 9
#define USB_TRANSFER_CHUNK_SIZE 4000u
#define USB_TRANSFER_MAX_RETRIES 10000u
static sd_card_manager_settings_t gSdSet;
STUB void *BoardRunTimeConfig_Get(int which) { (void) which; return &gSdSet; }
STUB bool sd_card_manager_UsbReplyAbandoned(void) { return false; }
STUB void sd_card_manager_AbortTransfer(void) { gAborts++; }
STUB size_t UsbCdc_WriteToBufferUnless(const char *d, size_t n, bool (*f)(void)) {
    (void) d; (void) f; return n;
}
STUB void vTaskDelay(uint32_t ticks) { (void) ticks; gDelays++; fire(&gOnDelay); }
static TickType_t gNow = 1234u;     /* #1733: the cases move the clock */
STUB uint32_t xTaskGetTickCount(void) { return gNow; }

/* the statics the extracted functions share (wifi_tcp_server.c) */
static uint32_t gExecGeneration = 0;
static uint8_t gRxProcessBuffer[WIFI_RBUFFER_SIZE];
static uint32_t gConsoleGeneration = 0;
/* #1399: the listing framing word the extracted DataReadyCB records
 * (app_freertos.c), and the helper it records it with. */
#include "../../firmware/src/Util/SdReplyFraming.h"
static volatile uint32_t gSdReplyFraming = 0u;
static volatile uint32_t gSdReplyFramingClosed = 0u;

/* ======================= REAL TEXT, extracted verbatim ===================== */
/*@@FUNCS@@*/

/* ============================== the cases ================================== */
static scpi_t gTcpCtx;
static scpi_t gUsbCtx;
static const scpi_command_t gCmd = { "*ESE" };

static void reset(void) {
    memset(&gServer, 0, sizeof gServer);
    gTcpCtx.framing_write = gTcpCtx.msg_payload = FALSE;
    gTcpCtx.pending_delimiter = FALSE;
    gTcpCtx.owed_delimiters = 0;
    gTcpCtx.reply_cut = FALSE;       /* #1689: SCPI_Parse resets it per message */
    gReplyCuts = 0;
    gServer.client.clientSocket = 1;
    gServer.client.connGeneration = 7;
    gConsoleGeneration = 7;          /* the console already serves generation 7 */
    gExecGeneration = 0;
    gInsertedLen = 0; gInserted[0] = '\0';
    gConsoleInits = gWrites = gRetryEntries = gRecvArms = 0;
    gRecvRc = SOCK_ERR_NO_ERROR;
    gCloses = 0;
    gOnRecv = NULL;
    gOnRecvEvery = NULL;
    gOnClose = NULL;
    gNow = 1234u;
    gRearmFailures = 0;
    gRearmRetryGeneration = 0;
    gRearmFailedAt = 0;
    gRearmPending = false;
    gRearmGeneration = 0;
    gRingLen = 0;
    gRingCap = 4096;
    gTxSends = false;
    gTransmits = 0;
    gSentBytes = 0;
    gPendingDelim = false;
    gLineTracks = 0;
    gMutexHeld = false;
    gDelays = gAborts = 0;
    gOnTake = gOnAdd = gOnDelay = NULL;
    gOnAccess = NULL;
    gAccessCountdown = 0;
    gLine[0] = gLastLine[0] = gHist[0] = '\0';
    gSdSet.replyTarget = SD_CARD_REPLY_WIFI_TCP;
    gSdSet.replyGeneration = 7;
    gSdReplyFraming = 3u << SD_REPLY_FRAMING_GEN_SHIFT;   /* listing gen 3 */
    gSdReplyFramingClosed = 0u;
    gUncountedCalls = gGatedCalls = gErrorPushes = 0;
    gQueueLen = gClears = 0;
    gClearedCtx = NULL;
    gClearAtInserted = SIZE_MAX;
    gUncountedAnswer = false;
    gOnLine = NULL;
    gTcpCtx.user_context = &gServer.client;
    gTcpCtx.cmd_error = FALSE;
    gTcpCtx.param_list.cmd = &gCmd;
    gUsbCtx.user_context = NULL;
    gUsbCtx.cmd_error = FALSE;
    gUsbCtx.param_list.cmd = &gCmd;
}

static void receive(const char *chunk) {
    size_t n = strlen(chunk);
    memcpy(gServer.client.readBuffer, chunk, n);
    gServer.client.readBufferLength = n;
    wifi_tcp_server_ProcessReceivedBuff();
}

/* (a) */
/* Line 1 closes A and accepts B; every later line of A's chunk then runs and
 * replies + echoes, as its own execution would. */
static int gLinesSeen;
static void close_first_then_reply(void) {
    if (gLinesSeen++ == 0) {
        close_and_accept_successor();
        return;
    }
    microrl_echo(&gServer.client.console, 5, "hello");
    SCPI_TCP_Write(&gTcpCtx, "reply", 5);
}

TEST(the_rest_of_a_closed_clients_chunk_runs_and_reaches_nobody) {
    reset();
    gLinesSeen = 0;
    gOnLine = close_first_then_reply;          /* closed while line 1 runs */
    receive("*ESE 1\r*ESE 77\r*IDN?\r");
    ASSERT_TRUE(strcmp(gInserted, "*ESE 1\r*ESE 77\r*IDN?\r") == 0);
    ASSERT_EQ(gLinesSeen, 3);                   /* every line of A's ran */
    ASSERT_EQ(gWrites, 0);                      /* ...and wrote nothing for B */
    ASSERT_EQ(gRingLen, 0u);
}

TEST(a_whole_chunk_is_fed_while_its_client_stays) {
    reset();
    receive("*ESE 1\r*ESE 77\r");
    ASSERT_TRUE(strcmp(gInserted, "*ESE 1\r*ESE 77\r") == 0);
    /* #1428 r4: WifiTask REQUESTS the re-arm (before the chunk ran) and does
     * not call recv() itself; the WINC task's service performs it. */
    ASSERT_EQ(gRecvArms, 0);
    ASSERT_TRUE(wifi_tcp_server_RearmPending());
    ASSERT_EQ(gRearmGeneration, 7u);
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 1);
    ASSERT_TRUE(!wifi_tcp_server_RearmPending());
}

/* #1428 r4, coordinator note 1: one slot, the LATEST request wins. A request
 * for A's generation, a reconnect, and a request for B's -- serviced once --
 * arm exactly one receive, on B; a second service arms nothing more. */
TEST(two_requests_across_a_reconnect_arm_once_on_the_current_generation) {
    reset();
    receive("*ESE 1\r");                         /* A (generation 7) asks */
    close_and_accept_successor();                 /* B takes the slot */
    uint32_t genB = gServer.client.connGeneration;
    ASSERT_TRUE(genB != 7u);
    receive("*IDN?\r");                          /* B asks */
    ASSERT_EQ(gRecvArms, 0);
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 1);                      /* one arm, and for B: A's
                                                     request would be refused */
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 1);                      /* the slot was emptied */
}

/* A request whose connection was replaced before the WINC task got to it
 * arms nothing -- it would arm the successor with no request of its own. */
TEST(a_request_for_a_replaced_connection_arms_nothing) {
    reset();
    receive("*ESE 1\r");                         /* A asks */
    close_and_accept_successor();                 /* B, which has not asked */
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 0);
    ASSERT_TRUE(!wifi_tcp_server_RearmPending());
}

/* A request whose connection closed, with nobody after it, arms nothing. */
TEST(a_request_for_a_closed_connection_arms_nothing) {
    reset();
    receive("*ESE 1\r");
    close_client();
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 0);
}

/* #1428 r5 (audit r4, blind H2): a request posted, then -- before the WINC
 * task services it -- a delivery for the same connection lands (an adopted
 * client's first chunk). Arming over it would let the next receive overwrite
 * it, so the service arms nothing; consuming the chunk posts a fresh request,
 * and that one arms. */
TEST(a_delivery_waiting_at_service_time_is_not_armed_over) {
    reset();
    receive("*ESE 1\r");                         /* request posted */
    memcpy(gServer.client.readBuffer, "*IDN?\r", 6);
    gServer.client.readBufferLength = 6;          /* the RECV callback, WINC task */
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 0);
    ASSERT_EQ((int)gServer.client.readBufferLength, 6);
    wifi_tcp_server_ProcessReceivedBuff();        /* WifiTask consumes it */
    ASSERT_TRUE(wifi_tcp_server_RearmPending());
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 1);
}

/* #1733: the WINC task's loop, for `ms` milliseconds: it comes back at least
 * every DAQIFI_WINC_READY_PEND_MS (10 ms) and calls the service each pass. */
static void winc_task_runs(unsigned ms) {
    for (unsigned t = 0; t < ms; t += 10u) {
        gNow += 10u;
        wifi_tcp_server_ServiceRearm();
    }
}

/* #1733: the WiFi module refused the re-arm (a zero grant: no TX buffer at that
 * moment). The patched recv() cleared the pending flag, so the service tries
 * again REARM_RETRY_MS later, and keeps the client when that try succeeds. */
TEST(a_refused_rearm_is_retried_and_its_client_kept) {
    reset();
    receive("*ESE 1\r");
    gRecvRc = SOCK_ERR_BUFFER_FULL;
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 1);
    ASSERT_EQ(gCloses, 0);
    ASSERT_TRUE(wifi_tcp_server_RearmPending());   /* the idle gate must not pace */
    gRecvRc = SOCK_ERR_NO_ERROR;
    winc_task_runs(REARM_RETRY_MS + 10u);
    ASSERT_EQ(gRecvArms, 2);
    ASSERT_EQ(gCloses, 0);
    ASSERT_TRUE(wifi_tcp_server_ConnIsCurrent(7u));
    ASSERT_TRUE(!wifi_tcp_server_RearmPending());
    winc_task_runs(1000u);
    ASSERT_EQ(gRecvArms, 2);                       /* armed: nothing more */
}

/* #1733 r4: any other recv() failure (SOCK_ERR_INVALID from the patched
 * recv(): the request may or may not have reached the module, and the
 * socket's pending flag is still set) is not retried -- a retry would send
 * nothing and report success, leaving the client deaf. It closes at once. */
TEST(a_rearm_failure_that_is_not_a_refusal_closes_the_client_at_once) {
    reset();
    receive("*ESE 1\r");
    gRecvRc = -9;                                  /* SOCK_ERR_INVALID */
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 1);
    ASSERT_EQ(gCloses, 1);
    ASSERT_TRUE(!wifi_tcp_server_ConnIsCurrent(7u));
    ASSERT_TRUE(!wifi_tcp_server_RearmPending());
    gRecvRc = SOCK_ERR_NO_ERROR;
    winc_task_runs(1000u);
    ASSERT_EQ(gRecvArms, 1);                       /* never retried */
}

/* ...and not before the spacing has run. */
TEST(a_retry_waits_its_spacing) {
    reset();
    receive("*ESE 1\r");
    gRecvRc = SOCK_ERR_BUFFER_FULL;
    wifi_tcp_server_ServiceRearm();
    winc_task_runs(REARM_RETRY_MS - 10u);
    ASSERT_EQ(gRecvArms, 1);
    winc_task_runs(20u);
    ASSERT_EQ(gRecvArms, 2);
}

/* REARM_MAX_TRIES refusals in a row close the client, once: it then sees its
 * connection end and can reconnect (and send STOP). */
TEST(refusals_up_to_the_bound_close_the_client) {
    reset();
    receive("*ESE 1\r");
    gRecvRc = SOCK_ERR_BUFFER_FULL;
    wifi_tcp_server_ServiceRearm();
    winc_task_runs(5000u);
    ASSERT_EQ(gRecvArms, (int)REARM_MAX_TRIES);
    ASSERT_EQ(gCloses, 1);
    ASSERT_TRUE(!wifi_tcp_server_ConnIsCurrent(7u));
    ASSERT_TRUE(!wifi_tcp_server_RearmPending());
}

/* A success resets the count, so separate brief refusals never add up to a
 * close. Two runs of REARM_MAX_TRIES - 1 refusals, a success between them. */
static int gFailRun;
static void fail_then_succeed(void) {
    if (--gFailRun == 0) gRecvRc = SOCK_ERR_NO_ERROR;
}
TEST(a_success_resets_the_refusal_count) {
    reset();
    for (int round = 0; round < 2; ++round) {
        receive("*ESE 1\r");
        gRecvRc = SOCK_ERR_BUFFER_FULL;
        gFailRun = (int)REARM_MAX_TRIES;       /* tries 1..MAX-1 refused, MAX succeeds */
        gOnRecvEvery = fail_then_succeed;
        wifi_tcp_server_ServiceRearm();
        winc_task_runs(3000u);
        gOnRecvEvery = NULL;
        ASSERT_EQ(gCloses, 0);
    }
    ASSERT_EQ(gRecvArms, 2 * (int)REARM_MAX_TRIES);
    ASSERT_TRUE(wifi_tcp_server_ConnIsCurrent(7u));
}

/* The retries alone never reach the zero-grant backstop (wifi_manager.c
 * MaybeResetWincForZeroGrants: a WINC reset at WINC_ZERO_GRANT_MIN zero grants,
 * measured against the oldest of snapshots WINC_ZERO_GRANT_SLOT_MS apart, so
 * over a window of up to WINDOW + SLOT). Every try is refused, for client after
 * client accepted back to back, and each client's close at the bound counts as
 * one more zero grant (its shutdown() needs the same TX buffers). No window of
 * WINDOW + SLOT holds WINC_ZERO_GRANT_MIN of them. */
static TickType_t gTryAt[512];
static int gTries;
static void note_try(void) { if (gTries < 512) gTryAt[gTries++] = gNow; }
static void note_close(void) { note_try(); gOnClose = note_close; }
TEST(the_retries_alone_never_reach_the_zero_grant_backstop) {
    reset();
    gTries = 0;
    gRecvRc = SOCK_ERR_BUFFER_FULL;
    gOnRecvEvery = note_try;
    gOnClose = note_close;
    for (int client = 0; client < 12; ++client) {
        if (client > 0) {
            close_and_accept_successor();      /* the next client, at once */
        }
        receive("*ESE 1\r");
        wifi_tcp_server_ServiceRearm();
        for (int t = 0; t < 1000 && gCloses == client; ++t) {   /* <= 10 s each */
            gNow += 10u;
            wifi_tcp_server_ServiceRearm();
        }
    }
    gOnRecvEvery = NULL;
    gOnClose = NULL;
    ASSERT_EQ(gCloses, 12);
    ASSERT_EQ(gTries, 12 * ((int)REARM_MAX_TRIES + 1));
    int worst = 0;
    for (int a = 0; a < gTries; ++a) {
        int n = 0;
        for (int b = a; b < gTries &&
             gTryAt[b] - gTryAt[a] < WINC_ZERO_GRANT_WINDOW_MS + WINC_ZERO_GRANT_SLOT_MS; ++b) n++;
        if (n > worst) worst = n;
    }
    printf("  backstop pin: worst %d zero grants in any %u ms (reset at %u)\n",
           worst, (unsigned)(WINC_ZERO_GRANT_WINDOW_MS + WINC_ZERO_GRANT_SLOT_MS),
           (unsigned)WINC_ZERO_GRANT_MIN);
    ASSERT_TRUE(worst < (int)WINC_ZERO_GRANT_MIN);
}

/* A retry whose connection was closed meanwhile arms nothing and closes
 * nothing; nor does one for a connection replaced by a new client. */
TEST(a_retry_for_a_gone_connection_arms_and_closes_nothing) {
    reset();
    receive("*ESE 1\r");
    gRecvRc = SOCK_ERR_BUFFER_FULL;
    wifi_tcp_server_ServiceRearm();
    close_and_accept_successor();              /* B, which has not asked */
    winc_task_runs(1000u);
    ASSERT_EQ(gRecvArms, 1);
    ASSERT_EQ(gCloses, 0);
    ASSERT_TRUE(!wifi_tcp_server_RearmPending());
}

/* A recv() refused because the connection was closed during it (socket -1)
 * closes nothing more -- not even when it is the try that reaches the bound. */
static void close_at_the_last_try(void) {
    if (--gFailRun == 0) close_client();
}
TEST(a_rearm_refused_after_its_client_closed_closes_nothing_more) {
    reset();
    receive("*ESE 1\r");
    gRecvRc = SOCK_ERR_BUFFER_FULL;
    gFailRun = (int)REARM_MAX_TRIES;
    gOnRecvEvery = close_at_the_last_try;
    wifi_tcp_server_ServiceRearm();
    winc_task_runs(3000u);
    gOnRecvEvery = NULL;
    ASSERT_EQ(gRecvArms, (int)REARM_MAX_TRIES);
    ASSERT_EQ(gCloses, 0);
    ASSERT_TRUE(!wifi_tcp_server_RearmPending());
}

/* ...and a successful re-arm keeps its client. */
TEST(a_successful_rearm_keeps_its_client) {
    reset();
    receive("*ESE 1\r");
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 1);
    ASSERT_EQ(gCloses, 0);
    ASSERT_TRUE(wifi_tcp_server_ConnIsCurrent(7u));
}

/* No request, no arm: the service is not a second, unconditional re-arm. */
TEST(no_request_no_arm) {
    reset();
    wifi_tcp_server_ServiceRearm();
    ASSERT_EQ(gRecvArms, 0);
}

/* (b) */
static void close_then_echo_and_reply(void) {
    close_and_accept_successor();
    microrl_echo(&gServer.client.console, 5, "hello");
    SCPI_TCP_Write(&gTcpCtx, "reply", 5);
}

TEST(no_reply_or_echo_reaches_the_successor_of_a_closed_issuer) {
    reset();
    gOnLine = close_then_echo_and_reply;
    receive("*IDN?\r");
    ASSERT_EQ(gWrites, 0);
    ASSERT_EQ(gRingLen, 0u);
}

/* The close lands INSIDE the reply's write -- after SCPI_TCP_Write's own
 * issuer check passed, just before the write takes wMutex: only ExecWrite's
 * binding stands between the reply and the successor. */
TEST(a_reply_whose_issuer_closes_inside_the_write_reaches_nobody) {
    reset();
    gExecGeneration = 7;
    gOnTake = close_and_accept_successor;
    SCPI_TCP_Write(&gTcpCtx, "reply", 5);
    ASSERT_EQ(gServer.client.clientSocket, 1);  /* B accepted meanwhile */
    ASSERT_EQ(gRingLen, 0u);                    /* and got none of A's reply */
}

/* Merged with #1115: the compound ';' is flushed AHEAD of the reply, so a
 * close landing inside THAT write is the first one the successor could see. */
TEST(a_pending_delimiter_whose_issuer_closes_inside_the_flush_reaches_nobody) {
    reset();
    gExecGeneration = 7;
    gPendingDelim = true;
    gOnTake = close_and_accept_successor;      /* inside the flush's write */
    SCPI_TCP_Write(&gTcpCtx, "reply", 5);
    ASSERT_EQ(gServer.client.clientSocket, 1);  /* B accepted meanwhile */
    ASSERT_EQ(gRingLen, 0u);                    /* and got neither ';' nor reply */
}

/* #1403 merged in: a ';' OWED from a framing write dropped mid-stream goes
 * out ahead of the message's next write, through the same writer -- so it too
 * is command output the successor must never see. */
TEST(an_owed_delimiter_whose_issuer_closes_inside_its_write_reaches_nobody) {
    reset();
    gExecGeneration = 7;
    gTcpCtx.owed_delimiters = 1;
    gOnTake = close_and_accept_successor;      /* inside the owed ';' write */
    SCPI_TCP_Write(&gTcpCtx, "reply", 5);
    ASSERT_EQ(gServer.client.clientSocket, 1);  /* B accepted meanwhile */
    ASSERT_EQ(gRingLen, 0u);                    /* and got neither ';' nor reply */
}

TEST(a_live_issuers_pending_delimiter_precedes_its_reply) {
    reset();
    gExecGeneration = 7;
    gPendingDelim = true;
    SCPI_TCP_Write(&gTcpCtx, "reply", 5);
    ASSERT_TRUE(gRingLen == 6 && memcmp(gRing, ";reply", 6) == 0);
    ASSERT_EQ(gLineTracks, 1);
}

TEST(a_closed_issuer_does_not_enter_the_write_retry_loop) {
    reset();
    gOnLine = close_then_echo_and_reply;
    receive("*IDN?\r");
    ASSERT_EQ(gRetryEntries, 0);
}

static void reply_while_live(void) {
    SCPI_TCP_Write(&gTcpCtx, "reply", 5);
}

TEST(a_live_issuer_gets_its_reply) {
    reset();
    gOnLine = reply_while_live;
    receive("*IDN?\r");
    ASSERT_EQ(gWrites, 1);
    ASSERT_TRUE(gRingLen == 5 && memcmp(gRing, "reply", 5) == 0);
}

/* (c) */
TEST(a_partial_line_from_a_closed_client_is_discarded_for_the_next) {
    reset();
    receive("*ES");                             /* generation 7 leaves it half-typed */
    gServer.client.console.echoOn = -1;         /* SYSTem:ECHO -1 was set */
    close_and_accept_successor();               /* generation 8 */
    receive("*ESE?\r");
    ASSERT_EQ(gConsoleInits, 1);
    ASSERT_EQ(gServer.client.console.echoOn, -1);   /* the setting survives */
}

/* (c, history, #1411) the next client's up-arrow recalls nothing of the
 * closed client's, even when that client closed at a clean line boundary */
TEST(a_clean_line_boundary_still_forgets_the_closed_clients_history) {
    reset();
    gServer.client.console.echoOn = -1;      /* SYSTem:ECHO -1, set by A */
    receive("*ESE 1\r");
    close_and_accept_successor();
    receive("\x1b[A\r");                    /* B: up-arrow, then CR */
    ASSERT_TRUE(strcmp(gLastLine, "") == 0);
    ASSERT_EQ(gServer.client.console.echoOn, -1);   /* the setting survives */
    /* ...and ONLY the history: no full reset, so B's echo is byte-identical */
    ASSERT_EQ(gConsoleInits, 0);
}

/* (e, #1713) a new connection starts with an empty SCPI error queue: what
 * the closed client left there is nobody's to read. The TCP context's own
 * queue -- USB has its own and this path never touches it. */
TEST(a_new_connection_starts_with_an_empty_error_queue) {
    reset();
    receive("*ESE 1\r");                    /* generation 7 */
    gQueueLen = 1;                           /* ...left an error queued */
    close_and_accept_successor();            /* generation 8 */
    receive("*ESE?\r");
    ASSERT_EQ(gClears, 1);
    ASSERT_TRUE(gClearedCtx == &gServer.client.scpiContext);
    ASSERT_EQ(gQueueLen, 0);
}

/* ...cleared before the new client's first command runs, so an error that
 * command raises is kept. */
static void push_a_command_error(void) {
    SCPI_ErrorPush(&gServer.client.scpiContext, -113);
}
TEST(the_clear_runs_before_the_new_clients_first_command) {
    reset();
    receive("*ESE 1\r");
    const size_t before = gInsertedLen;
    gQueueLen = 1;
    close_and_accept_successor();
    gOnLine = push_a_command_error;          /* B's first command fails */
    receive("NOSUCH\r");
    ASSERT_EQ(gClearAtInserted, before);     /* none of B's bytes yet */
    ASSERT_EQ(gQueueLen, 1);                 /* B's own error survives */
}

TEST(a_live_client_keeps_its_error_queue) {
    reset();
    receive("*ESE 1\r");
    gQueueLen = 1;
    receive("*ESE?\r");                     /* same connection */
    ASSERT_EQ(gClears, 0);
    ASSERT_EQ(gQueueLen, 1);
}

TEST(a_live_client_keeps_its_own_history) {
    reset();
    receive("*ESE 1\r");
    receive("\x1b[A\r");                    /* same connection, next chunk */
    ASSERT_TRUE(strcmp(gLastLine, "*ESE 1") == 0);
    ASSERT_EQ(gConsoleInits, 0);
}

/* the dispatch refusal */
TEST(a_tcp_command_whose_issuer_is_gone_runs_as_on_main) {
    reset();
    gUncountedAnswer = true;
    gExecGeneration = 7;
    close_and_accept_successor();
    ASSERT_EQ(SCPI_DispatchEnter(&gTcpCtx), TRUE);
    ASSERT_EQ(gTcpCtx.cmd_error, FALSE);
}

TEST(a_tcp_command_from_a_live_issuer_is_dispatched) {
    reset();
    gExecGeneration = 7;
    ASSERT_EQ(SCPI_DispatchEnter(&gTcpCtx), TRUE);
    ASSERT_EQ(gTcpCtx.cmd_error, FALSE);
}

TEST(a_usb_command_is_never_refused_for_the_tcp_issuer) {
    reset();
    gExecGeneration = 7;
    close_and_accept_successor();
    ASSERT_EQ(SCPI_DispatchEnter(&gUsbCtx), TRUE);
    ASSERT_EQ(gUsbCtx.cmd_error, FALSE);
}

/* (write) what the successor receives: its first flush takes wMutex and
 * drains a deferred reset before sending anything. */
static size_t served_to_successor(void) {
    xSemaphoreTake(gpServerData->client.wMutex, portMAX_DELAY);
    DrainPendingBufferReset();
    size_t n = gRingLen;
    xSemaphoreGive(gpServerData->client.wMutex);
    return n;
}

TEST(a_write_for_a_connection_closed_before_the_lock_queues_nothing) {
    reset();
    gOnTake = close_and_accept_successor;       /* after the caller's check */
    ASSERT_EQ(wifi_tcp_server_WriteBufferFor(7, "AAAA", 4), 0u);
    ASSERT_EQ(gWrites, 0);
    ASSERT_EQ(served_to_successor(), 0u);
}

TEST(a_write_whose_connection_closes_after_the_check_never_reaches_the_successor) {
    reset();
    gOnAdd = close_and_accept_successor;        /* close preempts under wMutex */
    (void) wifi_tcp_server_WriteBufferFor(7, "AAAA", 4);
    ASSERT_EQ(served_to_successor(), 0u);
}

TEST(a_write_for_the_live_connection_is_queued) {
    reset();
    ASSERT_EQ(wifi_tcp_server_WriteBufferFor(7, "AAAA", 4), 4u);
    ASSERT_EQ(served_to_successor(), 4u);
}

TEST(the_device_wide_stream_writes_to_whoever_holds_the_slot) {
    reset();
    close_and_accept_successor();
    ASSERT_EQ(wifi_tcp_server_WriteBuffer("SSSS", 4), 4u);
    ASSERT_EQ(served_to_successor(), 4u);
}

/* (SD reply) A 3000 B chunk; the ring holds one 1024 B write, then is full. */
static uint8_t gFile[3000];

TEST(an_sd_reply_ends_at_once_when_its_connection_closes_during_a_retry) {
    reset();
    memset(gFile, 'A', sizeof gFile);
    gRingCap = 1024;
    gOnDelay = close_and_accept_successor;      /* RST + accept while it waits */
    ASSERT_EQ(sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ, gFile, sizeof gFile),
              1024u);
    ASSERT_EQ(gAborts, 1);
    ASSERT_TRUE(gDelays <= 2);                  /* not the 10 s retry budget */
    ASSERT_EQ(served_to_successor(), 0u);
}

TEST(an_sd_chunk_written_as_its_connection_closes_is_not_queued_for_the_successor) {
    reset();
    memset(gFile, 'A', sizeof gFile);
    gOnTake = close_and_accept_successor;       /* between the loop's check and the lock */
    (void) sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ, gFile, sizeof gFile);
    ASSERT_EQ(served_to_successor(), 0u);
    ASSERT_EQ(gAborts, 1);
}

TEST(an_sd_reply_to_a_live_connection_is_sent_whole) {
    reset();
    memset(gFile, 'A', sizeof gFile);
    ASSERT_EQ(sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ, gFile, sizeof gFile),
              sizeof gFile);
    ASSERT_EQ(gAborts, 0);
    ASSERT_EQ(served_to_successor(), sizeof gFile);
}

/* (#1718) drain-on-refusal in the SD reply writer. The ring is at its floor
 * (WIFI_WBUFFER_SIZE) and holds 400 B that no send took: below the flush
 * threshold (WIFI_WBUFFER_SIZE*3/10 = 420), so the write that queued them
 * started none, and the WifiTask that would send them is parked for the
 * listing. A 1024 B chunk does not fit the 1000 B left. Nothing in the model
 * drains during the retry delay, as nothing does on the device during a
 * LIST. (Not modelled for a GET: there the WifiTask is not parked and its own
 * pass sends the residue, so a GET never had the stall.) */
TEST(an_sd_listing_behind_an_unsent_residue_drains_the_ring_and_is_sent_whole) {
    reset();
    memset(gFile, 'A', sizeof gFile);
    gRingCap = WIFI_WBUFFER_SIZE;
    memset(gRing, 'R', 400);
    gRingLen = 400;
    gTxSends = true;
    ASSERT_EQ(sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_LIST_DIRECTORY,
                                          gFile, sizeof gFile), sizeof gFile);
    ASSERT_EQ(gAborts, 0);
    ASSERT_TRUE(gDelays <= 3);                  /* not the 10 s retry budget */
    ASSERT_EQ(gSentBytes + gRingLen, 400u + sizeof gFile);
}

/* A chunk that fits starts no send of its own: the only calls are the real
 * WriteBufferChecked's threshold flushes, one per accepted 1024 B chunk. */
TEST(an_sd_chunk_that_fits_starts_no_extra_send) {
    reset();
    memset(gFile, 'A', sizeof gFile);
    ASSERT_EQ(sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ, gFile, sizeof gFile),
              sizeof gFile);
    ASSERT_EQ(gTransmits, 3);
}

/* (#1399) the REAL DataReadyCB's listing record and the timeout's close.
 * A closed listing writes nothing more and aborts; a listing still open
 * publishes what its transport accepted; a GET never touches the record. */
static void close_listing_3(void) {
    gSdReplyFramingClosed = SdReplyFraming_ClosedWord(3u);
}

TEST(a_closed_listing_writes_nothing_more_and_aborts) {
    reset();
    memset(gFile, 'A', sizeof gFile);
    close_listing_3();
    ASSERT_EQ(sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_LIST_DIRECTORY,
                                          gFile, sizeof gFile), 0u);
    ASSERT_EQ(gAborts, 1);
    ASSERT_EQ(served_to_successor(), 0u);
    ASSERT_EQ(gSdReplyFraming, 3u << SD_REPLY_FRAMING_GEN_SHIFT);   /* BUSY off */
}

TEST(a_listing_closed_while_it_retries_stops_at_its_next_attempt) {
    reset();
    memset(gFile, 'A', sizeof gFile);
    gRingCap = 1024;
    gOnDelay = close_listing_3;               /* the timeout closes it mid-retry */
    ASSERT_EQ(sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_LIST_DIRECTORY,
                                          gFile, sizeof gFile), 1024u);
    ASSERT_EQ(gAborts, 1);
    ASSERT_EQ(served_to_successor(), 1024u);
    /* the record covers exactly the accepted prefix, which ended mid-line */
    ASSERT_EQ(gSdReplyFraming, (3u << SD_REPLY_FRAMING_GEN_SHIFT)
                               | SD_REPLY_FRAMING_DELIVERED | SD_REPLY_FRAMING_LINE_OPEN);
}

TEST(an_open_listing_publishes_what_was_accepted) {
    reset();
    static uint8_t entry[] = "DAQiFi/a.csv\r\n";
    ASSERT_EQ(sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_LIST_DIRECTORY,
                                          entry, sizeof entry - 1u), sizeof entry - 1u);
    ASSERT_EQ(gSdReplyFraming, (3u << SD_REPLY_FRAMING_GEN_SHIFT) | SD_REPLY_FRAMING_DELIVERED);
    ASSERT_EQ(gAborts, 0);
}

TEST(a_get_ignores_a_closed_listing_and_leaves_its_record) {
    reset();
    memset(gFile, 'A', sizeof gFile);
    close_listing_3();
    ASSERT_EQ(sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ, gFile, sizeof gFile),
              sizeof gFile);
    ASSERT_EQ(gAborts, 0);
    ASSERT_EQ(gSdReplyFraming, 3u << SD_REPLY_FRAMING_GEN_SHIFT);
}

/* (publication) a reader running between accept's two stores */
static int gSeenCurrent = -1;
static void reader_for_the_old_connection(void) {
    gSeenCurrent = wifi_tcp_server_ConnIsCurrent(7) ? 1 : 0;
}

TEST(a_reader_between_accepts_two_stores_never_sees_the_old_connection_current) {
    reset();
    close_client();                          /* A gone: socket -1 */
    /* PublishAccepted's accesses: tick (1), session (2, #1492), generation
     * (3), socket (4) -- preempt just before the fourth, i.e. between the two
     * publication stores. */
    arm_preempt(4, reader_for_the_old_connection);
    wifi_tcp_server_PublishAccepted(1);
    ASSERT_EQ(gSeenCurrent, 0);
    ASSERT_EQ(gServer.client.connGeneration, 8u);
    ASSERT_EQ(gServer.client.clientSocket, 1);
}

TEST(a_reader_preempted_between_its_two_loads_never_sees_the_old_connection_current) {
    reset();                                 /* A live: socket 1, generation 7 */
    /* ConnIsCurrent's accesses: NULL check (1), first field load (2), second
     * field load (3) -- A is closed and B accepted between the two loads. */
    arm_preempt(3, close_and_accept_successor);
    ASSERT_EQ(wifi_tcp_server_ConnIsCurrent(7), false);
    ASSERT_EQ(gServer.client.connGeneration, 8u);  /* the preemption happened */
}

/* (c, escape) the escape parser is part of the partial input */
TEST(an_unfinished_escape_from_a_closed_client_does_not_eat_the_next_clients_input) {
    reset();
    receive("*ES\x1b[");                    /* A: partial line + ESC '[' */
    close_and_accept_successor();
    receive("*IDN?\r");
    ASSERT_TRUE(strcmp(gLastLine, "*IDN?") == 0);
}

TEST(an_escape_alone_from_a_closed_client_is_cleared_too) {
    reset();
    receive("\x1b");                         /* A: ESC only, cmdlen stays 0 */
    close_and_accept_successor();
    receive("*IDN?\r");
    ASSERT_TRUE(strcmp(gLastLine, "*IDN?") == 0);
}

int main(void) {
    RUN(a_closed_listing_writes_nothing_more_and_aborts);
    RUN(a_listing_closed_while_it_retries_stops_at_its_next_attempt);
    RUN(an_open_listing_publishes_what_was_accepted);
    RUN(a_get_ignores_a_closed_listing_and_leaves_its_record);
    RUN(the_rest_of_a_closed_clients_chunk_runs_and_reaches_nobody);
    RUN(a_whole_chunk_is_fed_while_its_client_stays);
    RUN(two_requests_across_a_reconnect_arm_once_on_the_current_generation);
    RUN(a_request_for_a_replaced_connection_arms_nothing);
    RUN(a_request_for_a_closed_connection_arms_nothing);
    RUN(no_request_no_arm);
    RUN(a_delivery_waiting_at_service_time_is_not_armed_over);
    RUN(a_refused_rearm_is_retried_and_its_client_kept);
    RUN(a_retry_waits_its_spacing);
    RUN(refusals_up_to_the_bound_close_the_client);
    RUN(a_rearm_failure_that_is_not_a_refusal_closes_the_client_at_once);
    RUN(a_success_resets_the_refusal_count);
    RUN(the_retries_alone_never_reach_the_zero_grant_backstop);
    RUN(a_retry_for_a_gone_connection_arms_and_closes_nothing);
    RUN(a_rearm_refused_after_its_client_closed_closes_nothing_more);
    RUN(a_successful_rearm_keeps_its_client);
    RUN(no_reply_or_echo_reaches_the_successor_of_a_closed_issuer);
    RUN(a_reply_whose_issuer_closes_inside_the_write_reaches_nobody);
    RUN(a_pending_delimiter_whose_issuer_closes_inside_the_flush_reaches_nobody);
    RUN(an_owed_delimiter_whose_issuer_closes_inside_its_write_reaches_nobody);
    RUN(a_live_issuers_pending_delimiter_precedes_its_reply);
    RUN(a_closed_issuer_does_not_enter_the_write_retry_loop);
    RUN(a_live_issuer_gets_its_reply);
    RUN(a_partial_line_from_a_closed_client_is_discarded_for_the_next);
    RUN(a_clean_line_boundary_still_forgets_the_closed_clients_history);
    RUN(a_new_connection_starts_with_an_empty_error_queue);
    RUN(the_clear_runs_before_the_new_clients_first_command);
    RUN(a_live_client_keeps_its_error_queue);
    RUN(a_live_client_keeps_its_own_history);
    RUN(a_tcp_command_whose_issuer_is_gone_runs_as_on_main);
    RUN(a_tcp_command_from_a_live_issuer_is_dispatched);
    RUN(a_usb_command_is_never_refused_for_the_tcp_issuer);
    RUN(a_write_for_a_connection_closed_before_the_lock_queues_nothing);
    RUN(a_write_whose_connection_closes_after_the_check_never_reaches_the_successor);
    RUN(a_write_for_the_live_connection_is_queued);
    RUN(the_device_wide_stream_writes_to_whoever_holds_the_slot);
    RUN(an_sd_reply_ends_at_once_when_its_connection_closes_during_a_retry);
    RUN(an_sd_chunk_written_as_its_connection_closes_is_not_queued_for_the_successor);
    RUN(an_sd_reply_to_a_live_connection_is_sent_whole);
    RUN(an_sd_listing_behind_an_unsent_residue_drains_the_ring_and_is_sent_whole);
    RUN(an_sd_chunk_that_fits_starts_no_extra_send);
    RUN(a_reader_between_accepts_two_stores_never_sees_the_old_connection_current);
    RUN(a_reader_preempted_between_its_two_loads_never_sees_the_old_connection_current);
    RUN(an_unfinished_escape_from_a_closed_client_does_not_eat_the_next_clients_input);
    RUN(an_escape_alone_from_a_closed_client_is_cleared_too);
    return TEST_SUMMARY();
}
