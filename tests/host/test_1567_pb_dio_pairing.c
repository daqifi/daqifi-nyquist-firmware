/* ==========================================================================
 * #1567: in protobuf streaming, each digital value must go out with the
 * timestamp of the tick it was sampled in -- also after a backlog, and also
 * when either sample queue dropped something.
 *
 * THE DEFECT (V, NanoPB_Encoder.c on main, Nanopb_EncodeStreamingFast)
 *
 * The encoder popped ONE digital sample per call, before its loop, and put
 * it in the call's FIRST analog message only. A call that drained N analog
 * sets took one digital sample, so the digital queue fell behind and every
 * later digital value rode in a later tick's message, with that tick's
 * timestamp.
 *
 * THE FIX, AND WHAT A TICK PRODUCES
 *
 * One pass of the deferred tick (streaming.c) queues the tick's analog set,
 * stamped trigStamp, then its digital sample (DIO_StreamingTrigger), stamped
 * with the same trigStamp -- and only if the set was queued: a tick is queued
 * whole or not at all. So a queued digital sample always has its set queued
 * ahead of it, and the encoder pairs the front set with the front digital
 * sample when their stamps are equal; otherwise that set's digital sample was
 * dropped and the set goes out without one. A digital sample with no set (a
 * digital-only tick's empty set, or one left after STOP flushed the analog
 * queue) goes out alone with its own stamp, one per call. The Makefile pins
 * the producer side because this test models it.
 *
 * HOW IT IS TESTED
 *
 * The Makefile splices the REAL Nanopb_EncodeStreamingFast and its helpers
 * (encode_streaming_fields, encode_streaming_msg_delimited,
 * encode_dio_standalone) and the STREAMING_MSG_MAX_SIZE
 * block out of NanoPB_Encoder.c, and links them with the REAL nanopb and the
 * REAL generated DaqifiOutMessage.pb.c. Only the two sample queues, the board
 * configuration and the stats hooks are stubbed. Every message is decoded
 * with the generated decoder, and the checks are on what a client receives:
 *   - every message's digital value is the one sampled at its timestamp;
 *   - every analog set and every digital sample arrives exactly once;
 *   - stamps never go backwards.
 *
 * On main the backlog cases FAIL; the one-tick-per-call control passes.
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

/* The two queues: FIFOs filled by the model, drained by the encoder. */
#define QCAP 256
static AInPublicSampleList_t gAin[QCAP];
static size_t gAinHead, gAinTail;
static DIOSample gDio[QCAP];
static size_t gDioHead, gDioTail;

/* Set by a case: the producer runs one whole tick just as the encoder peeks
 * the analog (or digital) queue for the Nth time. The producer is a
 * higher-priority task, so it can land between any two encoder steps, but it
 * always runs a whole tick. */
static int gTickAtSetPeek, gTickAtDioPeek;
static void tick(void);

static uint32_t AInSampleList_Size(void) { return (uint32_t)(gAinTail - gAinHead); }

static bool AInSampleList_PeekFront(AInPublicSampleList_t** out)
{
    if (gTickAtSetPeek > 0 && --gTickAtSetPeek == 0) tick();
    if (gAinHead == gAinTail) return false;
    *out = &gAin[gAinHead % QCAP];
    return true;
}

static bool AInSampleList_PopFront(AInPublicSampleList_t** out)
{
    if (gAinHead == gAinTail) return false;
    *out = &gAin[gAinHead++ % QCAP];
    return true;
}

static void AInSampleList_FreeToPool(AInPublicSampleList_t* p) { (void)p; }

static bool DIOSampleList_PeekFront(DIOSampleList* list, DIOSample* out)
{
    (void)list;
    if (gTickAtDioPeek > 0 && --gTickAtDioPeek == 0) tick();
    if (gDioHead == gDioTail) return false;
    *out = gDio[gDioHead % QCAP];
    return true;
}

static bool DIOSampleList_PopFront(DIOSampleList* list, DIOSample* out)
{
    (void)list;
    if (gDioHead == gDioTail) return false;
    *out = gDio[gDioHead++ % QCAP];
    return true;
}

static unsigned gLoss;
static void Streaming_NoteAinEncoded(uint8_t e) { (void)e; }
static void Streaming_NoteDioEncoded(uint8_t e) { (void)e; }
static void Streaming_ReportEncoderSampleLoss(uint32_t n) { gLoss += n; }

/* Spliced verbatim from NanoPB_Encoder.c by the Makefile. */
#include "gen_1567_defs.h"
#include "gen_1567_fns.h"

/* ---- the model ---------------------------------------------------------- */

