/* #1337 (g): the streaming-pool re-partition guard, sd_card_manager_BufferOpInFlight().
 *
 * The Makefile splices the REAL function -- from its signature through the
 * next column-0 '}' of sd_card_manager.c -- between this head and
 * test_1337_buffer_op_in_flight.tail.c, so the code under test is never
 * hand-typed. sd_card_manager.c is not includable on a host (FreeRTOS,
 * Harmony's SYS_FS, the whole SD state machine); the function reads only the
 * two things stood in for here: the SD manager's settings pointer (its mode)
 * and the SD driver's "aborted transfer still pending" query.
 *
 * What it pins: while an aborted SD transfer is pending in the SPI driver, the
 * guard says "in flight" in EVERY mode, so both of its callers
 * (SCPI_StartStreaming, PrepareStreamingBuffers) refuse a re-partition at once
 * with an error, and keep refusing for as long as it stays pending, including
 * forever. They never wait, so the SCPI task is never blocked. */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "test_framework.h"

typedef uintptr_t SYS_MODULE_OBJ;
#define DRV_SDSPI_INDEX_0 0

typedef enum
{
    SD_CARD_MANAGER_MODE_NONE,
    SD_CARD_MANAGER_MODE_READ,
    SD_CARD_MANAGER_MODE_WRITE,
    SD_CARD_MANAGER_MODE_LIST_DIRECTORY,
    SD_CARD_MANAGER_MODE_DELETE_FILE,
    SD_CARD_MANAGER_MODE_FORMAT,
    SD_CARD_MANAGER_MODE_GET_SPACE,
    SD_CARD_MANAGER_MODE_COMPUTE_CRC,
    SD_CARD_MANAGER_MODE_COUNT_
} SD_CARD_MANAGER_MODE;

typedef struct
{
    SD_CARD_MANAGER_MODE mode;
} sd_card_manager_settings_t;

static sd_card_manager_settings_t gSettings;
static sd_card_manager_settings_t* gpSDCardSettings;

/* The driver query, as the SD driver answers it: a scan of its aborted-transfer
 * ring against DRV_SPI. The test drives the answer and counts the calls. */
static bool gAbortPending;
static unsigned gPendingQueries;
static SYS_MODULE_OBJ gQueriedObject = 99U;
bool DRV_SDSPI_AbortedXferIsPending(SYS_MODULE_OBJ object)
{
    gPendingQueries++;
    gQueriedObject = object;
    return gAbortPending;
}

/* ---- the real function follows (spliced by the Makefile) ---- */
