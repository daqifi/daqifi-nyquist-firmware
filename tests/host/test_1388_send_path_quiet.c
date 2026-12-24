/* ==========================================================================
 * test_1388_send_path_quiet.c -- issue #1388
 *
 * WHAT IS BEING PROVED
 *
 * SYST:STR:STATS? now publishes WifiTcpInFlight, and a client judges the WiFi
 * send path drained ("quiet") from ONE reply:
 *
 *     WifiTcpInFlight == 0  &&  WifiCirbufProduced == WifiCirbufConsumed
 *
 * That is only sound if no snapshot can read quiet while a byte is still
 * somewhere in the path, and if a quiet snapshot's Sent - Confirmed is final.
 * Two windows broke that before the fix:
 *
 *   1. the write-buffer swap parks queued bytes in a staging buffer that
 *      neither the ring counters nor tcpInFlight count (BeginWriteBufferSwap
 *      -> SetWriteBuffer). STATS? did not take the lock the swap holds;
 *   2. the send completion decremented tcpInFlight in one critical section and
 *      added to Confirmed in a second, with the re-arm between them, so a
 *      snapshot there saw the send neither in flight nor confirmed.
 *
 * WHAT THIS RUNS
 *
 * The REAL send-path functions of wifi_tcp_server.c (the flush, the ring
 * callback, the producers, the swap, the close, the completion and the
 * snapshot) and the REAL client/server structs from wifi_tcp_server.h, spliced
 * verbatim by the Makefile, with the REAL CircularBuffer.c. Fakes stand in for
 * FreeRTOS (critical-section depth, one mutex with an owner, ticks) and for
 * the WINC (send() queues a completion, shutdown() drops the session's
 * completions the way the driver's session-ID filter does, V socket.c).
 *
 * THE OBSERVER is the STATS? task. At every point where the code under test
 * can be preempted -- each critical-section exit, before each mutex take,
 * after each give, inside send(), in each vTaskDelay, and between the swap's
 * two halves where PrepareStreamingBuffers swaps USB -- it calls the REAL
 * wifi_tcp_server_GetStats. If the snapshot would have to wait for the mutex,
 * it is abandoned there (longjmp out of the take), which is what blocking
 * means: it runs later, at the next point. Each completed snapshot is checked:
 *
 *   - quiet  =>  no byte is in the send path (ring, staging, or the WINC);
 *   - quiet  =>  Sent == Confirmed, in scenarios with no real loss.
 *
 * "In the send path" is tracked by the fakes, independently of the firmware's
 * counters: bytes WriteBuffer accepted, minus bytes the WINC completed, minus
 * bytes a teardown discarded.
 *
 * ALSO HERE, because the harness is the same: a command reply longer than the
 * ring (HELP writes about 2 KB, and the ring is 1400 bytes after a USB or SD
 * stream) goes out whole, through the REAL ExecWrite and SCPI_WriteWithRetry.
 *
 * Mutants that restore each old shape go RED: pin1388_mutate.sh.
 * ========================================================================== */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <setjmp.h>
#include "test_framework.h"
#include "CircularBuffer.h"

/* ---- types and constants the spliced code names ---- */
typedef int8_t SOCKET;
typedef uint32_t TickType_t;
typedef int TaskHandle_t;
typedef struct { int unused; } microrl_t;
typedef struct { int unused; } scpi_t;
struct fake_mutex { TaskHandle_t holder; };
typedef struct fake_mutex* SemaphoreHandle_t;

#define portMAX_DELAY ((TickType_t)0xFFFFFFFFu)
#define pdTRUE 1
#define pdFALSE 0
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define UNUSED(x) ((void)(x))
#define SOCK_ERR_NO_ERROR      0
#define SOCK_ERR_CONN_ABORTED  (-12)
#define SOCK_ERR_BUFFER_FULL   (-14)
/* Consume the arguments so the real code's log-only locals stay "used". */
static void log_sink(const char* fmt, ...) { (void)fmt; }
#define LOG_D(...) log_sink(__VA_ARGS__)
#define LOG_I(...) log_sink(__VA_ARGS__)
#define LOG_E(...) log_sink(__VA_ARGS__)

/* SOCKET_BUFFER_MAX_LENGTH and the WIFI_* sizes, read from the real headers. */
#include "gen_1388_defs.h"
#include "gen_1388_types.h"

