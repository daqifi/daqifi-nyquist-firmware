/* ==========================================================================
 * test_1410_accept_recv_pending.c -- #1410: the REAL WINC socket.c accept
 * handler must leave a reused socket entry able to arm a receive.
 *
 * socket.c is #included verbatim; only the HIF layer below it is faked
 * (hif_send records the opcode, hif_receive hands back a canned reply).
 *
 * The scenario is the one the #1410 fix makes reachable: the held client's
 * recv() is outstanding (bIsRecvPending = 1) when the WINC accepts a NEW
 * connection under that same number. wifi_tcp_server_AdmitAccepted adopted
 * it without shutdown(), so nothing memset the entry; the accept handler
 * itself has to clear the flag, or recv() on the adopted connection is a
 * silent no-op (returns 0, sends nothing) and the client is never served.
 * Since #1790 the application closes such an adoption at the accept (the
 * flag's old value, kept for socketDaqifiRecvPendingAtAccept, says a receive
 * was outstanding), and that shutdown() memsets the entry. The clear stays:
 * a freshly accepted connection has no receive outstanding at the module,
 * whatever the application does next.
 *
 * Fails on the vendor file: the upstream accept handler sets bIsUsed, the SSL
 * flags, the data offset and the session ID, and nothing else.
 * ========================================================================== */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* #1428 r4: no recv() can land between the accept handler's session store
 * and its flag clear any more -- every recv() on the client socket runs on
 * the WINC task, which also runs this handler (check_1073_tcp_issuer pins the
 * callers). So there is no hook point here: the tests below drive the handler
 * and recv() strictly in sequence, as the one task does. */

#include "socket.c"

#include "test_framework.h"

WDRV_WINC_DEBUG_PRINT_CALLBACK pfWINCDebugPrintCb = NULL;

static unsigned gRecvCmds;   /* SOCKET_CMD_RECV requests sent to the chip */
static uint16_t gLastRecvSession; /* session ID the last RECV request carried */
static unsigned gCloseCmds;  /* SOCKET_CMD_CLOSE requests sent to the chip */
static unsigned gSendCmds;         /* SOCKET_CMD_SEND requests sent to the chip */
static uint16_t gLastSendSession;  /* session ID the last SEND request carried */
static void (*gInAccept)(void);    /* runs inside the accept callback */
static uint8_t gReply[64];    /* the canned reply hif_receive hands back */
static unsigned gAccepts;
static uint8_t gBuf[64];
static SOCKET gAcceptedSock;
static int8_t gHifRet = M2M_SUCCESS;  /* #1733: what hif_send returns */

int8_t hif_send(uint8_t u8Gid, uint8_t u8Opcode, uint8_t *pu8CtrlBuf, uint16_t u16CtrlBufSize,
                uint8_t *pu8DataBuf, uint16_t u16DataSize, uint16_t u16DataOffset)
{
    (void) u8Gid; (void) pu8CtrlBuf; (void) u16CtrlBufSize;
    (void) pu8DataBuf; (void) u16DataSize; (void) u16DataOffset;
    uint8_t op = u8Opcode & 0x7f;
    if (op == SOCKET_CMD_RECV) {
        gRecvCmds++;
        gLastRecvSession = ((tstrRecvCmd *) pu8CtrlBuf)->u16SessionID;
    }
    if (op == SOCKET_CMD_SEND) {
        gSendCmds++;
        gLastSendSession = ((tstrSendCmd *) pu8CtrlBuf)->u16SessionID;
    }
    if (op == SOCKET_CMD_CLOSE) gCloseCmds++;
    return gHifRet;
}

int8_t hif_receive(uint32_t u32Addr, uint8_t *pu8Buf, uint16_t u16Sz, uint8_t isDone)
{
    (void) u32Addr; (void) isDone;
    if (pu8Buf == NULL || u16Sz > sizeof gReply) return M2M_ERR_FAIL;
    memcpy(pu8Buf, gReply, u16Sz);
    return M2M_SUCCESS;
}

int8_t hif_register_cb(uint8_t u8Grp, tpfHifCallBack fn)
{
    (void) u8Grp; (void) fn;
    return M2M_SUCCESS;
}

static void app_cb(SOCKET sock, uint8_t u8Msg, void *pvMsg)
{
    (void) sock;
    if (u8Msg == SOCKET_MSG_ACCEPT) {
        gAccepts++;
        gAcceptedSock = ((tstrSocketAcceptMsg *) pvMsg)->sock;
        if (gInAccept) gInAccept();
    }
}

