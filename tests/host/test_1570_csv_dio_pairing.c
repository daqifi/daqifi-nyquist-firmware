/* ==========================================================================
 * #1570: in CSV streaming with the digital port on, a row's digital value must
 * be from the same tick as its analog values -- also after a backlog, and also
 * when either sample queue dropped something.
 *
 * THE DEFECT (V, csv_encoder.c, tryWriteRow)
 *
 * tryWriteRow peeked the front analog set and the front digital sample and
 * csv_Encode popped one of each: rows paired the two queues by POSITION. Once
 * the 256-entry digital queue overflowed in a backlog, the ticks after the
 * 256th kept their analog set and lost their digital sample, so a tick queued
 * while that backlog drained put its digital value beside an OLD tick's
 * analog set -- possibly hundreds of ticks apart.
 *
 * THE FIX, AND WHAT A TICK PRODUCES (the #1567 producer, fw#1571)
 *
 * One pass of the deferred tick (streaming.c) queues the tick's analog set,
 * stamped trigStamp, then its digital sample (DIO_StreamingTrigger), stamped
 * with the same trigStamp -- and only if the set was queued: a tick is queued
 * whole or not at all. tryWriteRow now pairs the front set with the front
 * digital sample only when their stamps are EQUAL, the rule the PB encoder
 * uses:
 *   - equal stamps: one row carrying both;
 *   - different stamps: that set's digital sample was dropped, so the set's
 *     row has blank digital fields and the digital sample stays queued for
 *     its own set. The two stamps are never ORDERED: a 32-bit stamp cannot
 *     order samples more than half its range (~51 s) apart (fw#1661 review);
 *   - no set: the digital sample gets a row of its own, blank analog fields,
 *     its own stamp (a set that landed between the two peeks is re-peeked).
 * Every one of those shapes already existed on main; only which rows get
 * blanks changes.
 *
 * HOW IT IS TESTED
 *
 * The Makefile splices the REAL tryWriteRow and csv_Encode out of
 * csv_encoder.c, and pins the producer half (the same greps as #1567) so a
 * change to either stamp or to the whole-tick gate reds the build. Only the
 * two sample queues, the board configuration, the channel mapping and the
 * stats hooks are stubbed. The checks are on the CSV text a client receives:
 *   - a row carrying both an analog set and a digital value carries ONE
 *     tick's: equal stamps, and the digital value sampled at that stamp;
 *   - every analog set and every queued digital sample is written exactly
 *     once (nothing lost, nothing duplicated);
 *   - a set's digital fields are blank only when its digital sample was
 *     dropped (or arrives separately, in the split case below).
 *
 * On main before this fix (position pairing) the two backlog cases and the
 * split case FAIL; the controls pass on both.
 * ========================================================================== */

#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "test_framework.h"

#include "Util/IntFmt.h"
#include "Util/FixedPointFmt.h"
#include "Util/SampleEmit.h"

/* ---- what the spliced code needs from the firmware ----------------------- */

#define LOG_E(...)              ((void)0)
#define LOG_E_SESSION(bit, ...) ((void)0)
#define LOG_SESSION_CSV_SAMPLE_TOO_LARGE 0

#define MAX_AIN_PUBLIC_CHANNELS 16      /* AInConfig.h */

/* DIOSample.h, AInSample.h: the fields the encoder reads, same names. */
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
typedef struct { DIOSampleList DIOSamples; } tBoardData;
typedef struct { uint8_t _unused; } AInRuntimeArray;
typedef struct { uint8_t _unused; } NanopbFlagsArray;
typedef struct {
    uint8_t count;
    uint8_t configIndices[MAX_AIN_PUBLIC_CHANNELS];
} AInChannelMapping;

enum { Streaming_Csv = 1, Streaming_CsvCompact = 3 };
typedef struct {
    uint8_t VoltagePrecision;
    int     Encoding;
    bool    RawOutputMode;
} StreamingRuntimeConfig;

