#!/usr/bin/env python3
"""A part that ends near the FAT32 limit must not lose data at the part change.

Runs, on real text: SCPI_StorageSDMaxSizeSet (SCPIStorageSD.c) behind the real
libscpi; the whole WRITE_TO_FILE case of the SD state machine with SDCardWrite,
the sync/close helpers and sd_AbandonRotationWindow (sd_card_manager.c); the
real CircularBuffer.c; and FatFs's own 4 GiB clip, spliced out of f_write
(ff.c). Modelled: the file position, the RTOS and the counters. The file starts
100 kB below the point where the part must end. Each mutant must turn the case
it names red.

Exit 0 = every case passed and every mutant killed, 1 = a case failed or survived, 2 = could not build.
"""
import os
import re
import sys
import tempfile

import check_1401_param_bound as pb
import hash_function as hf
from splice_c_funcs import find_definition

SRV = os.path.join(pb.FW, "services")
SDMGR = os.path.join(SRV, "sd_card_services", "sd_card_manager.c")
SDMGR_H = os.path.join(SRV, "sd_card_services", "sd_card_manager.h")
SCPI_SD = os.path.join(SRV, "SCPI", "SCPIStorageSD.c")
FF = os.path.join(pb.FW, "config", "default", "system", "fs", "fat_fs",
                  "file_system", "ff.c")
STUB = os.path.join(pb.HERE, "stubs", "scpi_dispatch_passthrough.c")
RING = os.path.join(pb.FW, "Util", "CircularBuffer.c")

