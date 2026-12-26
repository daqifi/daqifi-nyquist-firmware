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

typedef enum {                      /* the real values, StreamingRuntimeConfig.h */
    Streaming_ProtoBuffer = 0,
    Streaming_Json = 1,
    Streaming_Csv = 2,
    Streaming_CsvCompact = 3,
} StreamingEncoding;

typedef struct {
    StreamingInterface ActiveInterface;
    StreamingEncoding Encoding;       /* #1727: the WiFi ring's home keys on it */
} StreamingRuntimeConfig;
typedef struct { bool enable; char file[41]; } sd_card_manager_settings_t;

enum { BOARDRUNTIME_STREAMING_CONFIGURATION, BOARDRUNTIME_SD_CARD_SETTINGS };

static StreamingRuntimeConfig g_sc;
static sd_card_manager_settings_t g_sd;

static void* BoardRunTimeConfig_Get(int which) {
    return (which == BOARDRUNTIME_STREAMING_CONFIGURATION) ? (void*)&g_sc
                                                            : (void*)&g_sd;
}

uint32_t CoherentPool_TotalSize(void) { return COHERENT_POOL_DEFAULT_SIZE; }

/* #1631: the runtime input the SD-only ring sizing reads: the REAL
 * STATIC_POOL_SIZE (extracted from StreamingBufferPool.c). The reserve is
 * the real DEFAULT_AIN_SAMPLE_COUNT; no live queue state is read. */
uint32_t StreamingBufferPool_TotalSize(void) { return STATIC_POOL_SIZE; }
/* AInSample.h is not host-includable. Only the sampleElemSize == 0 fallback
 * reaches this; the tests below pass the element size explicitly. */
#define MAX_AIN_PUBLIC_CHANNELS 16
static size_t AInSampleList_ElementSize(uint8_t ch) { return 8u + 4u * ch; }
/* #1727: the REAL slot cost (element + free-list index + queue item). */
#include "gen_1279_slot.h"

/* ---- The REAL functions under test, spliced verbatim ---- */
/* The SD ring's arguments to the remainder rule, as ComputeAutoBuffers passes them. */
#define SD_RING(pool, other, slot, reserve) \
    Streaming_RemainderRingSize((pool), (other), (slot), (reserve), \
        SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE, STREAMING_SD_CIRCULAR_MAX, 512u)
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
    uint32_t usb, wifi, sdCirc, sdDma, usbDma, wifiDma, enc, coh;
    g_sc.ActiveInterface = iface;
    g_sd.enable = sdEnable;
    strncpy(g_sd.file, file, sizeof(g_sd.file) - 1);
    g_sd.file[sizeof(g_sd.file) - 1] = '\0';
    uint32_t poolCount;
    Streaming_ComputeAutoBuffers(&usb, &wifi, &sdCirc, &sdDma, &usbDma,
                                 &wifiDma, &enc, 0u, &poolCount, &coh);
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

typedef struct {
    uint32_t usb, wifi, sdCirc, sdDma, enc, poolCount;
    uint32_t usbDma, wifiDma, coh;   /* #1727: coh = the coherent WiFi ring */
} AutoLayout;

/* A stream's layout, as PrepareStreamingBuffers asks for it: the coherent
 * WiFi ring is allowed (a non-NULL last argument). */
static AutoLayout auto_layout(StreamingInterface iface, size_t elem) {
    AutoLayout l;
    g_sc.ActiveInterface = iface;
    g_sd.enable = true;
    strcpy(g_sd.file, "log.bin");
    Streaming_ComputeAutoBuffers(&l.usb, &l.wifi, &l.sdCirc, &l.sdDma, &l.usbDma,
                                 &l.wifiDma, &l.enc, elem, &l.poolCount, &l.coh);
    return l;
}

