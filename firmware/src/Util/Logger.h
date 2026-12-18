/* 
 * File:   Logger.h
 * Author: Daniel
 *
 * Created on October 5, 2016, 5:56 PM
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include "FreeRTOS.h"
#include "semphr.h"
#include "libraries/scpi/libscpi/inc/scpi/types.h"

#ifndef LOGGER_H
#define	LOGGER_H

#ifdef	__cplusplus
extern "C" {
#endif
    
    
    /////////////////////////////////////////////////////
    /* Set ENABLE_ICSP_REALTIME_LOG=1 in project defines to enable real-time UART logging via ICSP.
     * 
     * This feature outputs live debug logs through the ICSP pins (for in-house debugging only).
     * When enabled, pin 4 of the ICSP header (RB0) is configured as U4TX @ 921600bps (8-N-1).
     * 
     * WARNING: This interferes with standard ICSP programming functionality.
     * Only works in non-debug builds (when __DEBUG is not defined).
     * Must be disabled (set to 0) before releasing to customers.
     * 
     * Define in project settings or makefile: -DENABLE_ICSP_REALTIME_LOG=1
     */
    #ifndef ENABLE_ICSP_REALTIME_LOG
        #define ENABLE_ICSP_REALTIME_LOG 0
    #endif
   
    #if defined(ENABLE_ICSP_REALTIME_LOG) && (ENABLE_ICSP_REALTIME_LOG == 1)
    #warning "ENABLE_ICSP_REALTIME_LOG is ENABLED. Set to 0 before release."
    #endif

    
    
