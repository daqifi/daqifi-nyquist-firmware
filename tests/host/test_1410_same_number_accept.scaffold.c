/* ==========================================================================
 * test_1410_same_number_accept.scaffold.c -- host stand-ins and cases for the
 * REAL text of the #1410 accept admission (wifi_tcp_server_AdmitAccepted).
 *
 * NOT compiled directly. `check_1410_same_number_accept.py` fills `@@FUNCS@@`
 * with wifi_tcp_server_PublishAccepted, wifi_tcp_server_CloseClientSocket and
 * wifi_tcp_server_AdmitAccepted, EXTRACTED VERBATIM from wifi_tcp_server.c,
 * compiles and runs this, then does the same for each mutant of that text.
 *
 * The decision under test (#1410): a socket the WINC accepts that carries the
 * SAME number as the held client means the held connection is already gone at
 * the chip, so the slot is released WITHOUT shutdown() and the new connection
 * adopted; a DIFFERENT number is refused exactly as before (#452).
 *
 * WHAT IT DOES NOT ESTABLISH: what the WINC does. That a reused number really
 * means the old connection is gone is the hardware observation in #1410 (a
 * same-number refusal in every hold, in none of the served attempts), and the
 * fix's own A/B on the board is the evidence that adopting serves the client.
 * The driver-side half (socket.c clears bIsRecvPending on accept) is driven
 * through the real socket.c by test_1410_accept_recv_pending.c.
 * ========================================================================== */
#include "test_framework.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int8_t SOCKET;
typedef uint32_t TickType_t;
typedef void* SemaphoreHandle_t;
#define SOCK_ERR_NO_ERROR 0
#define SOCK_ERR_CONN_ABORTED (-12)   /* #1418 */
#define pdTRUE 1
/* #1428 (a): the last LOG_I, formatted, so a case can read the count. */
static char gLastLogI[192];
#define LOG_I(...) ((void) snprintf(gLastLogI, sizeof gLastLogI, __VA_ARGS__))
/* Recorded, so a case can see a failure was reported: count + last text. */
static int gLogE;
static char gLastLogE[192];
#define LOG_E(...) (gLogE++, (void) snprintf(gLastLogE, sizeof gLastLogE, __VA_ARGS__))

typedef struct { int dummy; } CircularBuf_t;

typedef struct {
    volatile SOCKET clientSocket;
    uint32_t readBufferLength;
    SemaphoreHandle_t wMutex;
    uint32_t writeBufferLength;
    uint32_t tcpInFlight;
    CircularBuf_t wCirbuf;
    bool pendingBufferReset;
    TickType_t lastActivityTick;
    volatile uint32_t connGeneration;
    volatile uint16_t sessionId;   /* #1492 */
    uint8_t readBuffer[8];         /* the accept case's recv() target */
} client_t;

typedef struct {
    client_t client;
    uint32_t acceptRefused;
    uint32_t acceptAdopted;   /* #1428 */
    uint32_t adoptLatchedAbortSkips;   /* #1418 */
    uint32_t clientForceClosed;        /* #1790 */
    uint32_t acceptFails;              /* the accept case's NULL-message count */
} server_t;

static server_t gServer;
static server_t* gpServerData = &gServer;

/* ---- recorded stand-ins ------------------------------------------------- */
static int gShutdowns;
static SOCKET gShutdownSock;
static int8_t gShutdownRc;
static int gMutexFree = 1;
static int gCirbufResets;

static int8_t shutdown(SOCKET s) {
    gShutdowns++;
    gShutdownSock = s;
    return gShutdownRc;
}
/* #1407: the driver entry cleared with no command to the WiFi module. */
static int gForgets;
static SOCKET gForgotSock;
static void socketDaqifiForget(SOCKET s) { gForgets++; gForgotSock = s; }
static int xSemaphoreTake(SemaphoreHandle_t m, uint32_t t) {
    (void) m; (void) t;
    return gMutexFree ? pdTRUE : 0;
}
static void xSemaphoreGive(SemaphoreHandle_t m) { (void) m; }
static void ResetInflightRing(void) {}
static void CircularBuf_Reset(CircularBuf_t* b) { (void) b; gCirbufResets++; }
static TickType_t xTaskGetTickCount(void) { return 4242; }
/* #1418: AdmitAccepted arms the latched-abort skip from the driver's
 * receive-pending-at-accept flag; the flag itself is file scope there. */