TEXT = r"""
#include "test_framework.h"
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "scpi/scpi.h"
@@RING@@
#undef LOG_E
#undef LOG_I
#undef LOG_D
static void Log(const char *f, ...) {
    va_list a;
    va_start(a, f);
    printf("    log: ");
    vprintf(f, a);
    printf("\n");
    va_end(a);
}
#define LOG_E(...) Log(__VA_ARGS__)
#define LOG_E_ONCE(id, ...) Log(__VA_ARGS__)
#define LOG_I(...) ((void) 0)
#define LOG_D(...) ((void) 0)
@@DEFINES@@
#define SAFE SD_CARD_MANAGER_FAT32_SAFE_MAX_FILE_SIZE
#define SD_SECTOR_SIZE_BYTES 512U
#define SD_FREE_REFRESH_MS 1000
#define pdMS_TO_TICKS(x) (x)
#define pdTICKS_TO_MS(x) (x)
#define pdTRUE 1
#define taskENTER_CRITICAL() ((void) 0)
#define taskEXIT_CRITICAL() ((void) 0)
typedef uint32_t TickType_t;
typedef int SemaphoreHandle_t;
static TickType_t xTaskGetTickCount(void) { return 0; }
static int xSemaphoreGive(SemaphoreHandle_t m) { (void) m; return pdTRUE; }
static void SD_TakeMutexDebug(SemaphoreHandle_t m, const char *w) { (void) m; (void) w; }
static void SD_CheckFsOpDuration(TickType_t t, const char *o, int r) { (void) t; (void) o; (void) r; }
typedef enum { SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE, SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE,
    SD_CARD_MANAGER_PROCESS_STATE_ERROR, SD_CARD_MANAGER_PROCESS_STATE_DEINIT,
    SD_CARD_MANAGER_PROCESS_STATE_IDLE, SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK } state_t;
static const char *const gStateName[] = {"WRITE_TO_FILE", "OPEN_FILE", "ERROR", "DEINIT", "IDLE", "UNMOUNT"};
typedef enum { SD_CARD_MANAGER_MODE_NONE, SD_CARD_MANAGER_MODE_WRITE } sd_card_manager_mode_t;
typedef intptr_t SYS_FS_HANDLE;
#define SYS_FS_HANDLE_INVALID ((SYS_FS_HANDLE) -1)
typedef enum { SYS_FS_RES_SUCCESS = 0, SYS_FS_RES_FAILURE = -1 } SYS_FS_RESULT;
typedef struct { sd_card_manager_mode_t mode; uint64_t maxFileSizeBytes; } sd_card_manager_settings_t;
static sd_card_manager_settings_t gSettings;
static sd_card_manager_settings_t *gpSDCardSettings = &gSettings;
/* the fields the real code reads, with their real types */
static struct {
    state_t currentProcessState;
    uint8_t *writeBuffer;
    uint32_t writeBufferSize;
    size_t writeBufferLength;
    CircularBuf_t wCirbuf;
    SemaphoreHandle_t wMutex;
    char filePath[64];
    SYS_FS_HANDLE fileHandle;
    bool sdCardWritePending;
    uint16_t sdCardWriteBufferOffset;
    uint32_t totalBytesFlushPending;
    uint64_t lastFlushMillis;
    uint32_t fileCounter;
    uint64_t currentFileBytes;
    bool fileSplittingEnabled, sessionWriteIssued, fileRecordIsPrefix, fileSyncFailed;
    uint32_t fileCrcRunning, fileUnsyncedBytes;
} gSDCardData;
static volatile bool gSdRotating, gFailNextWrite, gFailNextSessionWrite;
static TickType_t gSdFreePollTick;
static uint64_t gDiscarded;
static void Streaming_ReportSdDiscard(size_t n) { gDiscarded += n; }
static void sd_FreePublishCached(void) { }
static void sd_AppendManifestLine(void) { }
static void sd_SyncManifest(void) { }
static void sd_FailNextCardDropAfterWrite(uint32_t n) { (void) n; }
static void sd_OpSignalComplete(sd_card_manager_mode_t m) { (void) m; }
static const char *sd_card_manager_GetModeName(void) { return "WRITE"; }
static uint32_t CRC32_Update(uint32_t c, const uint8_t *p, size_t n) { (void) p; (void) n; return c; }
static int SYS_FS_Error(void) { return 0; }
static SYS_FS_RESULT SYS_FS_FileSync(SYS_FS_HANDLE h) { (void) h; return SYS_FS_RES_SUCCESS; }
static SYS_FS_RESULT SYS_FS_FileClose(SYS_FS_HANDLE h) { (void) h; return SYS_FS_RES_SUCCESS; }
/* ---- the file on a FAT32 volume: FatFs's own clip, then every byte lands */
typedef uint32_t DWORD;
typedef unsigned int UINT;
#define FS_EXFAT 4
typedef struct { uint8_t fs_type; } FATFS;
static struct { DWORD fptr; } gFile;
static size_t SYS_FS_FileWrite(SYS_FS_HANDLE h, const void *b, size_t n) {
    (void) h; (void) b;
    UINT btw = (UINT) n;
    __typeof__(gFile) *fp = &gFile;
    FATFS vol = {3 /* FS_FAT32 */}, *fs = &vol;
    (void) fs;
    @@CLIP@@
    fp->fptr += btw;
    return btw;
}
@@FUNCS@@
/* ---- one pass of the state machine in WRITE_TO_FILE ---------------------- */
static void one_pass(void) {
    switch (gSDCardData.currentProcessState) {
        @@CASE@@
        break;
    default:
        break;
    }
}
/* ---- the setter, behind the real parser ---------------------------------- */
enum { BOARDRUNTIME_SD_CARD_SETTINGS };
static void *BoardRunTimeConfig_Get(int w) { (void) w; return &gSettings; }
@@SETTER@@
static const scpi_command_t gCmds[] = {
    {.pattern = "SYSTem:STORage:SD:MAXSize", .callback = SCPI_StorageSDMaxSizeSet},
    {.pattern = "SYSTem:STORage:SD:MAXSize?", .callback = SCPI_StorageSDMaxSizeGet},
    SCPI_CMD_LIST_END,
};
@@TRANSPORT@@
static uint8_t gRing[65536], gChunk[16384], gData[40960];
/* set the limit, read it back, then record across the end of the part */
static void record_across_the_limit(const char *maxsize, uint64_t reads, uint64_t rollsAt) {
    char buf[100];
    char want[40];
    int n = snprintf(buf, sizeof buf, "SYST:STOR:SD:MAXS %s\r\nSYST:STOR:SD:MAXS?\r\n", maxsize);
    snprintf(want, sizeof want, "%llu\r\n", (unsigned long long) reads);
    gOutLen = 0;
    gOut[0] = '\0';
    memset(&gSettings, 0, sizeof gSettings);
    memset(gErrQ, 0, sizeof gErrQ);
    SCPI_Init(&gCtx, gCmds, &gIface, gUnits, "TEST", "1", "0", "0",
              gInBuf, sizeof gInBuf, gErrQ, 17);
    SCPI_Input(&gCtx, buf, n);
    ASSERT_EQ(SCPI_ErrorCount(&gCtx), 0);
    ASSERT_TRUE(strcmp(gOut, want) == 0);
    memset(&gSDCardData, 0, sizeof gSDCardData);
    gSettings.mode = SD_CARD_MANAGER_MODE_WRITE;
    CircularBuf_InitExternal(&gSDCardData.wCirbuf, CircularBufferToSDWrite, gRing, sizeof gRing);
    gSDCardData.writeBuffer = gChunk;
    gSDCardData.writeBufferSize = sizeof gChunk;
    gSDCardData.fileCounter = 1;
    gSDCardData.fileSplittingEnabled = true;
    gDiscarded = 0;
    /* whole sectors after a 118-byte file header */
    gSDCardData.currentFileBytes = (rollsAt - 100000u) / 512u * 512u + 118u;
    gFile.fptr = (DWORD) gSDCardData.currentFileBytes;
    const uint64_t start = gSDCardData.currentFileBytes;
    uint64_t produced = 0;
    for (int i = 0; i < 5000 && gSDCardData.currentProcessState ==
             SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE; i++) {
        produced += CircularBuf_AddBytes(&gSDCardData.wCirbuf, gData, sizeof gData);
        one_pass();
    }
    const uint32_t kept = CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf);
    printf("  MAXSize %s: stored %llu; part closed at %llu; next state %s; %llu bytes "
           "produced, %llu in this part, %u kept for the next, %llu discarded\n", maxsize,
           (unsigned long long) gSettings.maxFileSizeBytes,
           (unsigned long long) gSDCardData.currentFileBytes,
           gStateName[gSDCardData.currentProcessState], (unsigned long long) produced,
           (unsigned long long) (gSDCardData.currentFileBytes - start), kept,
           (unsigned long long) gDiscarded);
    ASSERT_EQ(gDiscarded, 0);
    ASSERT_EQ(produced, gSDCardData.currentFileBytes - start + kept);
    ASSERT_TRUE(gSDCardData.currentFileBytes >= rollsAt);
    ASSERT_TRUE(gSDCardData.currentFileBytes < rollsAt + 1000000u);
    ASSERT_EQ(gSDCardData.currentProcessState, SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE);
}
TEST(control_a_2_gb_limit_changes_part_with_no_loss) {
    record_across_the_limit("2000000000", 2000000000u, 2000000000u);
}
TEST(control_the_default_limit_changes_part_with_no_loss) {
    record_across_the_limit("0", SAFE, SAFE);
}
TEST(control_a_limit_just_below_the_safe_maximum_is_used_as_it_is) {
    record_across_the_limit("4190000000", 4190000000u, 4190000000u);
}
TEST(the_largest_accepted_limit_changes_part_with_no_loss) {
    record_across_the_limit("4294967295", 4294967295u, SAFE);
}
TEST(a_limit_10_kb_below_4_gib_changes_part_with_no_loss) {
    record_across_the_limit("4294957295", 4294957295u, SAFE);
}
int main(void) {
    RUN(control_a_2_gb_limit_changes_part_with_no_loss);
    RUN(control_the_default_limit_changes_part_with_no_loss);
    RUN(control_a_limit_just_below_the_safe_maximum_is_used_as_it_is);
    RUN(the_largest_accepted_limit_changes_part_with_no_loss);
    RUN(a_limit_10_kb_below_4_gib_changes_part_with_no_loss);
    return TEST_SUMMARY();
}
"""


