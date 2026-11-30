/*-----------------------------------------------------------------------*/
/* Low level disk I/O module SKELETON for FatFs     (C)ChaN, 2019        */
/*-----------------------------------------------------------------------*/
/* If a working storage control module is available, it should be        */
/* attached to the FatFs via a glue function rather than modifying it.   */
/* This is an example of glue functions to attach various exsisting      */
/* storage control modules to the FatFs module with a defined API.       */
/*-----------------------------------------------------------------------*/

#include <string.h>
#include "diskio.h"        /* FatFs lower layer API */
#include "system/fs/sys_fs_media_manager.h"
#include "FreeRTOS.h"
#include "task.h"

#include "sys/kmem.h"
#include "services/sd_card_services/sd_card_manager.h"
#include "driver/sdspi/drv_sdspi.h"

#define CACHE_ALIGN_CHECK  (CACHE_LINE_SIZE - 1)

/* #1234: most sectors one write request carries while the card checks CRC
 * (SYST:STOR:SD:PROTect 1). The SD driver holds the shared SPI bus for a
 * whole request, and with CRC on it writes every block as its own CMD24, so
 * a 64 KB write (128 blocks) held the bus 1.0-2.3 s on the bench, past the
 * WINC driver's ~100 ms add-retry budget. A 4-sector request is four
 * CMD24s, a thirty-second of that, and matches the aligned-copy path below,
 * which already submits SYS_FS_FAT_ALIGNED_BUFFER_LEN (2048 B) at a time. With CRC off (PROTect 0)
 * a request goes out as one CMD25 and stays uncapped. */
#define DISKIO_CRC_WRITE_MAX_SECTORS  4U

/* Format progress tracking - read by sd_card_manager via extern */
volatile uint32_t gDiskFormatSectorsWritten = 0;
volatile bool gDiskFormatTracking = false;

typedef struct
{
    uint8_t alignedBuffer[SYS_FS_FAT_ALIGNED_BUFFER_LEN] __ALIGNED(CACHE_LINE_SIZE);
    SYS_FS_MEDIA_COMMAND_STATUS commandStatus;
    SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE commandHandle;
} SYS_FS_DISK_DATA;

static SYS_FS_DISK_DATA CACHE_ALIGN gSysFsDiskData[SYS_FS_MEDIA_NUMBER];

void diskEventHandler
(
    SYS_FS_MEDIA_BLOCK_EVENT event,
    SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE commandHandle,
    uintptr_t context
)
{
    switch(event)
    {
        case SYS_FS_MEDIA_EVENT_BLOCK_COMMAND_COMPLETE:
            gSysFsDiskData[context].commandStatus = SYS_FS_MEDIA_COMMAND_COMPLETED;
            break;
        case SYS_FS_MEDIA_EVENT_BLOCK_COMMAND_ERROR:
            gSysFsDiskData[context].commandStatus= SYS_FS_MEDIA_COMMAND_UNKNOWN;
            break;
        default:
            break;
    }
}

static DRESULT disk_checkCommandStatus(uint8_t pdrv)
{
    DRESULT result = RES_ERROR;

    /* Buffer is invalid report error */
    if (gSysFsDiskData[pdrv].commandHandle == SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE_INVALID)
    {
        result = RES_PARERR;
    }
    else
    {
        /* process the read request by blocking on the task routine that process the
         I/O request */
        while (gSysFsDiskData[pdrv].commandStatus == SYS_FS_MEDIA_COMMAND_IN_PROGRESS)
        {
            SYS_FS_MEDIA_MANAGER_TransferTask (pdrv);
        }


        if (gSysFsDiskData[pdrv].commandStatus == SYS_FS_MEDIA_COMMAND_COMPLETED)
        {
            /* Buffer processed successfully */
            result = RES_OK;
        }
    }



    return result;
}

/* Definitions of physical drive number for each drive */
#define DEV_RAM     0   /* Example: Map Ramdisk to physical drive 0 */
#define DEV_MMC     1   /* Example: Map MMC/SD card to physical drive 1 */
#define DEV_USB     2   /* Example: Map USB MSD to physical drive 2 */


/*-----------------------------------------------------------------------*/
/* Get Drive Status                                                      */
/*-----------------------------------------------------------------------*/

