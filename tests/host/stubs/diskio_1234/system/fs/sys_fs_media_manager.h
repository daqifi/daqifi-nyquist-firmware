/* Host stub for the Harmony media manager, for test_1234_diskio_crc_cap.c. */
#ifndef STUB_SYS_FS_MEDIA_MANAGER_H
#define STUB_SYS_FS_MEDIA_MANAGER_H
#include <stdint.h>
#include <stdbool.h>

#define SYS_FS_MEDIA_NUMBER            (1U)
#define SYS_FS_FAT_MAX_SS              512U
#define SYS_FS_FAT_ALIGNED_BUFFER_LEN  2048   /* configuration.h */
#define CACHE_LINE_SIZE                16U
#define CACHE_ALIGN                    __attribute__((aligned(16)))
#define __ALIGNED(x)                   __attribute__((aligned(x)))
#define __WEAK                         __attribute__((weak))

typedef uintptr_t SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE;
#define SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE_INVALID ((SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE)(-1))

typedef enum {
    SYS_FS_MEDIA_COMMAND_UNKNOWN = -1,
    SYS_FS_MEDIA_COMMAND_COMPLETED = 0,
    SYS_FS_MEDIA_COMMAND_QUEUED = 1,
    SYS_FS_MEDIA_COMMAND_IN_PROGRESS = 2,
} SYS_FS_MEDIA_COMMAND_STATUS;

typedef enum {
    SYS_FS_MEDIA_EVENT_BLOCK_COMMAND_COMPLETE,
    SYS_FS_MEDIA_EVENT_BLOCK_COMMAND_ERROR,
} SYS_FS_MEDIA_BLOCK_EVENT;

typedef void (*SYS_FS_MEDIA_EVENT_HANDLER)(SYS_FS_MEDIA_BLOCK_EVENT event,
        SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE commandHandle, uintptr_t context);

typedef struct { uint32_t blockSize; uint32_t numBlocks; } SYS_FS_MEDIA_REGION_GEOMETRY;
typedef struct { SYS_FS_MEDIA_REGION_GEOMETRY *geometryTable; } SYS_FS_MEDIA_GEOMETRY;

typedef union {
    struct {
        unsigned second : 5; unsigned minute : 6; unsigned hour : 5;
        unsigned day : 5; unsigned month : 4; unsigned year : 7;
    } discreteTime;
    uint32_t packedTime;
} SYS_FS_TIME;

SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE SYS_FS_MEDIA_MANAGER_SectorWrite(uint16_t diskNo,
        uint32_t sector, uint8_t *buffer, uint32_t noSectors);
SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE SYS_FS_MEDIA_MANAGER_SectorRead(uint16_t diskNo,
        uint8_t *buffer, uint32_t sector, uint32_t noSectors);
void SYS_FS_MEDIA_MANAGER_TransferTask(uint8_t diskNo);
void SYS_FS_MEDIA_MANAGER_RegisterTransferHandler(const void *eventHandler);
SYS_FS_MEDIA_GEOMETRY *SYS_FS_MEDIA_MANAGER_GetMediaGeometry(uint16_t diskNum);
#endif