/* The same, with SD logging off (USB-only, or SD with no file). */
static AutoLayout auto_layout_nolog(StreamingInterface iface, size_t elem) {
    AutoLayout l;
    g_sc.ActiveInterface = iface;
    g_sd.enable = false;
    g_sd.file[0] = '\0';
    Streaming_ComputeAutoBuffers(&l.usb, &l.wifi, &l.sdCirc, &l.sdDma, &l.usbDma,
                                 &l.wifiDma, &l.enc, elem, &l.poolCount, &l.coh);
    return l;
}

/* A link measurement's layout: the coherent WiFi ring is not wanted (NULL). */
static AutoLayout auto_layout_measure(StreamingInterface iface, size_t elem) {
    AutoLayout l;
    g_sc.ActiveInterface = iface;
    g_sd.enable = true;
    strcpy(g_sd.file, "log.bin");
    l.coh = 0u;
    Streaming_ComputeAutoBuffers(&l.usb, &l.wifi, &l.sdCirc, &l.sdDma, &l.usbDma,
                                 &l.wifiDma, &l.enc, elem, &l.poolCount, NULL);
    return l;
}

/* The slots the partition carves from what the rings leave (its own formula:
 * 4-byte-aligned buffer total, then whole slots). */
static uint32_t slots_left(AutoLayout l, size_t elem) {
    uint32_t bufs = (l.usb + l.wifi + l.enc + l.sdCirc + 3u) & ~3u;
    return (STATIC_POOL_SIZE - bufs) / (uint32_t)AInSampleList_SlotBytes(elem);
}

TEST(sd_only_ring_takes_the_idle_pool_at_5_channels) {
    AutoLayout l = auto_layout(StreamingInterface_SD, ELEM_5CH);
    /* ~104 KB idle at 5 channels: the ring reaches its ceiling. */
    ASSERT_EQ(l.sdCirc, STREAMING_SD_CIRCULAR_MAX);
    ASSERT_TRUE(slots_left(l, ELEM_5CH) >= DEFAULT_AIN_SAMPLE_COUNT);
}

