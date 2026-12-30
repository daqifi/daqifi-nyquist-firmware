/* #1797: the file-system check after an SD mount must not scan the FAT.
 *
 * A card whose FSInfo sector holds no valid free count made every mount read
 * the whole FAT: sd_card_manager.c asked FATFS_getfree() for the volume, only
 * to look at fs->fs_type, and f_getfree() counts the free clusters first when
 * the count is unknown. On a 32 GB card as sold that took 5.6 s, longer than
 * STR:START waits for the file, so the card never recorded.
 *
 * The judge is the REAL FatFs (ff.c) on a RAM disk that counts the sectors it
 * is asked to read. The Makefile extracts, verbatim:
 *   gen_1797_fatif.h  FATFS_mount(), FATFS_getfree() and FATFS_fs_type() out
 *                     of the vendored sys_fs_fat_interface.c (the mount the
 *                     firmware uses, with opt = 1, and the two type sources);
 *   gen_1797_check.h  sd_MountedFsIsFat(), the check sd_card_manager.c runs.
 * old_check() below is the removed code, kept here as the reference the new
 * check must agree with on every card: same verdict, same logged type.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ff.h"
#include "diskio.h"
#include "test_framework.h"

/* ---- RAM disk that counts reads ------------------------------------------ */
#define MAXSECT 140000u
static uint8_t disk[MAXSECT * 512u];
static uint32_t gSectors = MAXSECT;
static uint32_t gReads;             /* sectors read since the last reset */
PARTITION VolToPart[FF_VOLUMES] = { { 0, 0 } };
DSTATUS disk_initialize(uint8_t d) { (void)d; return 0; }
DSTATUS disk_status(uint8_t d) { (void)d; return 0; }
DRESULT disk_read(uint8_t d, uint8_t *b, uint32_t s, uint32_t n) {
    (void)d;
    if ((s + n) > gSectors) { return RES_PARERR; }
    gReads += n;
    memcpy(b, disk + (size_t)s * 512u, (size_t)n * 512u);
    return RES_OK;
}
DRESULT disk_write(uint8_t d, const uint8_t *b, uint32_t s, uint32_t n) {
    (void)d;
    if ((s + n) > gSectors) { return RES_PARERR; }
    memcpy(disk + (size_t)s * 512u, b, (size_t)n * 512u);
    return RES_OK;
}
DRESULT disk_ioctl(uint8_t d, uint8_t c, void *b) {
    (void)d;
    if (c == GET_SECTOR_COUNT) { memcpy(b, &gSectors, 4); }
    if (c == GET_BLOCK_SIZE) { uint32_t v = 1u; memcpy(b, &v, 4); }
    if (c == GET_SECTOR_SIZE) { uint16_t v = 512u; memcpy(b, &v, 2); }
    return RES_OK;
}
DWORD get_fattime(void) { return 0x58000000u; }

/* ---- sys_fs_fat_interface.c, as it declares its tables ---------------------- */
#define SYS_FS_VOLUME_NUMBER (1U)
#define SYS_FS_MAX_FILES (10U)
#define CACHE_ALIGN
typedef struct { bool inUse; FATFS volObj; } FATFS_VOLUME_OBJECT;
typedef struct { bool inUse; FIL fileObj; } FATFS_FILE_OBJECT;
typedef struct { bool inUse; DIR dirObj; } FATFS_DIR_OBJECT;
static FATFS_VOLUME_OBJECT CACHE_ALIGN FATFSVolume[SYS_FS_VOLUME_NUMBER];
static FATFS_FILE_OBJECT CACHE_ALIGN FATFSFileObject[SYS_FS_MAX_FILES];
static FATFS_DIR_OBJECT CACHE_ALIGN FATFSDirObject[SYS_FS_MAX_FILES];
static uint8_t startupflag = 0;
#include "gen_1797_fatif.h"

/* ---- sd_card_manager.c's check ---------------------------------------------- */
#include "gen_1797_check.h"

/* What sd_card_manager.c did before #1797 (b83dd2a8), verbatim apart from the
 * state changes: the verdict, and the type the error line logs. */