/**
 * @brief Library-level logging control macros and logging API
 * Provides compile-time logging control at a per-library/module level using log levels.
 *
 * -------------------------------
 * HOW TO USE LOG LEVELS:
 * -------------------------------
 * 1. Each library/module can define its own log level macro
 *    (e.g., LOG_LEVEL_WIFI, LOG_LEVEL_SD) to one of:
 *        LOG_LEVEL_NONE, LOG_LEVEL_ERROR, LOG_LEVEL_INFO, LOG_LEVEL_DEBUG
 *
 * 2. At the first line in the library/module source file (.c), define a local alias:
 *        #define LOG_LVL LOG_LEVEL_WIFI
 *    This links the module’s logging to its specific log level setting.
 *
 * 3. Depending on the selected LOG_LVL:
 *        - LOG_E() is enabled when LOG_LVL >= LOG_LEVEL_ERROR
 *        - LOG_I() is enabled when LOG_LVL >= LOG_LEVEL_INFO
 *        - LOG_D() is enabled when LOG_LVL >= LOG_LEVEL_DEBUG
 *    If LOG_LVL == LOG_LEVEL_NONE, all logging macros compile to nothing
 *    (zero runtime cost).
 *
 * 4. Change the per-module log level definitions below to control verbosity:
 *        #define LOG_LEVEL_WIFI    LOG_LEVEL_NONE    // Disable WiFi logs
 *        #define LOG_LEVEL_SD      LOG_LEVEL_DEBUG   // Enable detailed SD logs
 *
 * Example in wifi_manager.c:
 *    #define LOG_LVL LOG_LEVEL_WIFI
 *    LOG_I("WiFi connected, IP=%s\n", ipAddress);
 */
    
    
    /**
     * @name Log Level Definitions
     * @brief Log verbosity levels (higher = more verbose)
     * @{
     */
    #define LOG_LEVEL_NONE      0  /**< No logging - all macros compile to nothing */
    #define LOG_LEVEL_ERROR     1  /**< Errors only - unexpected failures, hardware errors */
    #define LOG_LEVEL_INFO      2  /**< Errors + Info - state changes, significant events */
    #define LOG_LEVEL_DEBUG     3  /**< All logging - verbose diagnostics, data flow tracing */
    /** @} */

    /**
     * @name Module IDs for runtime log level control
     * @brief Each module has a runtime log level in gLogLevels[], controllable
     *        via SCPI (SYST:LOG:LEV). Compile-time ceiling (LOG_LEVEL_xxx
     *        defines below) gates which macros are compiled in; runtime level
     *        controls which actually execute.
     * @{
     */
    typedef enum {
        LOG_MODULE_POWER = 0,   /**< PowerApi, BQ24297 */
        LOG_MODULE_WIFI,        /**< wifi_manager, wifi_tcp_server, WINC driver */
        LOG_MODULE_SD,          /**< sd_card_manager */
        LOG_MODULE_USB,         /**< UsbCdc */
        LOG_MODULE_SCPI,        /**< SCPIInterface, SCPILAN, SCPIADC, SCPIDAC, etc. */
        LOG_MODULE_ADC,         /**< ADC.c, AD7609 */
        LOG_MODULE_DAC,         /**< DAC7718 */
        LOG_MODULE_STREAM,      /**< streaming.c */
        LOG_MODULE_ENCODER,     /**< NanoPB_Encoder, csv_encoder, JSON_Encoder */
        LOG_MODULE_GENERAL,     /**< app_freertos, tasks, CircularBuffer, etc. */
        LOG_MODULE_COUNT        /**< Must be last */
    } LogModule_t;
    /** @} */

    /**
     * @brief Runtime log levels array — one entry per LogModule_t.
     *        Initialized to LOG_LEVEL_ERROR. Volatile: written by SCPI task,
     *        read by all tasks. Single-word reads are atomic on PIC32MZ.
     */
    extern volatile uint8_t gLogLevels[LOG_MODULE_COUNT];

    /**
     * @brief Set the runtime log level for a specific module.
     *        Clamps to the module's compile-time ceiling (e.g. USB stays
     *        at ERROR due to issue #191).
     * @param module  Module ID (0 to LOG_MODULE_COUNT-1)
     * @param level   Desired level (LOG_LEVEL_NONE to LOG_LEVEL_DEBUG)
     */
    void Logger_SetLevel(LogModule_t module, uint8_t level);

    /**
     * @brief Get the current runtime log level for a module.
     */
    uint8_t Logger_GetLevel(LogModule_t module);

    /**
     * @brief Set all modules to the same runtime log level.
     *        Each module is still clamped to its compile-time ceiling.
     */
    void Logger_SetAllLevels(uint8_t level);

    /**
     * @brief Get the short name string for a module ID (e.g. "POWER", "WIFI").
     * @return Static string, or "?" if invalid.
     */
    const char* Logger_GetModuleName(LogModule_t module);

    /**
     * @brief Look up a module ID by name (case-insensitive).
     * @param name    Module name string
     * @param len     Length of name string
     * @param module  Output: module ID if found
     * @return true if found, false if unknown name
     */
    bool Logger_FindModule(const char* name, size_t len, LogModule_t* module);

    /**
     * @brief Get the compile-time ceiling for a module.
     */
    uint8_t Logger_GetCeiling(LogModule_t module);

    /**
     * @name One-shot log suppression
     * @brief Bit indices for LOG_x_ONCE macros. Each index represents a
     *        unique log call site that fires at most once until reset.
     *        Primary use: ISR context where a high-frequency error would
     *        flood the 8-entry deferred queue. Also works from task context.
     *        Reset automatically on SYST:LOG? (dump) and SYST:LOG:CLEAR.
     *
     *        The bit is claimed by Logger_OneShotClaim() (#1125), an atomic
     *        test-and-set under a context-appropriate critical section --
     *        NOT a bare `|=` in the macro. A preemption between an unguarded
     *        `|=`'s load and store lets another context (task or, since this
     *        family is ISR-callable, a higher-priority ISR) claim its own
     *        bit; the resumed store then writes back the stale snapshot and
     *        ERASES that bit, re-arming that call site for a second fire and
     *        defeating the "at most once" contract this macro exists to keep
     *        -- see the helper's comment in Logger.c for the full reasoning
     *        and why LOG_x_SESSION's sibling fix (Logger_SessionOneShotClaim,
     *        #1028) is a plain taskENTER_CRITICAL and this one is not.
     * @{
     */
    typedef enum {
        LOG_ONCE_USB_WRITE_MISMATCH = 0,  /**< UsbCdc.c: USB CDC write length mismatch */
        LOG_ONCE_WIFI_DISCONNECT_DISABLE, /**< wifi_manager.c: forced BSS disconnect on !isEnabled (#467) */
        LOG_ONCE_WIFI_DISCONNECT_STA2AP,  /**< wifi_manager.c: forced BSS disconnect on STA->AP switch (#467) */
        LOG_ONCE_WIFI_DISCONNECT_STA2STA, /**< wifi_manager.c: forced BSS disconnect on STA reconfigure (#467) */
        LOG_ONCE_USB_WRITE_STUCK,         /**< UsbCdc.c: write DMA stalled (host not reading) — bail without blocking, drop until drained (#525) */
        LOG_ONCE_USB_FLUSH_STUCK,         /**< UsbCdc.c: flush timeout (host not reading) — defer flush (#525); distinct bit so it isn't masked by the write-stall one-shot */
        LOG_ONCE_AD7609_BSY_STUCK,        /**< AD7609.c: BSY pin stuck low after SPI read — hardware fault; one-shot so a stuck pin can't flood + repeatedly enter vsnprintf (#525 follow-up) */
        LOG_ONCE_USB_TRANSPARENT_DECLINE, /**< UsbCdc.c: transparent-mode read CB declined a buffer — dropped to avoid un-arming the CDC read (#575); one-shot so a persistently-declining CB can't flood */
        LOG_ONCE_BRIDGE_RX_OVERFLOW,      /**< wifi_serial_bridge_interface.c: transparent RX ring full — bytes dropped instead of wrapped (silent wrap corrupted WINC images mid-flash, #WINC-recovery) */
        LOG_ONCE_BIT_SD_BACKOFF,          /**< drv_sdspi.c: detect-poll backoff engaged after 10 card-absent polls (#589 P1) */
        LOG_ONCE_MDNS_ARM_FAIL,           /**< mdns_responder.c: recvfrom re-arm failed — responder deaf until ServiceHealth() re-opens (#58) */
        LOG_ONCE_ADC_THRESHOLD_TRIP,      /**< AdcThreshold.c: an ADC digital-comparator threshold tripped (#670); one-shot so a signal parked past the limit can't flood */
        LOG_ONCE_SD_WBUF_SUBSECTOR,       /**< sd_card_manager.c: SD DMA write buffer below one sector, so the sector-aligned drain can extract nothing (#738); unreachable with the current 512-byte floor, one-shot so a broken floor can't flood the drain loop */
        LOG_ONCE_SD_CMD59_REJECTED,       /**< drv_sdspi.c: card refused CRC checking, so it is not mounted (#1217); media init retries about once a second, one-shot so that can't flood */
        LOG_ONCE_SD_WRITE_RESYNC_FAIL,    /**< drv_sdspi.c: a resync attempt failed and will retry (#1217); a stuck-busy card would otherwise log per attempt */
        LOG_ONCE_FIND_NO_SAMPLES,         /**< SCPIInterface.c: a WIFI:FIND? step streamed no sample and was not scored clean (#1339); one-shot so a dry-heavy sweep can't fill the log ring */
        /* Add new entries above this line */
        LOG_ONCE_ADC_IDLE_REARM_TIMEOUT,  /**< ADC.c: an idle conversion did not complete within its bound and was re-armed anyway (#1443); one-shot because the fallback runs every 50 ms */
        LOG_ONCE_COUNT                     /**< Must be <= 32 */
    } LogOnceBit_t;

    #if (LOG_ONCE_COUNT > 32)
        #error "LogOnceBit_t exceeds 32 entries; gLogOneShot is uint32_t"
    #endif

    /**
     * @brief One-shot bitmask — bit N set means LOG_x_ONCE(N,...) has
     *        already fired and is suppressed until reset.
     */
    extern volatile uint32_t gLogOneShot;

    /**
     * @brief Clear all one-shot suppression bits.
     *        Called automatically from LogMessageDump() and LogMessageClear().
     *        32-bit write is atomic on PIC32MZ.
     */
    void Logger_ResetOneShots(void);

    /**
     * @brief Atomically test-and-set one gLogOneShot bit.
     *
     *        The authoritative half of every LOG_x_ONCE: returns true only
     *        to the ONE caller whose call moved the bit from clear to set, so
     *        exactly that caller emits the line. Returns false if the bit was
     *        already set, or if `bit` is out of range (>= 32).
     *
     *        CALLABLE FROM EITHER TASK OR ISR CONTEXT -- unlike
     *        Logger_SessionOneShotClaim (task-context only), this is the
     *        one-shot family LOG_x_ONCE documents as ISR-safe. Internally it
     *        picks taskENTER_CRITICAL or the _FROM_ISR variant at runtime via
     *        the same uxInterruptNesting test LOG_x_ONCE already uses to
     *        choose LogMessage's varargs form. See Logger.c for the full
     *        reasoning.
     */
    bool Logger_OneShotClaim(uint32_t bit);
    /** @} */

    /**
     * @name Session-scoped one-shot log suppression
     * @brief Bit indices for LOG_x_SESSION macros. Each index represents a
     *        unique log call site that fires at most once per streaming session.
     *        Reset at streaming start via Logger_ResetSessionOneShots().
     *        Used by the streaming engine to prevent flooding the 64-message
     *        log buffer with repeated per-sample errors (pool exhaustion,
     *        buffer overflows, encoder failures, etc.).
     * @{
     */
    typedef enum {
        LOG_SESSION_POOL_EXHAUST = 0,     /**< streaming.c: sample pool exhausted */
        LOG_SESSION_QUEUE_OVERFLOW,        /**< streaming.c: sample queue full */
        LOG_SESSION_USB_DROP,              /**< streaming.c: USB buffer overflow */
        LOG_SESSION_WIFI_DROP,             /**< streaming.c: WiFi buffer overflow */
        LOG_SESSION_SD_DROP,               /**< streaming.c: SD write overflow */
        LOG_SESSION_ENCODER_FAIL,          /**< streaming.c: encoder returned 0 bytes */
        LOG_SESSION_STREAM_STARTED,        /**< streaming.c: "Streaming started" info */
        LOG_SESSION_AD7609_BUSY,           /**< AD7609.c: conversion busy, skipping */
        LOG_SESSION_NANOPB_FAIL,           /**< NanoPB_Encoder.c: streaming encode failure */
        LOG_SESSION_DIO_DROP,              /**< DIO.c: DIO queue full (#296) */
        LOG_SESSION_EOS_OVERRUN,           /**< ADC.c: EOS result register overrun (#295) */
        LOG_SESSION_ENCODER_SAMPLE_LOSS,   /**< streaming.c: samples an encoder consumed and destroyed (#970, was #297) */
        LOG_SESSION_VALUES_AT_ENCODE,      /**< NanoPB_Encoder.c: Values[0] at encoder read */
        LOG_SESSION_PACKETSIZE,            /**< streaming.c: encoder packetSize before WriteBuffer */
        LOG_SESSION_BUFFER_TAIL,           /**< streaming.c: bytes left in WiFi circular buffer at Stop */
        LOG_SESSION_T1_ARDY_MISS,          /**< streaming.c: T1 result not ready at direct read (#541) */
        LOG_SESSION_JSON_SAMPLE_TOO_LARGE, /**< JSON_Encoder.c: sample cannot fit the encoder buffer (#164) */
        LOG_SESSION_XPORT_UNDELIVERABLE,   /**< streaming.c: encoded packet is larger than a transport ring's TOTAL capacity, so no amount of draining can make the all-or-nothing write fit (#1021) */
        LOG_SESSION_CSV_SAMPLE_TOO_LARGE,  /**< csv_encoder.c: row cannot fit the encoder buffer (#978) */
        LOG_SESSION_PB_DIO_DESTROYED,      /**< NanoPB_Encoder.c: standalone DIO encode produced 0 bytes, sample destroyed (#970). Its OWN bit, not LOG_SESSION_NANOPB_FAIL: encode_streaming_msg_delimited latches that one at all three of its own zero-return exits before the caller can reach this site, so sharing it made this message dead on arrival in every session. */
        LOG_SESSION_MIDSTREAM_REFUSED,     /**< SCPIInterface.c: first command the #1353 mid-stream gate refused this session */
        LOG_SESSION_INBAND_ERROR_QUIET,    /**< UsbCdc.c / wifi_tcp_server.c: first SCPI error not written in-band because the transport carries the stream (#1353) */
        LOG_SESSION_SCPI_ERROR_MIDSTREAM,  /**< UsbCdc.c / wifi_tcp_server.c: first SCPI error logged while any stream runs; later ones are not, so a polling client cannot flush SYSTem:LOG? (#1576) */
        /* Add new entries above this line */
        LOG_SESSION_COUNT                  /**< Must be <= 32 */
    } LogSessionBit_t;

    #if (LOG_SESSION_COUNT > 32)
        #error "LogSessionBit_t exceeds 32 entries; gSessionOneShot is uint32_t"
    #endif

    /**
     * @brief Session-scoped one-shot bitmask — bit N set means
     *        LOG_x_SESSION(N,...) has already fired this session.
     */
    extern volatile uint32_t gSessionOneShot;

    /**
     * @brief Clear all session one-shot bits.
     *        Called from Streaming_ClearStats() at streaming start.
     *        32-bit write is atomic on PIC32MZ.
     */
    void Logger_ResetSessionOneShots(void);

    /**
     * @brief Atomically test-and-set one gSessionOneShot bit.
     *
     *        The authoritative half of every LOG_x_SESSION: returns true only
     *        to the ONE caller whose call moved the bit from clear to set, so
     *        exactly that caller emits the line. Returns false if the bit was
     *        already set, or if `bit` is out of range (>= 32).
     *
     *        Why a helper and not a bare `|=`: the mask is shared by tasks at
     *        different priorities -- streaming.c's priority-9
     *        _Streaming_Deferred_Interrupt_Task (and the priority-9
     *        AD7609_DeferredInterruptTask) set bits in it while the priority-6
     *        streaming_Task sets others. `|=` on it is a load, an OR and a
     *        store; a preemption between the load and the store lets the
     *        higher-priority task set its bit, and the resumed store then
     *        writes back the stale snapshot and ERASES that bit, so its
     *        "once per session" line fires again. docs/MCU_REFERENCE.md:
     *        32-bit RMW is not atomic and must be critical-section guarded.
     *
     *        TASK CONTEXT ONLY -- it takes taskENTER_CRITICAL, which must not
     *        be called from an ISR (the PIC32MZ port's vTaskEnterCritical
     *        asserts uxInterruptNesting == 0). Every LOG_x_SESSION caller is a
     *        task; the ISR-capable one-shots are LOG_x_ONCE.
     */
    bool Logger_SessionOneShotClaim(uint32_t bit);
    /** @} */

    /**
     * @brief Get the count of ISR log messages dropped (queue full or
     *        not initialized). Diagnostic hint — not a precise counter
     *        due to non-atomic RMW from ISR.
     */
    uint32_t Logger_GetIsrDropCount(void);

    /**
     * @name Per-module compile-time ceilings
     * @brief These define which LOG_E/LOG_I/LOG_D calls are compiled into the
     *        binary. Set to LOG_LEVEL_DEBUG to allow full runtime control.
     *        Set to LOG_LEVEL_NONE to strip all logging for a module.
     *        The runtime level (gLogLevels[]) is clamped to this ceiling.
     * @{
     */
    #ifndef LOG_LEVEL_POWER
        #define LOG_LEVEL_POWER     LOG_LEVEL_DEBUG
    #endif
    #ifndef LOG_LEVEL_WIFI
        #define LOG_LEVEL_WIFI      LOG_LEVEL_DEBUG
    #endif
    #ifndef LOG_LEVEL_BQ24297
        #define LOG_LEVEL_BQ24297   LOG_LEVEL_DEBUG
    #endif
    #ifndef LOG_LEVEL_SD
        #define LOG_LEVEL_SD        LOG_LEVEL_DEBUG
    #endif
    #ifndef LOG_LEVEL_USB
        #define LOG_LEVEL_USB       LOG_LEVEL_DEBUG
    #endif
    /* LOG_E/LOG_I/LOG_D are ISR-aware: they detect ISR context via
     * FreeRTOS uxInterruptNesting and route through a deferred queue
     * (no mutex, no vsnprintf in ISR). Format args are ignored in ISR
     * context — use static strings. See issue #191. */
    #ifndef LOG_LEVEL_SCPI
        #define LOG_LEVEL_SCPI      LOG_LEVEL_DEBUG
    #endif
    #ifndef LOG_LEVEL_ADC
        #define LOG_LEVEL_ADC       LOG_LEVEL_DEBUG
    #endif
    #ifndef LOG_LEVEL_DAC
        #define LOG_LEVEL_DAC       LOG_LEVEL_DEBUG
    #endif
    /** @} */