enum {
    BOARDRUNTIMECONFIG_AIN_CHANNELS = 1,
    BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE,
    BOARDRUNTIME_STREAMING_CONFIGURATION,
};

/* ---- the queues: a model of the firmware's, with its capacities ---------- */

#define AIN_CAP 1100u   /* DEFAULT_AIN_SAMPLE_COUNT order (AInSample.h) */
#define DIO_CAP 256u    /* MAX_DIO_SAMPLE_COUNT (DIOConfig.h) */

static AInPublicSampleList_t gPool[AIN_CAP];
static AInPublicSampleList_t *gAin[AIN_CAP];
static unsigned gAinHead, gAinCount;
static DIOSample gDio[DIO_CAP];
static unsigned gDioHead, gDioCount;

static bool AInSampleList_PeekFront(AInPublicSampleList_t **pp)
{
    if (gAinCount == 0) { *pp = NULL; return false; }
    *pp = gAin[gAinHead];
    return true;
}
static bool AInSampleList_PopFront(AInPublicSampleList_t **pp)
{
    if (gAinCount == 0) { *pp = NULL; return false; }
    *pp = gAin[gAinHead];
    gAinHead = (gAinHead + 1u) % AIN_CAP;
    gAinCount--;
    return true;
}
static void AInSampleList_FreeToPool(AInPublicSampleList_t *p) { (void)p; }
/* fw#1661 r2: the pri-9 tick can preempt the encoder between its analog and
 * digital peeks. Set gBetweenPeeks and the next digital peek first runs it
 * (once): a tick queued in that window. */
static uint32_t tick(void);
static uint32_t (*gBetweenPeeks)(void);
static bool DIOSampleList_PeekFront(DIOSampleList *l, DIOSample *d)
{
    (void)l;
    if (gBetweenPeeks) {
        uint32_t (*f)(void) = gBetweenPeeks;
        gBetweenPeeks = NULL;
        (void)f();
    }
    if (gDioCount == 0) return false;
    *d = gDio[gDioHead];
    return true;
}
static bool DIOSampleList_PopFront(DIOSampleList *l, DIOSample *d)
{
    (void)l;
    if (gDioCount == 0) return false;
    *d = gDio[gDioHead];
    gDioHead = (gDioHead + 1u) % DIO_CAP;
    gDioCount--;
    return true;
}

/* ---- board configuration and hooks --------------------------------------- */

static AInRuntimeArray gAinCfg;
static bool gDioEnable = true;
static StreamingRuntimeConfig gStreamCfg = { 4, Streaming_Csv, true };
static AInChannelMapping gMapping = { 2, { 0, 1 } };

static void *BoardRunTimeConfig_Get(int which)
{
    switch (which) {
    case BOARDRUNTIMECONFIG_AIN_CHANNELS:      return &gAinCfg;
    case BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE: return &gDioEnable;
    case BOARDRUNTIME_STREAMING_CONFIGURATION: return &gStreamCfg;
    default:                                   return NULL;
    }
}
static uint32_t Streaming_GetEncoderBufferSize(void) { return 8192u; }
static const AInChannelMapping *Streaming_GetChannelMapping(void) { return &gMapping; }
static uint32_t gReportedLoss;
static void Streaming_ReportEncoderSampleLoss(uint32_t n) { gReportedLoss += n; }
static void Streaming_NoteAinEncoded(uint8_t e) { (void)e; }
static void Streaming_NoteDioEncoded(uint8_t e) { (void)e; }
static double ADC_ConvertToVoltageByIndex(size_t ch, uint32_t raw)
{
    (void)ch;
    return (double)raw / 1000.0;
}
static bool csvHeaderSent = true;   /* the header is not under test */
static size_t generateHeader(char *out, size_t rem, AInRuntimeArray *c,
                             bool dio, bool compact)
{
    (void)out; (void)rem; (void)c; (void)dio; (void)compact;
    return 0;
}

#include "gen_1570_fns.h"   /* the REAL tryWriteRow + csv_Encode */

/* ---- the producer model (fw#1571's deferred tick) ------------------------ */

