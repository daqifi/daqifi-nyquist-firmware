/* #1167: the SD free-space reading SYST:STR:STATS? reports during a session.
 *
 * Compiles two pieces of REAL firmware, extracted by the Makefile:
 *   gen_1167_accessor.h  FATFS_getfree_cached(), the DAQiFi patch to the
 *                        vendored sys_fs_fat_interface.c;
 *   gen_1167_publish.h   sd_card_manager.c's publisher, reset and getter
 *                        (sd_FreePublishCached, sd_card_manager_ResetSessionFree,
 *                        sd_card_manager_GetSessionFree);
 * against the REAL FATFS struct from ff.h, so free_clst/n_fatent/csize are the
 * fields FatFs itself keeps.
 *
 * ⛔ NO SCAN IS A LINK-TIME PROPERTY HERE. This translation unit defines none
 * of f_getfree, get_fat, mount_volume, disk_read, SYS_FS_DriveSectorGet or
 * FATFS_getclusters -- the calls that read the FAT -- so if either extract
 * ever calls one, this binary fails to LINK. The cases below then pin the
 * values: no valid reading -> -1/-1; valid -> exact bytes and age; valid then
 * invalid -> the value holds and the age keeps growing.
 */
#include <stdbool.h>
#include <stdint.h>
#include "ff.h"
#include "test_framework.h"

/* sys_fs_fat_interface.c's own volume table, as it declares it. */
#define SYS_FS_VOLUME_NUMBER (1U)
typedef struct
{
    bool inUse;
    FATFS volObj;
} FATFS_VOLUME_OBJECT;
static FATFS_VOLUME_OBJECT FATFSVolume[SYS_FS_VOLUME_NUMBER];

#include "gen_1167_accessor.h"

/* FreeRTOS, as the publisher uses it: a settable tick, counted critical
 * sections (they must balance). */
typedef uint32_t TickType_t;
static TickType_t g_tick;
static int g_crit_depth;
static int g_crit_max;
#define xTaskGetTickCount() (g_tick)
#define taskENTER_CRITICAL() do { if (++g_crit_depth > g_crit_max) g_crit_max = g_crit_depth; } while (0)
#define taskEXIT_CRITICAL() do { g_crit_depth--; } while (0)
#define portTICK_PERIOD_MS (1U)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define SD_SECTOR_SIZE_BYTES 512U

#include "gen_1167_publish.h"

/* A mounted FAT32 volume: 8 sectors (4 KB) per cluster, 1,000,000 clusters. */
static void mount(DWORD free_clst)
{
    memset(FATFSVolume, 0, sizeof FATFSVolume);
    FATFSVolume[0].inUse = true;
    FATFSVolume[0].volObj.fs_type = FS_FAT32;
    FATFSVolume[0].volObj.csize = 8U;
    FATFSVolume[0].volObj.n_fatent = 1000000U + 2U;
    FATFSVolume[0].volObj.free_clst = free_clst;
}

static void read_back(int64_t *b, int64_t *a)
{
    *b = 12345;
    *a = 12345;
    sd_card_manager_GetSessionFree(b, a);
}

TEST(no_reading_since_start_is_minus_one)
{
    int64_t b, a;
    mount(0xFFFFFFFFU);                 /* FatFs's "unknown" after mount */
    sd_card_manager_ResetSessionFree();
    read_back(&b, &a);
    ASSERT_EQ(b, -1);
    ASSERT_EQ(a, -1);
}

TEST(invalid_count_publishes_nothing)
{
    int64_t b, a;
    uint32_t t = 7U, f = 7U;
    mount(0xFFFFFFFFU);
    sd_card_manager_ResetSessionFree();
    g_tick = 1000U;
    sd_FreePublishCached();
    read_back(&b, &a);
    ASSERT_EQ(b, -1);
    ASSERT_EQ(a, -1);
    /* The accessor refuses, and writes neither output. */
    ASSERT_FALSE(FATFS_getfree_cached(0U, &t, &f));
    ASSERT_EQ(t, 7U);
    ASSERT_EQ(f, 7U);
}

