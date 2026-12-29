/* #1337: SYSTem:DIAGnostic:SPIBus:STATs? worst-case reply length.
 *
 * The Makefile splices the REAL budget block and handler from SCPIInterface.c
 * -- from the "#1234: longest SYSTem:DIAGnostic:SPIBus:STATs? reply" comment
 * through SCPI_DiagSpiBusStatsGet's closing brace, so SPIBUS_STATS_MAX_LEN,
 * SPIBUS_STATS_SNAP_OFFSET, their _Static_asserts and every snprintf are the
 * shipped ones -- between this head and the tail. It also prepends the three
 * ring-length #defines read from the real driver headers.
 *
 * Every counter below answers 4294967295 (10 digits), the lock holder
 * 0xFFFFFFFF, and every ring is full. The tail requires each reply to be
 * EXACTLY its budget - 1 characters: the default view SPIBUS_STATS_MAX_LEN,
 * and #1657's SD view (STATs? 1) SPIBUS_SDDET_MAX_LEN. A field added without
 * recomputing a budget fails here (longer than budgeted is refused by the
 * handler with an error, so the tail sees no reply at all), and a budget left
 * larger than the reply fails too.
 *
 * #1657 (audit on #1687): the SD view is its own reply because appended to the
 * default one it reached 1549 B, past the smallest WiFi write ring (1400 B),
 * and a TCP write is all or nothing. The tail pins that the default reply is
 * unchanged in length and ends where it always did. */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "test_framework.h"

#define U32MAX 0xFFFFFFFFUL

typedef struct { size_t output_count; } scpi_t;
#include "../../firmware/src/services/SCPI/ScpiBoundedWrite.h"   /* the real decision */
typedef enum { SCPI_RES_ERR = -1, SCPI_RES_OK = 1 } scpi_result_t;
#define SCPI_ERROR_EXECUTION_ERROR (-200)
#define SCPI_ERROR_ILLEGAL_PARAMETER_VALUE (-224)
/* SCPI_OptionalParamInt32 stand-in (SCPIInterface.h): each test sets what the
 * query's optional view parameter looked like. */
typedef enum { SCPI_OPT_ABSENT = 0, SCPI_OPT_PRESENT, SCPI_OPT_BAD } SCPI_OptionalParam;
static SCPI_OptionalParam gOpt = SCPI_OPT_ABSENT;
static int32_t gOptValue;
static SCPI_OptionalParam SCPI_OptionalParamInt32(scpi_t* c, int32_t* v)
{
    (void)c;
    if (gOpt == SCPI_OPT_PRESENT) { *v = gOptValue; }
    return gOpt;
}
#define SCPI_RESPONSE_BUF_SIZE 2048U
#define portTICK_PERIOD_MS 1U
#define DRV_SDSPI_INDEX_0 0
typedef uintptr_t SYS_MODULE_OBJ;

static int gLogE;
#define LOG_E(...) (gLogE++)

static uint8_t gBuf[SCPI_RESPONSE_BUF_SIZE] __attribute__((aligned(8)));
static int gTaken;
static uint8_t* SCPI_ResponseBuf_Take(void) { gTaken++; return gBuf; }
static void SCPI_ResponseBuf_Give(void) { gTaken--; }

static char gReply[4096];
static int gReplies;
/* What libscpi's SCPI_ResultText returns: the bytes the transport accepted,
 * a ',' delimiter first when an earlier result is in this message, then the
 * quoted text (no quote inside these replies), each a write of its own.
 * gRefused models an all or nothing TCP write refusing one of them whole
 * (#1689): REFUSE_BODY with both quotes taken, REFUSE_CLOSE with only the
 * closing quote refused. */
enum { REFUSE_NONE = 0, REFUSE_BODY, REFUSE_CLOSE };
static int gRefused;
static size_t SCPI_ResultText(scpi_t* c, const char* s)
{
    size_t n = (c->output_count > 0U) ? 1U : 0U;
    gReplies++;
    snprintf(gReply, sizeof gReply, "%s", (gRefused == REFUSE_BODY) ? "" : s);
    n += 1U;                                        /* opening quote */
    n += (gRefused == REFUSE_BODY) ? 0U : strlen(s);
    n += (gRefused == REFUSE_CLOSE) ? 0U : 1U;      /* closing quote */
    c->output_count++;
    return n;
}
static int gErrors;
static void SCPI_ErrorPush(scpi_t* c, int e) { (void)c; (void)e; gErrors++; }

