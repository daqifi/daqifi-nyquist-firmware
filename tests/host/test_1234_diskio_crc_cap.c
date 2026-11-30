/* #1234: with CRC on (SYST:STOR:SD:PROTect 1) disk_write submits at most
 * DISKIO_CRC_WRITE_MAX_SECTORS (4) sectors per media-manager request.
 *
 * The SD driver holds the shared SPI bus for a whole request, and with CRC on
 * it writes every block as its own CMD24, so a 128-sector request held the bus
 * 1.0-2.3 s on the bench, past the WINC driver's ~100 ms add-retry budget.
 * This compiles the REAL diskio.c against stubs/diskio_1234/ and records every
 * SYS_FS_MEDIA_MANAGER_SectorWrite request, so it fails on the uncapped code
 * (one request of 128 sectors with CRC on) and pins that CRC off (PROTect 0,
 * one CMD25) is NOT capped. Between CRC-on requests disk_write sleeps a tick:
 * the SD task outranks both WiFi tasks and polls the driver without
 * blocking, so without it they never run in the gaps. The fakes log requests
 * and sleeps in one sequence so the test can check where each sleep falls.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "test_framework.h"
#include "diskio.h"
#include "system/fs/sys_fs_media_manager.h"
#include "task.h"
#include "services/sd_card_services/sd_card_manager.h"
#include "driver/sdspi/drv_sdspi.h"

/* ---- fakes behind the stubs ------------------------------------------ */

bool g_stub_is_kva0 = false;

#define MAX_REQ 256
typedef struct { uint32_t lba; const uint8_t *buf; uint32_t n; } Req;
static Req      g_req[MAX_REQ];
static unsigned g_nreq;
static int      g_fail_at;          /* 0-based request index to fail, -1 none */
static bool     g_crc_on;
static unsigned g_crc_queries;
static uintptr_t g_crc_object;
static unsigned g_track_calls;
static uint32_t g_track_sectors;
static bool     g_track_ok;
static bool     g_track_aligned;
static uint8_t  g_last_copy[SYS_FS_FAT_ALIGNED_BUFFER_LEN];
/* 'W' per SectorWrite, 'D' per vTaskDelay, in call order */
static char     g_seq[2 * MAX_REQ + 1];
static unsigned g_nseq;
static unsigned g_delay_ticks_bad;  /* delays of anything but 1 tick */

static void seq_add(char c) { if (g_nseq < sizeof g_seq - 1U) { g_seq[g_nseq++] = c; g_seq[g_nseq] = 0; } }

void diskEventHandler(SYS_FS_MEDIA_BLOCK_EVENT event,
                      SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE commandHandle,
                      uintptr_t context);

static void reset(bool crcOn, bool kva0)
{
    memset(g_req, 0, sizeof g_req);
    g_nreq = 0; g_fail_at = -1; g_crc_on = crcOn; g_crc_queries = 0;
    g_crc_object = 99; g_track_calls = 0; g_track_sectors = 0;
    g_track_ok = false; g_track_aligned = false; g_stub_is_kva0 = kva0;
    memset(g_seq, 0, sizeof g_seq); g_nseq = 0; g_delay_ticks_bad = 0;
}

/* "WDWD...W": n requests with one sleep between each pair */
static bool seq_interleaved(unsigned n)
{
    if (g_nseq != 2U * n - 1U) { return false; }
    for (unsigned i = 0; i < g_nseq; i++) {
        if (g_seq[i] != ((i % 2U) ? 'D' : 'W')) { return false; }
    }
    return true;
}

SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE SYS_FS_MEDIA_MANAGER_SectorWrite(uint16_t diskNo,
        uint32_t sector, uint8_t *buffer, uint32_t noSectors)
{
    (void)diskNo;
    if (g_nreq < MAX_REQ) {
        g_req[g_nreq].lba = sector;
        g_req[g_nreq].buf = buffer;
        g_req[g_nreq].n = noSectors;
    }
    if (noSectors * SYS_FS_FAT_MAX_SS <= sizeof g_last_copy) {
        memcpy(g_last_copy, buffer, noSectors * SYS_FS_FAT_MAX_SS);
    }
    g_nreq++;
    seq_add('W');
    return (SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE)g_nreq;
}

/* disk_checkCommandStatus spins on this until the status leaves IN_PROGRESS;
 * complete (or fail) the latest request on the first call. */