TEST(valid_count_publishes_exact_bytes_and_age)
{
    int64_t b, a;
    mount(250000U);
    sd_card_manager_ResetSessionFree();
    g_tick = 5000U;
    sd_FreePublishCached();
    g_tick = 5300U;
    read_back(&b, &a);
    ASSERT_EQ(b, (int64_t)250000 * 8 * 512);
    ASSERT_EQ(a, 300);
}

TEST(valid_then_invalid_holds_value_and_age_grows)
{
    int64_t b, a;
    mount(250000U);
    sd_card_manager_ResetSessionFree();
    g_tick = 10000U;
    sd_FreePublishCached();
    /* The count becomes unknown mid-session (a remount): later refreshes
     * publish nothing, and nothing scans. */
    FATFSVolume[0].volObj.free_clst = 0xFFFFFFFFU;
    g_tick = 11000U;
    sd_FreePublishCached();
    g_tick = 12500U;
    sd_FreePublishCached();
    read_back(&b, &a);
    ASSERT_EQ(b, (int64_t)250000 * 8 * 512);
    ASSERT_EQ(a, 2500);
    ASSERT_TRUE(a > (int64_t)SD_FREE_REFRESH_MS);
}

TEST(validity_boundary_is_n_fatent_minus_two)
{
    uint32_t t = 0U, f = 0U;
    mount(1000000U);                    /* == n_fatent - 2: every cluster free */
    ASSERT_TRUE(FATFS_getfree_cached(0U, &t, &f));
    ASSERT_EQ(t, 8000000U);
    ASSERT_EQ(f, 8000000U);
    mount(1000001U);                    /* one past: f_getfree would scan */
    ASSERT_FALSE(FATFS_getfree_cached(0U, &t, &f));
}

TEST(unmounted_or_unused_volume_is_refused)
{
    uint32_t t = 0U, f = 0U;
    mount(100U);
    FATFSVolume[0].volObj.fs_type = 0U;
    ASSERT_FALSE(FATFS_getfree_cached(0U, &t, &f));
    mount(100U);
    FATFSVolume[0].inUse = false;
    ASSERT_FALSE(FATFS_getfree_cached(0U, &t, &f));
    mount(100U);
    ASSERT_FALSE(FATFS_getfree_cached(1U, &t, &f));   /* no such volume */
}

TEST(reset_forgets_a_reading)
{
    int64_t b, a;
    mount(250000U);
    g_tick = 1U;
    sd_FreePublishCached();
    sd_card_manager_ResetSessionFree();
    read_back(&b, &a);
    ASSERT_EQ(b, -1);
    ASSERT_EQ(a, -1);
}

TEST(age_is_wrap_safe)
{
    int64_t b, a;
    mount(1U);
    sd_card_manager_ResetSessionFree();
    g_tick = 0xFFFFFF00U;
    sd_FreePublishCached();
    g_tick = 0x00000100U;               /* the 32-bit tick wrapped */
    read_back(&b, &a);
    ASSERT_EQ(b, 8 * 512);
    ASSERT_EQ(a, 0x200);
}

TEST(critical_sections_balance)
{
    ASSERT_EQ(g_crit_depth, 0);
    ASSERT_EQ(g_crit_max, 1);
}

int main(void)
{
    (void)gSdFreePollTick;              /* the SD task's, unused here */
    printf("test_1167_sd_free\n");
    RUN(no_reading_since_start_is_minus_one);
    RUN(invalid_count_publishes_nothing);
    RUN(valid_count_publishes_exact_bytes_and_age);
    RUN(valid_then_invalid_holds_value_and_age_grows);
    RUN(validity_boundary_is_n_fatent_minus_two);
    RUN(unmounted_or_unused_volume_is_refused);
    RUN(reset_forgets_a_reading);
    RUN(age_is_wrap_safe);
    RUN(critical_sections_balance);
    return TEST_SUMMARY();
}
