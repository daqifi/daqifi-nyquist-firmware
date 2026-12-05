/* ==========================================================================
 * test_1368_inspector_real.c -- #1368 (#1124 Residual 12)
 *
 * RUNS THE REAL CODE, not a model. sd_InspectManifestPathOverwritable and
 * sd_RemoveStaleManifestAt are copied verbatim out of sd_card_manager.c at
 * build time by splice_c_funcs.py, together with the real definitions of
 * SD_MANIFEST_LINE_MAX and SD_MANIFEST_PEEK_CHUNK, into
 * gen_1368_inspector_splice.h, and run here against a one-file in-memory
 * stand-in for SYS_FS.
 *
 * The defect: the inspector classified only the first SD_MANIFEST_LINE_MAX
 * (136) bytes of the file at a session's own manifest path and never asked
 * whether the first line ended inside them. A manifest whose first record is
 * longer read as "not a manifest" (HAZARD); sd_RemoveStaleManifestAt then left
 * it in place and returned CLEAR, so the gate truncated the stream file beside
 * a record still asserting the old size and CRC32.
 *
 * The fix peeks SD_MANIFEST_PEEK_CHUNK (256) bytes and returns FAULT when the
 * first line did not end inside a full read. So, through the real functions:
 *   - a 200-byte VALID record is now seen whole, recognised, and REMOVED
 *     (main: HAZARD, left beside the truncated file);
 *   - a 300-byte first line is FAULT, and sd_RemoveStaleManifestAt refuses
 *     (main: HAZARD, left, truncation permitted);
 *   - a maximum-length record of ours (SD_MANIFEST_LINE_MAX bytes) is CLEAR,
 *     never FAULT -- the r21 failure mode, refusing an ordinary card;
 *   - everything the inspector answered before for short files is unchanged.
 *
 * The 200- and 300-byte cases were run against main 4a0de594's functions
 * (same harness, spliced from that source) and fail there: see the PR.
 * ========================================================================== */

#include "test_framework.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "SdManifest.h"

/* ---- what the spliced code needs from sd_card_manager.[ch] --------------- */
#define SD_TASK_SCRATCH static
#define SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX  40
#define SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX 40
#define LOG_E(...) ((void)0)
#define LOG_I(...) ((void)0)

typedef enum { SD_INSPECT_CLEAR = 0, SD_INSPECT_HAZARD, SD_INSPECT_FAULT } sd_InspectResult;

/* ---- SYS_FS stand-ins: ONE file at ONE path ------------------------------ */
typedef enum { SYS_FS_RES_SUCCESS = 0, SYS_FS_RES_FAILURE = -1 } SYS_FS_RESULT;
typedef enum { SYS_FS_ERROR_OK = 0, SYS_FS_ERROR_NO_FILE = 4,
               SYS_FS_ERROR_NO_PATH = 5, SYS_FS_ERROR_DENIED = 7 } SYS_FS_ERROR;
typedef uintptr_t SYS_FS_HANDLE;
#define SYS_FS_HANDLE_INVALID ((SYS_FS_HANDLE)(-1))
#define SYS_FS_ATTR_DIR 0x10
#define SYS_FS_FILE_OPEN_READ 0
typedef struct { uint32_t fsize; uint8_t fattrib; char fname[256]; } SYS_FS_FSTAT;

static char gContent[1024];
static size_t gContentLen;
static bool gExists, gIsDir, gReadFails, gRemoved;
static size_t gLastReadCap;      /* the capacity the inspector asked to read */

static void fs_reset(void) {
    memset(gContent, 0, sizeof(gContent));
    gContentLen = 0u;
    gExists = gIsDir = gReadFails = gRemoved = false;
    gLastReadCap = 0u;
}
static void fs_plant(const char *bytes, size_t len) {
    fs_reset();
    memcpy(gContent, bytes, len);
    gContentLen = len;
    gExists = true;
}
static SYS_FS_RESULT SYS_FS_FileStat(const char *path, SYS_FS_FSTAT *st) {
    (void)path;
    if (!gExists) return SYS_FS_RES_FAILURE;
    st->fsize = (uint32_t)gContentLen;
    st->fattrib = gIsDir ? SYS_FS_ATTR_DIR : 0;
    return SYS_FS_RES_SUCCESS;
}
static SYS_FS_ERROR SYS_FS_Error(void) { return SYS_FS_ERROR_NO_FILE; }
static SYS_FS_HANDLE SYS_FS_FileOpen(const char *path, int mode) {
    (void)path; (void)mode;
    return gExists ? (SYS_FS_HANDLE)1 : SYS_FS_HANDLE_INVALID;
}
static size_t SYS_FS_FileRead(SYS_FS_HANDLE h, void *buf, size_t cap) {
    (void)h;
    gLastReadCap = cap;
    if (gReadFails) return (size_t)-1;
    size_t n = gContentLen < cap ? gContentLen : cap;
    memcpy(buf, gContent, n);
    return n;
}
static SYS_FS_RESULT SYS_FS_FileClose(SYS_FS_HANDLE h) { (void)h; return SYS_FS_RES_SUCCESS; }
static SYS_FS_RESULT SYS_FS_FileDirectoryRemove(const char *path) {
    (void)path;
    gRemoved = true;
    gExists = false;
    return SYS_FS_RES_SUCCESS;
}

