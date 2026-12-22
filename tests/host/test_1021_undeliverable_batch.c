/* ==========================================================================
 * test_1021_undeliverable_batch.c -- issue #1021 (fixed by PR #1028)
 *
 * The transports' writes are all-or-nothing, so a packet larger than a ring's
 * TOTAL capacity can never be written. Before #1021 the encoder task retried
 * such a packet for 10 s, and everything queued behind it overflowed.
 *
 * The rule under test:
 *   - larger than the ring's capacity: given up at once, and counted;
 *   - fits the ring but not right now:  waits, as before;
 *   - exactly the capacity:             is written.
 *
 * WHAT RUNS HERE. streaming.c is not host-compilable, so the Makefile splices
 * the real code out of it: Streaming_RingCapacity(), Streaming_WriteWithRetry(),
 * and the part of streaming_Task() from the sizing of a batch to the end of its
 * output writes, drop counters included (gen_1021_batch.h). The rings are the
 * real CircularBuffer.c. The encoders, the clock and the three writers are
 * stand-ins; the writers keep the one property that matters, all or nothing.
 *
 * #1568 (protobuf part): the protobuf encode is bounded by the smallest
 * active ring's capacity, so protobuf can no longer BUILD a packet a ring
 * cannot hold. The #1021 rows below therefore run under JSON, which (like
 * CSV) is still offered the whole buffer and can; the #1568 rows at the end
 * use a stand-in that packs whole messages, as the protobuf fast path does.
 *
 * NOT covered: the real encoders, the real transports, and real time.
 * ========================================================================== */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "test_framework.h"
#include "CircularBuffer.h"
#include "gen_1021_defs.h"          /* constants + StreamingInterface, verbatim */

/* ---- types and globals the spliced code names ----------------------------- */
typedef uint32_t TickType_t;
typedef struct { bool IsEnabled; StreamingInterface ActiveInterface; int Encoding; }
        StreamingRuntimeConfig;
typedef struct { int DIOSamples; } tBoardData;
typedef struct { uint32_t Size; uint32_t Data[8]; } NanopbFlagsArray;
enum { Streaming_ProtoBuffer, Streaming_Json };
enum { DaqifiOutMessage_msg_time_stamp_tag, DaqifiOutMessage_analog_in_data_tag,
       DaqifiOutMessage_digital_data_tag, DaqifiOutMessage_digital_port_dir_tag };
enum { LOG_SESSION_ENCODER_FAIL, LOG_SESSION_XPORT_UNDELIVERABLE,
       LOG_SESSION_USB_DROP, LOG_SESSION_WIFI_DROP, LOG_SESSION_SD_DROP,
       LOG_SESSION_PACKETSIZE, LOG_BITS };

static StreamingRuntimeConfig gCfg;
static StreamingRuntimeConfig *gpRuntimeConfigStream = &gCfg;
static struct {
    uint64_t totalBytesStreamed;
    uint32_t encoderFailures, encoderFailuresSteady;
    uint32_t usbDroppedBytes, usbDroppedBytesSteady;
    uint32_t wifiDroppedBytes, wifiDroppedBytesSteady;
} gStreamStats;
static uint32_t gQuesBits, gSdDropped, gAbandoned;
static uint8_t  gPacketAinNoted, gPacketDioNoted, gPacketNotedEpoch, gStatsEpoch;
static bool     gEncoderPacketOpen, gSdFirstFileHeaderPending, gSdExpectedThisSession;
static uint32_t gSdHeaderLen;
static uint8_t  gEncoderBuffer[8192];
static uint8_t *buffer = gEncoderBuffer;
static uint32_t bufferSize = sizeof gEncoderBuffer;

/* ---- the clock: one vTaskDelay(1) is one tick, and the rings drain -------- */
static uint32_t gNow, gDrainPerTick, gStopAt;
/* fw#1573 audit r2: sd_card_manager.c drains its ring in whole 512 B sectors
 * only. Off by default; the rows that need it set it. */
static bool     gSdWholeSectors;
typedef struct { CircularBuf_t ring; uint8_t mem[8192]; uint32_t pool, refused; } Out;
static Out gUsb, gWifi, gSd;