static uint8_t gRecvPendingAtAccept;
static uint8_t socketDaqifiRecvPendingAtAccept(SOCKET s) { (void) s; return gRecvPendingAtAccept; }
static uint16_t socketDaqifiSessionId(SOCKET s) { (void) s; return 1; }   /* #1492 */
static volatile bool gLatchedAbortExpected;

void wifi_tcp_server_PublishAccepted(SOCKET sock);
void wifi_tcp_server_CloseClientSocket(void);
bool wifi_tcp_server_AdmitAccepted(SOCKET sock);
void wifi_tcp_server_ClientGone(SOCKET sock);
bool wifi_tcp_server_TakeAdoptedLeftoverData(SOCKET sock);

/* ---- #1428 r2 audit: preemption by WifiTask's idle watchdog ------------
 * The checker inserts PREEMPT() after each statement of AdmitAccepted that
 * follows its first read of the slot. WifiTask (pri 2) preempts the WINC
 * task (pri 1) except inside a critical section, so PREEMPT does nothing at
 * depth > 0. When armed at point N, it runs the watchdog's close there. */
static int gCritDepth, gPreemptN, gPreemptAt;
/* #1428 r9 audit: STATS:CLEar zeroes acceptAdopted from the higher-priority
 * SCPI task, so the adoption's ++ must lie inside a critical section. The
 * stubs record whether the count rose between an enter and its exit. */
static uint32_t gAdoptedAtEnter;
static int gAdoptedRoseInside;
/* #1418: the same record for the latched-abort skip counter. */
static uint32_t gSkipsAtEnter;
static int gSkipsRoseInside;
/* #1790: and for the forced-close counter. */
static uint32_t gForcedAtEnter;
static int gForcedRoseInside;
__attribute__((unused)) static void taskENTER_CRITICAL(void)
{ if (gCritDepth++ == 0) { gAdoptedAtEnter = gServer.acceptAdopted;
                           gSkipsAtEnter = gServer.adoptLatchedAbortSkips;
                           gForcedAtEnter = gServer.clientForceClosed; } }
__attribute__((unused)) static void taskEXIT_CRITICAL(void)
{ if (--gCritDepth == 0) {
      if (gServer.acceptAdopted != gAdoptedAtEnter) gAdoptedRoseInside++;
      if (gServer.adoptLatchedAbortSkips != gSkipsAtEnter) gSkipsRoseInside++;
      if (gServer.clientForceClosed != gForcedAtEnter) gForcedRoseInside++; } }
#define STALE_TICK 7u   /* the old client's expired activity stamp */
/* wifi_manager_ServiceConsoleIdleTimeout, reduced to its decision: a held
 * client whose stamp is still the expired one is closed. */
static void watchdog(void) {
    if (gpServerData->client.clientSocket >= 0 &&
        gpServerData->client.lastActivityTick == STALE_TICK) {
        wifi_tcp_server_CloseClientSocket();
    }
}
/* #1428 (a): WifiTask's drain (wifi_tcp_server_ProcessReceivedBuff), reduced
 * to what it does to the length: it consumes every byte the buffer holds and
 * zeroes it, without blocking. Armed at point gDrainAt, like the watchdog. */
static int gDrainAt;
static uint32_t gConsumed;
static void drain(void) {
    gConsumed += gpServerData->client.readBufferLength;
    gpServerData->client.readBufferLength = 0;
}
static void PREEMPT(void) {
    if (gCritDepth != 0) return;
    ++gPreemptN;
    if (gPreemptN == gPreemptAt) watchdog();
    if (gPreemptN == gDrainAt) drain();
}

/*@@FUNCS@@*/

/* ---- the REAL SOCKET_MSG_ACCEPT case of wifi_manager.c's socket callback --
 * The checker splices the case block, verbatim, at the placeholder below.
 * recv() is the driver's, reduced to its return code (gRecvRc) and what it
 * was asked; SendEvent and the log are no-ops. */
