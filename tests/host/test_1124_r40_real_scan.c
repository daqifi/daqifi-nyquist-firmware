/* ==========================================================================
 * test_1124_r40_real_scan.c -- PR #1124 round 40, findings 2 and 3
 *
 * RUNS THE REAL CODE, not a model. The functions under test are copied
 * verbatim out of sd_card_manager.c at build time by splice_c_funcs.py into
 * gen_1124_r40_splice.h, and compiled here against host stand-ins for the
 * filesystem. Only two things are stubbed:
 *
 *   sd_ScanOneDirectory  -- records every directory the scan asks to read and
 *                           reports a HAZARD for the ones a test plants an
 *                           owning manifest in. Reading a directory's
 *                           manifests is not what r40 changed; WHICH
 *                           directories get read is.
 *   SYS_FS_FileStat      -- records every path stat'ed, and answers "exists"
 *                           for the paths a test plants.
 *
 * Finding 2 (audit r39 HIGH, :3837): a split session at D with name
 * "sub/exp.csv" writes D/P001/sub/exp-N.csv and records it in D/sub. A session
 * configured at D/P001/sub never read D/sub, so it recreated a deleted
 * recorded part under the old record.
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
#define SD_CARD_MANAGER_BUCKET_PREFIX "P"
#define SD_CARD_MANAGER_MAX_BUCKET 64u
#define SD_BUCKET_PATH_MAX \
        (SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1u \
         + (sizeof(SD_CARD_MANAGER_BUCKET_PREFIX) - 1u) + 3u + 1u)
#define SD_SCAN_SUBDIR_PATH_MAX \
        ((SD_BUCKET_PATH_MAX - 1u) + 1u \
         + SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1u)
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
static char gVisited[MAX_LOG][160];
static unsigned gVisitedN;
static char gStatted[MAX_LOG][160];
static unsigned gStattedN;
static const char *gOwnerDir;      /* a directory holding a recording manifest */
static const char *gExistingPath;  /* a path SYS_FS_FileStat reports present */

static void reset_world(const char *dir, const char *file) {
    memset(&gSettings, 0, sizeof(gSettings));
    strncpy(gSettings.directory, dir, sizeof(gSettings.directory) - 1);
    strncpy(gSettings.file, file, sizeof(gSettings.file) - 1);
    gVisitedN = 0;
    gStattedN = 0;
    gOwnerDir = NULL;
    gExistingPath = NULL;
}