static void drain(Out *o, uint32_t n)
{
    static uint8_t sink[8192];
    uint32_t have = CircularBuf_NumBytesAvailable(&o->ring);
    int err = 0;
    if (n > have) n = have;
    if (n) CircularBuf_ProcessBytes(&o->ring, sink, n, &err);
}
static void vTaskDelay(TickType_t t)
{
    gNow += t;
    drain(&gUsb, gDrainPerTick);
    drain(&gWifi, gDrainPerTick);
    drain(&gSd, gSdWholeSectors
                ? ((gDrainPerTick < CircularBuf_NumBytesAvailable(&gSd.ring)
                    ? gDrainPerTick : CircularBuf_NumBytesAvailable(&gSd.ring))
                   / 512u) * 512u
                : gDrainPerTick);
    if (gStopAt != 0u && gNow >= gStopAt) gCfg.IsEnabled = false;
}
static TickType_t xTaskGetTickCount(void) { return gNow; }
#define pdMS_TO_TICKS(ms)    ((TickType_t)(ms))     /* configTICK_RATE_HZ 1000 */
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL()  ((void)0)

/* ---- the transports: the whole packet, or nothing ------------------------- */
static size_t put(Out *o, const char *buf, size_t len)
{
    if (CircularBuf_NumBytesFree(&o->ring) < len) { o->refused++; return 0; }
    return CircularBuf_AddBytes(&o->ring, (uint8_t *)(uintptr_t)buf, (uint32_t)len);
}
static size_t Streaming_UsbWrite(const char *b, size_t n)          { return put(&gUsb, b, n); }
static size_t wifi_manager_WriteToBuffer(const char *b, size_t n)  { return put(&gWifi, b, n); }
static size_t sd_card_manager_WriteToBuffer(const char *b, size_t n) { return put(&gSd, b, n); }
static uint32_t StreamingBufferPool_UsbSize(void)        { return gUsb.pool; }
static uint32_t StreamingBufferPool_WifiSize(void)       { return gWifi.pool; }
static uint32_t StreamingBufferPool_SdCircularSize(void) { return gSd.pool; }

/* ---- the encoders: the next message, cut to the room it is offered -------- */
static uint32_t gMsg[8], gMsgs, gNext;
static bool     gStopInEncoder;
/* #1568: a backlog of gPackLeft messages of gPackSize bytes, packed WHOLE
 * into the room offered, as the protobuf fast path does. gMaxRoom is the most
 * room any encode was offered. */
static uint32_t gPackSize, gPackLeft;
static size_t   gMaxRoom;
static bool AInSampleList_IsEmpty(void)        { return gNext >= gMsgs && gPackLeft == 0; }
static bool DIOSampleList_IsEmpty(int *unused) { (void)unused; return true; }
static size_t encode(uint8_t *out, size_t room)
{
    if (room > gMaxRoom) gMaxRoom = room;
    if (gPackLeft != 0u) {
        size_t k = room / gPackSize, b;
        if (k > gPackLeft) k = gPackLeft;
        gPackLeft -= (uint32_t)k;
        b = k * gPackSize;
        if (room > sizeof gEncoderBuffer) return b;   /* never written past */
        memset(out, 0x5A, b);
        return b;
    }
    size_t n = gMsg[gNext++];
    if (n > room) n = room;         /* the real ones fill the room they get */
    memset(out, (int)gNext, n);
    if (gStopInEncoder) gCfg.IsEnabled = false;
    return n;
}
#define csv_Encode(d, f, out, room)                 encode(out, room)
#define Json_Encode(d, f, out, room)                encode(out, room)
#define Nanopb_EncodeStreamingFast(d, f, out, room) encode(out, room)
static bool gCsv;
static bool Streaming_EncodingIsCsv(int e)     { (void)e; return gCsv; }
/* streaming.c: does this session stream the digital port (frozen at START) */
static bool gChannelMappingDio;