#define SOCKET_MSG_ACCEPT 2
#define SOCK_ERR_BUFFER_FULL (-14)
#define WIFI_RBUFFER_SIZE 8
#define AF_INET 2
#define LOG_D(...) ((void) 0)
#define WIFI_MANAGER_EVENT_LINK_ERROR 1
typedef struct { struct { uint32_t s_addr; } sin_addr; uint16_t sin_port; } sockaddr_in_t;
typedef struct { SOCKET sock; sockaddr_in_t strAddr; } tstrSocketAcceptMsg;
static struct { server_t *pTcpServerContext; } gStateMachineContext = { &gServer };
static volatile bool gTcpRxPending;
static int gRecvCalls;
static SOCKET gRecvSock;
static int16_t gRecvRc;
static int16_t recv(SOCKET s, void *buf, uint16_t len, uint32_t timeout) {
    (void) buf; (void) len; (void) timeout;
    gRecvCalls++;
    gRecvSock = s;
    return gRecvRc;
}
static void SendEvent(int e) { (void) e; }
static void accept_case(SOCKET socket, uint8_t u8Msg, void *pMessage) {
    (void) socket;
    switch (u8Msg) {
/*@@ACCEPT@@*/
        default:
            break;
    }
}

/* ---- cases ------------------------------------------------------------- */
static void hold(SOCKET s, uint32_t gen) {
    memset(&gServer, 0, sizeof gServer);
    gServer.client.clientSocket = s;
    gServer.client.connGeneration = gen;
    gServer.client.wMutex = &gServer;          /* created, as on the device */
    gServer.client.writeBufferLength = 100;
    gServer.client.tcpInFlight = 7;
    gServer.client.readBufferLength = 5;
    gShutdowns = 0;
    gShutdownSock = -1;
    gForgets = 0;                    /* #1407 */
    gForgotSock = -1;
    gShutdownRc = SOCK_ERR_NO_ERROR;
    gLogE = 0;
    gLastLogE[0] = '\0';
    gMutexFree = 1;
    gCirbufResets = 0;
    gCritDepth = gPreemptN = gPreemptAt = 0;
    gDrainAt = 0;
    gConsumed = 0;
    gLastLogI[0] = '\0';
    gRecvPendingAtAccept = 0;        /* #1418 */
    gLatchedAbortExpected = false;
    gSkipsRoseInside = 0;
    gForcedRoseInside = 0;           /* #1790 */
}

/* The count the adopt LOG_I reported, or UINT32_MAX if it reported none. */
static uint32_t logged_discards(void) {
    unsigned n;
    const char* p = strstr(gLastLogI, "adopting; ");
    if (p == NULL || sscanf(p, "adopting; %u rx bytes discarded", &n) != 1) {
        return UINT32_MAX;
    }
    return n;
}

TEST(an_adoption_logs_how_many_received_bytes_it_discarded) {
    hold(1, 5);
    gServer.client.readBufferLength = 9;      /* len("*ESE 77\r\n") */
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(logged_discards(), 9u);
    ASSERT_EQ(gServer.client.readBufferLength, 0u);
}

TEST(an_adoption_with_nothing_received_logs_zero_discarded) {
    hold(1, 5);
    gServer.client.readBufferLength = 0;
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(logged_discards(), 0u);
}

/* Every byte is either consumed by WifiTask's drain or logged as discarded,
 * never both and never neither, wherever the drain preempts the adoption. */
TEST(a_drain_preempting_the_adoption_never_counts_a_byte_twice) {
    for (int at = 1; at <= 40; at++) {
        hold(1, 5);
        gServer.client.readBufferLength = 9;
        gDrainAt = at;
        ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
        ASSERT_EQ(logged_discards() + gConsumed, 9u);
    }
}

TEST(a_refusal_keeps_the_held_clients_received_bytes) {
    hold(1, 5);
    ASSERT_FALSE(wifi_tcp_server_AdmitAccepted(2));
    ASSERT_EQ(gServer.client.readBufferLength, 5u);
    ASSERT_EQ(gLastLogI[0] == '\0' || strstr(gLastLogI, "adopting") == NULL, 1);
}

TEST(a_same_number_accept_adopts_the_new_connection_without_shutdown) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gShutdowns, 0);                 /* the new connection survives */
    ASSERT_EQ(gServer.client.clientSocket, 1);
    ASSERT_EQ(gServer.client.connGeneration, 6u);  /* old writers fall off */
    ASSERT_EQ(gServer.acceptRefused, 0u);     /* an adoption is not a refusal */
    ASSERT_EQ(gServer.acceptAdopted, 1u);     /* #1428: it is counted as one */
    ASSERT_EQ(gServer.client.lastActivityTick, 4242u);
}