/** @brief Maximum number of log entries in circular buffer */
#define LOG_MAX_ENTRY_COUNT 64

/** @brief Maximum size of a single log message in bytes (including \r\n\0) */
#define LOG_MESSAGE_SIZE 128

/* The ring's bookkeeping lives in LogRing.h as pure functions, so the host
 * suite can test the real code (#1248). Its sizes are defined from the two
 * constants above, which stay HERE because tools/lint/log_budget.py and
 * tests/host/Makefile read them out of this file. */
#define LOG_RING_CAPACITY LOG_MAX_ENTRY_COUNT
#define LOG_RING_MSG_SIZE LOG_MESSAGE_SIZE
#include "LogRing.h"

/**
 * @brief Single log entry in the circular buffer (also the ISR queue item)
 */
typedef LogRingEntry LogEntry;

/**
 * @brief Circular log buffer with thread-safe access
 *
 * Implements a fixed-size circular buffer that drops the oldest entry
 * when full. Protected by a FreeRTOS mutex for thread safety: every LogRing_*
 * and LogOwnerSet_* call on these fields is made with `mutex` held.
 */
typedef struct {
    LogRing ring;                  /**< Entries, indices and tailSeq */
    LogOwnerSet dumping;           /**< Tasks whose own records are not buffered (#1248) */
    SemaphoreHandle_t mutex;       /**< Mutex for thread safety */
} LogBuffer;

