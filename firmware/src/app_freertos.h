/*******************************************************************************
  MPLAB Harmony Application Header File

  Company:
    Microchip Technology Inc.

  File Name:
    app_freertos.h

  Summary:
    This header file provides prototypes and definitions for the application.

  Description:
    This header file provides function prototypes and data type definitions for
    the application.  Some of these are required by the system (such as the
    "APP_FREERTOS_Initialize" and "APP_FREERTOS_Tasks" prototypes) and some of them are only used
    internally by the application (such as the "APP_FREERTOS_STATES" definition).  Both
    are defined here for convenience.
*******************************************************************************/

//DOM-IGNORE-BEGIN
/*******************************************************************************
Copyright (c) 2013-2014 released Microchip Technology Inc.  All rights reserved.

Microchip licenses to you the right to use, modify, copy and distribute
Software only when embedded on a Microchip microcontroller or digital signal
controller that is integrated into your product or third party product
(pursuant to the sublicense terms in the accompanying license agreement).

You should refer to the license agreement accompanying this Software for
additional information regarding your rights and obligations.

SOFTWARE AND DOCUMENTATION ARE PROVIDED "AS IS" WITHOUT WARRANTY OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING WITHOUT LIMITATION, ANY WARRANTY OF
MERCHANTABILITY, TITLE, NON-INFRINGEMENT AND FITNESS FOR A PARTICULAR PURPOSE.
IN NO EVENT SHALL MICROCHIP OR ITS LICENSORS BE LIABLE OR OBLIGATED UNDER
CONTRACT, NEGLIGENCE, STRICT LIABILITY, CONTRIBUTION, BREACH OF WARRANTY, OR
OTHER LEGAL EQUITABLE THEORY ANY DIRECT OR INDIRECT DAMAGES OR EXPENSES
INCLUDING BUT NOT LIMITED TO ANY INCIDENTAL, SPECIAL, INDIRECT, PUNITIVE OR
CONSEQUENTIAL DAMAGES, LOST PROFITS OR LOST DATA, COST OF PROCUREMENT OF
SUBSTITUTE GOODS, TECHNOLOGY, SERVICES, OR ANY CLAIMS BY THIRD PARTIES
(INCLUDING BUT NOT LIMITED TO ANY DEFENSE THEREOF), OR OTHER SIMILAR COSTS.
 *******************************************************************************/
//DOM-IGNORE-END

#ifndef _APP_FREERTOS_H
#define _APP_FREERTOS_H

// *****************************************************************************
// *****************************************************************************
// Section: Included Files
// *****************************************************************************
// *****************************************************************************

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include "configuration.h"
#include "definitions.h"

// *****************************************************************************
// *****************************************************************************
// Section: Type Definitions
// *****************************************************************************
// *****************************************************************************
// *****************************************************************************
// *****************************************************************************
// Section: Free RTOS Task Priorities
// *****************************************************************************
// *****************************************************************************

#define  USBDEVICETASK_PRIO                             4u

// *****************************************************************************
// *****************************************************************************
// Section: Free RTOS Task Stack Sizes
// *****************************************************************************
// *****************************************************************************
#define  USBDEVICETASK_SIZE                             3072u  // Original size - malloc fails with 4096u

// *****************************************************************************
// *****************************************************************************
// Section: Configuration specific application constants
// *****************************************************************************
// *****************************************************************************

#define APP_READ_BUFFER_SIZE 512

#ifdef __PIC32MZ__
    #define APP_MAKE_BUFFER_DMA_READY  __attribute__((coherent)) __attribute__((aligned(16)))
#else
    #define APP_MAKE_BUFFER_DMA_READY  __attribute__((aligned(16)))
#endif

#define APP_USB_LED_1 BSP_LED_1
#define APP_USB_LED_2 BSP_LED_2
#define APP_USB_LED_3 BSP_LED_3

// *****************************************************************************
/* Application States

  Summary:
    Application states 

  Description:
    This defines the valid application states.  These states
    determine the behavior of the application at various times.
*/
#define USBDEVICETASK_OPENUSB_STATE                1
#define USBDEVICETASK_ATTACHUSB_STATE              2
#define USBDEVICETASK_PROCESSUSBEVENTS_STATE       3

