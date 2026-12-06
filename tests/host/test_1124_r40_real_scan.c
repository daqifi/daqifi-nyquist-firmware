/* ==========================================================================
 * test_1124_r40_real_scan.c -- PR #1124 round 40, finding 3
 *
 * RUNS THE REAL CODE, not a model. sd_NameIsRotationPartOfExistingManifest is
 * copied verbatim out of sd_card_manager.c at build time by splice_c_funcs.py
 * into gen_1124_r40_splice.h, and compiled here against a host stand-in for
 * SYS_FS_FileStat, which records every path stat'ed and answers "exists" for
 * the path a test plants.
 *
 * (Finding 2's tests exercised the foreign-manifest scan's directory walk;
 * #1367 removed the scan, and those tests with it.)
 *
 * Finding 3 (audit r39 MEDIUM, :3095): the rotation-suffix parse took the
 * extension from the LAST dot of the WHOLE name, so a dot in a directory
 * ("sub-1.csv/exp.csv") produced a phantom owner and refused a fresh capture,
 * and "a.b/exp-1.csv" found no owner at all.
 *
 * Each test was run against the pre-r40 source (a15f8e45) before this round's
 * change and failed there: see the r40 PR comment for the transcript.
 * ========================================================================== */

#include "test_framework.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "SdManifest.h"

/* ---- the constants the spliced code reads, from sd_card_manager.[ch] ---- */
#define SD_TASK_SCRATCH static
#define SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX  40
#define SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX 40
#define LOG_E(...) ((void)0)

typedef enum { SD_INSPECT_CLEAR = 0, SD_INSPECT_HAZARD, SD_INSPECT_FAULT } sd_InspectResult;

typedef struct {
    char directory[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1];
    char file[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
} host_settings_t;
static host_settings_t gSettings;
static host_settings_t *gpSDCardSettings = &gSettings;

/* ---- SYS_FS stand-ins ---------------------------------------------------- */
typedef enum { SYS_FS_RES_SUCCESS = 0, SYS_FS_RES_FAILURE = -1 } SYS_FS_RESULT;
typedef enum { SYS_FS_ERROR_OK = 0, SYS_FS_ERROR_NO_FILE = 4,
               SYS_FS_ERROR_NO_PATH = 5, SYS_FS_ERROR_DENIED = 7 } SYS_FS_ERROR;
typedef struct { uint32_t fsize; uint8_t fattrib; char fname[256]; } SYS_FS_FSTAT;

#define MAX_LOG 512
static char gStatted[MAX_LOG][160];
static unsigned gStattedN;
static const char *gExistingPath;  /* a path SYS_FS_FileStat reports present */

static void reset_world(const char *dir, const char *file) {
    memset(&gSettings, 0, sizeof(gSettings));
    strncpy(gSettings.directory, dir, sizeof(gSettings.directory) - 1);
    strncpy(gSettings.file, file, sizeof(gSettings.file) - 1);
    gStattedN = 0;
    gExistingPath = NULL;
}

static SYS_FS_RESULT SYS_FS_FileStat(const char *path, SYS_FS_FSTAT *st) {
    (void)st;
    if (gStattedN < MAX_LOG) {
        strncpy(gStatted[gStattedN], path, sizeof(gStatted[0]) - 1);
        gStatted[gStattedN][sizeof(gStatted[0]) - 1] = '\0';
        gStattedN++;
    }
    return (gExistingPath != NULL && strcmp(path, gExistingPath) == 0)
            ? SYS_FS_RES_SUCCESS : SYS_FS_RES_FAILURE;
}
static SYS_FS_ERROR SYS_FS_Error(void) { return SYS_FS_ERROR_NO_FILE; }

#include "gen_1124_r40_splice.h"

/* ---- finding 3 ----------------------------------------------------------- */

/* A dot in a DIRECTORY component is not an extension. With an extensionless
 * leaf, "sub-1.csv/exp" used to split at the directory's dot: base "sub",
 * part 1, extension ".csv/exp", owner D/sub.csv/exp.mfst -- a phantom owner
 * that refused the capture. The leaf "exp" has no "-N", so it is not a
 * rotation part and nothing is stat'ed. (With a dotted leaf, "exp.csv", the
 * old parse happened to land in the leaf, which is why the input matters.) */
TEST(r39_a_dotted_directory_is_not_read_as_a_rotation_part) {
    reset_world("D", "sub-1.csv/exp");
    gExistingPath = "D/sub.csv/exp.mfst";
    ASSERT_EQ(sd_NameIsRotationPartOfExistingManifest(gSettings.file), SD_INSPECT_CLEAR);
    ASSERT_EQ(gStattedN, 0u);
}

/* The mirror: a dotted directory used to HIDE a real rotation part's owner.
 * "a.b/exp-1" split at "a.b"'s dot, found no dash before it, and answered
 * CLEAR while D/a.b/exp.mfst owned the part. */
TEST(r39_a_dotted_directory_no_longer_hides_a_real_owner) {
    reset_world("D", "a.b/exp-1");
    gExistingPath = "D/a.b/exp.mfst";
    ASSERT_EQ(sd_NameIsRotationPartOfExistingManifest(gSettings.file), SD_INSPECT_HAZARD);
    ASSERT_EQ(gStattedN, 1u);
    ASSERT_TRUE(strcmp(gStatted[0], "D/a.b/exp.mfst") == 0);
}

/* Controls: the ordinary shapes keep their verdicts. */
TEST(an_ordinary_part_name_still_finds_its_owner) {
    reset_world("D", "exp-1.csv");
    gExistingPath = "D/exp.csv.mfst";
    ASSERT_EQ(sd_NameIsRotationPartOfExistingManifest(gSettings.file), SD_INSPECT_HAZARD);
    ASSERT_TRUE(gStattedN == 1u && strcmp(gStatted[0], "D/exp.csv.mfst") == 0);
}
TEST(a_subdirectory_part_name_still_finds_its_owner) {
    reset_world("D", "sub/exp-2.csv");
    gExistingPath = "D/sub/exp.csv.mfst";
    ASSERT_EQ(sd_NameIsRotationPartOfExistingManifest(gSettings.file), SD_INSPECT_HAZARD);
}
TEST(a_padded_suffix_is_still_not_a_part) {
    reset_world("D", "exp-01.csv");
    gExistingPath = "D/exp.csv.mfst";
    ASSERT_EQ(sd_NameIsRotationPartOfExistingManifest(gSettings.file), SD_INSPECT_CLEAR);
    ASSERT_EQ(gStattedN, 0u);
}
TEST(a_dash_only_in_a_directory_is_not_a_part) {
    reset_world("D", "run-3/exp.csv");
    gExistingPath = "D/run.csv.mfst";
    ASSERT_EQ(sd_NameIsRotationPartOfExistingManifest(gSettings.file), SD_INSPECT_CLEAR);
    ASSERT_EQ(gStattedN, 0u);
}

int main(void) {
    RUN(r39_a_dotted_directory_is_not_read_as_a_rotation_part);
    RUN(r39_a_dotted_directory_no_longer_hides_a_real_owner);
    RUN(an_ordinary_part_name_still_finds_its_owner);
    RUN(a_subdirectory_part_name_still_finds_its_owner);
    RUN(a_padded_suffix_is_still_not_a_part);
    RUN(a_dash_only_in_a_directory_is_not_a_part);
    return TEST_SUMMARY();
}
