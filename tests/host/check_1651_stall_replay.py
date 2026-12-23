#!/usr/bin/env python3
"""#1651: replay a pool-exhaustion stall through the real deferred-task loop.

The AD7609 (NQ2/NQ3) converts only when the streaming deferred task triggers
it, in the trigger block at the end of each loop iteration, and each tick
publishes the conversion started one tick earlier. When the pool ran out the
iteration used to skip that block, so after a stall the first published sample
was the last conversion from before it, under a fresh timestamp.

streaming.c is not host-compilable, so this takes the body of the deferred
task's `while (1)` loop out of it verbatim and runs it, once per simulated
tick, against stubs: one AD7609 channel whose conversion completes before the
next tick and whose value is the tick number that started it, a pool that
returns NULL for a stretch of ticks, and recorders for the queue, the encoder
wake and the digital trigger. The loop body is placed inside a one-pass `for`,
so a `continue` in it compiles and behaves as it would in the real loop.

Checked, for a stall of several ticks in the middle of a session:
  - every published sample carries the conversion started exactly one tick
    earlier (never one from before the stall);
  - every tick, dropped or not, starts a conversion;
  - each dropped tick is counted once and wakes no encoder, each delivered
    tick wakes it once;
  - a dropped tick passes stamp 0 to the digital trigger, a delivered one its
    own stamp;
  - with a test pattern on, the pattern counter advances once per tick.

Usage:  check_1651_stall_replay.py <streaming.c>
        check_1651_stall_replay.py --self-test <streaming.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main
from check_1651_dropped_tick_triggers import FUNC_START, match_brace, strip_c

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#define READ_LOOP_PROFILE 0
#define pdFALSE 0
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define LOG_E_SESSION(...) ((void)0)
#define DioProbe_PulseStart(x) ((void)0)
#define DioProbe_PulseEnd(x) ((void)0)
#define DioProbe_Toggle(x) ((void)0)
#define CORETIMER_CounterGet() 0u
typedef uint32_t TickType_t;
typedef int ADCHS_CHANNEL_NUM;
typedef enum { AIn_MC12bADC = 0, AIn_AD7609 = 1 } AInType;
typedef enum { MC12B_ADC_TYPE_ALL, MC12B_ADC_TYPE_DEDICATED, MC12B_ADC_TYPE_SHARED } MC12b_adcType_t;
enum { BENCHMARK_NONE = 0, BENCHMARK_PIPELINE = 2 };
enum { BOARDDATA_AIN_LATEST = 1 };
enum { LOG_SESSION_POOL_EXHAUST, LOG_SESSION_QUEUE_OVERFLOW, LOG_SESSION_T1_ARDY_MISS };
typedef struct { uint32_t Timestamp; uint8_t Channel; uint32_t Value; } AInSample;
typedef struct {
    uint8_t channelCount; uint32_t statsEpoch; uint32_t validMask;
    uint32_t Timestamp; uint32_t Values[16];
} AInPublicSampleList_t;
typedef struct {
    uint8_t count; uint8_t configIndices[16]; uint8_t channelIds[16];
    uint8_t hwChannelIds[16]; uint32_t t1DirectMask;
} AInChannelMapping;
typedef struct { AInType Type; } AInModule;
typedef struct { AInType Type; } AInChannel;
typedef struct {
    struct { size_t Size; AInChannel Data[4]; } AInChannels;
    struct { size_t Size; AInModule Data[4]; } AInModules;
} tBoardConfig;
typedef struct { size_t Size; } AInModRuntimeArray;
typedef struct { int DIOLatest; int DIOSamples; } tBoardData;
typedef struct { bool IsEnabled; uint32_t ChannelScanFreqDiv; bool OnboardDiagEnabled; bool Running; } StreamingRuntimeConfig;
static struct {
    uint32_t catchUpSamples, queueDroppedSamples, poolExhaustedSamples,
             queueDroppedSamplesSteady, queueOverflowSamples, totalSamplesStreamed,
             clippedSamples, clippedChannelMask, t1ArdyMisses;
    uint64_t readLoopCycles, readLoopCount, readLoopMaxCycles;
} gStreamStats;

/* --- the world the loop runs in -------------------------------------- */
static int tick;                        /* simulated tick number, from 1 */
static int stallFrom, stallTo;          /* AllocateFromPool fails in [from, to] */
static int convPending = -1;            /* tick that started the in-flight conversion */
static int triggers[64];                /* conversions started per tick */
static int notifies[64];                /* encoder wakes per tick */
static uint32_t dioStamp[64];           /* stamp handed to the digital trigger */
static int dioCalls[64];
static int published[64];               /* value published at tick, -1 none */
static AInSample latest;                /* the AD7609 channel's latest value */
static AInPublicSampleList_t slot;

static tBoardConfig boardConfig;
static tBoardData boardData;
static StreamingRuntimeConfig streamConf;
static AInModRuntimeArray modRuntime;
static StreamingRuntimeConfig *gpRuntimeConfigStream = &streamConf;
static AInChannelMapping gChannelMapping;
static volatile uint32_t gStreamBaseTS = 1000u, gStreamPeriodTicks = 100u, gStreamTickIndex;
static volatile uint32_t gTestPattern, gBenchmarkMode, gTestPatternSampleCount;
static volatile uint32_t gStatsEpoch, gClipLiveMask, gDryTicks, gScanEosSeq = 2u;
static volatile int gDeferredTaskInCritical;
static volatile bool gPrimingPending, gNeedSharedScan;
static int gStreamingTaskHandle;

static uint32_t ulTaskNotifyTake(int clear, TickType_t t) { (void)clear; (void)t; return 1u; }
static void xTaskNotifyGive(int h) { (void)h; notifies[tick]++; }
static bool Streaming_PastStartupGrace(void) { return true; }
static void Streaming_UpdateFlowWindow(bool loss) { (void)loss; }
static uint32_t Streaming_GenerateTestValue(uint32_t p, uint8_t c, uint32_t n, uint32_t m)
{ (void)p; (void)c; (void)n; (void)m; return 7u; }
static bool MC12b_IsHwTriggerDedicated(void) { return true; }
static bool MC12b_IsHwTriggerShared(void) { return true; }
static bool MC12b_ReadResult(ADCHS_CHANNEL_NUM ch, uint32_t *v) { (void)ch; *v = 0; return false; }
static AInPublicSampleList_t *AInSampleList_AllocateFromPool(void) {
    if (tick >= stallFrom && tick <= stallTo) return NULL;
    slot = (AInPublicSampleList_t){0};
    return &slot;
}
static void AInSampleList_FreeToPool(AInPublicSampleList_t *p) { (void)p; }
static bool AInSampleList_PushBack(AInPublicSampleList_t *p) {
    published[tick] = (p->validMask & 1u) ? (int)p->Values[0] : -1;
    return true;
}
static void *BoardData_Get(int what, uint8_t idx) { (void)what; (void)idx; return &latest; }
static void BoardData_Set(int what, uint8_t idx, const void *v) { (void)what; (void)idx; (void)v; }
static bool ADC_TriggerConversion(const AInModule *m, MC12b_adcType_t t) {
    (void)t;
    if (m->Type == AIn_AD7609) { convPending = tick; triggers[tick]++; }
    return true;
}
static void DIO_StreamingTrigger(int *latestDio, int *samples, uint32_t stamp) {
    (void)latestDio; (void)samples; dioStamp[tick] = stamp; dioCalls[tick]++;
}

/* the deferred task's locals, hoisted so one iteration can be replayed */
static TickType_t xBlockTime;
static uint8_t i;
static tBoardData *pBoardData = &boardData;
static tBoardConfig *pBoardConfig = &boardConfig;
static StreamingRuntimeConfig *pRunTimeStreamConf = &streamConf;
static AInModRuntimeArray *pRunTimeAInModules = &modRuntime;
static AInPublicSampleList_t *pPublicSampleList;
static AInSample *pAiSample;
static uint64_t ChannelScanFreqDivCount;

static void iteration(void) {
    for (int once_ = 0; once_ < 1; once_++) {
'''

MAIN = r'''
    }
}

static int run(int ticks, int from, int to, uint32_t pattern) {
    int bad = 0;
    tick = 0; stallFrom = from; stallTo = to; convPending = -1;
    latest = (AInSample){0};
    gStreamStats.poolExhaustedSamples = 0; gStreamTickIndex = 0;
    gTestPattern = pattern; gTestPatternSampleCount = 0;
    for (int k = 0; k < 64; k++) {
        triggers[k] = notifies[k] = dioCalls[k] = 0; dioStamp[k] = 0; published[k] = -2;
    }
    for (tick = 1; tick <= ticks; tick++) {
        /* the conversion started last tick has completed: the ISR stored it */
        if (convPending >= 0) {
            latest.Timestamp = 1u; latest.Value = (uint32_t)convPending; convPending = -1;
        }
        iteration();
        bool dropped = (tick >= from && tick <= to);
        if (triggers[tick] != 1) {
            printf("tick %d (%s): %d conversion(s) started, want 1\n",
                   tick, dropped ? "dropped" : "delivered", triggers[tick]); bad = 1;
        }
        if (notifies[tick] != (dropped ? 0 : 1)) {
            printf("tick %d (%s): %d encoder wake(s)\n",
                   tick, dropped ? "dropped" : "delivered", notifies[tick]); bad = 1;
        }
        if (dioCalls[tick] != 1) {
            printf("tick %d: digital trigger ran %d time(s), want 1\n", tick, dioCalls[tick]); bad = 1;
        } else if (dropped ? dioStamp[tick] != 0u : dioStamp[tick] == 0u) {
            printf("tick %d (%s): digital stamp %u\n",
                   tick, dropped ? "dropped" : "delivered", dioStamp[tick]); bad = 1;
        }
        if (dropped && published[tick] != -2) {
            printf("tick %d: dropped but published\n", tick); bad = 1;
        }
        if (!dropped && pattern == 0u && tick > 1 && published[tick] != tick - 1) {
            printf("tick %d: published the conversion from tick %d, want %d\n",
                   tick, published[tick], tick - 1); bad = 1;
        }
    }
    uint32_t want = (uint32_t)(to >= from ? to - from + 1 : 0);
    if (gStreamStats.poolExhaustedSamples != want) {
        printf("%u pool-exhausted samples counted, want %u\n",
               gStreamStats.poolExhaustedSamples, want); bad = 1;
    }
    if (pattern != 0u && gTestPatternSampleCount != (uint32_t)ticks) {
        printf("test-pattern counter %u after %d ticks\n", gTestPatternSampleCount, ticks); bad = 1;
    }
    return bad;
}

int main(void) {
    boardConfig.AInChannels.Size = 1; boardConfig.AInChannels.Data[0].Type = AIn_AD7609;
    boardConfig.AInModules.Size = 1; boardConfig.AInModules.Data[0].Type = AIn_AD7609;
    modRuntime.Size = 1;
    streamConf = (StreamingRuntimeConfig){ true, 1u, false, true };
    gChannelMapping.count = 1; gChannelMapping.configIndices[0] = 0;
    int bad = 0;
    bad |= run(20, 6, 12, 0u);      /* a seven-tick stall mid-session */
    bad |= run(20, 0, -1, 0u);      /* control: no stall */
    bad |= run(20, 6, 12, 1u);      /* test pattern on through a stall */
    return bad;
}
'''


def build(src):
    """(C program, '') from streaming.c's text, or (None, why)."""
    raw = src.replace('\r\n', '\n')
    s = strip_c(raw)
    if s.count(FUNC_START) != 1:
        return None, 'the deferred task found %d times, not once' % s.count(FUNC_START)
    f = s.index(FUNC_START) + len(FUNC_START) - 1
    fend = match_brace(s, f)
    w = re.compile(r'while\s*\(\s*1\s*\)\s*\{').search(s, f, fend)
    if not w:
        return None, 'the deferred task has no while (1) loop'
    lend = match_brace(s, w.end() - 1)
    return PRE + raw[w.end():lend] + MAIN, ''