TEST(sd_only_ring_keeps_every_queue_slot_at_16_channels) {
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

TEST(sd_only_ring_does_not_depend_on_the_live_queue) {
    /* pin3 r1 finding 0: the ring is sized from the BOOT queue depth, so a
     * queue an earlier session grew cannot shrink it. The sizing reads no
     * live queue state at all (this binary provides none), and the carve is
     * the boot depth whatever the queue holds now. */
    AutoLayout l = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_EQ(l.poolCount, DEFAULT_AIN_SAMPLE_COUNT);
    ASSERT_EQ(l.sdCirc, SD_RING(STATIC_POOL_SIZE,
              l.usb + l.wifi + l.enc, (uint32_t)AInSampleList_SlotBytes(ELEM_16CH),
              DEFAULT_AIN_SAMPLE_COUNT));
}

/* An element so wide that 1100 slots fill the pool: nothing is idle. */
#define ELEM_POOL_FILLING 160u

TEST(sd_only_ring_never_below_the_old_fixed_size) {
    /* Nothing idle: the ring stays at the pre-#1631 32 KB. */
    AutoLayout l = auto_layout(StreamingInterface_SD, ELEM_POOL_FILLING);
    ASSERT_EQ(l.sdCirc, SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
    ASSERT_EQ(SD_RING(1000u, 2000u, 74u, 1100u),
              SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
}

TEST(sd_only_carves_exactly_the_queue) {
    /* Maximizing would carve slots beyond the queue and make every SD-only
     * START try to grow the queue at runtime (#1349's open window). */
    AutoLayout a = auto_layout(StreamingInterface_SD, ELEM_5CH);
    AutoLayout b = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_EQ(a.poolCount, DEFAULT_AIN_SAMPLE_COUNT);
    ASSERT_EQ(b.poolCount, DEFAULT_AIN_SAMPLE_COUNT);
    /* ... and the carved count fits what the rings leave. */
    ASSERT_TRUE(slots_left(a, ELEM_5CH) >= a.poolCount);
    ASSERT_TRUE(slots_left(b, ELEM_16CH) >= b.poolCount);
    /* At the floor nothing is idle: keep the old maximize. */
    AutoLayout c = auto_layout(StreamingInterface_SD, ELEM_POOL_FILLING);
    ASSERT_EQ(c.poolCount, 0u);
    /* auto_layout() logs to SD, so its USB case is USB+SD: that and WiFi-only
     * take the rule too (#1641 (i), #1714), pinned below with USB-only. */
    ASSERT_EQ(auto_layout(StreamingInterface_USB, ELEM_5CH).poolCount,
              DEFAULT_AIN_SAMPLE_COUNT);
}

TEST(unknown_element_size_sizes_for_16_channels) {
    /* SYSTem:MEMory:AUTO passes 0, and the partition then charges the
     * 16-channel slot; the ring must be sized for that, not a smaller one. */
    AutoLayout z = auto_layout(StreamingInterface_SD, 0u);
    AutoLayout m = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_EQ(z.sdCirc, m.sdCirc);
    ASSERT_TRUE(slots_left(z, ELEM_16CH) >= DEFAULT_AIN_SAMPLE_COUNT);
}

/* ---- #1641 (i), #1714: the remainder rule in the USB+SD and WiFi-only layouts ----
 *
 * The ring that rides out its output's pauses (SD in USB+SD, WiFi in WiFi-only)
 * takes what the pool has left after the other rings and exactly the queue's
 * boot-depth slots. The values are pinned to the byte: they are the numbers
 * #1641's design and #1714 published, so a drift fails here. */

TEST(usb_plus_sd_ring_takes_the_idle_pool) {
    AutoLayout l = auto_layout(StreamingInterface_UsbAndSd, ELEM_5CH);
    ASSERT_EQ(l.usb, STREAMING_USB_DEFAULT);          /* USB keeps its 64 KB */
    /* #1727: each SD ring +2,560 B (the pool gained 4,400 B and the 1,100
     * reserved slots cost 2 B more each), whole sectors. #1727's check 1. */
    ASSERT_EQ(l.sdCirc, 75776u);                      /* #1641's table 73216, 5 ch */
    ASSERT_EQ(l.poolCount, DEFAULT_AIN_SAMPLE_COUNT);
    ASSERT_TRUE(slots_left(l, ELEM_5CH) >= DEFAULT_AIN_SAMPLE_COUNT);
    AutoLayout bigger = l;
    bigger.sdCirc += 512u;
    ASSERT_TRUE(slots_left(bigger, ELEM_5CH) < DEFAULT_AIN_SAMPLE_COUNT);
    ASSERT_EQ(auto_layout(StreamingInterface_UsbAndSd, 8u + 4u * 1u).sdCirc, 93184u);  /* was 91136 */
    ASSERT_EQ(auto_layout(StreamingInterface_UsbAndSd, 8u + 4u * 10u).sdCirc, 53760u); /* was 51200 */
}

TEST(usb_plus_sd_without_idle_slots_is_unchanged) {
    /* 15-16 channels (14 with the digital port): no slot is idle, so the
     * ring stays 32 KB and the partition still maximizes, as before. */
    AutoLayout a = auto_layout(StreamingInterface_UsbAndSd, ELEM_16CH);
    AutoLayout b = auto_layout(StreamingInterface_UsbAndSd, 8u + 4u * 15u);
    AutoLayout c = auto_layout(StreamingInterface_UsbAndSd, 8u + 4u * 14u + 4u);
    ASSERT_EQ(a.sdCirc, SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
    ASSERT_EQ(b.sdCirc, SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
    ASSERT_EQ(c.sdCirc, SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
    ASSERT_EQ(a.poolCount, 0u);
    ASSERT_EQ(b.poolCount, 0u);
    ASSERT_EQ(c.poolCount, 0u);
}

TEST(wifi_only_ring_takes_the_idle_pool) {
    AutoLayout l = auto_layout(StreamingInterface_WiFi, ELEM_5CH);
    ASSERT_EQ(l.poolCount, DEFAULT_AIN_SAMPLE_COUNT);
    ASSERT_TRUE(l.wifi > STREAMING_WIFI_WIFI_ONLY);
    ASSERT_EQ(l.wifi % 4u, 0u);
    ASSERT_TRUE(slots_left(l, ELEM_5CH) >= DEFAULT_AIN_SAMPLE_COUNT);
    /* Within 8 B of the most it could take: the 4 B granule plus the 3 B the
     * helper keeps for the sample region's alignment. */
    AutoLayout bigger = l;
    bigger.wifi += 8u;
    ASSERT_TRUE(slots_left(bigger, ELEM_5CH) < DEFAULT_AIN_SAMPLE_COUNT);
    /* #1714's figures (156 KB at 1 ch, 139 KB at 5, 118 KB at 10), each
     * +2,200 B since #1727: the pool's 4,400 B less 2 B more per reserved slot. */
    ASSERT_EQ(auto_layout(StreamingInterface_WiFi, 8u + 4u * 1u).wifi, 162412u);  /* was 160212 */
    ASSERT_EQ(l.wifi, 144812u);                                                   /* was 142612 */
    ASSERT_EQ(auto_layout(StreamingInterface_WiFi, 8u + 4u * 10u).wifi, 122812u); /* was 120612 */
    /* The other rings are as before. */
    ASSERT_EQ(l.usb, STREAMING_USB_MIN);
    ASSERT_EQ(l.sdCirc, STREAMING_SD_CIRCULAR_MIN);
}

TEST(wifi_only_without_idle_slots_is_unchanged) {
    AutoLayout a = auto_layout(StreamingInterface_WiFi, ELEM_16CH);
    ASSERT_EQ(a.wifi, STREAMING_WIFI_WIFI_ONLY);
    ASSERT_EQ(a.poolCount, 0u);
    /* SYSTem:MEMory:AUTO passes 0: sized for 16 channels, so unchanged. */
    AutoLayout z = auto_layout(StreamingInterface_WiFi, 0u);
    ASSERT_EQ(z.wifi, STREAMING_WIFI_WIFI_ONLY);
}

/* ---- #1727: the WiFi-only text layout keeps its ring in the coherent pool ---- */

/* The coherent ring takes every byte the three DMA buffers leave: SD and USB
 * at their minimums, the WINC staging at its largest single transfer, one
 * alignment per allocation. 126,976 - 512 - 512 - 8,192 - 64 = 117,696, the
 * figure #1727's design measured on the device. */
#define COH_RING_BYTES 117696u

TEST(wifi_text_ring_moves_to_the_coherent_pool) {
    static const StreamingEncoding text[] = {
        Streaming_Json, Streaming_Csv, Streaming_CsvCompact };
    static const size_t elems[] = { 8u + 4u * 1u, ELEM_5CH, ELEM_16CH_DIO, 0u };
    for (size_t i = 0; i < sizeof text / sizeof text[0]; i++) {
        for (size_t j = 0; j < sizeof elems / sizeof elems[0]; j++) {
            g_sc.Encoding = text[i];
            AutoLayout l = auto_layout(StreamingInterface_WiFi, elems[j]);
            ASSERT_EQ(l.coh, COH_RING_BYTES);
            ASSERT_EQ(l.wifi, STREAMING_WIFI_MIN);     /* the idle pool slice */
            ASSERT_EQ(l.wifiDma, WIFI_DMA_COHERENT_RING);
            ASSERT_EQ(l.sdDma, SD_CARD_MANAGER_MIN_WBUFFER_SIZE);
            ASSERT_EQ(l.usbDma, USBCDC_DMA_WBUFFER_MIN);
            ASSERT_EQ(l.poolCount, 0u);                /* slots maximized */
            /* the four allocations fill the coherent pool exactly */
            ASSERT_EQ(l.sdDma + l.usbDma + l.wifiDma + l.coh
                      + 4u * COHERENT_POOL_ALIGNMENT, COHERENT_POOL_DEFAULT_SIZE);
            ASSERT_EQ(l.coh % COHERENT_POOL_ALIGNMENT, 0u);
            ASSERT_TRUE(l.coh > STREAMING_WIFI_WIFI_ONLY);
        }
    }
    g_sc.Encoding = Streaming_ProtoBuffer;
}

TEST(wifi_pb_keeps_the_pool_ring) {
    g_sc.Encoding = Streaming_ProtoBuffer;
    AutoLayout l = auto_layout(StreamingInterface_WiFi, ELEM_5CH);
    ASSERT_EQ(l.coh, 0u);
    ASSERT_EQ(l.wifi, 144812u);                       /* #1714's ring, as above */
    ASSERT_EQ(l.poolCount, DEFAULT_AIN_SAMPLE_COUNT);
    /* the old three-way coherent split, WiFi taking all of it */
    ASSERT_EQ(l.sdDma + l.usbDma + l.wifiDma + 3u * COHERENT_POOL_ALIGNMENT,
              COHERENT_POOL_DEFAULT_SIZE);
}

TEST(a_link_measurement_keeps_the_pool_ring_for_text_too) {
    /* NULL last argument (PREP_LAYOUT_MEASURE): #1714's layout, whatever the
     * encoding, so the finder and THRoughput measure what they did before. */
    g_sc.Encoding = Streaming_Csv;
    AutoLayout m = auto_layout_measure(StreamingInterface_WiFi, ELEM_5CH);
    g_sc.Encoding = Streaming_ProtoBuffer;
    AutoLayout p = auto_layout(StreamingInterface_WiFi, ELEM_5CH);
    ASSERT_EQ(m.coh, 0u);
    ASSERT_EQ(m.wifi, p.wifi);
    ASSERT_EQ(m.wifiDma, p.wifiDma);
    ASSERT_EQ(m.poolCount, p.poolCount);
}

TEST(text_encoding_changes_no_other_layout) {
    static const StreamingInterface ifaces[] = {
        StreamingInterface_USB, StreamingInterface_SD, StreamingInterface_UsbAndSd };
    for (size_t i = 0; i < sizeof ifaces / sizeof ifaces[0]; i++) {
        g_sc.Encoding = Streaming_ProtoBuffer;
        AutoLayout p = auto_layout(ifaces[i], ELEM_5CH);
        g_sc.Encoding = Streaming_Csv;
        AutoLayout c = auto_layout(ifaces[i], ELEM_5CH);
        ASSERT_EQ(c.coh, 0u);
        ASSERT_EQ(c.usb, p.usb);
        ASSERT_EQ(c.wifi, p.wifi);
        ASSERT_EQ(c.sdCirc, p.sdCirc);
        ASSERT_EQ(c.sdDma, p.sdDma);
        ASSERT_EQ(c.usbDma, p.usbDma);
        ASSERT_EQ(c.wifiDma, p.wifiDma);
        ASSERT_EQ(c.poolCount, p.poolCount);
    }
    g_sc.Encoding = Streaming_ProtoBuffer;
}

TEST(usb_only_is_unchanged) {
    /* USB with SD logging off: the USB ring keeps 64 KB, the partition still
     * maximizes: USB-only is outside #1641 (i). */
    AutoLayout l = auto_layout_nolog(StreamingInterface_USB, ELEM_5CH);
    ASSERT_EQ(l.usb, STREAMING_USB_DEFAULT);
    ASSERT_EQ(l.wifi, STREAMING_WIFI_MIN);
    ASSERT_EQ(l.poolCount, 0u);
}

TEST(no_layout_loses_a_usable_slot_or_ring_byte) {
    /* At every channel count, digital port off and on: the rule never makes
     * the ring smaller than its old fixed size, and never carves fewer slots
     * than the old maximize could have used (it was clamped to the boot
     * queue whenever the queue did not grow). */
    static const StreamingInterface kIfaces[] = {
        StreamingInterface_SD, StreamingInterface_UsbAndSd, StreamingInterface_WiFi };
    for (size_t k = 0; k < 3; k++) {
        for (uint32_t ch = 1u; ch <= 16u; ch++) {
            for (uint32_t dio = 0u; dio <= 4u; dio += 4u) {
                size_t elem = 8u + 4u * ch + dio;
                AutoLayout l = auto_layout(kIfaces[k], elem);
                bool wifi = (kIfaces[k] == StreamingInterface_WiFi);
                uint32_t ring = wifi ? l.wifi : l.sdCirc;
                uint32_t oldRing = wifi ? STREAMING_WIFI_WIFI_ONLY
                                        : SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE;
                AutoLayout old = l;
                if (wifi) old.wifi = oldRing; else old.sdCirc = oldRing;
                uint32_t oldSlots = slots_left(old, elem);
                uint32_t usable = (oldSlots < DEFAULT_AIN_SAMPLE_COUNT)
                                  ? oldSlots : DEFAULT_AIN_SAMPLE_COUNT;
                uint32_t carved = (l.poolCount != 0u) ? l.poolCount
                                                      : slots_left(l, elem);
                ASSERT_TRUE(ring >= oldRing);
                ASSERT_TRUE(carved >= usable);
                ASSERT_TRUE(slots_left(l, elem) >= carved);
            }
        }
    }
}

TEST(sd_only_ring_with_the_digital_port_keeps_every_queue_slot) {
    /* #1570 (fw#1665): with the digital port on, each set carries one more
     * 4-byte slot (AInSampleList_StreamElementSize), so 16 channels cost 76 B
     * a set. The ring must shrink to keep all 1100 slots, not take them. */
    AutoLayout d = auto_layout(StreamingInterface_SD, ELEM_16CH_DIO);
    AutoLayout m = auto_layout(StreamingInterface_SD, ELEM_16CH);
    ASSERT_TRUE(d.sdCirc < m.sdCirc);
    ASSERT_TRUE(d.sdCirc > SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE);
    ASSERT_TRUE(slots_left(d, ELEM_16CH_DIO) >= DEFAULT_AIN_SAMPLE_COUNT);
    AutoLayout bigger = d;
    bigger.sdCirc += 512u;
    ASSERT_TRUE(slots_left(bigger, ELEM_16CH_DIO) < DEFAULT_AIN_SAMPLE_COUNT);
}

/* ---- #1631: the ring's pause capacity at each SD-only cap, against the design pause ----
 *
 * Model (#1621 design note, 2026-12-23): during a card write new data lands
 * only in the ring. The data in the SD DMA write buffer is the write that is
 * stalling, so it is not extra room. One extraction frees at most
 * min(ring, SD DMA buffer), whole sectors (sd_card_manager.c's write loop).
 *
 * The sample queue can add room, but only CONDITIONALLY (pin3 r2): solo SD
 * blocks in Streaming_WriteWithRetry, letting samples wait in the queue, only
 * when its iteration starts with at least 128 B of ring free; an iteration
 * that starts with less sheds its batch (streaming.c's hasSD gate, "SD output
 * skipped"), and that loses data with the queue nowhere near full. So the
 * table counts the ring alone:
 *
 *     ring pause capacity = min(ring, sdDma rounded down to 512) / byte rate
 *
 * That is a DESIGN-CAPACITY figure, neither a guarantee nor a bound (pin3 r3):
 * it is the ring's free space at its emptiest instant, just after an
 * extraction. Two things make the room a real pause meets smaller: the
 * extraction rounds down to whole sectors, so up to 511 B can stay in the
 * ring, and a pause can begin partway through a write, after the ring has
 * already started to refill (a 46 ms normal write at CSV 16 ch costs ~45 ms of
 * the 215). The conditional queue room above can make it larger. The design
 * rule is that this capacity reaches STREAMING_SD_DESIGN_PAUSE_MS, with the
 * margin that leaves covering those losses; the bench decides what is enough.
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
 * its cap. Its computed capacity figure is pinned to the byte and the ms (a
 * drift detector, not a guaranteed minimum: see the model above), so a change
 * either way fails here and has to be looked at. Kept as a known limit, not answered by cutting the cap: the
 * measured card pauses top out near 107 ms (fw#1636), and the bench decides. */
#define CSV16_KNOWN_STALL_BUF   90624u   /* #1727: was 88576 (+2,048, whole sectors) */
#define CSV16_KNOWN_PAUSE_MS    220u     /* #1727: was 215 */

TEST(every_sd_only_cap_ring_reaches_the_design_pause) {
    printf("    cell   ring    sdDma   stallBuf  B/s     ring_ms   (design %u ms)\n",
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
    ASSERT_EQ(SD_RING(100003u, 50000u, 0u, 0u), 49664u);
    /* Plenty idle -> the ceiling. */
    ASSERT_EQ(SD_RING(1000000u, 0u, 1u, 1u), STREAMING_SD_CIRCULAR_MAX);
    /* Granule 1 (no rounding) and 4, and a floor above what is idle. */
    ASSERT_EQ(Streaming_RemainderRingSize(100003u, 50000u, 0u, 0u, 0u, 1000000u, 1u), 50000u);
    ASSERT_EQ(Streaming_RemainderRingSize(100003u, 50000u, 0u, 0u, 0u, 1000000u, 4u), 50000u);
    ASSERT_EQ(Streaming_RemainderRingSize(100002u, 50000u, 0u, 0u, 0u, 1000000u, 4u), 49996u);
    ASSERT_EQ(Streaming_RemainderRingSize(100003u, 50000u, 0u, 0u, 98304u, 1000000u, 4u), 98304u);
}

int main(void) {
    printf("test_1279_sd_idle_buffer_restore\n");
    RUN(boot_layout_needs_no_restore);
    RUN(wifi_text_ring_moves_to_the_coherent_pool);
    RUN(wifi_pb_keeps_the_pool_ring);
    RUN(a_link_measurement_keeps_the_pool_ring_for_text_too);
    RUN(text_encoding_changes_no_other_layout);
    RUN(wifi_stream_leaves_small_sd_buffers_and_restore_is_due);
    RUN(usb_only_stream_leaves_small_sd_buffers_and_restore_is_due);
    RUN(sd_interface_with_sd_disabled_is_due);
    RUN(sd_logging_streams_need_no_restore);
    RUN(restore_converges);
    RUN(static_sd_buffer_config_is_honoured);
    RUN(each_buffer_alone_triggers);
    RUN(sd_only_ring_takes_the_idle_pool_at_5_channels);
    RUN(sd_only_ring_keeps_every_queue_slot_at_16_channels);
    RUN(sd_only_ring_does_not_depend_on_the_live_queue);
    RUN(sd_only_ring_never_below_the_old_fixed_size);
    RUN(sd_only_carves_exactly_the_queue);
    RUN(unknown_element_size_sizes_for_16_channels);
    RUN(usb_plus_sd_ring_takes_the_idle_pool);
    RUN(usb_plus_sd_without_idle_slots_is_unchanged);
    RUN(wifi_only_ring_takes_the_idle_pool);
    RUN(wifi_only_without_idle_slots_is_unchanged);
    RUN(usb_only_is_unchanged);
    RUN(no_layout_loses_a_usable_slot_or_ring_byte);
    RUN(sd_only_ring_with_the_digital_port_keeps_every_queue_slot);
    RUN(every_sd_only_cap_ring_reaches_the_design_pause);
    RUN(ring_size_rounds_to_sectors_and_clamps);
    return TEST_SUMMARY();
}
