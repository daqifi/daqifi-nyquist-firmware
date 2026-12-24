/*******************************************************************************
  SD Card (SPI) Driver Interface Definition

  Company:
    Microchip Technology Inc.

  File Name:
    drv_sdspi.h

  Summary:
    SD Card (SPI) Library Interface header.

  Description:
    The SD Card (SPI) Driver Library provides a interface to access the SD Card
    over SPI interface.
*******************************************************************************/

// DOM-IGNORE-BEGIN
/*******************************************************************************
* Copyright (C) 2018 Microchip Technology Inc. and its subsidiaries.
*
* Subject to your compliance with these terms, you may use Microchip software
* and any derivatives exclusively with Microchip products. It is your
* responsibility to comply with third party license terms applicable to your
* use of third party software (including open source software) that may
* accompany Microchip software.
*
* THIS SOFTWARE IS SUPPLIED BY MICROCHIP "AS IS". NO WARRANTIES, WHETHER
* EXPRESS, IMPLIED OR STATUTORY, APPLY TO THIS SOFTWARE, INCLUDING ANY IMPLIED
* WARRANTIES OF NON-INFRINGEMENT, MERCHANTABILITY, AND FITNESS FOR A
* PARTICULAR PURPOSE.
*
* IN NO EVENT WILL MICROCHIP BE LIABLE FOR ANY INDIRECT, SPECIAL, PUNITIVE,
* INCIDENTAL OR CONSEQUENTIAL LOSS, DAMAGE, COST OR EXPENSE OF ANY KIND
* WHATSOEVER RELATED TO THE SOFTWARE, HOWEVER CAUSED, EVEN IF MICROCHIP HAS
* BEEN ADVISED OF THE POSSIBILITY OR THE DAMAGES ARE FORESEEABLE. TO THE
* FULLEST EXTENT ALLOWED BY LAW, MICROCHIP'S TOTAL LIABILITY ON ALL CLAIMS IN
* ANY WAY RELATED TO THIS SOFTWARE WILL NOT EXCEED THE AMOUNT OF FEES, IF ANY,
* THAT YOU HAVE PAID DIRECTLY TO MICROCHIP FOR THIS SOFTWARE.
 *******************************************************************************/
// DOM-IGNORE-END

#ifndef DRV_SDSPI_H
#define DRV_SDSPI_H

// *****************************************************************************
// *****************************************************************************
// Section: File includes
// *****************************************************************************
// *****************************************************************************

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "driver/driver_common.h"
#include "system/int/sys_int.h"
#include "system/system_media.h"
#include "system/time/sys_time.h"

#include "drv_sdspi_definitions.h"

