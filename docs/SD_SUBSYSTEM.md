# SD card subsystem

> Split out of `CLAUDE.md` on 2026-09-10. That file is loaded into **every turn of
> every agent**, and at ~38k tokens it was ~13% of all token spend; this material is
> reference — needed when you work in this area, not on every task. **It is
> unchanged, not summarised.** Read it in full before changing anything it
> describes, and update it here rather than re-adding it to `CLAUDE.md`.

SPI arbitration against WiFi, automatic file splitting and its rotation semantics, and sector-aligned writes.

---

### SD is unavailable while streaming over WiFi (#589)

**SPI4 is time-multiplexed between the SD card and the WINC WiFi module, and
the arbitration is at TASK level, not per-transfer.** For the whole duration of
a WiFi streaming session `app_SDCardTask` parks in `APP_SD_STATE_SUSPENDED`
(`app_freertos.c:494-527`) and pumps **neither** `DRV_SDSPI_Tasks()` **nor**
`sd_card_manager_ProcessState()`. An SD operation armed in that window can
never be advanced to completion.

The predicate is `app_SDCard_SpiOwnedByWifi()` (`app_freertos.c:419-430`):
`IsEnabled && ActiveInterface == StreamingInterface_WiFi`, OR a WiFi
firmware update, OR the #589 jam quarantine. Note it is **streaming**, not
"WiFi is up" — SD:GET and SD:LISt over a WiFi TCP *control session* work
normally (`test_598_sd_get_over_wifi` covers exactly that).

**What a client sees.** Every SD command is refused with `-200` and
`SYST:DIAG:SPIBus?` reports `,SUSPENDED`; `SYST:LOG?` names the owner
(streaming / FW update / quarantine) and the remedy. It is a **gate, not a
fault** — it clears by itself on `SYST:STReam:STOP` with no re-enable and no
remount. `SYST:STOR:SD:ENAble` is deliberately NOT gated: it is the manual
escape hatch and the way a `QUARANTINED` state is cleared.

