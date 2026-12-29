# DAQiFi Nyquist Firmware v3.10.0

**Release date:** 2026-12-23 (UTC).
**Status:** Released: re-cut to add PR #1627 and PR #1635, and validated on the re-cut image (see "Validation").
**Release commit:** `d3ab1a87`, the source of the attached `.hex`. The `v3.10.0` tag goes on that commit, not on the tip of `main`: `main` has since taken PR #1654, PR #1639, PR #1662, PR #1667 and PR #1665, which ship in the next release.
**Baseline:** v3.9.1. **174 commits** on `main` from `v3.9.1` to `d3ab1a87`: 4 release commits (PR #1261, PR #1589, PR #1600 and PR #1652, which mark releases or carry notes and version bumps) and **170** others: 119 fixes, 22 features, 1 performance change, and the rest docs, tests, CI, lint and build.

3.10.0 is a **correctness release with client-visible changes**. Most of its weight is in six places:

1. **Streamed output a standard reader can trust.**
   - JSON streams no longer pack several samples into one object with repeated keys, which a standard JSON parser reads as only the last sample (#1569, PR #1575).
   - Protobuf pairs each digital sample with its own tick after a backlog (#1567, PR #1571).
   - The stream headers say what unit the analog values are in (#1179).
2. **SD logging that keeps going and says what it wrote.**
   - Every SD streaming session writes a manifest with a CRC32 per file (#924).
   - A pulled USB cable, or a USB host that stops reading, no longer stops or starves an SD recording (#1425).
   - A card dropped mid-session no longer ends the logging.
3. **SCPI framing and refusals.**
   - While a stream runs, commands that are not safe mid-stream are refused with `-221` before they run (#1353).
   - A command with a parameter too many is refused before it runs, instead of running and then erroring (#1401).
   - Replies no longer carry an extra empty line (#1452, #1465).
4. **Standby is honest.** In standby, analog inputs and SD operations are refused instead of answering with old data (#1485, #1439).
5. **WiFi that recovers on its own.**
   - A WiFi module that has run out of send buffers is no longer left that way. That state stopped TCP replies and filled the log with `[mDNS] bind() failed` lines until a WiFi power cycle (#1592, PR #1596).
   - A WiFi module whose start-up fails is reset and retried, instead of WiFi staying off until a WiFi power cycle (#1602, PR #1605).
   - A connect that fails while re-applying settings is retried (#1583, PR #1584), and a retry no longer reverts a staged SSID (#1585, PR #1587).
6. **USB and WiFi diagnostics.** `SYSTem:STReam:STATS?` gains 45 fields covering the USB device, receive and write paths, WiFi accept, in-flight state, link losses, send-buffer grants and failed module start-ups, SD free space, mid-stream refusals and sub-1% sample loss.

> **Read "Client-visible changes" before upgrading a client.** Several changes alter bytes on the wire or turn a silent acceptance into an error.

---

## Client-visible changes

### Stream formats

- **JSON: one object per sample (#1569, PR #1575).**
  - **The defect.** When sample sets queued up, for example behind a host that paused reading, the encoder wrote them into one object as repeated `"ts"`/`"ai"` keys. A standard JSON parser keeps only the last value of a repeated key. That includes Python's `json.loads` and JavaScript's `JSON.parse`. So every set but the last was lost, while the device counted it as sent.
  - **Now:** each analog set is its own object, `{"ts":…,"ai":[…]}`.
  - **With the digital port on,** each digital sample is also its own object, with its own stamp: `{"ts":<its own stamp>,"di":[{"ts":0,"mask":M,"val":V}]}`. That is the shape the firmware already wrote when only digital samples were queued. No object pairs an analog set with a digital sample any more, so a steady port-on stream carries **two objects per tick**.
  - **Bytes per tick with the port on** (from the PR): about +15% at 1 channel (96–98 → 111–113 B), about +4% at 16 channels (461 → 479 B).
  - **With the port off,** the output is byte-identical to 3.9.1 when nothing is queued.
  - **New rate cap:** JSON over USB with **1 channel and the digital port on** is capped at **6021 Hz**, 70% of the 8602 Hz 1-channel JSON cap (`STREAMING_JSON_DIO_1CH_FIT_PCT`, `streaming.h`). It is part of the per-interface transport cap that START enforces (#524). The 16-channel cap (1416 Hz) is unchanged.
- **Protobuf: each digital sample keeps its own tick (#1567, PR #1571).** After a backlog, digital values used to go out with later ticks' timestamps. Each is now paired by stamp with its own tick.
- **Protobuf: the first encode of a batch is bounded by the transport ring (#1568, PR #1573).** Before, a ring set by hand smaller than the encoder buffer could be handed a packet it could never hold. This covers protobuf over WiFi and USB; the SD part of #1568 is still open (see Known issues).
- **Protobuf streaming: `analog_in_data_mask` (field 76) on a short frame (#62, PR #1346).** When a channel has no valid sample on a tick, `analog_in_data` is shorter than the enabled-channel count. Bit *j* of the new mask says whether the *j*-th enabled channel is present. **An absent mask means every enabled channel is present.** It is emitted only on a short frame.
- **Protobuf SD header** (`sd_metadata`):
  - it now names the session's analog channels in `analog_in_port_enabled` (field 22) (#1377, PR #1404);
  - it says whether the digital port is logged, in the new `optional bool digital_port_logged = 77` (#1377, PR #1412).
- **CSV and JSON headers declare the analog unit (#1179, PR #1305).**
  - CSV gets a `# Units: raw|mV|V` line between the tick-rate line and the column header.
  - JSON gets `"units":"raw|mV|V"` in its `{"meta":{...}}` object.
  - Both are additive: a parser that skips `# ` lines, or reads meta keys by name, is unaffected. The same headers go into SD logs.
- **JSON samples are written without `snprintf` (#1550, PR #1551).** The output is byte-for-byte the same. With 4 decimals at the advertised maximum rate, JSON streams lost 7–20% of their samples; with this change the board run in the PR lost none at the same caps. The caps are unchanged.

### Voltage precision on a board without saved settings (#1548)

> **On a board without saved settings, readings change from millivolts (`1221`) to volts (`1.2207`). Programs that expect whole numbers must adapt, or set the precision back to 0 (below).**

- **What changed.** A board with no saved settings now starts with the number of decimals its converter needs: 4 on NQ1, 6 on NQ3, 7 on NQ2. Earlier firmware stored 0 (whole millivolts) by mistake.
- **Who sees it:**
  - a board after factory programming;
  - a board with damaged settings;
  - **any board updated in-app whose bootloader is older than v3.9.0.** That bootloader erases the saved settings on every update, so such a board changes even if 0 had been saved on purpose.

  A board that keeps its settings keeps its 0.
- **Where it shows.** `1221` (mV) becomes `1.2207` (V) in CSV and JSON streams, and in `MEASure:VOLTage:DC?` and `SOURce:VOLTage:LEVel?` replies. Protobuf streams are unchanged.
- **To go back:** `CONFigure:VOLTage:PRECision 0`, then `CONFigure:VOLTage:SAVE`.

### SCPI commands: added, extended, renamed, removed

- **Added: `SYSTem:STORage:SD:FILE?`** (#1176, PR #1299). It reports the staged logging file name as the setter accepts it, quoted.
  - Since PR #1436 (#1426) it answers `"<name>",<overwrite>,<isDefault>`, for example `"default.bin",0,1`.
  - `SD:FILE` takes the third field back, so sending the query's reply back restores the whole state.
- **Added, test hook: `SYSTem:DIAGnostic:WINC:FAULT <kind>,<n>`** (#1592, PR #1596; kind 3: #1602, PR #1605). It injects WiFi-module faults for the #1592 and #1602 regression tests: kind 1 loses the reply to the next *n* buffer requests, kind 2 duplicates them, kind 3 fails the next *n* WiFi-module start-ups, kind 0 disarms. It ships in this image, gated:
  - USB only: over TCP it is refused (`-200`) and the refusal is logged;
  - bounded: kind 0 to 3, *n* at most 1000 per arm and at most 5 for kind 3, anything else refused with `-224`;
  - logged: every arm and every disarm writes a `TEST HOOK` line to `SYSTem:LOG?`;
  - kinds 1 and 2 end at any WiFi-module re-initialisation; kind 3 is used up by them, one per start-up; a reboot ends all three.

  Kind 2 takes WiFi down for about 20 s, until the module is reset. Kind 3 takes WiFi down until the reset-and-retry described under "WiFi" brings it back: from a fresh episode, at most about 62 s of retry delay in all. It is the first `SYSTem:DIAGnostic` node that is a setter. It ships for now on the strength of that gate; the intent is to move hooks like it to development builds only, revisited under #1486.
- These are the only two new command patterns since v3.9.1; nothing was renamed or removed.
- **Extended: `SYSTem:STORage:SD:GET "<file>",<tag>`** (#1265, PR #1355). An optional numeric tag gives explicit framing: a `#SDGET <tag>` header line, an IEEE 488.2 definite-length block, and `__END_OF_FILE__ OK <bytes>` at the end. Untagged `SD:GET` is unchanged.
- **Extended: `SYSTem:STORage:SD:BENCHmark? 1`** (#1336, PR #1451) adds `"<path>",<parts>`, the file the benchmark wrote. Without the argument the reply is byte-identical.
- **Extended: a leading `/` names an SD file from the card root** in `SD:GET`, `SD:CRC` and `SD:DELete` (#1387, PR #1495). Before, the operand was always resolved against the directory configured when the command ran, so a path listed by one client could reach a different file after another client changed the directory.
- **Extended: `CONF:CAP:JSON?`:**
  - `identity.cal.cal_channel_ids` lists every channel ID the calibration commands accept, including the monitoring IDs (#1272, PR #1294);
  - `identity.cal.factory_slot` is `"blank"`, `"valid"`, `"invalid"` or `"unknown"`, so "never calibrated" and "calibration damaged" can be told apart (#1185, PR #1318).
- **Test and diagnostic hooks ship in this image** (#1486, PR #1519). PR #1519 adds compile-time switches that can leave them out, but **every hook is on in every configuration, the release included,** `SYSTem:DIAGnostic:WINC:FAULT` among them (above). PR #1473 adds a bench-only card-drop arm, `SYSTem:STORage:SD:FAILNext 3`.

### New `SYSTem:STReam:STATS?` fields (45)

New fields are inserted among the existing ones, not only at the end: `StopDiscardedSamples` and `StopDiscardedDioSamples`, for example, come between `TotalSamplesStreamed` and `TotalBytesStreamed`. No field was renamed or removed, and the existing fields keep their order relative to each other. A client that reads fields by name is unaffected; a client that reads them by position must switch to reading by name.

| Field(s) | Says | Issue / PR |
|---|---|---|
| `SampleLossPPM` | sample loss in parts per million (`SampleLossPercent` reads 0 below 1%) | #1249 / #1296 |
| `MidStreamRefusals` | commands refused by the mid-stream gate | #1353 / #1358 |
| `StopDiscardedSamples`, `StopDiscardedDioSamples` | samples the session drain discarded at STOP | #1390 / #1414 |
| `SdFreeBytes`, `SdFreeAgeMs` | free space on the card during an SD session, and the reading's age | #1167 / #1405 |
| `WifiTcpInFlight` | WiFi sends whose completion has not arrived | #1388 / #1394 |
| `WifiAcceptAdopted`, `WifiRecvSessionDiscards` | accepts that reused the held socket number; receive replies discarded for a stale session | #1410 / #1428 |
| `WifiAdoptLatchedAbortSkips` | an adopted client's first receive that reported the old connection's reset | #1418 / #1471 |
| `WifiIpConflicts` | the WiFi module's IP-conflict events | #1324 / #1325 |
| `WifiStaDisconnects`, `WifiStaReconnectAttempts`, `WifiStaReconnects`, `WifiStaLastReconnectMs` | station-mode link-loss episodes, the connect attempts made during them, the episodes that ended with the link back, and how long the last one took | #1580 / #1582 |
| `WincZeroGrants`, `WincZeroGrantResets` | send-buffer requests the WiFi module answered with no buffer, and the module resets that answer triggered | #1592 / #1596 |
| `WincInitFaultResets` | WiFi-module resets made after a failed module start-up; it follows `WincZeroGrantResets` | #1602 / #1605 |
| `UsbWriteStalled`, `UsbWriteStallAgeMs`, `UsbWriteInFlight` | the USB write-stall latch | #1234 / #1356 |
| `UsbHostHaltClears`, `UsbReopenAborts`, `UsbWriteDropBytes` | host halt-clears on bulk IN; replies dropped at a port reopen | #1361 / #1384 |
| `UsbHostRxHaltClears` | host halt-clears on the OUT pipe | #1455 / #1457 |
| `UsbSuspendEvents`, `UsbResumeEvents`, `UsbResetEvents`, `UsbConfiguredEvents`, `UsbDeconfiguredEvents`, `UsbConfigured`, `UsbCdcState` | USB device-layer events and the CDC session state | #1449 / #1469 |
| `UsbReadArmed`, `UsbReadLastResult`, `UsbReadPendingBytes`, `UsbReadSubmitFails`, `UsbReadsCompleted`, `UsbRxDmaChannels`, `UsbRxDmaEnabled`, `UsbRxDmaErrors`, `UsbRxDmaRemaining`, `UsbRxIrpQueued`, `UsbRxPacketReady`, `UsbTaskPasses`, `UsbTxDmaErrors` | the USB receive path | #1449 / #1517 |

The `Usb*` fields can be read over TCP while USB is not answering.

The `WifiSta*` and `Winc*` fields are zeroed at boot and by `STATS:CLEar`, not by a stream START. A clear while a link-loss episode is open counts that episode again from the clear. While `WincZeroGrantResets` is above 0, bit 7 of `STATus:QUEStionable:CONDition?` is set.

### Inputs that now get an error

Each of these used to be accepted, partly applied, or answered with stale data.

- **Mid-stream command gate** (#1353, PR #1358).
  - **What is refused.** While a streaming session is live, a command whose table row is not tagged as stream-safe is refused with **`-221 Settings conflict`** before it runs. That includes `SYSTem:REboot`, the save and rename setters, every `SYSTem:MEMory:*` command, most SD commands, the `CONF:ADC:*` setters, `DIO:PORt:ENAble`, and every IEEE common command except `*IDN?`.
  - **What is still allowed:**
    - both stop spellings;
    - bus-free queries;
    - the output writes (DIO, PWM, DAC);
    - the live-measurement clears;
    - `SYSTem:POWer:STATe 0`, which ends the session;
    - `SYSTem:SYSInfoPB?` and the `SYSTem:ECHO -1` setting (PR #1635), so a client can still discover and connect to a board that is recording or streaming. Desktop 3.3.0 sends `SYSTem:ECHO -1` then `SYSTem:SYSInfoPB?` when it looks for a board on USB, and `SYSTem:ECHO -1` before `SYSTem:STReam:STOP` when it connects; with both refused, a board still recording to its SD card did not appear in its device list, and connecting to it failed. `SYSTem:ECHO -1` changes only the issuing connection's echo, never acquisition state; any other `ECHO` value is still refused with `-221` mid-session, because echo and the prompt would be written into the stream. `SYSInfoPB?` is refused on the transport that carries the stream, where its reply would land inside the data: query it over the other transport, or from an SD-only session.
  - `SCPI_RejectCfgClaim` now answers `-221` (it was `-200`).
  - **Quiet in-band errors:** while USB carries the stream, a USB-side error no longer writes an `**ERROR:` line into the data stream, and likewise for TCP when the stream goes over WiFi. The error queue and `SYST:ERR?` are unchanged.
- **A parameter too many is refused before the command runs** (#1401, PR #1442). Before, libscpi ran the callback, which applied its first value, and only then raised `-108`.
- **A malformed optional argument is refused** with `-104` before any side effect, instead of being read as absent (#876, PR #1326).
- **One error-queue entry per rejected argument, and the specific one** (#888, PR #1137). For example, an out-of-table channel index now queues an error that names it, instead of a generic `-200`.
- **`SYSTem:STReam:START` over WiFi while SD is enabled** answers `-221` and logs the reason (#1529, PR #1543). Before, it was accepted and no file was written: WiFi and the SD card share one SPI bus.
- **START chose `INTerface` 1 for itself, and that choice no longer sticks** (#1536, PR #1543). With `INTerface 0`, a START over WiFi used to leave 1 behind, so a later START over USB went to WiFi. An `INTerface 1` the user sends is still kept.
- **A session start while an iperf2 run is active** is refused (#1506, PR #1508), and `TXBLast` over 3600 s answers `-222`.
- **`SYSTem:POWer:STATe` for the opposite direction, sent before the previous request was handled,** is refused, never silently lost (#1481, PR #1482).
- **Standby** (`SYSTem:POWer:STATe 0`):
  - **SD operations are refused** (#1439, PR #1475). In particular, an SD command sent at once after `SYSTem:POWer:STATe 1` now gets `-200` instead of an empty answer, because the power setter is asynchronous. **Poll `SYSTem:POWer:STATe?` for 1 first.**
  - **`MEASure:VOLTage:DC? <ch>` answers `-200`**, with the reason in `SYSTem:LOG?`. The whole-list form answers `9.91E+37`, SCPI's not-a-number, for an enabled input (PR #1563).
  - **Health readings in standby** come from a fresh reading by the power task (#1485, PR #1499). `SYSTem:DIAGnostic:ADC?` reports `STALE=1` once its snapshot is old (PR #1493).
- **`MEASure:VOLTage:DC?` reports an enabled channel that has never converted since boot as `9.91E+37`** instead of `0` (PR #1447). A disabled channel still reads `0`. This and PR #1444 below improve #1443, which remains open.
- **Channel masks** (`-222`, nothing staged):
  - `CONF:ADC:SINGleend <mask>` refuses a mask that is negative or has a bit its query cannot report (#1434, PR #1438);
  - the channel-enable mask is refused the same way (#1427, PR #1431).
- **WiFi credentials** (#1395, PR #1402), with nothing staged on a refusal:
  - `LAN:PASs` refuses a key the WiFi module cannot use (`-224`): 1–7 characters, or 64 characters that are not all hex;
  - `LAN:PASs` and `LAN:SSID` refuse a second parameter (`-108`).
- **SD paths refuse a double quote** (`-224`), so a `DIRectory?` reply can be written back (#1175, PR #1292).
- **`SYSTem:STORage:SD:INFO?` with no card detected** answers "No SD Card Detected" and `-200`, instead of a CID line built from a stale buffer (#1271, PR #1297).
- **PWM** (#1545, #1547, PRs #1545 and #1565):
  - a duty that cannot be produced at the set frequency is refused with `-222` instead of silently becoming 0% (only above about 1.6 MHz);
  - `PWM:CHannel:DUTY` on a channel without PWM is refused with `-200`.

### Reply framing

- **No second, empty line after a reply that ends its own line in CRLF** (#1452, PR #1463). Sixteen direct-writer queries answered `\r\n\r\n`, among them `STR:STATS?`, `CONF:CAP:JSON?`, `SD:BENCHmark?`, a non-empty `SYSTem:LOG?` and `SYSTem:MEMory:FREE?`. A client reading one line per query fell one reply behind. An empty `SYSTem:LOG?` still answers exactly one `\r\n`.
- **Seven `SYSTem:COMMunicate` JSON queries end in CRLF** instead of a bare LF followed by an empty line (#1465, PR #1468).
- **A `;` after `SD:LISt?` starts a line of its own** (#1400, PR #1454): `SD:LISt?;*OPC?` now answers `…__END_OF_LIST__ OK\r\n;1\r\n`. A lone `SD:LISt?` is unchanged.
- **Mid-stream framing.** A message that produced no reply no longer writes SCPI framing into the stream (#1403, PR #1416). An error after a binary reply ending in `0x0A` gets its own line lead (#1413, PR #1446). A compound message's error line no longer corrupts the reply (#1003/#1010, PR #1115).
- **Number formatting.**
  - Double replies take their digits from the vendored Ryu, not the libc `%g`, so calibration coefficients needing 16–17 digits read back exactly (#1375, PR #1448). This applies to `CHANCALM?`/`CHANCALB?`, the `CONF:CAP:JSON?` coefficients and `DIO:MEAS:*`.
  - `CONF:CAP:JSON?` never emits a mangled number (#1364, PR #1374).

### SD file naming

- **A stream no longer overwrites an existing SD recording** (#1614, fixed by PR #1124). In 3.9.1, a stream start with SD enabled and a file name set opened that file with a truncate, so a later live USB stream with `SYSTem:STORage:SD:ENAble` left at 1 wiped the previous recording with no error. Now START is refused with `-200` and the file is left unchanged, unless `SD:FILE "<name>",1` granted the overwrite, which covers one recording only; `SYSTem:LOG?` gives the reason. A USB stream (interface 0) still records to SD while SD is enabled, as documented: send `SYSTem:STORage:SD:ENAble 0` before a live USB stream, or use interface 3 to stream to USB and record at the same time.
- **A default-name session takes the next free name** (#1366, PR #1373). While a session is still on the boot default, START logs to the first free name in `default.bin`, `default_001.bin`, … `default_063.bin`. Since #924 a session will not truncate an existing file unless `SD:FILE "<name>",1` grants it, which on the default name had refused every session after the first.
- **A part-name collision renames the session** unless `,1` was given (#1367, PR #1376). This replaces #1124's whole-card foreign-manifest scan with a bounded, name-only pass at a session's first open.
- **The per-session manifest** (#924, PR #1124): every SD streaming session writes `<file>.mfst` (for example `exp.csv.mfst`), one `<name>,<bytes>,0x<CRC32>` line per stream file, appended as each file is closed.

---

## SD logging

### SD recording with the interface left at USB (#1425, closed)

Issue #1425 is fixed in full by three PRs: #1552 and #1555 (below) and #1414 (STOP discards are counted; see "Streaming and encoders").

- **USB never holds up a session that records to SD** (#1425, PR #1552). With `INTerface 0` (USB) and SD logging on, a full USB buffer made the encoder wait up to 10 s, and a host that stopped reading cost the recording about 80–85% of its samples. Now a packet that finds no room is dropped for USB, counted in `UsbDroppedBytes`, and the recording carries on. `INTerface 3` never waited.
- **A pulled USB cable no longer ends an SD recording** (#1425, PR #1555). Such a session ended by itself after the dead-interface grace time (60 s by default), although the card was taking every byte.
### Other SD logging fixes

- **A card drop mid-session no longer ends the logging or its manifest** (PR #1473). A FAILNext 3 drop ends with its own session (#1518, PR #1531).
- **A low battery closes the SD log also with `OBDiag 0`** (#1556, PR #1557). Before, the file stayed open until the board lost power.
- **Bytes a closed file never got onto the card are counted** in `SdDroppedBytes` (#1445, PR #1516).
- **Only listed folders are searched at a file change** (#1532, PR #1538). On a card with many emptied `P###` folders, every file change of a split recording lost about 1.35 s of data.
- **SD operation results are bound to their own waiter** (#1479, PR #1501).
  - `SD:DELete` no longer answers `-200` and then deletes the file, and `SD:LISt?` no longer hides a failed mount (#1474, PR #1515).
  - An `SD:GET` whose card mount failed ends with its error (PR #1477).
  - Repeated drive-select failures give up instead of re-mounting forever (#1478, PR #1498).
- **`SD:GET`, `SD:CRC` and `SD:DELete` accept every name the device writes,** including long split parts and `P###/` buckets (#1386, PR #1453).
- **`SD:FORmat` partitions the whole card from its CSD capacity** (#1359, PR #1360). Before, it kept the card's existing partition size.
- **Other SD fixes:**
  - `SD:FILE` stages the name even while SD is off or no card is seen (#1253, PR #1264);
  - the log file's extension is taken from the leaf name (#1187, PR #1286);
  - `SD:BENCHmark` and `SD:GET` restore the idle SD buffers before arming (#1279, PR #1282);
  - an SD refusal on START or `SD:BENCHmark` names its recorded cause (PR #1484);
  - a STOP that lands mid rotation-open keeps the buffered tail (#1437, PR #1476);
  - `SD:ENAble` in standby no longer leaves the manager stuck (PR #1441);
  - an aborted SD transfer ends its ownership of its buffer (#1337/#1338, PR #1424);
  - #1031 error recovery ends at the rotation ceiling (#1365, PR #1372);
  - the MISO-release byte is clocked at the end of every SD bus phase (PR #1281);
  - a resync block the card accepted is reported with its sector (PR #1335);
  - `SD:INFO?` keeps `CrcOn,Resyncs` as its last two fields, which released daqifi-core reads from the end (#1419, PR #1420).

## Streaming and encoders

- **Samples discarded by the session drain at STOP are counted** (#1390, PR #1414), and the device's delivered-tick count is now exact.
- **A stop no longer zero-fills the encoder buffer** (#1227, PR #1310).
- **The session-end summary:**
  - stale scan ticks no longer push it past 100% (#1319, PR #1327);
  - a session whose scan never completed reports 100% window loss (#1301, PR #1307);
  - its headline says it stops before output (#1533, PR #1537).
- **Leaving benchmark pipeline mode clears the pattern it forced** (#1504, PR #1507).
- **The sample-queue grow checks the largest contiguous block before deleting** (#1349, PR #1350).
- **A packet no ring can hold is given up at once:** a host test was added for the #1021 fix (PR #1564). No firmware change.

## WiFi

- **A client that reuses the held socket number is adopted** instead of being refused and closed (#1410, PR #1428). Its first receive, if it reports the old connection's reset, is skipped (#1418, PR #1471).
- **No close is sent for a client the WiFi module reported gone** (#1407, PR #1535). From the PR: over 2000 idle reconnects, those that failed or took over 3 s fell from 216 to 104 per 1000. #1407 stays open.
- **A client that resets mid-batch frees the single TCP slot** instead of holding it for the 300 s idle timeout (PR #1406). The PR notes the hold can still happen when the reset coincides with an SD benchmark's SPI hold.
- **`SYSTem:STReam:WIFI:FINd?`:**
  - its stream goes only to the TCP client that issued it (#1492, PR #1513);
  - it refuses out-of-range rates and a missing TCP client (PR #1341); #939 remains open (see Known issues);
  - it never scores a zero-sample step clean (#1339, PR #1340).
- **The default name is reported as the suffixed one the module will use** (#1351, PR #1435). Before the MAC suffix is known, `LAN:SSID?` and `SYSInfoPB?` field 58 report an empty SSID instead of the bare `DAQiFi` (#1266, PR #1288).
- **`LAN:LOAD 1` and `LAN:FACRESET 1` update the runtime settings copy** that the getters, `APPLY` and `SAVE` use (#1347, PR #1348).
- **A WiFi module out of send buffers is reset, and requests are not duplicated** (#1592, PR #1596).
  - **The defect.** The vendor's bus driver resent a buffer request after any failure, even one that came after the module had already acted on it. The module then granted two buffers and the host used one, so a buffer leaked each time. Once the pool was gone, every send failed: TCP stopped answering and mDNS filled the log with `bind() failed ... rc=-9`. Only a WiFi power cycle cleared it.
  - **Now:** a request or hand-back is resent only when the module did not act on it. When that cannot be told, the module is reset rather than guessed at. A backstop resets the module when, over 5 s, at least 100 buffer requests got no buffer and they were at least 95% of all requests. A field report shows the same storm on 3.9.1. A TCP client that simply stops reading does not trip it.
  - The new `WincZeroGrants` and `WincZeroGrantResets` fields count both (see above).
- **A WiFi module whose start-up fails is reset and retried** (#1602, PR #1605).
  - **The defect.** When the module failed to start, for example with `m2m_wifi_init_hold failed (device not responding)` in the log, the WiFi driver kept that error and nothing cleared it. WiFi stayed off until `SYSTem:COMMunicate:LAN:POWer 0` and then `1`. It was seen in a long USB+SD recording soak while validating this release.
  - **Now:** the board resets the module and tries again. The first retry waits 2 s and each later one doubles the wait, up to 60 s, until a start-up succeeds. The wait goes back to 2 s after a successful start-up, `LAN:POWer 0`, standby, or an applied network change.
  - **`SYSTem:COMMunicate:LAN:CONnected?`** answers `INITFAULT` for the whole episode, the waits included, and `INIT` while a retry's start-up runs. It clears when a start-up succeeds. The other LAN queries, such as `ADDRess?`, refuse with `-200` during a reset, as when WiFi is off.
  - The new `WincInitFaultResets` field counts the resets (see above).
  - **Limit:** the retries run only while WiFi is enabled. If the start-up failed while WiFi was disabled, an `APPLY` that enables it does not recover it (#1609); `LAN:POWer 0` and then `1`, standby and back, `SYSTem:COMMunicate:LAN:HRESet`, or a reboot do.
  - A module that never starts, for example one with blank or mismatched WiFi firmware, keeps failing: reflash its firmware.
- **A failed connect while re-applying settings is retried** (#1583, PR #1584). With the station link already down, an `APPLY` whose connect failed was logged and never retried, so the board stayed offline even after the access point came back. 3.9.1 behaves the same way.
- **A connect retry no longer reverts a staged SSID** (#1585, PR #1587).
  - **The defect.** Every retry copied the SSID and hostname in use over the staged copy that `LAN:SSID` writes and `APPLY`/`SAVE` read. A corrected SSID staged after a failed join was replaced and the wrong one applied again (6 of 6 trials).
  - **Now:** the staged copy is overwritten only to add the MAC suffix to the bare default `DAQiFi`.
  - **One visible difference:** after `LAN:FACRESET` with no argument, `SAVE` stores the bare `DAQiFi`, not the suffixed name. The name after a reboot is the same.
- **Station link losses are counted and their recovery is logged** (#1580, PR #1582). When the link comes back, one `LOG_E` line reads `WiFi STA link restored: re-associated after N attempts, T ms`.
- **Other WiFi fixes:**
  - queued TCP output is no longer discarded when the pool is re-carved (#1223, PR #1329);
  - the WINC SPI client applies its own clock and mode (#1278, PR #1283);
  - a WINC message the host cannot read is acknowledged (#881, PR #1259);
  - IP-conflict events are counted and logged (#1324, PR #1325);
  - `eventFlags` writes are atomic (#1182, PR #1345);
  - an ordinary TCP client close is logged at INFO, not as an error (#1381, PR #1491).

## USB

- **A reply survives host halt-clears and is dropped at a port reopen** (#1361, PR #1384).
- **A USB `SD:LISt?` stops at a port reopen** instead of feeding the new opener (#1385, PR #1472).
- **The USB task wakes on a DTR edge** and cancels the armed write inside its waits (#1490, PR #1503).

## Calibration, ADC, DIO and power

- **Idle conversions are re-armed** once the last one has completed, so idle `MEASure:VOLTage:DC?` reads no longer freeze (PR #1444). This improves #1443, which remains open.
- **PWM outputs do exactly what was set** (PR #1545). From the PR:
  - a PWM frequency in the MHz range could stop the whole board, even with the PWM off;
  - every PWM frequency was slightly low, because each period was one timer tick long (1 kHz came out as 999.68 Hz at a 100 MHz peripheral clock, and is now 1000.00 Hz), so every PWM output changes a little;
  - a 0% duty now keeps the pin low;
  - a 100% duty now keeps it high;
  - all PWM pins still share one frequency.
- **PWM off drives an output pin low at once** (#1547, PR #1565).
- **`GPIO_PortWrite` touches only the pins in its mask** (#1561, PR #1562). Before, a concurrent change to another pin of the same port could be undone.
- **AUTO power setters write their field in place** (#1494, PR #1496).
- **The DIO terminal buffers stay disabled through boot** (#1626, PR #1627). The firmware's pin set-up used to switch on the output buffers of DIO 1, 2, 4, 6, 9, 11, 12 and 14 before it configured them, so after a restart from the powered-up state (`SYSTem:REboot`, a watchdog or a crash reset) those terminals could be driven briefly to an undefined level. It now keeps them disabled, matching the bootloader. DIO 9 and 11 are the SDA lines of the user I2C terminal. The fix is checked against the source by a host test; the brief drive was found by reading the source and was never measured.

## Logging, boot and crash records

- **The reset cause is logged at boot** (#1464, PR #1466). When the cause is abnormal, `SYSTem:LOG?` carries one line, `Reset cause: <names> (RCON 0x…)`, and the RCON flags are then cleared.
- **The crash record survives a reset** and is read through `SYSTem:LOG?` (#1190, PR #1334).
- **`SCPI_GetCommandHistory` no longer holds the shared response buffer for about 11 s** (PR #1008).

## Bootloader

- **A rejected `PROGRAM_FLASH` frame is dropped, not replayed** (#1198, PR #1330).
- **The application reset quad-word is programmed last** (PR #1363). The bootloader enters the application unless that word is erased, and it used to be programmed first, so an update cut off part-way (a power loss, a reset or a host crash) left a board that booted into a mostly blank application. A failed final write is not acknowledged.
- **`tools/release/build_bootloader.sh`** builds the bootloader alone, from a commit (#1391, PR #1523).

> **The bootloader cannot be updated in the field.** These fixes reach **newly programmed units only**; an in-app update does not change a board's bootloader (`docs/BUILD_AND_TOOLCHAIN.md`).

## Tools, CI and lint

- The SCPI wiki gate now compares callbacks and fails when the wiki hides an argument a command accepts (#1196, PRs #1306, #1525).
- The parameter-bound lint runs on preprocessed C and with the test hooks off (#1456, #1486).
- cppcheck now analyses FreeRTOS-including files and fails on any `#error` it reaches (#1309).
- The non-query-write gate covers four more C shapes (#1352).
- The claim-path gate covers every config-change claim (#896).

---

## Validation

All runs below are on this release's sources, commit `d3ab1a87`, on bench boards.

- **The release gate** ran on the standalone build of those sources (firmware CRC `D8D4403C`, read back from the board).
- **The published `.hex`** is the bootloader-linked build of the same sources (sha256 `ea2792d8b5b8e3542486781311d525ee85cc56f8499033e12285cfa2cc292097`, CRC `EE48D2C5` computed from the `.hex`).

The firmware changes since the earlier candidate (`0ca684b0`, whose results follow below as history) are PR #1627 (the DIO terminal buffers stay disabled from start-up) and PR #1635 (`SYSInfoPB?` and `ECHO` answered while a session is live). Neither touches the ADC or measurement paths.

### 1. Full release gate: 233 of 243 PASS

`release_gate.py` from `daqifi-python-test-suite` (commit `c3ffa92c`).

4 tests were skipped because the bench cannot run them: #1060 (needs a WiFi peer), #1148 and #1152 (need a factory calibration), and #1158 (NQ3 only).

6 tests did not pass. Each was re-run, and none showed a regression in this release:

- **#541 (ADC value liveness) and #1443: the gate's board has no 2 V reference rig,** which both tests need. On a board with the rig, this image passed #541 on all 9 legs and passed #1443.
- **#857: state left behind by earlier tests in the gate.** Run alone on this image, it passed (26 PASS).
- **#1217: stale manifest files on the card,** left there by the test itself. After a reboot the firmware refuses that file name, which is the intended behaviour of #1124; the test is being fixed in the test suite. On a clean card this image passed 9 of 9, as did the earlier candidate.
- **#1532: the SD card stall under "Known issues" (#1526).** It fails the same way on the earlier candidate.
- **#1395: expected,** because the run was not given WiFi credentials.

### 2. Focused runs, same image

- **#1602 (a WiFi module whose start-up fails is reset and retried):** PASS, run alone.

### 3. The published image, through the bootloader

- **In-app update path (#909):** 12 of 12 checks PASS. Afterwards the board reported revision 3.10.0 and CRC `EE48D2C5`, the CRC computed from the `.hex`.
- **USB and SD smoke checks** on that image: clean.

### Earlier candidate, commit `0ca684b0`

Measured before PRs #1627 and #1635. The release gate ran on the standalone build (firmware CRC `81BF09CC`, read back from the board). Its bootloader-linked build (sha256 `4cd86afbff65f0a630691c8a13573ba9c5f11b6c8fe4e31f0f2695f86d5c4736`) was flashed through the bootloader, and the CRC read back from the board, `CF57A068`, matched the CRC computed from that `.hex` before flashing.

#### 1. Full release gate: 235 of 242 PASS

`release_gate.py` from `daqifi-python-test-suite` (commit `9d0fec44`). Record: `release_gate_20261221_220817.csv`, sha256 `af95cb6e4138c80a525a5f43f1b86b945cd05a65c110f4b7150edc765ff76b1e`.

4 tests were skipped because the bench cannot run them: #1060 (needs a WiFi peer), #1148 and #1152 (need a factory calibration), and #1158 (NQ3 only).

3 tests did not pass. Each was re-run on the same board and image, and none showed a firmware regression:

- **#1592 (WiFi send-buffer test): a stale test.** It injected a WiFi-module start-up fault, which this release now handles as a real start-up failure (#1602, PR #1605). With the test changed to inject a different fault, it passed 9 of 9. The #1592 fix worked: the module was reset after 24.5 s, and TCP was back 1.2 s later.
- **#860 (SD release test): skipped its check because a TCP connection did not complete.** That fits the immediate-reconnect issue (#1407, #1615) under "Known issues". Run alone, it passed 3 of 3.
- **#164 (JSON encoder no-loss test): one framing break at 2.5 times the rate cap, in 1 of 7 runs.** Run alone, it passed 6 of 6. The break is thought to come from the host PC's reader losing whole USB packets rather than from the firmware, but that is not proven, and a longer run is planned.

#### 2. Soaks and focused runs, same image

- **#1532 soak:** 5 of 5 PASS.
- **#1602 (a WiFi module whose start-up fails is reset and retried):** 11 of 11 PASS.

#### 3. The published image, through the bootloader

- **Bootloader flash:** the `.hex` was programmed through the bootloader (v2.0, whose sources are unchanged since `3895ab32`), with every one of its 63,613 records (1,256,972 bytes) acknowledged. The board then booted this release, answered `*IDN?` and streamed: 14 of 14 checks PASS.
- **In-app update path (#909):** a board running 3.9.1 (CRC `EF508207`) was sent `SYSTem:FORceBoot` and updated to this image through the bootloader's USB HID protocol: 12 of 12 checks PASS, CRC `CF57A068` read back afterwards. A first attempt stopped on a test-tool fault before anything was written to the board; the fault is tracked in the test suite.

### Earlier run, on the image before the WiFi fixes

The run below is on an earlier image (commit `c92938e2`, CRC `4B5C89AD`), before PRs #1582, #1584, #1587, #1596 and #1605. It is kept as history. The full record, with every CSV and its sha256, is the release-gate summary on PR #1589.

#### 1. Full release gate: 225 of 237 OK

`release_gate.py` from `daqifi-python-test-suite`. 10 tests failed or errored and 2 were not judged:

| | tests |
|---|---|
| FAIL | #164, #1425, #780, #691, #844 |
| ERROR | #959, #1148, #1152, #1395, #1532 |
| not judged | #1060 (needs a WiFi peer), #1158 (NQ3 only) |

#### 2. Triage of the 10, same image

- **#164, #691, #780, #959: test defects,** fixed in the test suite. #164's fixed rate formed no backlog on this board. #691 and #780 waited a fixed time after formatting the card, and a large card takes about 100 s to format. #959 is fixed too.
- **#1395: a launch error on the bench** (the WiFi credentials were not passed to the run). It PASSed in every later run.
- **#844, #1532:** PASS when re-run.
- **#1425:** intermittent, one sample missing at STOP; see #1590 below.
- **#1148, #1152:** errored, because they need a factory calibration and no bench board has one.

#### 3. Soaks, same image: all PASS

| run | result |
|---|---|
| #1217 SD stale-abort ring soak (20 min, TCP poller) | PASS; 0 SD write errors, 0 SD dropped bytes, 0 TCP errors in 4013 replies |
| #1255 SD chip-select / TCP soak (12 min) | PASS; 22.4 MB written, 0 errors, 0 dropped |
| #1262 SD MISO release / WiFi soak (90 min, 8 channels at 1000 Hz) | PASS; 168.9 MB written, 0 SD write errors, 0 SD dropped bytes, maximum write latency 117 ms |

Hand runs on the same image also PASSed: #589 (SD suspended contract; WiFi and SD concurrent) and #907 (SCPI house-style respellings). #1227's check read INCONCLUSIVE; that is #1591 below.

#### 4. Re-runs with the fixed tests, same image

These are filtered runs (`--only`), so they are not a full release-gate result.

- **The 8 tests the first fixes covered: 7 PASS.** #164 (2 checks), #691, #780, #844, #1395 and #1532 PASS. #1425 failed with one sample missing (#1590).
- **#959** on the test suite with its fix: PASS.

So of the 10 tests that failed or errored in the full gate, 7 now pass on this image; #1425 is #1590; #1148 and #1152 need a calibrated board.

## Known issues and caveats

These issues are open at the time of writing.

**Found while validating this release** (#1592 and #1602, also found then, are fixed; see "WiFi"):

- **#1590: a USB+SD recording can end one sample short, with no counter showing it.** Seen in the release gate's #1425 test, 2 failing runs out of 6 on the earlier release-candidate image (CRC `4B5C89AD`), both inside multi-test gate runs; 10 standalone runs reproduced nothing. One sample at STOP; the file and its CRC are intact.
- **#1591: `TotalBytesStreamed` can count one packet that never left** when a stream is stopped while that packet is held back, and no drop is booked. Over USB this shows as the device reporting one packet (17 bytes in the test) more than the host received. 3.9.1 counts the same packet and sends it zero-filled (#1227), so this release is better here: no corrupt data, only the over-count.
- **#1609: an `APPLY` that enables WiFi does not recover a module start-up that failed while WiFi was disabled.** `LAN:POWer 0` and then `1`, standby and back, `LAN:HRESet` or a reboot do (see "WiFi").
- **#1610: a WiFi-module firmware update requested while the board is retrying a failed module start-up can go wrong.** The update can start before its `APPLY`, switching USB to the update bridge, or the bridge's bus transfers can fail. Found by reading the source, not reproduced; a reboot recovers. Request a module firmware update only while `LAN:CONnected?` reads neither `INITFAULT` nor `INIT`.
- **#1621: SD logging can lose data intermittently, in CSV and Protobuf, at and below the rate caps.** In 120 s recordings at 4 decimal places, measured on the earlier 3.10.0 candidate 0ca684b0 (the SD paths are untouched by #1627/#1635; not re-run), on one board and one card, mostly three runs per setting: CSV with 5 channels lost data in 1 of 3 runs even at 1,425 Hz, two thirds of its 2,117 Hz cap; CSV with 16 channels lost data in 1 of 3 runs at its 1,285 Hz cap; CSV with 10 channels lost data in 2 of 2 runs at its 1,636 Hz cap; and Protobuf at the caps lost data in some runs with 5 and 16 channels, and in one run with 1 channel. CSV with 1 channel at its cap, CSV with 10 channels at 1,425 Hz, and Protobuf with 10 channels at its cap were clean in 3 of 3 runs, but no SD rate is guaranteed loss-free. Every loss coincided with an SD write pause of more than about 0.15 s (`SdWriteMaxLatencyMs` in `SYSTem:STReam:STATS?`); not every long pause caused loss. SD write speed varies by card. The loss is not new in this release: on the same board and card, with Protobuf, 5 channels and 5,081 Hz, 3.9.1 lost data in 2 of 13 runs and the earlier 3.10.0 candidate in 3 of 13. The loss shows only in `SdDroppedBytes` in `SYSTem:STReam:STATS?`; `SampleLossPercent` stays at 0, because it counts only samples dropped before encoding. Workarounds: check `SdDroppedBytes` after every recording. Before an SD-only recording, send `SYSTem:MEMory:SD:BUFfer 65536` and `SYSTem:MEMory:ENCoder:BUFfer 16384`, which doubles the SD buffer. Tested only at 5 channels, with Protobuf at 5,081 Hz on one board and card, 17 runs each way: the default layout lost data in all 4 runs that had a long write pause, and the larger buffer rode out all 3 that had one. These settings are not saved, so send them again after every restart. They also take every memory setting out of automatic sizing for all later streams, so send `SYSTem:MEMory:RESet` before streaming over USB or WiFi. Where loss is not acceptable, stream over USB with SD logging off (for USB with SD logging on, see #1628 below). A firmware fix is planned in #1631.
- **#1526: an SD card write stall can drop data in the middle of a recording.** The loss is counted in `SdDroppedBytes` (`SYSTem:STReam:STATS?`) and is never silent. The #1532 test hits it intermittently. In the gate re-runs, on one board, it lost up to 48,382 bytes in the middle of a file on this release's image (and nothing in two runs), and 52,110 bytes on the earlier 3.10.0 candidate, which had passed a 5-run #1532 soak (see "Validation"). So PR #1627 and PR #1635 did not introduce it; whether 3.9.1 has it was not measured.
- **#1628: a USB stream with SD logging on is limited only by the USB rate cap, so the SD copy can lose most of its data.** With `SYSTem:STReam:INTerface 0` and `SYSTem:STORage:SD:ENAble 1`, the stream is also written to SD, but the rate check at START applies only the USB limit. Measured on the earlier 3.10.0 candidate 0ca684b0 (the SD paths are untouched by #1627/#1635; not re-run) with 5 channels of CSV at 4 decimal places, one 120 s run per rate: at the accepted 5,978 Hz, USB lost nothing and the SD log dropped about three quarters of its data. The SD loss fell as the rate came down and was zero at 3,475 Hz. Protobuf and other channel counts were not tested. 3.9.1 applies the same USB-only limit. Workaround: with SD logging on during a USB stream, keep the rate well below the USB cap, and judge the SD log by `SdDroppedBytes` in `SYSTem:STReam:STATS?`, not by `SampleLossPercent`, which stays at 0. Fixed on `main` after this release by PR #1639, which caps such a stream for the SD log as well; that fix is not in 3.10.0.
- **#1629: `SYSTem:STORage:SD:FILE` sent straight after `SYSTem:STORage:SD:ENAble 1` is refused, and the recording then uses another name.** The card is still being mounted, so `SD:FILE` answers -200 and the name is not set. `START` still succeeds and records under the earlier name, or `default.bin`. Nothing reports it until a download of the requested name returns nothing and `SYSTem:ERRor?` reports -256; the data is on the card under the other name. Workarounds, both measured on the earlier 3.10.0 candidate 0ca684b0 (the SD paths are untouched by #1627/#1635; not re-run): send `SD:FILE` before `SD:ENAble 1`, or read `SYSTem:ERRor?` after `SD:ENAble 1` and after `SD:FILE`, and send `SD:FILE` again if it was refused with -200.
- **Calibration was not tested.** The calibration tests (#1148, #1152) need a board with a factory calibration, and no bench board has one.
- **`SYSTem:LOG?` may show `Sample queue resize skipped: need N, heap free F, largest L` at the start of a stream,** once per channel setup. It is benign: no samples are lost, and the sample pool is limited to the queue it already has (see `SamplePoolClampedSlots` in `SYSTem:MEMory:FREE?`).

**Open from earlier:**

- **#1581: during a long WiFi outage, every failed reconnect attempt writes its own error line,** and those lines can fill the 64-entry `SYSTem:LOG?` ring and push out older entries. Read the log soon after an outage if the earlier lines matter.
- **#1568 (SD part): a paired protobuf backlog in an SD session whose SD ring was set by hand smaller than the encoder buffer** (for example a 4,096 B ring with an 8,192 B encoder) produces a batch larger than the ring, and the batch is rejected whole. This needs a manual memory configuration; auto mode never sets a ring smaller than the encoder buffer. It was accepted as a residual of PR #1571.
- **#1586: once the sample pool fills, the encoder task can stop being woken** and the stream stalls until it is restarted.
- **#1570: in a CSV stream with the digital port on, a dropped digital sample can leave later rows pairing their digital value with the analog values of an earlier tick.**
  - **When it happens.** CSV pairs the two by position, not by timestamp. The stream's only output (USB, WiFi or SD) has to stall long enough for more than 256 digital samples to queue up, about 0.14 s at 1,800 Hz. A host that stops reading or an SD card that pauses can each cause that. USB with SD logging on does not, because it never waits for either output.
  - **What you see.** Until that backlog has been written out, rows can pair a digital value with the analog values of an earlier tick. How far apart depends on how fast the backlog drains: in one SD stall the digital values were 266 ticks newer for 662 rows, and in a 7 s USB host stall 30 rows were about 5,800 ticks apart. Rows written after the backlog drains are paired correctly. The drop is counted in `DioDroppedSamples` in `SYSTem:STReam:STATS?`, and each digital value still carries its own correct timestamp in its `dio_ts` column. The SD case was seen in 1 of 18 SD-stall runs on a development build; the USB case was reproduced on a board, by a host that stopped reading for 7 s at 1,000 Hz, on `main` at `ad3fda4e`. That commit's firmware differs from this release's only in the rate cap for a USB stream that also logs to SD (#1628) and in how the stream tracks an output that has gone down (#1648); the CSV encoder and the digital queue are unchanged between the two.
  - **Versions.** 3.9.1 has the same behaviour. This release removes one other way the columns got out of step: a digital sample kept for a tick whose analog values were dropped (#1567).
  - **Not affected.** Protobuf pairs by timestamp in this release (#1567), and JSON writes each digital sample with its own timestamp (#1569).
  - **Workarounds.** Stream digital and analog together as protobuf or JSON. Or take each digital value's time from `dio_ts` rather than treating a CSV row as one instant, and check `DioDroppedSamples` after a CSV recording.
  - Fixed on `main` after this release by PR #1665, which carries each tick's digital value in its own sample set; not in 3.10.0.
- **#1234: a WiFi TCP control session stalls, and is reset, while SD is logging.** It is much worse with `SD:PROTect 1`.
- **#1407: an immediate WiFi reconnect is sometimes accepted but never answered.** PR #1535 roughly halves how often it happens.
- **#1433: a chip-side remainder of the socket-number adoption** (#1428): a re-arm the WINC task services before it learns of the reused number still carries the old session.
- **#1530: START is refused after 5 s on a card with many recording folders,** though the card has room.
- **#1534: `SD:FILE` can change the name of a recording that has just started** (found by reading the source, not reproduced).
- **#1464: when the host PC sleeps for a few seconds, the board can reboot,** coming back in standby with unsaved settings at their defaults (`SYSTem:LOG?` may show a `Reset cause` line), **or its USB session can stop accepting commands** until the board is rebooted. No root cause is known. Keep the host PC awake during long sessions.
- **#1449: rarely, the USB session can stop accepting host writes** until the board is rebooted. Reopening the port does not bring it back; `SYSTem:REboot` over WiFi does, on a powered board that has joined a network. Unplugging USB does not restart a board that is running on its battery. Most observations came from one bench board later found to have test leads on its USB lines (when they were attached is not known); with them removed it has not recurred in 20 trials, and two other boards showed one or two similar stalls. The trigger first reported, a write while `SYSTem:STORage:SD:SPACe?` waited in standby, no longer applies in this release: `SD:SPACe?` is refused at once in standby (PR #1475).
- **#939: the cause of a hang seen with `SYSTem:STReam:WIFI:FINd? 40000,40000` is not known.** `FINd?` now refuses rates above 25000 Hz and a sweep with no TCP client (PR #1341), so that request is refused; other ways to ask for 40000 Hz have not been tested. If the TCP client that started a sweep disconnects, the sweep ends and the console is free again within about a second. If it stays connected and stops reading, the sweep ends after about 10 s with `LINK_STALLED`, but that client keeps the only TCP connection until it disconnects or the console idle timeout (300 s by default) closes it (PR #1513).
- **#1245: `SYSTem:STReam:THRoughput` over USB after repeated runs** can lose its result block, and host writes then stall. Reboot between long diagnostic sequences.
- **`SD:PROTect` is opt-in (default 0),** as in 3.9.0.
  - **Without it,** the stray-block overwrite #1217 describes can still happen.
  - **With it,** SD write throughput drops by about two thirds (per the design note in `SCPIStorageSD.c`), and #1234 gets much worse.
  - **It is not persisted,** so it must be set again after every boot.
- **Do not pull the SD card during a streaming session.** Stop the stream and SD logging first.