/* The WINC reports an accept of `connected` on listen socket 0. */
static void winc_accepts(SOCKET connected)
{
    tstrAcceptReply r;
    memset(&r, 0, sizeof r);
    r.sListenSock = 0;
    r.sConnectedSock = connected;
    r.u16AppDataOffset = M2M_HIF_HDR_OFFSET + 8;
    memset(gReply, 0, sizeof gReply);
    memcpy(gReply, &r, sizeof r);
    m2m_ip_cb(SOCKET_CMD_ACCEPT, sizeof r, 0);
}

/* The chip completes `sock`'s outstanding receive (status 0: nothing read)
 * for `session`, through the real RECV reply path. */
static void winc_recv_completes(SOCKET sock, uint16_t session)
{
    tstrRecvReply r;
    memset(&r, 0, sizeof r);
    r.sock = sock;
    r.s16RecvStatus = 0;
    r.u16SessionID = session;
    memset(gReply, 0, sizeof gReply);
    memcpy(gReply, &r, sizeof r);
    m2m_ip_cb(SOCKET_CMD_RECV, sizeof r, 0);
}

static void fresh(void)
{
    memset((void *) gastrSockets, 0, sizeof gastrSockets);
    gastrSockets[0].bIsUsed = 1;            /* the listen socket */
    gpfAppSocketCb = app_cb;
    gRecvCmds = gCloseCmds = gAccepts = gSendCmds = 0;
    gLastSendSession = 0;
    gInAccept = NULL;
    gAcceptedSock = -1;
    gLastRecvSession = 0;
    gu32DaqifiRecvSessionDiscards = 0;
    gHifRet = M2M_SUCCESS;
}

TEST(an_adopted_reused_number_arms_a_receive) {
    fresh();
    winc_accepts(1);                         /* client A */
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gRecvCmds, 1u);                /* A's receive is outstanding */
    /* A is gone at the chip, its receive never completed, and the WINC
     * hands the same number to client B. The application adopts B without
     * shutdown() (#1410), so the entry is NOT memset. */
    winc_accepts(1);
    ASSERT_EQ(gAccepts, 2u);
    ASSERT_EQ(gAcceptedSock, 1);
    ASSERT_EQ(gCloseCmds, 0u);
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gRecvCmds, 2u);                /* B's receive really armed */
}

TEST(a_fresh_entry_after_shutdown_arms_a_receive_as_before) {
    fresh();
    winc_accepts(1);
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(shutdown(1), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gCloseCmds, 1u);
    winc_accepts(1);
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gRecvCmds, 2u);
}

