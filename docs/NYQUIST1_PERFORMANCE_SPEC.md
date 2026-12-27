# DAQiFi Nyquist‑1 — Streaming Throughput Spec (source of truth for marketing)

**Firmware basis:** the caps in this spec are the ones the firmware source enforces on main as of 2026‑12‑27
(after v3.10.0, the current release); each validation run names its own firmware version. The caps have moved
since v3.6.0: v3.6.2 introduced the freeze‑aware NQ1 caps (#563), and later releases moved them again
([#1617](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1617)). See the 2026‑12‑27 note below.
**Last updated:** 2026‑12‑27 (USB caps checked against the firmware source; December 2026 test‑pattern‑3 runs added; what each run checked stated per run).

**Note (2026‑12‑26): do not quote the WiFi, MicroSD or USB + SD figures.** This note overrides any "validated" or "zero‑loss" wording elsewhere in this document; nothing it covers is an instruction to publish. Measurements on current firmware will replace these figures. Until this note is lifted, every zero‑loss statement in this document, including the headline, the differentiator and the methodology footnote, applies to USB only.
- **WiFi ([#1640](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1640)):** the figures did not hold up in longer runs. On released v3.10.0, Protocol Buffers 16 ch at 3,021 Hz lost 1,608 samples in a 30‑minute run; CSV and JSON cells also lost samples on unreleased firmware.
- **MicroSD:** the 2026‑06‑29 walk‑down read its loss counters during the stream, about 3 s before `SYSTem:STReam:STOP`, so a loss in the last seconds or while the file closed would not be counted ([daqifi-python-test-suite#1109](https://github.com/daqifi/daqifi-python-test-suite/issues/1109); the harness is fixed by [daqifi-python-test-suite#1214](https://github.com/daqifi/daqifi-python-test-suite/pull/1214)). To be re‑measured with the fixed harness.
- **USB + SD:** these two rows come from an earlier sweep (2026‑06‑03 to 06‑05, #524, on a development build before v3.5.0). Its harness read the loss counters shortly after STOP without confirming that the SD file had finished closing, so whether a loss went uncounted is not known. Re‑measuring it needs [daqifi-python-test-suite#1231](https://github.com/daqifi/daqifi-python-test-suite/issues/1231), which adds the close check on the USB + SD path.

**Note (2026‑12‑27): USB caps checked against current firmware ([#1617](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1617)).** The enforced cap is the minimum of the ADC additive term, the scan‑busy bound and the transport term (`Streaming_ComputeMaxFreqTermsForConfigIface`). Computed from the source for the configurations below (NQ1, OBDiag off, default precision 4, no SD log, boot ADC clock):
- **USB Protocol Buffers, 16 channels: 5,000 Hz is refused (`‑222`).** It has been since v3.6.2, whose freeze‑aware additive term put this cell at 3,756 Hz (#563). v3.7.0 raised it to **4,921 Hz** (#596/#600), still below 5,000, and that is today's cap: **78,736 S/s**. The additive term binds (scan‑busy bound 5,713 Hz, transport 7,058 Hz). This document now quotes 4,921 Hz wherever it quoted 5 kHz / 80 kS/s. The 2026‑06‑12 validation ran 5,000 Hz on v3.6.0, before both changes; At 4,921 Hz there is one 30‑minute run of each kind on v3.10.0 (footnote ⁵), not yet the three 30‑minute runs per cell needed to publish a rate.
- **Every other USB cell is still accepted.** Today's caps, against the table: Protocol Buffers 1 / 5 / 10 ch = 15,798 / 12,998 / 7,407 Hz (table 15,000 / 10,000 / 6,260); CSV 1 / 5 / 10 / 16 ch = 15,263 / 8,533 / 4,188 / 2,835 Hz (table 15,000 / 5,666 / 3,090 / 2,000). The table keeps the validated rates, not the higher caps: a cap above a validated rate is not evidence of zero loss at that cap.
- **A Protocol Buffers set's size depends on the input codes.** Each channel's value is a raw ADC code sent as a zigzag varint (packed `sint32`, `analog_in_data`): **1 byte for codes 0–63** (below about 77 mV on NQ1's 0–5 V range) and **2 bytes for 64–4095**. So a set of n channels carries its fixed framing and timestamp bytes plus n bytes of values near zero input, and plus 2n bytes once every code is 64 or more (calculated from the encoding): 16 channels above about 77 mV send 16 more bytes per set than 16 channels near zero. Measured on one board (protobuf, precision 4, 30‑minute microSD runs on the development firmware, December 2026, total bytes streamed per set): 9.94, 13.94 and 24.94 bytes per set at 1, 5 and 16 channels with the inputs near zero (8.94 + n), and 40.94 bytes per set at 16 channels with test pattern 3 (8.94 + 2n). Test pattern 3 (`SYSTem:STReam:TEST:PATtern 3`) is the firmware's test pattern that sends each channel's full‑scale code (4095) in place of the ADC value, so every value takes 2 bytes; it measures the bytes, not the ADC read path. **A zero‑loss claim at a rate needs either one run with every input above about 77 mV, or two runs: one with real ADC values and one with test pattern 3.** The two‑run form doesn't test the ADC read and the largest set in the same run. CSV and JSON at precision 4 write calibrated volts with a fixed number of digits, so their size does not depend on the value, apart from one byte for a minus sign (a negative calibration offset near zero).
- MicroSD, WiFi and USB + SD stay under the 2026‑12‑26 note above until the measurements on the next release.

**Maintainer note:** this doc is the canonical source the web agent uses to update
<https://daqifi.com/products/nyquist-1/>. Every number here is a **firmware‑enforced
cap** — the rate a customer can actually set via `SYST:STR:START`. It may be quoted
only where its row is marked ✅ (the legend under the table says what ✅ checked); a ⏳ cell is not proven yet and is not
to be published as zero‑loss (footnotes ⁵ and ⁶). Burst / NOCAP / soak‑ceiling numbers are deliberately
excluded (the device **rejects** them with SCPI `‑222`).

---

## ⚠️ The current product page OVERSTATES throughput — correct it down

The live page headlines rates the firmware does **not** allow:

| Live page claim | Firmware‑enforced reality (current firmware, checked 2026‑12‑27) |
|---|---|
| "Up to 20 kHz × 1 ch" | **15 kHz × 1 ch** |
| "9 kHz × 16 ch = 144 ksps" / "USB streaming: 144 ksps" | **4,921 Hz × 16 ch** (78,736 S/s; enforced, not yet quotable as zero‑loss — footnote ⁵) |

A customer cannot set 20 kHz (1 ch) or 9 kHz (16 ch) and get complete data — the
device caps and rejects. Publishing those is a failed‑bench‑test risk. Use the
verified (✅) numbers below.

---

## Verified enforced caps — per‑channel rate (Hz) and aggregate (samples/s)

Config per cell: 1 ch = 1×T1 · 5 ch = 5×T1 · 10 ch = 5T1+5T2 · 16 ch = 5T1+11T2
(OBDiag OFF). T1 = dedicated simultaneous‑conversion ADC; T2 = shared‑scan ADC.
Aggregate = channels × per‑channel rate.

> **CSV voltage precision not recorded ([#1750](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1750)).** The CSV runs behind this table did not record their voltage precision (`CONFigure:VOLTage:PRECision`). At the default of 4 decimals the CSV encoder formats each value as a decimal, which costs encoder CPU and makes each row longer, so sustained CSV rates can be lower than shown. Numbers measured at 4 decimals will replace them with the next release. The Protocol Buffers rows are binary and not affected.
>
> Since [#1748](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1748) (2026‑12‑26), above 4 decimals the firmware lowers the transport term of the CSV and JSON caps, in proportion to the longer rows, so the cap drops wherever the transport term binds. `CONF:CAP:JSON?` lists the terms the cap is the minimum of (`streaming.cap_terms`), which shows the one that binds for the current configuration. At the default of 4 nothing changes.

| Interface | Encoding | 1 ch | 5 ch | 10 ch | 16 ch (aggregate) | Status |
|---|---|--:|--:|--:|--:|:--:|
| **USB** | Protocol Buffers | **15,000** | 10,000 | 6,260 | **4,921 (78,736 S/s)** ⁵ | ⏳ one 30‑min run of each kind at 1/5/16 ch, real‑ADC only at 10 ch; three per cell needed to publish ⁵ ⁶ |
| **USB** | CSV | 15,000 | 5,666 | 3,090 | 2,000 (≈494 KB/s wire) | ✅ validated |
| **MicroSD** | Protocol Buffers | **9,000** | 7,500 | 4,500 | **3,750 (60,000 S/s)** | ⚠️ do not quote ³ |
| **MicroSD** | CSV | 7,500 | 2,470 | 1,900 | 1,500 | ⚠️ do not quote ³ |
| **WiFi** (typical AP)¹ | Protocol Buffers | 5,175 | 3,971 | 3,475 | 3,021 (48,336 S/s) | ⚠️ do not quote ⁴ |
| **WiFi** (typical AP)¹ | CSV | 4,675 | 2,857 | 1,666 | 1,111 | ⚠️ do not quote ⁴ |
| **USB + SD** | Protocol Buffers | 8,000 | 6,000 | 5,250 | 3,000 | ⏳ provisional |
| **USB + SD** | CSV | 8,000 | 3,000 | 1,500 | 1,000 | ⏳ provisional |

✅ **validated** = at‑cap soak on the v3.6.0 read path (2026‑06‑12, USB
28/28 cells PASS), unchanged through v3.6.2: no loss counted by the board from about
3 seconds after the start. That harness did not compare delivery to the PC.
⏳ **provisional** = from the #524 fit‑basis / Session‑24 soak (v3.5.x‑era);
**being re‑validated at‑cap on v3.6.2 this session** — do not publish until ✅.
¹ WiFi caps are **worst‑night‑observed** (real link varies ~1.5× night‑to‑night);
always publish with a "typical 2.4 GHz AP, link‑dependent" qualifier.
⁴ **WiFi measured 2026‑06‑29** (v3.6.2 + #573, full‑matrix 60 s walk‑down, reported
then as every headline cell passing at the enforced cap with zero WiFi drops,
`benchmarks/atcap_20260629_192641.csv`). The run files are not in the repository, so
this can't be checked any more. Tonight's link was good — these are the
enforced caps holding on a typical AP; per ¹ a worse link can still drop at these
rates (the firmware enforces the cap regardless; runtime AIMD #523 would harvest
good‑link headroom). The 16‑ch PB cell (3,021 Hz) supersedes the inflated v3.5.0
~4,565 Hz (pre‑#540 scan‑skip basis). Required a clean‑state device — see #576
(a heap leak degraded the first attempt).
³ **MicroSD measured 2026‑06‑29** (v3.6.2 + #573, 60 s walk‑down soak,
`benchmarks/atcap_20260629_181627.csv`). The run files are not in the repository, so
this can't be checked any more. Two cells came in **below the old provisional
because the firmware SD cap is over‑set there** (10 ch PB enforced 5,198 → zero‑loss
4,550; the prior 6,000/5,000 dropped samples) — the table publishes the **zero‑loss
rate**, not the over‑set cap. The cap derate is tracked in **#574**.
⁵ **Today's enforced cap, not the validated rate.** 5,000 Hz (validated 2026‑06‑12 on v3.6.0) has been refused since v3.6.2; see the 2026‑12‑27 note at the top. At 4,921 Hz there are two 30‑minute runs on v3.10.0 (December 2026), one of each kind. The real‑ADC run: no loss counted by the board from about 3 seconds after the start (8,858,088 sets at 24.94 B each, so every input read near zero; delivery to the PC was not compared). The test‑pattern‑3 run (40.94 B per set): no loss counted by the board over the whole stream, no step in the sample timestamps, and everything the board sent arrived at the PC, except the last 30–50 ms of the run, which that method can't check. That is one run of each kind, not the three 30‑minute runs per cell needed to publish a rate, so do not quote 78,736 S/s as zero‑loss yet.

⁶ The 2026‑06‑12 Protocol Buffers runs recorded no input level, so they count as the real‑ADC run of the two‑run form at those rates (no loss counted by the board from about 3 seconds after the start; delivery to the PC was not compared). 30‑minute real‑ADC runs on v3.10.0 (December 2026, inputs near zero) showed the same at 15,798, 12,998 and 7,407 Hz for 1, 5 and 10 channels, above the rates in the table. 30‑minute test‑pattern‑3 runs on v3.10.0 (December 2026) at 15,798 and 12,998 Hz for 1 and 5 channels showed no loss counted by the board over the whole stream, no step in the sample timestamps, and everything arrived at the PC except the last 30–50 ms of each run, which that method can't check. That is one run of each kind per cell, not the three 30‑minute runs per cell needed to publish; 10 channels has no test‑pattern‑3 run. CSV at precision 4 does not depend on the value, so the CSV cells and the 15 kHz single‑channel figure stand on their own.

---

## Headline numbers (defensible today — USB, validated)

- **Single channel:** **up to 15 kHz** (USB, 1 channel, CSV; no loss counted by the board from about 3 seconds after the start).
- **Aggregate:** ⏳ **not quotable yet.** Today's enforced cap is 78,736 samples/s (USB, Protocol Buffers, 16 channels @ 4,921 Hz), and it has one 30‑minute run of each kind, not the three needed to publish (footnote ⁵).
- **Wire rate:** **≈0.5 MB/s** CSV straight off USB (16 ch @ 2 kHz, `pc_kbps` ≈ 494). Its voltage precision was not recorded; see the note above the caps table ([#1750](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1750)).

### Headline copy options (use only these — all V)
- "Up to 15 kHz on a single channel over USB. Rates above the safe cap are refused, and the board counts the samples it drops (firmware 3.11.0 and later)."

⏳ **Do not publish until 4,921 Hz is re‑validated (footnote ⁵):**
- "Stream **15 kHz on a single channel** or **78,736 samples/s across all 16** — USB. Rates above the safe cap are refused, and the board counts the samples it drops."
- "Up to **78.7 kS/s aggregate** (16 channels)."

### The differentiator to lead with
From firmware 3.11.0, rates above the safe cap are refused, and every loss path we know of
on the board is counted in `SYST:STR:STATS?`. Whether the PC receives every USB packet the
board counts as sent is under investigation ([#1771](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1771)). (v3.6.0 #541 made
Type‑1 channel *values* fresh at rate; #524 made caps format‑aware so a quoted rate fits
the transport.)

---

## Methodology footnote (the skeptic's version — include near the spec table)

> Rates are firmware‑*enforced* caps on Nyquist‑1 firmware (main after v3.10.0; see
> "Firmware basis" at the top), measured at‑cap. USB CSV cells were validated
> 2026‑06‑12 with 120 s+ soaks on the v3.6.0 read path (every cell PASS, no loss
> counted by the board from about 3 seconds after the start; delivery to the PC was not
> compared); USB Protocol Buffers cells have one 30‑minute run of each kind at 1, 5 and
> 16 channels, not yet the three per cell needed to publish (footnotes ⁵ and ⁶). "Per‑channel rate" is
> samples/second/channel (Hz); "aggregate" = channels × per‑channel rate. Each figure
> is specific to the stated **interface**, **encoding** (Protocol Buffers vs CSV —
> CSV is larger on the wire, so its cap is lower), **channel count/type**, and,
> for CSV, the **voltage precision** (not recorded for these CSV rows).
> Exceeding a cap is rejected by the device, never silently degraded. **WiFi figures
> are worst‑night‑observed** (link capacity varies ~1.5× night‑to‑night). Full
> characterization: `daqifi-python-test-suite/benchmarks/`.

---

## Concrete product‑page edits (before → after)

**Hero / headline** — *overstated, correct down:*
- Before: "Up to 20kHz×1ch, or 9kHz×16ch = 144ksps aggregate"
- After: **"Up to 15 kHz on a single channel over USB. Rates above the safe cap are refused, and the board counts the samples it drops (firmware 3.11.0 and later)."** Add "or 78,736 samples/s aggregate across 16 channels" only once 4,921 Hz is re‑validated (footnote ⁵); until then quote no aggregate figure.

**USB streaming line** — *overstated, correct down:*
- Before: "USB streaming: 144ksps · PB 16ch @ 9 kHz (5T1+11T2)"
- After, *once 4,921 Hz is re‑validated (footnote ⁵)*: **"USB streaming: up to 78.7 kS/s — Protocol Buffers, 16 ch @ 4,921 Hz (5T1+11T2), zero‑loss enforced cap."** Until then, remove the 144 ksps line rather than replace it.

**MicroSD logging line** — *on hold:*
- Before: "MicroSD logging: 64ksps · PB 16ch @ 4 kHz (5T1+11T2)"
- After: **on hold (2026‑12‑26)** — do not publish a MicroSD figure; see the dated note at the top. The current 64 kS/s line is above even the June walk‑down and should come down.

**WiFi streaming line** — *on hold:*
- Before: "WiFi streaming: 22ksps · PB 11×T2 @ 2 kHz"
- After: **on hold (2026‑12‑26)** — do not publish a new WiFi figure; see the dated note at the top.

**No change (all verify):** "12‑bit · 4,096 levels", "16 analog inputs (0–5 V)",
"16 digital I/O", "802.11n WiFi (AP + Station)", "USB 2.0", "4000 mAh".

**Add:** the safe‑cap statement (rates above the safe cap are refused, and the board counts the samples it drops; firmware 3.11.0 and later); CSV‑vs‑ProtoBuf as a user choice (CSV ≈0.5 MB/s
USB wire rate, precision not recorded: [#1750](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1750)); the firmware basis ("Firmware basis" at the top) for auditability.

**Fix:** the linked datasheet PDF (`Nyquist_1.pdf`, 2023 link) is an **image‑only 2021
photo** with no extractable spec text — regenerate it as a real text/spec sheet.

---

## DO NOT PUBLISH (device rejects these)

| Number | Why it's wrong for marketing |
|---|---|
| 20 kHz × 1 ch | NOCAP/burst; today's enforced 1‑channel cap is 15,798 Hz (Protocol Buffers) / 15,263 Hz (CSV), and 15 kHz is the validated rate |
| 9 kHz × 16 ch / 144 ksps | exceeds enforced 4,921 Hz / 78,736 S/s; rejected `‑222` |
| 5 kHz × 16 ch / 80 kS/s | above today's 4,921 Hz cap; rejected `‑222` since v3.6.2 |
| USB CSV 16 ch @ 7 kHz → 1,798 KB/s | Session‑24 soak ceiling, above enforced cap |
| USB 10 ch CSV @ 6,000 Hz → 1,142 KB/s | pre‑#541 SPEC_TABLES measured ceiling |
| Any single‑trial figure | policy: cite soak/zero‑loss‑validated only |

---

## Validation status & pending work

- **USB CSV (all channel counts):** ✅ validated — `benchmarks/541_adc_read_path/atcap_20260612_085210.csv` (v3.6.0, no loss counted by the board from about 3 seconds after the start, unchanged v3.6.2).
- **USB Protocol Buffers at 1/5/10 channels:** ⏳ real‑ADC runs (the same 2026‑06‑12 file, no input level recorded; and 30 minutes on v3.10.0, December 2026; no loss counted by the board from about 3 seconds after the start); 30‑minute test‑pattern‑3 runs on v3.10.0 at 1 and 5 channels (everything arrived except the last 30–50 ms, which can't be checked), none at 10 channels; three runs per cell needed to publish (footnote ⁶).
- **USB Protocol Buffers, 16 channels:** ⏳ today's 4,921 Hz cap: one 30‑minute real‑ADC run and one 30‑minute test‑pattern‑3 run on v3.10.0; three needed to publish (footnote ⁵).
- **MicroSD:** ⚠️ do not quote (2026‑12‑26) — see the dated note at the top. Basis: `benchmarks/atcap_20260629_181627.csv` (v3.6.2 + #573, 60 s steps). 10 ch / 16 ch PB had come in **below** the provisional (SD cap over‑set there; derate tracked in #574).
- **WiFi:** ⚠️ do not quote (2026‑12‑26) — see the dated note at the top. Basis: `benchmarks/atcap_20260629_192641.csv` (v3.6.2 + #573, 60 s walk‑down).
- **USB+SD:** ⏳ provisional — not yet re‑validated on v3.6.2 (lower priority unless headlined).
- The real path to **higher** published numbers: the #557 cap‑headroom review (the conservative #541 event/EOS‑rate caps were retained pending review; the #525 bug they guarded is fixed in v3.6.1 — the 16‑ch USB hardware sustained 11 kHz in soak vs the 5 kHz cap of the time). Re‑validate at‑cap, then raise the caps, then market the higher figures. Tracked separately from this spec.

### Source data
- `daqifi-python-test-suite/benchmarks/541_adc_read_path/atcap_20260612_085210.csv` (USB, v3.6.0)
- `daqifi-python-test-suite/benchmarks/541_adc_read_path/SILICON_ANCHORS.md`
- `daqifi-python-test-suite/benchmarks/524_streaming_characterization/SPEC_TABLES.md`
- `docs/STREAMING_AND_ADC.md` → "Streaming Frequency Capping" (fit basis) + "ADC Architecture › Characterization results" (Session‑24 soaks)
- Caveats on these sources: see the dated note at the top.