TEST(an_adoption_is_counted_inside_the_critical_section) {
    hold(1, 5);
    gAdoptedRoseInside = 0;
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gServer.acceptAdopted, 1u);
    ASSERT_EQ(gAdoptedRoseInside, 1);         /* the ++ ran inside it */
}

TEST(a_same_number_accept_resets_the_old_clients_buffers) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gServer.client.writeBufferLength, 0u);
    ASSERT_EQ(gServer.client.tcpInFlight, 0u);
    ASSERT_EQ(gServer.client.readBufferLength, 0u);
    ASSERT_EQ(gCirbufResets, 1);
}

TEST(a_same_number_accept_under_a_busy_write_mutex_defers_the_reset) {
    hold(1, 5);
    gMutexFree = 0;
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gShutdowns, 0);
    ASSERT_TRUE(gServer.client.pendingBufferReset);
    ASSERT_EQ(gServer.client.clientSocket, 1);
}

TEST(a_different_number_accept_is_refused_as_before) {
    hold(1, 5);
    ASSERT_FALSE(wifi_tcp_server_AdmitAccepted(2));
    ASSERT_EQ(gShutdowns, 1);
    ASSERT_EQ(gShutdownSock, 2);              /* the NEW socket, never the held */
    ASSERT_EQ(gServer.client.clientSocket, 1);
    ASSERT_EQ(gServer.client.connGeneration, 5u);
    ASSERT_EQ(gServer.acceptRefused, 1u);
    ASSERT_EQ(gServer.acceptAdopted, 0u);     /* #1428: a refusal is not */
    ASSERT_EQ(gServer.client.writeBufferLength, 100u);  /* held client intact */
}

TEST(a_refusal_whose_shutdown_fails_still_refuses) {
    hold(1, 5);
    gShutdownRc = -1;
    ASSERT_FALSE(wifi_tcp_server_AdmitAccepted(3));
    ASSERT_EQ(gServer.client.clientSocket, 1);
    ASSERT_EQ(gServer.acceptRefused, 1u);
}

TEST(an_accept_into_an_empty_slot_is_published) {
    hold(-1, 9);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(0));
    ASSERT_EQ(gShutdowns, 0);
    ASSERT_EQ(gServer.client.clientSocket, 0);
    ASSERT_EQ(gServer.client.connGeneration, 10u);
    ASSERT_EQ(gServer.acceptRefused, 0u);
    ASSERT_EQ(gServer.acceptAdopted, 0u);     /* #1428: nor an empty-slot accept */
}

/* #1428 r2 audit: the old client is expired; the WINC accepts the new one
 * under its number; the watchdog runs at EVERY preemption point after the
 * slot is read. It must never leave the shut-down number published -- the
 * slot then refuses everyone until the next watchdog period. */
TEST(a_watchdog_close_after_the_read_never_leaves_a_dead_number_published) {
    int reached = 0;
    for (int at = 1; at <= 64; at++) {
        hold(1, 5);
        gServer.client.lastActivityTick = STALE_TICK;
        gPreemptAt = at;
        (void) wifi_tcp_server_AdmitAccepted(1);
        ASSERT_EQ(gCritDepth, 0);
        if (gPreemptN < at) break;          /* fewer points in this call */
        reached++;
        ASSERT_FALSE(gServer.client.clientSocket == 1 && gShutdowns > 0 &&
                     gShutdownSock == 1);
    }
    ASSERT_TRUE(reached >= 3);
}

/* The twin this does NOT close, pinned so it cannot be claimed fixed by
 * accident: the watchdog runs BEFORE the accept is handled, closes the reused
 * number, and the empty-slot path publishes it -- exactly as on main. */
TEST(pre_existing_twin_a_watchdog_before_the_accept_still_publishes_it) {
    hold(1, 5);
    gServer.client.lastActivityTick = STALE_TICK;
    watchdog();
    ASSERT_EQ(gShutdowns, 1);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gServer.client.clientSocket, 1);
}