#define TICK_PERIOD 1000u
#define ENC_BUF     16384u

static tBoardData gBoard;
static uint32_t gTick;
static uint32_t gBase;          /* stamps start here; near 2^32 to test wrap */

static uint32_t tick_stamp(uint32_t k) { return gBase + (k + 1u) * TICK_PERIOD; }
static uint32_t tick_of(uint32_t ts) { return (ts - gBase) / TICK_PERIOD - 1u; }
static uint32_t dio_value(uint32_t k) { return 0x8000u | (k & 0x7FFFu); }

/* What a client reads: per message, its stamp, analog value, digital value. */
typedef struct { uint32_t ts; bool hasAin; uint32_t ain; bool hasDio; uint32_t dio; } Msg;
#define MSGCAP 1024
static Msg gMsgs[MSGCAP];
static size_t gMsgCount;

/* What the producer queued, to check against. */
static bool gAinQueued[MSGCAP], gDioQueued[MSGCAP];

static void reset(uint32_t base)
{
    gAinHead = gAinTail = gDioHead = gDioTail = 0;
    gTick = 0;
    gBase = base;
    gMsgCount = 0;
    gLoss = 0;
    gTickAtSetPeek = gTickAtDioPeek = 0;
    memset(&gBoard, 0, sizeof gBoard);
    memset(gAinQueued, 0, sizeof gAinQueued);
    memset(gDioQueued, 0, sizeof gDioQueued);
}

/* A tick's analog set (one channel, or none in a digital-only session) and
 * its digital sample, both stamped with the tick's stamp. */
static void push_ain(uint32_t k, bool withAnalog)
{
    AInPublicSampleList_t* a = &gAin[gAinTail++ % QCAP];
    memset(a, 0, sizeof *a);
    a->Timestamp = tick_stamp(k);
    if (withAnalog) {
        a->channelCount = 1;
        a->validMask = 1;
        a->Values[0] = 100u + k;
        gAinQueued[k] = true;
    }
}

static void push_dio(uint32_t k)
{
    DIOSample* d = &gDio[gDioTail++ % QCAP];
    memset(d, 0, sizeof *d);
    d->Timestamp = tick_stamp(k);
    d->Mask = 0xFFFF;
    d->Values = dio_value(k);
    gDioQueued[k] = true;
}

/* One deferred tick: analog set first, then the digital sample, as
 * streaming.c queues them. Either push can fail, as the real queues' can; a
 * tick whose set is not queued queues no digital sample (tickStamp stays 0,
 * and DIO_StreamingTrigger skips its push). */
static void tick_ex(bool withAnalog, bool ainDropped, bool dioDropped)
{
    if (!ainDropped) push_ain(gTick, withAnalog);
    if (!ainDropped && !dioDropped) push_dio(gTick);
    gTick++;
}

static void tick(void) { tick_ex(true, false, false); }

static NanopbFlagsArray flags(bool withAnalog)
{
    NanopbFlagsArray f = { 0, { 0 } };
    f.Data[f.Size++] = DaqifiOutMessage_msg_time_stamp_tag;
    if (withAnalog) f.Data[f.Size++] = DaqifiOutMessage_analog_in_data_tag;
    f.Data[f.Size++] = DaqifiOutMessage_digital_data_tag;
    f.Data[f.Size++] = DaqifiOutMessage_digital_port_dir_tag;
    return f;
}

/* One encoder call with `room` bytes and the given analog flag. */
static size_t encode_with(size_t room, bool analogFlag)
{
    static uint8_t buf[ENC_BUF];
    NanopbFlagsArray f = flags(analogFlag);
    size_t n = Nanopb_EncodeStreamingFast(&gBoard, &f, buf, room);
    pb_istream_t s = pb_istream_from_buffer(buf, n);
    while (s.bytes_left > 0 && gMsgCount < MSGCAP) {
        DaqifiOutMessage m = DaqifiOutMessage_init_zero;
        if (!pb_decode_ex(&s, DaqifiOutMessage_fields, &m, PB_DECODE_DELIMITED)) {
            ASSERT_TRUE(false);
            break;
        }
        Msg* out = &gMsgs[gMsgCount++];
        out->ts = m.msg_time_stamp;
        out->hasAin = m.analog_in_data_count > 0;
        out->ain = out->hasAin ? (uint32_t)m.analog_in_data[0] : 0u;
        out->hasDio = m.digital_data.size > 0;
        out->dio = 0;
        for (size_t i = 0; i < m.digital_data.size && i < 4; i++) {
            out->dio |= (uint32_t)m.digital_data.bytes[i] << (8 * i);
        }
    }
    return n;
}

