/* ==========================================================================
 * #1567 / #1570: in protobuf streaming, each digital value goes out with the
 * timestamp of the tick it was sampled in -- also after a backlog, and also
 * when a whole tick was dropped.
 *
 * THE DESIGN (#1570, V: streaming.c and NanoPB_Encoder.c on this branch)
 *
 * The deferred tick samples the digital port and writes it INTO the tick's
 * analog set (AInSample_DioSlot, one uint32 after the analog values) before
 * the set is queued, in sessions whose sets carry the slot
 * (Streaming_DioInSet). There is no digital queue: a tick is delivered whole
 * or lost whole, and the encoder reads the digital value out of the set it
 * is encoding. #1567 had paired a separate 256-deep digital queue with the
 * sets by stamp; that queue overflowed under backpressure and the CSV
 * encoder's positional pairing went wrong (#1570).
 *
 * HOW IT IS TESTED
 *
 * The Makefile splices the REAL Nanopb_EncodeStreamingFast and its helpers
 * (encode_streaming_fields, encode_streaming_msg_delimited,
 * encode_dio_standalone), the STREAMING_MSG_MAX_SIZE block, and the REAL
 * slot accessors from AInSample.h, and links them with the REAL nanopb and
 * the REAL generated DaqifiOutMessage.pb.c. Only the set queue, the board
 * configuration and the stats hooks are stubbed. Every message is decoded
 * with the generated decoder, and the checks are on what a client receives:
 *   - every message's digital value is the one written into its own set;
 *   - every queued set arrives exactly once, and nothing else does;
 *   - stamps never go backwards;
 *   - a session without the slot sends no digital value at all.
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
typedef struct {
    uint32_t Timestamp;
    uint16_t validMask;
    uint8_t  channelCount;
    uint8_t  statsEpoch;
    uint32_t Values[MAX_AIN_PUBLIC_CHANNELS + 1];   /* + the digital slot */
} AInPublicSampleList_t;
typedef struct { size_t Size; uint8_t Data[65]; } NanopbFlagsArray;
typedef struct {
    DIOSample DIOLatest;       /* the port's latest; the encoder must not read it */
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

/* AInSample.h's slot accessors, spliced verbatim by the Makefile. */
#include "gen_1567_slot.h"

/* The set queue: a FIFO filled by the model, drained by the encoder. */
#define QCAP 1024   /* the real set queue: 1100 by default */
static AInPublicSampleList_t gAin[QCAP];
static size_t gAinHead, gAinTail;

/* The session's layout (Streaming_DioInSet): do its sets carry the slot? */
static bool gDioInSet = true;
static bool Streaming_DioInSet(void) { return gDioInSet; }

/* Set by a case: the producer runs one whole tick just as the encoder pops
 * the queue for the Nth time. The producer is a higher-priority task, so it
 * can land between any two encoder steps, but it always runs a whole tick. */
static int gTickAtSetPeek;
static void tick(void);

static uint32_t AInSampleList_Size(void) { return (uint32_t)(gAinTail - gAinHead); }

static bool AInSampleList_PopFront(AInPublicSampleList_t** out)
{
    if (gTickAtSetPeek > 0 && --gTickAtSetPeek == 0) tick();
    if (gAinHead == gAinTail) return false;
    *out = &gAin[gAinHead++ % QCAP];
    return true;
}

static void AInSampleList_FreeToPool(AInPublicSampleList_t* p) { (void)p; }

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

/* A value no message may carry: the port's latest, not any tick's. */
#define LATEST_DIO 0x5A5Au

static void reset(uint32_t base)
{
    gAinHead = gAinTail = 0;
    gDioInSet = true;
    gTick = 0;
    gBase = base;
    gMsgCount = 0;
    gLoss = 0;
    gTickAtSetPeek = 0;
    memset(&gBoard, 0, sizeof gBoard);
    gBoard.DIOLatest.Mask = 0xFFFF;
    gBoard.DIOLatest.Values = LATEST_DIO;
    memset(gAinQueued, 0, sizeof gAinQueued);
    memset(gDioQueued, 0, sizeof gDioQueued);
}

/* One deferred tick, as streaming.c queues it: the analog set (one channel,
 * or none in a digital-only session), stamped with the tick's stamp, with
 * the tick's digital sample written into its slot when the session carries
 * one. A push can fail, as the real queue's can: then the whole tick is
 * gone, its digital sample with it. */
static void tick_ex(bool withAnalog, bool dropped)
{
    uint32_t k = gTick++;
    if (dropped) return;
    AInPublicSampleList_t* a = &gAin[gAinTail++ % QCAP];
    memset(a, 0, sizeof *a);
    a->Timestamp = tick_stamp(k);
    if (withAnalog) {
        a->channelCount = 1;
        a->validMask = 1;
        a->Values[0] = 100u + k;
        gAinQueued[k] = true;
    }
    if (gDioInSet) {
        *AInSample_DioSlot(a) = AInSample_PackDio(0xFFFF, dio_value(k));
        gDioQueued[k] = true;
    }
}

static void tick(void) { tick_ex(true, false); }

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

/* Drain the queue the way streaming_Task's batch loop does: calls until it
 * is empty or a call writes nothing. */
static void drain(void)
{
    for (int i = 0; i < 1000 && gAinHead != gAinTail; i++) {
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
            ASSERT_TRUE(gMsgs[i].dio != LATEST_DIO);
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
    for (int i = 0; i < 100; i++) tick_ex(false, false);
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

/* A push fails: the whole tick is dropped, its digital sample with it, and
 * the ticks around it keep their own values. */
TEST(a_dropped_set_drops_its_tick_whole)
{
    reset(0);
    tick(); tick();
    tick_ex(true, true);
    tick_ex(true, true);
    tick(); tick();
    drain();
    ASSERT_EQ(gMsgCount, (size_t)4);
    ASSERT_EQ(paired(), (size_t)4);
    check_stream();
}

/* A tick lands as the encoder pops the queue: the set and its digital
 * sample were queued as one, so the encoder can never see one without the
 * other. */
TEST(a_tick_landing_at_a_pop_stays_whole)
{
    reset(0);
    gTickAtSetPeek = 1;
    encode();
    drain();
    ASSERT_EQ(gMsgCount, (size_t)1);
    ASSERT_EQ(paired(), (size_t)1);
    check_stream();
}

/* streaming.c reads the queue, then calls the encoder: a tick can queue its
 * set in between, so the call has no analog flag while a set is queued. The
 * encoder reads the queue itself, so the tick goes out in this call -- a call
 * that returned nothing here would be booked as an encoder failure (#1567
 * audit round 1). */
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
    tick_ex(true, true);                         /* a dropped tick across the wrap */
    for (int i = 0; i < 6; i++) tick();
    drain();
    ASSERT_EQ(gMsgCount, (size_t)10);
    ASSERT_EQ(paired(), (size_t)10);
    check_stream();
}

/* #1570: the CSV failure this design removes. A backlog far deeper than the
 * old 256-entry digital queue: every set still carries its own tick's
 * digital value, and none is lost. */
TEST(a_backlog_deeper_than_the_old_digital_queue)
{
    reset(0);
    for (int i = 0; i < 600; i++) tick();
    drain();
    ASSERT_EQ(gMsgCount, (size_t)600);
    ASSERT_EQ(paired(), (size_t)600);
    check_stream();
}

/* A session whose sets carry no slot (the digital port off, or a PIPELINE
 * benchmark) sends analog values and no digital value, and the encoder
 * never reads past the analog values. */
TEST(a_session_without_the_slot_sends_no_digital_value)
{
    reset(0);
    gDioInSet = false;
    for (int i = 0; i < 5; i++) tick();
    drain();
    ASSERT_EQ(gMsgCount, (size_t)5);
    ASSERT_EQ(paired(), (size_t)0);
    check_stream();
}

int main(void)
{
    printf("#1567/#1570 -- PB: each digital value rides in its own set\n");
    printf("------------------------------------------------------------\n");
    RUN(control_one_tick_per_call);
    RUN(a_backlog_drained_in_one_call);
    RUN(after_a_backlog_later_ticks_keep_their_own_dio);
    RUN(a_digital_only_backlog_one_message_per_call);
    RUN(a_backlog_spread_over_room_limited_calls);
    RUN(a_dropped_set_drops_its_tick_whole);
    RUN(a_tick_landing_at_a_pop_stays_whole);
    RUN(a_call_with_a_stale_analog_flag_sends_the_pair);
    RUN(stamps_that_wrap_past_zero);
    RUN(a_backlog_deeper_than_the_old_digital_queue);
    RUN(a_session_without_the_slot_sends_no_digital_value);
    return TEST_SUMMARY();
}
