/*
 * #1592: the WINC's TX buffer handshake must not lose buffers to a bus fault.
 *
 * hif_send() asks the WINC for a buffer (WIFI_HOST_RCV_CTRL_2 bit 1), polls
 * until it is granted, reads the address (CTRL_4), fills it, and hands it
 * back (CTRL_3). nm_spi_write_reg() used to resend any write whose SPI
 * response was lost -- after the command had landed. A resent CTRL_2 asks
 * twice: the WINC grants two buffers and the host uses one. On hardware,
 * ~50 such leaks left every grant at address 0 and WiFi dead until the WINC
 * was reset (SYSTem:DIAGnostic:HIF:DUPREQ, 2 runs, 2026-12-20).
 *
 * One translation unit with the REAL m2m_hif.c, nmbus.c and nmspi.c. The fake
 * sits under all of them, at WDRV_WINC_SPISend / WDRV_WINC_SPIReceive, and
 * plays the WINC's side of the SPI protocol against a register file and a
 * pool of TX buffers, so the vendor retry loops run exactly as on the board.
 * The WINC acts on a request the moment the command arrives, which is what
 * the hardware showed: a lost response costs the host ~100 ms (the SPI
 * driver's add-retry budget) before it can resend, ample for a grant.
 *
 * Build with -DTEST1592_OLD_SOURCE against the pre-#1592 sources to see the
 * tests that pin the fix fail.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "m2m_hif.c"
#include "nmbus.c"
#include "nmspi.c"
#include "Util/TestHooks.h"   /* HOOK_WINC_FAULT(), also for the old sources */
#ifdef TEST1592_OLD_SOURCE
uint32_t hif_fault_arm(uint8_t k, uint32_t n) { (void)k; (void)n; return 0U; }
const char *hif_take_send_reset_reason(void) { return NULL; }
#endif
#if defined(TEST1592_OLD_SOURCE) || defined(TEST1592_R1_SOURCE)
void hif_boot_scrub(void) { }   /* absent before #1592 r2 */
#endif
#if defined(TEST1592_OLD_SOURCE) || defined(TEST1592_R1_SOURCE) || defined(TEST1592_R3_SOURCE)
/* absent before #1592 r4, which replaced the zero-grant streak */
void hif_grant_counts(uint32_t *a, uint32_t *b, uint32_t *c) { *a = *b = *c = 0; }
#endif
#include "test_framework.h"

unsigned gTest881LogE;
void nm_sleep(uint32_t ms) { (void)ms; }
int8_t chip_wake(void) { return M2M_SUCCESS; }
int8_t chip_sleep(void) { return M2M_SUCCESS; }
void nm_reset(void) { }
WDRV_WINC_DEBUG_PRINT_CALLBACK pfWINCDebugPrintCb;

/* ---- fake WINC: TX buffers ------------------------------------------- */
#define POOL_MAX   8u
#define BUF_BASE   0x40000u
#define BUF_STEP   0x100u

static unsigned gPoolSize;
static int      gOut[POOL_MAX];     /* buffer i granted, not yet handed back */
static uint32_t gCtrl2, gCtrl4, gCtrl3;
static unsigned gGrants;            /* grants of a real buffer */
static unsigned gZeroGrantsSeen;    /* grants of address 0 */
static unsigned gCommits;           /* CTRL_3 hand-backs of a granted buffer */
static unsigned gBadCommits;        /* hand-backs of a buffer not granted */
static int      gNoGrant;           /* the WINC never answers a request */

static unsigned outstanding(void)
{
    unsigned i, n = 0;
    for (i = 0; i < gPoolSize; i++) n += gOut[i] ? 1u : 0u;
    return n;
}

static void request(void)
{
    unsigned i;
    if (gNoGrant) { gCtrl2 = NBIT1; return; }
    for (i = 0; i < gPoolSize; i++) {
        if (!gOut[i]) {
            gOut[i] = 1;
            gCtrl4 = BUF_BASE + i * BUF_STEP;
            gGrants++;
            gCtrl2 = 0;
            return;
        }
    }
    gCtrl4 = 0;                     /* no buffer: grant address 0 */
    gZeroGrantsSeen++;
    gCtrl2 = 0;
}

static void commit(uint32_t val)
{
    uint32_t addr = val >> 2;
    unsigned i = (addr - BUF_BASE) / BUF_STEP;
    gCtrl3 = val;
    if (addr >= BUF_BASE && i < gPoolSize && gOut[i]) {
        gOut[i] = 0;                /* sent and freed at once */
        gCommits++;
    } else {
        gBadCommits++;
    }
}

