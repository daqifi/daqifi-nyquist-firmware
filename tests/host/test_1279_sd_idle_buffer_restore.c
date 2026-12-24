/* ==========================================================================
 * test_1279_sd_idle_buffer_restore.c -- issue #1279
 *
 * WHAT WAS WRONG
 *
 * Auto-balance (Streaming_ComputeAutoBuffers, streaming.c) sizes the SD
 * circular and the SD DMA write buffer for the stream being set up. For any
 * stream SD does not consume -- WiFi, or USB without SD logging -- it gives SD
 * the floor: STREAMING_SD_CIRCULAR_MIN (4 KB) and SD_CARD_MANAGER_MIN_WBUFFER_SIZE
 * (512 B). Nothing grew them back when that stream stopped, so
 * SYSTem:STORage:SD:BENCHmark, which drains through both, measured ~4.5x below
 * the card's speed until the next SD stream or a reboot (measured on an NQ1,
 * 2026-11-19, in the issue).
 *
 * THE FIX, and what this file can and cannot see
 *
 * Before SD:BENCHmark and SD:GET arm, SCPI_RestoreIdleSdBuffers()
 * (SCPIInterface.c) re-partitions to the idle layout if SdIdleRestoreDue() says
 * the SD buffers are smaller than idle. SCPIInterface.c and SCPIStorageSD.c are
 * not host-compilable (FreeRTOS, libscpi, Harmony), so this binary runs the two
 * PURE pieces the decision is made of, spliced verbatim by the Makefile:
 *
 *   gen_1279_autobuf.h  Streaming_ComputeAutoBuffers   (streaming.c)
 *   gen_1279_due.h      SdIdleRestoreDue               (SCPIInterface.c)
 *
 * and asserts that the real predicate fires on exactly the partitions the real
 * sizing produces after a non-SD stream, and on nothing else. That two-function
 * chain is the part a model would get wrong. The CALL SITES -- that BENCHmark
 * and GET actually ask, before they arm, and that BENCHmark refuses on failure
 * -- are pinned against the real source by check_1279_sd_idle_restore.py,
 * which the same Makefile target runs.
 *
 * On origin/main before the fix there is no SdIdleRestoreDue to splice, so the
 * Makefile recipe fails the build with a message saying so, and the call-site
 * check fails on the missing call. Both are run in the PR description.
 *
 * The one thing below that IS a copy: PrepareStreamingBuffers' four-line
 * sector/alignment/floor treatment of the SD DMA size between the sizing and
 * the install (prepare_sd_dma below). It is mid-function, so it cannot be
 * spliced; it only rounds and floors, and the floor is the constant this test
 * reads from the real header.
 * ========================================================================== */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "test_framework.h"

/* Real, host-includable headers (std includes only). */
#include "StreamingBufferPool.h"   /* STREAMING_*_MIN / defaults, ENCODER_* */
#include "CoherentPool.h"          /* COHERENT_POOL_DEFAULT_SIZE / _ALIGNMENT */

/* Real #defines out of sd_card_manager.h, UsbCdc.h and streaming.h, which are
 * not host-includable; extracted by the Makefile. */
#include "gen_1279_defs.h"

/* ---- Minimal stand-ins for the types Streaming_ComputeAutoBuffers reads ---- */
typedef enum {
    StreamingInterface_USB = 0,
    StreamingInterface_WiFi = 1,
    StreamingInterface_SD = 2,
    StreamingInterface_UsbAndSd = 3,
} StreamingInterface;

typedef struct { StreamingInterface ActiveInterface; } StreamingRuntimeConfig;
typedef struct { bool enable; char file[41]; } sd_card_manager_settings_t;

enum { BOARDRUNTIME_STREAMING_CONFIGURATION, BOARDRUNTIME_SD_CARD_SETTINGS };

static StreamingRuntimeConfig g_sc;
static sd_card_manager_settings_t g_sd;

static void* BoardRunTimeConfig_Get(int which) {
    return (which == BOARDRUNTIME_STREAMING_CONFIGURATION) ? (void*)&g_sc
                                                            : (void*)&g_sd;
}

uint32_t CoherentPool_TotalSize(void) { return COHERENT_POOL_DEFAULT_SIZE; }

