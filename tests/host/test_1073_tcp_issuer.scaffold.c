/* ==========================================================================
 * test_1073_tcp_issuer.scaffold.c -- host stand-ins and cases for the REAL text
 * of the #1073 guards (PR #1406).
 *
 * NOT compiled directly. `check_1073_tcp_issuer.py` fills `@@FUNCS@@` with
 * functions EXTRACTED VERBATIM from wifi_tcp_server.c and SCPIInterface.c,
 * compiles and runs this, then does the same for each mutant of that text.
 *
 * WHY HOST CASES. recv() is re-armed before a received chunk executes, so the
 * client can be closed -- and a successor accepted -- while its chunk is still
 * running. Four guards handle that, and on the device they mask each other:
 * the dispatch refusal stops every later command of a closed client's line, so
 * a bench row cannot show what the backlog drop (a) or the write gate (b)
 * add on their own (both mutants SURVIVED the bench rows), and the refusal's
 * own bench row is dominated by an unrelated WINC session loss. Here each
 * guard runs alone against a close injected at an exact point.
 *
 *   (a) ProcessReceivedBuff stops feeding a chunk once its connection is gone;
 *   (b) ExecWrite (replies and echo) writes nothing for a gone connection, and
 *       SCPI_TCP_Write does not even enter the retry loop;
 *   (c) a partial line left by a closed connection is discarded when the next
 *       connection's bytes arrive, keeping the SYSTem:ECHO setting;
 *   (refusal) SCPI_DispatchEnter refuses a TCP command whose issuer is gone:
 *       no callback, no error pushed, nothing counted -- and refuses nothing
 *       on USB or for a live issuer.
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
typedef struct { const char *pattern; } scpi_command_t;
typedef struct scpi_t {
    void *user_context;
    scpi_bool_t cmd_error;
    struct { const scpi_command_t *cmd; } param_list;
} scpi_t;

typedef struct {
    int cmdlen;
    int echoOn;
} microrl_t;

#define WIFI_RBUFFER_SIZE 699
#define SOCK_ERR_NO_ERROR 0
typedef struct {
    int8_t clientSocket;
    uint32_t connGeneration;
    size_t readBufferLength;
    uint8_t readBuffer[WIFI_RBUFFER_SIZE + 1];
    microrl_t console;
} wifi_tcp_server_clientContext_t;
typedef struct {
    wifi_tcp_server_clientContext_t client;
} wifi_tcp_server_data_t;

static wifi_tcp_server_data_t gServer;
static wifi_tcp_server_data_t *gpServerData = &gServer;

#define LOG_E(...) ((void) 0)
#define LOG_E_SESSION(...) ((void) 0)
#define LOG_SESSION_MIDSTREAM_REFUSED 0
#define UNUSED(x) ((void) (x))

/* ---- recorded effects ----------------------------------------------------- */
static char gInserted[256];          /* every char fed to the console */
static size_t gInsertedLen;
static int gConsoleInits;
static int gWrites;                  /* calls reaching wifi_tcp_server_WriteBuffer */
static char gWritten[256];
static size_t gWrittenLen;
static int gRetryEntries;            /* SCPI_WriteWithRetry entered */
static int gRecvArms;
static int gUncountedCalls, gGatedCalls, gErrorPushes;
static bool gUncountedAnswer;

/* A hook run when the console completes a line: the test injects the close
 * (and an accept) at exactly that point, as the WINC driver task can. */
static void (*gOnLine)(void);

static void close_and_accept_successor(void) {
    gpServerData->client.clientSocket = -1;      /* CloseClientSocket */
    gpServerData->client.connGeneration++;       /* SOCKET_MSG_ACCEPT */
    gpServerData->client.clientSocket = 1;
}