def check(src):
    prog, why = build(src)
    return why if prog is None else run_c(prog)


NULL_TAIL = '                tickDropped = true;\n                goto pool_done;\n            }\n'

MUTANTS = (
    ('the old early continue', NULL_TAIL,
     '                tickDropped = true;\n'
     '                __asm__ __volatile__ ("" ::: "memory");\n'
     '                gDeferredTaskInCritical = 0;\n'
     '                continue;\n            }\n'),
    ('the trigger is gated on the drop',
     'if (gBenchmarkMode != BENCHMARK_PIPELINE) {',
     'if (gBenchmarkMode != BENCHMARK_PIPELINE && !tickDropped) {'),
    ('a dropped tick wakes the encoder',
     '        if (!tickDropped) {\n            xTaskNotifyGive(gStreamingTaskHandle);\n        }',
     '        xTaskNotifyGive(gStreamingTaskHandle);'),
    ('the drop is never marked', NULL_TAIL, '                goto pool_done;\n            }\n'),
    ('the branch counts the test pattern too', NULL_TAIL,
     '                gTestPatternSampleCount++;\n' + NULL_TAIL),
    ('a dropped tick hands the digital trigger its stamp', NULL_TAIL,
     '                tickStamp = trigStamp;\n' + NULL_TAIL),
)

if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: through a pool-exhaustion stall every tick starts a '
                      'conversion and no published sample is older than one tick'))