static sd_InspectResult sd_ScanOneDirectory(const char *dir, const char *needle) {
    (void)needle;
    if (gVisitedN < MAX_LOG) {
        strncpy(gVisited[gVisitedN], dir, sizeof(gVisited[0]) - 1);
        gVisited[gVisitedN][sizeof(gVisited[0]) - 1] = '\0';
        gVisitedN++;
    }
    return (gOwnerDir != NULL && strcmp(dir, gOwnerDir) == 0)
            ? SD_INSPECT_HAZARD : SD_INSPECT_CLEAR;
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

static bool visited(const char *dir) {
    unsigned i;
    for (i = 0; i < gVisitedN; i++) {
        if (strcmp(gVisited[i], dir) == 0) { return true; }
    }
    return false;
}
static unsigned visited_count(const char *dir) {
    unsigned i, n = 0;
    for (i = 0; i < gVisitedN; i++) {
        if (strcmp(gVisited[i], dir) == 0) { n++; }
    }
    return n;
}

/* ---- finding 2 ----------------------------------------------------------- */

/* The audited layout itself: owner in D/sub, session configured at D/P001/sub
 * creating a recorded name. Must REFUSE (HAZARD), and must have read D/sub. */
TEST(r39_layout_inner_bucket_owner_is_found) {
    reset_world("D/P001/sub", "exp-5.csv");
    gOwnerDir = "D/sub";
    ASSERT_EQ(sd_ScanForeignManifests("D/P001/sub/exp-5.csv"), SD_INSPECT_HAZARD);
    ASSERT_TRUE(visited("D/sub"));
}

/* The same layout with nothing recorded up there still logs: reading D/sub is
 * a look, not a refusal. */
TEST(inner_bucket_layout_with_no_owner_still_clears) {
    reset_world("D/P001/sub", "exp-5.csv");
    ASSERT_EQ(sd_ScanForeignManifests("D/P001/sub/exp-5.csv"), SD_INSPECT_CLEAR);
    ASSERT_TRUE(visited("D/sub"));
}

/* The bound: an ordinary layout (no bucket-named component anywhere) reads
 * exactly what it read before r40 -- the configured directory and its 64
 * bucket children, each once. r40 must add NO filesystem reads here. */
TEST(an_ordinary_layout_reads_nothing_new) {
    reset_world("DAQiFi", "exp.csv");
    ASSERT_EQ(sd_ScanForeignManifests(NULL), SD_INSPECT_CLEAR);
    ASSERT_EQ(gVisitedN, 1u + SD_CARD_MANAGER_MAX_BUCKET);
    ASSERT_EQ(visited_count("DAQiFi"), 1u);
    ASSERT_TRUE(visited("DAQiFi/P001"));
    ASSERT_TRUE(visited("DAQiFi/P064"));
}

/* A bucket-named component in the NAME's chain: target dir D/P001/x, whose
 * owner (a session at D with name "x/e.csv", rolled into bucket P001) keeps
 * its manifest in D/x. */
TEST(a_bucket_component_in_the_name_chain_is_removed_too) {
    reset_world("D", "P001/x/e.csv");
    gOwnerDir = "D/x";
    ASSERT_EQ(sd_ScanForeignManifests(NULL), SD_INSPECT_HAZARD);
    ASSERT_TRUE(visited("D/x"));
}

/* The removal applies to OUR rotation buckets' directories too: our part in
 * A/P002/B/P005 can be owned from A/B/P005 (a session at A whose name chain
 * is "B/P005/..."), so removing the inner P002 while keeping our own P005
 * must be read. */
TEST(the_removal_is_applied_inside_our_own_buckets) {
    reset_world("A/P002/B", "e.csv");
    gOwnerDir = "A/B/P005";
    ASSERT_EQ(sd_ScanForeignManifests(NULL), SD_INSPECT_HAZARD);
    ASSERT_TRUE(visited("A/B/P005"));
}

/* The first component is never removed: a configured directory is never
 * empty, so no session can have written P001/D from "D". */
TEST(a_leading_bucket_component_is_not_removed) {
    reset_world("P001/D", "e.csv");
    ASSERT_EQ(sd_ScanForeignManifests(NULL), SD_INSPECT_CLEAR);
    ASSERT_FALSE(visited("D"));
}

/* The new pass stops at the first non-CLEAR verdict and reports it as is:
 * the owning directory is the LAST one read, nothing after it. */
TEST(the_new_pass_propagates_the_first_non_clear_verdict) {
    reset_world("D/P001/sub", "exp-5.csv");
    gOwnerDir = "D/sub";
    ASSERT_EQ(sd_ScanForeignManifests(NULL), SD_INSPECT_HAZARD);
    /* One assertion, short-circuited: on a scan that read nothing the index
     * below would be gVisited[-1]. */
    ASSERT_TRUE((gVisitedN > 0u)
                && (strcmp(gVisited[gVisitedN - 1], "D/sub") == 0));
}

/* The iterator yields each candidate once: for an inner bucket component the
 * same "<dir less it>/<chain>" is not produced again per bucket index other
 * than through our own buckets' distinct paths. */
TEST(the_iterator_yields_d_sub_exactly_once) {
    reset_world("D/P001/sub", "exp-5.csv");
    ASSERT_EQ(sd_ScanForeignManifests(NULL), SD_INSPECT_CLEAR);
    ASSERT_EQ(visited_count("D/sub"), 1u);
}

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
    RUN(r39_layout_inner_bucket_owner_is_found);
    RUN(inner_bucket_layout_with_no_owner_still_clears);
    RUN(an_ordinary_layout_reads_nothing_new);
    RUN(a_bucket_component_in_the_name_chain_is_removed_too);
    RUN(the_removal_is_applied_inside_our_own_buckets);
    RUN(a_leading_bucket_component_is_not_removed);
    RUN(the_new_pass_propagates_the_first_non_clear_verdict);
    RUN(the_iterator_yields_d_sub_exactly_once);
    RUN(r39_a_dotted_directory_is_not_read_as_a_rotation_part);
    RUN(r39_a_dotted_directory_no_longer_hides_a_real_owner);
    RUN(an_ordinary_part_name_still_finds_its_owner);
    RUN(a_subdirectory_part_name_still_finds_its_owner);
    RUN(a_padded_suffix_is_still_not_a_part);
    RUN(a_dash_only_in_a_directory_is_not_a_part);
    return TEST_SUMMARY();
}