#define SD_CARD_MANAGER_DISK_MOUNT_NAME "/mnt/myDrive1"
static bool old_check(int *loggedType)
{
    FATFS *fs = NULL;
    uint32_t freeClusters = 0;
    if (FATFS_getfree(SD_CARD_MANAGER_DISK_MOUNT_NAME, &freeClusters, &fs) == 0
        && fs != NULL
        && (fs->fs_type == FS_FAT16 || fs->fs_type == FS_FAT32)) {
        return true;
    }
    *loggedType = fs ? fs->fs_type : 0;
    return false;
}

/* ---- cards ------------------------------------------------------------------ */
static void unmount_all(void)
{
    (void)f_mount(0, "0:", 0);
    FATFSVolume[0].inUse = false;
}

static void format(uint32_t sectors, BYTE fmt, DWORD au)
{
    static uint8_t work[4096];
    MKFS_PARM p = { fmt, 0, 0, 0, au };
    unmount_all();
    gSectors = sectors;
    memset(disk, 0, (size_t)sectors * 512u);
    if (f_mkfs("0:", &p, work, sizeof(work)) != FR_OK) {
        printf("    RAM disk could not be formatted\n");
        exit(2);
    }
}

/* The FSInfo free count and next-free hint of the FAT32 volume on the disk,
 * set to "unknown" (0xFFFFFFFF), as on the card in #1797. */
static void fsinfo_unknown(void)
{
    static FATFS probe;
    uint32_t fsi;
    unmount_all();
    if (f_mount(&probe, "0:", 1) != FR_OK || probe.fs_type != FS_FAT32) {
        printf("    FSInfo edit: not a FAT32 volume\n");
        exit(2);
    }
    fsi = (uint32_t)probe.volbase + (uint32_t)(disk[(size_t)probe.volbase * 512u + 48u]
            | ((uint32_t)disk[(size_t)probe.volbase * 512u + 49u] << 8));
    (void)f_mount(0, "0:", 0);
    if (memcmp(&disk[(size_t)fsi * 512u], "RRaA", 4) != 0) {
        printf("    FSInfo edit: no FSInfo signature at sector %u\n", (unsigned)fsi);
        exit(2);
    }
    memset(&disk[(size_t)fsi * 512u + 488u], 0xFF, 8u);   /* Free_Count, Nxt_Free */
}

/* Mount as SYS_FS_Mount does, then run the check; returns the sectors read by
 * the check alone (the mount's own reads are not the check's). */
static uint32_t mount_then(bool useNew, bool *ok, int *type)
{
    int r;
    unmount_all();
    r = FATFS_mount(0U);
    if ((r != (int)FR_OK) && (r != (int)FR_NO_FILESYSTEM)) {
        printf("    FATFS_mount -> %d\n", r);
        exit(2);
    }
    gReads = 0;
    if (useNew) {
        uint8_t t = 0xEEU;
        *ok = sd_MountedFsIsFat(&t);
        *type = (int)t;
    } else {
        *type = -1;
        *ok = old_check(type);
        if (*ok) { *type = (int)FATFSVolume[0].volObj.fs_type; }
    }
    return gReads;
}

/* ---- the scan --------------------------------------------------------------- */

/* The #1797 card: FAT32 with an unknown free count. The old check read the
 * whole FAT (one sector per 128 clusters); the new one reads nothing. */
TEST(fat32_unknown_free_count_check_reads_no_sector)
{
    bool okOld, okNew;
    int tOld, tNew;
    format(MAXSECT, FM_FAT32 | FM_SFD, 512u);
    fsinfo_unknown();
    const uint32_t readsOld = mount_then(false, &okOld, &tOld);
    /* the scan, today: every sector holding a FAT entry (4 bytes each) */
    const uint32_t fatSectors = (uint32_t)((FATFSVolume[0].volObj.n_fatent * 4u + 511u) / 512u);
    ASSERT_TRUE(fatSectors > 1000u);
    ASSERT_TRUE(readsOld >= fatSectors);
    const uint32_t readsNew = mount_then(true, &okNew, &tNew);
    ASSERT_TRUE(FATFSVolume[0].volObj.free_clst > FATFSVolume[0].volObj.n_fatent - 2u); /* still unknown */
    ASSERT_EQ(readsNew, 0U);
    ASSERT_TRUE(okOld);
    ASSERT_TRUE(okNew);
    ASSERT_EQ(tNew, (int)FS_FAT32);
    ASSERT_EQ(tOld, tNew);
}

