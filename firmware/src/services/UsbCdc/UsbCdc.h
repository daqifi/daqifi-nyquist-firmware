/* 
 * File:   UsbCdc.h
 * Author: Daniel
 *
 * Created on August 4, 2016, 3:24 PM
 */

#ifndef USBCDC_H
#define	USBCDC_H

#ifdef	__cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "configuration.h"
#include "definitions.h"
#include "libraries/microrl/src/microrl.h"
#include "libraries/scpi/libscpi/inc/scpi/scpi.h"
#include "Util/CircularBuffer.h"

#define USBCDC_WBUFFER_SIZE 4096
#define USBCDC_DMA_WBUFFER_MAX 16384   // Max DMA staging when USB streaming active
#define USBCDC_DMA_WBUFFER_MIN 512     // Min DMA staging (enough for SCPI responses)
#define USBCDC_RBUFFER_SIZE 512
#define USBCDC_CIRCULAR_BUFF_SIZE USBCDC_WBUFFER_SIZE*4

// Command history for debugging
#define SCPI_CMD_HISTORY_SIZE 10
#define SCPI_CMD_MAX_LENGTH 128

/**
     * State machine states
     */
    typedef enum e_UsbCdcState {
        /** Application's state machine's initial state. */
        USB_CDC_STATE_INIT = 0,

        /** Wait for a character receive */
        USB_CDC_STATE_PROCESS,

        /** Triggers the close process */
        USB_CDC_STATE_BEGIN_CLOSE,

        /** Waits for an event, not processing data */
        USB_CDC_STATE_WAIT,

        /** Called when the device is closed*/
        USB_CDC_STATE_CLOSED

    } UsbCdcState_t;

    /**
     * Contains the parameters for the CDC endpoint
     */

    typedef struct s_UsbCdcData {
        /** Device layer handle returned by device layer open function */
        USB_DEVICE_HANDLE deviceHandle;

        /** Application's current state*/
        UsbCdcState_t state;

        /** Set Line Coding Data */
        USB_CDC_LINE_CODING hostSetLineCodingData;

        /** Get Line Coding Data */
        USB_CDC_LINE_CODING deviceLineCodingData;

        /** Control Line State */
        USB_CDC_CONTROL_LINE_STATE controlLineStateData;

        /** Read transfer handle */
        USB_DEVICE_CDC_TRANSFER_HANDLE readTransferHandle;

        /** Write transfer handle */
        USB_DEVICE_CDC_TRANSFER_HANDLE writeTransferHandle;

        /** #127: write-submission claim. writeTransferHandle alone can't gate
         * concurrent writers - it is INVALID during the window between the
         * critical-section check and USB_DEVICE_CDC_Write() assigning it, so
         * two tasks could both pass the check and race on dmaWriteBuffer.
         * Claimed (set true) inside the checking critical section; cleared on
         * WRITE_COMPLETE (FinalizeWrite) or submission failure. */
        volatile bool writeInProgress;

        /** #525: latched true when a write/flush wait times out (host stopped
         * draining the CDC IN endpoint). While set, WaitForWrite/FlushWriteBuffer
         * bail immediately instead of each burning the full stall timeout, so a
         * sustained host stall doesn't delay the OUT endpoint (SCPI) by up to 1s
         * per attempt. Cleared in UsbCdc_FinalizeWrite (WRITE_COMPLETE ISR) when
         * the in-flight transfer finishes — i.e. the host has resumed reading.
         * Written by the USB task (set) and the WRITE_COMPLETE ISR (clear);
         * volatile + single-writer-per-context plain bool store (no RMW). */
        volatile bool writeStalled;

        /** fw#1361: CONFIGURED arrived (a fresh enumeration, possibly while the
         * old session's state was still set). The USB task discards the stale
         * read and the undelivered write backlog before the new session. */
        volatile bool sessionReset;

        /** fw#1361: which enumeration a received command belongs to.
         * sessionEpoch is incremented by CONFIGURED; readEpoch is stamped by
         * READ_COMPLETE when it posts a length. Both are written only by those
         * USB events, so the stamp records whether the data arrived before or
         * after the latest CONFIGURED. The USB task's session reset discards a
         * buffered command only when its stamp is older. */
        volatile uint32_t sessionEpoch;
        volatile uint32_t readEpoch;

        /** fw#1361 item 4: DTR went 0 -> 1 (a host opened the port). Set by
         * the CDC event handler, consumed by the USB task: a USB SD transfer
         * still running for the previous opener is aborted and the previous
         * session's in-flight write and queued bytes are dropped, so the new
         * opener does not receive the old file's tail. */
        volatile bool dtrOpenEdge;

        /** fw#1490: DTR went 1 -> 0 (the opener left). Set by the CDC event
         * handler, which then wakes the USB task. While it (or dtrOpenEdge)
         * is set, every USB-task write wait cancels the in-flight write and
         * drops the queue at once (UsbCdc_WaitSeesDtrEdge), and the pumped
         * SD wait abandons a USB SD reply (UsbCdc_ReopenAbandonInCommand);
         * UsbCdc_ServiceReopenEdge clears it between commands after the same
         * full recovery. The drop is counted once, at the next open. */
        volatile bool dtrFell;

        /** Break data */
        uint16_t breakData;

        /** The Microrl console */
        microrl_t console;

        /** The associated SCPI context */
        scpi_t scpiContext;

        /** The current length of the read buffer */
        size_t readBufferLength;

        /** The current length of the write buffer */
        size_t writeBufferLength;

        /** Client read buffer */
        uint8_t readBuffer[USBCDC_RBUFFER_SIZE] __attribute__((coherent, aligned(16)));
        ;

        /** Client DMA write buffer (allocated from CoherentPool, auto-sized) */
        uint8_t* dmaWriteBuffer;
        uint32_t dmaWriteBufferSize;

        CircularBuf_t wCirbuf;
        SemaphoreHandle_t wMutex;

        /** The flag is if the CDC is in transparent mode
         ie the received data wont go to microrl interface
         so no scip commands would work*/
        bool isCdcHostConnected;
        bool isTransparentModeActive;
        
        /** USB VBUS detection from microcontroller (independent of BQ24297) */
        bool isVbusDetected;

        /** USB host completed enumeration (SET_CONFIGURATION) */
        bool isConfigured;

        /** Command history for debugging */
        char cmdHistory[SCPI_CMD_HISTORY_SIZE][SCPI_CMD_MAX_LENGTH];
        uint8_t cmdHistoryHead;  // Next write position
        uint8_t cmdHistoryCount; // Number of commands stored
        
        /** Escape sequence parsing state for input filtering */
        enum {
            ESC_STATE_NONE = 0, // Normal input
            ESC_STATE_ESC,      // Received ESC
            ESC_STATE_BRACKET   // Received ESC[
        } escapeState;
    } UsbCdcData_t;
    UsbCdcData_t* UsbCdc_GetSettings();
    /**
     * Initialization of the USB Process
     *
     * #185: call only from app_USBDeviceTask, the task that then runs
     * UsbCdc_ProcessState. It records the calling task as the target of the
     * write-complete task notification, which claims that task's (only)
     * notification slot: nothing else may notify or wait on that task.
     */
    void UsbCdc_Initialize();

    /**
     * State machine entry point for the USB Process
     */
    void UsbCdc_ProcessState();

    /* #780: run ONLY the write half of the CDC state machine.
     *
     * app_USBDeviceTask both hosts the SCPI handler chain and drains the USB
     * circular buffer. A SCPI callback that blocks (an SD reply waiting on the
     * SD task) therefore stops the drain the SD task is waiting for — the
     * producer waits on a consumer that is waiting on the producer, broken only
     * by a 10 s timeout. Calling this from such a wait keeps output flowing.
     *
     * Deliberately NOT UsbCdc_ProcessState(): that also runs FinalizeRead,
     * which dispatches SCPI, so calling it from inside a SCPI callback would
     * re-enter the parser. This touches no read state. */
    void UsbCdc_PumpWrite(void);

    /* #1385: for a pumped wait INSIDE a USB command (SD:LISt?). If a DTR
     * 0 -> 1 edge (a new opener, fw#1361) is latched, abandon the previous
     * opener's output now -- mark the SD reply abandoned, then drop the
     * in-flight write and the queue, exactly as the reopen recovery does --
     * and return true; otherwise do nothing and return false. The latch is
     * NOT cleared: the recovery still runs between commands, where fw#1361
     * put it, and still aborts whatever the rest of the command line arms.
     * USB task only (the caller is a USB command's handler). SD-module callers
     * only: the USB write paths use UsbCdc.c's UsbCdc_ReopenDropInCommand,
     * which does not call into sd_card_manager (#1353, r8). */
    bool UsbCdc_ReopenAbandonInCommand(void);

    /**
     * Indicates whether USB is up and active
     */
    bool UsbCdc_IsActive();
    size_t UsbCdc_WriteBuffFreeSize(UsbCdcData_t* client);
    /**
     * Writes to the default (only) client
     * @param client The usb client to write to
     * @param data The data to write
     * @param len The length of data
     * @return The number of bytes written
     */
    size_t UsbCdc_WriteToBuffer(UsbCdcData_t* client, const char* data, size_t len);

    /* #1641: UsbCdc_WriteToBuffer to the default client, for the STREAM only:
     * the one USB write measured into UsbRingMinFreeBytes, so replies after
     * STOP cannot move a finished session's low-water mark. */
    size_t UsbCdc_WriteStreamToBuffer(const char* data, size_t len);

    /** fw#1361: UsbCdc_WriteToBuffer for the default client, except that
     *  nothing is queued (returns 0) if refuse() is true when checked under the
     *  write mutex. The reopen recovery marks an SD reply abandoned before it
     *  resets the queue under that mutex, so a reply chunk can never be queued
     *  after the reset. Same all-or-nothing, non-blocking contract. */
    size_t UsbCdc_WriteToBufferUnless(const char* data, size_t len, bool (*refuse)(void));

    /* #1641: the USB write ring's low-water mark since the last reset (the
     * least free space a stream write saw, including an add refused for space),
     * or -1 if no write has reached the ring since. Reset by STR:STATS:CLEar
     * and at each session arm (START, THR, WIFI:FINd); the reset never blocks,
     * so it is safe mid-stream. */
    int32_t UsbCdc_GetRingMinFreeBytes(void);
    void UsbCdc_ResetRingMetrics(void);

    /**
     * Writes to the default (only) client
     * @param data The data to write
     * @param len The length of data
     * @return The number of bytes written
     */
    size_t UsbCdc_WriteDefault(const char* data, size_t len);

    void UsbCdc_SleepStateUpdateCB(bool);
    /**
     * Sets or clears the CDC transparent Mode
     * @param vale  if True, transparent mode is set
     *              if False transparent mode is cleared 
     */
    void UsbCdc_SetTransparentMode(bool value);
    
    /**
     * Returns whether USB VBUS is detected by the microcontroller
     * This is independent of BQ24297 detection and works even in OTG mode
     * @return true if VBUS is detected, false otherwise
     */
    bool UsbCdc_IsVbusDetected(void);

    /**
     * Returns whether USB host has completed enumeration (SET_CONFIGURATION)
     * @return true if USB host configured the device, false otherwise
     */
    bool UsbCdc_IsConfigured(void);

