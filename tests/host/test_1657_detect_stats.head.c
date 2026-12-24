/* #1657: the SD driver's card-detect poll diagnostics.
 *
 * The Makefile splices the REAL lDRV_SDSPI_DetectPollDone(),
 * lDRV_SDSPI_DetectCmdErrorKind() and DRV_SDSPI_GetDetectStats() -- each from
 * its signature through the next column-0 '}' of drv_sdspi.c -- between this
 * head and test_1657_detect_stats.tail.c, so the code under test is never
 * hand-typed. drv_sdspi.c is not includable on a host (Harmony, the whole SD
 * state machine); the functions read only what is stood in for here: the
 * driver object's #1657 fields, its last R1, its CS-release timeout count,
 * DRV_SPI_HandoverGet and the OSAL critical section.
 *
 * What it pins: each poll is counted once at its outcome; a failure counts in
 * its kind and in fails, and fails is the sum of the four kinds; the handover
 * split counts only captured polls (an uncaptured one counts in neither split,
 * failed or not); "last bit 0" is bit 0 of the previous transfer's last byte;
 * a failed CMD10's kind comes from the per-command flags (resync failed 'W'
 * over no reply 'F' over R1 read 'T' over 'X'), never from the stale R1; the
 * ring keeps 0x00 for 'X' and 'W'; every poll is counted inside ONE critical
 * section; and both rings
 * report the most recent DRV_SDSPI_DETECT_RING_LEN entries oldest first. */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "test_framework.h"

typedef uintptr_t SYS_MODULE_OBJ;
typedef uintptr_t DRV_HANDLE;
#define DRV_SDSPI_INSTANCES_NUMBER 1U
#define DRV_SDSPI_INDEX_0 0

typedef int OSAL_CRITSECT_DATA_TYPE;
#define OSAL_CRIT_TYPE_HIGH 1
static int gCritDepth, gCritEntries;
static OSAL_CRITSECT_DATA_TYPE OSAL_CRIT_Enter(int t) { (void)t; gCritDepth++; gCritEntries++; return 0; }
static void OSAL_CRIT_Leave(int t, OSAL_CRITSECT_DATA_TYPE s) { (void)t; (void)s; gCritDepth--; }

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

typedef struct { struct { uint8_t byte; } response1; } RESP;
/* The command states the kind helpers name, and two they do not. */
typedef enum
{
    DRV_SDSPI_CMD_FRAME_PACKET = 0,
    DRV_SDSPI_CMD_CONFIRM_COMPLETE,
    DRV_SDSPI_CMD_EXEC_IS_COMPLETE,
    DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR,
    DRV_SDSPI_CMD_RESYNC_START,
    DRV_SDSPI_CMD_RESYNC_FLUSH,
    DRV_SDSPI_CMD_RESYNC_BUSY_CHECK,
    DRV_SDSPI_CMD_RESYNC_STOP,
    DRV_SDSPI_CMD_EXEC_ERROR
} DRV_SDSPI_CMD_STATE_STUB;
typedef struct
{
    DRV_HANDLE spiDrvHandle;
    DRV_SDSPI_CMD_STATE_STUB cmdState;
    RESP       cmdResponse;
    bool       cmdNoReply;
    bool       cmdR1Read;
    bool       cmdResyncFail;
    bool       detXferAccepted;
    uint32_t   csTrailTimeouts;
    uint32_t   detPolls, detFails, detFailR1, detFailNoReply, detFailCmd, detFailCid;
    uint32_t   detPollsAfterOther, detFailsAfterOther, detPollsLastBit0, detFailsLastBit0;
    uint32_t   detPollsUncaptured, detRingSeq;
    uint8_t    detRingKind[DRV_SDSPI_DETECT_RING_LEN];
    uint8_t    detRingR1[DRV_SDSPI_DETECT_RING_LEN];
    uint32_t   wrR1Seq;
    uint8_t    wrR1Ring[DRV_SDSPI_DETECT_RING_LEN];
} DRV_SDSPI_OBJ;
static DRV_SDSPI_OBJ gDrvSDSPIObj[DRV_SDSPI_INSTANCES_NUMBER];

/* DRV_SPI_HandoverGet stand-in: what the next poll's first transfer followed. */
static bool gHoValid, gHoOther;
static uint8_t gHoLastTx;
static DRV_HANDLE gHoAskedFor;
static bool DRV_SPI_HandoverGet(const DRV_HANDLE h, bool* const other, uint8_t* const lastTx)
{
    gHoAskedFor = h;
    if (!gHoValid) { return false; }
    *other = gHoOther;
    *lastTx = gHoLastTx;
    return true;
}

/* ---- the real functions follow (spliced by the Makefile) ---- */
