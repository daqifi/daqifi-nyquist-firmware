/* ==========================================================================
 * test_1492_session_send.c -- #1492 r3: bytes queued for one TCP client are
 * never sent to the client that replaced it.
 *
 * The WINC can give the held client A's socket number to a new client B while
 * a task is flushing A's bytes. The driver stores B's session ID first, then
 * the accept callback retires A (CloseClientSocket: a ring reset, DEFERRED
 * through pendingBufferReset while the flusher holds wMutex) and publishes B.
 *
 * The REAL functions of wifi_tcp_server.c and the REAL CircularBuffer.c are
 * compiled here. Every access the subject makes to the server context is a
 * preemption point, and the three stages above are injected at EVERY ordered
 * triple of them, so nothing is assumed about which task has priority.
 * socketDaqifiSendOnSession is modelled by its contract (one read of the
 * driver's session, compared and used); the real one is tested in
 * test_1410_accept_recv_pending.c.
 * ========================================================================== */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "test_framework.h"
#include "CircularBuffer.h"

typedef int8_t SOCKET;
typedef uint32_t TickType_t;
typedef struct { int unused; } microrl_t;
typedef struct { int unused; } scpi_t;
struct fake_mutex { bool held; };
typedef struct fake_mutex* SemaphoreHandle_t;
#define portMAX_DELAY ((TickType_t)0xFFFFFFFFu)
#define pdTRUE 1
#define pdFALSE 0
#define UNUSED(x) ((void)(x))
#define SOCK_ERR_NO_ERROR      0
#define SOCK_ERR_CONN_ABORTED  (-12)
#define SOCK_ERR_BUFFER_FULL   (-14)
static void log_sink(const char* fmt, ...) { (void)fmt; }
#define LOG_D(...) log_sink(__VA_ARGS__)
#define LOG_E(...) log_sink(__VA_ARGS__)
#include "gen_1492_defs.h"
#include "gen_1492_types.h"

static wifi_tcp_server_context_t gCtx;
static struct fake_mutex gMutex;
static uint16_t gDriverSession;      /* gastrSockets[].u16SessionID */

/* ---- preemption: one count per access to the server context ---- */
static int gCrit, gAccess, gStage, gAt[3];
static bool gArmed;
static void stage(int n);
static void point(void) {
    if (!gArmed || gCrit != 0) return;
    gAccess++;
    while (gStage < 3 && gAt[gStage] <= gAccess) {
        gArmed = false;              /* the driver task is not preempted back */
        stage(gStage++);
        gArmed = true;
    }
}
static wifi_tcp_server_context_t* srv(void) { point(); return &gCtx; }
#define gpServerData (srv())
#define taskENTER_CRITICAL() ((void)(gCrit++))
#define taskEXIT_CRITICAL() ((void)(gCrit--))

static int xSemaphoreTake(SemaphoreHandle_t m, TickType_t wait) {
    (void)wait;
    if (m->held) return pdFALSE;     /* only the driver task meets this */
    m->held = true;
    return pdTRUE;
}
static int xSemaphoreGive(SemaphoreHandle_t m) { m->held = false; return pdTRUE; }
static TickType_t xTaskGetTickCount(void) { return 1; }
static int8_t shutdown(SOCKET s) { (void)s; return 0; }
static uint16_t socketDaqifiSessionId(SOCKET s) { (void)s; return gDriverSession; }

enum { SESS_A = 7, SESS_B = 8 };
static unsigned gAToA, gAToB, gBToB, gBToA, gRefused;
static int16_t socketDaqifiSendOnSession(SOCKET s, void* buf, uint16_t len, uint16_t flags,
                                         uint16_t expected) {
    (void)s; (void)flags;
    point();                         /* just before the driver's one read */
    uint16_t session = gDriverSession;
    if (expected != 0 && session != expected) { gRefused++; return SOCK_ERR_CONN_ABORTED; }
    point();                         /* after it: the message is addressed */
    for (uint16_t i = 0; i < len; i++) {
        bool isA = ((char*)buf)[i] == 'A';
        if (session == SESS_A) { if (isA) gAToA++; else gBToA++; }
        else { if (isA) gAToB++; else gBToB++; }
    }
    return SOCK_ERR_NO_ERROR;
}

