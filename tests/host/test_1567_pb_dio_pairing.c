/* ==========================================================================
 * #1567: in protobuf streaming, each digital value must go out with the
 * analog sample set of the tick it was sampled in -- also after a backlog.
 *
 * THE DEFECT (V, NanoPB_Encoder.c, Nanopb_EncodeStreamingFast)
 *
 * The encoder pops ONE digital sample per call, before its loop. The loop
 * then drains the analog queue, one message per sample set, and the digital
 * sample rides in the FIRST message only ("Include DIO in the first AIN
 * message only"). A call that drains N analog sample sets therefore takes N
 * analog sets and one digital sample: the digital queue falls behind, and
 * from then on every digital value rides in a LATER tick's message, with
 * that tick's timestamp.
 *
 * WHAT A TICK PRODUCES (V, streaming.c, _Streaming_Deferred_Interrupt_Task)
 *
 * One pass of the deferred tick publishes one analog sample set
 * (AInSampleList_PushBack, Timestamp = the tick's trigStamp) and, with the
 * digital port streaming, one digital sample (DIO_StreamingTrigger ->
 * DIOSampleList_PushBack). The digital sample's Timestamp is the timer read
 * inside DIO_ReadSampleByMask -- later than trigStamp, and under deferred-
 * task lag possibly later than the NEXT tick's trigStamp -- so the two are
 * paired by the tick that produced them, not by comparing timestamps. That
 * is what this test models: tick k queues analog set k (Timestamp T_k) and
 * digital sample k (Timestamp T_k + DIO_LAG). The CSV encoder already pairs
 * the two queues one to one (csv_encoder.c).
 *
 * HOW IT IS TESTED
 *
 * The Makefile splices the REAL Nanopb_EncodeStreamingFast,
 * encode_streaming_msg_delimited, encode_streaming_fields and the
 * STREAMING_MSG_MAX_SIZE block out of NanoPB_Encoder.c, and links them with
 * the REAL nanopb and the REAL generated DaqifiOutMessage.pb.c. Only the two
 * sample queues, the board configuration and the stats hooks are stubbed
 * here. Every message the encoder writes is decoded with the generated
 * decoder and checked for its timestamp and digital value.
 *
 * On main the backlog cases FAIL (the second message carries no digital
 * value, and a later call pairs digital value 2 with tick 3); the
 * no-backlog control PASSES, which shows the harness pairs correctly when
 * the encoder keeps up.
 * ========================================================================== */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "test_framework.h"

#include "libraries/nanopb/pb_encode.h"
#include "libraries/nanopb/pb_decode.h"
#include "DaqifiOutMessage.pb.h"

/* ---- what the spliced code needs from the firmware ----------------------- */

#define LOG_I(...)              ((void)0)
#define LOG_E(...)              ((void)0)
#define LOG_E_SESSION(bit, ...) ((void)0)

#define MAX_AIN_PUBLIC_CHANNELS 16      /* AInConfig.h */
#define MAX_DIO_CHANNEL         16      /* DIOConfig.h */
#define BOARDCONFIG_ALL_CONFIG           0
#define BOARDRUNTIMECONFIG_DIO_CHANNELS  1

/* DIOSample.h, AInSample.h, ArrayWrapper.h: the fields the encoder reads,
 * same names and types. */
typedef struct {
    uint32_t Timestamp;
    uint16_t Mask;
    uint8_t  statsEpoch;
    uint32_t Values;
} DIOSample;
typedef struct { uint8_t _unused; } DIOSampleList;
typedef struct {
    uint32_t Timestamp;
    uint16_t validMask;
    uint8_t  channelCount;
    uint8_t  statsEpoch;
    uint32_t Values[MAX_AIN_PUBLIC_CHANNELS];
} AInPublicSampleList_t;
typedef struct { size_t Size; uint8_t Data[65]; } NanopbFlagsArray;
typedef struct {
    DIOSampleList DIOSamples;
    uint32_t StreamTrigStamp;
} tBoardData;
typedef struct { struct { size_t Size; } DIOChannels; } tBoardConfig;
typedef struct { bool IsInput; } DIORuntimeConfig;
typedef struct { size_t Size; DIORuntimeConfig Data[MAX_DIO_CHANNEL]; } DIORuntimeArray;