/* #1418: the latched-abort skip. An adoption whose predecessor had no receive
 * outstanding at the WiFi module arms ONE skip of the adopted client's first
 * SOCK_ERR_CONN_ABORTED before any data; nothing else arms it, and every
 * other reply disarms it. */
TEST(an_adoption_with_no_receive_outstanding_arms_one_skip) {
    hold(1, 5);
    gRecvPendingAtAccept = 0;
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_TRUE(wifi_tcp_server_TakeAdoptedLatchedAbort(1, SOCK_ERR_CONN_ABORTED));
    ASSERT_EQ(gServer.adoptLatchedAbortSkips, 1u);
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLatchedAbort(1, SOCK_ERR_CONN_ABORTED));  /* once */
    ASSERT_EQ(gServer.adoptLatchedAbortSkips, 1u);
}

TEST(the_skip_is_counted_inside_the_critical_section) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    gSkipsRoseInside = 0;
    ASSERT_TRUE(wifi_tcp_server_TakeAdoptedLatchedAbort(1, SOCK_ERR_CONN_ABORTED));
    ASSERT_EQ(gSkipsRoseInside, 1);
}

/* #1790 (ii): a receive was pending at the module for the old connection, so
 * the event that answers it is dropped by the driver unseen, and the old end
 * may still be coming. The new connection is closed at the accept: shut down,
 * counted, never published, and nothing armed. */
TEST(an_adoption_with_a_receive_pending_is_closed_at_the_accept) {
    hold(1, 5);
    gRecvPendingAtAccept = 1;
    gLatchedAbortExpected = true;            /* left armed by an earlier adoption */
    ASSERT_FALSE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gShutdowns, 1);
    ASSERT_EQ(gShutdownSock, 1);
    ASSERT_EQ(gServer.client.clientSocket, -1);
    ASSERT_EQ(gServer.client.connGeneration, 5u);   /* nothing published */
    ASSERT_EQ(gServer.acceptAdopted, 1u);
    ASSERT_EQ(gServer.clientForceClosed, 1u);
    ASSERT_EQ(gServer.acceptRefused, 0u);
    ASSERT_EQ(gServer.client.writeBufferLength, 0u); /* the old buffers reset */
    ASSERT_TRUE(!gLatchedAbortExpected);
    ASSERT_EQ(gLogE, 0);
    ASSERT_TRUE(strstr(gLastLogI, "closed at the accept") != NULL);
}

TEST(an_adoption_with_no_receive_pending_is_kept) {
    hold(1, 5);
    gRecvPendingAtAccept = 0;
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gShutdowns, 0);
    ASSERT_EQ(gServer.clientForceClosed, 0u);
    ASSERT_EQ(gServer.client.clientSocket, 1);
}

TEST(a_pending_adoption_whose_close_fails_reports_it) {
    hold(1, 5);
    gRecvPendingAtAccept = 1;
    gShutdownRc = -9;                         /* SOCK_ERR_INVALID */
    ASSERT_FALSE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gLogE, 1);
    ASSERT_TRUE(strstr(gLastLogE, "shutdown(adopted sock=1) failed rc=-9") != NULL);
    ASSERT_EQ(gServer.client.clientSocket, -1);
}

TEST(a_close_at_the_accept_is_counted_inside_the_critical_section) {
    hold(1, 5);
    gRecvPendingAtAccept = 1;
    ASSERT_FALSE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gServer.clientForceClosed, 1u);
    ASSERT_EQ(gForcedRoseInside, 1);
}

TEST(the_next_accept_after_a_close_at_the_accept_is_published) {
    hold(1, 5);
    gRecvPendingAtAccept = 1;
    ASSERT_FALSE(wifi_tcp_server_AdmitAccepted(1));
    gRecvPendingAtAccept = 0;                 /* the driver entry was cleared */
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gServer.client.clientSocket, 1);
    ASSERT_EQ(gServer.client.connGeneration, 6u);
    ASSERT_EQ(gServer.acceptAdopted, 1u);     /* an empty slot, not an adoption */
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLeftoverData(1));   /* nothing armed */
}

/* #1790 (i): no receive was pending, so the module reports what it still
 * holds for the old connection first. Data before the old end is the old
 * client's: dropped (the caller), the client closed, counted. */