#define USBDEVICETASK_USBPOWERED_EVENT             1
#define USBDEVICETASK_USBCONFIGURED_EVENT          2
#define USBDEVICETASK_READDONECOM1_EVENT           3
#define USBDEVICETASK_WRITEDONECOM1_EVENT          4
#define USBDEVICETASK_SOF_EVENT                    5

/******************************************************
 * Application COM Port Object
 ******************************************************/

typedef struct
{
    /* CDC instance number */
    USB_DEVICE_CDC_INDEX cdcInstance;

    /* Set Line Coding Data */
    USB_CDC_LINE_CODING setLineCodingData;

    /* Get Line Coding Data */
    USB_CDC_LINE_CODING getLineCodingData;

    /* Control Line State */
    USB_CDC_CONTROL_LINE_STATE controlLineStateData;

    /* Break data */
    uint16_t breakData;

}APP_COM_PORT_OBJECT;

// *****************************************************************************
/* Application Data

  Summary:
    Holds application data

  Description:
    This structure holds the application's data.

  Remarks:
    Application strings and buffers are be defined outside this structure.
 */

typedef struct
{
    /* Device layer handle returned by device layer open function */
    USB_DEVICE_HANDLE deviceHandle;

    /* This demo supports 1 COM port */
    APP_COM_PORT_OBJECT appCOMPortObjects[1];
    
    int numBytesRead; 

    /* True if the switch press needs to be ignored*/
    bool ignoreSwitchPress;

    /* Switch debounce timer */
    unsigned int switchDebounceTimer;

    /* Switch debounce timer count */
    unsigned int debounceCount;
	
    /* Device configured state */
    bool isConfigured;	
    
} APP_DATA;


// *****************************************************************************
// *****************************************************************************
// Section: Application Callback Routines
// *****************************************************************************
// *****************************************************************************
/* These routines are called by drivers when certain events occur.
*/
void APP_USBDeviceEventHandler(USB_DEVICE_EVENT event, void * pData,
                                                            uintptr_t context);

USB_DEVICE_CDC_EVENT_RESPONSE APP_USBDeviceCDCEventHandler (
            USB_DEVICE_CDC_INDEX index , USB_DEVICE_CDC_EVENT event ,void* pData,
                                                            uintptr_t userData);

	
// *****************************************************************************
// *****************************************************************************
// Section: Application Initialization and State Machine Functions
// *****************************************************************************
// *****************************************************************************

/*******************************************************************************
  Function:
    void APP_FREERTOS_Initialize ( void )

  Summary:
     MPLAB Harmony application initialization routine.

  Description:
    This function initializes the Harmony application.  It places the 
    application in its initial state and prepares it to run so that its 
    APP_FREERTOS_Tasks function can be called.

  Precondition:
    All other system initialization routines should be called before calling
    this routine (in "SYS_Initialize").

  Parameters:
    None.

  Returns:
    None.

  Example:
    <code>
    APP_FREERTOS_Initialize();
    </code>

  Remarks:
    This routine must be called from the SYS_Initialize function.
*/

void APP_FREERTOS_Initialize ( void );


/*******************************************************************************
  Function:
    void APP_FREERTOS_Tasks ( void )

  Summary:
    MPLAB Harmony Demo application tasks function

  Description:
    This routine is the Harmony Demo application's tasks function.  It
    defines the application's state machine and core logic.

  Precondition:
    The system and application initialization ("SYS_Initialize") should be
    called before calling this.

  Parameters:
    None.

  Returns:
    None.

  Example:
    <code>
    APP_FREERTOS_Tasks();
    </code>

  Remarks:
    This routine must be called from SYS_Tasks() routine.
 */

/**
 * #589: true when WiFi streaming, a WiFi firmware update, or the SD jam
 * quarantine owns the shared SPI4 bus -- i.e. when app_SDCardTask suspends
 * its pump and an SD operation armed now could never be advanced.
 *
 * Callable from any task. This is the LIVE condition, deliberately not a
 * published flag: the SD task runs at priority 5 and the SCPI callbacks at 7,
 * so several pipelined commands (`STR:INT 1`, `STR:START`, `SD:LISt?` in one
 * USB packet) can all execute before the SD task next runs. A cached copy
 * would still read "not suspended" for that whole sequence.
 */