static uint32_t gStamp;
static uint32_t dioValueAt(uint32_t stamp) { return (stamp * 2654435761u) & 0xFFFFu; }
static uint32_t ainValueAt(uint32_t stamp, unsigned ch) { return (stamp + ch * 7u) & 0xFFFFFu; }

/* What the producer queued, for the exactly-once checks. */
#define MAX_TICKS 4000u
static uint32_t gSetStamps[MAX_TICKS];   static unsigned gNSets;
static uint32_t gDioStamps[MAX_TICKS];   static unsigned gNDio;

/* One tick: the set first, then (only if the set was queued) its digital
 * sample, both stamped with the tick's stamp. Returns the stamp. */
static uint32_t tick(void)
{
    gStamp++;
    if (gStamp == 0u) gStamp = 1u;      /* DIO.c skips its push on stamp 0 */
    const uint32_t s = gStamp;
    if (gAinCount == AIN_CAP) return s; /* set dropped: no digital sample */
    AInPublicSampleList_t *p = &gPool[(gAinHead + gAinCount) % AIN_CAP];
    memset(p, 0, sizeof(*p));
    p->Timestamp = s;
    p->channelCount = gMapping.count;
    for (unsigned c = 0; c < gMapping.count; c++) {
        p->Values[c] = ainValueAt(s, c);
        p->validMask |= (uint16_t)(1u << c);
    }
    gAin[(gAinHead + gAinCount) % AIN_CAP] = p;
    gAinCount++;
    gSetStamps[gNSets++] = s;
    if (gDioCount < DIO_CAP) {
        DIOSample d = { 0 };
        d.Timestamp = s;
        d.Values = dioValueAt(s);
        gDio[(gDioHead + gDioCount) % DIO_CAP] = d;
        gDioCount++;
        gDioStamps[gNDio++] = s;
    }
    return s;
}

/* The split case: the encoder takes a tick's set BEFORE the producer has
 * queued that tick's digital sample. Push the set, encode, then the sample. */

/* ---- the client side: parse what csv_Encode wrote ------------------------ */

static char gOut[1u << 20];
static size_t gOutLen;

static void encode(size_t room)
{
    static uint8_t buf[8192];
    size_t n = csv_Encode((tBoardData[]){ { { 0 } } }, NULL, buf, room);
    memcpy(gOut + gOutLen, buf, n);
    gOutLen += n;
    gOut[gOutLen] = '\0';
}

static void reset(uint32_t firstStamp, uint8_t channels)
{
    gAinHead = gAinCount = gDioHead = gDioCount = 0;
    gNSets = gNDio = 0;
    gOutLen = 0; gOut[0] = '\0';
    gStamp = firstStamp;
    gReportedLoss = 0;
    gBetweenPeeks = NULL;
    gMapping.count = channels;
    for (uint8_t c = 0; c < channels; c++) gMapping.configIndices[c] = c;
}

typedef struct {
    unsigned rows, bothRows, setOnlyRows, dioOnlyRows;
    unsigned mispaired;        /* both present, different ticks */
    unsigned badValue;         /* a value that is not its stamp's */
    unsigned setsSeen[MAX_TICKS], dioSeen[MAX_TICKS];
    char     first[160];
} Verdict;

static int indexOf(const uint32_t *a, unsigned n, uint32_t s)
{
    for (unsigned i = 0; i < n; i++) if (a[i] == s) return (int)i;
    return -1;
}