/* Flags as streaming.c sets them: the analog flag only while the analog
 * queue is not empty. */
static size_t encode_room(size_t room) { return encode_with(room, gAinHead != gAinTail); }

static void encode(void) { (void)encode_room(ENC_BUF); }

/* Drain both queues the way streaming_Task's batch loop does: calls until
 * both are empty or a call writes nothing. */
static void drain(void)
{
    for (int i = 0; i < 1000 && (gAinHead != gAinTail || gDioHead != gDioTail); i++) {
        if (encode_room(ENC_BUF) == 0) break;
    }
}

/* Every message carries its own tick's values; every queued sample arrives
 * exactly once; stamps never go backwards; nothing was booked as lost. */
static void check_stream(void)
{
    static unsigned ainSeen[MSGCAP], dioSeen[MSGCAP];
    memset(ainSeen, 0, sizeof ainSeen);
    memset(dioSeen, 0, sizeof dioSeen);
    for (size_t i = 0; i < gMsgCount; i++) {
        uint32_t k = tick_of(gMsgs[i].ts);
        ASSERT_TRUE(k < gTick);
        if (k >= gTick || k >= MSGCAP) continue;
        ASSERT_EQ(gMsgs[i].ts, tick_stamp(k));
        if (gMsgs[i].hasAin) {
            ASSERT_EQ(gMsgs[i].ain, 100u + k);
            ainSeen[k]++;
        }
        if (gMsgs[i].hasDio) {
            ASSERT_EQ(gMsgs[i].dio, dio_value(k));
            dioSeen[k]++;
        }
        if (i > 0) {
            ASSERT_TRUE((int32_t)(gMsgs[i].ts - gMsgs[i - 1].ts) >= 0);
        }
    }
    for (uint32_t k = 0; k < gTick && k < MSGCAP; k++) {
        ASSERT_EQ(ainSeen[k], gAinQueued[k] ? 1u : 0u);
        ASSERT_EQ(dioSeen[k], gDioQueued[k] ? 1u : 0u);
    }
    ASSERT_EQ(gAinHead, gAinTail);
    ASSERT_EQ(gDioHead, gDioTail);
    ASSERT_EQ(gLoss, 0u);
}

/* Messages that carry both an analog and a digital value. */
static size_t paired(void)
{
    size_t n = 0;
    for (size_t i = 0; i < gMsgCount; i++) n += gMsgs[i].hasAin && gMsgs[i].hasDio;
    return n;
}

/* ---- cases -------------------------------------------------------------- */

TEST(control_one_tick_per_call)
{
    reset(0);
    for (int i = 0; i < 4; i++) { tick(); encode(); }
    ASSERT_EQ(gMsgCount, (size_t)4);
    ASSERT_EQ(paired(), (size_t)4);
    check_stream();
}

TEST(a_backlog_drained_in_one_call)
{
    reset(0);
    for (int i = 0; i < 3; i++) tick();
    encode();
    ASSERT_EQ(gMsgCount, (size_t)3);
    ASSERT_EQ(paired(), (size_t)3);
    check_stream();
}

TEST(after_a_backlog_later_ticks_keep_their_own_dio)
{
    reset(0);
    tick(); tick();
    encode();
    tick();
    encode();
    ASSERT_EQ(paired(), (size_t)3);
    check_stream();
}

/* A digital-only session queues an empty set per tick: each digital sample
 * goes out alone, ONE per call, as on main -- a backlog of them in one call
 * could build a packet larger than the smallest transport ring, which is then
 * refused whole (audit round 1). */
TEST(a_digital_only_backlog_one_message_per_call)
{
    reset(0);
    for (int i = 0; i < 100; i++) tick_ex(false, false, false);
    encode();
    ASSERT_EQ(gMsgCount, (size_t)1);
    drain();
    ASSERT_EQ(gMsgCount, (size_t)100);
    ASSERT_EQ(paired(), (size_t)0);
    check_stream();
}

/* Each call is limited by room and new ticks arrive between calls (the
 * batch-loop cap of #1566's host model): a digital backlog outlasting one
 * call must not be paired with newer sets. */
TEST(a_backlog_spread_over_room_limited_calls)
{
    reset(0);
    for (int i = 0; i < 40; i++) tick();
    for (int i = 0; i < 60; i++) {
        (void)encode_room(3 * STREAMING_MSG_MAX_SIZE);
        tick();
    }
    drain();
    ASSERT_EQ(paired(), (size_t)gTick);
    check_stream();
}