/* Control: with a valid count the old check was already cheap, so the count is
 * what made it scan; the new check reads nothing either way. */
TEST(fat32_valid_free_count_both_cheap)
{
    bool okOld, okNew;
    int tOld, tNew;
    format(MAXSECT, FM_FAT32 | FM_SFD, 512u);
    ASSERT_TRUE(mount_then(false, &okOld, &tOld) <= 2U);
    ASSERT_EQ(mount_then(true, &okNew, &tNew), 0U);
    ASSERT_TRUE(okOld && okNew);
    ASSERT_EQ(tOld, tNew);
}

/* ---- the same verdict and the same logged type on every other card ---------- */

TEST(fat16_accepted_as_before)
{
    bool okOld, okNew;
    int tOld, tNew;
    format(40000u, FM_FAT | FM_SFD, 512u);
    (void)mount_then(false, &okOld, &tOld);
    (void)mount_then(true, &okNew, &tNew);
    ASSERT_EQ(tNew, (int)FS_FAT16);
    ASSERT_TRUE(okOld && okNew);
    ASSERT_EQ(tOld, tNew);
}

TEST(fat12_refused_with_type_1_as_before)
{
    bool okOld, okNew;
    int tOld, tNew;
    format(4000u, FM_FAT | FM_SFD, 512u);
    (void)mount_then(false, &okOld, &tOld);
    (void)mount_then(true, &okNew, &tNew);
    ASSERT_TRUE(!okOld && !okNew);
    ASSERT_EQ(tNew, (int)FS_FAT12);
    ASSERT_EQ(tOld, tNew);
}

TEST(unformatted_card_refused_with_type_0_as_before)
{
    bool okOld, okNew;
    int tOld, tNew;
    unmount_all();
    gSectors = MAXSECT;
    memset(disk, 0, sizeof(disk));
    (void)mount_then(false, &okOld, &tOld);
    (void)mount_then(true, &okNew, &tNew);
    ASSERT_TRUE(!okOld && !okNew);
    ASSERT_EQ(tNew, 0);
    ASSERT_EQ(tOld, tNew);
}

/* An exFAT boot sector: FF_FS_EXFAT is 0, so FatFs mounts nothing. */
TEST(exfat_card_refused_with_type_0_as_before)
{
    bool okOld, okNew;
    int tOld, tNew;
    unmount_all();
    gSectors = MAXSECT;
    memset(disk, 0, sizeof(disk));
    disk[0] = 0xEBu; disk[1] = 0x76u; disk[2] = 0x90u;
    memcpy(&disk[3], "EXFAT   ", 8u);
    disk[510] = 0x55u; disk[511] = 0xAAu;
    (void)mount_then(false, &okOld, &tOld);
    (void)mount_then(true, &okNew, &tNew);
    ASSERT_TRUE(!okOld && !okNew);
    ASSERT_EQ(tNew, 0);
    ASSERT_EQ(tOld, tNew);
}

/* Not mounted (volume not in use) reads as "no file system". */
TEST(volume_not_in_use_is_type_0)
{
    unmount_all();
    ASSERT_EQ(FATFS_fs_type(0U), 0U);
    ASSERT_EQ(FATFS_fs_type(1U), 0U);   /* out of range */
}

int main(void)
{
    printf("#1797 mount-time file system check (real FatFs, RAM disk)\n");
    RUN(fat32_unknown_free_count_check_reads_no_sector);
    RUN(fat32_valid_free_count_both_cheap);
    RUN(fat16_accepted_as_before);
    RUN(fat12_refused_with_type_1_as_before);
    RUN(unformatted_card_refused_with_type_0_as_before);
    RUN(exfat_card_refused_with_type_0_as_before);
    RUN(volume_not_in_use_is_type_0);
    return TEST_SUMMARY();
}