/** #511: cumulative bytes the USB peripheral confirmed transferred
 *  (WRITE_COMPLETE events) since boot - the wire-side twin of
 *  SdBytesWritten. */
uint64_t UsbCdc_GetWireBytesSent(void);

/** #1234: the #525 write-stall latch, its in-flight transfer and the latch's
 *  age in ms (0 when clear), read in one critical section. */
void UsbCdc_GetWriteStallState(bool* stalled, bool* inFlight, uint32_t* ageMs);

/** fw#1361: bytes of a previous opener's reply discarded when a new host
 *  opened the port (the in-flight write counted whole, plus queued bytes),
 *  cumulative since boot. */
uint64_t UsbCdc_GetWriteDropBytes(void);

/** fw#1361: host CLEAR_FEATURE(ENDPOINT_HALT) requests on an IN endpoint,
 *  cumulative since boot. */
uint32_t UsbCdc_GetHostHaltClears(void);

/** fw#1455: host CLEAR_FEATURE(ENDPOINT_HALT) requests on an OUT endpoint,
 *  cumulative since boot. */
uint32_t UsbCdc_GetHostRxHaltClears(void);

/** fw#1361 item 4: port opens (DTR edges) that aborted a previous opener's
 *  USB SD reply or dropped its write or queued bytes, cumulative since boot. */