#include "gen_1368_inspector_splice.h"

_Static_assert(SD_MANIFEST_LINE_MAX < SD_MANIFEST_PEEK_CHUNK,
               "the harness relies on the firmware's own ordering");

static const char *PATH = "D/exp.mf";

/* A record SdManifest_FormatLine's shape accepts: <name>,<bytes>,0x<8 hex>\n,
 * exactly `total` bytes long including the '\n'. */
static size_t make_record(char *out, size_t total) {
    const char *tail = ",1234,0x89ABCDEF\n";
    size_t tl = strlen(tail);
    size_t nameLen = total - tl;
    memset(out, 'n', nameLen);
    memcpy(out + nameLen, tail, tl);
    return total;
}

static void test_record_200_bytes_is_seen_whole_and_removed(void) {
    char buf[512];
    size_t n = make_record(buf, 200u);
    /* a second record after it, so the file is longer than the peek too */
    n += make_record(buf + n, 60u);
    fs_plant(buf, n);
    ASSERT_EQ(SD_INSPECT_CLEAR, sd_InspectManifestPathOverwritable(PATH));
    ASSERT_EQ(SD_MANIFEST_PEEK_CHUNK, gLastReadCap);
    fs_plant(buf, n);
    ASSERT_EQ(SD_INSPECT_CLEAR, sd_RemoveStaleManifestAt(PATH));
    ASSERT_TRUE(gRemoved);       /* main: left beside the truncated file */
}

static void test_first_line_300_bytes_refuses(void) {
    char buf[512];
    size_t n = make_record(buf, 300u);   /* no '\n' in the first 256 bytes */
    fs_plant(buf, n);
    ASSERT_EQ(SD_INSPECT_FAULT, sd_InspectManifestPathOverwritable(PATH));
    fs_plant(buf, n);
    ASSERT_EQ(SD_INSPECT_FAULT, sd_RemoveStaleManifestAt(PATH));
    ASSERT_FALSE(gRemoved);      /* refused: the record and its data survive */
}

static void test_exactly_a_full_peek_with_no_terminator_refuses(void) {
    char buf[SD_MANIFEST_PEEK_CHUNK];
    memset(buf, 'x', sizeof(buf));
    fs_plant(buf, sizeof(buf));          /* the file ends exactly at the cap */
    ASSERT_EQ(SD_INSPECT_FAULT, sd_InspectManifestPathOverwritable(PATH));
}

static void test_max_length_record_of_ours_is_clear_not_fault(void) {
    char buf[512];
    size_t n = make_record(buf, SD_MANIFEST_LINE_MAX);
    n += make_record(buf + n, SD_MANIFEST_LINE_MAX);
    fs_plant(buf, n);
    ASSERT_EQ(SD_INSPECT_CLEAR, sd_InspectManifestPathOverwritable(PATH));
}

static void test_short_unterminated_file_is_still_hazard(void) {
    char buf[100];
    memset(buf, 'd', sizeof(buf));       /* EOF before any '\n': fully seen */
    fs_plant(buf, sizeof(buf));
    ASSERT_EQ(SD_INSPECT_HAZARD, sd_InspectManifestPathOverwritable(PATH));
    fs_plant(buf, sizeof(buf));
    ASSERT_EQ(SD_INSPECT_CLEAR, sd_RemoveStaleManifestAt(PATH));
    ASSERT_FALSE(gRemoved);      /* not ours: left as is, as before */
}

static void test_short_non_manifest_line_is_still_hazard(void) {
    const char t[] = "time,ch0,ch1\n1,2,3\n";
    fs_plant(t, sizeof(t) - 1u);
    ASSERT_EQ(SD_INSPECT_HAZARD, sd_InspectManifestPathOverwritable(PATH));
}

static void test_unchanged_edges(void) {
    fs_reset();
    ASSERT_EQ(SD_INSPECT_CLEAR, sd_InspectManifestPathOverwritable(PATH));  /* absent */
    fs_plant("", 0u);
    ASSERT_EQ(SD_INSPECT_CLEAR, sd_InspectManifestPathOverwritable(PATH));  /* empty */
    fs_plant("abc", 3u);
    gIsDir = true;
    ASSERT_EQ(SD_INSPECT_HAZARD, sd_InspectManifestPathOverwritable(PATH)); /* a dir */
    fs_plant("abc", 3u);
    gReadFails = true;
    ASSERT_EQ(SD_INSPECT_FAULT, sd_InspectManifestPathOverwritable(PATH));  /* read error */
}

int main(void) {
    RUN(test_record_200_bytes_is_seen_whole_and_removed);
    RUN(test_first_line_300_bytes_refuses);
    RUN(test_exactly_a_full_peek_with_no_terminator_refuses);
    RUN(test_max_length_record_of_ours_is_clear_not_fault);
    RUN(test_short_unterminated_file_is_still_hazard);
    RUN(test_short_non_manifest_line_is_still_hazard);
    RUN(test_unchanged_edges);
    return TEST_SUMMARY();
}
