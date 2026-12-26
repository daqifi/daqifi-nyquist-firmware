
# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

This is the DAQiFi Nyquist firmware project - a multi-channel data acquisition device built on PIC32MZ microcontroller with FreeRTOS. The project consists of a USB bootloader and main application firmware.

## Where the rest of it went (read this before assuming something is missing)

`CLAUDE.md` is loaded into **every turn of every agent**. At 38k tokens it was
about **13% of all token spend** on this project — paid again on every turn, by
every fire, whether or not the task touched the material. On 2026-09-10 the
reference material moved into `docs/`. **Nothing was deleted or summarised**; the
text is unchanged, and each file says so at the top.

What stayed here is what a task needs *regardless of area*: how to build and
flash, which board is which, how to verify a SCPI command before using it, the
test policy, the debugging-evidence rules, and the standing rules.

| Working on… | Read |
|---|---|
| streaming, the ADC read paths, frequency caps, loss counters, benchmarks | [`docs/STREAMING_AND_ADC.md`](docs/STREAMING_AND_ADC.md) |
| concurrency/atomicity, the clock tree, task priorities, FPU, silicon errata | [`docs/MCU_REFERENCE.md`](docs/MCU_REFERENCE.md) |
| buffers, the sample pool, heap/RAM budgets, `SYSTem:MEMory:*` | [`docs/MEMORY_ARCHITECTURE.md`](docs/MEMORY_ARCHITECTURE.md) |
| SD logging, file splitting, SPI arbitration with WiFi | [`docs/SD_SUBSYSTEM.md`](docs/SD_SUBSYSTEM.md) |
| the `SYSTem:MEMory:*` claim-path gate, stream-control aliases | [`docs/SCPI_REFERENCE.md`](docs/SCPI_REFERENCE.md) |
| optimization overrides, -O3 source patches, vendored-library patches, **building the bootloader** (XC32 v2.50) and what a field update can reach | [`docs/BUILD_AND_TOOLCHAIN.md`](docs/BUILD_AND_TOOLCHAIN.md) |
| the DAC7718 or the BQ24297 charger | [`docs/PERIPHERALS.md`](docs/PERIPHERALS.md) |
| the logging system | [`docs/LOGGING.md`](docs/LOGGING.md) |
| cutting a release | [`docs/RELEASE_PROCESS.md`](docs/RELEASE_PROCESS.md) |
| NQ1/NQ2/NQ3 differences, switching build configurations | [`docs/BOARD_VARIANTS.md`](docs/BOARD_VARIANTS.md) |

**If you change behaviour these files describe, update them there.** Re-adding
that material here re-imposes the cost on every agent on every turn, which is the
whole reason it moved.
## Build Instructions

Toolchain on this station: **MPLAB X v6.30** (`C:\Program Files\Microchip\MPLABX\v6.30`), **XC32 v4.60** (also at `/opt/microchip/xc32/v4.60` Linux-side). Older v6.25 paths in scripts/history are stale — v6.25 is uninstalled.

### In MPLAB X
- **Standalone (bench) build**: exclude all linker files in Project Properties; links app at `0x9D000000`. PICkit-flash only — **never ship** (clobbers the bootloader on customer devices).
- **Bootloader-compatible (release) build**: include `old_hv2_bootld.ld`, exclude `p32MZ2048EFM144.ld`; links app at `0x9D000480`. Flash the bootloader first (`bootloader/firmware/usb_bootloader.X`), then load firmware via the DAQiFi app (`daqifi-app`) on a computer or the bootloader project's Loading menu.

### From the command line (WSL)
```bash
cd firmware/daqifi.X
"/mnt/c/Program Files/Microchip/MPLABX/v6.30/gnuBins/GnuWin32/bin/make.exe" \
  -f nbproject/Makefile-default.mk CONF=default build -j$(nproc)
# output: dist/default/production/daqifi.X.production.hex (~1 MB, standalone layout)
```
If a previous build failed, `rm -rf build dist` first.

