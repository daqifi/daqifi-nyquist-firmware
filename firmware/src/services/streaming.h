#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "../state/board/BoardConfig.h"
#include "../state/runtime/BoardRuntimeConfig.h"
#include "../state/data/BoardData.h"
#include "../state/data/AInSample.h"


#ifdef	__cplusplus
extern "C" {
#endif

//! Buffer size used for streaming purposes
#define STREAMING_BUFFER_SIZE               ENCODER_BUFFER_SIZE

// Streaming frequency limits (validated via benchmark testing, see issue #215)
//
// Three independent constraints limit the maximum streaming frequency:
//
// 1. ISR ceiling: hard limit on timer interrupt rate regardless of channel count.
//    Fixed per-invocation cost (context switch, task notify, pool alloc, queue push).
//    Benchmark: 1ch@11kHz PASS, 1ch@12kHz FAIL.
//
// 2. Type 1 aggregate: dedicated ADC modules convert simultaneously, but the
//    deferred task channel loop + encoder cost scales with Type 1 count.
//    Benchmark: 5ch@6kHz PASS (all Type 1), 5ch@6.2kHz FAIL.
//
// 3. Per-tick budget: every ISR tick iterates ALL enabled channels (sample copy,
//    test pattern, encode). More channels = more work per tick = lower max freq.
//    Benchmark: 16ch@3.5kHz PASS, 16ch@3.75kHz FAIL.
//
// Effective limit: min(ISR_MAX, TYPE1_AGG / type1Count, BUDGET / (OVERHEAD + total))
// WiFi SPI DMA staging buffer limits
#define WIFI_DMA_MAX  (32U * 1024U)  // 32KB max (benchmarked: fixes CSV 8ch/16ch drops)
#define WIFI_DMA_MIN  (2U * 1024U)   // 2KB min (enough for WINC1500 control plane)
/* #1727: the WINC SPI staging size in the WiFi-only text layout, whose ring
 * takes the rest of the coherent pool. Every bulk WINC transfer is chunked at
 * DATA_PKT_SZ (DATA_PKT_SZ_8K, nmspi.c spi_data_read/spi_data_write), so no
 * single SPI transfer is larger. */
#define WIFI_DMA_COHERENT_RING  (8U * 1024U)

// Benchmark mode levels (extensible — add new values for future modes)
#define BENCHMARK_OFF      0   // Normal: freq cap active, real ADC
#define BENCHMARK_NOCAP    1   // Bypass freq cap, real ADC timing
#define BENCHMARK_PIPELINE 2   // Bypass freq cap + skip ADC entirely. Sample
                               // values are generated directly without touching
                               // ADC hardware (uses current test pattern; with
                               // none set it forces midscale, which leaving
                               // this level clears again, #1504; an explicit
                               // pattern 0 gives values of 0). Timestamp
                               // comes from the streaming timer tick (same
                               // source as normal-mode AInSample timestamps),
                               // so output remains comparable across modes.

// Frequency cap constants — fitted to characterization data (2026-04-13).
// ISR batching (#277) reduced Type 1 overhead; refit with updated ceilings.
// ISR_MAX raised 13000->16000 (#524): the per-interface TRANSPORT caps
// (Streaming_TransportMaxFreq) now govern the real ceilings; ISR_MAX is the
// ADC/ISR safety ceiling and must sit above the highest single-channel transport
// cap (USB PB 1ch = 22000 as of the 2026-07-05 252 MHz refit) so it does not
// override it. NQ1 note: the ADC additive model binds T1-only cells below this
// anyway; NQ2/NQ3's legacy formula keeps its own 16000 start via
// STREAMING_ISR_MAX_HZ_LEGACY below.
// #832: the highest CONFigure:VOLTage:PRECision the pure-T1 CSV refit was measured
// at, and therefore the highest it may be applied at. NQ1's shipped default is
// 4; 0..3 drive an encoder that is cheaper or equal (0 is int_to_str, 1..3 emit
// fewer characters), so the precision-4 basis is never-over for them. 5..10
// emit MORE per value and have no basis, so they keep the #563 law.
#define STREAMING_CSV_REFIT_MAX_PRECISION 4
#define STREAMING_ISR_MAX_HZ        22000
// NQ2/NQ3 legacy-formula start value and additive-clamp ceiling for paths
// characterized only at 16 kHz (pre-252 MHz basis). Do not raise without a
// per-variant review.
#define STREAMING_ISR_MAX_HZ_LEGACY 16000
#define STREAMING_TYPE1_AGG_MAX_HZ  55000
#define STREAMING_TICK_BUDGET       110000
#define STREAMING_TICK_OVERHEAD     6

// Per-interface, per-format wire/storage transport caps live in
// Streaming_TransportMaxFreq below (#524), which superseded the earlier
// WiFi-only budget term (#520/#522) and generalized it to all interfaces.

// Type 2 (shared MODULE7 mux) channels are scanned sequentially via the analog
// multiplexer. The former fixed 1 kHz throttle (ChannelScanFreqDiv = freq/1000)
// and its up-front reject (#232) were REMOVED in #107: real-ADC characterization
// (18-pass overnight matrix, daqifi-python-test-suite benchmarks/107_*) showed the
// mux scan never overruns up to >=40 kHz at any channel count. ChannelScanFreqDiv
// is now always 1 (T2 scans every tick = real full-rate data), and T2 is bounded
// by the same per-interface/format transport cap as T1 (Streaming_TransportMaxFreq).

/**
 * Compute maximum safe streaming frequency for a given channel configuration.
 * Uses three-constraint model validated against empirical benchmark data.
 *
 * @param type1Count            Number of enabled Type 1 (dedicated ADC) channels
 * @param totalEnabledChannels  Total number of enabled public ADC channels
 * @return Maximum safe frequency in Hz
 */
static inline uint32_t Streaming_ComputeMaxFreq(uint32_t type1Count, uint32_t totalEnabledChannels) {
    uint32_t maxFreq = STREAMING_ISR_MAX_HZ_LEGACY;

    // Type 1 aggregate constraint
    if (type1Count > 0) {
        uint32_t type1Max = STREAMING_TYPE1_AGG_MAX_HZ / type1Count;
        if (type1Max < maxFreq) maxFreq = type1Max;
    }

    // Per-tick budget constraint (all enabled channels add per-tick cost)
    if (totalEnabledChannels > 0) {
        uint32_t tickMax = STREAMING_TICK_BUDGET / (STREAMING_TICK_OVERHEAD + totalEnabledChannels);
        if (tickMax < maxFreq) maxFreq = tickMax;
    }

    if (maxFreq == 0) maxFreq = 1;
    return maxFreq;
}

/**
 * #557: NQ1 freeze-aware additive ADC/scan cap (Hz).
 *
 * period_ns = base + arm*(scan armed) + cT1*nT1 + cT2*nT2_user + cMon*nMon
 *
 * Originally fitted to the 2026-06-22 freeze-aware ceiling sweep (#563),
 * replacing the drop-blind tick-budget / type1Agg / MC12b_ScanMaxFreq terms
 * FOR NQ1 only. #596 (2026-07-06, 252 MHz three-night grid) re-fitted the
 * PB path as a PIECEWISE model split by scan class — pure-T1 (no scan),
 * armed OBDiag-off, and OBDiag-on (the last keeps the #563 coefficients,
 * 600 s at-cap revalidated) — because a single additive law under-fit the
 * grid (tightness 0.74). CSV keeps the #563 single law EXCEPT for the pure-T1
 * (no-scan) class, which #832 re-fitted at 252 MHz and at CONFigure:VOLTage:PRECision 4
 * -- the NQ1 shipped default, and a materially more expensive encoder path than
 * the precision-0 integer fast path every earlier CSV basis was measured on.
 * JSON shares the CSV branch but is EXCLUDED from that refit (see below).
 *   - PB: margin 0.88 keeps each class a safe never-over envelope.
 *   - CSV is byte/transport-bound (noisier) -> margin 0.80 here, AND the
 *     per-format transport term is still min()'d downstream (binds CSV lower).
 * NQ2/NQ3 (AD7609 — no MODULE7 scan, different timing) keep the legacy formula.
 * Margins verified per-config by the #557 at-cap revalidation. nMon = monitoring
 * channels in the scan (8 when OBDiag on, else 0); arm = any scanned channel.
 */
/* #920: the 1xT1 JSON additive period, 800e6/93001 = 8602 Hz (see the branch
 * that uses it). Named because #1569's DIO-aware transport term is derived
 * from it, so the two cannot drift apart. */
#define STREAMING_JSON_1T1_PERIOD_NS    93001ULL
/* #1569 (operator decision A, 2026-12-18): with the digital port on, one JSON
 * channel over USB is capped at 70 % of that cap; see the basis at the term's
 * use in Streaming_TransportMaxFreq. */
#define STREAMING_JSON_DIO_1CH_FIT_PCT  70ULL

static inline uint32_t Streaming_AdcAdditiveCap_NQ1(uint32_t nT1, uint32_t nT2user,
                                                    uint32_t nMon, uint32_t isProtoBuf,
                                                    uint32_t isJson,
                                                    uint32_t voltagePrecision) {
    uint32_t armed = (nT2user > 0u || nMon > 0u) ? 1u : 0u;
    uint64_t period_ns, num;
    if (isProtoBuf) {
        /* #596 (2026-07-06, 252 MHz re-fit): three-night fine-grain grid
         * (600 s freeze-aware endurance, benchmarks/overnight_*additive_grid*)
         * showed a single additive law under-fits - the armed classes are
         * fitted separately (never-over the worst-night clean basis):
         *   armed=0 (pure T1, no scan):  43200 + 2300*nT1   (+21..26%)
         *   armed=1, OBDiag off:         58000 + 2160*nT1 + 10000*nT2 (+31..33%)
         *   OBDiag on (nMon>0):          UNCHANGED - every cell 600 s at-cap
         *                                validated 2026-07-06 (12/12 clean);
         *                                the grid's lower readings were
         *                                1000 Hz-sweep lower bounds.
         * cT1=2160 in the armed class is carried from the prior fit (grid
         * fits it to ~0; keeping it is strictly conservative for mixed
         * configs, which have no dedicated OBD=OFF basis cells). */
        if (nMon > 0u) {
            period_ns = 55300ULL + 20000ULL*armed + 2160ULL*nT1 + 13470ULL*nT2user + 2260ULL*nMon;
        } else if (armed != 0u) {
            period_ns = 58000ULL + 2160ULL*nT1 + 10000ULL*nT2user;
        } else {
            /* #714/#90 refit (2026-07-23): the #596 pure-T1 term (43200+2300*nT1)
             * over-caps USB PB at 252 MHz — at-cap silently drops. Freeze-aware
             * walk-down soaks (COM3 …E8A7, 100 s/step, atcap_20260723_013919.csv)
             * measured the true zero-loss ceilings: 1xT1 16900, 3xT1 15350,
             * 5xT1 14075 (vs the enforced 19340/17564/16087 — ~14% too high).
             * Re-fit ~7% under the measured ceilings (never-over): 1xT1 15799,
             * 3xT1 14263, 5xT1 12998. Binds USB PB pure-T1 only (SD is SdAdditive-
             * bound lower, WiFi/USB+SD transport-bound lower). */
            period_ns = 52700ULL + 3000ULL*nT1;
        }
        num = 880000000ULL;   /* 1e9 * 0.88 (PB safe envelope) */
    } else if (armed == 0u && isJson == 0u
               && voltagePrecision <= STREAMING_CSV_REFIT_MAX_PRECISION) {
        /* #832 (2026-08-23): pure-T1 CSV/CsvCompact, re-fitted at 252 MHz AND
         * at CONFigure:VOLTage:PRECision 4 -- the NQ1 SHIPPED DEFAULT.
         *
         * WHY PRECISION IS NAMED HERE. csv_encoder takes an integer fast path
         * (int_to_str) at precision 0 and formats a float per channel per
         * sample at 4. The first attempt at this refit was fitted to ceilings
         * measured on a bench board whose NVM held 0, and the device then
         * dropped 21,286 samples AT ITS OWN NEW CAP -- the #714/#715 failure
         * mode, reached through the instrument rather than through the fit.
         * An A/B at one rate measured precision 0 clean vs precision 4 losing
         * 10.8%, at byte rates within 1% of each other: encoder CPU, not
         * bandwidth. The basis below is measured with precision PINNED to 4
         * and recorded per row (test-suite #233), 600 s freeze-aware soaks
         * (ScanStaleDropped and T1ArdyMisses both count as loss), real ADC,
         * OBDiag off, USB, board 7E2898F46200E8A7.
         *
         * BASIS (600 s per step, board 7E2898F46200E8A7, fw 3.7.2 crc32
         * 62067B0C, atcap_20260823_0737/0809/0850 in the test suite):
         *   nT1=1  clean 16413   FAIL 17472 (T1ArdyMisses 845)
         *   nT1=3  clean 12285   FAIL 13230 (T1ArdyMisses 228)
         *   nT1=5  clean  9386   FAIL 10240 (T1ArdyMisses   5)
         * Every ceiling here is bounded by T1ArdyMisses -- the ARDY-gated
         * direct read missing a conversion (#541) -- NOT by a transport drop,
         * so this really is an ADC-side term and belongs in this model.
         *
         * ONLY nT1==1 MOVES: 10589 -> 15263 Hz (800e6/52412, i.e. 93.0% of the
         * measured 16413). n=3 and n=5 have real headroom (12285 against an
         * enforced 9450; 9386 against 8533) but n=2 and n=4 have no
         * measurement, and bracketing them by the nearest measured ceiling
         * ABOVE (ceilings fall monotonically with channel count) puts n=4's
         * never-over bound at 0.93*9386 = 8729 -- BELOW its current enforced
         * 8968. So any line covering n>=2 would have to REGRESS n=4 to stay
         * never-over, and raising it instead would be an unmeasured guess.
         * n=4 is not over-capped today (8968 <= 9386); there is simply no
         * basis to move it. A 2/4-channel grid is the follow-up that unlocks
         * the rest, the way #596's fine-grain grid did for PB.
         *
         * SINGLE-CHANNEL SPECIAL CASE, for the reason Streaming_TransportMaxFreq
         * gives for its own: "1-channel sits far above the multi-channel curve,
         * which a single A/(B+n) cannot hug". Forcing one straight line through
         * the 1-channel and multi-channel points spends nearly all of the
         * 1-channel headroom to reach the others.
         *
         * JSON IS EXCLUDED from THIS branch at every precision -- the
         * `isJson == 0u` guard above means JSON (isJson=1) never enters it.
         * JSON now has a precision-4 basis of its own, the #920 grid (USB,
         * precision 4, OBDiag off, real ADC, 600 s at-cap per step, board
         * 7E2837886201026A, crc32 EDF83A67, atcap_20260915_112212.csv), and
         * two JSON-only branches built on it sit between this one and the
         * final `else`:
         *   - pure-T1, nT1 <= 1                     -> 8602 Hz
         *   - armed, OBDiag off, any channel count  -> 7442..1416 Hz (T2-ramp
         *     refit, #920 2026-09-15: this branch originally covered 11..16ch
         *     only, at 2335..1440 Hz; the T2-ramp grid then found 3/5/8/11xT2
         *     over ceiling too, so it widened to every armed count)
         * Every other JSON config -- 2..5 pure-T1 channels, and every
         * OBDiag-on config -- still falls through to the final `else`,
         * unchanged. What changed at 1ch: before #920 the
         * shared `else` term, 800e6/(71000+4550) = 10589, was JSON's BINDING
         * one (below its #529/#831 transport single of 11000). The grid
         * measured 10589 dropping data at precision 4, so that config now
         * takes the 8602 branch. The shared `else` still yields 10589 for 1xT1
         * CSV above precision 4, which is the case the precision-set guard in
         * SCPIInterface.c cites. For JSON it no longer applies.
         *
         * STILL THE RULE for the JSON cells the #920 branches leave as
         * follow-ups: a JSON-specific change is a NEW isJson-gated branch
         * inserted before the final `else`, never an edit to the shared `else`
         * itself. That `else` also serves armed CSV and over-precision CSV, so
         * changing it would move their measured caps on the strength of a
         * JSON-only measurement. A guessed coefficient here has already
         * dropped data at its own advertised cap once (#714/#715). CsvCompact
         * IS included in THIS branch: it emits strictly fewer bytes per row
         * than CSV (#619), so a CSV-fitted cap is never-over for it. */
        /* PRECISION-GATED. The basis is precision 4, and precision changes how
         * much work csv_encoder does per value, so the raise may only be
         * applied where the encoder is no more expensive than it was when
         * measured:
         *   0      integer fast path (int_to_str) -- strictly cheaper.
         *   1..4   same float path, FEWER OR EQUAL characters emitted.
         *   5..10  MORE characters per value, and NOT measured.
         * So >4 falls through to the #563 law, which is unchanged and already
         * safe at every precision. Without this gate a user who set precision
         * 7 or 10 on an NQ1 would get a cap fitted for a cheaper encoder --
         * an over-cap of exactly the kind this ticket exists to prevent, just
         * reached through a setting instead of through a fit. */
        if (nT1 <= 1u) {
            /* 52412 ns -> 800e6/52412 = 15263 Hz. The MINIMAL never-over
             * period is 52411 (the fit recipe prints that); both floor to the
             * same 15263 Hz, so the extra nanosecond is free conservatism and
             * the two numbers do not disagree. */
            period_ns = 52412ULL;
        } else {
            /* nT1 >= 2 keeps the #563 single law, unchanged. The 3xT1 and 5xT1
             * ceilings measured at precision 4 leave no room to raise n=2 and
             * n=4 under the never-over + no-regress constraints, and n=2/n=4
             * have no measurement of their own -- bracketing them by the
             * nearest measured ceiling ABOVE (ceilings fall monotonically with
             * channel count) puts the bound below their CURRENT enforced cap.
             * Raising them would be a guess, and this ticket exists because
             * the last guess here dropped data at its own cap. */
            period_ns = 71000ULL + 4550ULL*nT1;
        }
        num = 800000000ULL;   /* 1e9 * 0.80 (CSV; transport min'd downstream) */
    } else if (armed == 0u && isJson != 0u && nT1 <= 1u) {
        /* #920 (2026-09-15): JSON, one pure-T1 channel (no MODULE7 scan).
         * Before #920 this config took the final `else`: 800e6/(71000+4550) =
         * 10589 Hz. That was the BINDING term (the USB/NQ1 JSON transport
         * single is 11000), and no precision-4 measurement backed it.
         *
         * BASIS (#920 grid: USB, JSON, precision PINNED to 4, OBDiag off, real
         * ADC, 600 s at-cap per step, freeze-aware -- T1ArdyMisses and
         * ScanStaleDropped count as loss -- walk-down -12.5% per failed step;
         * board 7E2837886201026A, fw crc32 EDF83A67, atcap_20260915_112212.csv):
         *   1xT1  FAIL  10589  QueueDroppedSamples 115171, T1ArdyMisses 2152,
         *                      10333 samples/s streamed
         *   1xT1  clean  9250  9243 samples/s, 0 drops
         * 9250 is ONE walk-down step from 10589 (the harness takes
         * floor(0.875 * rate) down to a multiple of 25). It is the highest
         * rate measured clean, not a located ceiling. The true ceiling lies
         * in [9250, 10589).
         *
         * ENCODER CPU, NOT BANDWIDTH -- the same finding #832 made for CSV. At
         * 10589 Hz this cell moves ~530 KB/s (#920). That is below the 563
         * KB/s #529 held clean at 1ch, and the cell still drops. At precision
         * >= 1, JSON_Encoder.c formats every value through "%.*f".
         *
         * 93001 ns -> 800e6/93001 = 8602 Hz = floor(0.93 * 9250 = 8602.5), the
         * #832 never-over rule. Periods 92991..93001 all floor to 8602.
         * 93001, the longest, is the conservative choice.
         *
         * NOT PRECISION-GATED, unlike the #832 branch, and on purpose. That
         * gate exists because #832 RAISES a cap. This branch LOWERS one
         * (10589 -> 8602, -18.8%), and the law it replaces was applied to JSON
         * at EVERY precision. So it is no looser than before at any precision:
         *   0      integer millivolts through "%d" (raw mode, CONF:ADC:USECal
         *          2, likewise emits integers). No "%.*f", so structurally
         *          cheaper than the basis. Not separately measured for JSON.
         *   1..4   the same "%.*f" path with fewer or equal digits.
         *   5..10  MORE digits per value, UNMEASURED. Safety there is NOT
         *          proven, only that this cap is below the one those
         *          precisions already had.
         *
         * NOT MOVED (stay on the final `else`, unchanged):
         *   2..4 pure-T1  UNMEASURED at precision 4. The transport term binds
         *                 them (8000/6400/5333, below the additive's
         *                 9987/9450/8968). Follow-up.
         *   5 pure-T1     clean at its transport-bound cap 4571 (same grid).
         * nT1 == 0 with armed == 0 is a zero-channel config. The caller never
         * passes it (Streaming_ComputeMaxFreqTermsForConfigIface gates on
         * total > 0), and `<= 1u` mirrors the #832 branch's shape. */
        period_ns = STREAMING_JSON_1T1_PERIOD_NS;
        num = 800000000ULL;   /* the 0.93 margin is in period_ns, not in num */
    } else if (isJson != 0u && armed != 0u && nMon == 0u) {
        /* #920 (2026-09-15): JSON, scan armed, OBDiag off -- ALL such configs,
         * with NO channel-count threshold. This replaces the earlier
         * (nT1+nT2user) >= 11 branch, whose 300075 + 42516*(n-10) law had seen
         * only the 11ch and 16ch points and left every armed config of 1..10
         * user channels on the shared additive law + the #529 transport curve.
         * The T2-ramp grid below measured those lower counts dropping data at
         * their own enforced caps, so they were over ceiling too.
         *
         * WHY T2 IS ITS OWN TERM: a T2 (MODULE7 scan) channel costs more CPU
         * per tick than a T1 channel. The shared #563 law prices them
         * 4550 vs 15190 ns and the #529 JSON transport curve 32000/(2+n) is
         * channel-type-BLIND -- both under-price T2 at precision 4. That is
         * why 3xT2..11xT2 are over ceiling on `main` today, not only under the
         * n>=11 branch being replaced here.
         *
         * BASIS (#920 T2-ramp grid: USB, JSON, CONFigure:VOLTage:PRECision 4,
         * OBDiag off, real ADC, 600 s at the enforced cap per step,
         * freeze-aware -- T1ArdyMisses and ScanStaleDropped count as loss --
         * walk-down -12.5% per failed step, max 4 steps; board
         * 7E2837886201026A, fw crc32 3AA36CA7 (the branch above, unmodified
         * below 11ch, merged with main 69e6a6ff); atcap_20260915_132400,
         * _141756, _142827, _144923, _151019.csv, with _112212.csv the earlier
         * grid. Issue #920 comment 5688902145 holds the full table):
         *   3xT2      FAIL  5802  222428 drops (6%)       clean 5075
         *   5xT2      FAIL  4571  432895 drops (15%)      clean 3975
         *   8xT2      FAIL  3200  260039 drops (13%)      clean 2800
         *   11xT2     FAIL  2335  103635 drops (7%)       clean 2025
         *   5T1+5T2   clean 2666  0 drops                 (never failed)
         *   5T1+11T2  FAIL  1777   37261 drops (3.5%)     clean 1550
         * The FAIL rate in each row is that config's ENFORCED cap before this
         * fix -- what the device actually let a user select -- and the rates
         * come from three different terms, which matters when reading them:
         * 5802 is the shared additive law (transport would have allowed 6400
         * there); 4571, 3200 and 1777 ARE the transport curve 32000/(2+n);
         * 2335 is the n>=11 branch this one replaces (transport there was
         * 2461, so the curve's own 11ch value was never directly tested).
         * Every "clean" figure is a walk-down step, i.e. the highest rate
         * measured clean, NOT a located ceiling -- each true ceiling lies in
         * [clean, FAIL). 5T1+11T2 was separately soak-validated clean at 1440
         * (test_920, patterns 0 and 3, 600 s, 0 drops). 5T1+5T2 never failed;
         * its 2666 bounds the fit from above and is not a failure constraint.
         *
         * THE LAW: period_ns = 73576 + 27921*nT1 + 31975*nT2user. Linear in
         * PERIOD, the form of this whole additive model (each channel adds a
         * fixed per-tick cost), with T1 and T2 priced separately because the
         * grid shows they are not interchangeable. Fitted to land at or under
         * 93% of each measured-clean figure -- the #832 never-over rule -- at
         * the two points that bind, and further under it elsewhere:
         *
         *   nT1 nT2  period_ns    Hz   was   clean  Hz/clean  32000/(2+n)
         *    0   1     107490*  7442  7442     --      --        11000
         *    0   3     169501   4719  5802    5075    93.0% <-    6400
         *    0   5     233451   3426  4571    3975    86.2%       4571
         *    0   8     329376   2428  3200    2800    86.7%       3200
         *    0  11     425301   1881  2335    2025    92.9% <-    2461
         *    5   5     373056   2144  2666    2666    80.4%       2666
         *    5  11     564906   1416  1440    1550    91.4%       1777
         *   (* the shared-else period won at 1xT2; see NEVER RAISES below.)
         * 0.93*5075 = 4719.75 and 0.93*2025 = 1883.25, so 4719 and 1881 are
         * on the safe side of both binding points by construction.
         *
         * BELOW TRANSPORT EVERYWHERE, not just at the rows above. This term's
         * period is compared against the transport curve's equivalent period,
         * 800e6/(32000/(2+n)) = 25000*(2+n):
         *   fit - transportEquiv = 23576 + 2921*nT1 + 6975*nT2user
         * which is positive for every nT1 and nT2user. So this branch's period
         * is always the longer one and its Hz always the lower: the #529 curve
         * is dormant across this branch's whole domain (swept nT1 0..5 x
         * nT2user 1..11, NQ1's full public channel set -- no exceptions).
         *
         * NEVER RAISES A CAP. The branch takes the LONGER of its own period
         * and the period the final `else` would have produced, which under
         * this guard (armed == 1, nMon == 0) reduces to
         * 92300 + 4550*nT1 + 15190*nT2user. That max() is load-bearing, not
         * decorative: at nT1=0, nT2user=1 the fit alone gives 105551 ns =
         * 7579 Hz against today's enforced 7442 -- a RAISE of +1.8% on a
         * config with NO precision-4 measurement behind it. The shared-else
         * period 107490 ns wins there and 1xT2 is left exactly as it was.
         * Solving fit - sharedElse = -18724 + 23371*nT1 + 16785*nT2user < 0
         * over the domain shows 1xT2 is the ONLY config where shared-else
         * wins (armed with nMon == 0 implies nT2user >= 1, so nT2user == 0
         * never reaches here).
         *
         * INTERPOLATED, NOT MEASURED: every (nT1, nT2user) not in the table --
         * e.g. 1T1+1T2 -> 5993 Hz, 2T1+1T2 -> 4956, 5T1+1T2 -> 3263. Two
         * coefficients fitted from six points; the law is a straight line in
         * each channel type and the true cost surface is not known to be
         * linear. What IS guaranteed for those cells is the direction: the
         * max() above means none of them can end up above what was enforced
         * before. Measuring the mixed low-count cells is the follow-up, the
         * way #596's fine-grain grid was for PB.
         *
         * COST AT A CLEAN POINT: 5T1+5T2 measured clean at 2666 and this law
         * gives it 2144, 80% of clean. That is the price of one two-term law
         * over six points and it is accepted deliberately -- no failure was
         * ever observed at 10ch, so 2144 is conservative there, not
         * corrective. Bending the law to hug 10ch would have to give up
         * margin at 3xT2 or 11xT2, which are the points that actually failed.
         *
         * NOT PRECISION-GATED, for the reason the two sibling branches above
         * give: this only LOWERS caps, and the laws it replaces were applied
         * to JSON at EVERY precision. 0 emits integers (no "%.*f"), 1..4 are
         * the same float path with fewer or equal digits, 5..10 emit MORE
         * digits and are UNMEASURED -- no worse than before, not proven safe.
         *
         * NOT MOVED / NOT COVERED:
         *   OBDiag on (nMon > 0)  UNMEASURED for JSON at precision 4. The
         *                         guard requires nMon == 0, so these stay on
         *                         the final `else` + transport, unchanged.
         *                         OBDiag ON is the shipped default
         *                         (CommonRuntimeDefaults.h), and there
         *                         5T1+11T2 still sits at transport 1777 --
         *                         the rate that FAILED with OBDiag off.
         *                         Follow-up.
         *   NQ2/NQ3               Untouched. Different ADC and timing; this
         *                         function is NQ1-only.
         *
         * STILL UNMEASURED beyond this branch's scope: OBDiag ON for JSON at
         * precision 4 (see above); precisions 5-10 (see NOT PRECISION-GATED);
         * NQ2/NQ3 (a different ADC/timing model entirely, out of scope of
         * this NQ1-only function). */
        uint64_t sharedElsePeriod_ns = 92300ULL + 4550ULL*nT1 + 15190ULL*nT2user;
        period_ns = 73576ULL + 27921ULL*nT1 + 31975ULL*nT2user;
        if (sharedElsePeriod_ns > period_ns) {
            /* Take the LONGER period == the LOWER Hz. Only bites at 1xT2. */
            period_ns = sharedElsePeriod_ns;
        }
        num = 800000000ULL;   /* the >=93% margin is in period_ns, not in num */
    } else {
        period_ns = 71000ULL + 21300ULL*armed + 4550ULL*nT1 + 15190ULL*nT2user + 2680ULL*nMon;
        num = 800000000ULL;   /* 1e9 * 0.80 (CSV; transport min'd downstream) */
    }
    uint32_t hz = (uint32_t)(num / period_ns);   /* period_ns always >= base, no div-by-0 */
    if (hz > STREAMING_ISR_MAX_HZ) hz = STREAMING_ISR_MAX_HZ;
    return (hz == 0u) ? 1u : hz;
}

/**
 * #574: NQ1 SD-PB sustainable-rate cap (Hz). The SD writer task (pri 5) loses
 * CPU to the ADC scan's per-conversion data-ready + EOS ISRs, so a scan-armed
 * config sustains a LOWER zero-loss SD rate than a pure-T1 (no-scan) config.
 * The interface-agnostic ADC additive cap and the byte-rate transport cap both
 * MISS this (neither models SD-writer starvation), so several scan-armed
 * configs were enforced ABOVE their true SD ceiling and silently dropped
 * (SdDroppedBytes > 0) — issue #574.
 *
 *   period_ns = base + arm*armed + cT1*nT1 + cT2*nT2user
 *   hz        = 1e9 / period_ns ;   armed = (nT2user>0 || nMon>0)
 *
 * Fitted by LP (never-over) to the 2026-06-30 MULTI-TRIAL SD ceilings. (The
 * single-pass campaign was unreliable — transient SD-GC stalls produced
 * spurious leaks; 3xT1's single-pass "dip" below its neighbours was the giveaway
 * and re-tested clean.) Constraints: cap <= measured ceiling for the 6 genuine
 * over-cap configs (1xT2, 3xT2, 1xT1+OBDiag, 5xT1+OBDiag, 5T1+3T2, 5T1+5T2),
 * AND cap >= the existing enforced cap for the pure-T1 / published configs so
 * their existing terms still bind (1ch=9000, 5ch=7500, 10ch, 16ch unchanged).
 * cMon fit to 0 — monitoring load is captured by `armed`. CSV is byte-bound
 * (the transport term binds it below this), so this is PB-only. Applied for the
 * SD interface and, since #1628, to any USB or USB+SD session that also writes
 * the SD log (Streaming_SdAdditiveApplies). That extension is never-over by
 * argument, not by measurement: the same writer task loses the same CPU, plus
 * a USB stream's. The caller applies it in the NQ1 additive branch and, since
 * #1653, to a digital-only NQ1 session at nT1 = 1 (Streaming_CapChannelCount):
 * with OBDiag on (the default) such a session still arms the scan, and the
 * port costs the writer about one Type-1 channel per set.
 */
static inline uint32_t Streaming_SdAdditiveCap_NQ1(uint32_t nT1, uint32_t nT2user,
                                                   uint32_t nMon, uint32_t isProtoBuf) {
    if (isProtoBuf == 0u) {
        return STREAMING_ISR_MAX_HZ;   /* CSV is byte-bound: the transport term binds it */
    }
    uint32_t armed = (nT2user > 0u || nMon > 0u) ? 1u : 0u;
    uint64_t period_ns;
    if (armed != 0u) {
        /* Armed (scan running) cells UNCHANGED from the #574 fit — every armed
         * SD-PB cell (1xT2, mixed, OBDiag) at-cap-validated clean 2026-07-23.
         * 157007 = the old 93539 base + 63468 armed offset. */
        period_ns = 157007ULL + 7959ULL*(uint64_t)nT1 + 4615ULL*(uint64_t)nT2user;
    } else {
        /* #714 refit (2026-07-23): the whole pure-T1 (no-scan, OBDiag=off) branch
         * was over-high. The old 93539+7959*nT1 curve capped 1xT1 at 9852, which
         * at-cap silently dropped 2.57M bytes/100 s (measured ceiling 8600); the
         * higher-nT1 cells of that curve (2xT1 9137, 3xT1 8517, 4xT1 7979) sit in
         * the SAME over-high regime — the SD-PB transport term (99000/(4+n):
         * 2ch 16500 ... 5ch 11000) is well ABOVE them, so this additive binds and
         * the old values were enforced with no measured backing. The pure-T1 SD
         * Hz ceiling is roughly FLAT (SD-writer per-tick cost dominates, not bytes):
         * re-fit ~5-8% under the flat ceiling — 1xT1 7900, 2xT1 7795, 3xT1 7694,
         * 4xT1 7592, 5xT1 7499. BOTH endpoints at-cap-validated zero-loss (1xT1
         * @7900, 5xT1 @7499, atcap_20260723_025553.csv); 2/3/4xT1 are bracketed on
         * this monotonic curve. A precise per-channel multi-T1 SD ceiling sweep
         * (to reclaim any headroom) is a #714 follow-up — never-over holds now. */
        period_ns = 124890ULL + 1692ULL*(uint64_t)nT1;
    }
    uint32_t hz = (uint32_t)(1000000000ULL / period_ns);  /* period_ns >= base, no div-by-0 */
    if (hz > STREAMING_ISR_MAX_HZ) hz = STREAMING_ISR_MAX_HZ;
    return (hz == 0u) ? 1u : hz;
}

/**
 * #1653: the channel count the TRANSPORT and SD-writer terms are taken at. A
 * digital-only session (no analog channel, digital port on) counts as ONE
 * channel: its set is about one analog set in bytes (PB about 17 B, CSV about
 * 15 B, JSON about 58 B against the 1-channel rows), so the interface's
 * measured 1-channel cell is its nearest measured basis. Before this the count
 * was 0, which the transport term reads as "no bound" (STREAMING_ISR_MAX_HZ),
 * and a digital-only SD protobuf session at 16000 Hz lost 26.5 MB in 120 s.
 * Not used for the ADC slot (a digital set does no ADC work; the legacy and
 * scan bounds stay) nor for the precision scaling (a digital set has no
 * voltage text).
 */
static inline uint32_t Streaming_CapChannelCount(uint32_t totalAnalog, uint32_t dioOn) {
    return (totalAnalog == 0u && dioOn != 0u) ? 1u : totalAnalog;
}

/**
 * Per-interface, per-format TRANSPORT wire-rate cap (Hz) — generalizes the
 * WiFi-only term (#520) to USB / SD / USB+SD (#524).  Fitted to the 3-run
 * real-ADC zero-loss characterization (matrix_524 run-1/2/3 + WiFi-v2,
 * conservative min across runs).  Form: single-channel special-cased + A/(B+n)
 * for n>=2 (the "F3" fit) — 1-channel (esp. CSV) sits far above the
 * multi-channel curve, which a single A/(B+n) cannot hug.  Every predicted cap
 * is <= the measured zero-loss ceiling at the tested channel counts (safe by
 * construction; tightness 86-100%).  This closes the prior format-blind hole
 * where high-channel CSV was capped well ABOVE its true ceiling (silent loss).
 * JSON is now SPLIT (#529). On USB/NQ1 it carries its OWN bench-measured
 * coefficients (single 11000, 32000/(2+n)) and skips the derate entirely —
 * `jsonFitted` marks that. Everywhere else — WiFi, SD, USB+SD, and every
 * interface on NQ2/NQ3 — JSON still uses the CSV coefficient family plus the
 * /2 placeholder, which remains uncharacterized there. NQ2/NQ3 are excluded
 * deliberately: their wider ADC codes cost more bytes/sample, so an NQ1-fitted
 * Hz cap would over-cap them.
 *
 * The #562 note still holds for the un-fitted paths: JSON does NOT inherit the
 * 252 MHz CSV transport raise (guarded by `isNQ1 && !json`), because raising it
 * on top of the /2 placeholder could over-cap JSON's uncharacterized byte cost.
 * On USB/NQ1 that guard is now moot — the measured branch is taken first.
 * Only meaningful for the ACTIVE interface; ComputeMaxFreqForConfig gates on it.
 *
 * @param interface      StreamingInterface (USB / WiFi / SD / UsbAndSd)
 * @param encoding       StreamingEncoding (PB vs CSV/JSON)
 * @param totalChannels  Channels to cap for: the enabled public ADC channels,
 *                       or 1 for a digital-only session (Streaming_CapChannelCount,
 *                       #1653)
 * @param isNQ1          1 for NQ1 (12-bit MC12b) — use the 2026-07-05 252 MHz PB
 *                       transport refit (#595). 0 for NQ2/NQ3 (24-bit AD7173 /
 *                       18-bit AD7609), which keep the pre-#595 (200 MHz)
 *                       conservative PB caps: the #595 raise was characterized on
 *                       NQ1 only, and NQ2/NQ3 emit wider PB varints per sample, so
 *                       the same Hz pushes more transport bytes — the NQ1-raised Hz
 *                       cap would over-cap them and risk silent transport overflow.
 * @param dioOn          1 when the digital port streams (DIO:PORt:ENAble 1).
 *                       Here it moves one value, 1-channel JSON on USB/NQ1 (#1569);
 *                       it also decides totalChannels for a digital-only session
 *                       (#1653). No other cap accounts for the port (#1577).
 * @return transport-limited max frequency in Hz
 */
/* #619: both CSV encodings share the CSV encoder, the CSV header and the CSV
 * cap coefficients — they differ only in whether a row carries one timestamp or
 * N identical ones. Call sites must test the FAMILY, not the single value, or
 * compact CSV silently falls through to whatever branch follows. */
static inline bool Streaming_EncodingIsCsv(StreamingEncoding e)
{
    return (e == Streaming_Csv) || (e == Streaming_CsvCompact);
}

static inline uint32_t Streaming_TransportMaxFreq(StreamingInterface interface,
                                                  StreamingEncoding encoding,
                                                  uint32_t totalChannels,
                                                  uint32_t isNQ1,
                                                  uint32_t dioOn) {
    if (totalChannels == 0) return STREAMING_ISR_MAX_HZ;
    /* Explicit encoding handling (Qodo): unknown encodings cap at 1 Hz so a
     * future/garbage value can never over-cap. */
    uint32_t pb = 0u, json = 0u;  /* init pb defensively (Qodo pass-7); every
                                   * non-default case still assigns it explicitly */
    /* #529: set when an interface supplies MEASURED JSON coefficients, so the
     * blanket x0.5 placeholder at the bottom is skipped for that interface
     * only. Interfaces still uncharacterised keep the derate. */
    uint32_t jsonFitted = 0u;
    switch (encoding) {
        case Streaming_ProtoBuffer: pb = 1u; break;
        case Streaming_Csv:         pb = 0u; break;
        /* #619: compact CSV emits strictly FEWER bytes per row than CSV, so the
         * CSV coefficients are a conservative (never-over) bound for it. Note
         * this case is required, not optional -- the `default` below caps an
         * unrecognised encoding at 1 Hz. */
        case Streaming_CsvCompact:  pb = 0u; break;
        case Streaming_Json:        pb = 0u; json = 1u; break;  /* CSV coefficients, derated below */
        default:                    return 1u;
    }
    uint32_t single, A, B;
    switch (interface) {
        case StreamingInterface_USB:
            /* PB refit 2026-07-05 @252 MHz (#487 harvest, two-night 600 s
             * worst-night basis, refit_252_transport.py in the test suite):
             * transport-bound cells measured 1ch=22000 / 5ch(T1)=20000 clean
             * both nights -> single 22000, A/(B+n)=120000/(1+n) through the
             * 5ch point (raise-only vs the old curve at every n; mid-n values
             * shelter under the ADC additive model and the ISR clamp). Note:
             * the additive models (fitted at 200 MHz) now bind most cells --
             * their 252 MHz re-fit is the follow-up that unlocks the rest. */
            /* #595 252 MHz USB-PB raise is NQ1-only; NQ2/NQ3 keep the pre-#595
             * (200 MHz) USB-PB curve — their wider ADC samples cost more
             * bytes/sample, so the NQ1-raised Hz cap would over-cap them. */
            if (pb) {
                if (isNQ1) { single = 22000u; A = 120000u; B =  1u; }
                else       { single = 15000u; A = 180000u; B = 10u; }
            }
            /* CSV transport refit 2026-07-21 @252 MHz (#562): NQ1 transport-bound
             * cells measured 1ch(T1)=20000 / 5ch(T1)=15000 600 s-endurance-clean,
             * board-validated on two units (…E8A7 + …0292 agree on the T1/CSV
             * ceilings). single 15000->20000, A/(B+n) 34000/(1+n)->90000/(1+n)
             * through the 5ch point (raise-only at every n). This retires the
             * stale 200 MHz CSV transport curve as a binder for multi-channel, so
             * the (conservative, 200 MHz-fitted) ADC additive term binds instead:
             * 5xT1 5666->8533, 10ch 3090->4188, 16ch 2000->2835 -- each well under
             * the measured NOCAP ceiling and at-cap-validated. NQ1 ONLY (NQ2/NQ3
             * wider ADC samples cost more bytes/sample -> the NQ1 Hz cap would
             * over-cap them). JSON is DECOUPLED (kept on the old CSV coeffs, then
             * /2 downstream): its 2-3x-CSV byte cost is uncharacterized, so the
             * ×0.5 placeholder must not inherit the raise. The CSV *additive*
             * refit (unlocks the additive-bound 1ch/T2 cells, e.g. 1xT1 10589 vs
             * measured 20000) needs a fine grid -> tracked #562/#529 follow-up. */
            else if (json && isNQ1) {
                /* #529 JSON transport fit, measured 2026-08-21 on NQ1/USB.
                 * NOCAP ceiling sweep, each ceiling then held 120 s with zero
                 * drops on every counter (1xT1 reproduced on two passes):
                 *   1ch (1xT1 OBD=OFF) 12000 Hz  563 KB/s
                 *   5ch (5xT1 OBD=OFF)  7000 Hz  951 KB/s
                 *  10ch (5T1+5T2)       3000 Hz  737 KB/s
                 *  16ch (5T1+11T2)      2000 Hz  755 KB/s
                 * single 11000 is 92% of the 1ch figure (11000/12000 = 91.7%),
                 * and 32000/(2+n) is 89% of it at n=10 (2666) and n=16 (1777)
                 * -- inside the 86-100% tightness band the other transport
                 * fits use. (An earlier revision said 89% at n=1 as well.)
                 *
                 * THAT SWEEP'S PRECISION WAS NEVER RECORDED, so the table is a
                 * set of ceilings at an UNKNOWN CONFigure:VOLTage:PRECision.
                 * The #920 grid pinned precision 4, the NQ1 shipped default
                 * (USB, OBDiag off, real ADC, 600 s at-cap, board
                 * 7E2837886201026A, crc32 EDF83A67, atcap_20260915_112212.csv):
                 *   1ch   clean 9250, FAIL 10589      (table: 12000 Hz, 563 KB/s)
                 *   5ch   clean at this curve's 4571   (5xT1 -- 5xT2 FAILS here,
                 *                                       see the T2-ramp grid below)
                 *  10ch   clean at this curve's 2666   (5T1+5T2)
                 *  16ch   clean 1550, FAIL 1777 = this curve's own n=16 value
                 *                                     (table: 2000 Hz, 755 KB/s)
                 * So at precision 4 the "measured-safe" reading does NOT hold
                 * for the single 11000, which is above the 10589 that already
                 * failed. The #920 T2-ramp grid (2026-09-15, same board, crc32
                 * 3AA36CA7, atcap_20260915_132400/_141756/_142827/_144923/
                 * _151019.csv; issue #920 comment 5688902145) then showed it
                 * does not hold for T2-HEAVY configs either. Which points that
                 * grid actually tested matters, so read them separately:
                 *   TESTED AT THIS CURVE'S OWN VALUE, AND FAILED:
                 *     n=5   5xT2      4571 = 32000/7   -> 432895 drops (15%)
                 *     n=8   8xT2      3200 = 32000/10  -> 260039 drops (13%)
                 *     n=16  5T1+11T2  1777 = 32000/18  ->  37261 drops (3.5%)
                 *   NOT TESTED AT THIS CURVE'S VALUE -- a LOWER rate was the
                 *   enforced cap and failed, so the curve's own figure is
                 *   INFERRED unsafe, not measured:
                 *     n=3   3xT2      curve 6400, but the shared additive law
                 *                     bound the config to 5802, and 5802
                 *                     failed (222428 drops, 6%). 6400 > 5802.
                 *     n=11  11xT2     curve 2461, but the (now-replaced) n>=11
                 *                     armed branch bound it to 2335, and 2335
                 *                     failed (103635 drops, 7%). 2461 > 2335.
                 * The curve's 10ch value 2666 held, at the 5T1+5T2 mix, in both
                 * grids -- but its 5ch value held only at 5xT1 and FAILED at
                 * 5xT2 at the SAME n. This curve is channel-type-BLIND, and a
                 * T2 (MODULE7 scan) channel costs more CPU per tick than a T1
                 * channel, so a hold at one mix is not evidence for another
                 * mix at the same n. Whether the table's 7000 and 3000 Hz
                 * ceilings hold at precision 4 is still unmeasured.
                 *
                 * n=5 lands at 65%, deliberately. No A/(B+n) can pass through
                 * both 7000@5 and 2000@16 with positive B (solving gives
                 * B=-0.6): 5xT1 arms no MODULE7 scan while the 10ch and 16ch
                 * configs do, so the measured curve is steeper than this form.
                 * Fitting UNDER the 5ch point is the safe side of that -- the
                 * 5ch headroom is real but unreachable through this curve,
                 * the same way CsvCompact's is.
                 *
                 * DORMANT ACROSS THE WHOLE ARMED/OBDIAG-OFF DOMAIN, not just
                 * where #920 first measured a failure. The enforced cap is
                 * min(additive, transport), and Streaming_AdcAdditiveCap_NQ1's
                 * JSON branches (#920) sit BELOW this term everywhere they
                 * cover:
                 *   n=1 pure-T1:   8602 < 11000 (the single)
                 *   armed, OBDiag off, ANY channel count (T2-ramp refit,
                 *     2026-09-15): that branch's period is
                 *     73576 + 27921*nT1 + 31975*nT2user, and this term's
                 *     equivalent period is 800e6/(32000/(2+n)) = 25000*(2+n).
                 *     The difference, 23576 + 2921*nT1 + 6975*nT2user, is
                 *     positive for every nT1/nT2user in NQ1's public channel
                 *     set, so the additive branch's period is always the
                 *     longer and its Hz always the lower. At the #920 T2-ramp
                 *     points: 4719 3426 2428 1881 2144 1416 against this
                 *     term's own 6400 4571 3200 2461 2666 1777.
                 * The single was dormant before #920 too: the additive's
                 * shared law gave 1xT1 800e6/(71000+4550) = 10589 < 11000, and
                 * the device reported exactly 10589 for that config before
                 * this fix (re-verified 2026-09-15 on crc32 EDF83A67, #920).
                 * #920 lowers it further, to 8602. n=11..16 were NEWLY dormant
                 * at #920's first (11..16ch-only) branch; the T2-ramp refit
                 * extends that down through every armed channel count,
                 * including the n=2..10 configs that used to reach this curve
                 * directly. Everywhere else -- unarmed 2..5 pure-T1 channels,
                 * and every OBDiag-on config -- JSON's cap is
                 * min(shared additive, this term) exactly as before.
                 *
                 * Do not read the dormant values above as measured-safe, and
                 * do not raise the single on the table's strength. The JSON
                 * additive branches bind there now, and lifting any of it
                 * needs a precision-4 measurement first.
                 *
                 * NQ2/NQ3 are NOT covered: their wider ADC codes cost more
                 * bytes/sample, so an NQ1-fitted Hz cap would over-cap them.
                 * They fall through to the CSV coefficients + the x0.5 below. */
                single = 11000u; A = 32000u; B = 2u;
                jsonFitted = 1u;
                /* #1569 (A): THE DIGITAL PORT ON, ONE CHANNEL. With the port
                 * on, JSON writes each digital sample as an object of its own
                 * beside each sample set's object, so a steady stream carries
                 * two objects per tick (measured at one channel: 96-98 B/tick
                 * for the earlier encoder's single port-on object -> 111-113
                 * B/tick for the two). The 1-channel cap (8602, the
                 * additive's #920 branch -- 11000 here is dormant) was fitted
                 * with the port OFF, so neither figure is a margin against
                 * it. Whether 8602 carries the port-on stream is NOT measured
                 * on this encoder: the fit below stops at 75 %.
                 *
                 * BASIS: fit of fw#1575's final head (3129ea44, crc32
                 * A824606C), USB, 1xT1, OBDiag off, precision 4, the port on.
                 * A step fits when 4 of 4 steady 10 s trials drop 0
                 * (QueueDroppedSamples) and the mean 0.5 s-pause loss is
                 * within main's mean + range at the same rate:
                 *   70 %  6021 Hz  drops 0 / 0 / 0 / 0, pause 1191 <= 1228  fits
                 *   75 %  6451 Hz  drops 0 / 0 / 0 / 0, pause 1411 <= 1474  fits
                 * 75 % was characterisation only, on a build with this define
                 * at 75; 80 % was not tried. 70 % was first chosen on an
                 * earlier version of the encoder, which put digital samples
                 * inside the set's object and failed at 75 % (drops 225 / 3 /
                 * 87 / 0). After the re-fit the operator kept 6021, so the
                 * cap sits at least one 5 % step below the measured ceiling.
                 * The value is derived from the same period the additive
                 * branch uses, NOT written as a literal:
                 *   93001 * 100 / 70 = 132858 ns -> 800e6/132858 = 6021 Hz
                 * (= floor(0.70 * 8602.5)). The trials were 10 s, not the
                 * 600 s soaks behind the other JSON caps.
                 *
                 * WHAT IT DOES NOT COVER. 16 channels fit at their current
                 * 1416 with the port on (same fit), so the A/(B+n) arm is
                 * untouched; 2..15 channels with the port on are unmeasured.
                 * A 1-channel config that is not pure-T1 (1xT2, or OBDiag on)
                 * takes this value too: it can only lower those caps, but it
                 * is not measured there. Other interfaces already cap 1-channel
                 * JSON below 6021 (WiFi 2337, SD 3750, USB+SD 3250), and
                 * NQ2/NQ3 never reach this arm (USB JSON 7500 there, port on
                 * or off). None of that is evidence those cells are DIO-safe.
                 * #1577 tracks the rest. */
                if (dioOn != 0u) {
                    single = (uint32_t)(800000000ULL /
                            ((STREAMING_JSON_1T1_PERIOD_NS * 100ULL)
                             / STREAMING_JSON_DIO_1CH_FIT_PCT));
                }
            }
            else {
                if (isNQ1 && !json) { single = 20000u; A = 90000u; B = 1u; }
                else                { single = 15000u; A = 34000u; B = 1u; }
            }
            break;
        case StreamingInterface_WiFi:
            /* Refit 2026-06-11 (take-5 walk-down soaks, T2-only,
             * atcap_20260611_045901.csv) — the first endurance basis with
             * the #537 fix in.  All earlier WiFi OBDiag=off soak bases
             * (2026-06-02 sweep, 2026-06-10 atcap) were measured with the
             * MODULE7 scan silently skipped (#537): frozen T2 data and no
             * EOS-task load, so the device sustained ~1.5x the honest
             * rate.  With the scan actually running, walk-down ceilings:
             *
             *   PB : 1ch 5175 · 3ch 4225 · 5ch 4000 · 8ch 3675 · 11ch 3400
             *        -> single 5175; A/(B+n) refit 210000->139000 (B=30):
             *        139000/(30+n) = 4212/3971/3658/3390 — under every
             *        measured cell within 1%.
             *   CSV: 1ch 4675 · 3ch 3050 · 5ch 2857 / 8ch 2000 / 11ch 1538
             *        AT CAP (zero-drop at the existing 20000/(2+n) curve).
             *        Keep the curve (validated at cap for n>=5 same-night);
             *        single 8000->4675; clamp low-n multi to the measured
             *        3-ch ceiling 3050 (the curve over-caps n=2..4, where
             *        higher Hz costs more per-tick overhead than the
             *        hyperbola predicts).
             *
             * Night-to-night link variation remains (the 06-10 basis held
             * its caps clean; tonight needed 0.66x) — static caps are
             * worst-observed-safe, runtime AIMD (#523) is the real fix. */
            /* PB single refit 2026-07-05 @252 MHz: 1ch cells 600 s-clean at
             * 8000-9000 both nights (worst-night basis); single 5175 -> 8000.
             * The multi-channel curve is UNCHANGED: its two-night basis had
             * soak-unproven (leaked-at-ceiling) points at 5/8/10 ch which the
             * never-over discipline penalizes below the current curve -- a
             * raise there needs a third night or the additive-model re-fit. */
            /* #595 raised only the PB single-channel term (5175->8000) at 252 MHz
             * on NQ1; NQ2/NQ3 keep 5175. The multi-channel curve was unchanged by
             * #595, so both variants share A/(B+n). */
            if (pb) { single = isNQ1 ? 8000u : 5175u; A = 139000u; B = 30u; }
            else    { single =  4675u; A =  20000u; B =  2u; }
            break;
        case StreamingInterface_SD:
            /* PB refit 2026-07-05 @252 MHz (see USB note): transport-bound
             * cells 1ch=13000 / 5ch(T1)=11000, 600 s-clean both nights ->
             * single 13000, A/(B+n)=99000/(4+n) (raise-only at every n).
             * The SD-additive model (#574, 200 MHz fit) now binds most SD
             * cells (e.g. 1xT1 at 9852, 5xT1 at 7500) -- its re-fit is the
             * follow-up. */
            /* #595 252 MHz SD-PB raise is NQ1-only; NQ2/NQ3 keep the pre-#595
             * (200 MHz) SD-PB curve. */
            if (pb) {
                if (isNQ1) { single = 13000u; A =  99000u; B =  4u; }
                else       { single =  9000u; A = 150000u; B = 15u; }
            }
            /* SD CSV A 42000->36000 (2026-07-09): the 8 h freeze-aware soak
             * dropped SD bytes at the 10ch cap (5T1+5T2 @ 1909 = 42000/22) in
             * 2/7 rounds -- byte-rate-limited (sdDrop, no wedge). sdDrop scales
             * with the high-channel byte-rate asymptote (~A*bytes/sample), so
             * lowering A pulls the many-channel ceiling under the SD write
             * limit (10ch 1909->1636, ~14% margin) while the clean low-channel
             * cells only gain headroom. Single-channel (7500) unaffected. */
            else    { single =  7500u; A =  36000u; B = 12u; }
            break;
        case StreamingInterface_UsbAndSd:
            if (pb) { single =  8000u; A =  66000u; B =  6u; }
            /* #719: the CSV single-channel cap of 8000 silently dropped SD data
             * at-cap (nightly soak: USB+SD CSV 1xT1 @8000 leaked 5/5 rounds;
             * walk-down COM3 …E8A7: @8000 LEAK sdDrop=595832, @7000 clean). A
             * 200 MHz-era coefficient — the #712 252 MHz CSV refit covered USB
             * only, not USB+SD. Lower single 8000->6500 (never-over, ~7% under
             * the proven-clean 7000).
             * NON-MONOTONIC BY PHYSICS (not a fit error): the multi-channel curve
             * (15000/(0+n): 2ch 7500, 3ch 5000) was walk-down-VALIDATED clean at
             * cap (2ch@7500, 3ch@5000, 0 drops/100s), yet 1ch leaks at a LOWER
             * rate (~7000) than 2ch sustains (>=7500). Cause: a 1ch CSV row is
             * tiny, so at 8 kHz the SD writer does many small (sub-sector)
             * writes -> per-write overhead binds 1ch below 2ch's wider-row rate.
             * So 1ch (6500) < 2ch (7500) is real; each cap is individually
             * never-over-validated. The usual F3 "single >= curve" shape does not
             * hold for this cell, so leave both at their measured-safe values
             * rather than force monotonicity (which would waste the validated
             * 2ch headroom). */
            else    { single =  6500u; A =  15000u; B =  0u; }
            break;
        default:
            return 1u;  /* unknown/corrupted interface -> fail-safe floor, never over-cap (Qodo) */
    }
    /* Widen the divide to 64-bit so a corrupted/huge channel count can never wrap
     * the denominator (Qodo pass-8 hardening). denom is always >= 2 in this branch
     * (totalChannels >= 2, B >= 0), so no div-by-zero guard is needed. */
    uint32_t hz = single;
    if (totalChannels != 1u) {
        uint64_t denom = (uint64_t)B + (uint64_t)totalChannels;
        hz = (uint32_t)((uint64_t)A / denom);
        /* WiFi CSV low-n clamp (2026-06-11 take-5): 20000/(2+n) is
         * validated AT CAP for n>=5 but over-caps n=2..4 — the measured
         * 3-ch soak ceiling is 3050 while the curve gives 4000.  Clamp
         * multi-channel WiFi CSV to that measured ceiling; transparent
         * for n>=5 where the curve is already below it. */
        if (interface == StreamingInterface_WiFi && !pb && hz > 3050u) {
            hz = 3050u;
        }
    }
    /* JSON emits ~2-3x CSV bytes/sample (object braces + per-sample field names),
     * so its true ceiling is below CSV's and it was not separately characterized.
     * Derate the CSV-based cap by half to stay conservative (never over-cap JSON)
     * until JSON is measured (#524 follow-up).  Intentionally applied AFTER the
     * WiFi low-n clamp above.  Rationale is BYTE-rate equivalence: the clamp
     * encodes the measured low-n WiFi byte ceiling (CSV 3ch zero-loss at
     * 3050 Hz).  JSON at the same Hz pushes 2-3x the bytes, so its Hz cap must
     * derive from the EFFECTIVE (clamped) CSV cap: clamp-then-halve gives
     * 3ch 1525 Hz ~= 3812 CSV-equivalent bytes/s — near the measured ceiling —
     * while halve-without-clamp gives 2000 Hz ~= 5000 CSV-equivalent, well
     * above it.  (An earlier comment argued this in Hz terms, which was
     * arithmetically wrong — Qodo #540 pass-2 catch.) */
    /* #529: only for interfaces with no measured JSON fit. USB/NQ1 now
     * supplies its own coefficients above and sets jsonFitted, so halving
     * there would re-apply a derate that the measurement already replaced. */
    if (json && !jsonFitted) hz /= 2u;
    return (hz == 0u) ? 1u : hz;
}

/**
 * Will this START write an SD log alongside its interface? (#1628)
 *
 * The one definition START (to open the log) and the cap (to bound the rate
 * the log has to keep up with) share; the auto-buffer partition still keeps its
 * own equivalent copy. They used to be separate: START
 * logged on any non-WiFi interface, while the cap added SD terms only for the
 * SD interface, so a USB stream with logging on was admitted at the USB cap
 * and the log lost about three quarters of its data. One predicate means the
 * cap cannot be computed for a different session than the one START sets up.
 *
 * WiFi never logs: SD and WiFi share one SPI bus (#1529 refuses that START).
 */
static inline bool Streaming_SdLoggingFor(StreamingInterface iface,
                                          bool sdEnabled, bool fileNamed) {
    return (iface != StreamingInterface_WiFi) && sdEnabled && fileNamed;
}

/**
 * Does the NQ1 SD writer-vs-scan term (#574) bound this session? (#1628)
 *
 * Whenever the session writes the SD log: the SD interface always does, and
 * USB or UsbAndSd do when Streaming_SdLoggingFor says so. The caller consults
 * this in the NQ1 additive branch (at least one analog channel) and, for a
 * digital-only session, at nT1 = 1 in the zero-analog branch (#1653). The term is a
 * ceiling on the SD writer task, which loses CPU to the scan's ISRs; the same
 * task does the same writes in all three, and a USB stream on top only adds
 * load, so a ceiling measured on SD alone is never over for the others. It
 * used to apply to the SD interface only, so a USB session that logged, with
 * either spelling, could be admitted above the rate its own log sustains.
 */
static inline bool Streaming_SdAdditiveApplies(StreamingInterface iface,
                                               bool sdLogging) {
    return (iface == StreamingInterface_SD) ||
           ((iface == StreamingInterface_USB ||
             iface == StreamingInterface_UsbAndSd) && sdLogging);
}

/**
 * The transport term for a session, including the SD log it writes (#1628).
 *
 * Without SD logging this is Streaming_TransportMaxFreq(iface, ...), unchanged.
 * A USB session that also logs to SD IS the UsbAndSd workload: the same
 * buffer partition, the same no-wait USB branch in the encoder, the same SD
 * writes. So it takes UsbAndSd's curve, the one transport curve measured on
 * this workload (#719, walk-down validated with the SD side counted), and the
 * two spellings of one session get one cap. That curve is at or below USB's
 * in every cell (pinned by tests/host/check_1628_sd_logging_cap.py).
 *
 * Not the SD interface's curve: its CSV and JSON fits were pulled down by
 * many-channel SD-only soaks (the CSV A 42000->36000 note above), so at low
 * channel counts they sit far under rates measured clean on this workload
 * (CSV 2 ch: 2571 Hz against 7500 Hz validated, #719). The SD writer's own
 * ceiling is applied separately, as the #574 term (Streaming_SdAdditiveApplies).
 */
static inline uint32_t Streaming_SessionTransportMaxFreq(StreamingInterface iface,
                                                         bool sdLogging,
                                                         StreamingEncoding encoding,
                                                         uint32_t totalChannels,
                                                         uint32_t isNQ1,
                                                         uint32_t dioOn) {
    if (iface == StreamingInterface_USB && sdLogging) {
        iface = StreamingInterface_UsbAndSd;
    }
    return Streaming_TransportMaxFreq(iface, encoding, totalChannels,
                                      isNQ1, dioOn);
}

/**
 * The individual terms the streaming cap is the min() of (#921).
 *
 * The enforced cap is a min() over several independently-derived bounds, but
 * only the composite was ever published, so a host could not tell WHICH term
 * was binding and therefore could not tell how far it might safely escalate.
 * These fields expose each term so that question is answerable from the device
 * instead of re-derived by hand from this header.
 *
 * ZERO MEANS "NOT APPLICABLE TO THIS CONFIGURATION", never "a cap of 0 Hz".
 * That is unambiguous rather than conventional: every producer of these values
 * is floored at 1 Hz on its own return path -- Streaming_AdcAdditiveCap_NQ1,
 * Streaming_SdAdditiveCap_NQ1, Streaming_TransportMaxFreq and
 * Streaming_ComputeMaxFreq all end in `(hz == 0u) ? 1u : hz` (or `maxFreq == 0
 * -> 1`), and MC12b_HardwareScanMaxFreq / MC12b_ScanMaxFreq do the same for
 * every nActive > 0. So a genuine term can never BE 0, and a consumer may take
 * min() over the non-zero fields without a separate applicability flag.
 *
 * INVARIANT: min(non-zero terms) == the composite this struct was filled
 * alongside. It holds by construction, not by agreement -- the composite is
 * folded from these very values inside one call, with ONE read of Encoding for
 * all of them (see Streaming_ComputeMaxFreqTermsForConfigIface). Filling this
 * struct from a SECOND computation would reintroduce exactly the desync hazard
 * that single read exists to prevent.
 */
typedef struct {
    /** ADC-class term. On NQ1 this is Streaming_AdcAdditiveCap_NQ1 (the
     *  freeze-aware additive model). On NQ2/NQ3, which have no MODULE7 scan and
     *  still use the legacy envelope, it carries Streaming_ComputeMaxFreq
     *  instead -- the same POSITION in the min(), a different law. Never 0. */
    uint32_t adcAdditiveHz;
    /** Per-interface, per-format transport term. Streaming_TransportMaxFreq
     *  for the interface, or, for a USB session that also logs to SD, the
     *  USB+SD curve (Streaming_SessionTransportMaxFreq, #1628). Always
     *  applicable, so never 0. */
    uint32_t transportHz;
    /** Scan-retrigger bound, 0 when no MODULE7 scan is armed. NQ1:
     *  MC12b_HardwareScanMaxFreq (the FRM-documented #539 limit). NQ2/NQ3:
     *  MC12b_ScanMaxFreq (legacy, additionally carrying the placeholder
     *  EOS/event terms). */
    uint32_t scanBoundHz;
    /** SD writer-vs-scan term (Streaming_SdAdditiveCap_NQ1, #574). Non-zero
     *  only on NQ1, only for a session with an analog channel or the
     *  digital port (#1653: digital-only is taken at nT1 = 1), and only
     *  when it writes the SD log: the SD interface, or USB / UsbAndSd with
     *  SD logging on (Streaming_SdAdditiveApplies, #1628). 0 everywhere
     *  else. */
    uint32_t sdAdditiveHz;
    /** Enabled public channel count THIS computation used.
     *
     *  Reported so a caller that must treat the zero-channel case specially can
     *  decide from the same count the terms were computed with, instead of
     *  taking its own. Those are not interchangeable: channel enables are
     *  runtime state written by SCPI on either transport (USB task at priority
     *  7, WiFi task at 2), so a caller's separate count can disagree with this
     *  one, and the zero-channel branch of the cap is DELIBERATELY non-zero
     *  (Streaming_ComputeMaxFreq mirrors ISR_MAX for 0 so disabling the last
     *  channel does not cap a running session to 0). A caller that counted
     *  "1 channel", raced a disable, and then published this computation's
     *  numbers would report a healthy rate for a device with no inputs.
     *
     *  Not emitted in the capability JSON — it describes the computation, not
     *  the device's advertised capability. */
    uint16_t totalChannels;
    /** The DIO-port enable THIS computation read (1 = on). Since #1653 it is a
     *  cap input whenever totalChannels is 0 (a digital-only session takes the
     *  one-channel cap), so a gate deciding whether to publish these terms
     *  must use this value, not read the flag again: the other SCPI transport
     *  can flip the port in between, and the terms would then describe a
     *  configuration the gate did not see (#1653 review). Not emitted. */
    uint8_t dioOn;
} StreamingCapTerms;

/**
 * Max safe streaming frequency for the CURRENTLY configured interface + format
 * + enabled channels.  Reads ActiveInterface / Encoding from the streaming
 * runtime config and the enabled-channel counts, then returns
 * min(Streaming_ComputeMaxFreq(...), WiFi term when ActiveInterface==WiFi).
 * This is the single "what rate can this config stream?" entry point for the
 * START cap, the channel-enable recompute, and the WiFi finder.
 *
 * @return Max safe frequency in Hz (STREAMING_ISR_MAX_HZ when no channels are
 *         enabled, matching Streaming_ComputeMaxFreq(0,0))
 */
uint32_t Streaming_ComputeMaxFreqForConfig(void);

/**
 * Same as Streaming_ComputeMaxFreqForConfig() but also reports the individual
 * terms the returned cap is the min() of (#921).
 *
 * @param[out] outTerms  May be NULL, in which case this is exactly
 *                       Streaming_ComputeMaxFreqForConfig().
 * @return The composite cap -- identical to Streaming_ComputeMaxFreqForConfig()
 *         for the same configuration.
 */
uint32_t Streaming_ComputeMaxFreqTermsForConfig(StreamingCapTerms* outTerms);

/**
 * Same as Streaming_ComputeMaxFreqForConfig() but for an explicitly-supplied
 * interface instead of the live ActiveInterface — lets the capabilities query
 * advertise the cap for a client's detected interface without mutating the
 * shared runtime config (#524). Encoding + channel counts still come from config.
 */
uint32_t Streaming_ComputeMaxFreqForConfigIface(StreamingInterface iface);

/**
 * Same as Streaming_ComputeMaxFreqForConfigIface() but also reports the
 * individual terms the returned cap is the min() of (#921).
 *
 * This is the REAL implementation; the three plain-cap entry points above are
 * thin wrappers that pass NULL. Keeping one body is the point: the terms and
 * the composite then come from one traversal and one read of Encoding, so a
 * published term cannot describe a different computation than the cap the
 * device actually enforces.
 *
 * @param[in]  iface     Interface to compute for (not written back to config).
 * @param[out] outTerms  May be NULL. When non-NULL it is fully written on every
 *                       return path -- fields that do not apply are set to 0.
 * @return The composite cap in Hz.
 */
uint32_t Streaming_ComputeMaxFreqTermsForConfigIface(StreamingInterface iface,
                                                     StreamingCapTerms* outTerms);

/**
 * Count enabled public ADC channels from current board + runtime config.
 * Used by SCPI_StartStreaming, the ADC channel-enable path, and the
 * capability rollup so they all agree on what counts toward the cap.
 *
 * @param[out] out_type1Count     Enabled MC12bADC ChannelType=1 (Type 1) channels
 * @param[out] out_totalPublic    Total enabled IsPublic channels (both ADC types)
 * @param[out] out_hasAD7609      true if any enabled IsPublic channel is AD7609
 *
 * Any out_* pointer may be NULL.
 */
void Streaming_CountActiveChannels(uint16_t* out_type1Count,
                                   uint16_t* out_totalPublic,
                                   bool* out_hasAD7609);

/* --- #847: the streaming config-change claim ------------------------------
 *
 * Every cap-input setter is guarded by `IsEnabled || Running`, and #844 closed
 * that window from START's side (the arm re-validates the cap it was admitted
 * under). The SAME window exists inverted, on the SETTER's side, and no cap
 * re-validation can see it:
 *
 *   1. a setter on transport A reads the flags -- idle -- and proceeds;
 *   2. a SYST:STR:START on transport B preempts it (USB SCPI is priority 7,
 *      WiFi SCPI priority 2, so either can preempt the other), computes the
 *      cap, re-validates it and ARMS the session;
 *   3. the setter resumes and performs its store -- onto a RUNNING stream,
 *      which is exactly the state its guard exists to refuse.
 *
 * #844's re-validation happens at step 2, BEFORE the store, so it cannot see
 * it: the session is left running with a cap input the cap was never computed
 * for. The trigger window is a few instructions; the consequence window is
 * not -- step 2 contains START's SD readiness poll, which runs for seconds.
 *
 * PR #845 fixed the two setters it touched (SYST:STR:BENCH, SYST:STR:INT) by
 * testing and storing in ONE critical section. That idiom does not generalise
 * to the rest of the family, because their "store" is not a store:
 *
 *   - CONF:ADC:SAMC -> MC12b_SetAcquisitionSamc() spins up to 2,000,000 poll
 *     iterations waiting on ADCCON2bits.BGVRRDY (MC12bADC.c);
 *   - CONF:ADC:THREshold -> AdcThreshold_Configure() takes a FreeRTOS mutex
 *     with portMAX_DELAY (AdcThreshold.c) -- blocking with interrupts off;
 *   - CONF:ADC:CHANnel -> LOG_I plus ADC_WriteChannelStateAll() SFR writes;
 *   - CONF:ADC:USECal -> an NVM save.
 *
 * None of those may run with interrupts disabled, so for them the guard and
 * the store cannot share a critical section. This claim is the same exclusion
 * expressed as a flag instead: the setter takes it (atomically with the idle
 * test), does its work at task priority, and releases it. SCPI_StartStreaming
 * OBSERVES it in the arm-time critical section #844 added and refuses to arm
 * while it is held -- so a config change and an arm are mutually exclusive in
 * both directions, and a setter's store can no longer land on a live session.
 *
 * SCOPE. This is not a lock over the runtime config in general. It excludes a
 * guarded setter against an ARM -- and, since #977, against the whole BODY of a
 * session start rather than only its arm, because the two share
 * PrepareStreamingBuffers. Two STARTs racing each other is still the SEPARATE
 * session-start claim below (#850), and serialising SCPI execution across
 * transports outright is #694. It is also advisory-only -- nothing blocks
 * on it. The loser is refused with an error, which is the behaviour these
 * guards already had.
 *
 * ALL THREE sites that publish IsEnabled observe it: SCPI_StartStreaming's arm,
 * SYST:STR:THRoughput, and the WiFi rate finder's per-step arm (the latter two
 * in SCPIInterface.c). Each reads the claim and publishes IsEnabled in ONE
 * critical section -- a read that merely PRECEDES the publish is not enough,
 * because a setter can take the claim in between and store onto the session
 * that arm is about to publish. So "no session can arm while the claim is
 * held" is unconditional; if a fourth arm site is ever added it must join
 * them, and grepping for Streaming_ConfigChangeInProgress finds the pattern.
 *
 * #977: INTERLOCKED WITH THE SESSION-START CLAIM BELOW. Each Begin tests the
 * other's flag too, inside the critical section it already had, so a config
 * change and a session start exclude each other in both directions. They did
 * not before, and both families reach PrepareStreamingBuffers, which re-carves
 * the one streaming pool. See the #977 block above the two flags in
 * streaming.c for why it is an interlock rather than one shared claim or one
 * owner variable, and for what the refusal costs.
 */
typedef enum {
    STREAM_CFG_CLAIM_OK = 0,      /* claim taken -- caller MUST release it */
    STREAM_CFG_CLAIM_STREAMING,   /* a session is armed or running */
    /* Another config change OR (#977) a session start holds the interlocked
     * claim. One value for both because the caller's remedy is the same --
     * retry -- and because the SCPI refusal helper collapses "not OK" into two
     * messages (SCPI_RejectCfgClaim, SCPIInterface.h). Which holder it was is
     * logged by Streaming_BeginConfigChange itself, readable via SYSTem:LOG?. */
    STREAM_CFG_CLAIM_BUSY
} StreamingCfgClaim;

/**
 * Take the config-change claim if the stream is fully idle and neither another
 * config change nor a session start (#977) holds the interlocked claim. Tests
 * IsEnabled/Running and both flags and takes the claim inside ONE critical
 * section, so the pair cannot be split by a preempting START.
 *
 * @return STREAM_CFG_CLAIM_OK when taken -- and ONLY then must the caller call
 *         Streaming_EndConfigChange() on every path out.
 */
StreamingCfgClaim Streaming_BeginConfigChange(void);

/** Release a claim taken by Streaming_BeginConfigChange(). */
void Streaming_EndConfigChange(void);

/**
 * True while a guarded config CHANGE is in flight -- not while a session start
 * is. Read by the three arm sites to refuse a session whose configuration is
 * mid-change. 32-bit read, atomic on PIC32MZ.
 *
 * #977: deliberately NOT widened to "the interlocked claim is held". All three
 * callers read it while HOLDING the session-start claim, so a widened form
 * would make each of them refuse itself. See the warning on the definition in
 * streaming.c.
 */
bool Streaming_ConfigChangeInProgress(void);

/* --- #850: the session-start claim ----------------------------------------
 *
 * A SECOND claim, deliberately not the config-change one above. It excludes
 * session STARTS against each other; that claim excludes guarded config
 * SETTERS against an arm. START holds this one while OBSERVING that one.
 *
 * #977 INTERLOCKED THEM. The two were originally described as orthogonal, and
 * for the states they guard they still are -- but the two FAMILIES share one
 * resource, PrepareStreamingBuffers, which re-carves the single streaming pool
 * and installs the new pointers into seven subsystems. Neither Begin looked at
 * the other's flag, so a SYST:MEM:AUTO could re-partition while a START, a
 * SYST:STR:THRoughput or a SYST:STR:WIFI:FINd? was midway through that
 * function. Each Begin now also refuses while the other flag is set. The
 * paragraphs below are unchanged by that except where they say so; in
 * particular the two reasons START cannot take the config claim are still the
 * reasons the claims were not merged instead.
 *
 * WHY START CANNOT SIMPLY TAKE Streaming_BeginConfigChange(). Two independent
 * reasons, either one fatal:
 *
 *   1. That claim refuses when `IsEnabled || Running`. A START is EXPRESSLY
 *      allowed to run while a session is live -- stopping the previous session
 *      and starting a new one is what it does -- so it would refuse itself on
 *      every restart.
 *   2. START's arm-time critical section OBSERVES the config claim and refuses
 *      while it is held (#847). Taking that claim would make START read its
 *      own claim at the arm and refuse itself unconditionally.
 *
 * WHAT IT CLOSES. SCPI runs on two transports at different priorities (USB
 * SCPI at 7, the WifiTask at 2), so a USB START can preempt a WiFi START at
 * any instruction boundary -- including inside the multi-second waits in the
 * SD readiness poll and in PrepareStreamingBuffers. Two STARTs in flight then:
 *
 *   - re-partition the SAME streaming buffer pool, one of them potentially
 *     mid-swap (PrepareStreamingBuffers -> StreamingBufferPool_Partition ->
 *     AInSampleList_InitializeExternal swaps the sample-pool pointers);
 *   - arm and tear down the SAME SD manager;
 *   - each publish IsEnabled from its own critical section, so whichever lands
 *     last wins with the other's setup.
 *
 * The symptom #850 was filed for -- the second START reading the first's
 * interface publish as an explicit user selection, returning OK, and handing
 * its caller a session on the wrong transport -- is the bookkeeping face of
 * that, which is why fixing the bookkeeping alone would not have been the fix.
 *
 * ALL THREE ARM SITES TAKE IT, not just START. SYST:STR:THRoughput and the
 * WiFi rate finder also partition the pool and publish IsEnabled, and both
 * guard their front door on `Running` ALONE -- which reads false for the whole
 * pre-arm window of a START, and again between START's IsEnabled publish and
 * Streaming_UpdateState flipping Running. Guarding START against itself while
 * leaving those two would close one pairing out of four. Holding the claim
 * across the whole of START's body (Streaming_UpdateState included) is also
 * what lets those two front-door tests stay as they are: neither command can
 * reach its `Running` test while a START is in that gap, because it must take
 * this claim first and will be refused.
 *
 * Stated narrowly on purpose, and #977 narrowed the statement further rather
 * than widening the claim. Before it: a cap-input or SYST:MEM:* setter could
 * still observe the IsEnabled-set-but-Running-clear window, because
 * Streaming_BeginConfigChange reads `IsEnabled || Running` (streaming.c) and
 * never takes this claim -- which was correct and wanted, the `||` form being
 * precisely what makes it refuse there (#116, #857). Since #977 that setter no
 * longer REACHES the window: its Begin reads this claim's flag first and
 * refuses. The `||` form stays, and is still what refuses a setter arriving
 * after the claim has been released and before Running is cleared at stop.
 *
 * What this claim itself closes is unchanged: the gap for the two commands
 * whose front-door test is `Running` ALONE, and nothing else. The interlock is
 * a separate property of the same flag, and it is gated separately (property 5
 * in tools/lint/scpi_claim_path.py).
 *
 * A FLAG, NOT A CRITICAL SECTION, and not a FreeRTOS mutex. Not a critical
 * section because the bodies call vTaskDelay -- PrepareStreamingBuffers and
 * SCPI_QuiesceAndResetCoherentPool both yield -- and a single vTaskDelay with
 * interrupts disabled is fatal at any duration. Not a mutex because the
 * required semantics are refuse-don't-block (a blocking take would park a
 * priority-7 USB SCPI callback behind a priority-2 WifiTask for the length of
 * a multi-second start), and because this mirrors the audited gCfgChangeBusy
 * idiom one screen up rather than introducing a second mechanism for one job.
 *
 * ADVISORY. Nothing blocks on it; the loser is refused with -200 and retries.
 * That is a BEHAVIOUR CHANGE -- a concurrent START previously returned OK and
 * raced -- which is why it ships with its own companion test. #977 adds one
 * more loser (a config change in flight) at the same -200, and the same for a
 * config setter refused by a start in flight; neither error code moves.
 */
typedef enum {
    STREAM_START_CLAIM_OK = 0,   /* claim taken -- caller MUST release it */
    /* Another session start OR (#977) a guarded config change holds the
     * interlocked claim. One value for both, for the same reason as
     * STREAM_CFG_CLAIM_BUSY: the remedy is to retry either way, and
     * Streaming_BeginSessionStart logs which holder it was. */
    STREAM_START_CLAIM_BUSY
} StreamingStartClaim;

/**
 * Take the session-start claim. Tests both interlocked flags and takes inside
 * ONE critical section, so two STARTs on the two SCPI transports cannot both
 * pass the test, and neither can pass it against a config change (#977).
 *
 * Deliberately does NOT test IsEnabled/Running: a START may legitimately
 * restart a live session. See the block comment above.
 *
 * @return STREAM_START_CLAIM_OK when taken -- and ONLY then must the caller
 *         call Streaming_EndSessionStart() on every path out.
 */
StreamingStartClaim Streaming_BeginSessionStart(void);

/** Release a claim taken by Streaming_BeginSessionStart(). */
void Streaming_EndSessionStart(void);

/* --- #1353: the mid-stream command gate ------------------------------------
 * The gate itself is SCPI_DispatchEnter in SCPIInterface.c, called by libscpi's
 * processCommand before every command callback. These are its streaming-side
 * halves.
 */

/**
 * For a command that is NOT allowed during a session (its table row carries
 * neither SCPI_TAG_STREAM_OK nor SCPI_TAG_SESSION). In ONE critical section:
 * refuse if a session is live in any phase -- armed, running, starting
 * (session-start claim held, which includes the benchmark launchers) or
 * stopping (Running not yet cleared) -- otherwise count the command as in
 * flight.
 * @return true when entered -- and ONLY then must the caller call
 *         Streaming_ExitGatedCommand() once the command's callback returns.
 */
bool Streaming_TryEnterGatedCommand(void);

/** Lower the count raised by a successful Streaming_TryEnterGatedCommand(). */
void Streaming_ExitGatedCommand(void);

/**
 * For the SCPI transports' error callbacks (SCPI_USB_Error, SCPI_TCP_Error):
 * may this transport write its in-band "**ERROR" line now? False while the
 * line could land inside a stream on this transport -- a session armed or
 * running on it, or a session being started by the other task, whose interface
 * is not settled yet (#1353). The error stays on the queue either way.
 * @param pCounted set true when the caller MUST call
 *        Streaming_ExitGatedCommand() after its write: the write is counted in
 *        flight so a START cannot arm underneath it.
 * @return true when the caller may write. Plain types so UsbCdc.c can declare
 *         it without including this header (see the note at its includes).
 */
bool Streaming_BeginUsbErrorEcho(bool* pCounted);
bool Streaming_BeginWifiErrorEcho(bool* pCounted);

/**
 * #1403: the SCPI transports' framing gate (SCPI_TransportWrite's `mayFrame`).
 * False only while a session is armed or running on this transport. Unlike
 * the error-echo gate above, a session-start claim held by ANOTHER task does
 * not silence it: framing that is dropped is a reply lost, not one deferred
 * (see Streaming_BeginTransportWrite in streaming.c). Same pCounted contract.
 */
bool Streaming_BeginUsbFraming(bool* pCounted);
bool Streaming_BeginWifiFraming(bool* pCounted);

/** Count one command refused by the mid-stream gate (SCPI_DispatchEnter). */
void Streaming_NoteMidStreamRefusal(void);

/** MidStreamRefusals for SYSTem:STReam:STATS?: refusals since the last
 *  Streaming_ClearStats (START or STATS:CLEar). */
uint32_t Streaming_GetMidStreamRefusals(void);

/*! Initializes the streaming component
 * @param[in] pStreamingConfigInit Streaming configuration
 * @param[out] pStreamingRuntimeConfigInit Streaming configuration in runtime
 */
void Streaming_Init(tStreamingConfig* pStreamingConfigInit,           
                    StreamingRuntimeConfig* pStreamingRuntimeConfigInit);

/*! Updates the streaming timer 
 */
void Streaming_UpdateState( void );

/*!
 * Called to write streaming data to the underlying tasks
 * @param runtimeConfig The runtime configuration
 * @param boardData     The board data
 */
void Streaming_Tasks(   StreamingRuntimeConfig* pStreamConfig, tBoardData* boardData);

/**
 * Initializes and starts the timestamp timer
 */
void TimestampTimer_Init( void );

/* #759: release a streaming selection that points at the SD card once the card
 * is no longer available. Safe to call from any task; no-op unless the active
 * interface is SD or USB+SD. */
void Streaming_SdInterfaceReleased(void);

/* #824: the bytes to write at the head of a newly opened SD log file, so every
 * split file is self-describing. Returns 0 -- and leaves *ppHeader untouched --
 * when this file should not carry one: the session's FIRST file in any
 * encoding (it is opened before the header exists, and under CSV/JSON the
 * encoder's own inline header lands at its byte 0 instead).
 *
 * Called by the SD task from OPEN_FILE, before anything from the circular
 * buffer reaches the new handle. The bytes are built once per session by the
 * streaming task and are valid until streaming stops. */
size_t Streaming_GetSdFileHeader(const uint8_t** ppHeader);

/* #757: report SD bytes that were buffered for the next file but can never be
 * written, because the session was torn down while the rotation's open was in
 * flight. Counts into SdDroppedBytes so the loss is visible instead of silent. */
void Streaming_ReportSdDiscard(size_t bytes);

/* #982: compute and, if warranted, print the deferred session-end loss
 * summary. Exactly-once per session (test-and-clear on an internal pending
 * flag set by Streaming_Stop()) -- see the function's own doc comment in
 * streaming.c for why this is split out of Streaming_Stop() and the full
 * list of call sites.
 *
 * ⛔ SEVEN call sites in SIX functions tree-wide; SIX sites in FIVE functions
 * outside this file. Both numbers stated, because quoting one as the other is
 * how this note went wrong before. ENUMERATE THIS
 * MECHANICALLY -- `grep -rn Streaming_EmitSessionSummary firmware/src/` and then
 * resolve each hit's enclosing function by its BRACES -- never from memory. This
 * note has been wrong in three consecutive rounds (r7 named one caller, r8 named
 * three, and both were written while a complete list sat in
 * docs/STREAMING_AND_ADC.md). Derived mechanically 2026-10-26:
 *  - app_SDCardTask()                  app_freertos.c   -- the per-iteration
 *      poll, and the caller that actually emits most sessions' summary;
 *  - SCPI_PerformStreamingStop()       SCPIInterface.c  -- after its bounded
 *      SD-idle wait;
 *  - SCPI_StartFailedAfterStop()       SCPIInterface.c  -- the named exit for
 *      the post-teardown error returns;
 *  - SCPI_RunThroughputBenchClaimed()  SCPIInterface.c  -- the
 *      SYST:STR:THRoughput teardown;
 *  - FindMeasureStep()                 SCPIInterface.c  -- the
 *      SYST:STR:WIFI:FINd? step teardown, TWO call sites in the one function.
 *
 * The last two never arm SD logging (verified: neither function mentions
 * sdLoggingRequested or UpdateSettingsForStreamingLog), so gSdExpectedThisSession
 * is false for them and they raise no hold OF THEIR OWN -- which is why they
 * need no special case. That is NOT the same as "they never wait": `hold` is
 * read from whatever record is currently PENDING, so a THRoughput or FINd?
 * teardown issued while an earlier USB+SD session's record is still held will
 * defer to the drain, correctly. Streaming_Start()'s backstop is a SIXTH caller but is internal to
 * streaming.c and calls the Impl directly. */
void Streaming_EmitSessionSummary(void);

/* #1055 r6: Streaming_FlushOwedSessionSummary() was REMOVED. The forced
 * consume it provided lost a draining teardown's discards silently; the
 * bounded hold plus app_SDCardTask's poll cover every path that needed it,
 * and an early consume now labels itself. See its former definition site in
 * streaming.c for the full reasoning. */

/* #970: report samples an encoder CONSUMED and then destroyed. Only a site that
 * has already popped the queue entry and knows it will not be emitted may call
 * this; a merely RETAINED sample (buffer full this tick) is not a loss. Counts
 * into EncoderDroppedSamples, which the caller's zero-return arm deliberately
 * no longer guesses at -- a zero return is a byte count and carries no sample
 * cardinality. */
void Streaming_ReportEncoderSampleLoss(uint32_t samples);

/**
 * #1390: the stats epoch. Advanced by every Streaming_ClearStats(); every AIN
 * and DIO sample is stamped with it when produced (statsEpoch in
 * AInPublicSampleList_t / DIOSample), so a sample queued before a mid-stream
 * SYSTem:STReam:STATS:CLEar is not booked into the new stats' StopDiscarded*.
 */
uint8_t Streaming_StatsEpoch(void);

/**
 * #1377/#1570: whether this session logs the digital port: the enable frozen
 * by the last Streaming_BuildChannelMapping, and not a PIPELINE benchmark
 * (that mode never samples the port). The SD header's digital_port_logged and
 * the stream-start choice of set layout (Streaming_SetDioInSet) both come from
 * here, so a file says the port is logged exactly when its sets carry it.
 * Every start path builds the mapping before it sizes the pool.
 */
bool Streaming_SessionLogsDio(void);
void Streaming_SetDioInSet(bool on);
bool Streaming_DioInSet(void);
bool Streaming_DioLayoutMoved(void);

/**
 * #1390: an encoder calls one of these, with the sample's statsEpoch, for
 * each AIN sample / DIO element whose bytes it has COMMITTED to the packet
 * being built -- after its pop succeeded and its bytes were kept, never on a
 * drop, eviction or encode-failure path (those book their own loss). If STOP
 * then makes the host-facing write abandon the packet, those samples are
 * booked into StopDiscardedSamples / StopDiscardedDioSamples. Takes the stamp
 * rather than the sample because some encoders free the sample before its
 * bytes are known to be kept. Streaming (encoder) task only.
 */
void Streaming_NoteAinEncoded(uint8_t sampleStatsEpoch);
void Streaming_NoteDioEncoded(uint8_t sampleStatsEpoch);

// #388 — Compile-time profiling counters for the PB streaming hot path.
// When enabled, instruments encoder + USB write paths with _CP0_GET_COUNT()
// cycle measurements.  Off by default in production: enable here for a
// characterization build, then `SYST:STR:STATS?` exposes the counters
// for the bench operator to read post-run.
//
// Cost when enabled: ~5 cycles per measurement point (TASK critical-section
// pair + 64-bit accumulate).  Six measurement points → ~30 cycles per sample
// at 16 kHz × 1 ch = 480 kHz of overhead = 0.5 % of a 200 MHz CPU.  Below
// our worst-case rate-cap headroom; safe to leave on for typical bench
// runs.  Strip by setting to 0 before shipping a production build.
//
// The gate macro + accumulator function declarations live in
// streaming_profile.h so consumers (UsbCdc.c) can pull in only that
// header instead of all of streaming.h's transitive includes.
#include "streaming_profile.h"

// Streaming loss/throughput statistics, accumulated per session.
// 32-bit fields are atomic on PIC32MZ; 64-bit fields require critical sections.
// Use Streaming_GetStats() for an atomic snapshot of all fields.
typedef struct {
    uint32_t queueDroppedSamples;   // Aggregate: poolExhaustedSamples + queueOverflowSamples
    // #499 split — two distinct mechanisms previously combined in queueDroppedSamples:
    //   poolExhaustedSamples: AInSampleList_AllocateFromPool() returned NULL
    //                         (no free slot — pool depth too shallow for rate)
    //   queueOverflowSamples: AInSampleList_PushBack() failed
    //                         (FreeRTOS queue full — streaming_Task not draining fast enough)
    // Sum equals queueDroppedSamples (kept for backward compat with existing parsers).
    uint32_t poolExhaustedSamples;
    uint32_t queueOverflowSamples;
    uint32_t usbDroppedBytes;       // USB circular buffer full (total — incl. startup transients)
    uint32_t wifiDroppedBytes;      // WiFi circular buffer full (total — incl. startup transients)
    uint32_t sdDroppedBytes;        // SD write timeout/partial (total — incl. startup transients)
    // #450 + follow-up: post-grace subsets of the above. Drops that
    // occur within the first `gLossGraceSec` of a session increment
    // only the Total above; drops after the grace expires also
    // increment these Steady counters. Steady == real-data-loss after
    // the pipeline stabilizes. Total − Steady == startup-window drops.
    uint32_t usbDroppedBytesSteady;
    uint32_t wifiDroppedBytesSteady;
    uint32_t sdDroppedBytesSteady;
    /* #970: encode calls that returned 0 bytes with data available. The EVENT
     * only. It says nothing about how many samples that call consumed or
     * destroyed -- see the encoded == 0 arm in streaming.c for why the return
     * cannot carry that. */
    uint32_t encoderFailures;
    uint32_t encoderFailuresSteady;
    /* #970 (supersedes #297): samples an encoder CONSUMED from a queue and then
     * did not emit -- a real, irrecoverable loss, booked by the encoder that
     * knows it happened via Streaming_ReportEncoderSampleLoss(). NOT derived
     * from a zero return: the same zero is produced after 0 pops (buffer merely
     * full, retried) and after N (all-invalid validMask, consumed but carrying
     * no channel data), so deriving it re-counted still-queued samples every
     * tick. ALL THREE encoders report. Json_Encode from its oversize-sample
     * drop arm; csv_Encode from its row-eviction arm -- ⛔ #1200: this used to
     * say "csv_Encode destroys nothing on any zero-return path", which was
     * stale from the moment #970/#991 added that booking, and it is listed
     * here because a reader checking which encoders book would have been told
     * CSV does not; and Nanopb_EncodeStreamingFast at both paths that destroy
     * an already-popped sample: the AIN-message encode failure and the
     * standalone-DIO fallback.
     *
     * The UNIT is samples, i.e. POPPED QUEUE ENTRIES, not rows or messages. A
     * discarded row carrying both an AIN and a DIO entry books TWO. #1200
     * brought csv_Encode into line: it booked one per row, so it under-
     * reported exactly this case against the other two.
     *
     * Note that the PB AIN path returns a NON-ZERO
     * bufferOffset when an earlier message succeeded, so it books loss WITHOUT
     * bumping encoderFailures -- which is why Streaming_Stop's hadDrops gate
     * has to test this counter directly rather than infer it. */
    uint32_t encoderDroppedSamples;
    uint32_t encoderDroppedSamplesSteady;
    /* #296: DIO queue full. #1570 retired that queue: a tick's digital
     * sample rides in its set and is lost or delivered with it, so nothing
     * books these any more. Kept, reading 0, because STATS? prints them and
     * clients parse the field. */
    uint32_t dioDroppedSamples;
    uint32_t dioDroppedSamplesSteady;
    uint32_t queueDroppedSamplesSteady;  // post-grace subset of queueDroppedSamples
    uint32_t eosOverruns;      // EOS notifications coalesced (>1 per wake) (#295)
    /* #735: iterations that ran with another tick already pending, i.e. the
     * deferred task was CATCHING UP rather than keeping pace.
     *
     * Why this is worth counting. A packet's two halves come from different
     * places: the stamp is counter-derived (baseTS + tick x period, #722) and
     * fixed when the iteration runs, but the VALUE is read live from the
     * one-deep BOARDDATA_AIN_LATEST slot at that same instant. While the task
     * drains a backlog, the priority-1 ADC data-ready ISRs keep overwriting
     * that slot, so an iteration stamped N can emit tick N+1's conversion --
     * a value NEWER than its own stamp. #722 made the stamps a uniform
     * sequence; it did not change where the value comes from, so the
     * association can still vary whenever the task runs behind.
     *
     * MEASURED, and it does not: this reads 0 at the enforced cap for 1xT1,
     * 5xT1, 11xT2, 16ch CSV and 16ch PB (real ADC over USB, 2026-08-21). It
     * goes non-zero only well past cap under NOCAP, and even there stays under
     * 0.1% while QueueDroppedSamples runs to ~40,000 -- overload shows up as
     * pool exhaustion, not as notification backlog.
     *
     * Do NOT cite #717's 0.07%-at-1-kHz to 15%-at-5-kHz figures as this
     * counter's expected range, which an earlier revision of this comment did.
     * Those were #717's DUPLICATE-TIMESTAMP rates, a different failure mode
     * (a shared timestamp slot) that #722 fixed outright. Carrying them over
     * misattributes one bug's measurements to another and would send the next
     * person looking for a 15% signal that is not there.
     *
     * Nothing else detects it. ScanStaleDropped (#557/#563) fires when a scan
     * fails to COMPLETE; during catch-up the scan completes normally, so that
     * counter reads 0 while the association skews.
     *
     * NOT a loss counter -- the sample is streamed and its value is real, just
     * possibly attributed to the neighbouring tick. Excluded from the loss
     * total for the same reason as eosOverruns. It is the "inform on stale
     * data" half of the project's SCPI visibility principle: a client doing
     * absolute phase alignment, or correlating against #667 edge events, needs
     * to know the offset is not fixed. */
    uint32_t catchUpSamples;
    /* #814: samples in which at least one enabled channel sat at a rail (raw
     * code 0 or the module's full-scale code), and the OR of which channel
     * slots did so. A railed sample is INDISTINGUISHABLE from a real reading
     * once it leaves the device, which is the failure you cannot recover from
     * after a long log. These are counters for diagnostics; the live signal
     * rides the protobuf device_status word so a consumer can mark the span
     * as it plots. NOT loss -- a clipped sample is delivered, it is just not
     * trustworthy as a measurement, so it is never folded into any loss %. */
    /* 64-bit for the same reason totalSamplesStreamed is: a fully railed
     * channel makes clippedSamples EQUAL to it, so it inherits the same
     * range requirement and a uint32 would wrap inside a long log. */
    uint64_t clippedSamples;
    uint32_t clippedChannelMask;
    uint32_t scanStaleDropped; // #557: scan armed but EOS not fired by next trigger
                               // (scan-busy/stale) — counted as a dropped sample
    uint32_t scanStaleDroppedSteady; // #1018: post-grace subset of the above --
                               // the term the session-end summary's "(all
                               // post-grace)" total actually uses. Raw
                               // scanStaleDropped above is unchanged and is
                               // what SYST:STReam:STATS? reports as the
                               // lifetime counter.
    // #541 D-A diagnostic: ticks where a T1 (dedicated-module) channel's
    // ARDY flag was not set when the deferred task went to read its result
    // register.  Expected ~0 (T1 conversion completes ~1.3 us after trigger;
    // the task wakes several us later).  Non-zero values mean T1 samples
    // were emitted with their validMask bit clear for those ticks.
    uint32_t t1ArdyMisses;
    // #1723: timer ticks that got no ISR because interrupts stayed masked for
    // longer than a sample period -- samples never taken, every later stamp
    // one period early. Counted against TMR6; see gTimerTicksLost.
    uint32_t timerTicksLost;
#if READ_LOOP_PROFILE
    /* #251: wall time of the per-channel loop in
     * _Streaming_Deferred_Interrupt_Task, one measurement per tick that reached
     * the loop, in raw core-timer counts (CP0 Count at SYSCLK/2: 126 MHz on
     * the 252 MHz build, 100 MHz on the 200 MHz one).
     *
     * Written only by that task (priority 9), all three fields inside ONE
     * critical section, so a Streaming_GetStats() snapshot always pairs a sum
     * with the count it was accumulated over. The 64-bit sum and count are not
     * atomic on PIC32MZ, and a snapshot holding a sum one tick ahead of its
     * count would report a wrong mean. Zeroed with the rest of the struct by
     * Streaming_ClearStats().
     *
     * Wall time, not CPU time: an ISR that preempts the loop lands inside the
     * interval. That is what the tick budget pays, but it makes the max the
     * worst tick seen, not the loop's own worst case.
     *
     * SYST:STR:STATS? reports these in ns as ReadLoopMaxNs / ReadLoopMeanNs. */
    uint64_t readLoopCycles;        // Sum of per-tick loop time
    uint64_t readLoopCount;         // Ticks summed into readLoopCycles (the mean's denominator)
    uint32_t readLoopMaxCycles;     // Longest single-tick loop time
#endif
    uint64_t totalSamplesStreamed;   // Samples successfully queued (64-bit for week-long sessions)
    /* #1390: samples that were QUEUED -- so already counted in
     * totalSamplesStreamed above -- and then discarded unsent by the #533
     * session drain (Streaming_DrainSessionSampleQueues: at Stop, and the
     * Start-side backstop, which runs BEFORE Streaming_ClearStats and so books
     * a straggler to the session that queued it). A host's exact delivered
     * count is totalSamplesStreamed - stopDiscardedSamples. totalSamplesStreamed
     * itself is deliberately unchanged: it is documented as "queued", the
     * #265/#745 invariant timerISRCalls == totalSamplesStreamed +
     * queueDroppedSamples rests on it, and it is the loss denominator.
     * NOT a loss term either: discarding the tail at STOP is the #533 design
     * (no sample may leak into the next session), so like scanStaleDropped it
     * is reported on its own and kept out of SampleLossPercent/PPM and the
     * window figure. At most one queue's depth per drain, so 32 bits. */
    uint32_t stopDiscardedSamples;
    /* #1390: DIO samples the same drain discards. DIO has no "streamed"
     * counter to reconcile against; this makes the discard visible rather
     * than silent. Same exclusions as stopDiscardedSamples. */
    uint32_t stopDiscardedDioSamples;
    uint64_t totalBytesStreamed;     // Total bytes encoded (64-bit for week-long sessions)
    uint32_t windowLossPercent;     // Windowed sample loss percentage (0-100)
    // Timer ISR tracking (#265). Distinguishes "timer firing at requested rate"
    // from downstream bottlenecks (sample pool, encoder, output transport).
    // The invariant `timerISRCalls == totalSamplesStreamed + queueDroppedSamples`
    // should always hold during a session — every timer event becomes either
    // a successfully queued sample or a pool-exhaustion drop.
    //
    // #707/#745: the value REPORTED here is therefore ticks that produced a
    // sample attempt, not raw ISR entries. At session start a tick can fire
    // before the shared MODULE7 scan has published anything, so no sample is
    // ready to emit; that is a dry call — not a generated sample and not a
    // loss — and it is excluded here so the invariant above stays exact
    // without inventing a third term. The exclusion is bounded to the
    // session's scan-priming window (at most a handful of ticks, and 0 for
    // configs with no enabled Type 2 user channel), so this remains a valid
    // basis for the #265 use below: a timerISRCalls far short of
    // `freq × duration` still means the timer itself is rate-limited.
    //
    // 64-bit so it never wraps in practice — at the ~90 kHz hardware ceiling
    // it would take ~6 million years to overflow. Matches the other 64-bit
    // session counters (totalSamplesStreamed, totalBytesStreamed).
    //
    // Storage note: this field is populated by Streaming_GetStats() from a
    // separate `static volatile uint64_t gTimerISRCalls` global. The volatile
    // global is the actual ISR-modified storage; the StreamingStats field is
    // a snapshot copy taken inside taskENTER_CRITICAL (which makes the
    // non-atomic 64-bit read coherent by blocking the timer ISR).
    uint64_t timerISRCalls;          // Sample-producing timer ticks this session
                                     // (ISR entries less scan-priming dry calls)
    // #367 diagnostics — populated at Streaming_Stop() to reconcile the
    // accounting gap (TotalBytesStreamed vs WifiTcpBytesSent at saturation).
    uint32_t circularBufferEndBytes; // Bytes still in WiFi circular buffer at Stop
#if PB_PROFILE_COUNTERS
    // #388 PB streaming bottleneck instrumentation.  All cycle fields are
    // raw `_CP0_GET_COUNT()` differences (SYSCLK/2 = 100 MHz on PIC32MZ).
    // To convert: cycles / 100_000_000 → seconds.
    uint64_t pbEncodeCycles;        // Accumulated time inside the encoder call
    uint32_t pbEncodeMaxCycles;     // Worst-case per-call time
    uint64_t pbEncodeBytesOut;      // Bytes the encoder produced (post-Nanopb)
    uint64_t usbWriteBufCycles;     // Accumulated time inside UsbCdc_WriteToBuffer
                                    // (the encoder → circular-buffer copy)
    uint64_t usbDmaCopyCycles;      // Accumulated time inside CircularBuf_ProcessBytes
                                    // (the circular → DMA buffer copy)
    uint64_t usbDmaPendingCycles;   // Accumulated time per DMA transfer between
                                    // USB_DEVICE_CDC_Write() success and the
                                    // WRITE_COMPLETE event — i.e. wire-time per
                                    // packet from the host stack's perspective
    uint32_t usbDmaIdleCount;       // State-machine iterations skipped because
                                    // the prior DMA transfer was still pending —
                                    // the "bus idle window" between completion
                                    // and next transfer start
#endif
} StreamingStats;

// Copies stats into *out inside a critical section (atomic snapshot)
void Streaming_GetStats(StreamingStats* out);
void Streaming_ClearStats(void);

// #388 profile counter accumulator hooks are declared in
// streaming_profile.h, included near the top of this file.


// Increment EOS coalesce counter (called from MC12bADC_EosInterruptTask).
// @param missed Number of coalesced notifications (notifCount - 1).
void Streaming_IncrEosOverruns(uint32_t missed);

// #557: set the scan-completed flag from the ADC EOS ISR. ISR-safe (one
// volatile write). The streaming timer ISR consumes it to detect a scan that
// didn't complete before the next trigger (scan-stale -> counted as a drop).
void Streaming_NoteEosFired(void);

/**
 * Returns current SCPI STATus:QUEStionable condition bits for streaming health.
 * Bit 4 = windowed sample loss >= threshold, Bit 8 = USB overflow,
 * Bit 9 = WiFi overflow, Bit 10 = SD overflow, Bit 11 = encoder failure,
 * Bit 12 = all-transports-down auto-stop (#397).
 * Definitions match QUES_* constants in SCPIInterface.c.
 * Called by SCPI_SyncQuesBits() in SCPIInterface.c before register queries.
 * Bits are cleared automatically when streaming stops.
 */
/**
 * @brief True while at least one enabled channel is AT A RAIL right now.
 *
 * #814: live state, republished for every DELIVERED sample -- not a sticky
 * latch and not a cumulative counter. Returns false when not streaming.
 *
 * Where this is observable matters and is easy to get wrong: streaming
 * protobuf frames do NOT carry device_status (the fast encoder emits only
 * timestamp, analog, digital and port-dir), so the bit rides the INFO and
 * DISCOVERY messages, not the stream. The live in-session surface is
 * STAT:QUES:COND? bit 0, read over a link that is not carrying the stream.
 *
 * A railed value is delivered normally; the bit says only that it cannot be
 * trusted as a measurement, because a genuine full-scale reading and a
 * clamped one are the same number on the wire.
 */
bool Streaming_IsClipping(void);

uint32_t Streaming_GetQuesBits(void);

// #589: QUES condition bit 13 — shared SPI4 bus jammed (suspect SD card).
// Owned by SpiBusHealth/wifi_manager (not the streaming session); survives
// per-session QUES clears; cleared when the SD subsystem is re-enabled.
#define STREAMING_QUES_SPI_BUS_FAULT (1UL << 13)
void Streaming_QuesExternalSet(uint32_t mask);
void Streaming_QuesExternalClear(uint32_t mask);

/**
 * #397 self-heal grace window — seconds an active transport may be
 * unhealthy before the streaming task counts it as "dead".  Default 60.
 * Range [5, 300].  Runtime-only (not NVM-persisted, reset on reboot).
 * Used by Streaming_AllConfiguredTransportsDead() inside streaming_Task.
 */
uint32_t Streaming_GetTransportGraceSec(void);
bool     Streaming_SetTransportGraceSec(uint32_t sec);

// #450 — startup-drop grace window in seconds (0..60, default 3).
// Drops before this window are counted only in *DroppedBytes totals;
// drops after also bump the *DroppedBytesSteady fields.  Setter takes
// effect immediately (matches LOSS:THREshold pattern) — the grace
// check reads gLossGraceSec live at every drop site.
uint32_t Streaming_GetLossGraceSec(void);
bool     Streaming_SetLossGraceSec(uint32_t sec);

/**
 * #486 — true when neither streaming task is currently inside the
 * region that dereferences pool / buffer / queue memory.  Polled by
 * SCPI_StartStreaming after Streaming_Stop and before the re-partition
 * of the unified pool, so the destructive operations (pool repartition,
 * encoder buffer swap, sample queue re-init, coherent pool reset) don't
 * race with an in-flight encode or sample-pool allocation.
 */
bool Streaming_TasksAreQuiescent(void);

/**
 * Compute optimal circular buffer sizes based on currently active interfaces.
 * Used by auto-balance at stream start and by SYST:MEM:AUTO SCPI command.
 *
 * @param[out] outUsbSize     Optimal USB circular buffer size (bytes)
 * @param[out] outWifiSize    Optimal WiFi circular buffer size (bytes)
 * @param[out] outSdSize      Optimal SD circular buffer size (bytes)
 * @param[out] outSdDmaSize    Optimal SD DMA write buffer size (bytes, coherent pool)
 * @param[out] outUsbDmaSize   Optimal USB DMA write buffer size (bytes, coherent pool)
 * @param[out] outWifiDmaSize  Optimal WiFi SPI staging buffer size (bytes, coherent pool)
 * @param[out] outEncoderSize  Optimal encoder buffer size (bytes)
 * @param[in]  sampleElemSize  Per-sample element size the partition will use
 *                             (0 = the 16-channel size, as the partition does)
 * @param[out] outSampleCount  Sample slots to carve: 0 = maximize (the partition's
 *                             default); a layout whose ring takes the idle pool
 *                             (SD-only, USB+SD, WiFi-only) asks for exactly the
 *                             queue's boot depth so no queue grow is attempted
 *                             (#1631, #1714)
 * @param[out] outWifiCohRing  #1727: bytes of the coherent pool the WiFi ring
 *                             takes, 0 = the ring stays in the streaming pool.
 *                             Non-zero only in the WiFi-only layout with a text
 *                             encoding (JSON, CSV, CsvCompact), where each
 *                             encoded sample outweighs its sample slot: the
 *                             WINC staging shrinks to WIFI_DMA_COHERENT_RING,
 *                             the ring takes the rest of the coherent pool, its
 *                             streaming-pool slice drops to STREAMING_WIFI_MIN
 *                             and the pool becomes sample slots (maximized).
 *                             NULL = that layout is not wanted (a link
 *                             measurement keeps #1714's pool ring).
 */
void Streaming_ComputeAutoBuffers(uint32_t* outUsbSize, uint32_t* outWifiSize,
                                   uint32_t* outSdSize, uint32_t* outSdDmaSize,
                                   uint32_t* outUsbDmaSize, uint32_t* outWifiDmaSize,
                                   uint32_t* outEncoderSize, size_t sampleElemSize,
                                   uint32_t* outSampleCount, uint32_t* outWifiCohRing);

/**
 * #1631/#1714: size of the ring that takes an auto layout's idle pool: the
 * streaming pool left after the other rings and the sample slots the queue can
 * actually use (reserveSlots x sampleBytes), clamped to maxSize, rounded down
 * to a multiple of granule, and never below floorSize (the layout's fixed size
 * before the rule). The SD ring uses 512 B sectors and STREAMING_SD_CIRCULAR_MAX;
 * the WiFi-only ring is bounded only by the pool. Pure; host-tested.
 */
uint32_t Streaming_RemainderRingSize(uint32_t poolSize, uint32_t otherBufs,
                                     uint32_t sampleBytes, uint32_t reserveSlots,
                                     uint32_t floorSize, uint32_t maxSize,
                                     uint32_t granule);

/**
 * Set the encoder buffer to pool-managed memory.
 * Must be called before streaming starts.
 */
void Streaming_SetEncoderBuffer(uint8_t* buf, uint32_t size);

/**
 * Size of the session encoder buffer, i.e. the LARGEST buffSize any encoder
 * call can ever be handed.  The packet-build loop passes
 * `bufferSize - packetSize` and resets packetSize to 0 before every packet,
 * so its first message per wake gets exactly this many bytes and no call gets
 * more.  An encoder that must tell "the buffer is full right now" from "this
 * sample can never fit any buffer" needs that ceiling; JSON_Encoder.c is the
 * caller (#164 audit).  Returns 0 before a buffer is set, which reads as
 * "cannot prove anything" at every call site.
 */
uint32_t Streaming_GetEncoderBufferSize(void);

// Flow window configuration (configurable via SCPI SYST:STR:LOSS commands).
// Loss threshold: percentage (1-100) that triggers QUES data loss bit (default 5).
uint32_t Streaming_GetLossThreshold(void);
void Streaming_SetLossThreshold(uint32_t pct);

// Flow window size override: 0 = auto (clamp(freq*2, 20, 10000)), >0 = explicit.
// Takes effect at next streaming start.
uint32_t Streaming_GetFlowWindowOverride(void);
void Streaming_SetFlowWindowOverride(uint32_t size);

// #730 streaming timebase, for clients that need exact timing.
//
// Streaming_TimestampTicksPerSample: the timestamp-domain length of one
//   streaming period for a given stream-timer period register value. This is
//   the SAME value Streaming_Start stamps with (#717 gStreamPeriodTicks) —
//   shared so a reported value can't drift from the emitted stamps. Always >= 1.
// Streaming_ActualRateMilliHz: the rate the hardware actually runs, in
//   millihertz. StreamingRuntimeConfig.Frequency stores the REQUESTED rate;
//   the period register quantizes it (4500 Hz -> 4498.714 Hz at 252 MHz).
//   Returns 0 when no period is configured.
//
// Both take ClockPeriod (the PR value, i.e. periodCycles-1) so a caller can ask
// about a hypothetical rate without mutating the runtime config.
// True once a streaming rate has been configured this boot. Gates the two
// per-config values above (both report 0 when unconfigured). Reads a 32-bit
// flag — atomic on PIC32MZ, no critical section needed.
bool Streaming_IsRateConfigured(void);
// Called by the SCPI paths that set ClockPeriod (stream START, per-channel
// enable) to mark the rate as genuinely configured. The boot defaults are
// placeholders that describe no real rate, so the flag is what makes the
// "0 = unconfigured" contract on the timebase values true.
void Streaming_NoteRateConfigured(void);
// Restore a previously captured flag value. For the benchmark / WiFi-finder
// paths, which stream at a temporary period and then restore the previous one:
// the flag belongs in the same save/restore block as Frequency and ClockPeriod.
void Streaming_RestoreRateConfigured(bool configured);
uint32_t Streaming_TimestampTicksPerSample(uint32_t clockPeriod);
uint32_t Streaming_ActualRateMilliHz(uint32_t clockPeriod);

// Test pattern streaming mode.
// 0=off (real ADC data), 1=counter, 2=midscale, 3=fullscale, 4=walking,
// 5=triangle, 6=sine. Runtime-only (not persisted to NVM).
// Counter resets each streaming session.
void Streaming_SetTestPattern(uint32_t pattern);
uint32_t Streaming_GetTestPattern(void);

// Benchmark mode: when enabled, the deferred ISR task generates test pattern
// samples as fast as possible (no timer wait), bypassing ADC timing.
// Benchmark modes isolate pipeline stages for bottleneck analysis:
//   0 = Normal (freq cap + real ADC)
//   1 = NoCap (bypass cap, real ADC timing)
//   2 = Pipeline (bypass cap + skip ADC, test pattern required)
void Streaming_SetBenchmarkMode(uint32_t mode);
uint32_t Streaming_GetBenchmarkMode(void);

// #1504: the benchmark mode and test pattern as ONE saved value, for a path
// that changes both for its own run and must put back exactly what it found,
// including whether the pattern was forced by pipeline mode (a forced
// pattern is cleared when the mode leaves pipeline; an explicit one is not).
typedef struct {
    uint32_t benchmarkMode;
    uint32_t testPattern;
    bool     patternForced;
} StreamingTestMode;
void Streaming_TestModeSave(StreamingTestMode* out);
void Streaming_TestModeRestore(const StreamingTestMode* in);

/**
 * True when streaming is active AND the active interface does not use
 * WiFi. Used by the WINC idle-gate (#331) to decide when it is safe to
 * pace the WINC driver's task loop down. Safe to call from any context;
 * reads plain bools with no cross-task coordination needed.
 */
bool Streaming_IsActiveOnNonWifiInterface(void);

/**
 * True when streaming is active AND the active interface is WiFi. The
 * complement query to Streaming_IsActiveOnNonWifiInterface(); used by the
 * #29 dynamic WiFi power-save policy to force full WINC power while the
 * WiFi data path is in use. Safe to call from any context; reads plain
 * fields with no cross-task coordination needed.
 */
bool Streaming_IsActiveOnWifiInterface(void);

/**
 * Build channel mapping from current board config and runtime config.
 * Must be called before streaming starts (from SCPI_StartStreaming).
 * Stores mapping globally for ISR and encoder access.
 *
 * @param pBoardConfig     Board hardware configuration
 * @param pRuntimeChannels Runtime channel enable/disable state
 * @return Number of enabled public channels (mapping.count)
 */
uint8_t Streaming_BuildChannelMapping(const tBoardConfig* pBoardConfig,
                                       const AInRuntimeArray* pRuntimeChannels);

/**
 * Get the current channel mapping (built at stream start).
 * Valid only while streaming is active or after BuildChannelMapping.
 */
const AInChannelMapping* Streaming_GetChannelMapping(void);

/**
 * #846: the enabled-public-channel set, as a bitmask of board-config channel
 * indices. This is the ONE predicate the channel mapping is built from --
 * Streaming_BuildChannelMapping derives its packed arrays from this mask
 * rather than re-testing the predicate -- so a mask computed here is directly
 * comparable to the one the mapping recorded.
 *
 * Bit i is set when runtime channel i is enabled AND board channel i is
 * public, walked in ascending index order and stopped after
 * MAX_AIN_PUBLIC_CHANNELS selections so the mask describes exactly what the
 * mapping CONSUMED. Bounded, integer-only and non-blocking: safe to call
 * inside a critical section, which is where START uses it.
 *
 * @param pBoardConfig     Board hardware configuration
 * @param pRuntimeChannels Runtime channel enable/disable state
 * @return Bitmask of selected board-config channel indices
 */
uint64_t Streaming_ComputeChannelSelection(const tBoardConfig* pBoardConfig,
                                           const AInRuntimeArray* pRuntimeChannels);

/**
 * #846: the selection mask the CURRENT channel mapping (and the sample-pool
 * partition sized from it) was built from.
 *
 * Read it back rather than recomputing it when you need the mapping's
 * provenance: recomputing samples the runtime config a second time, and a
 * preemption between the build and that recompute would record the NEW set
 * against the OLD mapping -- the very hazard this exists to catch, inverted.
 *
 * Takes a critical section (the value is 64-bit), so call it from task context
 * -- which every caller is, being a SCPI handler. Not for ISR use.
 */
uint64_t Streaming_GetChannelMappingSelection(void);

/**
 * #1377: whether the session the channel mapping was built for logs the
 * digital port -- DIOGlobalEnable as Streaming_BuildChannelMapping found it.
 * The SD file header encodes it as digital_port_logged. Like the selection
 * above, read it back rather than re-reading the runtime config.
 */
bool Streaming_GetChannelMappingDio(void);

#ifdef	__cplusplus
}
#endif