/* ---- faults, each counted per SPI attempt ----------------------------- */
static uint32_t gLoseRspAddr;  static int gLoseRspN;   /* command lands, response lost */
static uint32_t gFailCmdAddr;  static int gFailCmdN;   /* command never leaves the host */
static uint32_t gFailReadAddr; static int gFailReadN;  /* register read fails */
static int gFailDmaN;                                  /* block write command fails */
/* The WINC's answer to a single write (ATWINC15x0 Software Design Guide,
 * 14.1.2/14.1.4): an echo, then a state byte -- low nibble 0 none, 1-3 refused
 * (not executed), 5 internal error; high nibble 1 = DMA busy. */
static uint32_t gStateAddr; static int gStateN;        /* echo + this state */
static uint8_t  gStateByte; static int gStateActs, gStateRepeat;
static int      gStateThenOk;  /* r5: then a 0x00 byte, not 0xFF filler */
static uint32_t gNoEchoAddr; static int gNoEchoN;      /* no answer at all */
static int      gNoEchoActs;

/* ---- fake WINC: the SPI slave ---------------------------------------- */
static uint8_t  gRsp[32];
static unsigned gRspLen, gRspPos;
static int      gFailNextReceive;
static enum { IDLE, D_HDR, D_DATA, D_CRC } gDma;
static uint32_t gDmaLeft;

static void rspByte(uint8_t b) { gRsp[gRspLen++] = b; }

bool WDRV_WINC_SPISend(void *p, size_t sz)
{
    const uint8_t *b = p;
    uint32_t addr = ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];

    if (gDma == D_HDR) { gDma = D_DATA; return true; }
    if (gDma == D_DATA) { gDmaLeft -= (uint32_t)sz; gDma = D_CRC; return true; }
    if (gDma == D_CRC) {
        gDma = gDmaLeft ? D_HDR : IDLE;
        if (!gDmaLeft) { gRspLen = gRspPos = 0; rspByte(0xC3); rspByte(0); }
        return true;
    }
    gRspLen = gRspPos = 0;
    switch (b[0]) {
    case CMD_SINGLE_WRITE: {
        uint32_t v = ((uint32_t)b[4] << 24) | ((uint32_t)b[5] << 16) |
                     ((uint32_t)b[6] << 8) | b[7];
        int acts = 1, quiet = 0, state = -1;
        if (gFailCmdN && addr == gFailCmdAddr) { gFailCmdN--; return false; }
        if (gStateN && addr == gStateAddr) { gStateN--; acts = gStateActs; state = gStateByte; }
        else if (gNoEchoN && addr == gNoEchoAddr) { gNoEchoN--; acts = gNoEchoActs; quiet = 1; }
        if (acts && addr == WIFI_HOST_RCV_CTRL_2 && (v & NBIT1)) request();
        else if (acts && addr == WIFI_HOST_RCV_CTRL_3 && (v & NBIT1)) commit(v);
        if (quiet) return true;                 /* every read sees 0xFF */
        rspByte(CMD_SINGLE_WRITE);
        if (state < 0) rspByte(0);
        else {
            int k;
            for (k = 0; k < (gStateRepeat ? 12 : 1); k++) rspByte((uint8_t)state);
            if (gStateThenOk) rspByte(0x00);
        }
        if (gLoseRspN && addr == gLoseRspAddr) { gLoseRspN--; gFailNextReceive = 1; }
        return true;
    }
    case CMD_SINGLE_READ: {
        uint32_t v = 0;
        if (gFailReadN && addr == gFailReadAddr) { gFailReadN--; return false; }
        if (addr == WIFI_HOST_RCV_CTRL_2) v = gCtrl2;
        else if (addr == WIFI_HOST_RCV_CTRL_4) v = gCtrl4;
        else if (addr == WIFI_HOST_RCV_CTRL_3) v = gCtrl3;
        rspByte(CMD_SINGLE_READ); rspByte(0);
        rspByte(0xF3);
        rspByte((uint8_t)v); rspByte((uint8_t)(v >> 8));
        rspByte((uint8_t)(v >> 16)); rspByte((uint8_t)(v >> 24));
        rspByte(0); rspByte(0);
        return true;
    }
    case CMD_DMA_EXT_WRITE:
        if (gFailDmaN) { gFailDmaN--; return false; }
        gDmaLeft = ((uint32_t)b[4] << 16) | ((uint32_t)b[5] << 8) | b[6];
        gDma = D_HDR;
        rspByte(CMD_DMA_EXT_WRITE); rspByte(0);
        return true;
    case CMD_RESET:
        gDma = IDLE;
        rspByte(0xFF); rspByte(CMD_RESET); rspByte(0);
        return true;
    default:
        return false;
    }
}

bool WDRV_WINC_SPIReceive(void *p, size_t sz)
{
    uint8_t *b = p;
    if (gFailNextReceive) { gFailNextReceive = 0; return false; }
    for (size_t i = 0; i < sz; i++)
        b[i] = gRspPos < gRspLen ? gRsp[gRspPos++] : 0xFF;
    return true;
}