/**
 * @brief Logs a formatted message to the circular buffer.
 *        Messages are automatically terminated with \r\n.
 *        Thread-safe; can be called from any task context.
 *        ISR-safe; detects ISR and outputs to ICSP only (if enabled).
 *
 * @param format Printf-style format string
 * @param ...    Variable arguments matching format specifiers
 * @return int   Number of characters written, or 0 on failure
 */
int LogMessage(const char* format, ...) __attribute__((format(printf, 1, 2)));

/**
 * @brief Returns the current number of messages in the log buffer.
 *
 * @return size_t Number of stored log messages (0 to LOG_MAX_ENTRY_COUNT)
 */
size_t LogMessageCount(void);

/**
 * @brief Dumps all log messages to SCPI interface and clears the buffer.
 *        Messages are written oldest-first, with flush after each message.
 *
 * A record is removed from the buffer only after the transport accepted ALL
 * of it (#1248). On a short write the dump stops, the record stays in the
 * buffer for the next dump, and this returns false so the caller can report
 * the truncation; one-shot log sites are re-armed only by a complete dump.
 *
 * Records the CALLING task logs while a dump is between LogMessageDumpBegin()
 * and LogMessageDumpEnd() are not buffered: on a full buffer they would
 * overwrite the unsent record a truncated dump is keeping.
 *
 * @param context SCPI context for output (must not be NULL)
 * @return true if every record was written in full (or there was nothing to
 *         write); false if a short write truncated the dump
 */