def read(path):
    with open(path, encoding="utf-8", errors="replace") as fh:
        return fh.read().replace("\r\n", "\n")


def braces(text, head):
    """`head` and the balanced block after it, comments and literals masked."""
    masked = hf.mask(text)
    if masked.count(head) != 1:
        raise pb.Refused("%r found %d times" % (head, masked.count(head)))
    start = masked.index(head)
    depth, i = 0, masked.index("{", start)
    while True:
        depth += {"{": 1, "}": -1}.get(masked[i], 0)
        i += 1
        if depth == 0:
            return text[start:i]


CLAMP = "if (splitLimit > SD_CARD_MANAGER_FAT32_SAFE_MAX_FILE_SIZE) {"
LARGEST = "the_largest_accepted_limit_changes_part_with_no_loss"
# (name, old text, new text, case that must go red)
MUTANTS = (
    ("no_clamp", CLAMP, "if (0) {", LARGEST),
    ("clamp_at_the_fat32_maximum", "splitLimit = SD_CARD_MANAGER_FAT32_SAFE_MAX_FILE_SIZE;",
     "splitLimit = SD_CARD_MANAGER_FAT32_MAX_FILE_SIZE;", LARGEST),
    ("clamp_every_limit", CLAMP, "if (1) {", "control_a_2_gb_limit_changes_part_with_no_loss"),
    ("setter_clamps_what_it_stores", ": (uint64_t)maxSizeBytes;",
     ": ((uint64_t)maxSizeBytes > SAFE ? SAFE : (uint64_t)maxSizeBytes);", LARGEST),
)