void DRV_SPI_GetRejectCounters(uint32_t* stale, uint32_t* exclusive, uint32_t* lockFail,
                               uint32_t* queueFull)
{
    *stale = U32MAX; *exclusive = U32MAX; *lockFail = U32MAX; *queueFull = U32MAX;
}
uint32_t nm_spi_rsp_state_errors(void) { return U32MAX; }
static void SpiBusHealth_GetExclusive(bool* held, uint32_t* holder, uint32_t* depth)
{
    *held = true; *holder = U32MAX; *depth = U32MAX;
}
static bool app_SDCard_HoldsSpiBus(void) { return true; }
static uint32_t app_SDCard_BusRecoveryCount(void) { return U32MAX; }
static uint32_t app_SDCard_BusHoldMaxMs(void) { return U32MAX; }
static uint32_t xTaskGetTickCount(void) { return U32MAX; }

typedef struct
{
    uint32_t tx, rx, lastMs, retryMax, ringCount;
    uint32_t ringMs[WDRV_WINC_SPI_EXH_RING_LEN];
} WDRV_WINC_SPI_EXHAUST_STATS;
static void WDRV_WINC_SPI_GetExhaustStats(WDRV_WINC_SPI_EXHAUST_STATS* const o)
{
    o->tx = o->rx = o->lastMs = o->retryMax = U32MAX;
    o->ringCount = WDRV_WINC_SPI_EXH_RING_LEN;
    for (unsigned i = 0U; i < WDRV_WINC_SPI_EXH_RING_LEN; i++) o->ringMs[i] = U32MAX;
}
typedef struct { uint32_t startMs, durMs; } DRV_SPI_HOLD_REC;
typedef struct
{
    uint32_t longHolds, longHoldMaxMs, heldForMs, ringCount;
    DRV_SPI_HOLD_REC ring[DRV_SPI_LONG_HOLD_RING_LEN];
} DRV_SPI_LOCK_TIMING;
static void DRV_SPI_GetLockTiming(DRV_SPI_LOCK_TIMING* const o)
{
    o->longHolds = o->longHoldMaxMs = o->heldForMs = U32MAX;
    o->ringCount = DRV_SPI_LONG_HOLD_RING_LEN;
    for (unsigned i = 0U; i < DRV_SPI_LONG_HOLD_RING_LEN; i++)
    {
        o->ring[i].startMs = U32MAX;
        o->ring[i].durMs = U32MAX;
    }
}
typedef struct { uint32_t drains, drainTimeouts, dequeued, refused, lateLandings; } DRV_SDSPI_ABORT_STATS;
static void DRV_SDSPI_GetAbortStats(SYS_MODULE_OBJ o, DRV_SDSPI_ABORT_STATS* s)
{
    (void)o;
    s->drains = s->drainTimeouts = s->dequeued = s->refused = s->lateLandings = U32MAX;
}

/* #1657: every counter at 10 digits, both rings full; a kind is one character
 * and each R1 two hex digits, so any kind/R1 gives the same length. */
typedef struct
{
    uint32_t polls, fails, failR1, failNoReply, failCmd, failCid, failReleased;
    uint32_t pollsAfterOther, failsAfterOther, pollsLastBit0, failsLastBit0;
    uint32_t pollsUncaptured, csTrailTimeouts, ringCount;
    uint8_t  ringKind[DRV_SDSPI_DETECT_RING_LEN];
    uint8_t  ringR1[DRV_SDSPI_DETECT_RING_LEN];
    uint32_t wrR1Count;
    uint8_t  wrR1[DRV_SDSPI_DETECT_RING_LEN];
} DRV_SDSPI_DETECT_STATS;
static void DRV_SDSPI_GetDetectStats(SYS_MODULE_OBJ o, DRV_SDSPI_DETECT_STATS* s)
{
    (void)o;
    s->polls = s->fails = s->failR1 = s->failNoReply = s->failCmd = s->failCid = U32MAX;
    s->failReleased = U32MAX;
    s->pollsAfterOther = s->failsAfterOther = s->pollsLastBit0 = s->failsLastBit0 = U32MAX;
    s->pollsUncaptured = s->csTrailTimeouts = U32MAX;
    s->ringCount = DRV_SDSPI_DETECT_RING_LEN;
    s->wrR1Count = DRV_SDSPI_DETECT_RING_LEN;
    for (unsigned i = 0U; i < DRV_SDSPI_DETECT_RING_LEN; i++)
    {
        s->ringKind[i] = (uint8_t)'R';
        s->ringR1[i] = 0xFFU;
        s->wrR1[i] = 0x04U;
    }
}

/* ---- the real budget block and handler follow (spliced by the Makefile) ---- */