bool wifi_tcp_server_TransmitBufferedData(void);
void wifi_tcp_server_PublishAccepted(SOCKET sock);
void wifi_tcp_server_CloseClientSocket(void);
#include "gen_1492_funcs.h"

/* The driver task's accept of B on A's number, in production's order. */
static void stage(int n) {
    if (n == 0) gDriverSession = SESS_B;                 /* socket.c's handler */
    else if (n == 1) {                                   /* AdmitAccepted */
        gCtx.client.clientSocket = -1;
        wifi_tcp_server_CloseClientSocket();
    } else wifi_tcp_server_PublishAccepted(2);
}

static uint8_t gRing[4096];
static char gA[600], gB[100];

/* A is live with 600 bytes queued; the subject queues 600 more (which flushes)
 * and flushes again. B is accepted at the three points. -> accesses made. */
static int scenario(int k0, int k1, int k2) {
    memset(&gCtx, 0, sizeof gCtx);
    memset(&gMutex, 0, sizeof gMutex);
    memset(gA, 'A', sizeof gA);
    memset(gB, 'B', sizeof gB);
    gArmed = false;
    gCrit = gAccess = gStage = 0;
    gAToA = gAToB = gBToB = gBToA = gRefused = 0;
    gCtx.client.clientSocket = 2;
    gCtx.client.connGeneration = 1;
    gCtx.client.sessionId = SESS_A;
    gCtx.client.wMutex = &gMutex;
    gDriverSession = SESS_A;
    CircularBuf_InitExternal(&gCtx.client.wCirbuf, CircularBufferToTcpWrite, gRing, sizeof gRing);
    CircularBuf_AddBytes(&gCtx.client.wCirbuf, (uint8_t*)gA, sizeof gA);
    gAt[0] = k0; gAt[1] = k1; gAt[2] = k2;
    gArmed = true;
    (void)wifi_tcp_server_WriteBufferFor(1, gA, sizeof gA);
    (void)wifi_tcp_server_TransmitBufferedData();
    gArmed = false;
    return gAccess;
}

#define NEVER 1000000

TEST(with_no_successor_the_bytes_go_to_their_client) {
    scenario(NEVER, NEVER, NEVER);
    ASSERT_EQ(gAToA, 1200u);
    ASSERT_EQ(gAToB, 0u);
    ASSERT_EQ(gRefused, 0u);
}

TEST(no_interleaving_of_an_adoption_sends_the_old_bytes_to_the_new_client) {
    int n = scenario(NEVER, NEVER, NEVER);
    ASSERT_TRUE(n > 20);
    unsigned runs = 0, leaks = 0, refused = 0, badB = 0;
    for (int i = 1; i <= n; i++)
        for (int j = i; j <= n; j++)
            for (int k = j; k <= n; k++) {
                scenario(i, j, k);
                runs++;
                refused += (gRefused != 0);
                if (gAToB != 0) {
                    if (leaks++ < 3) printf("    LEAK of %u byte(s) at (%d,%d,%d)\n", gAToB, i, j, k);
                }
                while (gStage < 3) stage(gStage++);      /* a stage past the last access */
                /* B is then served: its own bytes, and only those. */
                unsigned before = gAToB;
                gBToB = 0;
                (void)wifi_tcp_server_WriteBufferFor(gCtx.client.connGeneration, gB, sizeof gB);
                (void)wifi_tcp_server_TransmitBufferedData();
                if (gBToB != sizeof gB || gAToB != before || gBToA != 0) badB++;
            }
    printf("    %u interleavings over %d points, %u with a refused send\n", runs, n, refused);
    ASSERT_EQ(leaks, 0u);
    ASSERT_EQ(badB, 0u);
    ASSERT_TRUE(refused > 0);            /* the gap was really reached */
}

int main(void) {
    RUN(with_no_successor_the_bytes_go_to_their_client);
    RUN(no_interleaving_of_an_adoption_sends_the_old_bytes_to_the_new_client);
    return TEST_SUMMARY();
}
