# Logging system

> Split out of `CLAUDE.md` on 2026-09-10. That file is loaded into **every turn of
> every agent**, and at ~38k tokens it was ~13% of all token spend; this material is
> reference — needed when you work in this area, not on every task. **It is
> unchanged, not summarised.** Read it in full before changing anything it
> describes, and update it here rather than re-adding it to `CLAUDE.md`.

Compile-time ceilings vs runtime levels, ISR-safe logging, one-shot suppression, and the module map.

---

### Logging System

Two-layer logging: compile-time ceilings control which log calls exist in the binary (all modules compile at DEBUG ceiling — every `LOG_E`/`LOG_I`/`LOG_D` is present), runtime levels control which execute (~2 CPU cycles per call when disabled). All modules boot at ERROR. Levels: `0`=NONE, `1`=ERROR, `2`=INFO, `3`=DEBUG. Module names: `POWER`, `WIFI`, `SD`, `USB`, `SCPI`, `ADC`, `DAC`, `STREAM`, `ENCODER`, `GENERAL`. Runtime-only — resets to ERROR on reboot.

**SCPI Commands:**
```bash
SYST:LOG?              # Retrieve all log messages (clears buffer after dump)
SYST:LOG:CLEAR         # Clear log buffer without reading
SYST:LOG:TEST          # Add test messages (for verification)
SYST:LOG:LEVel <module>,<level>   # e.g. SYST:LOG:LEV STREAM,2
SYST:LOG:LEVel? [module]          # With module: level only; no arg: all modules with level+ceiling
SYST:LOG:LEVel:ALL <level>        # Set all modules at once
```

**ISR-safe logging:** `LOG_E`/`LOG_I`/`LOG_D` are ISR-aware — they detect ISR context via FreeRTOS `uxInterruptNesting` and automatically route through a deferred queue (`xQueueSendFromISR` + drain task). No separate ISR macros needed. Caveat: format args (`%d`, `%u`, etc.) are ignored in ISR context to avoid `vsnprintf` on the ISR stack — use static strings in ISR handlers.

**One-shot suppression:** Two bitmask-based one-shot systems prevent log flooding from high-frequency errors:

| Macro | Bitmask | Reset When | Use Case |
|-------|---------|-----------|----------|
| `LOG_E_ONCE(bit, ...)` | `gLogOneShot` | `SYST:LOG?` / `SYST:LOG:CLEAR` | ISR context (8-entry deferred queue) |
| `LOG_E_SESSION(bit, ...)` | `gSessionOneShot` | `Streaming_ClearStats()` at stream start | Streaming engine per-sample errors |

Both use `volatile uint32_t` bitmasks (up to 32 call sites each). Bit indices defined in `LogOnceBit_t` and `LogSessionBit_t` enums in `Logger.h`. **`gLogOneShot`'s bit is claimed by `Logger_OneShotClaim()` (#1125)**, an atomic test-and-set under `taskENTER_CRITICAL`/`taskENTER_CRITICAL_FROM_ISR` (picked at runtime by `uxInterruptNesting`, since this family — unlike `LOG_x_SESSION` — is documented ISR-callable): a preemption between an unguarded `|=`'s load and store can no longer erase another context's bit. **`gSessionOneShot`'s `|=` is still unguarded** as of this writing — a preemption there can still lose a bit, re-arming that session's one-shot for a second fire (task-context only, so a `taskENTER_CRITICAL`-only fix applies; tracked in #1028, not yet merged). Also available: `LOG_I_ONCE`, `LOG_D_ONCE`, `LOG_I_SESSION`, `LOG_D_SESSION`.

**SCPI error lines (#1576):** each transport's error callback (`SCPI_USB_Error` in `UsbCdc.c`, `SCPI_TCP_Error` in `wifi_tcp_server.c`) logs `SCPI Error <code>: <text>`.
- **No stream running:** one line per error, so a refused command can be looked up in `SYST:LOG?`.
- **A stream running on any interface:** only the first error of the stream is logged (`LOG_SESSION_SCPI_ERROR_MIDSTREAM`, shared by both transports), and later ones are not. Before this, a client polling during a stream without reading `SYSTem:ERRor?` wrote one line per refusal plus one per `-350 Queue overflow`, and flushed every other line out of the 64-entry ring.
- When the error queue is full, libscpi stores `-350` in place of the new error (`SCPI_ErrorAddInternal`, `error.c`), so a mid-stream error after the first one is in neither the log nor the queue.

**Module Mapping:**

| Module | Files |
|--------|-------|
| POWER | PowerApi.c, BQ24297.c |
| WIFI | wifi_manager.c, wifi_tcp_server.c, WINC driver |
| SD | sd_card_manager.c |
| USB | UsbCdc.c |
| SCPI | SCPIInterface.c, SCPIADC.c, SCPIDAC.c, SCPIDIO.c, SCPILAN.c, SCPIStorageSD.c |
| ADC | ADC.c, AD7609.c |
| DAC | DAC7718.c |
| STREAM | streaming.c |
| ENCODER | NanoPB_Encoder.c, csv_encoder.c, JSON_Encoder.c |
| GENERAL | app_freertos.c, AInSample.c, CircularBuffer.c, others |

**Circular buffer:** 64 messages × 128 bytes, mutex-protected; oldest message dropped when full.

**Boot reset-cause line (#1464):** every boot reads RCON first, builds `Reset cause: <names> (RCON 0x<hex>)`, where `<names>` are the flagged causes among `POR BOR EXTR SWR WDTO DMTO CMR BCFGFAIL BCFGERR` (or `none flagged`), and then clears the flags it read (`app_LogResetCause`, `app_freertos.c`). **A normal boot logs no reset-cause line.** Only an ABNORMAL cause is logged, with `LOG_E`: `WDTO`, `DMTO`, `CMR`, `BCFGFAIL`, `BCFGERR`, or `BOR` without `POR`, the brown-out (FRM DS60001118H: a POR also sets `BOR`, so `POR BOR` together is an ordinary power-up after USB power was removed). Ordinary causes (`POR`, `POR BOR`, `EXTR`, `SWR`, or none flagged) go to `LOG_I`, which this file's ERROR compile ceiling strips from the binary, so `SYST:LOG?` shows nothing for them. On a bootloader-linked image the bootloader clears `SWR` and `EXTR` before the application reads them (`bootloader.c`, `bootloader/firmware/src/app.c`). `IDLE`/`SLEEP` are wake flags, not reset causes, and are cleared with the rest.

**Compile-time ceiling override:** `#define LOG_LEVEL_WIFI LOG_LEVEL_NONE` (in Logger.h or project defines) strips a module's log calls from the binary entirely.

**Real-time UART logging (development only):** `#define ENABLE_ICSP_REALTIME_LOG 1` outputs logs via UART4 on ICSP pin 4 (RB0) at 921600 baud. Must be disabled before release.

**Implementation:** `firmware/src/Util/Logger.c`, `firmware/src/Util/Logger.h`
