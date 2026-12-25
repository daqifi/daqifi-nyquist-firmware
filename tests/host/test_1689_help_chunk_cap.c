/* ==========================================================================
 * test_1689_help_chunk_cap.c -- issue #1689
 *
 * WHAT IS UNDER TEST
 *
 * HELP's reply is ~8 KB, written in chunks. Each transport's write is
 * all-or-nothing against its ring: the WiFi path (WriteBufferChecked,
 * wifi_tcp_server.c) refuses a write unless its WHOLE length fits, and
 * SCPI_WriteWithRetry retries a refusal 200 times, 5 ms apart. HELP used to
 * flush whole 2048-byte response-buffer fills, so on a WiFi ring at its floor
 * (STREAMING_WIFI_MIN, 1400) the first chunk could never fit: 200 refusals,
 * a short write, the #1004 latch, -200, and a reply cut after its header.
 * Measured on hardware by the #1689 probe (v3.10.0, ring 1400: 1 line of 305,
 * 200 RejectedCalls).
 *
 * The fix caps every HELP write at SCPI_HELP_CHUNK_MAX (1024), with
 * _Static_asserts tying it under both ring floors. A chunk that fits the ring
 * can still meet bytes already queued with no send in flight -- an unsent
 * residue (a send starts only when an ACCEPTED write leaves more than
 * WIFI_WBUFFER_SIZE*3/10 queued) or a send that failed -- and a refused write
 * used to start nothing. ExecWrite now starts a send on a refusal
 * (drain-on-refusal, #1689), so the retry finds room.
 *
 * HOW
 *
 * The REAL ScpiHelpWrite, scpi_help_append and SCPI_Help, the REAL SCPI_HELP_*
 * defines and asserts, and the REAL ExecWrite (wifi_tcp_server.c) are spliced
 * by the Makefile (gen_1689_help.h, gen_1689_execwrite.h). The ring floors
 * come from the REAL StreamingBufferPool.h, WIFI_WBUFFER_SIZE and
 * WIFI_TCP_MAX_IN_FLIGHT from the REAL wifi_tcp_server.h, and the Makefile pins
 * that WriteBufferChecked still flushes at WIFI_WBUFFER_SIZE*3/10. Only the
 * transport below ExecWrite is modelled, written through SCPI_WriteWithRetry's
 * 200 x 5 ms loop:
 *   WiFi (WriteBufferChecked / TransmitBufferedData / SendCompleted): an
 *   accepted write that leaves more than the threshold queued, with fewer than
 *   WIFI_TCP_MAX_IN_FLIGHT sends out, sends up to one WIFI_WBUFFER_SIZE. A
 *   refusal starts nothing by itself. During a 5 ms wait the WINC driver task
 *   delivers one completion if a send is out and the host is reading, and the
 *   completion chains the next send. Nothing else drains: the WifiTask's own
 *   TransmitBufferedData cannot run while it is inside this callback.
 *   USB (UsbCdc_ScpiWrite, #572): a refusal pumps BeginWrite, so each wait
 *   drains up to `usb_drain` while the host reads.
 * ========================================================================== */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_framework.h"
#include "StreamingBufferPool.h"
#include "ScpiBoundedWrite.h"

/* ---- FreeRTOS / libscpi / logger surface the spliced code touches ---- */
typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))     /* configTICK_RATE_HZ 1000 */
static TickType_t g_tick;
static TickType_t xTaskGetTickCount(void) { return g_tick; }

static int g_loge;
#define LOG_E(...) ((void)g_loge++)

typedef enum { SCPI_RES_OK = 1, SCPI_RES_ERR = -1 } scpi_result_t;
typedef struct scpi_t scpi_t;
typedef struct {
    size_t (*write)(scpi_t *context, const char *data, size_t len);
} scpi_interface_t;
/* reply_cut: read by the spliced SCPI_ShortReplyResult (#1689); never set here. */
struct scpi_t { scpi_interface_t *interface; bool reply_cut; };
typedef scpi_result_t (*scpi_command_callback_t)(scpi_t *);
typedef struct {
    const char *pattern;
    scpi_command_callback_t callback;
    int32_t tag;
} scpi_command_t;