uint32_t UsbCdc_GetReopenAborts(void);

/** #1449: USB device-layer events received since boot, plus the CDC session
 *  state, for SYST:STR:STATS?. cdcState is a UsbCdcState_t value (0 INIT,
 *  1 PROCESS, 2 BEGIN_CLOSE, 3 WAIT, 4 CLOSED); configured is the last
 *  CONFIGURED/teardown outcome the application saw. */
typedef struct {
    uint32_t suspendEvents;
    uint32_t resumeEvents;
    uint32_t resetEvents;
    uint32_t configuredEvents;
    uint32_t deconfiguredEvents;
    uint32_t cdcState;
    bool configured;
} UsbCdcBusEventSnapshot_t;

/** #1449: read the bus-event counters and CDC state as one consistent set.
 *  Task context only. */
void UsbCdc_GetBusEventSnapshot(UsbCdcBusEventSnapshot_t* out);

/** #1449: the USB receive path, for SYST:STR:STATS?. The counters are
 *  cumulative since boot. readArmed is the CDC layer's view (it waits for a
 *  read to complete); irpQueued is the driver's. In the DMA masks, bit n is
 *  USB-DMA channel n + 1. */
typedef struct {
    uint32_t taskPasses;
    uint32_t readPendingBytes;
    uint32_t readSubmitFails;
    int32_t readLastResult;      /* a USB_DEVICE_CDC_RESULT; 0 = OK */
    uint32_t readsCompleted;
    uint32_t rxDmaErrors;
    uint32_t txDmaErrors;
    uint32_t rxDmaRemaining;
    bool readArmed;
    bool irpQueued;
    bool packetReady;
    uint8_t rxDmaInUseMask;
    uint8_t rxDmaEnabledMask;
} UsbCdcRxSnapshot_t;

