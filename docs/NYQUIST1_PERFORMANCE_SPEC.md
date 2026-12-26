# DAQiFi Nyquist‑1 — Streaming Throughput Spec (source of truth for marketing)

**Firmware basis:** v3.6.2 (current shipping). The enforced streaming caps were set
at v3.6.0 (#541 read‑path / scan‑bound release) and are **unchanged through v3.6.1
and v3.6.2** — neither touched the cap math.
**Last updated:** 2026‑06‑29.
**Note (2026‑12‑26):** the table's figures are from June 2026 measurements on v3.6.x, except the two USB + SD rows, which are older (v3.5.x‑era, 2026‑05‑28; see ⏳ below). The dated notes further down report later runs: WiFi CSV and JSON, WiFi Protocol Buffers, and MicroSD. **Where a dated note (2026‑12‑26) says not to quote a figure, it overrides any "validated" or "zero‑loss" wording elsewhere in this document; nothing it covers is an instruction to publish.** Measurements on current firmware replace them with the next release.
**Maintainer note:** this doc is the canonical source the web agent uses to update
<https://daqifi.com/products/nyquist-1/>. Every number here is a **firmware‑enforced,
zero‑loss cap** — the rate a customer can actually set via `SYST:STR:START` and
receive *complete* data. Burst / NOCAP / soak‑ceiling numbers are deliberately
excluded (the device **rejects** them with SCPI `‑222`).

---

## ⚠️ The current product page OVERSTATES throughput — correct it down

The live page headlines rates the firmware does **not** allow:

| Live page claim | Firmware‑enforced reality (v3.6.2) |
|---|---|
| "Up to 20 kHz × 1 ch" | **15 kHz × 1 ch** |
| "9 kHz × 16 ch = 144 ksps" / "USB streaming: 144 ksps" | **5 kHz × 16 ch = 80 kS/s** |

A customer cannot set 20 kHz (1 ch) or 9 kHz (16 ch) and get complete data — the
device caps and rejects. Publishing those is a failed‑bench‑test risk. Use the
verified numbers below.

---

## Verified enforced caps — per‑channel rate (Hz) and aggregate (samples/s)

Config per cell: 1 ch = 1×T1 · 5 ch = 5×T1 · 10 ch = 5T1+5T2 · 16 ch = 5T1+11T2
(OBDiag OFF). T1 = dedicated simultaneous‑conversion ADC; T2 = shared‑scan ADC.
Aggregate = channels × per‑channel rate.

> **CSV voltage precision not recorded ([#1750](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1750)).** The CSV runs behind this table did not record their voltage precision (`CONFigure:VOLTage:PRECision`). At the default of 4 decimals the CSV encoder formats each value as a decimal, which costs encoder CPU and makes each row longer, so sustained CSV rates can be lower than shown. Numbers measured at 4 decimals will replace them with the next release. The Protocol Buffers rows are binary and not affected.
>
> Since [#1748](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1748) (2026‑12‑26), above 4 decimals the firmware lowers the transport term of the CSV and JSON caps, in proportion to the longer rows. The cap drops wherever that term is the one that binds: always on WiFi, SD and USB + SD; on USB, for most JSON configurations with OBDiag on (the default) and a few with OBDiag off. USB CSV cells are bound by the ADC term, which #1748 does not scale; separately, the USB CSV 1‑channel cap with OBDiag off drops above 4 decimals because its ADC term is fitted only up to 4. `CONF:CAP:JSON?` reports which term binds for the current configuration (`streaming.cap_terms`). In raw output mode (`CONF:ADC:USECal 2`) values are integer codes, so precision does not change the row and #1748 changes nothing. At the default of 4 nothing changes.

| Interface | Encoding | 1 ch | 5 ch | 10 ch | 16 ch (aggregate) | Status |
|---|---|--:|--:|--:|--:|:--:|
| **USB** | Protocol Buffers | **15,000** | 10,000 | 6,260 | **5,000 (80,000 S/s)** | ✅ validated |
| **USB** | CSV | 15,000 | 5,666 | 3,090 | 2,000 (≈494 KB/s wire) | ✅ validated |
| **MicroSD** | Protocol Buffers | **9,000** | 7,500 | 4,500 | **3,750 (60,000 S/s)** | ⚠️ do not quote ³ |
| **MicroSD** | CSV | 7,500 | 2,470 | 1,900 | 1,500 | ⚠️ do not quote ³ |
| **WiFi** (typical AP)¹ | Protocol Buffers | 5,175 | 3,971 | 3,475 | 3,021 (48,336 S/s) | ⚠️ do not quote ⁴ |
| **WiFi** (typical AP)¹ | CSV | 4,675 | 2,857 | 1,666 | 1,111 | ⚠️ do not quote ⁴ |
| **USB + SD** | Protocol Buffers | 8,000 | 6,000 | 5,250 | 3,000 | ⏳ provisional |
| **USB + SD** | CSV | 8,000 | 3,000 | 1,500 | 1,000 | ⏳ provisional |

✅ **validated** = at‑cap, zero‑loss soak on the v3.6.0 read path (2026‑06‑12, USB
28/28 cells PASS), unchanged through v3.6.2.
⏳ **provisional** = from the #524 fit‑basis / Session‑24 soak (v3.5.x‑era);
**being re‑validated at‑cap on v3.6.2 this session** — do not publish until ✅.
¹ WiFi caps are **worst‑night‑observed** (real link varies ~1.5× night‑to‑night);
always publish with a "typical 2.4 GHz AP, link‑dependent" qualifier.
⁴ **WiFi validated 2026‑06‑29** (v3.6.2 + #573, full‑matrix 60 s walk‑down,
**all headline cells PASS at the enforced cap, zero WiFi drops**,
`benchmarks/atcap_20260629_192641.csv`). Tonight's link was good — these are the
enforced caps holding on a typical AP; per ¹ a worse link can still drop at these
rates (the firmware enforces the cap regardless; runtime AIMD #523 would harvest
good‑link headroom). The 16‑ch PB cell (3,021 Hz) supersedes the inflated v3.5.0
~4,565 Hz (pre‑#540 scan‑skip basis). Required a clean‑state device — see #576
(a heap leak degraded the first attempt).
³ **MicroSD validated 2026‑06‑29** (v3.6.2 + #573, 60 s walk‑down zero‑loss soak,
`benchmarks/atcap_20260629_181627.csv`). Two cells came in **below the old provisional
because the firmware SD cap is over‑set there** (10 ch PB enforced 5,198 → zero‑loss
4,550; the prior 6,000/5,000 dropped samples) — the table publishes the **zero‑loss
rate**, not the over‑set cap. The cap derate is tracked in **#574**.

**SD close not confirmed (noted 2026‑12‑26); do not quote the MicroSD rows:** the MicroSD and USB + SD runs behind this table read the loss counters after `SYSTem:STReam:STOP` without confirming that the SD file had finished closing. STOP waits at most 5 s; a longer close counts the bytes it could not write only when it ends, so a loss there could go uncounted. The test harness fix is tracked in [daqifi-python-test-suite#1231](https://github.com/daqifi/daqifi-python-test-suite/issues/1231).

> **WiFi, 2026‑12‑26 ([#1640](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1640)):** the WiFi rows' "validated" rests on 60 s runs and has not held up in longer runs.
> - **Protocol Buffers, released v3.10.0, 30‑minute runs:** PB 16 ch at 3,021 Hz lost 1,608 samples. **Do not quote the WiFi Protocol Buffers row either.**
> - **Firmware 0ca684b0 (v3.10.0 line; five commits before the tag, not itself a release), 120 s runs, three per cell:** CSV 1 ch at 4,675 Hz lost samples in 1 of 3, CSV 5 ch at 2,857 Hz in 2 of 3, and JSON 5 ch at 1,428 Hz in 2 of 3.
> - **Unreleased main with the Wi‑Fi buffer fix ([#1741](https://github.com/daqifi/daqifi-nyquist-firmware/pull/1741)), 30‑minute runs, one bench board, precision 4, OBDiag on:**
>   - CSV 16 ch at 1,111 Hz lost samples in both of its two runs. One of the two also had a 17 s delivery stall, which accounts for most of that run's loss.
>   - CSV 10 ch at 1,666 Hz lost samples in its one run.
>   - CSV 1 ch at 4,675 Hz and JSON 5 ch at 1,428 Hz ran clean, one run each. No release contains this fix yet.
>
> Observed: the losses fell in 10–15 s stretches in which the PC received less than these cells produce. Whether the cause is the access point, the board or the PC's reader is not yet known (#1640). **Do not quote any WiFi figure (Protocol Buffers, CSV or JSON)** until #1640 is resolved and a release that contains #1741 has been measured.

---

## Headline numbers (defensible today — USB, validated)

- **Per channel:** **up to 15 kHz/channel** (USB, 1 channel, zero‑loss).
- **Aggregate:** **up to 80,000 samples/s** (USB, Protocol Buffers, 16 channels @ 5 kHz).
- **Wire rate:** **≈0.5 MB/s** CSV straight off USB (16 ch @ 2 kHz, `pc_kbps` ≈ 494). Its voltage precision was not recorded; see the note above the caps table ([#1750](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1750)).

### Headline copy options (use only these — all V)
- "Stream **15 kHz on a single channel** or **80,000 samples/s across all 16** — USB, with **guaranteed zero data loss**."
- "Up to **15 kHz per channel**, zero data loss."
- "Up to **80 kS/s aggregate** (16 channels), guaranteed complete."

### The differentiator to lead with
**Guaranteed zero‑loss streaming:** rates above the safe cap are *rejected*, never
silently dropped. (v3.6.0 #541 made Type‑1 channel *values* fresh at rate; #524 made
caps format‑aware so a quoted rate is one you actually receive intact.)

---

## Methodology footnote (the skeptic's version — include near the spec table)

> Rates are firmware‑*enforced* zero‑loss caps on Nyquist‑1 firmware **v3.6.2**,
> measured at‑cap (USB cells validated 2026‑06‑12 with 120 s+ soaks on the v3.6.0
> read path — every cell PASS, zero bytes lost; the WiFi and MicroSD cells rest on
> 60 s walk‑downs). "Per‑channel rate" is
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
- After: **"Up to 15 kHz per channel, or 80,000 samples/s aggregate across 16 channels — USB, with guaranteed zero data loss."**

**USB streaming line** — *overstated, correct down:*
- Before: "USB streaming: 144ksps · PB 16ch @ 9 kHz (5T1+11T2)"
- After: **"USB streaming: up to 80 kS/s — Protocol Buffers, 16 ch @ 5 kHz (5T1+11T2), zero‑loss enforced cap."**

**MicroSD logging line** — *on hold:*
- Before: "MicroSD logging: 64ksps · PB 16ch @ 4 kHz (5T1+11T2)"
- After: **on hold (2026‑12‑26).** Do not publish a MicroSD zero‑loss figure. The 60 kS/s (16 ch @ 3.75 kHz) walk‑down of 2026‑06‑29 read its loss counters without confirming that the SD file had finished closing, so a loss could go uncounted (see the note under the spec table). Re‑measure after [daqifi-python-test-suite#1231](https://github.com/daqifi/daqifi-python-test-suite/issues/1231) before publishing any SD rate. The prior 4 kHz / 64 kS/s line is above that walk‑down and should not stay either.

**WiFi streaming line** — *on hold:*
- Before: "WiFi streaming: 22ksps · PB 11×T2 @ 2 kHz"
- After: **on hold (2026‑12‑26).** Do not publish a WiFi figure. On released v3.10.0, PB 16 ch at 3,021 Hz lost 1,608 samples in a 30‑minute run ([#1640](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1640)); the ~48 kS/s figure rests on 60 s walk‑downs (2026‑06‑29). Re‑measure in longer runs once #1640 is resolved.

**No change (all verify):** "12‑bit · 4,096 levels", "16 analog inputs (0–5 V)",
"16 digital I/O", "802.11n WiFi (AP + Station)", "USB 2.0", "4000 mAh".

**Add:** a zero‑loss‑guarantee statement; CSV‑vs‑ProtoBuf as a user choice (CSV ≈0.5 MB/s
USB wire rate, precision not recorded: [#1750](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1750)); the firmware‑version basis (v3.6.2) for auditability.

**Fix:** the linked datasheet PDF (`Nyquist_1.pdf`, 2023 link) is an **image‑only 2021
photo** with no extractable spec text — regenerate it as a real text/spec sheet.

---

## DO NOT PUBLISH (device rejects these)

| Number | Why it's wrong for marketing |
|---|---|
| 20 kHz × 1 ch | NOCAP/burst; enforced cap is 15 kHz |
| 9 kHz × 16 ch / 144 ksps | exceeds enforced 5 kHz/80 kS/s; rejected `‑222` |
| USB CSV 16 ch @ 7 kHz → 1,798 KB/s | Session‑24 soak ceiling, above enforced cap |
| USB 10 ch CSV @ 6,000 Hz → 1,142 KB/s | pre‑#541 SPEC_TABLES measured ceiling |
| Any single‑trial figure | policy: cite soak/zero‑loss‑validated only |

---

## Validation status & pending work

- **USB (PB + CSV, all channel counts):** ✅ validated — `benchmarks/541_adc_read_path/atcap_20260612_085210.csv` (v3.6.0, zero‑loss, unchanged v3.6.2).
- **MicroSD:** ⚠️ on hold 2026‑12‑26 — the 2026‑06‑29 walk‑down (`benchmarks/atcap_20260629_181627.csv`, v3.6.2 + #573, 60 s steps) read its counters without confirming the SD close; re‑measure after daqifi-python-test-suite#1231. 10 ch / 16 ch PB had come in **below** the provisional (SD cap over‑set there; derate tracked in #574).
- **WiFi:** ⚠️ do not quote (2026‑12‑26, [#1640](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1640)) — on released v3.10.0, PB 16 ch at 3,021 Hz lost 1,608 samples in a 30‑minute run; CSV and JSON cells lost samples in 120 s runs on firmware 0ca684b0 (v3.10.0 line) and in 30‑minute runs on unreleased main (see the WiFi note under the spec table). The 2026‑06‑29 basis (`benchmarks/atcap_20260629_192641.csv`, v3.6.2 + #573) is a 60 s walk‑down.
- **USB+SD:** ⏳ provisional — not yet re‑validated on v3.6.2 (lower priority unless headlined).
- The real path to **higher** published numbers: the #557 cap‑headroom review (the conservative #541 event/EOS‑rate caps were retained pending review; the #525 bug they guarded is fixed in v3.6.1 — the 16‑ch USB hardware sustained 11 kHz in soak vs the 5 kHz enforced cap). Re‑validate at‑cap, then raise the caps, then market the higher figures. Tracked separately from this spec.

### Source data
- `daqifi-python-test-suite/benchmarks/541_adc_read_path/atcap_20260612_085210.csv` (USB, v3.6.0)
- `daqifi-python-test-suite/benchmarks/541_adc_read_path/SILICON_ANCHORS.md`
- `daqifi-python-test-suite/benchmarks/524_streaming_characterization/SPEC_TABLES.md`
- `docs/STREAMING_AND_ADC.md` → "Streaming Frequency Capping" (fit basis) + "ADC Architecture › Characterization results" (Session‑24 soaks)
- Caveats on these sources (noted 2026‑12‑26):
  - `atcap_20260629_181627.csv` (MicroSD) and the USB + SD basis did not confirm the SD file close before reading the loss counters ([daqifi-python-test-suite#1231](https://github.com/daqifi/daqifi-python-test-suite/issues/1231)).
  - The WiFi CSV cells of `atcap_20260629_192641.csv` are 60 s runs; the 30‑minute re‑runs are on [#1640](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1640).
