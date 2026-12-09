/* ==========================================================================
 * test_1410_accept_recv_pending.c -- #1410: the REAL WINC socket.c accept
 * handler must leave a reused socket entry able to arm a receive.
 *
 * socket.c is #included verbatim; only the HIF layer below it is faked
 * (hif_send records the opcode, hif_receive hands back a canned reply).
 *
 * The scenario is the one the #1410 fix makes reachable: the held client's
 * recv() is outstanding (bIsRecvPending = 1) when the WINC accepts a NEW
 * connection under that same number. wifi_tcp_server_AdmitAccepted adopts it
 * without shutdown(), so nothing memsets the entry; the accept handler itself
 * has to clear the flag, or recv() on the adopted connection is a silent
 * no-op (returns 0, sends nothing) and the client is never served.
 *
 * Fails on the vendor file: the upstream accept handler sets bIsUsed, the SSL
 * flags, the data offset and the session ID, and nothing else.
 * ========================================================================== */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "socket.c"

#include "test_framework.h"

WDRV_WINC_DEBUG_PRINT_CALLBACK pfWINCDebugPrintCb = NULL;

static unsigned gRecvCmds;   /* SOCKET_CMD_RECV requests sent to the chip */
static unsigned gCloseCmds;  /* SOCKET_CMD_CLOSE requests sent to the chip */
static tstrAcceptReply gReply;
static unsigned gAccepts;
static SOCKET gAcceptedSock;

int8_t hif_send(uint8_t u8Gid, uint8_t u8Opcode, uint8_t *pu8CtrlBuf, uint16_t u16CtrlBufSize,
                uint8_t *pu8DataBuf, uint16_t u16DataSize, uint16_t u16DataOffset)
{
    (void) u8Gid; (void) pu8CtrlBuf; (void) u16CtrlBufSize;
    (void) pu8DataBuf; (void) u16DataSize; (void) u16DataOffset;
    uint8_t op = u8Opcode & 0x7f;
    if (op == SOCKET_CMD_RECV) gRecvCmds++;
    if (op == SOCKET_CMD_CLOSE) gCloseCmds++;
    return M2M_SUCCESS;
}

int8_t hif_receive(uint32_t u32Addr, uint8_t *pu8Buf, uint16_t u16Sz, uint8_t isDone)
{
    (void) u32Addr; (void) isDone;
    if (pu8Buf == NULL || u16Sz > sizeof gReply) return M2M_ERR_FAIL;
    memcpy(pu8Buf, &gReply, u16Sz);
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
    }
}

static uint8_t gBuf[64];

/* The WINC reports an accept of `connected` on listen socket 0. */
static void winc_accepts(SOCKET connected)
{
    memset(&gReply, 0, sizeof gReply);
    gReply.sListenSock = 0;
    gReply.sConnectedSock = connected;
    gReply.u16AppDataOffset = M2M_HIF_HDR_OFFSET + 8;
    m2m_ip_cb(SOCKET_CMD_ACCEPT, sizeof gReply, 0);
}

static void fresh(void)
{
    memset((void *) gastrSockets, 0, sizeof gastrSockets);
    gastrSockets[0].bIsUsed = 1;            /* the listen socket */
    gpfAppSocketCb = app_cb;
    gRecvCmds = gCloseCmds = gAccepts = 0;
    gAcceptedSock = -1;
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

int main(void) {
    RUN(an_adopted_reused_number_arms_a_receive);
    RUN(a_fresh_entry_after_shutdown_arms_a_receive_as_before);
    RUN(a_second_recv_while_one_is_outstanding_still_sends_nothing);
    return TEST_SUMMARY();
}