**⚠️ Makefiles are gitignored** (`nbproject/Makefile-*.mk` are generated from `configurations.xml`), so a fresh clone has none — run the regen below (or open the project once in MPLAB X) before the first `make`. Likewise after checking out a commit that adds/removes source files: the stale on-disk makefiles fail with `No rule to make target '../src/.../<file>.c'`. Regenerate from Windows (the Linux-side `prjMakefilesGenerator` often fails with "Device pack missing"):
```bash
powershell.exe -Command 'cd "C:\Users\User\Documents\GitHub\daqifi-nyquist-firmware\firmware\daqifi.X"; & "C:\Program Files\Microchip\MPLABX\v6.30\mplab_platform\bin\prjMakefilesGenerator.bat" -v .'
```
(The repo path is this station's; the inner command also runs directly in Windows PowerShell. On a different checkout, substitute the path — or from WSL at the repo root, derive it with `cd "$(wslpath -w firmware/daqifi.X)"`.) This is critical when bisecting — every checkout needs fresh makefiles.

### Static Analysis (cppcheck)

`tools/lint/cppcheck.sh` runs cppcheck on `firmware/src/` excluding
third-party (`third_party/`, `libraries/`, `config/`). The committed
baseline `tools/lint/cppcheck-baseline.txt` is the accepted finding
set; suppressions live in `tools/lint/cppcheck-suppress.txt`.

Run locally (the default CHECKS: diffs against the baseline, exits 1 on
any difference, writes nothing — #1169):

```bash
bash tools/lint/cppcheck.sh                   # check
bash tools/lint/cppcheck.sh --write-baseline  # regenerate; refuses on any new finding
```

CI gate: `.github/workflows/cppcheck.yml` runs on every PR push that
touches `firmware/src/**` or `tools/lint/**` and **fails the check
if the new output differs from the committed baseline** (added
findings = potential bugs; removed findings = baseline drift). The
runner is Ubuntu 24.04 (cppcheck 2.13.0) — same version we develop
against locally.

When the gate fails:
- New findings (`+` lines in the diff) → either fix the bug or, if
  it's a false positive, add a suppression to
  `tools/lint/cppcheck-suppress.txt` and regenerate the baseline.
- Removed findings (`-` lines) → someone fixed an existing finding;
  regenerate the baseline (`bash tools/lint/cppcheck.sh --write-baseline`) and commit
  the updated `cppcheck-baseline.txt`.

The baseline is **NOT empty**: it records the pre-existing findings accepted
at #1309 Phase 1, minus those fixed since. The committed
`tools/lint/cppcheck-baseline.txt` is authoritative; this file deliberately
keeps no current count, because a count here goes stale with every fix.
(History: 231 at #1309 Phase 1; #1315 then resolved the 4 warnings and the
portability finding.) Until #1309 the gate silently skipped
every FreeRTOS-including file (portmacro.h's FPU `#error` fired without
`-D__mips_hard_float=1`, and the error was suppressed), so the old empty
baseline was not evidence of cleanliness. `cppcheck.sh` now passes the define
in every pass. The comparison is **line-insensitive**
(`tools/lint/cppcheck_compare.py`: strips `:line:col`, compares the multiset),
so a line shift does not fail it but a new or duplicated finding does.
Residual: within one file, removing one finding and adding another with the
identical message and id nets to zero and passes. `cppcheck.sh` reads
`#error`s from a separate suppression-free pass and fails on any not waived
`file:line` in `tools/lint/cppcheck-preproc-allow.txt` (#1309 Phase 2).

### LOG_E budget (log_budget)

`Util/Logger.c` truncates a formatted message at **125 bytes**
(`LOG_MESSAGE_SIZE` 128 minus `LogMessageFormatImpl`'s vsnprintf and
clamp reservations) with no error and no marker — and since a remedy
is written last, the remedy is what is lost. `tools/lint/log_budget.py`
measures every `LOG_E` / `LOG_E_ONCE` / `LOG_E_SESSION` format string
in `firmware/src/` (same third-party exclusions as cppcheck) against
that ceiling, reading the ceiling **from Logger.h/Logger.c** rather
than hardcoding it. A site is a finding when its worst case is over,
**or when the worst case cannot be bounded** — an unannotated `%s`, a
`*` width, a specifier with no safe width (`%p`, `%f`), or a
non-literal format argument. Bound a `%s` with `/* log_budget: max=N */`
on or above the call, or with a precision (`%.40s`).

⚠️ **Scope is `.c` only — a `LOG_E` in a HEADER is not measured** (`SCANNED_SUFFIXES` in the checker, and the gate prints this on every run), so a format string that lives in a `.h` is outside this gate and has to be bounded by hand.

```bash
python3 tools/lint/log_budget.py --self-test      # prove the checker works
python3 tools/lint/log_budget.py                  # the gate
python3 tools/lint/log_budget.py --list           # every current finding
python3 tools/lint/log_budget.py --write-baseline # after fixing one
```

Same baseline/suppress pattern as cppcheck, **including that drift fails
in both directions**: `tools/lint/log_budget-baseline.txt` is generated,
and CI fails on findings **not** in it *and* on entries in it that are
no longer reported. A record is matched by text, so one left behind
after its finding was fixed silently re-blesses that exact message if it
comes back — fixing a site and regenerating the baseline are one commit,
not two. `tools/lint/log_budget-suppress.txt` holds permanent waivers
and **requires a reason comment above each entry**, enforced per entry
(one comment authorizes exactly one waiver). Unlike the cppcheck
baseline, records are keyed on file + reason + message text, **not line
number**, so editing anything above a `LOG_E` does not turn the gate
red. CI gate: `.github/workflows/log-budget.yml` (job **LOG_E message
budget**), same trigger scoping as cppcheck. Baseline at introduction:
105 findings, 96 of them unannotated `%s`.

### Programming with PICkit 4 (ipecmd)

Preferred wrapper on this dev station: `bash ~/.claude/skills/flash/flash.sh [--build]` (user-local helper, not repo-tracked) — builds (optional), flashes, reattaches usbipd, verifies a `/dev/ttyACM*` node appears (node presence only — board *identity* still needs the device verification protocol below). ⚠ **A flash counts only when the firmware CRC read back from the board matches the CRC of the hex you meant to program** — not when a log looks normal. On 2026-10-29 `flash.sh` (no `--build`) twice stopped right after `[1/3] Skip build`, with no `[2/3]`, no "Program Succeeded" and no error (exit 141, SIGPIPE in its staleness check), and left the board on its OLD image; only the CRC read-back caught it. If `flash.sh` stops after `[1/3]`, treat the board as NOT flashed and use the direct invocation below, which worked first time in the same session. Without the wrapper, use the direct invocation, which works anywhere:
```bash
"/mnt/c/Program Files/Microchip/MPLABX/v6.30/mplab_platform/mplab_ipe/ipecmd.exe" \
  -TPPK4 -P32MZ2048EFM144 -M \
  -F"C:\\Users\\User\\Documents\\GitHub\\daqifi-nyquist-firmware\\firmware\\daqifi.X\\dist\\default\\production\\daqifi.X.production.hex" -OL
```
(Station path shown — works pasted into Windows PowerShell/CMD too. From WSL on another checkout, derive it: `-F"$(wslpath -w firmware/daqifi.X/dist/default/production/daqifi.X.production.hex)"`.)
Watch for "Program Succeeded". Flags: `-M` = program mode, `-OL` = release the device from reset after programming (ipecmd v6.30's own `-?` help: `OL  Release from Reset(Not Applicable for PM3)`, default `Hold in reset`; an earlier revision of this file said "use loaded memories only", which that help text does not support). Gotchas: `-P` takes the device **without** the `PIC` prefix (with it: exit 36 / "Unable to locate DFP"); `-F` needs a Windows-style path (`/mnt/c/...` fails silently); `-TS<serial>` selects a specific programmer when several are attached; **`-TP` selects the programmer FAMILY and does not fall back** — `-TPPK4` for a PICkit 4 (USB `PID_9012`), `-TPPK5` for a PICkit 5 (`PID_9036`); point it at the wrong family and ipecmd simply fails to find the tool, so `flash.sh` derives it from the programmer's PID and callers pass only `--ts`; **every flash wipes NVM** (WiFi/calibration settings — restore manually via the scpi skill's `batch.sh`, using the **WiFi config sequence** in "Talking SCPI to the device" below; **no `sta_setup.batch` recipe file exists on this station** — two lanes checked independently and found nothing, see #1145 — so do not go looking for one before restoring by hand); after flashing, reattach to WSL (`usbipd attach --wsl --busid <busid>`); libscpi context is stale after flash — new SCPI patterns return `-113` until `SYST:REboot`.

### Bench tool inventory (this dev station)
| Item | Where to find it | Notes |
|------|------------------|-------|
| Lane registry (authoritative) | `~/.claude/bench/devices.conf` | Box-local, **not published here**: one row per lane with its COM port, firmware serial and PICkit serial, enforced by the bench device-guard; lane identity = worktree name. `bench whoami` prints what you own. This public repo deliberately carries no board serials, programmer serials, COM ports or SSIDs; they live only in the registry. |
| PICkits | serials in the registry | Lanes nq-a and nq-c each have a PICkit 4 (pairing PROVEN 2026-09-08 and 2026-09-10, `flash/pairing-proof.sh <lane>`); lane nq-b has a PICkit 5 (2026-09-08). Several programmers are attached, so `-TS<serial>` is **mandatory**: an unqualified ipecmd can program another lane's board, or silently program nothing. `flash.sh` derives `-TP` from the programmer's USB PID; callers pass only `--ts`. Re-run the pairing proof after re-cabling. |
| Lane boards | serial and COM port in the registry | **nq-a**: demo unit; factory cal is identity (measured 2026-09-21, all 24 channels), so it is UNCALIBRATED and not for accuracy work; fine for functional, protocol and regression work. **nq-b**: also UNCALIBRATED. Its PICkit 5 exposes its own virtual UART, also registered to nq-b, which is not a Nyquist and never answers `*IDN?`. Its `*IDN?` serial read `0` until it was reflashed: the serial is `DEVSN1:DEVSN0` silicon (`BoardConfig.c:37`), not NVM, so a `0` means *this firmware does not read DEVSN*, never that the board lacks identity. **nq-c**: NVM was blank after its proof flash, so restore WiFi and calibration and read them back before relying on either. Two further boards exist but are not attached; the next free lane name is `nq-d`. |
| MCU device target | `PIC32MZ2048EFM144` | Pass to ipecmd as `-P32MZ2048EFM144` (no `PIC` prefix; see the ipecmd gotchas above) |
| Serial port (USB CDC) | your lane's COM port, from the registry | No usbipd on this station, so no `/dev/ttyACMn`: use Windows `python.exe` or `bench serial` (asserts DTR). The board has no USB iSerial: **verify by the `*IDN?` serial**, never by port number. |
| Bench WiFi AP | SSID and credentials in `~/.daqifi.env` (chmod 600) | Never commit either. |
| Bench PC iperf2 receiver | `C:\Users\User\iperf2_server.py` (a minimal Python iperf2 TCP receiver; port is its first argument, default 5001). **No iperf2 executable was found on this station** (user profile, Program Files, `C:\temp` and `PATH` searched 2026-12-11); an earlier revision of this row named `C:\Users\User\Downloads\iperf-2.2.1-win64.exe`, which does not exist. | Its socket timeout is 0.5 s and a timeout ENDS the session, so a stall longer than that cuts a run short -- use a receiver with a longer idle tolerance for a full-length measurement. Device side: `SYSTem:WIFI:IPERF:TCPClient "<pc>",<port>,<seconds>` -- the host must be QUOTED (bare gives `-101`) -- then, per the quiescence rule, one `SYSTem:WIFI:IPERF:STATs?` after the run. |

#### ⚠️ Device verification protocol — ALWAYS run before SCPI tests

**Never identify a board by port number alone.** The stable identifier is the firmware serial (third field of `*IDN?`, `DAQiFi,Nq1,<serial>,01-02`); a port number is an enumeration artefact. Getting this wrong caused a 30-minute false bisect on 2026-05-06 — every firmware "looked the same" because the script was reading an unflashed second board.

**Which steps apply depends on whether your box has usbipd — check the inventory table above, it is per-box.**

**Boxes WITHOUT usbipd** (this station as of 2026-09-08: no bridge, no `/dev/ttyACMn`, boards on COM ports):

1. List ports and identify each natively — `bench ports`, then `bench serial COMn '*IDN?'` per port (it asserts DTR; the CDC does not answer without it).
2. Match each serial against the lane registry `~/.claude/bench/devices.conf`, and drive only the board your lane owns. `bench whoami` prints what you own.
3. A serial of `0` means *this firmware does not read DEVSN*, not that the board has no identity — reflash before concluding anything (see the nq-b row above).

**Boxes WITH usbipd** (`/dev/ttyACMn` exists; numbering follows attach order, so the same board moves between `ACM0`/`ACM1`):

1. Map busid → COM and list WSL ports:
   ```bash
   powershell.exe -Command "usbipd list" | grep "04d8:f794"
   ls -la /dev/ttyACM* 2>/dev/null || echo "no ttyACM nodes — attach may still be in progress"
   ```
2. Query each port's serial and match it to the lane registry (`~/.claude/bench/devices.conf`):
   ```bash
   for dev in /dev/ttyACM*; do
     [ -e "$dev" ] || { echo "No /dev/ttyACM* ports found."; break; }
     echo -n "$dev => "
     (echo -e "*IDN?\r"; sleep 0.5) | timeout --foreground 2s picocom -b 115200 -q -x 1000 "$dev" \
       | tr -d '\r' | grep -m1 '^DAQiFi,' || echo "<no response>"
   done
   ```
3. Store the result in a variable (`DEV_PRIMARY=/dev/ttyACMn`) for the session instead of hardcoding. Later examples in this file use the literal `/dev/ttyACM0` as a stand-in for "the primary device".

**Either way:** wrong board selected? Re-target — never detach or drive a board that is not yours; another lane may be using it, and the bench device-guard will refuse you.

### Bootloader Entry
- Hold the user button for ~20 seconds until board resets
- Release button when LEDs light solid
- Hold button again until white LED blinks to enter bootloader mode

## Architecture Overview

### Component Hierarchy
```
Main Application (FreeRTOS Tasks)
├── USB Device Task (app_USBDeviceTask)
├── WiFi Task (app_WifiTask)
├── SD Card Task (app_SdCardTask)
├── Streaming Task
└── SCPI Command Processing
    
Hardware Abstraction Layer (HAL)
├── ADC (AD7173, AD7609, MC12bADC)
├── DAC (DAC7718)
├── DIO (Digital I/O)
├── Power Management (BQ24297)
└── UI (User Interface/LEDs)

Services Layer
├── Data Encoding (JSON, CSV, Protocol Buffers)
├── Communication (USB CDC, WiFi TCP Server, SCPI)
├── Storage (SD Card Manager)
└── Streaming Engine
```

### Key Data Structures

1. **Board Configuration** (`tBoardConfig` in `state/board/BoardConfig.h`)
   - Immutable hardware configuration
   - Defines available channels, modules, and capabilities
   - Three variants: NQ1, NQ2, NQ3

2. **Board Runtime Configuration** (`tBoardRuntimeConfig` in `state/runtime/BoardRuntimeConfig.h`)
   - Mutable runtime settings
   - Channel configurations, sampling rates, triggers

3. **Board Data** (`tBoardData` in `state/data/BoardData.h`)
   - Real-time acquisition data
   - Sample buffers and timestamps

### Communication Protocols

1. **SCPI Commands** - Standard Commands for Programmable Instruments
   - Entry point: `services/SCPI/SCPIInterface.c`
   - Modules: SCPIADC, SCPIDIO, SCPILAN, SCPIStorageSD
   - Used for device configuration and control
   - **SCPI Abbreviation Rule**: each node has exactly **two** legal spellings — the **full** node, or the node **truncated at its first lowercase letter**. Nothing in between. Per node, `UPPERCASElowercase` accepts `UPPERCASElowercase` and `UPPERCASE` only:
     - `SYST:COMM:LAN:NETType` → `SYST:COMM:LAN:NETT` ✅ (short form)
     - `SYSTem:STReam:STOP` → `SYST:STR:STOP` ✅ (`STOP` is all-caps, so it has only ONE spelling — itself)
     - ⚠️ **A node with NO lowercase has exactly one legal spelling.** `SYSTem:COMMunicate:LAN:APPLY` is registered all-caps (`SCPIInterface.c`), so `APPL` is **`-113`**, not a short form. An earlier revision of this file used `APPLy → APPL` as the worked example here, which does not match what the firmware registers — verified on the device 2026-08-21. Check the pattern before abbreviating.
     - `CONFigure:ADC:OBDiag` → `CONF:ADC:OBD`, `CONF:ADC:OBDiag`, `CONFigure:ADC:OBD` … ✅ (each node independently full or short)
     - `CONFigure:ADC:OBDiag` → `CONFig:ADC:OBDiag` ❌ **`-113 Undefined header`** — `CONFig` is neither `CONFigure` nor `CONF`
     This is **stricter than "must contain all the CAPS"**, which a previous revision of this file stated: that phrasing also permits `NETMod` and `CONFig`, which the device rejects. The authority is `matchPattern` in `firmware/src/libraries/scpi/libscpi/src/utils.c:478` — `compareStr(full) || compareStr(short)`, where `compareStr` (`utils.c:347`) requires the lengths to be **equal**, so a partial prefix matches neither arm. `tools/lint/scpi_wiki_sync.py` implements this rule and pins it in `--self-test`.
     - **House rule, CI-gated (#907):** a node must yield a short form of **at least two characters**, and no two registered patterns may accept the same spelling. `tools/lint/scpi_wiki_sync.py` enforces both over the whole live table — `--style-only` runs them without a wiki clone — and CI runs it on every `SCPIInterface.c` change. A node that **starts lowercase has an empty short form** — and an empty short form does NOT mean "only the full spelling is ever legal, silently"; it means the node ALSO matches the EMPTY string (`matchPattern`'s short arm, `compareStr(pattern, 0, ...)` — `compareStr` returns true whenever both lengths are equal, including 0==0). That was `CONFigure:ADC:chanCALM`: before this fix the DEGENERATE header `CONF:ADC:` — a trailing colon with nothing after it, not even one character — matched `chanCALM`'s empty short form and silently dispatched to `SCPI_ADCChanCalmSet`, the first lowercase-start `ADC` pattern in table order (`CONF:DAC:` reached `SCPI_NotImplemented` the same way). Respelled all-caps to `CONFigure:ADC:CHANCALM`: the FULL old spelling still works (same eight letters, `compareStr` is case-insensitive), but the degenerate empty-node spelling stops matching anything and now answers `-113` — a deliberate, wire-visible narrowing (closing a latent hazard: `CONF:ADC: 1,2` used to silently write a channel's calibration slope), not the zero-wire-behaviour-change an earlier revision of this note claimed. A **one-character** short form is typeable but identifies nothing, and already collides here — `SYSTem:StartStreamData` and `SYSTem:StopStreamData` both answer `SYST:S`, and `findCommandHeader` (`parser.c:177`) takes the **first** match in table order, so `SYST:S` **starts** a stream — hardware-reproduced 2026-09-11 on an NQ1 bench board, tracked as its own defect at [#1035](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1035) rather than fixed by this gate. The only allowlisted exceptions are the four #324 legacy camelCase aliases in the stream-control migration table below; they cannot be respelled without a cross-client deprecation cycle. The gate does **not** check cross-command consistency of the same word — `ENAble` ×17, `ENABle` ×4, `ENable` ×2 and bare `EN` ×2 all ship, as do `CHannel`/`CHANnel`, `INFo`/`INFO`, `LISt`/`LIST`, `STATs`/`STATS`, plus `REboot` and `PSave`. That is #907 Part 2, deliberately untracked until this gate is in place; the gate is what stops the population growing while the compatibility question is open.

2. **USB CDC** - Virtual COM port communication
   - Implementation: `services/UsbCdc/UsbCdc.c`
   - Handles command processing and data streaming

3. **WiFi** - Network communication
   - Manager: `services/wifi_services/wifi_manager.c`
   - TCP server for remote control
   - UDP announcements for device discovery

#### Quiescence Rule — No SCPI queries during a benchmarked test

Send no SCPI to the device while a streaming or iperf2 run is in
progress — every query preempts the data path being measured (USB
SCPI = priority 7; TCP SCPI runs on the WifiTask itself).

The firmware preserves end-of-test stats in IDLE: `IPERF:STATs?`
returns `gCtx.last_stats` (frozen by `FinalizeStats`); `STR:STATS?`
survives across `StopStreamData` until the next start or
`STATS:CLEar`.

**Pattern:** `start → time.sleep(duration + margin) → single STATS query`.
Out-of-band visibility (Saleae, PC-side iperf2.log) for long runs;
never poll the device under test. Mirrored in the SCPI wiki.

#### SCPI Command Surface — keep it lean

**Before adding a new SCPI command, try to extend an existing one.** The
command table is a maintenance and documentation surface (every entry needs
a wiki row, a callback, client-library awareness); an ever-growing list is
a liability. Order of preference when adding capability:

1. **Add a parameter value to an existing setter.** A new mode almost always
   fits an existing command as another enum value. *Example (#158/#270):
   raw/no-calibration output shipped as `CONFigure:ADC:USECal 2` (0=factory,
   1=user, 2=raw) rather than a separate `CONF:ADC:RAWmode` — one command,
   backward-compatible (0/1 unchanged), no new table entry.*
2. **Add an optional parameter** to an existing command (e.g. an extra
   channel-index or flag argument) rather than a parallel command.
3. **Group under an existing namespace** (`SYST:...:`, `CONF:ADC:...`) so
   related functionality is discoverable together.
4. **Only add a brand-new command** when the capability is genuinely
   orthogonal to everything present and can't be expressed as a value/arg.

When you do extend a command, keep old values' behavior identical (append
new values at the end — don't renumber), and update the wiki row to document
the full value set. This preference is the user's standing rule (2026-07-06):
"keep our command list from blowing up."

#### SCPI Command Verification Protocol

**⚠️ CRITICAL: NEVER guess SCPI command syntax. ALWAYS verify first.**

**Mandatory Process Before Using ANY SCPI Command:**

1. **Search for the exact pattern** in `SCPIInterface.c`:
   ```bash
   grep -n "pattern.*<keyword>" firmware/src/services/SCPI/SCPIInterface.c
   ```

2. **Use the EXACT command** from the pattern definition - do not abbreviate unless testing abbreviations

3. **Verify parameter syntax** by reading the callback function implementation

**Common Mistakes to Avoid:**
- ❌ `SYST:STAR 5000` (guessed)
- ✅ `SYST:STR:START 5000` (verified from SCPIInterface.c:1521)

- ❌ `SYST:STOP` (guessed)
- ✅ `SYST:STR:STOP` (verified from SCPIInterface.c:1522)

- ❌ `SYST:STOR:SD:GET DAQiFi/file.csv` (unquoted path)
- ✅ `SYST:STOR:SD:GET "file.csv"` (quoted, verified from SCPIStorageSD.c)

**Verification Example:**
```bash
# Step 1: Search for streaming commands
grep -n "pattern.*Stream" firmware/src/services/SCPI/SCPIInterface.c
# Result: Line 1521: {.pattern = "SYSTem:STReam:START", .callback = SCPI_StartStreaming,},

# Step 2: Use exact command
device._comm.send_command("SYST:STR:START 5000")  # Correct!
```

**If you use a SCPI command without verifying it first, STOP immediately and verify the syntax.**

#### SCPI Wiki Maintenance

**When adding, modifying, or removing SCPI commands, ALWAYS update the GitHub wiki SCPI reference page.**

This is now **enforced in CI** (`.github/workflows/scpi-wiki-sync.yml` →
`tools/lint/scpi_wiki_sync.py`), because writing it down was not enough: an
audit in August 2026 found the two had drifted in *both* directions — 37
shipped commands with no wiki entry at all (including the entire
`DIO:EVENt:*` and `DIO:COUNter:*` families), and 11 documented commands that
were not registered, two of them the **old names of a renamed pair**
(`SYSTem:DIOProbe:ASSign` → `MODE`/`ROUTe`), so following the reference
returned `-113`.

The gate runs only when `SCPIInterface.c` or the checker changes. It compares
the *registered* patterns (comments stripped — the file has 16 commented-out
`.pattern` entries that are **not** shipped) against the wiki, accepting either
the full or the caps-only abbreviated form. It also fails if a row names the
wrong callback, or if the row's Example cell does not show every argument the
command accepts (counted against its `SCPI_MAXP`), written as plain commands
separated by `<br>`; reviewed exceptions are in `tools/lint/scpi-wiki-args.txt`.
**It does not check descriptions, allowed values, defaults, replies or error
codes, so a green gate does not mean the row is right.** When one of those
changes, update the row by hand. A wiki row for an unregistered
command is allowed only if the row says `NOT IMPLEMENTED` and why. Run it
locally with:

```bash
git clone https://github.com/daqifi/daqifi-nyquist-firmware.wiki.git /tmp/daqifi-wiki
python3 tools/lint/scpi_wiki_sync.py --wiki /tmp/daqifi-wiki
```

Because the wiki is a separate repo, the wiki edit cannot ride in the same PR —
push it before merging, which is precisely the step this gate exists to catch.

The wiki lives in a separate repo:
```bash
git clone https://github.com/daqifi/daqifi-nyquist-firmware.wiki.git /tmp/daqifi-wiki
```

The SCPI command reference is in `01-SCPI-Interface.md`. Update the relevant tables:
- Command tables (add/remove/modify command rows)
- Response field tables (e.g., Streaming Statistics Response Fields)
- Register bit definition tables (OPER/QUES condition bits)
- Callback function names (must match actual firmware function names)

Commit and push wiki changes after updating.

### Key Files for Understanding the System

1. **Application Entry**: `firmware/src/app_freertos.c` - Main application tasks
2. **Board Config**: `firmware/src/state/board/BoardConfig.c` - Hardware definitions
3. **Streaming Engine**: `firmware/src/services/streaming.c` - Data flow control
4. **SCPI Interface**: `firmware/src/services/SCPI/SCPIInterface.c` - Command processing
5. **HAL Drivers**: `firmware/src/HAL/ADC.c`, `DIO.c`, `DAC7718/DAC7718.c` - Hardware interfaces

### Development Considerations

- All hardware access must go through HAL layer
- **Read the PIC32 Family Reference Manual (FRM) BEFORE writing any peripheral
  register code — this MCU is complicated and the DFP header alone is not
  enough.** The device pack header gives you bit *names and positions* but NOT
  the *semantics*, enable-ordering, routing requirements, or the gotcha `Note:`
  callouts — and those are exactly where bring-up dies. The FRM section for each
  peripheral is authoritative; grep its actual text, don't infer from register
  width. Fetch the relevant section PDF from
  `ww1.microchip.com/downloads/.../ReferenceManuals/` (e.g. the 12-bit HS SAR
  ADC is **DS60001344E**), `pdftotext` it, and read the operation + register
  descriptions in full. Cite FRM `DS#`/register/bit for load-bearing claims
  (per the Debugging-discipline V-tag rule). Concrete #670 lessons the header
  hid and only the FRM revealed: the digital comparator needs **`DCMPGIEN`**
  (interrupt-enable, bit 6) set separately from `ENDCMP` — without it the event
  fires but no interrupt; the in-window condition is **`IEBTWN`**, not `IEHILO`
  (which is only "DATA < DCMPHI"); comparator/filter inputs are **limited to
  AN0–31** (`ADCCMPENx` is 32-bit by spec, not just by register width); and a
  result only reaches the comparator "if configured to use data from this
  particular sample" — a routing requirement invisible in the headers.
- **Prefer Microchip's own drivers, PLIBs, device packs, and reference code over
  rolling your own — always check what Harmony/MCC/the DFP already provides
  FIRST.** Our MCU has subtle, undocumented-in-headers sequencing that the vendor
  code already gets right; a hand-rolled register sequence will miss a routing
  or enable step (see #670). Order of preference: (1) a **Harmony driver / PLIB
  function** (`ADCHS_*`, `EVIC_*`, `GPIO_*`, `DRV_*`) — check `plib_*.h` and the
  Harmony framework/examples for the peripheral, and consider whether an MCC
  reconfigure would generate the feature before hand-rolling it; (2) **SFR
  bitfield accessors** (`ADCCON2bits.SAMC = val`) when no PLIB path exists;
  (3) **raw register writes** ONLY when no PLIB/bitfield path exists AND
  performance demands it OR SET/CLR atomic forms are needed — and then only
  after reading the FRM for that peripheral, always commenting *why* and citing
  the FRM. When you must hand-roll (no-MCC modules like REFO/comparator), still
  read the FRM init sequence first and mirror the vendor example's ordering.
- SCPI commands follow IEEE 488.2 standard
- Use FreeRTOS primitives for synchronization
- Respect board variant differences in runtime checks
- Protocol buffer definitions in `services/DaqifiPB/DaqifiOutMessage.proto`

### Debugging discipline

Hardware debugging produces confident-sounding writeups that don't survive a "how do you know that?" question unless every claim is tagged with its epistemic source. Mixing levels of evidence is how we get wedged on the wrong root cause.

**Tag every load-bearing claim:**

| Tag | Meaning | Example |
|---|---|---|
| **V** | Verified from primary source — vendor code, datasheet, errata. Cite file:line or doc number. | `m2m_hif.c:115 short-circuits hif_chip_wake when u8HifRXDone==1` |
| **E** | Empirical from a test we ran. Cite the test output + date. | `Variant C produced Bytes=0 across 4/4 trials, /tmp/iperf_simple.out 2026-05-01` |
| **I** | Inference / hypothesis linking V and E. *Mark explicitly. Always offer the experiment that would close the gap.* | `the V mechanism is plausibly the cause of the E symptom — confirm by instrumenting u8ChipSleep` |
| **X** | External authority — Microchip docs, errata, forum threads, third-party writeups. Cite URL or doc number. | `DS80000663 erratum #5 documents this PMD behavior` |
| **N** | Our own prior notes — code comments we authored, memory files, PR descriptions. **Not external authority.** | `the line-588 comment in iperf2.c (we wrote it in PR #393)` |

**Rules:**

1. **Verify before assuming.** When the user asks for a test, the first action is to confirm device state (firmware version, association, NVM) — don't assume it's the same as last session. Flashing wipes NVM. APs change state. Last week's measurement is historical.
2. **Don't say "known [hazard / bug / behavior]" without an X-class citation.** Use "observed" or "hypothesized" instead.
3. **Don't cite a code comment we authored as evidence for the claim that comment makes.** That's circular — the comment was someone's prior I or E, not independent confirmation.
4. **V + E + plausibility ≠ proof.** When the mechanism (V) and the symptom (E) match by inference (I), say so explicitly and state the experiment that would close the gap. Three Is do not equal a V.
5. **Single-trial empirical results are E, not V.** Two independent reproductions are stronger E. Still not V.
6. **A/B tests must keep the firmware build, AP, and time window adjacent.** Comparing today's measurement to a number from a different firmware build, different AP state, or three weeks ago is a different test, not a comparison. Re-measure the baseline on the same firmware in the same session.
7. **Don't extrapolate test methodology that produced the wrong answer.** If a measurement tool was wrong (e.g., #371 silent-loss accounting bug, USB CDC slow-reader), pre-fix numbers from that tool are not "the baseline minus a bug" — they are unreliable, full stop. Re-measure with the fixed tool.

**Before posting a debug summary or PR description, scan it and label each load-bearing claim. If anything labeled I is load-bearing for a decision, either upgrade to V/E/X or downgrade the conclusion.**

If the user pushes back with "is this verified?" the honest answer is to enumerate which parts are V/E/I/X/N — not to defend the conclusion as a whole.

See user-memory `feedback_debugging_discipline.md` (station-local, not in this repo) for the originating incident and the personal version of this rule.

## Bench Testing & Device Access

Build/flash mechanics live in **Build Instructions** at the top of this file — they are not repeated here.

### USB access from WSL (usbipd)

```bash
powershell.exe -Command "usbipd list"                      # find the busid of 04d8:f794 (your lane's board)
powershell.exe -Command "usbipd attach --wsl --busid <busid>"  # first attach needs admin PowerShell; --force if USBPcap is installed
sleep 2 && ls -la /dev/ttyACM*                              # verify; lsusb shows 04d8:f794 "Nyquist"
```
Re-run the attach after every flash, PC sleep, or device reboot — then run the **device verification protocol** (above) before any SCPI. Useful Windows-side checks: `netsh wlan show networks` / `show interfaces` via `powershell.exe`.

### Talking SCPI to the device

Three sanctioned paths, in order of preference:

1. **Python test suite + python-core** — mandatory for anything streaming, multi-step, or measured. `NyquistDevice` handles PB framing and clean disconnect; for unwrapped commands use `device._comm.send_command(...)`. Clone both repos to `/tmp` and `pip install --break-system-packages -e ./daqifi-python-core`. Shell pipelines (`dd | strings | grep`, picocom pipes) are unreliable for binary PB, post-stream stats, multi-step sequences, and timing.
2. **`~/.claude/skills/scpi/`** — `scpi.sh` for one-shot queries; `batch.sh` for stateful sequences (per-command `SYST:ERR?` checking, `?expected` verify directives, `${VAR}` secrets from `~/.daqifi.env`).
3. **picocom — simple non-streaming queries ONLY:**
   ```bash
   (echo -e "*IDN?\r"; sleep 0.5) | picocom -b 115200 -q -x 1000 /dev/ttyACM0 | tail -5
   ```
   Never for streaming or multi-step tests: its `-x` timeout is idle-based (a stream never goes idle → hangs forever); killing it mid-stream corrupts WSL serial state (recovery: `pkill -9 picocom; fuser -k /dev/ttyACM0; rm -f /var/lock/LCK..ttyACM0`, else physical replug); rapid open/close toggles DTR/RTS and can crash the device's CDC (Windows Code 43 → reprogram). Never use `2>&1` with picocom. Allow long drain time between large-response commands (`LISt?`, `LOG?`, `SD:GET` — `sleep 5+`) or the next query captures stale data.

For ad-hoc multi-command bench scripts, write to **your session's scratchpad directory** (the
agent harness names it in the environment preamble; it is keyed by session id, so it is isolated
by construction and needs no allowlist entry — verified 2026-10-07). `chmod +x`, `dos2unix` if
needed.

⚠ **Do NOT use a shared fixed path such as `/tmp/temp.sh` — several agents run concurrently and
it silently feeds one agent another's script or output.** Measured 2026-10-07: one lane's
eligibility script executed inside another lane's run, and the receiving lane nearly read a
foreign `head MISMATCH` as a finding about its own PR. The leaked text was plausible,
same-format and **unmarked**, so it is not detectable by reading the output. At the time
`/tmp/claude-1000/` held **511 loose files** dating back four weeks, including names any lane
would pick (`st.out`, `gate.out`, `f.txt`). The parent directory is shared too, so moving to a
different fixed filename under it does not help.

**Mark every ad-hoc script's output.** A marker is the only cheap detector, and one added
*after* you see odd output is too late — you cannot retroactively establish which lines were
yours:

```bash
# Keyed on the SESSION, not the cwd -- so the value does not change when you
# cd into a task tree. It is still PATH-DERIVED at bottom (bench_lane_id()
# prefers $BENCH_AGENT, then $HERDR_WORKSPACE_LABEL, then falls back to the
# basename of $ORCA_WORKTREE_ID's path), so it resolves nothing against the
# registry -- which is why the check below is not optional.
LANE=$(bash ~/.claude/skills/bench/bench.sh whoami | awk '/^lane:/{print $2}')
[ -n "$LANE" ] || { echo 'FATAL: cannot establish lane identity' >&2; exit 1; }
grep -qE "^[[:space:]]*$LANE[[:space:]]" ~/.claude/bench/devices.conf \
  || echo "NOTE: '$LANE' is not a registered lane (fine for the coordinator or" \
          "the main checkout; suspicious for a bench lane)" >&2
echo "### MARKER-$LANE BEGIN <what>"   # ... the script ...
echo "### MARKER-$LANE END <what>"
```

⚠ **VALIDATE the lane; never TRUST a derivation unchecked.** Three ways to get this wrong, all measured
on this station:

- `basename $(git rev-parse --show-toplevel)` — the **cwd** — yields a registry lane name in **3 of 81**
  worktrees. The other 78 are the main checkout, a lane's own *task* trees (`nq-c-fw1013`),
  purpose-named trees (`audit-965`, `build-1055`) and 49 `agent-*` subagent trees. So lane `nq-c`
  working in its own task tree would emit `MARKER-nq-c-fw1013` — not another lane's name, so no
  false attribution, but it does not resolve against the registry either.
- `bench` is **not on `PATH`**; only `~/.claude/skills/bench/bench.sh` exists.
- `$ORCA_WORKTREE_ID` is a compound — `<uuid>::C:\path\to\worktree` — so verbatim use yields a
  60-character marker containing `::` and backslashes.

**Why the `whoami` form is still the primary**, stated without overclaiming: it runs the same
basename operation, but on the **session root** rather than the cwd — and a session root is far
more often a registered lane than an arbitrary working directory, and the value **does not
change** when you `cd` into a task tree. That cwd-stability is the real advantage. It is *not* a
registry lookup, so a session rooted at `nq-c-fw1013` or `audit-965` reports exactly that, and
the NOTE in the snippet is what catches it.

⛔ **And prefer the loud failure.** `bench: not found` was impossible to miss; `basename` never
fails and always returns a *plausible* string. Swapping one for the other trades a self-announcing
error for a silent wrong value — in the one convention whose entire purpose is catching silent
wrong values. The `[ -n ... ] || exit` and the registry check above exist to keep it loud. The
registry check is a NOTE rather than a hard failure on purpose: not every session is a registered
lane (this file's own coordinator session is not), so absence means "unregistered", while a name
that is present but *wrong* is the case the marker cannot detect and you must not create.

**A wrong lane name is worse than no marker:** it stamps a name on output, and a wrong one
falsely authenticates one lane's text as another's — the exact confusion the marker prevents.
An `agent-*` subagent tree cannot name its lane from the path at all (git records no owner), so a
subagent should **inherit `$LANE` from the session that spawned it** rather than derive it.

⭐ **What the marker buys, in both directions.** It is an **authenticator you give others** and a
**detector you keep for yourself**:

| | mechanism | effect |
|---|---|---|
| protects **you** | session scratchpad | isolation — unilateral, immediate, works alone |
| protects **you** | marking *everything* you emit | foreign text arrives **unmarked**, and the gap is a structural check |
| protects **others** | `MARKER-$LANE` on your output | lets them attribute your lines — needs *them* to be marking too |

The second row is the one that is easy to miss: consistent self-marking protects you **by
absence**. In the incident this section exists for, the receiving lane *was saved by noticing* and
the foreign text was "plausible, same-format and **unmarked**" — so marking your own output is
precisely what converts that lucky noticing into a test that cannot be missed. What it does **not**
do is make your own output trustworthy to you; and *attributing* someone else's leak still needs
them to have marked it.

⚠ **The station hook currently argues the other way, and it is stale.**
`~/.claude/hooks/tmp-script-guard.sh` recommends `/tmp/temp.sh` (`:71`) and exempts it from its own
nag (`:53`) — so the shared path is frictionless while the path this section prescribes is the noisy
one. Ignore the recommendation; the scratchpad is correct. It also **misfires**: its match pattern
(`:42`) has no end anchor, so `foo.json` matches as `foo.js`, `bar.csv` as `bar.c` and `x.html` as
`x.h` — all three extensions are on the hook's own exempt list, so it nags about data files it is
documented not to care about. Both are outside this repo and tracked separately.

(Older `/tmp/temp.sh` entries remain in `.claude/settings.local.json` for compatibility; nothing
needs to be added there for the scratchpad.)

**Device state basics:** power states `0`=STANDBY, `1`=POWERED_UP (full power — required for WiFi and the DAC's 10 V rail), `2`=POWERED_UP_EXT_DOWN (low-battery). Before tests: known state (`SYST:POW:STAT 0/1` cycle if needed), drain the error queue (`SYST:ERR?` until `0,"No error"`), `ABOR` any pending operation. Don't guess SCPI syntax — see the verification protocol above (e.g. the network name is `SYST:COMM:LAN:SSID?`, the mode `NETType?`, the address `ADDRess?` — not `SSID:STR`/`MODE`/`IP`; note `SSIDStr?` is the **signal strength** (RSSI, `SCPI_LANSsidStrengthGet`), not the SSID — an earlier revision of this line cited it as the SSID getter).

**WiFi config sequence** (`NETType`: **1 = STA, 4 = AP** — `wifi_manager.h`; 0 is invalid and the setter rejects it, silently leaving the previous mode. `SECurity`: 0 = open, **3 = WPA with passphrase**)**:** **`SYST:POW:STAT 1` first, and confirm `SYST:POW:STAT?` → `1`** — after a flash the board boots to STANDBY (`0`) with the WiFi module unpowered, and every later step then answers `-200`; after a flash or a bootloader update the power state is **not** restored even though the WiFi config is (only `SYST:POW:AUTOOn 1` then `SYST:POW:AUTOOn:SAVE` would change that, which is a boot-policy decision, not part of a restore — measured on lane nq-c's board 2026-10-25). A `SYST:REboot`, by contrast, **keeps** whatever power state was set, `0` or `1` (with `AUTOOn` 0: 4 trials, nq-c's board, 2026-11-19, [#1273](https://github.com/daqifi/daqifi-nyquist-firmware/issues/1273)), so never read `POW:STAT?` as evidence that a reboot happened — the serial port dropping and coming back is the witness. A USB power cycle is untested → `ENAbled 0` → set `NETType`/`SECurity`/`SSID`/`PASs` → `ENAbled 1` → `APPLY` (all-caps; `APPL` is `-113`) → wait ~20 s → verify `ADDR?` → `SAVE` (persists to NVM — without it a reboot reverts; **every flash wipes NVM regardless**). The WiFi module itself takes ~2–3 s to initialize after power-up. AP-mode defaults: open AP `DAQiFi-XXXX` (MAC suffix auto-applied to the bare default name; user names preserved), hostname = SSID (used for DHCP Option 12 network discovery), needs POWERED_UP.

### USB CDC behavior every test must respect

- **Host must read fast — and, on the Windows-native path, read the right way.** A 500 ms poller dropped 1 MB in the same 16ch@3kHz A/B that a 1 ms reader survived clean. ⚠ **Cadence alone is not sufficient on Windows** (an earlier revision of this file said "≥1 ms read cadence = zero loss"): an `in_waiting` + `read(n)` poll silently loses whole 512-byte USB packets even at a 1 ms cadence, while one pending blocking `read(65536)` loses none — the device completed exactly 512×k more bytes than the host received in 12/12 polled attempts, and 0 lost in 6/6 blocking-read attempts (#1470). `FastReader` now holds a blocking large read on Windows (test-suite #903); `StreamingMeasurement`'s own reader still uses the poll pattern until its fix lands, so a rate shortfall measured through it on Windows may be host loss. **Before attributing a USB "drop" to firmware, compare `SYST:STR:STATS?` `UsbBytesSent` with the bytes the host received.** The firmware pipeline is leak-free — host-side reading is almost always the culprit in "USB drop" reports. Use `FastReader` (background drain) for anything streaming.
- **Delivery is bursty by design** (ZLP boundaries + one DMA transfer in flight + circular→DMA copy): `in_waiting` can read 0 while data sits in the usbipd pipeline; don't tight-poll it; allow 3+ s settle between sessions in naive scripts. Any SCPI command mid-stream "flushes" a short packet.
- **Rate measurements:** ONLY via `StreamingMeasurement` (`test_harness.py`) — PC-controlled window opened at first data byte, closed before STOP; wall-clock around SCPI start/stop adds ~10 % error, and the older first-byte-time SPS calculation caused ~10–15 % run-to-run variance (fixed by blocking FastReader + sleep-duration denominator — variance now near zero). `is_csv=True` counts rows; WiFi/SD pass `wait_for_serial=False`. Historical reference point: USB CSV 16ch@3kHz = 795 KB/s, 0 drops. It was measured before the 252 MHz cap refits (#595/#600/#712, see `docs/STREAMING_AND_ADC.md`), and 3 kHz may no longer be an accepted 16-channel CSV rate. Do not reuse the figure: query `CONFigure:CAPabilities:JSON?` for the enforced cap, and re-measure at or below it.
- **A CDC "wedge" from rapid serial open/close is almost always a HOST/method artifact, not firmware — verify before chasing it.** Realistic churn (DTR asserted, as pyserial / any real client does) runs clean (bench-verified 2026-07-19: 15 cycles, 0 errors, device healthy before+after). The apparent "wedge" (Write → *"semaphore timeout"*) shows up when opening *without* asserting DTR (`.NET SerialPort` defaults `DtrEnable=false`) or through the WSL/usbipd reconnect handshake — a fresh reflash + one careful DTR-asserted probe recovers it, no firmware change. The one genuine firmware heap-leak wedge (**#684**: WINC HIF semaphore leaked ~88 B per `SYST:COMM:LAN:POWer` toggle → `vApplicationMallocFailedHook` at `freertos_hooks.c:137`, ~round 87) is **fixed in #685** — hardware-verified 2026-07-19: `HeapFree` dead-flat across 24 `LAN:POWer` toggles (a leak would decline ~88 B/toggle). **Before investigating any CDC-wedge report, `gh pr list --state all --search` the symptom first** — this exact wedge was re-derived from scratch for hours in one session because that check was skipped. mdb can read the crash state on a *DEBUG_RUN* build on your lane's board (`-p 0`; take the port from the lane registry or `bench whoami`, never a remembered number), but the debug image no longer fits RAM without a ~4 KB `STATIC_POOL_SIZE` trim.

### Long-running bench runs

- **Always `python3 -u`** (or `PYTHONUNBUFFERED=1`) for background runs — block-buffered stdout looks empty and is lost on kill. Never wrap a real run in a tight `timeout` — per-trial SCPI overhead alone is ~15–20 s, so runs outlast naive estimates; reserve `timeout` for genuinely-bounded one-shot probes and size it generously. Watch the PID or the per-row-fsynced CSV instead (the CSV is the reliable progress signal).
- **Sustained high-rate USB → run Windows-native** (`python.exe` against your lane's COM port — take it from the lane registry or `bench whoami`, never a remembered number — with the repo cloned under `C:\`): the cumulative ISR=-1/unreadable-STATS wedge under back-to-back high-rate trials is a WSL/usbipd artifact. On a box that HAS usbipd, WSL `/dev/ttyACMn` is fine for low-rate/control-plane SCPI; on a box without it there is no such node and the native path is the only path. (Separately: WSL-launched python silently drops inbound UDP — use PowerShell-native tooling for UDP tests.)
- Don't echo test results to the console for their own sake — observe, then report a summary.

### Git Configuration
- Ignore line ending changes when reviewing diffs (Windows/Linux compatibility)
- ALWAYS test changes that affect device behavior on hardware before committing (docs/CI/lint-only changes are exempt)
- Use descriptive commit messages that explain the problem and solution

### Commit Message Format

**Conventional Commits**: `<type>(<scope>): <subject>` + body + footer. Types: `feat`, `fix`, `docs`, `style`, `refactor`, `perf`, `test`, `build`, `ci`, `chore`. Imperative present tense ("fix", not "fixed"); subject ≤ 72 chars; reference issues/PRs in the footer; `BREAKING CHANGE:` footer when applicable.

```
fix(power): enable BQ24297 OTG mode for battery operation

The device was powering off when USB disconnected due to insufficient
voltage for the 3.3V regulator. OTG boost mode provides 5V from battery.

Fixes #23
```

### How we test (policy)

**RULE (user standing rule, 2026-07-06): every firmware PR ships with a
regression test in `daqifi-python-test-suite`.** When you open a PR that
changes device behavior, a companion test that exercises the new behavior
(and would fail on the old firmware) must land in the suite — committed and
referenced in the PR body. Prefer building it from `test_harness.py`
primitives; if the test needs a new reusable capability, add it to the
harness (not a one-off in the script) so the next PR reuses it. Exempt:
docs-only, lint-only, comment-only, and pure-refactor PRs with no behavior
change. If bench hardware is occupied when the PR opens, the test is still
committed and the run is queued (note it in the PR); the test existing is
the requirement, not that it has run yet.

All **durable regression tests** — firmware regression, MCP integration, client SDK validation, throughput characterization — live in **`daqifi-python-test-suite`**. The full policy is in [`docs/HOW_WE_TEST.md`](https://github.com/daqifi/daqifi-python-test-suite/blob/main/docs/HOW_WE_TEST.md) in that repo (private, see `docs/README.md` for access); the short version:

1. **Anything you'd run again** — regression checks, ceiling sweeps, endurance soaks, integration validation — lives in `daqifi-python-test-suite`. Firmware-internal unit tests (boot self-tests, cppcheck, `mdb`-driven device tests) stay in the firmware repo.
2. **Build tests from modular pieces** in `test_harness.py` (`StreamingMeasurement`, `ReliableSCPI`, `FastReader`, `build_result_row`, `format_sd_card`, `derive_targets_from_csv`, etc.). New utilities go in the harness, not your script. New scripts that re-implement existing primitives get flagged in review.
3. **A test run = a recipe.** Either YAML (`comprehensive_test.py` pattern) or Python script with CLI flags (`test_overnight_characterization.py` pattern). Both are valid.
4. **Every run logs its complete recipe + version triplet** to a sidecar `<script>_<timestamp>.meta.json`: firmware `*IDN?` + firmware version + test-suite git SHA (`test_harness.collect_run_metadata`). Two runs with the same triplet should produce comparable CSVs; that's the **repeatability key**.
5. **Every benchmark emits the canonical CSV shape** documented in [`docs/CSV_SCHEMA.md`](https://github.com/daqifi/daqifi-python-test-suite/blob/main/docs/CSV_SCHEMA.md). New `SYST:STR:STATS?` firmware fields flow through automatically — no script changes needed.

**Carve-out for ad-hoc bench exploration.** Quick interactive commands — `picocom` one-liners, single SCPI queries, a throwaway script in your session scratchpad to validate a hunch before writing the real test — are fine and have their own conventions documented in the "Bench Testing & Device Access" section above. The policy here applies when the question is "will this break if I change X next month?" — that answer lives in a versioned script in `daqifi-python-test-suite`, not in your shell history.

When you're touching the firmware in a way that needs a regression check, your first move is to find or write a script in `daqifi-python-test-suite` that exercises it. Don't put **regression** bench-validation logic in the firmware repo (the carve-out above is for one-off exploration only, not for tests that should keep running). Don't reproduce harness primitives.

### DAQiFi Test & API Repositories

Companion repos at https://github.com/daqifi:

| Repo | What it is |
|---|---|
| **daqifi-python-core** | Python API (`NyquistDevice`, streaming, discovery; pyserial ≥3.5) |
| **daqifi-python-test-suite** | The firmware test suite — `test_harness.py` primitives, `comprehensive_test.py`, characterization/regression scripts, `benchmarks/` data |
| **daqifi-core** / **daqifi-app** | .NET library (SCPI/Protobuf/Serial+TCP) / the DAQiFi app for Windows, macOS, Linux, Android and iOS (in-app firmware updater; was `daqifi-avalonia`) |
| daqifi-java-api · daqifi-node · daqifi-labview · daqifi_nyquist_arduino · daqifi-core-example-app | Other client bindings/examples |

**Client compatibility means `daqifi-app`** (operator, 2026-12-25). When a firmware change could affect a client, check it against `daqifi-app` and the `Daqifi.Core` version it pins. `daqifi-desktop`, the old Windows WPF app, is retired: don't hold a firmware change for it, and don't file issues there.

**Key validation scripts** (clone both Python repos to `/tmp`, `pip install -e ./daqifi-python-core`):

| What to validate | Script | Duration |
|-----------------|--------|----------|
| Real-ADC value liveness + cap boundaries (#539/#541) | `test_541_adc_value_liveness.py` (needs the 2 V bench rig) | ~10 min |
| Streaming throughput ceilings | `test_overnight_characterization.py` (`--at-cap --walk-down` for soak validation) | hours |
| Quick ceiling check | `test_interface_ceilings.py` | ~30 min |
| Data loss counters | `test_silent_loss_observability.py` | ~3 min |
| Test pattern integrity | `verify_test_patterns.py --run-all` (`--download` = deterministic SD-card verification, immune to USB burstiness) | ~10 min |
| A/B branch comparison | `test_ab_comparison.py` | ~20 min |
| Full device validation | `comprehensive_test.py` | ~5 min |

**Critical rule:** any test that measures streaming rate MUST use `StreamingMeasurement` from `test_harness.py` (see USB CDC section above).

### Known Issues and Workarounds

1. **USBPcap Filter**: Interferes with device passthrough
   - Use `--force` flag if needed
   - Or program from Windows side directly

2. **Line Ending Issues**: Windows creates CRLF in scripts
   - Fix with: `dos2unix script.sh` or use `sed -i 's/\r$//'`
   - Or create scripts directly in WSL

3. **Permission Prompts**: Even with wildcards, complex commands may prompt
   - Keep commands simple
   - Use script files instead of complex one-liners
   - Batch related commands together

4. **wolfSSL Must Stay at v5.4.0**: MCC Content Manager pushes wolfSSL v5.7.0 which **breaks the build** (confirmed Microchip bug — missing `types.h`, `WOLF_ENUM_DUMMY_LAST_ELEMENT` macro errors, `NO_BIG_INT` conflicts). See [Microchip forum thread](https://forum.microchip.com/s/topic/a5CV4000000249BMAQ/t397847). After any MCC session, revert wolfSSL changes:
   ```bash
   git checkout -- firmware/src/third_party/wolfssl/
   git clean -fd -- firmware/src/third_party/wolfssl/
   git checkout -- firmware/src/config/default/harmony-manifest-success.yml
   git checkout -- firmware/daqifi.X/nbproject/configurations.xml
   # Then regenerate Makefiles and remove references to deleted wolf files
   # (dilithium, kyber, xmss, lms, sphincs, sm2/3/4, hpke)
   ```

### Standing Rules

- PIC32 TRIS convention is 1=input and 0=output
- When implementing new code/features remember we have multiple configurations (NQ1/NQ3) — keep all the structs consistent as well as the handling functions, etc.
- Always verify SCPI command syntax — don't guess (see the verification protocol above).
- When writing about timing/cadence, use concrete units with a source reference (e.g. "called every ~100 ms from `Power_Tasks()`"), avoid bare "every tick" unless the RTOS tick is truly meant, and distinguish "function is called" from "function performs I2C/SPI/network work".
- Don't generate analysis docs or the like unless asked.
- All errors go through the error logging function and are never sent out in the stream. On error, the SCPI command returns the error through its own handling; the user calls `SYSTem:LOG?` to learn what the error was.
- SCPI data visibility principle: prevent users from operating with improper settings (return SCPI errors for config problems like reading disabled channels), but maximize visibility into device health. When data is stale (e.g., monitoring channels frozen during OBDiag=0 streaming), show last-known values with age indicators rather than hiding them. Error on config problems, inform on stale data.
- **Guard against accidents and real conditions, not sabotage** (operator, 2026-12-22). A check, guard or test exists to catch an accidental regression (a code-generator re-run, a typo, a bad merge) or a condition the device or host can really meet (a card that pauses, a dropped reply, a power cut, a second client). Do not add code, test cases or checker logic whose only job is to defeat deliberately crafted input: hand-sabotaged generated files, decoy commented-out code, adversarial YAML or macro tricks, or a race that needs a second actor to hit an exact millisecond window.
  - **Inadvertent sabotage is IN scope** (operator, 2026-12-23: "we need to protect against 'inadvertent sabatoge' such as accidently connecting mid test or something similar"). Someone accidentally connecting an app mid-test, a port re-enumerating as another board, a host stall, or a write timeout is a real condition. Protect against it. Only DELIBERATE tampering, or a race that needs a second actor to hit an exact millisecond window, is out of scope. When timing is involved, state how long the window is.
  - **Exception, and it is strict:** anything that crosses a trust boundary. Bytes arriving over USB or WiFi, and files a user supplies, are untrusted, and the device must stay secure against them.
  - **When a review finding needs a sabotage-only scenario,** classify it out of scope with one line saying how it would be reached. Do not fix it, ticket it, or run another round for it. The coordinator records the acceptance, citing this rule.
  - **Why:** one host check (fw#1645) grew through four review rounds of findings that each needed someone to hand-craft our own generated sources.
- **Boot never writes the factory ADC-calibration slot (#908).** When the factory-cal load in `app_SystemInit` (`app_freertos.c:945`) fails — a blank page (every flash wipes NVM) or a bad checksum — the runtime keeps its identity defaults (`CalM = 1`, `CalB = 0`), boot emits one `LOG_E`, and `CONF:CAP:JSON?` reports `identity.cal.factory_present: false`, `source: "identity"` (`SCPI_CapabilitiesJsonGet`). Boot used to save those identity values into the factory slot, after which every boot loaded them as a genuine calibration and "never calibrated" could no longer be told apart from "calibrated". The flag is not persisted but re-derived from a real NVM operation -- boot's load result, or a successful `CONF:ADC:SAVEFcal`, which clears it immediately (`SCPIADC.c`'s `CalSaveCommon`) rather than waiting for the next reboot to catch up.