bool LogMessageDump(scpi_t * context);

/**
 * @brief Stop buffering records logged by the calling task (#1248).
 *        Pair with LogMessageDumpEnd(); bracket the dump AND any error the
 *        caller reports about it, since reporting an SCPI error logs too.
 * @return false if the logger is not initialised or both slots are taken; the
 *         dump still works, it just is not protected from the caller's own
 *         records
 */
bool LogMessageDumpBegin(void);

/** @brief Resume buffering the calling task's records. */
void LogMessageDumpEnd(void);

/**
 * @brief Initializes the log buffer and mutex (idempotent).
 *        Called automatically on first log; safe to call multiple times.
 *        Subsequent calls have no effect (preserves buffered logs).
 */
void LogMessageInit(void);

/**
 * @brief Clears all log messages from the buffer (thread-safe).
 *        Does not affect the mutex or initialization state.
 */
void LogMessageClear(void);

/**
 * @brief Initialize the ISR log queue and deferred drain task.
 *        Called from LogMessageInit(). Safe to call multiple times.
 */
void LogIsrInit(void);

/** @brief Depth of the ISR log queue (number of messages) */
#define LOG_ISR_QUEUE_DEPTH 8

// ── Per-file compile-time ceiling ────────────────────────────────
// Each .c file defines LOG_LVL to its module's compile-time ceiling
// BEFORE including Logger.h (e.g. #define LOG_LVL LOG_LEVEL_WIFI).
// If not defined, defaults to LOG_LEVEL_ERROR (safe for Harmony files).
#ifndef LOG_LVL
    #define LOG_LVL LOG_LEVEL_ERROR
