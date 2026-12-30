/* #1801: SPACe? writes the free count its FAT scan found back to the card.
 *
 * The judge is the REAL card driver (ff.c, with the f_syncvol patch) on a RAM
 * disk, driven the way SD_CARD_MANAGER_PROCESS_STATE_GET_SPACE drives it: mount,
 * f_getfree (what SYS_FS_DriveSectorGet calls), f_syncvol(0), unmount.
 * check_1801_wiring.py pins the state machine around it: the answer is
 * published before the write-back, and the write-back's result only logs.
 *
 * Cases: a card whose FSInfo count is unknown (what a #1797 recording leaves)
 * gets exactly one write, to the FSInfo sector, and the next mount answers
 * without a scan; a valid count, or a FAT16 card, gets no write at all; a
 * write that fails leaves the answer and the card as they were. */
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include "ff.h"
#include "diskio.h"
#include "test_framework.h"

FRESULT f_syncvol(BYTE vol);   /* #1801 patch to ff.c; not in the vendored ff.h */

/* ---- RAM disk ------------------------------------------------------------ */
#define SECTORS 131072u               /* 64 MiB: FAT32 at one sector a cluster */
static uint8_t disk[SECTORS * 512u];
static FATFS fs;
static unsigned writes, reads, lastWriteSector;
static bool writeFails;
PARTITION VolToPart[FF_VOLUMES] = { { 0, 0 } };
DSTATUS disk_initialize(uint8_t d) { (void)d; return 0; }
DSTATUS disk_status(uint8_t d) { (void)d; return 0; }
DRESULT disk_read(uint8_t d, uint8_t *b, uint32_t s, uint32_t n) {
    (void)d; reads += n; memcpy(b, disk + (size_t)s * 512u, (size_t)n * 512u); return RES_OK;
}
DRESULT disk_write(uint8_t d, const uint8_t *b, uint32_t s, uint32_t n) {
    (void)d;
    writes += n;
    lastWriteSector = s;
    if (writeFails) { return RES_ERROR; }
    memcpy(disk + (size_t)s * 512u, b, (size_t)n * 512u);
    return RES_OK;
}
DRESULT disk_ioctl(uint8_t d, uint8_t c, void *b) {
    (void)d;
    if (c == GET_SECTOR_COUNT) { uint32_t v = SECTORS; memcpy(b, &v, 4); }
    if (c == GET_BLOCK_SIZE) { uint32_t v = 1u; memcpy(b, &v, 4); }
    if (c == GET_SECTOR_SIZE) { uint16_t v = 512u; memcpy(b, &v, 2); }
    return RES_OK;
}
DWORD get_fattime(void) { return 0x58000000u; }

static void must(FRESULT r, const char *what) {
    if (r != FR_OK) { printf("    card setup failed: %s -> %d\n", what, (int)r); exit(2); }
}

#define FSI_SECTOR   1u          /* FM_SFD: no partition table, FSInfo next to the VBR */
#define FSI_FREE_OFS 488u

static uint32_t fsi_free(void) {
    uint32_t v; memcpy(&v, disk + FSI_SECTOR * 512u + FSI_FREE_OFS, 4); return v;
}

/* A FAT32 card with one file on it, unmounted, its FSInfo count as given. */
static void card(BYTE fmt, BYTE au, bool unknownCount) {
    static uint8_t work[4096];
    const MKFS_PARM opt = { (BYTE)(fmt | FM_SFD), 0, 0, 0, (DWORD)au * 512u };
    memset(disk, 0, sizeof(disk));
    (void)f_mount(0, "", 0);
    must(f_mkfs("", &opt, work, sizeof(work)), "mkfs");
    must(f_mount(&fs, "", 1), "mount");
    FIL f; UINT bw; static uint8_t data[64u * 512u];
    must(f_open(&f, "a.bin", FA_WRITE | FA_CREATE_NEW), "open");
    must(f_write(&f, data, sizeof(data), &bw), "write");
    must(f_close(&f), "close");
    must(f_mount(0, "", 0), "unmount");
    if (unknownCount && fmt == FM_FAT32) {
        const uint32_t unknown = 0xFFFFFFFFu;
        memcpy(disk + FSI_SECTOR * 512u + FSI_FREE_OFS, &unknown, 4);
    }
}