/* ---- the rest ------------------------------------------------------------- */
static uint32_t gLogged[LOG_BITS], gTimeoutLogs;
static char     gUndeliverable[256];
static void __attribute__((format(printf, 2, 3))) logSession(int bit, const char *fmt, ...)
{
    va_list ap;
    gLogged[bit]++;
    if (bit == LOG_SESSION_XPORT_UNDELIVERABLE) {
        va_start(ap, fmt);
        vsnprintf(gUndeliverable, sizeof gUndeliverable, fmt, ap);
        va_end(ap);
    }
}
#define LOG_E_SESSION(bit, ...)        logSession(bit, __VA_ARGS__)
#define LOG_E(fmt, ms, len)            ((void)(ms), (void)(len), gTimeoutLogs++)
#define DioProbe_PulseStart(n)         ((void)0)
#define DioProbe_PulseEnd(n)           ((void)0)
#define DIO_TIMING_TEST_WRITE_STATE(n) ((void)0)
#define PB_PROFILE_COUNTERS            0
static bool Streaming_PastStartupGrace(void)                   { return true; }
static void Streaming_CountSdDrop(size_t n)
{
    gSdDropped += (uint32_t)n;
    gQuesBits |= QUES_BIT_SD_OVERFLOW;
}
static void Streaming_BookAbandonedPacket(void)                { gAbandoned++; }
static bool Streaming_WriteSdFirstFileHeader(size_t a, size_t b)
{ (void)a; (void)b; return true; }
static void Streaming_SdFirstDataWritten(size_t a, size_t b)   { (void)a; (void)b; }
/* #1526: the wait an SD-only session may take. Every session here keeps
 * main's rule (sdWaits false in one_batch), so the retry gets no mayWait and
 * this must never be asked; check_1526_sd_only_waits.py covers the wait. */
static unsigned gSdMayWaitAsked;
static bool Streaming_SdMayWait(void) { gSdMayWaitAsked++; return false; }
static void Streaming_NoteSdWait(TickType_t t)                 { (void)t; }

#include "gen_1021_funcs.h"         /* the two helpers, verbatim */

/* One pass of streaming_Task(), from the sizing of the batch to its writes.
 * The sizes and hasSD are read before it, as the task does. -> packet size */
static size_t one_batch(bool sdLogging)
{
    StreamingRuntimeConfig *pRunTimeStreamConf = &gCfg;
    tBoardData boardData = { 0 }, *pBoardData = &boardData;
    NanopbFlagsArray nanopbFlag;
    size_t packetSize = 0;
    size_t usbSize  = CircularBuf_NumBytesFree(&gUsb.ring);
    size_t wifiSize = CircularBuf_NumBytesFree(&gWifi.ring);
    size_t sdSize   = CircularBuf_NumBytesFree(&gSd.ring);
    bool hasSD = sdLogging && sdSize >= 128;
    const bool sdWaits = false;     /* #1526: main's rule, see above */
#include "gen_1021_batch.h"
    ASSERT_EQ(gSdMayWaitAsked, 0);
    return packetSize;
}

/* ---- arrangement ----------------------------------------------------------- */
/* Three capacities, all different, so that a write site judged by another
 * ring's capacity is caught. 1,400 is the smallest legal WiFi ring. */
enum { USB_CAP = 4096, WIFI_CAP = 1400, SD_CAP = 2048 };

static void ring_init(Out *o, uint32_t size)
{
    memset(o, 0, sizeof *o);
    CircularBuf_InitExternal(&o->ring, NULL, o->mem, size);
    o->pool = size;
}
static void arrange(StreamingInterface iface)
{
    ring_init(&gUsb, USB_CAP);
    ring_init(&gWifi, WIFI_CAP);
    ring_init(&gSd, SD_CAP);
    /* JSON: it can still build a packet larger than a ring (see the top). */
    gCfg = (StreamingRuntimeConfig){ true, iface, Streaming_Json };
    gCsv = false;
    gChannelMappingDio = false;
    gPackSize = gPackLeft = 0;
    gMaxRoom = 0;
    memset(&gStreamStats, 0, sizeof gStreamStats);
    memset(gLogged, 0, sizeof gLogged);
    gUndeliverable[0] = '\0';
    gQuesBits = gSdDropped = gAbandoned = gTimeoutLogs = 0;
    gNow = 5000;
    gDrainPerTick = gStopAt = 0;
    gSdWholeSectors = false;
    gStopInEncoder = false;
    gMsgs = gNext = 0;
    /* The session latch, as streaming.c sets it at START: SD logging on, in
     * WRITE mode, and not a WiFi session. The tests below that log to SD
     * beside StreamingInterface_USB set it themselves. */
    gSdExpectedThisSession = (iface == StreamingInterface_SD ||
                              iface == StreamingInterface_UsbAndSd);
}
static size_t send(uint32_t len)
{
    gMsg[0] = len; gMsgs = 1; gNext = 0;
    return one_batch(gCfg.ActiveInterface >= StreamingInterface_SD);
}
/* send() with SD logging on whatever the interface: USB with SD logging is
 * StreamingInterface_USB, which send() would treat as no SD at all. */