DSTATUS disk_status (
    uint8_t pdrv        /* Physical drive nmuber to identify the drive */
)
{
    return 0;
}



/*-----------------------------------------------------------------------*/
/* Initialize a Drive                                                    */
/*-----------------------------------------------------------------------*/

DSTATUS disk_initialize (
    uint8_t pdrv                /* Physical drive nmuber to identify the drive */
)
{
    switch( pdrv ) {
    case 0:
    default:
        break;
    }

    SYS_FS_MEDIA_MANAGER_RegisterTransferHandler( (void *) diskEventHandler );
    return 0;
}

static DRESULT disk_read_aligned
(
    uint8_t pdrv,   /* Physical drive nmuber (0..) */
    uint8_t *buff,  /* Data buffer to store read data */
    uint32_t sector,/* Sector address (LBA) */
    uint32_t sector_count   /* Number of sectors to read (1..128) */
)
{
    DRESULT result = RES_ERROR;

    gSysFsDiskData[pdrv].commandStatus = SYS_FS_MEDIA_COMMAND_IN_PROGRESS;

    gSysFsDiskData[pdrv].commandHandle = SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE_INVALID;

    /* Submit the read request to media */
    gSysFsDiskData[pdrv].commandHandle = SYS_FS_MEDIA_MANAGER_SectorRead(pdrv /* DISK Number */ ,
            buff /* Destination Buffer*/,
            sector /* Source Sector */,
            sector_count /* Number of Sectors */);

    result = disk_checkCommandStatus(pdrv);

    return result;
}

/*-----------------------------------------------------------------------*/
/* Read Sector(s)                                                        */
/*-----------------------------------------------------------------------*/
DRESULT disk_read
(
    uint8_t pdrv,   /* Physical drive nmuber (0..) */
    uint8_t *buff,  /* Data buffer to store read data */
    uint32_t sector,/* Sector address (LBA) */
    uint32_t count   /* Number of sectors to read (1..128) */
)
{
    DRESULT result = RES_ERROR;

    uint32_t i = 0;
    uint32_t sector_aligned_index = 0;
    uint8_t (*sector_ptr)[SYS_FS_FAT_MAX_SS] = (uint8_t (*)[])buff;

    /* Use Aligned Buffer if input buffer is in Cacheable address space and
     * is not aligned to cache line size */
    if ((IS_KVA0((uint8_t *)buff) == true) && (((uint32_t)buff & CACHE_ALIGN_CHECK) != 0))
    {
        /* For unaligned buffers, if count is > 2, then always read the first sector into the internal aligned buffer since the starting address of app buffer is unaligned.
         * After this, find the first 512 byte aligned address in the app buffer and copy the remaining (count-1) sectors into the app buffer directly.
         * After this, move the count-1 sectors in app buffer to the end (i.e. start of 1st sector) in app buffer.
         * Finally, copy the first sector from internal aligned buffer to app buffer.
         * For unaligned buffers, if count is < 2, then directly use the internal aligned buffer and then copy it to app buffer as there is no gain in following the above logic.
        */
        if (count > 2)
        {
            /* Read first sector from media into internal aligned buffer */
            result = disk_read_aligned(pdrv, gSysFsDiskData[pdrv].alignedBuffer, sector, 1);

            if (result == RES_OK)
            {
                /* Find the first sector aligned address in the application buffer and read (count - 1) sectors into the aligned application buffer directly */

                sector_aligned_index = SYS_FS_FAT_MAX_SS - ((uint32_t)buff & (SYS_FS_FAT_MAX_SS - 1));

                result = disk_read_aligned(pdrv, &buff[sector_aligned_index], (sector + 1), (count - 1));

                if (result == RES_OK)
                {
                    /* Move (count - 1) sectors to the end (i.e. start of 1st sector) in the application buffer */
                    memmove(&sector_ptr[1], &buff[sector_aligned_index], (count - 1)*SYS_FS_FAT_MAX_SS);

                    /* Copy the first sector from the internal aligned buffer to the start of the application buffer */
                    memcpy(&sector_ptr[0], gSysFsDiskData[pdrv].alignedBuffer, SYS_FS_FAT_MAX_SS);
                }
            }
        }
        else
        {
            for (i = 0; i < count; i++)
            {
                result = disk_read_aligned(pdrv, gSysFsDiskData[pdrv].alignedBuffer, (sector + i), 1);

                if (result == RES_OK)
                {
                    /* Copy the read data from the internal aligned buffer to the start of the application buffer */
                    memcpy(&sector_ptr[i], gSysFsDiskData[pdrv].alignedBuffer, SYS_FS_FAT_MAX_SS);
                }
                else
                {
                    break;
                }
            }
        }
    }
    else
    {
        result = disk_read_aligned(pdrv, buff, sector, count);
    }

    return result;
}