/* One SPACe?, as GET_SPACE runs it: the answer, then the write-back. */
static DWORD space(FRESULT *syncResult) {
    DWORD nfree = 0u; FATFS *pfs = 0;
    must(f_mount(&fs, "0:", 1), "mount");
    must(f_getfree("0:", &nfree, &pfs), "getfree");
    *syncResult = f_syncvol(0u);
    must(f_mount(0, "0:", 0), "unmount");
    return nfree;
}

TEST(unknown_count_is_written_once_and_the_next_mount_answers_without_a_scan)
{
    card(FM_FAT32, 1u, true);
    ASSERT_EQ(fsi_free(), 0xFFFFFFFFu);
    writes = 0u;
    FRESULT r;
    const DWORD n = space(&r);
    ASSERT_EQ(r, FR_OK);
    ASSERT_EQ(writes, 1u);
    ASSERT_EQ(lastWriteSector, FSI_SECTOR);
    ASSERT_EQ(fsi_free(), (uint32_t)n);
    ASSERT_TRUE(n > 0u);

    /* The next SPACe?: the count is valid at mount, so no FAT scan (a scan of
     * this card reads every FAT sector, hundreds of them) and no write. */
    writes = 0u; reads = 0u;
    ASSERT_EQ(space(&r), n);
    ASSERT_EQ(r, FR_OK);
    ASSERT_EQ(writes, 0u);
    ASSERT_TRUE(reads <= 4u);
}

TEST(valid_count_writes_nothing)
{
    card(FM_FAT32, 1u, false);
    const uint32_t before = fsi_free();
    ASSERT_TRUE(before != 0xFFFFFFFFu);
    writes = 0u;
    FRESULT r;
    ASSERT_EQ(space(&r), before);
    ASSERT_EQ(r, FR_OK);
    ASSERT_EQ(writes, 0u);
}

TEST(fat16_card_writes_nothing)
{
    card(FM_FAT, 4u, true);
    writes = 0u;
    FRESULT r;
    ASSERT_TRUE(space(&r) > 0u);
    ASSERT_EQ(r, FR_OK);
    ASSERT_EQ(writes, 0u);
}

/* sync_fs does not report a failed FSInfo write (ff.c ignores that
 * disk_write's result), so the log line cannot fire for it. What matters is
 * that nothing is lost: the answer is the scan's, the card keeps its unknown
 * count, and the next SPACe? scans and gives the same answer. */
TEST(failed_write_leaves_the_answer_and_the_card_as_they_were)
{
    card(FM_FAT32, 1u, true);
    writeFails = true;
    writes = 0u;
    FRESULT r;
    const DWORD n = space(&r);
    writeFails = false;
    ASSERT_EQ(writes, 1u);
    ASSERT_EQ(fsi_free(), 0xFFFFFFFFu);
    ASSERT_TRUE(n > 0u);
    writes = 0u;
    ASSERT_EQ(space(&r), n);
    ASSERT_EQ(writes, 1u);
    ASSERT_EQ(fsi_free(), (uint32_t)n);
}

TEST(no_mounted_volume_is_refused)
{
    (void)f_mount(0, "", 0);
    ASSERT_EQ(f_syncvol(0u), FR_NOT_ENABLED);
    ASSERT_EQ(f_syncvol((BYTE)FF_VOLUMES), FR_NOT_ENABLED);
}

int main(void) {
    RUN(unknown_count_is_written_once_and_the_next_mount_answers_without_a_scan);
    RUN(valid_count_writes_nothing);
    RUN(fat16_card_writes_nothing);
    RUN(failed_write_leaves_the_answer_and_the_card_as_they_were);
    RUN(no_mounted_volume_is_refused);
    return TEST_SUMMARY();
}
