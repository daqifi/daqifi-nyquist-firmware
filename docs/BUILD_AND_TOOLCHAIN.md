# Build & toolchain details

> Split out of `CLAUDE.md` on 2026-09-10. That file is loaded into **every turn of
> every agent**, and at ~38k tokens it was ~13% of all token spend; this material is
> reference — needed when you work in this area, not on every task. **It is
> unchanged, not summarised.** Read it in full before changing anything it
> describes, and update it here rather than re-adding it to `CLAUDE.md`.

Per-file optimization overrides, the source patches -O3 requires, the behavioural patches to vendored third-party sources, and the known linker issue.

---

### Compiler Optimization Level

The project builds with **-O3** globally, with per-file overrides where needed. This required patches to fix false positives and third-party incompatibilities:

### Per-File Optimization Overrides

| File | Optimization | Reason | Permanent? |
|------|-------------|--------|-----------|
| `third_party/wolfssl/wolfcrypt/src/tfm.c` | -O3 with `-Wno-error=array-bounds` | GCC loses track of loop variable range after inlining in wolfSSL big-number math. Known third-party issue. | No — reevaluate after wolfSSL upgrade (currently pinned to v5.4.0) |

The previous `FreeRTOS_tasks.c -O1` override was replaced (issue #426) by defining `configLIST_VOLATILE volatile` in `FreeRTOSConfig.h` — the upstream-blessed back door for compilers that hoist/reorder stores in `listINSERT_END` at -O2+.

⚠️ **The override was only half-removed in `default`, and this sentence used to claim otherwise.** The `<item>` for `FreeRTOS_tasks.c` is still present with `overriding="true"`, and its `<C32>` (C compiler) optimization value was blanked rather than the item being deleted — so in `default` the kernel compiles with **no `-O` flag at all**, not -O3. Verified 2026-08-18 by building `default` and reading the `xc32-gcc` command line: that one file carries zero `-O` tokens while every other file carries `-O3`. `Nq3` has no such item and does compile it at -O3. Removing the dead item (so the kernel inherits the conf-level -O3) is a behavior change and needs its own bench validation — do not do it as drive-by cleanup.

### Source Patches for -O2/-O3

| File | Patch | Reason | Permanent? |
|------|-------|--------|-----------|
| `libraries/scpi/libscpi/src/utils_private.h:49` | Added platform guard to `__attribute__((visibility))` | ELF visibility is meaningless on bare-metal PIC32, errors at -O3 with -Werror | No — reevaluate after libscpi upgrade |
| `Util/Logger.c:483` | `strncpy` → `memcpy` | `strncpy(dst, src, strlen(src))` never null-terminates; memcpy is what the code actually means (next line does manual null-term) | **Yes** — genuine bug fix |
| `services/wifi_services/wifi_serial_bridge_interface.c:68,80` | `__attribute__((noinline))` on `UARTReadGetBuffer` | GCC -O3 inlines 512-byte ring buffer read into 1-byte caller, triggers false `-Warray-bounds`. Function takes a mutex so inlining is counterproductive anyway. | No — reevaluate after XC32/GCC upgrade |

### Behavioural Patches to Vendored Third-Party Sources

Distinct from the -O3 table above: those exist to make the compiler happy and
are expected to evaporate on a toolchain upgrade. **These change what the
library DOES**, so an upgrade that drops one silently reopens a shipped defect.
Re-apply or re-verify every row after any upgrade of the named library.

| File | Patch | Reason | On upgrade |
|------|-------|--------|-----------|
| `libraries/scpi/libscpi/src/parser.c`, `test/test_parser.c` | (a) `DaqifiIntTokenFullyConsumed`, used by `ParamSignToUInt32` / `ParamSignToUInt64`: an integer parameter must be a decimal token the conversion consumed IN FULL; a partly-read token pushes `-104` instead of yielding its truncated prefix. (b) `SCPI_ParamBool` (parser.c) DISCARDED that conversion's return and now honours it — otherwise it reports success with a value taken from a rejected token. (`expression.c` has three more of the same shape; deliberately NOT touched — see the note below.) (c) The four `TEST_Param*("10.5")` rows assert the new contract | #880. `strtol`/`strtoul` stop at the first unusable character and upstream tested only "converted ≥1 character", so `-0.5` → `0`, `0.5` → `0`, `1E1` → `1`, `1.7` → `1` were accepted with `0,"No error"`. `CONF:ADC:SINGleend -0.5,1` therefore WROTE channel 0 while the integer `-1` was correctly refused. It is a **parser**-level defect reaching every integer SCPI parameter in the firmware (141 direct `SCPI_Param{Int,UInt}{32,64}` calls across the six `services/SCPI/*.c` files, plus 20 `SCPI_OptionalParamInt32` and 3 direct `SCPI_ParamToInt32` sites), so no callback guard can see it — #877's `AdcChannelArgInRange` receives the already-truncated integer. Chosen over a firmware-side wrapper because the wrapper would mean editing every one of those call sites, which is precisely how the "fixed one site, left the twin" class recurs | **Re-apply, all three parts.** Upstream has the same behaviour — its own `test_parser.c` even carried `/* TODO: should be FALSE, -104 */` on those four rows — so an upgrade will drop this. Part (b) is UNREACHABLE in this firmware today (nothing calls `SCPI_ParamBool`; the hex is byte-identical with and without it) and exists so the divergence stays self-consistent. **`expression.c`'s three twins were attempted and reverted in #882**: propagating `SCPI_EXPR_ERROR` there needs two semantic decisions this firmware cannot exercise — `channelSpec` is called with `length == 0` for entries before the requested index, so a guard inside `if (i < length)` makes validation depend on which index is asked for, and the wrappers already push `SCPI_ERROR_EXPRESSION_PARSING_ERROR`, so a propagated failure queues two errors. Left to a change that can validate them -- tracked as **#884**. `test_880_decimal_token_truncation.py` is the runtime check |
| `libraries/scpi/libscpi/src/parser.c` (`processCommand`), `tests/host/stubs/scpi_dispatch_passthrough.c`, `libraries/scpi/libscpi/test/dispatch_stub.c` + libscpi `Makefile` | `processCommand` calls `SCPI_DispatchEnter(context)` before `cmd->callback` and, when it returns TRUE, `SCPI_DispatchExit(context)` after it; when it returns FALSE the callback is skipped (`result = FALSE`, no `-108` because Enter pushed an error). Both hooks are declared in `parser.c` itself and defined in `SCPIInterface.c`. Host harnesses that link the real `parser.c` without `SCPIInterface.c` link the pass-through stub, and so do libscpi's own `make test` binaries (`TEST_STUB` in its `Makefile`); there is deliberately no weak default in `parser.c`, so a firmware link that lost the real definitions fails rather than passing every command | #1353. One front door for the mid-stream command gate: a command not tagged `SCPI_TAG_STREAM_OK` / `SCPI_TAG_SESSION` in the table is refused with `-221` while a session is live, on both transports. In the parser because it is the single dispatch point both transports share, so no callback can be missed | **Re-apply.** An upgrade that drops it compiles and links cleanly (the hooks become unused definitions) and silently removes the gate. `tools/lint/scpi_stream_gate.py` (CI: `scpi-stream-gate.yml`) fails on a `processCommand` without the hook, so the loss is caught at the first PR after the upgrade |
| `config/default/driver/winc/drv/driver/m2m_hif.c`, `tests/host/test_881_hif_rx_done.c` | (a) `hif_drop_rx()`: every `hif_isr()` exit taken after the host has claimed a message (`RCV_CTRL_1` read fail, header read fail, corrupted size, invalid group ID, zero size) now writes RX done (`WIFI_HOST_RCV_CTRL_0` bit 1), dropping the message, reports it with one `LOG_E`, and requests a WINC reset: the lost message cannot be identified, and the layers above may be waiting for it (on hardware, dropping one socket receive event left the TCP server's only client without a `recv()` for the 300 s console idle timeout). (b) A failed RX done write is ambiguous -- it may have landed with only the SPI response lost -- and RX done is a read-modify-write of `CTRL_0`, which the WINC also writes, so a second write can acknowledge the WINC's NEXT message unread whatever the host reads first. So `hif_set_rx_done()` keeps the message pending and **never writes again**: the next pass (the "False interrupt" path, where the WINC task's own retry lands, or the post-callback fallback) reads `CTRL_0` only. Bit 0 (a new message posted) or bit 1 (RX done present, unconsumed) shows the write landed; neither requests a WINC reset. Both requests are counted by `hif_rx_reset_requests()` (declared in `m2m_hif.h`) and served by `wifi_manager.c`'s `MaybeResetWincForRxDone()` with a hard reset. Every hard reset -- this one, `LAN:HRESet`, the APPLY divert and iperf2's auto-reset -- is armed by `ArmHardResetLocked()`, which refuses while WiFi is off by request (power-off latch, or disabled with no reset in flight) and never stores the deadline as the `0` sentinel; `wifi_manager_Deinit()` (which `LAN:POWer 0` runs) also consumes any pending request. These `wifi_manager.c` changes are firmware code, not vendored. (c) The RX done write is a **single SPI attempt** (`nm_write_reg_once()` -> `nm_spi_write_reg_once()`, added to `nmbus.c`/`nmspi.c`): the vendor's `nm_spi_write_reg()` resends a write whose response was lost up to `SPI_RETRY_COUNT` times, and a resend after the WINC posted its next message acknowledges it unread and then reports success. (d) `hif_receive()` returns success once the payload is read, even when only its RX done write failed: `Socket_ReadSocketData()` delivers data to the application only on success, and the RX done stays pending for `hif_isr()`'s post-callback pass to confirm or escalate. | #881. Upstream returned from those exits with RX done unwritten: the WINC then raised no further interrupt and granted no buffer (`M2M_ERR_MEM_ALLOC` on every request), so WiFi stayed dead until the WINC was reset. One corrupted 4-byte header read on the shared SPI bus was enough, and was captured on hardware twice (gid `0x82` for `0x02`; a length mismatch). Upstream also cleared the pending flag *before* the RX done write, so a failed write was never retried. | **Re-apply.** The newest copy checked, Microchip `wireless_wifi` `master`, `driver/winc/winc3400_1.4.8/driver/source/m2m_hif.c` (2026-11-13), has the same five exits without RX done, as does the newest WINC1500 tree, `driver/winc/winc1500_19.7.11/driver/source/m2m_hif.c` (commit `6bcf7d51`). There is no race-free alternative to (b) on this part: the WINC3400 tree raises a separate `INTERRUPT_CORTUS_0_3000D0` (`0x10a8`) before the `CTRL_0` read-modify-write (`winc3400_1.4.8` `m2m_hif.c:57`, `:142`), while every WINC1500 tree acknowledges only through the read-modify-write of `CTRL_0` (`winc1500_19.7.7` and `_19.7.11` `m2m_hif.c:81`-`85`, no `CORTUS` register defined). `make run` in `tests/host`: `run_881_tests` (fake WINC registers) fails 11 of 13 on the upstream file; `run_881_spi_tests` drives the real `nmbus.c`/`nmspi.c`/`socket.c` from a fake SPI slave; `run_881_wifi_tests` splices the reset path out of `wifi_manager.c`. **Re-apply all of `m2m_hif.c`, `nmbus.c`/`nmbus.h`, `nmspi.c`/`nmspi.h` together:** `m2m_hif.c` calls `nm_write_reg_once()`. |
| `config/default/configuration.h`, `config/default/initialization.c`, `config/default/driver/winc/dev/spi/wdrv_winc_spi.c`, `app_freertos.c` | (a) `configuration.h`: `DRV_WINC_SPI_SPEED_HZ_IDX0`, defined as `DRV_SDSPI_SPEED_HZ_IDX0` (so the WINC and SD clients ask SPI4 for the same rate and get the same SPI4BRG). (b) `initialization.c`: `.baudRateInHz = DRV_WINC_SPI_SPEED_HZ_IDX0` in `wdrvWincSpiInitData`. (c) `wdrv_winc_spi.c`: `WDRV_WINC_SPIOpen()` refuses a 0 `baudRateInHz` with a `LOG_E` before creating anything. (d) `app_freertos.c`: a build-time `#error` if the WINC rate differs from the SD rate (coordination off) or from `SPI0_WIFI_FREQUENCY_HZ` (coordination on). | #1278. The WINC client carried no rate, so `SPI4_TransferSetup` refused its setup before writing SPI4BRG or the CKE/CKP bits and every WINC transfer ran with the previous SPI4 client's clock and mode. Different rates between the two clients are also the #380 failure. The (a)/(b)/(c) edits sit in MCC-generated files and are **not** MCC output; (d) is application code. Kept separate from the #881 row above. | **Re-apply (a), (b), (c) after an MCC regeneration.** Regenerating `configuration.h` drops (a) and `initialization.c` drops (b): `DRV_WINC_SPI_SPEED_HZ_IDX0` is then undefined and the build fails in (d), which is the intended tripwire. Regenerating `wdrv_winc_spi.c` (a vendored WINC driver file the generator rewrites) drops (c); nothing fails the build for that one, but with (a)/(b) in place the 0-rate case cannot occur. If (b) alone is lost, the symbol is unused and WINC returns to inheriting the SD client's clock: (c) then makes `WDRV_WINC_SPIOpen()` fail loudly rather than silently. |
| `config/default/driver/sdspi/src/drv_sdspi_driver_interface.c`, `drv_sdspi.c`, `tests/host/test_1217_abandoned_write.c` | (a) `DRV_SDSPI_SPIExclusiveAccess(false)` clocks one 0xFF with SD CS high (`lDRV_SDSPI_ReleaseHeldCs`) whenever it drops a lock it held to depth 0, not only after a held-CS request (#1255); skipped while an abandoned SD transfer is still queued in DRV_SPI (`DRV_SPI_ClientHasPending`), where the byte would only queue behind it and overflow the aborted-transfer ring. (b) `DRV_SDSPI_INIT_INCR_CLK_SPD` takes the bus before its 10-byte dummy read instead of after it. (c) `nmspi.c` counts command-response state bytes that are not 0x00 (`nm_spi_rsp_state_errors()`), reported as `WincRspErr` by `SYSTem:DIAGnostic:SPIBus:STATs?`. | #1262. The card drives DataOut after CS rises until one more clock (SanDisk SD Card Product Manual v2.2, 5.23.4); the first WINC transfer after an SD phase then read bit 7 as 1 (a corrupted state byte, retried silently, or a HIF group ID of 0x82 for 0x02, which drops a message). Upstream has the same gap (Microchip-MPLAB-Harmony/core#53). `every_sd_unlock_follows_a_miso_release_clock` fails without (a). | **Re-apply** after any MCC regeneration of the SDSPI driver or upgrade of the WINC driver, unless upstream has fixed core#53. |
| `config/default/driver/winc/wdrv_winc.c` (MCC-generated) | `wincWifiCallback()` takes `M2M_WIFI_RESP_IP_CONFLICT` BEFORE its `NULL == pMsgContent` guard and calls `wifi_manager_NoteIpConflict()` (one `LOG_E` + the `WifiIpConflicts` counter in `SYST:STR:STATS?`); plus `#include "services/wifi_services/wifi_manager.h"`. | #1324. `m2m_wifi.c` delivers that event with a NULL message (`m2m_wifi.c:153`), so a `case` inside the switch alone would never run: the NULL guard returns first. Upstream had no handler and the event vanished. | **Re-apply.** An MCC regeneration rewrites `wdrv_winc.c` and drops the early branch and the include; `WifiIpConflicts` then stays 0 with no build error. `tests/host` has no pin for it. |
| `config/default/driver/spi/src/drv_spi.c`, `driver/spi/drv_spi.h`, `config/default/driver/winc/dev/spi/wdrv_winc_spi.c`, `driver/winc/include/dev/wdrv_winc_spi.h`, `main.c` | (a) `drv_spi.c`: `lDRV_SPI_HoldBegin()` / `lDRV_SPI_HoldEnd()` at the exclusive lock's two edges only (free -> held, and held -> free in `DRV_SPI_ExclusiveUse` and in `DRV_SPI_Close` of the holder), instance 0 only; a hold of at least `DRV_SPI_LONG_HOLD_MS` (50 ms) is counted and its start and length kept in a 16-entry ring, read by `DRV_SPI_GetLockTiming()`. (b) `wdrv_winc_spi.c`: after the add-retry loop, `WincSpiNoteGiveUp()` counts a give-up per direction with its time in a 16-entry ring, `WincSpiNoteRetried()` keeps the most retries a successful add needed, read by `WDRV_WINC_SPI_GetExhaustStats()`; the add-fail `LOG_E` is rate-limited to one per second with a count of the lines not logged, instead of sharing the guard lines' 8-per-boot cap. (c) `main.c`: both reset functions run before `SYS_Initialize()` (#409). | #1234. A WiFi stall during SD logging is the SD driver holding the shared bus past the WINC driver's ~100 ms add-retry budget (inferred, not yet proven); these let `SYSTem:DIAGnostic:SPIBus:STATs?` line each give-up up against an SD hold. All times are ms since boot from the 32-bit tick and wrap every ~49.7 days. | **Re-apply (a) and (b) after an MCC regeneration or a Harmony driver upgrade.** Losing either is loud: regenerating a `.c` drops its getter and reset function, so the link fails (`SCPIInterface.c` and `main.c` call them), and regenerating a header too makes those files stop compiling. The silent case is re-adding the functions but not the edge calls; the fields then read 0 forever: `SdLockHeldForMs` stays 0 during an SD write and `WincAddRetryMax` stays 0 under SD logging with WiFi traffic. |

### Known Linker Issue (Issue #271, informational)

The XC32 linker script (`p32MZ2048EFM144.ld`) uses a "best-fit allocator" for `.bss.*` sections. At O2+ with `-fdata-sections`, this can place variables at two addresses (`.sbss` GP-relative vs `.bss.*` best-fit), causing dual-address bugs. This was the original symptom that triggered investigation of the O2 FreeRTOS crash, but the actual fix landed elsewhere: defining `configLIST_VOLATILE volatile` in `FreeRTOSConfig.h` forces the kernel's list-item link fields to be volatile, preventing the reorder of `listINSERT_END` stores that was the real cause. With that macro defined, `FreeRTOS_tasks.c` is *intended* to build at -O3 alongside the rest of the firmware — see the ⚠️ above for why it currently does not, in `default`. The linker script is left at Microchip default.

**When upgrading XC32 or third-party libraries**, try removing source patches 1 and 3 (under "Source Patches for -O2/-O3" above) and rebuild with -Werror. If the build passes clean, the patches can be deleted. The `configLIST_VOLATILE` define should be kept regardless of compiler version — it's the upstream FreeRTOS-blessed pattern, not a workaround.

---

### Building the USB bootloader (`bootloader/firmware/usb_bootloader.X`)

The bootloader is a **separate project with a separate compiler** from the
application, and it is the only thing in this repo that a firmware update cannot
reach. Both facts surprise people, so they are written down here.

**Recipe:** MPLAB X **v6.30** + XC32 **v2.50** (`C:\Program Files\Microchip\xc32\v2.50`),
configuration `usbdevice_pic32mz_ef_sk`. The version is pinned in
`bootloader/firmware/usb_bootloader.X/nbproject/configurations.xml` and is *not*
the v4.60 the application uses: this is Harmony 2.06 code, and #65 (closed) was
opened because it does not compile under XC32 v4.60 (inline-function and
const-qualifier errors). Do not "upgrade" it casually — check out #65 first.

Flags that matter, all from that `configurations.xml`: `-O1`, warnings on, and
**warnings-as-errors**. A new warning fails the build.

**Distribution — the part that drives scheduling.** The bootloader lives in boot
flash (`0x1FC00000`–`0x1FC0FFF3` in the shipped hex) and **cannot update
itself**: the in-app updater can only write program flash, and
`old_hv2_bootld.ld` discards the application's own config words at link, so a
bootloader change reaches

  - newly manufactured units **immediately**, and
  - fielded units **only via PICkit or RMA**.

A fix that must reach existing customers therefore has to live in the
application, even when the bootloader is where the bug is. #908 (application
side) and #909 (bootloader side) were split for exactly this reason.

Two consequences worth keeping in mind:

- **DEVCFG3 comes from the bootloader, not the application.** Whatever
  `bootloader/.../system_init.c` sets is what a fielded device runs under —
  erratum 45 (DS80000663R, RTSP of Configuration Words, *work around: None*)
  makes config words immutable in the field. `IOL1WAY`/`PMDL1WAY` are set OFF
  there (#764 item 4) to match the application's own settings.
- **The application must fit in the lower 1 MB flash panel.** `APP_FlashErase`
  issues a lower-panel erase rather than a whole-PFM erase (#909) so that an
  in-app update preserves the NVM settings pages at `0x9D1E0000` — WiFi
  credentials, voltage precision and both ADC calibration slots. That is only
  correct while the app stays under `0x100000` (~72% on a standalone build of
  main measured 2026-09-08 — indicative only; `tools/release/cut_release.sh`
  measures the actual release build and fails if it reaches the bound).
  If the app genuinely outgrows the panel, the documented fallback is the
  page-erase path (`USE_PAGE_ERASE`), weighed against #532 (a bootloader
  watchdog/USB-servicing timeout during programming).