static size_t send_logging(uint32_t len)
{
    gMsg[0] = len; gMsgs = 1; gNext = 0;
    return one_batch(true);
}
static void fill(Out *o, uint32_t n)
{
    static uint8_t old[8192];
    CircularBuf_AddBytes(&o->ring, old, n);
}
static uint32_t queued(Out *o)  { return CircularBuf_NumBytesAvailable(&o->ring); }
static uint32_t dropped(void)
{
    return gStreamStats.usbDroppedBytes + gStreamStats.wifiDroppedBytes + gSdDropped;
}

/* The three interfaces that use the blocking write. */
static const struct { StreamingInterface iface; Out *out; uint32_t cap, ques; int log; }
SOLO[] = {
    { StreamingInterface_USB,  &gUsb,  USB_CAP,  QUES_BIT_USB_OVERFLOW,  LOG_SESSION_USB_DROP },
    { StreamingInterface_WiFi, &gWifi, WIFI_CAP, QUES_BIT_WIFI_OVERFLOW, LOG_SESSION_WIFI_DROP },
    { StreamingInterface_SD,   &gSd,   SD_CAP,   QUES_BIT_SD_OVERFLOW,   LOG_SESSION_SD_DROP },
};
#define EACH_SOLO(i) for (size_t i = 0; i < sizeof SOLO / sizeof SOLO[0]; i++)

/* ---- the rule --------------------------------------------------------------- */

TEST(one_byte_over_the_capacity_is_given_up_at_once_and_counted)
{
    EACH_SOLO(i) {
        uint32_t len = SOLO[i].cap + 1u;
        char sizes[64];
        arrange(SOLO[i].iface);
        gDrainPerTick = 100;
        ASSERT_EQ(send(len), len);
        ASSERT_EQ(gNow, 5000);                  /* no tick passed */
        ASSERT_EQ(dropped(), len);              /* this packet, once */
        ASSERT_EQ(gQuesBits, SOLO[i].ques);
        ASSERT_EQ(queued(SOLO[i].out), 0);      /* no part of it was written */
        ASSERT_EQ(gLogged[SOLO[i].log], 1);
        ASSERT_EQ(gLogged[LOG_SESSION_XPORT_UNDELIVERABLE], 1);
        snprintf(sizes, sizeof sizes, "packet %u B exceeds smallest active ring %u B",
                 (unsigned)len, (unsigned)SOLO[i].cap);
        ASSERT_TRUE(strstr(gUndeliverable, sizes) != NULL);
        ASSERT_EQ(gTimeoutLogs, 0);
        ASSERT_EQ(gAbandoned, 0);
        /* and the next packet goes through */
        ASSERT_EQ(send(100), 100);
        ASSERT_EQ(queued(SOLO[i].out), 100);
        ASSERT_EQ(dropped(), len);
        ASSERT_EQ(gNow, 5000);
    }
}

TEST(exactly_the_capacity_is_written)
{
    EACH_SOLO(i) {
        arrange(SOLO[i].iface);
        ASSERT_EQ(send(SOLO[i].cap), SOLO[i].cap);
        ASSERT_EQ(gNow, 5000);
        ASSERT_EQ(queued(SOLO[i].out), SOLO[i].cap);
        ASSERT_EQ(dropped(), 0);
        ASSERT_EQ(gQuesBits, 0);
        ASSERT_EQ(gLogged[LOG_SESSION_XPORT_UNDELIVERABLE], 0);
    }
}

TEST(a_packet_that_fits_later_waits_and_is_written)
{
    EACH_SOLO(i) {
        arrange(SOLO[i].iface);
        /* 128 B free, the least that counts as a usable SD ring; it drains one
         * byte per tick, past the write's short first phases. */
        fill(SOLO[i].out, SOLO[i].cap - 128u);
        gDrainPerTick = 1;
        ASSERT_EQ(send(1000), 1000);
        ASSERT_EQ(gNow, 5000 + 1000 - 128);     /* until there is just room */
        ASSERT_TRUE(SOLO[i].out->refused > 0);
        ASSERT_EQ(queued(SOLO[i].out), SOLO[i].cap);
        ASSERT_EQ(dropped(), 0);
        ASSERT_EQ(gLogged[LOG_SESSION_XPORT_UNDELIVERABLE], 0);
    }
}

TEST(a_full_packet_waits_for_the_ring_to_empty)
{
    EACH_SOLO(i) {
        arrange(SOLO[i].iface);
        fill(SOLO[i].out, SOLO[i].cap - 128u);
        gDrainPerTick = 1;
        ASSERT_EQ(send(SOLO[i].cap), SOLO[i].cap);
        ASSERT_EQ(gNow, 5000 + SOLO[i].cap - 128);
        ASSERT_EQ(queued(SOLO[i].out), SOLO[i].cap);
        ASSERT_EQ(dropped(), 0);
    }
}