/** #1449: read the receive-path state as one consistent set. Task context
 *  only. */
void UsbCdc_GetRxSnapshot(UsbCdcRxSnapshot_t* out);

    /**
     * Runtime USB settings structure
     * Used for monitoring USB enumeration state
     */
    typedef struct {
        USB_DEVICE_STATE state;
        bool isVbusDetected;
        bool isCdcHostConnected;
    } tRunTimeUsbSettings;
    
    /**
     * Get pointer to runtime USB settings
     * @return Pointer to runtime USB settings structure
     */
    tRunTimeUsbSettings* UsbCdc_GetRuntimeSettings(void);

    /**
     * Resize the USB CDC circular write buffer.
     * Must only be called when streaming is stopped (no data in flight).
     * @param newSize New buffer size in bytes (minimum USBCDC_WBUFFER_SIZE)
     * @return true if resized, false if failed or same size
     */
    bool UsbCdc_ResizeWriteBuffer(uint32_t newSize);

    /**
     * Swap the USB CDC circular write buffer to pool-managed memory.
     * Resets the buffer (discards pending data). Called by StreamingBufferPool
     * after partitioning.
     * @param buf Pointer to buffer memory (must remain valid)
     * @param size Buffer size in bytes
     */
    void UsbCdc_SetWriteBuffer(uint8_t* buf, uint32_t size);

    /**
     * #1279: bytes queued in the write circular buffer -- what
     * UsbCdc_SetWriteBuffer would discard. Read under wMutex. 0 unless the
     * CDC is in PROCESS state (no host to deliver to otherwise).
     */
    uint32_t UsbCdc_PendingWriteBytes(void);

    /** #1279: true when called on app_USBDeviceTask (the USB SCPI task). */
    bool UsbCdc_CallerIsUsbTask(void);

    /**
     * #1279 r4: USB side of the coherent-DMA swap. ONLY for
     * SCPI_SwapCoherentDmaBuffers, with the scheduler suspended: never blocks.
     * Acquire proves the USB DMA staging region idle (no transfer, no task
     * mid-BeginWrite, and -- when keepDeliverable -- no deliverable queued
     * output) and returns true with wMutex HELD; the caller then calls exactly
     * one of Commit (installs the new region, discards an undeliverable ring if
     * Acquire reported discardBytes) or Release (changes nothing).
     */
    bool UsbCdc_DmaSwapAcquire(bool keepDeliverable, uint32_t *discardBytes);
    void UsbCdc_DmaSwapCommitAndRelease(uint8_t* buf, uint32_t size);
    void UsbCdc_DmaSwapRelease(void);

    /**
     * Flush any pending data in the USB CDC write circular buffer.
     * Drains circular buffer to DMA, waits for DMA transfer to complete.
     * Called after streaming stop to ensure the host receives all data.
     * @return true if flushed successfully, false on error
     */
    bool UsbCdc_FlushWriteBuffer(void);

#ifdef	__cplusplus
}
#endif

#endif	/* USBCDC_H */