/* ---- stand-ins ------------------------------------------------------------- */
STUB size_t wifi_tcp_server_WriteBuffer(const char *data, size_t len) {
    gWrites++;
    if (gWrittenLen + len < sizeof gWritten) {
        memcpy(gWritten + gWrittenLen, data, len);
        gWrittenLen += len;
    }
    return len;
}
STUB size_t SCPI_WriteWithRetry(size_t (*fn)(const char *, size_t),
                                const char *data, size_t len) {
    gRetryEntries++;
    return fn(data, len);
}
STUB int16_t recv(int8_t sock, void *buf, uint16_t len, uint32_t timeout) {
    (void) sock; (void) buf; (void) len; (void) timeout;
    gRecvArms++;
    return SOCK_ERR_NO_ERROR;
}
STUB void microrl_set_echo(microrl_t *c, int echoOn) { c->echoOn = echoOn; }
STUB void ConsoleInit(void) {
    gConsoleInits++;
    gpServerData->client.console.cmdlen = 0;
    gpServerData->client.console.echoOn = 0;
}
STUB void microrl_insert_char(microrl_t *c, int ch) {
    if (gInsertedLen + 1 < sizeof gInserted) {
        gInserted[gInsertedLen++] = (char) ch;
        gInserted[gInsertedLen] = '\0';
    }
    if (ch == '\r') {
        c->cmdlen = 0;
        if (gOnLine) {
            gOnLine();
        }
    } else {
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
STUB void SCPI_ErrorPush(scpi_t *context, int err) { (void) context; (void) err; gErrorPushes++; }

/* the statics the extracted functions share (wifi_tcp_server.c) */
static uint32_t gExecGeneration = 0;
static uint8_t gRxProcessBuffer[WIFI_RBUFFER_SIZE];
static uint32_t gConsoleGeneration = 0;

/* ======================= REAL TEXT, extracted verbatim ===================== */
/*@@FUNCS@@*/

/* ============================== the cases ================================== */
static scpi_t gTcpCtx;
static scpi_t gUsbCtx;
static const scpi_command_t gCmd = { "*ESE" };

static void reset(void) {
    memset(&gServer, 0, sizeof gServer);
    gServer.client.clientSocket = 1;
    gServer.client.connGeneration = 7;
    gConsoleGeneration = 7;          /* the console already serves generation 7 */
    gExecGeneration = 0;
    gInsertedLen = 0; gInserted[0] = '\0';
    gConsoleInits = gWrites = gRetryEntries = gRecvArms = 0;
    gWrittenLen = 0;
    gUncountedCalls = gGatedCalls = gErrorPushes = 0;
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
TEST(the_rest_of_a_chunk_is_not_fed_once_its_client_is_closed) {
    reset();
    gOnLine = close_and_accept_successor;      /* closed while line 1 runs */
    receive("*ESE 1\r*ESE 77\r");
    ASSERT_TRUE(strcmp(gInserted, "*ESE 1\r") == 0);
}

TEST(a_whole_chunk_is_fed_while_its_client_stays) {
    reset();
    receive("*ESE 1\r*ESE 77\r");
    ASSERT_TRUE(strcmp(gInserted, "*ESE 1\r*ESE 77\r") == 0);
    ASSERT_EQ(gRecvArms, 1);                    /* re-armed before it ran */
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
    ASSERT_EQ(gWrittenLen, 0u);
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
    ASSERT_TRUE(gWrittenLen == 5 && memcmp(gWritten, "reply", 5) == 0);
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

TEST(a_clean_line_boundary_leaves_the_console_alone) {
    reset();
    receive("*ESE 1\r");
    close_and_accept_successor();
    receive("*ESE?\r");
    ASSERT_EQ(gConsoleInits, 0);
}

/* the dispatch refusal */
TEST(a_tcp_command_whose_issuer_is_gone_is_refused_silently) {
    reset();
    gExecGeneration = 7;
    close_and_accept_successor();
    ASSERT_EQ(SCPI_DispatchEnter(&gTcpCtx), FALSE);
    ASSERT_EQ(gTcpCtx.cmd_error, TRUE);         /* no -108 from processCommand */
    ASSERT_EQ(gErrorPushes, 0);                 /* the queue now serves B */
    ASSERT_EQ(gUncountedCalls, 0);              /* refused before the gate */
    ASSERT_EQ(gGatedCalls, 0);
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

int main(void) {
    RUN(the_rest_of_a_chunk_is_not_fed_once_its_client_is_closed);
    RUN(a_whole_chunk_is_fed_while_its_client_stays);
    RUN(no_reply_or_echo_reaches_the_successor_of_a_closed_issuer);
    RUN(a_closed_issuer_does_not_enter_the_write_retry_loop);
    RUN(a_live_issuer_gets_its_reply);
    RUN(a_partial_line_from_a_closed_client_is_discarded_for_the_next);
    RUN(a_clean_line_boundary_leaves_the_console_alone);
    RUN(a_tcp_command_whose_issuer_is_gone_is_refused_silently);
    RUN(a_tcp_command_from_a_live_issuer_is_dispatched);
    RUN(a_usb_command_is_never_refused_for_the_tcp_issuer);
    return TEST_SUMMARY();
}