TEST(a_ring_that_never_drains_still_gets_the_full_wait)
{
    EACH_SOLO(i) {
        arrange(SOLO[i].iface);
        fill(SOLO[i].out, SOLO[i].cap - 128u);
        ASSERT_EQ(send(1000), 1000);
        ASSERT_TRUE(gNow - 5000 >= STREAM_WRITE_TIMEOUT_MS);
        ASSERT_EQ(dropped(), 1000);
        ASSERT_EQ(gTimeoutLogs, 1);
        ASSERT_EQ(gLogged[LOG_SESSION_XPORT_UNDELIVERABLE], 0);
    }
}

/* ---- around the rule -------------------------------------------------------- */

TEST(a_packet_abandoned_by_a_stop_is_not_counted_as_a_drop)
{
    EACH_SOLO(i) {
        arrange(SOLO[i].iface);
        gStopInEncoder = true;
        send(SOLO[i].cap + 1u);
        ASSERT_EQ(gNow, 5000);
        ASSERT_EQ(dropped(), 0);
        ASSERT_EQ(gQuesBits, 0);
        ASSERT_EQ(gAbandoned, 1);

        arrange(SOLO[i].iface);                 /* and one that was waiting */
        fill(SOLO[i].out, SOLO[i].cap - 128u);
        gStopAt = 5200;
        send(1000);
        ASSERT_EQ(gNow, 5200);
        ASSERT_EQ(dropped(), 0);
        ASSERT_EQ(gAbandoned, 1);
    }
}

TEST(an_appended_message_never_makes_the_packet_too_large)
{
    EACH_SOLO(i) {
        uint32_t first = SOLO[i].cap - STREAMING_BATCH_MIN_ROOM - 10u;
        arrange(SOLO[i].iface);
        gMsg[0] = first; gMsg[1] = sizeof gEncoderBuffer; gMsgs = 2;
        ASSERT_EQ(one_batch(SOLO[i].iface == StreamingInterface_SD), SOLO[i].cap);
        ASSERT_EQ(gNext, 2);                    /* the second one was appended */
        ASSERT_EQ(queued(SOLO[i].out), SOLO[i].cap);
        ASSERT_EQ(dropped(), 0);
        ASSERT_EQ(gNow, 5000);
    }
}

TEST(a_pool_figure_that_is_too_small_condemns_nothing)
{
    EACH_SOLO(i) {
        arrange(SOLO[i].iface);
        SOLO[i].out->pool = 500;                /* the ring itself is larger */
        ASSERT_EQ(send(1000), 1000);
        ASSERT_EQ(queued(SOLO[i].out), 1000);
        ASSERT_EQ(dropped(), 0);
        ASSERT_EQ(gLogged[LOG_SESSION_XPORT_UNDELIVERABLE], 0);
    }
}

TEST(with_two_outputs_each_ring_decides_for_itself)
{
    /* Fits USB, can never fit the SD ring: USB keeps it, SD counts it. */
    const StreamingInterface both[] = { StreamingInterface_UsbAndSd, StreamingInterface_USB };
    for (int i = 0; i < 2; i++) {               /* the second: SD logging beside USB */
        arrange(both[i]);
        gSdExpectedThisSession = true;          /* SD logging is on */
        gMsg[0] = SD_CAP + 1u; gMsgs = 1;
        ASSERT_EQ(one_batch(true), SD_CAP + 1u);
        ASSERT_EQ(gNow, 5000);
        ASSERT_EQ(queued(&gUsb), SD_CAP + 1u);
        ASSERT_EQ(gStreamStats.usbDroppedBytes, 0);
        ASSERT_EQ(queued(&gSd), 0);
        ASSERT_EQ(gSdDropped, SD_CAP + 1u);
        ASSERT_EQ(gLogged[LOG_SESSION_XPORT_UNDELIVERABLE], 1);
    }
}