/*-----------------------------------------------------------------------*/
/* Write Sector(s)                                                       */
/*-----------------------------------------------------------------------*/

#if _USE_WRITE
DRESULT disk_write
(
    uint8_t pdrv,       /* Physical drive nmuber (0..) */
    const uint8_t *buff,/* Data to be written */
    uint32_t sector,    /* Sector address (LBA) */
    uint32_t count       /* Number of sectors to write (1..128) */
)
{
    if (gDiskFormatTracking) {
        gDiskFormatSectorsWritten += count;
    }

    TickType_t writeStart = xTaskGetTickCount();
    DRESULT result = RES_ERROR;

    uint32_t bytesToTransfer    = 0;
    uint32_t currentXferLen     = 0;
    uint32_t sectorXferCntr     = 0;

    bool alignedCopy = false;

    /* Use Aligned Buffer if input buffer is in Cacheable address space and
     * is not aligned to cache line size */
    if ((IS_KVA0((uint8_t *)buff) == true) && (((uint32_t)buff & CACHE_ALIGN_CHECK) != 0))
    {
        alignedCopy = true;
        /* When aligned buffer is used the total number of sectors will be divided by the aligned
         * buffer size and will be sent to drivers in iterations.
         * As the total sectors are now divided into chunks it may effect the overall throughput.
         * Increasing the length of the buffer will increase the throughput but consume more RAM memory.
        */

        bytesToTransfer = (count * SYS_FS_FAT_MAX_SS);

        while (bytesToTransfer > 0)
        {
            /* Calculate the number of sectors to be transferred with current request */
            if (bytesToTransfer > SYS_FS_FAT_ALIGNED_BUFFER_LEN)
            {
                sectorXferCntr  = (SYS_FS_FAT_ALIGNED_BUFFER_LEN / SYS_FS_FAT_MAX_SS);
                currentXferLen  = SYS_FS_FAT_ALIGNED_BUFFER_LEN;
            }
            else
            {
                sectorXferCntr  = (bytesToTransfer / SYS_FS_FAT_MAX_SS);
                currentXferLen  = bytesToTransfer;
            }

            gSysFsDiskData[pdrv].commandStatus = SYS_FS_MEDIA_COMMAND_IN_PROGRESS;

            gSysFsDiskData[pdrv].commandHandle = SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE_INVALID;

            /* Copy the actual buffer data into aligned buffer */
            memcpy(gSysFsDiskData[pdrv].alignedBuffer, buff, currentXferLen);

            /* Submit the write request to media */
            gSysFsDiskData[pdrv].commandHandle = SYS_FS_MEDIA_MANAGER_SectorWrite(pdrv /* DISK Number */ ,
                    sector /* Destination Sector*/,
                    gSysFsDiskData[pdrv].alignedBuffer /* Source Buffer */,
                    sectorXferCntr /* Number of Sectors */);

            result = disk_checkCommandStatus(pdrv);

            if (result != RES_OK)
            {
                break;
            }

            bytesToTransfer -= currentXferLen;
            buff            += currentXferLen;
            sector          += sectorXferCntr;
        }
    }
    else
    {
        /* #1234: with CRC on, split the write into requests of at most
         * DISKIO_CRC_WRITE_MAX_SECTORS so the bus is free between them; see
         * the define. pdrv 0 is the only medium (SYS_FS_MEDIA_NUMBER) and is
         * SD driver instance DRV_SDSPI_INDEX_0. crcEnabled is what the card
         * runs with, written only by the SD task, which is also the task
         * running this write. A failed request ends the write, as in the
         * aligned-copy path; the sectors before it stay written. */
        bool crcOn = false;
        if (pdrv == 0U)
        {
            DRV_SDSPI_GetCrcStats(DRV_SDSPI_INDEX_0, &crcOn, NULL);
        }
        const uint32_t maxPerRequest = crcOn ? DISKIO_CRC_WRITE_MAX_SECTORS : count;
        const uint8_t *src = buff;
        uint32_t lba = sector;
        uint32_t remaining = count;

        /* count is 1..128 (FatFs), so the loop runs at least once */
        while (remaining > 0U)
        {
            const uint32_t nSectors = (remaining > maxPerRequest) ? maxPerRequest : remaining;

            gSysFsDiskData[pdrv].commandStatus = SYS_FS_MEDIA_COMMAND_IN_PROGRESS;

            gSysFsDiskData[pdrv].commandHandle = SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE_INVALID;

            /* Submit the write request to media */
            gSysFsDiskData[pdrv].commandHandle = SYS_FS_MEDIA_MANAGER_SectorWrite(pdrv /* DISK Number */ ,
                    lba /* Destination Sector*/,
                    (uint8_t *)src /* Source Buffer */,
                    nSectors /* Number of Sectors */);

            result = disk_checkCommandStatus(pdrv);

            if (result != RES_OK)
            {
                break;
            }

            remaining -= nSectors;
            src       += nSectors * SYS_FS_FAT_MAX_SS;
            lba       += nSectors;

            /* The SD task outranks WifiTask and the WINC task, and
             * disk_checkCommandStatus polls without blocking, so the next
             * request would take the bus again before either could run. A
             * tick's sleep lets them in. Only CRC-on writes get here with
             * sectors left: with CRC off one request carries them all. */
            if (remaining > 0U)
            {
                vTaskDelay(1);
            }
        }
    }

    /* Track write metrics via sd_card_manager hook */
    sd_card_manager_TrackWrite(count, (result == RES_OK),
        pdTICKS_TO_MS(xTaskGetTickCount() - writeStart), alignedCopy);

    return result;
}
#endif