#include "gen_1689_bufsize.h"   /* the real SCPI_RESPONSE_BUF_SIZE */

static char g_respbuf[SCPI_RESPONSE_BUF_SIZE];
static int g_takes, g_gives;
static void *SCPI_ResponseBuf_Take(void) { g_takes++; return g_respbuf; }
static void SCPI_ResponseBuf_Give(void) { g_gives++; }

static scpi_result_t SCPI_NotImplemented(scpi_t *c) { (void)c; return SCPI_RES_OK; }
static scpi_result_t Impl(scpi_t *c) { (void)c; return SCPI_RES_OK; }

/* A table the size and shape of the real one: ~300 entries, ~8 KB of HELP.
 * Filled at start-up (the patterns are generated); terminated by NULL. */
#define N_CMDS 300
static scpi_command_t scpi_commands[N_CMDS + 1];
static char g_names[N_CMDS][64];

static void build_table(void) {
    for (int i = 0; i < N_CMDS; i++) {
        /* lengths 6..40, like SYST:COMM:LAN:... and *IDN? */
        int n = snprintf(g_names[i], sizeof g_names[i], "SYSTem:CMD%03d", i);
        for (int k = 0; k < (i * 7) % 28 && n < 62; k++) g_names[i][n++] = 'x';
        g_names[i][n] = '\0';
        scpi_commands[i].pattern = g_names[i];
        scpi_commands[i].callback = (i % 23 == 5) ? SCPI_NotImplemented : Impl;
    }
    scpi_commands[N_CMDS].pattern = NULL;
    scpi_commands[N_CMDS].callback = SCPI_NotImplemented;
}

/* ---- the transport model ---- */
#include "gen_1689_wifi.h"        /* the real WIFI_WBUFFER_SIZE, WIFI_TCP_MAX_IN_FLIGHT */
#define MODEL_FLUSH_THRESHOLD (WIFI_WBUFFER_SIZE * 3 / 10)  /* Makefile-pinned */
enum { WIFI, USB };
static int g_mode;
static size_t g_ring, g_queued, g_inflight, g_usb_drain;
static bool g_reading;
static char g_out[32768];
static size_t g_outlen, g_maxwrite;
static int g_writes, g_rejects, g_exec_transmits;

static void wifi_transmit(void) {                    /* TransmitBufferedData */
    if (g_inflight >= WIFI_TCP_MAX_IN_FLIGHT || g_queued == 0) return;
    g_queued -= (g_queued < WIFI_WBUFFER_SIZE) ? g_queued : WIFI_WBUFFER_SIZE;
    g_inflight++;
}

static size_t ring_write(const char *data, size_t len) {   /* all-or-nothing */
    if (g_ring - g_queued < len) { g_rejects++; return 0; }
    g_queued += len;
    memcpy(g_out + g_outlen, data, len);
    g_outlen += len;
    if (g_mode == WIFI && g_queued > MODEL_FLUSH_THRESHOLD)
        wifi_transmit();                             /* WriteBufferChecked's flush */
    return len;
}

/* What the REAL ExecWrite calls. */
static uint32_t gExecGeneration;
static size_t wifi_tcp_server_WriteBufferFor(uint32_t generation, const char *data, size_t len) {
    (void)generation;
    return ring_write(data, len);
}
__attribute__((unused))   /* so a mutant ExecWrite without the call still builds */
static bool wifi_tcp_server_TransmitBufferedData(void) {
    g_exec_transmits++;
    wifi_transmit();
    return true;
}
#include "gen_1689_execwrite.h"   /* the real ExecWrite */

static void wait_5ms(void) {                         /* the retry's vTaskDelay */
    g_tick += 5;
    if (!g_reading) return;
    if (g_mode == USB) {
        g_queued -= (g_queued < g_usb_drain) ? g_queued : g_usb_drain;
    } else if (g_inflight > 0) {                     /* SendCompleted */
        g_inflight--;
        wifi_transmit();
    }
}