TEST(a_usb_refusal_beside_sd_is_booked_after_sd_and_never_waits)
{
    /* #1425 (PR #1552): with SD in the session, USB never waits, and a packet
     * USB refuses is booked as a USB drop only once SD's outcome is known --
     * SD took it, or SD's loss of it was counted. A STOP that lands first
     * leaves it with neither output: discarded by the stop, not a USB loss. */
    const StreamingInterface both[] = { StreamingInterface_UsbAndSd, StreamingInterface_USB };
    for (int i = 0; i < 2; i++) {
        /* SD takes it. */
        arrange(both[i]);
        gSdExpectedThisSession = true;
        fill(&gUsb, USB_CAP - 500u);
        ASSERT_EQ(send_logging(1000), 1000);
        ASSERT_EQ(gNow, 5000);                  /* no wait on the full USB ring */
        ASSERT_EQ(queued(&gUsb), USB_CAP - 500u);
        ASSERT_EQ(queued(&gSd), 1000);
        ASSERT_EQ(gStreamStats.usbDroppedBytes, 1000);   /* once, not twice */
        ASSERT_TRUE((gQuesBits & QUES_BIT_USB_OVERFLOW) != 0u);
        ASSERT_EQ(gSdDropped, 0);
        ASSERT_EQ(gAbandoned, 0);

        /* SD's loss of it is counted: a USB drop as well. */
        arrange(both[i]);
        gSdExpectedThisSession = true;
        fill(&gUsb, USB_CAP - 500u);
        fill(&gSd, SD_CAP - 127u);              /* under 128 B: SD skips it */
        ASSERT_EQ(send_logging(1000), 1000);
        ASSERT_EQ(gNow, 5000);
        ASSERT_EQ(gStreamStats.usbDroppedBytes, 1000);
        ASSERT_EQ(gSdDropped, 1000);
        ASSERT_EQ(gAbandoned, 0);

        /* STOP lands first: SD neither takes it nor counts it, so USB's
         * refusal is not a loss and the packet is booked as abandoned. */
        arrange(both[i]);
        gSdExpectedThisSession = true;
        fill(&gUsb, USB_CAP - 500u);
        fill(&gSd, SD_CAP - 127u);
        gStopInEncoder = true;
        send_logging(1000);
        ASSERT_EQ(gNow, 5000);
        ASSERT_EQ(gStreamStats.usbDroppedBytes, 0);
        ASSERT_EQ(gQuesBits & QUES_BIT_USB_OVERFLOW, 0u);
        ASSERT_EQ(gSdDropped, 0);
        ASSERT_EQ(gAbandoned, 1);
    }
}

TEST(a_busy_second_ring_still_counts_as_the_smallest)
{
    /* Under 128 B free the SD write is skipped, but the ring is still active:
     * the skipped packet is counted, and the cause is still named. */
    arrange(StreamingInterface_UsbAndSd);
    fill(&gSd, SD_CAP - 127u);
    ASSERT_EQ(send(SD_CAP + 1u), SD_CAP + 1u);
    ASSERT_EQ(gNow, 5000);
    ASSERT_EQ(queued(&gUsb), SD_CAP + 1u);
    ASSERT_EQ(gSdDropped, SD_CAP + 1u);
    ASSERT_EQ(gLogged[LOG_SESSION_XPORT_UNDELIVERABLE], 1);
}

TEST(an_unknown_capacity_condemns_nothing)
{
    arrange(StreamingInterface_USB);
    ASSERT_EQ(Streaming_WriteWithRetry(Streaming_UsbWrite, buffer, 1000, 0, NULL), 1000);
    ASSERT_EQ(queued(&gUsb), 1000);
}

/* ---- #1568: the protobuf encode is bounded by the smallest ring ------------- */
/* 80 messages of 19 B: one analog channel and a digital value per tick, after
 * an 80 ms stall at 1 kHz -- 1,520 B, more than a 1,400 B WiFi ring. */
enum { PB_MSG = 19, PB_BACKLOG = 80 };
static void backlog(uint32_t n) { gPackSize = PB_MSG; gPackLeft = n; }

TEST(a_protobuf_backlog_larger_than_the_ring_is_bounded_not_dropped)
{
    size_t first, second;
    arrange(StreamingInterface_WiFi);
    gCfg.Encoding = Streaming_ProtoBuffer;
    backlog(PB_BACKLOG);
    first = one_batch(false);
    ASSERT_TRUE(first > 0 && first <= WIFI_CAP);       /* main: 1,520, dropped */
    ASSERT_EQ(first % PB_MSG, 0);                      /* whole messages */
    ASSERT_EQ(dropped(), 0);
    ASSERT_EQ(gLogged[LOG_SESSION_XPORT_UNDELIVERABLE], 0);
    ASSERT_EQ(queued(&gWifi), first);
    ASSERT_TRUE(gPackLeft > 0);                        /* the rest waits */
    drain(&gWifi, WIFI_CAP);
    second = one_batch(false);
    ASSERT_EQ(first + second, PB_BACKLOG * PB_MSG);    /* every message */
    ASSERT_EQ(gPackLeft, 0);
    ASSERT_EQ(dropped(), 0);
}