/* ---- the "tasks" ---- */
enum { T_NONE = 0, T_SUBJ = 1, T_WINC = 2, T_OBS = 3 };
static TaskHandle_t gCur = T_SUBJ;

static int gCrit;              /* critical-section depth */
static int gViolations;        /* model violations (deadlock shapes) */
static void preempt(const char* where);

#define taskENTER_CRITICAL() ((void)(gCrit++))
#define taskEXIT_CRITICAL() do { if (--gCrit == 0) preempt("crit-exit"); } while (0)

static jmp_buf gObsJmp;
static int xSemaphoreTake(SemaphoreHandle_t m, TickType_t wait) {
    if (gCrit != 0) { printf("    MODEL: mutex take inside a critical section\n"); gViolations++; }
    preempt("pre-take");
    if (m->holder == gCur) {
        printf("    MODEL: task %d re-takes a non-recursive mutex (deadlock)\n", gCur);
        gViolations++;
        return pdFALSE;
    }
    if (m->holder != T_NONE) {
        if (gCur == T_OBS) longjmp(gObsJmp, 1);   /* STATS? would wait here */
        if (wait == 0) return pdFALSE;
        printf("    MODEL: task %d would block on a mutex task %d holds\n", gCur, m->holder);
        gViolations++;
        return pdFALSE;
    }
    m->holder = gCur;
    return pdTRUE;
}
static int xSemaphoreGive(SemaphoreHandle_t m) {
    m->holder = T_NONE;
    preempt("give");
    return pdTRUE;
}
static TaskHandle_t xSemaphoreGetMutexHolder(SemaphoreHandle_t m) { return m->holder; }
static TaskHandle_t xTaskGetCurrentTaskHandle(void) { return gCur; }
static TickType_t gTick;
static TickType_t xTaskGetTickCount(void) { return ++gTick; }

/* ---- the WINC ---- */
#define WQ_MAX 64
static uint16_t gWq[WQ_MAX];
static int gWqHead, gWqCount;
static bool gSendBusy;          /* send() answers SOCK_ERR_BUFFER_FULL */
static uint64_t gAccepted;      /* bytes WriteBuffer accepted */
static uint64_t gWincDone;      /* bytes of sends the WINC completed */
static uint64_t gDiscarded;     /* bytes a teardown threw away */
static uint8_t gWire[8600];     /* what send() took, in order */
static size_t gWireLen;

/* #1492: the flush sends through the session-checked call; this model has one
 * connection at a time, so the session always matches. */
static int16_t socketDaqifiSendOnSession(SOCKET s, void* buf, uint16_t len, uint16_t flags,
                                         uint16_t expected) {
    (void)s; (void)flags; (void)expected;
    preempt("in-send");
    if (gSendBusy) return SOCK_ERR_BUFFER_FULL;
    if (gWqCount == WQ_MAX) { printf("    MODEL: WINC queue overflow\n"); gViolations++; return SOCK_ERR_BUFFER_FULL; }
    gWq[(gWqHead + gWqCount) % WQ_MAX] = len;
    gWqCount++;
    if (gWireLen + len <= sizeof gWire) memcpy(gWire + gWireLen, buf, len);
    gWireLen += len;
    return SOCK_ERR_NO_ERROR;
}

/* The driver forgets the socket and, through the session ID, every completion
 * still owed for it (V socket.c: shutdown memsets the entry; the SEND reply is
 * forwarded only on a matching u16SessionID). Those bytes left the accounting
 * the moment the session died. */
static int8_t shutdown(SOCKET s) {
    (void)s;
    while (gWqCount > 0) {
        gDiscarded += gWq[gWqHead];
        gWqHead = (gWqHead + 1) % WQ_MAX;
        gWqCount--;
    }
    return 0;
}

static wifi_tcp_server_context_t gCtx;
wifi_tcp_server_context_t* gpServerData = &gCtx;
static struct fake_mutex gMutex;

/* The real file's file-scope swap state (wifi_tcp_server.c, #1223). */
static uint32_t gSwapStagedLen = 0;
static uint32_t gSwapDroppedBytes = 0;
static uint32_t gSwapConnGeneration = 0;
static uint32_t gExecGeneration = 1;   /* the fixture's connection is executing */