#endif

// Each .c file defines LOG_MODULE to its LogModule_t enum value
// BEFORE including Logger.h (e.g. #define LOG_MODULE LOG_MODULE_WIFI).
// If not defined, defaults to LOG_MODULE_GENERAL.
#ifndef LOG_MODULE
    #define LOG_MODULE LOG_MODULE_GENERAL
#endif

// Helper to safely discard arguments when logging disabled
#define LOG_NOOP(...) do { } while(0)

// LOG_E: compiled in if compile-time ceiling >= ERROR, checks runtime level
#if (LOG_LVL >= LOG_LEVEL_ERROR)
    #define LOG_E(fmt,...) do { if (gLogLevels[LOG_MODULE] >= LOG_LEVEL_ERROR) LogMessage(fmt, ##__VA_ARGS__); } while(0)
#else
    #define LOG_E(...) LOG_NOOP(__VA_ARGS__)
#endif

// LOG_I: compiled in if compile-time ceiling >= INFO, checks runtime level
#if (LOG_LVL >= LOG_LEVEL_INFO)
    #define LOG_I(fmt,...) do { if (gLogLevels[LOG_MODULE] >= LOG_LEVEL_INFO) LogMessage(fmt, ##__VA_ARGS__); } while(0)
#else
    #define LOG_I(...) LOG_NOOP(__VA_ARGS__)