/* #1631: the two runtime inputs the SD-only ring sizing reads. The pool size
 * is the REAL STATIC_POOL_SIZE (extracted from StreamingBufferPool.c); the
 * queue depth is settable, defaulting to the real boot depth. */
static uint32_t g_queueCap = DEFAULT_AIN_SAMPLE_COUNT;
uint32_t StreamingBufferPool_TotalSize(void) { return STATIC_POOL_SIZE; }
uint32_t AInSampleList_QueueCapacity(void) { return g_queueCap; }
/* AInSample.h is not host-includable. Only the sampleElemSize == 0 fallback
 * reaches this; the tests below pass the element size explicitly. */
#define MAX_AIN_PUBLIC_CHANNELS 16
static size_t AInSampleList_ElementSize(uint8_t ch) { return 8u + 4u * ch; }

/* ---- The REAL functions under test, spliced verbatim ---- */
#include "gen_1631_ring.h"
#include "gen_1279_autobuf.h"
#include "gen_1279_due.h"

/* ---- The partition a stream on `iface` leaves behind (auto mode) ---- */
typedef struct { uint32_t sdCirc; uint32_t sdDma; } SdLayout;

/* COPY of PrepareStreamingBuffers' SD-DMA treatment (see header comment). */
static uint32_t prepare_sd_dma(uint32_t sdDmaSize) {
    sdDmaSize &= ~(511U);
    if (sdDmaSize < 512) sdDmaSize = 512;
    sdDmaSize &= ~(COHERENT_POOL_ALIGNMENT - 1);
    if (sdDmaSize < SD_CARD_MANAGER_MIN_WBUFFER_SIZE)
        sdDmaSize = SD_CARD_MANAGER_MIN_WBUFFER_SIZE;
    return sdDmaSize;
}

static SdLayout after_stream(StreamingInterface iface, bool sdEnable,
                             const char *file) {
    uint32_t usb, wifi, sdCirc, sdDma, usbDma, wifiDma, enc;
    g_sc.ActiveInterface = iface;
    g_sd.enable = sdEnable;
    strncpy(g_sd.file, file, sizeof(g_sd.file) - 1);
    g_sd.file[sizeof(g_sd.file) - 1] = '\0';
    uint32_t poolCount;
    Streaming_ComputeAutoBuffers(&usb, &wifi, &sdCirc, &sdDma, &usbDma,
                                 &wifiDma, &enc, 0u, &poolCount);
    /* StreamingBufferPool_Partition clamps the SD circular to its floor. */
    if (sdCirc < STREAMING_SD_CIRCULAR_MIN) sdCirc = STREAMING_SD_CIRCULAR_MIN;
    SdLayout l = { sdCirc, prepare_sd_dma(sdDma) };
    return l;
}

/* The boot layout: app_freertos.c's StreamingBufferPool_Init SD argument and
 * sd_card_manager_Init's 64 KB write buffer. Also what the fixed (idle) branch
 * of PrepareStreamingBuffers installs with an all-zero MemoryConfig. */
static const SdLayout kBoot = { SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE,
                                SD_CARD_MANAGER_CONF_WBUFFER_SIZE };

/* ------------------------------------------------------------------------ */

TEST(boot_layout_needs_no_restore) {
    /* Without this an SD op on a fresh boot would re-partition every time. */
    ASSERT_FALSE(SdIdleRestoreDue(kBoot.sdCirc, kBoot.sdDma, 0u));
}

TEST(wifi_stream_leaves_small_sd_buffers_and_restore_is_due) {
    SdLayout l = after_stream(StreamingInterface_WiFi, true, "log.bin");
    /* The issue's measured state (SD:BUFfer? = 4096), from the real sizing. */
    ASSERT_EQ(l.sdCirc, STREAMING_SD_CIRCULAR_MIN);
    ASSERT_EQ(l.sdDma, SD_CARD_MANAGER_MIN_WBUFFER_SIZE);
    ASSERT_TRUE(SdIdleRestoreDue(l.sdCirc, l.sdDma, 0u));
}