TEST(data_first_on_an_armed_adoption_is_dropped_and_the_client_closed) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_EQ(gShutdowns, 0);
    ASSERT_TRUE(wifi_tcp_server_TakeAdoptedLeftoverData(1));
    ASSERT_EQ(gShutdowns, 1);
    ASSERT_EQ(gShutdownSock, 1);
    ASSERT_EQ(gServer.client.clientSocket, -1);
    ASSERT_EQ(gServer.clientForceClosed, 1u);
    ASSERT_TRUE(strstr(gLastLogI, "old client's data") != NULL);
    /* the skip is spent: a later -12 is not taken as the old reset */
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLatchedAbort(1, SOCK_ERR_CONN_ABORTED));
}

TEST(a_leftover_close_is_counted_inside_the_critical_section) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    gForcedRoseInside = 0;
    ASSERT_TRUE(wifi_tcp_server_TakeAdoptedLeftoverData(1));
    ASSERT_EQ(gForcedRoseInside, 1);
}

TEST(a_leftover_close_whose_shutdown_fails_reports_it) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    gShutdownRc = -9;
    ASSERT_TRUE(wifi_tcp_server_TakeAdoptedLeftoverData(1));
    ASSERT_EQ(gLogE, 1);
    ASSERT_EQ(gServer.client.clientSocket, -1);
}

TEST(data_after_the_skip_took_the_old_reset_is_served) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_TRUE(wifi_tcp_server_TakeAdoptedLatchedAbort(1, SOCK_ERR_CONN_ABORTED));
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLeftoverData(1));
    ASSERT_EQ(gShutdowns, 0);
    ASSERT_EQ(gServer.clientForceClosed, 0u);
    ASSERT_EQ(gServer.client.clientSocket, 1);
}

TEST(data_on_a_fresh_accept_is_served) {
    hold(-1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(2));
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLeftoverData(2));
    ASSERT_EQ(gShutdowns, 0);
    ASSERT_EQ(gServer.client.clientSocket, 2);
}

TEST(leftover_data_is_only_taken_for_the_held_number) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLeftoverData(3));
    ASSERT_EQ(gShutdowns, 0);
    ASSERT_EQ(gServer.client.clientSocket, 1);
}

/* One chance, as the #1418 skip: any data reply clears the arming, taken or not. */
TEST(the_leftover_check_uses_the_one_chance) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLeftoverData(3));
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLeftoverData(1));
    ASSERT_EQ(gServer.clientForceClosed, 0u);
}

TEST(only_conn_aborted_is_skipped_and_any_other_reply_disarms) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLatchedAbort(1, 0));   /* an orderly close */
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLatchedAbort(1, SOCK_ERR_CONN_ABORTED));
    ASSERT_EQ(gServer.adoptLatchedAbortSkips, 0u);
}

TEST(data_first_disarms_the_skip) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    wifi_tcp_server_NoteRecvData();
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLatchedAbort(1, SOCK_ERR_CONN_ABORTED));
}

TEST(the_skip_is_only_for_the_held_number) {
    hold(1, 5);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLatchedAbort(3, SOCK_ERR_CONN_ABORTED));
}

TEST(an_accept_into_an_empty_slot_inherits_nothing) {
    hold(-1, 5);
    gLatchedAbortExpected = true;            /* left armed by an earlier adoption */
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(2));
    ASSERT_TRUE(!wifi_tcp_server_TakeAdoptedLatchedAbort(2, SOCK_ERR_CONN_ABORTED));
}

TEST(a_refusal_leaves_the_held_clients_arming_alone) {
    hold(1, 5);
    gLatchedAbortExpected = true;            /* the held client was adopted */
    ASSERT_TRUE(!wifi_tcp_server_AdmitAccepted(2));
    ASSERT_TRUE(wifi_tcp_server_TakeAdoptedLatchedAbort(1, SOCK_ERR_CONN_ABORTED));
}

/* #1407: the module reported the held connection as ended and may already have
 * given its number away, so it must get no close. */