void SYS_FS_MEDIA_MANAGER_TransferTask(uint8_t diskNo)
{
    const bool fail = (g_fail_at >= 0) && ((int)g_nreq - 1 == g_fail_at);
    diskEventHandler(fail ? SYS_FS_MEDIA_EVENT_BLOCK_COMMAND_ERROR
                          : SYS_FS_MEDIA_EVENT_BLOCK_COMMAND_COMPLETE,
                     (SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE)g_nreq, diskNo);
}

SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE SYS_FS_MEDIA_MANAGER_SectorRead(uint16_t diskNo,
        uint8_t *buffer, uint32_t sector, uint32_t noSectors)
{
    (void)diskNo; (void)buffer; (void)sector; (void)noSectors;
    return SYS_FS_MEDIA_BLOCK_COMMAND_HANDLE_INVALID;
}
void SYS_FS_MEDIA_MANAGER_RegisterTransferHandler(const void *eventHandler) { (void)eventHandler; }
SYS_FS_MEDIA_GEOMETRY *SYS_FS_MEDIA_MANAGER_GetMediaGeometry(uint16_t diskNum) { (void)diskNum; return NULL; }
TickType_t xTaskGetTickCount(void) { return 0; }
void vTaskDelay(TickType_t ticks) { if (ticks != 1U) { g_delay_ticks_bad++; } seq_add('D'); }

void sd_card_manager_TrackWrite(uint32_t sectors, bool ok, uint32_t ms, bool alignedCopy)
{
    (void)ms;
    g_track_calls++; g_track_sectors = sectors; g_track_ok = ok; g_track_aligned = alignedCopy;
}

void DRV_SDSPI_GetCrcStats(SYS_MODULE_OBJ object, bool *crcEnabled, uint32_t *resyncs)
{
    g_crc_queries++;
    g_crc_object = object;
    if (crcEnabled != NULL) { *crcEnabled = g_crc_on; }
    if (resyncs != NULL) { *resyncs = 0; }
}

/* ---- data ------------------------------------------------------------- */

#define SECTORS 128U
static uint8_t g_buf[SECTORS * SYS_FS_FAT_MAX_SS + 16] __attribute__((aligned(16)));

static void fill(void)
{
    for (size_t i = 0; i < sizeof g_buf; i++) { g_buf[i] = (uint8_t)(i * 7U + 3U); }
}

/* Every request is contiguous with the one before: LBA, buffer offset and
 * sector count add up, and together they cover exactly [lba0, lba0+count). */
static bool requests_tile(uint32_t lba0, const uint8_t *buf0, uint32_t count)
{
    uint32_t lba = lba0, total = 0;
    const uint8_t *p = buf0;
    for (unsigned i = 0; i < g_nreq; i++) {
        if (g_req[i].lba != lba || g_req[i].buf != p || g_req[i].n == 0U) { return false; }
        lba += g_req[i].n; p += g_req[i].n * SYS_FS_FAT_MAX_SS; total += g_req[i].n;
    }
    return total == count;
}

/* ---- tests ------------------------------------------------------------ */

TEST(crc_on_128_sectors_go_out_as_32_requests_of_4)
{
    reset(true, false); fill();
    ASSERT_EQ(disk_write(0, g_buf, 1000, SECTORS), RES_OK);
    ASSERT_EQ(g_nreq, 32U);
    for (unsigned i = 0; i < g_nreq && i < MAX_REQ; i++) { ASSERT_EQ(g_req[i].n, 4U); }
    ASSERT_TRUE(requests_tile(1000, g_buf, SECTORS));
    ASSERT_EQ(g_crc_object, (uintptr_t)0);      /* DRV_SDSPI_INDEX_0 */
}

TEST(crc_on_sleeps_one_tick_between_requests_never_after_the_last)
{
    reset(true, false); fill();
    ASSERT_EQ(disk_write(0, g_buf, 1000, SECTORS), RES_OK);
    ASSERT_TRUE(seq_interleaved(32U));
    ASSERT_EQ(g_delay_ticks_bad, 0U);
}

TEST(crc_off_never_sleeps)
{
    reset(false, false); fill();
    ASSERT_EQ(disk_write(0, g_buf, 1000, SECTORS), RES_OK);
    ASSERT_TRUE(seq_interleaved(1U));
}

