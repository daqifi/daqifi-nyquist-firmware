#define LOG_LVL LOG_LEVEL_DEBUG
#define LOG_MODULE LOG_MODULE_STREAM
/*! @file streaming.c
 * @brief Real-time data streaming engine for analog and digital samples.
 *
 * This module manages the data acquisition and streaming pipeline:
 * 1. Deferred interrupt task: Collects samples from ADC/DIO into object pool
 * 2. Streaming task: Encodes samples (CSV/JSON/ProtoBuf) and writes to outputs
 *
 * Key features:
 * - Uses object pool (not heap) for O(1) sample allocation
 * - Supports 15kHz+ sample rates with 512-sample queue depth
 * - Single-interface streaming to prevent bandwidth contention
 * - FPU context saving for voltage conversion in streaming task
 *
 * @see AInSample.c for object pool implementation
 * @see csv_encoder.c for CSV output format
 */

#include "streaming.h"

#if PB_PROFILE_COUNTERS
#include <xc.h>  // for _CP0_GET_COUNT() — coprocessor 0 cycle counter
#endif
#if READ_LOOP_PROFILE
#include "peripheral/coretimer/plib_coretimer.h"  // #251: CORETIMER_CounterGet()
#endif

#include "HAL/ADC.h"
#include "HAL/DIO.h"
#include "HAL/DioProbe.h"
#include "JSON_Encoder.h"
#include "csv_encoder.h"
#include "StreamingPrecisionCap.h"
#include "DaqifiPB/DaqifiOutMessage.pb.h"
#include "DaqifiPB/NanoPB_Encoder.h"
#include "Util/Logger.h"
#include "Util/CircularBuffer.h"
#include "Util/StreamingBufferPool.h"
#include "Util/CoherentPool.h"
#include "UsbCdc/UsbCdc.h"
#include "../HAL/TimerApi/TimerApi.h"
#include "HAL/ADC/MC12bADC.h"
#include "HAL/ADC/AdcThreshold.h"
#include "sd_card_services/sd_card_manager.h"
#include "wifi_services/wifi_tcp_server.h"
#include "state/runtime/BoardRuntimeConfig.h"

// --- Test pattern streaming mode ---
// When non-zero, overrides ADC sample values with synthetic data patterns.
// Runtime-only (not persisted to NVM). Set via SCPI SYST:STR:TEST:PATtern.
// 32-bit atomic read on PIC32MZ — no critical section needed for reads/writes.
static volatile uint32_t gTestPattern = 0;       // 0=off, 1-4=pattern type
/* #1504: 1 while gTestPattern holds the midscale that BENCHmark 2 forced, so
 * leaving pipeline mode clears that pattern and no other. See the test-mode
 * block near Streaming_SetBenchmarkMode. */
static volatile uint32_t gTestPatternForced = 0;
static uint64_t gTestPatternSampleCount = 0;      // Monotonic counter, reset on start
// #717: deterministic per-tick streaming timestamp. The old path read the
// ISR-captured shared 1-deep slot (BOARDDATA_STREAMING_TIMESTAMP) once per
// emitted sample; when the deferred task fell behind at high rate, K catch-up
// iterations read the SAME (latest) slot value -> K duplicate msg_time_stamps
// then a jump (t,t,t+2p; 0.07% @1kHz -> 15% @5kHz over USB). Tick N's stamp is
// now EXACTLY baseTS + N*periodTicks, still on TMR6's timebase so edge-event
// (#667) correlation is preserved. Ownership (audit #722, race-free):
//   gStreamBaseTS   — TMR6 at the session's first enabled tick. Written ONCE by
//                     the timer ISR (Streaming_TimerHandler); read by the task.
//   gStreamPeriodTicks — exact TMR6 ticks/streaming-period, config-derived.
//                     Written ONCE by Streaming_Start (SCPI task, timer stopped);
//                     read by the task.
//   gStreamTickIndex — dispatches since session start (incl. drops). Reset =0 by
//                     Streaming_Start (timer stopped); incremented by the task.
//   gStreamTSSeeded  — latches the ISR baseTS capture. Cleared by Streaming_Start
//                     (timer stopped), set by the ISR. No concurrent writers.
// All four are volatile: each is written in one context (timer ISR or the SCPI
// task inside Streaming_Start) and read in another (the deferred task), which is
// exactly the case where the compiler must not cache the value in a register at
// -O3. uint32_t throughout for guaranteed 32-bit atomic load/store on PIC32MZ
// (the seeded latch included — a plain bool would still be atomic, but the
// native width keeps the whole set uniform). volatile does NOT make the
// gStreamTickIndex RMW atomic — that keeps its critical section.
/* #730: has a streaming rate been configured this boot?
 *
 * Deliberately a flag rather than a test of the config fields. The boot
 * defaults (CommonRuntimeDefaults.h) are placeholders that do not describe any
 * real rate: ClockPeriod=130 works out to 80,153 Hz at 252 MHz while
 * Frequency=30000 claims 30 kHz — they disagree with each other, and both sit
 * above the 22 kHz ISR ceiling. Testing either would report a confident,
 * meaningless number at exactly the moment a client reads the timebase
 * (connect time, before any START). Tracked separately as a defaults cleanup.
 *
 * Set by Streaming_NoteRateConfigured() from the SCPI paths that write
 * ClockPeriod; never cleared — a configured rate stays configured until reboot.
 */
static volatile uint32_t gStreamRateConfigured = 0;

static volatile uint32_t gStreamTickIndex = 0;   // dispatches since session start (incl. drops)
static volatile uint32_t gStreamBaseTS = 0;      // TMR6 at the session's first tick (ISR-seeded)
static volatile uint32_t gStreamPeriodTicks = 0; // TMR6 ticks per streaming tick (Start-computed)
static volatile uint32_t gStreamTSSeeded = 0u;   // baseTS captured this session? (ISR latch)

// Benchmark mode level (BENCHMARK_OFF/NOCAP/PIPELINE).
// Uses uint32_t for guaranteed 32-bit atomic access on PIC32MZ.
static volatile uint32_t gBenchmarkMode = BENCHMARK_OFF;

// #537: the shared (MODULE7) scan must run for ANY MC12b streaming session,
// independent of OnboardDiagEnabled.  Two consumers depend on it:
//   1. Type-2 USER channels — their conversions ARE the scan.
//   2. Type-1 result reads — since #292 these happen in
//      MC12bADC_EosInterruptTask, and EOS only fires at end-of-scan, so a
//      T1-only session with no scan never reads its results either.
// Pre-#535 builds streamed frozen LATEST values silently in both cases; the
// #535 validity gate turned them into 100% encoder failures (the 2026-06-11
// overnight caught T2 on its first cell, then the T1 variant on the next).
// Computed in Streaming_Start before any trigger is armed (true when any
// public channel is enabled); read by the deferred ISR task's trigger logic.
// volatile: written in SCPI-task context, read in the priority-9 deferred
// task.
static volatile bool gNeedSharedScan = false;

/* #824: the per-file SD header, built ONCE per streaming session by the
 * streaming task and written into every new SD file by the SD task at open.
 *
 * It replaces gSdFileWasReady, which existed only to notice a new file and
 * push a header through the SD circular buffer. That is what forced the
 * rotation to reset the buffer -- the header had to land at byte 0 -- and the
 * reset is what discarded the bytes encoded during the pre-close drain.
 *
 * 512 bytes bounds every encoding with margin. Measured on the bench
 * 2026-08-22 with all 16 analog channels enabled and DIO on: CSV 444 B,
 * CsvCompact 304 B, JSON 244 B. The protobuf sd_metadata message is 69 B,
 * derived rather than sampled from its six bounded fields (#824).
 *
 * volatile on the scalars, not on the bytes: the scalars cross the streaming
 * task -> SD task boundary, and the bytes are read only after gSdHeaderLen
 * has been published non-zero. Each is an aligned scalar of 32 bits or less,
 * so its store is atomic on PIC32MZ and a single-writer publish needs no
 * critical section (docs/MCU_REFERENCE.md atomicity rules). */
#define STREAMING_SD_HEADER_MAX  512u
static uint8_t gSdHeaderBytes[STREAMING_SD_HEADER_MAX];
static volatile uint32_t gSdHeaderLen = 0;
static volatile uint8_t gSdHeaderEnc = 0;     // StreamingEncoding it was built for

/* Cleared at Streaming_START, set by the builder, and never touched at stop.
 *
 * The stop/start asymmetry is deliberate and was arrived at the hard way
 * (#824 audit rounds 2-3). Clearing at STOP is a race: SCPI runs at priority
 * 7 against the SD task's 5, so a SYST:STR:STOP can land between the SD task
 * opening a rotation's new file and its Streaming_GetSdFileHeader() call --
 * the open completes while the manager is still in WRITE mode, the fetch
 * returns 0, and the file takes the rotation window's DATA with no header in
 * front of it. Pre-#824 that could not happen, because the header was already
 * queued in the circular buffer ahead of the data.
 *
 * Clearing at START is safe here ONLY because the SD task writes this header
 * for ROTATIONS and nothing else (see OPEN_FILE). A rotation cannot occur
 * before the encoder has run -- it takes MAXSize bytes to trigger one -- so
 * the cache is always rebuilt for the live session well before any file that
 * consumes it. The session's FIRST file needs no header from here: under
 * CSV/JSON the encoder's own inline header lands at its byte 0, and under
 * protobuf the streaming task writes it ahead of the first SD data (#1177,
 * gSdFirstFileHeaderPending).
 *
 * An intermediate revision used a session EPOCH bumped before the SD arm.
 * That worked for the race but made the gate global, and the audit found two
 * ways to lose: SYST:STOR:SD:BENCHmark arms WRITE with no epoch of its own
 * and would have had the previous stream's sd_metadata prepended to its
 * output file, and a REFUSED SYST:STR:START bumped the epoch before failing
 * its claim, invalidating a running session's cache mid-rotation. Gating on
 * the rotation itself removes the need for the epoch entirely. */
static volatile bool gSdHeaderValid = false;

/* #1177: the session's FIRST protobuf file still owes its sd_metadata.
 *
 * Only a rotation's open writes the cached header (sd_card_manager.c
 * OPEN_FILE), and file 1 is opened by SCPI_StartStreaming before the encoder
 * has built anything. CSV and JSON cover file 1 with the encoder's inline
 * header; protobuf had nothing, so every session's first file -- the only
 * file of a session that never rotates -- had no timestamp_freq, port counts
 * or device identity. Set when the header is built for a protobuf session;
 * cleared when Streaming_WriteSdFirstFileHeader puts the header in the SD
 * ring ahead of the session's first data, or by Streaming_SdFirstDataWritten
 * when data landed first and the header can no longer go ahead of it. The
 * first data written is file 1's, because a rotation needs MAXSize bytes of
 * output first.
 *
 * Streaming task only (set in Streaming_BuildSdFileHeader, consumed in the
 * encoder loop, cleared at session start in Streaming_Start), so it needs no
 * volatile and no lock. */
static bool gSdFirstFileHeaderPending = false;

// Per-session streaming statistics.
// Written by: deferred ISR task (queueDroppedSamples, poolExhaustedSamples,
//             queueOverflowSamples, totalSamplesStreamed)
//             streaming task (all other fields)
// Read by:    SCPI handler via Streaming_GetStats() atomic snapshot
static StreamingStats gStreamStats = {0};

// Timer ISR call counter (#265). Lives outside gStreamStats so it can be
// declared volatile — gStreamStats is not volatile because the other fields
// rely on taskENTER_CRITICAL barriers for cross-context visibility, but the
// timer ISR writes this field WITHOUT a critical section (single writer,
// no preemption from same source). volatile prevents the compiler from
// caching the value across statements or eliding writes it thinks are dead.
//
// 64-bit so it never wraps in practice (~6 million years at the ~90 kHz
// hardware ceiling). 64-bit increment on PIC32MZ is two 32-bit ops; the
// low-word add can overflow into the high-word add, which is fine because
// the timer ISR is the only writer (no concurrent RMW from another context).
// 64-bit reads are NOT atomic on PIC32MZ; Streaming_GetStats() snapshots
// this inside taskENTER_CRITICAL which blocks the timer ISR (priority 1).
static volatile uint64_t gTimerISRCalls = 0;

// #557 scan-stale safety net. The scan RATE CAP prevents retriggering the
// MODULE7 scan before it completes; this is the belt-and-suspenders runtime
// detector behind it. The ADC EOS ISR bumps gScanEosSeq each time the shared
// scan completes; the streaming timer ISR records the value it last observed
// (gScanEosSeqSeen) at each new scan trigger. If the seq has NOT advanced since
// the last trigger, the prior scan didn't complete (the #539 scan-busy /
// frozen-data condition) — that tick's data is stale. Surfaced as its OWN stat
// (SYST:STR:STATS? ScanStaleDropped); NOT folded into SampleLossPercent — like
// eosOverruns, the sample was still streamed, just with frozen data (#563). A
// monotonic seq (vs the old boolean) is edge-safe — it can't lose a completion
// if two EOS land between ticks (#563). Reads ~0 with the cap in place; fires
// under NOCAP / cap miscalibration / edge cases, turning otherwise-silent
// frozen data into a visible, accounted staleness metric. Separate
// volatile globals (not in non-volatile gStreamStats) so the timer/EOS ISRs can
// write them safely (single writer each); folded into the snapshot under
// taskENTER_CRITICAL, exactly like gTimerISRCalls.
static volatile uint32_t gScanEosSeq      = 1u;  // bumped per completed scan (EOS ISR); primed 1 ahead of "seen"
static volatile uint32_t gScanEosSeqSeen  = 0u;  // last seq the timer ISR observed
static volatile uint32_t gScanStaleDropped = 0;  // ticks scan armed but no new EOS
/* #1723: timer ticks that got no ISR of their own. The streaming timer's
 * interrupt is one flag, so while interrupts stay masked for longer than a
 * sample period a second period match lands on the still-pending flag and the
 * two get ONE ISR: that sample is never taken. Stamps were
 * base + tickIndex * period, so every later stamp used to be one period early;
 * #1726 now places the loss in the stamps (StreamGapPush, below). No other
 * counter sees it (TimerISRCalls == Total + QueueDropped by construction).
 * Counted against the free-running timestamp timer (TMR6) by
 * TimerLostTicksStep. Single writer (the timer ISR); folded into the snapshot
 * and cleared under taskENTER_CRITICAL like gScanStaleDropped. gTimerLastMatch
 * is ISR-private: the TMR6 time of the newest period match already accounted
 * for. gStreamTsPerCycle is TMR6 ticks per streaming-timer cycle, set at Start
 * when that ratio is an exact integer (0 = use the 64-bit divide). */
static volatile uint32_t gTimerTicksLost = 0;
static volatile uint32_t gTimerLastMatch = 0;
static volatile uint32_t gStreamTsPerCycle = 0;

/* #1726: keep the stamps true after a lost tick. The timer ISR knows how many
 * ticks it lost (#1723) at the entry that serves the match AFTER the gap, but
 * the deferred task stamps that dispatch later. So the ISR records
 * {dispatch, lost} here, and the task, on reaching that dispatch, adds `lost`
 * to the stamp offset: stamp = base + (tickIndex + offset) * period. The
 * stream then shows one step of lost+1 periods where the loss happened, and
 * every later stamp sits on the true schedule again.
 *
 * Which data the first sample after a gap holds depends on the channel's
 * trigger path. From the second sample after the gap on, every path is on
 * the schedule these stamps follow. The FIRST sample after a gap can carry
 * values that are older by up to the length of the gap: data that reaches the
 * task one dispatch behind (software-triggered modules, the type-2 scan via
 * the LATEST slot) was converted before the gap. A type-1 channel's result is
 * the newest match's conversion only if the ADC overwrites an unread result;
 * the FRM does not say, so that part is inference.
 *
 * Single producer (the timer ISR), single consumer (the priority-9 deferred
 * task). Only the ISR writes gStreamGapTail and the slots; only the task
 * writes gStreamGapHead. Both are free-running; index & mask picks the slot.
 * An event is published before the ISR notifies the task, so it is visible
 * when the task reaches its dispatch. Only a loss event touches the ring; on
 * a normal tick the ISR pays the dispatch counter's increment and the task
 * one compare (head != tail). All of it is reset at Streaming_Start, while
 * the timer is stopped and the task is blocked. */
#define STREAM_GAP_RING_SIZE 8u                  /* a power of two */
typedef struct {
    uint32_t dispatch;   /* the session dispatch that follows the gap */
    uint32_t lost;       /* ticks lost just before it */
} StreamGapEvent;
static StreamGapEvent gStreamGapRing[STREAM_GAP_RING_SIZE];
static volatile uint32_t gStreamGapHead = 0;     /* written by the task */
static volatile uint32_t gStreamGapTail = 0;     /* written by the ISR */
static volatile uint32_t gStreamDispatchIdx = 0; /* ISR: dispatches this session */
static uint32_t gStreamStampOffset = 0;          /* task: lost ticks placed so far */

/* #1726: record a loss of `lost` ticks before `dispatch` (timer ISR). A full
 * ring adds the loss to the newest entry instead: those ticks then show a few
 * dispatches early (at that entry's dispatch, not their own), and every stamp
 * from the dispatch they belong to on is true again. The newest entry
 * is never the one the task is consuming, because the ring is full (8 apart),
 * and the task cannot run while this ISR does. Pure, for
 * tests/host/check_1726_stamps_after_lost_tick.py. */
static inline void StreamGapPush(StreamGapEvent* ring, volatile uint32_t* tail,
                                 uint32_t head, uint32_t dispatch, uint32_t lost) {
    const uint32_t t = *tail;
    if ((t - head) >= STREAM_GAP_RING_SIZE) {
        ring[(t - 1u) & (STREAM_GAP_RING_SIZE - 1u)].lost += lost;
        return;
    }
    ring[t & (STREAM_GAP_RING_SIZE - 1u)].dispatch = dispatch;
    ring[t & (STREAM_GAP_RING_SIZE - 1u)].lost = lost;
    __asm__ __volatile__ ("" ::: "memory");   /* slot before publish */
    *tail = t + 1u;
}

/* #1726: the lost ticks to add before stamping `tickIndex` (deferred task).
 * Takes every entry at or before this dispatch, so an entry is never left
 * behind if a dispatch was ever skipped (the signed difference is exact
 * across a 2^32 wrap). Pure, for the same host test. */
static inline uint32_t StreamGapTake(const StreamGapEvent* ring, volatile uint32_t* head,
                                     uint32_t tail, uint32_t tickIndex) {
    uint32_t h = *head;
    uint32_t add = 0u;
    __asm__ __volatile__ ("" ::: "memory");   /* tail read before slots */
    while (h != tail &&
           (int32_t)(ring[h & (STREAM_GAP_RING_SIZE - 1u)].dispatch - tickIndex) <= 0) {
        add += ring[h & (STREAM_GAP_RING_SIZE - 1u)].lost;
        h++;
    }
    *head = h;
    return add;
}

/* #1018: post-grace subset of gScanStaleDropped, so the session-end summary's
 * "(all post-grace)" total is actually all post-grace. Same storage pattern as
 * its raw twin and gTimerISRCalls, and for the same reason: the timer ISR
 * writes it, so it CANNOT live in gStreamStats (non-volatile, and its other
 * writers rely on taskENTER_CRITICAL, which an ISR must not take). Single
 * writer (this ISR only; PIC32MZ same-source ISRs cannot preempt themselves),
 * so the 32-bit RMW below needs no critical section — identical contract to
 * gScanStaleDropped itself. Folded into the snapshot in Streaming_GetStats
 * under the same critical section as the raw counter, so a reader can never
 * observe Steady > raw. */
static volatile uint32_t gScanStaleDroppedSteady = 0;

/* #982: latches "a session ended with something to report, and the SD
 * subsystem may still add to it." Streaming_Stop() sets this instead of
 * printing immediately, because the stop-time SD teardown
 * (SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK in sd_card_manager.c) runs on
 * app_SDCardTask (priority 5) and cannot be scheduled until the task that
 * called Streaming_Stop() (USB SCPI pri 7, WifiTask pri 2, or streaming_Task
 * pri 6 on the #397 auto-stop) yields — so at the point Streaming_Stop() used
 * to print, that teardown has typically not even started.
 * Streaming_EmitSessionSummary() test-and-clears this exactly once; every
 * call site is a place that KNOWS the SD teardown for this session (if any)
 * has already had its chance to report. Task context only on both sides
 * (Streaming_Stop / Streaming_Start / SCPI_PerformStreamingStop all run in
 * task context) — the test-and-clear is an RMW and takes a critical section
 * per docs/MCU_REFERENCE.md. */
/* ⛔ #1055 r3: A PER-SESSION RECORD, not a flag over live counters.
 *
 * Rounds 1 and 2 produced six races between them, and they had ONE cause: the
 * summary read the LIVE counters at EMIT time and inferred who owned the
 * session from a token someone else might hold. Every site fix moved the
 * window instead of closing it. So the counters are SNAPSHOT at stop into this
 * record, the SD teardown ADDS into it, and whoever emits consumes the record
 * exactly once.
 *
 * What that makes impossible, by construction rather than by guard:
 *   - SYST:STR:STATS:CLEar zeroing the session's data (it touches only the
 *     live counters now; the record is unreachable from it)
 *   - a concurrent stop consuming a summary whose data it never owned --
 *     ownership stops mattering, because there is one record and one consumer
 *   - a terminating path that only flags, since the flag and the data are the
 *     same object
 *
 * Written under taskENTER_CRITICAL at every site. */
static StreamingStats gSessionRecord;
static volatile bool gSessionRecordPending = false;
/* ⛔ #1055 r4: THE SD-TEARDOWN HOLD. While set, the record is not consumed.
 *
 * r3 bounded the data but left the ORDERING open, and r3's audit named the
 * consequence: a second STOP reaches the emit before the first stop's SD
 * teardown has added its discards, consumes the record, and those discards
 * land in a record nobody is waiting on any more.
 *
 * Released by OBSERVING completion -- sd_card_manager_IsIdle() -- rather than
 * by being told, which needs no hook in sd_card_manager.c, whose teardown path
 * fw#1124 is actively changing, so the two rows do not collide.
 *
 * Whoever emits LAST -- the one that finds SD idle -- is the one that
 * consumes, with the teardown's discards already added.
 *
 * ⛔ #1055 r6, THE BLIND LEG OF r5's AUDIT, AND IT REFUTED THE PARAGRAPH THAT
 * USED TO BE HERE. r4 set this hold UNCONDITIONALLY and justified it by
 * claiming "a NON-SD session needs no special case: the manager is already
 * idle, so the first emit attempt releases the hold immediately." That claim
 * is false, and it was mine. sd_card_manager_IsIdle() is true for exactly two
 * states, IDLE and INIT (sd_card_manager.c) -- so a manager parked in DEINIT
 * or ERROR is NOT idle, and a USB-only session that stops after a power-down
 * plus SD:ENA 0 leaves it parked there with nothing to advance it. The hold
 * then never releases and the summary is withheld FOREVER: the exact failure
 * the hold was added to prevent, reintroduced by the fix for it.
 *
 * Two independent corrections, because either alone still fails:
 *   - SET IT ONLY FOR AN SD-LOGGING SESSION. A session that never wrote to SD
 *     has no teardown report to wait for, so the hold is pure risk there.
 *     #1055 r7: the predicate is gSdExpectedThisSession, the latch START
 *     computes -- NOT an ActiveInterface test, which is what r6 used and which
 *     missed USB streaming that ALSO logs to SD. See the read site in
 *     Streaming_Stop() for why the latch is right in both directions.
 *   - BOUND IT ANYWAY. The predicate decides whether to wait at all; it cannot
 *     promise the wait ENDS. A genuinely SD-logging session can still park its
 *     manager off-idle. After STREAMING_SD_HOLD_MAX_MS the record is emitted
 *     with the teardown labelled incomplete -- a summary that states what it is
 *     missing beats both a short one that lies by omission and no summary at
 *     all.
 * The condition removes the common case; the bound removes "forever". r7
 * narrowed the condition and left the bound untouched, which is the point of
 * having both: a wrong predicate is then a LATENCY bug rather than a lost
 * summary, and r6's own defect would have been bounded by it. */
static volatile bool gSessionRecordSdHold = false;
/* When the hold was raised, for the bound above. Wrap-safe: compared only as
 * an unsigned difference, like Streaming_GraceExpiredAt(). */
static volatile TickType_t gSessionRecordHoldSince = 0;
/* How long the hold may withhold the summary before it is emitted with the SD
 * teardown labelled incomplete. 5 s matches SCPI_PerformStreamingStop()'s own
 * bounded SD-idle wait, so the poll's patience is not shorter than the wait
 * that precedes it -- a tighter bound here would make that wait unreachable. */
#define STREAMING_SD_HOLD_MAX_MS 5000u

/* Forward-declared here, above its first CALLER (Streaming_Start's backstop),
 * not beside its definition further down. #1055 r4. */
static void Streaming_EmitSessionSummaryImpl(bool recordDying);

/* #814: rail detection. `gClipLiveMask` is LIVE -- rewritten every tick, so a
 * consumer reading device_status sees the current frame's state rather than a
 * latch it must learn to clear. The other two accumulate for SYST:STR:STATS?.
 *
 * The cumulative pair lives in gStreamStats (clippedSamples /
 * clippedChannelMask) rather than in globals beside this one: they are
 * ordinary session statistics, so the struct's bulk snapshot and its memset
 * reset cover them for free and there is no second copy to fall out of step.
 * Only the LIVE mask needs to be separate -- it is read outside the stats
 * snapshot, by the protobuf encoder and SCPI_SyncQuesBits.
 *
 * EVERY exit from a tick must leave the live mask describing that tick, or it
 * becomes the latch it is documented not to be. The full map, because three
 * separate rounds of review found a path that had been missed:
 *   - delivered sample      -> publish clipMask
 *   - queue push failed     -> publish clipMask (the frame WAS built)
 *   - pool exhausted        -> clear (no frame could be built at all)
 *   - priming suppression   -> neither, and that is safe rather than an
 *                              oversight: priming only happens at session
 *                              start, where Streaming_Start has just cleared
 *                              the mask, so there is nothing stale to strand
 *   - Stop / Init           -> clear
 *
 * Both counters are published ONLY for a sample that is actually delivered --
 * see the publish block next to gStreamStats.totalSamplesStreamed++. A frame
 * suppressed by the priming gate or lost to a full queue describes nothing
 * the consumer ever sees, and the priming window in particular can present
 * a stale cache value that looks exactly like the bottom rail.
 *
 * They are updated inside the same taskENTER_CRITICAL as that counter, which
 * the 64-bit clippedSamples requires anyway (docs/MCU_REFERENCE.md: 64-bit operations
 * always need one) and which makes the two RMWs consistent with their
 * neighbours rather than relying on a single-writer argument. */
static volatile uint32_t gClipLiveMask = 0;      // channels at a rail THIS tick
/* #707/#745: ticks that fired before the session's first shared scan had
 * completed, so no sample could be built. A DRY TICK — not a sample and not a
 * drop; see the emit-path comment.
 *
 * INTERNAL ONLY, deliberately not a reported statistic. It exists solely so
 * TimerISRCalls can be reported as "ticks that produced a sample attempt",
 * which keeps the documented invariant unchanged:
 *   TimerISRCalls == TotalSamplesStreamed + QueueDroppedSamples
 * A dry call is not a generated sample, so it is not counted as one.
 *
 * Subtracted at snapshot time rather than by adjusting gTimerISRCalls itself:
 * that counter is incremented in true ISR context and relies on having exactly
 * one writer (same-source cannot preempt itself, so it needs no critical
 * section). Adding a task-context writer would break that.
 *
 * Writers: the deferred task increments it (under a critical section, since it
 * is an RMW), and Streaming_Init / Streaming_ClearStats zero it. All task
 * context — no ISR writer. */
static volatile uint32_t gDryTicks = 0;
/* #707/#745: latched TRUE at Streaming_Start when at least one ENABLED USER
 * channel takes its value from the shared-scan LATEST cache, i.e. the frame
 * cannot be complete until the session's first scan finishes. The deferred task
 * clears it on the first completed scan, and nothing re-arms it in a session.
 *
 * Deliberately NOT derived from gNeedSharedScan: that is true whenever the scan
 * list is non-empty, which includes a monitoring-only scan (OBDiag=1) in a
 * T1-only session — where the user's channels are read directly via ARDY and
 * ARE ready on tick 0, so suppressing there would discard a good sample.
 *
 * Deliberately NOT reset by Streaming_ClearStats. Mid-session clearing is an
 * intentionally supported operation (see that function), and it also rewinds
 * gScanEosSeq to its primed value — so a condition derived from that seq alone
 * would re-arm the suppression MID-STREAM and start dropping good ticks. A
 * latch that only ever clears keeps the suppression strictly a session-start
 * affair regardless of what a client clears and when, and a client that clears
 * stats immediately after START still gets the protection, which resetting the
 * flag would have silently removed (Qodo #746). */
static volatile bool gPrimingPending = false;

/* #1319: latched TRUE at Streaming_Start when at least one ENABLED USER channel
 * takes its value from the shared MODULE7 scan (same count as gPrimingPending),
 * and FALSE when the scan carries only OBDiag monitoring channels. Unlike
 * gPrimingPending it is NOT cleared on the first scan: it answers "does a
 * scan that fails to complete freeze USER data?" for the whole session.
 *
 * Gates only the STEADY stale counter (the one the session-end summary books
 * as sample loss). The raw ScanStaleDropped still counts every tick whose scan
 * did not complete, because that is a true statement about the scan. But in a
 * T1-only OBDiag=1 session the user's channels are read directly via ARDY, so
 * nothing the user streams is stale; booking those ticks as lost samples made
 * the summary read 142% (E: 5xT1, benchmark 1, 30 kHz, ScanStaleDropped =
 * TimerISRCalls - 1 with 51k samples streamed). Written by Streaming_Start
 * while the timer is stopped; read by the timer ISR (byte, atomic). */
static volatile bool gScanFeedsUser = false;

/* #691: was SD logging expected when this session STARTED?
 *
 * The skipped-byte accounting below used to read the SD manager's LIVE mode.
 * That is self-erasing: the #689 dir-cap firing, a disk-full, or an FS write
 * error all drop the manager out of WRITE mode mid-session, so at the very
 * moment SD output starts being skipped the condition that counts the skip
 * becomes false. SdDroppedBytes stayed at 0 while the archive copy quietly
 * stopped growing, and STATS looked healthy.
 *
 * Latched at Streaming_Start and never re-read from the manager, so the
 * expectation survives whatever happens to SD during the session. Only the
 * USB+SD override path needs it — an ActiveInterface of SD or UsbAndSd is
 * already an unconditional expectation. */
static volatile bool gSdExpectedThisSession = false;

// Log-once flags: each error condition logs once per session via
// LOG_E_SESSION / LOG_I_SESSION macros (gSessionOneShot bitmask in Logger).
// All reset in Streaming_ClearStats() via Logger_ResetSessionOneShots().

// --- Windowed data flow health tracking ---
// Forward declarations (defined after Streaming_ClearStats)
static void Streaming_InitFlowWindow(uint64_t frequency);
static void Streaming_UpdateFlowWindow(bool dropped);
// Double-buffer window: tracks sample attempts and drops over a sliding window
// of N sample periods (where N scales with frequency). Loss percentage is
// recomputed at each window rotation and drives QUES condition bits.
//
// QUES condition bit definitions (must match SCPIInterface.c QUES_* defines):
#define QUES_BIT_DATA_LOSS    (1 << 4)   // Bit 4: windowed sample loss >= 5%
#define QUES_BIT_USB_OVERFLOW (1 << 8)   // Bit 8: USB buffer overflow
#define QUES_BIT_WIFI_OVERFLOW (1 << 9)  // Bit 9: WiFi buffer overflow
#define QUES_BIT_SD_OVERFLOW  (1 << 10)  // Bit 10: SD write failure
#define QUES_BIT_ENCODER_FAIL (1 << 11)  // Bit 11: Encoder failure
#define QUES_BIT_TRANSPORT_DOWN (1 << 12) // Bit 12: all configured transports down >grace (auto-stop fired)
#define QUES_BIT_SPI_BUS_FAULT STREAMING_QUES_SPI_BUS_FAULT // Bit 13: shared SPI4 bus jammed (#589 — suspect SD card); set/cleared externally, survives session clears
#define QUES_BIT_ANALOG_LIMIT (1 << 14) // Bit 14: ADC digital-comparator threshold tripped (#670); derived in SCPI_SyncQuesBits from the comparator latch (not set here)

#define FLOW_WINDOW_MIN   20
#define FLOW_WINDOW_MAX   10000
#define FLOW_LOSS_THRESHOLD_DEFAULT  5

typedef struct {
    uint32_t attempted;
    uint32_t dropped;
} FlowWindow;

// Double-buffer: [0]=previous complete window, [1]=current partial window.
// Loss is computed over both halves for a sliding-window effect.
static FlowWindow gFlowWindow[2] = {{0}};
static uint32_t gFlowWindowCount = 0;      // periods elapsed in current window
static uint32_t gFlowWindowSize = FLOW_WINDOW_MIN; // N, set at streaming start

// User-configurable flow window parameters (set via SCPI, survive across sessions).
// gLossThresholdPct: loss % that triggers QUES_BIT_DATA_LOSS (1-100, default 5).
// gFlowWindowOverride: 0 = auto (clamp(freq*2, 20, 10000)), >0 = explicit size.
static uint32_t gLossThresholdPct = FLOW_LOSS_THRESHOLD_DEFAULT;
static uint32_t gFlowWindowOverride = 0;  // 0 = auto
// Cached SCPI questionable condition bits.  Modified by both the deferred ISR
// task (via Streaming_UpdateFlowWindow) and the streaming task (output overflow
// sites).  Read-modify-write (|=, &=~) uses taskENTER_CRITICAL; plain writes
// (= 0) and reads are atomic on PIC32MZ (32-bit bus) and need no protection.
// Read by SCPI handlers via Streaming_GetQuesBits().  Cleared in Streaming_Stop().
// volatile per #421 — RMW'd by deferred ISR task and streaming task; read by
// SCPI tasks. Critical sections protect the RMW; volatile prevents -O3 from
// caching the value across loop iterations / function calls.
static volatile uint32_t gQuesBits = 0;

// #397 Self-heal transport tracking.  Per-transport tick of "first observed
// unhealthy"; 0 = healthy.  Once (now - downSince) exceeds the grace window,
// the transport is considered dead.  If every transport the session uses
// (ActiveInterface, plus SD when USB also logs to it, #1425)
// is dead at the same time, streaming auto-stops with QUES_BIT_TRANSPORT_DOWN.
// Transient blips (router hiccup, brief USB unenum) ride out and recover.
// Per-transport overflow QUES bits (USB/WiFi/SD) still fire as before for
// pre-grace drops.  Only written from streaming_Task; volatile so external
// debug reads via JTAG see the live value.
static volatile TickType_t gTransportDownSinceUsb = 0;
static volatile TickType_t gTransportDownSinceWifi = 0;
static volatile TickType_t gTransportDownSinceSd = 0;
#define TRANSPORT_GRACE_DEFAULT_SEC 60
#define TRANSPORT_GRACE_MIN_SEC     5
#define TRANSPORT_GRACE_MAX_SEC     300
// volatile: written by SCPI callback context (USBDeviceTask pri 7 or
// app_WifiTask pri 2) and read by streaming_Task (pri 6) every iteration.
// 32-bit write/read is atomic on PIC32MZ; volatile prevents -O3 caching
// the value across the streaming task's tight loop.
static volatile uint32_t gTransportGraceSec = TRANSPORT_GRACE_DEFAULT_SEC;

// #450 — startup-drop grace window.  After each Streaming_Start, drops
// counted before the grace window expires increment ONLY the existing
// *DroppedBytes totals.  Drops counted after the grace expires also
// increment a parallel *DroppedBytesSteady counter, letting callers
// distinguish startup-transient loss (WINC/encoder/buffer ramp) from
// real-data-loss events.  Default 3 s — empirically covers the AP-mode
// association + encoder warmup window observed on the bench.
//
// 32-bit volatile reads/writes are atomic on PIC32MZ; gStreamStartTick
// is written only by streaming_Task at Start and read by the same task
// (and, since #1018, the TIMER_5 ISR) at every drop site.  gLossGraceSec
// CAN be written mid-session — SYSTem:STReam:LOSS:GRACe (SCPI_SetLossGrace,
// SCPIInterface.c) takes effect immediately by design, matching the
// LOSS:THREshold pattern, and is NOT rejected while streaming.  (An earlier
// revision of this comment claimed the setter "rejects mid-stream changes
// per SCPI_SetTransportGraceSec convention" — that described a DIFFERENT
// grace variable, #397's gTransportGraceSec; SCPI_SetLossGrace has never
// had that guard.)  A mid-session change is still race-free: both reads
// below are plain 32-bit atomic loads, so a reader sees the old value or
// the new one, never a torn one — worst case one tick is classified by
// whichever threshold was in effect at the instant it was checked.
static volatile TickType_t gStreamStartTick = 0;
#define LOSS_GRACE_DEFAULT_SEC 3
#define LOSS_GRACE_MIN_SEC     0
#define LOSS_GRACE_MAX_SEC     60
static volatile uint32_t gLossGraceSec = LOSS_GRACE_DEFAULT_SEC;

// Shared grace-window arithmetic. Kept as ONE function taking the caller's
// tick reading, rather than duplicated in task- and ISR-context wrappers,
// so the threshold math can't drift between them (see
// feedback_fix_one_site_leave_the_twin in project memory).
static inline bool Streaming_GraceExpiredAt(TickType_t now) {
    return (TickType_t)(now - gStreamStartTick)
        >= (TickType_t)(gLossGraceSec * configTICK_RATE_HZ);
}

// Returns true once the per-session startup grace has expired.  Cheap
// helper inlined at every drop site; pdMS_TO_TICKS is compile-time
// constant only when arg is constant, hence the multiplication form
// using configTICK_RATE_HZ to avoid runtime division.  TASK CONTEXT ONLY —
// see Streaming_PastStartupGraceFromISR for the ISR-safe form.
static inline bool Streaming_PastStartupGrace(void) {
    return Streaming_GraceExpiredAt(xTaskGetTickCount());
}

// #1018: ISR-context form, for the ONE drop site (gScanStaleDropped, below)
// that increments from true ISR context rather than the deferred task.
// xTaskGetTickCount() is task-context-only in FreeRTOS; calling it from an
// ISR is undefined even though it happens to compile to the same code on
// this port today (portTICK_TYPE_IS_ATOMIC=1 makes both accessors a bare
// load of xTickCount — see FreeRTOS_tasks.c) because that is a port/config
// accident, not a guarantee. xTaskGetTickCountFromISR() is the documented
// ISR-safe accessor and is legal here: TIMER_5 runs at IPL 3
// (plib_evic.c, IPC6SET), at or below configMAX_SYSCALL_INTERRUPT_PRIORITY
// (4), and this same ISR already makes a FreeRTOS FromISR call
// (vTaskNotifyGiveFromISR via Streaming_Defer_Interrupt, below).
static inline bool Streaming_PastStartupGraceFromISR(void) {
    return Streaming_GraceExpiredAt(xTaskGetTickCountFromISR());
}

// SD protobuf metadata field tags for standalone metadata message
/* #1377: analog_in_port_enabled names the channels behind each message's
 * analog_in_data, which carries the session's channels only, in ascending
 * order -- without it a log of AI5 alone has one value per message and
 * nothing that says it is AI5. Bit n set = channel n is in this session's
 * data. It is written from the channel mapping (Streaming_BuildSdFileHeader),
 * NOT from the runtime config that SYSInfo encodes, which also sets bits for
 * enabled private monitoring channels that analog_in_data never carries. */
static const NanopbFlagsArray fields_sd_metadata = {
    .Size = 8,
    .Data = {
        DaqifiOutMessage_timestamp_freq_tag,
        DaqifiOutMessage_analog_in_port_num_tag,
        DaqifiOutMessage_digital_port_num_tag,
        DaqifiOutMessage_device_sn_tag,
        DaqifiOutMessage_device_pn_tag,
        DaqifiOutMessage_device_fw_rev_tag,
        DaqifiOutMessage_analog_in_port_enabled_tag,
        /* #1377: the session logs the digital port (true/false, always
         * encoded), from the same frozen mapping as the analog mask. */
        DaqifiOutMessage_digital_port_logged_tag,
    }
};

#define UNUSED(x) (void)(x)
#ifndef min
#define min(x,y) ((x) <= (y) ? (x) : (y))
#endif // min

#ifndef max
#define max(x,y) ((x) >= (y) ? (x) : (y))
#endif // max

// --- Channel mapping for compact sample pool (#177) ---
// Built at stream start, maps packed array indices to board config channels.
// Used by deferred ISR task (sample population) and all encoders.
//
// Concurrency: Streaming_BuildChannelMapping() is always called before
// pRunTimeStreamConf->IsEnabled is set to true and before the timer ISR starts
// (see SCPI_StartStreaming: BuildChannelMapping → ... → IsEnabled=true →
// Streaming_UpdateState). The deferred ISR task guards all gChannelMapping
// reads behind the IsEnabled check, so the mapping is fully written before
// any reader sees it. On PIC32MZ single-core, no memory barriers are needed.
static AInChannelMapping gChannelMapping = {0};

/* #846: the set of board-config channel indices the mapping above was built
 * from -- its provenance, recorded by Streaming_BuildChannelMapping.
 *
 * The ordering note above is true and is NOT an exclusion.  Nothing stops the
 * runtime config from moving AFTER the build and BEFORE IsEnabled is
 * published, and every "reject while streaming" guard reads
 * `IsEnabled || Running` -- so for that whole window (multi-second on the SD
 * path, which polls for the log file) a CONF:ADC:CHANnel from the OTHER SCPI
 * transport is accepted.  #844 re-validates the frequency cap at the publish
 * point, but a CAP-NEUTRAL swap -- AIN0 for AIN1 -- keeps the channel count
 * and therefore the cap, so it passes that check while this mapping still
 * describes the old set.  csv_encoder then names its columns from the live
 * runtime config and reads the values through this mapping, i.e. the header
 * names one channel and the rows carry another, with every loss counter
 * clean.  SCPI_StartStreamingClaimed compares this against a live recompute
 * inside the same critical section that publishes IsEnabled and refuses the
 * start when they differ.
 *
 * A mask, not a hash: MAX_AIN_CHANNEL indices fit in 64 bits (asserted at the
 * definition of Streaming_ComputeChannelSelection), so the comparison is
 * exact and cannot alias.  Rebuilding the mapping in place at the publish
 * point is deliberately NOT the fix -- the sample pool was already
 * partitioned from the old mapping, so a rebuilt mapping without a
 * re-partition is worse than a stale one.
 *
 * Concurrency: 64-bit, so BOTH the store and the read take a critical section
 * -- docs/MCU_REFERENCE.md's atomicity rule is categorical for 64-bit ("always need a
 * critical section"), and a torn access here would compare half of one mask
 * against half of another, deciding a refusal or an admission on a value that
 * never existed.
 *
 * The narrower argument -- that tearing is unreachable because the only writer
 * is Streaming_BuildChannelMapping, whose three callers (SYST:STR:START,
 * SYST:STR:THRoughput, SYST:STR:WIFI:FINd) all run under the #850
 * session-start claim, with reader == writer -- is true today.  It is not what
 * this rests on: it is an invariant owned by another module, and one unclaimed
 * caller added later would silently retire it.  Two instructions once per
 * START is not a price worth arguing about, so pay it rather than depend on it
 * (Qodo).
 *
 * Per #409 (.bss is not re-zeroed on an MCLR/IPE reset) the initializer is not
 * load-bearing: the only reader reads it immediately after a build, and a
 * hypothetical stale value would cause a spurious refusal, never a silent arm.
 */
static uint64_t gChannelMappingSelection = 0;

/* #1377: whether the session the mapping was built for logs the digital port
 * (DIOGlobalEnable at build time). The SD file header reports it as
 * digital_port_logged. Frozen here, not read live at header time, for the same
 * reason the analog half reads gChannelMappingSelection: the header describes
 * the session that was started. It cannot disagree with the file: DIO:PORt:
 * ENAble is a claimed config setter, refused for the length of a session start
 * (#977) and for as long as IsEnabled || Running, and every build runs under
 * that start claim, so the session's set layout (Streaming_SetDioInSet, #1570)
 * is frozen from this same value. Written with the selection, under the same critical section. */
static bool gChannelMappingDio = false;

// Encoder buffer — allocated from StreamingBufferPool, runtime-adjustable.
// ENCODER_BUFFER_DEFAULT (8192) and ENCODER_BUFFER_MIN (1024) defined in
// StreamingBufferPool.h. Benchmark: 8KB optimal for USB, 16KB helps SD.
//
// Written by SCPI/USB task during StartStreamData while the streaming
// task is suspended on ulTaskNotifyTake (Running == false). Read by the
// streaming task body each iteration of the while(1) loop. Non-volatile:
// see docs/SET_ONCE_POINTER_AUDIT.md — multi-trial bench A/B vs main
// (8 trials × ~400k samples each on this branch and on main, 2026-05-10)
// showed identical encoder-failure rate (2/3.2M on both branches), so the
// qualifier provides no observable behavioral benefit. Stripping saves
// 8 instructions in streaming_Task at -O3.
static uint8_t* buffer = NULL;
static uint32_t bufferSize = 0;

//! Pointer to the board configuration data structure to be set in 
//! initialization
//static tStreamingConfig *pConfigStream;
//! Pointer to the board runtime configuration data structure, to be
//! set in initialization
static StreamingRuntimeConfig *gpRuntimeConfigStream;
//! Pointer to the board configuration data structure, to be
//! set in initialization
static tStreamingConfig *gpStreamingConfig;
//! Indicate if handler is used 
// volatile per #421 — re-entry guard; written and read in timer ISR.
// Without volatile, -O3 may elide the read or hoist it out of the function.
static volatile bool gInTimerHandler = false;
static TaskHandle_t gStreamingInterruptHandle;
static TaskHandle_t gStreamingTaskHandle;

/* #486: cross-task quiescence flags.  Set inside each streaming task's
 * "critical region" — the span where it dereferences resources that
 * SCPI_StartStreaming re-partitions (encoder buffer, sample queue,
 * sample pool, output circular buffers, coherent DMA buffers).
 * SCPI_StartStreaming polls Streaming_TasksAreQuiescent() after
 * Streaming_Stop and before the re-partition, with a bounded wait
 * + vTaskDelay(1) so the lower-priority streaming_Task (pri 6) and
 * higher-priority deferred ISR task (pri 9) can each finish their
 * iteration and clear the flag.
 *
 * uint32_t (not bool) — docs/MCU_REFERENCE.md "Atomicity & Concurrency Rules":
 * 32-bit reads/writes are atomic on the PIC32MZ bus.  volatile keeps
 * the compiler from caching the value across loop iterations.
 * No RMW: writes are unconditional 0 or 1, no |= or &=. */
static volatile uint32_t gStreamingTaskInCritical = 0;

/* #1390: the stats epoch. Streaming_ClearStats() advances it in the same
 * critical section that zeroes gStreamStats, and every AIN/DIO sample is
 * stamped with it when produced (AInPublicSampleList_t.statsEpoch,
 * DIOSample.statsEpoch). A sample counts toward StopDiscarded* only if its
 * stamp equals this value AT THE MOMENT IT IS BOOKED, with the comparison and
 * the add in one critical section (the same lock ClearStats takes): then no
 * clear happened since the sample was produced, its TotalSamplesStreamed
 * increment belongs to the same stats, and StopDiscardedSamples can never
 * exceed TotalSamplesStreamed. A sample queued before a mid-stream
 * STATS:CLEar belongs to the cleared stats. uint8_t: one aligned byte, so a
 * bare read is atomic. */
static volatile uint8_t gStatsEpoch = 0u;

/* #1570: this session's sets carry a digital slot (Streaming_DioInSet). */
static volatile bool gDioInSet = false;

void Streaming_SetDioInSet(bool on) {
    gDioInSet = on;
}

bool Streaming_DioInSet(void) {
    return gDioInSet;
}

/* #1390 (audit r2): the byte epoch can wrap onto a stamp a retained sample
 * still carries -- a blocked host write keeps the queue full while SCPI stays
 * responsive, so 256 clears can land before the samples are freed. Every
 * retained stamp (queued samples, and the open packet's notes) lies in
 * [gOldestLiveEpoch, gStatsEpoch]. Streaming_EpochHorizonResetIfIdle advances
 * gOldestLiveEpoch to gStatsEpoch whenever nothing is retained: no packet open
 * and both sample queues empty. If a clear advances gStatsEpoch onto
 * gOldestLiveEpoch, stamps are ambiguous, so gEpochAliased stops all
 * StopDiscarded* booking until nothing is retained again. That can
 * under-count in that pathological case, never over-count. Both are written
 * only inside critical sections. */
static volatile uint8_t gOldestLiveEpoch = 0u;
static volatile bool gEpochAliased = false;

/* #1390: true from a packet's start until the end of the encoder iteration
 * that built it (iter_done), so the horizon above is not reset while the
 * packet's notes still hold stamps. Written on the streaming task inside
 * critical sections; read by Streaming_EpochHorizonResetIfIdle. */
static volatile bool gEncoderPacketOpen = false;

/* #1390 (audit r4): nonzero while Streaming_DrainSessionSampleQueues runs. A
 * sample it has popped but not yet booked is retained just as a queued one
 * is, so the horizon must not move. Written inside critical sections. */
static volatile uint32_t gDrainActive = 0u;

/* #1390: samples the encoder committed to the packet it is building, and the
 * epoch they were counted in (gPacketNotedEpoch). Only samples stamped with
 * the epoch current at note time are counted; a sample of a NEWER epoch
 * restarts the count, because everything counted before it predates a clear.
 * Written only on the streaming (encoder) task -- the encoders call
 * Streaming_NoteAinEncoded / Streaming_NoteDioEncoded from inside
 * Streaming_Tasks' encode step. Booked into StopDiscarded* only when STOP
 * makes the host-facing write abandon the packet
 * (STREAM_WRITE_RETURN_STOPPED), and only if gPacketNotedEpoch is still
 * current then (Streaming_BookAbandonedPacket). */
static uint32_t gPacketAinNoted = 0u;
static uint32_t gPacketDioNoted = 0u;
static uint8_t  gPacketNotedEpoch = 0u;

/* #1390: a packet's fate on its host-facing output (USB for USB and UsbAndSd,
 * WiFi, or SD for solo SD). DROPPED means a loss counter already took it. */
#define PKT_FATE_NONE    0u
#define PKT_FATE_WRITTEN 1u
#define PKT_FATE_DROPPED 2u

uint8_t Streaming_StatsEpoch(void) {
    return gStatsEpoch;
}

/* Count a committed sample of epoch `e` into the packet (see above). */
static void Streaming_NotePacketSample(uint8_t e, uint32_t* pCount) {
    if (e != gStatsEpoch) {
        return;                 /* produced before a clear: not these stats */
    }
    if (e != gPacketNotedEpoch) {
        /* a clear landed mid-packet: what was counted is pre-clear */
        gPacketNotedEpoch = e;
        gPacketAinNoted = 0u;
        gPacketDioNoted = 0u;
    }
    (*pCount)++;
}

void Streaming_NoteAinEncoded(uint8_t sampleStatsEpoch) {
    Streaming_NotePacketSample(sampleStatsEpoch, &gPacketAinNoted);
}

void Streaming_NoteDioEncoded(uint8_t sampleStatsEpoch) {
    Streaming_NotePacketSample(sampleStatsEpoch, &gPacketDioNoted);
}

/* #1390: if nothing is retained -- no packet open and both sample queues
 * empty -- no live stamp can alias, so move the wrap horizon up to the
 * current epoch and lift any aliasing. A running session drain also retains
 * (gDrainActive). CALLER HOLDS taskENTER_CRITICAL, so a
 * clear cannot land between the emptiness check and the reset. The emptiness
 * checks are 0-tick queue peeks and never block. */
static void Streaming_EpochHorizonResetIfIdle(void) {
    /* #1570: digital samples ride in the sets, so the analog queue is all
     * there is to check. */
    if (!gEncoderPacketOpen && gDrainActive == 0u && AInSampleList_IsEmpty()) {
        gOldestLiveEpoch = gStatsEpoch;
        gEpochAliased = false;
    }
}

/* #1390: book one sample discarded at STOP, if it belongs to the current
 * stats. Compare and add under one critical section so a concurrent
 * Streaming_ClearStats cannot land between them (audit r2). */
static void Streaming_BookStopDiscard(uint8_t e, bool isDio) {
    taskENTER_CRITICAL();
    if (!gEpochAliased && e == gStatsEpoch) {
        if (isDio) {
            gStreamStats.stopDiscardedDioSamples++;
        } else {
            gStreamStats.stopDiscardedSamples++;
        }
    }
    taskEXIT_CRITICAL();
}
static volatile uint32_t gDeferredTaskInCritical = 0;

// Sine wave period for test pattern 6: 256 samples per cycle.
// Integer-only implementation via Q0.16 lookup table —
// eliminates FPU usage in the deferred task so context switches
// don't pay FPU save/restore cost. Table: (sin(i*2π/256)+1)*0.5 scaled
// to [0,65535]. Runtime scaling: (lut[phase] * adcMax) >> 16 is one
// 32-bit multiply + shift, no FPU.
#define SINE_PERIOD 256
static const uint16_t kSineLutQ16[SINE_PERIOD] = {
    32768, 33572, 34375, 35178, 35979, 36779, 37575, 38369,
    39160, 39947, 40729, 41507, 42279, 43046, 43807, 44560,
    45307, 46046, 46777, 47500, 48214, 48919, 49613, 50298,
    50972, 51635, 52287, 52927, 53555, 54170, 54773, 55362,
    55938, 56499, 57047, 57579, 58097, 58600, 59087, 59558,
    60013, 60451, 60873, 61278, 61666, 62036, 62389, 62724,
    63041, 63339, 63620, 63881, 64124, 64348, 64553, 64739,
    64905, 65053, 65180, 65289, 65377, 65446, 65496, 65525,
    65535, 65525, 65496, 65446, 65377, 65289, 65180, 65053,
    64905, 64739, 64553, 64348, 64124, 63881, 63620, 63339,
    63041, 62724, 62389, 62036, 61666, 61278, 60873, 60451,
    60013, 59558, 59087, 58600, 58097, 57579, 57047, 56499,
    55938, 55362, 54773, 54170, 53555, 52927, 52287, 51635,
    50972, 50298, 49613, 48919, 48214, 47500, 46777, 46046,
    45307, 44560, 43807, 43046, 42279, 41507, 40729, 39947,
    39160, 38369, 37575, 36779, 35979, 35178, 34375, 33572,
    32768, 31963, 31160, 30357, 29556, 28756, 27960, 27166,
    26375, 25588, 24806, 24028, 23256, 22489, 21728, 20975,
    20228, 19489, 18758, 18035, 17321, 16616, 15922, 15237,
    14563, 13900, 13248, 12608, 11980, 11365, 10762, 10173,
     9597,  9036,  8488,  7956,  7438,  6935,  6448,  5977,
     5522,  5084,  4662,  4257,  3869,  3499,  3146,  2811,
     2494,  2196,  1915,  1654,  1411,  1187,   982,   796,
      630,   482,   355,   246,   158,    89,    39,    10,
        0,    10,    39,    89,   158,   246,   355,   482,
      630,   796,   982,  1187,  1411,  1654,  1915,  2196,
     2494,  2811,  3146,  3499,  3869,  4257,  4662,  5084,
     5522,  5977,  6448,  6935,  7438,  7956,  8488,  9036,
     9597, 10173, 10762, 11365, 11980, 12608, 13248, 13900,
    14563, 15237, 15922, 16616, 17321, 18035, 18758, 19489,
    20228, 20975, 21728, 22489, 23256, 24028, 24806, 25588,
    26375, 27166, 27960, 28756, 29556, 30357, 31160, 31963,
};

_Static_assert((sizeof(kSineLutQ16) / sizeof(kSineLutQ16[0])) == SINE_PERIOD,
               "kSineLutQ16 must have exactly SINE_PERIOD entries");

/* #549: the pool's active-USB overcommit floor must equal one USB CDC DMA
 * write, so a degraded partition never hands back an active USB ring below
 * the setter floor / CONF:CAP-advertised usb.min. StreamingBufferPool.c can't
 * include the heavyweight UsbCdc.h, so the value is mirrored there and tied
 * here (this TU sees both). */
_Static_assert(STREAMING_USB_ACTIVE_MIN == USBCDC_WBUFFER_SIZE,
               "#549: STREAMING_USB_ACTIVE_MIN must track USBCDC_WBUFFER_SIZE");

/**
 * Generate a synthetic ADC value for test pattern streaming.
 * @param pattern    Pattern type (1-6, see switch cases)
 * @param channel    Channel ID (0-based)
 * @param sampleCount Monotonic sample counter (reset each session)
 * @param adcMax     Maximum ADC raw code (e.g. 4095 for 12-bit, 262143 for 18-bit)
 * @return Synthetic ADC value in [0, adcMax]
 */
static uint32_t Streaming_GenerateTestValue(uint32_t pattern, uint8_t channel,
                                             uint64_t sampleCount, uint32_t adcMax) {
    uint32_t range = adcMax + 1;  // Values from 0 to adcMax inclusive
    switch (pattern) {
        case 1:  // Counter: predictable sequence for integrity verification
            return (uint32_t)((sampleCount + channel) % range);
        case 2:  // Midscale: constant value for consistent encoding size
            return adcMax / 2;
        case 3:  // Fullscale: maximum value for worst-case ProtoBuf size
            return adcMax;
        case 4:  // Walking: channel-dependent ramp for visual verification
            return (uint32_t)(((sampleCount * (channel + 1))) % range);
        case 5: {  // Triangle: ramps up then down, period = 2*adcMax samples
            // Phase offset per channel so multi-channel view is staggered
            uint32_t period = 2 * range;
            uint32_t pos = (uint32_t)((sampleCount + (uint32_t)channel * (range / 4)) % period);
            return (pos < range) ? pos : (period - 1 - pos);
        }
        case 6: {  // Sine: 256-sample period, integer Q0.16 LUT scaling
            uint32_t phase = (uint32_t)((sampleCount + (uint32_t)channel * 32) % SINE_PERIOD);
            /* Scale lut[phase] ∈ [0,65535] to [0,adcMax] with rounding.
             * Multiply by (adcMax+1) and >>16 maps the full Q0.16 range
             * (where 65535 represents ~1.0) to [0,adcMax] exactly; add
             * 0x8000 for round-to-nearest; clamp against the +1 overshoot. */
            uint64_t scaled =
                ((uint64_t)kSineLutQ16[phase] * (uint64_t)(adcMax + 1U) + 0x8000ULL) >> 16;
            if (scaled > adcMax) scaled = adcMax;
            return (uint32_t)scaled;
        }
        default:
            return 0;
    }
}

// --- Channel mapping API ---

/* #846: one index bit per board-config channel slot.  The mask is the exact
 * selection, not a digest, so widening MAX_AIN_CHANNEL past 64 must widen
 * this type -- fail the build rather than silently drop the top slots. */
_Static_assert(MAX_AIN_CHANNEL <= 64,
        "#846: channel-selection mask is 64-bit; widen it if MAX_AIN_CHANNEL grows");

uint64_t Streaming_ComputeChannelSelection(const tBoardConfig* pBoardConfig,
                                           const AInRuntimeArray* pRuntimeChannels) {
    uint64_t selection = 0;

    size_t count = pBoardConfig->AInChannels.Size < pRuntimeChannels->Size
                 ? pBoardConfig->AInChannels.Size : pRuntimeChannels->Size;

    /* The `packed` guard is not bookkeeping here -- it makes the mask record
     * what the mapping actually CONSUMED.  Past MAX_AIN_PUBLIC_CHANNELS the
     * build stops packing, so channels beyond it are not part of the
     * mapping's provenance and must not be part of its fingerprint either. */
    uint8_t packed = 0;
    for (size_t i = 0; i < count && packed < MAX_AIN_PUBLIC_CHANNELS; i++) {
        if (pRuntimeChannels->Data[i].IsEnabled &&
            AInChannel_IsPublic(&pBoardConfig->AInChannels.Data[i])) {
            selection |= ((uint64_t)1u << i);
            packed++;
        }
    }
    return selection;
}

uint8_t Streaming_BuildChannelMapping(const tBoardConfig* pBoardConfig,
                                       const AInRuntimeArray* pRuntimeChannels) {
    memset(&gChannelMapping, 0, sizeof(gChannelMapping));

    /* #846: build FROM the selection mask instead of re-testing the
     * enable/public predicate here.  One predicate in one place is what makes
     * the recorded fingerprint provably describe THIS mapping -- a second
     * copy of the predicate could drift from it and leave the START guard
     * quietly over- or under-sensitive.  The walk below is the same bounded
     * walk as before: the mask has a bit set only for i < count, and at most
     * MAX_AIN_PUBLIC_CHANNELS bits set, so it visits exactly the slots the
     * old inline predicate did, in the same ascending order. */
    const uint64_t selection =
            Streaming_ComputeChannelSelection(pBoardConfig, pRuntimeChannels);

    size_t count = pBoardConfig->AInChannels.Size < pRuntimeChannels->Size
                 ? pBoardConfig->AInChannels.Size : pRuntimeChannels->Size;

    uint8_t packed = 0;
    for (size_t i = 0; i < count && packed < MAX_AIN_PUBLIC_CHANNELS; i++) {
        if ((selection & ((uint64_t)1u << i)) == 0u) {
            continue;
        }
        const AInChannel* ch = &pBoardConfig->AInChannels.Data[i];
        gChannelMapping.channelIds[packed] = ch->DaqifiAdcChannelId;
        gChannelMapping.configIndices[packed] = (uint8_t)i;
        // #541 D-A: T1 (dedicated-module) channels are read directly
        // from their ADC result registers in the deferred task, gated
        // on per-input ARDY.  Record the hardware channel number here
        // so the hot loop doesn't have to chase board-config pointers.
        if (ch->Type == AIn_MC12bADC && ch->Config.MC12b.ChannelType == 1) {
            gChannelMapping.t1DirectMask |= (uint16_t)(1U << packed);
            gChannelMapping.hwChannelIds[packed] =
                    (uint8_t)ch->Config.MC12b.ChannelId;
        }
        packed++;
    }
    gChannelMapping.count = packed;
    /* Published last, after the mapping it describes is complete; 64-bit, so
     * under a critical section -- see the definition's concurrency note. */
    const bool* pDioGlobalEnable =
            BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE);
    taskENTER_CRITICAL();
    gChannelMappingSelection = selection;
    gChannelMappingDio = *pDioGlobalEnable;
    taskEXIT_CRITICAL();
    return packed;
}

const AInChannelMapping* Streaming_GetChannelMapping(void) {
    return &gChannelMapping;
}

uint64_t Streaming_GetChannelMappingSelection(void) {
    uint64_t selection;
    taskENTER_CRITICAL();
    selection = gChannelMappingSelection;
    taskEXIT_CRITICAL();
    return selection;
}

bool Streaming_GetChannelMappingDio(void) {
    return gChannelMappingDio;     /* one byte: a single aligned load */
}

/* #1377 / #1570: does a session started NOW carry the digital port? Two
 * conditions:
 *  - DIO enabled, as frozen with the channel mapping (see gChannelMappingDio);
 *  - not a PIPELINE benchmark: that mode skips the ADC trigger block, and a
 *    session started in it takes no digital sample (#1377 audit r1).
 * Called once by each start path, after the quiesce, and frozen there with
 * Streaming_SetDioInSet: that flag sizes the sample pool's stride (the digital
 * slot) and tells the producer and every encoder whether a set carries one.
 * The SD header's digital_port_logged reads THAT flag (Streaming_DioInSet),
 * not this function, so the header and the set layout cannot disagree:
 * SYST:STR:BENCH takes no start claim, so it can still change in a start
 * path's pre-arm window, and recomputing this later could give a different
 * answer than the layout the session was sized with. Each start path
 * therefore re-checks it at arm (Streaming_DioLayoutMoved) and refuses. */
bool Streaming_SessionLogsDio(void) {
    return Streaming_GetChannelMappingDio() &&
           (gBenchmarkMode != BENCHMARK_PIPELINE);
}

/* #1570 audit: true when a session armed NOW would not match the layout
 * frozen by Streaming_SetDioInSet -- a SYST:STR:BENCH change into or out of
 * PIPELINE inside the pre-arm window. Read at arm, inside the same critical
 * section as the publish; the BENCH setter tests and stores inside one too, so
 * no change can land between this test and the publish. Arming anyway would
 * run a DIO-enabled session with no digital slot (or the reverse), with no
 * error and no counter, so the caller refuses as it does for a moved channel
 * set. */
bool Streaming_DioLayoutMoved(void) {
    return Streaming_SessionLogsDio() != gDioInSet;
}

void Streaming_CountActiveChannels(uint16_t* out_type1Count,
                                   uint16_t* out_totalPublic,
                                   bool* out_hasAD7609) {
    uint16_t type1 = 0;
    uint16_t total = 0;
    bool has7609 = false;

    /* Per docs/MCU_REFERENCE.md: BoardRunTimeConfig_Get / BoardConfig_Get index into
     * static arrays populated at boot and never return NULL. No guard. */
    volatile AInRuntimeArray* rt =
        BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);
    volatile AInArray* cfg =
        BoardConfig_Get(BOARDCONFIG_AIN_CHANNELS, 0);

    size_t count = (cfg->Size < rt->Size) ? cfg->Size : rt->Size;
    for (size_t i = 0; i < count; i++) {
        if (rt->Data[i].IsEnabled != 1) continue;

        if (cfg->Data[i].Type == AIn_AD7609) {
            if (cfg->Data[i].Config.AD7609.IsPublic) {
                has7609 = true;
                total++;
            }
        } else if (cfg->Data[i].Type == AIn_MC12bADC) {
            if (cfg->Data[i].Config.MC12b.IsPublic) {
                total++;
                if (cfg->Data[i].Config.MC12b.ChannelType == 1) {
                    type1++;
                }
            }
        }
    }

    if (out_type1Count  != NULL) *out_type1Count  = type1;
    if (out_totalPublic != NULL) *out_totalPublic = total;
    if (out_hasAD7609   != NULL) *out_hasAD7609   = has7609;
}

/* #1748: scale the byte-bound transport term for the voltage precision, which
 * lengthens CSV/JSON rows, from the board default. NQ1's curves were fitted at
 * its default; NQ2/NQ3 reuse them, so there it under-corrects (#1759). Left alone: protobuf (no
 * formatted text) and raw output mode (CONF:ADC:USECal 2 prints integer codes,
 * so precision does not change the row; USECal is claim-guarded mid-stream like
 * precision, so it is a stable cap input). See StreamingPrecisionCap.h for the
 * row lengths and why the SD-writer term is not scaled. */
static uint32_t Streaming_PrecisionScaledByteTerm(uint32_t hz, StreamingEncoding enc,
                                                  uint32_t nChannels,
                                                  uint32_t precision,
                                                  uint32_t refPrecision,
                                                  bool rawOutput) {
    StreamingRowKind kind;
    switch (enc) {
        case Streaming_Csv:        kind = STREAMING_ROW_CSV;         break;
        case Streaming_CsvCompact: kind = STREAMING_ROW_CSV_COMPACT; break;
        case Streaming_Json:       kind = STREAMING_ROW_JSON;        break;
        default:                   return hz;
    }
    if (rawOutput) {
        return hz;
    }
    return StreamingPrec_ScaleByteTerm(hz, kind, nChannels, precision, refPrecision);
}

uint32_t Streaming_ComputeMaxFreqTermsForConfigIface(StreamingInterface iface,
                                                     StreamingCapTerms* outTerms) {
    uint16_t type1 = 0, total = 0;
    Streaming_CountActiveChannels(&type1, &total, NULL);

    /* BoardRunTimeConfig_Get / BoardConfig_Get never return NULL (docs/MCU_REFERENCE.md). */
    StreamingRuntimeConfig* sc =
        BoardRunTimeConfig_Get(BOARDRUNTIME_STREAMING_CONFIGURATION);
    tBoardConfig* bc = BoardConfig_Get(BOARDCONFIG_ALL_CONFIG, 0);

    /* Session scan list: enabled user-T2 (+ monitoring when OBDiag on). */
    uint32_t scanCount = MC12b_ComputeScanList(true, sc->OnboardDiagEnabled, NULL, NULL);
    uint32_t userT2    = MC12b_ComputeScanList(true, false, NULL, NULL);

    /* Read Encoding ONCE, for EVERY term of the min() below. Deriving the
     * flags from separate reads let a concurrent change between them produce a
     * pair matching NO encoding -- e.g. both 0, the CSV class, for a session
     * that is actually JSON, which would hand JSON the pure-T1 CSV raise that
     * the isJson argument exists to prevent. Worse, the ADDITIVE and TRANSPORT
     * terms could disagree with each other inside one computation: a CSV
     * additive of 15263 min()'d with a JSON transport of 11000 is a cap for a
     * configuration that never existed.
     *
     * One read cannot be internally inconsistent (32-bit loads are atomic on
     * PIC32MZ). The wider start-window race -- an input moving between START's
     * admitting check and the arm -- is a separate problem, closed since #844
     * by re-validating this function's result inside the same critical section
     * that publishes IsEnabled (SCPI_StartStreaming). Both fixes are needed:
     * this one keeps a single computation self-consistent, #844 keeps the
     * admitted computation true of the session that actually starts. */
    StreamingEncoding enc = sc->Encoding;
    /* #1569/#1653: the digital port is a cap input too (the JSON transport term
     * and a digital-only session's channel count), read ONCE for the same reason
     * as Encoding. DIO:PORt:ENAble takes the config-change claim, so it cannot
     * move under an arm that re-validates this computation (#844/#847). */
    const bool* pDio = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE);
    uint32_t dioOn = (pDio != NULL && *pDio) ? 1u : 0u;
    /* #1628: will this session also write an SD log? The SAME predicate START
     * uses to open the log, so the cap is computed for the session START sets
     * up. Read once, like Encoding: every term below sees one answer. SD:ENAble
     * and the file name cannot move under a START that holds its claim (the
     * mid-stream gate, #1353), and the arm re-validates this computation
     * (#844), so the admitted cap stays true of the session that runs. */
    const sd_card_manager_settings_t* pSd =
        BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    bool sdLogging = Streaming_SdLoggingFor(iface,
                                            pSd != NULL && pSd->enable,
                                            pSd != NULL && pSd->file[0] != '\0');
    /* #1748: the voltage precision and raw output mode are cap inputs too (the
     * NQ1 additive term and the transport term), read ONCE for the same reason
     * as Encoding: both terms must see the same precision (fw#1755 audit r3).
     * Both are claim-guarded mid-stream, and the arm re-validates (#844). */
    const uint32_t precision = (uint32_t)sc->VoltagePrecision;
    const bool rawOutput = sc->RawOutputMode;
    const uint32_t refPrecision = (bc != NULL)
            ? (uint32_t)bc->DefaultVoltagePrecision : precision;
    /* #1653: a digital-only session is capped as one channel by the transport
     * and SD-writer terms (see Streaming_CapChannelCount). */
    const uint32_t capChannels = Streaming_CapChannelCount(total, dioOn);

    /* #921: each term is ALSO recorded so the capability document can publish
     * which one binds. They are recorded where they are already computed --
     * this function is not re-entered and Encoding is not re-read -- so a
     * published term always describes the same computation as the returned
     * composite. Terms that do not apply to this configuration stay 0; see the
     * StreamingCapTerms doc comment for why 0 is unambiguous (no producer can
     * return it). The min() arithmetic below is unchanged. */
    uint32_t termAdc      = 0u;
    uint32_t termScan     = 0u;
    uint32_t termSd       = 0u;
    uint32_t termTransport;

    uint32_t maxFreq;
    if (bc != NULL && bc->BoardVariant == 1u && total > 0u) {
        /* NQ1 (#557): freeze-aware additive ADC/scan cap replaces the
         * tick-budget / type1Agg / MC12b_ScanMaxFreq terms below. The prior
         * sweeps were drop-blind and counted frozen scanned data as clean, so
         * those terms were both over-conservative (T1) AND wrong (inflated T2).
         * monitoring channels in the scan = scanCount - userT2 (8 when OBDiag). */
        uint32_t nMon = (scanCount > userT2) ? (scanCount - userT2) : 0u;
        maxFreq = Streaming_AdcAdditiveCap_NQ1(
                type1, userT2, nMon,
                (enc == Streaming_ProtoBuffer) ? 1u : 0u,
                (enc == Streaming_Json) ? 1u : 0u,
                precision);
        termAdc = maxFreq;   /* #921: the term, captured before any min() */
        /* #563: the additive model was fit at the default SAMC. It replaces the
         * EOS-rate/event-rate caps, but the SAMC/divider-dependent scan-busy
         * limit (#539) must still apply so a non-default SAMC can't push the cap
         * above the real scan-retrigger rate. min() with the hardware term only
         * (not full ScanMaxFreq, whose EOS/event caps the additive model supersedes). */
        if (scanCount > 0) {
            uint32_t hwScanMax = MC12b_HardwareScanMaxFreq(scanCount);
            termScan = hwScanMax;   /* #921 */
            if (hwScanMax < maxFreq) maxFreq = hwScanMax;
        }
        /* #574: SD-PB writer-vs-scan cap. The SD writer task loses CPU to the
         * scan's data-ready/EOS ISRs, so scan-armed configs sustain a lower
         * zero-loss SD rate. SD interface, and since #1628 any USB or USB+SD
         * session that logs to SD. A digital-only session gets it in the other
         * branch (#1653). */
        if (Streaming_SdAdditiveApplies(iface, sdLogging)) {
            uint32_t sdMax = Streaming_SdAdditiveCap_NQ1(
                    type1, userT2, nMon,
                    (enc == Streaming_ProtoBuffer) ? 1u : 0u);
            /* #1748: NOT precision-scaled. For CSV/JSON this is the ISR-ceiling
             * placeholder (the transport term, which IS scaled, binds); only
             * protobuf gets a fitted value, and protobuf has no formatted text. */
            termSd = sdMax;   /* #921 */
            if (sdMax < maxFreq) maxFreq = sdMax;
        }
    } else {
        /* NQ2/NQ3 (AD7609 — no MODULE7 scan) and the 0-channel case: legacy
         * conservative formula (#541). Mirror ComputeMaxFreq's ISR_MAX-for-0
         * behavior so disabling the last channel doesn't cap to 0. */
        maxFreq = Streaming_ComputeMaxFreq(type1, total);
        termAdc = maxFreq;   /* #921: legacy envelope occupies the ADC slot here */
        /* #541 D-C shared-scan rate bound (documented-undefined retrigger,
         * FRM §22.3.2 / #539). N_active==0 arms no scan -> no bound. */
        if (scanCount > 0) {
            uint32_t scanMax = MC12b_ScanMaxFreq(scanCount, userT2);
            termScan = scanMax;   /* #921 */
            if (scanMax < maxFreq) maxFreq = scanMax;
        }
        /* #1653: a digital-only NQ1 session gets the SD writer term at
         * nT1 = 1 when it writes SD. OBDiag still arms the scan, so with it on
         * this is the armed 1xT1 cell. */
        if (bc != NULL && bc->BoardVariant == 1u && capChannels > total
                && Streaming_SdAdditiveApplies(iface, sdLogging)) {
            uint32_t nMon = (scanCount > userT2) ? (scanCount - userT2) : 0u;
            uint32_t sdMax = Streaming_SdAdditiveCap_NQ1(
                    capChannels, 0u, nMon,
                    (enc == Streaming_ProtoBuffer) ? 1u : 0u);
            termSd = sdMax;   /* #921 */
            if (sdMax < maxFreq) maxFreq = sdMax;
        }
    }

    /* Per-interface, per-format TRANSPORT cap (#524) applies to ALL variants;
     * binds CSV (byte-bound) below the ADC cap. Interface is a PARAMETER so the
     * capabilities query can compute for the detected interface w/o mutating
     * shared state (#524 Qodo). The isNQ1 flag selects the 252 MHz PB refit
     * (#595 — NQ1-only basis) vs the conservative pre-#595 PB caps for NQ2/NQ3
     * (their wider ADC samples push more PB bytes/sample per Hz). */
    /* #1628: a USB session with an SD log takes the USB+SD curve, the one
     * measured on that workload (see Streaming_SessionTransportMaxFreq). */
    uint32_t transportMax = Streaming_SessionTransportMaxFreq(
            iface, sdLogging, enc, capChannels,
            (bc != NULL && bc->BoardVariant == 1u) ? 1u : 0u, dioOn);
    transportMax = Streaming_PrecisionScaledByteTerm(transportMax, enc, total,
                                                     precision, refPrecision,
                                                     rawOutput);  /* #1748 */
    termTransport = transportMax;   /* #921 */
    if (transportMax < maxFreq) maxFreq = transportMax;

    /* #921: single write point, on the only return path, so outTerms is never
     * left partially filled. maxFreq above is folded from exactly these values,
     * which is what makes min(non-zero terms) == the returned composite an
     * identity rather than a coincidence that could drift. */
    if (outTerms != NULL) {
        outTerms->adcAdditiveHz = termAdc;
        outTerms->transportHz   = termTransport;
        outTerms->scanBoundHz   = termScan;
        outTerms->sdAdditiveHz  = termSd;
        /* The count THIS computation used, so a caller needing the
         * zero-channel case does not have to take a second one that can
         * disagree with it. */
        outTerms->totalChannels = total;
        /* ...and the DIO enable it used, a cap input at zero analog channels
         * since #1653, for the same reason. */
        outTerms->dioOn = (uint8_t)dioOn;
    }
    return maxFreq;
}

uint32_t Streaming_ComputeMaxFreqForConfigIface(StreamingInterface iface) {
    return Streaming_ComputeMaxFreqTermsForConfigIface(iface, NULL);
}

uint32_t Streaming_ComputeMaxFreqForConfig(void) {
    return Streaming_ComputeMaxFreqTermsForConfig(NULL);
}

uint32_t Streaming_ComputeMaxFreqTermsForConfig(StreamingCapTerms* outTerms) {
    StreamingRuntimeConfig* sc =
        BoardRunTimeConfig_Get(BOARDRUNTIME_STREAMING_CONFIGURATION);
    return Streaming_ComputeMaxFreqTermsForConfigIface(sc->ActiveInterface, outTerms);
}

/**
 * @brief Deferred interrupt handler for sample collection.
 *
 * This task runs at high priority and is notified by the timer ISR.
 * It collects the latest ADC and DIO samples into an object pool entry,
 * then pushes the entry to the sample queue for the streaming task.
 *
 * Critical path optimizations:
 * - Uses object pool allocation (O(1)) instead of heap
 * - Uses critical section for atomic sample copy (prevents torn reads)
 * - Triggers next ADC conversion immediately after sample collection
 */
void _Streaming_Deferred_Interrupt_Task(void) {
    /* No portTASK_USES_FLOATING_POINT() — this task is pure integer.
     * sin() in test pattern 6 was replaced with a Q0.16 LUT. Keeping
     * FPU registration off saves 32x 64-bit register save+restore on
     * every context switch with another FPU-registered task (notably
     * streaming_Task when CSV/JSON with VoltagePrecision>0 is active).
     * Measured in Session 12 — P3 Tstd drops from 14 us back to ~6 us. */

    TickType_t xBlockTime = portMAX_DELAY;
    uint8_t i = 0;
    tBoardData * pBoardData = BoardData_Get(
            BOARDDATA_ALL_DATA,
            0);
    tBoardConfig * pBoardConfig = BoardConfig_Get(
            BOARDCONFIG_ALL_CONFIG,
            0);

    StreamingRuntimeConfig * pRunTimeStreamConf = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);

    AInModRuntimeArray * pRunTimeAInModules = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_AIN_MODULES);

    AInPublicSampleList_t *pPublicSampleList=NULL;
    AInSample *pAiSample;

    uint64_t ChannelScanFreqDivCount = 0;

    while (1) {
        /* #735: the return value is the pending count BEFORE this take
         * decrements it, and it was previously discarded. It is the only
         * free signal we have that this iteration is running LATE.
         *
         * pdFALSE decrements by one, so a backlog of K drains as returns
         * K, K-1, ... 2, 1. Every return > 1 means another tick was already
         * queued when this iteration started -- so the ADC ISRs have had the
         * chance to overwrite BOARDDATA_AIN_LATEST since the tick this
         * iteration is stamped for, and the value it emits may belong to a
         * later tick than its stamp says. The final return of 1 is the
         * caught-up iteration and is not counted, which makes the count
         * "iterations that ran behind", not "iterations in a burst".
         *
         * Conservative by construction: a return > 1 means the skew was
         * POSSIBLE, not that it happened -- the ISR may not have fired in that
         * window. It is an upper bound on affected samples, which is the
         * useful direction for a client deciding whether to trust absolute
         * phase alignment. */
        uint32_t pendingTicks = ulTaskNotifyTake(pdFALSE, xBlockTime);
        DioProbe_Toggle(2);  /* probe 2: deferred task wake rate */
        /* True only for a tick the pool-exhausted branch dropped. */
        bool tickDropped = false;

        if (pRunTimeStreamConf->IsEnabled) {
            if (pendingTicks > 1u) {
                /* Critical section around the read-modify-write, per the
                 * project's atomicity rule: ++ is not atomic on PIC32MZ even
                 * though a 32-bit load or store is.
                 *
                 * A single-writer argument would also hold here -- this task
                 * is the only one that increments, and Streaming_ClearStats
                 * zeroes the struct from a LOWER-priority task inside its own
                 * critical section, so it cannot interleave. But the guard is
                 * free where it matters: it sits INSIDE the pendingTicks > 1
                 * branch, which is not taken at any rate the firmware accepts
                 * (measured 0 at the enforced cap on five configurations), so
                 * the common path pays only the compare it already paid.
                 * Cheap certainty beats a correct-but-fragile argument that
                 * the next person has to re-derive. */
                taskENTER_CRITICAL();
                gStreamStats.catchUpSamples++;
                taskEXIT_CRITICAL();
            }
            /* #486 — quiescence flag for cross-task sync against
             * SCPI_StartStreaming re-partition.  Set BEFORE any deref
             * of the sample pool / queue resources that re-partition
             * tears down; the re-check below closes the TOCTOU between
             * the IsEnabled gate above and the flag set.  Memory
             * barrier prevents -O3 from hoisting subsequent non-volatile
             * reads above the volatile flag store.
             *
             * Single-exit goto-cleanup pattern (Qodo pass-3 /improve):
             * all pool-touching exit paths land at `pool_done` which
             * unconditionally clears the flag.  The ADC trigger code
             * below the label runs OUTSIDE the critical region — it
             * only touches board-config statics and ADC peripheral
             * SFRs, none of which re-partition tears down. */
            gDeferredTaskInCritical = 1;
            __asm__ __volatile__ ("" ::: "memory");
            /* #1570: set once this tick's digital port has been driven and
             * read into its set, so the trigger block below does not do it
             * a second time. A pool-exhausted tick (#1651) reaches the
             * trigger block with this still false, so the fallback there
             * drives and reads the port for it. Declared ahead of the gotos
             * below, which jump past its initialiser. */
            bool dioSampled = false;
            if (!pRunTimeStreamConf->IsEnabled) {
                goto pool_done;
            }
            /* #717: deterministic per-tick timestamp. The old path read the
             * ISR-captured shared 1-deep slot (BOARDDATA_STREAMING_TIMESTAMP)
             * once per emitted sample; when the deferred task fell behind at high
             * rate, K catch-up iterations read the SAME latest slot value -> K
             * duplicate msg_time_stamps then a 2-period jump (t,t,t+2p; 0.07%
             * @1kHz -> 15% @5kHz over USB). Now stamp N = gStreamBaseTS +
             * N*gStreamPeriodTicks, race-free:
             *   - gStreamBaseTS is captured in the timer ISR
             *     (Streaming_TimerHandler) on this session's FIRST enabled tick,
             *     atomically with the tick — so no task-wake latency or coalesced
             *     first wake can offset it (audit #722 seed race; supersedes the
             *     deferred-task notifyCount reconstruction).
             *   - gStreamPeriodTicks (config-derived, no timing race) is computed
             *     once in Streaming_Start as the EXACT TMR6-tick count of one
             *     streaming period = (ClockPeriod+1) TMR4/5 cycles * (tsFreq /
             *     streamTimerFreq), which corrects the ~428 ppm drift the naive
             *     floor(tsFreq/rate) had at non-clean-dividing rates (9000 Hz:
             *     4666 vs the real 4668) and composes with the #716 clock fix.
             * gStreamBaseTS is written once per session by the ISR and only read
             * here (uint32 atomic); the task's wake is the ISR's own notify, so
             * the seed is always visible. #533 0->1 handled by the clamp below. */
            /* gStreamTickIndex is the session-relative twin of gTimerISRCalls
             * (#265): one increment per processed tick, so tick N deterministically
             * stamps baseTS + N*periodTicks. The iterations<->notifications<->ISR
             * mapping is guaranteed by the portMAX_DELAY block + pdFALSE take +
             * IsEnabled gate (same invariant as TimerISRCalls == Total+Dropped). */
            /* #1726: ...plus the ticks lost so far this session, placed at
             * the dispatch that follows each gap (see StreamGapPush). Only
             * this task reads or writes gStreamStampOffset. */
            {
                const uint32_t gapTail = gStreamGapTail;
                if (gapTail != gStreamGapHead) {
                    gStreamStampOffset += StreamGapTake(gStreamGapRing, &gStreamGapHead,
                                                        gapTail, gStreamTickIndex);
                }
            }
            uint32_t trigStamp = gStreamBaseTS
                    + (gStreamTickIndex + gStreamStampOffset) * gStreamPeriodTicks;
            if (trigStamp == 0u) trigStamp = 1u;
            /* gStreamTickIndex is also written (=0) by Streaming_Start on the
             * SCPI task (pri<=7). The pri-9 deferred task can't be preempted
             * mid-RMW by a lower-priority writer, and that store only runs while
             * this task is blocked (IsEnabled false through the stop gap,
             * notifications drained) — so no torn interleave is actually
             * reachable. The critical section is kept for symmetry with
             * gTestPatternSampleCount and future-proofing, not because a race is
             * live (#722 / Fable Q4; Compliance 68846). Bounded 32-bit
             * increment — the section stays trivially short. */
            taskENTER_CRITICAL();
            gStreamTickIndex++;
            taskEXIT_CRITICAL();
            DioProbe_PulseStart(3);  /* probe 3: alloc + channel loop + queue push */
            // Use object pool instead of heap allocation (eliminates vPortFree overhead)
            // No heap check needed - pool uses pre-allocated static memory
            pPublicSampleList = AInSampleList_AllocateFromPool();
            if(pPublicSampleList==NULL) {
                // #499: split counter — this path = pool depth too shallow for
                // the configured rate. Distinct from the PushBack-fail path
                // below, which is "queue full / streaming_Task too slow."
                // #483: Steady = post-startup-grace subset (the aggregate
                // queueDroppedSamples stays for back-compat; per-sub-counter
                // Steady variants intentionally not added — the existing
                // aggregate Steady is sufficient for the session-end gating).
                bool pastGrace = Streaming_PastStartupGrace();
                taskENTER_CRITICAL();
                gStreamStats.queueDroppedSamples++;
                gStreamStats.poolExhaustedSamples++;
                if (pastGrace) {
                    gStreamStats.queueDroppedSamplesSteady++;
                }
                /* #814: no frame could be BUILT on this tick, so there is no
                 * current rail state to report -- clear the live mask rather
                 * than leave the last delivered frame's value standing.
                 *
                 * Neither answer is knowable here, and that is the point: the
                 * bit is documented as live, 'a channel is at a rail RIGHT
                 * NOW', explicitly not a latch. A value that survives an
                 * indefinite pool-exhaustion stall IS a latch, and this stall
                 * is the firmware's INTENDED back-pressure regime (see the
                 * solo-USB comment further down), so it can last seconds.
                 * Clearing can under-report a rail that is still physically
                 * present; leaving it stranded QUES bit 0 and device_status
                 * 0x100 at 'clipping now' after the rails had cleared, which
                 * is the failure already fixed on the queue-overflow path.
                 * The cost of clearing is bounded: no samples are reaching the
                 * consumer during this window anyway, the loss itself is
                 * reported loudly by QueueDropped/PoolExhausted and QUES bits
                 * 4/8-13, and the true state is republished by the very next
                 * delivered sample.
                 *
                 * Counters are untouched -- clipping counts stay
                 * delivery-only, so a tick that produced nothing cannot
                 * inflate a statistic about what was streamed.
                 *
                 * The obvious third option -- read the ADC here and publish a
                 * TRUE answer instead of choosing between two falsehoods -- is
                 * rejected deliberately. The T1 path reads ADCDATAx, and that
                 * read CLEARS ARDY (#541 D-A), so sampling it on a drop tick
                 * would consume the conversion the next successful tick is
                 * meant to deliver. Harming the data path to service a status
                 * bit is the wrong trade, and on an already-overloaded tick it
                 * is also the worst moment to add work.
                 *
                 * A consumer can still tell 'not clipping' from 'not knowable'
                 * without a third state, but the signal to use is the STATS
                 * COUNTERS, not the QUES bits: PoolExhaustedSamples and
                 * QueueDroppedSamples are incremented unconditionally right
                 * here, every affected tick. Bit 0 reading 0 while
                 * PoolExhaustedSamples is climbing means 'no current
                 * measurement', not 'measured and clean'.
                 *
                 * Deliberately NOT the QUES loss bits, which an earlier
                 * revision of this comment wrongly promised: this path reaches
                 * only Streaming_UpdateFlowWindow(true), which touches bit 4
                 * alone -- and even that only at a window boundary and only
                 * once windowed loss crosses gLossThresholdPct (default 5%),
                 * so it lags and can stay clear. Bits 8-13 are transport and
                 * bus faults and are never set from here. */
                gClipLiveMask = 0;
                taskEXIT_CRITICAL();
                LOG_E_SESSION(LOG_SESSION_POOL_EXHAUST, "Streaming: Sample pool exhausted");
                Streaming_UpdateFlowWindow(true);
                DioProbe_PulseEnd(3);
                /* #1651: a dropped tick STILL starts its conversion. It used
                 * to `continue` past the trigger block below, so no
                 * software-triggered module (the AD7609 on NQ2/NQ3, a
                 * divided-rate shared scan on NQ1) converted during the
                 * stall. The first tick after it then read the latest value
                 * from before the stall -- seconds old after a long SD or USB
                 * stall -- under a fresh timestamp, and nothing counted it.
                 * Going through pool_done keeps the next delivered sample one
                 * period old, the normal lag, and keeps the divided shared
                 * scan's count in step with the timer through a stall.
                 *
                 * The trigger block touches no pool or queue state, which is
                 * why it already runs outside the quiescence window. It also
                 * advances the test pattern counter once per tick, so this
                 * branch no longer does. dioSampled stays false, so the
                 * trigger block does NOT drive and read the digital port for
                 * it: with no set there is nothing to keep the reading in, and
                 * the walk cost a dropped tick about as much priority-9 time as
                 * a delivered one (see the fallback below).
                 *
                 * The tick also WAKES THE ENCODER at the bottom of the loop,
                 * like every tick (#1570 audit). The encoder may have left a
                 * set queued and gone back to waiting for a notification (a
                 * JSON call that could fit only the metadata header returns
                 * with its one set still queued). If every slot is then in
                 * the queue, no later tick can allocate, so a wake that only
                 * delivered ticks give would never come again and the session
                 * would stall with no data and no error. The wider
                 * digital-slot stride made that reachable with a pool that
                 * used to have room for one more set. */
                tickDropped = true;
                goto pool_done;
            }

            // Fill packed sample using channel mapping (#177).
            // Mapping was built at stream start; packed index j maps to
            // board config index via gChannelMapping.configIndices[j].
            const AInChannelMapping* mapping = &gChannelMapping;
            pPublicSampleList->channelCount = (uint8_t)mapping->count;
            pPublicSampleList->statsEpoch = gStatsEpoch;  // #1390
            pPublicSampleList->validMask = 0;
            // #717 (audit #722 fix 2): stamp the packet with the deterministic
            // per-tick trigStamp computed above, UNCONDITIONALLY and up front.
            // The first cut only set trigStamp on the #541 T1-direct path and the
            // all-invalid post-loop fallback; the normal ADC path and EVERY
            // AD7609/NQ2-NQ3 session stamped from pAiSample->Timestamp (the
            // shared 1-deep slot) -> the same catch-up aliasing (t,t,t+2p) for
            // any T2-first config. Setting it here makes every path (incl.
            // Pipeline/test-pattern/DIO-only) deterministic. trigStamp is >=1
            // (clamped), so the PB encoder never omits msg_time_stamp (it drops
            // the field on Timestamp==0), which retires the old post-loop net.
            pPublicSampleList->Timestamp = trigStamp;

            /* #814: snapshot the mode globals ONCE for this whole sample.
             * Both are written from the SCPI task, so re-reading them per
             * branch lets a mid-frame change disagree with itself: the
             * signedness decision could say 'synthetic' while the value
             * branch produced a sign-extended ADC read, or vice versa. It
             * would also let two channels of the SAME frame take different
             * generator branches. One read, used everywhere below. */
            const uint32_t framePattern = gTestPattern;      /* both are volatile uint32_t */
            const uint32_t frameBenchMode = gBenchmarkMode;
            uint32_t clipMask = 0;   /* #814: rails seen in THIS sample */
#if READ_LOOP_PROFILE
            /* #251: time this loop and nothing else -- it is the per-channel
             * term of the cap model, which is what the probe exists to size.
             * Pure integer (this task has no FPU context, #368/#369) and no
             * LOG_*: the probe must not change what it measures. Accumulated
             * just after the loop's closing brace. */
            const uint32_t readLoopStart = CORETIMER_CounterGet();
#endif
            for (uint8_t j = 0; j < mapping->count; j++) {
                uint8_t cfgIdx = mapping->configIndices[j];

                uint32_t adcMax;
                /* #814: AD7609 codes are SIGNED; MC12b codes are unsigned.
                 * The rail test below has to know which, so record it here
                 * alongside adcMax rather than re-deriving it. */
                bool adcIsSigned;
                // #368: this task is registered as pure-integer (see comment
                // at top of _Streaming_Deferred_Interrupt_Task — no
                // portTASK_USES_FLOATING_POINT()).  The historical bug:
                // Resolution used to be `double`, so the cast in
                // `adcMax = (uint32_t)Resolution - 1;` emitted FPU
                // instructions that picked up register-contamination
                // from FPU-using tasks during context switches, producing
                // garbage like 0x80000FE6 instead of 4095.
                //
                // PR #369 fixed it with hardcoded integer constants here,
                // and a follow-up (see #465) hardened the type system by
                // changing MC12bModuleConfig.Resolution / AD7609Module-
                // Config.Resolution to `uint32_t` in AInConfig.h.  Either
                // defense alone is enough; keeping both means a future
                // contributor can't accidentally re-introduce the bug
                // by reverting one of the two.
                /* #814: signedness describes the VALUE SITTING IN Values[j],
                 * not merely the channel. A test pattern or PIPELINE run
                 * writes a SYNTHETIC unsigned code in [0, adcMax] there --
                 * Streaming_GenerateTestValue has no notion of AD7609's
                 * two's-complement range -- so judging those as signed would
                 * read a perfectly ordinary pattern value as a negative rail. */
                const bool valueIsSynthetic =
                        (frameBenchMode == BENCHMARK_PIPELINE) || (framePattern != 0);
                if (pBoardConfig->AInChannels.Data[cfgIdx].Type == AIn_AD7609) {
                    adcMax = 262143u;  // 18-bit AD7609
                    adcIsSigned = !valueIsSynthetic;
                } else {
                    adcMax = 4095u;    // 12-bit MC12bADC
                    adcIsSigned = false;
                }

                if (frameBenchMode == BENCHMARK_PIPELINE) {
                    // Pipeline: skip ADC entirely, generate synthetic data directly.
                    // Timestamp comes from the streaming timer tick captured by
                    // Streaming_TimerHandler (BOARDDATA_STREAMING_TIMESTAMP) — same
                    // source the ADC ISR uses for AInSample.Timestamp in normal
                    // operation, so PB/CSV/JSON output is consistent across modes.
                    pPublicSampleList->Values[j] =
                        Streaming_GenerateTestValue(framePattern,
                            mapping->channelIds[j],
                            gTestPatternSampleCount, adcMax);
                    pPublicSampleList->validMask |= (1U << j);
                } else if (framePattern != 0) {
                    // Test pattern: always produce deterministic data regardless
                    // of ADC state. Packet Timestamp is the deterministic
                    // trigStamp set once before the loop (#717) — no ADC read
                    // needed here for the timestamp.
                    pPublicSampleList->Values[j] =
                        Streaming_GenerateTestValue(framePattern,
                            mapping->channelIds[j],
                            gTestPatternSampleCount, adcMax);
                    pPublicSampleList->validMask |= (1U << j);
                } else if (mapping->t1DirectMask & (1U << j)) {
                    // #541 D-A: T1 (dedicated-module) result read directly
                    // from the ADC result register, gated on the per-input
                    // ARDY flag (sets at conversion end, clears on ADCDATAx
                    // read — FRM DS60001344E Fig 22-7 / p.22-88).  Replaces
                    // the EOS-task -> LATEST-cache hop, whose freshness
                    // collapsed above ~4.6 kHz because EOSRDY only sets on
                    // full-scan completion and the scan was being
                    // retriggered out-of-spec (#539).  Timing: the T1
                    // conversion completes ~1.3 us after the TMR5 trigger;
                    // this task wakes several us later (ISR->task latency +
                    // pool work above), so ARDY is essentially always set.
                    // Miss policy: NO spin — leave the validMask bit 0 for
                    // this tick (#535 semantics) and count it.
                    uint32_t val;
                    if (MC12b_ReadResult(
                            (ADCHS_CHANNEL_NUM)mapping->hwChannelIds[j],
                            &val)) {
                        pPublicSampleList->Values[j] = val;
                        pPublicSampleList->validMask |= (1U << j);
                        // Packet Timestamp is the deterministic trigStamp set
                        // before the loop (#717) — nothing to set per-channel.
                        // Refresh the LATEST cache so non-streaming readers
                        // (MEAS:VOLT:DC?) stay live during a session.  Same
                        // per-tick work the EOS task used to do at the same
                        // priority — relocated, not added.
                        AInSample wb;
                        wb.Timestamp = trigStamp;
                        wb.Channel = mapping->channelIds[j];
                        wb.Value = val;
                        BoardData_Set(BOARDDATA_AIN_LATEST, cfgIdx, &wb);
                    } else {
                        // Single-writer 32-bit increment — no critical
                        // section needed (deferred task is the only writer).
                        gStreamStats.t1ArdyMisses++;
                        LOG_E_SESSION(LOG_SESSION_T1_ARDY_MISS,
                                "Streaming: T1 ARDY miss (result not ready at read)");
                    }
                } else {
                    // Normal: read real ADC data from BoardData
                    pAiSample = BoardData_Get(BOARDDATA_AIN_LATEST, cfgIdx);
                    if (pAiSample != NULL) {
                        taskENTER_CRITICAL();
                        uint32_t ts = pAiSample->Timestamp;
                        uint32_t val = pAiSample->Value;
                        taskEXIT_CRITICAL();

                        // #533: Timestamp==0 marks the LATEST slot invalid —
                        // Streaming_Start zeroes it so the previous session's
                        // final conversion (parked in this one-deep cache
                        // across the stop gap) can't be re-emitted as the
                        // new session's first sample.  Skipping leaves the
                        // validMask bit 0; the slot revalidates when this
                        // session's first conversion lands (next tick).
                        // A genuine counter reading of 0 can never alias the
                        // sentinel: Streaming_TimerHandler clamps 0 -> 1 at
                        // the single capture point all stamps derive from.
                        // #533 slot-validity gate stays: ts==0 marks the LATEST
                        // slot invalid, so the value + validMask bit are gated on
                        // it. The PACKET Timestamp is the deterministic trigStamp
                        // (#717) and is no longer derived from this per-channel
                        // slot ts — that per-channel derivation was the T2-first
                        // aliasing source the #722 audit flagged (fix 2).
                        if (ts != 0) {
                            pPublicSampleList->Values[j] = val;
                            pPublicSampleList->validMask |= (1U << j);
                        }
                    }
                    // else: bit stays 0 in validMask (invalid)
                }

                /* #814: rail check, once per channel and after every branch
                 * above, so it covers the ADC paths, the T1-direct path and
                 * the test-pattern/PIPELINE paths alike. Only a channel whose
                 * validMask bit is set is judged -- an invalid slot carries no
                 * measurement to be at a rail.
                 *
                 * Both ends count: 0 is as much a rail as full scale. `>=`
                 * rather than `==` on the top so a value that somehow exceeds
                 * the module's range is caught rather than slipping past.
                 *
                 * Integer-only by construction -- this task is registered
                 * pure-integer (no portTASK_USES_FLOATING_POINT), and adcMax
                 * is the uint32_t constant chosen above precisely to keep the
                 * FPU out of this loop (#368/#369). */
                if (pPublicSampleList->validMask & (1U << j)) {
                    const uint32_t v = pPublicSampleList->Values[j];
                    bool railed;
                    if (adcIsSigned) {
                        /* AD7609 stores an 18-bit two's-complement code
                         * SIGN-EXTENDED into this uint32_t (AD7609.c:454 ORs
                         * AD7609_SIGN_EXTEND 0xFFFC0000 when bit 17 is set),
                         * so the code range is -131072..+131071 and the rails
                         * are those extremes -- NOT 0 and adcMax.
                         *
                         * Comparing it unsigned against adcMax is wrong in
                         * both directions and neither failure is quiet: every
                         * ordinary NEGATIVE reading sign-extends to a huge
                         * unsigned value and would be flagged clipped (about
                         * half of all samples on a bipolar +/-10 V board),
                         * while true positive full scale, 131071, is below
                         * adcMax and would never be flagged at all. 0 is
                         * mid-scale here, not a rail.
                         *
                         * Bounds derived from adcMax so they cannot drift from
                         * the board config's Resolution (262144 -> +/-131072). */
                        const int32_t sv = (int32_t)v;
                        const int32_t posRail = (int32_t)(adcMax >> 1);       /* +131071 */
                        const int32_t negRail = -(int32_t)((adcMax >> 1) + 1); /* -131072 */
                        railed = (sv >= posRail) || (sv <= negRail);
                    } else {
                        railed = (v == 0u) || (v >= adcMax);
                    }
                    if (railed) {
                        clipMask |= (1U << j);
                    }
                }
            }
#if READ_LOOP_PROFILE
            {
                /* #251: unsigned subtraction is exact across one wrap of the
                 * 32-bit counter (~34 s at 126 MHz), far beyond any loop.
                 *
                 * One critical section for all three fields. This task is
                 * their only writer and nothing preempts it but ISRs, which
                 * never touch them, so the guard is not what keeps the writes
                 * from interleaving. It is what makes the three land together:
                 * the 64-bit sum and count are not atomic on PIC32MZ, and the
                 * project rule for a 64-bit RMW is a critical section, as
                 * totalSamplesStreamed++ below also follows. O(1) -- three
                 * field updates, no call, no loop, so the time the timer ISR
                 * is masked stays trivially short. */
                const uint32_t readLoopTime = CORETIMER_CounterGet() - readLoopStart;
                taskENTER_CRITICAL();
                gStreamStats.readLoopCycles += readLoopTime;
                gStreamStats.readLoopCount++;
                if (readLoopTime > gStreamStats.readLoopMaxCycles) {
                    gStreamStats.readLoopMaxCycles = readLoopTime;
                }
                taskEXIT_CRITICAL();
            }
#endif


            // #717: every emitted packet already carries the deterministic
            // trigStamp (set before the channel loop, >=1) regardless of mode —
            // Pipeline (no ADC read), DIO-only, and all-AIN-invalid cycles
            // included. The old "fall back to trigStamp if Timestamp==0" net is
            // now provably dead (Timestamp can never be 0 here), so it's retired.
            // The PB encoder omits msg_time_stamp only on Timestamp==0, which no
            // longer occurs.
            /* #707/#745: a tick that fires before the session's FIRST shared
             * scan has completed cannot produce a ready sample, so it must not
             * produce one at all.
             *
             * gScanEosSeq is primed to 1 at start and is incremented only by
             * Streaming_NoteEosFired() from the EOS ISR, so == 1 means "no scan
             * has completed yet this session". Until then the T2 slots are
             * still invalid (the #533 ts != 0 gate), and whether ANY channel
             * appears in the frame depends purely on which channel the scan
             * happened to convert first — the two observed outcomes being:
             *   exactly one channel published  -> partial frame  (#707)
             *   none published                 -> validMask 0, the encoder
             *                                     emits nothing, and it was
             *                                     booked as a lost sample and
             *                                     an encoder failure (#745)
             * The second is why every clean session reported one phantom drop.
             *
             * Neither is a sample and neither is a loss: the ISR fired, but
             * there was nothing ready to emit. A dry call is not a generated
             * sample, so it is not counted as one — gDryTicks is subtracted
             * from the reported TimerISRCalls, leaving the documented invariant
             * exactly as it always was:
             *   TimerISRCalls == TotalSamplesStreamed + QueueDroppedSamples
             * No new statistic is exposed.
             *
             * Gated on the enabled-user-T2 latch, not gNeedSharedScan: a T1-only session
             * with OBDiag=1 has a non-empty scan list (monitoring rides it) but
             * its USER channels are read directly via ARDY and ARE ready on
             * tick 0, so suppressing there would throw away a good sample. Only
             * sessions with an enabled user channel on the cache path pay.
             *
             * Mixed T1+T2 configs do give up one tick of otherwise-valid T1
             * data. That is deliberate: a frame missing its T2 channels is not
             * ready, and frame consistency at session start is worth more than
             * one sample. Self-limiting to the genuine priming window — after
             * the first EOS this is never true again, and a scan that later
             * falls behind is a different condition already counted by
             * ScanStaleDropped. */
            if (gPrimingPending) {
                if (gScanEosSeq == 1u) {          /* no scan completed yet */
                    taskENTER_CRITICAL();
                    gDryTicks++;
                    taskEXIT_CRITICAL();
                    AInSampleList_FreeToPool(pPublicSampleList);
                    /* Deliberately NOT Streaming_UpdateFlowWindow(): the flow
                     * window measures loss, and nothing was lost. */
                    /* Close the probe pulse opened for this iteration — the
                     * early exit would otherwise leave probe 3 asserted and
                     * corrupt every later timing measurement (Qodo #746). */
                    DioProbe_PulseEnd(3);
                    goto pool_done;
                }
                /* First completed scan seen: the cache is live from here on, so
                 * never suppress again this session. */
                gPrimingPending = false;
            }

            /* #1570: the tick's digital sample goes INTO its set, before the
             * set is queued, so the two are delivered whole or lost whole and
             * no encoder has to pair them. This replaces the separate digital
             * queue, whose 256 entries overflowed while the sets stayed queued
             * and then paired a set with a later tick's digital value (CSV) or
             * dropped it (PB). The port is driven and read here rather than
             * after the ADC triggers below, so it is sampled a few
             * microseconds earlier in the tick than before. */
            if (Streaming_DioInSet()) {
                DIO_StreamingSample(&pBoardData->DIOLatest);
                dioSampled = true;
                *AInSample_DioSlot(pPublicSampleList) = AInSample_PackDio(
                        pBoardData->DIOLatest.Mask, pBoardData->DIOLatest.Values);
            }

            if(!AInSampleList_PushBack(pPublicSampleList)){//failed pushing to Q
                // #499: split counter — this path = FreeRTOS queue full,
                // i.e. streaming_Task can't drain fast enough. Distinct from
                // the AllocateFromPool-NULL path above (pool depth shallow).
                // #483: Steady = post-startup-grace subset of the aggregate.
                bool pastGrace = Streaming_PastStartupGrace();
                taskENTER_CRITICAL();
                gStreamStats.queueDroppedSamples++;
                gStreamStats.queueOverflowSamples++;
                if (pastGrace) {
                    gStreamStats.queueDroppedSamplesSteady++;
                }
                taskEXIT_CRITICAL();
                /* #814: the rail state of this frame is real whether or not
                 * the queue took it, and leaving the previous frame's mask in
                 * place would strand device_status / QUES bit 0 reporting
                 * 'clipping now' through a sustained overflow after the rails
                 * had cleared. Published here as well as on the delivery path;
                 * the COUNTERS stay delivery-only, so a dropped frame is
                 * visible live without inflating a statistic about what was
                 * actually streamed. (The priming path deliberately publishes
                 * neither -- there the cache can hold a stale value that looks
                 * exactly like the bottom rail.) */
                /* Guarded on Running, inside a critical section, because
                 * Streaming_Stop clears this mask from TASK context. Without
                 * the guard a deferred iteration already in flight when STOP
                 * ran could publish AFTER that clear and strand the bit set
                 * for the whole idle period -- re-creating the stuck state
                 * this PR exists to remove. Stop writes Running=false BEFORE
                 * it clears the mask, and a critical section cannot be
                 * preempted by another task, so the two orderings are the
                 * only ones possible: publish-then-clear, or see-false-and-
                 * skip. Both end with the mask correctly clear. */
                taskENTER_CRITICAL();
                if (gpRuntimeConfigStream->Running) {
                    gClipLiveMask = clipMask;
                }
                taskEXIT_CRITICAL();
                LOG_E_SESSION(LOG_SESSION_QUEUE_OVERFLOW, "Streaming: Sample queue overflow detected");
                AInSampleList_FreeToPool(pPublicSampleList);  // Use pool!
                Streaming_UpdateFlowWindow(true);
            } else {
                taskENTER_CRITICAL();
                gStreamStats.totalSamplesStreamed++;
                /* #814: publish the rail state for THIS delivered sample.
                 * Live mask is rewritten every delivery, set or clear, so it
                 * describes the current frame rather than the worst so far.
                 * Guarded on Running for the STOP race described on the
                 * queue-overflow path above; the counters are NOT guarded,
                 * because a sample that was genuinely delivered still counts
                 * toward the session total even if STOP lands immediately
                 * after. */
                if (gpRuntimeConfigStream->Running) {
                    gClipLiveMask = clipMask;
                }
                if (clipMask != 0u) {
                    gStreamStats.clippedSamples++;
                    gStreamStats.clippedChannelMask |= clipMask;
                }
                taskEXIT_CRITICAL();
                Streaming_UpdateFlowWindow(false);
            }
            DioProbe_PulseEnd(3);
pool_done:
            /* #486 — exit pool-touching region.  ADC trigger code below
             * does not touch pool / queue / encoder buffer (only board-
             * config statics + ADC peripheral SFRs), so it's safe
             * outside the quiescence window.  The IsEnabled-false
             * re-check `goto`s here to clear the flag without skipping
             * the ADC trigger — at this point streaming is being
             * stopped, but the ADC trigger is idempotent.  The
             * pool-exhausted path comes here too, and must not skip the
             * trigger either (#1651): no path from the top of the loop
             * may bypass this label.
             *
             * Exit barrier (pass-4 Qodo importance-9): pairs with the
             * entry barrier at line 476.  Without it, the compiler at
             * -O3 could sink the final non-volatile pool/queue access
             * past the volatile flag store, defeating the protection
             * on the exit side. */
            __asm__ __volatile__ ("" ::: "memory");
            gDeferredTaskInCritical = 0;

            // Pipeline mode skips ADC hardware entirely (no triggers, no waits).
            // Normal/NoCap modes: with hardware triggering (#282), the timer
            // match event directly triggers MC12bADC modules — only non-HW
            // devices (AD7609, DIO) and divided-rate shared scans need software
            // triggers here.
            if (gBenchmarkMode != BENCHMARK_PIPELINE) {
                DioProbe_PulseStart(4);  /* probe 4: ADC trigger, plus the DIO
                                          * fallback below; a DIO-in-set tick
                                          * sampled the port in probe 3 (#1570) */
                bool hwDed = MC12b_IsHwTriggerDedicated();
                bool hwShd = MC12b_IsHwTriggerShared();
                // #537: the shared (MODULE7) scan carries BOTH the OBDiag
                // monitoring channels AND every Type-2 USER channel, so it
                // must run whenever either consumer needs it.  Gating it on
                // OnboardDiagEnabled alone froze T2 user data in OBDiag=0
                // streams (silently on pre-#535 builds; 100% encoder
                // failures once the #535 validity gate landed).  The EOS
                // task already skips monitoring-channel READS when OBDiag=0,
                // so monitoring stays dormant as intended.
                bool skipShared = !pRunTimeStreamConf->OnboardDiagEnabled &&
                                  !gNeedSharedScan;

                if (pRunTimeStreamConf->ChannelScanFreqDiv == 1) {
                    for (i = 0; i < pRunTimeAInModules->Size; ++i) {
                        if (pBoardConfig->AInModules.Data[i].Type != AIn_MC12bADC) {
                            ADC_TriggerConversion(&pBoardConfig->AInModules.Data[i], MC12B_ADC_TYPE_ALL);
                            continue;
                        }
                        // MC12bADC: determine which trigger types need software
                        bool needSwDed = !hwDed;
                        bool needSwShd = !hwShd && !skipShared;
                        if (needSwDed && needSwShd) {
                            ADC_TriggerConversion(&pBoardConfig->AInModules.Data[i], MC12B_ADC_TYPE_ALL);
                        } else if (needSwDed) {
                            ADC_TriggerConversion(&pBoardConfig->AInModules.Data[i], MC12B_ADC_TYPE_DEDICATED);
                        } else if (needSwShd) {
                            ADC_TriggerConversion(&pBoardConfig->AInModules.Data[i], MC12B_ADC_TYPE_SHARED);
                        }
                        // else: both hw-triggered or shared skipped — no software trigger
                    }
                } else if (pRunTimeStreamConf->ChannelScanFreqDiv != 0) {
                    // Dedicated at full rate, shared at divided rate.
                    for (i = 0; i < pRunTimeAInModules->Size; ++i) {
                        bool isMC12b = (pBoardConfig->AInModules.Data[i].Type == AIn_MC12bADC);
                        if (!(isMC12b && hwDed)) {
                            ADC_TriggerConversion(&pBoardConfig->AInModules.Data[i], MC12B_ADC_TYPE_DEDICATED);
                        }
                    }

                    // Shared at divided rate — skip entirely when hw-triggered
                    // or when onboard diagnostics are disabled.
                    if (!hwShd && !skipShared) {
                        if (ChannelScanFreqDivCount >= pRunTimeStreamConf->ChannelScanFreqDiv) {
                            for (i = 0; i < pRunTimeAInModules->Size; ++i) {
                                ADC_TriggerConversion(&pBoardConfig->AInModules.Data[i], MC12B_ADC_TYPE_SHARED);
                            }
                            ChannelScanFreqDivCount = 0;
                        }
                        ChannelScanFreqDivCount++;
                    }
                }
                /* Drive and read the port on ticks that did not already do it
                 * for their set (#1570): no digital slot this session, or a
                 * tick that never reached the queue (priming, STOP racing in).
                 * Queues nothing.
                 *
                 * NOT on a tick the pool-exhausted branch dropped. The walk
                 * (every channel's enable, data and direction, then the whole
                 * port) made a dropped tick cost about as much priority-9 time
                 * as a delivered one, so an exhausted pool no longer freed the
                 * CPU the encoder needed to drain it. With a shared-scan input
                 * at a high no-cap rate the board then stopped answering USB
                 * and WiFi until the stream stopped. 3.10.0 did not walk the
                 * port on a dropped tick either. Nothing is lost by skipping
                 * it: an output written over SCPI reaches the pin from the
                 * SCPI handler itself, and the reading would be kept nowhere --
                 * a streamed digital sample travels in its own set, and the
                 * next delivered tick reads the port for its set. */
                if (!dioSampled && !tickDropped) {
                    DIO_StreamingSample(&pBoardData->DIOLatest);
                }
                DioProbe_PulseEnd(4);
            }

            // Increment test pattern counter once per ISR tick (after all channels).
            // Deliberately reads the global, NOT the frame snapshot: -Werror
            // showed this point is reachable on paths where the snapshot block
            // never ran, so the snapshot is not in scope here. The counter is
            // per-tick bookkeeping rather than part of the frame's value
            // decision, so the global is the right read.
            if (gTestPattern != 0) {
                taskENTER_CRITICAL();
                gTestPatternSampleCount++;
                taskEXIT_CRITICAL();
            }
        }

        /* Every tick wakes the encoder, a dropped one included (#1570
         * audit; see the pool-exhausted branch). */
        xTaskNotifyGive(gStreamingTaskHandle);

    }
}

void Streaming_Defer_Interrupt(void) {
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    vTaskNotifyGiveFromISR(gStreamingInterruptHandle, &xHigherPriorityTaskWoken);
    portEND_SWITCHING_ISR(xHigherPriorityTaskWoken);
}

static void TSTimerCB(uintptr_t context, uint32_t alarmCount) {

}

/*!
 * Function to manage timer handler
 * @param[in] context    unused
 * @param[in] alarmCount unused
 */
/* #1723: the streaming timer's count since its newest period match, in TMR6
 * ticks. Exact while the TMR6:streaming-timer prescale ratio is an integer (it
 * is 4: 1:2 against 1:8 on the same peripheral clock); otherwise the divide.
 * TimerLostTicksStep rounds to whole periods, so an error under half a period
 * here would not change its count. */
static inline uint32_t TimerSinceMatchTs(uint32_t since) {
    const uint32_t perCycle = gStreamTsPerCycle;
    if (perCycle != 0u) {
        return since * perCycle;
    }
    return (uint32_t)(((uint64_t)since * gStreamPeriodTicks)
                      / (gpRuntimeConfigStream->ClockPeriod + 1u));
}

/* #1723: the match tick 0's entry serves, where the lost-tick reckoning
 * starts. Normally `newest`; but when the next match landed between the flag
 * clear and the count read, `newest` is THAT match, which has its own ISR
 * coming (the rule TimerLostTicksStep applies mid-session), so the reckoning
 * starts one period back. Starting on it would make that ISR's entry see no
 * new match, and a tick lost straight after would go uncounted. Pure, for
 * tests/host/check_1723_timer_ticks_lost.py. */
static inline uint32_t TimerSeedMatch(uint32_t newest, uint32_t sinceTs, uint32_t period,
                                      bool pendingAgain) {
    return (pendingAgain && sinceTs < period / 2u) ? newest - period : newest;
}

/* #1723: one timer ISR entry's lost-tick count. Every entry reads TMR6, then
 * the streaming timer's count, then the timer's interrupt flag, back to back.
 * The count resets at each period match, so `newest` = TMR6 minus the count
 * (as TMR6 ticks, `sinceTs`) is the newest match, as of the count read. It is
 * offset from the true match by the TMR6-to-count read gap, but that gap is a
 * few instructions on every entry, so rounding the distance from the last
 * match accounted for (*lastMatch) to whole periods cancels it exactly, with
 * no schedule to carry and so no anchor error to accumulate.
 *
 * Every match up to the plib's flag clear shared this ISR: one served, the
 * rest lost. A match after the clear set the flag again and gets an ISR of its
 * own. Nothing outranks the timer's priority 3 (plib_evic.c), so from the clear
 * to the flag read is a few instructions and holds at most one match. If it
 * came before the count read it IS `newest`, and the count is tiny; if after,
 * it is not in `newest`, and the count is almost a full period. So "the flag
 * is set and the count is under half a period" says `newest` has its own ISR
 * coming: this entry does not count it, and leaves it for that ISR.
 * TMR6 is free-running 32-bit (PR6 is always 0xFFFFFFFF), so the unsigned
 * difference is exact across a wrap. Pure, for
 * tests/host/check_1723_timer_ticks_lost.py. */
static inline uint32_t TimerLostTicksStep(uint32_t newest, uint32_t sinceTs, uint32_t period,
                                          bool pendingAgain, volatile uint32_t* lastMatch) {
    const uint32_t half = period / 2u;
    const uint32_t diff = newest - *lastMatch;
    uint32_t n;                         /* matches since *lastMatch, newest included */
    if (diff >= 0x80000000u) {
        n = 0u;                         /* behind the last match: a stray entry */
    } else if (diff - half < period) {
        n = 1u;                         /* the usual case, no divide */
    } else {
        n = (diff + half) / period;     /* only when a match was skipped */
    }
    if (n != 0u && pendingAgain && sinceTs < half) {
        n--;                            /* newest has its own ISR coming */
        newest -= period;
    }
    if (n != 0u) {
        *lastMatch = newest;
    }
    return (n > 1u) ? n - 1u : 0u;
}

static void Streaming_TimerHandler(uintptr_t context, uint32_t alarmCount) {
    DioProbe_Toggle(0);  /* probe 0: true timer ISR rate */
    const uint32_t rawTMR = TimerApi_CounterGet(gpStreamingConfig->TSTimerIndex);
    /* #1723: read back to back with rawTMR, in this order (TimerLostTicksStep):
     * the streaming timer's count since its match, then its interrupt flag. */
    const uint32_t sinceMatch = TimerApi_CounterGet(gpStreamingConfig->TimerIndex);
    const bool tickPendingAgain = TimerApi_InterruptPending(gpStreamingConfig->TimerIndex);
    uint32_t valueTMR = rawTMR;
    // #533: Timestamp==0 is reserved as the "LATEST slot invalid" sentinel
    // (Streaming_Start zeroes the per-channel snapshots so a prior session's
    // final conversion can't be re-emitted).  Clamp a genuine counter
    // reading of 0 to 1 so a phase-aligned 2^32 wrap can never alias the
    // sentinel and silently drop a real tick — a one-timer-tick bias
    // (nanoseconds) once per wrap, vs a lost sample.
    if (valueTMR == 0u) valueTMR = 1u;
    BoardData_Set(BOARDDATA_STREAMING_TIMESTAMP, 0, (const void*) &valueTMR);

    // Defensive re-entry guard. PIC32MZ same-source ISRs cannot preempt
    // themselves so this should never trigger, but the existing flag is
    // kept for paranoia. Counter increment is BELOW the guard so the
    // invariant `gTimerISRCalls == samples + queue_drops` holds even if
    // the guard ever fires (preventing this ISR from dispatching work).
    if (gInTimerHandler) return;
    gInTimerHandler = true;

    // ISR-safety contract for gTimerISRCalls (#265):
    //
    // - Storage: declared `static volatile uint64_t` so the compiler cannot
    //   cache the value across statements or elide writes it thinks are dead.
    // - Single writer: ONLY this timer ISR increments gTimerISRCalls. No
    //   other ISR, no task, no DMA callback touches it. Verified via grep.
    // - Increment: 64-bit RMW expands to multiple 32-bit ops on PIC32MZ. It
    //   is safe here because there are no other writers and this ISR cannot
    //   be preempted by itself (same source).
    // - Read side: 64-bit reads are NOT atomic on PIC32MZ. Streaming_GetStats
    //   snapshots gTimerISRCalls inside its existing taskENTER_CRITICAL,
    //   which blocks the timer ISR (priority 1) for a coherent read.
    // - Overflow: 64-bit so it never wraps in practice (~6M years at 90 kHz).
    //
    // IsEnabled gate: Streaming_UpdateState() always cycles Stop→Start, and
    // Streaming_Start() unconditionally re-arms the timer even when
    // IsEnabled is false (existing reset-on-reconfig behavior). The deferred
    // task ignores those notifications, but without this gate the counter
    // would still increment on phantom ISR firings between sessions.
    //
    // Increment AND defer happen INSIDE the IsEnabled check so the invariant
    // TimerISRCalls == TotalSamples + QueueDropped holds exactly: every
    // counted ISR call corresponds to exactly one Defer_Interrupt dispatch,
    // which becomes either a queued sample or a pool-exhaust drop. Gating
    // Defer_Interrupt on IsEnabled also avoids spurious deferred-task
    // wakeups during the Stop→Start reconfig window when the timer is
    // re-armed but streaming is disabled.
    if (gpRuntimeConfigStream != NULL && gpRuntimeConfigStream->IsEnabled) {
        gTimerISRCalls++;
        // #557 scan-stale detector: this tick is a new shared-scan trigger
        // (STRGSRC=TMR5). If a scan is armed but its EOS hasn't fired since the
        // last trigger, the prior scan didn't complete (scan-busy) — its data
        // is stale, so count the tick as a dropped sample. Then re-arm for the
        // scan this tick triggers. 32-bit atomic loads/stores across the timer
        // (pri 1) / EOS ISRs; single writer per global (#563 edge-safe seq).
        //
        // #563: only valid when the HW trigger fires the scan on EVERY tick
        // (STRGSRC=TMR5). In the software divided-trigger path
        // (ChannelScanFreqDiv > 1) the scan isn't retriggered each tick, so a
        // missing EOS between triggers is expected — gating on
        // MC12b_IsHwTriggerShared() avoids overcounting there.
        if (gNeedSharedScan && MC12b_IsHwTriggerShared()) {
            uint32_t eosSeq = gScanEosSeq;                       // 32-bit atomic load
            if (eosSeq == gScanEosSeqSeen) {
                gScanStaleDropped++;                             // no new EOS since last tick -> stale
                /* #1018: gate lives INSIDE the stale branch, not beside it —
                 * staleness is ~0 with the cap in place, so the extra tick
                 * read costs nothing on the normal (non-frozen) path. */
                /* #1319: ...and only when a USER channel rides the scan; a
                 * monitoring-only scan (T1-only, OBDiag=1) freezes no streamed
                 * sample, so it is not loss. Raw counter above is unchanged. */
                if (gScanFeedsUser && Streaming_PastStartupGraceFromISR()) {
                    gScanStaleDroppedSteady++;
                }
            }
            gScanEosSeqSeen = eosSeq;
        }
        // #717 (audit #722): seed the deterministic-timestamp base HERE, in ISR
        // context, on the session's FIRST enabled tick — race-free. valueTMR is
        // this trigger's clamped TMR6 stamp = tick 0's absolute time, so the
        // deferred task (which processes this dispatch as tickIndex 0) stamps
        // baseTS + 0. Capturing it here, atomically with the tick, eliminates the
        // task-side TOCTOU (a coalesced first wake, or ticks firing between the
        // task reading the notify count and the shared slot, could otherwise
        // offset baseTS by K periods and desync #667 correlation). Single writer
        // (same-source ISR can't preempt itself); Streaming_Start clears
        // gStreamTSSeeded while the timer is stopped, so no concurrent write.
        /* #1723: this entry's newest period match (see TimerLostTicksStep). */
        const uint32_t sinceTs = TimerSinceMatchTs(sinceMatch);
        const uint32_t newest = rawTMR - sinceTs;
        if (!gStreamTSSeeded) {
            /* NOTE (#734 audit): this is a SOFTWARE read, not a hardware
             * capture — nothing latches TMR6 at the TMR4/5 compare. baseTS is
             * therefore the match instant plus one TIMER_5 ISR-entry latency
             * (kernel-maskable, so us-scale). Seeded once per session, so it
             * is a FIXED session-wide absolute offset, never per-tick jitter:
             * inter-tick spacing stays exact because periodTicks is
             * config-derived. Relative timing is unaffected; absolute phase
             * alignment against an external event carries this offset, which
             * has never been measured. Do not describe the stamp as the exact
             * match instant. */
            gStreamBaseTS = valueTMR;
            gStreamTSSeeded = 1u;
            /* #1723: tick 0 has no earlier match to measure from, so the
             * lost-tick reckoning starts at the match this entry serves: the
             * step then sees no new match and counts nothing for it. */
            gTimerLastMatch = TimerSeedMatch(newest, sinceTs, gStreamPeriodTicks,
                                             tickPendingAgain);
        }
        {
            /* #1723: count the period matches that got no ISR. */
            const uint32_t lost = TimerLostTicksStep(newest, sinceTs, gStreamPeriodTicks,
                                                     tickPendingAgain, &gTimerLastMatch);
            /* #1726: this dispatch's session index; the deferred task stamps
             * it as gStreamTickIndex == d. */
            const uint32_t d = gStreamDispatchIdx;
            gStreamDispatchIdx = d + 1u;
            if (lost != 0u) {
                gTimerTicksLost += lost;
                /* #1726: before the notify below, so the task sees it. */
                StreamGapPush(gStreamGapRing, &gStreamGapTail, gStreamGapHead, d, lost);
            }
        }
        Streaming_Defer_Interrupt();
    }

    gInTimerHandler = false;

}

void Streaming_SetEncoderBuffer(uint8_t* buf, uint32_t size) {
    if (buf == NULL || size < ENCODER_BUFFER_MIN) return;
    buffer = buf;
    bufferSize = size;
    LOG_I("Encoder buffer: %u bytes", (unsigned)size);
}

uint32_t Streaming_GetEncoderBufferSize(void) {
    /* Plain 32-bit read -- atomic on PIC32MZ, and the value is written once
     * per session by SCPI_StartStreaming before the encoder runs. */
    return bufferSize;
}

/**
 * Write an encoded packet to an output buffer. All-or-nothing semantics:
 * the full packet is written or nothing is. No partial writes, no garbled
 * data at the receiver. Blocks until buffer has space or 10s timeout.
 *
 * Write functions are all-or-nothing: return len (full packet written) or
 * 0 (buffer full). This prevents the "convoy effect" where tiny partial
 * writes burn CPU on mutex lock/unlock without letting the output task drain.
 *
 * @param writeFn      All-or-nothing write function
 * @param buf          Encoded packet to write
 * @param len          Packet size in bytes
 * @param ringCapacity TOTAL capacity of the ring writeFn feeds, in bytes
 *                     (NOT its free space).  0 = unknown, skip the check.
 * @return             len on success, 0 on give-up (interface dead, or a
 *                     packet the ring can never accept — see below)
 */
typedef size_t (*StreamWriteFn)(const char* buf, size_t len);

#define STREAM_WRITE_TIMEOUT_MS 10000  // 10s — assume interface dead

static size_t Streaming_UsbWrite(const char* buf, size_t len) {
    /* #1641: the stream's own entry point, the only USB write that feeds
     * UsbRingMinFreeBytes. Same all-or-nothing, non-blocking contract. */
    return UsbCdc_WriteStreamToBuffer(buf, len);
}

/* #1425: may the encoder wait for room in the USB ring? Only when USB is the
 * session's one output. INTerface 0 with SD logging on writes to both, and
 * waiting for a host that does not read cost the recording most of its samples.
 * sdExpected is the session latch, not the SD ring's current room: a ring that
 * is full for a moment must not turn the waiting back on. */
static inline bool Streaming_UsbMayWait(StreamingInterface active, bool sdExpected) {
    return (active == StreamingInterface_USB) && !sdExpected;
}

/* #486 — distinguish "shutdown-initiated abort" from "true 10 s output
 * timeout" in the caller.  Pass-3 used `==0` for both and disambiguated
 * with an IsEnabled re-read at the call site; pass-5 Qodo /improve
 * tightened this to use distinct sentinel values, so call sites can
 * branch on the return alone without racing IsEnabled.
 *
 *   TIMEOUT = 0      (matches "wrote 0 bytes" — also a real backpressure
 *                     failure that bumps drop counters.  #1021 widened the
 *                     causes it covers from "the interface did not drain in
 *                     10 s" to that OR "the packet is larger than the ring,
 *                     so no drain could ever help"; both mean "give up and
 *                     count the drop", which is all any caller does with it.)
 *   STOPPED = SIZE_MAX  (impossible-to-write count — explicit
 *                     stop-abort, no counter bumps, no log)
 *
 * Any positive return < len is treated as a partial write (currently
 * never produced by writeFn — they're whole-buffer-or-zero — but the
 * sentinel scheme leaves room).
 *
 * SIZE_MAX is from <stdint.h> via streaming.h's transitive includes. */
#define STREAM_WRITE_RETURN_TIMEOUT   ((size_t)0)
#define STREAM_WRITE_RETURN_STOPPED   (SIZE_MAX)

/* #1021: the largest write a ring can EVER accept, given only a partition
 * bookkeeping figure and a free-space reading taken from the ring itself.
 *
 * `poolSize` is authoritative in principle -- every one of the three rings is
 * bound to one region and nothing else (UsbCdc.c `UsbCdc_SetWriteBuffer`,
 * wifi_tcp_server.c `wifi_tcp_server_SetWriteBuffer`, sd_card_manager.c
 * `sd_card_manager_SetCircularBuffer`, all driven from the one partition site
 * in SCPIInterface.c). That region is the ring's StreamingBufferPool slice,
 * except the WiFi ring in the WiFi-only text layout, which lives in the
 * coherent pool (#1727); its caller passes the ring's own size.  But a "never fits" verdict DELETES
 * data, so it must not rest on that correspondence alone: `observedFree` is a
 * reading of the live ring, and free can never exceed capacity, so taking the
 * larger of the two makes a stale or wrong partition figure unable to condemn a
 * packet the ring demonstrably has room for right now.  It only ever widens the
 * bound, never narrows it. */
static size_t Streaming_RingCapacity(uint32_t poolSize, size_t observedFree) {
    return (observedFree > (size_t)poolSize) ? observedFree : (size_t)poolSize;
}

static size_t Streaming_WriteWithRetry(StreamWriteFn writeFn,
                                        const uint8_t* buf, size_t len,
                                        size_t ringCapacity) {
    /* Cache the runtime config pointer locally so all phases use a
     * consistent NULL-checked view (Qodo pass-3 /improve). */
    StreamingRuntimeConfig *cfg = gpRuntimeConfigStream;

    /* #1021: a packet larger than the ring's TOTAL capacity can never be
     * accepted, however long the consumer drains.  All three writeFn are
     * all-or-nothing against CircularBuf_NumBytesFree(), whose maximum is
     * buf_size (CircularBuffer.c: free = buf_size - available), so
     * `len > buf_size` fails identically on an empty ring and a full one.
     * Retrying one costs the FULL 10 s budget below, and the cost is not the
     * packet: the encoder task is blocked for that whole window, so the sample
     * queue and pool behind it overflow and the loss cascades far past the one
     * batch that could not be written.  Give up at once instead; the caller's
     * existing drop bookkeeping is unchanged, it just runs ~10 s sooner.
     *
     * Returning the existing TIMEOUT sentinel rather than a new one is
     * deliberate.  It is (size_t)0 -- byte-identical to "writeFn wrote nothing"
     * -- so every present and future caller that branches on it already treats
     * this correctly, whereas a fourth sentinel would be silently mistaken for
     * a byte count by any site that did not learn about it.  The diagnostic
     * that distinguishes the two causes is logged by the caller, which knows
     * which transport this is. */
    if (ringCapacity != 0u && len > ringCapacity) {
        /* #486 precedence, preserved rather than newly asserted. On the
         * unmodified path an undeliverable write reached the stop check only
         * after its ten phase-1 attempts had all failed -- which they always
         * do, for the reason above -- and was then reported as STOPPED, with
         * no counters and no log. Returning TIMEOUT unconditionally here would
         * book a drop and set a QUES bit for a packet the caller abandoned
         * because streaming had already stopped: the #484 miscount this loop
         * guards against everywhere else. Same `cfg &&` form as the phases
         * below, deliberately -- a NULL cfg means "cannot tell", which keeps
         * the existing fall-through rather than inventing a stop. */
        if (cfg && !cfg->IsEnabled) {
            return STREAM_WRITE_RETURN_STOPPED;
        }
        return STREAM_WRITE_RETURN_TIMEOUT;
    }

    // Phase 1: quick spin — catch in-progress DMA completions
    for (int i = 0; i < 10; i++) {
        if (writeFn((const char*)buf, len) == len) return len;
    }

    /* #486 — abort retries if streaming was stopped.  The caller holds
     * gStreamingTaskInCritical for the full duration of this function;
     * if SCPI is waiting in the quiescence gate (100 ms bound),
     * continuing to retry for up to 10 s would cause STR:START to
     * spuriously fail with the abort error even though the operation
     * would succeed safely.  Lost output bytes are correct semantics
     * here — the user asked to stop, those bytes are stale by the
     * time the next stream starts. */
    if (cfg && !cfg->IsEnabled) return STREAM_WRITE_RETURN_STOPPED;

    // Phase 2: short sleeps — let lower-priority output tasks drain.
    // taskYIELD() only reschedules within the same priority; encoder at 6
    // yielding to SD at 5 is a no-op. vTaskDelay(1) blocks for 1 tick so
    // lower-priority SD task gets CPU to drain its circular buffer (#312).
    for (int i = 0; i < 50; i++) {
        vTaskDelay(1);
        if (writeFn((const char*)buf, len) == len) return len;
        if (cfg && !cfg->IsEnabled) return STREAM_WRITE_RETURN_STOPPED;
    }

    // Phase 3: tick-based backoff — 1ms sleeps, up to 10s timeout.
    // If we reach here, the output is overwhelmed. Block the encoder
    // so backpressure propagates to sample drops (the only acceptable loss).
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(STREAM_WRITE_TIMEOUT_MS);
    while (xTaskGetTickCount() < deadline) {
        vTaskDelay(1);
        if (writeFn((const char*)buf, len) == len) return len;
        if (cfg && !cfg->IsEnabled) return STREAM_WRITE_RETURN_STOPPED;
    }

    LOG_E("Output write timeout (%u ms, %u bytes) - interface dead",
          STREAM_WRITE_TIMEOUT_MS, (unsigned)len);
    return STREAM_WRITE_RETURN_TIMEOUT;
}

/**
 * Compute optimal circular buffer sizes based on active interfaces.
 *
 * Benchmark findings (issue #229, buffer sweep):
 * - USB buffer 4KB-64KB: no throughput difference (USB CDC scheduling is bottleneck)
 * - WiFi buffer 1.4KB-28KB: no throughput difference (WINC1500 SPI frame is bottleneck)
 * - Encoder buffer: 8KB optimal across all formats
 *
 * Strategy: give active interfaces their compile-time defaults (proven sufficient),
 * minimize inactive interfaces. All remaining pool space goes to sample depth.
 */
uint32_t Streaming_RemainderRingSize(uint32_t poolSize, uint32_t otherBufs,
                                     uint32_t sampleBytes, uint32_t reserveSlots,
                                     uint32_t floorSize, uint32_t maxSize,
                                     uint32_t granule) {
    /* 64-bit: reserveSlots x sampleBytes is bounded today (10000 x 74) but the
     * inputs are not typed to say so. +3 covers the partition's 4-byte
     * alignment of the sample region. */
    uint64_t used = (uint64_t)otherBufs + (uint64_t)reserveSlots * sampleBytes + 3u;
    if (used >= poolSize) {
        return floorSize;
    }
    uint64_t ring = (uint64_t)poolSize - used;
    if (ring > maxSize) {
        ring = maxSize;
    }
    if (granule > 1u) {
        ring -= ring % granule;           /* e.g. whole sectors for the SD ring */
    }
    return (ring < floorSize) ? floorSize : (uint32_t)ring;
}

void Streaming_ComputeAutoBuffers(uint32_t* outUsbSize, uint32_t* outWifiSize,
                                   uint32_t* outSdSize, uint32_t* outSdDmaSize,
                                   uint32_t* outUsbDmaSize, uint32_t* outWifiDmaSize,
                                   uint32_t* outEncoderSize, size_t sampleElemSize,
                                   uint32_t* outSampleCount, uint32_t* outWifiCohRing) {
    *outSampleCount = 0u;   /* maximize, unless the SD-only layout says otherwise */
    if (outWifiCohRing != NULL) {
        *outWifiCohRing = 0u;
    }
    StreamingRuntimeConfig* sc = BoardRunTimeConfig_Get(
        BOARDRUNTIME_STREAMING_CONFIGURATION);
    sd_card_manager_settings_t* sd = BoardRunTimeConfig_Get(
        BOARDRUNTIME_SD_CARD_SETTINGS);

    bool hasUsb = (sc->ActiveInterface == StreamingInterface_USB ||
                   sc->ActiveInterface == StreamingInterface_UsbAndSd);
    bool hasWifi = (sc->ActiveInterface == StreamingInterface_WiFi);
    /* SD logging is actually requested only when all three conditions
     * hold: interface allows it (SD or All, or USB with enable+file
     * via SCPI_StartStreaming override), SD is enabled, and a filename
     * is set. Matches sdLoggingRequested in SCPIInterface.c — keeps
     * buffer allocation consistent with actual SD activity, avoids
     * reserving SD space during USB-only streaming when SD is dormant. */
    bool hasSd = (sc->ActiveInterface != StreamingInterface_WiFi) &&
                 sd->enable && sd->file[0] != '\0';
    /* #1727: the WiFi-only text layout puts the ring in the coherent pool.
     * Text encodings are the ones whose encoded sample (CSV, JSON) outweighs
     * its sample slot, so ring bytes buy less time than slots; PB is the
     * opposite (PB16 24.9 B encoded against a 74 B slot) and keeps the
     * streaming-pool ring of #1714. */
    bool wifiCohRing = hasWifi && (outWifiCohRing != NULL) &&
                       (sc->Encoding != Streaming_ProtoBuffer);

    // SD circular now lives in streaming pool (CPU-only, no DMA).
    // Active: full default size. Inactive: minimum (pool needs valid pointer).
    *outSdSize = hasSd ? SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE
                       : STREAMING_SD_CIRCULAR_MIN;

    // DMA write buffers: divide entire coherent pool among active consumers.
    // Inactive interfaces get minimum. Remaining pool space is split
    // among active interfaces — no committed coherent RAM left unused.
    {
        uint32_t pool = CoherentPool_TotalSize();
        uint32_t overhead = 3 * COHERENT_POOL_ALIGNMENT;  // alignment per alloc
        uint32_t sdMin = SD_CARD_MANAGER_MIN_WBUFFER_SIZE;
        uint32_t usbMin = USBCDC_DMA_WBUFFER_MIN;
        uint32_t wifiMin = WIFI_DMA_MIN;

        // Start with minimums for all, then distribute remaining to active.
        *outSdDmaSize   = sdMin;
        *outUsbDmaSize  = usbMin;
        *outWifiDmaSize = wifiMin;

        uint32_t totalMin = sdMin + usbMin + wifiMin + overhead;
        if (wifiCohRing) {
            /* #1727: SD and USB stay at their minimums (neither is a
             * consumer), the WINC staging gets the largest single transfer,
             * and the ring takes every remaining byte. One more allocation,
             * so one more alignment's worth of overhead. The sizes are all
             * multiples of COHERENT_POOL_ALIGNMENT, so the ring is too. */
            _Static_assert(SD_CARD_MANAGER_MIN_WBUFFER_SIZE + USBCDC_DMA_WBUFFER_MIN
                           + WIFI_DMA_COHERENT_RING + 4u * COHERENT_POOL_ALIGNMENT
                           + STREAMING_WIFI_WIFI_ONLY <= COHERENT_POOL_DEFAULT_SIZE,
                           "#1727: the coherent ring must beat the pool ring's floor");
            *outWifiDmaSize = WIFI_DMA_COHERENT_RING;
            *outWifiCohRing = (pool - sdMin - usbMin - WIFI_DMA_COHERENT_RING
                               - 4u * COHERENT_POOL_ALIGNMENT)
                              & ~(COHERENT_POOL_ALIGNMENT - 1u);
        }
        if (!wifiCohRing && pool > totalMin) {
            uint32_t avail = pool - totalMin;

            // Weighted distribution across active interfaces — weights only
            // count for interfaces that are actually active, so `avail` is
            // always fully allocated (no inactive-interface "share" wasted).
            // Ratios (when multiple active): SD=5, USB=3, WiFi=2.  Single-
            // active is the degenerate weighted case (all weight on one).
            //
            // Prior bug (#502 follow-up audit): the activeCount==2 branch
            // wrote `wifiShare = hasWifi ? (avail - sdShare - usbShare) : 0`,
            // which dropped 20% (~24.7 KB) of the coherent pool on the
            // floor for USB+SD streaming.
            uint32_t sdW   = hasSd   ? 5u : 0u;
            uint32_t usbW  = hasUsb  ? 3u : 0u;
            uint32_t wifiW = hasWifi ? 2u : 0u;
            uint32_t totW  = sdW + usbW + wifiW;
            if (totW > 0) {
                uint32_t sdShare   = (avail * sdW)   / totW;
                uint32_t usbShare  = (avail * usbW)  / totW;
                uint32_t wifiShare = (avail * wifiW) / totW;

                // Route the integer-division remainder to the highest-
                // priority active interface (SD > USB > WiFi) so the full
                // `avail` lands somewhere.  totW > 0 guarantees at least
                // one of the three is active, so one of the branches will
                // always absorb the remainder.
                uint32_t accounted = sdShare + usbShare + wifiShare;
                uint32_t rem = (avail > accounted) ? (avail - accounted) : 0u;
                if (rem > 0u) {
                    if (hasSd)        sdShare   += rem;
                    else if (hasUsb)  usbShare  += rem;
                    else              wifiShare += rem;  /* hasWifi true */
                }

                if (hasSd)   *outSdDmaSize   += sdShare;
                if (hasUsb)  *outUsbDmaSize  += usbShare;
                if (hasWifi) *outWifiDmaSize += wifiShare;
            }
            // totW == 0 (degenerate: no active interface — possible if
            // ActiveInterface=SD but sd->enable=false) leaves all three
            // buffers at minimum.  No streaming consumer exists, so the
            // unused RAM doesn't actively hurt — partition will be
            // recomputed when the user re-enables a consumer.
        }
    }

    // Encoder buffer: 16KB when SD active (larger writes reduce SPI overhead),
    // 8KB default otherwise (sufficient for USB/WiFi).
    *outEncoderSize = hasSd ? (ENCODER_BUFFER_DEFAULT * 2) : ENCODER_BUFFER_DEFAULT;

    // Circular buffers: larger buffers reduce retry frequency for
    // all-or-nothing writes, but must leave enough pool for samples.
    //
    // #497: the StreamingInterface enum has no USB+WiFi or WiFi+SD
    // combination — WiFi is always single-interface (see
    // StreamingRuntimeConfig.h:17-22 and the runtime guard at
    // SCPIInterface.c:2823 that refuses WiFi while SD is logging due
    // to the SPI bus conflict).  So `hasWifi` always means "WiFi is
    // the SOLE active interface".  Bump to STREAMING_WIFI_WIFI_ONLY
    // (96 KB) — triples the burst-absorption window vs the prior
    // fixed 32 KB before WINC SPI back-pressure cascades to wst.
    //
    // Sample-pool tradeoff (Qodo PR #501 pass 2): the pool is NOT
    // capped here at 1100; that's only the DEFAULT_AIN_SAMPLE_COUNT.
    // MAX_AIN_SAMPLE_COUNT is 10000, and Partition() in auto mode
    // (sampleCount == 0) sets sampleCount = remaining_pool_bytes /
    // per_sample_bytes (capped at MAX).  So bumping WiFi 32→96 KB
    // shrinks the auto-sized sample pool by ~64 KB / per-sample
    // (≈ 2000 fewer samples at 5×T1's 30 B/sample stride).  That in
    // turn shrinks the FreeRTOS heap used by the AInSample queue —
    // observable as the heap delta in #501 validation (13272 → 4344
    // during wifi_5xT1 @ 2 kHz).  Acceptable tradeoff because
    // SamplePoolMaxUsed measurements on actual workloads are tiny
    // (≤16 across all probed rates per #497 evidence), so even the
    // post-shrink sample pool has 100× burst-absorption headroom for
    // streaming use.
    *outWifiSize = (hasWifi && !wifiCohRing) ? STREAMING_WIFI_WIFI_ONLY
                                             : STREAMING_WIFI_MIN;
    *outUsbSize  = hasUsb  ? STREAMING_USB_DEFAULT    : STREAMING_USB_MIN;

    /* #1631: with SD the ONLY output, the SD ring is what rides out a card
     * stall, and the pool slots carved beyond the sample queue's boot depth
     * are never used. Give the ring that idle remainder, keeping every slot
     * of the boot-size queue. Bench (#1621): a 32 KB ring lost data on 4/4
     * long stalls, a 64 KB ring rode out 3/3.
     *
     * #1641 (i): USB+SD takes the same rule for its SD ring. USB keeps its
     * 64 KB; only slots the queue cannot use move to the SD ring, so at 15-16
     * channels (14 with the digital port), where no slot is idle, nothing
     * changes.
     *
     * #1714: WiFi-only gives its remainder to the WiFi ring, which rides out a
     * delivery pause (a TCP retransmission takes 1-3 s). The extra slots were
     * not used there either: a queue grow that does not fit the heap clamps
     * the pool to the boot depth (AInSampleList_InitializeExternal), and one
     * that fits (12-15 channels, at the heap observed) costs the heap for the
     * rest of the boot. The 96 KB ring stays the floor.
     *
     * The reserve is the BOOT depth, not the live queue capacity (pin3 r1/r2):
     * sizing from a grown queue would shrink this ring for the rest of the boot.
     * Carving fewer slots does not shrink the queue (InitializeExternal only
     * sets the pool capacity) but caps how many samples can wait: a trade. Ring
     * wins because its pause room is unconditional; queue depth helps solo SD
     * only while a packet blocks in WriteWithRetry, and an iteration starting
     * under 128 B free sheds (hasSD). Same choice while the queue is at boot. */
    uint32_t* remainderRing = NULL;
    uint32_t floorSize = 0u;
    uint32_t maxSize = 0u;
    uint32_t granule = 1u;
    if (hasSd) {                 /* SD-only (#1631), USB+SD (#1641 i) */
        remainderRing = outSdSize;
        floorSize = SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE;
        maxSize = STREAMING_SD_CIRCULAR_MAX;
        granule = 512u;          /* whole sectors, as SD:BUFfer requires */
    } else if (hasWifi && !wifiCohRing) {   /* WiFi-only PB (#1714): only the pool bounds it */
        remainderRing = outWifiSize;
        floorSize = STREAMING_WIFI_WIFI_ONLY;
        maxSize = StreamingBufferPool_TotalSize();
        granule = 4u;
    }
    if (remainderRing != NULL) {
        if (sampleElemSize == 0u) {
            sampleElemSize = AInSampleList_ElementSize(MAX_AIN_PUBLIC_CHANNELS);
        }
        const uint32_t reserveSlots = DEFAULT_AIN_SAMPLE_COUNT;
        const uint32_t ringsTotal = *outUsbSize + *outWifiSize + *outSdSize
                                    + *outEncoderSize;
        *remainderRing = Streaming_RemainderRingSize(
            StreamingBufferPool_TotalSize(),
            ringsTotal - *remainderRing,                    /* the other rings */
            (uint32_t)AInSampleList_SlotBytes(sampleElemSize), /* = Partition's slot cost */
            reserveSlots, floorSize, maxSize, granule);
        /* Carve exactly the reserve's slots: the remainder was given to the
         * ring above, and left to maximize the partition would turn its
         * sub-sector leftover (or, at the 128 KB ceiling, a few hundred
         * slots) into extra slots instead. (Before #1727 this also avoided a
         * runtime heap grow of the queue; the queue is now static and sized
         * by the partition, so that reason is gone.) Only when the ring is at
         * its floor (nothing idle) is the old maximize kept. */
        if (*remainderRing > floorSize) {
            *outSampleCount = reserveSlots;
        }
    }
}

/*!
 * Starts the streaming timer
 */
static void Streaming_DrainSessionSampleQueues(void);

static void Streaming_Start(void) {
    if (!gpRuntimeConfigStream->Running) {
        // Buffer and sample pool resize is handled in SCPI_StartStreaming
        // (USB task context) via StreamingBufferPool_Partition before
        // IsEnabled is set.

        // Clear any stale samples from the previous streaming session —
        // AIN queue and (#533) the DIO sample list, which isn't covered by
        // the start-path pool re-init.  Symmetric backstop to the drain in
        // Streaming_Stop, catching a sample pushed by an in-flight
        // deferred-task tick after stop.
        // #1443: drain idle ADC work BEFORE the LATEST invalidation and the
        // priming reset below. IsEnabled is already true, so ADC_Tasks admits
        // nothing new; an idle conversion already in flight would otherwise
        // store a pre-session sample after the invalidation. Not at boot
        // (IsEnabled false; ADC_Init has not run). On expiry START proceeds.
        if (gpRuntimeConfigStream->IsEnabled && !ADC_DrainIdle()) {
            LOG_E("Streaming: idle ADC work did not drain before START (#1443)");
        }

        Streaming_DrainSessionSampleQueues();

        // #533 ROOT CAUSE: invalidate the per-channel BOARDDATA_AIN_LATEST
        // snapshots.  LATEST is a one-conversion-deep cache: the deferred
        // ISR task reads it at tick N to emit the sample for tick N-1's
        // conversion.  The PREVIOUS session's final conversion therefore
        // sits in LATEST across the stop gap (it is never invalidated),
        // and the first tick of the NEXT session would re-read it —
        // emitting one frame carrying the prior session's timestamp,
        // exactly one sample period past that session's last frame (the
        // desktop-observed leftover; HW-reproduced 6/6 on a factory-state
        // device, where no background ADC polling masks the stale stamp).
        // Timestamp=0 marks a slot invalid: the deferred task skips such
        // channels (real-ADC mode) or falls back to the fresh streaming
        // trigger stamp (test-pattern modes).  Plain 32-bit stores are
        // atomic on PIC32MZ (no critical section needed); a concurrent
        // background-poll ISR write is last-writer-wins per field, both
        // outcomes valid.
        {
            const AInArray* pAinCfg = BoardConfig_Get(BOARDCONFIG_AIN_CHANNELS, 0);
            if (pAinCfg != NULL) {
                for (size_t ch = 0; ch < pAinCfg->Size; ch++) {
                    AInSample* pLatest = BoardData_Get(BOARDDATA_AIN_LATEST, ch);
                    if (pLatest != NULL) {
                        pLatest->Timestamp = 0;
                    }
                }
            }
        }

        // Only clear stats when starting a new enabled session.
        // Streaming_UpdateState() calls Stop→Start even on disable,
        // and we need stats to survive for post-session query.
        if (gpRuntimeConfigStream->IsEnabled) {
            /* #982 backstop: flush the PREVIOUS session's deferred summary
             * (if any) before its counters are wiped below. Covers every
             * path that ends a session WITHOUT going through
             * SCPI_PerformStreamingStop() -- chiefly the #397 auto-stop,
             * which calls Streaming_Stop() directly from streaming_Task.
             * Safe against the ordinary Stop-then-Start cycle inside
             * Streaming_UpdateState(): that Start runs with IsEnabled ==
             * false (the SCPI layer hasn't re-enabled yet), so it never
             * enters this block -- SCPI_PerformStreamingStop's own call,
             * after its bounded SD-idle wait, is what fires first for that
             * path. Must run BEFORE Streaming_ClearStats(), which would
             * otherwise wipe the very counters this reads. */
            /* #1055 r6: `recordDying` -- the ONE remaining caller that does
             * not wait. Streaming_ClearStats() below wipes the live counters
             * and this session is about to own the record, so waiting for an
             * SD teardown here would lose the previous summary rather than
             * delay it. Unlike r4's `force`, this skips only the WAITING: if
             * the teardown had not finished, the summary still says so. */
            Streaming_EmitSessionSummaryImpl(true);
            Streaming_ClearStats();
            Streaming_InitFlowWindow(gpRuntimeConfigStream->Frequency);
            /* #870: the SESSION owns its header, so the session's start is
             * what clears "header already sent". This used to live at the end
             * of the stop path instead -- the only caller either encoder reset
             * had -- which made a stop responsible for the NEXT session's
             * header and put the reset in a window a concurrent START can
             * land in: the stop gets past Streaming_UpdateState(), the other
             * transport arms and begins emitting rows, and the stop then
             * resumes and clears the flag underneath it, so a header block
             * appears in the middle of a live stream.
             *
             * Here there is no such window. Streaming_UpdateState() is
             * Stop-then-Start, so by this line the previous session's timer is
             * off and its Running is false; the streaming task is not armed
             * until Streaming_Start() finishes below. The `if (!Running)`
             * guard above also means a START that finds a session already
             * running does NOT reset -- correct, since that session's header
             * has already gone out.
             *
             * Placed beside the test-pattern counter deliberately: same
             * question ("what must be true at sample 0 of a new session"),
             * same enabled-only condition. The disable pass through
             * Streaming_UpdateState() has IsEnabled false and so skips it. */
            csv_ResetEncoder();
            json_ResetEncoder();
            // Reset test pattern counter so each session starts at 0
            taskENTER_CRITICAL();
            gTestPatternSampleCount = 0;
            // #717: reset deterministic-timestamp state for this session. baseTS
            // is seeded in the timer ISR on tick 0 (race-free, audit #722);
            // tickIndex starts at 0 so the first processed dispatch stamps
            // baseTS + 0. periodTicks is computed just below.
            gStreamTSSeeded = 0u;
            gStreamTickIndex = 0;
            /* #1726: the lost-tick placement starts afresh with the stamps. */
            gStreamDispatchIdx = 0u;
            gStreamGapHead = 0u;
            gStreamGapTail = 0u;
            gStreamStampOffset = 0u;
            taskEXIT_CRITICAL();
            // #717: periodTicks is config-derived (not timing), so compute it
            // here once — the EXACT TMR6-tick count of one streaming period:
            // (ClockPeriod+1) TMR4/5 cycles * (tsFreq / streamTimerFreq). The two
            // timers run different prescales (1:8 / 1:2 = 4) and the requested
            // rate is quantized into ClockPeriod by ceiling division
            // (SCPIInterface.c ~3419), so deriving from the ACTUAL configured
            // period + live frequency ratio is exact for every rate (vs the
            // drift-prone floor(tsFreq/rate); composes with #716). Multiply in
            // uint64 first (fits: result <= tsFreq). The timer isn't started
            // until below, so this store races no reader. ClockPeriod is set by
            // SCPI_StartStreaming before this runs; the prescalers are fixed at
            // boot. Exactness holds while the stream:ts prescale ratio is
            // integral; a TS prescale coarser than the stream timer would
            // truncate here and reintroduce per-tick drift.
            gStreamPeriodTicks = Streaming_TimestampTicksPerSample(
                    gpRuntimeConfigStream->ClockPeriod);
            {
                /* #1723: TMR6 ticks per streaming-timer cycle, for
                 * TimerSinceMatchTs; 0 if not an exact integer. */
                const uint32_t cycles = gpRuntimeConfigStream->ClockPeriod + 1u;
                gStreamTsPerCycle = ((gStreamPeriodTicks % cycles) == 0u)
                                  ? (gStreamPeriodTicks / cycles) : 0u;
            }
            /* #730: by the time a session starts, ClockPeriod describes a real
             * rate whoever set it — including the benchmark/finder paths, which
             * poke it directly instead of going through the SCPI setters. Those
             * two then RESTORE the previous period on exit, and restore this
             * flag with it (Streaming_RestoreRateConfigured), so a temporary
             * benchmark stream doesn't leave the flag set over a period nobody
             * configured. */
            Streaming_NoteRateConfigured();
            // #450: anchor the startup-grace window at the start of each
            // enabled session.  Steady drop counters won't increment
            // until xTaskGetTickCount() - gStreamStartTick >= grace.
            gStreamStartTick = xTaskGetTickCount();
        }

        /* Clear encoding buffer once to prevent stale data artifacts in SD files.
         *
         * #1227: START path only. Streaming_UpdateState() is Stop-then-Start
         * unconditionally, so this function also runs on the STOP path
         * (IsEnabled == false), reached from a task above streaming_Task's
         * priority (USB SCPI 7, PowerAndUITask 7). An unguarded clear there can
         * land after streaming_Task has encoded a packet into `buffer` but
         * before Streaming_WriteWithRetry sends it, so the final packet goes out
         * as packetSize zero bytes and corrupts protobuf framing. A stop needs no
         * clear: the next session's START performs it before its first encode. */
        if (gpRuntimeConfigStream->IsEnabled && buffer != NULL) {
            memset(buffer, 0, bufferSize);
        }

        /* #824: a STARTING session gets its own header.
         *
         * The IsEnabled guard is the whole point and was missing (audit round
         * 4). Streaming_UpdateState() is Stop-then-Start UNCONDITIONALLY, so
         * Streaming_Start() also runs on the STOP path -- and an unguarded
         * clear here is therefore still a clear at stop, reached one call
         * deeper. That put back the exact race rounds 2-3 were spent removing:
         * a SYST:STR:STOP landing between a rotation's SYS_FS_FileOpen and its
         * Streaming_GetSdFileHeader() call, leaving that split file with data
         * and no header.
         *
         * Guarded, a stop-path Start leaves the cache alone -- so an in-flight
         * rotation open still finds its header -- and the next real session
         * clears it here before its encoder rebuilds. Safe because only a
         * ROTATION consumes the cache and a rotation needs MAXSize bytes of
         * encoder output first, so the live session has always rebuilt it in
         * time. */
        if (gpRuntimeConfigStream->IsEnabled) {
            gSdHeaderValid = false;
            gSdFirstFileHeaderPending = false;  // #1177: re-armed by the build
        }

        TimerApi_Initialize(gpStreamingConfig->TimerIndex);
        TimerApi_PeriodSet(gpStreamingConfig->TimerIndex, gpRuntimeConfigStream->ClockPeriod);
        TimerApi_CallbackRegister(gpStreamingConfig->TimerIndex, Streaming_TimerHandler, 0);
        // Harmony's TMRx_Initialize (e.g. plib_tmr4.c:80) sets the IEC bit
        // as a side effect — disable it here so the InterruptEnable gate
        // below is authoritative.  Without this defensive disable, the IRQ
        // is armed at boot even though we gate TimerApi_Start on IsEnabled.
        TimerApi_InterruptDisable(gpStreamingConfig->TimerIndex);

        // Arm the timer ISR + start the timer + flip Running only when
        // streaming is truly enabled.  Streaming_Start runs at boot via
        // Streaming_UpdateState's unconditional Stop→Start cycle with
        // IsEnabled=false; pre-fix this set Running=1 unconditionally,
        // lying about hardware state to every consumer checking `Running`
        // alone (HAL/ADC.c:129, SCPIInterface.c:1916 "streaming already
        // active" guard, SCPIADC.c:64/439).  Now the invariant: Running
        // == true iff the timer is actually ticking — see #379.
        // InterruptEnable was previously also unconditional; moving it
        // inside the gate keeps it symmetric with Streaming_Stop's
        // TimerApi_InterruptDisable (which only fires when Running was
        // true), so the timer ISR is never armed-without-source.
        if (gpRuntimeConfigStream->IsEnabled) {
            // Enable hardware ADC triggering only when actually streaming.
            // Streaming_Start runs at boot before ADC_Init — must not
            // write ADCTRG/ADCCON1 until ADC is ready.
            // #541 D-B: rebuild the shared (MODULE7) scan list for this
            // session — enabled T2 user channels, plus monitoring channels
            // when OBDiag=1 (the dead temp sensor is always excluded,
            // erratum 18).  The Harmony boot CSS scanned all 19 inputs
            // regardless of configuration, fixing T_scan at ~216 us and
            // making the #539 EOS collapse channel-count-independent;
            // scanning only what the session uses lets T_scan (and the
            // scan-rate bound) scale with the actual config.
            //
            // The scan is armed iff the session scan list is non-empty.
            // This supersedes the #537 total-based gate: T1 results no
            // longer ride the EOS task while streaming (#541 D-A reads
            // them directly via ARDY), so a T1-only OBDiag=0 session
            // genuinely needs no scan.  The mid-stream-enable edge that
            // forced #537's conservative gate is closed — CONF:ADC:CHANnel
            // and CONF:ADC:OBDiag are both REJECTED while streaming
            // (#116), so the session's scan list cannot go stale.
            {
                uint32_t css1, css2;
                uint32_t scanCount = MC12b_ComputeScanList(
                        true, gpRuntimeConfigStream->OnboardDiagEnabled,
                        &css1, &css2);
                MC12b_ApplyScanList(css1, css2);
                gNeedSharedScan = (scanCount > 0);
                /* #707/#745: enabled USER T2 channels only — monitoring
                 * excluded, no registers written (pure count). */
                gPrimingPending =
                        (MC12b_ComputeScanList(true, false, NULL, NULL) > 0u);
                gScanFeedsUser = gPrimingPending;   /* #1319 */
                /* #691: decide the SD expectation ONCE, here, from what this
                 * session actually asked for.
                 *
                 * Deliberately not in Streaming_ClearStats — a client may call
                 * SYST:STR:STATS:CLEar mid-session, and clearing it there would
                 * drop the expectation for the rest of a session whose SD
                 * logging had already stopped, which is the accounting hole
                 * this fixes.
                 *
                 * And deliberately NOT re-asserted from the encode path. An
                 * earlier revision latched it there whenever SD was in WRITE
                 * mode, which a standalone SYST:STOR:SD:BENCHmark also enters:
                 * running a benchmark during a USB-only stream would latch an
                 * SD expectation the session never had, and every packet after
                 * the benchmark restored mode=NONE would be counted as an SD
                 * drop with no in-session recovery. Reading the live mode had
                 * self-corrected there, so that was a regression this fix
                 * introduced (audit of #752). Session intent is fixed at start;
                 * nothing that happens later should redefine it. */
                {
                    const sd_card_manager_settings_t* sdCfg =
                        (const sd_card_manager_settings_t*)BoardRunTimeConfig_Get(
                            BOARDRUNTIME_SD_CARD_SETTINGS);
                    /* No NULL check. BoardRunTimeConfig_Get() is a switch
                     * that returns NULL only for an INVALID parameter (its
                     * default / NUM_OF_ELEMENTS branch); every named case
                     * returns the address of a member of a static struct.
                     * BOARDRUNTIME_SD_CARD_SETTINGS is a compile-time constant
                     * naming a real case, so this call cannot reach that
                     * branch. Guarding here would also be inconsistent with
                     * every other call site (docs/MCU_REFERENCE.md standing rule). */
                    gSdExpectedThisSession =
                        sdCfg->enable &&
                        (sdCfg->mode == SD_CARD_MANAGER_MODE_WRITE) &&
                        (gpRuntimeConfigStream->ActiveInterface !=
                            StreamingInterface_WiFi);
                }
                // #670: inform (log only) about any Type 2 threshold whose channel
                // isn't in this session's scan — it won't monitor stream samples,
                // but stays armed for idle/MEAS and keeps its latch (persistence).
                AdcThreshold_RevalidateForStream();
            }
            // #541 D-A: clear any Type 1 result parked since the last idle
            // poll — ARDY would still be set and the direct-read path would
            // emit the stale conversion as this session's first T1 sample
            // (same class as the #533 LATEST invalidation above).
            MC12b_DrainType1Results();
            bool hwShared = (gpRuntimeConfigStream->OnboardDiagEnabled ||
                             gNeedSharedScan) &&
                            (gpRuntimeConfigStream->ChannelScanFreqDiv <= 1);
            MC12b_ConfigureHardwareTrigger(true, hwShared);

            // #292: EOS stays enabled across all modes. The EOS deferred
            // task now reads T1 user channels (moved from ADC_DATA3 ISR),
            // so disabling EOS would break T1 streaming. OBDiag=0 gating
            // is handled in the task body (skips monitoring reads when
            // Running && !OnboardDiagEnabled).

            // Order matters: publish Running=1 BEFORE arming the IRQ
            // and starting the timer.  Streaming_TimerHandler itself
            // gates on IsEnabled (not Running), so this is NOT about
            // protecting the ISR — it's about async TASK consumers
            // (HAL/ADC.c:129 EOS deferred task, SCPI handlers) that
            // could otherwise observe Running=0 for a few cycles while
            // the timer is already ticking, producing inconsistent
            // hardware-state reads.
            //
            // #1226 audit r6: a stop can clear IsEnabled after the check
            // above. Its Streaming_Stop() then sees Running == false and
            // tears nothing down, so publishing Running unconditionally left
            // the hardware armed for a session nobody owns ("already
            // streaming" after the next power-up). Re-check and commit in one
            // critical section: a stop that cleared IsEnabled first is
            // honoured here; one that clears it after sees Running and tears
            // down. Register writes only, so the section is short.
            bool committed = false;
            taskENTER_CRITICAL();
            if (gpRuntimeConfigStream->IsEnabled) {
                gpRuntimeConfigStream->Running = 1;
                TimerApi_InterruptEnable(gpStreamingConfig->TimerIndex);
                TimerApi_Start(gpStreamingConfig->TimerIndex);
                committed = true;
            }
            taskEXIT_CRITICAL();
            if (!committed) {
                MC12b_ConfigureHardwareTrigger(false, false);
                MC12b_RestoreIdleScanList();
            }
        }
    }
}

/*!
 * #397 Self-heal: check the health of every transport selected by
 * ActiveInterface.  Returns true if every configured transport has been
 * unhealthy for longer than the grace window (auto-stop trigger);
 * returns false otherwise.  Recovered transports clear their down-since
 * counter and log a recovery line.
 */
static bool Streaming_AllConfiguredTransportsDead(StreamingRuntimeConfig *cfg) {
    TickType_t now = xTaskGetTickCount();
    TickType_t graceTicks = pdMS_TO_TICKS((TickType_t)gTransportGraceSec * 1000U);
    bool wantUsb = (cfg->ActiveInterface == StreamingInterface_USB ||
                    cfg->ActiveInterface == StreamingInterface_UsbAndSd);
    bool wantWifi = (cfg->ActiveInterface == StreamingInterface_WiFi);
    /* #1425: USB with SD logging on records too, so a pulled cable alone must
     * not end the session. */
    bool wantSd  = (cfg->ActiveInterface == StreamingInterface_SD ||
                    cfg->ActiveInterface == StreamingInterface_UsbAndSd ||
                    (cfg->ActiveInterface == StreamingInterface_USB &&
                     gSdExpectedThisSession));

    bool usbDead = false, wifiDead = false, sdDead = false;

    if (wantUsb) {
        if (UsbCdc_IsConfigured()) {
            if (gTransportDownSinceUsb != 0) {
                LOG_I("Streaming: USB transport recovered");
                gTransportDownSinceUsb = 0;
            }
        } else {
            /* #1648: read the tracker ONCE. Streaming_ClearStats() zeroes it from
             * the SCPI task, and a second read after that clear measured
             * now - 0, the whole uptime, so a transport down for a second read
             * as dead. 0 = healthy; arming stores now. At tick 0 it stores the tick
             * BEFORE (all ones), never 1: a tracker ahead of now makes now - since
             * wrap to ~2^32 and read as dead on any later pass in that tick. One
             * tick behind, it reads dead at most 1 ms early (the grace is >= 5 s). */
            TickType_t since = gTransportDownSinceUsb;
            if (since == 0) {
                since = (now == 0) ? (TickType_t)-1 : now;
                gTransportDownSinceUsb = since;
            }
            usbDead = ((now - since) >= graceTicks);
        }
    } else {
        gTransportDownSinceUsb = 0;
    }

    if (wantWifi) {
        /* #1072: WiFi streaming is only delivered while a TCP client holds the
         * slot. Association alone said "healthy" after the client vanished (a
         * killed app, a phone out of range), so this timer never started and
         * the device streamed into nothing until the pool was exhausted, for
         * as long as nobody noticed. The client slot is freed when the WINC
         * reports the socket closed -- a FIN/RST at once, a peer that just
         * went silent once TCP gives up on it -- and the grace window below
         * then still lets a client that reconnects in time keep the session. */
        if (wifi_manager_IsWiFiConnected() && wifi_tcp_server_HasActiveClient()) {
            if (gTransportDownSinceWifi != 0) {
                LOG_I("Streaming: WiFi transport recovered");
                gTransportDownSinceWifi = 0;
            }
        } else {
            TickType_t since = gTransportDownSinceWifi;   /* once: #1648 */
            if (since == 0) {
                since = (now == 0) ? (TickType_t)-1 : now;
                gTransportDownSinceWifi = since;
            }
            wifiDead = ((now - since) >= graceTicks);
        }
    } else {
        gTransportDownSinceWifi = 0;
    }

    if (wantSd) {
        if (sd_card_manager_IsWriteReady()) {
            if (gTransportDownSinceSd != 0) {
                LOG_I("Streaming: SD transport recovered");
                gTransportDownSinceSd = 0;
            }
        } else {
            TickType_t since = gTransportDownSinceSd;   /* once: #1648 */
            if (since == 0) {
                since = (now == 0) ? (TickType_t)-1 : now;
                gTransportDownSinceSd = since;
            }
            sdDead = ((now - since) >= graceTicks);
        }
    } else {
        gTransportDownSinceSd = 0;
    }

    bool anyConfigured = wantUsb || wantWifi || wantSd;
    if (!anyConfigured) return false;

    bool allDead = true;
    if (wantUsb)  allDead = allDead && usbDead;
    if (wantWifi) allDead = allDead && wifiDead;
    if (wantSd)   allDead = allDead && sdDead;
    return allDead;
}

uint32_t Streaming_GetTransportGraceSec(void) {
    return gTransportGraceSec;
}

bool Streaming_SetTransportGraceSec(uint32_t sec) {
    if (sec < TRANSPORT_GRACE_MIN_SEC || sec > TRANSPORT_GRACE_MAX_SEC) {
        return false;
    }
    gTransportGraceSec = sec;
    return true;
}

// #450 — startup-drop grace window getters/setters.  Symmetric with
// TransportGrace above; same semantics.
uint32_t Streaming_GetLossGraceSec(void) {
    return gLossGraceSec;
}

bool Streaming_SetLossGraceSec(uint32_t sec) {
    if (sec < LOSS_GRACE_MIN_SEC || sec > LOSS_GRACE_MAX_SEC) {
        return false;
    }
    gLossGraceSec = sec;
    return true;
}

/* #486: queried by SCPI_StartStreaming before the re-partition window.
 * Two-flag check is correct without a critical section: each flag is
 * atomic on PIC32MZ (32-bit r/w), and a transient state where one is 0
 * and the other is 1 just means the caller will spin one more
 * vTaskDelay(1) iteration — never observes a torn quiescent state. */
bool Streaming_TasksAreQuiescent(void) {
    return (gStreamingTaskInCritical == 0 && gDeferredTaskInCritical == 0);
}

/*!
 * Stops the streaming timer
 */
/**
 * Shared SD drop bookkeeping (#534 DRY): counter pair + QUES bit under one
 * critical section so a concurrent SYST:STR:STATS? snapshot sees them
 * coherently (steady never > total).  Callers log their own context-
 * specific LOG_E_SESSION line.
 */
static void Streaming_CountSdDrop(size_t packetSize) {
    bool pastGrace = Streaming_PastStartupGrace();
    taskENTER_CRITICAL();
    gStreamStats.sdDroppedBytes += packetSize;
    if (pastGrace) {
        gStreamStats.sdDroppedBytesSteady += packetSize;
    }
    /* #1055 r3: and into the pending session record, so a stop-time SD
     * teardown's discards reach the summary that is waiting for them. Done
     * HERE rather than in Streaming_ReportSdDiscard() because this is the
     * single funnel every SD-drop accounting path passes through -- patching
     * the one caller the audit named would have left the others feeding only
     * the live counters. The grace test is shared with the live counters
     * above for the same reason: one rule, one place. */
    if (gSessionRecordPending) {
        gSessionRecord.sdDroppedBytes += packetSize;
        if (pastGrace) {
            gSessionRecord.sdDroppedBytesSteady += packetSize;
        }
    }
    gQuesBits |= QUES_BIT_SD_OVERFLOW;
    taskEXIT_CRITICAL();
}

/**
 * @brief Account for SD bytes that were buffered but can never be written.
 *
 * #757: the SD manager lets the encoder keep filling the circular buffer
 * across a file rotation, because those bytes belong to the next file. If the
 * session is torn down while that open is still in flight there is no handle
 * left to write them to, and they are dropped. They are real SD loss and must
 * land in SdDroppedBytes like any other, rather than disappearing because the
 * only counter for it is file-local to this module.
 *
 * Deliberately a narrow, purpose-named entry point rather than exporting
 * Streaming_CountSdDrop itself: the internal one is called per encoded packet
 * from the output path, and widening it invites use from places that should be
 * going through that path.
 */
void Streaming_ReportSdDiscard(size_t bytes) {
    if (bytes == 0u) {
        return;
    }
    Streaming_CountSdDrop(bytes);
}

/**
 * @brief Book samples an encoder DESTROYED -- consumed from a sample queue and
 *        then not emitted.
 *
 * #970. The encoders' caller cannot compute this. An encode call returns a BYTE
 * count; zero is the only "nothing written" value it has and carries no
 * cardinality, so the batch loop books only the EVENT (encoderFailures) and an
 * encoder that knows it destroyed a sample books the sample here. See the
 * encoded == 0 arm below for the per-encoder truth table.
 *
 * Deliberately narrow and purpose-named -- the Streaming_ReportSdDiscard shape.
 * Only a site that has ALREADY consumed the queue entry and knows it will not
 * be emitted may call it. A site that merely RETAINS a sample (buffer full this
 * tick, re-encoded next call) must NOT: nothing was lost.
 *
 * Runs on streaming_Task (pri 6) from inside the encoder. O(1) inside one
 * critical section so a concurrent SYST:STR:STATS? snapshot sees total and
 * Steady coherently (Steady never > total). No QUES bit: QUES_BIT_ENCODER_FAIL
 * belongs to the zero-return event, which the caller still raises.
 */
void Streaming_ReportEncoderSampleLoss(uint32_t samples) {
    if (samples == 0u) {
        return;
    }
    bool pastGrace = Streaming_PastStartupGrace();
    taskENTER_CRITICAL();
    gStreamStats.encoderDroppedSamples += samples;
    if (pastGrace) {
        gStreamStats.encoderDroppedSamplesSteady += samples;
    }
    taskEXIT_CRITICAL();
    LOG_E_SESSION(LOG_SESSION_ENCODER_SAMPLE_LOSS,
        "Streaming: encoder destroyed queued sample(s) - see EncoderDroppedSamples");
}

/**
 * #533: drain both per-session sample queues (AIN + DIO) so no sample
 * captured by one session can be encoded into the next.  Called from
 * Streaming_Stop (the session is over — discard) and Streaming_Start
 * (symmetric backstop for a sample pushed by an in-flight deferred-task
 * tick between the stop-side drain and the next start).  Both pops are
 * 0-tick non-blocking (AINSAMPLE_/DIOSAMPLE_QUEUE_TICKS_TO_WAIT == 0).
 */
/* #1390 (audit r1, F2): STOP made the host-facing write give up on a packet
 * that was already encoded (Streaming_WriteWithRetry returned
 * STREAM_WRITE_RETURN_STOPPED). Its samples were popped and freed by the
 * encoder, so the session drain cannot see them, yet they are in
 * totalSamplesStreamed and the host never receives them. Book them here.
 * Every writeFn is all-or-nothing and STOPPED is returned only after a
 * failed attempt, so none of the packet's bytes reached the ring: the host
 * gets no fragment of it. Only samples noted in the epoch still current here
 * are booked; any noted before a later STATS:CLEar belong to the cleared
 * stats. Streaming task only. */
static void Streaming_BookAbandonedPacket(void) {
    taskENTER_CRITICAL();
    if (!gEpochAliased && gPacketNotedEpoch == gStatsEpoch) {
        gStreamStats.stopDiscardedSamples += gPacketAinNoted;
        gStreamStats.stopDiscardedDioSamples += gPacketDioNoted;
    }
    taskEXIT_CRITICAL();
}

static void Streaming_DrainSessionSampleQueues(void) {
    /* #1390: count what is discarded. An AIN entry here was counted in
     * totalSamplesStreamed when it was queued and will now never be sent,
     * so without this a host saw TotalSamplesStreamed exceed the records it
     * received by up to one queue depth, with every drop counter at 0.
     * Booked into the CURRENT stats: at Stop that is the ending session's,
     * and Streaming_Start runs this drain before Streaming_ClearStats, so a
     * straggler pushed after the Stop-side drain is still booked to the
     * session that queued it. Only an entry stamped with the current
     * gStatsEpoch is counted: one queued before a mid-stream STATS:CLEar was
     * counted in the stats that clear zeroed, so counting it here would let
     * StopDiscardedSamples exceed TotalSamplesStreamed (audit r1, F1). Each
     * sample is classified and booked in one critical section
     * (Streaming_BookStopDiscard): this drain can run on a lower-priority task
     * than the SCPI task that serves STATS:CLEar, and a local total added
     * after the loop could book pre-clear samples into the cleared stats
     * (audit r2). A NULL entry was never a sample and is not counted. */
    taskENTER_CRITICAL();
    gDrainActive++;
    taskEXIT_CRITICAL();
    AInPublicSampleList_t* pStaleAin;
    /* #1570: a set from a session with the digital port on carries its
     * tick's digital sample, discarded with it and booked as one. */
    const bool staleDio = Streaming_DioInSet();
    while (AInSampleList_PopFront(&pStaleAin)) {
        if (pStaleAin != NULL) {
            Streaming_BookStopDiscard(pStaleAin->statsEpoch, false);
            if (staleDio) {
                Streaming_BookStopDiscard(pStaleAin->statsEpoch, true);
            }
            AInSampleList_FreeToPool(pStaleAin);
        }
    }
    taskENTER_CRITICAL();
    gDrainActive--;
    Streaming_EpochHorizonResetIfIdle();
    taskEXIT_CRITICAL();
}

static void Streaming_Stop(void) {
    /* #824: deliberately does NOT touch the SD header cache -- clearing it
     * here races an in-flight rotation open. See gSdHeaderValid. */
    if (gpRuntimeConfigStream->Running) {
        TimerApi_Stop(gpStreamingConfig->TimerIndex);
        TimerApi_InterruptDisable(gpStreamingConfig->TimerIndex);

        /* #1301: latch "no scan ever completed this session" BEFORE the idle
         * scan list is restored -- Streaming_NoteEosFired() is called from the
         * ADC EOS ISR for idle/monitoring scans too, so a later EOS would bump
         * gScanEosSeq and hide the condition. Dry ticks only accrue while
         * gPrimingPending (an enabled user T2 channel), and gScanEosSeq == 1 is
         * the EOS ISR's own "no scan completed" signal, so T1-only sessions and
         * a normal priming window (EOS arrives within a few ticks) never set it. */
        const bool noScanEver = (gDryTicks > 0u) && (gScanEosSeq == 1u);

        // Revert ADC to software triggering so non-streaming reads
        // (ADC_Tasks polling) still work.
        MC12b_ConfigureHardwareTrigger(false, false);
        // #541 D-B: restore the idle scan list (all public T2 + enabled
        // monitoring) so idle-time MEAS:VOLT:DC? and SYST:INFo monitoring
        // cover the full channel set again, not just last session's subset.
        MC12b_RestoreIdleScanList();
        // #1443: drain BEFORE Running=false. Restoring an unchanged scan list
        // does not wait for the last session scan, and once Running is false
        // ADC_Tasks may start an idle one; retriggering a scan in progress is
        // undefined (FRM DS60001344 sec. 22.3.2). On expiry STOP still completes.
        if (!ADC_DrainIdle()) {
            LOG_E("Streaming: ADC did not drain before STOP (#1443)");
        }
        gpRuntimeConfigStream->Running = false;

        /* #814: clear the LIVE rail mask. It describes the current frame, and
         * once the timer is stopped there is no current frame -- leaving it set
         * would strand device_status bit 0x100 on until the next START, telling
         * a status poller the device is clipping while it is idle. The
         * cumulative counters are deliberately NOT cleared here: like the rest
         * of the session stats they survive until the next Streaming_ClearStats
         * so STATS? can still be read after STOP. */
        gClipLiveMask = 0;

        // #533: drain BOTH sample queues at stop so nothing captured by
        // this session's final ticks can be encoded into the NEXT session.
        // The AIN queue was previously cleared only at start; the DIO list
        // was never cleared at all — a DIO sample pushed by the final tick
        // sat latched across stop (surviving port close/reopen and repeated
        // stops) and, encoded as the next session's first DIO-carrying
        // message, stamped it with this session's StreamTrigStamp — the
        // desktop-observed leftover frame exactly one sample period past
        // the prior session's last frame.  A late deferred-task push after
        // this drain is caught by the symmetric drain in Streaming_Start.
        //
        // #1390 (audit r4): let the encoder finish the iteration it is in
        // first. SCPI STOP already waits (#1227) before calling here, but the
        // benchmark teardowns reach this through Streaming_UpdateState()
        // directly, and an encoder still mid-packet would race the drain: the
        // CSV encoder serializes a DIO element it has only peeked, so the
        // drain could take, and book as discarded, an element the encoder
        // still ships. Skipped on the encoder task itself (the #397 auto-stop
        // runs there, between packets). Bounded like #1227's wait; on timeout
        // the drain proceeds, as it always did.
        if (xTaskGetCurrentTaskHandle() != gStreamingTaskHandle) {
            const TickType_t qStart = xTaskGetTickCount();
            while (!Streaming_TasksAreQuiescent() &&
                    (xTaskGetTickCount() - qStart) <= pdMS_TO_TICKS(200)) {
                vTaskDelay(1);
            }
        }
        Streaming_DrainSessionSampleQueues();

        // #367 diagnostics: snapshot bytes still sitting in the WiFi TCP
        // circular buffer at session end.  If TotalBytesStreamed -
        // WifiTcpBytesSent - WifiDroppedBytes equals this value, the
        // accounting gap is "tail bytes never drained at Stop".
        gStreamStats.circularBufferEndBytes =
            wifi_tcp_server_GetCircularBufferAvailable();
        if (gStreamStats.circularBufferEndBytes > 0) {
            LOG_E_SESSION(LOG_SESSION_BUFFER_TAIL,
                "diag367: circular buffer tail at Stop = %u bytes",
                (unsigned)gStreamStats.circularBufferEndBytes);
        }

        // Clear runtime overflow / data-loss condition bits — they refer to
        // the live session that just ended.  Preserve QUES_BIT_TRANSPORT_DOWN
        // (#397) because it captures the REASON streaming stopped; clearing
        // it here would make the auto-stop bit unobservable via SCPI
        // immediately after the stop.  It's cleared by Streaming_ClearStats
        // at next session start, so STAT:QUES:COND? between auto-stop and
        // next start correctly reports "transport down was the cause".
        // RMW (`&=`) needs taskENTER_CRITICAL per the docs/MCU_REFERENCE.md atomicity
        // rules — gQuesBits is also `|=`'d by the deferred ISR task and
        // streaming task at the overflow sites.
        taskENTER_CRITICAL();
        gQuesBits &= (QUES_BIT_TRANSPORT_DOWN | QUES_BIT_SPI_BUS_FAULT);
        taskEXIT_CRITICAL();

        /* #1301: a session whose shared scan never completed streamed nothing
         * and booked every tick as a dry tick, which #745 deliberately keeps
         * out of the loss counters -- so every loss figure read 0%. Report it
         * as total loss in the window figure, set BEFORE the session snapshot
         * so the SCPI read and the deferred summary both see it. The queue-only
         * fields (SampleLossPercent/PPM) and the TimerISRCalls invariant are
         * unchanged. */
        if (noScanEver) {
            uint32_t dryTicks = gDryTicks;
            taskENTER_CRITICAL();
            gStreamStats.windowLossPercent = 100u;
            taskEXIT_CRITICAL();
            LOG_E("Stream end: no scan completed; %u ticks emitted nothing",
                  (unsigned)dryTicks);
        }

        /* #982: do NOT decide hadDrops or print here. The stop-time SD
         * teardown (SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK,
         * sd_card_manager.c) runs on app_SDCardTask (priority 5) and has
         * typically not even STARTED by this point, let alone reported its
         * loss via Streaming_ReportSdDiscard() — see gSessionRecord's
         * own comment above. Flag that a session ended and may have
         * something to report; Streaming_EmitSessionSummary() (called once
         * the SD subsystem has had its chance — see its callers) computes
         * hadDrops fresh from the THEN-current counters and may still print
         * nothing. */
        /* #1055 r3: SNAPSHOT HERE, not at emit. One critical section so the
         * data and the pending flag are published together -- a reader can
         * never see "a summary is owed" alongside counters that have since
         * been cleared or advanced. Streaming_GetStats() takes its own
         * critical section and FreeRTOS nests them, so this is one short
         * region: a struct copy plus three counters. */
        /* ⛔ #1055 r7: THE PREDICATE IS THE SESSION LATCH, NOT ActiveInterface.
         *
         * r6 derived this from ActiveInterface == SD || UsbAndSd, which MISSES
         * the case gSdExpectedThisSession exists for: `STR:INT 0` (USB) with
         * the SD interface enabled and a filename set ALSO logs to SD --
         * SCPI_StartStreaming's own arm computes sdLoggingRequested as
         * `iface != WiFi && enable && file[0] != 0`. Such a session got NO
         * hold, so the SD task emitted before the teardown reported, and a
         * stop-time discard was lost. The flag's own declaration says exactly
         * this: "Only the USB+SD override path needs it -- an ActiveInterface
         * of SD or UsbAndSd is already an unconditional expectation." I read
         * the half that was already covered and missed the half it was for.
         *
         * The latch is strictly more accurate in BOTH directions, which is why
         * no ActiveInterface term survives here:
         *   - broader where it matters: USB + SD logging now holds;
         *   - NARROWER where r6 was wrong the other way: ActiveInterface == SD
         *     with the interface disabled wrote nothing, so there is no
         *     teardown report to wait for and the latch correctly says false.
         *
         * Valid at stop, which is the property this use needs: it is assigned
         * on every real start (inside `if (IsEnabled)`) and deliberately never
         * cleared -- "a session latch that stays true after the stream ends"
         * (sd_card_manager.c). If SD is disabled mid-session the latch stays
         * true, which is the conservative answer here: SD was written, so a
         * teardown may still have discards to report.
         *
         * Read before the critical section: a volatile bool load, not shared
         * mutable state this region protects. */
        const bool sessionWasSdLogging = gSdExpectedThisSession;
        /* Task context at every caller (USB SCPI pri 7, WifiTask pri 2,
         * streaming_Task pri 6), so the plain tick read is the correct one --
         * see the FromISR note on the grace-window helpers. */
        const TickType_t stoppedAt = xTaskGetTickCount();
        taskENTER_CRITICAL();
        Streaming_GetStats(&gSessionRecord);
        gSessionRecordPending = true;
        gSessionRecordSdHold = sessionWasSdLogging;  /* r6: not uncondi-
                                                      * tional; r7: from
                                                      * the latch */
        gSessionRecordHoldSince = stoppedAt;
        taskEXIT_CRITICAL();
    }
}

/**
 * @brief Compute and, if warranted, print the session-end loss summary.
 *
 * #982: split out of Streaming_Stop() so it can be called AFTER the SD
 * subsystem's stop-time teardown has reported its losses via
 * Streaming_ReportSdDiscard(), rather than before. Test-and-clear on
 * gSessionRecordPending makes this exactly-once per session: whichever
 * call site reaches it first (see callers) consumes the flag, and a call
 * site that runs with nothing pending is a harmless no-op. This is why a
 * caller that forgets to invoke this degrades to NO summary for that
 * session — never a wrong or duplicated one.
 *
 * Callers, in the order a session normally reaches them. ⛔ #1055 r8: THIS
 * LIST IS THE CONTRACT, so an omission here is worse than a wrong entry --
 * two of the five below were missing and one described a call r6 deleted.
 *  - SCPI_PerformStreamingStop() (SCPIInterface.c), after its bounded
 *    sd_card_manager_IsIdle() wait -- the primary SCPI path, covers
 *    SYSTem:STReam:STOP and SYSTem:STReam:START 0.
 *  - app_SDCardTask() (app_freertos.c), which polls this every iteration of
 *    its while(1) -- 1 ms in APP_SD_STATE_PROCESS. THIS IS THE CALLER THAT
 *    ACTUALLY EMITS MOST SESSIONS' SUMMARY (#1055 r5), because it is the
 *    only one that keeps asking after the SD hold has declined: the loop
 *    whose own progress IS the teardown. A session whose teardown outlives
 *    every stop caller gets its summary from here, after the drain, or
 *    after STREAMING_SD_HOLD_MAX_MS with the teardown labelled incomplete.
 *  - SCPI_StartFailedAfterStop() (SCPIInterface.c), the single named exit
 *    for the thirteen error returns SCPI_StartStreamingClaimed has after it
 *    tears the previous session down. Un-forced since r6. Absent from this
 *    list since r2/r3 introduced it, which is its own small lesson about
 *    hand-maintained contracts.
 *  - SCPI_RunThroughputBenchClaimed() (SCPIInterface.c), the
 *    SYSTem:STReam:THRoughput teardown, and FindMeasureStep()
 *    (SCPIInterface.c) for SYSTem:STReam:WIFI:FINd?, which calls it from TWO
 *    places in the one function. Both were missing from this list until r10,
 *    and the count in streaming.h was wrong in three consecutive rounds while
 *    docs/STREAMING_AND_ADC.md already listed them -- so derive this list
 *    MECHANICALLY (grep the tree, resolve each hit's enclosing function by its
 *    braces), never from memory or from the other two places that state it.
 *    Neither arms SD logging, so gSdExpectedThisSession is false and neither
 *    raises a hold OF ITS OWN. Not "it never waits": `hold` is read from
 *    whatever record is PENDING, so one of these teardowns arriving while an
 *    earlier USB+SD session's record is still held defers to the drain like
 *    any other caller.
 *  - The #397 all-transports-dead auto-stop (streaming_Task) does NOT call
 *    this, as of r6. It used to, forced, and the comment at that site went
 *    on claiming immediate emission for a round after the call was deleted.
 *    Streaming_Stop() leaves the record pending and app_SDCardTask's poll
 *    consumes it, which also retired that path's old accepted cost of
 *    undercounting a stop-time SD drain.
 *  - Streaming_Start() (this file), as a backstop for every OTHER path that
 *    ends a session without going through SCPI_PerformStreamingStop (e.g. a
 *    direct Streaming_UpdateState() caller). Placed before
 *    Streaming_ClearStats() so the previous session's counters are read
 *    before they are wiped. The ONLY caller that does not wait for the SD
 *    hold -- it is about to wipe the record -- and it still labels an
 *    unfinished teardown rather than passing a short summary off as whole.
 */

void Streaming_EmitSessionSummary(void) {
    Streaming_EmitSessionSummaryImpl(false);
}

/* #1055 r6: Streaming_FlushOwedSessionSummary() IS GONE.
 *
 * r4 added it as the escape hatch for paths with no bounded SD-idle wait, on
 * the reasoning that holding there would turn "may undercount stop-time SD
 * loss" into "may never print at all". r5's audit then found the cost: a
 * forced flush consumes the record MID-DRAIN, so the teardown's discards land
 * in a record nobody is waiting on and are lost without the reader being told.
 *
 * Both halves are now unnecessary, because the two things it traded between
 * were each fixed directly:
 *   - "may never print" is handled by app_SDCardTask's poll plus the bounded
 *     hold, which reaches every path including the ones with no wait;
 *   - "undercount silently" is handled by the sdIncomplete label, so an early
 *     consume announces itself.
 * One rule -- the hold and its bound -- instead of a rule and an exemption. */

static void Streaming_EmitSessionSummaryImpl(bool recordDying) {
    /* ⛔ #1055 r1 finding 1: THE FLAG CONSUME AND THE SNAPSHOT ARE ONE STEP.
     *
     * They used to be two critical sections -- test-and-clear the flag, exit,
     * then snapshot. SYST:STR:STATS:CLEar runs Streaming_ClearStats() from
     * SCPI at priority 7 and can land in the gap, zeroing every counter; the
     * summary then reports nothing (hadDrops is false) while the flag has
     * ALREADY been consumed, so the session's summary is lost and cannot be
     * re-emitted by any later caller. Exactly-once and atomic-with-its-data
     * are the same requirement here: a flag that says "a summary is owed" is
     * worthless if the data it refers to can be wiped before it is read.
     *
     * Streaming_GetStats() takes taskENTER_CRITICAL() itself and FreeRTOS
     * critical sections NEST (uxCriticalNesting is a counter), so calling it
     * inside is safe on this port -- it copies a struct and three counters,
     * which is the same order of work the outer section already does. It is
     * called only when pending, so the common no-op path does not pay for it.
     */
    /* #1055 r3: consume the RECORD, do not re-read the live counters. The
     * data was captured at stop (see gSessionRecord), so nothing that happens
     * between the stop and this call can change what is reported -- which is
     * what retires the ClearStats race, the ownership question and the
     * "emitted but empty" outcome in one step. */
    StreamingStats snap;
    bool pending, hold;
    TickType_t holdSince;
    taskENTER_CRITICAL();
    pending = gSessionRecordPending;
    hold = gSessionRecordSdHold;
    holdSince = gSessionRecordHoldSince;
    taskEXIT_CRITICAL();
    if (!pending) {
        return;
    }
    /* #1055 r4: do not consume while the SD teardown may still have discards
     * to add. sd_card_manager_IsIdle() is read OUTSIDE the critical section --
     * it is the manager's own published state and must not be called with
     * interrupts masked.
     *
     * #1055 r6: BOUNDED, and the bound is why the forced flushes are gone.
     * Waiting forever is not available (the manager can park off-idle, see the
     * hold's declaration) and consuming early loses the teardown's discards
     * SILENTLY -- so after STREAMING_SD_HOLD_MAX_MS we emit and say the
     * teardown was incomplete. `recordDying` is Streaming_Start()'s backstop,
     * which is about to wipe this record: it skips the WAITING, not the label,
     * so an early consume is still reported as incomplete rather than passed
     * off as a complete summary. */
    bool sdIncomplete = false;
    uint32_t heldMs = 0;
    if (hold && !sd_card_manager_IsIdle()) {
        const TickType_t waited = (TickType_t)(xTaskGetTickCount() - holdSince);
        if (!recordDying && waited < pdMS_TO_TICKS(STREAMING_SD_HOLD_MAX_MS)) {
            return;
        }
        sdIncomplete = true;
        heldMs = (uint32_t)waited * (uint32_t)portTICK_PERIOD_MS;
    }
    taskENTER_CRITICAL();
    /* Re-check under the lock: another caller may have consumed it in the
     * window above. Exactly-once survives the two-phase read. */
    pending = gSessionRecordPending;
    if (pending) {
        snap = gSessionRecord;
        gSessionRecordPending = false;
        gSessionRecordSdHold = false;
    }
    taskEXIT_CRITICAL();
    if (!pending) {
        return;
    }

    /* The torn-read hazard the snapshot above also closes (Qodo, PR #1055):
     * the timer ISR is disabled by the time any caller reaches here, but the
     * priority-9 deferred sample task can still be mid-increment on a
     * notification already in flight, so reading a 64-bit field
     * (totalSamplesStreamed, totalBytesStreamed) unprotected can observe a
     * torn value. Streaming_GetStats() handles that correctly in one place;
     * r1 finding 1 moved the CALL into the flag's critical section rather
     * than duplicating its field-by-field logic here. */

    // Gate on STEADY counters so startup-window transients (within
    // gLossGraceSec, default 3 s) don't produce misleading end-of-
    // session error logs.  Total counters are still available via
    // SYST:STR:STATS? for forensic diagnostic.
    //
    // #1018: scanStaleDroppedSteady (not the raw scanStaleDropped) is the
    // term here — see its declaration comment in streaming.h for why the
    // raw counter would misattribute an in-grace-window freeze to
    // "(all post-grace)".
    // Qodo (PR #1055): encoderDroppedSamplesSteady was missing from this
    // gate (pre-existing gap, not introduced by this PR — the pre-#982
    // inline version had the identical omission) even though it already
    // contributed to totalSampleLoss below, so a session losing samples
    // ONLY via failed encodes printed nothing at all. Added.
    bool hadDrops = snap.queueDroppedSamplesSteady > 0 ||
                    snap.usbDroppedBytesSteady > 0 ||
                    snap.wifiDroppedBytesSteady > 0 ||
                    snap.sdDroppedBytesSteady > 0 ||
                    snap.encoderFailuresSteady > 0 ||
                    snap.encoderDroppedSamplesSteady > 0 ||  // Qodo: was missing
                    snap.dioDroppedSamplesSteady > 0 ||
                    snap.scanStaleDroppedSteady > 0 ||  // #1018 (was missing a Steady term entirely)
                    snap.eosOverruns > 0;  // no Steady variant — hw staleness, not a grace-window false flag

    /* ⛔ #1055 r6: OUTSIDE the hadDrops gate, deliberately. If the SD teardown
     * did not finish, its discards are not in this record -- so "no drops" is
     * not established, it is merely unobserved, and a silent return would let
     * an operator read the absence of a summary as a clean session. This line
     * is the difference between an incomplete answer and a wrong one.
     *
     * Worst case 93 bytes against Logger's 125-byte content ceiling (%u of a
     * uint32 is 10 digits); test_1055_stream_end_summary_budget.c measures it
     * with the other three. */
    if (sdIncomplete) {
        LOG_E("Stream end (post-grace): SD teardown incomplete after %u ms; "
              "SD discards not included",
              (unsigned)heldMs);
    }

    if (hadDrops) {
        uint64_t totalAttempted = snap.totalSamplesStreamed +
                                 snap.queueDroppedSamples;
        // EOS coalescing is data staleness (ADC register overwrite),
        // not a dropped sample — exclude from loss total/percentage.
        // Steady counters for the loss math: startup-window transients
        // shouldn't inflate the reported loss percent.
        // #557: scan-stale ticks are genuine dropped samples (the prior
        // scan never completed — its data is stale), so include them in the
        // loss total, unlike eosOverruns (task-behind-but-fresh, excluded).
        // #1018: the Steady subset, matching hadDrops above — see that
        // term's comment.
        /* #1319: queueDropped and scanStale are both counted in AIN TICKS,
         * the unit of totalAttempted (streamed + queueDropped ==
         * TimerISRCalls), and they can OVERLAP: a stale tick either streamed
         * frozen data or was also queue-dropped, and which is not recorded.
         * Their raw sum could therefore exceed the ticks (E: 127444/89494 =
         * 142%). Cap only that pair at the ticks -- a cap rather than a
         * subtraction because the overlap is unknown.
         *
         * The encoder and DIO terms are NOT in tick units (the encoder counts
         * one per popped queue entry, so an evicted AIN+DIO row is 2), and
         * they do not overlap the pair, so they are added after the cap and
         * never reduced by it: clamping the whole sum would hide real
         * encoder losses. In that (encoder-dominated) case the percentage can
         * still exceed 100%, which is a unit mix this fix does not change. */
        uint64_t tickLoss = (uint64_t)snap.queueDroppedSamplesSteady +
                            snap.scanStaleDroppedSteady;
        if (totalAttempted > 0 && tickLoss > totalAttempted) {
            tickLoss = totalAttempted;
        }
        uint32_t totalSampleLoss = (uint32_t)tickLoss +
                                  snap.encoderDroppedSamplesSteady +
                                  snap.dioDroppedSamplesSteady;
        /* #1301: nothing attempted but stale ticks booked is total loss, not 0%. */
        uint32_t lossPercent = totalAttempted > 0
            ? (uint32_t)((totalSampleLoss * 100ULL) / totalAttempted)
            : (totalSampleLoss > 0 ? 100u : 0u);
        // #982: by construction this runs after the stop-time SD teardown
        // has had its chance to call Streaming_ReportSdDiscard(), so
        // sdDroppedBytesSteady here already reflects any stop-time drain
        // loss (unlike when this print lived inline in Streaming_Stop()).
        /* ⛔ THREE LINES, NOT ONE. As a single message this was 212 bytes
         * worst-case against Logger's 125-byte content ceiling, and Logger
         * truncates the TAIL (Logger.c's clamp) -- so the operator lost the
         * breakdown AND the "(all post-grace)" qualifier that gives the
         * numbers their meaning. Exactly #1029's defect, in this file.
         *
         * Worst case is dominated by the COUNTERS, not the prose: seven
         * uint32 fields are 70 digits on their own, which is why two lines
         * could only be made to fit by cutting the labels down to
         * encF/encD/dioD for 3 bytes of headroom. Split by MEANING instead --
         * headline, transport bytes, pipeline samples -- which keeps every
         * label self-describing and fits. The exact worst-case lengths are
         * pinned in test_1055_stream_end_summary_budget.c. (The operator's
         * ruling said two; it was given before this was measured.
         * Reported rather than quietly re-decided.)
         *
         * Each line repeats "(post-grace)" rather than stating it once: they
         * are separate log records, an operator may see any one of them alone,
         * and a steady-counter number read as a total is a misleading number.
         * test_1055_stream_end_summary_budget.c measures all three against the
         * real ceiling and proves the ten quantities all survived the split. */
        /* #1055 r1 review LOW: eos belongs HERE, labelled, and NOT under
         * "samples lost". eosOverruns is ADC-register staleness -- the task
         * was behind but the data it read was fresh -- and this function
         * deliberately EXCLUDES it from totalSampleLoss and the percentage
         * for exactly that reason. Printing it beneath a "samples lost"
         * heading contradicted the arithmetic two lines above it. */
        /* #1533: "before output" because this total stops there. Data dropped
         * on the way out to USB, WiFi or SD is counted in bytes, on the next
         * line, and cannot be added to a sample count; without the words, a
         * recording that lost 10% at the card read "lost 0/N samples (0%)".
         * "stale" was cut from the eos label to fit. */
        LOG_E("Stream end (post-grace): lost %u/%llu samples (%u%%) before output; "
              "eos=%u not lost",
              (unsigned)totalSampleLoss,
              (unsigned long long)totalAttempted,
              (unsigned)lossPercent,
              (unsigned)snap.eosOverruns);
        LOG_E("Stream end (post-grace) bytes lost in output: USB=%u WiFi=%u SD=%u",
              (unsigned)snap.usbDroppedBytesSteady,
              (unsigned)snap.wifiDroppedBytesSteady,
              (unsigned)snap.sdDroppedBytesSteady);
        /* ⛔ #1018: encFail IS NOT A LOSS, and printing it under this heading
         * said it was. It is the SAME DEFECT the #1055 comment above describes
         * for eos -- one line further down, and left behind by the fix that
         * identified the class: a quantity this function deliberately EXCLUDES
         * from totalSampleLoss must not appear beneath a "samples lost"
         * heading, because it contradicts the arithmetic three lines above it.
         *
         * V, and the firmware already says it twice. totalSampleLoss (above)
         * sums queueDropped + encoderDropped + dioDropped + scanStale --
         * encoderFailures is NOT a term. Streaming_ReportEncoderSampleLoss's
         * contract: "the batch loop books only the EVENT (encoderFailures) and
         * an encoder that knows it destroyed a sample books the sample here",
         * and "A site that merely RETAINS a sample (buffer full this tick,
         * re-encoded next call) must NOT: nothing was lost." Under #520
         * backpressure the encoder HOLDS samples while the WiFi ring is full,
         * so a large encFail on a healthy run is the EXPECTED state.
         *
         * ⚠ BUT encFail IS NOT PURELY RETRIES, and an earlier revision of this
         * line claimed it was ("retried, not lost"), which was false (#1233
         * r1 audit). JSON_Encoder.c has a DROP arm -- an oversized sample at
         * full capacity with nothing emitted -- which pops it, frees it, books
         * Streaming_ReportEncoderSampleLoss(1), and returns 0 bytes; the zero
         * return then increments encoderFailures HERE as well. So encFail
         * mixes retry events with destructive drops.
         *
         * ⭐ THE ARITHMETIC IS STILL RIGHT AND ONLY THE LABEL WAS WRONG:
         * those drops are already in the total through encoderDroppedSamples,
         * so adding encFail would DOUBLE-COUNT them. Keeping it out prevents
         * that; it does not make every encFail a retry. The wording now says
         * where the drops are rather than mischaracterising the counter.
         *
         * E, measured on an NQ1: a cleanly completing 5 s run at 5 kHz printed
         *     lost 0/24999 samples (0%)
         *     samples lost: encFail=10001 encDrop=0 dioDrop=0
         * consecutively -- ~40% of the run announced as lost by a run that
         * lost nothing. Identical across three runs on each of two images.
         *
         * It is not cosmetic. #371's rule is that numbers from a
         * mis-accounting tool are unreliable FULL STOP, not "the baseline
         * minus a bug", so a cap or threshold fitted while reading this line
         * is fitted to a mislabel. And it destroys a real diagnostic: #539
         * records that its defect "surfaces as ~100% EncoderFailures", which
         * is unreadable once a healthy run already shows ~40%.
         *
         * A FOURTH LINE rather than a longer one, deliberately: the comment
         * above records that this print was split into three because a single
         * message was 212 bytes against Logger's 125-byte ceiling and Logger
         * truncates the TAIL. Worst cases here are 75 and 75 of 125.
         *
         * ⚠ NOT FIXED HERE, and still open: #1018 also observes that
         * scanStaleDropped is inside totalSampleLoss while being described as
         * "(all post-grace)", and that queueDropped and scanStale are in the
         * total but absent from this breakdown. Both are about which
         * quantities the TOTAL should contain; this change is only about which
         * heading encFail sits under, and widening it would be a different
         * argument needing a different decision. */
        LOG_E("Stream end (post-grace) samples lost: encDrop=%u dioDrop=%u",
              (unsigned)snap.encoderDroppedSamplesSteady,
              (unsigned)snap.dioDroppedSamplesSteady);
        /* ⚠ THE LABEL STAYS `encFail=`. Only the HEADING was wrong, so
         * renaming the token would be a gratuitous break for anything that
         * greps the log for it -- and test_1055 already asserts every label
         * from the pre-split message survives somewhere, which is what
         * caught the rename. Worst case 96 of Logger's 125. */
        LOG_E("Stream end (post-grace) encoder events: encFail=%u (drops already counted in loss above)",
              (unsigned)snap.encoderFailuresSteady);
    }
}

void Streaming_Init(tStreamingConfig* pStreamingConfigInit,
        StreamingRuntimeConfig* pStreamingRuntimeConfigInit) {
    /* Defensive zero-init for retained-RAM safety (#409). With -fdata-sections
     * each file-static lands in its own .bss.<name> section, often placed by
     * the best-fit allocator OUTSIDE [_bss_begin,_bss_end] — so the
     * compile-time `= 0` initializers are not honored across MCLR / IPE flash.
     * No critical section needed: this runs pre-scheduler with interrupts off. */
    gTestPattern = 0;
    gTestPatternForced = 0;    // #1504: boot never inherits a forced pattern
    gTestPatternSampleCount = 0;
    gStreamTickIndex = 0;      // #717 deterministic-ts state (retained-RAM safety)
    gStreamDispatchIdx = 0u;   // #1726, same reason
    gStreamGapHead = 0u;
    gStreamGapTail = 0u;
    gStreamStampOffset = 0u;
    gStreamBaseTS = 0;
    gStreamPeriodTicks = 0;
    gStreamTSSeeded = 0u;
    /* #730: same retained-RAM safety. The runtime config is NOT retained
     * (InitBoardRuntimeConfig memcpy's the const defaults every boot), so a
     * flag that survived while ClockPeriod reverted to the 130 placeholder
     * would report the meaningless 524 ticks / 80,153 Hz as "configured" —
     * the very thing the flag exists to suppress (#733 audit). */
    gStreamRateConfigured = 0u;
    gBenchmarkMode = BENCHMARK_OFF;
    gSdHeaderLen = 0;
    gSdHeaderValid = false;
    gSdFirstFileHeaderPending = false;
    memset((void*)&gStreamStats, 0, sizeof(gStreamStats));
    gTimerISRCalls = 0;
    gScanStaleDropped = 0;
    gScanStaleDroppedSteady = 0;  // #1018
    gTimerTicksLost = 0;          // #1723
    gTimerLastMatch = 0;
    gStreamTsPerCycle = 0;
    /* #982/#1055 r3 (.bss.* isn't zeroed on MCLR/IPE-flash — #409): clear the
     * pending flag AND the record it guards, so a boot cannot inherit either. */
    gSessionRecordPending = false;
    memset(&gSessionRecord, 0, sizeof(gSessionRecord));
    /* #814: the cumulative pair is inside gStreamStats and is already zeroed
     * by the memset above; only the live mask needs its own reset. */
    gClipLiveMask = 0;
    gDryTicks = 0;
    gPrimingPending = false;
    gScanFeedsUser = false;  // #1319
    gScanEosSeq = 1u;       // #557/#563: prime seq one ahead of "seen" so the
    gScanEosSeqSeen = 0u;   // first post-start tick (no scan completed yet) reads fresh
    memset(gFlowWindow, 0, sizeof(gFlowWindow));
    gFlowWindowCount = 0;
    gFlowWindowSize = FLOW_WINDOW_MIN;
    gFlowWindowOverride = 0;
    taskENTER_CRITICAL();
    gQuesBits &= QUES_BIT_SPI_BUS_FAULT;  // externally-owned fault bit survives session clears
    taskEXIT_CRITICAL();
    gInTimerHandler = false;
    /* #397 self-heal: defensive reset of transport-down trackers and the
     * grace window. These live in retained-RAM along with the other
     * file-statics; the static initializer values are not guaranteed to
     * survive MCLR / IPE flash. */
    gTransportDownSinceUsb = 0;
    gTransportDownSinceWifi = 0;
    gTransportDownSinceSd = 0;
    gTransportGraceSec = TRANSPORT_GRACE_DEFAULT_SEC;
    /* #450 startup-grace bookkeeping — same retained-RAM concern. */
    gStreamStartTick = 0;
    gLossGraceSec = LOSS_GRACE_DEFAULT_SEC;
    /* buffer/bufferSize are file-statics that may also live in
     * retained-RAM. Reset before the `if (buffer == NULL)` guard
     * below so a stale non-NULL pointer doesn't skip the pool fetch. */
    buffer = NULL;
    bufferSize = 0;

    gpStreamingConfig = pStreamingConfigInit;
    gpRuntimeConfigStream = pStreamingRuntimeConfigInit;

    // Set encoder buffer from pool (partitioned at boot)
    if (buffer == NULL) {
        uint8_t* encBuf; uint32_t encLen;
        StreamingBufferPool_GetEncoder(&encBuf, &encLen);
        if (encBuf != NULL && encLen > 0) {
            buffer = encBuf;
            bufferSize = encLen;
        }
    }

    TimestampTimer_Init();
    TimerApi_Stop(gpStreamingConfig->TimerIndex);
    TimerApi_InterruptDisable(gpStreamingConfig->TimerIndex);
    /* #732: derive the boot period from the LIVE timer clock rather than
     * trusting the static literal in CommonRuntimeDefaults.h. ClockPeriod is
     * clock-dependent, so one literal cannot be correct at both 252 MHz
     * (PBCLK3/8 = 10.5 MHz) and 200 MHz (12.5 MHz); deriving keeps ClockPeriod
     * and Frequency describing the same rate on every build. Same ceiling
     * division the SCPI setters use (SCPIADC.c / SCPIInterface.c), including
     * the periodCycles >= 2 floor.
     *
     * Deliberately does NOT call Streaming_NoteRateConfigured(): this is a
     * built-in default, not a client-requested rate, and #730 reports
     * "unconfigured" until a client actually asks for one.
     *
     * The 64-bit Frequency read takes a critical section, matching the guarded
     * SCPI accessors (StreamFreq_Get/Set, SCPIInterface.c).
     *
     * This is NOT universal in the tree, and this comment makes no claim that
     * it is: Streaming_InitFlowWindow's read below and SCPI_ADCChanEnableSet
     * (SCPIADC.c) both touch the field bare. The latter is an unguarded 64-bit
     * read-modify-write reachable from either transport, so it is a real gap,
     * not a safe path — deliberately left alone here as out of scope rather
     * than characterised as fine. Guarding this reader says nothing about
     * those.
     * "Pre-scheduler" would be the wrong justification for skipping it:
     * Streaming_Init is called from app_SystemInit, which runs INSIDE the
     * priority-1 APP_FREERTOS_Tasks — the scheduler is already running (see the
     * same caveat spelled out at app_freertos.c:538-545). Sequential ordering
     * there does happen to make a race impossible today, because the USB / WiFi
     * / SCPI tasks that write Frequency are xTaskCreate'd later in that same
     * function, but that is a subtle argument to leave load-bearing for a read
     * that costs nothing to guard. Matching the established pattern is cheaper
     * than an exception that needs a paragraph to defend. */
    {
        uint32_t clkFreq = TimerApi_FrequencyGet(gpStreamingConfig->TimerIndex);
        uint64_t defFreq;
        taskENTER_CRITICAL();
        defFreq = gpRuntimeConfigStream->Frequency;
        taskEXIT_CRITICAL();
        if (clkFreq > 0u && defFreq > 0u) {
            uint32_t periodCycles =
                (uint32_t)(((uint64_t)clkFreq + defFreq - 1u) / defFreq);
            if (periodCycles < 2u) periodCycles = 2u;
            gpRuntimeConfigStream->ClockPeriod = periodCycles - 1u;
        }
    }
    TimerApi_PeriodSet(gpStreamingConfig->TimerIndex, gpRuntimeConfigStream->ClockPeriod);
    gpRuntimeConfigStream->Running = false;
}

/* #759: the SD card has become unavailable -- release any streaming selection
 * that points at it.
 *
 * SCPI_SetStreamInterface REFUSES to select SD or USB+SD while the card is
 * disabled, so that pairing is already understood to be invalid. It was still
 * reachable by disabling the card AFTER selecting it, and the auto-detect in
 * SCPI_StartStreaming deliberately preserves an explicit non-USB choice, so it
 * survived every later start.
 *
 * The result was silent: the streaming task gates the USB write on
 * ActiveInterface == USB, so a client that reconnected over USB got a
 * SUCCESSFUL start, SYST:ERRor? reading 0,"No error", and no data at all.
 *
 * This lives here, and takes no arguments, because THREE call sites need it and
 * an adversarial audit found the first version of the fix had patched only one:
 * the SCPI setter, plus the SD task's two internal auto-disables (mount failure
 * after retries, and an unsupported filesystem). Those two are the more likely
 * field triggers -- a card that is missing or wrongly formatted needs no user
 * action at all. One helper rather than three copies, so a fourth site cannot
 * drift out of sync.
 *
 * Falls back to USB because USB is always there. WiFi and USB selections are
 * deliberately untouched: losing the SD card says nothing about them, and
 * clobbering a WiFi selection would be the same bug wearing different clothes. */
void Streaming_SdInterfaceReleased(void) {
    if (gpRuntimeConfigStream == NULL) {
        return;   /* before Streaming_Init; nothing to release */
    }
    /* Decide and publish in ONE atomic step. This is a read-decide-write on a
     * field three contexts touch -- USB SCPI (pri 7), WiFi SCPI (pri 2) and
     * the SD task (pri 5) -- so a plain compare-then-assign can land between
     * another task's SYST:STR:INT and clobber the choice it just made with
     * USB. The store itself is a single 32-bit write and atomic on PIC32MZ;
     * it is the read-decide-write pair that is not, which is the case the
     * project's atomicity rules reserve a critical section for.
     *
     * The section spans one compare and one store. The log stays outside it,
     * so interrupt latency does not pay for the message. */
    StreamingInterface active;
    bool released;

    taskENTER_CRITICAL();
    active = gpRuntimeConfigStream->ActiveInterface;
    released = (active == StreamingInterface_SD ||
                active == StreamingInterface_UsbAndSd);
    if (released) {
        gpRuntimeConfigStream->ActiveInterface = StreamingInterface_USB;
    }
    taskEXIT_CRITICAL();

    if (released) {
        LOG_E("SD unavailable - streaming interface was %d (SD); falling back to "
              "USB so the stream still has somewhere to go (#759)", (int)active);
    }
}

/* #824: build this session's per-file SD header into gSdHeaderBytes.
 *
 * Called from the encoder loop on the streaming task, once per session -- see
 * the call site for why that placement, and not an earlier one, is the correct
 * one. It must NOT move to the SD task: the encoder's stack frame is 1,792
 * bytes and app_SDCardTask has 5,120 with 3,336 peak-used (#1780), and the
 * DaqifiOutMessage it builds has float members while that task is on
 * docs/MCU_REFERENCE.md's pure-integer list -- the #369 corruption pattern.
 *
 * Building once is correct rather than merely cheap: everything the header
 * reports is frozen for the session. SYST:STR:FORmat is rejected while
 * streaming (#619) and CONF:ADC:CHANnel / OBDiag / SAMC are too (#116/#541),
 * so no split file can legitimately disagree with the first. */
static void Streaming_BuildSdFileHeader(StreamingEncoding encoding) {
    size_t len = 0;

    if (Streaming_EncodingIsCsv(encoding)) {
        len = csv_GenerateHeaderToBuffer((char*)gSdHeaderBytes,
                                         sizeof(gSdHeaderBytes));
    } else if (encoding == Streaming_Json) {
        len = json_GenerateHeaderToBuffer((char*)gSdHeaderBytes,
                                          sizeof(gSdHeaderBytes));
    } else {
        /* #1377: the session's own channel set -- the mask the mapping was
         * built from, frozen at stream start (public channels only, bit n =
         * board channel n). The field holds 16 bits; a selection that needs
         * more is refused rather than truncated into a wrong channel list,
         * under the same rule as the overflow check below. */
        const uint64_t sel = Streaming_GetChannelMappingSelection();
        const unsigned maskBits = 8u * (unsigned)sizeof(
                ((DaqifiOutMessage*)0)->analog_in_port_enabled.bytes);
        if ((sel >> maskBits) != 0u) {
            LOG_E("SD: channel mask needs more than %u bits - the SD files "
                  "will have no header", maskBits);
            len = 0;
        } else {
            const NanopbSdSession session = {
                .ainEnabledMask = (uint32_t)sel,
                /* #1570: the session's frozen layout, not a recomputation
                 * (see Streaming_SessionLogsDio). */
                .digitalPortLogged = Streaming_DioInSet(),
            };
            tBoardData* pBoardData = BoardData_Get(BOARDDATA_ALL_DATA, true);
            len = Nanopb_EncodeSdHeader(pBoardData, &fields_sd_metadata,
                                        &session, gSdHeaderBytes,
                                        sizeof(gSdHeaderBytes));
        }
    }

    /* Reject a header that filled the buffer to the brim rather than ship it
     * truncated. csv_GenerateHeaderToBuffer hands generateHeader (size - 1),
     * and generateHeader's fast_strcpy_bounded stops at the bound WITHOUT
     * reporting it -- so a header that did not fit comes back as exactly
     * size - 1 bytes of valid-looking prefix. A file with no header is
     * recoverable by a client that knows the configuration; a file whose
     * column list is silently cut in half is not.
     *
     * Rejecting a genuine 511-byte header is the accepted false positive:
     * the worst real case measured is 444 B (16ch CSV, DIO on). */
    if (len >= sizeof(gSdHeaderBytes) - 1u) {
        LOG_E("SD: per-file header did not fit %u bytes (got %u) - split "
              "files will have no header", (unsigned)sizeof(gSdHeaderBytes),
              (unsigned)len);
        len = 0;
    }

    /* Publish. gSdHeaderValid is stored LAST and gates the two scalars above,
     * which in turn gate the byte array.
     *
     * The barrier makes that ordering explicit rather than incidental (Qodo
     * pass 1). It is not load-bearing on this part -- PIC32MZ is a
     * single-core, in-order M-class core, so a preempting task cannot observe
     * a store order different from program order, and the byte writes happen
     * inside csv_GenerateHeaderToBuffer / Nanopb_EncodeSdHeader,
     * opaque cross-TU calls that XC32 (no LTO) cannot sink stores across.
     * But both of those are
     * properties of the current build, not of the source, and the cost here is
     * exactly zero instructions.
     *
     * `volatile` on gSdHeaderBytes was the suggested alternative and does not
     * work: csv_GenerateHeaderToBuffer takes a plain `char *`, so the
     * qualifier would be cast away at the call and buy nothing while
     * pessimising every byte access that survived. */
    gSdHeaderEnc = (uint8_t)encoding;
    gSdHeaderLen = (uint32_t)len;
    /* #1177: protobuf has no inline header, so file 1 gets this one from the
     * first SD write. CSV/JSON must not: their inline header is already at
     * byte 0 of file 1. */
    gSdFirstFileHeaderPending = (encoding == Streaming_ProtoBuffer && len > 0u);
    __asm__ volatile ("" ::: "memory");
    gSdHeaderValid = true;
}

/* #1177: write the session's sd_metadata at the head of file 1, once.
 *
 * Called from the encoder loop's SD branch, before that iteration's data, so
 * the header lands ahead of the session's first SD bytes.
 *
 * The header goes in only when the ring has room for it AND the batch that
 * follows (`sdFree`, read at the top of this iteration, is a lower bound: this
 * task is the ring's only producer and the SD task only frees space). Without
 * that check the header could take the room the first batch needed, and that
 * all-or-nothing write would then be dropped, or would stall solo-SD for its
 * 10 s retry, on a healthy card (audit round 1). The batch is sized with the
 * header's bytes reserved (sdHdrReserve), so the two normally fit.
 *
 * Returns true once the header is in the ring, and only then clears the
 * pending flag. When it is not written the flag stays set, so a later
 * iteration tries again -- correct as long as no DATA has reached the ring
 * yet, which is why Streaming_SdFirstDataWritten() gives up on the header the
 * moment a batch lands without it (audit round 2). */
static bool Streaming_WriteSdFirstFileHeader(size_t sdFree, size_t dataLen) {
    if (!gSdHeaderValid || gSdHeaderLen == 0u) {
        gSdFirstFileHeaderPending = false;
        return false;
    }
    size_t len = (size_t)gSdHeaderLen;
    if (sdFree < dataLen || sdFree - dataLen < len) {
        return false;
    }
    if (sd_card_manager_WriteToBuffer((const char*)gSdHeaderBytes, len) != len) {
        return false;
    }
    gSdFirstFileHeaderPending = false;
    return true;
}

/* #1177: a batch reached the SD ring while file 1's header was still owed.
 * Anything written after this would land behind data, so the header is given
 * up and the miss is logged: the file is valid protobuf without metadata, as
 * every file 1 was before #1177. */
static void Streaming_SdFirstDataWritten(size_t sdFree, size_t dataLen) {
    if (!gSdFirstFileHeaderPending) {
        return;
    }
    gSdFirstFileHeaderPending = false;
    LOG_E("SD: first file's protobuf metadata not written (%u B free, "
          "%u B data) - that file has no sd_metadata (#1177)",
          (unsigned)sdFree, (unsigned)dataLen);
}

/* #824: hand the SD task the bytes to write at the head of a newly opened
 * log file, or 0 when this file should not carry one.
 *
 * Runs on app_SDCardTask. Everything it touches is integer: the cached bytes,
 * two scalars, and the encoders' header-sent getters. Those getters return a
 * file-static bool that only ever transitions false -> true, once, early in
 * the session -- a byte-wide load that cannot tear, reached through an
 * ordinary cross-translation-unit call, which is why it does not need to be
 * volatile at -O3 with no LTO on XC32 (the SET_ONCE_POINTER_AUDIT reasoning).
 *
 * Two things make it return 0, and together they reproduce exactly what the
 * old streaming-task block wrote:
 *
 *   - no header BUILT yet. The session's first file is opened before the
 *     encoder has run, so it gets none -- matching the old gSdFileWasReady
 *     latch, which SCPI_StartStreaming's readiness wait had already made true
 *     by the time the SD-only header block could have fired for file 1.
 *   - CSV/JSON with the encoder's inline header not yet emitted. That inline
 *     header is itself what lands at byte 0 of such a file, so writing here as
 *     well would duplicate it. Protobuf has no inline header and so no such
 *     predicate; every protobuf file from the first ROTATION onward carries
 *     its sd_metadata from here, and file 1 gets it from the streaming task
 *     (#1177, Streaming_WriteSdFirstFileHeader). */
size_t Streaming_GetSdFileHeader(const uint8_t** ppHeader) {
    if (ppHeader == NULL || !gSdHeaderValid) {
        return 0;
    }

    /* ONE read of the length, in publish order (gSdHeaderValid is stored
     * last by the builder, so testing it first cannot see a half-published
     * cache).
     *
     * An earlier revision of this comment justified the single read by
     * "a SCPI stop can zero the cache". That is no longer true and had
     * become misdocumentation of the concurrency model: nothing at stop
     * touches the cache -- only a STARTING session clears it, and that
     * cannot overlap a rotation open belonging to a live one.
     *
     * The single read is still the right shape. The writer runs on the
     * streaming task (pri 6) and this runs on the SD task (pri 5), so a
     * preemption between two reads of gSdHeaderLen is possible in
     * principle; reading it twice -- once to test, once to return -- would
     * let the second read disagree with the first and hand the caller a
     * length of 0 with *ppHeader already assigned. Harmless against
     * today's caller, which re-tests the length, and exactly the kind of
     * two-read gap that stops being harmless when someone later trusts the
     * pointer instead. */
    uint32_t len = gSdHeaderLen;
    if (len == 0u) {
        return 0;
    }

    StreamingEncoding enc = (StreamingEncoding)gSdHeaderEnc;
    if (Streaming_EncodingIsCsv(enc)) {
        if (!csv_IsHeaderSent()) {
            return 0;
        }
    } else if (enc == Streaming_Json) {
        if (!json_IsHeaderSent()) {
            return 0;
        }
    }

    *ppHeader = gSdHeaderBytes;
    return (size_t)len;
}

void Streaming_GetStats(StreamingStats* out) {
    if (out == NULL) return;
    taskENTER_CRITICAL();
    *out = gStreamStats;
    // Snapshot the volatile ISR counter into the struct copy. The volatile
    // read forces a fresh load from memory; the critical section blocks the
    // timer ISR (priority 1) so we get a coherent reading.
    /* #707/#745: net of dry ticks. A tick that fired before the session's
     * first shared scan completed had no sample to emit — it is not a
     * generated sample, so it is not counted as one. This keeps the documented
     * invariant exactly as it was:
     *   TimerISRCalls == TotalSamplesStreamed + QueueDroppedSamples
     * gDryTicks is internal and never reported on its own. */
    {
        uint64_t isrRaw = gTimerISRCalls;
        uint32_t dry = gDryTicks;
        out->timerISRCalls = (isrRaw > (uint64_t)dry) ? (isrRaw - (uint64_t)dry)
                                                     : 0u;
    }
    out->scanStaleDropped = gScanStaleDropped;  // #557 (separate volatile, like timerISRCalls)
    out->scanStaleDroppedSteady = gScanStaleDroppedSteady;  // #1018
    out->timerTicksLost = gTimerTicksLost;  // #1723
    taskEXIT_CRITICAL();
}

/* #1353: commands the mid-stream gate refused, reported by SYSTem:STReam:STATS?
 * as MidStreamRefusals. Zeroed with the other session counters by
 * Streaming_ClearStats (at START, and by STATS:CLEar), so after a stop it reads
 * the session just ended. One consequence, accepted: a refusal during START's
 * own pre-arm window lands before START's clear and is not counted. Incremented
 * from both SCPI transports, so the increment is in a critical section. */
static volatile uint32_t gMidStreamRefusals = 0u;

void Streaming_ClearStats(void) {
    // Defensive: this function uses taskENTER_CRITICAL which is not safe
    // from ISR context. All current callers (SCPI handlers, Streaming_Start)
    // run in task context. Belt-and-suspenders: configASSERT catches misuse
    // in debug builds, and the runtime guard below makes us silently no-op
    // (rather than crash) if called from an ISR in a release build where
    // configASSERT compiles out.
    //
    // Note: xPortIsInsideInterrupt() is not implemented in the PIC32MZ
    // FreeRTOS port, so we check uxInterruptNesting directly — the same
    // pattern used by Logger.c::LogIsInISR(). The variable is maintained
    // by the assembly ISR wrappers in ISR_Support.h.
    configASSERT(uxInterruptNesting == 0);
    if (uxInterruptNesting != 0) {
        return;
    }

    /* #1055 r3: THE RESCUE FLUSH THAT USED TO BE HERE IS GONE, and its
     * absence is the point of the record design.
     *
     * It existed because this function wiped the very counters an owed
     * summary still had to read -- so it emitted first to save them. With the
     * data snapshot into gSessionRecord at stop, this function can no longer
     * reach it: it zeroes the LIVE counters only. Keeping the flush would now
     * be actively harmful, because it would consume the record BEFORE the
     * stop-time SD teardown had added its discards to it -- turning a
     * rescue into the undercount it was written to avoid.
     *
     * It also carried a stated tradeoff ("a summary rescued this way may
     * undercount SD loss"). That tradeoff is retired rather than accepted. */

    gMidStreamRefusals = 0u;  // #1353: a single aligned 32-bit store

    // Mid-session clearing is intentionally allowed: callers may want to
    // measure throughput over a sub-window without restarting the stream
    // (e.g., wait for steady state, clear, measure for N seconds, query).
    // After this call, all counters represent "since last clear" rather
    // than "since session start" — the caller is responsible for tracking
    // the elapsed time of their measurement window.
    //
    // Single critical section covers ALL session observability state:
    //   - gStreamStats:     written by deferred ISR task (sample/drop counters)
    //                       and streaming task (encoder/output drop counters)
    //   - gTimerISRCalls:   written by timer ISR (priority 1)
    //   - gFlowWindow:      written by deferred ISR task (priority 9)
    //   - gFlowWindowCount: written by deferred ISR task
    //   - gQuesBits:        written by streaming task on threshold cross
    //   - Logger session one-shots: reset alongside so observers don't see
    //                       half-cleared session state across the boundary
    //
    // SCPI:STR:CLEARSTATS can be invoked mid-session from USB (priority 7).
    // The deferred task at priority 9 can preempt the SCPI handler at any
    // time, so without a single atomic clear a concurrent reader could see
    // half-reset state. taskENTER_CRITICAL raises syscall priority to 4,
    // blocking the timer ISR (priority 1) — and since the deferred task
    // wakes only via that ISR's notification, it's transitively blocked
    // for the duration of the clear.
    taskENTER_CRITICAL();
    memset((void*)&gStreamStats, 0, sizeof(gStreamStats));
    Streaming_EpochHorizonResetIfIdle();  // #1390: idle clears never alias
    gStatsEpoch++;  // #1390: samples queued before this belong to the cleared stats
    if (gStatsEpoch == gOldestLiveEpoch) {
        gEpochAliased = true;  // #1390: wrapped onto a retained stamp
    }
    gTimerISRCalls = 0;
    gScanStaleDropped = 0;
    gScanStaleDroppedSteady = 0;  // #1018 — same critical section as its raw twin
    gTimerTicksLost = 0;          // #1723: gTimerLastMatch keeps running
    /* #814: gClipLiveMask is deliberately NOT cleared here. This function also
     * serves SYST:STR:STATS:CLEar, which a client may issue MID-SESSION, and
     * the live mask is not a session statistic -- zeroing it there would report
     * 'not clipping' for a channel still sitting on a rail until the next
     * delivered sample republished it. Streaming_Stop clears it (there is no
     * live frame once the timer is off) and Streaming_Init clears it at boot,
     * which between them cover every point where it must read zero. */
    gDryTicks = 0;
    gScanEosSeq = 1u;       // #557/#563: prime seq one ahead of "seen" so the
    gScanEosSeqSeen = 0u;   // first post-start tick (no scan completed yet) reads fresh
#if PB_PROFILE_COUNTERS
    // #388: also clear UsbCdc's in-flight DMA timestamp so it doesn't
    // leak into the new session's usbDmaPendingCycles on the next
    // WRITE_COMPLETE event.
    UsbCdc_Profile_ResetPendingStamp();
#endif
    memset(gFlowWindow, 0, sizeof(gFlowWindow));
    gFlowWindowCount = 0;
    taskENTER_CRITICAL();
    gQuesBits &= QUES_BIT_SPI_BUS_FAULT;  // externally-owned fault bit survives session clears
    taskEXIT_CRITICAL();
    // #397 reset per-transport down-since trackers so a new session starts
    // with every transport considered healthy, regardless of pre-session state.
    gTransportDownSinceUsb = 0;
    gTransportDownSinceWifi = 0;
    gTransportDownSinceSd = 0;
    Logger_ResetSessionOneShots();
    taskEXIT_CRITICAL();
    // NOTE: Pool max-used is NOT reset here — it persists across sessions
    // so users can check peak usage after stopping.
}

/**
 * Compute the flow window size based on streaming frequency.
 * If gFlowWindowOverride > 0, uses that value directly (clamped to MIN..MAX).
 * Otherwise auto-calculates: clamp(frequency * 2, MIN, MAX), giving ~2 seconds
 * of history at any rate with a floor for statistical significance.
 */
static void Streaming_InitFlowWindow(uint64_t frequency) {
    if (gFlowWindowOverride > 0) {
        uint32_t n = gFlowWindowOverride;
        if (n < FLOW_WINDOW_MIN) n = FLOW_WINDOW_MIN;
        if (n > FLOW_WINDOW_MAX) n = FLOW_WINDOW_MAX;
        gFlowWindowSize = n;
    } else {
        uint64_t n = frequency * 2;
        if (n < FLOW_WINDOW_MIN) n = FLOW_WINDOW_MIN;
        if (n > FLOW_WINDOW_MAX) n = FLOW_WINDOW_MAX;
        gFlowWindowSize = (uint32_t)n;
    }
    memset(gFlowWindow, 0, sizeof(gFlowWindow));
    gFlowWindowCount = 0;
    taskENTER_CRITICAL();
    gQuesBits &= QUES_BIT_SPI_BUS_FAULT;  // RMW: preserve externally-owned fault bit
    taskEXIT_CRITICAL();
}

void Streaming_QuesExternalSet(uint32_t mask)
{
    taskENTER_CRITICAL();
    gQuesBits |= mask;
    taskEXIT_CRITICAL();
}

void Streaming_QuesExternalClear(uint32_t mask)
{
    taskENTER_CRITICAL();
    gQuesBits &= ~mask;
    taskEXIT_CRITICAL();
}

/**
 * Called once per sample period from the deferred ISR task.
 * Updates the windowed flow tracking and recomputes loss percentage.
 * @param dropped true if this sample was dropped (queue full)
 */
static void Streaming_UpdateFlowWindow(bool dropped) {
    gFlowWindow[1].attempted++;
    if (dropped) {
        gFlowWindow[1].dropped++;
    }
    gFlowWindowCount++;

    // Rotate window when current half is full
    if (gFlowWindowCount >= gFlowWindowSize) {
        gFlowWindow[0] = gFlowWindow[1];
        memset(&gFlowWindow[1], 0, sizeof(FlowWindow));
        gFlowWindowCount = 0;
    }

    // Compute loss over both halves (previous + current)
    uint32_t totalAttempted = gFlowWindow[0].attempted + gFlowWindow[1].attempted;
    uint32_t totalDropped = gFlowWindow[0].dropped + gFlowWindow[1].dropped;

    uint32_t lossPct = 0;
    if (totalAttempted > 0) {
        lossPct = (totalDropped * 100) / totalAttempted;
    }
    // Critical section: keep windowLossPercent and gQuesBits coherent for
    // SCPI snapshot reads (also protects RMW on gQuesBits which is modified
    // by the streaming task at lower priority)
    taskENTER_CRITICAL();
    gStreamStats.windowLossPercent = lossPct;
    if (lossPct >= gLossThresholdPct) {
        gQuesBits |= QUES_BIT_DATA_LOSS;
    } else {
        gQuesBits &= ~QUES_BIT_DATA_LOSS;
    }
    taskEXIT_CRITICAL();
}

bool Streaming_IsClipping(void)
{
    /* Plain 32-bit load -- atomic on PIC32MZ, single writer (the deferred
     * streaming task). No critical section: taking one here would add ISR
     * latency on a path the protobuf encoder hits once per frame. */
    return (gClipLiveMask != 0u);
}

uint32_t Streaming_GetQuesBits(void) {
    return gQuesBits;  // 32-bit read is atomic on PIC32MZ
}

void Streaming_IncrEosOverruns(uint32_t missed) {
    gStreamStats.eosOverruns += missed;  // Single writer (EOS task, pri 9)
}

// #557: called from the ADC EOS ISR (ADC_EOSInterruptCB) each time the shared
// MODULE7 scan completes. Single volatile write — ISR-safe, no critical section.
void Streaming_NoteEosFired(void) {
    gScanEosSeq++;   /* bump per completed scan; the EOS ISR is the only writer (RMW safe) */
}

#if PB_PROFILE_COUNTERS
// #388: PB streaming profile sample inputs from UsbCdc.c.  Each writer
// (USB task, pri 7) is a single producer for its respective counter, but
// gStreamStats is read via Streaming_GetStats() under taskENTER_CRITICAL,
// so the 64-bit accumulate must also be critical-section guarded to
// prevent torn reads on the snapshot side.  Idle-count is 32-bit so the
// increment is atomic on PIC32MZ and doesn't need the critical section.
void Streaming_AddProfileSample_WriteBuf(uint32_t cycles) {
    taskENTER_CRITICAL();
    gStreamStats.usbWriteBufCycles += cycles;
    taskEXIT_CRITICAL();
}
void Streaming_AddProfileSample_DmaCopy(uint32_t cycles) {
    taskENTER_CRITICAL();
    gStreamStats.usbDmaCopyCycles += cycles;
    taskEXIT_CRITICAL();
}
void Streaming_AddProfileSample_DmaIdle(void) {
    // docs/MCU_REFERENCE.md: 32-bit RMW (`++`) is NOT atomic — must be critical-
    // section guarded.  Streaming_ClearStats() zeroes gStreamStats under
    // taskENTER_CRITICAL, so an unguarded ++ here could lose a count
    // across the clear boundary.
    taskENTER_CRITICAL();
    gStreamStats.usbDmaIdleCount++;
    taskEXIT_CRITICAL();
}
void Streaming_AddProfileSample_DmaPending_FromISR(uint32_t cycles) {
    // Called from USB_DEVICE_CDC_EVENT_WRITE_COMPLETE handler (ISR
    // context per UsbCdc.c file header).  taskENTER_CRITICAL is task-
    // context only — use the FROM_ISR variant to bracket the 64-bit
    // accumulate.
    UBaseType_t saved = taskENTER_CRITICAL_FROM_ISR();
    gStreamStats.usbDmaPendingCycles += cycles;
    taskEXIT_CRITICAL_FROM_ISR(saved);
}
#endif

uint32_t Streaming_GetLossThreshold(void) {
    return gLossThresholdPct;
}

void Streaming_SetLossThreshold(uint32_t pct) {
    if (pct < 1) pct = 1;
    if (pct > 100) pct = 100;
    gLossThresholdPct = pct;  // takes effect immediately (next flow window check)
}

uint32_t Streaming_GetFlowWindowOverride(void) {
    return gFlowWindowOverride;
}

void Streaming_SetFlowWindowOverride(uint32_t size) {
    // 0 = auto, otherwise clamped at next streaming start
    gFlowWindowOverride = size;
}

// Stop then (re)start the streaming timer + task to apply the current
// runtime config (frequency, IsEnabled, interface).
//
// IMPORTANT — this does NOT partition/allocate the streaming buffer pool.
// Buffer partitioning (USB/WiFi/SD/encoder circular buffers + sample pool)
// is the CALLER's responsibility and lives in SCPI_StartStreaming's inline
// setup (and the shared PrepareStreamingBuffers helper).  Code that pokes
// pStreamCfg->IsEnabled and calls Streaming_UpdateState() WITHOUT first
// partitioning (e.g. an ad-hoc benchmark) will run the encoder against
// stale/unsized buffers and produce 0 bytes — see #520.  If you reach for
// this to start a stream, make sure the pool has been partitioned for the
// active interface first.
void Streaming_UpdateState(void) {
    Streaming_Stop();
    Streaming_Start();
}

/**
 * @brief Handles streaming tasks by checking available data and writing it to active communication channels.
 * 
 * This function continuously monitors the availability of Analog and Digital I/O data and streams it 
 * over active communication channels (USB, WiFi, SD). It encodes data in the specified format and writes 
 * the output to all active channels based on available buffer sizes.
 * 
 * @param runtimeConfig Pointer to the runtime configuration of the board, including streaming settings.
 * @param boardData Pointer to the data structure that contains the board's input/output data.
 * 
 * @note This function will return early if streaming is disabled or there is no data to process.
 */

// #662 batch-pop: per encoder wake, encode up to STREAMING_BATCH_MAX samples
// back-to-back into one buffer, then a SINGLE output write of the concatenated
// framed messages. Amortizes the per-wake output-write + size-query overhead
// across N samples. Each encoder call pops one sample and emits a self-framed
// unit (PB length-delimited / CSV row / JSON object), so concatenating N is
// byte-identical to N separate writes — invisible to clients (no wire-format
// change). Bounded so a backlog can't monopolize the encoder or delay the
// output write beyond N samples' worth. STREAMING_BATCH_MIN_ROOM is a
// conservative worst-case single-message size: the batch stops before an
// encode that isn't guaranteed to fit, so a 0 encoder return unambiguously
// means empty-queue/failure rather than truncation.
#define STREAMING_BATCH_MAX      8u
#define STREAMING_BATCH_MIN_ROOM 1024u

void streaming_Task(void) {
    // Enable FPU context saving for this task (required for ADC voltage conversion)
    portTASK_USES_FLOATING_POINT();

     TickType_t xBlockTime = portMAX_DELAY;
    NanopbFlagsArray nanopbFlag;
    size_t usbSize, wifiSize, sdSize;
    /* #371/#372: USB/WiFi gates moved to ActiveInterface checks at the
     * write sites — hasUsb / hasWifi are no longer consulted, removed
     * from the per-iteration switch.  hasSD is still consulted by the SD
     * write block below. */
    bool hasSD = false;
    bool AINDataAvailable;
    size_t packetSize=0;    
    tBoardData * pBoardData = BoardData_Get(
            BOARDDATA_ALL_DATA,
            0);
     StreamingRuntimeConfig * pRunTimeStreamConf = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    while(1) {
        ulTaskNotifyTake(pdFALSE, xBlockTime);
        DioProbe_Toggle(7);  /* probe 7: encoder task wake */

        // Don't process data or update QUES bits after streaming stops.
        // A notification may already be pending when Stop clears gQuesBits.
        if (!pRunTimeStreamConf->IsEnabled) {
            continue;
        }

        /* #486 — quiescence flag for cross-task sync against
         * SCPI_StartStreaming re-partition.  Set BEFORE any deref of the
         * encoder buffer pointer, sample queue (AInSampleList_IsEmpty
         * reads queue head/tail; AInSampleList_InitializeExternal calls
         * vQueueDelete + xQueueCreate so the queue handle itself is a
         * use-after-free target), DIO sample list, or output buffer
         * size accessors.
         *
         * The compiler memory barrier prevents -O3 from hoisting any
         * subsequent non-volatile read above the volatile flag store.
         * The volatile keyword alone orders the store with respect to
         * OTHER volatile accesses, not non-volatile reads like the
         * IsEmpty / WriteBuffFreeSize helpers below.
         *
         * Re-check IsEnabled inside the flag window to close the TOCTOU
         * between the line-1556 check above and this commit point — if
         * SCPI flipped IsEnabled between those two reads, we clear the
         * flag and skip this iteration so quiescence is observable. */
        gStreamingTaskInCritical = 1;
        __asm__ __volatile__ ("" ::: "memory");
        if (!pRunTimeStreamConf->IsEnabled) {
            goto iter_done;
        }

        // #397 self-heal check: if every configured transport has been
        // down for longer than the grace window, auto-stop the stream
        // and surface the reason via QUES bit 12 + LOG_E.  Individual
        // overflow bits (USB/WiFi/SD) still fire pre-grace for transient
        // drops — this only fires when nothing is consuming our data.
        if (Streaming_AllConfiguredTransportsDead(pRunTimeStreamConf)) {
            taskENTER_CRITICAL();
            gQuesBits |= QUES_BIT_TRANSPORT_DOWN;
            taskEXIT_CRITICAL();
            LOG_E("Streaming: all configured transports down >%u s - auto-stop",
                  (unsigned)gTransportGraceSec);
            pRunTimeStreamConf->IsEnabled = false;
            Streaming_Stop();
            /* #1650: end the SD recording the way SYST:STR:STOP does. Without
             * this the manager stayed in WRITE with its file open (no producer
             * behind it): the sub-sector tail of the ring was never written,
             * the manifest never finished, and SD commands answered busy until
             * a STOP -- from a client who, by the definition of this branch,
             * may not be there. The same claim-checked request STOP makes,
             * shared so the two cannot drift; it touches nothing unless the
             * armed WRITE is this session's streaming log (not a benchmark,
             * not a USB-only session). It does NOT wait for the close: this is
             * the encoder task, and STOP's idle wait belongs to the SCPI task.
             * Non-blocking, so it is safe inside this quiescence window. The
             * #1055 summary hold then sees the manager go idle and emits a
             * complete summary; before, it never did, and every auto-stopped
             * SD session's summary came out after the 5 s bound labelled
             * incomplete. */
            (void)sd_card_manager_RequestStreamingLogTeardown(
                    BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS));
            /* ⛔ #1055 r6/r7: THERE IS NO EMIT CALL ON THIS PATH ANY MORE, and the
             * paragraph that used to be here described one.
             *
             * It read "Emit immediately here instead ... what this call prevents is
             * indefinite silence" -- written when #982 added a forced emit at this
             * point, because the auto-stop has no SD-idle wait and
             * Streaming_Start()'s backstop only fires at the NEXT session's start,
             * which may never come (auto-stop means every transport looked dead, so
             * nobody may be watching to restart it).
             *
             * r6 removed that call, and the concern is now handled where it belongs
             * rather than here: app_SDCardTask polls the unforced emitter every
             * iteration and the hold is bounded, so this session's summary is emitted
             * by the POLL -- after the teardown drains, or after
             * STREAMING_SD_HOLD_MAX_MS with the teardown labelled incomplete.
             *
             * Nothing is emitted at this line, and nothing here should be read as
             * immediate: Streaming_Stop() above leaves the record pending and the
             * poll is what consumes it. That also retires this path's old accepted
             * cost -- it used to be allowed to miss stop-time SD-drain loss, and now
             * it waits for that loss like every other path. */
            goto iter_done;
        }

        // Encoder buffer must be set (from pool) before encoding
        if (buffer == NULL || bufferSize == 0) {
            goto iter_done;
        }

        /* #1570: a digital sample is only ever inside a queued set, so the
         * analog queue is the only one there is to look at. */
        AINDataAvailable = !AInSampleList_IsEmpty();

        if (!AINDataAvailable) {
            goto iter_done;
        }

        usbSize = UsbCdc_WriteBuffFreeSize(NULL);
        wifiSize = wifi_manager_GetWriteBuffFreeSize();
        /* #757: gate on IsBufferAccepting, not IsWriteReady.
         *
         * The old gate asked "is a file open right now", which is false for
         * the whole of a size rotation -- and a FatFs create is O(N) in
         * directory occupancy, so that window grew with the log. Every packet
         * encoded during it was discarded and counted in SdDroppedBytes:
         * measured ~9 KB/s on a populated card, and the loss is quadratic in
         * encoder rate because a faster encoder both fills files sooner and
         * produces more per window.
         *
         * IsBufferAccepting stays true across that window. It is safe because
         * the rotation drains the buffer (to a snapshot, #822) before closing
         * the old handle, so the bytes accepted here belong to the new file.
         *
         * #824 removed the byte-0 constraint that used to come with that: the
         * header is now written into the new file directly by the SD task at
         * open, not pushed through this buffer, so the rotation no longer
         * resets the buffer at all and whatever is still in it simply becomes
         * the new file's first data. */
        sdSize = sd_card_manager_IsBufferAccepting()
               ? sd_card_manager_GetWriteBuffFreeSize()
               : 0;

        /* #824: the per-file SD header no longer travels through the SD
         * circular buffer. The SD task now writes it straight into each new
         * file at open (sd_card_manager.c OPEN_FILE), which is what lets a
         * rotation KEEP the bytes the encoder appended during the pre-close
         * drain instead of resetting the buffer so the header lands at byte 0.
         *
         * All this task still owns is BUILDING the header, once per session.
         * The content is fixed for the session anyway: SYST:STR:FORmat and
         * CONF:ADC:CHANnel are both rejected while streaming (#619 / #116),
         * so there is nothing to re-read per file.
         *
         * HERE rather than in Streaming_Start(), and that placement is
         * load-bearing in two ways.
         *
         * It keeps generation off app_SDCardTask, which cannot afford it:
         * the encoder's frame measures 1,792 bytes (xc32-objdump: `addiu
         * sp,sp,-1768` in Nanopb_EncodeImpl.part.1 plus 24 in its
         * Nanopb_EncodeSdHeader wrapper; 1,744 before #1377) against
         * that task's 5,120-byte stack (#1780) with 3,336 already
         * peak-used, and the DaqifiOutMessage it builds there carries float
         * members while the task is on docs/MCU_REFERENCE.md's pure-integer list -- the
         * #369 pattern. The SCPI task calling Streaming_Start() could afford
         * it (SCPI_SysInfoGet already pays the same frame), so this is about
         * the reader, not the writer.
         *
         * And it preserves what the session's FIRST file gets. That file is
         * opened by SCPI_StartStreaming BEFORE Streaming_Start() runs -- it
         * waits on sd_card_manager_IsWriteReady() -- so building the header
         * any earlier would hand OPEN_FILE a header for file 1, which never
         * had a separately-written one: the old gSdFileWasReady latch was
         * initialised from IsWriteReady() precisely so the SD-only header
         * block skipped it. For CSV/JSON that is right (the encoder's inline
         * header lands there instead); for protobuf, file 1 gets it from
         * Streaming_WriteSdFirstFileHeader ahead of the session's first SD
         * data (#1177). */
        if (!gSdHeaderValid && gSdExpectedThisSession) {
            Streaming_BuildSdFileHeader(pRunTimeStreamConf->Encoding);
        }

        // Compute hasSD for the SD write block below.  ActiveInterface
        // selects which network/USB output(s) are streamed to:
        //   - USB:        USB only       (+ SD if SD-logging is enabled — see override below)
        //   - WiFi:       WiFi only      (WiFi+SD unsupported; share SPI bus)
        //   - SD:         SD only
        //   - UsbAndSd:   USB + SD concurrent
        // USB and WiFi write blocks gate on ActiveInterface directly
        // (per #371 / #372 silent-loss fixes).  Only the SD write block
        // still consults a free-space flag, since its retry path needs
        // to distinguish "buffer too full right now" from "SD not active".
        // The "SD-logging enabled" override below can also enable SD
        // writes for ActiveInterface=USB or SD — only WiFi is excluded.
        switch (pRunTimeStreamConf->ActiveInterface) {
            case StreamingInterface_SD:
            case StreamingInterface_UsbAndSd:
                hasSD = (sdSize >= 128);
                break;
            default:
                hasSD = false;
                break;
        }

        // Override: If SD card logging is explicitly enabled, automatically enable SD output
        // Only allow USB+SD (not WiFi+SD, as they share the SPI bus)
        sd_card_manager_settings_t* pSDCardSettings =
            BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
        if (pSDCardSettings && pSDCardSettings->enable &&
            pSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {
            // Only enable SD if we're not streaming to WiFi (SPI bus conflict)
            if (pRunTimeStreamConf->ActiveInterface != StreamingInterface_WiFi) {
                hasSD = (sdSize >= 128);
            }
        }

        // Log streaming start info once for debugging
        LOG_I_SESSION(LOG_SESSION_STREAM_STARTED,
            "Streaming started: interface=%d, usbSize=%u, wifiSize=%u, sdSize=%u",
            pRunTimeStreamConf->ActiveInterface, usbSize, wifiSize, sdSize);

        // CRITICAL: Always encode to drain the sample queue, even if no outputs have space
        // This prevents queue backup which causes the deferred interrupt task to drop samples
        // If no outputs available, sample will be encoded then discarded (better than queue backup)

        // Always encode at full buffer capacity. The encoder pops samples
        // from the queue regardless of output space — this prevents queue
        // backup and dropped samples. Encoded data is then written to
        // whichever outputs have space, and discarded if none do.
        // Previously used min(128, output_free) which caused CSV 16ch
        // encoder failures when USB buffer was full (128 < row size ~172).
        // #662 batch-pop: encode up to STREAMING_BATCH_MAX samples back-to-back
        // into `buffer`, accumulating framed messages, then a SINGLE output
        // write below of the whole batch. Availability + room are re-checked
        // every iteration (the pri-9 deferred task may enqueue concurrently).
        // At steady state (queue depth 1) this is a batch of 1 — identical to
        // the pre-#662 path.
        //
        // The batch total is bounded by BOTH the encoder buffer AND the smallest
        // ACTIVE transport ring's free space (#686 review): the transport writes
        // below are all-or-nothing, and a single write larger than a ring's
        // capacity can NEVER succeed (even on an empty ring), so an over-large
        // batch is total loss on a small ring (e.g. WiFi min 1400). Free size is
        // a safe bound: nothing writes these rings until after this loop, so the
        // snapshot only grows.
        //
        // #1021 corrects what this comment used to claim about the first
        // message: that the FIRST message is always safe to encode because
        // "one framed message fits any legal ring". It does not, for two
        // reasons, and the audit of PR #991 reproduced the consequence -- a
        // 1,563 B raw-JSON message offered to a 1,400 B WiFi ring, unwritable
        // at any point in the future, retried for the full 10 s timeout and
        // then discarded, with the encoder stalled for that whole window.
        //   1. "One message" is not one sample. All three encoders loop
        //      INTERNALLY until the room they were handed runs out
        //      (csv_encoder.c `while (1)`, NanoPB_Encoder.c
        //      `while (queueSize > 0)`, JSON_Encoder.c's AIN loop), and at
        //      batchIdx == 0 the room handed over is the WHOLE encoder buffer.
        //      So any queue backlog makes a single encode return thousands of
        //      bytes -- a property of the backlog, not of the channel count.
        //   2. The smallest LEGAL ring is smaller than the encoder buffer:
        //      STREAMING_WIFI_MIN is 1,400 and STREAMING_SD_CIRCULAR_MIN 4,096
        //      (StreamingBufferPool.h) against an 8,192 B default encoder
        //      buffer, and SYSTem:MEMory:{WIFI,SD,ENCoder}:BUFfer let an
        //      operator select exactly that pairing.
        // The first message is still always encoded -- that is what keeps the
        // queue draining -- and its room cannot be bounded away: capping it
        // would defeat JSON_Encoder.c's `fullCapacityCall` test (#164/#961),
        // which recognises a sample that fits NO buffer ONLY when it was
        // offered the real full buffer, and without that recognition such a
        // sample is retained forever at the queue head. That is the deadlock
        // this bypass exists to prevent. What #1021 changes is the FAILURE:
        // an undeliverable first message is dropped at once with a diagnostic
        // instead of stalling the encoder for 10 s first, and ADDITIONAL
        // messages are bounded so they can never build one.
        // #1568 then bounds the PROTOBUF encode by the ring too: it has no
        // full-capacity test to protect, so for protobuf the "cannot be
        // bounded away" above no longer holds -- see the #1568 block below.
        // CSV and JSON keep the whole buffer.
        size_t batchXportFree = bufferSize;
        /* #1021: each active ring's capacity, computed once. Read here rather
         * than at the four places that want one, because the write sites below
         * need the SAME figure the batch was bounded against -- recomputing it
         * per site invites the two drifting apart on a later edit. */
        size_t usbCap = Streaming_RingCapacity(
                StreamingBufferPool_UsbSize(), usbSize);
        /* #1727: the WiFi ring's real size, which is not its pool slice in
         * the WiFi-only text layout (coherent ring, 1,400 B slice). */
        size_t wifiCap = Streaming_RingCapacity(
                wifi_tcp_server_WriteBufferSize(), wifiSize);
        size_t sdCap = Streaming_RingCapacity(
                StreamingBufferPool_SdCircularSize(), sdSize);
        /* The same min taken over ring CAPACITY, which is what decides
         * "can never be written" as opposed to "cannot be written just yet".
         * Free space is the wrong test for that, and dangerously so: a
         * momentarily-full-but-draining ring reads free == 0, and condemning a
         * packet on that would discard exactly the data the #520 backpressure
         * path exists to hold. Capacity changes only when the pool is
         * re-partitioned, which SYSTem:MEMory:* refuses while streaming. */
        size_t batchXportCap = bufferSize;
        switch (pRunTimeStreamConf->ActiveInterface) {
            case StreamingInterface_USB:
                batchXportFree = usbSize;
                batchXportCap = usbCap;
                break;
            case StreamingInterface_WiFi:
                batchXportFree = wifiSize;
                batchXportCap = wifiCap;
                break;
            case StreamingInterface_SD:
                batchXportFree = sdSize;
                batchXportCap = sdCap;
                break;
            case StreamingInterface_UsbAndSd:
                batchXportFree = (usbSize < sdSize) ? usbSize : sdSize;
                batchXportCap = (usbCap < sdCap) ? usbCap : sdCap;
                break;
            default: break;
        }
        if (hasSD) {                         // SD-logging override also writes SD
            if (sdSize < batchXportFree) {
                batchXportFree = sdSize;
            }
            if (sdCap < batchXportCap) {
                batchXportCap = sdCap;
            }
        }
        /* #1177: while file 1's header is still owed, keep its bytes free in
         * the SD ring when sizing this batch -- the first encode and the
         * append test below both use it -- so the header and the batch fit
         * together (audit rounds 2-4). batchXportCap itself is left alone: it
         * also decides which packets can NEVER be written, and that verdict
         * must not shrink. */
        size_t sdHdrReserve = (hasSD && gSdFirstFileHeaderPending)
                            ? (size_t)gSdHeaderLen : 0u;
        /* #1568: whether this session writes the SD ring. The #1568 bound
         * below is not applied when it does (fw#1573 audits r2, r3): the SD
         * manager drains whole 512 B sectors only, and an iteration that
         * finds under 128 B free sheds its batch (hasSD above), so splitting
         * a backlog that one write used to hold can strand a tail or shed the
         * remainder. The latch and the interfaces as well as hasSD, so a
         * momentarily full SD ring does not switch the exclusion off. */
        bool sdSession = hasSD || gSdExpectedThisSession ||
            pRunTimeStreamConf->ActiveInterface == StreamingInterface_SD ||
            pRunTimeStreamConf->ActiveInterface == StreamingInterface_UsbAndSd;
        packetSize = 0;
        /* #1390: a new packet -- see Streaming_BookAbandonedPacket. It holds
         * stamps until iter_done, so the wrap horizon must not move. */
        gPacketAinNoted = 0u;
        gPacketDioNoted = 0u;
        gPacketNotedEpoch = gStatsEpoch;
        taskENTER_CRITICAL();
        gEncoderPacketOpen = true;
        taskEXIT_CRITICAL();
        /* #1390: what became of this packet on the host-facing output. NONE at
         * the end of the output section with streaming disabled means STOP
         * abandoned it: see the booking just before DioProbe_PulseEnd(9). */
        uint8_t pktFate = PKT_FATE_NONE;
        for (uint32_t batchIdx = 0; batchIdx < STREAMING_BATCH_MAX; batchIdx++) {
            if (AInSampleList_IsEmpty()) {
                break;                       // queue drained — normal batch end
            }
            uint8_t *encPtr = (uint8_t *) buffer + packetSize;
            size_t encRoom = bufferSize - packetSize;
            // First message always encoded (drain the queue); an additional
            // message is attempted only while MIN_ROOM still fits inside both
            // the encoder buffer and the smallest active transport ring's free
            // space. Addition (not subtraction) avoids size_t underflow when a
            // transport ring is momentarily full (free=0).
            /* #1021: those two tests are a floor on the room OFFERED, not a
             * ceiling on what comes back -- the encoders fill whatever room they
             * are given, so passing them was never enough to keep the batch
             * inside the ring: an ADDITIONAL message could still push the
             * accumulated packet past it and make the whole batch, earlier
             * messages included, undeliverable. Capping the room is what bounds
             * the result rather than the opening position, and is what makes the
             * single all-or-nothing write below actually fit.
             *
             * Only for batchIdx > 0, and that restriction is load-bearing:
             * `encRoom` is already `bufferSize - packetSize` here with
             * packetSize > 0, so JSON_Encoder.c's `fullCapacityCall` test is
             * ALREADY false on this path and narrowing the room further cannot
             * change its verdict. At batchIdx == 0 it would, which is why the
             * first message keeps the whole buffer (see above).
             *
             * The floor is preserved: the two break tests that open the block
             * below guarantee packetSize + MIN_ROOM <= batchXportFree, and
             * batchXportFree <= batchXportCap by construction (each is a min
             * over the same active rings, and a ring's free space never exceeds
             * its capacity -- min is monotone, so the relation survives the
             * min). The capped room is therefore never below
             * STREAMING_BATCH_MIN_ROOM: the same 1,024 B floor an encode on
             * this path is given today. */
            /* #1177 (audit round 3): the FIRST encode can pack many samples --
             * the protobuf fast path fills whatever room it gets -- so the
             * header's reservation must bound it too, not only the appends
             * below. Applied only while the header is owed (protobuf only, so
             * JSON's full-capacity test is never affected) and only when the
             * bounded room keeps the usual STREAMING_BATCH_MIN_ROOM floor, so
             * the queue is never starved; below that the header is given up
             * rather than the data. Bounded by the SD ring's own free space,
             * not batchXportFree: that is a min over every active ring, so a
             * full USB ring would read 0 and switch the bound off (audit
             * round 4). */
            if (batchIdx == 0 && sdHdrReserve > 0u &&
                sdSize >= sdHdrReserve + STREAMING_BATCH_MIN_ROOM &&
                sdSize - sdHdrReserve < encRoom) {
                encRoom = sdSize - sdHdrReserve;
            }
            /* #1568 (protobuf part): bound the protobuf encode by the smallest
             * active ring's capacity, so a backlog can never build a packet
             * that ring can never hold. The fast path fills whatever room it
             * gets, so at batchIdx == 0 -- handed the WHOLE encoder buffer
             * above -- a queue backlog used to come back as one packet larger
             * than a small ring (WiFi can be 1,400 B), which #1021 then gives
             * up whole: every sample in it lost. Bounded, the encoder stops at
             * the cap and the rest stays queued for the next batch.
             *
             * Protobuf only, matching the dispatch below (neither CSV nor
             * JSON): those two judge "this row can never fit" only on a call
             * offered the full buffer (the #164/#961/#978 tests named above),
             * so bounding them would switch that test off. They stay open on
             * #1568.
             *
             * Only when the cap is at least STREAMING_BATCH_MIN_ROOM: the fast
             * path emits nothing while less than one STREAMING_MSG_MAX_SIZE
             * message fits (NanoPB_Encoder.c), and the 1,024 B floor is the
             * room the batchIdx > 0 path already relies on for one message.
             * A cap below it (or 0, the "Pool too small" case) leaves the room
             * as it was. And only when it is smaller than the room: a ring
             * larger than the encoder buffer must not widen the room past it.
             *
             * Not limited to batchIdx == 0, because it changes nothing later:
             * there the ringRoom cap below is cap - packetSize, never above
             * this one.
             *
             * A session streaming the digital port is bounded too: each
             * tick's digital value rides in its set (#1570), so a backlog split
             * over several calls splits between whole sets. (fw#1573 excluded
             * such sessions while the fast path still attached one digital
             * sample per call to that call's first message; #1567 lifted that
             * condition, and #1570 retired the separate digital queue.)
             *
             * And only when the session does not write the SD ring
             * (sdSession above): there #1568 stays open, as for CSV and
             * JSON. */
            if (!Streaming_EncodingIsCsv(pRunTimeStreamConf->Encoding) &&
                pRunTimeStreamConf->Encoding != Streaming_Json &&
                !sdSession &&
                batchXportCap >= STREAMING_BATCH_MIN_ROOM &&
                batchXportCap < encRoom) {
                encRoom = batchXportCap;
            }
            if (batchIdx > 0) {
                if (encRoom < STREAMING_BATCH_MIN_ROOM) {
                    break;                   // no encoder-buffer room
                }
                if ((packetSize + STREAMING_BATCH_MIN_ROOM + sdHdrReserve) >
                        batchXportFree) {
                    break;                   // would overflow the smallest active ring
                }
                size_t ringRoom = (batchXportCap > packetSize + sdHdrReserve)
                                ? (batchXportCap - packetSize - sdHdrReserve) : 0;
                if (ringRoom < encRoom) {
                    encRoom = ringRoom;
                }
            }

            /* #1570: each set carries its tick's digital sample when the
             * session has the port on. */
            const bool dioNow = Streaming_DioInSet();
            nanopbFlag.Size = 0;
            nanopbFlag.Data[nanopbFlag.Size++] = DaqifiOutMessage_msg_time_stamp_tag;
            nanopbFlag.Data[nanopbFlag.Size++] = DaqifiOutMessage_analog_in_data_tag;
            if (dioNow) {
                nanopbFlag.Data[nanopbFlag.Size++] = DaqifiOutMessage_digital_data_tag;
                nanopbFlag.Data[nanopbFlag.Size++] = DaqifiOutMessage_digital_port_dir_tag;
            }

            size_t encoded = 0;
            DioProbe_PulseStart(8);  /* probe 8: encode duration */
            if (Streaming_EncodingIsCsv(pRunTimeStreamConf->Encoding)) {
                DIO_TIMING_TEST_WRITE_STATE(1);
                encoded = csv_Encode(pBoardData, &nanopbFlag, encPtr, encRoom);
                DIO_TIMING_TEST_WRITE_STATE(0);
            } else if (pRunTimeStreamConf->Encoding == Streaming_Json) {
                DIO_TIMING_TEST_WRITE_STATE(1);
                encoded = Json_Encode(pBoardData, &nanopbFlag, encPtr, encRoom);
                DIO_TIMING_TEST_WRITE_STATE(0);
            } else {
                DIO_TIMING_TEST_WRITE_STATE(1);
#if PB_PROFILE_COUNTERS
                uint32_t pbStart = _CP0_GET_COUNT();
                encoded = Nanopb_EncodeStreamingFast(pBoardData, &nanopbFlag, encPtr, encRoom);
                uint32_t pbCycles = _CP0_GET_COUNT() - pbStart;
                taskENTER_CRITICAL();
                gStreamStats.pbEncodeCycles += pbCycles;
                if (pbCycles > gStreamStats.pbEncodeMaxCycles) {
                    gStreamStats.pbEncodeMaxCycles = pbCycles;
                }
                if (encoded > 0) {
                    gStreamStats.pbEncodeBytesOut += encoded;
                }
                taskEXIT_CRITICAL();
#else
                encoded = Nanopb_EncodeStreamingFast(pBoardData, &nanopbFlag, encPtr, encRoom);
#endif
                DIO_TIMING_TEST_WRITE_STATE(0);
            }
            DioProbe_PulseEnd(8);

            if (encoded == 0) {
                /* The queue was non-empty (checked above) with guaranteed room,
                 * yet the encoder produced nothing -> a real encoder failure OR
                 * the #484 shutdown race (Streaming_Stop ran mid-iteration and
                 * the encoder saw partially torn-down state -- verified
                 * empirically to fire at Stop, not mid-stream).
                 *
                 * #970: book the EVENT, never a sample count. This return is a
                 * BYTE count (`packetSize += encoded` below), so zero is
                 * structurally the only "nothing written" value it has and
                 * cannot also carry cardinality. How many samples the call
                 * consumed is 0..N and differs per encoder AND per branch:
                 *   csv_Encode           -- 0 pops before EVERY one of its zero
                 *                           returns; nothing is ever lost, the
                 *                           row is simply retried next call.
                 *   Json_Encode          -- 0 pops (buffer full, retried), N
                 *                           (all-invalid validMask: consumed,
                 *                           carried no channel data, not a
                 *                           loss), or 1 (its oversize-sample
                 *                           drop arm -- genuinely lost, and the
                 *                           only case that is a loss).
                 *   Nanopb_Encode...Fast -- 0..N AIN pops plus up to one DIO
                 *                           pop, with losses that can also
                 *                           accompany a NON-zero return.
                 *
                 * The comment here used to assert "each encode pops exactly
                 * one, #297" and booked one encoderDroppedSamples on that
                 * basis. It is false for two of the three encoders, and for the
                 * common CSV/JSON buffer-full case it re-booked a STILL-QUEUED
                 * sample as a fresh loss on every tick -- inflating both
                 * EncoderDroppedSamples and the session-end loss percentage
                 * without bound. The #745 note at the dry-tick gate above
                 * already records one instance of that fabrication ("why every
                 * clean session reported one phantom drop"); this removes the
                 * class.
                 *
                 * An encoder that KNOWS it destroyed a sample now books it
                 * itself via Streaming_ReportEncoderSampleLoss(). Nothing is
                 * inferred from the zero here.
                 * #483: bump the Steady subset when past the 3 s startup grace. */
                if (pRunTimeStreamConf->IsEnabled) {
                    bool pastGrace = Streaming_PastStartupGrace();
                    taskENTER_CRITICAL();
                    gStreamStats.encoderFailures++;
                    if (pastGrace) {
                        gStreamStats.encoderFailuresSteady++;
                    }
                    gQuesBits |= QUES_BIT_ENCODER_FAIL;
                    taskEXIT_CRITICAL();
                    LOG_E_SESSION(LOG_SESSION_ENCODER_FAIL, "Streaming: Encoder failure detected");
                }
                break;
            }
            packetSize += encoded;
        }
        if (packetSize > 0) {
            taskENTER_CRITICAL();
            gStreamStats.totalBytesStreamed += packetSize;
            taskEXIT_CRITICAL();
        }
        /* #1021: name the cause while the sizes are still in hand.
         *
         * The byte loss itself is already counted by the per-transport blocks
         * below -- Usb/Wifi/SdDroppedBytes plus the matching QUES bit, exactly
         * as before this change; what those counters could never say is WHY,
         * and "buffer overflow" is actively misleading here because the ring is
         * not overflowing, it is too small to ever hold this packet. Emitted
         * from the loop rather than from Streaming_WriteWithRetry so it also
         * covers the no-retry write sites (UsbAndSd, and the multi-output SD
         * write), which never call that helper and so would otherwise report
         * this as an ordinary overflow with no hint that draining cannot fix
         * it. One-shot per session, like every other per-sample error here.
         *
         * batchXportCap is the min over the ACTIVE rings, so the wording says
         * "smallest": a packet above the min but below a larger ring's capacity
         * is still delivered to that larger ring (USB keeps its data while a
         * smaller co-active SD ring drops it), and the per-transport blocks
         * below decide that individually.
         *
         * The `!= 0` term mirrors Streaming_WriteWithRetry's, on purpose. A
         * zero capacity means the partition bookkeeping AND the live free-space
         * reading were both zero, which is the degenerate "Pool too small"
         * bail-out rather than a real ring size; the helper declines to condemn
         * a packet on that, so this must not announce that it did. */
        if (batchXportCap != 0u && packetSize > batchXportCap) {
            /* Kept under LOG_MESSAGE_SIZE (128, Logger.h -- vsnprintf is given
             * 126) so neither size is truncated away; the remedy is spelled out
             * in docs/STREAMING_AND_ADC.md rather than here. */
            LOG_E_SESSION(LOG_SESSION_XPORT_UNDELIVERABLE,
                "Streaming: packet %u B exceeds smallest active ring %u B - "
                "dropped, no drain fits it (#1021)",
                (unsigned)packetSize, (unsigned)batchXportCap);
        }
        DIO_TIMING_TEST_WRITE_STATE(1);
        if (packetSize > 0) {
            /* #1425, two outputs: what each of them did with this packet. */
            bool usbRefused = false, sdTook = false, sdDropCounted = false;
            DioProbe_PulseStart(9);  /* probe 9: output write duration */
            // All-or-nothing output writes. On timeout (10s), the interface
            // is assumed dead. Backpressure propagates to sample queue —
            // PoolExhaustedSamples (deferred task can't allocate) and
            // QueueOverflowSamples (deferred task can't enqueue) are the only
            // input-side data loss mechanisms.  Their sum is QueueDroppedSamples.
            // USB/WiFi: all-or-nothing without retry. Full packet written
            // or cleanly dropped (no garbled partial data). No retry because
            // the ISR→encoder feedback loop causes sample queue overflow.
            // #372: ActiveInterface == USB / UsbAndSd means we should ALWAYS push
            // to USB (or count the drop).  Previously `hasUsb = (usbSize >= 128)`
            // made this per-iteration, silently skipping UsbCdc_WriteToBuffer
            // when the buffer was nearly full — bytes lost with usbDroppedBytes
            // never incremented.  Same bug class as #371 on the WiFi path.
            // Now we call UsbCdc_WriteToBuffer unconditionally when USB is in
            // the active set; its own pre-check returns 0 on no-space, and
            // we count that as a drop.
            if (Streaming_UsbMayWait(pRunTimeStreamConf->ActiveInterface,
                                     gSdExpectedThisSession)) {
                // #520 backpressure (solo USB): block the encoder on a full USB
                // ring so the sample pool absorbs the burst (single drop point =
                // pool exhaustion), bounded by WriteWithRetry's 10 s
                // dead-interface timeout.  Same fix as the solo-WiFi path above.
                // With SD recording too (UsbAndSd, or USB with SD logging on,
                // #1425) USB takes the per-output no-retry drop below.
                size_t usbWr = Streaming_WriteWithRetry(
                    Streaming_UsbWrite, buffer, packetSize, usbCap);
                if (usbWr == STREAM_WRITE_RETURN_TIMEOUT) {
                    pktFate = PKT_FATE_DROPPED;
                    bool pastGrace = Streaming_PastStartupGrace();
                    taskENTER_CRITICAL();
                    gStreamStats.usbDroppedBytes += packetSize;
                    if (pastGrace) {
                        gStreamStats.usbDroppedBytesSteady += packetSize;
                    }
                    gQuesBits |= QUES_BIT_USB_OVERFLOW;
                    taskEXIT_CRITICAL();
                    LOG_E_SESSION(LOG_SESSION_USB_DROP,
                        "Streaming: USB write gave up - interface dead (10 s) or packet larger than the USB ring (#1021)");
                }
                else if (usbWr == packetSize) {
                    pktFate = PKT_FATE_WRITTEN;
                }
                // else: STOPPED (stop-abort) -- pktFate stays NONE (#1390).
            } else if (pRunTimeStreamConf->ActiveInterface == StreamingInterface_USB ||
                       pRunTimeStreamConf->ActiveInterface == StreamingInterface_UsbAndSd) {
                // Multi-output: per-output all-or-nothing drop, no waiting.
                if (Streaming_UsbWrite((const char*)buffer, packetSize) == packetSize) {
                    pktFate = PKT_FATE_WRITTEN;  // #1390: USB is the host-facing output
                } else {
                    usbRefused = true;  // #1425: booked once SD's outcome is known
                }
            }
            // #371: ActiveInterface == WiFi means we should ALWAYS push to WiFi
            // (or count the drop).  Previously `hasWifi = (wifiSize >= 128)` made
            // this per-iteration, silently skipping WriteBuffer when buffer
            // was nearly full — losing 86% of bytes at saturation with
            // wifiDroppedBytes=0.  Now we call WriteBuffer unconditionally when
            // WiFi is the active interface; WriteBuffer's pre-check returns 0
            // on no-space, and we count that as a drop.
            if (pRunTimeStreamConf->ActiveInterface == StreamingInterface_WiFi) {
                if (packetSize >= 4) {
                    LOG_E_SESSION(LOG_SESSION_PACKETSIZE,
                        "diag367: encoder packetSize=%u first4=0x%02x%02x%02x%02x",
                        (unsigned)packetSize,
                        (unsigned)buffer[0], (unsigned)buffer[1],
                        (unsigned)buffer[2], (unsigned)buffer[3]);
                } else {
                    LOG_E_SESSION(LOG_SESSION_PACKETSIZE,
                        "diag367: encoder packetSize=%u (<4 bytes)",
                        (unsigned)packetSize);
                }
                // #520 backpressure (solo WiFi): BLOCK the encoder while the
                // WiFi ring is full (bounded retry) so the sample pool absorbs
                // the burst and the SINGLE drop point becomes pool exhaustion
                // (PoolExhausted/QueueOverflow in the deferred ISR task) — NOT a
                // ring drop with the pool sitting empty.  The old all-or-nothing
                // no-retry path dropped at the ring while the pool's ~3000-slot
                // absorption capacity sat idle (HW-confirmed 2026-05-31: pool 1%
                // while ring pegged + dropping 1.17 MB over 60 s).  Bounded by
                // WriteWithRetry's 10 s dead-interface timeout so a stuck WINC
                // (#383/#385/#491) drops at the ring rather than wedging the
                // stream forever.  WriteWithRetry also aborts (STOPPED) if
                // streaming was stopped mid-retry, so STR:START quiescence isn't
                // blocked.
                size_t wifiWr = Streaming_WriteWithRetry(
                    wifi_manager_WriteToBuffer, buffer, packetSize, wifiCap);
                if (wifiWr == STREAM_WRITE_RETURN_TIMEOUT) {
                    pktFate = PKT_FATE_DROPPED;
                    bool pastGrace = Streaming_PastStartupGrace();
                    taskENTER_CRITICAL();
                    gStreamStats.wifiDroppedBytes += packetSize;
                    if (pastGrace) {
                        gStreamStats.wifiDroppedBytesSteady += packetSize;
                    }
                    gQuesBits |= QUES_BIT_WIFI_OVERFLOW;
                    taskEXIT_CRITICAL();
                    LOG_E_SESSION(LOG_SESSION_WIFI_DROP,
                        "Streaming: WiFi write gave up - interface dead (10 s) or packet larger than the WiFi ring (#1021)");
                }
                else if (wifiWr == packetSize) {
                    pktFate = PKT_FATE_WRITTEN;
                }
                // else: STOPPED (stop-abort, no drop bookkeeping) -- pktFate
                //       stays NONE and #1390 books it below.
            }
            if (hasSD) {
                if (gSdFirstFileHeaderPending) {
                    (void)Streaming_WriteSdFirstFileHeader(sdSize, packetSize);
                }
                if (pRunTimeStreamConf->ActiveInterface != StreamingInterface_SD) {
                    /* #534: multi-output — a stalled SD must never block the
                     * (healthy) USB path through this shared encoder loop.
                     * Gate is "not solo-SD" rather than "== UsbAndSd" because
                     * the SD-logging override above (SD enabled while
                     * ActiveInterface == USB) also produces concurrent
                     * USB+SD writes without the UsbAndSd enum value (Qodo
                     * pass-1 catch on PR #536).
                     * Saturation is already shed by the per-iteration
                     * hasSD = (sdSize >= 128) gate above (HW-verified: USB
                     * holds 100% of target at 2x SD over-rate while SD
                     * drops).  The remaining hazard is a HARD-STALLED card
                     * with the circular buffer stuck at partial fill —
                     * free space >= 128 but nothing draining — where
                     * WriteWithRetry would block 10 s PER PACKET and
                     * throttle USB to ~0.  No-retry write-if-space-else-
                     * drop+count, mirroring the USB side of this branch.
                     * Solo-SD keeps the blocking backpressure below
                     * (#520: pool absorbs the burst; single drop point). */
                    size_t sdWr = sd_card_manager_WriteToBuffer(
                            (const char*)buffer, packetSize);
                    if (sdWr == packetSize) {
                        sdTook = true;
                        Streaming_SdFirstDataWritten(sdSize, packetSize);
                    } else {
                        /* Skip the bookkeeping when streaming was stopped
                         * mid-iteration — mirrors WriteWithRetry's STOPPED
                         * path: a non-write during the stop transition (file
                         * closing, buffers being torn down) is not an SD
                         * fault and must not pollute the session stats. */
                        if (pRunTimeStreamConf->IsEnabled) {
                            sdDropCounted = true;
                            Streaming_CountSdDrop(packetSize);
                            LOG_E_SESSION(LOG_SESSION_SD_DROP,
                                "Streaming: SD buffer overflow (multi-output no-retry)");
                        }
                    }
                } else {
                    size_t wr = Streaming_WriteWithRetry(
                        sd_card_manager_WriteToBuffer, buffer, packetSize,
                        sdCap);
                    if (wr == STREAM_WRITE_RETURN_TIMEOUT) {
                        /* True 10 s interface-dead timeout (pass-5 Qodo
                         * refinement): bump drop counters + QUES bit + log. */
                        pktFate = PKT_FATE_DROPPED;
                        Streaming_CountSdDrop(packetSize);
                        LOG_E_SESSION(LOG_SESSION_SD_DROP,
                            "Streaming: SD write gave up - interface dead (10 s) or packet larger than the SD ring (#1021)");
                    }
                    else if (wr == packetSize) {
                        pktFate = PKT_FATE_WRITTEN;
                        Streaming_SdFirstDataWritten(sdSize, packetSize);
                    }
                    /* else: STOPPED (stop-abort, intentionally no drop
                     *       bookkeeping) -- pktFate stays NONE, #1390 below. */
                }
            }

            // Track packets discarded due to output buffer backpressure.
            // The streaming task always encodes to drain the sample queue
            // (preventing queueOverflowSamples from rising further), but
            // when an output buffer is too full (< 128 bytes free), the
            // encoded packet is silently discarded.  Count these drops so
            // SYST:STR:STATS? is accurate.
            {
                /* #691: the override term is the session LATCH, not the SD
                 * manager's live mode. Reading the live mode made this
                 * self-erasing — the same events that stop SD logging
                 * mid-session also clear WRITE mode, so the skip stopped
                 * being counted exactly when it started happening. */
                bool sdExpected = hasSD || (
                    pRunTimeStreamConf->ActiveInterface == StreamingInterface_SD ||
                    pRunTimeStreamConf->ActiveInterface == StreamingInterface_UsbAndSd ||
                    (gSdExpectedThisSession &&
                     pRunTimeStreamConf->ActiveInterface != StreamingInterface_WiFi));
                bool sdWritten = hasSD;

                if (sdExpected && !sdWritten) {
                    // Gate on IsEnabled, mirroring the #484 encoder-failure
                    // guard: if Streaming_Stop ran between this iteration's
                    // top-of-loop check and here, the SD file is mid-close
                    // and the failed write is teardown, not data loss the
                    // operator should see counted (Qodo #536).
                    if (pRunTimeStreamConf->IsEnabled) {
                        if (pRunTimeStreamConf->ActiveInterface == StreamingInterface_SD) {
                            pktFate = PKT_FATE_DROPPED;  // #1390: SD is host-facing
                        }
                        sdDropCounted = true;
                        Streaming_CountSdDrop(packetSize);
                        LOG_E_SESSION(LOG_SESSION_SD_DROP, "Streaming: SD output skipped (buffer full or file not ready)");
                    }
                }
            }

            /* #1425: USB refused the packet. If SD took it, or its loss on SD
             * was counted, it is a USB drop. Otherwise STOP landed before SD
             * could take it: neither output has it, pktFate stays NONE and it
             * is booked below as discarded by the stop, not as a loss. */
            if (usbRefused && (sdTook || sdDropCounted)) {
                pktFate = PKT_FATE_DROPPED;
                bool pastGrace = Streaming_PastStartupGrace();
                // docs/MCU_REFERENCE.md atomicity: 32-bit RMW (+=) is not atomic.
                // Single critical section covers both counter bumps so
                // a concurrent Streaming_GetStats snapshot sees the
                // pair coherently (steady never > total).
                taskENTER_CRITICAL();
                gStreamStats.usbDroppedBytes += packetSize;
                if (pastGrace) {
                    gStreamStats.usbDroppedBytesSteady += packetSize;
                }
                gQuesBits |= QUES_BIT_USB_OVERFLOW;
                taskEXIT_CRITICAL();
                LOG_E_SESSION(LOG_SESSION_USB_DROP, "Streaming: USB buffer overflow detected");
            }

            /* #1390 (audit r1 F2, r3): the packet was encoded -- its samples
             * popped and freed, so the session drain cannot see them -- but
             * never reached the host-facing output, and no loss counter took
             * it, because STOP landed during this iteration. That covers
             * WriteWithRetry's STOPPED return and every skip that defers to
             * IsEnabled (solo SD with its ring under 128 B free, the file
             * mid-close, and with two outputs a packet that neither took).
             * Book its samples as discarded by the stop. Every writeFn is
             * all-or-nothing, so none of its bytes reached a ring. */
            if (pktFate == PKT_FATE_NONE && !pRunTimeStreamConf->IsEnabled) {
                Streaming_BookAbandonedPacket();
            }
            DioProbe_PulseEnd(9);
        }
        DIO_TIMING_TEST_WRITE_STATE(0);

iter_done:
        /* #486: single-exit flag clear. All early `goto iter_done`
         * paths above land here; the normal end-of-iteration also
         * falls through. Guarantees the quiescence flag is cleared
         * on every loop iteration without scattering per-continue
         * clears that are easy to miss on future edits.
         *
         * Exit barrier (pass-4 Qodo importance-9): pairs with the
         * entry barrier at line 1594.  Without it, the compiler at
         * -O3 could sink the final encoder / buffer / output write
         * past the volatile flag store, defeating the protection
         * on the exit side. */
        __asm__ __volatile__ ("" ::: "memory");
        gStreamingTaskInCritical = 0;
        /* #1390: this iteration's packet, if any, is finished; if nothing
         * else is retained, move the epoch-wrap horizon up. */
        taskENTER_CRITICAL();
        gEncoderPacketOpen = false;
        Streaming_EpochHorizonResetIfIdle();
        taskEXIT_CRITICAL();
    }
}

void TimestampTimer_Init(void) {
    //     Initialize and start timestamp timer
    //     This is a free running timer used for reference -
    //     this doesn't interrupt or callback

    // Stack sizes profiled under stress. See issue #230.
    if (gStreamingTaskHandle == NULL) {
        BaseType_t result = xTaskCreate((TaskFunction_t) streaming_Task,
                "Stream task",
                1392, NULL, 6, &gStreamingTaskHandle);  // Profiled: 692 words peak. 2x margin. (was 4096)
        if (result != pdPASS) {
            LOG_E("FATAL: Failed to create streaming_Task\r\n");
            while(1);
        }
    }
    if (gStreamingInterruptHandle == NULL) {
        BaseType_t result = xTaskCreate((TaskFunction_t) _Streaming_Deferred_Interrupt_Task,
                "Stream Interrupt",
                512, NULL, 9, &gStreamingInterruptHandle);  // Profiled: 214 words peak + FPU. 2x margin. (was 4096)
        if (result != pdPASS) {
            LOG_E("FATAL: Failed to create _Streaming_Deferred_Interrupt_Task\r\n");
            while(1);
        }
    }
    
    TimerApi_Stop(gpStreamingConfig->TSTimerIndex);
    TimerApi_Initialize(gpStreamingConfig->TSTimerIndex);
    TimerApi_InterruptDisable(gpStreamingConfig->TSTimerIndex);
    TimerApi_CallbackRegister(gpStreamingConfig->TSTimerIndex, TSTimerCB, 0);
    TimerApi_PeriodSet(gpStreamingConfig->TSTimerIndex, gpRuntimeConfigStream->TSClockPeriod);
    TimerApi_InterruptEnable(gpStreamingConfig->TSTimerIndex);
    TimerApi_Start(gpStreamingConfig->TSTimerIndex);

}

/* #730: the timestamp-domain length of one streaming period, for a given
 * stream-timer period register value.
 *
 * Single source of truth for the #717 period math — Streaming_Start stores the
 * result in gStreamPeriodTicks (what the deferred task actually stamps with),
 * and the capability/SYSInfoPB emitters report it to clients. Splitting the
 * formula across those call sites is how a reported value silently stops
 * matching the emitted stamps.
 *
 * The two timers run different prescales (1:8 stream / 1:2 TS = ratio 4) and
 * the requested rate is quantized into ClockPeriod by ceiling division in the
 * STREAM domain (SCPIInterface.c ~3419), so deriving from the ACTUAL configured
 * period + the live frequency ratio is exact at every rate — unlike the
 * drift-prone floor(tsFreq/rate). Multiply in uint64 first (result <= tsFreq).
 *
 * Exactness holds while the stream:ts prescale ratio is integral. That ratio is
 * 4 at BOTH clock configurations (#487: 1:2 vs 1:8 is a prescaler ratio, so it
 * is immune to SYSCLK and the PBCLK divider alike), which is why this survived
 * the 200->252 MHz move untouched. A TS prescale COARSER than the stream
 * timer's would truncate here and reintroduce per-tick drift.
 *
 * Returns >= 1 always; never 0 (a zero period would make every stamp identical).
 */
uint32_t Streaming_TimestampTicksPerSample(uint32_t clockPeriod) {
    if (gpStreamingConfig == NULL) return 1u;
    uint32_t tsFreq = TimerApi_FrequencyGet(gpStreamingConfig->TSTimerIndex);
    uint32_t streamTimerFreq =
            TimerApi_FrequencyGet(gpStreamingConfig->TimerIndex);
    if (streamTimerFreq == 0u) return 1u;
    uint32_t periodCycles = clockPeriod + 1u;
    uint32_t ticks =
            (uint32_t)(((uint64_t)tsFreq * periodCycles) / streamTimerFreq);
    return (ticks == 0u) ? 1u : ticks;
}

/* #730: has a streaming rate been configured this boot?
 *
 * Gates the two per-config timebase values below, so a client can tell
 * "unconfigured" (0) from a real value.
 *
 * Reads a 32-bit flag, so no critical section: aligned 32-bit loads are atomic
 * on PIC32MZ. (An earlier revision tested StreamingRuntimeConfig.Frequency
 * instead, which IS uint64_t and would have needed one — but that test could
 * not tell a configured rate from the boot default, which is why the flag
 * exists. The stale "takes a critical section" comment outlived the change;
 * Qodo #733 caught it.)
 */
bool Streaming_IsRateConfigured(void) {
    return (gStreamRateConfigured != 0u);
}

/* Called from the SCPI paths that write ClockPeriod (stream START and the
 * per-channel enable). See gStreamRateConfigured for why a flag is needed
 * rather than testing the config fields. */
void Streaming_NoteRateConfigured(void) {
    gStreamRateConfigured = 1u;   // 32-bit store is atomic on PIC32MZ
}

/* Restore a previously captured flag value.
 *
 * For the benchmark and WiFi-finder paths, which poke ClockPeriod, stream at
 * it, then RESTORE the previous period. Without this they would leave the flag
 * set over a period they did not configure — on a fresh boot that means
 * reporting the meaningless default (524 ticks / 80,153 Hz) right after a
 * benchmark, which is the exact failure the flag exists to prevent. They
 * already save/restore Frequency and ClockPeriod; the flag belongs in that
 * same block (pre-merge audit on PR #733).
 */
void Streaming_RestoreRateConfigured(bool configured) {
    gStreamRateConfigured = configured ? 1u : 0u;
}

/* --- #847: the streaming config-change claim ------------------------------
 *
 * Rationale, the sequence it closes, and why the #845 critical-section idiom
 * could not be reused for these setters: see the block comment on
 * StreamingCfgClaim in streaming.h.
 *
 * uint32_t rather than bool so the READ side (Streaming_ConfigChangeInProgress,
 * called from START's arm-time critical section) is an atomic 32-bit load on
 * PIC32MZ -- the same reason gBenchmarkMode and gStreamRateConfigured above are
 * uint32_t. Every WRITE happens inside a critical section anyway.
 */
static volatile uint32_t gCfgChangeBusy = 0u;

/* #977: the session-start claim's flag, DEFINED HERE rather than beside its own
 * Begin/End below, because the two Begins now read BOTH flags and C needs the
 * declaration first. Its rationale block still lives with its functions; only
 * the definition and the retained-RAM note moved up.
 *
 * uint32_t for the same reason as gCfgChangeBusy: a 32-bit load/store is atomic
 * on PIC32MZ. Here that matters only for the release, which is a plain
 * unconditional store outside any section; the test-and-take is a read-modify-
 * write and is inside one, because `if (!busy) busy = 1` is exactly the
 * non-atomic sequence two transports must not interleave.
 *
 * NOT in Streaming_Init's #409 retained-RAM reset list, and that is checked
 * rather than assumed. The hazard #409 describes is a file-static landing in
 * its own `.bss.<name>` section placed by the best-fit allocator OUTSIDE
 * [_bss_begin,_bss_end], where crt0 never zeroes it. This one is small enough
 * to be GP-relative, so it lands in `.sbss.gSessionStartBusy` INSIDE that
 * window and is zeroed on every reset including MCLR and an IPE flash --
 * re-verified in the .map on this build at 0x800003a4, against _bss_begin
 * 0x80000090 / _bss_end 0x80002ec0. gCfgChangeBusy sits at 0x800003a8 with the
 * same property, which is why it is absent from that list too.
 *
 * Worth stating because the consequence of being wrong is asymmetric, and #977
 * WIDENED it: a flag that survived a reset set would refuse every streaming
 * command until a power cycle -- and since the interlock, either flag stuck
 * refuses BOTH families, not just its own. If a future change grows either past
 * the GP-relative threshold or moves it out of that window, it must join the
 * reset list.
 */
static volatile uint32_t gSessionStartBusy = 0u;

/* #1353: how many commands that are NOT allowed during a session are executing
 * right now, on either transport. Raised and lowered by the mid-stream command
 * gate (SCPI_DispatchEnter / SCPI_DispatchExit, SCPIInterface.c) through
 * Streaming_TryEnterGatedCommand / Streaming_ExitGatedCommand below, and read
 * by Streaming_BeginSessionStart, which refuses while it is non-zero.
 *
 * Why it exists: the gate refuses such a command while a session is live, but
 * a command that passed the gate while the device was idle keeps running after
 * a START on the other transport begins -- the gate is a check at entry, not a
 * hold. Counting those commands and refusing the START while any is in flight
 * closes that window from the other side. The test-and-raise in
 * Streaming_TryEnterGatedCommand and the test in Streaming_BeginSessionStart are
 * each one critical section, so a command and a START cannot both pass.
 *
 * A COUNT, not a flag: USB and TCP each run at most one command at a time, but
 * one of each can be in flight together.
 *
 * Same width, atomicity and retained-RAM argument as gSessionStartBusy above:
 * small enough to be GP-relative, so it lands in `.sbss` inside
 * [_bss_begin,_bss_end] and crt0 zeroes it on every reset. A count that
 * survived a reset non-zero would refuse every START until a power cycle, so
 * the .map placement is re-checked for this symbol too. */
static volatile uint32_t gGatedCommandsInFlight = 0u;

/* #1353 (audit r1): the task that holds the session-start claim. Written only
 * inside Streaming_BeginSessionStart's critical section, together with
 * gSessionStartBusy, through Streaming_RecordSessionStartOwnerLocked(); read
 * only by Streaming_BeginErrorEcho, and only while gSessionStartBusy is set --
 * so a stale value after Streaming_EndSessionStart is never consulted and
 * needs no clearing. It tells a START's OWN error (raised by the task that is
 * starting, which cannot arm while it is busy writing) from an error on the
 * OTHER transport, which could be overtaken by the arm. */
static TaskHandle_t volatile gSessionStartOwner = NULL;

/* Kept out of Streaming_BeginSessionStart's body on purpose: that body is the
 * claim, and tools/lint/scpi_claim_path.py discovers the claim flag from the
 * file-scope names it mentions. The owner is not a claim flag. Caller holds the
 * critical section. */
static inline void Streaming_RecordSessionStartOwnerLocked(void) {
    gSessionStartOwner = xTaskGetCurrentTaskHandle();
}

/* --- #977: the two claims INTERLOCK --------------------------------------
 *
 * Both Begins test BOTH flags, inside the one critical section they already
 * had, so a config change and a session start are mutually exclusive in both
 * directions. Before this they were not: each tested only its own flag, and
 * BOTH families reach SCPIInterface.c's PrepareStreamingBuffers, which
 * re-carves the single gPoolStorage (StreamingBufferPool_Partition) and then
 * installs the resulting pointers into seven subsystems. A SYST:MEM:AUTO on
 * one transport could therefore re-partition while SYST:STR:WIFI:FINd? or
 * SYST:STR:THRoughput was midway through installing the previous partition's
 * pointers -- the whole function was the window, and the config claim's
 * `IsEnabled || Running` test passes throughout it precisely because neither
 * flag is armed yet during preparation.
 *
 * TWO FLAGS, NOT ONE OWNER VARIABLE, and the choice is not cosmetic.
 * Streaming_ConfigChangeInProgress() must keep answering "a CONFIG change is
 * in flight" and nothing else: the three arm sites call it WHILE HOLDING the
 * session-start claim, so an owner variable tested as `owner != NONE` there
 * would make every START, THRoughput and FINd? refuse itself. Keeping the
 * flags separate makes that mistake unavailable rather than merely documented.
 * The cost -- two conditions that must be kept in step -- is what
 * tools/lint/scpi_claim_path.py now gates (property 5): it fails the tree if
 * either Begin stops reading the other flag inside its critical section.
 *
 * NOT a unification of the two claims into one, which was the other option on
 * #977. Streaming_BeginConfigChange cannot be the shared claim: it refuses on
 * `IsEnabled || Running`, and a START is expressly allowed to restart a live
 * session, so START would refuse itself on every restart -- and START's
 * arm-time critical section OBSERVES that same claim (#847), so taking it
 * would make START read its own claim and refuse itself unconditionally. Both
 * reasons predate this change and are written out on StreamingStartClaim in
 * streaming.h; the interlock leaves them true.
 *
 * WHAT THE REFUSAL COSTS. The newly-refused pairings are narrow. A config
 * setter is refused for the length of a session start it could not safely
 * overlap anyway -- and once that start ARMS, `IsEnabled || Running` refused it
 * already, so the new exposure is only the start's pre-arm and post-disarm
 * windows. A session start is refused for the length of a config change, whose
 * longest body is SYST:MEM:AUTO -> PrepareStreamingBuffers (bounded ~1.6 s of
 * vTaskDelay, and a straight fall-through on an idle device).
 *
 * THE ERROR CODE DOES NOT MOVE. Both new refusals answer -200, which is what
 * the pre-existing refusals on both paths already answered -- including the
 * arm-time `cfgChanging` refusal a START used to hit AFTER re-partitioning the
 * pool. The interlock moves that refusal to the front door, so a START now
 * declines before touching the pool rather than after. WHICH claim refused is
 * in SYSTem:LOG?, from the two LOG_E calls below.
 */

StreamingCfgClaim Streaming_BeginConfigChange(void) {
    /* Fetched OUTSIDE the section: it is a switch over a compile-time constant
     * returning the address of a member of one static struct, so it neither
     * blocks nor touches shared state and there is nothing to gain from
     * holding interrupts off across it.
     *
     * No NULL check, and the reason is narrower than the shorthand usually
     * given. BoardRunTimeConfig_Get is NOT total: its `NUM_OF_ELEMENTS` /
     * `default` arm returns NULL (BoardRuntimeConfig.c:62-64). It returns
     * non-NULL for every OTHER eBoardRunTimeParameter, and every call site
     * including this one passes a named constant, so the NULL arm is
     * unreachable here by construction. A check would be dead code, which is
     * why the project declines to add them (docs/MCU_REFERENCE.md) -- but "never returns
     * NULL" is not true of the function, and stating it that way is what
     * licenses an unsafe refactor later (Qodo, citing PR #752). */
    StreamingRuntimeConfig* pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    StreamingCfgClaim result;
    /* #977: which of the two BUSY reasons fired. Logged after the section, not
     * inside it -- a LOG_E formats and writes to the log buffer, and nothing
     * with interrupts disabled may do either. */
    bool startHeld = false;

    taskENTER_CRITICAL();
    if (pStreamCfg->IsEnabled || pStreamCfg->Running) {
        /* IsEnabled || Running, not &&: the two flags are set and cleared in
         * separate steps at start/stop, so an && test reads false for the whole
         * interval between them (#116 and every mirror of it says so). */
        result = STREAM_CFG_CLAIM_STREAMING;
    } else if (gCfgChangeBusy != 0u) {
        /* Two config changes from the two SCPI transports. Pre-existing and
         * not what #847 is about, but the claim makes it visible instead of
         * letting them interleave, and refusing costs the loser a retry. */
        result = STREAM_CFG_CLAIM_BUSY;
    } else if (gSessionStartBusy != 0u) {
        /* #977: the interlock. A session start holds the other claim, and both
         * families reach PrepareStreamingBuffers -- see the block comment above
         * the flags. Reported as BUSY rather than STREAMING because nothing is
         * armed yet; what the caller must do is the same as for the arm above,
         * which is retry. */
        result = STREAM_CFG_CLAIM_BUSY;
        startHeld = true;
    } else {
        gCfgChangeBusy = 1u;
        result = STREAM_CFG_CLAIM_OK;
    }
    taskEXIT_CRITICAL();

    if (startHeld) {
        /* No format arguments: the whole message is a static string, so this
         * costs no vsnprintf frame on the calling SCPI task's stack.
         *
         * 114 characters, against the 125 Logger.c leaves usable
         * (LOG_MESSAGE_SIZE - 3). Counted rather than eyeballed: the first
         * draft was 127 and lost "Retry." -- the remedy -- which is the #1000
         * class of defect this project keeps finding. The marker sits at the
         * FRONT so a future overrun truncates the explanation, never the
         * identifier a test or an operator greps for. */
        LOG_E("Streaming config change refused (#977): a session start holds "
              "the interlocked claim on the other transport. Retry.");
    }

    return result;
}

void Streaming_EndConfigChange(void) {
    /* A single unconditional 32-bit store, atomic on PIC32MZ -- no read-modify-
     * write, so no critical section is needed to make it safe. It is also the
     * ONLY writer of 0, and only the holder ever calls it. */
    gCfgChangeBusy = 0u;
}

/* Answers "is a CONFIG CHANGE in flight?" -- and, since #977, that is a
 * narrower question than "is the interlocked claim held?".
 *
 * DO NOT widen this to `gCfgChangeBusy || gSessionStartBusy`. Its three callers
 * are the arm-time critical sections of SCPI_StartStreaming, SYST:STR:THRoughput
 * and the WiFi rate finder (SCPIInterface.c), and every one of them calls it
 * WHILE HOLDING the session-start claim. A widened form would have each of them
 * read its own claim and refuse itself, unconditionally -- no START would ever
 * arm again. #850's block comment in streaming.h makes the same point about
 * START taking the config claim; this is the same trap reached from the other
 * side, and it is why #977 interlocked two flags instead of collapsing them
 * into one owner variable.
 *
 * Since the interlock, these three reads are also belt-and-braces: a config
 * change can no longer BEGIN while the session-start claim is held, so the flag
 * reads false at every arm. They are kept because they cost a 32-bit load and
 * they are the second line of defence if the interlock is ever weakened -- and
 * because streaming.h's #847 comment states, as an invariant, that all three
 * arm sites observe this claim. */
bool Streaming_ConfigChangeInProgress(void) {
    return (gCfgChangeBusy != 0u);
}

/* --- #850: the session-start claim ----------------------------------------
 *
 * Rationale, why it is a second flag rather than a reuse of the config-change
 * claim above, and why all three arm sites take it: see the block comment on
 * StreamingStartClaim in streaming.h.
 *
 * gSessionStartBusy itself is DEFINED further up, beside gCfgChangeBusy, with
 * its atomicity and retained-RAM notes -- #977 made both Begins read both
 * flags, and C wants the declaration first.
 */

StreamingStartClaim Streaming_BeginSessionStart(void) {
    StreamingStartClaim result;
    /* #977: see the twin in Streaming_BeginConfigChange -- the log call must
     * be outside the critical section. */
    bool cfgHeld = false;

    bool gatedInFlight = false;

    taskENTER_CRITICAL();
    if (gSessionStartBusy != 0u) {
        result = STREAM_START_CLAIM_BUSY;
    } else if (gGatedCommandsInFlight != 0u) {
        /* #1353: a command that is refused during a session passed the gate
         * while the device was idle and is still executing (on the other
         * transport -- a transport runs one command at a time). Starting now
         * would put that command inside the session the gate exists to keep
         * it out of. Same remedy as the other BUSY arms: retry. */
        result = STREAM_START_CLAIM_BUSY;
        gatedInFlight = true;
    } else if (gCfgChangeBusy != 0u) {
        /* #977: the interlock. A guarded config change holds the other claim,
         * and both families reach PrepareStreamingBuffers.
         *
         * This refusal is not new so much as MOVED: the three arm sites already
         * refused on Streaming_ConfigChangeInProgress() with -200, but only
         * after PrepareStreamingBuffers had re-carved the pool. Refusing at the
         * front door means the pool is not touched at all. */
        result = STREAM_START_CLAIM_BUSY;
        cfgHeld = true;
    } else {
        gSessionStartBusy = 1u;
        Streaming_RecordSessionStartOwnerLocked();
        result = STREAM_START_CLAIM_OK;
    }
    taskEXIT_CRITICAL();

    if (gatedInFlight) {
        LOG_E("Streaming session start refused (#1353): the other transport "
              "is running a gated command or writing an error. Retry.");
    }
    if (cfgHeld) {
        /* 114 characters; see the length note on the twin in
         * Streaming_BeginConfigChange. */
        LOG_E("Streaming session start refused (#977): a config change holds "
              "the interlocked claim on the other transport. Retry.");
    }

    return result;
}

void Streaming_EndSessionStart(void) {
    /* A single unconditional 32-bit store, atomic on PIC32MZ -- no read-modify-
     * write, so no critical section is needed. It is also the ONLY writer of 0,
     * and only the holder ever calls it. Mirrors Streaming_EndConfigChange. */
    gSessionStartBusy = 0u;
}

/* --- #1353: the mid-stream command gate's two halves --------------------- */

/* True while a session is live in any phase: armed or running (IsEnabled ||
 * Running -- the same pair Streaming_BeginConfigChange refuses on, which also
 * covers the stop window until Running clears), or starting (the session-start
 * claim is held, which covers START's pre-arm window and both benchmark
 * launchers). Caller holds the critical section. */
static bool Streaming_SessionLiveLocked(const StreamingRuntimeConfig* pStreamCfg) {
    return pStreamCfg->IsEnabled || (pStreamCfg->Running != 0u) ||
           (gSessionStartBusy != 0u);
}

bool Streaming_TryEnterGatedCommand(void) {
    const StreamingRuntimeConfig* pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    bool entered;

    taskENTER_CRITICAL();
    if (Streaming_SessionLiveLocked(pStreamCfg)) {
        entered = false;
    } else {
        gGatedCommandsInFlight++;
        entered = true;
    }
    taskEXIT_CRITICAL();
    return entered;
}

void Streaming_ExitGatedCommand(void) {
    /* A read-modify-write, so it needs the section the store-only releases of
     * the two claims do not. Guarded against underflow: an unmatched exit is a
     * bug in the caller, and a count wrapped to 0xFFFFFFFF would refuse every
     * START until reset, which is a far worse failure than the bug itself. */
    taskENTER_CRITICAL();
    if (gGatedCommandsInFlight != 0u) {
        gGatedCommandsInFlight--;
    }
    taskEXIT_CRITICAL();
}

void Streaming_NoteMidStreamRefusal(void) {
    taskENTER_CRITICAL();
    gMidStreamRefusals++;
    taskEXIT_CRITICAL();
}

uint32_t Streaming_GetMidStreamRefusals(void) {
    return gMidStreamRefusals;
}

/* #1353: may this transport write its in-band "**ERROR" line now?
 *
 * The line must never land inside a stream on the same transport. A check of
 * "is a session armed on me?" alone is not enough (audit r1): it reads false in
 * a START's pre-arm window, and the START -- on the other transport -- can then
 * arm before the line is written. So the decision and the write are serialized
 * against arming, all in one critical section here:
 *
 *  - another task holds the session-start claim: QUIET. Its session is about
 *    to arm, or is re-arming as a restart, and the interface it will use is
 *    not settled yet (SCPI_StartStreamingClaimed writes ActiveInterface before
 *    it arms), so no transport can be ruled out.
 *  - a session is armed or running on this transport: QUIET.
 *  - this task holds the claim (a START's own error): WRITE. The same task
 *    does the arming, so it cannot arm while it is writing.
 *  - otherwise (idle, or armed on the other transport): WRITE, counted in
 *    flight like a gated command, so Streaming_BeginSessionStart refuses BUSY
 *    until the caller calls Streaming_ExitGatedCommand() after its write. With
 *    no claim held, ActiveInterface cannot change: its setter is gated, and
 *    the only other writer runs inside the claim.
 *
 * #1403: the same decision gates FRAMING (an empty reply's line end, an
 * unechoed error's lead, an owed ';'), with ONE difference, `quietOnForeignClaim`
 * false: while ANOTHER task holds the claim and nothing is armed on this
 * transport, framing is WRITTEN, uncounted, as it always was before #1403. An
 * error line can stay quiet there because it stays queued and SYSTem:ERRor?
 * reads it; a dropped line end is a successful reply LOST, for as long as the
 * claim is held -- a SYSTem:STReam:THRoughput dwell on the other transport
 * holds it for its whole duration, and a START the holder then rejects arms
 * nothing at all (PR #1416 audit r2). The cost is the pre-#1403 one: in a
 * START's pre-arm window, framing can land at the head of a stream that START
 * then arms on this transport.
 *
 * Returns true when the caller may write; *pCounted then says whether it must
 * call Streaming_ExitGatedCommand() once the write is done. */
static bool Streaming_BeginTransportWrite(bool wifiTransport,
                                          bool quietOnForeignClaim,
                                          bool* pCounted) {
    const StreamingRuntimeConfig* pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    bool mayWrite;

    *pCounted = false;
    taskENTER_CRITICAL();
    const bool armed = pStreamCfg->IsEnabled || (pStreamCfg->Running != 0u);
    const StreamingInterface active = pStreamCfg->ActiveInterface;
    const bool onMe = wifiTransport
            ? (active == StreamingInterface_WiFi)
            : ((active == StreamingInterface_USB) ||
               (active == StreamingInterface_UsbAndSd));
    if (armed && onMe) {
        mayWrite = false;
    } else if ((gSessionStartBusy != 0u) && (gSessionStartOwner != self)) {
        mayWrite = !quietOnForeignClaim;
    } else if (gSessionStartBusy != 0u) {
        mayWrite = true;
    } else {
        gGatedCommandsInFlight++;
        *pCounted = true;
        mayWrite = true;
    }
    taskEXIT_CRITICAL();
    return mayWrite;
}

bool Streaming_BeginUsbErrorEcho(bool* pCounted) {
    return Streaming_BeginTransportWrite(false, true, pCounted);
}

bool Streaming_BeginWifiErrorEcho(bool* pCounted) {
    return Streaming_BeginTransportWrite(true, true, pCounted);
}

bool Streaming_BeginUsbFraming(bool* pCounted) {
    return Streaming_BeginTransportWrite(false, false, pCounted);
}

bool Streaming_BeginWifiFraming(bool* pCounted) {
    return Streaming_BeginTransportWrite(true, false, pCounted);
}

/* #730: the rate the hardware ACTUALLY runs, in millihertz.
 *
 * `StreamingRuntimeConfig.Frequency` stores what the client ASKED for; the
 * trigger period is an integer register, so the achievable rates are quantized
 * to streamTimerFreq / N. Request 4500 Hz at 252 MHz and the device runs
 * 10.5e6/2334 = 4498.714 Hz while reporting 4500 — ~286 ppm, and there was no
 * way to observe it before this. Millihertz keeps the value integral (no FPU
 * in an SCPI callback, and the deferred task is pure-integer by design).
 *
 * Returns 0 when no period is configured, so a client can distinguish
 * "unconfigured" from a real rate.
 */
uint32_t Streaming_ActualRateMilliHz(uint32_t clockPeriod) {
    if (gpStreamingConfig == NULL) return 0u;
    uint32_t streamTimerFreq =
            TimerApi_FrequencyGet(gpStreamingConfig->TimerIndex);
    uint32_t periodCycles = clockPeriod + 1u;
    if (streamTimerFreq == 0u || periodCycles == 0u) return 0u;
    /* uint64 intermediate: 10.5e6 * 1000 overflows uint32. Max result at the
     * 22 kHz cap is 22e6 millihertz, well inside uint32. */
    return (uint32_t)(((uint64_t)streamTimerFreq * 1000u) / periodCycles);
}

/* #1504 TEST-MODE BLOCK BEGIN.
 * tests/host splices everything from here to the END marker and compiles it
 * (run_1504_tests), so it must stay self-contained: gTestPattern,
 * gTestPatternForced, gBenchmarkMode, the BENCHMARK_* levels,
 * StreamingTestMode and taskENTER/EXIT_CRITICAL only.
 *
 * WHY THE FLAG. Pipeline mode (BENCHmark 2) skips the ADC, so it needs a
 * pattern, and when none is set it forces midscale. Before #1504 nothing
 * undid that: BENCHmark 0 wrote only the mode, so every later session
 * recorded synthetic midscale in place of the ADC readings, with nothing in
 * the stream, STATS or the SD file marking it. Now the mode REMEMBERS that it
 * forced the pattern, and any other level clears that pattern -- and only
 * that one. An explicit pattern (TEST:PATtern, any value, 0 included) is the
 * caller's: setting one drops the flag, so it survives the next level change.
 *
 * LIFETIME. The flag lives exactly as long as the mode that set it. STR:STOP
 * touches neither (benchmark mode is sticky across sessions by design, and so
 * is the pattern it needs); Streaming_Init clears both at boot. Paths that
 * change both for their own run (the throughput benchmark, the WiFi finder)
 * save and restore all three with Streaming_TestModeSave/Restore, so the flag
 * comes back with the values -- restoring through the two setters would turn
 * a forced pattern into an explicit one and bring the defect back.
 *
 * ATOMICITY. The pattern and its flag change together, so every writer takes
 * a critical section. SCPI_SetBenchmarkMode already holds one when it calls
 * in; FreeRTOS counts the nesting per task (vTaskEnterCritical,
 * FreeRTOS_tasks.c), so the inner pair is safe. The sampling loop reads
 * gTestPattern alone, a single aligned 32-bit read. */
void Streaming_SetTestPattern(uint32_t pattern) {
    taskENTER_CRITICAL();
    gTestPattern = pattern;
    gTestPatternForced = 0u;     // explicit: the caller owns it now (#1504)
    taskEXIT_CRITICAL();
}

uint32_t Streaming_GetTestPattern(void) {
    return gTestPattern;  // 32-bit read is atomic on PIC32MZ
}

void Streaming_SetBenchmarkMode(uint32_t mode) {
    taskENTER_CRITICAL();
    gBenchmarkMode = mode;
    if (mode == BENCHMARK_PIPELINE) {
        // Pipeline mode requires a test pattern (no real ADC data)
        if (gTestPattern == 0u) {
            gTestPattern = 2u;       // force midscale...
            gTestPatternForced = 1u; // ...and remember that this mode did
        }
    } else if (gTestPatternForced != 0u) {
        gTestPattern = 0u;           // undo ONLY the pattern pipeline forced
        gTestPatternForced = 0u;
    }
    taskEXIT_CRITICAL();
}

uint32_t Streaming_GetBenchmarkMode(void) {
    return gBenchmarkMode;
}

void Streaming_TestModeSave(StreamingTestMode* out) {
    taskENTER_CRITICAL();
    out->benchmarkMode = gBenchmarkMode;
    out->testPattern = gTestPattern;
    out->patternForced = (gTestPatternForced != 0u);
    taskEXIT_CRITICAL();
}

void Streaming_TestModeRestore(const StreamingTestMode* in) {
    /* Raw stores, not the setters: the setters apply the forced-pattern rule
     * as they go, and a restore must put back exactly what was saved. */
    taskENTER_CRITICAL();
    gBenchmarkMode = in->benchmarkMode;
    gTestPattern = in->testPattern;
    gTestPatternForced = in->patternForced ? 1u : 0u;
    taskEXIT_CRITICAL();
}
/* #1504 TEST-MODE BLOCK END */

// #331: used by the WINC idle-gate in tasks.c to pace the WINC driver's
// hot loop when we know WiFi isn't on the streaming data path. Both
// fields are plain bools / enums updated on the SCPI task — readers
// only see one-cycle-stale values in the worst case, which is fine
// because the worst cost of staleness here is "we poll WINC at the
// wrong cadence for one iteration of its loop."
//
bool Streaming_IsActiveOnNonWifiInterface(void) {
    // volatile-qualified view ensures the compiler re-reads each field
    // even with -O3 / LTO inlining the caller (the WINC task loop).
    // Without this, the read could be hoisted out of the loop entirely.
    const volatile StreamingRuntimeConfig* cfg =
        (const volatile StreamingRuntimeConfig*)gpRuntimeConfigStream;
    if (cfg == NULL) return false;
    if (!cfg->IsEnabled) return false;
    StreamingInterface iface = cfg->ActiveInterface;
    return (iface == StreamingInterface_USB ||
            iface == StreamingInterface_SD  ||
            iface == StreamingInterface_UsbAndSd);
}

// #29: complement of the above — true only when a streaming session is
// enabled and its active interface is WiFi.  Read by the WiFi power-save
// policy (app_WifiTask) to keep the WINC at full power while the WiFi data
// path is carrying a stream.  Same volatile-view / staleness reasoning as
// Streaming_IsActiveOnNonWifiInterface().
bool Streaming_IsActiveOnWifiInterface(void) {
    const volatile StreamingRuntimeConfig* cfg =
        (const volatile StreamingRuntimeConfig*)gpRuntimeConfigStream;
    if (cfg == NULL) return false;
    if (!cfg->IsEnabled) return false;
    return (cfg->ActiveInterface == StreamingInterface_WiFi);
}