TEST(json_and_csv_are_not_bounded_and_stay_open_on_1568)
{
    for (int csv = 0; csv <= 1; csv++) {
        arrange(StreamingInterface_WiFi);
        gCsv = (csv != 0);
        if (gCsv) {
            /* CSV as the firmware sees it: not Streaming_Json, and
             * Streaming_EncodingIsCsv() says so -- so the JSON test alone
             * does not exclude it. */
            gCfg.Encoding = 99;
        }
        backlog(PB_BACKLOG);
        ASSERT_EQ(one_batch(false), PB_BACKLOG * PB_MSG);
        ASSERT_EQ(gMaxRoom, sizeof gEncoderBuffer);    /* the whole buffer */
        ASSERT_EQ(dropped(), PB_BACKLOG * PB_MSG);     /* #1021: given up */
        ASSERT_EQ(gLogged[LOG_SESSION_XPORT_UNDELIVERABLE], 1);
    }
}

/* #1567: the fast path pairs each digital sample by stamp, so a session
 * streaming the digital port is bounded like any other (fw#1573 excluded it
 * while pairing was positional). This is fw#1571 audit r2's case: an 80-tick
 * paired backlog of 1,520 B on a 1,400 B WiFi ring, once refused whole. */
TEST(a_session_streaming_the_digital_port_is_bounded_once_pairing_is_by_stamp)
{
    size_t first, second;
    arrange(StreamingInterface_WiFi);
    gCfg.Encoding = Streaming_ProtoBuffer;
    gChannelMappingDio = true;
    backlog(PB_BACKLOG);
    first = one_batch(false);
    ASSERT_TRUE(first > 0 && first <= WIFI_CAP);
    ASSERT_EQ(dropped(), 0);
    drain(&gWifi, WIFI_CAP);
    second = one_batch(false);
    ASSERT_EQ(first + second, PB_BACKLOG * PB_MSG);    /* every message */
    ASSERT_EQ(dropped(), 0);
}

TEST(a_ring_below_the_1024_floor_is_not_used_as_the_bound)
{
    arrange(StreamingInterface_WiFi);
    ring_init(&gWifi, 512);                            /* below MIN_ROOM */
    gCfg.Encoding = Streaming_ProtoBuffer;
    backlog(PB_BACKLOG);
    ASSERT_EQ(gMaxRoom, 0);
    ASSERT_EQ(one_batch(false), PB_BACKLOG * PB_MSG);
    ASSERT_EQ(gMaxRoom, sizeof gEncoderBuffer);        /* unbounded, as before */
    ASSERT_EQ(dropped(), PB_BACKLOG * PB_MSG);
}

TEST(a_ring_larger_than_the_encoder_buffer_never_widens_the_room)
{
    arrange(StreamingInterface_USB);
    ring_init(&gUsb, sizeof gEncoderBuffer);           /* 8 KB really */
    gUsb.pool = 4u * sizeof gEncoderBuffer;            /* reported 32 KB */
    gCfg.Encoding = Streaming_ProtoBuffer;
    backlog(1000);
    (void)one_batch(false);
    ASSERT_TRUE(gMaxRoom <= sizeof gEncoderBuffer);
    ASSERT_EQ(dropped(), 0);
}

/* fw#1573 audits r2, r3: a session that writes the SD ring is not bounded.
 * The SD manager drains whole sectors only (a sub-sector tail stays while the
 * encoder waits), and an iteration finding under 128 B free sheds its batch;
 * splitting a backlog one write used to hold would lose data there. The r3
 * case: a 4,096 B ring with 510 B left in it and 350 messages of 10 B -- main
 * writes all 3,500 B at once into the 3,586 B free. */