/* ---- helpers ---------------------------------------------------------- */
static uint32_t gResetBase;
static uint32_t resets(void) { return hif_rx_reset_requests() - gResetBase; }

static void setup(unsigned pool)
{
    hif_init(NULL);
    memset(gOut, 0, sizeof gOut);
    gPoolSize = pool;
    gCtrl2 = gCtrl4 = gCtrl3 = 0;
    gGrants = gZeroGrantsSeen = gCommits = gBadCommits = 0;
    gNoGrant = 0;
    gLoseRspN = gFailCmdN = gFailReadN = gFailDmaN = 0;
    gStateN = gNoEchoN = 0;
    gStateActs = gStateRepeat = gNoEchoActs = 0;
    gStateThenOk = 0;
    gFailNextReceive = 0;
    gDma = IDLE;
    gu8Crc_off = 0;   /* r5: a test that ran nm_spi_init() left CRC off; the fake
                       * expects the boot state every other test starts in */
    gResetBase = hif_rx_reset_requests();
}

static int8_t send1(void)
{
    uint8_t ctrl[16] = { 0 };
    return hif_send(M2M_REQ_GROUP_IP, 0x48, ctrl, sizeof ctrl, NULL, 0, 0);
}

/* ---- tests ------------------------------------------------------------ */