TEST(usb_only_stream_leaves_small_sd_buffers_and_restore_is_due) {
    /* USB with SD disabled, and USB with SD enabled but no file: both are
     * "SD is not a consumer" to the real sizing. */
    SdLayout a = after_stream(StreamingInterface_USB, false, "");
    SdLayout b = after_stream(StreamingInterface_USB, true, "");
    ASSERT_EQ(a.sdCirc, STREAMING_SD_CIRCULAR_MIN);
    ASSERT_EQ(b.sdCirc, STREAMING_SD_CIRCULAR_MIN);
    ASSERT_TRUE(SdIdleRestoreDue(a.sdCirc, a.sdDma, 0u));
    ASSERT_TRUE(SdIdleRestoreDue(b.sdCirc, b.sdDma, 0u));
}

TEST(sd_interface_with_sd_disabled_is_due) {
    /* The degenerate no-consumer case the sizing comment names. */
    SdLayout l = after_stream(StreamingInterface_SD, false, "log.bin");
    ASSERT_TRUE(SdIdleRestoreDue(l.sdCirc, l.sdDma, 0u));
}

TEST(sd_logging_streams_need_no_restore) {
    /* SD-only and USB+SD logging leave SD buffers at or above idle, so the
     * download-after-logging path does not pay a re-partition. */
    SdLayout sd  = after_stream(StreamingInterface_SD, true, "log.bin");
    SdLayout usd = after_stream(StreamingInterface_UsbAndSd, true, "log.bin");
    ASSERT_TRUE(sd.sdCirc >= SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
    ASSERT_TRUE(sd.sdDma >= SD_CARD_MANAGER_CONF_WBUFFER_SIZE);
    ASSERT_TRUE(usd.sdDma >= SD_CARD_MANAGER_CONF_WBUFFER_SIZE);
    ASSERT_FALSE(SdIdleRestoreDue(sd.sdCirc, sd.sdDma, 0u));
    ASSERT_FALSE(SdIdleRestoreDue(usd.sdCirc, usd.sdDma, 0u));
}

TEST(restore_converges) {
    /* After the idle re-partition the predicate must be false, or every SD
     * operation would re-partition again. Auto mode and a static config. */
    ASSERT_FALSE(SdIdleRestoreDue(kBoot.sdCirc, kBoot.sdDma, 0u));
    ASSERT_FALSE(SdIdleRestoreDue(8192u, SD_CARD_MANAGER_CONF_WBUFFER_SIZE,
                                  8192u));
}

TEST(static_sd_buffer_config_is_honoured) {
    /* SYSTem:MEMory:SD:BUFfer 4096 is the user's idle size: not "small". */
    ASSERT_FALSE(SdIdleRestoreDue(4096u, SD_CARD_MANAGER_CONF_WBUFFER_SIZE,
                                  4096u));
    /* A static size larger than the live partition IS due (it is applied). */
    ASSERT_TRUE(SdIdleRestoreDue(4096u, SD_CARD_MANAGER_CONF_WBUFFER_SIZE,
                                 8192u));
    /* Static SD circular met, but the DMA buffer an earlier auto WiFi stream
     * left at 512 B still throttles every card write: due. */
    SdLayout l = after_stream(StreamingInterface_WiFi, true, "log.bin");
    ASSERT_TRUE(SdIdleRestoreDue(4096u, l.sdDma, 4096u));
}

TEST(each_buffer_alone_triggers) {
    /* Either collapsed buffer alone throttles the benchmark. */
    ASSERT_TRUE(SdIdleRestoreDue(STREAMING_SD_CIRCULAR_MIN,
                                 SD_CARD_MANAGER_CONF_WBUFFER_SIZE, 0u));
    ASSERT_TRUE(SdIdleRestoreDue(SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE,
                                 SD_CARD_MANAGER_MIN_WBUFFER_SIZE, 0u));
}

/* ---- #1631: the SD-only ring gets the pool memory the queue cannot use ---- */

/* Slot cost = element + the int16_t free-list index, as Partition charges it.
 * Element sizes from the device (#1631): 28 B at 5 channels, 72 B at 16. */
#define ELEM_5CH  28u
#define ELEM_16CH 72u
#define ELEM_16CH_DIO 76u   /* 16 channels + the #1570 digital slot */

typedef struct { uint32_t usb, wifi, sdCirc, sdDma, enc, poolCount; } AutoLayout;

static AutoLayout auto_layout(StreamingInterface iface, size_t elem) {
    uint32_t usbDma, wifiDma;
    AutoLayout l;
    g_sc.ActiveInterface = iface;
    g_sd.enable = true;
    strcpy(g_sd.file, "log.bin");
    Streaming_ComputeAutoBuffers(&l.usb, &l.wifi, &l.sdCirc, &l.sdDma, &usbDma,
                                 &wifiDma, &l.enc, elem, &l.poolCount);
    return l;
}

/* The slots the partition carves from what the rings leave (its own formula:
 * 4-byte-aligned buffer total, then whole slots). */
static uint32_t slots_left(AutoLayout l, size_t elem) {
    uint32_t bufs = (l.usb + l.wifi + l.enc + l.sdCirc + 3u) & ~3u;
    return (STATIC_POOL_SIZE - bufs) / (uint32_t)(elem + sizeof(int16_t));
}

TEST(sd_only_ring_takes_the_idle_pool_at_5_channels) {
    g_queueCap = DEFAULT_AIN_SAMPLE_COUNT;
    AutoLayout l = auto_layout(StreamingInterface_SD, ELEM_5CH);
    /* ~104 KB idle at 5 channels: the ring reaches its ceiling. */
    ASSERT_EQ(l.sdCirc, STREAMING_SD_CIRCULAR_MAX);
    ASSERT_TRUE(slots_left(l, ELEM_5CH) >= DEFAULT_AIN_SAMPLE_COUNT);
}

TEST(sd_only_ring_keeps_every_queue_slot_at_16_channels) {
    g_queueCap = DEFAULT_AIN_SAMPLE_COUNT;
    AutoLayout l = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_TRUE(l.sdCirc > SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
    ASSERT_TRUE(l.sdCirc < STREAMING_SD_CIRCULAR_MAX);
    ASSERT_EQ(l.sdCirc % 512u, 0u);
    ASSERT_TRUE(slots_left(l, ELEM_16CH) >= DEFAULT_AIN_SAMPLE_COUNT);
    /* And it took all but less than one sector of what was idle. */
    AutoLayout bigger = l;
    bigger.sdCirc += 512u;
    ASSERT_TRUE(slots_left(bigger, ELEM_16CH) < DEFAULT_AIN_SAMPLE_COUNT);
}

TEST(sd_only_ring_respects_a_grown_queue) {
    /* If the heap ever let the queue grow, those slots are usable and kept. */
    g_queueCap = 1300u;
    AutoLayout l = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_TRUE(l.sdCirc > SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
    ASSERT_TRUE(slots_left(l, ELEM_16CH) >= 1300u);
    g_queueCap = DEFAULT_AIN_SAMPLE_COUNT;
}

TEST(sd_only_ring_never_below_the_old_fixed_size) {
    /* A queue so deep nothing is idle: the ring stays at the pre-#1631 32 KB. */
    g_queueCap = 10000u;
    AutoLayout l = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_EQ(l.sdCirc, SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
    g_queueCap = DEFAULT_AIN_SAMPLE_COUNT;
    ASSERT_EQ(Streaming_SdOnlyRingSize(1000u, 2000u, 74u, 1100u),
              SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
}

TEST(sd_only_carves_exactly_the_queue) {
    /* Maximizing would carve slots beyond the queue and make every SD-only
     * START try to grow the queue at runtime (#1349's open window). */
    g_queueCap = DEFAULT_AIN_SAMPLE_COUNT;
    AutoLayout a = auto_layout(StreamingInterface_SD, ELEM_5CH);
    AutoLayout b = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_EQ(a.poolCount, DEFAULT_AIN_SAMPLE_COUNT);
    ASSERT_EQ(b.poolCount, DEFAULT_AIN_SAMPLE_COUNT);
    /* ... and the carved count fits what the rings leave. */
    ASSERT_TRUE(slots_left(a, ELEM_5CH) >= a.poolCount);
    ASSERT_TRUE(slots_left(b, ELEM_16CH) >= b.poolCount);
    /* At the floor nothing is idle: keep the old maximize. */
    g_queueCap = 10000u;
    AutoLayout c = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_EQ(c.poolCount, 0u);
    g_queueCap = DEFAULT_AIN_SAMPLE_COUNT;
    /* Other interfaces maximize, as before. */
    ASSERT_EQ(auto_layout(StreamingInterface_UsbAndSd, ELEM_5CH).poolCount, 0u);
    ASSERT_EQ(auto_layout(StreamingInterface_USB, ELEM_5CH).poolCount, 0u);
    ASSERT_EQ(auto_layout(StreamingInterface_WiFi, ELEM_5CH).poolCount, 0u);
}

TEST(unknown_element_size_sizes_for_16_channels) {
    /* SYSTem:MEMory:AUTO passes 0, and the partition then charges the
     * 16-channel slot; the ring must be sized for that, not a smaller one. */
    g_queueCap = DEFAULT_AIN_SAMPLE_COUNT;
    AutoLayout z = auto_layout(StreamingInterface_SD, 0u);
    AutoLayout m = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_EQ(z.sdCirc, m.sdCirc);
    ASSERT_TRUE(slots_left(z, ELEM_16CH) >= DEFAULT_AIN_SAMPLE_COUNT);
}

TEST(usb_plus_sd_keeps_the_fixed_ring) {
    /* USB is primary there; only SD-only changes. */
    AutoLayout l = auto_layout(StreamingInterface_UsbAndSd, ELEM_5CH);
    ASSERT_EQ(l.sdCirc, SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
}

TEST(sd_only_ring_with_the_digital_port_keeps_every_queue_slot) {
    /* #1570 (fw#1665): with the digital port on, each set carries one more
     * 4-byte slot (AInSampleList_StreamElementSize), so 16 channels cost 76 B
     * a set. The ring must shrink to keep all 1100 slots, not take them. */
    g_queueCap = DEFAULT_AIN_SAMPLE_COUNT;
    AutoLayout d = auto_layout(StreamingInterface_SD, ELEM_16CH_DIO);
    AutoLayout m = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_TRUE(d.sdCirc < m.sdCirc);
    ASSERT_TRUE(d.sdCirc > SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
    ASSERT_TRUE(slots_left(d, ELEM_16CH_DIO) >= DEFAULT_AIN_SAMPLE_COUNT);
    AutoLayout bigger = d;
    bigger.sdCirc += 512u;
    ASSERT_TRUE(slots_left(bigger, ELEM_16CH_DIO) < DEFAULT_AIN_SAMPLE_COUNT);
}

/* ---- #1631: the pause each SD-only cap rides out, against the design pause ----
 *
 * Model (#1621 design note, 2026-12-23): during a card write new data lands
 * only in the ring; the session's encoder discards a packet when the ring is
 * full (streaming.c, "SD output skipped") rather than leaving samples queued,
 * so neither the sample queue nor the encoder buffer holds a pause. The data
 * in the SD DMA write buffer is the write that is stalling, so it is not
 * extra room either. What a pause can fill is the ring's free space when it
 * starts, and one extraction frees at most min(ring, SD DMA buffer), whole
 * sectors (sd_card_manager.c's write loop). So:
 *
 *     pause ridden out = min(ring, sdDma rounded down to 512) / byte rate
 *
 * BYTE RATES ARE MEASURED, NOT MODELLED: the tree's caps are Hz curves with no
 * bytes-per-row term, so there is no in-tree model to reuse. Each rate is
 * SdBytesWritten / 120 s at the v3.10.0 SD-only cap, 120 s trials, precision
 * 4, OBD on, real ADC, one board and one 256 GB card (2026-12-24, in
 * fw#1636). SdBytesWritten counts SECTORS x 512, partial sectors rewritten
 * included, so it is at or above the real ring fill rate: the times below err
 * short. Not covered: JSON (no SD-only cap measurement), sessions with the
 * digital port on, NQ2/NQ3, and a later cap change: a raised cap leaves this
 * table stale until it is re-measured. */
typedef struct {
    const char* cell;
    size_t elem;          /* AInSampleList_StreamElementSize(ch, false) */
    uint32_t capHz;       /* the v3.10.0 cap the rate was measured at */
    uint32_t bytesPerSec; /* measured, see above */
} SdCapCell;

static const SdCapCell kSdOnlyCaps[] = {
    { "pb1",   8u + 4u * 1u,  6061u,  78628u },
    { "pb5",   8u + 4u * 5u,  5081u, 114115u },
    { "pb10",  8u + 4u * 10u, 4547u, 153050u },
    { "pb16",  8u + 4u * 16u, 3518u, 167153u },
    { "csv1",  8u + 4u * 1u,  6919u, 141279u },
    { "csv5",  8u + 4u * 5u,  2117u, 222414u },
    { "csv10", 8u + 4u * 10u, 1636u, 333603u },
    { "csv16", 8u + 4u * 16u, 1285u, 410080u },
};

/* The one cell the pool cannot bring to the design pause: 16-channel CSV at
 * its cap. Recorded EXACTLY, so a change either way fails here and has to be
 * looked at. Kept as a known limit, not answered by cutting the cap: the
 * measured card pauses top out near 107 ms (fw#1636), and the bench decides. */
#define CSV16_KNOWN_STALL_BUF   88576u
#define CSV16_KNOWN_PAUSE_MS    215u

TEST(every_sd_only_cap_rides_out_the_design_pause) {
    g_queueCap = DEFAULT_AIN_SAMPLE_COUNT;
    printf("    cell   ring    sdDma   stallBuf  B/s     pause_ms  (design %u ms)\n",
           (unsigned)STREAMING_SD_DESIGN_PAUSE_MS);
    for (size_t i = 0; i < sizeof(kSdOnlyCaps) / sizeof(kSdOnlyCaps[0]); i++) {
        const SdCapCell* c = &kSdOnlyCaps[i];
        AutoLayout l = auto_layout(StreamingInterface_SD, c->elem);
        uint32_t dmaSectors = l.sdDma & ~511u;
        uint32_t stallBuf = (l.sdCirc < dmaSectors) ? l.sdCirc : dmaSectors;
        uint32_t pauseMs = (uint32_t)(((uint64_t)stallBuf * 1000u) / c->bytesPerSec);
        bool known = (strcmp(c->cell, "csv16") == 0);
        printf("    %-6s %-7u %-7u %-9u %-7u %-9u%s\n", c->cell,
               (unsigned)l.sdCirc, (unsigned)l.sdDma, (unsigned)stallBuf,
               (unsigned)c->bytesPerSec, (unsigned)pauseMs,
               known ? "  KNOWN LIMIT: short of the design pause" : "");
        if (known) {
            ASSERT_EQ(stallBuf, CSV16_KNOWN_STALL_BUF);
            ASSERT_EQ(pauseMs, CSV16_KNOWN_PAUSE_MS);
            ASSERT_TRUE(pauseMs < STREAMING_SD_DESIGN_PAUSE_MS);
        } else {
            ASSERT_TRUE(pauseMs >= STREAMING_SD_DESIGN_PAUSE_MS);
        }
    }
}

TEST(ring_size_rounds_to_sectors_and_clamps) {
    /* 50,000 B idle -> 49,664 (97 sectors). */
    ASSERT_EQ(Streaming_SdOnlyRingSize(100003u, 50000u, 0u, 0u), 49664u);
    /* Plenty idle -> the ceiling. */
    ASSERT_EQ(Streaming_SdOnlyRingSize(1000000u, 0u, 1u, 1u), STREAMING_SD_CIRCULAR_MAX);
}

int main(void) {
    printf("test_1279_sd_idle_buffer_restore\n");
    RUN(boot_layout_needs_no_restore);
    RUN(wifi_stream_leaves_small_sd_buffers_and_restore_is_due);
    RUN(usb_only_stream_leaves_small_sd_buffers_and_restore_is_due);
    RUN(sd_interface_with_sd_disabled_is_due);
    RUN(sd_logging_streams_need_no_restore);
    RUN(restore_converges);
    RUN(static_sd_buffer_config_is_honoured);
    RUN(each_buffer_alone_triggers);
    RUN(sd_only_ring_takes_the_idle_pool_at_5_channels);
    RUN(sd_only_ring_keeps_every_queue_slot_at_16_channels);
    RUN(sd_only_ring_respects_a_grown_queue);
    RUN(sd_only_ring_never_below_the_old_fixed_size);
    RUN(sd_only_carves_exactly_the_queue);
    RUN(unknown_element_size_sizes_for_16_channels);
    RUN(usb_plus_sd_keeps_the_fixed_ring);
    RUN(sd_only_ring_with_the_digital_port_keeps_every_queue_slot);
    RUN(every_sd_only_cap_rides_out_the_design_pause);
    RUN(ring_size_rounds_to_sectors_and_clamps);
    return TEST_SUMMARY();
}