TEST(a_client_the_module_reported_gone_frees_the_slot_with_no_close) {
    hold(1, 5);
    wifi_tcp_server_ClientGone(1);
    ASSERT_EQ(gShutdowns, 0);
    ASSERT_EQ(gForgets, 1);                   /* the driver entry is cleared */
    ASSERT_EQ(gForgotSock, 1);
    ASSERT_EQ(gServer.client.clientSocket, -1);
    ASSERT_EQ(gServer.client.writeBufferLength, 0u);
    ASSERT_EQ(gServer.client.tcpInFlight, 0u);
    ASSERT_EQ(gServer.client.readBufferLength, 0u);
    ASSERT_EQ(gCirbufResets, 1);
    ASSERT_TRUE(wifi_tcp_server_AdmitAccepted(1));   /* the next client */
    ASSERT_EQ(gServer.client.clientSocket, 1);
    ASSERT_EQ(gShutdowns, 0);
}

TEST(a_gone_client_under_a_busy_write_mutex_defers_the_reset) {
    hold(1, 5);
    gMutexFree = 0;
    wifi_tcp_server_ClientGone(1);
    ASSERT_EQ(gShutdowns, 0);
    ASSERT_TRUE(gServer.client.pendingBufferReset);
    ASSERT_EQ(gServer.client.clientSocket, -1);
}

/* The report names another number than the one held: the held connection is
 * closed as before, so its number is not left in use at the module. */
TEST(a_report_for_another_number_still_closes_the_held_client) {
    hold(1, 5);
    wifi_tcp_server_ClientGone(3);
    ASSERT_EQ(gForgets, 0);
    ASSERT_EQ(gShutdowns, 1);
    ASSERT_EQ(gShutdownSock, 1);
    ASSERT_EQ(gServer.client.clientSocket, -1);
}

TEST(a_gone_report_with_no_client_held_does_nothing_to_the_module) {
    hold(-1, 5);
    wifi_tcp_server_ClientGone(-1);
    wifi_tcp_server_ClientGone(1);
    ASSERT_EQ(gForgets, 0);
    ASSERT_EQ(gShutdowns, 0);
}

/* The idle watchdog runs at every preemption point. Before the slot is taken it
 * closes the client itself, as on main; once the slot is taken it sends nothing.
 * Never both: that would be a close for a number already released. */
TEST(a_watchdog_preempting_the_release_never_sends_the_close) {
    int after = 0;
    for (int at = 1; at <= 64; at++) {
        hold(1, 5);
        gServer.client.lastActivityTick = STALE_TICK;
        gPreemptAt = at;
        wifi_tcp_server_ClientGone(1);
        ASSERT_EQ(gCritDepth, 0);
        if (gPreemptN < at) break;
        ASSERT_EQ(gShutdowns + gForgets, 1);
        ASSERT_EQ(gServer.client.clientSocket, -1);
        after += gForgets;
    }
    ASSERT_TRUE(after >= 2);
}

/* (accept arm) The real accept case into an empty slot. A refused receive
 * arm leaves the driver's pending flag set, so the client could never
 * receive: it must be closed (shutdown) and the slot freed, not published
 * deaf. A successful arm keeps it. */
static void accept_into_empty_slot_closing(int16_t recvRc, int8_t closeRc) {
    hold(-1, 5);
    gShutdownRc = closeRc;           /* after hold(), which resets it */
    gRecvCalls = 0;
    gRecvSock = -1;
    gRecvRc = recvRc;
    gTcpRxPending = true;
    tstrSocketAcceptMsg msg = { .sock = 3 };
    accept_case(0, SOCKET_MSG_ACCEPT, &msg);
}

static void accept_into_empty_slot(int16_t recvRc) {
    accept_into_empty_slot_closing(recvRc, SOCK_ERR_NO_ERROR);
}

TEST(an_accept_whose_receive_arm_fails_closes_the_client) {
    accept_into_empty_slot(SOCK_ERR_BUFFER_FULL);
    ASSERT_EQ(gRecvCalls, 1);
    ASSERT_EQ(gRecvSock, 3);
    ASSERT_EQ(gShutdowns, 1);
    ASSERT_EQ(gShutdownSock, 3);
    ASSERT_EQ(gServer.client.clientSocket, -1);
    ASSERT_EQ(gLogE, 1);                     /* the arm failure; the close worked */
}

/* (#1734) The close after a failed arm goes through the same request path
 * and can fail too. The driver has then forgotten the socket, so nothing can
 * retry it: the failure must be reported, and the slot still freed. */