bool wifi_tcp_server_TransmitBufferedData(void);
void wifi_tcp_server_BeginWriteBufferSwap(void);
void wifi_tcp_server_SetWriteBuffer(uint8_t* buf, uint32_t size);
size_t wifi_tcp_server_WriteBuffer(const char* data, size_t len);
size_t wifi_tcp_server_WriteBufferFor(uint32_t generation, const char* data, size_t len);
size_t wifi_tcp_server_GetWriteBuffFreeSize(void);
void wifi_tcp_server_CloseClientSocket(void);
void wifi_tcp_server_SendCompleted(int16_t sentBytes);
void wifi_tcp_server_GetStats(wifi_tcp_server_stats_t* out);

/* Each WINC completion: delivered on the driver task, as the socket callback
 * does for the client's own socket. It reports the send's length less
 * `shortBy` as s16SentBytes. */
static bool winc_complete(int16_t shortBy) {
    if (gWqCount == 0) return false;
    uint16_t len = gWq[gWqHead];
    gWqHead = (gWqHead + 1) % WQ_MAX;
    gWqCount--;
    gWincDone += len;   /* the WINC is finished with this send either way */
    TaskHandle_t was = gCur;
    gCur = T_WINC;
    wifi_tcp_server_SendCompleted((int16_t)(len - shortBy));
    gCur = was;
    return true;
}

/* The scheduler runs the WINC driver while a task sleeps. */
static void vTaskDelay(TickType_t t) {
    (void)t;
    preempt("delay");
    (void)winc_complete(0);
}

/* #1428: GetStats reads the WINC driver's session-discard count (defined in
 * the vendored socket.c, which this test does not compile). */
volatile uint32_t gu32DaqifiRecvSessionDiscards;

#include "gen_1388_funcs.h"
typedef size_t (*ScpiTransportWriteFn)(const char* data, size_t len);
#include "gen_1388_retry.h"     /* the REAL SCPI_WriteWithRetry */

/* ---- the observer (the STATS? task) ---- */
static bool gObserverOn;
static bool gCheckLoss;         /* scenario has no real loss */
static int gObsRuns, gObsQuiet, gObsBlocked, gObsBlockedMidSwap, gObsBad;
static const char* gWhereNow;

static void observe(const wifi_tcp_server_stats_t* ws, const char* where) {
    bool quiet = (ws->inFlight == 0) && (ws->cirbufProduced == ws->cirbufConsumed);
    uint64_t inPath = gAccepted - gWincDone - gDiscarded;
    if (!quiet) return;
    gObsQuiet++;
    if (inPath != 0) {
        if (gObsBad++ < 5)
            printf("    QUIET with %llu byte(s) still in the send path (at %s)\n",
                   (unsigned long long)inPath, where);
    }
    if (gCheckLoss && ws->bytesSent != ws->bytesConfirmed) {
        if (gObsBad++ < 5)
            printf("    QUIET with Sent %llu != Confirmed %llu and no loss (at %s)\n",
                   (unsigned long long)ws->bytesSent,
                   (unsigned long long)ws->bytesConfirmed, where);
    }
}

static void preempt(const char* where) {
    if (!gObserverOn || gCur == T_OBS || gCrit != 0) return;
    TaskHandle_t was = gCur;
    gCur = T_OBS;
    gWhereNow = where;
    wifi_tcp_server_stats_t ws;
    if (setjmp(gObsJmp) == 0) {
        wifi_tcp_server_GetStats(&ws);
        gObsRuns++;
        observe(&ws, where);
    } else {
        gObsBlocked++;
        if (strcmp(gWhereNow, "mid-swap") == 0) gObsBlockedMidSwap++;
    }
    gCur = was;
}

/* ---- fixture ---- */
static uint8_t gRingA[4096], gRingB[6000];