#endif

// LOG_D: compiled in if compile-time ceiling >= DEBUG, checks runtime level
#if (LOG_LVL >= LOG_LEVEL_DEBUG)
    #define LOG_D(fmt,...) do { if (gLogLevels[LOG_MODULE] >= LOG_LEVEL_DEBUG) LogMessage(fmt, ##__VA_ARGS__); } while(0)
#else
    #define LOG_D(...) LOG_NOOP(__VA_ARGS__)
#endif

// NOTE: LOG_E/LOG_I/LOG_D are ISR-aware — they automatically detect ISR
// context via uxInterruptNesting and route through the deferred queue.
// No separate ISR macros needed. Format args are ignored in ISR context
// (raw format string is logged). Use static strings in ISR handlers.

// ── One-shot variants ───────────────────────────────────────────────
// LOG_x_ONCE(bit, fmt, ...): like LOG_x but fires only once per bit
// until reset (SYST:LOG? or SYST:LOG:CLEAR). Intended for ISR context
// to prevent queue flooding, but works anywhere.
// ISR guard: skips vararg evaluation in ISR context (use static strings).
// Bounds check: bit must be < 32 (uint32_t bitmask).
//
// The bit is claimed by Logger_OneShotClaim() (#1125), NOT by a `|=` in the
// macro. Two tests, deliberately, mirroring LOG_x_SESSION's pattern (#1028):
//  - The plain `!(gLogOneShot & ...)` read is only a FAST EXIT. It is one
//    aligned 32-bit load (atomic on PIC32MZ) and keeps an already-fired call
//    site at exactly the cost it had before: no critical section once the
//    line has fired. It can be stale only in the "clear" direction, which
//    costs one trip into the claim; it never decides who logs.
//  - Logger_OneShotClaim() is the authoritative test-and-set, entered ONLY
//    when the fast exit still looks clear, and LogMessage runs after it has
//    left its critical section -- LogMessage's task-context path takes the
//    log mutex and runs vsnprintf, neither of which may run with interrupts
//    masked; its ISR-context path enqueues onto gIsrLogQueue, which does not
//    need the one-shot's own critical section held either.

#if (LOG_LVL >= LOG_LEVEL_ERROR)
    #define LOG_E_ONCE(bit, fmt,...) do { \
        if ((unsigned)(bit) < 32u && \
            gLogLevels[LOG_MODULE] >= LOG_LEVEL_ERROR && \
            !(gLogOneShot & (1u << (bit))) && \
            Logger_OneShotClaim((uint32_t)(bit))) { \
            if (uxInterruptNesting != 0u) { \
                LogMessage(fmt); \
            } else { \
                LogMessage(fmt, ##__VA_ARGS__); \
            } \
        } \
    } while(0)
#else
    #define LOG_E_ONCE(bit, ...) LOG_NOOP(__VA_ARGS__)
#endif

#if (LOG_LVL >= LOG_LEVEL_INFO)
    #define LOG_I_ONCE(bit, fmt,...) do { \
        if ((unsigned)(bit) < 32u && \
            gLogLevels[LOG_MODULE] >= LOG_LEVEL_INFO && \
            !(gLogOneShot & (1u << (bit))) && \
            Logger_OneShotClaim((uint32_t)(bit))) { \
            if (uxInterruptNesting != 0u) { \
                LogMessage(fmt); \
            } else { \
                LogMessage(fmt, ##__VA_ARGS__); \
            } \
        } \
    } while(0)