/* SCPI_WriteWithRetry's loop (SCPIInterface.c) over each transport's writer. */
static size_t model_write(scpi_t *context, const char *data, size_t len) {
    (void)context;
    g_writes++;
    if (len > g_maxwrite) g_maxwrite = len;
    size_t written = 0;
    int retries = 200;
    while (written < len && retries > 0) {
        written += (g_mode == WIFI) ? ExecWrite(data + written, len - written)
                                    : ring_write(data + written, len - written);
        if (written >= len) break;
        wait_5ms();
        retries--;
    }
    return written;
}

static scpi_interface_t g_iface = { model_write };
static scpi_t g_ctx = { &g_iface, false };

/* #1689 (PR #1715 r5): the spliced SCPI_ShortReplyResult reports a cut
 * reply's abandoned remainder here; the cut accounting itself is test_1003's. */
static void SCPI_ReplyCutLoss(scpi_t *context) { (void)context; }

#include "gen_1689_help.h"   /* the real defines, asserts and three functions */

/* What HELP sends when nothing is refused, from the same table and format. */
static char g_expect[32768];
static size_t g_expectlen;

static void build_expected(void) {
    g_expectlen = 0;
    g_expectlen += (size_t)sprintf(g_expect, "\r\nImplemented:\r\n");
    for (int i = 0; i < N_CMDS; i++)
        if (scpi_commands[i].callback != SCPI_NotImplemented)
            g_expectlen += (size_t)sprintf(g_expect + g_expectlen, "  %s\r\n",
                                           scpi_commands[i].pattern);
    g_expectlen += (size_t)sprintf(g_expect + g_expectlen, "\r\nNot Implemented:\r\n");
    for (int i = 0; i < N_CMDS; i++)
        if (scpi_commands[i].callback == SCPI_NotImplemented)
            g_expectlen += (size_t)sprintf(g_expect + g_expectlen, "  %s\r\n",
                                           scpi_commands[i].pattern);
}

static scpi_result_t run(int mode, size_t ring, size_t queued, size_t inflight,
                         bool reading, size_t usb_drain) {
    g_mode = mode; g_ring = ring; g_queued = queued; g_inflight = inflight;
    g_reading = reading; g_usb_drain = usb_drain;
    g_outlen = g_maxwrite = 0; g_writes = g_rejects = g_exec_transmits = 0;
    g_tick = 1000; g_loge = 0; g_takes = g_gives = 0;
    return SCPI_Help(&g_ctx);
}

static bool whole(void) {
    return g_outlen == g_expectlen && memcmp(g_out, g_expect, g_expectlen) == 0;
}

TEST(the_table_is_big_enough_to_need_many_chunks) {
    ASSERT_TRUE(g_expectlen > 4u * SCPI_HELP_CHUNK_MAX);
}

TEST(no_write_exceeds_the_cap) {
    ASSERT_EQ(run(USB, 65536, 0, 0, true, 0), SCPI_RES_OK);
    ASSERT_TRUE(whole());
    ASSERT_TRUE(g_maxwrite <= SCPI_HELP_CHUNK_MAX);
    ASSERT_TRUE(g_maxwrite <= STREAMING_WIFI_MIN);
    ASSERT_TRUE(g_writes > 4);
}

TEST(the_first_chunk_is_big_enough_to_meet_the_residue) {
    /* otherwise the residue sweep below would pass for any cap */
    ASSERT_EQ(run(USB, 65536, 0, 0, true, 0), SCPI_RES_OK);
    ASSERT_TRUE(g_maxwrite + MODEL_FLUSH_THRESHOLD > STREAMING_WIFI_MIN);
}

TEST(exec_write_starts_a_send_on_a_refusal_and_only_then) {
    g_mode = WIFI; g_ring = STREAMING_WIFI_MIN; g_inflight = 0; g_exec_transmits = 0;
    g_queued = 0; g_outlen = 0;
    ASSERT_EQ(ExecWrite("abc", 3), 3u);              /* accepted */
    ASSERT_EQ(g_exec_transmits, 0);
    ASSERT_EQ(ExecWrite("x", 0), 0u);                /* nothing offered */
    ASSERT_EQ(g_exec_transmits, 0);
    g_queued = STREAMING_WIFI_MIN;                   /* full: refused */
    ASSERT_EQ(ExecWrite("abc", 3), 0u);
    ASSERT_EQ(g_exec_transmits, 1);
    ASSERT_EQ(g_inflight, 1u);                       /* and a send started */
}