/*-----------------------------------------------------------------------*/
/* Miscellaneous Functions                                               */
/*-----------------------------------------------------------------------*/

#if _USE_IOCTL
DRESULT disk_ioctl (
        uint8_t pdrv,       /* Physical drive nmuber (0..) */
        uint8_t cmd,        /* Control code */
        void *buff      /* Buffer to send/receive control data */
        )
{
    if (cmd == GET_SECTOR_COUNT)
    {
        uint32_t numSectors = 0;
        uint32_t mediaBlockSize = 0;
        uint32_t numBlocksPerSector = 1;
        SYS_FS_MEDIA_GEOMETRY *mediaGeometry = NULL;

        mediaGeometry = SYS_FS_MEDIA_MANAGER_GetMediaGeometry (pdrv);
        if (mediaGeometry == NULL)
        {
            return RES_ERROR;
        }
        mediaBlockSize = mediaGeometry->geometryTable[0].blockSize;

        if (mediaBlockSize < SYS_FS_FAT_MAX_SS)
        {
            /* Perform block to sector translation */
            numBlocksPerSector = (SYS_FS_FAT_MAX_SS / mediaBlockSize);
        }

        numSectors = mediaGeometry->geometryTable[0].numBlocks / numBlocksPerSector;

        *(uint32_t *)buff = numSectors;
    }

    return RES_OK;
}
#endif

/****************************************************************************
 * The get_fattime function is used to know the present time, which is used by
 * FAT FS code. The present time should ideally be updated by a Real time clock
 * hardware module. Since this module is not integrated with Harmony FS framework,
 * a fixed time is set as given by the implementation of the function below.

 * This Function is implemented as WEAK so that it can be overriden with
 * implementation to get time from RTC and populate the SYS_FS_TIME structure.
 */
__WEAK DWORD get_fattime(void)
{
    /* RTC should return time here */
    /* For now, just a value */
    SYS_FS_TIME time;
    time.packedTime = 0;

    // All FAT FS times are calculated based on 0 = 1980
    time.discreteTime.year = (2013 - 1980); // year is 2013
    time.discreteTime.month = 8;    // August
    time.discreteTime.day = 9;     // 9th date
    time.discreteTime.hour = 15;    // 3pm afternoon
    time.discreteTime.minute = 06;  // 06 min
    time.discreteTime.second = 00;  // 00 sec

    return (time.packedTime);
}