def main():
    mgr, hdr, ff = read(SDMGR), read(SDMGR_H), read(FF)
    lines = mgr.splitlines(True)
    defines = re.findall(r"^#define SD_CARD_MANAGER_(?:FAT32\w+|MAX_CHUNKS_PER_CYCLE)\s.*$", hdr, re.M)
    defines += re.findall(r"^#define SD_CARD_MANAGER_MAX_SPLIT_FILES\s.*$", hdr + "\n" + mgr, re.M)
    defines += re.findall(r"^#define\s+SD_FLUSH_THRESHOLD\s.*$", hdr + "\n" + mgr, re.M)
    defines += re.findall(r"^#define\s+FF_FS_EXFAT\s.*$",
                          read(os.path.join(os.path.dirname(FF), "ffconf.h")), re.M)
    clip = re.findall(r"if \(\(!FF_FS_EXFAT[^\n]*\n\t\tbtw = [^\n]*\n\t\}", ff)
    if len(defines) != 7 or len(clip) != 1:
        raise pb.Refused("defines %r, clip %r" % (defines, clip))
    funcs = "\n\n".join(find_definition(lines, n) for n in (
        "sd_NoteStreamWrite", "sd_NoteStreamSync", "sd_SyncStreamFile", "sd_CloseStreamFile",
        "sd_BookUnsyncedTail", "SDCardWrite", "CircularBufferToSDWrite",
        "sd_AbandonRotationWindow"))
    setter = "\n".join(hf.extract(read(SCPI_SD), "x SCPI_StorageSDMaxSize%s(" % n)
                       for n in ("Set", "Get"))
    rest = read(pb.SCAFFOLD).split("/* ---- the transport", 1)[1]
    text = (TEXT.replace("@@RING@@", read(RING))
            .replace("@@DEFINES@@", "\n".join(defines)).replace("@@CLIP@@", clip[0])
            .replace("@@CASE@@", braces(mgr, "case SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE:\n        {"))
            .replace("@@FUNCS@@", funcs).replace("@@SETTER@@", setter)
            .replace("@@TRANSPORT@@", "/* ---- the transport" +
                     rest.split("static void reset(void)")[0]))
    pb.LIBSCPI_SRCS.append(STUB)
    # "stubs" first: its Logger.h stands in for the firmware's
    os.environ["CPATH"] = os.pathsep.join(
        (os.path.join(pb.HERE, "stubs"), os.path.dirname(RING)))
    with tempfile.TemporaryDirectory() as wd:
        rc, out, _ = pb.compile_run(text, wd, "run")
        sys.stdout.write(out)
        if rc:
            return 1
        for name, old, new, case in MUTANTS:
            if text.count(old) != 1:
                raise pb.Refused("mutant %s: text found %d times" % (name, text.count(old)))
            rc, out, _ = pb.compile_run(text.replace(old, new), wd, "m")
            if not rc or "[FAIL] %s" % case not in out:
                print("SURVIVING MUTANT: %s" % name)
                return 1
    print("OK: %d mutants, all killed" % len(MUTANTS))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except pb.Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