static void fixture(bool checkLoss) {
    memset(&gCtx, 0, sizeof gCtx);
    memset(&gMutex, 0, sizeof gMutex);
    gCtx.serverSocket = 1;
    gCtx.client.clientSocket = 2;
    gCtx.client.connGeneration = 1;
    gCtx.client.wMutex = &gMutex;
    CircularBuf_InitExternal(&gCtx.client.wCirbuf, CircularBufferToTcpWrite, gRingA, sizeof gRingA);
    gSwapStagedLen = gSwapDroppedBytes = gSwapConnGeneration = 0;
    gWqHead = gWqCount = 0;
    gWireLen = 0;
    gSendBusy = false;
    gAccepted = gWincDone = gDiscarded = 0;
    gCur = T_SUBJ;
    gCrit = 0;
    gViolations = 0;
    gObsRuns = gObsQuiet = gObsBlocked = gObsBlockedMidSwap = gObsBad = 0;
    gCheckLoss = checkLoss;
    gObserverOn = true;
}

static void write_bytes(size_t n) {
    static char payload[1400];
    gAccepted += wifi_tcp_server_WriteBuffer(payload, n);
}

/* PrepareStreamingBuffers' order: stage the WiFi ring, swap USB, re-queue. */
static void swap_to(uint8_t* buf, uint32_t size) {
    wifi_tcp_server_BeginWriteBufferSwap();
    preempt("mid-swap");                 /* UsbCdc_SetWriteBuffer runs here */
    wifi_tcp_server_SetWriteBuffer(buf, size);
}

static void drain_all(void) {
    for (int guard = 0; guard < 10000; guard++) {
        if (winc_complete(0)) continue;
        (void)wifi_tcp_server_TransmitBufferedData();
        if (gWqCount == 0 &&
            CircularBuf_NumBytesAvailable(&gCtx.client.wCirbuf) == 0) return;
    }
    printf("    MODEL: drain did not converge\n");
    gViolations++;
}

static wifi_tcp_server_stats_t final_snapshot(void) {
    wifi_tcp_server_stats_t ws;
    TaskHandle_t was = gCur;
    gCur = T_OBS;
    wifi_tcp_server_GetStats(&ws);
    gCur = was;
    return ws;
}

/* ---- scenarios ---- */

/* Window 2: one send in flight, ring empty, its completion arrives. */
TEST(completion_never_reads_drained_before_it_is_confirmed) {
    fixture(true);
    write_bytes(1000);                   /* > 30% of 1400: flushed at once */
    ASSERT_EQ(gWqCount, 1);
    ASSERT_TRUE(winc_complete(0));
    drain_all();
    wifi_tcp_server_stats_t ws = final_snapshot();
    ASSERT_EQ(ws.inFlight, 0);
    ASSERT_EQ(ws.bytesSent, 1000);
    ASSERT_EQ(ws.bytesConfirmed, 1000);
    ASSERT_TRUE(gObsQuiet > 0);          /* the check ran on quiet readings */
    ASSERT_EQ(gObsBad, 0);
    ASSERT_EQ(gViolations, 0);
}

/* Window 1: bytes queued below the flush threshold, nothing in flight, swap. */
TEST(swap_never_reads_drained_while_bytes_are_staged) {
    fixture(true);
    write_bytes(300);                    /* stays queued: under the 420 B flush mark */
    ASSERT_EQ(gWqCount, 0);
    swap_to(gRingB, sizeof gRingB);
    ASSERT_TRUE(gObsBlockedMidSwap > 0); /* the observer DID try inside the swap */
    ASSERT_EQ(CircularBuf_NumBytesAvailable(&gCtx.client.wCirbuf), 300);  /* re-queued */
    drain_all();
    wifi_tcp_server_stats_t ws = final_snapshot();
    ASSERT_EQ(ws.bytesSent, 300);
    ASSERT_EQ(ws.bytesConfirmed, 300);
    ASSERT_EQ(gObsBad, 0);
    ASSERT_EQ(gViolations, 0);
}

/* Window 1 with a send in flight when the swap starts: the swap's drain wait
 * completes it, and the WINC refuses the re-armed send, so bytes stay queued. */
TEST(swap_after_an_in_flight_send_never_reads_drained_early) {
    fixture(true);
    write_bytes(1000);
    ASSERT_EQ(gWqCount, 1);
    gSendBusy = true;
    write_bytes(300);
    swap_to(gRingB, sizeof gRingB);
    ASSERT_TRUE(gObsBlockedMidSwap > 0);
    ASSERT_EQ(gWqCount, 0);              /* the swap's wait delivered the completion */
    gSendBusy = false;
    drain_all();
    wifi_tcp_server_stats_t ws = final_snapshot();
    ASSERT_EQ(ws.bytesSent, 1300);
    ASSERT_EQ(ws.bytesConfirmed, 1300);
    ASSERT_EQ(gObsBad, 0);
    ASSERT_EQ(gViolations, 0);
}