TEST(a_second_recv_while_one_is_outstanding_still_sends_nothing) {
    /* The flag keeps its vendor meaning between accepts: the patch clears
     * it only on a new connection. */
    fresh();
    winc_accepts(2);
    ASSERT_EQ(recv(2, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(recv(2, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gRecvCmds, 1u);
}

/* #1733: a receive request the module refuses (hif_send fails -- a zero grant,
 * M2M_ERR_MEM_ALLOC) leaves nothing pending, so the patched recv() clears the
 * flag and the next recv() sends a request. The vendor file kept the flag set:
 * the second recv() sent nothing, returned success, and the socket could never
 * be armed again (upstream wireless_wifi#9). */
TEST(a_refused_recv_leaves_nothing_pending_and_the_next_one_is_sent) {
    fresh();
    winc_accepts(2);
    gHifRet = M2M_ERR_MEM_ALLOC;
    ASSERT_EQ(recv(2, gBuf, sizeof gBuf, 0), SOCK_ERR_BUFFER_FULL);
    ASSERT_EQ(gastrSockets[2].bIsRecvPending, 0);
    gHifRet = M2M_SUCCESS;
    ASSERT_EQ(recv(2, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gRecvCmds, 2u);
    ASSERT_EQ(gastrSockets[2].bIsRecvPending, 1);
}

/* #1733 r4 audit: any other hif_send() failure may come after the request
 * reached the module (its chip_sleep() tail returns a bus error after the
 * hand-back, with no reset), so the flag stays set and the next recv() sends
 * nothing: one receive outstanding, never two. Clearing on every failure armed
 * a second RECV here. */
TEST(a_failure_after_delivery_keeps_the_receive_pending_and_sends_no_second) {
    fresh();
    winc_accepts(2);
    gHifRet = M2M_ERR_BUS_FAIL;
    ASSERT_EQ(recv(2, gBuf, sizeof gBuf, 0), SOCK_ERR_INVALID);   /* not a refusal */
    ASSERT_EQ(gastrSockets[2].bIsRecvPending, 1);
    gHifRet = M2M_SUCCESS;
    ASSERT_EQ(recv(2, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gRecvCmds, 1u);
    ASSERT_EQ(gastrSockets[2].bIsRecvPending, 1);
}

/* #1428: a RECV reply whose session does not match the entry's is
 * discarded by the vendor code -- and now counted, so a bench run can tell
 * "the chip answered a stale session" from "the chip never answered". */
TEST(a_stale_session_recv_reply_is_discarded_and_counted) {
    fresh();
    winc_accepts(1);                          /* client A */
    uint16_t sessA = gastrSockets[1].u16SessionID;
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    winc_accepts(1);                          /* B adopts the number */
    ASSERT_TRUE(gastrSockets[1].u16SessionID != sessA);
    winc_recv_completes(1, sessA);            /* A's late completion */
    ASSERT_EQ(gu32DaqifiRecvSessionDiscards, 1u);
    winc_recv_completes(1, gastrSockets[1].u16SessionID);
    ASSERT_EQ(gu32DaqifiRecvSessionDiscards, 1u);  /* a matching one is not */
}

/* #1428 r9 audit: STATS:CLEar zeroes the count from a higher-priority task,
 * so its ++ must run inside a critical section -- a plain ++ preempted
 * between its load and store undoes the clear. A C statement cannot be split
 * here, so the row pins the guarantee itself: the count rises only between an
 * OSAL_CRIT_Enter and its Leave, and never outside one. */
static unsigned gCritDepth1428, gRoseInside, gRoseOutside;
static uint32_t gAtEnter, gLastSeen;
static void crit_hook(int entering)
{
    if (entering) {
        if (gu32DaqifiRecvSessionDiscards != gLastSeen) gRoseOutside++;
        gAtEnter = gu32DaqifiRecvSessionDiscards;
        gCritDepth1428++;
    } else {
        gCritDepth1428--;
        if (gu32DaqifiRecvSessionDiscards != gAtEnter) gRoseInside++;
    }
    gLastSeen = gu32DaqifiRecvSessionDiscards;
}

TEST(the_discard_count_rises_only_inside_a_critical_section) {
    fresh();
    gCritDepth1428 = gRoseInside = gRoseOutside = 0;
    gAtEnter = gLastSeen = 0;
    osal_crit_hook = crit_hook;
    winc_accepts(1);
    uint16_t sessA = gastrSockets[1].u16SessionID;
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    winc_accepts(1);
    winc_recv_completes(1, sessA);            /* counted: one discard */
    osal_crit_hook = 0;
    ASSERT_EQ(gu32DaqifiRecvSessionDiscards, 1u);
    ASSERT_EQ(gRoseInside, 1u);               /* inside a section ... */
    ASSERT_EQ(gRoseOutside, 0u);              /* ... and never outside one */
    ASSERT_EQ(gCritDepth1428, 0u);            /* every Enter has its Leave */
}

/* The CHIP-SIDE remainder, pinned so it cannot be claimed fixed by accident:
 * a re-arm for A that the WINC task services BEFORE it learns of the reuse
 * (A's receive completed, A's generation still current) carries A's session;
 * the accept handler's flag clear then lets B arm a second receive -- two
 * outstanding, one per session. Whether the chip matches a receive to its
 * session is unknown; tracked as its own ticket, not fixed by #1428. */
TEST(residual_a_recv_before_the_handler_still_carries_the_old_session) {
    fresh();
    winc_accepts(1);
    uint16_t sessA = gastrSockets[1].u16SessionID;
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    winc_recv_completes(1, sessA);
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gLastRecvSession, sessA);       /* re-armed with A's session */
    winc_accepts(1);
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gRecvCmds, 3u);                 /* a second receive, B's */
    ASSERT_EQ(gLastRecvSession, gastrSockets[1].u16SessionID);
}

/* #1407: the module already ended this connection, so the entry is cleared
 * with no close; the next accept on the number then starts clean. */
TEST(forgetting_a_socket_clears_the_entry_and_sends_no_close) {
    fresh();
    winc_accepts(1);
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    tstrSocket zero;
    memset(&zero, 0, sizeof zero);
    socketDaqifiForget(1);
    ASSERT_EQ(gCloseCmds, 0u);
    ASSERT_EQ(memcmp((const void *) &gastrSockets[1], &zero, sizeof zero), 0);
    ASSERT_EQ(gastrSockets[0].bIsUsed, 1);    /* the listen socket is kept */
    socketDaqifiForget(-1);                   /* out of range: nothing */
    socketDaqifiForget(MAX_SOCKET);
    ASSERT_EQ(gastrSockets[0].bIsUsed, 1);
    winc_accepts(1);
    ASSERT_EQ(recv(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gRecvCmds, 2u);
    ASSERT_EQ(gCloseCmds, 0u);
}

/* #1492 r3: the accept handler stores the new session ID before it calls the
 * application. A higher-priority task sending for the OLD client in that gap
 * (here: at the top of the callback, before the application has retired A)
 * must not reach the new one. */
static uint16_t gSessA;
static int16_t gGapPlain, gGapOnSession;
static unsigned gGapSendsPlain, gGapSendsOnSession;
static void send_for_a_in_the_gap(void)
{
    gGapOnSession = socketDaqifiSendOnSession(1, gBuf, sizeof gBuf, 0, gSessA);
    gGapSendsOnSession = gSendCmds;
    gGapPlain = send(1, gBuf, sizeof gBuf, 0);
    gGapSendsPlain = gSendCmds - gGapSendsOnSession;
}

TEST(a_send_for_the_old_client_in_the_accept_gap_is_refused) {
    fresh();
    winc_accepts(1);                          /* client A */
    gSessA = socketDaqifiSessionId(1);
    ASSERT_TRUE(gSessA != 0);
    ASSERT_EQ(socketDaqifiSendOnSession(1, gBuf, sizeof gBuf, 0, gSessA), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gSendCmds, 1u);
    ASSERT_EQ(gLastSendSession, gSessA);
    gSendCmds = 0;
    gInAccept = send_for_a_in_the_gap;
    winc_accepts(1);                          /* B, on A's number */
    ASSERT_EQ(gGapOnSession, SOCK_ERR_CONN_ABORTED);
    ASSERT_EQ(gGapSendsOnSession, 0u);        /* nothing reached the chip */
    /* The defect, shown: the vendor call addresses A's bytes to B. */
    ASSERT_EQ(gGapPlain, SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gGapSendsPlain, 1u);
    ASSERT_EQ(gLastSendSession, socketDaqifiSessionId(1));
    ASSERT_TRUE(gLastSendSession != gSessA);
}

TEST(send_without_an_expectation_is_the_vendors) {
    fresh();
    ASSERT_EQ(send(1, gBuf, sizeof gBuf, 0), SOCK_ERR_INVALID_ARG);   /* unused */
    winc_accepts(1);
    ASSERT_EQ(send(1, gBuf, sizeof gBuf, 0), SOCK_ERR_NO_ERROR);
    ASSERT_EQ(gLastSendSession, socketDaqifiSessionId(1));
    uint16_t sess = socketDaqifiSessionId(1);
    ASSERT_EQ(shutdown(1), SOCK_ERR_NO_ERROR);
    /* A closed entry stays INVALID_ARG, not CONN_ABORTED. */
    ASSERT_EQ(socketDaqifiSendOnSession(1, gBuf, sizeof gBuf, 0, sess), SOCK_ERR_INVALID_ARG);
    ASSERT_EQ(socketDaqifiSessionId(-1), 0u);
    ASSERT_EQ(socketDaqifiSessionId(MAX_SOCKET), 0u);
}

int main(void) {
    RUN(forgetting_a_socket_clears_the_entry_and_sends_no_close);
    RUN(an_adopted_reused_number_arms_a_receive);
    RUN(a_fresh_entry_after_shutdown_arms_a_receive_as_before);
    RUN(a_second_recv_while_one_is_outstanding_still_sends_nothing);
    RUN(a_stale_session_recv_reply_is_discarded_and_counted);
    RUN(the_discard_count_rises_only_inside_a_critical_section);
    RUN(residual_a_recv_before_the_handler_still_carries_the_old_session);
    RUN(a_send_for_the_old_client_in_the_accept_gap_is_refused);
    RUN(send_without_an_expectation_is_the_vendors);
    RUN(a_refused_recv_leaves_nothing_pending_and_the_next_one_is_sent);
    RUN(a_failure_after_delivery_keeps_the_receive_pending_and_sends_no_second);
    return TEST_SUMMARY();
}