TEST(sends_use_one_buffer_each_and_hand_it_back)
{
    setup(4);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(gGrants, 3);
    ASSERT_EQ(gCommits, 3);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

/* The fix: a buffer request whose response is lost is not asked again. */
TEST(lost_request_response_does_not_leak_a_buffer)
{
    setup(4);
    gLoseRspAddr = WIFI_HOST_RCV_CTRL_2; gLoseRspN = 1;
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(gGrants, 1);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

/* The field failure, compressed: every request's response lost, many times
 * the pool. Resending leaks a buffer per send and ends in address-0 grants. */
TEST(repeated_lost_request_responses_never_exhaust_the_pool)
{
    unsigned i;
    setup(4);
    for (i = 0; i < 60; i++) {
        gLoseRspAddr = WIFI_HOST_RCV_CTRL_2; gLoseRspN = 1;
        ASSERT_EQ(send1(), M2M_SUCCESS);
    }
    ASSERT_EQ(gZeroGrantsSeen, 0);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

/* A request whose command never left the host is retried, and costs nothing. */
TEST(request_command_not_sent_is_retried)
{
    setup(4);
    gFailCmdAddr = WIFI_HOST_RCV_CTRL_2; gFailCmdN = 3;
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(gGrants, 1);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

TEST(request_command_never_sent_fails_without_a_reset)
{
    setup(4);
    gFailCmdAddr = WIFI_HOST_RCV_CTRL_2; gFailCmdN = SPI_RETRY_COUNT;
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(gGrants, 0);
    ASSERT_EQ(resets(), 0);          /* nothing was asked, nothing is owed */
}

/* The hand-back is not resent either: its command landed, so the message is
 * the WINC's and the send succeeded. Resending hands back a buffer twice. */
TEST(lost_commit_response_is_not_resent_and_the_send_succeeds)
{
    setup(4);
    gLoseRspAddr = WIFI_HOST_RCV_CTRL_3; gLoseRspN = 1;
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(gCommits, 1);
    ASSERT_EQ(gBadCommits, 0);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

/* A buffer granted and never handed back is lost to the WINC: reset it. */
TEST(commit_never_sent_requests_a_reset)
{
    setup(4);
    gFailCmdAddr = WIFI_HOST_RCV_CTRL_3; gFailCmdN = SPI_RETRY_COUNT;
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(outstanding(), 1);
    ASSERT_EQ(resets(), 1);
}

TEST(buffer_write_failure_after_a_grant_requests_a_reset)
{
    setup(4);
    gFailDmaN = SPI_RETRY_COUNT;
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(outstanding(), 1);
    ASSERT_EQ(resets(), 1);
}

/* A failed poll read does not end the request: the grant is still used. */
TEST(failed_poll_reads_keep_polling_and_use_the_grant)
{
    setup(4);
    gFailReadAddr = WIFI_HOST_RCV_CTRL_2; gFailReadN = 2 * SPI_RETRY_COUNT;
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(gGrants, 1);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

TEST(unreadable_poll_gives_up_and_requests_a_reset)
{
    setup(4);
    gFailReadAddr = WIFI_HOST_RCV_CTRL_2; gFailReadN = 100 * SPI_RETRY_COUNT;
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(resets(), 1);
}

TEST(unreadable_grant_address_is_read_again)
{
    setup(4);
    gFailReadAddr = WIFI_HOST_RCV_CTRL_4; gFailReadN = 2 * SPI_RETRY_COUNT;
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

TEST(unanswered_request_times_out_and_requests_a_reset)
{
    setup(4);
    gNoGrant = 1;
    ASSERT_EQ(send1(), M2M_ERR_MEM_ALLOC);
    ASSERT_EQ(resets(), 1);
}

/* #1592 r2: a write can fail in ways that say different things about whether
 * the WINC acted. Each test first completes one send, so CTRL_4 holds the
 * address of a buffer already handed back: a host that polls after a request
 * the WINC never ran takes that stale address and writes into a buffer it
 * does not own (gBadCommits). */
static void state_fault(uint32_t addr, int n, uint8_t state, int acts, int repeat)
{
    gStateAddr = addr; gStateN = n; gStateByte = state;
    gStateActs = acts; gStateRepeat = repeat;
}

/* Refused (CRC7 error): not executed, so it is asked again -- and the state
 * byte decides, not the filler the vendor's retry loop reads after it. */
TEST(refused_request_is_asked_again_and_no_stale_buffer_is_used)
{
    setup(4);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    state_fault(WIFI_HOST_RCV_CTRL_2, 1, 0x03, 0, 0);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(gGrants, 2);
    ASSERT_EQ(gCommits, 2);
    ASSERT_EQ(gBadCommits, 0);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

TEST(request_refused_every_time_fails_without_a_reset)
{
    setup(4);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    state_fault(WIFI_HOST_RCV_CTRL_2, SPI_RETRY_COUNT, 0x01, 0, 0);
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(gGrants, 1);
    ASSERT_EQ(gBadCommits, 0);
    ASSERT_EQ(resets(), 0);          /* nothing was asked, nothing is owed */
}

/* No echo: the host cannot know whether the request ran. It may not poll
 * (stale address) nor ask again (two grants): it resets the WINC. */
TEST(unanswered_request_that_did_not_run_resets_and_uses_no_buffer)
{
    setup(4);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    gNoEchoAddr = WIFI_HOST_RCV_CTRL_2; gNoEchoN = 1; gNoEchoActs = 0;
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(gGrants, 1);
    ASSERT_EQ(gBadCommits, 0);
    ASSERT_EQ(resets(), 1);
}

TEST(unanswered_request_that_ran_resets_and_is_not_asked_again)
{
    setup(4);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    gNoEchoAddr = WIFI_HOST_RCV_CTRL_2; gNoEchoN = 1; gNoEchoActs = 1;
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(gGrants, 2);           /* one grant, recovered by the reset */
    ASSERT_EQ(gBadCommits, 0);
    ASSERT_EQ(resets(), 1);
}

/* Internal error (5): the guide's remedy is a soft reset of the WINC. */
TEST(request_internal_error_resets)
{
    setup(4);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    state_fault(WIFI_HOST_RCV_CTRL_2, 1, 0x05, 0, 1);
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(gBadCommits, 0);
    ASSERT_EQ(resets(), 1);
}

/* No error with the DMA busy throughout: accepted, so it is polled, once. */
TEST(request_accepted_with_dma_busy_is_polled_not_asked_again)
{
    setup(4);
    state_fault(WIFI_HOST_RCV_CTRL_2, 1, 0x10, 1, 1);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(gGrants, 1);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

/* A refused hand-back is handed back again; it is not a sent message. */
TEST(refused_hand_back_is_handed_back_again)
{
    setup(4);
    state_fault(WIFI_HOST_RCV_CTRL_3, 1, 0x03, 0, 0);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(gCommits, 1);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

/* An unanswered hand-back may never have run: the send is not reported as
 * sent (the caller would count it and wait for its send callback), and the
 * WINC is reset to recover the buffer. */
TEST(unanswered_hand_back_resets_and_is_not_reported_sent)
{
    setup(4);
    gNoEchoAddr = WIFI_HOST_RCV_CTRL_3; gNoEchoN = 1; gNoEchoActs = 0;
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(gCommits, 0);
    ASSERT_EQ(resets(), 1);
}

TEST(hand_back_internal_error_resets_and_is_not_reported_sent)
{
    setup(4);
    state_fault(WIFI_HOST_RCV_CTRL_3, 1, 0x05, 1, 1);
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(gCommits, 1);
    ASSERT_EQ(gBadCommits, 0);
    ASSERT_EQ(resets(), 1);
}

/* #1592 r5: the vendor's response loop reads until some byte is 0x00, so an
 * error state followed by a 0x00 returned success, and the classifier never
 * ran. The guide (14.1.2) defines only two response bytes, echo and state, so
 * nothing settles whether that 0x00 means "busy, then executed". Such a write
 * is UNKNOWN: not resent, not success, and the WINC is reset. Each case is
 * run with the WINC acting and not acting, which the host cannot tell apart. */
static void state_then_ok(uint32_t addr, uint8_t state, int acts)
{
    state_fault(addr, 1, state, acts, 0);
    gStateThenOk = 1;
}

TEST(request_refused_then_zero_is_unknown_whether_or_not_it_ran)
{
    int acts;
    for (acts = 0; acts <= 1; acts++) {
        setup(4);
        ASSERT_EQ(send1(), M2M_SUCCESS);        /* CTRL_4 now holds a stale address */
        state_then_ok(WIFI_HOST_RCV_CTRL_2, 0x03, acts);
        ASSERT_TRUE(send1() != M2M_SUCCESS);
        ASSERT_EQ(gGrants, 1u + (unsigned)acts);  /* asked once, never twice */
        ASSERT_EQ(gBadCommits, 0);              /* no stale buffer written */
        ASSERT_EQ(gCommits, 1);                 /* only the first send's */
        ASSERT_EQ(resets(), 1);
    }
}

TEST(hand_back_refused_then_zero_is_unknown_whether_or_not_it_ran)
{
    int acts;
    for (acts = 0; acts <= 1; acts++) {
        setup(4);
        state_then_ok(WIFI_HOST_RCV_CTRL_3, 0x01, acts);
        ASSERT_TRUE(send1() != M2M_SUCCESS);    /* not reported as sent */
        ASSERT_EQ(gCommits, (unsigned)acts);    /* handed back once at most */
        ASSERT_EQ(gBadCommits, 0);
        ASSERT_EQ(resets(), 1);                 /* recovers a buffer not returned */
    }
}

/* Internal error 5, then 0x00: also UNKNOWN (it already was when no 0x00
 * followed). */
TEST(request_internal_error_then_zero_resets)
{
    setup(4);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    state_then_ok(WIFI_HOST_RCV_CTRL_2, 0x05, 0);
    ASSERT_TRUE(send1() != M2M_SUCCESS);
    ASSERT_EQ(gBadCommits, 0);
    ASSERT_EQ(resets(), 1);
}

/* The control: no error with the DMA busy, then 0x00, is the guide's "no
 * error" -- a success, polled once, no reset. */
TEST(request_dma_busy_then_zero_is_success)
{
    setup(4);
    state_then_ok(WIFI_HOST_RCV_CTRL_2, 0x10, 1);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(gGrants, 1);
    ASSERT_EQ(gCommits, 1);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

/* .bss is not zeroed on every reset (#409): boot must clear the retained
 * grant counts (wifi_manager's backstop differences them),
 * and a retained reset reason, or a later reset would be logged with it. */
TEST(boot_scrub_clears_retained_counts_and_reset_reason)
{
    uint32_t z, r, e;
    setup(1);
    ASSERT_EQ(send1(), M2M_SUCCESS); /* a real grant */
    gOut[0] = 1;                     /* the only buffer is in use */
    ASSERT_EQ(send1(), M2M_ERR_MEM_ALLOC);
    ASSERT_EQ(send1(), M2M_ERR_MEM_ALLOC);
    gNoGrant = 1;
    (void)send1();                   /* leaves a reset reason behind */
    hif_boot_scrub();
    hif_grant_counts(&z, &r, &e);
    ASSERT_EQ(z, 0);
    ASSERT_EQ(r, 0);
    ASSERT_EQ(e, 0);
    ASSERT_TRUE(hif_take_send_reset_reason() == NULL);
}

/* #1592 r3: a WINC (de)init also drops a send-side reason. wifi_manager's
 * Deinit consumes the pending request; a reason left behind would be logged
 * against the next, unrelated RX-side reset. */
#if !defined(TEST1592_OLD_SOURCE) && !defined(TEST1592_R1_SOURCE)
TEST(winc_init_and_deinit_drop_a_send_side_reason)
{
    setup(1);
    gOut[0] = 1;
    gNoGrant = 1;
    (void)send1();                   /* leaves a reset reason behind */
    hif_deinit(NULL);
    ASSERT_TRUE(hif_take_send_reset_reason() == NULL);
    setup(1);
    gOut[0] = 1;
    gNoGrant = 1;
    (void)send1();
    hif_init(NULL);
    ASSERT_TRUE(hif_take_send_reset_reason() == NULL);
}
#endif

/* The request count now has writers on two tasks (any sender, and the WINC
 * task's hif_receive(), outside hifSemaphore): every increment must happen
 * inside a critical section, never between two. */
static uint32_t gCritAt, gCritDepth, gCountedInside, gCountedOutside;
static void crit_probe(int entering)
{
    if (entering) { if (gCritDepth++ == 0) gCritAt = resets(); }
    else if (--gCritDepth == 0) gCountedInside += resets() - gCritAt;
}

TEST(reset_requests_are_counted_inside_a_critical_section)
{
    uint32_t before;
    setup(4);
    gCritDepth = gCountedInside = 0;
    osal_crit_hook = crit_probe;
    before = resets();
    gNoGrant = 1;
    ASSERT_EQ(send1(), M2M_ERR_MEM_ALLOC);
    osal_crit_hook = NULL;
    gCountedOutside = (resets() - before) - gCountedInside;
    ASSERT_EQ(resets() - before, 1);
    ASSERT_EQ(gCountedInside, 1);
    ASSERT_EQ(gCountedOutside, 0);
}

/* Address 0 is the WINC's answer when it has no buffer: not a fault of the
 * handshake, so no reset here; it is counted for wifi_manager's backstop,
 * which judges zero grants against real ones over a window, and restarts
 * that window when a WINC (de)init advances the epoch. */
TEST(grants_are_counted_zero_and_real_without_a_reset)
{
    uint32_t z0, r0, e0, z1, r1, e1;
    setup(1);
    hif_grant_counts(&z0, &r0, &e0);
    gOut[0] = 1;                     /* the only buffer is in use */
    ASSERT_EQ(send1(), M2M_ERR_MEM_ALLOC);
    ASSERT_EQ(send1(), M2M_ERR_MEM_ALLOC);
    gOut[0] = 0;
    ASSERT_EQ(send1(), M2M_SUCCESS);
    hif_grant_counts(&z1, &r1, &e1);
    ASSERT_EQ(z1 - z0, 2);
    ASSERT_EQ(r1 - r0, 1);
    ASSERT_EQ(e1, e0);
    ASSERT_EQ(resets(), 0);
    hif_init(NULL);
    hif_grant_counts(&z1, &r1, &e1);
    ASSERT_EQ(e1 - e0, 1);
    hif_deinit(NULL);
    hif_grant_counts(&z1, &r1, &e1);
    ASSERT_EQ(e1 - e0, 2);
    ASSERT_EQ(z1 - z0, 2);           /* totals are never cleared, only differenced */
}

#if HOOK_WINC_FAULT() && !defined(TEST1592_OLD_SOURCE)
/* Hook kind 1 loses the next request's response after it landed: the fix
 * leaks nothing, so this is what the bench test uses to prove it. */
TEST(fault_kind_1_loses_request_responses_and_leaks_nothing)
{
    unsigned i;
    setup(4);
    hif_fault_arm(1, 10);
    for (i = 0; i < 12; i++) ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(s_u32FaultRspCount, 0);   /* all ten were used */
    ASSERT_EQ(gGrants, 12);
    ASSERT_EQ(outstanding(), 0);
    ASSERT_EQ(resets(), 0);
}

/* Hook kind 2 duplicates the next request: one buffer leaked per use. */
TEST(fault_kind_2_leaks_one_buffer_per_use)
{
    setup(4);
    hif_fault_arm(2, 2);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(outstanding(), 2);
    ASSERT_EQ(gGrants, 5);
}

/* Re-arming reports what the previous arm left unused, which is how the
 * bench test proves its injections fired. */
TEST(rearming_reports_unused_injections)
{
    setup(4);
    hif_fault_arm(1, 10);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(hif_fault_arm(2, 5), 8);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(hif_fault_arm(0, 0), 4);
    ASSERT_EQ(hif_fault_arm(0, 0), 0);
}

TEST(winc_init_disarms_the_faults)
{
    setup(4);
    hif_fault_arm(2, 5);
    hif_init(NULL);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(outstanding(), 0);
    hif_fault_arm(1, 5);
    ASSERT_EQ(s_u32FaultRspCount, 5);
    (void)nm_spi_init();             /* WINC (re)init clears kind 1 */
    ASSERT_EQ(s_u32FaultRspCount, 0);
}

/* #1592 r6: the kind-2 count is armed by the SCPI task and taken by the
 * sender, so its check and decrement are one critical section. The probe
 * sees each section's entry and exit: the decrement must fall inside one,
 * and a disarm injected at a section's entry (the preemption the section
 * exists to exclude) must be seen by the check, never wrapped past 0. */
static uint32_t gDupAtEnter, gDupDecInside, gInjectDisarm;
static void dup_probe(int entering)
{
    if (entering) {
        if (gInjectDisarm) { gInjectDisarm = 0; s_u32FaultDupReq = 0; }
        gDupAtEnter = s_u32FaultDupReq;
    } else if (s_u32FaultDupReq + 1U == gDupAtEnter) {
        gDupDecInside++;
    }
}

TEST(fault_dup_count_is_taken_inside_a_critical_section)
{
    setup(4);
    hif_fault_arm(2, 3);
    gDupDecInside = 0;
    osal_crit_hook = dup_probe;
    ASSERT_EQ(send1(), M2M_SUCCESS);
    osal_crit_hook = NULL;
    ASSERT_EQ(gDupDecInside, 1);
    ASSERT_EQ(s_u32FaultDupReq, 2);
}

TEST(a_disarm_racing_the_dup_take_never_wraps_the_count)
{
    uint32_t used, reinit;
    setup(4);
    hif_fault_arm(2, 1);
    gInjectDisarm = 1;
    osal_crit_hook = dup_probe;
    ASSERT_EQ(send1(), M2M_SUCCESS);
    osal_crit_hook = NULL;
    ASSERT_EQ(s_u32FaultDupReq, 0);          /* not 0xFFFFFFFF */
    ASSERT_EQ(gGrants, 1);                   /* nothing duplicated */
    hif_fault_report(&used, &reinit);
    ASSERT_EQ(used, 0);
}

/* nm_spi_init()'s clear of the kind-1 count must hold s_spiLock, which
 * spi_write_reg()'s check and decrement run under. */
static uint32_t gRspAtLock, gRspClearedLocked, gLockDepth;
static void rsp_lock_probe(int locking)
{
    if (locking) { if (gLockDepth++ == 0) gRspAtLock = s_u32FaultRspCount; }
    else if (--gLockDepth == 0 && gRspAtLock != 0U && s_u32FaultRspCount == 0U)
        gRspClearedLocked++;
}

TEST(spi_init_clears_the_kind_1_count_under_the_spi_lock)
{
    setup(4);
    hif_fault_arm(1, 5);
    gRspClearedLocked = gLockDepth = 0;
    osal_mutex_hook = rsp_lock_probe;
    (void)nm_spi_init();
    osal_mutex_hook = NULL;
    ASSERT_EQ(s_u32FaultRspCount, 0);
    ASSERT_EQ(gRspClearedLocked, 1);
}

/* #1592 r5: a WINC re-init clears the armed count, so "0 unused" cannot tell
 * consumed from cleared. The report counts consumption, which only an arm
 * resets, and the driver re-inits since the arm. */
TEST(fault_report_counts_consumption_that_a_reinit_does_not_clear)
{
    uint32_t used, reinit;
    setup(4);
    hif_fault_arm(1, 10);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    hif_fault_report(&used, &reinit);
    ASSERT_EQ(used, 2);
    ASSERT_EQ(reinit, 0);
    (void)nm_spi_init();             /* clears the armed count ... */
    hif_init(NULL);
    hif_fault_report(&used, &reinit);
    ASSERT_EQ(used, 2);              /* ... never the consumed one */
    ASSERT_EQ(reinit, 2);
    ASSERT_EQ(hif_fault_arm(0, 0), 0);   /* "unused" alone reads as all 10 used */
    hif_fault_report(&used, &reinit);
    ASSERT_EQ(used, 0);              /* the arm resets both */
    ASSERT_EQ(reinit, 0);
}

TEST(fault_report_counts_kind_2_and_a_deinit)
{
    uint32_t used, reinit;
    setup(4);
    hif_fault_arm(2, 3);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    hif_deinit(NULL);
    hif_fault_report(&used, &reinit);
    ASSERT_EQ(used, 2);
    ASSERT_EQ(reinit, 1);
}

/* Retained RAM (#409) must not pass for a report: nothing before the first
 * arm after boot. */
TEST(fault_report_is_zero_until_armed_after_boot)
{
    uint32_t used, reinit;
    setup(4);
    hif_fault_arm(2, 3);
    ASSERT_EQ(send1(), M2M_SUCCESS);
    hif_boot_scrub();
    hif_fault_report(&used, &reinit);
    ASSERT_EQ(used, 0);
    ASSERT_EQ(reinit, 0);
}
#endif

#if HOOK_WINC_FAULT() && !defined(TEST1592_OLD_SOURCE)
/* #1602: kind 3 fails the next n WINC inits. Each init consumes one, so a
 * re-init must NOT clear it (it is what the hook fails), and the count must
 * be checked and taken in one critical section (SCPI task arms, the WINC
 * driver task takes). */
TEST(fault_kind_3_fails_the_next_n_inits_and_survives_a_reinit)
{
    uint32_t used, reinit;
    setup(4);
    hif_fault_arm(3, 2);
    ASSERT_EQ(hif_fault_take_init_fail(), 1);
    hif_init(NULL);                  /* a re-init does not clear kind 3 */
    (void)nm_spi_init();
    hif_deinit(NULL);
    ASSERT_EQ(hif_fault_take_init_fail(), 1);
    ASSERT_EQ(hif_fault_take_init_fail(), 0);   /* the third init proceeds */
    hif_fault_report(&used, &reinit);
    ASSERT_EQ(used, 2);
    ASSERT_EQ(hif_fault_arm(0, 0), 0);          /* nothing left unused */
}

TEST(arming_another_kind_or_disarming_drops_kind_3)
{
    setup(4);
    hif_fault_arm(3, 4);
    ASSERT_EQ(hif_fault_take_init_fail(), 1);
    ASSERT_EQ(hif_fault_arm(1, 1), 3);          /* reports the 3 left */
    ASSERT_EQ(hif_fault_take_init_fail(), 0);
    hif_fault_arm(3, 2);
    ASSERT_EQ(hif_fault_arm(0, 0), 2);
    ASSERT_EQ(hif_fault_take_init_fail(), 0);
}

/* .bss is not zeroed on every reset (#409) and nothing but an arm or the
 * boot scrub resets kind 3: a stale count must never fail a real boot. */
TEST(a_stale_kind_3_count_fails_no_init)
{
    hif_boot_scrub();
    ASSERT_EQ(s_u32FaultInitFail, 0);
    s_u32FaultInitFail = 7;          /* retained garbage, never armed */
    ASSERT_EQ(hif_fault_take_init_fail(), 0);
    ASSERT_EQ(s_u32FaultInitFail, 7);
    hif_boot_scrub();
    ASSERT_EQ(s_u32FaultInitFail, 0);
}

static uint32_t gInitAtEnter, gInitDecInside;
static void init_probe(int entering)
{
    if (entering) gInitAtEnter = s_u32FaultInitFail;
    else if (s_u32FaultInitFail + 1U == gInitAtEnter) gInitDecInside++;
}

TEST(the_kind_3_count_is_taken_inside_a_critical_section)
{
    setup(4);
    hif_fault_arm(3, 3);
    gInitDecInside = 0;
    osal_crit_hook = init_probe;
    ASSERT_EQ(hif_fault_take_init_fail(), 1);
    osal_crit_hook = NULL;
    ASSERT_EQ(gInitDecInside, 1);
    ASSERT_EQ(s_u32FaultInitFail, 2);
    hif_fault_arm(0, 0);
}
#endif

int main(void)
{
    printf("#1592 TX buffer handshake through the real HIF and SPI layers\n");
    RUN(sends_use_one_buffer_each_and_hand_it_back);
    RUN(lost_request_response_does_not_leak_a_buffer);
    RUN(repeated_lost_request_responses_never_exhaust_the_pool);
    RUN(request_command_not_sent_is_retried);
    RUN(request_command_never_sent_fails_without_a_reset);
    RUN(lost_commit_response_is_not_resent_and_the_send_succeeds);
    RUN(commit_never_sent_requests_a_reset);
    RUN(buffer_write_failure_after_a_grant_requests_a_reset);
    RUN(failed_poll_reads_keep_polling_and_use_the_grant);
    RUN(unreadable_poll_gives_up_and_requests_a_reset);
    RUN(unreadable_grant_address_is_read_again);
    RUN(unanswered_request_times_out_and_requests_a_reset);
    RUN(reset_requests_are_counted_inside_a_critical_section);
    RUN(grants_are_counted_zero_and_real_without_a_reset);
    RUN(refused_request_is_asked_again_and_no_stale_buffer_is_used);
    RUN(request_refused_every_time_fails_without_a_reset);
    RUN(unanswered_request_that_did_not_run_resets_and_uses_no_buffer);
    RUN(unanswered_request_that_ran_resets_and_is_not_asked_again);
    RUN(request_internal_error_resets);
    RUN(request_accepted_with_dma_busy_is_polled_not_asked_again);
    RUN(refused_hand_back_is_handed_back_again);
    RUN(unanswered_hand_back_resets_and_is_not_reported_sent);
    RUN(hand_back_internal_error_resets_and_is_not_reported_sent);
    RUN(request_refused_then_zero_is_unknown_whether_or_not_it_ran);
    RUN(hand_back_refused_then_zero_is_unknown_whether_or_not_it_ran);
    RUN(request_internal_error_then_zero_resets);
    RUN(request_dma_busy_then_zero_is_success);
    RUN(boot_scrub_clears_retained_counts_and_reset_reason);
#if !defined(TEST1592_OLD_SOURCE) && !defined(TEST1592_R1_SOURCE)
    RUN(winc_init_and_deinit_drop_a_send_side_reason);
#endif
#if HOOK_WINC_FAULT() && !defined(TEST1592_OLD_SOURCE)
    RUN(fault_kind_1_loses_request_responses_and_leaks_nothing);
    RUN(fault_kind_2_leaks_one_buffer_per_use);
    RUN(rearming_reports_unused_injections);
    RUN(winc_init_disarms_the_faults);
    RUN(fault_dup_count_is_taken_inside_a_critical_section);
    RUN(a_disarm_racing_the_dup_take_never_wraps_the_count);
    RUN(spi_init_clears_the_kind_1_count_under_the_spi_lock);
    RUN(fault_report_counts_consumption_that_a_reinit_does_not_clear);
    RUN(fault_report_counts_kind_2_and_a_deinit);
    RUN(fault_report_is_zero_until_armed_after_boot);
    RUN(fault_kind_3_fails_the_next_n_inits_and_survives_a_reinit);
    RUN(arming_another_kind_or_disarming_drops_kind_3);
    RUN(a_stale_kind_3_count_fails_no_init);
    RUN(the_kind_3_count_is_taken_inside_a_critical_section);
#endif
    return TEST_SUMMARY();
}