static tBoardConfig gCfg = { { MAX_DIO_CHANNEL } };
static DIORuntimeArray gDioRt = { MAX_DIO_CHANNEL, { { false } } };

static const tBoardConfig* BoardConfig_Get(int what, int idx)
{
    (void)what; (void)idx;
    return &gCfg;
}

static void* BoardRunTimeConfig_Get(int what)
{
    (void)what;
    return &gDioRt;
}

/* The two queues: FIFOs filled by tick(), drained by the encoder. */
#define QCAP 64
static AInPublicSampleList_t gAin[QCAP];
static size_t gAinHead, gAinTail;
static DIOSample gDio[QCAP];
static size_t gDioHead, gDioTail;

static uint32_t AInSampleList_Size(void) { return (uint32_t)(gAinTail - gAinHead); }

static bool AInSampleList_PopFront(AInPublicSampleList_t** out)
{
    if (gAinHead == gAinTail) return false;
    *out = &gAin[gAinHead++ % QCAP];
    return true;
}

static void AInSampleList_FreeToPool(AInPublicSampleList_t* p) { (void)p; }

static bool DIOSampleList_PopFront(DIOSampleList* list, DIOSample* out)
{
    (void)list;
    if (gDioHead == gDioTail) return false;
    *out = gDio[gDioHead++ % QCAP];
    return true;
}

static void Streaming_NoteAinEncoded(uint8_t e) { (void)e; }
static void Streaming_NoteDioEncoded(uint8_t e) { (void)e; }
static void Streaming_ReportEncoderSampleLoss(uint32_t n) { (void)n; }

/* Spliced verbatim from NanoPB_Encoder.c by the Makefile. */
#include "gen_1567_defs.h"
#include "gen_1567_fns.h"

/* ---- the model ---------------------------------------------------------- */

#define TICK_PERIOD 1000u
#define DIO_LAG     7u      /* the digital read follows the tick's trigStamp */

static tBoardData gBoard;
static uint32_t gTick;

static void reset(void)
{
    gAinHead = gAinTail = gDioHead = gDioTail = 0;
    gTick = 0;
    memset(&gBoard, 0, sizeof gBoard);
}

static uint32_t tick_stamp(uint32_t k) { return (k + 1u) * TICK_PERIOD; }
static uint32_t dio_value(uint32_t k) { return 1u << (k % 16u); }

/* One deferred tick: its analog set (one channel, or none in a digital-only
 * session) and its digital sample. */
static void tick(bool withAnalog)
{
    AInPublicSampleList_t* a = &gAin[gAinTail++ % QCAP];
    memset(a, 0, sizeof *a);
    a->Timestamp = tick_stamp(gTick);
    if (withAnalog) {
        a->channelCount = 1;
        a->validMask = 1;
        a->Values[0] = 100u + gTick;
    }
    DIOSample* d = &gDio[gDioTail++ % QCAP];
    memset(d, 0, sizeof *d);
    d->Timestamp = tick_stamp(gTick) + DIO_LAG;
    d->Mask = 0xFFFF;
    d->Values = dio_value(gTick);
    gTick++;
}

static NanopbFlagsArray flags(bool withAnalog)
{
    NanopbFlagsArray f = { 0, { 0 } };
    f.Data[f.Size++] = DaqifiOutMessage_msg_time_stamp_tag;
    if (withAnalog) f.Data[f.Size++] = DaqifiOutMessage_analog_in_data_tag;
    f.Data[f.Size++] = DaqifiOutMessage_digital_data_tag;
    f.Data[f.Size++] = DaqifiOutMessage_digital_port_dir_tag;
    return f;
}

/* What a client reads: per message, its timestamp and digital value. */
typedef struct { uint32_t ts; bool hasDio; uint32_t dio; } Msg;
static Msg gMsgs[QCAP];
static size_t gMsgCount;

