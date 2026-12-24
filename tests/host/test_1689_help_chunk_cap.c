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
 * _Static_asserts tying it under both ring floors.
 *
 * HOW
 *
 * The REAL ScpiHelpWrite, scpi_help_append and SCPI_Help, and the REAL
 * SCPI_HELP_* defines and asserts, are spliced out of SCPIInterface.c by the
 * Makefile (gen_1689_help.h). The ring floors come from the REAL
 * StreamingBufferPool.h, and the decision arithmetic from the REAL
 * ScpiBoundedWrite.h. Only the transport is modelled: an all-or-nothing ring
 * of `ring` bytes holding `queued`, written through SCPI_WriteWithRetry's
 * 200 x 5 ms loop, where each 5 ms wait drains `drain` bytes. That drain is
 * the WINC driver task's send-completion callback (wifi_manager.c ->
 * wifi_tcp_server_SendCompleted -> TransmitBufferedData), which runs in its
 * own task while the WifiTask sits in vTaskDelay.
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
struct scpi_t { scpi_interface_t *interface; };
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
static size_t g_ring, g_queued, g_drain;
static char g_out[32768];
static size_t g_outlen, g_maxwrite;
static int g_writes, g_rejects;

static size_t ring_write(const char *data, size_t len) {   /* all-or-nothing */
    if (g_ring - g_queued < len) { g_rejects++; return 0; }
    g_queued += len;
    memcpy(g_out + g_outlen, data, len);
    g_outlen += len;
    return len;
}

/* SCPI_WriteWithRetry's loop (SCPIInterface.c), the drain standing in for
 * the callback that runs during each 5 ms vTaskDelay. */
static size_t model_write(scpi_t *context, const char *data, size_t len) {
    (void)context;
    g_writes++;
    if (len > g_maxwrite) g_maxwrite = len;
    size_t written = 0;
    int retries = 200;
    while (written < len && retries > 0) {
        written += ring_write(data + written, len - written);
        if (written >= len) break;
        g_tick += 5;
        g_queued -= (g_queued < g_drain) ? g_queued : g_drain;
        retries--;
    }
    return written;
}

static scpi_interface_t g_iface = { model_write };
static scpi_t g_ctx = { &g_iface };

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

static scpi_result_t run(size_t ring, size_t queued, size_t drain) {
    g_ring = ring; g_queued = queued; g_drain = drain;
    g_outlen = g_maxwrite = 0; g_writes = g_rejects = 0;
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
    ASSERT_EQ(run(65536, 0, 0), SCPI_RES_OK);
    ASSERT_TRUE(whole());
    ASSERT_TRUE(g_maxwrite <= SCPI_HELP_CHUNK_MAX);
    ASSERT_TRUE(g_maxwrite <= STREAMING_WIFI_MIN);
    ASSERT_TRUE(g_writes > 4);
}

TEST(the_smallest_wifi_ring_gets_the_whole_reply) {
    /* each wait drains what one send carries: the measured case-2 ring */
    ASSERT_EQ(run(STREAMING_WIFI_MIN, 0, STREAMING_WIFI_MIN), SCPI_RES_OK);
    ASSERT_TRUE(whole());
    ASSERT_EQ(g_loge, 0);
    ASSERT_EQ(g_takes, 1);
    ASSERT_EQ(g_gives, 1);
}

TEST(a_partly_full_ring_still_gets_the_whole_reply) {
    /* 100 B free at the start, and a slow drain: the retry covers it */
    ASSERT_EQ(run(STREAMING_WIFI_MIN, STREAMING_WIFI_MIN - 100, 128), SCPI_RES_OK);
    ASSERT_TRUE(whole());
    ASSERT_TRUE(g_rejects > 0);
}

TEST(the_smallest_usb_ring_gets_the_whole_reply) {
    ASSERT_EQ(run(STREAMING_USB_MIN, STREAMING_USB_MIN - 64, 512), SCPI_RES_OK);
    ASSERT_TRUE(whole());
}

TEST(a_host_that_stopped_reading_still_gets_a_bounded_cut_and_an_error) {
    /* #1004 unchanged: no drain, so the second chunk cannot fit */
    ASSERT_EQ(run(STREAMING_WIFI_MIN, 0, 0), SCPI_RES_ERR);
    ASSERT_TRUE(g_outlen < g_expectlen);
    ASSERT_TRUE(g_loge >= 1);
    ASSERT_EQ(g_gives, 1);
}

int main(void) {
    build_table();
    build_expected();
    RUN(the_table_is_big_enough_to_need_many_chunks);
    RUN(no_write_exceeds_the_cap);
    RUN(the_smallest_wifi_ring_gets_the_whole_reply);
    RUN(a_partly_full_ring_still_gets_the_whole_reply);
    RUN(the_smallest_usb_ring_gets_the_whole_reply);
    RUN(a_host_that_stopped_reading_still_gets_a_bounded_cut_and_an_error);
    return TEST_SUMMARY();
}