// DOM-IGNORE-BEGIN
#ifdef __cplusplus  // Provide C++ Compatibility
    extern "C" {
#endif

// DOM-IGNORE-END

// *****************************************************************************
// *****************************************************************************
// Section: Data Types
// *****************************************************************************
// *****************************************************************************

// *****************************************************************************
/* SDSPI Driver Events

   Summary
    Identifies the possible events that can result from a request.

   Description
    This enumeration identifies the possible events that can result from a
    read or a write request issued by the client.

   Remarks:
    One of these values is passed in the "event" parameter of the event
    handling callback function that client registered with the driver by
    calling the DRV_SDSPI_EventHandlerSet function when a request is completed.

  Remarks:
    Refer sys_media.h for definition of SYS_MEDIA_XXX.
*/

typedef enum
{
    /* Operation has been completed successfully. */
    DRV_SDSPI_EVENT_COMMAND_COMPLETE = SYS_MEDIA_EVENT_BLOCK_COMMAND_COMPLETE,

    /* There was an error during the operation */
    DRV_SDSPI_EVENT_COMMAND_ERROR = SYS_MEDIA_EVENT_BLOCK_COMMAND_ERROR

} DRV_SDSPI_EVENT;

// *****************************************************************************
/* SDSPI Driver Events

   Summary
    Identifies the possible events that can result from a request.

   Description
    This enumeration identifies the possible status values of a read or write
    buffer request submitted to the driver.

    One of these values is returned by the DRV_SDSPI_CommandStatusGet routine.

   Remarks:
    Refer sys_media.h for SYS_MEDIA_XXX definitions.
*/

typedef enum
{
    /*Done OK and ready */
    DRV_SDSPI_COMMAND_COMPLETED          = SYS_MEDIA_COMMAND_COMPLETED,

    /*Scheduled but not started */
    DRV_SDSPI_COMMAND_QUEUED             = SYS_MEDIA_COMMAND_QUEUED,

    /*Currently being in transfer */
    DRV_SDSPI_COMMAND_IN_PROGRESS        = SYS_MEDIA_COMMAND_IN_PROGRESS,

    /*Unknown Command */
    DRV_SDSPI_COMMAND_ERROR_UNKNOWN      = SYS_MEDIA_COMMAND_UNKNOWN,

} DRV_SDSPI_COMMAND_STATUS;

// *****************************************************************************
/* SDSPI Driver command handle.

  Summary:
    Handle identifying commands queued in the driver.

  Description:
    A command handle is returned by a call to the Read or Write
    functions. This handle allows the application to track the completion
    of the operation. This command handle is also returned to the client
    along with the event that has occurred with respect to the command.
    This allows the application to connect the event to a specific
    command in case where multiple commands are queued.

    The command handle associated with the command request expires when the
    client has been notified of the completion of the command (after event
    handler function that notifies the client returns) or after the command
    has been retired by the driver if no event handler callback was set.

  Remarks:
    Refer sys_media.h for definition of SYS_MEDIA_BLOCK_COMMAND_HANDLE..
*/
typedef SYS_MEDIA_BLOCK_COMMAND_HANDLE  DRV_SDSPI_COMMAND_HANDLE;

// *****************************************************************************
/* SDSPI Driver Invalid Command Handle.

  Summary:
    SDSPI Driver's Invalid Command Handle.

  Description:
    This value defines the SDSPI Driver Invalid Command Handle. This value
    is returned by read or write routines when the command request was not
    accepted.

  Remarks:
    Refer sys_media.h for definition of SYS_MEDIA_BLOCK_COMMAND_HANDLE_INVALID.
*/

#define DRV_SDSPI_COMMAND_HANDLE_INVALID SYS_MEDIA_BLOCK_COMMAND_HANDLE_INVALID

// *****************************************************************************
/* SDSPI Driver Event Handler Function Pointer

   Summary
    Pointer to a SDSPI Driver Event handler function

   Description
    This data type defines the required function signature for the SDSPI event
    handling callback function. A client must register a pointer to an event
    handling function whose function signature (parameter and return value
    types) match the types specified by this function pointer in order to
    receive event calls back from the driver.

    If the event is DRV_SDSPI_EVENT_COMMAND_COMPLETE, it means that the
    write or a erase operation was completed successfully.

    If the event is DRV_SDSPI_EVENT_COMMAND_ERROR, it means that the scheduled
    operation was not completed successfully.

    The context parameter contains the handle to the client context, provided
    at the time the event handling function was  registered using the
    DRV_SDSPI_EventHandlerSet function. This context handle value is
    passed back to the client as the "context" parameter.  It can be any value
    necessary to identify the client context or instance (such as a pointer to
    the client's data) instance of the client that made the read/write/erase
    request.

  Parameters:
    event           - Identifies the type of event

    commandHandle   - Handle returned from the Read/Write requests

    context         - Value identifying the context of the application that
                      registered the event handling function

  Returns:
    None.

  Example:
    <code>
    void APP_SDSPIEventHandler(
        DRV_SDSPI_EVENT event,
        DRV_SDSPI_COMMAND_HANDLE commandHandle,
        uintptr_t contextHandle
    )
    { 

        switch(event)
        {
            case DRV_SDSPI_EVENT_COMMAND_COMPLETE:
            {
                break;
            }

            case DRV_SDSPI_EVENT_COMMAND_ERROR:
            {
               break;
            }

            default:
            {
                break;
            }
        }
    }
    </code>

  Remarks:
    Refer sys_media.h for definition of SYS_MEDIA_EVENT_HANDLER.
*/
typedef SYS_MEDIA_EVENT_HANDLER     DRV_SDSPI_EVENT_HANDLER;

// *****************************************************************************
// *****************************************************************************
// Section: DRV_SDSPI Driver Module Interface Routines
// *****************************************************************************
// *****************************************************************************

// *****************************************************************************
/* Function:
    SYS_MODULE_OBJ DRV_SDSPI_Initialize
     (
         const SYS_MODULE_INDEX drvIndex,
         const SYS_MODULE_INIT  * const init
     )

  Summary:
    Initializes the SD Card driver.

  Description:
    This routine initializes the SD Card driver, making it ready for clients to
    open and use the driver.

  Precondition:
    None.

  Parameters:
    drvIndex        - Index for the driver instance to be initialized

    init            - Pointer to a data structure containing any data necessary
                      to initialize the driver.

  Returns:
    If successful, returns a valid handle to a driver object. Otherwise, it
    returns SYS_MODULE_OBJ_INVALID.

  Example:
    <code>
    DRV_SDSPI_INIT      drvSDSPI0InitData;
    SYS_MODULE_OBJ      objectHandle;

    DRV_SDSPI_PLIB_INTERFACE drvSDSPI0PlibAPI = {
       
        .writeRead = (DRV_SDSPI_WRITEREAD)SPI0_WriteRead,
        
        .write = (DRV_SDSPI_WRITE)SPI0_Write,
        
        .read = (DRV_SDSPI_READ)SPI0_Read,
        
        .isBusy = (DRV_SDSPI_IS_BUSY)SPI0_IsBusy,
        
        .transferSetup = (DRV_SDSPI_SETUP)SPI0_TransferSetup,
        
        .callbackRegister = (DRV_SDSPI_CALLBACK_REGISTER)SPI0_CallbackRegister,
    };

    DRV_SDSPI_INIT drvSDSPI0InitData = {
       
        .spiPlib            = &drvSDSPI0PlibAPI,
        .remapDataBits = drvSDSPI0remapDataBits,
        .remapClockPolarity = drvSDSPI0remapClockPolarity,
        .remapClockPhase = drvSDSPI0remapClockPhase,
        
        .numClients         = DRV_SDSPI_CLIENTS_NUMBER_IDX0,
        
        .clientObjPool      = (uintptr_t)&drvSDSPI0ClientObjPool[0],
        .chipSelectPin      = DRV_SDSPI_CHIP_SELECT_PIN_IDX0,
        .SDSPISpeedHz      = DRV_SDSPI_SPEED_HZ_IDX0,
        .writeProtectPin    = SYS_PORT_PIN_NONE,
        .isFsEnabled   = DRV_SDSPI_REGISTER_WITH_FS_IDX0,
       
        .txDMAChannel = DRV_SDSPI_XMIT_DMA_CH_IDX0,
       
        .rxDMAChannel  = DRV_SDSPI_RCV_DMA_CH_IDX0,
       
        .txAddress = (void *)&(SPI0_REGS->SPI_TDR),
       
        .rxAddress  = (void *)&(SPI0_REGS->SPI_RDR),
    };

    objectHandle = DRV_SDSPI_Initialize(DRV_SDSPI_INDEX_0, (SYS_MODULE_INIT *)&drvSDSPI0InitData);
    if (objectHandle == SYS_MODULE_OBJ_INVALID)
    {
        
    }
    </code>

  Remarks:
    This routine must be called before any other SD Card routine is called.

    This routine should only be called once during system initialization.

    The system must use DRV_SDSPI_Status to find out when the driver is in the
    ready state.

*/

SYS_MODULE_OBJ DRV_SDSPI_Initialize(
    const SYS_MODULE_INDEX drvIndex,
    const SYS_MODULE_INIT * const init
);

// *****************************************************************************
/* Function:
    SYS_STATUS DRV_SDSPI_Status
     (
         SYS_MODULE_OBJ object
     )

  Summary:
    Provides the current status of the SDSPI driver module.

  Description:
    This routine provides the current status of the SDSPI driver module.

  Precondition:
    Function DRV_SDSPI_Initialize must have been called before calling this
    function

  Parameters:
    object                    - Driver object handle, returned from the
                                DRV_SDSPI_Initialize routine

  Returns:
    SYS_STATUS_READY          - Indicates that the driver has been initialized
                                and is ready to accept requests from the client.

    SYS_STATUS_UNINITIALIZED   - Indicates that the driver has not been
                                 initialized.

  Example:
    <code>
    SYS_MODULE_OBJ      object;     
    SYS_STATUS          status;

    status = DRV_SDSPI_Status(object);

    if (status == SYS_STATUS_READY)
    {
        
    }
    </code>

  Remarks:
    This operation can be used to determine if the driver is initialized or not.
*/
SYS_STATUS DRV_SDSPI_Status( SYS_MODULE_OBJ object );

// *****************************************************************************
/* Function:
    DRV_HANDLE DRV_SDSPI_Open
     (
         const SYS_MODULE_INDEX drvIndex,
         const DRV_IO_INTENT    ioIntent
     )

  Summary:
    Opens the specified SD Card driver instance and returns a handle to it.

  Description:
    This routine opens the specified SD Card driver instance and provides a
    handle that must be provided to all other client-level operations to
    identify the caller and the instance of the driver.

  Precondition:
    Function DRV_SDSPI_Initialize must have been called before calling this
    function.

  Parameters:
    drvIndex    - Identifier for the object instance to be opened

    ioIntent    - Zero or more of the values from the enumeration
                  DRV_IO_INTENT "ORed" together to indicate the intended use
                  of the driver. Supports only DRV_IO_INTENT_EXCLUSIVE.

  Returns:
    If successful, the routine returns a valid open-instance handle (a number
    identifying both the caller and the module instance).

    If an error occurs, the return value is DRV_HANDLE_INVALID.

  Example:
    <code>
    DRV_HANDLE  handle;

    handle = DRV_SDSPI_Open (DRV_SDSPI_INDEX_0, DRV_IO_INTENT_EXCLUSIVE);

    if (handle == DRV_HANDLE_INVALID)
    {
        
    }
    </code>

  Remarks:
    The handle returned is valid until the DRV_SDSPI_Close routine is called.
    This routine may block for other client-level operations to complete.
*/
DRV_HANDLE DRV_SDSPI_Open(const SYS_MODULE_INDEX drvIndex, const DRV_IO_INTENT ioIntent);

// *****************************************************************************
/* Function:
    void DRV_SDSPI_Close
     (
         const DRV_HANDLE handle
     )

  Summary:
    Closes an opened-instance of the SD Card driver.

  Description:
    This routine closes an opened-instance of the SD Card driver, invalidating
    the handle.

  Precondition:
    The DRV_SDSPI_Initialize routine must have been called for the specified
    SD Card driver instance.

    DRV_SDSPI_Open must have been called to obtain a valid opened device
    handle.

  Parameters:
    handle       - A valid open-instance handle, returned from the driver's
                   open routine

  Returns:
    None

  Example:
    <code>
    DRV_HANDLE handle;  

    DRV_SDSPI_Close (handle);
    </code>

  Remarks:
    After calling this routine, the handle passed in "handle" must not be used
    with any of the remaining driver routines.  A new handle must be obtained by
    calling DRV_SDSPI_Open before the caller may use the driver again.
    This routine may block for other client-level operations to complete.

    Note:
    Usually there is no need for the driver client to verify that the Close
    operation has completed.
*/
void DRV_SDSPI_Close(DRV_HANDLE handle);

// *****************************************************************************
/* Function:
    void DRV_SDSPI_Tasks
     (
         SYS_MODULE_OBJ object
     )

  Summary:
    Maintains the driver's state machine.

  Description:
    This routine is used to maintain the driver's internal state machine.
    For synchronous driver, the task routine periodically checks for SD card
    attach/detach event and initializes the SD card.

  Precondition:
    The DRV_SDSPI_Initialize routine must have been called for the specified
    SDSPI driver instance.

  Parameters:
    object      - Object handle for the specified driver instance (returned from
                  DRV_SDSPI_Initialize)

  Returns:
    None

  Example:
    <code>
    
    while(1)
    {
        DRV_SDSPI_Tasks(sysObj.drvSDSPI0);

        
        vTaskDelay(100 / portTICK_PERIOD_MS);
    }
    </code>

  Remarks:
    This routine is normally not called directly by an application. For synchronous driver
    with RTOS, this routine is called from a separate RTOS thread.
*/

void DRV_SDSPI_Tasks ( SYS_MODULE_OBJ object );

// *****************************************************************************
/* Function:
    bool DRV_SDSPI_SyncRead (
        const DRV_HANDLE handle,
        void* targetBuffer,
        uint32_t blockStart,
        uint32_t nBlock
    )

  Summary:
    Reads blocks of data from the specified block address of the SD Card.

  Description:
    This function performs a blocking read operation to read blocks of data
    from the SD Card. The function returns true if the request was successfully
    executed; returns false otherwise.
    The function returns false under following conditions:
    - if the driver handle is invalid
    - if the target buffer pointer is NULL
    - if the number of blocks to be read is zero or more than the actual number
      of blocks available.
    - Error during the read operation

  Precondition:
    The DRV_SDSPI_Initialize routine must have been called for the specified SDSPI
    driver instance.

    DRV_SDSPI_Open must have been called to obtain a valid opened device handle.

  Parameters:
    handle        - A valid open-instance handle, returned from the driver's
                    open function

    targetBuffer  - Buffer into which the data read from the SD Card will be placed

    blockStart    - Starting block address of the SD Card from where the read should begin.

    nBlock        - Total number of blocks to be read.

  Returns:
    true - If the request was executed successfully.

    false - If there was an error executing the request.

  Example:
    <code>
    #define MY_BUFFER_SIZE 1024
    uint8_t CACHE_ALIGN myBuffer[MY_BUFFER_SIZE];

    
    uint32_t blockStart = 0x00;
    uint32_t nBlock = 2;    

    if (DRV_SDSPI_SyncRead(mySDSPIHandle, myBuffer, blockStart, nBlock) == true)
    {
        
    }
    else
    {
        
    }

    </code>

  Remarks:
    None.
*/

/* MISRA C-2012 Rule 8.6 deviated:5 Deviation record ID -  H3_MISRAC_2012_R_8_6_DR_1 */

bool DRV_SDSPI_SyncRead (
    const DRV_HANDLE handle,
    void* targetBuffer,
    uint32_t blockStart,
    uint32_t nBlock
);

// *****************************************************************************
/* Function:
    void DRV_SDSPI_AsyncRead (
        const DRV_HANDLE handle,
        DRV_SDSPI_COMMAND_HANDLE* commandHandle,
        void* targetBuffer,
        uint32_t blockStart,
        uint32_t nBlocks
    )

  Summary:
    Reads blocks of data from the specified block address of the SD Card.

  Description:
    This function schedules a non-blocking read operation for reading blocks
    of data from the SD Card. The function returns with a valid buffer handle
    in the commandHandle argument if the read request was scheduled successfully.
    The function adds the request to the hardware instance queue and returns
    immediately. While the request is in the queue, the application buffer is
    owned by the driver and should not be modified. The function returns
    DRV_SDSPI_COMMAND_HANDLE_INVALID in the commandHandle argument under the
    following circumstances:
    - if the driver handle is invalid
    - if the target buffer pointer is NULL
    - if the number of blocks to be read is zero or more than the actual number
      of blocks available.
    - Error during the read operation

  Precondition:
    The DRV_SDSPI_Initialize routine must have been called for the specified SDSPI
    driver instance.

    DRV_SDSPI_Open must have been called to obtain a valid opened device handle.

  Parameters:
    handle        - A valid open-instance handle, returned from the driver's
                    open function

    commandHandle - Pointer to an argument that will contain the return buffer
                    handle

    targetBuffer  - Buffer into which the data read from the SD Card will be placed

    blockStart    - Starting block address of the SD Card from where the read should begin.

    nBlock        - Total number of blocks to be read.

  Returns:
    The buffer handle is returned in the commandHandle argument. It will be
    DRV_SDSPI_COMMAND_HANDLE_INVALID if the request was not successful.

  Example:
    <code>
    uint8_t CACHE_ALIGN myBuffer[MY_BUFFER_SIZE];

   
    uint32_t blockStart = 0x00;
    uint32_t nBlock = 2;
    DRV_SDSPI_COMMAND_HANDLE commandHandle;
    MY_APP_OBJ myAppObj;   
   

    void APP_SDSPIEventHandler(
        DRV_SDSPI_EVENT event,
        DRV_SDSPI_COMMAND_HANDLE commandHandle,
        uintptr_t contextHandle
    )
    {      

        switch(event)
        {
            case DRV_SDSPI_EVENT_COMMAND_COMPLETE:
            {
                break;
            }

            case DRV_SDSPI_EVENT_COMMAND_ERROR:
            {
                break;
            }

            default:
            {
                break;
            }
        }
    }
    
    DRV_SDSPI_EventHandlerSet(mySDSPIHandle, APP_SDSPIEventHandler, (uintptr_t)&myAppObj);

    DRV_SDSPI_AsyncRead(mySDSPIHandle, &commandHandle, &myBuffer[0], blockStart, nBlock);

    if(commandHandle == DRV_SDMMC_COMMAND_HANDLE_INVALID)
    {
        
    }
    else
    {
        
    }
    </code>

  Remarks:
    None.
*/

void DRV_SDSPI_AsyncRead
(
    const DRV_HANDLE handle,
    DRV_SDSPI_COMMAND_HANDLE* commandHandle,
    void* targetBuffer,
    uint32_t blockStart,
    uint32_t nBlocks
);

// *****************************************************************************
/* Function:
    bool DRV_SDSPI_SyncWrite(
        const DRV_HANDLE handle,
        void* sourceBuffer,
        uint32_t blockStart,
        uint32_t nBlock
    )

  Summary:
    Writes blocks of data starting at the specified address of the SD Card.

  Description:
    This function performs a blocking write operation to write blocks of data to
    the SD Card. The function returns true if the request was successfully
    executed. The function returns false under the following circumstances:
    - if the driver handle is invalid
    - if the source buffer pointer is NULL
    - if the number of blocks to be written is either zero or more than the number
      of blocks actually available
    - if the SD card is write-protected
    - if there was an error during the SD card write operation

  Precondition:
    The DRV_SDSPI_Initialize routine must have been called for the specified
    SDSPI driver instance.

    DRV_SDSPI_Open routine must have been called to obtain a valid opened device
    handle.

  Parameters:
    handle        - A valid open-instance handle, returned from the driver's
                    open function

    sourceBuffer  - The source buffer containing data to be written to the SD Card.

    blockStart    - Starting block address of SD Card where the writes should begin.

    nBlock        - Total number of blocks to be written.

  Returns:
    true - If the request was executed successfully.

    false - If there was an error executing the request.

  Example:
    <code>

    #define MY_BUFFER_SIZE          1024
    uint8_t CACHE_ALIGN myBuffer[MY_BUFFER_SIZE];
   
    uint32_t blockStart = 0x00;
    uint32_t nBlock = 2;

    

    if (DRV_SDSPI_SyncWrite(mySDSPIHandle, myBuffer, blockStart, nBlock) == true)
    {
       
    }
    else
    {
        
    }
    </code>

  Remarks:
    None.
*/
bool DRV_SDSPI_SyncWrite(
    const DRV_HANDLE handle,
    void* sourceBuffer,
    uint32_t blockStart,
    uint32_t nBlock
);

// *****************************************************************************
/* Function:
    void DRV_SDSPI_AsyncWrite(
        const DRV_HANDLE handle,
        DRV_SDSPI_COMMAND_HANDLE* commandHandle,
        void* sourceBuffer,
        uint32_t blockStart,
        uint32_t nBlocks
    )

  Summary:
    Writes blocks of data starting at the specified address of the SD Card.

  Description:
    This function performs a non-blocking write operation to write blocks of data to
    the SD Card. The function returns with a valid buffer handle
    in the commandHandle argument if the write request was scheduled successfully.
    The function adds the request to the hardware instance queue and returns
    immediately. While the request is in the queue, the application buffer is
    owned by the driver and should not be modified. The function returns
    DRV_SDSPI_COMMAND_HANDLE_INVALID in the commandHandle argument under the
    following circumstances:
    - if the driver handle is invalid
    - if the source buffer pointer is NULL
    - if the number of blocks to be written is either zero or more than the number
      of blocks actually available
    - if the SD card is write-protected
    - if there was an error during the SD card write operation

    If the requesting client registered an event callback with the driver, the
    driver will issue a DRV_SDSPI_EVENT_COMMAND_COMPLETE event if the
    buffer was processed successfully or DRV_SDSPI_EVENT_COMMAND_ERROR
    event if the buffer was not processed successfully.

  Precondition:
    The DRV_SDSPI_Initialize routine must have been called for the specified
    SDSPI driver instance.

    DRV_SDSPI_Open routine must have been called to obtain a valid opened device
    handle.

  Parameters:
    handle        - A valid open-instance handle, returned from the driver's
                    open function

    commandHandle - Pointer to an argument that will contain the return buffer
                    handle

    sourceBuffer  - The source buffer containing data to be written to the SD Card.

    blockStart    - Starting block address of SD Card where the writes should begin.

    nBlock        - Total number of blocks to be written.

  Returns:
    The buffer handle is returned in the commandHandle argument. It will be
    DRV_SDSPI_COMMAND_HANDLE_INVALID if the request was not queued successfully.

  Example:
    <code>

    uint8_t CACHE_ALIGN myBuffer[MY_BUFFER_SIZE];
    
    uint32_t blockStart = 0x00;
    uint32_t nBlock = 2;
    DRV_SDSPI_COMMAND_HANDLE commandHandle;
    MY_APP_OBJ myAppObj;    

    void APP_SDSPIEventHandler(
        DRV_SDSPI_EVENT event,
        DRV_SDSPI_COMMAND_HANDLE commandHandle,
        uintptr_t contextHandle
    )
    {   

        switch(event)
        {
            case DRV_SDSPI_EVENT_COMMAND_COMPLETE:
            {               
                break;
            }

            case DRV_SDSPI_EVENT_COMMAND_ERROR:
            {               
                break;
            }

            default:
            {
                break;
            }
        }
    }
    
    DRV_SDSPI_EventHandlerSet(mySDSPIHandle, APP_SDSPIEventHandler, (uintptr_t)&myAppObj);

    DRV_SDSPI_AsyncWrite(mySDSPIHandle, &commandHandle, &myBuffer[0], blockStart, nBlock);

    if(commandHandle == DRV_SDSPI_COMMAND_HANDLE_INVALID)
    {
       
    }
    </code>

  Remarks:
    None.
*/
void DRV_SDSPI_AsyncWrite
(
    const DRV_HANDLE handle,
    DRV_SDSPI_COMMAND_HANDLE* commandHandle,
    void* sourceBuffer,
    uint32_t blockStart,
    uint32_t nBlocks
);

// *****************************************************************************
/* Function:
    bool DRV_SDSPI_IsAttached
    (
        const DRV_HANDLE handle
    )

  Summary:
    Returns the physical attach status of the SD Card.

  Description:
    This function returns the physical attach status of the SD Card.

  Precondition:
    The DRV_SDSPI_Initialize routine must have been called for the specified
    SDSPI driver instance.

    The DRV_SDSPI_Open routine must have been called to obtain a valid opened
    device handle.

  Parameters:
    handle       - A valid open-instance handle, returned from the driver's
                   open function

  Returns:
    true - If the SD Card is attached and initialized by the SDSPI driver.

    false - If the handle is invalid

  Example:
    <code>

    bool isSDSPIAttached;
    
    isSDSPIAttached = DRV_SDSPI_IsAttached(mySDSPIHandle);

    if (isSDSPIAttached == true)
    {
        
    }

    </code>

  Remarks:
    None.
*/

bool DRV_SDSPI_IsAttached(const DRV_HANDLE handle);

/* #589: module-level card-presence query (IsAttached above needs an open
   client handle; diagnostics have none). */
bool DRV_SDSPI_IsCardAttached(SYS_MODULE_OBJ object);

/* #1217: whether the mounted card accepted CRC checking (CMD59), and how many
   abandoned writes have been resynced since boot. */
void DRV_SDSPI_GetCrcStats(SYS_MODULE_OBJ object, bool* crcEnabled, uint32_t* resyncs);

/* #1235: how many resyncs since boot had their filler block ACCEPTED by a card
   checking CRC, i.e. programmed a made-up sector (saturates at 255). Each one
   is also a LOG_E naming the block. Not part of SYST:STOR:SD:INFO?. */
uint32_t DRV_SDSPI_GetResyncFillerCount(SYS_MODULE_OBJ object);

/* #1337: since-boot counts of what the driver did about aborted transfers
   (SYST:DIAG:SPIB:STAT?). drains: a running transfer was aborted and the driver
   held still for it; drainTimeouts: it was still running after
   DRV_SDSPI_ABORT_DRAIN_MS; dequeued: an aborted transfer had not started and
   was removed from DRV_SPI's queue; refused: requests failed at start because
   an aborted transfer was pending or had landed after they were filled;
   lateLandings: aborted transfers that finished after their abort. */
typedef struct
{
    uint32_t drains;
    uint32_t drainTimeouts;
    uint32_t dequeued;
    uint32_t refused;
    uint32_t lateLandings;
} DRV_SDSPI_ABORT_STATS;

void DRV_SDSPI_GetAbortStats(SYS_MODULE_OBJ object, DRV_SDSPI_ABORT_STATS* stats);

/* #1657: since-boot diagnostics of the once-per-second CMD10 card-detect poll,
   for SYSTem:DIAGnostic:SPIBus:STATs? 1. Nothing in the driver acts on them.

   A poll is counted when it reaches an outcome: the CID matched (card still
   there), or one of the failures below, each of which reports the card
   DETACHED. A poll still in flight when DRV_SDSPI_ReleaseBus takes the bus
   back (the SD task's hold watchdog, or a suspend) is counted too, because
   detection then restarts and reports the card removed: as its command's kind
   while CMD10 runs ('X' if its frame was never sent; 'W' if a resync was
   running; 'R' or 'C', as the detect path would, if CMD10 had already
   completed), as 'C' once the CID read was due.
   fails = failR1 + failNoReply + failCmd + failCid.
     failR1      'R'  CMD10 completed with a nonzero R1.
     failNoReply 'F'  CMD10 ran out of response tries: every R1 byte read was
                      0xFF, so nothing answered.
     failCmd     'T'  its R1 arrived, but a later transfer (the 8 trailing
                      clocks) failed or was refused;
                 'X'  it failed before any R1: a command transfer refused or
                      failed, an aborted transfer still pending, or (rare) a
                      write-in-doubt resync that could not start its timer;
                 'W'  a write was in doubt, so a resync ran in its place, and
                      the resync failed, or was cut short by ReleaseBus.
     failCid     'C'  R1 was 0x00 but the 16-byte CID read failed or did not
                      match.

   The handover split (DRV_SPI_HandoverArm) describes the first SD transfer
   after the poll took the bus (the CMD10 frame, or the resync's first read
   when a write is in doubt): whether it followed a transfer of another client
   (pollsAfterOther), and whether that transfer's last byte ended in a 0 bit
   (pollsLastBit0). Polls that never started a transfer of their own, because
   every submit was refused ('X', or a 'W' whose first resync read was
   refused), are pollsUncaptured and are in neither split. The CS-release
   clock (queued without chip select) never takes the record, so a poll whose
   command was accepted but never started is uncaptured too.
   failsAfterOther and failsLastBit0 are the failed polls of each split.

   ring[] holds the last DRV_SDSPI_DETECT_RING_LEN failed polls, oldest first:
   ringKind as above and ringR1, this command's R1 ('F' 0xFF, 'C' 0x00) or
   0x00 for 'X' and 'W', which read none. wrR1[] holds the R1 of the last
   writes (CMD24/CMD25) refused with a nonzero R1, oldest first.
   csTrailTimeouts: clocks after CS rise that timed out. A snapshot is taken in
   the critical section a poll is counted in, so it is never half a poll. */
#define DRV_SDSPI_DETECT_RING_LEN 8U
typedef struct
{
    uint32_t polls;
    uint32_t fails;
    uint32_t failR1;
    uint32_t failNoReply;
    uint32_t failCmd;
    uint32_t failCid;
    uint32_t pollsAfterOther;
    uint32_t failsAfterOther;
    uint32_t pollsLastBit0;
    uint32_t failsLastBit0;
    uint32_t pollsUncaptured;
    uint32_t csTrailTimeouts;
    uint32_t ringCount;
    uint8_t  ringKind[DRV_SDSPI_DETECT_RING_LEN];
    uint8_t  ringR1[DRV_SDSPI_DETECT_RING_LEN];
    uint32_t wrR1Count;
    uint8_t  wrR1[DRV_SDSPI_DETECT_RING_LEN];
} DRV_SDSPI_DETECT_STATS;

void DRV_SDSPI_GetDetectStats(SYS_MODULE_OBJ object, DRV_SDSPI_DETECT_STATS* stats);

/* #1337: true while an aborted SD transfer is still held by DRV_SPI. */
bool DRV_SDSPI_AbortedXferIsPending(SYS_MODULE_OBJ object);

/* #1217: SD:PROTect. protect = true: CRC checking on, every block written with
   CMD24. false: CRC off and CMD25 multi-block writes (faster; a stray block is
   programmed). Abandoned writes are resynced and re-sent in both modes. Takes effect at the next media init,
   which this requests: an attached card is re-initialized as if reinserted.
   Call only while the card is not mounted. */
void DRV_SDSPI_SetCrcMode(SYS_MODULE_OBJ object, bool protect);

/* #1217: true while an attached card has not yet been dropped for re-init
   after the last SetCrcMode. The drop happens at the first detect poll that
   finds the driver quiet (no command in progress or queued); every mount after
   it goes through a media init in the new mode, so a caller about to mount
   must wait for this to clear first. */
bool DRV_SDSPI_CrcModePending(SYS_MODULE_OBJ object);

/* #1422: SYST:STOR:SD:FAILNext 3 (a bench fault arm). Drop the card at the
   first detect poll that finds the driver quiet, exactly as SetCrcMode's
   re-init does, then report it detached for holdMs before detecting again: a
   card pulled and reinserted holdMs later. Without the hold the re-detect
   runs on the next poll, so how long the card stays away would depend on
   poll phase. */
void DRV_SDSPI_RequestDetach(SYS_MODULE_OBJ object, uint32_t holdMs);

/* #1518: withdraw a RequestDetach not yet acted on; true if one was pending.
   A busy session can end before any poll finds the driver quiet, and the
   request would then drop the card under the next one. SD task only. */
bool DRV_SDSPI_CancelDetach(SYS_MODULE_OBJ object);

/* #589 P1: reset the detect-poll backoff (expected insertion). */
void DRV_SDSPI_DetectPollKick(SYS_MODULE_OBJ object);

/* #756: DetectPollKick's urgent sibling -- also cancels the in-flight
   detect-poll timer and forces the FSM's wait state to expire immediately,
   for a caller (SCPI_CheckSDCardPresent) that needs the answer now rather
   than on the FSM's own next cycle. See the .c file for why this must stay
   a separate function from the plain kick above. */
void DRV_SDSPI_DetectPollExpireNow(SYS_MODULE_OBJ object);

/* #756: the SD rail has just come back from STANDBY. The card was unpowered,
   so the driver re-detects it at once, instead of spending one poll noticing
   the detach and a second re-attaching. Call from the SD task, before it
   resumes DRV_SDSPI_Tasks, and only after DRV_SDSPI_ReleaseBus. */
void DRV_SDSPI_MediaPowerCycled(SYS_MODULE_OBJ object);

// *****************************************************************************
/* Function:
    bool DRV_SDSPI_IsWriteProtected
    (
        const DRV_HANDLE handle
    )

  Summary:
    Returns the write protect status of the SD Card.

  Description:
    This function returns true if the SD Card is write protected otherwise it
    returns false.

  Precondition:
    The DRV_SDSPI_Initialize routine must have been called for the specified
    SDSPI driver instance.

    The DRV_SDSPI_Open routine must have been called to obtain a valid opened
    device handle.

  Parameters:
    handle       - A valid open-instance handle, returned from the driver's
                   open function

  Returns:
    true  - If the attached SD Card is write protected. If the configured
    write protect GPIO pin is read High by the driver then the card is write
    protected. The status of the write protect GPIO pin is read by the driver
    during the media (SD Card) initialization.

    false - If the handle is not valid, or if the SD Card is not write
    protected.

  Example:
    <code>

    bool isWriteProtected;   
    isWriteProtected = DRV_SDSPI_IsWriteProtected(mySDSPIHandle);

    if (isWriteProtected == true)
    {
        
    }

    </code>

  Remarks:
    None.
*/

bool DRV_SDSPI_IsWriteProtected( const DRV_HANDLE handle );

// *****************************************************************************
/* Function:
    SYS_MEDIA_GEOMETRY* DRV_SDSPI_GeometryGet
    (
        const DRV_HANDLE handle
    )

  Summary:
    Returns the geometry of the device.

  Description:
    This API gives the following geometrical details of the SD Card.
    - Media Property
    - Number of Read/Write/Erase regions in the SD Card
    - Number of Blocks and their size in each region of the device

  Precondition:
    The DRV_SDSPI_Initialize routine must have been called for the
    specified SDSPI driver instance.

    The DRV_SDSPI_Open routine must have been called to obtain a valid opened device
    handle.

  Parameters:
    handle       - A valid open-instance handle, returned from the driver's
                   open function

  Returns:
    SYS_MEDIA_GEOMETRY - Pointer to structure which holds the media geometry information.

  Example:
    <code>

    SYS_MEDIA_GEOMETRY * SDSPIGeometry;
    uint32_t readBlockSize, writeBlockSize, eraseBlockSize;
    uint32_t nReadBlocks, nReadRegions, totalSize;
   
    SDSPIGeometry = DRV_SDSPI_GeometryGet(mySDSPIHandle);

    readBlockSize  = SDSPIGeometry->geometryTable->blockSize;
    nReadBlocks = SDSPIGeometry->geometryTable->numBlocks;
    nReadRegions = SDSPIGeometry->numReadRegions;

    writeBlockSize  = (SDSPIGeometry->geometryTable +1)->blockSize;
    eraseBlockSize  = (SDSPIGeometry->geometryTable +2)->blockSize;

    totalSize = readBlockSize * nReadBlocks * nReadRegions;

    </code>

  Remarks:
    Refer sys_media.h for definition of SYS_MEDIA_GEOMETRY.
*/
SYS_MEDIA_GEOMETRY * DRV_SDSPI_GeometryGet ( const DRV_HANDLE handle );

// *****************************************************************************
/* Function:
    void DRV_SDSPI_EventHandlerSet
    (
        const DRV_HANDLE handle,
        const void * eventHandler,
        const uintptr_t context
    )

  Summary:
    Allows a client to identify an event handling function for the driver to
    call back when queued operation has completed. For the synchronous SDSPI
    driver, the event handler is only used by the file system.

  Description:
    This function allows a client to identify an event handling function for
    the driver to call back when queued operation has completed.
    When a client queues a request for a read or a write operation, it is provided
    with a handle identifying the buffer that was added to the driver's buffer queue.
    The driver will pass this handle back to the client by calling "eventHandler"
    function when the queued operation has completed.

    The event handler should be set before the client performs any read or write
    operations that could generate events. The event handler once set, persists
    until the client closes the driver or sets another event handler (which could
    be a "NULL" pointer to indicate no callback).

  Precondition:
    The DRV_SDSPI_Initialize routine must have been called for the specified
    SDSPI driver instance.

    The DRV_SDSPI_Open routine must have been called to obtain a valid opened
    device handle.

  Parameters:
    handle       - A valid open-instance handle, returned from the driver's
                   open function

    eventHandler - Pointer to the event handler function implemented by the user

    context      - The value of parameter will be passed back to the client
                   unchanged, when the eventHandler function is called. It can
                   be used to identify any client specific data object that
                   identifies the instance of the client module (for example,
                   it may be a pointer to the client module's state structure).

  Returns:
    None.

  Example:
    <code>    

    void APP_SDSPIEventHandler(
        DRV_SDSPI_EVENT event,
        DRV_SDSPI_COMMAND_HANDLE commandHandle,
        uintptr_t contextHandle
    )
    {       

        switch(event)
        {
            case DRV_SDSPI_EVENT_COMMAND_COMPLETE:
            {
                
                break;
            }

            case DRV_SDSPI_EVENT_COMMAND_ERROR:
            {
               
                break;
            }

            default:
            {
                break;
            }
        }
    }
    
    DRV_SDSPI_EventHandlerSet(mySDSPIHandle, APP_SDSPIEventHandler, (uintptr_t)&myAppObj);
    </code>

  Remarks:
    If the client does not want to be notified when the queued operation
    has completed, it does not need to register a callback.
    This API may not be used in applications using the SDSPI Driver in synchronous mode.
*/
void DRV_SDSPI_EventHandlerSet
(
    const DRV_HANDLE handle,
    const void * eventHandler,
    const uintptr_t context
);

// *****************************************************************************
/* Function:
    DRV_SDSPI_COMMAND_STATUS DRV_SDSPI_CommandStatusGet
    (
        const DRV_HANDLE handle,
        const DRV_SDSPI_COMMAND_HANDLE commandHandle
    )

  Summary:
    Gets the current status of the command. For synchronous mode, the command status
    is only used by the file system.

  Description:
    This routine gets the current status of the command. The application must use
    this routine where the status of a scheduled command needs to be polled on. The
    function may return DRV_SDSPI_COMMAND_HANDLE_INVALID in a case where the command
    handle has expired. A command handle expires when the internal buffer object
    is re-assigned to another read or write request. It is recommended that this
    function be called regularly in order to track the command status correctly.

    The application can alternatively register an event handler to receive read or
    write operation completion events.

  Preconditions:
    The DRV_SDSPI_Initialize routine must have been called.

    The DRV_SDSPI_Open must have been called to obtain a valid opened device handle.

    A read or write request must have been submitted to the SDSPI driver.

  Parameters:
    handle       - A valid open-instance handle, returned from the driver's
                   open routine
    commandHandle - Handle to the command whose status is to be known.

  Returns:
    A DRV_SDSPI_COMMAND_STATUS value describing the current status of the command.
    Returns DRV_SDSPI_COMMAND_ERROR_UNKNOWN if the client handle or the command
    handle is not valid.

  Example:
    None.

  Remarks:
    This API may not be used in applications using the SDSPI Driver in synchronous mode.
*/

DRV_SDSPI_COMMAND_STATUS DRV_SDSPI_CommandStatusGet(
    const DRV_HANDLE handle,
    const DRV_SDSPI_COMMAND_HANDLE commandHandle
);

// *****************************************************************************
/* Function:
    void DRV_SDSPI_Read
    (
        const DRV_HANDLE handle,
        DRV_SDSPI_COMMAND_HANDLE* commandHandle,
        void* targetBuffer,
        uint32_t blockStart,
        uint32_t nBlock
    )

  Summary:
    This routine provides interface to the file system to perform a media
    read operation in synchronous mode of the SDSPI driver.

  Description:
    This function is internally used by the file system.

  Preconditions:
    The DRV_SDSPI_Initialize routine must have been called.

    The DRV_SDSPI_Open must have been called to obtain a valid opened device handle.

  Parameters:
    handle        - A valid open-instance handle, returned from the driver's
                    open function

    commandHandle - Pointer to an argument that will contain the return buffer
                    handle

    targetBuffer  - Buffer into which the data read from the SD Card will be placed

    blockStart    - Start block address of the SD Card from where the read should begin.

    nBlock        - Total number of blocks to be read.

  Returns:
    The buffer handle is returned in the commandHandle argument. It will be
    DRV_SDSPI_COMMAND_HANDLE_INVALID if the request was not successful.

  Example:
    None.

  Remarks:
    This function is internally used by the file system.
*/

void DRV_SDSPI_Read(
    const DRV_HANDLE handle,
    DRV_SDSPI_COMMAND_HANDLE* commandHandle,
    void* targetBuffer,
    uint32_t blockStart,
    uint32_t nBlock
);

// *****************************************************************************
/* Function:
    void DRV_SDSPI_Write
    (
        const DRV_HANDLE handle,
        DRV_SDSPI_COMMAND_HANDLE* commandHandle,
        void* sourceBuffer,
        uint32_t blockStart,
        uint32_t nBlock
    )

  Summary:
    This routine provides interface to the file system to perform a media
    write operation in synchronous mode of the SDSPI driver.

  Description:
    This function is internally used by the file system.

  Preconditions:
    The DRV_SDSPI_Initialize routine must have been called.

    The DRV_SDSPI_Open must have been called to obtain a valid opened device handle.

  Parameters:
    handle        - A valid open-instance handle, returned from the driver's
                    open function

    commandHandle - Pointer to an argument that will contain the return buffer
                    handle

    sourceBuffer  - The source buffer containing data to be programmed to the SD Card.

    blockStart    - Start block address of SD Card where the writes should begin.

    nBlock        - Total number of blocks to be written.

  Returns:
    The buffer handle is returned in the commandHandle argument. It will be
    DRV_SDSPI_COMMAND_HANDLE_INVALID if the request was not successful.

  Example:
    None.

  Remarks:
    This function is internally used by the file system.
*/

void DRV_SDSPI_Write(
    const DRV_HANDLE handle,
    DRV_SDSPI_COMMAND_HANDLE* commandHandle,
    void* sourceBuffer,
    uint32_t blockStart,
    uint32_t nBlock
);
/* MISRAC 2012 deviation block end */

/* DAQiFi CUSTOM - SD card identification data accessor.
 * Copies 16 bytes of raw CID register data into caller's buffer.
 * Returns true on success, false if card not initialized or buffer too small.
 * If Harmony regenerates this file and removes this prototype, the weak
 * fallback in SCPIStorageSD.c will be used instead (returns SCPI error). */
bool DRV_SDSPI_GetCID(uint8_t* cidBuffer, size_t bufLen);
/* DAQiFi CUSTOM END */

#include "driver/sdspi/src/drv_sdspi_local.h"

#ifdef __cplusplus
}
#endif

#endif // #ifndef DRV_SDSPI_H
/*******************************************************************************
 End of File
*/