#else
    #define LOG_I_ONCE(bit, ...) LOG_NOOP(__VA_ARGS__)
#endif

#if (LOG_LVL >= LOG_LEVEL_DEBUG)
    #define LOG_D_ONCE(bit, fmt,...) do { \
        if ((unsigned)(bit) < 32u && \
            gLogLevels[LOG_MODULE] >= LOG_LEVEL_DEBUG && \
            !(gLogOneShot & (1u << (bit))) && \
            Logger_OneShotClaim((uint32_t)(bit))) { \
            if (uxInterruptNesting != 0u) { \
                LogMessage(fmt); \
            } else { \
                LogMessage(fmt, ##__VA_ARGS__); \
            } \
        } \
    } while(0)
#else
    #define LOG_D_ONCE(bit, ...) LOG_NOOP(__VA_ARGS__)
#endif

// ── Session-scoped one-shot variants ────────────────────────────────
// LOG_x_SESSION(bit, fmt, ...): like LOG_x but fires only once per
// streaming session. Reset via Logger_ResetSessionOneShots() at stream
// start. Uses gSessionOneShot bitmask (separate from gLogOneShot).
// Task-context only: the claim below takes taskENTER_CRITICAL.
//
// The bit is set by Logger_SessionOneShotClaim(), a critical-section
// test-and-set, NOT by a `|=` in the macro. The mask is shared across
// priorities (pri-9 deferred-interrupt tasks and the pri-6 encoder both set
// bits in it), and an unguarded `|=` preempted between its load and its store
// writes back a stale mask that erases the other task's bit, re-arming that
// line for a second "once per session" fire. See the helper's comment.
//
// Two tests, deliberately:
//  - The plain `!(gSessionOneShot & ...)` read is only a FAST EXIT. It is one
//    aligned 32-bit load (atomic on PIC32MZ) and keeps a persistent per-tick
//    error -- pool exhaustion in the pri-9 deferred task, at up to the stream
//    rate -- at exactly the cost it had before: no IPL raise once the line has
//    fired. It can be stale only in the "clear" direction, which costs one trip
//    into the claim; it never decides who logs.
//  - Logger_SessionOneShotClaim() is the authoritative test-and-set, and
//    LogMessage runs AFTER it has left its critical section: LogMessage takes
//    the log mutex and runs vsnprintf, neither of which may run with
//    interrupts masked.

#if (LOG_LVL >= LOG_LEVEL_ERROR)
    #define LOG_E_SESSION(bit, fmt,...) do { \
        if ((unsigned)(bit) < 32u && \
            gLogLevels[LOG_MODULE] >= LOG_LEVEL_ERROR && \
            !(gSessionOneShot & (1u << (bit))) && \
            Logger_SessionOneShotClaim((uint32_t)(bit))) { \
            LogMessage(fmt, ##__VA_ARGS__); \
        } \
    } while(0)
#else
    #define LOG_E_SESSION(bit, ...) LOG_NOOP(__VA_ARGS__)
#endif

#if (LOG_LVL >= LOG_LEVEL_INFO)
    #define LOG_I_SESSION(bit, fmt,...) do { \
        if ((unsigned)(bit) < 32u && \
            gLogLevels[LOG_MODULE] >= LOG_LEVEL_INFO && \
            !(gSessionOneShot & (1u << (bit))) && \
            Logger_SessionOneShotClaim((uint32_t)(bit))) { \
            LogMessage(fmt, ##__VA_ARGS__); \
        } \
    } while(0)
#else
    #define LOG_I_SESSION(bit, ...) LOG_NOOP(__VA_ARGS__)
#endif

#if (LOG_LVL >= LOG_LEVEL_DEBUG)
    #define LOG_D_SESSION(bit, fmt,...) do { \
        if ((unsigned)(bit) < 32u && \
            gLogLevels[LOG_MODULE] >= LOG_LEVEL_DEBUG && \
            !(gSessionOneShot & (1u << (bit))) && \
            Logger_SessionOneShotClaim((uint32_t)(bit))) { \
            LogMessage(fmt, ##__VA_ARGS__); \
        } \
    } while(0)
#else
    #define LOG_D_SESSION(bit, ...) LOG_NOOP(__VA_ARGS__)
#endif


#ifdef	__cplusplus
}
#endif

#endif	/* LOGGER_H */