/* The digital queue (256) fills before the analog one (~1100): those ticks
 * keep their analog set and lose their digital sample. */
TEST(digital_drops_leave_their_sets_without_a_digital_value)
{
    reset(0);
    for (int i = 0; i < 10; i++) tick();
    for (int i = 0; i < 5; i++) tick_ex(true, false, true);
    for (int i = 0; i < 10; i++) tick();
    drain();
    ASSERT_EQ(gMsgCount, (size_t)25);
    ASSERT_EQ(paired(), (size_t)20);
    check_stream();
}

/* An analog push fails: the whole tick is dropped (its digital sample is not
 * queued either), and the ticks around it pair normally. */
TEST(a_dropped_set_drops_its_tick_whole)
{
    reset(0);
    tick(); tick();
    tick_ex(true, true, false);
    tick_ex(true, true, false);
    tick(); tick();
    drain();
    ASSERT_EQ(gMsgCount, (size_t)4);
    ASSERT_EQ(paired(), (size_t)4);
    check_stream();
}

/* STOP flushed the analog queue and left a digital sample behind: no set will
 * claim it, so it goes out alone, with its own stamp. */
TEST(a_digital_sample_left_with_no_set_goes_out_alone)
{
    reset(0);
    tick(); tick();
    push_dio(gTick);
    gTick++;
    drain();
    ASSERT_EQ(gMsgCount, (size_t)3);
    ASSERT_EQ(paired(), (size_t)2);
    check_stream();
}

/* A tick lands between the encoder's two peeks: the set peek finds nothing,
 * the digital peek finds the new tick's sample. It must wait for its set,
 * which is now queued, not go out alone ahead of it (audit round 1). */
TEST(a_tick_landing_between_the_peeks_stays_paired)
{
    reset(0);
    gTickAtDioPeek = 1;
    encode();
    ASSERT_EQ(gMsgCount, (size_t)1);
    ASSERT_EQ(paired(), (size_t)1);
    check_stream();
}

/* A tick lands as the encoder peeks the analog queue: the set is peeked
 * before the digital sample, so the encoder sees the whole tick, never its
 * digital sample missing beside its set. */
TEST(a_tick_landing_at_the_set_peek_stays_paired)
{
    reset(0);
    gTickAtSetPeek = 1;
    encode();
    drain();
    ASSERT_EQ(gMsgCount, (size_t)1);
    ASSERT_EQ(paired(), (size_t)1);
    check_stream();
}

/* streaming.c reads the queues, then calls the encoder: a tick can queue its
 * set and its digital sample in between, so the call has no analog flag while
 * a set is queued. The encoder reads the queues itself, so the pair goes out
 * together, in this call -- a call that returned nothing here would be booked
 * as an encoder failure (audit round 1). */
TEST(a_call_with_a_stale_analog_flag_sends_the_pair)
{
    reset(0);
    tick();
    encode();
    tick();
    ASSERT_TRUE(encode_with(ENC_BUF, false) > 0);
    ASSERT_EQ(gMsgCount, (size_t)2);
    ASSERT_EQ(paired(), (size_t)2);
    check_stream();
}

TEST(stamps_that_wrap_past_zero)
{
    reset(0xFFFFFFFFu - 5u * TICK_PERIOD);
    for (int i = 0; i < 4; i++) tick();
    tick_ex(true, false, true);                  /* a digital drop across the wrap */
    tick_ex(true, true, false);                  /* and a dropped tick */
    for (int i = 0; i < 6; i++) tick();
    drain();
    ASSERT_EQ(gMsgCount, (size_t)11);
    ASSERT_EQ(paired(), (size_t)10);
    check_stream();
}

int main(void)
{
    printf("#1567 -- PB: digital values keep their tick after a backlog\n");
    printf("------------------------------------------------------------\n");
    RUN(control_one_tick_per_call);
    RUN(a_backlog_drained_in_one_call);
    RUN(after_a_backlog_later_ticks_keep_their_own_dio);
    RUN(a_digital_only_backlog_one_message_per_call);
    RUN(a_backlog_spread_over_room_limited_calls);
    RUN(digital_drops_leave_their_sets_without_a_digital_value);
    RUN(a_dropped_set_drops_its_tick_whole);
    RUN(a_digital_sample_left_with_no_set_goes_out_alone);
    RUN(a_tick_landing_between_the_peeks_stays_paired);
    RUN(a_tick_landing_at_the_set_peek_stays_paired);
    RUN(a_call_with_a_stale_analog_flag_sends_the_pair);
    RUN(stamps_that_wrap_past_zero);
    return TEST_SUMMARY();
}