bool app_SDCard_SpiOwnedByWifi(void);

/**
 * #1362: true when the power state lets app_SDCardTask pump the SD state
 * machine (POWERED_UP or POWERED_UP_EXT_DOWN). The task's own WAIT_POWER_UP
 * exit uses it, so callers see the same answer the task acts on. Live, not
 * published, for the reason given on app_SDCard_SpiOwnedByWifi() above.
 */
bool app_SDCard_PowerAllowsSd(void);

/**
 * #1439: true when an SD operation may be ARMED: the device is powered, or a
 * power-up is pending. False in STANDBY with nothing pending, where the SD task
 * would never run the operation. Callable from any task.
 */
bool app_SDCard_PowerAllowsArm(void);

/**
 * #985: the WiFi-STREAMING term of app_SDCard_SpiOwnedByWifi() above, on its
 * own. Same liveness and same callable-from-any-task contract; it is one of
 * the three conditions that function ORs together.
 *
 * For callers that must name WHICH owner has SPI4 rather than merely whether
 * one does. Such a caller must NOT call the composite and then re-read its
 * parts: the parts are independent and asynchronous, so the two reads can
 * disagree and the cause reported is then one that no single instant showed
 * (that was #985, in SD_SuspendReasonText). Read this and the other two flags
 * once each, into locals, and decide from those.
 */
bool app_SDCard_WifiStreamActive(void);

/**
 * #925: does the SD-card client currently hold the shared SPI4 bus's DRV_SPI
 * exclusive lock?
 *
 * Read-only, task context only. This is the direct observation of the wedge
 * #925 describes; the SYSTem:DIAGnostic:SPIBus:STATs? reject counters are NOT
 * a substitute, because they move only when some OTHER client happens to
 * attempt a transfer while the lock is held — zero on a leaked lock nobody has
 * bumped into yet, and non-zero during healthy contention.
 *
 * A `true` reading is not by itself a fault: the driver legitimately holds the
 * lock across task iterations for a command sequence, a detect poll, or media
 * initialisation. It is a fault only if it PERSISTS with no SD operation
 * armed, which is what the leak watchdog in app_SDCardTask tests.
 */
bool app_SDCard_HoldsSpiBus(void);

/**
 * #925: number of times that leak watchdog has force-unwound the lock since
 * boot. 0 on a healthy device — a non-zero value means the bus was found stuck
 * and recovered, and is the signal to look for a leaking acquire.
 */
uint32_t app_SDCard_BusRecoveryCount(void);

/**
 * #930: high-water mark, in milliseconds since boot, of how long the SD
 * client has been seen holding the shared SPI4 exclusive lock with the SD
 * manager idle (nothing armed) -- the span the #925 leak watchdog times
 * against SD_BUS_LEAK_DWELL_MS, sampled at its SD_BUS_LEAK_POLL_MS cadence,
 * so the value is good to about one poll. Unlike
 * app_SDCard_BusRecoveryCount() above, non-zero is NORMAL: a healthy device
 * with a card read 100 ms right after boot (bench, 2026-09-15). What matters
 * is how close it comes to the dwell. Lets SD_BUS_LEAK_DWELL_MS be measured
 * against a real observed hold instead of argued from worst-case arithmetic.
 */
uint32_t app_SDCard_BusHoldMaxMs(void);

/**
 * #1399: line state of the async SD reply bytes the transport ACCEPTED for one
 * listing (Util/SdReplyFraming.h). sd_card_manager_DataReadyCB() records it;
 * SCPI_StorageSDListDir() resets it before arming a listing, keeping the
 * generation the reset returns, and on timeout closes that listing and reads
 * its record back, to frame the error the way SCPI_TrackLineOpen() would have
 * framed it had the listing gone through the funnel. sd_reply_FramingClose()
 * stops the listing's further output (the next write attempt aborts it) and
 * returns the flag bits of its final record. It may sleep: it waits (bounded)
 * for a write attempt in flight to publish, so call it only from task context.
 */
uint32_t sd_reply_FramingReset(void);
uint32_t sd_reply_FramingClose(uint32_t gen);

void APP_FREERTOS_Tasks ( void );
void APP_FREERTOS_Initialize ( void );


#endif /* _APP_FREERTOS_H */

/*******************************************************************************
 End of File
 */