**Before the fix**, each command instead armed an operation nothing would pump,
waited out its full `WaitForCompletion` timeout (**10.38 s measured** for
`SD:SPACe?`), and returned `-200` with a hint blaming *"directory too large
(#689: clear the card)"* — which is wrong and reproduces on a freshly
formatted card. The first such command also left the state machine parked at
`DEINIT`, so every later one failed instantly while reporting a state that
looked wedged. **If you are debugging an older image and see that pattern,
this is what it is — do not chase #689.**

**If you add a new SD SCPI command**, it must (a) call `SD_RefuseIfSuspended()`
before arming and (b) check `sd_card_manager_UpdateSettings()`'s return via
`SD_ArmOrRefuse()`. The guard closes the common case; the return check is what
makes a lost race visible instead of a false success — `FORmat`, `CRC` and
`GET` all return OK without waiting, so an unchecked arm reports success having
queued nothing.

**A WiFi stream does not start while SD is enabled (#1529).** `STR:START` that resolves to WiFi answers `-221` if `SD:ENAble` is 1, before it stops or changes anything. It used to start and record nothing. `SD:ENAble` alone counts, because the file name has a default. The log names both ways out: `SD:ENAble 0` to stream over WiFi, or `STR:INTerface 2` to record. The gate above keeps SD from being enabled during the stream, so the two cannot meet later either. A finished `SD:FORmat` leaves SD enabled, so a client that formats and then streams over WiFi has to send `SD:ENAble 0` first, and only once the format has finished (it is refused with `-200` until then).

### Abandoned writes and CRC (#1217)

An abandoned CMD24 or CMD25 leaves the card waiting for data, and it stores whatever is clocked next as that sector. `#1217` found FAT sectors full of SPI commands and WINC traffic this way. What makes the driver abandon a write in the field is still unknown, but the damage needs nothing else: on the bench SanDisk SP32G in the default mode, one CMD24 abandoned after a good R1 (a bench-only injection) left the sector holding the mount's CMD17 retries, the CMD10 detect poll and CMD0, the same pattern as the reported sectors without WiFi involved (2026-11-09).

**Protection is opt-in: `SYST:STOR:SD:PROTect 1`.** The default, `0`, runs as before #1217: CRC off and CMD25 multi-block writes. Protected mode costs about two thirds of the SD write throughput, and its per-sector bus lock starves a WiFi control session during SD logging (#1234), so it is not the default. The setting changes only while SD is disabled (`-221` otherwise), takes effect by re-initializing the card, and resets to `0` at boot.

**No mount may start while a change is pending**, or the driver's re-init lands under the mounted volume. The driver drops the card at its first detect poll with no I/O in progress or queued (`DRV_SDSPI_CrcModePending` is true until then), and three SCPI handlers keep the rest:

- `SD:PROTect` takes the manager claim and, in one critical section, checks `enable` and makes the request. It then waits (2 s cap) until the driver has dropped the card, or returns `-200` if the SD task is not running the driver (standby, WiFi streaming).
- `SD:ENAble 1` sets `enable` only inside a critical section and only with no change pending. If one is pending, it waits up to 2 s and then returns `-200`. This keeps the two commands safe when they arrive on different transports (USB and TCP).
- `SD:SPACe?`, the one mount that runs with SD disabled, refuses with `-200` if a change is pending when it holds the claim.

`tests/host/check_1217_mount_gate.py` pins all three in the real source. `SYST:STOR:SD:INFO?` reports whether the card is running with CRC on and how many resyncs have fired since boot, as its last two fields. They must stay last (#1419): released daqifi-core builds read the reply from the end to confirm `SD:PROTect`, so the #1359 card capacity sits just before them (`...,YYYY-MM,CapacityBytes,CrcOn,Resyncs`), pinned by `tests/host/check_1419_sdinfo_field_order.py`.

In both modes the driver resyncs and re-sends a write in doubt. With `PROTect 1` it also turns CRC on. All of this is in `driver/sdspi/src/`:

- **CRC is on (`PROTect 1`).** Media init sends CMD59 with argument 1, every command frame carries a computed CRC7, and every data block a computed CRC16 (`drv_sdspi_crc.h`). A captured block fails its check and is not programmed. Every block is written as its own CMD24: a CRC-rejected block inside a CMD25 left the bench card unresponsive until power-cycled.
- **A write in doubt is resynced before any other command (both modes).** `writeInDoubt` is set before a CMD24's or CMD25's command frame is sent and cleared only once the card is provably out of the data phase. While it is set, `lDRV_SDSPI_CommandSend` runs `lDRV_SDSPI_WriteResyncTasks` instead of sending anything. It survives aborts and `DRV_SDSPI_ReleaseBus`. For a CMD24 the resync clocks a `0xFE` token, 512 `0xFF` bytes and a `0xFFFF` CRC. With CRC on, a waiting card rejects that block. With CRC off it programs it, so the sector holds `0xFF` instead of bus traffic, and the re-send below rewrites it. For a CMD25 (CRC off only) it clocks 514 `0xFF` bytes with no `0xFE`, then the stop-tran token `0xFD`: a card waiting for a token ignores the `0xFF` bytes and stops, and one part-way through a block finishes it into a sector the re-send rewrites. A `0xFE` is left out because a card that took it as a token would program the filler past the request. The function's comment covers what each card state does with the bytes.
- **The write in doubt is re-sent (both modes).** `DRV_SDSPI_TASK_READ_WRITE_ABORT` sends the same CMD24 again from the request it still holds, up to `DRV_SDSPI_WRITE_IN_DOUBT_RETRIES` (2) times per request. The resync runs first, so the sector ends with the intended data whatever state the card was in. A CRC-rejected block is re-sent the same way. A resync that fails spends the rest of the request's budget, so a broken bus is reported after one attempt instead of holding the SPI lock through three. CMD24s with CRC on resume at the first unconfirmed block, since each CMD24's busy ending confirms its block. A CMD25 is re-sent **whole**, from the request's first block (`cmd25BlocksDone` rewinds `blockStart`, `buffer` and `nBlocks`): a block's busy ending inside a CMD25 does not prove it was programmed, because a card reports a programming failure on a later block's token and only ACMD22 says how many blocks landed (SD Physical Layer Simplified Specification v6.00, 7.2.4). Resuming after the last busy could complete a request with an earlier sector never written (codex audit of the follow-up PR). That includes a CMD25 that lost only its stop token: reporting that as an error cost data on the bench, where the #1031 path split the file, and in the unmount flush the file lost its last 64 KB although every block was on the card (2026-11-10).
- **Every CMD25 resync ends with CMD12.** A card that rejected a block of a CMD25 (CRC-error or write-error data-response token) ignores data and tokens, the stop-tran token included, until CMD12 (spec 7.3.3.1), and the driver may have lost the very token that said so. So after the stop-tran token and eight idle bytes (enough to complete the CMD63 frame `0xFD` starts in a card that was not in a write), the resync sends CMD12, waits for its R1 (bit 7 clear, after up to eight `0xFF` bytes of NCR; those are not the card being idle) and then waits out its busy. No R1 within 16 bytes fails the resync, which keeps the write in doubt. A card in any other state is out of the write by then and answers CMD12 with an illegal-command R1 that nobody reads. A reject is logged with cause `reject`, and the request is re-sent whole or reported failed like any other abandon.
- **`DRV_SDSPI_ReleaseBus` ends the request in flight.** It is called on the SD task's graceful-shutdown timeout and by the #925 leak unwind. For a write this cannot happen in the shipped firmware: FatFs's `disk_write` and the media manager drive every write to completion synchronously on the SD task, and every `ReleaseBus` caller runs on that task between those calls. The one asynchronous request is the media manager's sector-0 read at mount. It logs `SD: bus released with a request in flight` if that ever changes. A request it interrupts completes with an error on resume and sends nothing more: it no longer owns the card, and detection restarts under it. A write in doubt is then left to the resync and is not re-sent. Found by the adversarial audit on PR #1237: continuing the request could free it mid-retry (a NULL dereference), or leave its CMD24 frame to go out later under the detect FSM's CMD0.

In both modes, **CS goes high on every abort**, before the exclusive lock is released, and in the completion handler before the aborted-transfer early return.

**What you will see:**

- `SD: card rejected CRC enable (CMD59); not mounted, cannot protect it (#1217)` (`PROTect 1` only): the card refused CRC and is deliberately not mounted, so SD commands report no usable card. `PROTect 0` mounts it. Logged once until `SYST:LOG?` or `SYST:LOG:CLEar` re-arms it.
- `SD: write in doubt, re-sending blk=N n=B (try T, cause=C, R1=0xHH)`: a write was abandoned or rejected and is being sent again. `blk` is the address the re-sent command carries (the LBA on an SDHC card, a byte address on a standard-capacity one) and `n` the blocks still to write (for a CMD25, always the whole request). `cause` is what abandoned the attempt: `xfer` (DRV_SPI reported a transfer error), `xfer-timeout` (the #567 watchdog: a completion never came), `spi-add` (DRV_SPI refused to queue a transfer), `timer`, `r1` (the card answered the write command with an error), `cmd` (the command did not complete: no R1, a bus error, or a failed resync), `token` (no valid data-response token came back), `reject` (the card rejected the block: a CRC error or write error token), `busy` (busy past 250 ms) or `release` (`DRV_SDSPI_ReleaseBus`). `R1` is the card's answer to the write command when `cause` is `r1`, and `0x00` for every other cause (#1657).
- `SD: write failed blk=N n=B tries=T cause=C`: every try failed and the write is reported failed. One line per failed request, naming the last attempt's cause. This and the line above are how a field log says what abandons writes.
- `SD: bus released with a request in flight (state=S)`: see `DRV_SDSPI_ReleaseBus` above. For a write it means the reasoning there no longer holds.
- `SD: write in doubt resynced (type=1 token=0x..)`: the bus was resynced after a write in doubt. With CRC on, a token with low bits `0x0B` proves the card really was waiting. With CRC off, low bits `0x05` (accepted) mean it was waiting and programmed the `0xFF` block. `0xFF` means it was not waiting. Type 1 is CMD24, type 2 CMD25.
- `SD: write in doubt resync failed; retrying (#1217)`: the attempt failed and the command in hand failed with it. The flag stays set, so the next command tries again. Commands, CMD0 included, are held back until one succeeds, so a card stuck busy reads as "no card" until it lets go or is power cycled. Logged once until `SYST:LOG?` or `SYST:LOG:CLEar` re-arms it.

**A rejected block is re-sent, then an error (`PROTect 1`).** A bit error on the bus used to store a bad sector silently. Now the block is re-sent up to twice, and only if every try fails does the write fail, taking the normal failed-write path (#1031).

**Read data CRC is still not checked.** The card sends it and the driver discards it.

**Host coverage:** `tests/host/test_1217_abandoned_write.c` runs the real driver sources against a modelled card.

### What abandoned writes in the field: a stale aborted-transfer handle (#1217)

The SD driver keeps a 4-slot ring of transfers the #567 watchdog gave up on (`abortedXferHandles`), and its completion handler ignores a completion whose handle is in the ring. Otherwise a late completion of an aborted transfer would complete a later one. Two paths used to leave entries in it that nothing would ever consume:

- `DRV_SDSPI_AbortedXferRecord` stored the handle unconditionally. `DRV_SDSPI_ReleaseBus`, which runs on **every trip to STANDBY**, recorded the last transfer although it had almost always completed long before. The xfer-timeout path recorded the very handle whose completion the ring had just swallowed.
- The handle-reuse "forget" ran after `DRV_SPI_*TransferAdd`, but a short transfer completes from the DMA interrupt before `TransferAdd` returns.

DRV_SPI hands out the same handle value again after one token/index cycle: 759.2 s under 8-channel 1 kHz SD logging on NQ1. The stale entry then swallowed that transfer's real completion, the watchdog abandoned the write 500 ms later as `cause=xfer-timeout`, and the abort recorded the swallowed handle again, re-arming the next event. On the bench, 6 STANDBY cycles then 30 min of logging abandoned 4 writes. In each one the SPI queue was empty and both DMA channels were idle, so the hardware never lost anything. With no STANDBY cycle first, the same 30 min abandoned none.

Now a handle is recorded only while DRV_SPI still holds its transfer (`DRV_SPI_TransferIsPending`). The check and the store share one `OSAL_CRIT_TYPE_HIGH` section, which masks the IPL-2 DMA completion interrupt. Every SD submit first prunes the entries whose transfer DRV_SPI has freed.

Host coverage: three tests in `tests/host/test_1217_abandoned_write.c`. Bench regression: `test_1217_stale_abort_ring.py` in the test suite (a 22-minute soak, outside the release gate).

### Card-detect poll counters (#1657)

While a card is mounted, the SD driver checks once a second that it is still there: it sends CMD10 (read CID) and compares the answer with the CID read at mount. Any failure reports the card removed, so a command damaged on the shared SPI bus looks exactly like a pulled card, and the volume is dropped and mounted again. #1657 is a field unit whose SD logging faults only while the WiFi module is powered. These counters say whether false removals happen, and which bus state they follow. They change no behaviour.

`SYSTem:DIAGnostic:SPIBus:STATs? 1` reports them, all counted since boot. They are a view of their own rather than more fields in the default `STATs?` reply: appended there they took its worst case to 1549 bytes, more than the smallest WiFi write ring (1400 bytes, `STREAMING_WIFI_MIN`) can ever hold, and each TCP write is all or nothing. The default reply is unchanged. A reply is several transport writes (delimiter, quotes, body, line ending), so behind a full TCP write ring one piece can be refused whole and the client reads an empty or unterminated value (#1689, which affects every reply). `STATs? 1` logs a short write; it does not push an SCPI error, which over TCP would be echoed as an extra line after the part-written reply.

| Field | Meaning |
|---|---|
| `SdDetPolls` | Attached-card polls that reached an outcome (a poll that could not take the bus is not counted). A poll still in flight when the bus is taken back from the SD driver (`DRV_SDSPI_ReleaseBus`: the SD task's hold watchdog, or a suspend) counts as failed, as `A` (`SdDetFailReleased`), because detection then restarts and reports the card removed. |
| `SdDetFails` | Polls that reported the card removed. Always the sum of the five below. |
| `SdDetFailR1` | `R`: CMD10 answered with a nonzero R1. |
| `SdDetFailNoReply` | `F`: CMD10 ran out of response tries: every R1 byte read was `0xFF`, so the card never answered. |
| `SdDetFailCmd` | CMD10 did not complete. `X`: it failed before any R1 (a command transfer refused or failed, an aborted transfer still pending, or, rarely, a write-in-doubt resync that could not start its timer). `T`: its R1 arrived, then a later transfer failed. `W`: a write was in doubt, so a resync ran in its place, and the resync failed. |
| `SdDetFailCid` | `C`: the CID read could not start, its transfer failed, or it did not match. |
| `SdDetFailReleased` | `A`: the bus was taken back from the SD driver mid-poll. The command is not judged: a transfer may have finished that the driver had not yet consumed. Its ring entry's R1 is `00`. |
| `SdDetPollsAfterOther`, `SdDetFailsAfterOther` | Polls (and failed polls) whose first SD transfer followed another SPI client's transfer, in practice the WiFi module's. Since #1657 every exclusive phase opens with the SD driver's own deselected `0xFF` clock, so these read 0 except for a poll whose opening clock was skipped or timed out. |
| `SdDetPollsLastBit0`, `SdDetFailsLastBit0` | Polls (and failed polls) whose first SD transfer followed a transfer whose last byte ended in a 0 bit. A dummy read clocks `0xFF`. Read 0 since #1657 for the same reason as the split above. |
| `SdDetPollsUncaptured` | Polls that never started a transfer of their own, because every submit was refused, so they count in neither split (an `X` after a refused submit or with an aborted transfer pending, or a `W` whose first resync read was refused). 0 on a healthy unit. A poll is captured only if an SD submit was accepted after it armed the record (`detXferAccepted`), and the record is taken only by a transfer that asserts chip select: the CS-release clock, submitted directly and without chip select, never takes it, so a poll whose command was accepted but cancelled before it started is uncaptured too. |
| `SdCsTrailTimeouts` | A clock with the card deselected timed out: the CS-release clock after an unlock (#1262), or the clock that opens an exclusive phase (#1657). |
| `SdDetLast` | The last 8 failed polls, oldest first, as `kind/R1` joined by `;`, with the kinds above. R1 is that command's own (`FF` for `F`, `00` for `C`), and `00` for `X`, `W` and `A`. Empty when none failed. |
| `SdWrAbortR1` | The R1 of the last 8 writes the card refused with a nonzero R1 (`cause=r1`), oldest first, in hex joined by `;`. |

How to read them: on a healthy unit `SdDetFails` is 0 and `SdDetPolls` grows by about one a second while a card is mounted and idle. Failed polls that cluster in the `AfterOther` and `LastBit0` splits, out of proportion to those splits' share of all polls, point at the bus handover rather than at the card. The split is recorded at the transfer start in `DRV_SPI` (`lDRV_SPI_HandoverNote`, armed by `DRV_SPI_HandoverArm`, read by `DRV_SPI_HandoverGet`), before the driver moves its last-client bookkeeping on, so it describes the transfer that ran immediately before the poll's first SD transfer (the CMD10 frame, or the resync's first read when a write is in doubt). That the last bit of that byte is the level MOSI rests at until the next transfer is an inference that these counters exist to test, not an established property of the SPI peripheral.

The counters and both rings are updated, and copied for the reply, in one critical section, so a reply never shows half a poll.

Host coverage: `tests/host/test_1657_detect_stats` runs the real counting, kind classification and getter; `test_1657_spi_handover` runs the real `DRV_SPI` capture; `check_1657_detect_wiring.py` pins that every removal path in the poll counts its outcome with the right kind (including a poll abandoned by `DRV_SDSPI_ReleaseBus`), that the per-command flags are cleared before every exit, that a capture needs an accepted submit, and that the handover is recorded before the bookkeeping moves on; `test_1337_spibus_stats_budget` pins both replies' worst-case lengths (default 1135 bytes, unchanged; `STATs? 1` 443 bytes) and that both fit the smallest WiFi write ring.

### The card after STANDBY (#756)

`SYST:POW:STAT 0` takes the SD rail down, and the SD task stops running the SDSPI driver until power returns, so the driver still believes the card is attached. On its own it then needs two detect polls to recover: the first only records the detach, the second (one 1 s cadence interval later) resets and initialises the card. Until then `SPACe?`, `LISt?` and the other SD commands answer `No SD Card Detected` + `-200`.

When the SD task leaves its wait-for-power state it now calls `DRV_SDSPI_MediaPowerCycled`, before running the driver again. That sends the detect FSM straight to its own detach branch and publishes one forced poll expiry, so the card is ready within one card initialisation. It runs synchronously rather than as a flag the FSM serves later: a deferred request could land after the card had re-initialised and a read had taken the SPI lock, and tearing the card down then stranded the lock (audit on the #756 PR). It is safe at that point because every power drop reaches the wait state through `app_SDCard_GracefulShutdown`, whose exits all call `DRV_SDSPI_ReleaseBus`.

Bench (2026-11-11), one `SD:SPACe?` at a fixed delay after `SYST:POW:STAT?` first reads 1, from a client sending nothing in between: before, 0/4 at 0.3 s and at 0.7 s, 4/4 at 1.5 s; after, 0/4 at 0.1 s and 4/4 at 0.3 s. A client that queries in the first ~0.2 s still gets the "not detected" answer, so client-side retry after power-on remains worthwhile. Regression test: `test_756_sd_detect_after_powerup.py` in the test suite.

### A waited command's answer is final (#1479, #1474)

`SD:LISt?`, `SD:DELete` and `SD:SPACe?` wait for their operation. Each opens a ticket, and the SD task publishes that operation's own result into it. **Once a result is published, the operation can no longer run.** Two places keep that true:

- **`ERROR`** (`sd_OpSignalFailed`): a failed drive select leaves the mode armed so the re-mount can retry it (up to `SD_DRIVE_SELECT_MAX_FAILURES`, #1478). While that retry is coming, nothing is published; the retry's own result answers. With no retry coming, a mode still armed is cleared in the same critical section that publishes the failure.
- **The end of `UNMOUNT_DISK`** (`sd_OpSignalTornDown`): a teardown during the retry (standby, a suspend, `SD:ENAble 1` from the other transport) clears the mode, so no retry will answer. The failure is published there, not at the waiter's timeout.

If the wait itself times out, `sd_card_manager_OpTicketCancel` disarms the operation before the command returns its error. The one exception is an operation already inside FatFs at that moment: it cannot be recalled, so a delete may still complete.

Before #1474 a failed drive select answered at once and the operation still ran: `SD:DELete` returned `-200` and then deleted the file, and `SD:LISt?` sent a whole listing after it had returned. `SD:LISt?` also ignored its result, so a failed mount was a blank line with no error; it now answers `-200`.

Host coverage: `tests/host/check_1479_op_completion_bound.py`, cases R1-R15. No SCPI command can force a mount or drive-select failure, so there is no durable hardware must-fail.

### SD Card File Splitting

**Feature:** Automatic file splitting prevents FAT32 4GB file size limit issues during long logging sessions.

**Configuration:**
```bash
# Set maximum file size (range: 1000 bytes to 4GB)
SYST:STOR:SD:MAXSize 2000000000    # 2GB limit
SYST:STOR:SD:MAXSize 0              # Use filesystem maximum (3.9GB default)
SYST:STOR:SD:MAXSize?               # Query current setting
```

**File Naming:**
- First file: Uses original name (e.g., `experiment.csv`)
- Split files: Sequential numbering, **not** zero-padded (e.g., `experiment-1.csv`, `experiment-2.csv`) — `generateFilename` formats `"%s/%s-%u%s"` (`sd_card_manager.c`)
- Split index ceiling: 9999 (`SD_CARD_MANAGER_MAX_SPLIT_FILES`). In practice
  the directory-bucket ceiling below is reached first.

**Bucket subdirectories (#689):** ⚠️ **a long session's continuations are not
all in the configured directory.** FatFs file-create is O(directory size), so a
session that piled hundreds of parts into one directory eventually took longer
than the SD op timeout to create the next one and wedged the manager. The
manager therefore caps each directory at 64 files
(`SD_CARD_MANAGER_MAX_DIR_FILES`, `sd_card_manager.c`):

- **Bucket 0 is the configured directory itself.** A session that never fills
  it has exactly the pre-#689 layout, with no new paths.
- Once that directory holds 64 files, new files go into the subdirectories
  `P001`, `P002`, … `P064` under it (`sd_BuildBucketPath`, `"%s/P%03u"`). The
  names are 8.3-clean on purpose: one directory entry each, so the parent
  stays small too.
- **The count includes files already on the card**, not just this session's.
  On a card that already holds 64 files in the configured directory, the very
  first continuation lands in `P001`.
- The ceiling is bucket 0 plus `P001`–`P064`, 65 × 64 = 4,160 files. Past it,
  the SD manager stops logging cleanly instead of wedging
  (`SD_REFUSE_BUCKETS_EXHAUSTED`). `SYST:STReam:START` is then refused, and
  `SYST:LOG?` says *"every directory bucket is full - use a different directory
  or clear the card"*.

**Downloading a bucketed file with `SYST:STOR:SD:GET`:** the operand is
resolved as `<configured directory>/<operand>`, so a file inside a bucket needs
its **bucket-relative path**: `SYST:STOR:SD:GET "P001/experiment-70.csv"`. The
fully-qualified form the device prints (`"<directory>/P001/experiment-70.csv"`)
also works, because one leading copy of the configured directory is stripped
(`SD_StripConfiguredDir`, `SCPIStorageSD.c`). The **bare name**
(`"experiment-70.csv"`) does **not** search the buckets. It opens
`<directory>/experiment-70.csv`, which does not exist.

**A leading `/` names a file from the card root (#1387).** For `SD:GET`,
`SD:CRC` and `SD:DELete`, `"/<directory>/P001/experiment-70.csv"` opens exactly
that path, whatever directory is configured when the command runs. That is the
form to send back when the directory might have changed since the listing --
by another client, or by your own `SD:DIRectory`. The relative forms above
resolve against the directory configured **at that moment**: a listed
`"A/data.csv"` sent after the directory became `B` reaches `B/A/data.csv`,
a different file. The path rules still apply after the `/` (no `.` or `..`
segment, no second leading `/`), and the operand may be up to 94 characters
after it (`SD_OPERAND_ROOTED_MAX`, `Util/SdOperand.h`). `SD:FILE` takes the
rooted form only for a path inside the configured directory
(`"/<directory>/<name>"` stages `<name>`); any other rooted path is refused
`-224`, because the logging target is always under `SD:DIRectory`.
`SD:LISt?` output is unchanged.

Two clients should still not manipulate SD files at the same time: the rooted
form pins *which* file a command names, but nothing serialises one client's
listing, download and delete against another's.

**What a failed SD:GET looks like.** A missing or unopenable file is not a
hang and not a silent success, but the stream alone does not tell you it
failed:

- The reply is **zero bytes followed by the normal `__END_OF_FILE__`
  terminator** (#703). Python clients wait for exactly that marker, so a
  different terminator here would turn a wrong answer into a hang.
- The failure is reported as a **deferred SCPI error (#914)**: `-256 "File
  name not found"` for a missing file or directory, `-257` for an invalid name,
  `-250` for unusable storage (`SdAsyncErrorForFsError`). It is latched at the
  open and pushed to the error queue at the next command boundary (`SCPI_DrainDeferredSdError`, `SCPIInterface.c`). It is
  **queue-only**: it is never written into the stream, because writing it there
  corrupted the *next* download's leading bytes.
- **So read `SYST:ERR?` after every SD:GET that returned zero bytes.** An empty
  file and a missing file produce the same bytes on the wire; only the error
  queue tells them apart. A tool that reports "0 bytes, no error" without
  having read `SYST:ERR?` has not established that the file was empty.

### Tagged SD:GET: a start and an end the host can find (#1265)

`SYST:STOR:SD:GET "<file>",<tag>` answers with explicit framing instead of
leaving the host to guess where the file begins and ends. **Without a tag the
command behaves exactly as above**, byte for byte; a host opts in by passing one.

```
SYST:STOR:SD:GET "f.csv",20451
#SDGET 20451\r\n#6177582<177582 bytes>__END_OF_FILE__ OK 177582\r\n
```

- **The tag** is chosen by the host: a plain decimal `0`..`4294967295` (`0` is a
  real tag; an optional leading `+` is accepted). Anything else is refused at the
  command boundary and nothing is armed: `-104` for a token that is not a plain
  decimal (a string, a number with a suffix such as `5V` or `7abc`, or a
  `#H`/`#B`/`#Q` form), `-224` for a negative tag, leading zeros or an exponent
  or fraction (`1e9`, `1.5`), `-222` above 4294967295, `-108` for a third
  parameter, and `-151` for a parameter list libscpi cannot tokenize as a whole
  (`"f.csv",5,` or `"f.csv",`, a trailing comma): libscpi hands the handler such a
  list as an EMPTY one, which would otherwise read as "no filename, no tag" and
  arm an untagged GET of the configured default file. The `-151` also applies to
  a malformed UNTAGGED line (it used to read the default file); a well-formed
  line and a bare `SYST:STOR:SD:GET` are unchanged. The token's text is parsed by
  `sd_get_tag_parse`, because libscpi's integer conversion saturates and reports
  success.
- **The header** is `#SDGET <tag>` CRLF. Everything the host receives before it
  (echo, prompt, another connection's leftovers) is skipped unread. Use a fresh
  tag for each request so a reply cannot be mistaken for an earlier one's.
- **The transfer starts when the command LINE has ended, not when the GET is
  parsed.** A tagged GET arms as *pending*: the handler claims the SD manager,
  fills the operands and records the request, but writes no `mode`, so the SD
  task has nothing to start. The issuing transport finishes the line first (the
  line's other replies, then the `DAQIFI> ` prompt microrl prints after the
  line's execute callback returns) and only then starts the transfer:
  `microrl.c` `new_line_handler` runs execute, `microrl_clear` (the prompt), then
  the new `line_done` callback, which `UsbCdc.c` and `wifi_tcp_server.c` point at
  `SCPI_StorageSDGetLineEnd`. So `*IDN?;:SYST:STOR:SD:GET "f.bin",7` answers
  `*IDN?`, prints the prompt, and then sends `#SDGET 7`; the line's own output
  never lands inside the block. Both transports print the prompt (TCP's `echoOn`
  is 0 and the gate is `echoOn > -1`), so both release at the same point. An
  untagged GET is armed inside the handler exactly as before and has no pending
  state.
- **The pending request always resolves, exactly once, whatever the rest of the
  line did.** A later command that failed does not matter: the transfer starts.
  If it can no longer start the claim is released, nothing is armed and an SCPI
  error is recorded: `-221` when a stream was started meanwhile (on this line
  or by the other transport; the refusal the handler gives), `-200` when the
  requesting transport is gone (a TCP connection that changed or closed, USB no
  longer configured) or when the SD task refused the arm. No header is
  emitted in those cases, because the SD task never saw the request; the
  `FAILED <reason>` vocabulary belongs to a transfer the SD task started.
  Another SD command sent while the request is pending (a second GET on the
  same line, or from the other transport) meets the held claim and is refused
  as busy, `-200`.
- **The block** is an IEEE 488.2 definite-length block `#<d><n>`: `<d>` is the
  number of digits of `<n>`, `<n>` the file size measured when the file was
  opened. The host reads exactly `<n>` bytes without looking at them. A file of
  1,000,000,000 bytes or more cannot be framed and ends `FAILED size 0`.
- **The end line** is written by the SD task right after the block, on every exit
  path, from one function (`sd_get_finish`, `sd_get_frame.h`). It keeps the bare
  `__END_OF_FILE__` token as its prefix.

  | End line | Meaning |
  |---|---|
  | `__END_OF_FILE__ OK <n>` | exactly `<n>` real file bytes were sent |
  | `__END_OF_FILE__ FAILED read <k>` | a read error or a short read; `<k>` real bytes were sent |
  | `__END_OF_FILE__ FAILED size <k>` | the file's size changed between open and the end (or it cannot be framed, `<k>` = 0) |
  | `__END_OF_FILE__ FAILED abort <k>` | `SYST:STOR:SD:ABORt`; `<k>` real bytes were sent |
  | `__END_OF_FILE__ FAILED open` | the file could not be opened (the `-256`/`-257`/`-250` deferred error is latched as above) |
  | `__END_OF_FILE__ FAILED buffer` | no usable read buffer |

- **Padding keeps the framing exact; the end line makes it identifiable.** When
  fewer than `<n>` real bytes were sent, the block is zero-padded up to `<n>` so
  the host's blind read still lands on the end line, and the end line says
  `FAILED`. Padded bytes never yield `OK`. There is deliberately no wall-clock
  budget on the padding: a budget cannot tell a stopped reader from a slow one,
  and a slow reader cut off mid-block would read the end line as file data.
- **A failure before any data** (open, buffer, unframeable size) is one message:
  `#SDGET <tag>` CRLF, the empty block `#10`, then `FAILED <reason>`. A host that
  skips to its own header reads a header, zero block bytes and a verdict.
- **`SYST:STOR:SD:ABORt` does not stop a tagged transfer early.** It ends the
  reads, then the block is padded to `<n>` and the end line says `FAILED abort
  <k>`; the host must still read the remaining `<n>-<k>` bytes. Sending ABORt on
  the same transport also breaks the quiet contract below.
- **If the transport stops accepting bytes** (the host stopped reading, or the
  connection is gone) the transfer ends with **no end line**: one written into a
  block known to be short would be read as file data. The shim gives up after
  about 10 s without progress and the SD task goes idle.

**The contract: the host must stay quiet from sending a tagged GET until it has
read the end line.** The firmware holds no output and queues no verdict, so
anything sent in the meantime behaves as it does for an untagged GET and may land
inside the block. A host should also treat a tagged GET that sends no header
within its own timeout as failed: exits before the READ state (a card that will
not mount, a power-down) do not write an end line, as for an untagged GET.

**A tagged GET is refused while a USB stream is running** (`-221 Settings
conflict`, no SD activity: nothing is claimed, opened or written; over a WiFi
stream and while an SD-logging stream holds the SD write mode the existing
`-200` refusals come first, tagged or not): a running
stream writes to the same transport unprompted and would land inside the block.
A stream started between the GET and the end of its own command line is caught
at the end of the line (the same `-221`, nothing armed, no header); a stream
started after the transfer began is not, and stopping streaming before the GET
remains the host's part of the contract. An **untagged** GET
during a stream is unchanged: it is refused over a WiFi stream
(`SD_RefuseIfSuspended`, `-200`) and while an SD-logging stream holds the SD
write mode (`sd_card_manager_IsBusy`, `-200`), and otherwise runs and shares the
transport with the stream.

Tests: `tests/host/test_1265_sd_get_frame.c` (the real header and the pending
record), `tests/host/check_1265_sd_get_handler.py` (the real handler and
`SCPI_StorageSDGetLineEnd` text against stand-ins, every resolve path),
`tests/host/check_1265_sd_get_parse.py` (the same text behind the real libscpi
parser, with compound lines) and `tests/host/check_1265_microrl.py` (the real
`microrl.c` order and the registration in each transport), all with mutants.

**CSV Headers:** ⚠️ **every split file carries its own header, including
continuations.** The bullet here used to say "Split files: Data rows only (no
headers) - simplifies merging". That is wrong and has been for some time —
measured 2026-08-21 by downloading rotated files from the bench: `s2.csv`,
`s2-1.csv` and `s2-2.csv` each begin `# Device: Nyquist 1` followed by ~1,279
data rows.

The behaviour is deliberate on the firmware side, though **which task writes
the header changed in #824**. It is now rendered once per session by the
streaming task (`Streaming_BuildSdFileHeader`, into a 512 B static) and written
by the **SD task** straight into each newly opened file with `SYS_FS_FileWrite`
(`Streaming_GetSdFileHeader`, called from `OPEN_FILE`). Before #824 it was
pushed through the SD circular buffer whenever a `gSdFileWasReady` latch went
false→true, which is what forced the rotation to reset that buffer and made
rotation lossy — see the ⚠️ under Safety Features. Anything merging split files
must SKIP the `#`-prefixed lines of continuations rather than assuming they are
absent.

- First file: full CSV header (device info, column names with "ain" prefix),
  written **inline by the encoder** — the file is open before the encoder runs,
  so the SD task has nothing to write yet. A **protobuf** session's first file
  gets its `sd_metadata` from the streaming task instead, written ahead of the
  session's first SD data (#1177); before that fix, file 1 had none
- Split files: the same header, written at file open, then data rows
- A **protobuf** header's `analog_in_port_enabled` (field 22) names the
  channels behind each message's `analog_in_data`: bit n = board channel n
  is in this session's data, public channels only, frozen at stream start
  (#1377). It comes from the channel mapping, NOT the runtime config that
  SYSInfo's field 22 encodes, which also sets enabled private monitoring
  channels (on the wire on NQ3, at 8-15) that `analog_in_data` never
  carries. Before #1377 the header had no field 22, so a log could not say
  which channels its values were
- A **protobuf** header's `digital_port_logged` (field 77, `optional bool`)
  says whether the session logs the digital port, i.e. whether its messages
  carry `digital_data` (#1377). Frozen at stream start with the analog mask
  above (`Streaming_BuildChannelMapping`), and encoded when false too, so
  ABSENT means firmware older than #1377, not "no DIO". A reader cannot infer
  it from the data: a message carries `digital_data` only when its tick's
  digital sample was queued (a dropped one leaves the message without it),
  and before #1567 a session with DIO on carried one DIO sample per batch, on
  the first analog message only. A `SYST:STR:BENCH 2` (PIPELINE) session
  takes no DIO samples at all, so its header says false even with DIO
  enabled (`Streaming_SessionLogsDio`)

**Safety Features:**
- Default: 3.9GB limit (100MB below FAT32 maximum)
- Minimum: 1000 bytes (prevents rapid rotation)
- Circular buffer draining before rotation, AND the buffer keeps accepting
  encoder output across the file-open window (#757). The drain covers what was
  already buffered; the second half covers what arrives while the next file is
  being created. Before #757 only the drain existed, so every rotation
  discarded the packets encoded during the open — measured ~14,000 bytes per
  25 s at 2 kHz with `MAXSize 20000`, growing with directory occupancy because
  the FatFs create is O(N) in it. The encoder gate is
  `sd_card_manager_IsBufferAccepting()`; note that transport health
  deliberately still uses `IsWriteReady()`, or a stuck open would read as
  healthy.
- ⚠️ **Rotation used to discard ~3.6 KB per split; #824 removed that.** The
  pre-close drain is still bounded to a *snapshot* of the circular buffer
  (#822/#823) — draining the live level livelocks against the producer above
  ~340 KB/s, which stopped rotation outright (11ch @2 kHz produced one 8.7 MB
  file against a 20 KB `MAXSize`) — so bytes the encoder appends *during* that
  drain are still buffered when the old file closes. What changed is where they
  can go. They used to be unsaveable: not the old file (that is the livelock),
  and not the new one either, because the next header was about to travel
  through the same ring and they would have landed ahead of it. So the rotation
  reset the buffer and `Streaming_ReportSdDiscard()` counted the loss into
  `SdDroppedBytes` — measured 277,248 bytes across 76 rotations at 16ch CSV
  @2 kHz with `MAXSize=20000`. #824 writes the header directly into the new
  file at open instead, so byte 0 is guaranteed by call order, the reset is
  gone, and those bytes simply become the new file's first data rows. Rotation
  now contributes nothing to `SdDroppedBytes`; what remains there is buffer-full
  loss and the end of a file whose sync failed (#1445, below). (`test_824_rotation_no_discard.py` measures this as an A/B
  — same config with and without rotation — because the counter aggregates both
  and a bare `== 0` would fail at any saturating shape.)
- Unconditional filesystem flush before file close

**Python Tools:**
(in `daqifi-python-test-suite`)
- `download_sd_files.py` - Auto-detects and groups split files
- `analyze_split_files.py` - Validates integrity, merges parts

**Implementation:** `firmware/src/services/sd_card_services/sd_card_manager.c`

### Per-session integrity manifest (#924)

Every SD **streaming** session writes one extra file, `<datafile>.mfst` -- the
FULL stream filename plus the extension, so `exp.csv` gets `exp.csv.mfst` (the
name was `<base>.mfst` until review round r17 of the #1124 pull request, before
it merged; no released or main firmware ever wrote `<base>.mfst`) -- in the
configured directory beside its stream files. It holds one line per stream file,
appended as that file is closed:

```
DAQiFi/experiment.csv,20480,0x1A2B3C4D
DAQiFi/experiment-1.csv,20480,0x7788AA99
DAQiFi/P001/experiment-65.csv,9012,0x00C0FFEE
DAQiFi/P001/experiment-66.csv,4096,0xDEADBEEF,PARTIAL
```

`<name>,<bytes>,0x<CRC32>[,PARTIAL]`, LF-terminated, no header row — so **the
line count is the session's stream-file count**.

**The optional fourth field.** `,PARTIAL` means *the record and the file on the
card may disagree about the length, in **either** direction* — `<CRC32>` covers
the first `<bytes>` bytes **as the firmware counted them**, and nothing
guarantees the file is that long. It is appended as a fourth field rather than
by altering the first three, so a reader indexing `[0..2]` is unaffected and the
CRC stays verifiable. Five conditions set it:

| condition | the file may be |
|---|---|
| a data write returned an error (`SDCardWrite`) | **longer** than `<bytes>` |
| the #824 header write returned an error | **longer** than `<bytes>` |
| a `FileSync` before unmount failed | **shorter** than `<bytes>` |
| a `FileClose` during unmount failed | **shorter** than `<bytes>` |
| a part was closed with bytes its last good sync did not cover (#1445) | **shorter** than `<bytes>` |

The first two are Harmony destroying FatFs's partial byte count (it overwrites
`*bw` with `0xFFFFFFFF` on any error, so bytes may be on the card that nothing
can count); the next two are `FF_FS_TINY == 0`, so counted bytes may still be in
FatFs's per-file sector cache when the unmount discards them. The last also
covers a rotation whose sync failed, which used to leave its record unmarked.

**Those bytes are counted (#1445).** A written byte reaches the card only at a
sync, so a lost card takes everything since the last one with it. When a part is
closed, the firmware adds the bytes written since the last sync that really ran
to `SdDroppedBytes`. A close counts as a sync, so a healthy recording adds
nothing. The close's own result is not enough: after a failed sync it usually
returns success, because `f_sync` clears FatFs's "modified" flag even when its
directory write failed, and the sync inside the close then does nothing. So
after a failure, a success counts only once something more has been written. The
count is an upper bound when the failed sync's data did land. Each part after
the first also starts with a header that is not in `TotalBytesStreamed`, so the
byte balance for an SD-only CSV session is `TotalBytesStreamed + header x
(parts - 1) = bytes on the card + SdDroppedBytes`, plus any packet STOP
abandoned.

A **protobuf** session differs at the first file: its `sd_metadata` header
(#1177) goes into the SD buffer through `Streaming_WriteSdFirstFileHeader`,
which does not add to `TotalBytesStreamed`, so file 1 is larger than the
streamed count by that header's length. Measured on NQ1 (`main` `900e4801`,
30-minute SD-only recordings at 16, 10, 5 and 1 channels): **+47 B** in each.
A CSV session's first-file header is written inline by the encoder and is
counted. With later parts starting with the header as above, the protobuf
balance is `TotalBytesStreamed + header x parts = bytes on the card +
SdDroppedBytes`. A verifier comparing file size with `TotalBytesStreamed` must
allow for it rather than read it as extra data.

**A verifier should therefore** read `min(bytes, filesize)` bytes of a marked
file, CRC them, and expect a match only when `filesize >= bytes`. An *unmarked*
line is the strong claim: `filesize == bytes` and the CRC covers all of it.

The name is the file's **full path**, configured directory included (#1124 r13,
operator item 8 = B). A manifest line can still be fed straight back to
`SYSTem:STORage:SD:CRC?` or `SYSTem:STORage:SD:GET`, because retrieval strips
the configured-directory prefix — so the full path is stripped exactly *once*
and names the file it describes. A bucketed file keeps its `P00n/` segment
inside that path, e.g. `DAQiFi/P001/experiment-65.csv`.

⚠️ Through r12 this read *relative to the configured directory*, and that is
precisely what made the record ambiguous: retrieval strips the directory too, so
a relative name was stripped **twice** and could open a different file. Recording
the full path is what retired the `P###`-folder-name refusal — see the removal
note further down.

**The CRC is accumulated over the WRITE path, not recomputed afterwards.**
`sd_card_manager.c` folds each successful `SYS_FS_FileWrite`'s landed bytes
into a running CRC-32 inside `SDCardWrite()` — the single funnel every
stream-file byte passes through — plus one fold at the #824 header write, the
only byte range that bypasses it. The accumulator is armed beside
`currentFileBytes = 0` in `OPEN_FILE` and finalized at the close that emits the
line, so `fileCrcRunning` covers precisely the bytes `currentFileBytes` counts.
That is what makes the recorded value equal both `zlib.crc32` of the downloaded
file and `SYST:STOR:SD:CRC?` for it; the firmware's CRC-32 (`Util/CRC32.c`) is
bit-identical to zlib's.

**Shape constraints, all of them load-bearing — do not "simplify" any of these
without reading #924:**

- **ONE file per SESSION, not per stream file.** A per-file `.crc32` sidecar
  adds one `f_open(CREATE)` per rotation and doubles the steady-state file
  count, and FatFs file-create is O(directory size) — that is the reproduced
  #689 wedge. The manifest costs exactly **one** extra create per session,
  attempted once (`manifestOpenAttempted`), so a create that *fails* is not
  retried at the next rotation.
- **Not a trailer inside each stream file.** The rotation path drains a
  *snapshot* of the circular buffer and cannot reopen a closed file
  (#757/#823/#824).
- **Never through the SD circular buffer.** Lines are written with direct
  `SYS_FS_FileWrite` calls, as the #824 header now is: the ring is drained into
  the file being *retired*, so a line pushed through it would land inside a
  stream file's payload.
- **All of it runs on `app_SDCardTask`.** The session-boundary hooks are *not*
  in `streaming.c` even though it owns the #824 header machinery, because that
  code runs on the streaming task and every `SYS_FS_*` call in this firmware is
  made by the SD task — the only task that pumps `DRV_SDSPI_Tasks()`. #824 set
  the precedent: streaming.c *builds* the header, the SD task *writes* it. The
  manifest has nothing for streaming.c to build, so the arm-time latch
  `gWriteSessionIsStreamingLog` (#824's) is the whole streaming-side input.
- **`gWriteSessionIsStreamingLog` gates it**, so `SYST:STOR:SD:BENCHmark` —
  which shares this same WRITE state and rotation path — produces no manifest.

**Three configurations get NO manifest, by refusal rather than by accident.**
Each is checked once, at manifest open, and each logs a `LOG_E` naming the
reason *and the remedy first* (Logger truncates the tail at 125 bytes); the
logging session itself continues normally. Withholding an integrity record must
never be what stops a capture.

⚠️ **Removed in #1124 r13 — a bucket-named `SD:DIR` is no longer refused.**
Through r12 this list began with *"a configured directory that carries a rotation
bucket's name"* (`P000`–`P999`), refused both at the `SYST:STOR:SD:DIRectory`
setter and again at manifest open for a value already in NVM. The reason was
that names were recorded **relative** to `SD:DIR` while `:GET`/`:CRC` *also*
strip `SD:DIR`: with `SD:DIR "P001"` a rotated file at `P001/P001/exp-64.csv`
was recorded as `P001/exp-64.csv`, and retrieval stripped the leading `P001/` a
second time, opening a different file or none.

Operator ruling 2026-10-27 (item 8 = B,
[issuecomment-6450419546](https://github.com/daqifi/daqifi-nyquist-firmware/pull/1124#issuecomment-6450419546)):
record every file by its **full path** instead. One strip then happens instead of
two, so record-then-retrieve is the identity for *every* directory name,
including a bucket-named one — and the refusal has nothing left to guard. Both
enforcement sites and both helpers (`SdManifest_RelativeName`,
`SdManifest_DirShadowsBucketName`) are gone. The two halves are pinned together
in `tests/host/Makefile`: dropping the refusal while leaving relative recording
would be the r11 defect with its guard removed.

- **A configured directory already holding `MAX_DIR_FILES` files** (#1124 r12).
  The manifest is always created in the *parent*, never in the session's #689
  bucket, so once a session rolls into `P001` nothing consults the parent's file
  count again and one manifest per session would accumulate there with no
  ceiling — walking the parent's FatFs entry count back toward the O(directory
  size) create wedge #689 exists to escape. Counted files-only, because the
  parent's budget has separate file and subdirectory terms and bucket 0 *is* the
  parent. An unreadable directory takes this same path: unreadable reads as
  full, the safe direction for a guard whose failure mode is re-entering a
  wedge. **This bounds the damage; it does not make manifests rotate.**
- **A name containing `,`, CR or LF.** The line format echoes the name raw, and
  `SD_ValidatePathParam` (`SCPIStorageSD.c`) accepts a comma — so
  `SYST:STOR:SD:FILE "trial,1.csv"` would emit a record reading as *four*
  fields, whose extracted name identifies no file. Refusing keeps the
  invariant **a manifest that exists is well-formed**, which is what lets the
  companion test treat an unparsable line as a defect rather than a
  possibility.
There is one more collision case, and it is handled by **renaming, not
refusing** -- and #1124 r17 turned it into a REFUSAL, there being one name now:
a stream already named `<x>.mfst` can make the manifest name the
same path as the stream file itself, so FatFs would refuse the duplicate
write-open (`FF_FS_LOCK` is 10) and the session would run with no integrity
records at all. Detected by comparing the two paths (so it holds for a rolled
#689 bucket too), and the manifest then goes to **`<file>.mfst`** — e.g.
`foo.mfst` logs to `foo.mfst.mfst`, with a `LOG_I` saying so.

That fallback is collision-free *by construction* rather than by luck: against
the first stream file it is that exact string plus a suffix, so it is strictly
longer; against a rotated part `<base>-N<ext>` equality would require
`<ext>.mfst` to equal `-N<ext>`, and those differ at the first character. One
retry therefore suffices — there is no loop and no counter.

**A short manifest write is completed, not abandoned.** The bytes of a partial
write are already on the card, so giving up leaves a headless fragment that the
*next* append concatenates onto — one lost record becoming two malformed ones
and every later line desynchronised. `sd_AppendManifestLine` finishes the line
with a bounded loop (`SD_MANIFEST_WRITE_TRIES`, no waiting and no yielding, so
the rotation window stays short); if it still cannot complete, it terminates the
fragment with a newline so the damage is **contained to one line**, which the
companion test's "every line parses" check then reports.

**No per-line `FileSync` in the rotation window.** Lines are appended inside the
rotation window that #757/#822/#824 spent three issues keeping short; a metadata
flush per rotation would add SD writes to exactly the window whose cost #924's
acceptance criteria measure. So the manifest is synced at the **periodic flush**
instead (`sd_SyncManifest`, after the data file's own sync succeeds, outside the
window), and inside the window only when the held-record queue is full, which
happens only when rotations outpace the periodic flush.

**After a card drop the manifest is resumed and its lost records are written
again (#1422, operator ruling 2026-12-11).** Before this the manifest reached
the card only at its close, so a drop lost every record of the session; the
continuation then found its own manifest shorter than it had written, refused
it as "not ours", and ended the session the recovery had just saved. Now:

- every record is **held as text** (`manifestPending`, `SD_MANIFEST_PENDING_MAX`
  = 2 lines) from before it is written until a sync confirms it;
  `manifestBytesSynced` is the **durable boundary**, always a line end;
- a sync or close that succeeds **right after a failed sync**, with nothing
  written since, confirms nothing and releases nothing
  (`manifestSyncUnconfirmed`): FatFs clears its "modified" flag even when a
  sync fails (`ff.c` `f_sync`), so that success did no I/O. The next landed
  write makes the following sync real again;
- the ownership gate claims our own closed manifest when it is **no longer**
  than our own writes can have left it (`manifestBytesClaim`, the most
  `manifestBytes` reached since the card last confirmed a size; a resume's
  trim lowers `manifestBytes` in FatFs's cache only), or at **any** size while
  nothing is durable yet;
- the resume (`sd_ResumeSessionManifest`) appends at the durable boundary, or
  **truncates back to it** when the file runs past it (a sync that reported
  failure but landed, or a fragment a successful close persisted), so nothing
  is written onto a partial line (#1124 r11) and nothing is recorded twice;
  then it writes the held records again. While nothing is durable yet it
  creates the manifest again whatever is there: every record is held or
  counted, and what is there may be the file the session's create replaced,
  which stays on the card until something makes the create durable;
- records past the queue's capacity are **counted**, and the resume logs
  `manifest lacks N record(s) lost with the card` rather than presenting the
  gap as a complete index.

**Kept, and listed for the operator's follow-up rather than removed** (the same
ruling: swapped-card safety is out of firmware scope), each only once something
is durable: the gate's refusal of an owned manifest **longer** than our own
writes can have left it, and the resume's refusals of a file shorter than the
durable boundary, longer than our own writes can have left it, or missing. Our own writes and a card drop cannot produce any of
them, so they exist only against a swapped card or a foreign writer. Each lets
the session continue; only the later records go unrecorded, and that is logged.

**Consequence, still stated:** a session ended by **power loss** can leave the
manifest short of the records since the last periodic flush. The files it
*does* name are still fully described, and `SYST:STOR:SD:CRC?` still answers
for the ones it does not.

The session's **last** file is recorded by `UNMOUNT_DISK`, not by the rotation
path (it is never rotated), which is also why a session that never rotates
still produces a one-line manifest.

**Accepted limitations (operator, #1124, 2026-12-02).** These are known and accepted as residuals; they are not defects waiting for a fix in this PR:

- **Files in a `~` or non-ASCII directory are unreachable over SCPI** (see `Util/SdManifest.h`). Remove them with the card in a PC.

**No whole-card manifest scan; a name-only part check instead (#1367).** #1124 scanned every manifest on the card before a session's first open and refused to create or truncate a file that another manifest recorded. #1367 removed that scan. It could outlast START's 5 s wait, it was not repeated after an error-recovery remount, and it was the largest single cost in the SD manager. In its place, a session's first open does one bounded, name-only pass over the configured directory and its #689 buckets (`sd_PartScan`). It reads directory entries only and opens no manifest. It notes which `<stem>[_NNN]-<N><ext>` and `.mfst` names already exist, using the `SdPartScan_*` grammar in `Util/SdPartScan.h`. Each directory read is bounded at 65,536 entries, the removed scan's corruption guard and FAT's own directory limit, so it never refuses a healthy directory (audit r5: an earlier 2048 cap refused START in a directory of 2,048 unrelated files, which logged before #1367). A directory that large is slow to read, about 0.14 ms per name on the bench card. Hitting the bound, or any read fault, refuses START as unreadable (`SD_REFUSE_TARGET_UNREADABLE`) rather than passing. A **directory** at a rotation-part data path counts as that part being taken, because the session's rotation would find the path occupied (audit r5). The pass reads **every** bucket index, `P001` to `P064`, past any gap (`SdPartScan_ReadPastAbsent`). #689 creates buckets in ascending order, but a bucket deleted on a PC leaves a gap. This session then fills it, because #689 picks the first bucket with room, and that makes the buckets past the gap reachable by the open-time existing-target search. Stopping at the gap chose a name whose part already sat past it, and that session's rotation was refused (audit r6). The removed #1124 scan probed every index for the same reason. An absent index costs one failed directory open, once per session. Only a missing configured directory stops the pass, since no bucket can exist under it.

- **Without `,1`, a part-name collision renames the session, never the part.** If any rotation-part name of the configured name exists (data or `.mfst`), START walks the #1366 sequence (`<stem>_001<ext>`, ... `<stem>_063<ext>`) and commits the first name whose base and part names are all free, so `SYST:STOR:SD:FILE?` reports it and a `LOG_I` names it. Before this, the session opened its base and then stopped at the first rotation, because #1124 refused the existing part. **The user's own configured name is never renamed.** If `<dir>/<name>` itself exists, the #1124 gate still refuses it as `SD_REFUSE_TARGET_EXISTS`. Renaming that case too ("always rename") is deferred until the shipped clients read `SD:FILE?`. Today they all download by the name they configured. On the default name the #1366 walk already covers both.
- **The same pass answers the #1366 walk.** The pass also records which candidates (`<stem>`, `<stem>_001` ... `<stem>_063`, with the configured extension) are themselves taken: a file or directory of that name in any scanned directory, or `<candidate>.mfst` in the configured directory. Those are the questions the #1366 walk used to ask one candidate at a time with `f_stat`, one per bucket. The walk now asks only whether a candidate is a recorded rotation part, which needs no `f_stat` for a `_NNN` name. Measured on a card filled to the #689 ceiling (about 4,160 names in 65 directories), from the first open to the bucket choice: the pass took 581–590 ms, and the walk took 0 ms whether it tried one candidate or two. On main with #1366 alone, the walk took 895 ms for one candidate, about 0.9 s per further candidate, so two renames ran past START's 5 s wait. `tests/host/test_1367_part_scan.c` checks that the pass plus the probe give `SdDefName_CheckCandidate`'s answer for every candidate, on 3,000 random cards.
- **The same pass tells a file change which folders to search (#1532).** At every file change the open step looks for the next part name in the current folder and the numbered folders after it. A name that is not there costs a read of the whole folder, and FAT keeps the entries of deleted files, so emptied folders cost as much as full ones. With about 20 of them the search outlasted the 32 KB SD buffer and data was lost at every file change. The pass now records the folders that hold any name of the session's family (`SdNameFolders` in `Util/SdPartScan.h`), and a file change visits only those and the current folder. It also records the folders that do not exist, because the search ends at the first of them: a gap, left by folders deleted on a PC, must not be stepped over into a folder the full search never reaches. A folder past the current one that was missing at START is still missing, since only `sd_EnterBucket` creates numbered folders, one after the other. The list is used only when it is certain: it is cleared at every first open and every unmount, and it must match the configured directory and name. Otherwise every folder is searched as before. That covers a name holding `/`, `~` or a non-ASCII byte, or ending in a space or dot, `SD:BENCHmark`, and the rest of a session that recovered from a card error. A folder that is skipped is not checked for readability either, so an unreadable folder the session does not need no longer ends a running recording; START still refuses on it, and so does a file change that visits it. If the list were wrong, the open itself still refuses an existing file without a `,1` grant, and the part would exist twice, in two folders. The session's first open still searches every folder.
- **With `,1`, a foreign part refuses (`SD_REFUSE_FOREIGN_PART`).** A `,1` grant covers every file the session writes, including its rotation parts. A rotation-part name is **another capture's** file when it has its own manifest, `<stem>-<N><ext>.mfst`, and that data file exists. A session never writes a manifest for a part, so the test cannot fire on the session's own earlier parts. A manifest always lives in the configured directory, but #689 can place that capture's *first file* in a bucket when the configured directory is full, so a part manifest in the configured directory is matched against that part's data file in the configured directory **or any bucket**. START checks this in the name-only pass. The open checks it again for every target other than `<dir>/<name>` (`SdPartGuard_Check`), which costs one `f_stat` per part in the configured directory and up to three per part in a bucket, and only under `,1`. Every session writes one manifest, at `<its configured dir>/<its name>.mfst`, and its data lands in that directory or one of its buckets. So a manifest recording an existing target `<X>/<leaf>` sits in X, or in the directory X is a bucket of. Its name is either the leaf (the target is that session's first file) or the leaf's **owner**: `<stem><ext>` when the leaf parses as `<stem>-<N><ext>` (the target is that session's part N). The `,1` narrowings put X at the configured directory or one of its buckets, which leaves four paths. Only a regular **file** at one of them is a manifest: a directory wearing a manifest's name records nothing, and both the START pass and the open-time check ignore one (`SdPartGuard_Ask`; audit r6: a directory named `exp-1.csv.mfst` used to refuse a `,1` re-run at its first rotation). (i) is `<X>/<leaf>.mfst`. For a target inside a bucket, the open-time check also asks:
- **(iii)** Is there a `<configured dir>/<target leaf>.mfst`? That is a capture named after the part whose first file #689 placed in this bucket. This question is skipped when the leaf is the configured name, because then the target is this session's own first file and that manifest is its own.
- **(ii)** Does the bucket hold `<owner of the leaf>.mfst`? That is a session configured in the bucket itself, of which the target is a rotation part. For one of this session's own parts the owner is the configured name, so this asks for `<name>.mfst` in the bucket. For this session's own first file it is the owner of the configured name, when that name parses as a part (audit r3: a `,1` session named `exp-1.csv` whose first file lands in a bucket that holds another session's `exp.csv.mfst`, and that session's `exp-1.csv`).
- The fourth path, `<configured dir>/<owner of the leaf>.mfst`, is this session's own manifest for its parts. For its first file the gate's rotation-part check already asks it (`sd_NameIsRotationPartOfExistingManifest`).

(ii) and (iii) can also refuse one of this session's own old parts that sits beside such a capture: loud, and nothing is lost.

| Layout, under `,1` | Result |
|---|---|
| Foreign part in the configured directory | refused |
| Configured name in a subdirectory, or looked up from a parent | unreachable: the `,1` setter refuses `/` in the name and bucket components in the directory |
| Target in a bucket with `<target>.mfst` | refused (open-time check (i)) |
| Target in a bucket that is the first file of a capture named after it, whose manifest is `<configured dir>/<leaf>.mfst` | refused (START pass, and open-time check (iii)) |
| Target in a bucket whose directory holds `<name>.mfst` | refused (open-time check (ii)) |
| First file in a bucket that is part N of a session configured in that bucket, e.g. `<bucket>/exp-1.csv` beside `<bucket>/exp.csv.mfst` | refused (open-time check (ii), on the owner of the leaf) |
| First file the session places in a bucket | covered by (i) and (ii), which apply to every target except `<dir>/<name>` |
| A foreign file with **no** manifest | **truncated**, as on main before #1367: a pre-existing limitation, unchanged |
| A foreign file whose manifest is at a name **not derived from it**, i.e. renamed or moved on a PC (audit r4) | **truncated**. Introduced by #1367: the removed scan read every manifest's contents, and a name-only check cannot see a renamed one. The other capture's record then fails verification, truthfully |

**Creating** a file at a name that another manifest records is no longer refused by a manifest scan. Some such names are caught by name anyway. A capture named like a part, for example `rec-1.csv` with its own `rec-1.csv.mfst`, makes `rec-1.csv` a taken part name of `rec.csv`, even after its data file is deleted, so a later `rec.csv` session renames. The target-manifest checks above catch others. Where a session does create such a file, nothing is lost: the old record fails against bytes it never described, which is a false corruption report.

Everything else the gate refused still refuses: an existing target without a `,1` grant, a target that cannot be inspected, a grant whose resolved path moved, a rotated part that the manifest at the target's manifest name already records, a manifest at that name the session cannot prove is its own, and the name checks (a `~`, non-ASCII bytes, or a name ending in `.mfst`). The `,1` opt-in's narrowings in `SCPIStorageSD.c` (no `/` in the name, no empty name, canonical directory form, no bucket directory) were added for the scan and are kept, so the setter's behaviour does not change.

**A first write that fails before any byte lands still continues (#1124 r42).** The recovery advances past an empty part that a session start or a rotation opened. That part stays on the card, recorded at 0 bytes, and the session continues in the next part. An empty part that a recovery itself opened is NOT advanced past, so a card that fails every write does not mint a new file per failure. Without a `,1` grant, that same-name reopen is refused and the session stops after one empty part. With a `,1` grant (#1124 r43), the session's overwrite authorization still covers the reopen, so the same empty name is reopened and recorded again on each such failure: the file count stays bounded, but the manifest can carry a stale 0-byte record for that name, which fails verification. This is the pre-r42 behaviour, narrowed by r42, not introduced by it.

**Recovery stops at the same part as rotation (#1365).** Rotation opens a next part only while the part counter is below `SD_CARD_MANAGER_MAX_SPLIT_FILES` (9999), so part 9999 is the last a session opens. A write failure in a part at or past that ceiling now ends the session instead of continuing in the next part. The failed part is kept and recorded, as on any recovery. Before this, recovery had no ceiling, and after 10,064 failures in one session it could open part indices that the part-suffix parser cannot represent (#1124 Residual 9).

**Companion test:** `test_924_sd_manifest.py` (daqifi-python-test-suite).
**Host test:** `tests/host/test_924_sd_manifest.c` compiles the real
`Util/SdManifest.h` and `Util/CRC32.c`, and its Makefile target fails the
*build* if `sd_card_manager.c` stops folding the CRC or stops rendering lines
through `SdManifest_FormatLine`.

### A default-name session takes the next free name (#1366)

Since #1124 a session will not truncate an existing file unless the client grants it with `SYST:STOR:SD:FILE "<name>",1`. On the boot default name, `default.bin`, that refused every session after the first. So while the session is **on the default name**, `SYST:STReam:START` picks the first free name from a fixed sequence instead:

```
default.bin, default_001.bin, default_002.bin, ... default_063.bin
```

- **"On the default name"** is a runtime flag (`fileIsDefault`) that starts true at boot and is cleared by any `SD:FILE` that commits a name. An explicit `SD:FILE "default.bin"` counts as a chosen name, so it keeps the #1124 refuse-by-default rule. The flag is not saved to NVM; after a reboot the session is on the default name again.
- **Only a session's first open walks.** Rotation parts and error recovery keep the session's name. A `,1` grant means overwrite, so it does not walk. `SD:BENCHmark`'s scratch name has its own walk (#958) and does not use this one.
- **A candidate is free** when it has no manifest (`<dir>/<candidate>.mfst`), no file of that name in bucket 0 or in any existing #689 bucket (`P001`... `P064`, read past a gap since #1367 audit r6), and is not a recorded rotation part of another session.
- **The session name advances, never the part index.** `<stem>-<N><ext>` already names part N of a session, so a generated name uses `_` and never ends in `-<digits>`. Its manifest and its rotation parts follow it (`default_001.bin.mfst`, `default_001-1.bin`, ...).
- **Three outcomes, as #958's walk:** a free name is committed to the runtime settings before the data and manifest paths are derived, so `SYST:STOR:SD:FILE?` reports it (and a `LOG_I` names it when it is not `default.bin`). If all 64 names are taken, START is refused with `SD_REFUSE_DEFAULT_NAMES_EXHAUSTED` (name the log with `SD:FILE`, or delete old default logs). If a check cannot answer, the walk stops there and START is refused as unreadable rather than skipping to a later name. Both refusals end the session through the #1124 refusal path.
- **Known gap.** The walk does not ask whether a candidate is recorded in another session's manifest under a *different* name, and since #1367 nothing else asks either. Such a name is created rather than refused. The old record then fails verification, which is a false corruption report, not a loss.
- **Rotation-part names count too (#1367).** A candidate is also taken when any of its rotation-part names, data or `.mfst`, exists. The same walk renames a user-named session in that one case (see #1367 above).

The walk and the per-candidate rule are header-only in `Util/SdDefaultName.h`; `tests/host/test_1366_default_name.c` runs them against a fake card. Only the individual filesystem questions (`sd_DefName*` in `sd_card_manager.c`) are device-side.

**Companion test:** `test_924_sd_manifest.py` (daqifi-python-test-suite): a second default session gets `default_001.bin` with the first session's files untouched, a third gets `default_002.bin`, and an explicit `SD:FILE "default.bin"` still refuses.

### A refused START names its reason (#1480)

When the SD manager refuses the open behind `SYST:STReam:START` (or `SYST:STORage:SD:BENCHmark`), it records why in `writeRefuseReason`, and `sd_card_manager_WriteRefuseText()` words it. Before #1480 only the #689 bucket family (`StartupDirFull()`) reached that text. Every other recorded refusal fell through to the #988 latch, because the refusal ends the session and so moves `mode` off `WRITE`, and was reported as `the write arm was torn down before the file opened ... - retry`, a cause it was not and a retry that cannot succeed. Examples are the #1124 name rules, #1366 default names exhausted, #1367 a foreign part, and a manifest that is not ours. The wait also ran its full 5 s, holding the requesting transport's task.

- **Per request.** The callback clears the reason (`sd_card_manager_ClearWriteRefuseReason()`) with the two startup flags, before it publishes `MODE_WRITE`, so a recorded reason is about this request.
- **The wait ends on it.** The ready-wait loop breaks when `sd_card_manager_WriteArmRefused()` is true, meaning a reason is recorded *and* the arm is gone. The reason alone is not enough, because the #689 bucket walk records one and can then succeed on the next bucket with `mode` still `WRITE`. A teardown with no reason still latches and keeps waiting, as #988 requires.
- **Its rank.** START: dir-full (#689), disk-full (#498), **recorded refusal**, live suspend reason (#953), torn-down (#988), generic timeout. SD:BENCH is the same without disk-full. A recorded refusal ranks with the other recorded verdicts and above the live suspend reason, for #953's reason: it proves the open ran and refused, while the suspend reason only says who owns SPI4 now.
- **The message.** `sd_card_manager_LogWriteRefusal()` logs `[SD] STR:START refused: <reason>` (or `[SD] SD:BENCH refused: ...`), and the SCPI error is still `-200`. Several reasons are 140-200 bytes against Logger's 125-byte ceiling, and the remedy is at the end, so the text is split at spaces into 84-byte pieces (`Util/LogChunk.h`), each continuation logged as `[SD] STR:START refused (cont): ...`. `torn down - retry` now appears only for a teardown with no recorded reason.

Host tests: `tests/host/test_1480_log_chunk.c` for the split, and the cascade and loop models in `test_1121_start_streaming_arm_cascade.c` (START) and `test_953_bench_suspend_diagnosis.c` (SD:BENCH).

### SD Card Sector-Aligned Writes

The WRITE_TO_FILE state extracts data from the circular buffer in 512-byte sector-aligned chunks. This allows FatFS to use its fast path (`disk_write()` directly from the user buffer) instead of the per-sector `memcpy` + dirty-flag path. Measured improvement: ~55% throughput gain on SPI-mode SD cards (~500 KB/s vs ~320 KB/s with same benchmark method).

**Key design rules:**
- **Normal writes** (WRITE_TO_FILE loop): Wait for ≥512 bytes available, extract in sector multiples up to `WBUFFER_SIZE`
- **Drain paths** (rotation and UNMOUNT): Do NOT sector-align — must flush all remaining data including sub-sector tails
- **UNMOUNT_DISK**: Drains both pending writeBuffer and circular buffer before file close to prevent data loss on streaming stop

**Implementation:** `firmware/src/services/sd_card_services/sd_card_manager.c` (search for `SD_SECTOR_SIZE_BYTES`)