/* Mixed load: writes of varying size, completions at varying times, the WINC
 * sometimes full, and two swaps. Deterministic. */
TEST(mixed_load_with_swaps_never_reads_drained_early) {
    fixture(true);
    uint32_t r = 12345u;
    for (int step = 0; step < 4000; step++) {
        r = r * 1103515245u + 12345u;
        uint32_t op = (r >> 16) % 10u;
        if (op < 4) {
            write_bytes(1u + ((r >> 4) % 700u));
        } else if (op < 7) {
            (void)winc_complete(0);
        } else if (op < 9) {
            gSendBusy = (((r >> 8) & 7u) == 0u);
            (void)wifi_tcp_server_TransmitBufferedData();
        } else if (step == 1500 || step == 3000 || ((r >> 3) % 97u) == 0u) {
            /* only swap when the queue fits the 1400 B stage, so no byte is
             * dropped by design (#1223 logs those) */
            if (CircularBuf_NumBytesAvailable(&gCtx.client.wCirbuf) < WIFI_WBUFFER_SIZE) {
                uint8_t* to = (gCtx.client.wCirbuf.buf_ptr == gRingA) ? gRingB : gRingA;
                uint32_t sz = (to == gRingA) ? sizeof gRingA : sizeof gRingB;
                swap_to(to, sz);
            }
        }
    }
    gSendBusy = false;
    drain_all();
    wifi_tcp_server_stats_t ws = final_snapshot();
    ASSERT_EQ(ws.inFlight, 0);
    ASSERT_EQ(ws.cirbufProduced, ws.cirbufConsumed);
    ASSERT_EQ(ws.bytesSent, gAccepted);
    ASSERT_EQ(ws.bytesConfirmed, gAccepted);
    ASSERT_TRUE(gObsRuns > 1000);
    ASSERT_TRUE(gObsQuiet > 10);
    ASSERT_TRUE(gObsBlockedMidSwap > 0);
    ASSERT_EQ(gObsBad, 0);
    ASSERT_EQ(gViolations, 0);
}

/* A real loss still reads as one: the WINC confirms 100 B short. */
TEST(a_short_send_reads_drained_with_the_shortfall_unconfirmed) {
    fixture(false);
    write_bytes(1000);
    ASSERT_TRUE(winc_complete(100));
    drain_all();
    wifi_tcp_server_stats_t ws = final_snapshot();
    ASSERT_EQ(ws.inFlight, 0);
    ASSERT_EQ(ws.bytesSent - ws.bytesConfirmed, 100);
    ASSERT_EQ(gObsBad, 0);
    ASSERT_EQ(gViolations, 0);
}

/* The residual: a teardown with a send outstanding. The field reads 0 and the
 * stranded send stays in Sent - Confirmed, because the WINC never answers it
 * (session-ID filter). It is reported as unconfirmed, not hidden. */
TEST(a_teardown_strands_its_outstanding_send_as_unconfirmed) {
    fixture(false);
    write_bytes(1000);
    ASSERT_EQ(gWqCount, 1);
    wifi_tcp_server_CloseClientSocket();
    ASSERT_EQ(gWqCount, 0);              /* the driver dropped its completion */
    wifi_tcp_server_stats_t ws = final_snapshot();
    ASSERT_EQ(ws.inFlight, 0);
    ASSERT_EQ(ws.cirbufProduced, ws.cirbufConsumed);
    ASSERT_EQ(ws.bytesSent - ws.bytesConfirmed, 1000);
    ASSERT_EQ(gObsBad, 0);
    ASSERT_EQ(gViolations, 0);
}

/* A close that found the lock held defers its reset (#437). The snapshot
 * applies it, as every wMutex holder does, so the dead connection's queued
 * bytes do not read as pending. */