TEST(a_session_writing_sd_is_not_bounded_and_keeps_main_behaviour)
{
    const StreamingInterface ifs[] = { StreamingInterface_SD,
                                       StreamingInterface_UsbAndSd };
    for (int i = 0; i < 2; i++) {
        arrange(ifs[i]);
        ring_init(&gSd, 4096u);
        gCfg.Encoding = Streaming_ProtoBuffer;
        gSdWholeSectors = true;
        fill(&gSd, 510u);
        gPackSize = 10u; gPackLeft = 350u;
        ASSERT_EQ(one_batch(true), 3500u);
        ASSERT_EQ(gMaxRoom, sizeof gEncoderBuffer);    /* the whole buffer */
        ASSERT_EQ(gPackLeft, 0);
        ASSERT_EQ(queued(&gSd), 510u + 3500u);         /* one write, no loss */
        ASSERT_EQ(dropped(), 0);
    }
}

/* SD logging beside USB: the session latch alone excludes it, so a ring
 * momentarily under 128 B free (hasSD false) does not switch the bound on. */
TEST(sd_logging_beside_usb_is_not_bounded_even_when_sd_is_full)
{
    arrange(StreamingInterface_USB);
    ring_init(&gUsb, 2048u);
    gSdExpectedThisSession = true;
    gCfg.Encoding = Streaming_ProtoBuffer;
    fill(&gSd, SD_CAP - 64u);                          /* hasSD false */
    backlog(PB_BACKLOG);
    (void)one_batch(true);
    ASSERT_EQ(gMaxRoom, sizeof gEncoderBuffer);
}

/* The SD interfaces alone exclude it too: latch off, ring momentarily under
 * 128 B free (hasSD false), so only the interface says SD is in the session. */
TEST(an_sd_interface_is_not_bounded_even_with_the_latch_off)
{
    const StreamingInterface ifs[] = { StreamingInterface_SD,
                                       StreamingInterface_UsbAndSd };
    for (int i = 0; i < 2; i++) {
        arrange(ifs[i]);
        gSdExpectedThisSession = false;
        gCfg.Encoding = Streaming_ProtoBuffer;
        fill(&gSd, SD_CAP - 64u);                      /* hasSD false */
        backlog(PB_BACKLOG);
        (void)one_batch(true);
        ASSERT_EQ(gMaxRoom, sizeof gEncoderBuffer);
    }
}

/* And the live hasSD alone: SD logging switched on after START, so the latch
 * is off on a USB session but this iteration writes SD. */
TEST(a_live_sd_write_is_not_bounded_with_the_latch_off)
{
    arrange(StreamingInterface_USB);
    ring_init(&gUsb, 2048u);
    gSdExpectedThisSession = false;
    gCfg.Encoding = Streaming_ProtoBuffer;
    backlog(PB_BACKLOG);
    (void)one_batch(true);                             /* hasSD true */
    ASSERT_EQ(gMaxRoom, sizeof gEncoderBuffer);
}

int main(void)
{
    printf("\n== #1021: a packet no ring can hold ==\n");
    RUN(one_byte_over_the_capacity_is_given_up_at_once_and_counted);
    RUN(exactly_the_capacity_is_written);
    RUN(a_packet_that_fits_later_waits_and_is_written);
    RUN(a_full_packet_waits_for_the_ring_to_empty);
    RUN(a_ring_that_never_drains_still_gets_the_full_wait);
    RUN(a_packet_abandoned_by_a_stop_is_not_counted_as_a_drop);
    RUN(an_appended_message_never_makes_the_packet_too_large);
    RUN(a_pool_figure_that_is_too_small_condemns_nothing);
    RUN(with_two_outputs_each_ring_decides_for_itself);
    RUN(a_usb_refusal_beside_sd_is_booked_after_sd_and_never_waits);
    RUN(a_busy_second_ring_still_counts_as_the_smallest);
    RUN(an_unknown_capacity_condemns_nothing);
    printf("\n== #1568: the protobuf encode is bounded by the smallest ring ==\n");
    RUN(a_protobuf_backlog_larger_than_the_ring_is_bounded_not_dropped);
    RUN(json_and_csv_are_not_bounded_and_stay_open_on_1568);
    RUN(a_session_streaming_the_digital_port_is_bounded_once_pairing_is_by_stamp);
    RUN(a_ring_below_the_1024_floor_is_not_used_as_the_bound);
    RUN(a_ring_larger_than_the_encoder_buffer_never_widens_the_room);
    RUN(a_session_writing_sd_is_not_bounded_and_keeps_main_behaviour);
    RUN(sd_logging_beside_usb_is_not_bounded_even_when_sd_is_full);
    RUN(an_sd_interface_is_not_bounded_even_with_the_latch_off);
    RUN(a_live_sd_write_is_not_bounded_with_the_latch_off);
    return TEST_SUMMARY();
}