TEST(crc_off_is_one_request_unchanged)
{
    reset(false, false); fill();
    ASSERT_EQ(disk_write(0, g_buf, 1000, SECTORS), RES_OK);
    ASSERT_EQ(g_nreq, 1U);
    ASSERT_EQ(g_req[0].n, SECTORS);
    ASSERT_TRUE(requests_tile(1000, g_buf, SECTORS));
}

TEST(crc_on_remainder_is_its_own_short_request)
{
    reset(true, false); fill();
    ASSERT_EQ(disk_write(0, g_buf, 7, 6), RES_OK);
    ASSERT_EQ(g_nreq, 2U);
    ASSERT_EQ(g_req[0].n, 4U);
    ASSERT_EQ(g_req[1].n, 2U);
    ASSERT_TRUE(requests_tile(7, g_buf, 6));
}

TEST(crc_on_single_sector_is_one_request)
{
    reset(true, false); fill();
    ASSERT_EQ(disk_write(0, g_buf, 42, 1), RES_OK);
    ASSERT_EQ(g_nreq, 1U);
    ASSERT_EQ(g_req[0].n, 1U);
    ASSERT_EQ(g_req[0].lba, 42U);
    ASSERT_TRUE(seq_interleaved(1U));
}

TEST(crc_on_exactly_the_cap_is_one_request)
{
    reset(true, false); fill();
    ASSERT_EQ(disk_write(0, g_buf, 8, 4), RES_OK);
    ASSERT_EQ(g_nreq, 1U);
    ASSERT_EQ(g_req[0].n, 4U);
}

TEST(crc_on_failed_request_ends_the_write)
{
    reset(true, false); fill();
    g_fail_at = 2;                         /* the third request fails */
    ASSERT_EQ(disk_write(0, g_buf, 1000, SECTORS), RES_ERROR);
    ASSERT_EQ(g_nreq, 3U);                 /* nothing submitted after it */
    ASSERT_TRUE(seq_interleaved(3U));      /* no sleep after the failure */
    ASSERT_TRUE(requests_tile(1000, g_buf, 12));
    ASSERT_EQ(g_track_calls, 1U);          /* metrics once per disk_write */
    ASSERT_EQ(g_track_sectors, SECTORS);
    ASSERT_FALSE(g_track_ok);
}

TEST(crc_on_metrics_once_per_call_with_the_full_count)
{
    reset(true, false); fill();
    ASSERT_EQ(disk_write(0, g_buf, 0, SECTORS), RES_OK);
    ASSERT_EQ(g_track_calls, 1U);
    ASSERT_EQ(g_track_sectors, SECTORS);
    ASSERT_TRUE(g_track_ok);
    ASSERT_FALSE(g_track_aligned);
}

/* The aligned-copy path (unaligned KSEG0 buffer) already submitted 2048 B
 * (4 sectors) per request before #1234; pin that it still does in both modes
 * and that its data reaches the media manager. */
TEST(aligned_copy_path_unchanged_in_both_modes)
{
    for (int crc = 0; crc <= 1; crc++) {
        reset(crc != 0, true); fill();
        const uint8_t *src = g_buf + 4;    /* not cache-line aligned */
        ASSERT_EQ(disk_write(0, src, 500, 10), RES_OK);
        ASSERT_EQ(g_nreq, 3U);
        ASSERT_EQ(g_req[0].n, 4U);
        ASSERT_EQ(g_req[1].n, 4U);
        ASSERT_EQ(g_req[2].n, 2U);
        ASSERT_EQ(g_req[0].lba, 500U);
        ASSERT_EQ(g_req[2].lba, 508U);
        ASSERT_BYTES(g_last_copy, src + 8 * SYS_FS_FAT_MAX_SS, 2 * SYS_FS_FAT_MAX_SS);
        ASSERT_TRUE(g_track_aligned);
    }
}

int main(void)
{
    printf("test_1234_diskio_crc_cap\n");
    RUN(crc_on_128_sectors_go_out_as_32_requests_of_4);
    RUN(crc_on_sleeps_one_tick_between_requests_never_after_the_last);
    RUN(crc_off_never_sleeps);
    RUN(crc_off_is_one_request_unchanged);
    RUN(crc_on_remainder_is_its_own_short_request);
    RUN(crc_on_single_sector_is_one_request);
    RUN(crc_on_exactly_the_cap_is_one_request);
    RUN(crc_on_failed_request_ends_the_write);
    RUN(crc_on_metrics_once_per_call_with_the_full_count);
    RUN(aligned_copy_path_unchanged_in_both_modes);
    return TEST_SUMMARY();
}
