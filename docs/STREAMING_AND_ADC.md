# Streaming & ADC architecture

> Split out of `CLAUDE.md` on 2026-09-10. That file is loaded into **every turn of
> every agent**, and at ~38k tokens it was ~13% of all token spend; this material is
> reference — needed when you work in this area, not on every task. **It is
> unchanged, not summarised.** Read it in full before changing anything it
> describes, and update it here rather than re-adding it to `CLAUDE.md`.

The acquisition and streaming pipeline: ADC read paths and ISR design, voltage precision, streaming statistics and loss accounting, OPER/QUES status registers, frequency capping, test patterns, and throughput benchmarking.

---

### Data Flow

1. **Acquisition Path**:
   - Hardware interrupts → HAL drivers → Sample buffers
   - ADC modules use DMA for high-speed acquisition
   - DIO uses interrupt-driven capture

2. **Streaming Path**:
   - Sample buffers → Encoder (JSON/CSV/ProtoBuf) → Output interface (USB/WiFi/SD)
   - Streaming engine manages buffer flow and encoding
   - Supports multiple simultaneous outputs

### ADC Architecture & ISR Design

The PIC32MZ ADCHS peripheral has two classes of ADC channels with different read strategies. (This section reflects the post-#541 architecture; #292's "T1 reads in the EOS task" topology and the older "CH3 batch ISR" topology described in earlier revisions are both gone. Full hardware-semantics record with FRM/datasheet citations: `docs/ADC_HW_SEMANTICS.md`.)

**Type 1 — Dedicated modules (simultaneous conversion):**
- NQ1 channels: ch4 (MODULE4), ch8 (MODULE0), ch10 (MODULE1), ch12 (MODULE2), ch14 (MODULE3)
- Each channel has its own SAR ADC module — all convert simultaneously on the streaming-timer hardware trigger (TMR5 match, #282); conversion completes ~1.3 µs later
- **Streaming reads (#541 D-A)**: the deferred streaming task reads `ADCDATAx` directly, gated on the per-input `ARDY` flag (sets at conversion end, clears on read — fresh-per-tick by construction, no interrupt dependency). A not-ready miss leaves that channel's validMask bit 0 for the tick and bumps the `T1ArdyMisses` stat (expected ~0; <0.1% under pool saturation)
- **Idle reads**: `MC12bADC_EosInterruptTask` still reads T1 into `BOARDDATA_AIN_LATEST` between sessions so `MEAS:VOLT:DC?` works; while streaming the deferred task refreshes LATEST itself. In standby no input is converted: `MEAS:VOLT:DC? <input>` refuses with `-200`, the list form reads `9.91E+37` for an enabled input, and `Power_Up()` forgets which slots were converted, so an old value is never answered as new (#1485)
- The per-channel `ADC_DATA0-4` ISR handlers are stubs (#292 removed the batch ISR; ~5 µs entry/exit per tick was the T1 bottleneck)

**Type 2 — Shared MODULE7 (sequential mux scan):**
- NQ1 channels: ch0, ch1, ch2, ch3, ch5, ch6, ch7, ch9, ch11, ch13, ch15 (+8 internal monitoring channels; the dead temp sensor AN44 is never scanned — erratum 18)
- **Dynamic scan list (#541 D-B)**: `ADCCSS1/2` is rebuilt at every stream start = enabled T2 user channels ∪ (monitoring channels if OBDiag=1), applied via the FRM-documented `TRGSUSP`→`UPDRDY` online-update sequence; the idle list (all public T2 + monitoring) is restored at stream stop. Mid-stream `CONF:ADC:CHANnel` / `CONF:ADC:OBDiag` / `CONF:ADC:SAMC` are **rejected** so the session list can't go stale (#116)
- **Results**: per-channel data-ready ISRs (priority 1) read T2 user values into LATEST; the end-of-scan (EOS) interrupt fires once per completed full scan and wakes `MC12bADC_EosInterruptTask` (priority 9), which during streaming reads **monitoring channels only**
- **Scan-rate bound (#541 D-C)**: three distinct hardware limits gate the scan, all folded into the cap. (1) **Scan-busy bound**: retriggering the scan while in progress is documented-undefined (FRM §22.3.2) — this was #539, where EOS stopped firing above ~4.6 kHz and scanned data froze; the cap bounds the tick period to `1.1 × (N_active × (SAMC+2+14) × TAD7 + 6 µs)` (n=19 silicon anchor: timer→EOS 216 µs + 4,500 Hz clean; TAD7 = 100 ns, all terms read live). (2) **EOS-rate ceiling** (`ADC_EOS_RATE_MAX_HZ` = 10,400): independent of scan length, driving the end-of-scan interrupt/task machinery sustained above ~11.5–12 kHz **killed the USB peripheral** (enumerated-but-CDC-dead; hardware reset required) **on pre-#525 firmware**. ⚠️ **Re-evaluated 2026-06-19 (#557): this was NOT a silicon limit — it was the #525 EOS-task `vsnprintf` stack overflow** (high EOS rate → overruns `notifCount>1` → `vsnprintf` on the 160-word EOS stack → adjacent-TCB corruption → scheduler TLBL → CDC-dead wedge). #525 (v3.6.1) removed that `vsnprintf`; re-tested **GONE** on v3.6.1 — 1×T2 clean to 15 kHz, `EosOverruns` accrues harmlessly (n=3 + 120 s soak, fresh reflash). Bench anchors (pre-#525): an n=1 scan — in-spec for retrigger, T_busy 17 µs ≪ 83 µs period — wedged at 12,000 Hz on the plain *admitted* path, clean 10,000 × 60 s; n=7 clean at 11,500, wedge at 11,750; 10,400 soak-proven 120 s+. Pre-#541 firmware could never hit this: the static 19-input scan put EOS to sleep (#539) above 4.6 kHz, keeping its rate out of the fatal zone — dynamic CSS exposed it. (3) **Aggregate ADC-event-rate ceiling** (`ADC_EVENT_RATE_MAX_PER_S` = 60,000): each enabled T2 *user* channel fires a per-conversion data-ready ISR on top of the per-scan EOS; the combined event rate `f × (nUserT2 + 1)` is USB-fatal around ~66–72k events/s (11×T2 OBDiag=0 wedged at 6,000 Hz *admitted* = 72k/s, clean 5,500 × 60 s; 60k is 120 s-proven). Monitoring channels have no data-ready ISRs and don't count. **Both "fatal" limits were the same #525 bug (#545 superseded by #557)**; v3.6.1 survives far past them (11×T2 clean to 96k events/s, n=3 + 120 s soak). **Resolution (#563/#557, v3.6.2): for NQ1 the EOS-rate (10,400) and event-rate (60,000) caps are REPLACED by the fitted freeze-aware additive model `Streaming_AdcAdditiveCap_NQ1` (see "Streaming Frequency Capping"), min()'d only with the scan-busy #539 term.** The old caps' cap-headroom review found their real problem was the opposite of "too conservative": the drop-blind sweeps they were fitted against counted frozen scanned data as clean throughput, so the T2/scanned ceilings were *inflated*. The additive model + the new `ScanStaleDropped` freeze detector correct this — several T2 caps moved **down**, not up. The EOS/event constants survive only in `MC12b_ScanMaxFreq` for NQ2/NQ3 (no MODULE7 scan) pending a per-variant review. Current NQ1 enforced caps (v3.6.2, USB, live `CONF:CAP:JSON?` 2026-07-01): 1×T2 OBDiag=0 → 9,913 PB / 7,442 CSV (was "10,400 EOS-bound"); 11×T2 OBDiag=0 → 3,937 PB / 2,833 CSV (was "5,000 event-bound" — the *drop* was the freeze correction); 16ch OBDiag=1 → 3,518 PB / 2,000 CSV; 1×T1 OBDiag=0 → **15,798 PB** (no scan → additive `armed=0`). ⚠️ **The T2/16ch figures above are the v3.6.2 values and predate the 252 MHz refits** (#595/#600 raised PB transport + additive, #712 raised USB CSV transport, #715/#714 *lowered* pure-T1 PB); re-query `CONF:CAP:JSON?` before relying on them. The 1×T1 figure is corrected here because it is computable from source without a device — no scan is armed, so the cap is `min(additive, transport, ISR_MAX)` = `min(880e6/(52700+3000·1), 22000, 22000)` = **15,798**. It read 15,000 because that was the pre-#595 USB PB transport single value, which #595 raised to 22,000. (The #715 note further down says 15799; the firmware truncates rather than rounds — `880e6/55700` = 15798.9 → 15798 — so the two disagreed by one as well as by 798.) OBDiag=1 visibly lowers `CONF:CAP` — honest physics, monitoring rides the same scan. T1-only OBDiag=0 arms no scan (additive `armed` term = 0, no scan-busy bound), so its cap is `min(additive, transport, ISR_MAX)` — and since #595 raised USB PB transport to 22,000 the **additive term is the binder** there (15,798 < 22,000), not transport or ISR_MAX. This clause used to read "transport/ISR-bound only", which was true while the cap was 15,000: that WAS the transport single value. Raising transport above the additive term silently moved the binder, which is the same root cause as the stale 15,000 figure itself

**Flow per streaming timer tick:**
1. TMR5 match hardware-triggers Type 1 conversions + the MODULE7 scan (when armed); the timer ISR (`Streaming_Defer_Interrupt`) notifies the deferred task
2. Deferred task builds the sample: T1 via ARDY-gated direct `ADCDATAx` reads; T2 from `BOARDDATA_AIN_LATEST` (written by the T2 data-ready ISRs)
3. EOS fires at full-scan completion → `MC12bADC_EosInterruptTask` reads monitoring channels (OBDiag=1 sessions and idle)
4. Software-trigger path (`MC12b_TriggerConversion`) remains for idle polling and non-HW-trigger modes

**What a sample's timestamp means (#729):** the stamp is the acquisition **trigger** instant (`baseTS + N × periodTicks` since #722), not the conversion instant. `baseTS` is a *software* read of TMR6 at TIMER_5 ISR entry, not a hardware capture at the compare match, so every stamp carries one fixed, unmeasured µs-scale session-wide offset — inter-tick spacing is exact, absolute anchoring is not. T1 channels on the ARDY-direct path are same-tick *in steady state* (see the catch-up caveat below, which applies to them too). **Cached-path channels can carry an older conversion**, for two different reasons: NQ1 Type 2 because the shared MODULE7 scan armed at tick N completes *after* the tick-N deferred task has already read `BOARDDATA_AIN_LATEST`; NQ3 AD7609 because it has no MODULE7 scan at all — `ADC_HandleAD7609Interrupt` (`firmware/src/HAL/ADC.c:64`) publishes into LATEST (`ADC.c:89`) when its BSY deferred task runs, independently of the streaming tick. In **steady state** that skew is fixed and uniform; under **deferred-task catch-up** it is not — the stamp is counter-derived while the value is read live from the one-deep slot, so a backlogged iteration can emit a value *newer* than its own stamp (#722 fixed the stamp side only). It is still the only self-consistent choice given one `Timestamp` per packet, and it matches the `ScanStaleDropped` freshness model (#557/#563: data one scan behind is *defined* as valid current-tick data). Δt between samples is exact regardless; only absolute phase alignment against an external event needs to account for it. A third, finer offset is the **intra-scan** one: Type-2 inputs convert sequentially within one scan, in ascending AN order, so input *k* at scan position *p* is captured `[p × (SAMC+16) + (SAMC+2)] × TAD7` after the trigger — every position, including the first, carries its own `(SAMC+2) × TAD7` shared-S&H acquisition aperture (it is not captured *at* the trigger the way a Type 1 input is), on top of the `(SAMC+16) × TAD7` slots the channels ahead of it consumed (#1112 round-2; round-1 had folded the aperture into position 0 only and left later positions short by that same amount). That one is deterministic and **is** reported, since **#267**, as `channels[].scan_offset_ticks` in `CONF:CAP:JSON?` (timestamp-timer ticks, the `timing.timestamp_hz` domain; 0 only for simultaneous or not-scanned channels — every scanned Type-2 channel, including the first, is nonzero). The whole-scan cache lag and the session-wide seed offset above are still neither reported nor measured — see `docs/ADC_HW_SEMANTICS.md` § "Timestamp semantics".

**Key files:**
- `services/streaming.c` — deferred task T1 direct read, session CSS rebuild, scan-bound cap term
- `HAL/ADC/MC12bADC.c` — `MC12b_ComputeScanList` / `MC12b_ApplyScanList` / `MC12b_ScanMaxFreq` / `MC12b_DrainType1Results`, `MC12b_TriggerConversion`, hardware-trigger config
- `HAL/ADC.c` — `MC12bADC_EosInterruptTask` (monitoring + idle T1 reads)
- `config/default/interrupts.c` — T2 per-channel data-ready handlers, `ADC_EOS_Handler`

**Characterization results (O3, fullscale test pattern, NoCap benchmark mode):**

Current table = **Session 24 (2026-05-28 overnight + 2× targeted retry, 400 s endurance).** Methodology change vs Session 22: where Session 22 used a fresh 10 s ceiling sweep + 60 s endurance soak, Session 24 uses 400 s endurance soaks with iterative haircut from prior-night ceilings (12.5 % per pass, repeated until zero drops). Result: **substantially more conservative** numbers than Session 22 in many cells — these are *verified-safe steady-state rates* the device sustains for 400 s+ without losing a single byte. Fresh 10 s sweeps will still find higher rates that hold short-term; treat Session 22 as "burst ceiling" and Session 24 as "soak ceiling." Source CSVs: `daqifi-python-test-suite/benchmarks/overnight_20260528_0642.csv` + `_0827_boardE8A7.csv` + `_1604_retry3.csv`. Test-suite SHA: `22302ba` on `feat/full-stats-capture`.

> **This is descriptive endurance characterization, not the firmware cap.** These soak ceilings are an empirical record of what the device sustains across many configs (incl. OBDiag variants, OBDiag here = on-board diagnostics monitoring); the rate the firmware actually *enforces* is fitted separately — see **"Streaming Frequency Capping"** below, whose **"Fit basis (normative — the zero-loss sweep subset…)"** table is the canonical 1/5/10/16-ch subset the `Streaming_TransportMaxFreq` coefficients derive from. The two use different methods (soak-with-haircut vs zero-loss sweep escalator) and so report different numbers by design. Authoritative dataset for both: `daqifi-python-test-suite/benchmarks/`.

> **⚠️ The descriptive Session-24 USB and SD throughput tables that follow pre-date #487 — measured at 200 MHz/100 MHz — and so does the separate "Fit basis" table under "Streaming Frequency Capping" further down this file.** They are historical characterization, not the enforced caps. **The ENFORCED caps HAVE been re-fit for 252 MHz** (contrary to older revisions of this note): PB transport + additive were raised (**#595/#600** — USB PB single 15000→22000 curve 120000/(1+n), SD PB single 9000→13000 curve 99000/(4+n), ISR_MAX 16000→22000); USB CSV transport was raised (**#712**); and the pure-T1 PB additive was **lowered** (**#715/#714** — the 252 MHz PB refit had over-capped pure-T1 PB, silently dropping data at cap: USB PB 1×T1 19340→15799, SD PB 1×T1 9852→7900). **Still on the 200 MHz-era fit (real remaining headroom):** the CSV *additive* grid for **nT1 >= 2** (its **single-channel** case was re-fitted by **#832**, 10589 -> 15263), JSON (`CSV×0.5` placeholder except USB/NQ1, **#529**), the WiFi PB curve, and all NQ2/NQ3 caps (legacy 200 MHz envelope by design). The authoritative, current cap dataset is `daqifi-python-test-suite/benchmarks/` (e.g. `atcap_20260723_*.csv`), not any of the in-repo tables this note covers; the enforced values live in `firmware/src/services/streaming.h` (`Streaming_AdcAdditiveCap_NQ1` / `Streaming_SdAdditiveCap_NQ1` / `Streaming_TransportMaxFreq`). Cross-check those + the `#595/#600/#712/#715` PRs before running any 252 MHz cap work.

**USB** (400 s endurance soak, KB/s from `pc_kbps`):

> **CSV voltage precision not recorded ([#1750](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1750)).** The CSV runs behind this table did not record their voltage precision (`CONFigure:VOLTage:PRECision`). At the default of 4 decimals the CSV encoder formats each value as a decimal, which costs encoder CPU and makes each row longer, so sustained CSV rates can be lower than shown. Numbers measured at 4 decimals will replace them with the next release. The Protocol Buffers rows are binary and not affected.

| Config | PB Hz | PB KB/s | CSV Hz | CSV KB/s |
|--------|----------:|--------:|----------:|--------:|
| 1×T1 OBDiag=OFF        | 16,500 | 182 | 17,000 | 256  |
| 1×T1 OBDiag=ON         | 14,500 | 159 | 14,000 | 222  |
| 1×T2                   | 14,500 | 159 | 16,000 | 250  |
| 3×T1                   | 15,000 | 224 | 13,000 | 612  |
| 3×T2                   | 15,000 | 224 | 13,000 | 613  |
| 5×T1 OBDiag=OFF        | 16,000 | 303 | 13,000 | 968  |
| 5×T1 OBDiag=ON         | 14,000 | 265 | 11,000 | 869  |
| 5×T2                   | 14,000 | 266 | 11,000 | 868  |
| 8×T2                   | 12,000 | 300 |  9,000 | 1,140 |
| 11×T2                  | 11,000 | 341 |  8,000 | 1,386 |
| 5T1+3T2 (8ch)          | 12,000 | 299 |  9,000 | 1,139 |
| 5T1+5T2 (10ch)         | 11,000 | 315 |  8,000 | 1,266 |
| 5T1+11T2 OBDiag=ON (16ch)  |  9,000 | 368 |  6,000 | 1,518 |
| 5T1+11T2 OBDiag=OFF (16ch) | 11,000 | 449 |  7,000 | 1,798 |

Best wire rate observed: **USB CSV 5T1+11T2 OBD=OFF @ 7 kHz → 1,798 KB/s**.

**SD** (400 s endurance soak, interface=2, post-format clean card):

> WiFi and SD figures in this table: do not quote, see the dated note in [NYQUIST1_PERFORMANCE_SPEC.md](NYQUIST1_PERFORMANCE_SPEC.md).

> **CSV voltage precision not recorded ([#1750](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1750)).** The CSV runs behind this table did not record their voltage precision (`CONFigure:VOLTage:PRECision`). At the default of 4 decimals the CSV encoder formats each value as a decimal, which costs encoder CPU and makes each row longer, so sustained CSV rates can be lower than shown. Numbers measured at 4 decimals will replace them with the next release. The Protocol Buffers rows are binary and not affected.

| Config | PB Hz | CSV Hz |
|--------|----------:|----------:|
| 1×T1 OBDiag=OFF        | 10,000 |  9,000 |
| 1×T1 OBDiag=ON         |  9,000 |  8,000 |
| 1×T2                   |  9,000 |  8,000 |
| 3×T1                   |  8,000 |  5,000 |
| 3×T2                   |  8,000 |  5,000 |
| 5×T1 OBDiag=OFF        |  8,000 |  4,000 |
| 5×T1 OBDiag=ON         |  7,000 |  3,000 |
| 5×T2                   |  7,000 |  3,500 |
| 8×T2                   |  6,000 |  2,500 |
| 11×T2                  |  6,000 |  1,500 |
| 5T1+3T2 (8ch)          |  6,000 |  2,000 |
| 5T1+5T2 (10ch)         |  6,000 |  1,500 |
| 5T1+11T2 OBDiag=ON (16ch)  |  5,000 |  1,000 |
| 5T1+11T2 OBDiag=OFF (16ch) |  5,000 |  1,500 |

**Why Session 24's USB cells read lower than Session 22's:** methodology, not regression — 400 s endurance + iterative haircut converges several kHz below a 10 s burst ceiling. Earlier session-by-session deltas (Sessions 18–23: jitter elimination via the #335 idle-gate, T1/T2 parity #313, SD PB recovery #312/#314, per-PR throughput-safety checks for #354/#356) are recorded in `daqifi-python-test-suite` `benchmarks/CHANGELOG.md` and the project memory files — consult those for history rather than this document.

> **⚠️ Caveat post-#541 (v3.6.0):** the T1 rows in these tables (and any pre-#541 measurement) were captured while T1 *values* froze above ~4.6 kHz — throughput numbers stand, but the streams carried stale data. The enforced caps were re-validated at-cap on the new read path (2026-06-12: USB 28/28, WiFi 18/18 cells, 120 s soaks, zero loss). WiFi and SD figures in this table: do not quote, see the dated note in [NYQUIST1_PERFORMANCE_SPEC.md](NYQUIST1_PERFORMANCE_SPEC.md).

### Voltage Output Precision

Systemwide configurable voltage precision via `StreamingRuntimeConfig.VoltagePrecision`. Applies to CSV streaming, JSON streaming, and SCPI voltage queries (`MEAS:VOLT:DC?`, `SOUR:VOLT:LEV?`).

**SCPI Commands:**
```bash
CONFigure:VOLTage:PRECision <0-10>   # Set precision
CONFigure:VOLTage:PRECision?         # Query current precision
CONFigure:VOLTage:SAVE               # Persist to NVM (survives reboot)
CONFigure:VOLTage:LOAD               # Load from NVM
```

| Value | Output | Example |
|-------|--------|---------|
| 0 | Integer millivolts | `1221` (fast path, uses `int_to_str`) |
| 4 | Volts, 4 decimal places | `1.2207` (NQ1 default, 12-bit ADC) |
| 6 | Volts, 6 decimal places | `1.220703` (NQ3 default, 18-bit AD7609) |
| 7 | Volts, 7 decimal places | `1.2207031` (NQ2 default, 24-bit AD7173) |

**Board-specific defaults** (`tBoardConfig.DefaultVoltagePrecision`): NQ1=4, NQ3=6, NQ2=7.

**NVM persistence**: Stored in `TopLevelSettings.voltagePrecision`. Saved via `CONFigure:VOLTage:SAVE`, loaded at boot from NVM.

**A board without valid saved settings starts at its board default** (#910): a
blank settings page, a damaged one, or one erased by an update. Boot puts the
default into the runtime config before the first save, because
`daqifi_settings_SaveToNvm` stores the live precision. A stored 0 is the owner's
choice and is kept; a stored value above 10 is not valid and gives the board
default, in memory only.

**Precision above the board default lowers the CSV, CSV-compact and JSON caps
(#1748).** On NQ1 the transport term was fitted at the board default (4), and
each extra decimal lengthens every row. So `Streaming_ComputeMaxFreqTermsForConfigIface`
scales that term by row(default) / row(precision), rounding down, never to 0
(`StreamingPrecisionCap.h`, which gives the row lengths byte for byte). Only the
transport term is scaled. ProtoBuffer has no formatted text, raw output mode
(`CONF:ADC:USECal 2`) prints integer codes, and the SD-writer term for CSV/JSON
is the ISR-ceiling placeholder. CSV-compact is scaled against the full-CSV row
the term was fitted on, so at 16 channels it is unchanged. NQ1, 16-channel CSV
over SD: 1,285 Hz at precision 4, 1,005 at 9, 963 at 10. A precision at or
below the default changes nothing. NQ2 and NQ3 reuse NQ1's CSV/JSON transport
curves, unmeasured on those boards, and are scaled from their own default (NQ3
6, NQ2 7), so at high precision they are under-corrected (#1759). `CONF:CAP:JSON?` publishes the scaled term
in `streaming.cap_terms.transport_hz`.

**Exact ties round half-to-even in stream text (#1748).** CSV and JSON format
values with `Util/FixedPointFmt.h`, which rounds a value exactly halfway between
two outputs to the even digit. `MEAS:VOLT:DC?` and `SOUR:VOLT:LEV?` still use
XC32 `snprintf`, which rounds such ties toward zero, so at a tie the query and
the stream can differ in the last digit (#1756).

⚠️ **Firmware up to and including v3.9.1 stored 0 when the page was missing or
damaged**: the first save ran before the runtime config existed. Two
consequences remain:

- A board that first started on such firmware holds a 0 its owner never chose,
  and keeps it. Nothing can tell that 0 from a deliberate one.
- The bootloader before v3.9.0 erases the saved settings on every in-app
  update. A board that has it therefore gets its board default, not 0, after
  each update, even if the owner had saved 0.

This changes the text outputs only: CSV and JSON streaming and the
`MEAS:VOLT:DC?` / `SOUR:VOLT:LEV?` replies go from whole millivolts to volts with
decimals. ProtoBuf carries raw ADC codes and does not use this setting. To go
back: `CONFigure:VOLTage:PRECision 0`, then `CONFigure:VOLTage:SAVE`.

**Any cap or ceiling measurement must pin
precision explicitly** — 0 takes the `int_to_str` fast path while 4 formats a
float per channel per sample, a first-order encoder cost, so an unpinned board
silently measures the cheap path (`--precision` in
`test_overnight_characterization.py`; see #832 / test-suite #233).

**Implementation:** `firmware/src/services/csv_encoder.c`, `firmware/src/services/JSON_Encoder.c`, `firmware/src/services/SCPI/SCPIInterface.h` (SCPI_ResultVoltage helper), `firmware/src/services/SCPI/SCPIADC.c`, `firmware/src/services/SCPI/SCPIDAC.c`

### Streaming Statistics & Buffer Overrun Tracking

The streaming engine tracks data loss at every stage of the pipeline. Statistics are accumulated per streaming session (cleared on `StartStreamData`, preserved after `StopStreamData`).

**SCPI Commands:**
```bash
SYSTem:STReam:STATS?       # Query all statistics
SYSTem:STReam:STATS:CLEar  # Reset all counters
```

**Response fields from `SYSTem:STReam:STATS?`:**
| Field | Type | Description |
|-------|------|-------------|
| `TotalSamplesStreamed` | uint64 | Samples successfully queued from ISR. Queued, not delivered: a host's exact delivered count is `TotalSamplesStreamed - StopDiscardedSamples` (#1390) only when BOTH hold: no `STATS:CLEar` was issued while the session streamed, and nothing was lost after queueing (`UsbDroppedBytes`, `WifiDroppedBytes`, `SdDroppedBytes` and `EncoderDroppedSamples` all 0). A dropped packet's samples stay in `TotalSamplesStreamed` and are not stop discards, and a byte count cannot be subtracted from a sample count, so with any of those nonzero the formula over-states delivery. Across a mid-stream clear only `StopDiscardedSamples <= TotalSamplesStreamed` holds: samples queued before the clear are delivered after it and are in neither field, and 256 or more clears while samples are held back can wrap the one-byte stats epoch, after which discards go uncounted until nothing is retained (an under-count, never an over-count). Deliberately unchanged, because the `TimerISRCalls` invariant and the loss percentages are defined on it. |
| `StopDiscardedSamples` | uint32 | #1390: samples queued (so already in `TotalSamplesStreamed`) and then freed unsent: by `Streaming_DrainSessionSampleQueues` (the #533 drain), at STOP or at the next START, whose drain runs before `Streaming_ClearStats` and so books them to the session that queued them; or encoded into a packet that STOP abandoned before any byte of it was written. At most one queue depth plus one packet. Only samples queued since the last `STATS:CLEar` are counted. Not loss: excluded from every loss figure, like `ScanStaleDropped`. |
| `StopDiscardedDioSamples` | uint32 | #1390: DIO samples the same drain frees unsent. Same exclusions. |
| `TotalBytesStreamed` | uint64 | Total bytes encoded (offered to outputs) |
| `QueueDroppedSamples` | uint32 | Samples lost due to pool exhaustion or full sample queue (pool defaults 1100, re-partitioned per session) |
| `UsbDroppedBytes` | uint32 | Data lost due to USB circular buffer full (16KB default; auto-balance raises it to 64KB whenever USB is active — `hasUsb` covers **USB+SD** too, which is why the auto-balance table shows 65,536 in that column as well). With USB as the only output the encoder first waits up to 10 s for room. When SD records too, with `INTerface 3` or with `INTerface 0` and SD logging on (#1425), it does not wait: the packet is dropped for USB and counted here, and the recording carries on. One exception: if STOP lands before SD could take that packet either, neither output has it, and its samples are counted in `StopDiscardedSamples` instead |
| `WifiDroppedBytes` | uint32 | Data lost due to WiFi circular buffer full (14KB default; auto-balance raises it to at least 96KB when WiFi is the only active interface — `STREAMING_WIFI_WIFI_ONLY`, #497 — and gives it the idle pool above that, up to ~156 KB at 1 channel, #1714) |
| `SdDroppedBytes` | uint32 | Data the SD path could not take. **There is no fixed retry count** — an earlier revision of this row said "3 retries", which matches nothing on this path (the SD manager's only retry constants are `SD_MOUNT_MAX_RETRIES` 10 and `SD_UNMOUNT_MAX_RETRIES` 40, neither governing writes; other subsystems have their own — `SCPI_WRITE_MAX_RETRIES`, `SPI_RETRY_COUNT` — none of them 3). The two real paths differ: **multi-output** (USB+SD) counts a short write **immediately, with no retry at all** (`streaming.c` — `LOG_E_SESSION "SD buffer overflow (multi-output no-retry)"`), which is deliberate so a stalled SD cannot block USB (#534/#536); **SD-only** goes through `Streaming_WriteWithRetry`, which spins, then backs off on `vTaskDelay(1)` up to `STREAM_WRITE_TIMEOUT_MS` (10 s) before counting. It no longer carries a split-file rotation strand: #823 made that visible here and **#824 eliminated it** by writing each file's header at open instead of through the ring (see "SD Card File Splitting" in `docs/SD_SUBSYSTEM.md`). The **stop-time** drain (`UNMOUNT_DISK`) is also counted now: it was the surviving twin of the #838 fix — the *rotation* drain's failure exits already called `Streaming_ReportSdDiscard()` before clearing, but the stop-time drain's identically-shaped exits (`sd_card_manager.c` "Error flushing pending write before unmount" and "Error draining buffer before unmount") logged once and zeroed the length with no report. **#915 closed this gap**: both stop-time exits now report their in-flight chunk the same way, and — because a write failure or an exhausted bounded-retry loop can also leave bytes the drain never got to extract from the ring at all — the `UNMOUNT_DISK` case additionally snapshots and reports any circular-buffer remainder after both drain loops, gated on either loop having logged an error or exhausted its retry bound (a clean drain leaves the ring empty and reports nothing). **#1445** added the bytes a closed file never got onto the card: those written since its last sync that worked, which a lost card takes with it (see "Those bytes are counted" in `docs/SD_SUBSYSTEM.md`). |
| `EncoderFailures` | uint32 | Encoding attempts that returned 0 bytes with data available — the event only; it implies nothing about how many samples that call consumed (#970) |
| `EncoderDroppedSamples` | uint32 | Samples an encoder consumed from a queue and then failed to emit (a real loss). Since #970 it is booked by the encoder that destroyed the sample (`Streaming_ReportEncoderSampleLoss()`), not inferred from a zero-byte return — so it no longer counts still-queued samples that a later call re-encodes successfully. Reads 0 in sessions where nothing was actually destroyed, including sustained encoder-buffer-full conditions. All three encoders report. `Json_Encode` from its oversize-sample drop arm; `csv_Encode` from its row-eviction arm (#1200 — this line previously said `csv_Encode` "destroys nothing on any zero-return path", which was stale from the moment #970/#991 added that booking); `Nanopb_EncodeStreamingFast` from both paths that destroy an already-popped sample (the AIN-message encode failure and the standalone-DIO fallback). The unit is **samples, i.e. popped queue entries** — not rows or messages — so a discarded row carrying both an AIN and a DIO entry books **two**. #1200 brought `csv_Encode` into line: it booked one per row and so under-reported exactly that case. The protobuf AIN path can return a non-zero byte count while booking a loss, so this counter can move while `EncoderFailures` does not — do not treat the two as paired. |
| `TimerISRCalls` | uint64 | Actual streaming timer ISR entry count this session (#265). Invariant: `TimerISRCalls == TotalSamplesStreamed + QueueDroppedSamples`. |
| `EosOverruns` | uint32 | EOS notifications coalesced (>1 per wake) (#295). Task-behind-but-fresh — NOT a loss (excluded from loss total). |
| `CatchUpSamples` | uint32 | #735: iterations that began with another tick already pending, i.e. the deferred task was catching up. Those iterations may emit a value belonging to a LATER tick than their stamp — the stamp is counter-derived (#722) but the value is read live from the one-deep `BOARDDATA_AIN_LATEST` slot, which the priority-1 ADC ISRs keep overwriting during a backlog drain. An upper bound (a backlog makes the skew possible, not certain). **NOT a loss** — the sample is streamed and its value is real — so it is excluded from the loss total, like `EosOverruns`. `ScanStaleDropped` does not cover this: that fires when a scan fails to *complete*, and during catch-up the scan completes normally. **Measured 0 at the enforced cap for 1×T1, 5×T1, 11×T2, 16ch CSV and 16ch PB (2026-08-21); it becomes non-zero only well past cap under NOCAP, and even there stays under 0.1% while `QueueDroppedSamples` dominates.** So at any rate the firmware accepts, the value↔stamp association is not skewed. **Corrected by #1723:** those runs were short and the host read continuously. Before the #1723 fix, a long USB staging copy inside a critical section (1.27 ms for 57 KB after a host read pause) made it non-zero at cap: 3 in one 30-minute CSV 5×T1 run at 8533 Hz, 10 after three 2 s pauses. |
| `TimerTicksLost` | uint32 | #1723: period matches of the streaming timer that got no ISR of their own. The timer interrupt is one flag, so while interrupts stay masked for longer than a sample period, a second match lands on the still-pending flag and the two share ONE ISR. That sample is never taken. Since **#1726** the stamps place the loss: the timer ISR records the dispatch after the gap with its lost count, and the deferred task adds it to a per-session offset when it reaches that dispatch, so stamps are `base + (tickIndex + lost so far) × period`. The stream shows one step of lost + 1 periods at the gap and every later stamp is on the true schedule (before #1726 every later stamp was early by the lost count). **The first sample after a gap can carry values that are older by up to the length of the gap**: data that reaches the deferred task one dispatch behind (software-triggered modules such as the AD7609, and the Type-2 scan via LATEST) was converted before the gap. Whether a Type-1 channel's value is the newest match's depends on the ADC overwriting an unread result, which the FRM does not state (inference). From the second sample after the gap on, every path is on schedule. Consequence: for a stream with no queue or encoder drops, the extra periods between consecutive stamps add up to exactly `TimerTicksLost`. Counted in the timer ISR: each entry takes TMR6 (the free-running timestamp counter) minus the streaming timer's own count, which is the newest period match, and rounds its distance from the last match accounted for to whole periods (`TimerLostTicksStep`). No other field sees it: `TimerISRCalls == TotalSamplesStreamed + QueueDroppedSamples` holds by construction. **Not in `SampleLossPercent`**, so a client judging a session lossless must check it too. Expected 0. Cleared with the other stats. |
| `ScanStaleDropped` | uint32 | #557/#563 (NQ1, v3.6.2+): ticks where the shared MODULE7 scan was armed but its EOS had not fired since the prior trigger → that tick streamed **frozen** (stale) data. Counted as a genuine dropped sample (its post-grace subset, `ScanStaleDroppedSteady` below, folds into the session-end summary's loss total, unlike `EosOverruns`), lifetime raw value unchanged by grace. Reads ~0 with the cap in place; the freeze-aware leak detector behind the NQ1 additive cap. **Counts the scan, not the user's data (#1319):** with OBDiag=1 the scan is armed for the monitoring channels even in a T1-only session, and above the scan-busy bound it never completes, so this reads ~`TimerISRCalls` while every user sample streams fresh (E: 5×T1, benchmark 1, 30 kHz: `ScanStaleDropped` 89449 of 89450 ticks, 51513 samples streamed; the same run with OBDiag=0 reads 0). Whether those ticks are *loss* is decided by the Steady counter below. |
| `ScanStaleDroppedSteady` | uint32 | #1018: post-grace subset of `ScanStaleDropped` above — increments beside the raw counter (in the same TIMER_5 ISR) only once the startup grace window (`SYSTem:STReam:LOSS:GRACe`, default 3 s) has expired. This, not the raw counter, is the term the session-end `LOG_E` summary's "(all post-grace)" total actually uses — before #1018 the raw counter leaked into that total, so a scan freeze entirely inside the grace window was mislabeled as post-grace loss. **Since #1319 it also requires an enabled USER channel on the shared scan** (T2); a monitoring-only scan (T1-only, OBDiag=1) freezes no streamed sample, so it stays 0 here while the raw counter climbs. The session-end summary additionally caps the queue-dropped + scan-stale pair at the ticks attempted (`TotalSamplesStreamed + QueueDroppedSamples`): both are counted in ticks, a stale tick may also be queue-dropped, and the overlap is not recorded, so their uncapped sum could exceed 100% (E: `lost 127444/89494 (142%)`). The encoder and DIO terms are added after the cap and never reduced by it, because they count queue entries rather than ticks (an evicted AIN+DIO row is 2). Neither the summary nor `SampleLossPercent` is changed in format; `SampleLossPercent` still excludes scan-stale ticks by design (#557), so on a T2 session that freezes the two can differ. |
| `SampleLossPercent` | uint32 | `QueueDroppedSamples / (Total + Dropped) * 100` |
| `SampleLossPPM` | uint32 | #1249: `QueueDroppedSamples / (Total + Dropped) * 1,000,000`. The same ratio as `SampleLossPercent` at 10,000x the resolution: that field is a truncating integer percent, so every loss below 1% reads exactly `0` (up to ~5,700 dropped samples on a 120 s run at 4681 Hz). Read this field, not the percent, for sub-1% loss. 10,000 = 1%. |
| `ByteLossPercent` | uint32 | `(USB + WiFi + SD dropped) / TotalBytesStreamed * 100` |
| `WindowLossPercent` | uint32 | Sliding-window sample loss % (0-100), updated every N samples; set to 100 at stop when no shared scan ever completed in the session (#1301: nothing streamed, every tick was a dry tick) |
| `MidStreamRefusals` | uint32 | #1353: commands refused with `-221` by the mid-stream command gate (`SCPI_DispatchEnter`) since the last clear, both transports. Only the first refusal of a session is logged (`SYSTem:LOG?`); this counts all of them. Cleared by `STATS:CLEar` and when a session arms (`Streaming_Start`). A command arriving in START's own pre-arm window IS refused (the start claim counts as live), but the arm-time clear zeroes that count, so it does not appear here |
| `SdRingFillMaxBytes` | uint32 | #1621: most bytes the SD circular ring held this session, including a refused add (the ring at its fullest). Cleared by `STATS:CLEar` (allowed mid-stream: the clear takes no lock) and at each session arm (START, `THRoughput`, `WIFI:FINd?`), after the previous session stops. `SD:BENCHmark` is not a session: it stops all three SD ring fields from recording until the next session arm or `STATS:CLEar`, so a benchmark after STOP, and the draining of its data after it returns, leave the last session's values |
| `SdRingMinFreeBytes` | int32 | #1621: the SD ring's free space at that high-water mark; `-1` until a write reached the ring. Near 0 in a session that lost SD data |
| `SdRingDrainWaitMaxMs` | uint32 | #1621: longest gap between SD ring drains while a full 512-byte sector was buffered (`f_write`, `f_sync`, a split's close and open, scheduling); `SdWriteMaxLatencyMs` is one `disk_write`. A remount after a failed write discards the ring and shows only in `SdDroppedBytes` |
| `UsbRingMinFreeBytes` | int32 | #1641: the USB write ring's least free space a stream write found this session (an add refused for space included); `-1` until a stream write reached the ring. Headroom, not loss: a host read pause the ring rode out reads low with `UsbDroppedBytes` 0. SCPI replies on USB share the ring, so space they hold shows at the next stream write, but they are not measured themselves: the value freezes when the stream stops, and a reply after STOP (or an `SD:GET` into the idle-sized ring) does not move it. Cleared with the SD ring fields. Printed last, so no earlier line moved |
| `ReadLoopMaxNs` | uint64 | #251: longest single tick of the per-channel read loop in `_Streaming_Deferred_Interrupt_Task`, in ns. **Wall time**, so an interrupt that preempts the loop is counted inside it: this is the worst tick seen, not the loop's own worst case. Present only in a `READ_LOOP_PROFILE` build (the default); `-DREAD_LOOP_PROFILE=0` removes both `ReadLoop*` fields. |
| `ReadLoopMeanNs` | uint64 | #251: mean per-tick time of that loop in ns, over every tick that reached it since the last clear. Divide by the enabled channel count for a per-channel figure (the ADC-side term of the NQ1 cap, which `streaming.h` states in the same unit), and compare T1-only against T2-only configs to separate the ARDY-direct branch from the LATEST-cache branch. Integer ns, not µs, because a one-channel loop is under a microsecond. Resolution is one core-timer count, 1e9 / (SYSCLK/2): 7.94 ns on the 252 MHz build. The conversion assumes the clock the build targets. |

**Distinguishing failure modes** with the ISR counter (#265):
- `TimerISRCalls < freq × duration` → timer is rate-limited (PIC32MZ ~90 kHz hardware ceiling)
- `TimerISRCalls == TotalSamples + QueueDropped` → every ISR is accounted for; nothing lost between ISR and deferred task (should always hold)
- `QueueDroppedSamples > 0` → sample pool exhausted (encoder/output too slow for the rate the timer is firing)
  - A dropped tick still starts that tick's conversions (#1651), so the first sample delivered after a stall is one period old, the normal cached-path lag. Before #1651 a dropped tick skipped the trigger, and on a software-triggered module (the AD7609 on NQ2/NQ3) the first sample after a stall carried the last conversion from before it under a fresh timestamp.
  - A dropped tick does **not** drive and read the digital port. It has no set to keep the reading in, and the walk over every channel made a dropped tick cost about as much priority-9 time as a delivered one. An exhausted pool then stopped freeing the CPU the encoder needed to drain it: with a shared-scan input at a high no-cap rate the board streamed almost nothing and stopped answering USB and WiFi until the stream stopped (3.11.0 candidates). An output written over SCPI still reaches the pin at once, from its SCPI handler, and the next delivered tick reads the port for its own set.
- `UsbDroppedBytes / SdDroppedBytes > 0` → encoder is fine but transport can't keep up

**One byte-drop cause is NOT back-pressure (#1021).** A `*DroppedBytes` rise
whose `SYST:LOG?` carries `packet <n> B exceeds smallest active ring <m> B`
means the encoded packet was **larger than the ring's total capacity**, not that
the ring was momentarily full: the transport writes are all-or-nothing against
`CircularBuf_NumBytesFree()`, whose maximum is the ring's `buf_size`, so such a
write fails identically on an empty ring and there is no rate at which it starts
succeeding. It is reachable because all three encoders fill whatever room they
are handed and the first encode of a wake is handed the **whole** encoder buffer
(that is deliberate — it is what lets `JSON_Encoder.c` recognise a sample that
fits no buffer at all, #164/#961), while the smallest *legal* ring is smaller
than the default encoder buffer: `STREAMING_WIFI_MIN` 1,400 and
`STREAMING_SD_CIRCULAR_MIN` 4,096 against 8,192. So it needs a queue backlog
plus a hand-set `SYSTem:MEMory:{WIFI,SD}:BUFfer` near its floor, not an exotic
channel count. Before #1021 each such packet also cost the full
`STREAM_WRITE_TIMEOUT_MS` (10 s) of retrying with the encoder task blocked, so
the queue behind it overflowed and the visible loss was mostly
`QueueDroppedSamples` from the stall rather than the packet itself; the packet
is now dropped immediately and the counters reflect only it. **Remedy:** raise
the named interface's buffer, or lower `SYSTem:MEMory:ENCoder:BUFfer` below it.

**Protobuf no longer builds such a packet (#1568, protobuf part).** The
protobuf encode is bounded by the smallest active ring's capacity whenever that
capacity is at least `STREAMING_BATCH_MIN_ROOM` (1,024 B) and below the room
it would otherwise get, so a protobuf backlog is cut at whole messages and the
rest stays queued for the next wake rather than being dropped whole. The
full-buffer first encode is kept for **CSV and JSON**, whose "this row fits no
buffer" test needs it; for them the paragraph above still applies, and #1568
stays open on them. A session that **streams the digital port** is bounded
like any other: each tick's digital sample rides in its own sample set (#1570),
so a backlog cut over several calls cannot separate a set from its digital
value. The full buffer is kept for a
session that **writes the SD ring** (SD, USB+SD, or SD logging beside USB): the SD manager drains whole
512 B sectors only, and an iteration that finds under 128 B free in the SD ring
sheds its batch, so splitting a backlog that one write used to hold could strand
a sub-sector tail or shed the remainder. #1568 stays open there too.

**The digital port rides in the sample set (#1570).** When a session starts with `DIO:PORt:ENAble 1` (and is not a PIPELINE benchmark), each analog sample set carries one more `uint32` after its analog values: the tick's digital sample, valid-pin mask in the high 16 bits and pin values in the low 16 (`AInSample_DioSlot`, `AInSample_PackDio`). The deferred task drives and reads the port and writes that slot **before** the set is queued, so a tick is delivered whole or lost whole. The flag (`Streaming_DioInSet`) is frozen by each start path after the quiesce, from `Streaming_SessionLogsDio`; it sizes the pool's stride (`AInSampleList_StreamElementSize`), and the SD header's `digital_port_logged` reads it too, so the header and the layout cannot disagree. All three encoders read the digital value out of the set they are encoding: PB puts it in the set's message, CSV in the set's row, and JSON in the set's object (`"di"`, aged 0). When a set has no valid analog channel, PB sends the digital sample as a message of its own and JSON as an object of its own, each stamped with the set's stamp. There is no digital queue any more. Before #1570 a separate 256-entry digital queue overflowed under backpressure while the 1100-entry set queue did not, and the CSV encoder, which paired the two queues by position, then wrote rows whose digital value belonged to another tick. An encoder that drops a set books it as **two** samples in `EncoderDroppedSamples` when the set carried a digital value. `DioDroppedSamples` and `DioDroppedSamplesSteady` stay in `SYSTem:STReam:STATS?` for clients that read them, and always read 0.

**Thread safety:** `TotalSamplesStreamed`, `TotalBytesStreamed`, and `TimerISRCalls` are 64-bit counters (safe for million-year sessions). The first two are protected by `taskENTER_CRITICAL`/`taskEXIT_CRITICAL` on each increment and during snapshot reads. Drop counters remain 32-bit (atomic on PIC32MZ). `TimerISRCalls` lives in a separate `static volatile uint64_t gTimerISRCalls` global, incremented in true ISR context (TIMER_5 — the 32-bit TMR4/5 streaming-timer pair's vector, priority 3, ≤ max-syscall 4) by a single writer (no critical section needed because same-source can't preempt itself); the snapshot read uses `taskENTER_CRITICAL` which raises the syscall priority above the kernel-managed ISR threshold and blocks the timer, making the non-atomic 64-bit read coherent.

**Session-end logging:** When streaming stops, if any data was lost during the session, a `LOG_E` summary is automatically written. Retrieve via `SYST:LOG?`.

It is **four lines, not one** (#1055, #1233): a headline with the loss total and percentage, then the per-interface **bytes** lost, then the **samples** lost in the encoder and DIO stages, then `encFail`, which counts encoder events: any drops among them are already in the samples line. As a single line its worst case was 212 bytes against Logger's 125-byte content ceiling, and Logger truncates the TAIL — so the breakdown and the `(all post-grace)` qualifier were exactly what an operator lost. Each line repeats `(post-grace)` because they are separate records and any one may be seen alone; a steady-counter number read as a total is a misleading number. `eos` (ADC-register staleness) is reported on the **headline**, labelled `not lost`, because it is deliberately EXCLUDED from the loss total and percentage — it was previously printed under the “samples lost” heading, contradicting the arithmetic. The headline total and percentage stop **before output** and say so (#1533): data dropped on the way out to USB, WiFi or the SD card is counted only in bytes, on the second line (`bytes lost in output`). A headline of `lost 0/N samples (0%) before output` therefore does not mean that the recording is complete.

#982: the summary is computed and printed by `Streaming_EmitSessionSummary()`, not inline in `Streaming_Stop()` — it is deferred until after the stop-time SD teardown (`UNMOUNT_DISK`) has had a chance to report its own loss, so the summary covers stop-time SD drain loss instead of printing one step too early to see it. ⚠️ An earlier revision of this paragraph then described the r1/r2 mechanism and was left in place after r3 replaced it, directly above the paragraph that describes the replacement: it said the deferral used a *pending flag* and that the hazard was `SYST:STR:STATS:CLEar` "landing between" the flag's test-and-clear and the counter snapshot, zeroing the counters after the flag was consumed. That race no longer exists and cannot be reconstructed — **r3 moved the snapshot to stop time**, so the emitter consumes a record rather than re-reading live counters, and `STATS:CLEar` touches only the live counters. See the next paragraph for what actually holds.

**The data is a per-session RECORD, not the live counters** (#1055 r3/r4). `Streaming_Stop()` snapshots the counters into it and marks it pending in ONE critical section; `Streaming_CountSdDrop()` — the single funnel every SD-drop path passes through — ADDS into it; whoever emits consumes it exactly once. So `SYST:STR:STATS:CLEar` cannot reach a session's data (it touches only the live counters), and **ownership stops mattering**: there is one record and one consumer.

**The SD-teardown hold** (#1055 r4/r6/r7) stops the record being consumed while an SD teardown may still have discards to add. Three properties, and each of the three was a separate round because each earlier version failed on its own:

- **It is released by OBSERVING** `sd_card_manager_IsIdle()`, not by being told, so it needs no hook in the SD manager. ⚠️ Earlier revisions of this file called it `sdTeardownPending` — **no such symbol has ever existed**; it was a design name from the r3 verdict. The state is `gSessionRecordSdHold` plus `gSessionRecordHoldSince` in `streaming.c`.
- **It is set only for a session that actually logged to SD**, from the `gSdExpectedThisSession` latch START computes (`enable && mode == WRITE && iface != WiFi`). ⚠️ An earlier revision said the hold **"needs no special case for a non-SD session"** because the manager would already be idle. That is **false and it caused a bug**: `sd_card_manager_IsIdle()` is true for IDLE and INIT *only*, so a manager parked in DEINIT after a power-down plus `SD:ENA 0` is not idle, and an unconditional hold withheld the summary **forever** (r6). r7 then narrowed the predicate again — r6 keyed it on `ActiveInterface == SD || UsbAndSd`, which **misses `STR:INT 0` (USB) with SD enabled and a filename**, a session that does log to SD and so does need the hold.
- **It is BOUNDED** at `STREAMING_SD_HOLD_MAX_MS` (**5 s**, equal to `SCPI_PerformStreamingStop()`'s own SD-idle wait so the poll is never less patient than the wait before it). On expiry the record is emitted anyway with **one extra line** — `"Stream end (post-grace): SD teardown incomplete after %u ms; SD discards not included"` — which prints **outside** the `hadDrops` gate, because an unfinished teardown makes "no drops" unobserved rather than established. The predicate decides *whether* to wait; only the bound guarantees the wait *ends*, which is why both exist.

**There are no forced flushes.** `Streaming_FlushOwedSessionSummary()` was removed in r6: forcing consumed the record mid-drain, so a teardown still calling `Streaming_ReportSdDiscard()` wrote into a record nobody was waiting on and the loss was never printed *or* flagged. Every terminating path emits; the list is the contract, and a path that only flags is a path whose summary may never print:

| caller | when |
|---|---|
| `app_SDCardTask()` | **the one that actually emits most sessions' summary** (r5). Polls the unforced emitter every loop iteration — 1 ms in `APP_SD_STATE_PROCESS` — so a teardown that outlives every stop caller still gets its summary, after the drain. This is the loop whose own progress *is* the teardown. `streaming.c` has no periodic path that survives a stop: `streaming_Task` blocks on `ulTaskNotifyTake(portMAX_DELAY)` and its only notifier is in the ISR-driven sampling chain, so a poll there would be dead code |
| `SCPI_PerformStreamingStop()` | after its bounded SD-idle wait, **un-forced**. Declining to consume while the hold is set is precisely what lets a concurrent stop defer to this one, so the teardown's discards are included (#1055 r4) |
| `SCPI_StartFailedAfterStop()` | **un-forced** (r6; it was forced in r4–r5). The single named exit for all THIRTEEN error returns `SCPI_StartStreamingClaimed` has after it tears the previous session down. A host pin fails the build if a bare `return SCPI_RES_ERR;` reappears after that teardown. The r4 rationale for forcing — that `Streaming_Start()`'s backstop only runs on a SUCCESSFUL start — is obsolete rather than merely outweighed, because the poll above reaches this path too |
| `streaming_Task()` | the #397 all-transports-down auto-stop **no longer emits at all** (r6). It used to force, and the comment there still claimed immediate emission one round after the call was deleted. `Streaming_Stop()` leaves the record pending and the poll consumes it — which also retires this path's old accepted cost of undercounting a stop-time drain |
| `SCPI_RunThroughputBenchClaimed()`, `FindMeasureStep()` ×2 | the `SYST:STR:THRoughput` and `SYST:STR:WIFI:FINd?` teardowns, **un-forced**. They never arm SD logging, so the latch is false and they raise **no hold of their own** — no special case needed. ⚠️ Not the same as "they never wait": `hold` is read from whatever record is PENDING, so one of these teardowns arriving while an earlier USB+SD session's record is still held defers to the drain, correctly — an earlier revision's "no hold is ever set" was over-strong. ⚠️ An earlier revision justified this with "the manager is already idle and the hold releases on the first attempt", which is the same refuted claim as the r6 bug above: the right reason is that the hold is never raised, not that it releases |
| `Streaming_Start()` | the backstop, read before `Streaming_ClearStats()`. The **only** caller that does not wait, because it is about to wipe the record — waiting would lose the previous summary rather than delay it. Its parameter is named `recordDying`, not `force`, because it skips the WAITING and not the LABEL: an early consume still prints the incomplete-teardown line |

**Implementation:** `firmware/src/services/streaming.c` (StreamingStats struct), `firmware/src/services/SCPI/SCPIInterface.c` (SCPI callbacks)

### SCPI Status Registers (OPER & QUES)

The firmware populates the IEEE 488.2 `STATus:OPERation` and `STATus:QUEStionable` condition registers to reflect real-time device state during streaming.

**SCPI Commands:**
```bash
STATus:OPERation:CONDition?      # Current OPER condition bits (non-destructive)
STATus:OPERation?                # OPER event register (latched, clears on read)
STATus:OPERation:ENABle <mask>   # Set OPER event enable mask
STATus:OPERation:ENABle?         # Query OPER event enable mask

STATus:QUEStionable:CONDition?   # Current QUES condition bits (non-destructive)
STATus:QUEStionable?             # QUES event register (latched, clears on read)
STATus:QUEStionable:ENABle <mask>  # Set QUES event enable mask
STATus:QUEStionable:ENABle?      # Query QUES event enable mask

STATus:PRESet                    # Reset enable masks to default
```

**OPERation Condition Register Bits:**
| Bit | Value | Name | Description |
|-----|-------|------|-------------|
| 4   | 16    | Measuring | Streaming/measuring is active |
| 10  | 1024  | SD Logging | SD card logging is active |

Set on `StartStreamData`, cleared on `StopStreamData`.

**QUEStionable Condition Register Bits:**
| Bit | Value | Name | Description |
|-----|-------|------|-------------|
| 4   | 16    | Data Loss | Windowed sample loss >= 5% |
| 8   | 256   | USB Overflow | USB circular buffer overflow detected |
| 9   | 512   | WiFi Overflow | WiFi circular buffer overflow detected |
| 10  | 1024  | SD Overflow | SD write failure detected |
| 11  | 2048  | Encoder Fail | Encoder returned 0 bytes with data available |
| 12  | 4096  | Transport Down | All configured transports unhealthy >grace; streaming auto-stopped (#397). WiFi counts as healthy only while associated **and** a TCP client holds the slot, so a client that vanishes without a stop ends the session after the grace window (#1072). `INTerface 0` with SD logging on counts the card too, as `INTerface 3` does: with the USB cable pulled the recording goes on (#1425), until a STOP, until no file can be opened on the card for the grace time, or until the battery is low (details and one exception below). Cleared on next start. Grace tunable via `SYST:STR:CONSumer:GRACe <sec>` (5..300, default 60). LOG_E line `Streaming: all configured transports down >Ns — auto-stop` captures the stop reason. |

**How a recording ends once the USB cable is out** (#1425; `INTerface 0` with SD logging on, or `INTerface 3`):
- **STOP**, over USB after plugging in again or over WiFi: the file is closed as always.
- **Card error or full card:** the SD task unmounts the card and closes the file at once, then tries to go on in the next part. If no part can be opened for the grace time, the session stops (bit 12). Not so when `SD:FILE` allowed overwriting (`,1`) and the card is full: each retry opens the same empty part again, which counts as a working card, so the session goes on until a STOP or a low battery. What was recorded before that is closed and kept.
- **Battery low:** below 5 %, or when the charger reports the battery under 3.0 V (REG08 `VSYS_STAT`), the power task stops the stream and waits up to 10 s for the file to be closed before it turns the rails off (`Power_FinishStreamingBeforeRailsOff`). With `OBDiag 0` the battery percentage is not updated during a stream, so only the 3.0 V signal, read every second, ends it; while it is set, an old percentage does not bring the rails back. Below 15 % the 5 V and 10 V rails go off first (`POWERED_UP_EXT_DOWN`); the recording goes on.

**A low battery ends a recording** (#1556): below 5 %, or when the charger reports the battery under 3.0 V (REG08 `VSYS_STAT`), the power task stops the stream and waits up to 10 s for the file to be closed before it turns the rails off (`Power_FinishStreamingBeforeRailsOff`). With `OBDiag 0` the battery percentage is not updated during a stream, so only the 3.0 V signal, read every second, ends it; while it is set, an old percentage does not bring the rails back. The 5 V and 10 V rails go off first, below 15 % or on that signal (`POWERED_UP_EXT_DOWN`), and the signal is read again without their load, so one dip does not shut the board down.

QUES bits are set in real-time during streaming and cleared when streaming stops. The QUES CONDition register reflects the *current* health; the QUES EVENt register latches transitions (clears on read).

**Windowed Data Flow Tracking:**
The `Data Loss` QUES bit (bit 4) uses a sliding double-buffer window to evaluate pipeline health independently of sample rate. Window size defaults to `clamp(frequency * 2, 20, 10000)` sample periods (~2 seconds of history). If the configured threshold percentage of samples in the window were dropped, the bit is set. The current window loss percentage is also reported as `WindowLossPercent` in `SYST:STR:STATS?`.

**Flow Window Configuration:**
```bash
SYSTem:STReam:LOSS:THREshold <pct>   # Set loss threshold 1-100% (default 5)
SYSTem:STReam:LOSS:THREshold?        # Query current threshold
SYSTem:STReam:LOSS:WINDow <samples>  # Set window size (0=auto, 20-10000=explicit)
SYSTem:STReam:LOSS:WINDow?           # Query current override (0=auto)
```

- **Threshold** takes effect immediately (next flow window check). Lower values (1-2%) for precision measurement; higher values (10-20%) for best-effort monitoring or noisy transports.
- **Window size** takes effect at next streaming start. Larger windows smooth out bursty loss; smaller windows detect faults faster. Auto mode (`0`) scales with frequency.
- Both settings survive across streaming sessions but reset to defaults on device reboot.

**Implementation:** `firmware/src/services/streaming.c` (gQuesBits, flow window), `firmware/src/services/SCPI/SCPIInterface.c` (OPER/QUES helpers, sync)

### Streaming Frequency Capping

The firmware computes a maximum safe streaming frequency as a `min()` of an **ADC/scan** term and a **per-interface/per-format TRANSPORT** term. Since #524 the cap is a **HARD limit**: `SYST:STR:START <freq>` above the cap is **rejected** with SCPI `-222` plus a `LOG_E` detail line stating the achievable max — the rate is never silently changed. Clients pre-validate against `current_max_rate_hz` (`CONF:CAP:JSON?` — equals this cap) or handle the error. Mid-stream `CONF:ADC:CHANnel` / `OBDiag` / `SAMC` are likewise **rejected** (#116/#541). `SYST:STR:BENCHmark 1/2` bypasses the cap — bench use only.

**The ADC/scan term is board-variant-specific (#563/#557):**
- **NQ1** (v3.6.2+): a fitted **freeze-aware additive model** `Streaming_AdcAdditiveCap_NQ1(nT1, nT2user, nMon, isPB, isJson, voltagePrecision)` (streaming.h), min()'d **only** with the SAMC-dependent **scan-busy** bound `MC12b_HardwareScanMaxFreq()` (the real FRM-documented **#539** limit). This **replaced** the old EOS-rate (10,400 Hz) / event-rate (60,000 ev/s) / tick-budget / `MC12b_ScanMaxFreq` terms: those old sweeps were **drop-blind** (counted frozen scanned data as clean → inflated T2 ceilings). The additive model was fitted to the 2026-06-22 freeze-aware sweep (the first to count `ScanStaleDropped` as loss) with a safe never-over margin (PB ×0.88, CSV ×0.80) and revalidated at-cap (see `validate_557_additive_cap.py` + `benchmarks/557_additive_cap/`). The former "USB-fatal" rationale for the EOS/event caps was the **#525** EOS-task `vsnprintf` overflow, re-tested **gone** on v3.6.1 (#557) — never a silicon limit.
- **NQ2/NQ3** (AD7609 — no MODULE7 scan): the legacy `min(ISR_MAX 16000, 55000/type1Count, 110000/(6+totalEnabled), MC12b_ScanMaxFreq)` formula, which still carries the (conservative, placeholder) EOS/event terms pending a per-variant headroom review.

**Effective limit (NQ1):** `min(Streaming_AdcAdditiveCap_NQ1(nT1, nT2user, nMon, isPB, isJson, voltagePrecision), MC12b_HardwareScanMaxFreq(scanCount) [only when a scan is armed], TransportMax(interface, encoding, n) [scaled for precision, #1748])`, where `n` is the enabled analog channels, or 1 for a digital-only session (#1653)

**A USB stream that also logs to SD is capped for the log too (#1628).** START logs to SD on any non-WiFi interface when `SD:ENAble 1` and a file name is set (`Streaming_SdLoggingFor`, the one predicate START and the cap share). `INTerface 0` with the log on is the USB+SD workload (same buffer partition, same encoder path, same SD writes), so it takes the USB+SD transport curve (`Streaming_SessionTransportMaxFreq`), the one curve measured on that workload (#719), and `INTerface 0` + log and `INTerface 3` get one cap. On NQ1 the SD writer-vs-scan term `Streaming_SdAdditiveCap_NQ1` (#574) now applies to every session with at least one analog channel that writes the log: SD, and USB or USB+SD with logging on (`Streaming_SdAdditiveApplies`). A digital-only session (no analog channel, digital port on) gets the term at nT1 = 1 since #1653; see the next paragraph. For `INTerface 3` that lowers some scan-armed ProtoBuf cells to the SD writer's measured ceiling; it is never-over by argument (the same writer task, plus a USB stream's load), not by a USB+SD measurement. The SD interface's own CSV/JSON curves are not used for USB + log: they were pulled down by many-channel SD-only soaks and sit far under rates measured clean on USB+SD at low channel counts (CSV 2 ch: 2,571 Hz against 7,500 Hz validated). Before #1628 only the USB terms applied to `INTerface 0` + log: at 5 channels of CSV it was admitted at 5,978 Hz and the log dropped about three quarters of its data while the USB side stayed clean. The cap there is now 3,000 Hz (`15000/5`), under the 3,475 Hz measured clean. SD-only and WiFi caps are unchanged by this rule (#1653 below lowers them for a digital-only session).

**A digital-only session is capped as one channel (#1653).** With no analog channel and the digital port on, the cap computation counted 0 channels, which the transport term reads as no bound, and the SD writer term never ran, so every interface admitted the legacy 16,000 Hz (8,788 with OBDiag on). On the bench, SD protobuf at 16,000 Hz lost 26.5 MB in 120 s and USB+SD CSV at 8,788 Hz lost 2.7 MB. `Streaming_CapChannelCount` now counts such a session as one channel for the transport term and, on NQ1, the SD writer term (nT1 = 1; with OBDiag on, the armed cell). A digital set is about one analog set in bytes, so the interface's measured 1-channel cell is its nearest basis. The ADC slot keeps the legacy and scan bounds (a digital set does no ADC work), and the precision scaling keeps the analog count (no voltage text). NQ1 caps, OBDiag off / on: USB protobuf and CSV 16,000 / 8,788 (unchanged), USB JSON 6,021; WiFi protobuf 8,000, CSV 4,675, JSON 2,337; SD protobuf 7,900 / 6,061, CSV 7,500, JSON 3,750; USB+SD (or USB with the log) protobuf 7,900 / 6,061, CSV 6,500, JSON 3,250. SD JSON at 3,750 and USB+SD CSV at 6,500 were run clean on the bench (120 s, OBDiag on); the other cells are the 1-channel cells' own measured bases, not digital-only measurements. NQ2/NQ3 get their own 1-channel transport term and no SD writer term. `tests/host/check_1653_digital_only_cap.py` pins the table.

The last two additive arguments are **#832** and both exist to keep a raise
inside the conditions it was measured under. `isJson` excludes JSON from the
pure-T1 CSV refit — it shares that branch and is *additive-bound* at USB 1ch,
so a CSV-measured raise would silently lift JSON's cap. JSON now has its own
precision-4 basis (**#920**, 2026-09-15): two JSON-only branches sit ahead of
the shared `else` — pure-T1 at 1 channel (8602 Hz, was 10589, set at 93% of a
measured-clean ceiling), and **armed/OBDiag-off at ANY channel count**
(7442 down to 1416 Hz). That second branch originally covered 11–16 channels
only (2335 down to 1440 Hz); a same-day **T2-ramp refit** widened it to every
armed count after the initial grid's follow-up run found 3×T2/5×T2/8×T2/11×T2
also over ceiling — a T2 (MODULE7 scan) channel costs more CPU per tick than a
T1 channel. The shared `#563` law already prices them differently (4550 ns/T1
vs 15190 ns/T2 in its armed form) but not differently ENOUGH at precision 4;
the `#529` transport curve `32000/(2+n)` is channel-type-**blind** (same cost
per channel regardless of type) and is wrong for the opposite reason. Both
under-priced T2 at precision 4 on `main` even where this PR's own original
branch didn't reach. The refit law
(`period_ns = 73576 + 27921·nT1 + 31975·nT2user`) is applied as
`max(this, the shared `else` period)` so it can only lower a config's cap,
never raise one — load-bearing at 1×T2, where the raw law alone would have
raised 7442→7579 Hz. It lands at or under 93% of every measured-clean ceiling,
tighter (~93%) at the two points that bind (3×T2, 11×T2) and looser (~80–92%)
elsewhere, including a clean-but-never-failed point (5T1+5T2, 2666→2144 Hz)
that only bounds the fit from above. Both branches are NOT gated by
`voltagePrecision` — see the streaming.h comment for why a cap that only
*lowers* JSON's rate cannot be less safe at any precision than the law it
replaces. Every other JSON config (2–5 pure-T1 channels, any OBDiag-on
config) still keeps the #563 law via the shared `else`, unmeasured at
precision 4 and tracked as follow-ups; so is JSON at precisions 5–10, and
JSON on NQ2/NQ3.
**With an analog channel on, the digital port moves exactly one cell (#1569).** With
`DIO:PORt:ENAble 1`, JSON writes each tick's digital sample into its set's
object as a one-element `"di"` aged 0 (#1570; under #1569 it was an object of
its own beside each set's, two objects per tick), and a single NQ1 channel over
USB is capped at 70 % of 8602 Hz. The cap was fitted to the two-object encoding;
the one-object encoding writes fewer bytes and fewer objects per tick, so the
cap is kept as an upper bound by argument, not by a new measurement. On the shipped encoder
6021 Hz fits and so did 6451 Hz (characterisation only; 80 % was not tried).
70 % was set on an earlier encoder version that failed at 6451 Hz, and the
operator kept it after the re-fit.
`TransportMax` therefore takes the port's flag, and the USB/NQ1 JSON single
becomes `800e6 / (93001 × 100 / 70)` = **6021 Hz** while the port is on —
derived from the same period as the 8602 branch, so the two cannot drift.
With an analog channel on, every other cell ignores the port: 16 channels were
measured to fit at their unchanged cap, 2–15 channels and every other interface
are unmeasured with the port on, and #1577 tracks that no other cap accounts for
it. With no analog channel the port is the session's only input, and it sets the
channel count of every cell (#1653, above).
`voltagePrecision` gates the **CSV** refit to `<= 4`: 0 is `int_to_str` and
1..4 emit fewer or equal characters than the precision-4 basis, while 5..10
emit **more** and were never measured, so they fall through to the #563 law.
`CONFigure:VOLTage:PRECision` and `CONFigure:VOLTage:LOAD` are both
rejected while streaming
(same idiom as the `CONF:ADC:CHANnel` #116 guard) so a session cannot move onto
a costlier encoder after its rate was admitted — see #844 for the residual
start-window race, which every cap-input guard shares.

**Effective limit (NQ2/NQ3):** `min(ISR_MAX 16000, 55000/type1Count, 110000/(6+totalEnabled), TransportMax(interface, encoding, n), ScanBounds(scan list, SAMC))`

**Transport term** (`Streaming_TransportMaxFreq`, streaming.h — #524): single-channel special-cased + `A/(B+n)` for n≥2 ("F3"), fitted ≤ the measured zero-loss ceilings (tightness 86–100%). For CSV, CSV-compact and JSON it is then scaled down for a voltage precision above the board default (#1748, see "Voltage Output Precision").

**The four encodings** (`eStreamingEncoding`, `StreamingRuntimeConfig.h`; `SYST:STR:FORmat <n>`). Bytes/sample measured on the bench 2026-08-19, USB, pattern 3, well below any ceiling so the figures are honest per-sample sizes. Ratios are computed from the figures shown, so they recompute:

> **Voltage precision not recorded ([#1750](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1750)).** The run behind these sizes did not record its voltage precision (`CONFigure:VOLTage:PRECision`). At the default of 4 decimals each Json, Csv and CsvCompact sample can be longer than shown, so their absolute sizes may be understated. That would make the Json and ProtoBuffer ratios against CSV smaller than shown, and the CsvCompact ratio larger. Sizes measured at 4 decimals will replace them with the next release. ProtoBuffer sizes are binary and not affected.

| n | encoding | 1ch | 5ch | 16ch | vs CSV @1ch / @16ch | cap treatment |
|--:|---|--:|--:|--:|---|---|
| 0 | ProtoBuffer | 10.9 B | 18.7 B | 40.4 B | 0.69× / 0.16× | own coefficients |
| 1 | Json | 49.3 B | 137.0 B | 381.6 B | **3.12× / 1.51×** | CSV coefficients ×0.5 (uncharacterized, #529) |
| 2 | Csv | 15.8 B | 78.9 B | 252.4 B | 1.00× / 1.00× | own coefficients |
| 3 | CsvCompact | 14.8 B | 35.6 B | 89.7 B | 0.94× / **0.36×** | CSV coefficients unchanged (conservative, #619) |

`CsvCompact` (#619) is CSV with ONE leading `timestamp` column instead of a per-channel `ain<N>_ts` column — the per-channel stamps are all the same value since the compact pool shares one timestamp per sample set. Opt-in; 0/1/2 are unchanged. Its cap uses the CSV coefficients unmodified, which is safe (it emits strictly fewer bytes) but means its wire-rate win is currently unreachable through the enforced cap.

JSON's ratio is **not** a flat "2–3×" — it is ~3.1× at one channel and ~1.5× at sixteen, because the per-row framing amortises as channels grow. It is also **pretty-printed across ~5 lines per sample**, which matters for any host-side row counting: neither CSV row counting nor protobuf frame parsing can see JSON samples (see `count_mode_for` in the test suite's `test_harness.py`).

An unrecognised format value is **rejected** with `-224` since #801/#802; before that it silently selected JSON.

**ProtoBuffer short frames carry `analog_in_data_mask` (#62, tag 76).** `analog_in_data` holds one value per enabled channel that had a valid sample *this tick*, so it can be shorter than the enabled-channel count. For a message with a short `analog_in_data` only, `Nanopb_EncodeStreamingFast` adds `analog_in_data_mask`: bit j set = the j-th **enabled** channel is present (popcount = value count). **In a message that carries a non-empty `analog_in_data`, absent means complete** (proto3 omits zero), so the wire of every full frame is byte-for-byte unchanged and a client that does not know tag 76 skips it as an unknown field; such a client keeps the old positional mapping, and so keeps the old misassignment on a short frame until it is updated. The rule does not apply to a message with no `analog_in_data` (the standalone digital message): it carries neither field. A tick where no enabled channel produced a value emits no analog message at all (existing behaviour, unchanged). The field is streaming-only: not in `fields_info`, not in `SYSTem:SYSInfoPB?`. Channel/value pairs and a proto3 map were rejected (breaking, and they cost bytes on every sample to fix a rare condition). Host test `tests/host/test_62_pb_analog_in_data_mask.c`; bench test `test_62_pb_channel_mask.py` in the test suite.

`Streaming_TransportMaxFreq` (`firmware/src/services/streaming.h`) branches on
`isNQ1` for four of its eight interface/PB-or-CSV coefficient sets — the tables
below are split per variant rather than annotated, so each cell can be read
directly. Values below are transcribed from `streaming.h` at `d56642a38`
(USB PB `:405-406`, USB CSV `:462-463`, WiFi `:499-500`, SD `:512-513,522`,
USB+SD `:525,543`; the WiFi CSV `min(…, 3050)` clamp is applied after the
per-interface switch, at `:560`, identically for both variants).

**NQ1:**

| interface | single (n=1) PB / CSV | A/(B+n) PB | A/(B+n) CSV |
|-----------|----:|----:|----:|
| USB    | 22000 / 20000 | 120000/(1+n) | 90000/(1+n) |
| WiFi   | 8000 / 4675   | 139000/(30+n) | min(20000/(2+n), 3050) |
| SD     | 13000 / 7500  | 99000/(4+n) | 36000/(12+n) |
| USB+SD | 8000 / 6500   | 66000/(6+n)   | 15000/(0+n) |

**NQ2/NQ3:**

| interface | single (n=1) PB / CSV | A/(B+n) PB | A/(B+n) CSV |
|-----------|----:|----:|----:|
| USB    | 15000 / 15000 | 180000/(10+n) | 34000/(1+n) |
| WiFi   | 5175 / 4675   | 139000/(30+n) | min(20000/(2+n), 3050) |
| SD     | 9000 / 7500   | 150000/(15+n) | 36000/(12+n) |
| USB+SD | 8000 / 6500   | 66000/(6+n)   | 15000/(0+n) |

The two tables share nine of their sixteen cells (WiFi CSV both columns, SD
CSV both columns, USB+SD PB both columns, USB+SD CSV both columns, WiFi PB
curve) — `Streaming_TransportMaxFreq` does not branch on `isNQ1` for those
coefficients.

The other seven diverge because the 252 MHz refits were NQ1-only. **#595**
raised USB PB, SD PB and the WiFi PB **single** term (5175 → 8000) — but not
the WiFi PB multi-channel curve, which is why that curve is one of the nine
shared cells. **#712** (issue #562) raised USB CSV.

`#600` is deliberately absent here: it re-fitted the NQ1 *additive* PB cap
(`Streaming_AdcAdditiveCap_NQ1`) and never touched `Streaming_TransportMaxFreq`,
so it has no transport coefficient to its name. The caveat further up this file
groups it with #595 because that sentence covers transport **and** additive
together, which is correct at its scope and wrong at this one.

The USB+SD CSV single is **6500** for every variant, and is deliberately BELOW
the 2-channel point of its own curve: 8000 was a 200 MHz-era coefficient that
leaked SD data at cap in 5 of 5 soak rounds, because the #712 refit covered USB
only — #719 lowered it. `streaming.h` is authoritative; these tables are a
reading aid.

**Fit basis (normative — the zero-loss sweep subset the F3 coefficients derive from, Hz):**

> **CSV voltage precision not recorded ([#1750](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1750)).** The CSV runs behind this table did not record their voltage precision (`CONFigure:VOLTage:PRECision`). At the default of 4 decimals the CSV encoder formats each value as a decimal, which costs encoder CPU and makes each row longer, so sustained CSV rates can be lower than shown. The Protocol Buffers rows are binary and not affected.

| interface/fmt | 1ch | 5ch | 10ch | 16ch |
|---|--:|--:|--:|--:|
| USB PB | 15000 | 12000 | 9000 | 7000 |
| USB CSV | 15000 | 6000 | 6000 | 2000 |
| WiFi PB¹ ² | 5175 | 4000 | ~3600 | — |
| WiFi CSV¹ ² | 4675 | 2857 | 2000 | 1250 |
| SD PB² | 9000 | 7500 | 6000 | 5000 |
| SD CSV² | 7500 | 2500 | 3000 | 1500 |
| USB+SD PB² | 8000 | 6000 | 5250 | 3000 |
| USB+SD CSV² | 8000 | 3000 | 1500 | 1000 |

¹ WiFi basis = the 2026-06-11 honest-scan walk-down soaks (#540), **not** the original #524 sweep — every earlier WiFi basis was inflated ~1.5× by the #537 scan-skip bug (device did less work per tick) and, before #371, by silent uncounted drops. WiFi caps are worst-night-observed by policy (link varies ~1.5× night-to-night); AIMD (#523, parked) is the long-term answer. All WiFi/USB caps re-validated 120 s at-cap on the v3.6.0 read path (46/46 cells, zero loss), and ceiling probes (2026-06-12) measured the remaining transport-fit headroom: USB T1-only +13–29%, WiFi +25–35% (good-night), SD +6–20% — see `benchmarks/541_adc_read_path/SILICON_ANCHORS.md`. WiFi and SD figures in this table: do not quote, see the dated note in [NYQUIST1_PERFORMANCE_SPEC.md](NYQUIST1_PERFORMANCE_SPEC.md).

² WiFi and SD figures in this table: do not quote, see the dated note in [NYQUIST1_PERFORMANCE_SPEC.md](NYQUIST1_PERFORMANCE_SPEC.md).

**ADC cost (synthetic PAT3 fullscale vs real PAT0), representative:** USB PB 1ch 25000→15000 (−40%), 16ch 10000→7000 (−30%); SD PB 1ch 12000→9000 (−25%). Below the transport ceiling the ADC is ~free; above it, ADC ISR/EOS load (pri-9 EOS-task wakeups preempting the pri-6 encoder) competes with the encoder.

**History in one line each:** #520 introduced the WiFi-only budget term; #524 generalized it to all interfaces and closed a format-blind hole (high-channel CSV capped above its true ceiling = silent loss); #107 removed the legacy 1 kHz T2 mux throttle (scan never overruns to ≥40 kHz — though #541 later bounded scan *interrupt* rates, which is a different limit); #540 derated WiFi to the honest-scan soak basis; #541/#543 added the three scan bounds.

**Full data + traceability:** `daqifi-python-test-suite` `benchmarks/524_streaming_characterization/` (F3 fit + 3-run matrix), `benchmarks/107_t2_scan_characterization/` (18-pass T2 scan matrix), `benchmarks/atcap_*.csv` (soak validations), `benchmarks/541_adc_read_path/` (scan-bound silicon anchors).

**Implementation:** `firmware/src/services/streaming.h` (`Streaming_ComputeMaxFreq`, `Streaming_TransportMaxFreq`), `firmware/src/services/streaming.c` (`Streaming_ComputeMaxFreqForConfig*`), `firmware/src/HAL/ADC/MC12bADC.c` (`MC12b_ScanMaxFreq`), `firmware/src/services/SCPI/SCPIInterface.c` / `firmware/src/services/SCPI/SCPIADC.c` (enforcement).

### Test Pattern Streaming Mode

Test pattern mode replaces real ADC values with synthetic data for deterministic regression testing and benchmarking. The real ISR timing, ADC triggering, pool allocation, and full encoding pipeline are preserved — only the sample Value field is overridden.

**SCPI Commands:**
```bash
SYSTem:STReam:TEST:PATtern <pattern>   # Set pattern (0=off, 1-6)
SYSTem:STReam:TEST:PATtern?            # Query current pattern (0=disabled)
```

**Pattern Types:**

| Pattern | Name | Value Generated | Use Case |
|---------|------|----------------|----------|
| 0 | Off | Real ADC data | Normal operation |
| 1 | Counter | `(sampleCount + channelId) % (adcMax+1)` | Integrity verification (PC can predict exact values) |
| 2 | Midscale | `adcMax / 2` | Consistent encoding size across CSV/JSON/ProtoBuf |
| 3 | Fullscale | `adcMax` | Worst-case ProtoBuf variable-length encoding |
| 4 | Walking | `(sampleCount * (channelId+1)) % (adcMax+1)` | Multi-channel visual verification |
| 5 | Triangle | Ramps 0→adcMax→0, period=2*(adcMax+1) | Realistic waveform, staggered per channel |
| 6 | Sine | 256-sample sine wave, scaled to [0, adcMax] | Realistic signal testing, 45deg phase offset per channel |

- `adcMax` = max raw ADC code = Resolution - 1 (4095 for MC12bADC 12-bit, 262143 for AD7609 18-bit)
- Runtime-only (not persisted to NVM, resets on reboot)
- Sample counter resets at each `StartStreamData` for deterministic sessions
- Works with all encoding formats (CSV/JSON/ProtoBuf) and output interfaces (USB/WiFi/SD)

### Streaming Throughput Benchmarking

Two benchmark tools for measuring streaming pipeline throughput:

**1. Benchmark Mode** (`SYST:STR:BENCHmark`): Three levels, each isolating a different stage of the pipeline so you can locate the actual bottleneck.

```bash
SYSTem:STReam:BENCHmark <0|1|2>   # 0=OFF, 1=NOCAP, 2=PIPELINE
SYSTem:STReam:BENCHmark?           # Query current mode
```

| Level | Name | Frequency cap | ADC in loop | Encoder runs | Use when |
|---|---|---|---|---|---|
| **0** | OFF (normal) | Active (per-channel safe rate) | Yes (real conversions) | Yes | Production / data integrity testing |
| **1** | NOCAP | Bypassed (any rate up to 100 kHz) | Yes (real conversions) | Yes | Measuring **end-to-end** throughput including ADC overhead |
| **2** | PIPELINE | Bypassed | **NO — ADC entirely skipped** (bypasses `BoardData_Get(BOARDDATA_AIN_LATEST)`; encoder fed synthetic values directly) | Yes (synthetic data only) | Measuring **WiFi/USB/SD pipeline ceiling** with ADC overhead removed |

Use **NOCAP** for "what does the system actually deliver?" (the level documented ceilings are compared against) and **PIPELINE** to isolate encoder+transport cost from ADC cost (if PIPELINE ≫ NOCAP at the same Hz, the ADC path is contributing). PIPELINE needs a test pattern, since there is no ADC data to encode: with none set, `BENCH 2` forces midscale (`TEST:PATtern?` reads 2), and leaving level 2 (`BENCH 0` or `1`) clears that forced pattern again (#1504; before it, the pattern stayed on and later normal sessions recorded synthetic data unmarked). A pattern set explicitly with `TEST:PATtern`, before or during level 2, is the user's and survives. A/B the two at the same rate with `SYST:STR:STATS:CLE` between runs; restore `BENCH 0` afterward.

> **⚠️ #544 (post-#541, re-evaluated 2026-06-19 — #557):** NOCAP/PIPELINE bypass the scan-rate bounds. Above the scan-busy bound with a scanned (type-2) channel set, the first EOS may never fire (e.g. 16 channels at >=5 kHz): then NOTHING streams (`TotalSamplesStreamed=0`, `TimerISRCalls=0`, every tick `ScanStaleDropped`). #1301: stop reports `WindowLossPercent=100` and logs `Stream end: no scan completed`; `SampleLossPercent`/`SampleLossPPM` stay queue-only and read 0. Driving an armed scan past them was observed **USB-fatal** (hardware reset required) **on pre-#525 firmware** — now root-caused to the **#525** EOS-task `vsnprintf` stack overflow (NOT silicon) and **re-tested GONE on v3.6.1** (1×T2 clean to 15 kHz, 11×T2 to 96k events/s; n=3 + 120 s soak, fresh reflash). The remaining real bench hazard is the FRM-documented **#539 scan-busy** limit — still enforced (NQ1: `MC12b_HardwareScanMaxFreq`). #557's headroom review is **done** (#563): for NQ1 the EOS/event caps were replaced by the freeze-aware additive model, and a NOCAP run above the additive cap now surfaces frozen-scan ticks as `ScanStaleDropped` (a visible, accounted staleness metric) instead of silent stale data. The CDC-dead wedge itself is fixed.

**Empirical NOCAP-vs-PIPELINE curve (1×T1 PB on Tesla AP, fullscale, 6 s):**

| Rate | PIPELINE wire | NOCAP wire | ADC cost |
|----:|--------------:|-----------:|---------:|
| 1 kHz | 50 KB/s | 50 KB/s | 0 % |
| 2 kHz | 95 KB/s | 95 KB/s | 0 % |
| 3 kHz | 134 KB/s | 135 KB/s | 0 % |
| 5 kHz | 211 KB/s | 211 KB/s | 0 % |
| **8 kHz** | **194 KB/s** | **70 KB/s** | **–64 %** |
| **12 kHz** | **33 KB/s** | **1 KB/s** + `qd=1793` | **–97 %** |

**Below the Tesla wire ceiling (~5 kHz × 1 ch ≈ 210–230 KB/s), ADC is invisible** — encoder + WiFi keep up without contention. **Above wire ceiling, ADC pipeline (ISRs, EOS task, BoardData mutex) takes enough CPU that the encoder/output stalls.** NOCAP saturates earlier than PIPELINE because of this. The "ADC cost" reported by simple side-by-side numbers depends entirely on whether you tested at saturation or below — if anyone reports ADC as "free" without specifying rate, treat it skeptically.

**Throughput-claim discipline:** when reporting wire-rate measurements, always state the benchmark level and the test pattern. A "5 kHz / 230 KB/s" number is meaningless without "(NOCAP)" or "(PIPELINE)" — they measure different things. PIPELINE numbers represent the **upper bound** for streaming work that doesn't read the ADC; NOCAP numbers represent the **realistic** ceiling for actual data acquisition.

**Frequency-cap interaction:** in NOCAP and PIPELINE modes the freq cap is bypassed and `SYST:StartStreamData` accepts up to 100 kHz (the timer ISR itself tops out ~90 kHz — see the `TimerISRCalls` failure modes above). Everything downstream saturates far earlier — expect `QueueDroppedSamples > 0` (encoder/queue saturation) at very high rates.

**2. Self-Contained Throughput Test** (`SYST:STR:THRoughput`): Runs a complete benchmark internally — enables benchmark mode + test pattern, streams for the specified duration, stops, and returns all stats in one response.

```bash
SYSTem:STReam:THRoughput <freq>,<duration_sec>   # Run benchmark
```

Example: `SYST:STR:THR 5000,10` streams at 5kHz for 10 seconds.

**Note:** This command blocks the USB SCPI task for the duration. Use the Python test suite (`test_throughput_benchmark.py`) for reliable automated benchmarking.

**3. SD Write Benchmark** (pre-existing): Measures raw SD card write speed independent of streaming.

```bash
SYSTem:STORage:SD:BENCHmark <size_kb>,<pattern>  # Run (e.g., 1024,0)
SYSTem:STORage:SD:BENCHmark?                      # Query results: bytes,ms,bps
```

For measured ceilings, see the **fit-basis table** in "Streaming Frequency Capping" above (the subset the enforced caps derive from) and the Session-24 soak tables in "ADC Architecture"; mind footnote ² there and the SD note above the Session-24 SD table, which say which rows not to quote — older synthetic-pattern snapshots have been retired from this file.

**WiFi characterization — lessons that survive (the Session-23 table itself was retracted):**

- Pre-#371 WiFi numbers (Sessions 21–23) are **inflated and unusable**: `WifiDroppedBytes` read 0 while the streaming task silently dropped up to 86 % of encoded bytes (`hasWifi = (wifiSize >= 128)` skipped the whole WriteBuffer call under back-pressure). Never trust a pre-#371 WiFi figure; the current WiFi caps come from the 2026-06-11 honest-scan walk-down basis (#540) plus the 2026-06-12 T1 re-validation.
- The firmware path through WINC1500 sustains roughly 200–340 KB/s on the bench AP — a fraction of the module's 5–10 Mbps spec. **SPI4 clock is not the bottleneck** (measured 16.67 MHz, bus idle 92.9 % during a sustained stream — Saleae); the gap is host-side send pipelining (#361/#362/#363). SPI4 baud is shared with the SD card — never change it as a "WiFi fix" without SD validation.
- WiFi link capacity varies ~1.5× night-to-night; static caps are worst-night-observed by policy, runtime AIMD (#523, parked) is the way to harvest good-link headroom.
- **`WifiTcpPartialSends` has an expected elevated band around 23–26 KB/s of wire rate (#500), and `WifiPartialBytesMissing` is NOT a loss counter (#935/#956) — it is a ring-pairing artifact.** The `WifiTcpPartialSends` counter is near-zero below ~22 KB/s and low again by ~33 KB/s. It keys on **wire byte rate, not sample rate** — 1×T1 @ 2250 Hz (24.7 KB/s) and 5×T1 @ 1250 Hz (23.6 KB/s) peak together at roughly half the sample rate and five times the channels, and both quieten at the same *byte* rates on either side. That byte-rate keying is now **partly** explained rather than merely observed (see below), and the split matters: that equal-length sends cannot expose a mis-pair is derivable from the increment site (**V** — a zero length difference contributes nothing whichever slot is read), but the claim that send lengths actually VARY mid-band and SATURATE to a constant 1400 B above it is an unmeasured distributional assumption (**I**). The `sentBytes` histogram that would settle it was deliberately not built, so the byte-rate correlation itself remains unverified. It is **not** circular-buffer-size dependent: 8 K → 64 K of `SYSTem:MEMory:WIFI:BUFfer` moves the count ~14 %, against the one-to-two orders of magnitude (32×–170× across the measured cells) between the band and its neighbouring rates. (A 4096 setting is a *different* effect — too small to sustain the rate, so throughput collapses and `WifiDroppedBytes` goes non-zero; its lower partial count is an artefact of sending far less, not an improvement.)

  #935 re-measured `WifiTcpBytesSent`/`Confirmed`/`SendErrors`/`PartialSends`/`PartialBytesMissing` from a single `SYST:STR:STATS?` snapshot (all five read inside one critical section) in two independent 45 s runs inside the band: 1×T1 PB @2250 Hz gave `Sent=1,151,952 Confirmed=1,151,765 SendErrors=0 PartialSends=136 PartialBytesMissing=2,878`; 5×T1 PB @1250 Hz gave `Sent=1,116,497 Confirmed=1,116,307 SendErrors=0 PartialSends=253 PartialBytesMissing=7,003` (**E**, board `7E2873046200E891`, bench 2026-09-09). `Sent − Confirmed` was 187 B and 190 B respectively — **not** equal to `PartialBytesMissing` (2,878 / 7,003), and **not** zero as #500 originally reported either. Neither of #935's two hypothesized branches held.

  **Root cause (V, filed as #956).** `wifi_manager.c:839`'s `sendSize - sentBytes` assumes `inflightSizes[inflightTail]` (popped at `wifi_manager.c:821`) always belongs to the completion currently firing. It doesn't, for two independently-verified reasons: (1) the `WIFI_TCP_MAX_IN_FLIGHT` (4-slot) cap is checked **outside** the mutex the ring push is inside (`wifi_tcp_server.c:612` vs `:617`), and three tasks at different priorities (`streaming_Task` 6, `app_WifiTask` 2, `lWDRV_WINC_Tasks` 1) can race across that window and overrun the ring; (2) `SYST:STR:START` and `SYST:STR:STATS:CLEar` (`SCPIInterface.c:4646-4650`, `:3447-3450`) zero `inflightHead`/`inflightTail`/`inflightSizes[]` but **not** `tcpInFlight` — precisely the invariant break `ResetInflightRing()`'s own header comment (added by #519, a #517 audit follow-up) warns causes this exact symptom; #519 fixed the three teardown call sites (`wifi_tcp_server.c:471`, `:499`, `:516`) and missed these two SCPI sites, which predate it (#370). When the pairing is wrong, the counter sums the *positive* half of a length difference between two unrelated sends and silently discards the negative half (`wifi_manager.c:835`'s `<` test), so it grows with **no byte actually lost** — and the mis-pair is only visible when consecutive send lengths differ, which is exactly what happens mid-band and stops happening once sends saturate to a constant 1400 B above it or the ring rarely fills below it.

  **What to trust instead.** The counter that bounds real un-confirmed payload is `WifiTcpBytesSent − WifiTcpBytesConfirmed`. That difference **already includes payload still in flight** at snapshot time and must not have it added again: `wifiTcpBytesSent` is incremented when the send is issued (`wifi_tcp_server.c`, inside the ring-push critical section) and `wifiTcpBytesConfirmed` only when the completion fires (`wifi_tcp_server_SendCompleted`, called from `wifi_manager.c`'s socket callback), so an outstanding send is counted in the first and not yet in the second (**V**). Outstanding payload is **nominally** bounded by `WIFI_TCP_MAX_IN_FLIGHT × WIFI_WBUFFER_SIZE` = 5,600 B — but treat that as design intent, **not a guaranteed ceiling**, and the reason is #956 itself: `wifi_tcp_server_TransmitBufferedData()` tests `tcpInFlight` **before** taking the mutex while `TcpServerFlush()` increments it inside a later critical section, so two producers can pass the same check at 3 and both increment, leaving five sends outstanding (**V** — the same unlocked cap that mis-pairs the ring). A difference below 5,600 B is therefore **consistent with zero loss** rather than proof of it — it is indistinguishable from sends that had not completed when the snapshot was taken. Judge permanent loss only from a **delta between two drained snapshots inside one uncontaminated epoch** — and an epoch begins at a reset taken with **nothing in flight**. "No reset inside the reading window" is **not** sufficient, which an earlier revision of this paragraph claimed: Both zero `BytesSent` and `BytesConfirmed` **without draining outstanding sends** (`SCPIInterface.c`) — the same reset asymmetry #956 names for the ring, applied to these two counters. a completion landing after such a reset adds to `Confirmed` while its `Sent` contribution was erased, and **nothing ever puts it back** — `wifiTcpBytesSent` is written in exactly three places, the `+=` at flush and the two resets — so **the offset is permanent for the rest of the session**. A later drain does not repair it, and a later reset-free window inherits it. **Since #1388 a snapshot can prove it is drained:** `WifiTcpInFlight` = 0 and `WifiCirbufProduced` = `WifiCirbufConsumed` in one `SYST:STR:STATS?` reply means no byte is left anywhere in the send path. Every WiFi field in that reply comes from one critical section taken under the TCP write lock, so it cannot fall inside a write-buffer swap. A completion's in-flight decrement and its Confirmed update share one critical section. Firmware without the field gives no proof: report n/a, not a verdict.

  Both directions are bad, and **the silent one is the likelier hazard**. `Confirmed > Sent` makes the difference negative, and since both are `uint64_t` an unsigned subtraction **wraps to ~1.8e19**, reading as catastrophic loss. But the offset can equally **cancel a real loss**: 100 B sent, `CLEar` before its completion, drain (`Sent=0, Confirmed=100`), then a clean window of 1400 issued / 1300 confirmed leaves `Sent == Confirmed == 1400` **with 100 bytes genuinely gone** — zero apparent loss, and no reset in that window. **Before #956 it was invisible in the partial counters too**, and that half no longer holds: `CLEar` used to zero the ring, so the popped `sendSize` was `0`, the `sendSize > 0` guard suppressed the partial-send flag, and only `Confirmed` moved. #956 stopped `CLEar` touching the ring at all, so an outstanding completion now pops its ORIGINAL size and a genuine short send increments the partial counters normally across a clear. The `Sent`/`Confirmed` offset described above is unaffected and still silent — it is a different pair of counters with its own reset sites. Do not read the partial counters as blind after a clear on post-#956 firmware. Two drafts of this paragraph asserted a precondition that was not the real one; this is the third, and it states what CAN be trusted rather than another list of things to avoid. **Separately, and NOT a #956 artefact:** a genuine short send is **never retried** — `TcpServerFlush` zeroes `writeBufferLength` immediately after a successful `send()` and no resend path exists, so bytes the WINC did not accept are gone regardless of ring pairing. That is a second, independent risk source; the earlier revision of this section said so, this PR's first draft dropped the sentence, and the ring-pairing explanation does not subsume it. In both #935 runs the difference was 187 B and 190 B — ~0.016–0.017 % of bytes sent and **far inside** even that nominal figure, so those runs are consistent with zero real loss. They do not support #500's original claim of exact `Sent == Confirmed` equality either, which this measurement contradicts. [Two Qodo catches on PR #957, both verified against source rather than accepted on the reviewer's word: the double-count above, and then this paragraph citing 5,600 B as a hard bound while itself documenting the race that breaks it.] **Until #956 lands, do not read a `WifiTcpPartialSends` / `WifiPartialBytesMissing` rise as evidence of lost stream bytes** — it is a diagnostic-counter defect, not a data-path one. `WifiTcpSendErrors` and `WifiDroppedBytes` remain **E**-measured 0 throughout and still only cover, respectively, a negative `sentBytes` reported by the async send *completion* in `SOCKET_MSG_SEND` (not `TcpServerFlush`'s own synchronous `send()` return code, which that function discards on success) and circular-buffer overflow — neither one was ever positioned to see this. Basis (**E**): #500's original three bench sessions 2026-08-20 (band location) + #935's two bench sessions 2026-09-09 (the counter-identity re-measurement above), all Nq1 as STA on the bench AP.

  **#956 STATUS (V, source-verified against the fix, not re-measured on hardware).** Both producer-side defects named in "Root cause" above are closed in source. (1) `TcpServerFlush` (`wifi_tcp_server.c`) now takes the authoritative `WIFI_TCP_MAX_IN_FLIGHT` check itself, inside its own `taskENTER_CRITICAL`, immediately before `send()` — the two callers' unlocked pre-checks remain only as a non-authoritative fast path. A refusal there increments a new counter, `WifiTcpInflightOverflow`, and leaves the bytes in `wCirbuf` for the next drain to retry. (2) `SYST:STR:START` and `SYST:STR:STATS:CLEar` no longer reset the ring **at all** — neither half, neither `tcpInFlight` nor `inflightSizes[]`. **An earlier revision of this paragraph said the opposite**: that both sites "now call the new `wifi_tcp_server_ResetInflightRing()`, which zeroes `tcpInFlight` together with the ring in one critical section." That was the fix's first draft and it was reversed before merge, so the claim is withdrawn rather than quietly edited — a reader who acted on it would assume the ring is clean at every stream start, which is now deliberately false. That helper no longer exists. Walk the three states, because the middle one is the trap: the ORIGINAL code reset the ring only and left `tcpInFlight` stale (the #956 defect, the missed #519 twin this section describes); resetting BOTH halves is **worse**, because accepted sends on the still-open socket can complete afterwards and completions carry no generation to distinguish them — a reset with sends outstanding admits new sends past the physical cap, and a later OLD completion pops a NEW send's slot, which is a fresh instance of the very mis-pairing #956 exists to remove. Resetting NEITHER half removes the original defect **by construction** (there is no partial reset if there is no reset) and does not create that one. The ring is live transport state owned by the send/completion pair, not a statistic, so a statistics command has no business perturbing it; the three socket-teardown sites still reset it, where it is safe because no completion can arrive for a stale slot. The adjacent comments at both SCPI sites in `SCPIInterface.c` say the same thing at the code. A second new counter, `WifiTcpOverBytesExtra`, sums the *negative* half of the pairing mismatch that the existing `<` test at `wifi_manager.c:835` discards, so `WifiTcpBytesSent − WifiTcpBytesConfirmed == WifiPartialBytesMissing − WifiTcpOverBytesExtra` is now a checkable identity rather than merely a hoped-for one (bounded by the same 5,600 B in-flight residual described above). **It holds only under conditions. An earlier revision of this sentence stated it unconditionally, which was false** (caught by PR #1024's own pre-merge audit). Two things leave a permanent *positive* difference that no pairing fault caused (**V**). The first is an **errored completion**: `SOCKET_MSG_SEND` pops the ring slot *before* it tests the sign of `sentBytes`, and on a negative value it only increments `WifiTcpSendErrors`. The send was already added to `WifiTcpBytesSent` at push, and none of `Confirmed`, `PartialBytesMissing` or `OverBytesExtra` answers it (`wifi_manager.c`). The second is a **client teardown with sends outstanding**: the three teardown sites zero `tcpInFlight` and the ring but not `WifiTcpBytesSent`, and the WINC driver discards any later completion for the closed session (`socket.c` — `shutdown()` memsets the socket entry and the `SOCKET_CMD_SEND` reply path forwards only a matching `u16SessionID`). With the ring intact (no overrun and no desyncing reset, which are the faults the identity exists to expose), the exact relation inside one clean epoch is: `(Sent − Confirmed) − (PartialBytesMissing − OverBytesExtra)` = bytes still in flight + the sizes popped by errored completions + the sizes a teardown discarded. Every term is ≥ 0. No errored completion contributes more than `WIFI_WBUFFER_SIZE` = 1,400 B, because `TcpServerFlush` clamps the length before the push. So for a **drained** snapshot from a clean epoch **with no client teardown**, the check depends on `WifiTcpSendErrors`. When it is **0**, the identity must hold exactly. When it is **E > 0**, the difference must lie in `[0, E × 1,400]`: a value outside that range is still a fault, and a value inside it is **inconclusive**, because no counter records the errored bytes themselves. Read `WifiTcpSendErrors` from the same `SYST:STR:STATS?` snapshot before judging a mismatch. Counting an errored send as 100 % missing in the firmware was considered and rejected, for two reasons. It would make the identity exact for errors only, since teardown still breaks it. And it would redefine `WifiPartialBytesMissing` partway through the #367/#935 measurement history. **What #956 did NOT touch. This paragraph supersedes exactly one claim above — the partial-counter blindness after a `CLEar`, corrected in place two paragraphs up — and nothing else:** the `Sent`/`Confirmed` reset-asymmetry offset two paragraphs up is a *different* pair of counters with its own reset sites and remains exactly as described; the never-retried genuine short send remains exactly as described. Enforcing the cap for real is also a **behaviour** change, not only an accounting one — pre-fix, a racing 5th send still went out (only its ring slot was corrupted), so the transport ceilings in `streaming.h` were fitted against a cap that leaked transient bursts above `WIFI_TCP_MAX_IN_FLIGHT`; they need at-cap re-validation on hardware before being trusted post-fix. **Nothing in this status paragraph has been measured on a device** — no bench was available to the fire that wrote it; the companion regression test is `test_956_wifi_partial_send_ring_race.py` (`daqifi-python-test-suite`), which drives 1×T1 PB @2250 Hz (the #500 band) through 5 back-to-back START/STOP cycles and asserts the identity above per cycle. A mismatch it reports is a fault only under the conditions stated above, so read that cycle's `WifiTcpSendErrors` before judging it. Until that test has actually run against real firmware, treat this paragraph as I (source-verified inference), not E.

Full benchmark history (CSVs + CHANGELOG.md) is version-controlled in `daqifi-python-test-suite/benchmarks/` — that repo is the authoritative record; update it, not this file, when new results are collected.

**Implementation:** `firmware/src/services/streaming.c` (benchmark mode, gTestPattern, Streaming_GenerateTestValue), `firmware/src/services/SCPI/SCPIInterface.c` (SCPI callbacks)