TEST(an_accept_whose_arm_and_close_both_fail_reports_it_and_frees_the_slot) {
    /* -9 = SOCK_ERR_INVALID, shutdown()'s answer to a refused request. */
    accept_into_empty_slot_closing(SOCK_ERR_BUFFER_FULL, -9);
    ASSERT_EQ(gShutdowns, 1);
    ASSERT_EQ(gShutdownSock, 3);
    ASSERT_EQ(gServer.client.clientSocket, -1);
    ASSERT_EQ(gLogE, 2);                     /* the arm, then the close */
    ASSERT_TRUE(strstr(gLastLogE, "close") != NULL);
    ASSERT_TRUE(strstr(gLastLogE, "sock=3") != NULL);
}

TEST(an_accept_whose_receive_arm_succeeds_keeps_the_client) {
    accept_into_empty_slot(SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gRecvCalls, 1);
    ASSERT_EQ(gRecvSock, 3);
    ASSERT_EQ(gShutdowns, 0);
    ASSERT_EQ(gServer.client.clientSocket, 3);
    ASSERT_TRUE(!gTcpRxPending);
    ASSERT_EQ(gLogE, 0);
}

int main(void) {
    RUN(a_client_the_module_reported_gone_frees_the_slot_with_no_close);
    RUN(a_gone_client_under_a_busy_write_mutex_defers_the_reset);
    RUN(a_report_for_another_number_still_closes_the_held_client);
    RUN(a_gone_report_with_no_client_held_does_nothing_to_the_module);
    RUN(a_watchdog_preempting_the_release_never_sends_the_close);
    RUN(a_same_number_accept_adopts_the_new_connection_without_shutdown);
    RUN(an_adoption_is_counted_inside_the_critical_section);
    RUN(a_same_number_accept_resets_the_old_clients_buffers);
    RUN(a_same_number_accept_under_a_busy_write_mutex_defers_the_reset);
    RUN(a_different_number_accept_is_refused_as_before);
    RUN(a_refusal_whose_shutdown_fails_still_refuses);
    RUN(a_watchdog_close_after_the_read_never_leaves_a_dead_number_published);
    RUN(pre_existing_twin_a_watchdog_before_the_accept_still_publishes_it);
    RUN(an_accept_into_an_empty_slot_is_published);
    RUN(an_adoption_logs_how_many_received_bytes_it_discarded);
    RUN(an_adoption_with_nothing_received_logs_zero_discarded);
    RUN(a_drain_preempting_the_adoption_never_counts_a_byte_twice);
    RUN(a_refusal_keeps_the_held_clients_received_bytes);
    RUN(an_adoption_with_no_receive_outstanding_arms_one_skip);
    RUN(the_skip_is_counted_inside_the_critical_section);
    RUN(an_adoption_with_a_receive_pending_is_closed_at_the_accept);
    RUN(an_adoption_with_no_receive_pending_is_kept);
    RUN(a_pending_adoption_whose_close_fails_reports_it);
    RUN(a_close_at_the_accept_is_counted_inside_the_critical_section);
    RUN(the_next_accept_after_a_close_at_the_accept_is_published);
    RUN(data_first_on_an_armed_adoption_is_dropped_and_the_client_closed);
    RUN(a_leftover_close_is_counted_inside_the_critical_section);
    RUN(a_leftover_close_whose_shutdown_fails_reports_it);
    RUN(data_after_the_skip_took_the_old_reset_is_served);
    RUN(data_on_a_fresh_accept_is_served);
    RUN(leftover_data_is_only_taken_for_the_held_number);
    RUN(the_leftover_check_uses_the_one_chance);
    RUN(only_conn_aborted_is_skipped_and_any_other_reply_disarms);
    RUN(data_first_disarms_the_skip);
    RUN(the_skip_is_only_for_the_held_number);
    RUN(an_accept_into_an_empty_slot_inherits_nothing);
    RUN(a_refusal_leaves_the_held_clients_arming_alone);
    RUN(an_accept_whose_receive_arm_fails_closes_the_client);
    RUN(an_accept_whose_arm_and_close_both_fail_reports_it_and_frees_the_slot);
    RUN(an_accept_whose_receive_arm_succeeds_keeps_the_client);
    return TEST_SUMMARY();
}