static void encode_and_decode(bool withAnalog)
{
    static uint8_t buf[8192];
    NanopbFlagsArray f = flags(withAnalog);
    size_t n = Nanopb_EncodeStreamingFast(&gBoard, &f, buf, sizeof buf);
    pb_istream_t s = pb_istream_from_buffer(buf, n);
    while (s.bytes_left > 0) {
        DaqifiOutMessage m = DaqifiOutMessage_init_zero;
        ASSERT_TRUE(pb_decode_ex(&s, DaqifiOutMessage_fields, &m,
                                 PB_DECODE_DELIMITED));
        Msg* out = &gMsgs[gMsgCount++];
        out->ts = m.msg_time_stamp;
        out->hasDio = m.digital_data.size > 0;
        out->dio = 0;
        for (size_t i = 0; i < m.digital_data.size && i < 4; i++) {
            out->dio |= (uint32_t)m.digital_data.bytes[i] << (8 * i);
        }
    }
}

/* Every analog message carries the digital value of its own tick. */
static void assert_each_message_has_its_ticks_dio(void)
{
    for (size_t i = 0; i < gMsgCount; i++) {
        uint32_t k = gMsgs[i].ts / TICK_PERIOD - 1u;
        ASSERT_EQ(gMsgs[i].ts, tick_stamp(k));
        ASSERT_TRUE(gMsgs[i].hasDio);
        ASSERT_EQ(gMsgs[i].dio, dio_value(k));
    }
}

/* ---- cases -------------------------------------------------------------- */

TEST(control_one_tick_per_call_pairs_each_dio_with_its_tick)
{
    reset(); gMsgCount = 0;
    for (int i = 0; i < 4; i++) {
        tick(true);
        encode_and_decode(true);
    }
    ASSERT_EQ(gMsgCount, (size_t)4);
    assert_each_message_has_its_ticks_dio();
}

TEST(a_backlog_drained_in_one_call_pairs_each_dio_with_its_tick)
{
    reset(); gMsgCount = 0;
    for (int i = 0; i < 3; i++) tick(true);
    encode_and_decode(true);
    ASSERT_EQ(gMsgCount, (size_t)3);
    assert_each_message_has_its_ticks_dio();
    ASSERT_EQ(gDioTail - gDioHead, (size_t)0);   /* nothing left behind */
}

TEST(after_a_backlog_later_ticks_keep_their_own_dio)
{
    reset(); gMsgCount = 0;
    tick(true); tick(true);
    encode_and_decode(true);                     /* drains 2 ticks */
    tick(true);
    encode_and_decode(true);                     /* then 1 more */
    ASSERT_EQ(gMsgCount, (size_t)3);
    assert_each_message_has_its_ticks_dio();
}

TEST(a_digital_only_backlog_sends_every_dio_once_in_order)
{
    reset(); gMsgCount = 0;
    for (int i = 0; i < 3; i++) tick(false);
    encode_and_decode(true);    /* the session still enqueues empty analog sets */
    ASSERT_EQ(gMsgCount, (size_t)3);
    for (uint32_t k = 0; k < 3 && k < gMsgCount; k++) {
        ASSERT_TRUE(gMsgs[k].hasDio);
        ASSERT_EQ(gMsgs[k].dio, dio_value(k));
        /* the tick's stamp or the digital read's own: either is that tick */
        ASSERT_TRUE(gMsgs[k].ts == tick_stamp(k) ||
                    gMsgs[k].ts == tick_stamp(k) + DIO_LAG);
    }
}

int main(void)
{
    printf("#1567 -- PB: digital values keep their tick after a backlog\n");
    printf("------------------------------------------------------------\n");
    RUN(control_one_tick_per_call_pairs_each_dio_with_its_tick);
    RUN(a_backlog_drained_in_one_call_pairs_each_dio_with_its_tick);
    RUN(after_a_backlog_later_ticks_keep_their_own_dio);
    RUN(a_digital_only_backlog_sends_every_dio_once_in_order);
    return TEST_SUMMARY();
}