/* Raw mode, non-compact: ain0_ts,ain0_val,...,dio_ts,dio_val per row. */
static void judge(Verdict *v)
{
    memset(v, 0, sizeof(*v));
    char *save = NULL;
    for (char *line = strtok_r(gOut, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *f[2 * MAX_AIN_PUBLIC_CHANNELS + 2];
        unsigned nf = 0;
        char *p = line;
        f[nf++] = p;
        for (; *p; p++) if (*p == ',') { *p = '\0'; f[nf++] = p + 1; }
        v->rows++;
        const unsigned nch = gMapping.count;
        if (nf != 2 * nch + 2) { v->mispaired++; continue; }
        bool haveSet = (nch > 0) && f[0][0] != '\0';
        uint32_t setTs = haveSet ? (uint32_t)strtoul(f[0], NULL, 10) : 0;
        bool haveDio = f[2 * nch][0] != '\0';
        uint32_t dioTs = haveDio ? (uint32_t)strtoul(f[2 * nch], NULL, 10) : 0;
        if (haveSet) {
            for (unsigned c = 0; c < nch; c++) {
                if ((uint32_t)strtoul(f[2 * c], NULL, 10) != setTs ||
                    (uint32_t)strtoul(f[2 * c + 1], NULL, 10) != ainValueAt(setTs, c))
                    v->badValue++;
            }
            int i = indexOf(gSetStamps, gNSets, setTs);
            if (i < 0) v->badValue++; else v->setsSeen[i]++;
        }
        if (haveDio) {
            if ((uint32_t)strtoul(f[2 * nch + 1], NULL, 10) != dioValueAt(dioTs)) v->badValue++;
            int i = indexOf(gDioStamps, gNDio, dioTs);
            if (i < 0) v->badValue++; else v->dioSeen[i]++;
        }
        if (haveSet && haveDio) {
            v->bothRows++;
            if (setTs != dioTs) {
                if (v->mispaired++ == 0)
                    snprintf(v->first, sizeof v->first,
                             "row %u: analog tick %u beside digital tick %u",
                             v->rows, (unsigned)setTs, (unsigned)dioTs);
            }
        } else if (haveSet) {
            v->setOnlyRows++;
        } else if (haveDio) {
            v->dioOnlyRows++;
        }
    }
}

static unsigned notOnce(const unsigned *seen, unsigned n)
{
    unsigned bad = 0;
    for (unsigned i = 0; i < n; i++) if (seen[i] != 1u) bad++;
    return bad;
}

/* A set whose stamp has a queued digital sample must have been paired with
 * it unless the split case separated them. */
static unsigned unpairedButQueued(void)
{
    /* recomputed by the caller from bothRows vs. the intersection size */
    unsigned both = 0;
    for (unsigned i = 0; i < gNSets; i++)
        if (indexOf(gDioStamps, gNDio, gSetStamps[i]) >= 0) both++;
    return both;
}

static void drain(void)
{
    for (int i = 0; i < 2000 && (gAinCount || gDioCount); i++) encode(8192);
}

#define ROW_ROOM(rows) ((rows) * 40u + 1u)   /* ~rows raw 2-ch rows per call */

/* ---- cases --------------------------------------------------------------- */

/* Control: the encoder keeps up, one tick per call. Passes on main too. */
TEST(control_one_tick_per_call_pairs_every_row)
{
    reset(1000u, 2);
    for (int i = 0; i < 50; i++) { tick(); encode(8192); }
    drain();
    Verdict v; judge(&v);
    ASSERT_EQ(v.rows, 50u);
    ASSERT_EQ(v.bothRows, 50u);
    ASSERT_EQ(v.mispaired, 0u);
    ASSERT_EQ(v.badValue, 0u);
    ASSERT_EQ(notOnce(v.setsSeen, gNSets), 0u);
    ASSERT_EQ(notOnce(v.dioSeen, gNDio), 0u);
}

/* The #1570 example: a backlog longer than the digital queue, drained a few
 * rows at a time while new ticks keep arriving. On position pairing the first
 * new tick's digital value lands beside tick 257's analog set. */
TEST(backlog_past_digital_queue_drained_while_ticking_never_mispairs)
{
    reset(5000u, 2);
    for (int i = 0; i < 300; i++) tick();
    ASSERT_EQ(gDioCount, (unsigned)DIO_CAP);       /* 44 digital samples dropped */
    for (int i = 0; i < 400 && (gAinCount || gDioCount); i++) {
        encode(ROW_ROOM(5u));
        if (i < 150) tick();
    }
    drain();
    Verdict v; judge(&v);
    if (v.mispaired) printf("    first mispair: %s\n", v.first);
    ASSERT_EQ(v.mispaired, 0u);
    ASSERT_EQ(v.badValue, 0u);
    ASSERT_EQ(notOnce(v.setsSeen, gNSets), 0u);
    ASSERT_EQ(notOnce(v.dioSeen, gNDio), 0u);
    /* every set whose digital sample was queued carries it */
    ASSERT_EQ(v.bothRows, unpairedButQueued());
    ASSERT_EQ(v.setOnlyRows, gNSets - gNDio);
    ASSERT_EQ(v.dioOnlyRows, 0u);
}

/* Same, with stamps crossing the 32-bit wrap: pairing is by equality, so the
 * wrap must not matter. */
TEST(backlog_across_stamp_wrap_never_mispairs)
{
    reset(0xFFFFFF00u, 2);
    for (int i = 0; i < 300; i++) tick();
    for (int i = 0; i < 400 && (gAinCount || gDioCount); i++) {
        encode(ROW_ROOM(7u));
        if (i < 150) tick();
    }
    drain();
    Verdict v; judge(&v);
    if (v.mispaired) printf("    first mispair: %s\n", v.first);
    ASSERT_EQ(v.mispaired, 0u);
    ASSERT_EQ(v.badValue, 0u);
    ASSERT_EQ(notOnce(v.setsSeen, gNSets), 0u);
    ASSERT_EQ(notOnce(v.dioSeen, gNDio), 0u);
}

/* STOP flushed the analog queue: the digital samples left have no set and
 * each gets its own row with its own stamp. Passes on main too. */
TEST(digital_samples_left_by_stop_get_their_own_rows)
{
    reset(9000u, 2);
    for (int i = 0; i < 10; i++) tick();
    AInPublicSampleList_t *p;
    while (AInSampleList_PopFront(&p)) { }     /* STOP's flush */
    gNSets = 0;                                /* those sets are gone */
    drain();
    Verdict v; judge(&v);
    ASSERT_EQ(v.rows, 10u);
    ASSERT_EQ(v.dioOnlyRows, 10u);
    ASSERT_EQ(v.badValue, 0u);
    ASSERT_EQ(notOnce(v.dioSeen, gNDio), 0u);
}

/* The split case: the encoder takes a tick's set before the producer queues
 * that tick's digital sample. The orphan must not be paired with a later
 * tick's set; every value still arrives once, with its own stamp. */
TEST(split_tick_orphan_is_never_paired_with_a_later_set)
{
    reset(12000u, 2);
    /* the set of tick T alone, taken by the encoder */
    gStamp++;
    const uint32_t T = gStamp;
    AInPublicSampleList_t *s = &gPool[0];
    memset(s, 0, sizeof(*s));
    s->Timestamp = T; s->channelCount = 2; s->validMask = 3;
    s->Values[0] = ainValueAt(T, 0); s->Values[1] = ainValueAt(T, 1);
    gAin[0] = s; gAinCount = 1; gSetStamps[gNSets++] = T;
    encode(8192);
    /* now tick T's digital sample, then five ordinary ticks */
    DIOSample d = { 0 }; d.Timestamp = T; d.Values = dioValueAt(T);
    gDio[(gDioHead + gDioCount) % DIO_CAP] = d; gDioCount++; gDioStamps[gNDio++] = T;
    for (int i = 0; i < 5; i++) tick();
    drain();
    Verdict v; judge(&v);
    if (v.mispaired) printf("    first mispair: %s\n", v.first);
    ASSERT_EQ(v.mispaired, 0u);
    ASSERT_EQ(v.badValue, 0u);
    ASSERT_EQ(notOnce(v.setsSeen, gNSets), 0u);
    ASSERT_EQ(notOnce(v.dioSeen, gNDio), 0u);
}

/* fw#1661 r2: a tick that lands between the encoder's analog peek (empty)
 * and its digital peek must still go out as ONE paired row: tryWriteRow
 * re-peeks the analog queue. Without the re-peek the tick is split into a
 * digital-only row and a set row with blank digital fields. */
TEST(tick_between_the_two_peeks_is_one_paired_row)
{
    reset(30000u, 2);
    gBetweenPeeks = tick;
    encode(8192);
    ASSERT_TRUE(gBetweenPeeks == NULL);          /* the hook ran */
    Verdict v; judge(&v);
    ASSERT_EQ(v.rows, 1u);
    ASSERT_EQ(v.bothRows, 1u);
    ASSERT_EQ(v.mispaired, 0u);
    ASSERT_EQ(v.badValue, 0u);
}

/* fw#1661 review: fronts more than half the 32-bit stamp range apart. Tick A's
 * digital sample was dropped; tick B, 0x90000000 counts (~57 s at 42 MHz)
 * later, queued both. A signed "older" test would call B's digital sample
 * older than A's set and write it alone, ahead of both sets. Equality alone
 * writes A's row with blank digital fields, then B's row paired. */
TEST(fronts_over_half_the_stamp_range_apart_stay_in_order)
{
    reset(1000u, 2);
    gStamp++;
    const uint32_t A = gStamp;
    AInPublicSampleList_t *s = &gPool[0];
    memset(s, 0, sizeof(*s));
    s->Timestamp = A; s->channelCount = 2; s->validMask = 3;
    s->Values[0] = ainValueAt(A, 0); s->Values[1] = ainValueAt(A, 1);
    gAin[0] = s; gAinCount = 1; gSetStamps[gNSets++] = A;  /* no digital */
    gStamp = A + 0x90000000u - 1u;
    const uint32_t B = tick();
    encode(8192);
    char first[16];
    snprintf(first, sizeof first, "%u,", (unsigned)A);
    ASSERT_TRUE(strncmp(gOut, first, strlen(first)) == 0);   /* A's row first */
    Verdict v; judge(&v);
    ASSERT_EQ(v.rows, 2u);
    ASSERT_EQ(v.mispaired, 0u);
    ASSERT_EQ(v.setOnlyRows, 1u);
    ASSERT_EQ(v.bothRows, 1u);
    ASSERT_EQ(v.dioOnlyRows, 0u);
    ASSERT_EQ(notOnce(v.dioSeen, gNDio), 0u);
    (void)B;
}

/* A digital-only session queues an EMPTY set every tick: each row is that
 * tick's digital value. Passes on main too. */
TEST(digital_only_session_rows_carry_their_own_tick)
{
    reset(15000u, 0);
    for (int i = 0; i < 20; i++) tick();
    drain();
    Verdict v; judge(&v);
    ASSERT_EQ(v.rows, 20u);
    ASSERT_EQ(v.badValue, 0u);
    ASSERT_EQ(notOnce(v.dioSeen, gNDio), 0u);
}

/* Nothing in the eviction path is exercised by a fitting row. */
TEST(no_sample_is_reported_lost_when_every_row_fits)
{
    reset(20000u, 2);
    for (int i = 0; i < 300; i++) tick();
    for (int i = 0; i < 200; i++) { encode(ROW_ROOM(5u)); if (i < 100) tick(); }
    drain();
    ASSERT_EQ(gReportedLoss, 0u);
}

int main(void)
{
    printf("#1570 CSV digital pairing (real tryWriteRow + csv_Encode)\n");
    RUN(control_one_tick_per_call_pairs_every_row);
    RUN(backlog_past_digital_queue_drained_while_ticking_never_mispairs);
    RUN(backlog_across_stamp_wrap_never_mispairs);
    RUN(digital_samples_left_by_stop_get_their_own_rows);
    RUN(split_tick_orphan_is_never_paired_with_a_later_set);
    RUN(fronts_over_half_the_stamp_range_apart_stay_in_order);
    RUN(tick_between_the_two_peeks_is_one_paired_row);
    RUN(digital_only_session_rows_carry_their_own_tick);
    RUN(no_sample_is_reported_lost_when_every_row_fits);
    return TEST_SUMMARY();
}