TEST(the_smallest_wifi_ring_gets_the_whole_reply) {
    /* the measured case-2 ring: empty, nothing in flight */
    ASSERT_EQ(run(WIFI, STREAMING_WIFI_MIN, 0, 0, true, 0), SCPI_RES_OK);
    ASSERT_TRUE(whole());
    ASSERT_EQ(g_loge, 0);
    ASSERT_EQ(g_takes, 1);
    ASSERT_EQ(g_gives, 1);
}

TEST(an_unsent_residue_up_to_the_flush_threshold_still_gets_the_whole_reply) {
    /* fw#1711 audit r1: earlier output in the same segment, too small to start
     * a send, nothing in flight: no completion will ever make room, so only
     * ExecWrite's drain-on-refusal does */
    for (size_t r = 0; r <= MODEL_FLUSH_THRESHOLD; r++) {
        ASSERT_EQ(run(WIFI, STREAMING_WIFI_MIN, r, 0, true, 0), SCPI_RES_OK);
        ASSERT_TRUE(whole());
    }
}

TEST(a_stranded_ring_after_a_failed_send_still_gets_the_whole_reply) {
    /* #1689 (a): a send that failed leaves its bytes queued with nothing in
     * flight -- far more than the threshold, so the next accepted write would
     * have flushed it, but the next write is refused */
    ASSERT_EQ(run(WIFI, STREAMING_WIFI_MIN, STREAMING_WIFI_MIN - 100, 0, true, 0), SCPI_RES_OK);
    ASSERT_TRUE(whole());
    ASSERT_TRUE(g_exec_transmits > 0);
}

TEST(a_full_ring_with_sends_in_flight_still_gets_the_whole_reply) {
    /* 100 B free, every send slot taken: the completions make room */
    ASSERT_EQ(run(WIFI, STREAMING_WIFI_MIN, STREAMING_WIFI_MIN - 100,
                  WIFI_TCP_MAX_IN_FLIGHT, true, 0), SCPI_RES_OK);
    ASSERT_TRUE(whole());
    ASSERT_TRUE(g_rejects > 0);
}

TEST(the_smallest_usb_ring_gets_the_whole_reply) {
    ASSERT_EQ(run(USB, STREAMING_USB_MIN, STREAMING_USB_MIN - 64, 0, true, 512), SCPI_RES_OK);
    ASSERT_TRUE(whole());
}

TEST(a_host_that_stopped_reading_still_gets_a_bounded_cut_and_an_error) {
    /* #1004 unchanged: sends go out but never complete, so the ring fills.
     * This drives ScpiHelpWrite over a RAW write, as #1004 does. In production
     * every write goes through SCPI_TransportWrite, which now reports the cut
     * itself (-400, once per message, test_1003) and returns the full length,
     * so this branch's own error stays quiet there. */
    ASSERT_EQ(run(WIFI, STREAMING_WIFI_MIN, 0, 0, false, 0), SCPI_RES_ERR);
    ASSERT_TRUE(g_outlen < g_expectlen);
    ASSERT_TRUE(g_loge >= 1);
    ASSERT_EQ(g_gives, 1);
}

int main(void) {
    build_table();
    build_expected();
    RUN(the_table_is_big_enough_to_need_many_chunks);
    RUN(no_write_exceeds_the_cap);
    RUN(the_first_chunk_is_big_enough_to_meet_the_residue);
    RUN(exec_write_starts_a_send_on_a_refusal_and_only_then);
    RUN(the_smallest_wifi_ring_gets_the_whole_reply);
    RUN(an_unsent_residue_up_to_the_flush_threshold_still_gets_the_whole_reply);
    RUN(a_stranded_ring_after_a_failed_send_still_gets_the_whole_reply);
    RUN(a_full_ring_with_sends_in_flight_still_gets_the_whole_reply);
    RUN(the_smallest_usb_ring_gets_the_whole_reply);
    RUN(a_host_that_stopped_reading_still_gets_a_bounded_cut_and_an_error);
    return TEST_SUMMARY();
}