TEST(a_deferred_close_is_applied_by_the_snapshot) {
    fixture(false);
    write_bytes(300);                    /* queued, unsent */
    gMutex.holder = T_SUBJ;              /* a producer is inside wMutex ... */
    gCur = T_WINC;
    wifi_tcp_server_CloseClientSocket(); /* ... so the close defers (take with 0 wait) */
    gCur = T_SUBJ;
    gMutex.holder = T_NONE;
    ASSERT_TRUE(gCtx.client.pendingBufferReset);
    gDiscarded += 300;                   /* the close threw the queued bytes away */
    wifi_tcp_server_stats_t ws = final_snapshot();
    ASSERT_FALSE(gCtx.client.pendingBufferReset);
    ASSERT_EQ(ws.cirbufProduced, ws.cirbufConsumed);
    ASSERT_EQ(ws.inFlight, 0);
    ASSERT_EQ(gObsBad, 0);
    ASSERT_EQ(gViolations, 0);
}

/* ---- a reply longer than the ring ---- */
static uint8_t gRingMin[STREAMING_WIFI_MIN];   /* the ring a USB or SD stream leaves */

static size_t counted_exec_write(const char* data, size_t n) {
    size_t w = ExecWrite(data, n);
    gAccepted += w;
    return w;
}
static size_t write_reply(const char* data, size_t n) {
    return SCPI_WriteWithRetry(counted_exec_write, data, n);
}

/* HELP's five writes, by size, with `before` bytes of an earlier reply still
 * queued: under the flush mark, so only the reply itself can move them. */
static void help_over_the_smallest_ring(size_t before) {
    static const size_t chunk[] = { 2019, 2026, 2018, 1693, 480 };
    static char text[8600];
    fixture(true);
    CircularBuf_InitExternal(&gCtx.client.wCirbuf, CircularBufferToTcpWrite, gRingMin, sizeof gRingMin);
    for (size_t i = 0; i < sizeof text; i++) text[i] = (char)('A' + (i % 53u));
    size_t at = 0;
    if (before > 0) { ASSERT_EQ(write_reply(text, before), before); at = before; }
    for (size_t i = 0; i < sizeof chunk / sizeof chunk[0]; i++) {
        ASSERT_EQ(write_reply(text + at, chunk[i]), chunk[i]);
        at += chunk[i];
    }
    drain_all();
    ASSERT_EQ(gWireLen, at);
    ASSERT_EQ(memcmp(gWire, text, at), 0);
    ASSERT_EQ(gObsBad, 0);
    ASSERT_EQ(gViolations, 0);
}
TEST(a_reply_longer_than_the_ring_goes_out_whole) { help_over_the_smallest_ring(0); }
TEST(a_long_reply_moves_the_bytes_queued_before_it) { help_over_the_smallest_ring(300); }

/* A reply the ring can hold is still queued whole or not at all. */
TEST(a_reply_that_fits_the_ring_is_never_split) {
    static char text[1400];
    fixture(true);
    CircularBuf_InitExternal(&gCtx.client.wCirbuf, CircularBufferToTcpWrite, gRingMin, sizeof gRingMin);
    gSendBusy = true;
    write_bytes(1000);                   /* stays queued: the WINC is busy */
    ASSERT_EQ(ExecWrite(text, 401), 0);
    ASSERT_EQ(ExecWrite(text, 1400), 0);
    ASSERT_EQ(CircularBuf_NumBytesAvailable(&gCtx.client.wCirbuf), 1000);
    ASSERT_EQ(counted_exec_write(text, 400), 400);
    ASSERT_EQ(ExecWrite(text, 1401), 0); /* full: nothing to offer */
    ASSERT_EQ(gViolations, 0);
}

int main(void) {
    RUN(completion_never_reads_drained_before_it_is_confirmed);
    RUN(swap_never_reads_drained_while_bytes_are_staged);
    RUN(swap_after_an_in_flight_send_never_reads_drained_early);
    RUN(mixed_load_with_swaps_never_reads_drained_early);
    RUN(a_short_send_reads_drained_with_the_shortfall_unconfirmed);
    RUN(a_teardown_strands_its_outstanding_send_as_unconfirmed);
    RUN(a_deferred_close_is_applied_by_the_snapshot);
    RUN(a_reply_longer_than_the_ring_goes_out_whole);
    RUN(a_long_reply_moves_the_bytes_queued_before_it);
    RUN(a_reply_that_fits_the_ring_is_never_split);
    return TEST_SUMMARY();
}
