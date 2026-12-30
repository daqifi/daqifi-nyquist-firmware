#define LOG_LVL LOG_LEVEL_SD
#define LOG_MODULE LOG_MODULE_SD

#include <string.h>
#include "Util/Logger.h"
#include "Util/SpiBusHealth.h"
#include "app_freertos.h"   /* #589: app_SDCard_SpiOwnedByWifi (live owner) */
#include "Util/CoherentPool.h"
#include "Util/StreamingBufferPool.h"
#include "sd_card_manager.h"
#include "sd_get_frame.h"   /* fw#1265: tagged SD:GET framing + transfer loop */
#include "services/UsbCdc/UsbCdc.h"
#include "Util/CRC32.h"   /* #306 */
#include "Util/SdManifest.h"   /* #924: manifest line + relative-name rendering */
#include "Util/SdDefaultName.h"   /* #1366: next free default session name */
#include "Util/SdPartScan.h"      /* #1367: part-name scan, ",1" foreign-part test */
#include "Util/LogChunk.h"        /* #1480: word-split a refusal reason for LOG_E */
#include "services/streaming.h"  // Streaming_GetSdFileHeader / Streaming_ReportSdDiscard
#include <stddef.h>
#include "ff.h"   /* #810: FILINFO, for the layout assert below */

/* #810: FATFS_readdir (sys_fs_fat_interface.c) hands ONE buffer to f_readdir as a
 * FILINFO and then reinterprets it as a SYS_FS_FSTAT, reading lfname out of it and
 * writing through it:
 *
 *     res = f_readdir(dp, finfo);
 *     if ((res == FR_OK) && (fileStat->lfname != NULL)) { fileStat->lfname[0] = '\0'; }
 *
 * That is safe only while lfname sits past everything f_readdir writes. If it ever
 * lands inside fname[], lfname becomes four FILENAME CHARACTERS reinterpreted as a
 * pointer and the line above is a wild one-byte write to a card-content-derived
 * address -- intermittent, far from its cause, and with no diagnostic.
 *
 * Today it holds by coincidence: SYS_FS_FILE_NAME_LEN (MCC-generated
 * configuration.h) happens to agree with FF_LFN_BUF (ffconf.h). Nothing ties those
 * two files together, so an MCC regeneration, a FatFs bump, or someone shortening
 * the name limit to reclaim RAM would break it silently.
 *
 * This is a compile-time invariant check, not a defensive runtime guard: the
 * invariant is undocumented, unenforced, and split across two generated files. */
_Static_assert(offsetof(SYS_FS_FSTAT, lfname) >= sizeof(FILINFO),
               "SYS_FS_FSTAT.lfname overlaps what f_readdir writes: FATFS_readdir "
               "would write through a pointer built from filename bytes");

#define SD_CARD_MANAGER_CIRCULAR_BUFFER_SIZE SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE
#define SD_CARD_MANAGER_FILE_PATH_LEN_MAX (SYS_FS_FILE_NAME_LEN*2)
#define SD_CARD_MANAGER_DISK_MOUNT_NAME    "/mnt/DAQiFi"
// SD_CARD_MANAGER_DISK_DEV_NAME is now in header for external use
#define SD_CARD_MANAGER_MAX_SPLIT_FILES    9999
/* #689: defensive files-per-directory ceiling. FatFs file-create is O(directory
 * size) — creating a file in a directory holding many hundreds of entries can
 * exceed the SD op timeout and wedge the manager (reads keep working). Refuse to
 * create a WRITE-mode file when the target directory already holds this many
 * files, so the failure is a clean, diagnosable error instead of a silent wedge.
 * Set below the observed directory-size wedge onset. Bench 2026-07-14 (SanDisk
 * SR256, gentle rotation): 75 files built clean, ~125 files wedged — the onset
 * tracks the FatFs directory-cluster grow (dir_clear write burst) and the O(N)
 * create scan, so it is CARD-DEPENDENT. 64 keeps the directory within its first
 * FAT cluster (no grow burst) with margin below the proven-clean 75. Not a full
 * fix on its own — it is the per-BUCKET ceiling that the #689 bucketing below
 * rolls over at, and the hard refuse only when buckets are exhausted. */
#define SD_CARD_MANAGER_MAX_DIR_FILES      64u

/* #689: subdirectory bucketing. A long split-file session used to pile every
 * part into one directory; FatFs file-create is O(directory size) (dir_find
 * scans to EOF, then dir_alloc rescans from 0 for contiguous free entries),
 * so past a few hundred files a create exceeds the SD op timeout and wedges
 * the manager. Bucketing keeps every directory we write into small, so the
 * create scan stays bounded no matter how long the session runs.
 *
 * Bucket 0 IS the configured directory — sessions that never exceed one
 * bucket are byte-for-byte identical to the pre-#689 layout, so the common
 * case gains no new paths and host tooling sees no change. Only once a
 * directory reaches MAX_DIR_FILES do we roll into 'P001', 'P002', ...
 *
 * The names are deliberately 8.3-clean (uppercase, <=8 chars, no extension)
 * so FatFs stores each as a SINGLE directory entry rather than the 3 an LFN
 * name costs — the parent holds bucket entries too, and they must not become
 * the next O(N) problem.
 *
 * SD_CARD_MANAGER_BUCKET_PREFIX itself now lives in sd_card_manager.h: the
 * SD:DIR setter has to refuse a configured directory carrying a bucket's name
 * (#1124 r11 finding 4), and that check must read the SAME string this
 * machinery names buckets with. */
/* The parent holds one entry per bucket, so the bucket ceiling IS a bound on
 * the parent's size — get it wrong and creating a late bucket re-enters the
 * very O(N) scan this fix exists to avoid. Worst-case parent entry budget:
 *
 *   <= MAX_DIR_FILES files      x 3 entries (2 LFN + 1 SFN)  = 192
 *   + <= MAX_BUCKET subdirs     x 1 entry  (8.3-clean names) =  64
 *                                                             ----
 *                                                              256 entries
 *                                                            ~8 KB, ~16 sectors
 *
 * The bench wedge (#689) was observed at ~500 LFN files ~= 1,536 entries
 * (~48 KB, ~94 sectors), so 256 stays ~6x below it. Matching MAX_BUCKET to
 * MAX_DIR_FILES keeps that arithmetic honest and still allows bucket 0 plus
 * P001..P064 = 65 x 64 = 4,160 files before the clean refuse. Raising it
 * without
 * re-deriving the table above would silently walk the parent back toward the
 * wedge. */
#define SD_CARD_MANAGER_MAX_BUCKET         SD_CARD_MANAGER_MAX_DIR_FILES
/* #1386: Util/SdOperand.h restates these to bound what SD:GET / SD:CRC /
 * SD:DELete accept; a change here must change it too. */
_Static_assert(SD_CARD_MANAGER_MAX_BUCKET <= 999999u,
               "a bucket past 999999 widens \"P%03u/\" past SD_OPERAND_BUCKET_SEG_MAX");
_Static_assert(SD_CARD_MANAGER_MAX_SPLIT_FILES <= 9999,
               "a split counter past 9999 outgrows SD_OPERAND_SPLIT_SUFFIX_MAX");
_Static_assert(SD_OPERAND_LEGACY_MAX == SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX,
               "SdOperand.h name limit != SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX");
_Static_assert(SD_OPERAND_DIR_MAX == SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX,
               "SdOperand.h directory limit != SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX");
_Static_assert(SD_OPERAND_ROOTED_MAX + 1u < SD_CARD_MANAGER_FILE_PATH_LEN_MAX,
               "a rooted operand (#1387) must fit the manager's path buffer");

/* #1387: the path a READ / COMPUTE_CRC / DELETE opens -- opFile under the
 * configured directory, or, when the SCPI site resolved a "/<path>" operand
 * (opRooted), opFile itself, from the card root. One function for the three
 * modes so the two construction sites cannot disagree. Returns snprintf's
 * result; the caller checks it for truncation. */
static int sd_OperandPath(char *out, size_t outLen,
                          const sd_card_manager_settings_t *cfg)
{
    if (cfg->opRooted) {
        return snprintf(out, outLen, "%s", cfg->opFile);
    }
    return snprintf(out, outLen, "%.*s/%s",
                    (int)SdManifest_CanonicalDirLen(cfg->directory),
                    cfg->directory, cfg->opFile);
}
/* Advancing a bucket costs a DirectoryMake + a CountDirEntries that is itself
 * bounded to MAX_DIR_FILES entries (~2 sectors for a full bucket), so one
 * advance is a few milliseconds.
 *
 * This MUST be able to cross every bucket. An earlier value of 16 looked safely
 * conservative and was actively wrong: a session starting on a card whose first
 * 60-odd buckets are full could not reach the free ones, and was refused at
 * START even though space existed. Bench-found 2026-08-13 -- the simulation
 * that covered this case scored it a "designed backstop", which it is not.
 *
 * Worst case is therefore ~65 bounded scans, a few hundred milliseconds, paid
 * on the first create of each SESSION -- every session rescans from bucket 0.
 * An earlier revision persisted the cursor across sessions to avoid exactly
 * that rescan; it was removed because a cursor that cannot be stale is worth
 * more than the time it saves (see the fileCounter==0 branch for the three
 * ways the stale one went wrong). */
#define SD_CARD_MANAGER_BUCKET_ADVANCE_MAX (SD_CARD_MANAGER_MAX_BUCKET + 1u)
/* #924 (round-5 audit): SD_MANIFEST_EXT moved to Util/SdManifest.h, beside
 * SD_MANIFEST_PREFIX_MARK. Both are format constants, and the host suite must
 * be able to see the extension to assert the operand-limit BOUNDARY -- a test
 * that hardcoded 5 would drift from the real extension exactly as a
 * hand-written format string drifts from its writer. */

/* #924: worst-case rendered manifest line, DERIVED from the bounds that
 * actually constrain it rather than picked round:
 *
 *   <name>   the file's path relative to the configured directory. The
 *            longest such path is a #689 bucket prefix + a split part name:
 *            "P064/" (5) + base+extension, and base+extension together can be
 *            no longer than settings.file, which the settings struct caps at
 *            SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX, + "-9999" (5) for the
 *            split counter (SD_CARD_MANAGER_MAX_SPLIT_FILES is 9999).
 *   <bytes>  ",18446744073709551615"   uint64_t, 20 digits + comma = 21
 *   <crc>    ",0xXXXXXXXX\n"           10 + comma + newline         = 12
 *
 * 8 rather than 5 for the bucket prefix so that raising
 * SD_CARD_MANAGER_MAX_BUCKET past 999 (which would widen the %03u) does not
 * silently make this too small. A line that does not fit is REFUSED by
 * SdManifest_FormatLine and logged, never truncated -- see that header. */
/* ⛔ #1124 r13 (item 8 = B): the configured DIRECTORY is now part of every
 * recorded name, so its worst case is a term here. Without this the line stops
 * fitting for an ordinary SD:DIR and SdManifest_FormatLine refuses it -- safe
 * (it refuses rather than truncates) but it would silently cost the sidecar on
 * exactly the configurations the ruling exists to support. +1u for the '/'
 * that joins the directory to the rest. 95 -> 136 bytes. */
#define SD_MANIFEST_LINE_MAX  (SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1u \
                               + SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX \
                               + 8u + 5u + 21u + 12u + 1u \
                               + (sizeof(SD_MANIFEST_PREFIX_MARK) - 1u))

/* ⛔ #1124 r38: THE PEEK CHUNK MUST OUTSIZE THE LONGEST LINE WE CAN WRITE.
 *
 * sd_InspectManifestPathOverwritable() reads one chunk of a manifest and
 * refuses when the first line does not end inside it (#1368: "not a manifest"
 * and "could not see the first line" are different answers). That refusal must
 * be impossible for a manifest THIS firmware produced, or an ordinary card
 * would refuse its own next session.
 *
 * It is impossible because our own records are bounded by SD_MANIFEST_LINE_MAX
 * and the chunk is strictly larger -- asserted below, so a chunk shrink (a
 * stack- or RAM-budget trim is the likely reason anyone would) cannot quietly
 * cross the line. */
#define SD_MANIFEST_PEEK_CHUNK  256u

_Static_assert(SD_MANIFEST_LINE_MAX < SD_MANIFEST_PEEK_CHUNK,
               "#1124 r38: a manifest line WE wrote must always terminate "
               "inside the peek chunk, or the truncated-first-line FAULT "
               "would refuse an ordinary card");

/* #1124 STACK: SD_TASK_SCRATCH puts a buffer in static storage instead of on
 * the SD task's stack. It was introduced for the foreign-manifest scan's
 * nested frames (removed by #1367); the buffers still using it are the
 * manifest helpers' SYS_FS_FSTATs and line/peek buffers
 * (sd_InspectManifestPathOverwritable, sd_RemoveStaleManifestAt,
 * sd_NameIsRotationPartOfExistingManifest, sd_AppendManifestLine), which
 * nest inside sd_TargetSafeToOpenForWrite's frame once inlined into
 * ProcessState. Each costs its full size in RAM permanently.
 *
 * Valid ONLY because every function that uses it is reached solely from
 * sd_card_manager_ProcessState(), whose two callers are both app_SDCardTask
 * (its loop and app_SDCard_GracefulShutdown -- "we ARE the SD task"), and
 * because none of those functions recurses or is entered twice on one stack:
 * each buffer belongs to exactly one function. Before using it in a new
 * function, or calling one of these functions from anything but the SD task,
 * check both properties -- a second task here would share the buffer. Every
 * declaration that relied on stack contents still writes before it reads, as
 * it had to when the buffer was automatic. */
#define SD_TASK_SCRATCH static

/* #1124 r21: ONE name for the manifest-path buffer size. Four buffers already
 * spelled this sum out longhand and had to be kept in step by hand; a fifth
 * (the r21 authorisation snapshot) is one too many. Expands to 87 for the
 * current 40/40 maxima: dir + '/' + file + ".mfst" + NUL. */
#define SD_SESSION_MANIFEST_PATH_MAX \
        (SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX \
         + SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX \
         + sizeof(SD_MANIFEST_EXT) + 2u)

/* #1367: the ",1" foreign-part test's scratch path. The longest path it builds
 * is "<dir>/P###/<stem>-<N><ext>.mfst": dir + "/P" + 3 digits + '/' + name +
 * '-' + up to 10 digits (generateFilename's "%u") + ".mfst" + NUL. A target
 * longer than that cannot come out of generateFilename; if one did, the test
 * answers FAULT and the open is refused, never allowed. */
#define SD_PARTGUARD_PATH_MAX \
        (SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 6u \
         + SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 11u \
         + sizeof(SD_MANIFEST_EXT))

/* #958: how many scratch-name candidates the collision walk will examine.
 *
 * TIED TO THE BUCKET CEILING, not a number of its own, on an operator ruling
 * (2026-10-15). It was 16u -- an arbitrary quarter of what a bucket holds --
 * and that bound was the ENTIRE source of the exhaustion argument this fix
 * spent four designs on: with 17 same-stem files the walk ran out of names it
 * was willing to try and had to choose between truncating one and refusing the
 * operation (which reopens the `mode` double-duty teardown race). Raising it
 * dissolves the choice for any realistic card.
 *
 * ⚠ WHAT THIS DOES NOT DO, stated because the stronger claim is tempting and
 * false: it does NOT make exhaustion unreachable. MAX_DIR_FILES is the
 * threshold at which the firmware's OWN writer rolls to a new bucket -- not a
 * cap on what the directory can hold, since a card can be populated
 * externally. So this raises the population required to exhaust the walk from
 * 17 files to 65; it does not reduce it to zero. The fallback below still
 * exists and is still reachable in principle.
 *
 * COST: each candidate is one SYS_FS_FileStat, i.e. a FatFs dir_find, which is
 * O(directory size) like every other lookup here -- so the walk is bounded by
 * (candidates x directory size) and runs ONCE per benchmark, not per write.
 * #689's bucketing is what keeps the directory small enough for that to be
 * cheap; the two mechanisms are deliberately sized off the same constant. */
#define SD_CARD_MANAGER_UNIQUE_TARGET_MAX  SD_CARD_MANAGER_MAX_DIR_FILES

/* #1366: how many default session names (default.bin, default_001.bin, ...)
 * START may try before refusing with SD_REFUSE_DEFAULT_NAMES_EXHAUSTED. Same
 * bound and same cost argument as #958's walk above: each candidate is a few
 * SYS_FS_FileStat calls (its manifest, then its data file in each existing
 * bucket), once per session start. A client that keeps more default sessions
 * than this on one card is told to name its logs or delete old ones. */
#define SD_CARD_MANAGER_DEFAULT_NAME_MAX  SD_CARD_MANAGER_UNIQUE_TARGET_MAX

/* ⛔ #1124 r28: THE SHARED PART-SUFFIX PARSER'S CEILING IS SET HERE.
 *
 * SdManifest_ParsePartIndexDigits (sd_NameIsRotationPartOfExistingManifest's
 * suffix test) bounds the index it will return, so a name carrying an absurd
 * suffix is not taken for a rotation part. That bound has to be the HIGHEST
 * INDEX A SESSION CAN WRITE, derived from every writer of fileCounter:
 *   - rotation advances it only while fileCounter < MAX_SPLIT_FILES
 *     (WRITE_TO_FILE's willRotate), and #1031's error recovery stops at the
 *     same ceiling (#1365);
 *   - the #958 discriminator probe loop can add up to UNIQUE_TARGET_MAX more
 *     within a single open, and is NOT gated by the split limit.
 * The header spells the number literally because it is host-includable and
 * cannot see this file; this assert stops that from being a second source of
 * truth: move either macro and the build fails here. */
_Static_assert(SDMANIFEST_PART_INDEX_MAX
               == (SD_CARD_MANAGER_MAX_SPLIT_FILES
                   + SD_CARD_MANAGER_UNIQUE_TARGET_MAX),
               "#1124: SdManifest_ParsePartIndexDigits' ceiling must be the "
               "highest index a session can write");


/* #924: how many SYS_FS_FileWrite calls one manifest line may take. A short
 * write has already put bytes on the card, so abandoning the line leaves a
 * fragment the NEXT record concatenates onto -- see sd_AppendManifestLine.
 * Bounded rather than open-ended because this runs inside the rotation window
 * #757/#822/#824 exist to keep short: three writes with no waiting and no
 * yielding, then the fragment is terminated and the loss is contained. */
#define SD_MANIFEST_WRITE_TRIES            3u

/* #1422: records held for rewriting after a card drop (see manifestPending).
 * One drop leaves one record unsynced -- the part the failed write retired --
 * so 2 covers a drop plus a record appended before the resume. Each slot is a
 * whole line (SD_MANIFEST_LINE_MAX), which is why this is not larger: static
 * RAM is the budget that every new SD static has to be paid from. */
#define SD_MANIFEST_PENDING_MAX            2u
_Static_assert(SD_MANIFEST_LINE_MAX <= 255u,
               "#1422: manifestPendingLen holds a line length in a uint8_t");

/* #958: names the scratch walk tries before settling for the last one. */
/* #780: how long the pumped wait blocks between USB write pumps. Small enough
 * that a filling circular buffer is serviced promptly, large enough that the
 * wait is not a busy-spin against the SD task.
 *
 * The slice is clamped to >= 1 tick at use. At the current 1000 Hz tick this is
 * 2 ticks, but if configTICK_RATE_HZ ever dropped below 500, pdMS_TO_TICKS(2)
 * would round to 0 -- a zero-timeout take never blocks, so the pri-7 waiter
 * would busy-spin and starve the pri-5 SD task that has to give the semaphore.
 * That is a livelock for the whole timeout, and forever when timeoutMs == 0. */
#define SD_WAIT_PUMP_SLICE_MS              2u
/* #1479: the plain (unpumped) wait's poll interval -- how long a completion
 * whose token another transport's arm drained can go unnoticed. */
#define SD_WAIT_POLL_SLICE_MS             10u

// Iterative directory listing — bounded BSS-backed stack instead of recursion.
// 16 levels covers any realistic FAT32 tree without growing the task stack.
#define SD_CARD_MANAGER_MAX_LIST_DEPTH     16

// File read transfer constants
#define SD_READ_MAX_CHUNK_SIZE      16384U  // Maximum read size (16KB) - tested maximum for stability
#define SD_READ_ALIGNMENT_SIZE      4096U   // Chunk alignment (4KB) - matches USB transfer granularity
#define SD_FLUSH_THRESHOLD          4096U   // Minimum bytes to trigger flush before unmount

/* #703: SD:GET reads into the streaming pool's SD circular buffer; the read
 * bails (maxRead==0) if that buffer is below one alignment unit. Pin the pool's
 * inactive SD floor at/above the read minimum so a non-SD stream can never
 * shrink SD:GET into a silent failure. If a future RAM-pressure trim drops
 * STREAMING_SD_CIRCULAR_MIN below the alignment, this fails the build. */
_Static_assert(STREAMING_SD_CIRCULAR_MIN >= SD_READ_ALIGNMENT_SIZE,
               "SD circular floor must be >= SD read alignment (#703)");

// =============================================================================
// Debug Timeout Configuration
// =============================================================================
// Long timeouts for detecting hangs without perturbing normal operation.
// These should be many times longer than expected operation duration.
// Only logs error when timeout is hit, indicating a real problem.
#define SD_MOUNT_MAX_RETRIES        10      // Max mount attempts before giving up (incompatible FS, etc.)
/* #1478: consecutive failed drive selects (a mount that succeeded, then
 * SYS_FS_CurrentDriveSet failed) before the armed operation is given up. */
#define SD_DRIVE_SELECT_MAX_FAILURES  SD_MOUNT_MAX_RETRIES
#define SD_UNMOUNT_MAX_RETRIES        (40U)   /* #603: bounded, then force-clear */
#define SD_UNMOUNT_RETRY_DELAY_MS     (50U)   /* #603: 40 x 50 ms = 2 s ceiling */
#define SD_MOUNT_RETRY_DELAY_MS     100     // Delay between mount retries (total budget: retries * delay = 1s)
/* #1422: how long a remount that follows a failed write may wait for the card
 * to come back. A card the driver dropped after a stuck transfer is
 * re-detected only on a detect poll (DRV_SDSPI_POLLING_INTERVAL_MS_IDX0,
 * 1000 ms), then needs a full media init (CMD0, ACMD41 ...) before
 * SYS_FS_Mount stops answering NOT_READY. The forced poll raised on the first
 * failure is rate-limited to one per 1000 ms, so the bound covers two poll
 * cycles plus an init. */
#define SD_REMOUNT_AFTER_ERROR_WAIT_MS  3000U
#define SD_SECTOR_SIZE_BYTES        512U    // FAT sector size (must match ffconf.h FF_MIN_SS/FF_MAX_SS)
/* #1621: ring high-water and drain-wait instrumentation (defined with the write metrics). */
static void sd_NoteRingLevel(uint32_t used, uint32_t size);
static void sd_NoteRingDrained(bool record);
static uint32_t sd_RingSyncEpoch(void);
#define SD_FORMAT_ALIGN_MIN_BYTES   (1024ULL * 1024ULL * 1024ULL)  // #1359: 4 MiB data alignment only on cards >= 1 GiB
#define SD_DEBUG_TIMEOUT_MS         60000U  // 60 seconds - filesystem operations
#define SD_DEBUG_MUTEX_TIMEOUT_MS   30000U  // 30 seconds - mutex acquisition

/**
 * @brief Take a semaphore with timeout, log error if timeout occurs.
 *
 * Wraps xSemaphoreTake with debug timeout. On timeout, logs the location
 * but continues waiting (returns result of infinite wait for compatibility).
 *
 * @param sem       Semaphore handle
 * @param location  String identifying the call location for logging
 * @return pdTRUE if semaphore taken, pdFALSE on failure
 */
static inline BaseType_t SD_TakeMutexDebug(SemaphoreHandle_t sem, const char* location) {
    TickType_t timeout = pdMS_TO_TICKS(SD_DEBUG_MUTEX_TIMEOUT_MS);
    BaseType_t result = xSemaphoreTake(sem, timeout);
    if (result != pdTRUE) {
        LOG_E("[SD] HANG DETECTED: Mutex timeout at %s after %u ms",
              location, SD_DEBUG_MUTEX_TIMEOUT_MS);
        // Continue waiting indefinitely to preserve original behavior
        result = xSemaphoreTake(sem, portMAX_DELAY);
    }
    return result;
}

/**
 * @brief Log if a filesystem operation took longer than expected.
 *
 * Call after FS operation completes to detect slow operations.
 *
 * @param startTick  Tick count before operation started
 * @param operation  String describing the operation
 * @param result     Result code from the operation (-1 typically means error)
 */
static inline void SD_CheckFsOpDuration(TickType_t startTick, const char* operation, int result) {
    uint32_t elapsed = pdTICKS_TO_MS(xTaskGetTickCount() - startTick);
    if (elapsed > SD_DEBUG_TIMEOUT_MS) {
        LOG_E("[SD] HANG DETECTED: %s took %u ms (limit %u ms), result=%d",
              operation, elapsed, SD_DEBUG_TIMEOUT_MS, result);
    } else if (elapsed > 5000) {
        // Also log warning for operations > 5 seconds (unusual but not critical)
        LOG_I("[SD] Slow operation: %s took %u ms, result=%d", operation, elapsed, result);
    }
}

// Shared coherent buffer for all SD operations (write, read, list)
// Allocated from coherent pool at init (DMA-safe for SPI transfers).
static uint8_t* gSdSharedBuffer = NULL;
static uint32_t gSdSharedBufferSize = 0;

// Mutex to serialize SD operations (READ, WRITE, LIST) on shared buffer
// Prevents race conditions from cross-task state changes via UpdateSettings()
static SemaphoreHandle_t gSDOpMutex = NULL;
static bool gLoggedUnmountFail = false;
// gLoggedWriteBufferTimeout removed — WriteToBuffer is now non-blocking
static volatile bool gTransferAbortRequested = false;
/* fw#1361: the USB reply of the current READ/LIST was abandoned by a new USB
 * opener (sd_card_manager_AbortUsbReply). Unlike an SD:ABORt, nothing more of
 * it may reach USB: sd_card_manager_DataReadyCB refuses USB output while this
 * is set (sd_card_manager_UsbReplyAbandoned), so a tagged GET ends as
 * "transport gone" -- no zero padding, no end line -- instead of padding the
 * block for a host that is gone. Set together with gTransferAbortRequested,
 * which stops the untagged and LIST loops. Cleared only by a successful
 * sd_card_manager_TryClaim, which every GET/LIST arming takes and which
 * succeeds only when no SD operation is running: so it outlives every exit
 * path of the abandoned request -- including one abandoned after arming but
 * before the SD task picked it up -- and never reaches the next. */
static volatile bool gUsbReplyAbandoned = false;

/* #757: true from the instant the old file is closed for a size rotation until
 * the new file's open has resolved. During that window there is no valid file
 * handle, so sd_card_manager_IsWriteReady() is false -- but the circular buffer
 * is empty (the rotation drained it) and will be written to the NEW file, so it
 * can safely keep ACCEPTING encoder output. That is the whole fix: without it
 * the encoder is told sdSize == 0 for the entire open, and every packet encoded
 * in that window is discarded and counted in SdDroppedBytes.
 *
 * Single writer (the SD task); read by the streaming task via
 * sd_card_manager_IsBufferAccepting(). A plain aligned bool is atomic on
 * PIC32MZ; volatile is here because the two contexts differ, not to imply
 * read-modify-write safety. */
static volatile bool gSdRotating = false;

/* #1629 review: an OPEN_FILE pass is running on the SD task. That pass reads
 * the settings' name, fileIsDefault and overwriteExisting while it builds and
 * opens the file, and it can be preempted by a teardown (USB SCPI, pri 7,
 * over the SD task, pri 5) that writes DEINIT with no file open yet -- the
 * very state SD:FILE accepts as "settling". So SD:FILE also refuses while
 * this is set. Set at the case's entry, under a critical section that
 * re-checks the state (a DEINIT written between the dispatch and the set
 * ends the pass instead); cleared as ProcessState returns -- the switch is its
 * last statement and no case returns, so every exit of the pass drops it, and
 * nothing after that reads the name. The flag is up for exactly the stretch a
 * preempting teardown can land in, and never across a park (SUSPENDED or
 * WAIT_POWER_UP) that skips ProcessState. Single writer (the SD task); read
 * inside sd_card_manager_NameStageBusy's critical section. */
static volatile bool gSdOpenFilePass = false;

/* #1336: how the most recent SESSION ended, for SD:BENCHmark? to report how
 * many files its run produced. gSdSessionEndCounter is the part counter the
 * session ended with (0 for an unsplit file); gSdSessionEndGen counts session
 * ends. Both are written together, by the SD task, at the one point where a
 * session's split state is reset (UNMOUNT_DISK), inside one critical section,
 * and read together by sd_card_manager_GetSessionEnd(). A reader that samples
 * the generation before and after its own session can tell whether exactly
 * one session ended in between -- but not whose it was; gSdSessionEndArmSeq
 * answers that.
 *
 * WHOSE session (#1451 audit r2): a file name is not an identity. An arm
 * cancelled before its file opens (SD:ENAble 1 from the other transport)
 * leaves the benchmark's scratch name staged, and a STR:START then opens a
 * real recording under it. So every WRITE arm takes a number:
 * gSdWriteArmSeq counts them (sd_UpdateSettingsImpl, in the critical section
 * that already decides the arm kind), gSdPlainArmSeq is the number of the
 * last PLAIN arm -- only SD:BENCHmark arms one, and its testInProgress claim
 * admits one at a time, so the benchmark reads its own number back without a
 * race against a streaming arm -- and gSdSessionEndArmSeq is the arm count
 * when the session ended. Equal to the benchmark's own number means no other
 * write was armed between the benchmark's arm and that session's end. */
static uint32_t gSdSessionEndCounter = 0U;
static uint32_t gSdSessionEndGen = 0U;
static uint32_t gSdWriteArmSeq = 0U;
static uint32_t gSdPlainArmSeq = 0U;
static uint32_t gSdSessionEndArmSeq = 0U;

/* #824: is the CURRENT write session a streaming log?
 *
 * The header write in OPEN_FILE below needs "is this file part of a streaming
 * log?", and gSdRotating alone does not answer it. WRITE mode also serves
 * SYST:STOR:SD:BENCHmark, which uses the same split-file rotation path -- so a
 * benchmark that rotates has gSdRotating set, and an unconditional fetch there
 * prepends the last protobuf stream's still-valid sd_metadata to the rotated
 * benchmark part (#824 audit round 5). Gating on gSdRotating excludes only the
 * benchmark's FIRST open, not its rotations.
 *
 * Nothing on the streaming side can answer it either, and every candidate was
 * tried: IsEnabled is cleared by SCPI_StopStreaming BEFORE Streaming_UpdateState
 * runs, Running is cleared inside Streaming_Stop(), and gSdExpectedThisSession
 * is a session latch that stays true after the stream ends. Each reopens the
 * rotation race those earlier rounds closed.
 *
 * The answer is only known at ARM time, by whoever armed the write, so the arm
 * states it AS AN ARGUMENT: sd_card_manager_UpdateSettingsForStreamingLog()
 * instead of sd_card_manager_UpdateSettings(). An earlier revision used a
 * global one-shot token set just before the arm, and audit round 8 showed it
 * was STEALABLE -- SYST:STOR:SD:BENCHmark took no #829 claim then (#736;
 * #925 later gave it one, across its arm only), so a
 * benchmark arming from USB SCPI in the window between a WiFi-SCPI stream
 * start's declaration and its own UpdateSettings() consumed the declaration
 * and latched ITSELF as a streaming log. A parameter cannot be taken by
 * another caller; there is nothing global left to race for. A declaring arm
 * SETS the latch, an arm that declares itself PLAIN clears it, a teardown
 * (mode NONE) clears it, and nothing else touches it. That last clause is
 * why it is not "re-latch on every WRITE": a config setter called during a
 * live session carries mode==WRITE without arming anything, and re-latching
 * there silently stopped a running log from writing its rotation headers.
 *
 * A non-streaming WRITE arm says so too, by calling
 * sd_card_manager_UpdateSettingsForPlainWrite() -- SYST:STOR:SD:BENCHmark is
 * the one in the tree. Do NOT replace that with "the teardown clears it":
 * this file sets mode NONE directly in sixteen places that never reach
 * UpdateSettings, so a session can end with the latch still set. At boot it
 * is false by the #409 scrub in sd_card_manager_Init().
 *
 * Single writer in practice (SCPI task arms; the SD task only reads it), a
 * plain aligned bool -- atomic on PIC32MZ. volatile because the arming task
 * and the SD task are different contexts. */
static volatile bool gWriteSessionIsStreamingLog = false; /* latched at arm */
/* #1437: what gWriteSessionIsStreamingLog held when a teardown cleared it.
 *
 * A teardown (an update with mode NONE) clears the latch in the arm critical
 * section of sd_UpdateSettingsImpl, and only afterwards copies the new
 * settings, mode included, OUTSIDE it. So by the time OPEN_FILE's #782 check
 * sees the teardown (mode != WRITE), the latch already reads false -- and
 * over WiFi SCPI (priority 2, below this task's 5) the SD task can even run
 * between those two writes. The mid-open abort path asks "was THIS session a
 * streaming log?" to decide whether the part it keeps needs its header, and
 * the live latch cannot answer that.
 *
 * Set in the SAME critical section that clears the latch (OR, so a second
 * teardown cannot erase it), and reset by every WRITE-mode update, so it only
 * ever describes the session now ending. Read only on the abort path, as
 * `latch || this`, inside the #782 critical section. Same rails as the latch:
 * plain aligned bool, #409-scrubbed at init. */
static volatile bool gStreamingLogAtTeardown = false;
/* #1650 (audit r1): a streaming log's teardown was CLAIMED and its close may
 * still be running. Set in the claim's critical section
 * (sd_card_manager_RequestStreamingLogTeardown), cleared by the next arm of any
 * operation (mode != NONE: a new operation means the close it waited behind
 * is over), and read only together with !IsIdle(). It lets SYST:STR:STOP wait
 * for a close the #397 auto-stop claimed first -- without it STOP saw no
 * streaming log to claim, returned at once, and the next SD command answered
 * busy. Same rails as the latch: plain aligned bool, #409-scrubbed at init. */
static volatile bool gStreamingLogClosePending = false;
/* #981: TEST/BENCH HOOK -- force the NEXT real SD write to fail, once.
 *
 * WHY THIS EXISTS. Every accounting path in this file that runs when a write
 * fails (#825/#838/#915's Streaming_ReportSdDiscard() calls in the rotation
 * drain and the unmount drain, and #979's teardown fixes) can be reviewed from
 * source but could not be PROVEN by a bench regression test, because nothing
 * could make a real write fail on demand. The only other way is to run the card
 * out of space, which at the measured ~300-500 KB/s SD write rate costs one to
 * two hours per run on the bench card -- disproportionate for a test meant to
 * re-run on every future PR touching this path. Arming this instead lets a test
 * stream briefly and observe the drain's failure accounting without touching
 * real card capacity.
 *
 * WHY IT SHIPS IN EVERY BUILD rather than behind a compile-time gate. There is
 * no build variant to hook into: tools/release/check_build_config.py asserts
 * only (a) exactly one linker script is selected and (b) no per-file
 * optimization override is inert, and tools/release/cut_release.sh carries no
 * -D / preprocessor handling at all. Release and bench hexes are the same
 * source built from the same <conf name="default">, differing only in linker
 * script. Inventing a `#ifndef RELEASE_BUILD` for this one feature would add a
 * safety mechanism that NOTHING verifies at release-cut time, whose failure
 * mode is "somebody cut a release without defining it and nobody noticed" --
 * strictly worse than rails that are checkable from source. Shipping it is
 * also what makes it useful: the regression test then runs against the same
 * image that ships, so a release candidate can be validated rather than a
 * debug build nobody flashes.
 *
 * WHY "INJECTS A FAILURE" IS NOT THE ESCALATION IT LOOKS LIKE. The obvious
 * objection is that the three switches this firmware already ships -- SYST:STR:
 * BENCHmark, SYST:STR:TEST:PATtern, SYST:STOR:SD:BENCHmark -- only bypass a cap
 * or write throwaway data, while this one breaks something. Compared against
 * the nearest of them the comparison actually runs the other way.
 * SYST:STR:BENCHmark raises the streaming admission limit to 100 kHz
 * (SCPIInterface.c, `freqLimit = ... ? 100000 : STREAMING_ISR_MAX_HZ`), which
 * lets a caller drive the ADC past the FRM-documented #539 scan-busy bound, for
 * the whole session, with no self-limit. This hook makes exactly ONE call
 * return -1 -- the identical value SYS_FS_FileWrite returns on a real transient
 * failure, i.e. an input every caller in this file is already required to
 * handle, and whose handling is the property under test. One is an unbounded
 * excursion OUTSIDE the envelope the firmware claims to handle; this is a
 * single stimulus INSIDE it.
 *
 * THE REAL BLAST RADIUS, stated plainly because the consume GATE below exists
 * only because of it -- and stated in full, because two earlier revisions of
 * this paragraph each understated it in the unsafe direction ("one write
 * fails", then "the session ends"). A -1 is handled by five call sites, and
 * THREE of them -- the ordinary WRITE_TO_FILE write AND BOTH rotation drains
 * -- respond by setting currentProcessState = ERROR. That does not merely end
 * the session. ERROR falls through to UNMOUNT_DISK; UNMOUNT_DISK's cleanup
 * resets fileCounter to 0, zeroes baseFilename and clears fileSplittingEnabled
 * before going to INIT; nothing on that path clears `enable` or `mode`, so INIT
 * re-mounts and OPEN_FILE -- at fileCounter 0 again -- re-opens the SAME base
 * filename with SYS_FS_FILE_OPEN_WRITE_PLUS, which TRUNCATES it. Everything
 * already recorded in that file is destroyed, and since the restarted session
 * re-rotates from counter 0 it goes on to overwrite "<base>-1", "<base>-2" ...
 * in turn as it grows. Consumed at a ROTATION drain the loss is largest of all,
 * because the base file is by definition at MAXSize and earlier parts already
 * exist. "Recoverable" is true only of the SESSION (SYST:STOR:SD:ENAble re-arms
 * logging); the bytes are gone.
 *
 * ⚠ #1031 UPDATE: the remount described here no longer truncates. An
 * ERROR-driven unmount of a still-enabled write session now keeps the session's
 * split state and reopens in its NEXT part, so a failed write costs the bytes
 * in flight (counted in SdDroppedBytes), not the file. This gate is kept as-is
 * so FAILNext 1 behaves exactly as before; FAILNext 2 is the arm for the
 * live-session sites (gFailNextSessionWrite).
 *
 * That truncate-on-remount is PRE-EXISTING behaviour -- reachable today by a
 * real transient SYS_FS_FileWrite failure with no hook in the tree, and worth
 * its own ticket rather than a drive-by change here. What an ungated hook adds
 * is a deliberate, SCPI-armable, network-reachable TRIGGER for it. Worse, the
 * destructive outcome was also the LIKELY one, and the one that proves nothing:
 * ordinary writes run continuously throughout a stream while a rotation drain
 * needs a MAXSize crossing in the same state-machine pass, so an arm placed
 * "mid-stream" is overwhelmingly caught by the ordinary site -- which truncates
 * the file and leaves SdDroppedBytes UNCHANGED.
 *
 * SO THE CONSUME IS GATED on currentProcessState == UNMOUNT_DISK: the arm can
 * be taken only by one of the two drains that run inside a teardown ALREADY in
 * progress. Neither of those sets ERROR and neither starts a remount, so no arm
 * can cause the truncation above. The price is real and is named at the consume
 * site: the rotation drains' accounting (#825/#838) is no longer exercisable by
 * this hook.
 *
 * REJECTED ALTERNATIVE, recorded so it is not re-proposed: gating the arm on
 * SYST:STR:BENCHmark already being non-zero. It fails on three counts. (1) It
 * inverts the safety argument -- reaching the mild hook would first require
 * entering the more dangerous cap-bypassed state, making combined exposure
 * worse. (2) It is unreachable in the window that matters: SCPI_SetBenchmarkMode
 * REFUSES while streaming (#844's `||` guard), whereas this must be armable
 * mid-stream because the drains it exercises only run during and at the end of
 * a live session -- so the precondition would have to be set before
 * SYST:STR:START and would force every SD failure-accounting test to run
 * cap-bypassed, contaminating the very SdDroppedBytes the test reads. (3) It
 * couples two orthogonal concerns, so a future change to benchmark-mode
 * semantics would silently change whether this can arm. And it does not
 * address the actual hazard: the hazard is "armed and forgotten", which is a
 * question of PERSISTENCE, and a gate on arming does nothing about it. The
 * rails below do.
 *
 * SAFETY RAILS, all of which are load-bearing:
 *   - ONE-SHOT. The consume in SDCardWrite() clears the flag inside the same
 *     critical section that tests it, before any caller sees the -1, so there
 *     is no way to leave a device failing writes for whoever uses it next.
 *   - CLEARED BY ANY RESET, via the explicit #409 scrub in
 *     sd_card_manager_Init() -- see there for why the `= false` initializer
 *     alone is not enough, and why a power-cycle therefore always clears this.
 *   - NO OTHER WRITER. This flag is written in exactly three places: the #409
 *     scrub, the test-and-clear in SDCardWrite(), and
 *     sd_card_manager_SetFailNextWrite(). Only the last is reachable from
 *     outside this file, and only SCPI_StorageSDFailNextSet calls it. Nothing
 *     can re-arm it behind a user's back.
 *   - LOGGED LOUDLY, on arm, on disarm, and every time it fires, naming itself
 *     as the cause, so a SYST:LOG? can never be read as a genuine card fault.
 *     Deliberately LOG_E and NOT LOG_E_ONCE/LOG_E_SESSION: this firing at all
 *     in the field is a red flag and must never be suppressed as a duplicate.
 *   - READABLE BACK. SYST:STOR:SD:FAILNext? reports whether an arm is still
 *     outstanding, so "is this device armed?" is answerable without guessing.
 *   - CONSUMED ONLY INSIDE A TEARDOWN, per the gate above -- the rail that puts
 *     the truncation out of reach. SDCardWrite() carries the call-site analysis
 *     showing that currentProcessState == UNMOUNT_DISK selects exactly the two
 *     non-destructive sites. Note the one trade the gate makes WORSE: an arm
 *     placed at any other moment is neither consumed nor logged (a skip-log
 *     would fire on every ordinary write, hundreds per second at 1 kHz), so it
 *     stays outstanding until a teardown drain issues a write. That is a longer
 *     "armed and forgotten" window than an ungated hook has, accepted because
 *     what it is waiting to do is now harmless, and it stays visible through
 *     SYST:STOR:SD:FAILNext? and cleared by any reset.
 *
 * NOT restricted by transport, deliberately: it is reachable over both USB and
 * WiFi SCPI. There is no per-command transport gate anywhere in this firmware
 * to reuse -- scpi_commands[] is one flat table shared by both interfaces --
 * so restricting this one would mean inventing a mechanism, and it would be
 * the only command so restricted while SYSTem:STORage:SD:FORmat, which erases
 * the entire card, stays reachable from the same table. This hook is not the
 * marginal network risk on a LAN-connected device.
 *
 * CONCURRENCY. Armed by an SCPI callback (USB SCPI task pri 7, or WiFi SCPI on
 * app_WifiTask pri 2), consumed by app_SDCardTask (pri 5) inside SDCardWrite().
 * The arm is a plain aligned store (atomic on PIC32MZ); the consume is a
 * test-and-clear, i.e. a read-modify-write across two tasks, so it takes a
 * critical section -- same reasoning as the gWriteSessionIsStreamingLog latch
 * above. volatile because the writing and reading contexts differ. */
static volatile bool gFailNextWrite = false;

/* #1031: SYST:STOR:SD:FAILNext 2 -- a second, separate one-shot that fails the
 * next write of a LIVE session (state WRITE_TO_FILE: the ordinary write or a
 * rotation drain). gFailNextWrite above is gated away from exactly those sites
 * because their failure used to truncate the log; #1031 made that failure
 * continue the session in its next part instead, which is what this arm exists
 * to regression-test. Kept as its own flag so gFailNextWrite's consume site,
 * which tests/host pins by shape, is untouched. Same rails: one-shot
 * test-and-clear under a critical section, scrubbed on every reset, USB-only
 * to arm, LOG_E on arm, disarm and fire. */
static volatile bool gFailNextSessionWrite = false;

/* #1422: SYST:STOR:SD:FAILNext 3 -- a one-shot CARD DROP in a live session.
 * FAILNext 2 fails one write with the card still attached, so the resume
 * remount succeeds at once and the remount-after-error path (#1422) is never
 * reached. This arm asks the SD driver to drop the card instead
 * (DRV_SDSPI_RequestDetach, the same quiet-driver drop SD:PROTect uses for a
 * re-init) and hold it detached for SD_FAILNEXT_CARD_DROP_HOLD_MS: a card
 * pulled and put back. 1500 ms is longer than the old ~1 s remount budget and
 * shorter than SD_REMOUNT_AFTER_ERROR_WAIT_MS minus one 1000 ms detect poll,
 * so the outcome does not depend on poll phase.
 *
 * Armed before START (the #1353 gate refuses FAILNext mid-session) and
 * consumed in SDCardWrite once the session has written
 * SD_FAILNEXT_CARD_DROP_AFTER_BYTES, so there is logged data before the drop.
 * Same rails as the two arms above: one-shot test-and-clear in a critical
 * section, scrubbed on every reset, USB-only to arm, LOG_E on arm, disarm and
 * fire, readable through FAILNext?. */
#define SD_FAILNEXT_CARD_DROP_AFTER_BYTES  (64U * 1024U)
#define SD_FAILNEXT_CARD_DROP_HOLD_MS      1500U
static volatile bool gFailNextCardDrop = false;
static uint32_t gCardDropBytesSeen = 0U;   /* under the same critical section */

/* #1437: SYST:STOR:SD:FAILNext 4 -- hold the next ROTATION open, so a test can
 * land a teardown inside it deterministically.
 *
 * The defect it exists to test (a STOP that lands while a rotation's new file
 * is being opened) is a timing race: on the bench it reproduced in 3 of 3 runs
 * in one directory configuration and 0 of 5 in others. Armed, the next
 * rotation open of a live WRITE session pauses AFTER SYS_FS_FileOpen has
 * returned a valid handle and BEFORE the #782 check that detects a teardown,
 * for at most SD_FAILNEXT_ROTATION_HOLD_MS, polling every
 * SD_FAILNEXT_ROTATION_POLL_MS. It ends early the moment the session's mode
 * stops being WRITE, so a STOP sent inside it is seen by the #782 check
 * exactly as a STOP that arrives during a slow open would be.
 *
 * THE BUS IS NOT HELD. The SD driver takes SPI exclusive use per request and
 * releases it when the request completes (DRV_SDSPI_SPIExclusiveAccess in
 * drv_sdspi_driver_interface.c); SYS_FS_FileOpen has returned, so no SD request
 * is in flight. The pause only stops this task pumping DRV_SDSPI_Tasks, which
 * has nothing queued; the WINC keeps the bus. SYST:DIAG:SPIBus:STATs? shows it
 * (ExclusiveHeld, SdHoldsBus, RejExclusive).
 *
 * Same rails as the other arms: one-shot test-and-clear under a critical
 * section, scrubbed on every reset, USB-only to arm, LOG_E on arm, disarm and
 * fire. Its own flag, so neither other arm's consume site changes. */
static volatile bool gFailNextHoldRotationOpen = false;
#define SD_FAILNEXT_ROTATION_HOLD_MS  10000U
#define SD_FAILNEXT_ROTATION_POLL_MS  10U

/* #824: what a sd_UpdateSettingsImpl() caller is doing. See the three public
 * wrappers in sd_card_manager.h for why this is a parameter and not something
 * inferred from the manager's state. */
typedef enum {
    SD_WRITE_ARM_NONE = 0,   /* not arming a write session (config update,
                              * teardown, or a non-WRITE operation) */
    SD_WRITE_ARM_STREAMING,  /* arming a WRITE that IS a streaming log */
    SD_WRITE_ARM_PLAIN,      /* arming a WRITE that is NOT one */
} SdWriteArmKind;
static int gFormatStatus = 0;  // 0=idle, 1=in progress, 2=success, -1=failed
static uint32_t gFormatSectorsEstimate = 0;  // Estimated total sectors written during format

/* Extern: sector write counter in diskio.c for format progress tracking */
extern volatile uint32_t gDiskFormatSectorsWritten;
extern volatile bool gDiskFormatTracking;

/**
 * Helper function: Wait for USB buffer to drain before EOF/close
 * Prevents race condition where EOF arrives before last data is processed
 * Waits up to 50ms for USB buffer to be >50% drained
 */
static void sd_wait_usb_drain(void) {
    TickType_t start = xTaskGetTickCount();
    while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(50)) {
        // If buffer is mostly drained, assume progress and exit
        if (UsbCdc_WriteBuffFreeSize(NULL) > (USBCDC_WBUFFER_SIZE / 2)) {
            break;
        }
        vTaskDelay(1);
    }
}

typedef enum {
    SD_CARD_MANAGER_PROCESS_STATE_INIT,
    SD_CARD_MANAGER_PROCESS_STATE_MOUNT_DISK,
    SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK,
    SD_CARD_MANAGER_PROCESS_STATE_CURRENT_DRIVE,
    SD_CARD_MANAGER_PROCESS_STATE_CHECK_DISK_FULL,  /* #503: consolidated WRITE pre-check */
    SD_CARD_MANAGER_PROCESS_STATE_CREATE_DIRECTORY,
    SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE,
    SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE,
    SD_CARD_MANAGER_PROCESS_STATE_READ_FROM_FILE,
    SD_CARD_MANAGER_PROCESS_STATE_LIST_DIR,
    SD_CARD_MANAGER_PROCESS_STATE_DELETE_FILE,
    SD_CARD_MANAGER_PROCESS_STATE_FORMAT,
    SD_CARD_MANAGER_PROCESS_STATE_GET_SPACE,
    SD_CARD_MANAGER_PROCESS_STATE_COMPUTE_CRC,   /* #306 */
    SD_CARD_MANAGER_PROCESS_STATE_DEINIT,
    SD_CARD_MANAGER_PROCESS_STATE_IDLE,
    SD_CARD_MANAGER_PROCESS_STATE_ERROR,
} sd_card_manager_processState_t;

typedef struct {
    sd_card_manager_processState_t currentProcessState;
    /** Control message buffer (for EOF marker, error messages) */
    uint8_t messageBuffer[SD_CARD_MANAGER_CONF_RBUFFER_SIZE];

    /** The current length of the message buffer */
    size_t messageBufferLength;

    /** Client write buffer (allocated from coherent pool, DMA-safe) */
    uint8_t* writeBuffer;

    /** Size of the write buffer in bytes */
    uint32_t writeBufferSize;

    /** The current length of the write buffer */
    size_t writeBufferLength;

    CircularBuf_t wCirbuf;

    SemaphoreHandle_t wMutex;
    SemaphoreHandle_t opCompleteSemaphore;  // Signals when async operations complete

    char filePath[SD_CARD_MANAGER_FILE_PATH_LEN_MAX + 1];

    SYS_FS_HANDLE fileHandle;

    bool sdCardWritePending;
    /* #1631: 32-bit. The write buffer it indexes is up to ~124 KB in the
     * SD-only auto layout, so a partial write past 64 KB would wrap a 16-bit
     * offset and re-send from the wrong place. */
    uint32_t sdCardWriteBufferOffset;
    uint32_t totalBytesFlushPending;
    uint64_t lastFlushMillis;
    bool discMounted;

    // File splitting state
    char baseFilename[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];  // Original filename without counter
    uint32_t fileCounter;        // Current file number (1, 2, 3, ...)
    uint64_t currentFileBytes;   // Bytes written to current file
    bool fileSplittingEnabled;   // True if maxFileSizeBytes > 0
    /* #1031: set when the ERROR state sends a write session to UNMOUNT,
     * consumed by that unmount. Tells it to keep the session's split state and
     * move to the next part instead of re-deriving (and truncating) the file
     * that already holds the session's data. Cleared by DEINIT, which every
     * deliberate teardown passes through. */
    bool errorRemountPending;
    /* #1031: set by that unmount when it continued the session; consumed by
     * the next OPEN_FILE, which counts the bytes the failure stranded. */
    bool resumingAfterError;
    /* #1124 r42: the CURRENT stream part was opened by an error recovery
     * (resumingAfterError was set at its OPEN_FILE), not by a session start or
     * a rotation. Read by the recovery's continueSession branch to bound the
     * advance past an EMPTY part to once per stretch of failures -- see there.
     * Written at every OPEN_FILE; cleared with resumingAfterError. */
    bool partOpenedByRecovery;
    /* #1031: a write of this session's data has been issued (SDCardWrite in
     * WRITE_TO_FILE). Data exists only once the encoder has run, so this also
     * means the streaming header cache belongs to THIS session. Cleared by
     * DEINIT, which every session start and deliberate teardown passes. */
    bool sessionWriteIssued;
    /* #1532: the folders that hold a name of this session's family, from the
     * START scan; lets a file change skip the others. SD task only. Cleared
     * at every first open and every unmount. */
    SdNameFolders nameFolders;

    /* #924: running CRC-32 over every byte written to the CURRENT stream
     * file, the write-path twin of currentFileBytes above.
     *
     * DISTINCT FROM crcRunning below, which serves SYST:STOR:SD:CRC? and
     * accumulates over a file READ, on demand, after the fact. This one
     * accumulates as the bytes go OUT, so the manifest records the file as it
     * was written rather than as it reads back later -- which is the whole
     * point of #924. They are never live at the same time (COMPUTE_CRC and
     * WRITE are different modes), but sharing one field would make that a
     * coincidence to maintain rather than a property.
     *
     * Initialised in OPEN_FILE beside `currentFileBytes = 0`, folded in
     * SDCardWrite() and at the #824 header write, finalized at the close that
     * emits this file's manifest line. Touched ONLY by app_SDCardTask (the SD
     * task): every reader and writer is inside sd_card_manager_ProcessState()
     * or a helper it calls, so no volatile and no critical section -- exactly
     * the reasoning the `crcRunning` comment below records. */
    uint32_t fileCrcRunning;
    /* #924 (round-3 audit HIGH): true once this file's manifest record can no
     * longer be claimed to describe the file EXACTLY. Lives inside
     * gSDCardData, which is already allocated, so this adds NO new static and
     * needs no STATIC_POOL_SIZE payment -- stated explicitly because a sibling
     * row's audit finding is exactly an unpaid new BSS object.
     *
     * ⚠ #1124 r10 finding 3 BROADENED WHAT THIS MEANS, and the two causes point
     * in OPPOSITE directions. It was documented as "the record describes a
     * PREFIX", i.e. the file may be LONGER than the record. That is still true
     * of the original cause, but not of the new one:
     *
     *   a write returned an error (#924)   -> bytes may be on the card that
     *                                         nothing counted; the FILE MAY BE
     *                                         LONGER than the record says
     *   sync or close failed at unmount    -> counted bytes may still be in
     *     (#1124 r10)                        FatFs's sector cache when the
     *                                         unmount discards them; the FILE
     *                                         MAY BE SHORTER than the record
     *
     * So the flag now means "record and file may disagree, in EITHER
     * direction" and SD_MANIFEST_PREFIX_MARK is the single signal for both.
     * The wire format is unchanged deliberately -- it is a contract with the
     * companion test's parser, and a second marker would break every reader to
     * express a distinction no reader acts on. A consumer must treat ",PARTIAL"
     * as "do not expect an exact match", NOT as "expect a prefix". */
    bool fileRecordIsPrefix;

    /* #1445: what the card may not hold of the CURRENT stream file, so a close
     * that loses it can count it. Owned by the sd_*StreamFile helpers below;
     * reset at every open, touched only by the SD task.
     * fileUnsyncedBytes: bytes written since the last sync that really ran.
     * fileSyncFailed: a sync or close has failed since the last write. */
    bool fileSyncFailed;
    uint32_t fileUnsyncedBytes;

    /* #924: the session's manifest. ONE file per streaming session, opened at
     * the session's first stream-file open and closed in UNMOUNT_DISK, so the
     * feature costs exactly one extra f_open(CREATE) per session -- NOT one
     * per rotation, which is the #689 FatFs O(directory) wedge this design was
     * chosen to avoid (see the issue).
     *
     * manifestOpenAttempted is what makes "exactly one" true even when the
     * open FAILS: without it a failed create would be retried at every
     * rotation, which is that same O(N) create pattern wearing a different
     * hat. Both are reset where fileCounter is, in UNMOUNT_DISK.
     *
     * Same single-task ownership as fileCrcRunning above. */
    SYS_FS_HANDLE manifestHandle;
    bool manifestOpenAttempted;
    /* ⛔⛔ #1124 r40 finding 1: OWNERSHIP OUTLIVES THE HANDLE.
     *
     * The gate used to recognise this session's manifest only by its LIVE
     * handle. #1031's error recovery closes the manifest, unmounts (which
     * invalidates the handle) and continues the SAME session in the next part
     * -- so the continuation saw its own manifest as somebody else's: refused
     * by default, and with the overwrite grant DELETED as stale, after which
     * manifestOpenAttempted stopped it ever being recreated.
     *
     *   manifestOwnedBySession  this session CREATED the manifest at its
     *                           manifest path (set on the successful create
     *                           only; cleared where manifestOpenAttempted is);
     *   manifestBytes           bytes written to it (some may still be only in
     *                           FatFs's cache). A shorter file is what a card
     *                           drop leaves, and is resumed from its durable
     *                           boundary (#1422, manifestBytesSynced below);
     *                           the LONGEST a reopen claims is
     *                           manifestBytesClaim, below;
     *   manifestResumePending   recovery closed it mid-session; the next
     *                           stream-file open reopens it for APPEND rather
     *                           than through the create path, which truncates.
     *
     * Same single-task ownership as manifestHandle. */
    bool manifestOwnedBySession;
    bool manifestResumePending;
    uint32_t manifestBytes;
    uint32_t manifestLines;      // lines appended this session (diagnostics)
    /* ⛔ #1124 r11 finding 1: set when a short write left an UNTERMINATED
     * fragment in the manifest and the newline that would have closed it also
     * failed. Once set, nothing more is appended this session.
     *
     * The alternative -- appending anyway -- is the defect: FatFs does not
     * latch a write error, so the handle stays usable, and once a truncation
     * frees clusters the NEXT record is written directly onto the partial
     * line. The result is one merged record that LOOKS well-formed and is
     * wrong, which is worse than a manifest that stops early. A reader can see
     * a missing trailing newline; it cannot see two records fused into one.
     *
     * A flag rather than invalidating the handle, because UNMOUNT_DISK calls
     * sd_CloseSessionManifest() regardless -- the handle is still needed for
     * that close to flush the directory entry. Lives in gSDCardData, already
     * allocated, so it adds no new static and needs no STATIC_POOL payment. */
    bool manifestFragmentPending;
    /* #1422 (operator ruling 2026-12-11: after a card drop, resume and
     * rewrite the lost records so the index is complete). The manifest is
     * synced at the periodic flush (and early only when the queue below is
     * full), so what a drop can lose is the records written since the last
     * good sync -- and those are held here as text until a sync confirms them.
     *
     *   manifestBytesSynced  the durable boundary: bytes a successful sync or
     *                        close put on the card. Always a LINE END, never
     *                        inside a fragment, so a resume that writes from
     *                        it cannot append onto one (#1124 r11).
     *   manifestPending      the records since that boundary, oldest first;
     *                        cleared only by a sync or close that succeeds.
     *   manifestUnheld       records past the queue's capacity. They are not
     *                        rewritten, so a resume reports the gap by count
     *                        rather than claiming a complete index.
     *   manifestBytesClaim   the longest the file on the card can be from our
     *                        own writes: the most manifestBytes has reached
     *                        since the card last confirmed a size. A resume's
     *                        trim lowers manifestBytes in FatFs's cache only, so
     *                        a second drop before that trim is durable leaves
     *                        the longer file -- still ours (audit r1).
     *   manifestSyncUnconfirmed  a sync or a record write on this handle
     *                        failed, and nothing has landed since. FatFs clears its "modified"
     *                        flag even when the sync fails (ff.c f_sync: the
     *                        flag is cleared after sync_fs whatever it
     *                        returned), so the next sync or close is a no-op
     *                        that reports success. That success confirms
     *                        nothing, and must not make records durable. A
     *                        landed write sets the flag again (f_write), so it
     *                        clears this. */
    uint32_t manifestBytesSynced;
    uint32_t manifestBytesClaim;
    bool manifestSyncUnconfirmed;
    uint8_t manifestPendingCount;
    uint8_t manifestUnheld;
    uint8_t manifestPendingLen[SD_MANIFEST_PENDING_MAX];
    char manifestPending[SD_MANIFEST_PENDING_MAX][SD_MANIFEST_LINE_MAX];

    // Operation result tracking
    bool lastOperationSuccess;   // Result of last completed operation

    // Mount retry tracking
    uint8_t mountRetryCount;
    uint8_t unmountRetryCount;   /* #603: bounded unmount retries */     // Number of consecutive mount failures
    /* #1478: consecutive failed drive selects. INIT does NOT zero it (INIT
     * zeroes mountRetryCount on every pass, which is why the old cycle had no
     * bound); a successful select and a give-up do. */
    uint8_t driveSelectFailures;
    /* #1422: a remount after a write error that is waiting for the card. */
    bool remountWaiting;
    TickType_t remountWaitStart;   /* its first failed attempt */
    TickType_t remountLastTry;     /* its latest attempt */

    // #306: CRC result (populated by COMPUTE_CRC mode)
    volatile bool crcResultValid;
    uint32_t crcResult;
    uint64_t crcLength;
    uint32_t crcRunning;      /* streaming accumulator (task-only access) */

    // Space query result (populated by GET_SPACE mode)
    uint64_t spaceResultFreeBytes;
    uint64_t spaceResultTotalBytes;
    bool spaceResultValid;
    // #503: set true when the WRITE init pre-check found free space
    // below settings.minFreeBytes.  Cleared on every WRITE entry.
    // SCPI side reads this via sd_card_manager_StartupDiskFull() to
    // produce a friendly "out of space" message instead of generic
    // "WRITE timed out."
    //
    // volatile: written by the SD task (priority 5) in CURRENT_DRIVE
    // and CHECK_DISK_FULL states; read by SCPI tasks (USB pri 7, WiFi
    // pri 2) inside the SCPI_StartStreaming poll loop.  Without
    // volatile, -O3 can hoist the read out of the loop or cache it
    // across the vTaskDelay(1), defeating the intended early-exit.
    volatile bool startupDiskFull;

    // #689: set true when a WRITE-mode file create was refused because the
    // target directory already holds >= SD_CARD_MANAGER_MAX_DIR_FILES files
    // (FatFs create is O(dir size) and wedges the SD op timeout on very large
    // directories). Read by SCPI_StartStreaming to surface a precise
    // "directory too full" error instead of a generic "not ready". Same
    // volatile / cross-task (SD task pri 5 writer, SCPI pri 7/2 reader)
    // rationale as startupDiskFull above.
    volatile bool startupDirFull;
    /* #689: which condition set startupDirFull. Same cross-task rationale as
     * the flag above (SD task pri 5 writer, SCPI pri 7/2 readers); a 32-bit
     * enum load/store is atomic on PIC32MZ, so no critical section is needed. */
    volatile SdWriteRefuseReason writeRefuseReason;
    /* ⛔ #1124 / OPERATOR RULING V=A: the overwrite authorisation, CONSUMED.
     *
     * The staged flag lives in the runtime config (what SD:FILE sets and
     * SD:FILE? reports). This is the SESSION'S copy, taken once at arm time
     * while the staged one is cleared in the same critical section. The gate
     * reads THIS, which is what keeps the authorisation in force for the
     * session's own rotation parts while a LATER session needs a fresh ",1".
     *
     * Session-owned rather than re-read from the config on every open, because
     * the config can change under a running session: SD:DIR or SD:FILE from
     * the other SCPI transport would otherwise move or revoke the
     * authorisation mid-rotation. */
    volatile bool overwriteAuthorizedForSession;
    /* ⛔⛔ #1124 r21 / ITEM 1: THE RESOLVED PATH THE AUTHORISATION IS FOR.
     *
     * `overwriteAuthorizedForSession` above is a bare yes. A yes with no
     * subject is a yes about whatever the configuration happens to say when
     * the destructive step finally runs, and those are not the same thing:
     * the opt-in arrives in ONE command naming ONE target, and the open that
     * consumes it happens later, on another task, after an arbitrary number
     * of rotations.
     *
     * So the grant records WHAT it was granted for -- this session's resolved
     * manifest path, which is the identity of the whole part-name space (the
     * configured directory plus name; rotation parts are derived from it and
     * neither field is rewritten in-module, so it is stable for the session's
     * life). The open recomputes it and refuses on any difference. Empty
     * means "no authorisation", which is the fail-closed value.
     *
     * ⚠ This is DEFENCE IN DEPTH, not the primary guard -- see the SD:FILE /
     * SD:DIR claim discussion at the compare site. A backstop is kept anyway
     * because the primary guard is a property of every CURRENT writer, and
     * "enumerate every writer" is exactly the assumption that has failed in
     * this module four rounds running. */
    char overwriteAuthorizedManifest[SD_SESSION_MANIFEST_PATH_MAX];
    // #689: bucketing state. curBucket is the subdirectory index currently
    // being filled (0 == the configured directory itself); bucketPath is its
    // full path, rebuilt only when the bucket changes. bucketFileCountAtStart
    // is the pre-existing occupancy of that bucket, counted ONCE when we enter
    // it, and filesInCurBucket counts what this session has added since — so
    // the fullness test costs no per-rotation re-scan.
    uint32_t curBucket;
    uint32_t bucketFileCountAtStart;
    uint32_t filesInCurBucket;
    char bucketPath[SD_CARD_MANAGER_FILE_PATH_LEN_MAX + 1];
} sd_card_manager_context_t;

sd_card_manager_context_t gSDCardData;
sd_card_manager_settings_t *gpSDCardSettings;

/* #1479: completion binding (see sd_card_manager_op_ticket_t in the header).
 *
 * gSdOpTicket is the ticket of the one waited operation whose completion is
 * not yet published; gSdOpResult holds the last published completion for each
 * transport, so a slow waiter (app_WifiTask runs at priority 2, below the SD
 * task and the USB task) still finds its own record after another transport's
 * operation has completed. Every field is read and written inside a critical
 * section. Reset in sd_card_manager_Init (#409: .bss is not reliably zeroed). */
typedef struct {
    uint32_t gen;   /* the ticket this record completes; 0 = none */
    bool ok;        /* that operation's lastOperationSuccess */
    /* GET_SPACE only: that query's own reading, copied at publish. The shared
     * spaceResult* cache can be cleared by a later operation (CURRENT_DRIVE
     * invalidates it) before a slow waiter collects -- fw#1501 r1. */
    bool spaceValid;
    uint64_t freeBytes;
    uint64_t totalBytes;
} sd_op_result_t;

static uint32_t gSdOpTicketSeq;                  /* last generation issued */
static sd_card_manager_op_ticket_t gSdOpTicket;  /* the unpublished ticket */
static sd_card_manager_mode_t gSdOpTicketMode;   /* the operation it waits on */
static volatile bool gSdOpTicketPending;         /* opened, not yet published */
static sd_op_result_t gSdOpResult[2];            /* [0] USB, [1] WiFi/TCP */
/* The generation the SD task STARTED its current operation under (latched in
 * INIT, sd_OpLatchRunning); 0 = not a ticketed operation. A completion
 * publishes only into that generation. Matching on the mode alone let a late
 * completion fill a NEWER ticket of the same mode: an operation outlives its
 * waiter's timeout (the ticket is abandoned), finishes and stores IDLE, and
 * before it signals a new handler claims, opens a same-mode ticket and arms --
 * the old result then answered the new command (fw#1501 r1, both legs). */
static uint32_t gSdOpRunGen;

static unsigned sd_OpSlot(sd_card_manager_reply_target_t waiter) {
    return (waiter == SD_CARD_REPLY_WIFI_TCP) ? 1u : 0u;
}

/* Caller holds the critical section. */
static void sd_OpPublishLocked(bool ok) {
    sd_op_result_t *r = &gSdOpResult[sd_OpSlot(gSdOpTicket.waiter)];
    r->ok = ok;
    if (gSdOpTicketMode == SD_CARD_MANAGER_MODE_GET_SPACE) {
        r->spaceValid = gSDCardData.spaceResultValid;
        r->freeBytes = gSDCardData.spaceResultFreeBytes;
        r->totalBytes = gSDCardData.spaceResultTotalBytes;
    } else {
        r->spaceValid = false;
    }
    r->gen = gSdOpTicket.gen;
    gSdOpTicketPending = false;
}

/* #1479 (fw#1501 r1): the SD task calls this where it STARTS an operation
 * (INIT, mode != NONE). The handler opens its ticket before it writes `mode`,
 * so the pending ticket here is the one this operation completes; with none
 * pending (a WRITE session, a FORMAT) nothing is waited on. */
static void sd_OpLatchRunning(void) {
    taskENTER_CRITICAL();
    gSdOpRunGen = gSdOpTicketPending ? gSdOpTicket.gen : 0u;
    taskEXIT_CRITICAL();
}

/* #1479: every completion signal goes through here, never a bare give.
 * `completed` is the operation this site finishes; it publishes only when it
 * is the operation the pending ticket waits on, so the end of some other
 * operation (a WRITE session, a FORMAT, a CRC) can never complete a waited
 * one. The record is published BEFORE the token is given, and the claim gate
 * (sd_card_manager_TryClaim) keeps the ticket from being re-stamped until it
 * is, so the publish always names the operation that just ended. */
static void sd_OpSignalComplete(sd_card_manager_mode_t completed) {
    taskENTER_CRITICAL();
    if (gSdOpTicketPending && gSdOpTicket.gen == gSdOpRunGen &&
            gSdOpTicketMode == completed) {
        sd_OpPublishLocked(gSDCardData.lastOperationSuccess);
    }
    taskEXIT_CRITICAL();
    xSemaphoreGive(gSDCardData.opCompleteSemaphore);
}

/* #1479: the ERROR state. It can run after the failing site has already
 * cleared `mode`, so it cannot name the operation; it fails whichever ticket
 * is pending -- the operation that ended in ERROR, or one an un-claimed
 * teardown replaced before it could complete.
 *
 * #1474: AN ANSWERED OPERATION MUST NOT STILL BE ABLE TO RUN. A failed drive
 * select leaves the mode armed for the re-mount to retry (#1478). Failing the
 * ticket there answered the command while its operation was still to come:
 * SD:DELete said -200 and then deleted the file, and SD:LISt? sent a whole
 * listing after it had returned. So a waited operation that is still armed
 * either has that retry coming (driveSelectFailures != 0: a successful select
 * zeroes it) and keeps its ticket -- INIT latches the same generation again
 * and the retry's own result answers -- or it is disarmed here, in the same
 * critical section that answers it. */
static void sd_OpSignalFailed(void) {
    taskENTER_CRITICAL();
    if (gSdOpTicketPending && gSdOpTicket.gen == gSdOpRunGen) {
        const bool armed = (gpSDCardSettings->mode == gSdOpTicketMode);
        if (!armed || gSDCardData.driveSelectFailures == 0U) {
            if (armed) {
                gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
            }
            sd_OpPublishLocked(false);
        }
    }
    taskEXIT_CRITICAL();
    xSemaphoreGive(gSDCardData.opCompleteSemaphore);
}

/* #1474: the end of UNMOUNT_DISK, the one state every teardown and every
 * retry passes through. A started operation whose mode is gone by here was
 * torn down (standby, a suspend, SD:ENAble 1 from the other transport), so no
 * retry will answer it: fail it now, not at its waiter's timeout. A mode still
 * armed is a retry on its way to INIT, and a ticket opened since the last
 * INIT has not started (its generation is not the running one); both are left
 * alone. */
static void sd_OpSignalTornDown(void) {
    bool failed = false;
    taskENTER_CRITICAL();
    if (gSdOpTicketPending && gSdOpTicket.gen == gSdOpRunGen
            && gpSDCardSettings->mode != gSdOpTicketMode) {
        sd_OpPublishLocked(false);
        failed = true;
    }
    taskEXIT_CRITICAL();
    if (failed) {
        xSemaphoreGive(gSDCardData.opCompleteSemaphore);
    }
}

/* #914: file-scope so the open-failure path (below) and the READ_FROM_FILE
 * paths (further down) send the identical literal instead of each carrying its
 * own copy. Flash-resident string literals; safe to hand out from either site
 * because the reply path COPIES (DataReadyCB hands the pointer to
 * sd_reply_write_usb/_tcp, which write into their own buffers rather than
 * DMA-ing from the caller's) -- same reasoning as the SD:LISt? end markers
 * above.
 *
 * eofMarker ends every SD:GET reply that sent either all of its content or
 * none: a complete file, a genuinely empty file, and -- see the open-failure
 * block below -- a file that never opened. */
static const char eofMarker[] = "__END_OF_FILE__";
/* #725: the MID-TRANSFER failure terminator, and only that. It exists for the
 * one case where a plain EOF would be a lie with consequences: content has
 * already streamed, so EOF would hand the host a TRUNCATED file that looks
 * complete -- on a data-acquisition product, the tail of a measurement lost
 * silently. It is deliberately NOT sent for an open failure, where nothing has
 * gone out and that argument has no purchase; see the open-failure block for
 * why sending it there is actively harmful. WHICH failure occurred is carried
 * by the SCPI error queue (sd_card_manager_LatchAsyncError) and SYST:LOG?, not
 * by the marker. */
static const char transferErrorMarker[] = "__TRANSFER_ERROR__";

/* ===== fw#1265: the TAGGED SD:GET, glue between the state machine and
 * sd_get_frame.h ========================================================
 *
 * An UNTAGGED GET never reaches any of this: every entry below is behind
 * `opGetTagValid`, and the untagged statements in OPEN_FILE and
 * READ_FROM_FILE are unchanged (the diff against main differs from them only
 * in indentation). The wire format, the padding rule and the end line live in
 * sd_get_frame.h, which tests/host compiles directly.
 *
 * The file size is measured when the file is opened and framed from then on:
 * the claim (#829) stops another SD command touching the file in between, and
 * the end of the transfer re-reads the size to notice a change anyway. */
static int32_t gSdGetDeclared = -1;

typedef struct {
    TickType_t lastYield;
} sd_get_ctx_t;

static size_t sd_get_op_emit(void *ctx, const uint8_t *p, size_t n) {
    (void) ctx;
    return sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ,
                                       (uint8_t *) p, n);
}

static int32_t sd_get_op_file_size(void *ctx) {
    (void) ctx;
    if (gSDCardData.fileHandle == SYS_FS_HANDLE_INVALID) {
        return -1;
    }
    return (int32_t) SYS_FS_FileSize(gSDCardData.fileHandle);
}

static int32_t sd_get_op_read(void *ctx, uint8_t *buf, size_t max) {
    (void) ctx;
    if (gSDCardData.fileHandle == SYS_FS_HANDLE_INVALID) {
        LOG_E("[SD] Transfer ABORTED: file handle invalid");
        return -1;
    }
    const size_t r = SYS_FS_FileRead(gSDCardData.fileHandle, buf, max);
    if (r == (size_t) -1) {
        LOG_E("[SD] Transfer ERROR: tagged GET read failed");
        return -1;
    }
    return (int32_t) r;
}

/* Consumes the request, as the untagged loop does. */
static bool sd_get_op_abort(void *ctx) {
    (void) ctx;
    if (gUsbReplyAbandoned) {
        /* fw#1361: not an SD:ABORt. The next emit comes back short and
         * sd_get_run ends without padding or an end line. */
        return false;
    }
    if (gTransferAbortRequested) {
        gTransferAbortRequested = false;
        LOG_E("[SD] Transfer ABORTED (tagged GET)");
        return true;
    }
    return false;
}

/* The untagged loop's once-a-second yield, so a long download still lets lower
 * priority tasks run. */
static void sd_get_op_yield(void *ctx) {
    sd_get_ctx_t *c = (sd_get_ctx_t *) ctx;
    if ((xTaskGetTickCount() - c->lastYield) >= pdMS_TO_TICKS(1000)) {
        vTaskDelay(pdMS_TO_TICKS(1));
        c->lastYield = xTaskGetTickCount();
    }
}

static void sd_get_ops_fill(sd_get_ops_t *o, sd_get_ctx_t *c) {
    c->lastYield = xTaskGetTickCount();
    o->ctx = c;
    o->emit = sd_get_op_emit;
    o->file_size = sd_get_op_file_size;
    o->read = sd_get_op_read;
    o->abort_requested = sd_get_op_abort;
    o->yield = sd_get_op_yield;
}

/* A failure BEFORE any data (the file would not open, ...): header, empty
 * block and end line in one message. */
static void sd_get_end_before_data(sd_get_end_t why) {
    sd_get_ctx_t c;
    sd_get_ops_t o;
    sd_get_ops_fill(&o, &c);
    (void) sd_get_finish(&o, gpSDCardSettings->opGetTag, false, 0u, 0u, why);
}

/* READ_FROM_FILE for a tagged GET: the transfer, the end line, and the same
 * teardown the untagged normal exit performs (close, priority, mutex, mode,
 * state), in the same order, minus its sd_wait_usb_drain() (the USB ring is
 * FIFO, so the end line cannot overtake the data). */
static void sd_get_read_tagged(TaskHandle_t task, UBaseType_t prio,
                               size_t maxRead) {
    sd_get_ctx_t c;
    sd_get_ops_t o;
    sd_get_ops_fill(&o, &c);

    if (maxRead == 0U) {
        LOG_E("[SD] Buffer too small for read (%u < %u) - aborting GET",
              (unsigned)gSdSharedBufferSize, (unsigned)SD_READ_ALIGNMENT_SIZE);
    }
    gTransferAbortRequested = false;
    (void) sd_get_run(&o, gpSDCardSettings->opGetTag, gSdGetDeclared,
                      gSdSharedBuffer, maxRead);
    /* A transport that gave up requested an abort; it is consumed here. */
    gTransferAbortRequested = false;

    if (gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID) {
        if (SYS_FS_FileClose(gSDCardData.fileHandle) == SYS_FS_RES_FAILURE) {
            LOG_E("[SD] Failed to close file after read complete, error=%d",
                  SYS_FS_Error());
        }
        gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
    }
    vTaskPrioritySet(task, prio);
    if (gSDOpMutex) {
        xSemaphoreGive(gSDOpMutex);
    }
    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
}

/* #914: per-transport, one-deep latch for a failure the SD TASK detects AFTER
 * the SCPI handler that armed the operation has already returned SCPI_RES_OK
 * (e.g. a GET whose file will not open). The SD task owns no scpi_t and must
 * not touch one directly: SCPI_ErrorPush is two things at once -- an UNLOCKED
 * mutation of the transport context's error fifo (libscpi/src/fifo.c has no
 * locking anywhere), and a TRANSPORT WRITE (SCPI_ErrorEmit -> interface->error
 * -> SCPI_WriteWithRetry's ~1 s retry budget). Called from here that would
 * race the owning transport task's own queue pushes/pops (the #999 hazard
 * class) and interleave "**ERROR: ..." into the SD reply this task is itself
 * streaming.
 *
 * So this task only RECORDS the code plus who asked; the transport task drains
 * it into its OWN context at the next command boundary via
 * SCPI_DrainDeferredSdError (SCPIInterface.c), called from its UsbCdc.c /
 * wifi_tcp_server.c command-complete handler, before SCPI_Input.
 *
 * ONE SLOT PER TRANSPORT, not one globally. #829 makes the SD manager
 * single-owner, so only one GET is ever in flight -- but a latched failure
 * lives until ITS transport's next command boundary, and `mode = NONE` on the
 * failure path releases the claim immediately, so the other transport is free
 * to arm and fail its own GET inside that window. A single slot let the second
 * failure overwrite the first, and the first transport then drained nothing
 * and read "No error" -- not the wrong code, NO code, which is the exact
 * silence #914 exists to remove, reintroduced one level down. Two slots make
 * the transports independent. Newest-wins is still right WITHIN a slot: a
 * client asks about the failure it just provoked.
 *
 * Each slot also carries the TCP connection generation the operation was armed
 * for (#599's replyGeneration; 0 and meaningless for USB). A client that
 * disconnects before its next command leaves its slot loaded, and disconnect
 * clears nothing that would help: wifi_tcp_server_CloseClientSocket() resets
 * buffers only -- it does not bump the generation and does not reset
 * client->scpiContext (microrl_init / CreateSCPIContext run once, behind
 * isInitDone). The SCPI error queue is cleared when the next connection's
 * first chunk arrives (#1713), but this slot is not in that queue, and the
 * drain runs at that chunk's first command, after the clear. So without the generation
 * the NEXT client to take the single TCP slot drains the previous client's
 * error on its first command. This is the same invariant, by the same
 * mechanism, that sd_card_manager_DataReadyCB already applies to the streamed
 * reply itself (app_freertos.c).
 *
 * Concurrency. Writer: app_SDCardTask ONLY -- sd_card_manager_ProcessState()
 * is called from exactly two places, app_freertos.c (inside
 * app_SDCard_GracefulShutdown, "we ARE the SD task") and the task loop, both
 * on that task. Readers: app_USBDeviceTask (pri 7) for [SD_CARD_REPLY_USB],
 * app_WifiTask (pri 2) for [SD_CARD_REPLY_WIFI_TCP] -- one reader per slot,
 * and a reader never touches the other's slot. The critical section stays
 * anyway, because the take is a read-modify-write over a TWO-field struct:
 * `volatile` would make each aligned 32-bit field's own load/store atomic
 * (docs/MCU_REFERENCE.md) and still let a reader pair a new code with an old
 * generation. */
#define SD_ASYNC_ERR_SLOT_COUNT  ((int)SD_CARD_REPLY_WIFI_TCP + 1)

typedef struct {
    int32_t  code;        /* 0 = nothing pending */
    uint32_t generation;  /* conn generation it was latched for; 0 = USB */
} sd_async_error_slot_t;

/* Funded by the 512 B #914 trim in StreamingBufferPool.c's STATIC_POOL_SIZE
 * (16 B of actual BSS; paid at the established 512 B quantum). */
static sd_async_error_slot_t gSdAsyncError[SD_ASYNC_ERR_SLOT_COUNT];

void sd_card_manager_LatchAsyncError(int32_t scpiError,
                                     sd_card_manager_reply_target_t target,
                                     uint32_t generation) {
    if (((int)target < 0) || ((int)target >= SD_ASYNC_ERR_SLOT_COUNT)) {
        return;   /* unreachable today; costs nothing and cannot corrupt BSS */
    }
    taskENTER_CRITICAL();
    gSdAsyncError[target].code = scpiError;
    gSdAsyncError[target].generation = generation;
    taskEXIT_CRITICAL();
}

int32_t sd_card_manager_TakeAsyncError(sd_card_manager_reply_target_t target,
                                       uint32_t generation) {
    int32_t err = 0;
    if (((int)target < 0) || ((int)target >= SD_ASYNC_ERR_SLOT_COUNT)) {
        return 0;
    }
    taskENTER_CRITICAL();
    if (gSdAsyncError[target].code != 0) {
        if (gSdAsyncError[target].generation == generation) {
            err = gSdAsyncError[target].code;
        }
        /* Cleared either way. A mismatch means the connection that provoked
         * the failure is gone and this caller is its successor on the single
         * TCP slot: the error is not ours to report, and it can never match
         * again (the generation only increases), so holding it would just park
         * dead state in BSS for the life of the boot. */
        gSdAsyncError[target].code = 0;
        gSdAsyncError[target].generation = 0;
    }
    taskEXIT_CRITICAL();
    return err;
}

/* #914: SYS_FS_Error() -> a SCPI code the host can act on.
 *
 * Deliberately three-way, not a FatFs taxonomy. The only distinction a client
 * can act on is "the name you asked for is not there" (fix the name) vs "the
 * storage is not usable" (fix the card or the mount); everything else collapses
 * into the second, and SYST:LOG? still carries the exact SYS_FS_ERROR for
 * anyone who needs to tell NOT_READY from NO_FILESYSTEM.
 *
 * SYS_FS_FileOpen sets errorValue on every path that can return
 * HANDLE_INVALID -- including `errorValue = (SYS_FS_ERROR)fileStatus` for the
 * native-FS result (sys_fs.c) -- so the default arm is never reached with a
 * stale OK in practice; it is defensive. */
static int32_t SdAsyncErrorForFsError(SYS_FS_ERROR fsErr) {
    switch (fsErr) {
    case SYS_FS_ERROR_NO_FILE:      /* FR_NO_FILE  -- the name is not there  */
    case SYS_FS_ERROR_NO_PATH:      /* FR_NO_PATH  -- the directory is not   */
        return SD_ASYNC_ERR_FILE_NOT_FOUND;
    case SYS_FS_ERROR_INVALID_NAME: /* FR_INVALID_NAME / bad volume prefix   */
        return SD_ASYNC_ERR_FILE_NAME_ERROR;
    default:
        /* NOT_READY (no card), NO_FILESYSTEM (unmounted/unformatted),
         * DISK_ERR, DENIED, LOCKED, TOO_MANY_OPEN_FILES, NOT_ENOUGH_CORE:
         * the storage, not the name, is the problem. */
        return SD_ASYNC_ERR_MASS_STORAGE;
    }
}

size_t __attribute__((weak)) sd_card_manager_DataReadyCB(sd_card_manager_mode_t mode, uint8_t *pDataBuff, size_t dataLen) {
    return 0u;
}

/* #1422: SYST:STOR:SD:FAILNext 3's consume, called by SDCardWrite after every
 * successful write. Counts only a live session's writes (WRITE_TO_FILE) and
 * fires once, at SD_FAILNEXT_CARD_DROP_AFTER_BYTES. Kept out of SDCardWrite so
 * the host harnesses that compile SDCardWrite's real body stub one call. */
extern void DRV_SDSPI_RequestDetach(SYS_MODULE_OBJ object, uint32_t holdMs);
extern bool DRV_SDSPI_CancelDetach(SYS_MODULE_OBJ object);

static void sd_FailNextCardDropAfterWrite(uint32_t written) {
    bool dropNow = false;
    if (!gFailNextCardDrop || (gSDCardData.currentProcessState !=
            SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE)) {
        return;
    }
    taskENTER_CRITICAL();
    if (gFailNextCardDrop) {
        uint32_t seen = gCardDropBytesSeen + written;
        gCardDropBytesSeen = (seen < gCardDropBytesSeen) ? UINT32_MAX : seen;
        if (gCardDropBytesSeen >= SD_FAILNEXT_CARD_DROP_AFTER_BYTES) {
            gFailNextCardDrop = false;
            dropNow = true;
        }
    }
    taskEXIT_CRITICAL();
    if (dropNow) {
        DRV_SDSPI_RequestDetach(0, SD_FAILNEXT_CARD_DROP_HOLD_MS);
        /* #1518: only requested. The driver logs the drop when it happens. */
        LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext 3 consumed - card drop "
              "requested.");
    }
}

/* #1474: a GET that fails BEFORE its file is open ends the way #914 made a
 * failed open end: the error is latched for the issuing transport, then the
 * reply is terminated. The host gets a terminator AND a SYST:ERR? entry rather
 * than silence. Before #1474 only the failed open did this; a card that would
 * not mount, mounted with an unsupported filesystem, or whose drive could not
 * be selected sent neither, and an untagged GET was left waiting for a marker
 * that never came (measured on #1474, 3/3).
 *
 * One definition so the four sites cannot drift. A no-op unless the mode is
 * READ; call it before `mode` is cleared. */
static void sd_get_fail_before_open(int32_t scpiError) {
    if (gpSDCardSettings == NULL ||
        gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_READ) {
        return;
    }
    /* #914: LATCH FIRST, THEN send the marker.
     *
     * DataReadyCB is not a store -- it drives a real
     * transport write and yields, and on USB the draining
     * task OUTRANKS this one (app_USBDeviceTask pri 7 vs
     * app_SDCardTask pri 5, docs/MCU_REFERENCE.md). With
     * the latch second, a host that saw the terminator
     * and immediately asked SYST:ERR? could be answered
     * "No error" -- marker out, latch not yet written --
     * which is the #747 signature this fix exists to
     * remove, reintroduced through a narrower window.
     * Latching first makes the marker's visibility imply
     * the error is already recorded.
     *
     * ⛔ AN EARLIER REVISION OF THIS PARAGRAPH SAID a host
     * that pipelines its next command "may see the
     * '**ERROR:' line ahead of the marker. That is ordering
     * noise, not loss." BOTH HALVES WERE WRONG, and the
     * audit found the consequence as a HIGH: there is no
     * ordering to reason about, because the drain must not
     * put an "**ERROR:" line on the wire AT ALL. It used
     * to, and because the drain runs at a command boundary
     * the line landed immediately before the NEXT
     * command's response -- prefixing a subsequent
     * successful SD:GET with error text, which a
     * marker-delimited receiver stores as file content.
     * Not noise: corruption, and it needed no pipelining.
     *
     * SCPI_DrainDeferredSdError is now queue-only (see its
     * comment in SCPIInterface.c), so the error reaches the
     * client through SYSTem:ERR? and the log, never as
     * bytes in a reply -- which is the project rule this
     * paragraph had been quietly describing an exception
     * to. The latch-before-marker ordering above still
     * matters and is unchanged; binding the push to this
     * task remains unsafe for the reason
     * sd_card_manager_LatchAsyncError documents.
     *
     * Both operands are read into locals before the call
     * for the same reason. The #829 claim is still held
     * here so they cannot change -- but reading them across
     * a yielding call would make this code's correctness a
     * fact about #829's timing rather than about itself. */
    const sd_card_manager_reply_target_t replyTarget =
            gpSDCardSettings->replyTarget;
    const uint32_t replyGeneration =
            gpSDCardSettings->replyGeneration;
    sd_card_manager_LatchAsyncError(
            scpiError,
            replyTarget, replyGeneration);
    if (gpSDCardSettings->opGetTagValid) {
        /* fw#1265: a tagged GET answers `#SDGET <tag>`,
         * an empty block and `FAILED open`, from the one
         * end-line function. */
        sd_get_end_before_data(SD_GET_END_OPEN);
    } else {
        sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ,
                (uint8_t*)eofMarker, sizeof(eofMarker) - 1);
    }
}

/* #1445: the stream file's bytes since its last real sync.
 *
 * A written byte reaches the card only when FatFs syncs the file (a close
 * syncs too). When a card is lost, everything since the last sync is lost with
 * it, and nothing used to count it. The close's own result cannot tell: after
 * a failed sync it usually returns success, because f_sync clears FA_MODIFIED
 * even when its directory write failed (ff.c), so the sync inside f_close has
 * nothing left to do. Hence the rule in sd_NoteStreamSync: after a failure, a
 * success proves nothing until something more has been written.
 *
 * totalBytesFlushPending is not this number. It counts a chunk when it is
 * extracted, so it includes one whose write failed (already counted as a
 * discard), and a periodic sync zeroes it while an extracted chunk can still
 * be waiting to be written.
 *
 * The count is an upper bound when a sync reports failure after its data
 * landed, or when the close's retry of a failed sync really worked. */
static void sd_NoteStreamWrite(uint32_t written) {
    if (written > 0u) {
        gSDCardData.fileUnsyncedBytes += written;
        gSDCardData.fileSyncFailed = false;
    }
}

static void sd_NoteStreamSync(SYS_FS_RESULT result) {
    if (result != SYS_FS_RES_SUCCESS) {
        gSDCardData.fileSyncFailed = true;
    } else if (!gSDCardData.fileSyncFailed) {
        gSDCardData.fileUnsyncedBytes = 0u;
    }
}

static SYS_FS_RESULT sd_SyncStreamFile(void) {
    const SYS_FS_RESULT result = SYS_FS_FileSync(gSDCardData.fileHandle);
    sd_NoteStreamSync(result);
    return result;
}

static SYS_FS_RESULT sd_CloseStreamFile(void) {
    const SYS_FS_RESULT result = SYS_FS_FileClose(gSDCardData.fileHandle);
    sd_NoteStreamSync(result);
    return result;
}

/* Call where the handle is given up, before the file's manifest record: the
 * record is marked, because the file may be shorter than it states.
 * A close that fails and KEEPS the handle (rotation) must not call this; the
 * unmount that follows does. */
static void sd_BookUnsyncedTail(void) {
    const uint32_t lost = gSDCardData.fileUnsyncedBytes;
    gSDCardData.fileUnsyncedBytes = 0u;
    if (lost > 0u) {
        gSDCardData.fileRecordIsPrefix = true;
        Streaming_ReportSdDiscard(lost);
        LOG_E("[SD] file closed with %u byte(s) not confirmed on the card - "
              "counted as dropped", (unsigned)lost);
    }
}

static int SDCardWrite() {
    int writeLen = -1;
    if (gSDCardData.fileHandle == SYS_FS_HANDLE_INVALID) {
        goto __exit;
    }
    /* #1031: see sessionWriteIssued. */
    if (gSDCardData.currentProcessState ==
            SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE) {
        gSDCardData.sessionWriteIssued = true;
    }

    /* #981: test/bench hook -- see gFailNextWrite above. Consume the arm and
     * fail, WITHOUT issuing the real write: the point is to exercise the
     * callers' failure accounting, not to put the card in a novel state.
     *
     * Placed AFTER the handle check on purpose. A call with no open file
     * already returns -1 without touching the card, so consuming the arm there
     * would burn it on a write that never was, and a test arming while the log
     * is between files would silently get no injected failure at all. Here the
     * arm can only be consumed by a call that was about to write real bytes.
     *
     * Test-and-clear under a critical section (read-modify-write across the
     * arming SCPI task and this one); the LOG_E is outside it, because logging
     * with interrupts masked is exactly what #525 cost us. -1 is the value
     * SYS_FS_FileWrite itself reports a failure with, so every caller's
     * existing error arm is reached unchanged.
     *
     * WHICH CALLER MAY CONSUME THE ARM, AND WHY IT IS NOT ALL FIVE. An earlier
     * revision of this comment sorted the five call sites on ONE axis --
     * "the drain sites report, the ordinary site does not" -- and drew the
     * safety conclusion from that sort. It is the wrong axis to draw it from:
     * two of the four "drain" sites are exactly as destructive as the ordinary
     * one. The sites differ on two INDEPENDENT axes:
     *
     *   axis 1, ACCOUNTING -- does the failure arm call
     *     Streaming_ReportSdDiscard() for the chunk it abandons?
     *   axis 2, SESSION INTEGRITY -- does the failure arm set
     *     currentProcessState = ERROR, i.e. does it ITSELF start the
     *     ERROR -> UNMOUNT_DISK -> INIT -> OPEN_FILE(WRITE_PLUS) remount that
     *     TRUNCATES the log file? (Full chain in gFailNextWrite's block
     *     comment; it destroys already-recorded data, it is not "the session
     *     ends".)
     *
     *   call site                      reports?  starts a truncating teardown?
     *   ---------------------------------------------------------------------
     *   ordinary WRITE_TO_FILE write      no       YES
     *   rotation pending-flush            yes      YES
     *   rotation buffer drain             yes      YES
     *   UNMOUNT_DISK pending-flush        yes      no -- already tearing down
     *   UNMOUNT_DISK buffer drain         yes      no -- already tearing down
     *
     * Only the last two are safe, and currentProcessState == UNMOUNT_DISK
     * separates them EXACTLY: both run at the top of that case before anything
     * reassigns the field, while the other three run under WRITE_TO_FILE. So
     * the test-and-clear below is gated on it -- no new parameter threaded
     * through five callers, and no way for a future sixth caller to opt itself
     * in by accident. A concurrent SCPI teardown (pri 7, preempting this pri-5
     * task) can only force the field to DEINIT, never to UNMOUNT_DISK, so that
     * race can only make the gate REFUSE -- never admit at an unsafe site.
     *
     * WHAT A TEST PROVES WITH THIS. Arm at any time, including mid-stream (the
     * arm is simply not taken while ordinary writes run), then stop the
     * session. An unmount drain consumes it, reports the abandoned chunk via
     * Streaming_ReportSdDiscard(), and SdDroppedBytes moves -- deterministic,
     * with no race to win. Those are the #915/#979 paths. If
     * SYST:STOR:SD:FAILNext? still reads 1 afterwards, no teardown write had
     * data to issue; the arm is intact, so just retry.
     *
     * Be precise about what the gate guarantees, since overclaiming here is
     * what this comment is a correction of: it guarantees the hook cannot
     * CAUSE a truncating teardown, not that no truncation can accompany one.
     * An UNMOUNT_DISK reached from a REAL error while `mode` is still WRITE
     * remounts (and, before #1031, truncated) on that path regardless -- that was
     * already in motion before the arm was taken, and the arm neither started
     * it nor changed its outcome. On the ordinary stop this test uses, SCPI
     * has cleared `mode`, so INIT does not remount and nothing is truncated.
     * What the arm DOES cost, every time, is the in-flight chunk it abandons
     * (up to one writeBufferSize of the session's tail) -- reported, never
     * silent, and the same cost a genuine transient failure there would have.
     *
     * WHAT IT CANNOT PROVE, recorded so the gap is never mistaken for
     * coverage: the ROTATION drains' textually identical #825/#838 reporting,
     * and the ordinary site's deliberate NON-reporting. Both stay
     * source-review-only. That is a "fixed one site, left the twin" shape and
     * it is accepted knowingly, because the only way to reach those sites is
     * to let an arm start a teardown that truncates the operator's log -- and
     * the coverage was never reliable even then: ordinary writes run
     * continuously while a rotation flush needs a MAXSize crossing in the same
     * pass, so which site caught the arm was a coin flip whose losing side
     * destroyed data. Closing that gap needs a mechanism that cannot be armed
     * on a shipped device; it is not a reason to widen this gate.
     *
     * The hook stays a PURE STIMULUS either way: it returns -1, the value
     * SYS_FS_FileWrite itself reports a real failure with, and accounts for
     * nothing on its own -- the callers' accounting IS the thing under test. */
    bool injectWriteFailure = false;
    bool injectSessionWriteFailure = false;
    taskENTER_CRITICAL();
    if (gFailNextWrite &&
            gSDCardData.currentProcessState ==
                    SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK) {
        gFailNextWrite = false;
        injectWriteFailure = true;
    }
    if (!injectWriteFailure && gFailNextSessionWrite &&
            gSDCardData.currentProcessState ==
                    SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE) {
        gFailNextSessionWrite = false;
        injectSessionWriteFailure = true;
    }
    taskEXIT_CRITICAL();
    if (injectSessionWriteFailure) {
        LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext 2 consumed - %u-byte "
              "session write forced to FAIL. NOT a card fault.",
              (unsigned)gSDCardData.writeBufferLength);
        writeLen = -1;
        goto __exit;
    }
    if (injectWriteFailure) {
        /* Worst case 118 bytes (108 literal + 10 for an unbounded %u), 7 under
         * Logger's 125-byte ceiling. Was 174 worst case and truncated MID-WORD
         * at "This is NOT a card fau", destroying exactly the clause the wiki
         * row promises -- that SYST:LOG? never reads as a genuine card fault.
         * "teardown-drain" now carries what "the session was already tearing
         * down" spelled out, so the remedy survives in full. No max= bound is
         * asserted on the %u: writeBufferLength is bounded by
         * SD_CARD_MANAGER_CONF_WBUFFER_SIZE (65536, 5 digits), but the message
         * fits the unbounded 10-digit worst case anyway, so the fit does not
         * rest on a bound that would have to be proved and re-proved. */
        LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext consumed - %u-byte "
              "teardown-drain write forced to FAIL. NOT a card fault.",
              (unsigned)gSDCardData.writeBufferLength);
        writeLen = -1;
        goto __exit;
    }

    const uint8_t* src = gSDCardData.writeBuffer
                       + gSDCardData.sdCardWriteBufferOffset;
    TickType_t startTick = xTaskGetTickCount();
    writeLen = SYS_FS_FileWrite(gSDCardData.fileHandle, (const void *) src,
            gSDCardData.writeBufferLength);
    SD_CheckFsOpDuration(startTick, "FileWrite", writeLen);
    if (writeLen <= 0) {
        /* #924 (round-3 audit HIGH): ONE site, deliberately. This is the only
         * place that knows a real SYS_FS_FileWrite failed, and it is the same
         * function that owns the "fileCrcRunning covers precisely the bytes in
         * currentFileBytes" invariant -- so the fault is recorded where the
         * invariant is maintained rather than in each caller's error arm. The
         * callers' arms are several and enumerating them is the mistake this
         * file has already made three times.
         *
         * WHY A FLAG AND NOT A CORRECTED COUNT: the committed byte count is
         * UNKNOWABLE here. FatFs f_write accumulates `*bw` as it writes and
         * keeps it across ABORT (ff.c:4041), but Harmony overwrites it with
         * 0xFFFFFFFF on any error (sys_fs.c:2442-2448) before returning. So
         * bytes may be on the card that nothing can count, and the honest
         * record is "this CRC covers the first N bytes and the file may be
         * longer". */
        gSDCardData.fileRecordIsPrefix = true;
    }

    /* #924: fold what LANDED into this file's running CRC, HERE, because this
     * is the one funnel every stream-file byte passes through.
     *
     * Eleven call sites downstream do `currentFileBytes += ...` after a
     * successful write -- WRITE_TO_FILE's steady loop, the rotation's pending
     * flush and snapshot drain, and UNMOUNT_DISK's two stop-time drains, each
     * in a full-write and a partial-write arm. Folding at each of them is
     * eleven chances to miss one and a twelfth waiting for whoever adds the
     * next drain; folding here is one place that CANNOT drift out of step with
     * the byte counter. The only stream-file bytes that do NOT come through
     * here are the #824 per-file header, written straight into the handle at
     * open, which folds at its own site for the same reason it increments
     * currentFileBytes there.
     *
     * THE CLAMP MAKES THE PARALLEL EXACT. The callers' full-write arm adds
     * writeBufferLength (not writeLen) when writeLen >= writeBufferLength, and
     * the partial arm adds writeLen; clamping to writeBufferLength folds
     * exactly what each of them counts. SYS_FS_FileWrite cannot report more
     * than it was asked for, so today the clamp is belt-and-braces -- but the
     * invariant "fileCrcRunning covers precisely the bytes in
     * currentFileBytes" is what the manifest's CRC means, and it should not
     * rest on a return-value convention documented elsewhere.
     *
     * Cost: the nibble-table CRC32 is ~8-10 cycles/byte (CRC32.c, two table
     * lookups per byte), and writeBuffer is the COHERENT (KSEG1, uncached)
     * pool allocation, so each byte load is an uncached read with no cache-
     * line benefit. At the ~500 KB/s SD ceiling that is single-digit percent
     * of one core on a task that spends its time waiting on SPI.
     *
     * THAT IS AN ESTIMATE, AND THE TEST THAT CHECKS IT IS AN ON-DEVICE A/B,
     * NOT A COMPARISON AGAINST A NO-MANIFEST IMAGE. #924's acceptance wording
     * asks for the latter; one firmware image cannot be its own control, so
     * test_924_sd_manifest.py measures (SdDroppedBytes rotating -
     * SdDroppedBytes not-rotating) / rotations on one image and compares it
     * against test_824's 512 B/rotation gate on test_824's shape. The
     * pre-#924 reference for that figure, measured on NQ1 7E2898F46200E8A7
     * over two trials, is 0.0-2.1 B/rotation. Do not read this paragraph as a
     * measurement of the CRC's cost: it bounds what the manifest adds to the
     * ROTATION window, and the steady-path cost shows up instead as the
     * arms' streamed-at-rate check. */
    if (writeLen > 0) {
        size_t folded = (size_t)writeLen;
        if (folded > gSDCardData.writeBufferLength) {
            folded = gSDCardData.writeBufferLength;
        }
        gSDCardData.fileCrcRunning =
                CRC32_Update(gSDCardData.fileCrcRunning, src, folded);
        sd_NoteStreamWrite((uint32_t)folded);                /* #1445 */
        sd_FailNextCardDropAfterWrite((uint32_t)writeLen);   /* #1422 */
    }
__exit:
    return writeLen;
}

static int CircularBufferToSDWrite(uint8_t* buf, uint32_t len) {
    if (len > gSDCardData.writeBufferSize) {
        LOG_E("[SD] CircularBufferToSDWrite overflow: len=%u, max=%u", (unsigned)len, (unsigned)gSDCardData.writeBufferSize);
        return -1;
    }
    memcpy(gSDCardData.writeBuffer, buf, len);
    gSDCardData.writeBufferLength = len;
    gSDCardData.sdCardWriteBufferOffset = 0;
    // Return length to indicate success - actual write happens in state machine
    // Calling SDCardWrite() here causes duplicate writes!
    return len;
}

/* #689: count entries in a directory, early-exiting once `cap` is reached so the
 * O(N) directory scan cost is bounded to ~cap entries regardless of directory
 * size. Runs in the SD task, which owns the filesystem. "." / ".." are skipped.
 * Returns min(actualFiles, cap); a return of `cap` means "at least cap". A
 * missing directory (created lazily on first write) counts as 0.
 *
 * #689: `cap` is returned BOTH for "at least cap files" and for a real FS
 * error, so callers that act on fullness must be able to tell them apart —
 * rolling to a fresh bucket is right for a full directory and wrong for a
 * broken filesystem. pFsError (optional) reports which happened. */
/* #1422: what MOUNT_DISK does after a failed SYS_FS_Mount.
 *
 * A remount that resumes a session after a failed write (resumingAfterError,
 * WRITE mode) and fails with NOT_READY WAITS for the card, for up to
 * SD_REMOUNT_AFTER_ERROR_WAIT_MS. Ending SD logging after the old ~1 s is what
 * #1422 reported: a card the driver dropped after a stuck transfer cannot be
 * back that soon. There is no card-detect pin, so whether the card is present
 * cannot be the test.
 *
 * Everything else keeps the old rule, a give-up after SD_MOUNT_MAX_RETRIES:
 * a first mount, a user SD:ENAble, a read-only query, and a volume that is
 * there but not FAT (any error other than NOT_READY). `failures` saturating
 * at UINT8_MAX also gives up, so the wait cannot outlive its counter.
 *
 * Pure (no globals, no RTOS) so tests/host/check_1422_remount_step.py can
 * compile and run the real function. */
typedef enum {
    SD_REMOUNT_RETRY,     /* sleep SD_MOUNT_RETRY_DELAY_MS, then try again */
    SD_REMOUNT_WAIT,      /* try again later without blocking the SD task */
    SD_REMOUNT_GIVE_UP
} sd_remount_step_t;

static sd_remount_step_t sd_RemountStep(bool resumingAfterError,
                                        sd_card_manager_mode_t mode,
                                        SYS_FS_ERROR err,
                                        uint8_t failures,
                                        uint32_t waitedMs) {
    if (resumingAfterError
            && (mode == SD_CARD_MANAGER_MODE_WRITE)
            && (err == SYS_FS_ERROR_NOT_READY)) {
        return ((waitedMs >= SD_REMOUNT_AFTER_ERROR_WAIT_MS)
                || (failures == UINT8_MAX))
               ? SD_REMOUNT_GIVE_UP : SD_REMOUNT_WAIT;
    }
    return (failures >= SD_MOUNT_MAX_RETRIES) ? SD_REMOUNT_GIVE_UP
                                              : SD_REMOUNT_RETRY;
}

/* #1478: whether a failed drive select gives the armed operation up.
 *
 * A failed SYS_FS_CurrentDriveSet goes ERROR -> UNMOUNT -> INIT, and INIT
 * re-mounts for any mode still set, zeroing mountRetryCount on the way -- so a
 * drive select that kept failing re-mounted forever, and only
 * SD_MOUNT_MAX_RETRIES (which counts MOUNT failures) could ever have stopped
 * it. `failures` is the consecutive count, kept across INIT.
 *
 * Pure so tests/host/check_1478_drive_select_bound.py can run the real one. */
typedef enum {
    SD_DRIVE_SELECT_RETRY,     /* keep the mode: the re-mount tries again */
    SD_DRIVE_SELECT_GIVE_UP    /* disarm, as a mount that ran out of retries */
} sd_drive_select_step_t;

static sd_drive_select_step_t sd_DriveSelectStep(uint8_t failures) {
    return (failures >= SD_DRIVE_SELECT_MAX_FAILURES) ? SD_DRIVE_SELECT_GIVE_UP
                                                      : SD_DRIVE_SELECT_RETRY;
}

/* #1478: select the SD drive and keep the consecutive-failure count: a
 * success zeroes it, a failure adds one (saturating, so the give-up cannot be
 * skipped by a wrap). Returns whether the select succeeded. */
static bool sd_SelectDrive(void) {
    if (SYS_FS_CurrentDriveSet(SD_CARD_MANAGER_DISK_MOUNT_NAME) == SYS_FS_RES_FAILURE) {
        if (gSDCardData.driveSelectFailures < UINT8_MAX) {
            gSDCardData.driveSelectFailures++;
        }
        return false;
    }
    gSDCardData.driveSelectFailures = 0U;
    return true;
}

/* `filesOnly` skips SUBDIRECTORY entries, counting only files.
 *
 * #1124 r12 finding 1 needs that distinction and the combined count cannot
 * give it. The parent directory's entry budget (see MAX_DIR_FILES above) has
 * two separate terms -- up to MAX_DIR_FILES *files* at 3 FatFs entries each,
 * plus up to MAX_BUCKET *subdirectories* at 1 each -- and bucket 0 IS the
 * parent, so by design the parent already holds ~MAX_DIR_FILES entries before
 * the first bucket is ever created. A guard keyed on the combined count would
 * therefore refuse from the moment bucketing began, which is not a ceiling,
 * it is switching the feature off.
 *
 * The scan is bounded TWICE: by `cap` on what is counted, and by the total
 * entries READ, because with filesOnly a directory full of subdirectories
 * advances the read position without advancing `count`. Exceeding the read
 * bound means the directory already holds more than the design permits, so it
 * fails safe (returns `cap`) exactly as the error paths below do. */
static uint32_t CountDirEntries(const char* dirPath, uint32_t cap,
                                bool filesOnly, bool* pFsError) {
    if (pFsError != NULL) {
        *pFsError = false;
    }
    SYS_FS_HANDLE dh = SYS_FS_DirOpen(dirPath);
    if (dh == SYS_FS_HANDLE_INVALID) {
        /* #690 review (Qodo): distinguish "directory doesn't exist yet" (the
         * normal first-write case → 0 files) from a real FS error. FAIL SAFE on
         * a real error — return cap so the guard REFUSES the create rather than
         * fail-open into the very wedge it exists to prevent. */
        SYS_FS_ERROR e = SYS_FS_Error();
        if (e == SYS_FS_ERROR_NO_PATH || e == SYS_FS_ERROR_NO_FILE) {
            return 0;                       // directory absent -> no files
        }
        LOG_E("[SD] CountDirEntries: DirOpen('%s') failed err=%d - failing safe (refuse)",
              dirPath, (int)e);
        if (pFsError != NULL) {
            *pFsError = true;
        }
        return cap;
    }
    uint32_t count = 0;
    /* Read bound: the most entries a conforming directory can hold under the
     * budget -- cap files, MAX_BUCKET subdirectories, and the two dot entries
     * skipped below. */
    const uint32_t readCap = cap + SD_CARD_MANAGER_MAX_BUCKET + 2u;
    uint32_t scanned = 0u;
    SYS_FS_FSTAT st;
    memset(&st, 0, sizeof(st));
    while (count < cap) {
        if (scanned >= readCap) {
            /* log_budget: max=40 -- SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX */
            LOG_E("[SD] CountDirEntries('%s'): over %u entries - failing safe",
                  dirPath, (unsigned)readCap);
            (void)SYS_FS_DirClose(dh);
            if (pFsError != NULL) {
                *pFsError = true;
            }
            return cap;
        }
        scanned++;
        if (SYS_FS_DirRead(dh, &st) == SYS_FS_RES_FAILURE) {
            /* #690: a mid-scan read error means the count is untrustworthy —
             * fail safe (refuse) rather than proceed on a partial count. Log
             * SYS_FS_Error() so a real media/FS fault is distinguishable in the
             * field from a genuinely full directory (both take the refuse path). */
            LOG_E("[SD] CountDirEntries: DirRead failed at %u err=%d - failing safe",
                  (unsigned)count, (int)SYS_FS_Error());
            (void)SYS_FS_DirClose(dh);
            if (pFsError != NULL) {
                *pFsError = true;
            }
            return cap;
        }
        if (st.fname[0] == '\0') {
            break;                          // end of directory
        }
        if (strcmp(st.fname, ".") == 0 || strcmp(st.fname, "..") == 0) {
            continue;                       // skip dot entries
        }
        if (filesOnly && (st.fattrib & SYS_FS_ATTR_DIR) != 0) {
            continue;                       // #1124 r12: subdirectory, not a file
        }
        count++;
    }
    (void)SYS_FS_DirClose(dh);
    return count;
}

/**
 * @brief Recursively lists files and directories, storing the output in a buffer.
 *
 * This function traverses the directory specified by `dirPath`, listing all files and directories
 * within it, including those in subdirectories. The output is formatted and stored in the buffer
 * pointed to by `pStrBuff`. It adjusts the buffer pointer and size during recursive calls to
 * ensure that data is appended correctly without overwriting existing content.
 *
 * @param[in]  dirPath     The path of the directory to list.
 * @param[out] pStrBuff    Pointer to the buffer where the output will be stored.
 *                         The buffer should be large enough to hold the expected output.
 * @param[in]  strBuffSize The total size of the buffer pointed to by `pStrBuff`.
 *
 * @return The total number of bytes written to `pStrBuff`.
 *
 * @note
 * - The function uses recursion to traverse subdirectories.
 * - It maintains a local `strBuffIndex` to keep track of the current position in the buffer.
 * - During recursive calls, the buffer pointer `pStrBuff` and buffer size `strBuffSize` are
 *   adjusted to prevent buffer overflows.
 * - If the buffer becomes full during execution, the function stops writing further data to prevent overflow.
 *
 * @warning
 * - Ensure that `strBuffSize` is sufficient to hold the entire output; otherwise, buffer overflows
 *   or incomplete output may occur.
 * - Be cautious with deeply nested directories, as excessive recursion can lead to stack overflow.
 *
 * @example
 * @code
 * uint8_t outputBuffer[1024];
 * size_t totalBytes = ListFilesInDirectory("/mnt/myDrive", outputBuffer, sizeof(outputBuffer));
 *
 * // Ensure null termination if needed
 * if (totalBytes < sizeof(outputBuffer)) {
 *     outputBuffer[totalBytes] = '\0';
 * } else {
 *     outputBuffer[sizeof(outputBuffer) - 1] = '\0'; // Ensure null termination
 * }
 *
 * printf("%s", outputBuffer);
 * @endcode
 */
// Callback function type for sending directory listing chunks
typedef void (*ListChunkCallback)(const uint8_t* data, size_t len);

/* #794: how a directory walk ended, so the reply can say so.
 *
 * SYST:STOR:SD:LISt? streamed "<path> <size>\r\n" per file and then simply
 * stopped, which made a complete listing and one cut short by a read timeout,
 * a buffer boundary or a stall-abort byte-identical: a run of well-formed
 * entries that ends. A host could therefore never prove ABSENCE -- "is my
 * capture still on the card?" answered "no files" from a truncated read.
 *
 * Every walk that can still talk to the host now ends with one marker line
 * carrying a status word. ABORTED is the deliberate exception: the abort
 * exists because the peer is not draining (#754), and each further send burns
 * USB_TRANSFER_MAX_RETRIES (~10 s) before giving up -- so an aborted listing
 * ends with NO marker, and its absence is what tells the host the reply is
 * incomplete. */
typedef enum {
    SD_LISTDIR_OK = 0,      /* walked the whole tree, every entry emitted */
    SD_LISTDIR_INCOMPLETE,  /* walk finished, but entries were skipped */
    SD_LISTDIR_FAILED,      /* nothing could be listed at all */
    SD_LISTDIR_ABORTED      /* peer stalled -- no marker is sent */
} ListDirResult;

#define SD_LIST_END_OK          "\r\n__END_OF_LIST__ OK"
#define SD_LIST_END_INCOMPLETE  "\r\n__END_OF_LIST__ INCOMPLETE"
#define SD_LIST_END_FAILED      "\r\n__END_OF_LIST__ FAILED"

// Static callback for sending directory listing chunks
static void sd_listdir_send_chunk(const uint8_t* data, size_t len) {
    /* #754: once an abort is pending, stop handing chunks to a transport that
     * is not draining. Each DataReadyCB burns USB_TRANSFER_MAX_RETRIES (~10 s)
     * before giving up, so continuing to send is what turns one stalled peer
     * into a multi-minute SD lockout for every other command. */
    if (gTransferAbortRequested) {
        return;
    }
    if (len > 0) {
        LOG_D("[SD] Sending chunk: %d bytes\r\n", (int)len);
        sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_LIST_DIRECTORY, (uint8_t*)data, len);
    }
}

// Iterative directory listing — explicit stack instead of function recursion.
// Each frame holds the open directory handle plus the path string used to
// build child paths during enumeration.  The stack lives in BSS so deep
// trees don't grow the SD task stack (see #351).
typedef struct {
    SYS_FS_HANDLE handle;
    char path[SD_CARD_MANAGER_FILE_PATH_LEN_MAX + 1];
} ListDirFrame;

static ListDirFrame gListDirStack[SD_CARD_MANAGER_MAX_LIST_DEPTH];

/* #795: true if every byte of `name` is one FAT/exFAT can actually store.
 * Illegal in a long file name: the C0 controls (< 0x20), DEL, and
 * these eight: " * / : < > ? \ | -- note '.' is NOT among them, it is the
 * ordinary extension separator. Bytes >= 0x80 are also legal (OEM code
 * page / UTF-8) and must not be rejected.
 *
 * `/` is rejected here because this sees ONE entry NAME from
 * SYS_FS_DirRead, never a path -- a slash inside a name is as impossible
 * as a newline. A host-side check on the printed reply must allow it,
 * since by then it is the separator in `DAQiFi/file.csv`.
 *
 * This exists because a name FAT cannot store did not come from a directory
 * entry, so emitting it tells the host a file exists that does not. #795
 * observed 45 such entries after a day of logging -- names carrying a raw
 * 0x0A and "sizes" that decode to this device's own CSV header text, while
 * SPACe? reported the card nearly empty. Whatever produced them (still open:
 * five hypotheses eliminated, the card has not been read on a PC), a host
 * cannot reject them by shape -- `DAQiFi/3214741.021 825373450` parses as a
 * perfectly well-formed `<path> <size>` line. This filter is correct
 * independent of that root cause. */
static bool sd_listdir_name_is_storable(const char *name, size_t maxLen)
{
    for (size_t i = 0; i < maxLen; i++) {
        const unsigned char c = (const unsigned char)name[i];
        if (c == '\0') {
            return true;                /* terminated, every byte legal */
        }
        if (c < 0x20u || c == 0x7Fu) {
            return false;
        }
        if (strchr("\"*/:<>?\\|", (int)c) != NULL) {
            return false;
        }
    }
    /* No terminator inside the field. SYS_FS_FSTAT.fname is a fixed 256-byte
     * array followed by lfname/lfsize, so walking to a NUL would run off it
     * into adjacent struct members and then the stack -- and this helper is
     * called precisely on entries already suspected of being corrupt. An
     * unterminated name is also not a real directory entry, so rejecting it
     * is both the safe answer and the correct one. */
    return false;
}

static ListDirResult ListFilesInDirectoryChunked(const char* dirPath, uint8_t *pStrBuff, size_t strBuffSize, ListChunkCallback sendChunk) {
    SYS_FS_FSTAT stat;
    size_t strBuffIndex = 0;
    /* #794: set wherever the walk drops something -- a depth cap, a directory
     * it could not read or open, a path or entry that did not fit. The walk
     * still finishes; the reply just cannot claim to be the whole card. */
    bool skipped = false;
    /* #795: entries dropped for carrying a name FAT cannot store. Counted
     * separately from `skipped` so the summary can report how many, and so
     * the detailed diagnostic below is emitted only for the first one -- a
     * corrupt directory produced 45 of them, which would evict every other
     * message from the 64-entry log buffer. */
    unsigned rejectedNames = 0;
    ListDirResult result = SD_LISTDIR_OK;
    char newPath[SD_CARD_MANAGER_FILE_PATH_LEN_MAX + 1];
    int sp = -1;  // Stack pointer: -1 = empty, 0..MAX-1 = current frame

    memset(newPath, 0, sizeof (newPath));
    memset(&stat, 0, sizeof (stat));

    /* Clear on entry, exactly as the READ_FROM_FILE loop does. An abort
     * requested while no transfer was running would otherwise be latched and
     * kill the NEXT listing instead of the one it was meant for (#754). */
    gTransferAbortRequested = false;

    LOG_D("[SD] ListFiles: Opening directory '%s'\r\n", dirPath);

    SYS_FS_HANDLE rootHandle = SYS_FS_DirOpen(dirPath);
    if (rootHandle == SYS_FS_HANDLE_INVALID) {
        SYS_FS_ERROR err = SYS_FS_Error();
        LOG_E("[SD] ListFiles: Failed to open directory '%s', error=%d\r\n", dirPath, err);
        strBuffIndex += snprintf((char *) pStrBuff + strBuffIndex, strBuffSize - strBuffIndex,
                "\r\n[Error:%d]Failed to open directory [%s]\r\n", err, dirPath);
        if (strBuffIndex > 0 && sendChunk) {
            sendChunk(pStrBuff, strBuffIndex);
        }
        strBuffIndex = 0;
        result = SD_LISTDIR_FAILED;
        goto done;
    }

    sp = 0;
    gListDirStack[sp].handle = rootHandle;
    /* #1124: canonicalise the walk ROOT. Every deeper path is built by joining
     * onto this frame, so a trailing slash here reaches the join below -- the
     * reason that join is not the false positive it was first ruled. dirPath
     * arrives from sd_ListDirTarget(), i.e. opDirectory or directory. */
    int rootPn = snprintf(gListDirStack[sp].path, sizeof(gListDirStack[sp].path), "%.*s",
                          (int)SdManifest_CanonicalDirLen(dirPath), dirPath);
    if (rootPn < 0 || (size_t)rootPn >= sizeof(gListDirStack[sp].path)) {
        LOG_E("[SD] ListFiles: Root path too long, aborting list");
        if (SYS_FS_DirClose(rootHandle) == SYS_FS_RES_FAILURE) {
            LOG_E("[SD] ListFiles: Failed to close directory, error=%d", SYS_FS_Error());
        }
        strBuffIndex += snprintf((char *)pStrBuff + strBuffIndex, strBuffSize - strBuffIndex,
                "\r\n[Error]Directory path too long\r\n");
        if (sendChunk && strBuffIndex > 0) {
            sendChunk(pStrBuff, strBuffIndex);
        }
        strBuffIndex = 0;
        result = SD_LISTDIR_FAILED;
        goto done;
    }

    while (sp >= 0) {
        /* #754: the LIST path never consumed this flag — #753 added it with a
         * single consumer at the top of the READ_FROM_FILE loop. So a listing
         * to a connected-but-stalled peer walked the entire tree, ~10 s per
         * chunk, holding gSDOpMutex throughout and rejecting every other SD
         * command with "SD card busy".
         *
         * Unwind the WHOLE stack rather than returning directly: each frame
         * holds an open SYS_FS directory handle, and bailing out without
         * closing them leaks handles for the rest of the session. */
        if (gTransferAbortRequested) {
            gTransferAbortRequested = false;
            LOG_E("[SD] ListFiles: ABORTED (peer not draining), closing %d dir handle(s)",
                  sp + 1);
            while (sp >= 0) {
                if (SYS_FS_DirClose(gListDirStack[sp].handle) == SYS_FS_RES_FAILURE) {
                    LOG_E("[SD] ListFiles: Failed to close directory on abort, error=%d",
                          SYS_FS_Error());
                }
                sp--;
            }
            /* Drop whatever was still buffered. Before #794 this path returned
             * outright and never flushed it; routing every exit through `done`
             * would have handed those entries to sd_listdir_send_chunk, and
             * the abort just cleared the flag that makes it a no-op -- so a
             * peer that stopped draining would get one more chunk and one more
             * ~10 s of transfer retries, which is the lockout #754 exists to
             * end. */
            strBuffIndex = 0;
            result = SD_LISTDIR_ABORTED;
            goto done;
        }

        if (SYS_FS_DirRead(gListDirStack[sp].handle, &stat) == SYS_FS_RES_FAILURE) {
            SYS_FS_ERROR err = SYS_FS_Error();
            LOG_E("[SD] ListFiles: Failed to read directory '%s', error=%d",
                  gListDirStack[sp].path, err);
            // Pre-flush if the diagnostic won't fit, so it's never silently dropped.
            // Worst-case length: sizeof literal (already includes both CRLFs and NUL) - 1 + 10 digits (err).
            const size_t needed = sizeof("\r\n[Error:]Failed to read directory\r\n") - 1U + 10U;
            if (sendChunk && strBuffIndex > 0 && needed >= (strBuffSize - strBuffIndex)) {
                pStrBuff[strBuffIndex] = '\0';
                sendChunk(pStrBuff, strBuffIndex);
                strBuffIndex = 0;
            }
            int errN = snprintf((char *) pStrBuff + strBuffIndex, strBuffSize - strBuffIndex,
                    "\r\n[Error:%d]Failed to read directory\r\n", err);
            if (errN > 0 && (size_t)errN < strBuffSize - strBuffIndex) {
                strBuffIndex += (size_t)errN;
            }
            if (SYS_FS_DirClose(gListDirStack[sp].handle) == SYS_FS_RES_FAILURE) {
                LOG_E("[SD] ListFiles: Failed to close directory '%s', error=%d",
                      gListDirStack[sp].path, SYS_FS_Error());
            }
            skipped = true;     /* #794: the rest of this directory is missing */
            sp--;
            continue;
        }

        if (stat.fname[0] == '\0') {
            LOG_D("[SD] ListFiles: End of directory '%s'\r\n", gListDirStack[sp].path);
            if (SYS_FS_DirClose(gListDirStack[sp].handle) == SYS_FS_RES_FAILURE) {
                LOG_E("[SD] ListFiles: Failed to close directory, error=%d", SYS_FS_Error());
            }
            sp--;
            continue;
        }

        if (!sd_listdir_name_is_storable(stat.fname, sizeof(stat.fname))) {
            /* Log the raw bytes once. This is the observation #795 has been
             * missing: if they decode to file content the read path handed
             * back a data sector, if they look like FAT structures the
             * on-card directory is damaged. The issue cannot currently tell
             * those apart, and they lead opposite ways. */
            if (rejectedNames == 0) {
                char hex[3 * 16 + 1];
                size_t i = 0;
                while (i < 16u && stat.fname[i] != '\0') {
                    snprintf(hex + i * 3u, 4u, "%02X ", (unsigned)(unsigned char)stat.fname[i]);
                    i++;
                }
                hex[i * 3u] = '\0';
                LOG_E("[SD] ListFiles: #795 unstorable name in '%s' -- bytes: %s(attrib=0x%02X size=%u)",
                      gListDirStack[sp].path, hex, (unsigned)stat.fattrib,
                      (unsigned)stat.fsize);
            }
            rejectedNames++;
            skipped = true;     /* #794: the reply is not the whole card */
            continue;
        }

        /* Logged AFTER validation, deliberately. This is a %s on a name the
         * walk does not yet trust: before the check it could be unterminated
         * (a read past the field) and could carry control bytes that corrupt
         * the terminal. A name that fails validation is reported above as hex
         * instead, which is the useful form for #795 anyway. */
        LOG_D("[SD] ListFiles: Read entry '%s'\r\n", stat.fname);

        if (strcmp(stat.fname, ".") == 0 || strcmp(stat.fname, "..") == 0) {
            continue;
        }

        int pn = snprintf(newPath, sizeof(newPath), "%.*s/%s",
                          (int)SdManifest_CanonicalDirLen(gListDirStack[sp].path),
                          gListDirStack[sp].path, stat.fname);
        if (pn < 0 || (size_t)pn >= sizeof(newPath)) {
            LOG_E("[SD] ListFiles: Path too long, skipping '%s/%s'",
                  gListDirStack[sp].path, stat.fname);
            skipped = true;     /* #794 */
            continue;
        }

        if (stat.fattrib & SYS_FS_ATTR_DIR) {
            if (sp + 1 >= SD_CARD_MANAGER_MAX_LIST_DEPTH) {
                LOG_E("[SD] ListFiles: max depth %d reached at '%s', listing truncated",
                      SD_CARD_MANAGER_MAX_LIST_DEPTH, newPath);
                // Pre-flush if the diagnostic won't fit, so it's never silently dropped.
                // Worst-case length: sizeof literal (already includes both CRLFs and NUL) - 1 + 10 digits + path.
                const size_t needed = sizeof("\r\n[Error]Listing truncated: max depth  reached at []\r\n")
                                    - 1U + 10U + strlen(newPath);
                if (sendChunk && strBuffIndex > 0 && needed >= (strBuffSize - strBuffIndex)) {
                    pStrBuff[strBuffIndex] = '\0';
                    sendChunk(pStrBuff, strBuffIndex);
                    strBuffIndex = 0;
                }
                int depthN = snprintf((char *) pStrBuff + strBuffIndex,
                        strBuffSize - strBuffIndex,
                        "\r\n[Error]Listing truncated: max depth %d reached at [%s]\r\n",
                        SD_CARD_MANAGER_MAX_LIST_DEPTH, newPath);
                if (depthN > 0 && (size_t)depthN < strBuffSize - strBuffIndex) {
                    strBuffIndex += (size_t)depthN;
                }
                skipped = true;     /* #794: this subtree is not in the reply */
                continue;
            }
            LOG_D("[SD] ListFiles: Descending into '%s'\r\n", newPath);
            SYS_FS_HANDLE childHandle = SYS_FS_DirOpen(newPath);
            if (childHandle == SYS_FS_HANDLE_INVALID) {
                SYS_FS_ERROR err = SYS_FS_Error();
                LOG_E("[SD] ListFiles: Failed to open subdir '%s', error=%d", newPath, err);
                skipped = true;     /* #794: that subtree is not in the reply */
                continue;
            }
            sp++;
            gListDirStack[sp].handle = childHandle;
            snprintf(gListDirStack[sp].path, sizeof(gListDirStack[sp].path), "%s", newPath);
            continue;
        }

        LOG_D("[SD] ListFiles: Found file '%s'\r\n", newPath);
        // Conservative length estimate for the entry "<path> <size>\r\n":
        // path + ' ' + up to 10 digits (UINT32 max) + \r\n
        size_t estLen = strlen(newPath) + 1U + 10U + 2U;
        int n;

        // Check if buffer is getting full - need space for this entry
        if ((strBuffIndex + estLen) >= (strBuffSize - 4)) {
            // Send current chunk before adding this entry
            if (sendChunk && strBuffIndex > 0) {
                pStrBuff[strBuffIndex] = '\0';
                sendChunk(pStrBuff, strBuffIndex);
                strBuffIndex = 0;  // Reset buffer for next chunk
            }
        }

        // Now add the filename and size to buffer (space-separated)
        n = snprintf((char *) pStrBuff + strBuffIndex, strBuffSize - strBuffIndex,
                "%s %u\r\n", newPath, (unsigned)stat.fsize);
        if (n > 0 && (size_t)n < strBuffSize - strBuffIndex) {
            strBuffIndex += (size_t)n;
        } else {
            // Entry doesn't fit - flush buffer and retry with fresh buffer.
            //
            // Every way out of here that does NOT get the entry into the buffer
            // has to set `skipped`, or the walk reports OK for a listing the
            // host never received in full. Three of them are real: no callback
            // to flush through, a buffer that was already empty (so the
            // snprintf above WAS the empty-buffer attempt), and an entry too
            // long even then. The last is reachable, not theoretical --
            // newPath is SYS_FS_FILE_NAME_LEN*2+1 = 511 bytes against a
            // 512-byte chunk buffer, so one deep path plus its size and CRLF
            // does not fit at any buffer occupancy, and #689's bucket
            // subdirectories make paths deeper.
            bool appended = false;
            if (sendChunk && strBuffIndex > 0) {
                pStrBuff[strBuffIndex] = '\0';
                sendChunk(pStrBuff, strBuffIndex);
                strBuffIndex = 0;

                // Retry with fresh buffer
                n = snprintf((char *) pStrBuff, strBuffSize,
                            "%s %u\r\n", newPath, (unsigned)stat.fsize);
                if (n > 0 && (size_t)n < strBuffSize) {
                    strBuffIndex = (size_t)n;
                    appended = true;
                }
            }
            if (!appended) {
                LOG_E("[SD] ListFiles: entry does not fit, omitting '%s'", newPath);
                skipped = true;     /* #794 */
            }
        }
    }

    if (rejectedNames > 0) {
        LOG_E("[SD] ListFiles: #795 dropped %u entry/entries with unstorable names",
              rejectedNames);
    }

    if (skipped && result == SD_LISTDIR_OK) {
        result = SD_LISTDIR_INCOMPLETE;
    }

done:
    // Send final chunk if any data remains
    if (sendChunk && strBuffIndex > 0) {
        // Remove trailing CRLF from final chunk to avoid extra blank line before prompt
        while (strBuffIndex > 0 && (pStrBuff[strBuffIndex - 1] == '\r' || pStrBuff[strBuffIndex - 1] == '\n')) {
            strBuffIndex--;
        }
        if (strBuffIndex > 0) {
            pStrBuff[strBuffIndex] = '\0';
            sendChunk(pStrBuff, strBuffIndex);
        }
    }

    /* #794: one marker line, so a host can tell a finished listing from a
     * truncated one. Deliberately NOT sent on abort: the peer is not draining
     * (that is why the walk aborted), and every further chunk burns
     * USB_TRANSFER_MAX_RETRIES (~10 s) before it gives up -- the multi-minute
     * SD lockout #754 was filed for. An aborted listing therefore ends with
     * no marker at all, and that absence is the signal. */
    /* The marker is a flash-resident string literal, like the SD:GET path's
     * eofMarker / transferErrorMarker at file scope above. That is safe here
     * because the reply path COPIES: DataReadyCB hands the pointer to
     * sd_reply_write_usb / _tcp, which write into their own buffers rather
     * than DMA-ing from the caller's. */
    if (sendChunk && result != SD_LISTDIR_ABORTED) {
        const char *marker = (result == SD_LISTDIR_OK)         ? SD_LIST_END_OK
                           : (result == SD_LISTDIR_INCOMPLETE) ? SD_LIST_END_INCOMPLETE
                                                               : SD_LIST_END_FAILED;
        sendChunk((const uint8_t *)marker, strlen(marker));
    }

    /* The peer can stop draining while these last sends are in flight:
     * DataReadyCB requests the abort synchronously, and sd_listdir_send_chunk
     * then drops the marker on the floor rather than burning another
     * USB_TRANSFER_MAX_RETRIES on it. That is the right transport behaviour,
     * but it leaves the walk's earlier verdict describing a reply the host
     * did not get. What the host actually saw is a listing that ended with no
     * marker -- which is ABORTED -- so say that, and let the log agree with
     * the wire. */
    if (gTransferAbortRequested) {
        result = SD_LISTDIR_ABORTED;
    }
    return result;
}

bool sd_card_manager_Init(sd_card_manager_settings_t *pSettings) {
    /* Defensive zero-init for retained-RAM safety (#409), same idiom and same
     * reason as Streaming_Init(): with -fdata-sections each file-static lands
     * in its own .bss.<name> section, which the best-fit allocator often
     * places OUTSIDE [_bss_begin,_bss_end] -- so the compile-time `= false`
     * initializers below are NOT honoured across MCLR or an IPE flash.
     *
     * The first two are the ones that decide a FILE'S CONTENT since #824,
     * which is why they are scrubbed and the file's other statics
     * (pre-existing, and only affecting behaviour after they are written) are
     * left alone: a stale gSdRotating plus a stale gWriteSessionIsStreamingLog
     * would put a header at the front of the first file of the first session
     * after a flash, which no rotation had asked for. The third (#981) decides
     * whether a write FAILS, which is a stronger reason again -- see below.
     *
     * OUTSIDE the isInitDone guard deliberately -- that flag is a retained
     * static too, so a scrub placed under it is skipped in exactly the case
     * it exists for. Runs pre-scheduler with interrupts off; no critical
     * section needed. */
    gWriteSessionIsStreamingLog = false;
    gStreamingLogAtTeardown = false;  /* #1437: same #409 scrub */
    gStreamingLogClosePending = false; /* #1650: same #409 scrub */
    gSdRotating = false;
    /* #924: same #409 reasoning, and OUTSIDE the isInitDone guard for the same
     * reason the two above are. gSDCardData lands in its own .bss.gSDCardData
     * section under -fdata-sections, so its compile-time zero is not honoured
     * across an MCLR or an IPE flash -- and isInitDone is a retained static
     * too, so a scrub placed under it is skipped in exactly the case it exists
     * for. A garbage manifestHandle would be treated as a live FatFs handle by
     * sd_AppendManifestLine and written through; a garbage
     * manifestOpenAttempted would suppress the first session's manifest
     * entirely. (fileHandle has the identical exposure and is scrubbed only
     * inside the guard -- pre-existing, and left alone here rather than
     * widened into an unrelated change.) */
    gSDCardData.manifestHandle = SYS_FS_HANDLE_INVALID;
    gSDCardData.manifestOpenAttempted = false;
    gSDCardData.manifestOwnedBySession = false;
    gSDCardData.manifestResumePending = false;
    gSDCardData.manifestBytes = 0;
    gSDCardData.manifestLines = 0;
    gSDCardData.manifestFragmentPending = false;
    gSDCardData.manifestBytesSynced = 0;     /* #1422 */
    gSDCardData.manifestBytesClaim = 0;
    gSDCardData.manifestSyncUnconfirmed = false;
    gSDCardData.manifestPendingCount = 0;
    gSDCardData.manifestUnheld = 0;
    /* ⛔⛔ #1124 r21: THE OVERWRITE AUTHORISATION IS RETAINED-RAM TOO, and was
     * not on this list. It lives in gSDCardData, which the paragraph above
     * says in so many words does NOT get its compile-time zero across an MCLR
     * or an IPE flash -- so the one flag in this module that decides whether
     * an existing file is DESTROYED could come up set, with no client having
     * asked. It is written at every WRITE arm, so the window is "a flash, then
     * an open reached without an intervening arm"; this file sets mode WRITE
     * from config setters that arm nothing (see gWriteSessionIsStreamingLog's
     * header), which is the shape that makes the window real rather than
     * theoretical. #981 is on this list for the weaker reason that it decides
     * whether a write FAILS.
     *
     * Scrubbed with its r21 subject, so a reset of any kind leaves "no
     * authorisation, for no path" -- the fail-closed combination. */
    gSDCardData.overwriteAuthorizedForSession = false;
    gSDCardData.overwriteAuthorizedManifest[0] = '\0';
    /* #981: and the fault-injection arm, for the same reason plus a stronger
     * one -- this is the line that makes "a reboot always clears it" TRUE.
     * SYST:REBoot is RCON_SoftwareReset(), the same reset class #409 is about,
     * so relying on the `= false` initializer would leave the one rail a user
     * can always reach depending on where the linker happened to place the
     * flag. Scrubbed here, a reset of any kind disarms it. */
    gFailNextWrite = false;
    gFailNextSessionWrite = false;  /* #1031: same #409 scrub */
    gFailNextCardDrop = false;      /* #1422: same #409 scrub */
    gCardDropBytesSeen = 0U;
    gFailNextHoldRotationOpen = false;  /* #1437: same #409 scrub */

    static bool isInitDone = false;
    if (!isInitDone) {
        // Get SD circular buffer from streaming pool (CPU-only, no DMA needed)
        StreamingBufferPool_GetSdCircular(&gSdSharedBuffer, &gSdSharedBufferSize);
        if (gSdSharedBuffer == NULL) {
            LOG_E("[SD] Failed to get SD circular buffer from streaming pool");
            return false;
        }

        // Allocate SD DMA write buffer from coherent pool (DMA-safe for SPI/FatFS)
        gSDCardData.writeBufferSize = SD_CARD_MANAGER_CONF_WBUFFER_SIZE;
        gSDCardData.writeBuffer = CoherentPool_Alloc("SD_write", gSDCardData.writeBufferSize);
        if (gSDCardData.writeBuffer == NULL) {
            LOG_E("[SD] Failed to allocate %u bytes from coherent pool for write buffer",
                  (unsigned)gSDCardData.writeBufferSize);
            return false;
        }

        // Initialize circular buffer using streaming pool memory
        CircularBuf_InitExternal(&gSDCardData.wCirbuf, CircularBufferToSDWrite,
                                 gSdSharedBuffer, gSdSharedBufferSize);

        gSDCardData.wMutex = xSemaphoreCreateMutex();
        xSemaphoreGive(gSDCardData.wMutex);
        gSDCardData.opCompleteSemaphore = xSemaphoreCreateBinary();
        gSDCardData.lastOperationSuccess = true;  // Initialize to success
        /* #1479: no ticket open, no completion recorded. */
        gSdOpTicketSeq = 0u;
        gSdOpTicket.gen = 0u;
        gSdOpTicket.waiter = SD_CARD_REPLY_USB;
        gSdOpTicketMode = SD_CARD_MANAGER_MODE_NONE;
        gSdOpTicketPending = false;
        gSdOpRunGen = 0u;
        memset(gSdOpResult, 0, sizeof(gSdOpResult));

        // Create operation mutex to serialize READ/WRITE/LIST on gSDSharedBuffer
        if (gSDOpMutex == NULL) {
            gSDOpMutex = xSemaphoreCreateMutex();
        }
        isInitDone = true;
        gpSDCardSettings = pSettings;
        gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_INIT;

        // Initialize file splitting state
        memset(gSDCardData.baseFilename, 0, sizeof(gSDCardData.baseFilename));
        gSDCardData.fileCounter = 0;
        gSDCardData.currentFileBytes = 0;
        gSDCardData.fileSplittingEnabled = false;
        gSDCardData.errorRemountPending = false;
        gSDCardData.resumingAfterError = false;
        gSDCardData.partOpenedByRecovery = false;
        gSDCardData.sessionWriteIssued = false;
    }
    return true;
}

/* #1187: the extension is taken from the LEAF only. A dot in a subdirectory
 * name ("sub.dir/exp") is not an extension; both extractBaseFilename and
 * generateFilename must derive it here so they cannot disagree. */
static const char* sd_leafExtension(const char* path) {
    const char* slash = strrchr(path, '/');
    const char* leaf = (slash != NULL) ? slash + 1 : path;
    return strrchr(leaf, '.');
}

/**
 * @brief Extracts base filename (without extension) from given filename.
 *
 * Example: "data.csv" → "data" stored in baseFilename field
 *
 * @param filename Input filename (may include extension)
 */
static void extractBaseFilename(const char* filename) {
    strncpy(gSDCardData.baseFilename, filename, sizeof(gSDCardData.baseFilename) - 1);
    gSDCardData.baseFilename[sizeof(gSDCardData.baseFilename) - 1] = '\0';

    // Find last dot of the leaf for the extension
    const char* ext = sd_leafExtension(gSDCardData.baseFilename);
    if (ext != NULL) {
        gSDCardData.baseFilename[ext - gSDCardData.baseFilename] = '\0';  // Remove extension from base filename
    }
}

/* #689: build the path of bucket `bucket` under `dir`. Bucket 0 IS `dir`, so
 * a session that never fills one bucket produces exactly the pre-#689 paths. */
static bool sd_BuildBucketPath(char* out, size_t outLen, const char* dir,
                               uint32_t bucket) {
    /* #1124: canonicalise HERE, at the source of bucketPath. generateFilename()
     * joins onto this buffer and never names the settings field, so a trailing
     * slash surviving this function becomes "dir//file" two hops later --
     * which is why an identifier-keyed check of the settings field cannot see
     * it. The bucket == 0 arm is a verbatim copy today and is the propagation
     * step, so it needs the strip as much as the bucket path does. */
    const int dirLen = (int)SdManifest_CanonicalDirLen(dir);
    int written;
    if (bucket == 0u) {
        written = snprintf(out, outLen, "%.*s", dirLen, dir);
    } else {
        written = snprintf(out, outLen, "%.*s/" SD_CARD_MANAGER_BUCKET_PREFIX "%03u",
                           dirLen, dir, (unsigned)bucket);
    }
    if (written < 0 || (size_t)written >= outLen) {
        LOG_E("[%s:%d]Bucket path too long: dir='%s' bucket=%u (max %zu)",
              __FILE__, __LINE__, dir, (unsigned)bucket, outLen);
        out[0] = '\0';
        return false;
    }
    return true;
}



/* #689: make `bucket` the active one — create its directory if needed and
 * count what it already holds, ONCE, so the per-rotation fullness test is
 * arithmetic rather than another O(N) scan.
 *
 * An existing directory is success, not an error: buckets are reused across
 * sessions by design (the same base filename overwrites the same part names,
 * matching the pre-#689 single-directory behaviour). */
static bool sd_EnterBucket(const char* dir, uint32_t bucket) {
    if (!sd_BuildBucketPath(gSDCardData.bucketPath,
                            sizeof(gSDCardData.bucketPath), dir, bucket)) {
        /* Keep the invariant "refused => a reason is recorded". Without this the
         * caller sets startupDirFull while WriteRefuseText says "no refusal
         * recorded" -- precisely the misdirection the reason codes exist to
         * remove. Unreachable today (a 40-char directory cannot overflow a
         * 510-byte path) but the invariant should not depend on that. */
        gSDCardData.writeRefuseReason = SD_REFUSE_BUCKET_MKDIR;
        return false;
    }
    if (bucket != 0u) {
        if (SYS_FS_DirectoryMake(gSDCardData.bucketPath) == SYS_FS_RES_FAILURE) {
            SYS_FS_ERROR e = SYS_FS_Error();
            if (e != SYS_FS_ERROR_EXIST) {
                LOG_E("[SD] #689 bucket mkdir '%s' failed err=%d",
                      gSDCardData.bucketPath, (int)e);
                gSDCardData.writeRefuseReason = SD_REFUSE_BUCKET_MKDIR;
                return false;
            }
            /* EXIST means the NAME is taken, not that a directory is there --
             * FatFs returns it for any collision, including a regular file. If
             * a file occupies the bucket name, the count below opens it, gets
             * NO_PATH, and reports "absent -> 0 files", so the roll stops here
             * and every later bucket becomes unreachable while the open fails
             * in a loop. Reachable by an operator-placed extensionless file, or
             * self-inflicted by pointing SD:FILe at a bucket name.
             *
             * Check what is actually there and refuse precisely instead. */
            SYS_FS_FSTAT st;
            memset(&st, 0, sizeof(st));
            if (SYS_FS_FileStat(gSDCardData.bucketPath, &st) != SYS_FS_RES_SUCCESS ||
                (st.fattrib & SYS_FS_ATTR_DIR) == 0) {
                /* #1029 (#1000's twin): this was "[SD] #689 bucket name '%s' is
                 * taken by a non-directory - rename or remove it, or use a
                 * different directory" -- 104 fixed bytes + bucketPath, whose
                 * worst case is 45 (a 40-char SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX
                 * directory + "/P" + 3 digits, sd_BuildBucketPath() above), for a
                 * worst case of 149 against Logger's 125-byte effective ceiling
                 * (LOG_MESSAGE_SIZE 128, minus vsnprintf's 2-byte and the clamp's
                 * 3-byte reservation) -- the remedy half was cut once the
                 * directory name was long. Shortened text below: 71 fixed bytes,
                 * worst case 71+45=116, margin 9.
                 *
                 * log_budget: max=45 -- the same 45 this comment already
                 * derived, made machine-readable so log_budget.py charges
                 * the bound instead of reporting the %s unbounded. It holds
                 * because SD_CARD_MANAGER_MAX_BUCKET is 64, so the "%03u"
                 * in sd_BuildBucketPath() emits exactly 3 digits -- that
                 * clamp, not the format, is what makes 45 a bound. */
                LOG_E("[SD] #689 bucket '%s' not a dir - rename/remove it "
                      "or use a different dir",
                      gSDCardData.bucketPath);
                gSDCardData.writeRefuseReason = SD_REFUSE_BUCKET_NOT_DIR;
                return false;
            }
        }
    }
    gSDCardData.curBucket = bucket;
    /* An FS error must NOT be read as "this bucket is full": that would roll us
     * forward, creating a spurious empty directory per attempt on a filesystem
     * that is already failing. Refuse instead -- the caller's clean stop is the
     * right answer for a broken card. */
    bool fsError = false;
    gSDCardData.bucketFileCountAtStart =
        /* false: count every entry, exactly as before #1124 r12 added the
         * mode. A bucket holds only data files, so the two agree there --
         * passed explicitly rather than relying on that. */
        CountDirEntries(gSDCardData.bucketPath, SD_CARD_MANAGER_MAX_DIR_FILES,
                        false, &fsError);
    if (fsError) {
        LOG_E("[SD] #689 bucket '%s' unreadable - refusing rather than rolling",
              gSDCardData.bucketPath);
        gSDCardData.writeRefuseReason = SD_REFUSE_BUCKET_UNREADABLE;
        return false;
    }
    gSDCardData.filesInCurBucket = 0u;
    gSDCardData.writeRefuseReason = SD_REFUSE_NONE;
    LOG_D("[SD] #689 bucket '%s' active (holds %u)\r\n", gSDCardData.bucketPath,
          (unsigned)gSDCardData.bucketFileCountAtStart);
    return true;
}

/**
 * @brief Generates filename with sequential numbering.
 *
 * Format: basename-N.ext, NOT zero-padded (e.g., "data-1.csv", "data-2.csv",
 * ... "data-10.csv") -- the counter is written with a plain %u below.
 *
 * @param outPath Output buffer for full path
 * @param maxLen Maximum length of output buffer
 * @param counter File counter (1, 2, 3, ...)
 * @param directory Directory path
 * @param baseFilename Base filename (without extension)
 * @param originalFilename Original filename (used to extract extension)
 */
static void generateFilename(char* outPath, size_t maxLen, uint32_t counter,
                             const char* directory, const char* baseFilename,
                             const char* originalFilename) {
    // Extract extension (includes leading dot if present)
    const char* ext = sd_leafExtension(originalFilename);
    const char* useExt = (ext != NULL) ? ext : "";

    /* #1124: the CANONICAL length, so the budget check below and the
     * construction agree on how many bytes the directory contributes. With
     * strlen() a trailing slash made the check one byte pessimistic and the
     * construction emit "dir//file". `directory` is bucketPath here, already
     * canonical at its source -- this is idempotent, and keeps the site correct
     * if a future caller passes a raw settings field. */
    size_t dirLen = SdManifest_CanonicalDirLen(directory);
    size_t baseLen = strlen(baseFilename);
    size_t origLen = strlen(originalFilename);
    if (counter == 0) {
        if (dirLen + 1 + origLen + 1 > maxLen) {
            LOG_E("[%s:%d]Filename too long: dir='%s' file='%s' (max %zu)",
                  __FILE__, __LINE__, directory, originalFilename, maxLen);
            outPath[0] = '\0';
            return;
        }
    } else {
        if (dirLen + 1 + baseLen + 1 + 10 + strlen(useExt) + 1 > maxLen) {
            LOG_E("[%s:%d]Filename too long for split file: dir='%s' base='%s' ext='%s' (max %zu)",
                  __FILE__, __LINE__, directory, baseFilename, useExt, maxLen);
            outPath[0] = '\0';
            return;
        }
    }

    int written;
    if (counter == 0) {
        written = snprintf(outPath, maxLen, "%.*s/%s", (int)dirLen, directory,
                           originalFilename);
    } else {
        written = snprintf(outPath, maxLen, "%.*s/%s-%u%s", (int)dirLen, directory,
                           baseFilename, counter, useExt);
    }

    if (written < 0 || (size_t)written >= maxLen) {
        LOG_E("[%s:%d]Filename buffer overflow (needed %d bytes, have %zu): dir='%s' base='%s' cnt=%u ext='%s'",
              __FILE__, __LINE__, written, maxLen, directory, baseFilename, counter, useExt);
        outPath[0] = '\0';
    }
}

/* #689: is a bucket directory present? Buckets are created in ascending order,
 * so the first absent one ends a forward search. Checks the DIR attribute for
 * the same reason sd_EnterBucket does: a regular file wearing a bucket name
 * must not read as a bucket.
 *
 * *fsError is set when the stat failed for a reason OTHER than "not there".
 * Collapsing those into "absent" would end the search early on a failing card
 * and silently create a duplicate part -- the same conflation CountDirEntries
 * refuses to make, and the caller fails safe the same way it does. */
static bool sd_BucketDirExists(const char* bucketPath, bool* fsError) {
    *fsError = false;
    SYS_FS_FSTAT st;
    memset(&st, 0, sizeof(st));
    if (SYS_FS_FileStat(bucketPath, &st) != SYS_FS_RES_SUCCESS) {
        SYS_FS_ERROR e = SYS_FS_Error();
        if (e != SYS_FS_ERROR_NO_PATH && e != SYS_FS_ERROR_NO_FILE) {
            LOG_E("[SD] #689 bucket stat '%s' failed err=%d - failing safe "
                  "rather than reading it as absent", bucketPath, (int)e);
            *fsError = true;
        }
        return false;
    }
    return ((st.fattrib & SYS_FS_ATTR_DIR) != 0);
}

/* #689: does this bucket already hold the part about to be opened? Used to
 * reopen a part in place instead of creating a duplicate in a later bucket.
 *
 * A DIRECTORY at the target path is not a reopenable part. Accepting one
 * would set reopenExisting, suppress the roll, and then fail the
 * FileOpen(...WRITE_PLUS) that follows -- turning an operator-created name
 * collision into a stuck open instead of letting the roll move past it. This
 * is the mirror of the check sd_EnterBucket makes on SYS_FS_ERROR_EXIST,
 * where the ambiguity runs the other way (a regular file wearing a bucket
 * name); FatFs reports presence, never kind, so both sites must ask.
 *
 * *fsError follows the same rule as sd_BucketDirExists and CountDirEntries: a
 * stat that fails for a reason OTHER than "not there" must not be reported as
 * absence. Reading a fault as "no such part" makes the caller create a SECOND
 * copy of a part that does exist, which is the one outcome this whole search
 * is here to prevent -- and it would do so silently, on a card that is telling
 * us it is unwell. */
static bool sd_TargetExistsInBucketPath(const char* bucketPath, bool* fsError) {
    *fsError = false;
    /* Scratch in gSDCardData.filePath rather than a ~511-byte stack local.
     * Two such buffers would otherwise live at once during the reuse pre-walk
     * -- this one and the caller's probePath -- against an SD task stack sized
     * on a PROFILED peak (see the SDCardTask xTaskCreate note in
     * app_freertos.c). A static is not an option: BSS is at its ceiling on
     * this target, and adding ~1 KB fails the link outright with "Not enough
     * memory for stack".
     *
     * Safe, and narrowly so -- keep it that way: filePath is memset at
     * OPEN_FILE entry, this function is called only from the WRITE branch's
     * pre-walk, and the REAL path is written over it by generateFilename
     * further down before anything reads it. Do not add a read of filePath
     * between those two points. */
    char* candidate = gSDCardData.filePath;
    /* sizeof(gSDCardData.filePath), NOT sizeof(candidate) -- candidate is a
     * pointer here, so sizeof would be 4 and generateFilename would reject
     * every path as too long. */
    generateFilename(candidate, sizeof(gSDCardData.filePath),
                     gSDCardData.fileCounter,
                     bucketPath, gSDCardData.baseFilename,
                     gpSDCardSettings->file);
    if (candidate[0] == '\0') {
        return false;
    }
    SYS_FS_FSTAT st;
    memset(&st, 0, sizeof(st));
    if (SYS_FS_FileStat(candidate, &st) != SYS_FS_RES_SUCCESS) {
        SYS_FS_ERROR e = SYS_FS_Error();
        if (e != SYS_FS_ERROR_NO_PATH && e != SYS_FS_ERROR_NO_FILE) {
            LOG_E("[SD] #689 part stat '%s' failed err=%d - failing safe "
                  "rather than reading it as absent", candidate, (int)e);
            *fsError = true;
        }
        return false;
    }
    return ((st.fattrib & SYS_FS_ATTR_DIR) == 0);
}

/* #800: a teardown raised while the SD task is mid-transition must not be lost.
 *
 * sd_card_manager_UpdateSettings() and sd_card_manager_Deinit() run on the
 * CALLER's task and tear a session down by forcing
 * currentProcessState = DEINIT. The SD task writes that same field
 * unconditionally from ~56 sites, in the shape "decide, then store NEXT_STATE".
 * A teardown landing between a decision and its store is therefore silently
 * OVERWRITTEN: the operation the teardown existed to stop carries on, does the
 * filesystem work, and ends in ERROR instead of unmounting cleanly. Nothing
 * logs it, because from the SD task's point of view nothing happened.
 *
 * A flag cannot be clobbered that way. The store that loses the state does not
 * touch it, so the request survives and is honoured at the next iteration.
 *
 * Why this rather than a critical section at each store: #782 fixed exactly one
 * site that way (see OPEN_FILE), and its comment is right that the compare and
 * the store must be one atomic step. Doing that ~56 times would be 56 chances
 * to get it wrong, and it would still leave any site added later unprotected.
 * This is one check, at the one place every iteration passes through.
 *
 * The residual, stated rather than glossed: the teardown is honoured on the
 * NEXT iteration, so at most one further state transition runs first. That
 * bounds the damage to a single step instead of a whole operation -- it does
 * not make the handoff instantaneous. A truly synchronous teardown needs the
 * per-site atomicity above, which is a bigger change than this issue warrants.
 *
 * volatile: written by the caller's task, read by the SD task. A bool store is
 * atomic on PIC32MZ, and the read-then-clear below is single-writer (SD task
 * only), so a concurrent set is preserved for the next pass rather than lost --
 * no critical section is needed for the flag itself. */
static volatile bool gSdTeardownRequested = false;

/* #757: end a rotation's open window on a path that will never write.
 *
 * Closing the window is not optional. While gSdRotating is set the streaming
 * task keeps filling the circular buffer on the strength of a promise that
 * something will drain it; if the open ends without a handle -- a bucket
 * refusal, a teardown, a failed create -- that promise is broken and the flag
 * must be cleared or the encoder buffers forever into a dead path.
 *
 * Whatever it already buffered cannot be recovered: there is no file to write
 * it to. It is still real SD loss, so it is counted rather than dropped
 * quietly, and the buffer is reset so the next session does not inherit a
 * half-written file's header.
 *
 * The success path does NOT come here -- it just clears the flag, because the
 * WRITE_TO_FILE arm of IsBufferAccepting() takes over and the buffered bytes
 * are about to be written, not lost. */
/* #799: which directory an operation should act on.

 * Only SD:LISt? sets `opDirectory`, and only for the duration of that one
 * listing -- it is cleared when the command is armed without an operand. Every
 * other operation (GET / DELete / CRC / logging) reads `directory`, the
 * persistent working directory, which now changes ONLY through SD:DIRectory.
 *
 * Before this, the listing copied its operand into `directory` and left it
 * there, so a query silently repositioned all of those. */
static const char* sd_ListDirTarget(const sd_card_manager_settings_t* cfg) {
    if (cfg == NULL) {
        return "";
    }
    if (cfg->mode == SD_CARD_MANAGER_MODE_LIST_DIRECTORY
            && cfg->opDirectory[0] != '\0') {
        return cfg->opDirectory;
    }
    return cfg->directory;
}

/* #1437: close the rotation window but KEEP what it buffered, for an abort
 * whose new file opened: UNMOUNT_DISK's drain writes it to that file. Same
 * mutex ordering as sd_AbandonRotationWindow below, for the same reason: a
 * writer that takes the mutex after this sees the flag false and refuses, so
 * nothing lands in the ring after the count. */
static void sd_EndRotationWindowKeepingBuffer(void) {
    SD_TakeMutexDebug(gSDCardData.wMutex, "end_rotation_keep");
    gSdRotating = false;
    size_t buffered = CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf);
    xSemaphoreGive(gSDCardData.wMutex);
    LOG_I("[SD] rotation open torn down after the open succeeded: kept %u "
          "buffered byte(s) for the teardown drain", (unsigned)buffered);
}

static void sd_AbandonRotationWindow(const char* why) {
    /* Clear INSIDE the mutex, not before taking it. sd_card_manager_WriteToBuffer
     * re-checks sd_card_manager_IsBufferAccepting() under this same mutex, so
     * ordering them this way leaves no gap: a writer that gets the mutex first
     * writes, and the count below includes its bytes; a writer that gets it
     * after sees the flag already false and refuses. Clearing before the take
     * would let a writer blocked on the mutex append AFTER the reset, and those
     * bytes would be neither drained nor counted. */
    SD_TakeMutexDebug(gSDCardData.wMutex, "abandon_rotation");
    gSdRotating = false;
    size_t buffered = CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf);
    CircularBuf_Reset(&gSDCardData.wCirbuf);
    sd_NoteRingDrained(false);   /* #1621 */
    xSemaphoreGive(gSDCardData.wMutex);
    if (buffered > 0u) {
        Streaming_ReportSdDiscard(buffered);
        LOG_E("[SD] rotation open abandoned (%s): discarded %u buffered byte(s)",
              why, (unsigned)buffered);
    }
}

/* ======================================================================
 * #924: per-session SD integrity manifest.
 *
 * One file per SESSION, one line per stream file, `name,bytes,0xCRC`. The
 * three functions below are the whole mechanism; everything else #924 adds is
 * the running CRC in SDCardWrite() above.
 *
 * ALL THREE RUN ON app_SDCardTask, and that is deliberate rather than
 * incidental. The issue's step 3 asks for the open/close to live in
 * streaming.c "beside the #824 header machinery"; they are here instead
 * because streaming.c runs on the STREAMING task (pri 6) and every SYS_FS_*
 * call in this firmware is made by the SD task (pri 5) -- which is also the
 * only task that pumps DRV_SDSPI_Tasks(), so an FS call made anywhere else
 * has nothing advancing the driver underneath it (docs/SD_SUBSYSTEM.md: SPI4
 * arbitration between the card and the WINC is at TASK level, not
 * per-transfer). #824 set exactly this precedent and for exactly this reason:
 * streaming.c BUILDS the per-file header, the SD task WRITES it.
 *
 * Nothing is left for streaming.c to build here -- a manifest line is made of
 * the file's own name, its byte count and its CRC, all of which are this
 * task's state -- so the only thing the streaming side could contribute is
 * "a streaming session started", and gWriteSessionIsStreamingLog (#824's
 * arm-time latch, set by sd_card_manager_UpdateSettingsForStreamingLog)
 * already carries precisely that. The issue's substance is unchanged: one
 * manifest per session, exactly one extra f_open(CREATE), written with direct
 * SYS_FS_FileWrite calls and never through the SD circular buffer.
 *
 * NOT ROUTED THROUGH THE CIRCULAR BUFFER, for the same reason #824 took the
 * header off it: bytes travelling through the ring across a rotation are
 * unsaveable (#822/#823), and the ring is drained into the file being RETIRED
 * -- a manifest line pushed into it would land in a stream file's payload.
 *
 * NO PER-LINE FileSync, deliberately. Lines are appended inside the rotation
 * window, which #757/#822/#824 spent three issues keeping short because the
 * encoder is filling the ring throughout it; a metadata flush per rotation
 * would add SD writes to exactly the window whose cost #924's own acceptance
 * criteria measure. The close at session end flushes everything, and
 * SYS_FS_FileClose is what makes the manifest durable -- there is no window in
 * which a cleanly-stopped session leaves it unflushed. The stated consequence
 * of having no per-line sync is narrower than that: a session
 * ended by power loss or a card yank can leave a manifest short of its last
 * line(s) -- the stream files it does name are still fully described, and a
 * host that wants a CRC for an unnamed file can still ask
 * SYST:STOR:SD:CRC? for it.
 * ====================================================================== */

/* #924 (post-merge audit, defect 1, round 2): is `path` safe to hand to
 * SYS_FS_FILE_OPEN_WRITE, which truncates on open (FatFs FA_CREATE_ALWAYS,
 * ff.c)?
 *
 * "Safe" means: nothing is there yet, or what IS there looks like one of our
 * own manifests (the module's own accepted model is that reusing a base
 * filename across sessions overwrites the EARLIER SESSION'S OWN MANIFEST at
 * this exact path -- deliberate, unchanged by this check). Anything else --
 * a real data file that landed here some other way -- must not be silently
 * destroyed.
 *
 * FAILS SAFE on an unreadable stat/open/read: a transient card error at
 * exactly this moment must not be read as "nothing is here", which would
 * reopen the hole this function exists to close. Mirrors sd_IsExistingSplitPart's
 * own "failing safe rather than reading it as absent" idiom above -- same
 * shape, same reasoning, same two error codes that legitimately mean
 * absent. */
/* ⛔⛔ #1124 r21 / ITEM 2: THE THREE-STATE INSPECTION RESULT.
 *
 * WHY A TYPE AND NOT ANOTHER OUT-PARAM. Rounds 17, 18, 19 and 20 each fixed
 * one instance of the same defect: a `bool` inspector whose `false` meant
 * BOTH "I looked, and the hazard is absent" and "I could not look", with a
 * caller taking the permissive reading. r20's remedy was the out-param
 * (`bool *fsFault`) that this file already used in three other places. That
 * remedy is sound at each site and still wrong as a strategy, for one reason:
 *
 *   ⚠ AN OUT-PARAM MAKES THE THIRD STATE OPTIONAL TO READ. The fault is in a
 *     variable the caller may ignore, and nothing -- not the compiler, not a
 *     reviewer skimming the call -- requires it to be consulted. A caller that
 *     ignores it is back to exactly the two-valued check the out-param was
 *     added to fix, and r20's own finding at :2249 was that caller.
 *
 * Five instances says the SHAPE is the problem, so the fix is a type that
 * cannot be collapsed: the fault is IN the value, there is no permissive
 * default to fall into, and `switch` over it without a FAULT case warns. A
 * caller that only cares "may I proceed?" writes `== SD_INSPECT_CLEAR`, which
 * is fail-closed for both other states by construction.
 *
 * ⭐ IT ALSO FOUND ONE. Converting sd_NameIsRotationPartOfExistingManifest()
 * -- written in r20, as part of the fix for this very class -- exposed a live
 * fail-open: it ended `return (SYS_FS_FileStat(owner, &st) == SUCCESS);`, so
 * an I/O fault on the owning manifest read as "no owner exists", and with the
 * opt-in that authorised the truncation the function exists to refuse. r20
 * fixed the two instances it was looking at and wrote a third.
 */
typedef enum {
    /* Inspected, and the hazard is ABSENT. The only value that permits the
     * guarded action. */
    SD_INSPECT_CLEAR = 0,
    /* Inspected, and the hazard is PRESENT. Refuse -- a known condition. */
    SD_INSPECT_HAZARD,
    /* NOT inspected: a stat, open or read failed for a reason that is not
     * "absent", or a record did not parse. Refuse. An unreadable thing is not
     * an absent one; that conflation is r18 finding 3. */
    SD_INSPECT_FAULT
} sd_InspectResult;

/* ⛔ #1124 r20: `false` MEANT TWO THINGS AND ONE CALLER PICKED THE WRONG ONE.
 *
 * This returned false both for "definitely not a manifest" (safe -- leave it
 * alone) and for "could not determine" (a fault -- must refuse). Its own error
 * handling was right: every fault path returns false. But
 * sd_RemoveStaleManifestAt read that as the first meaning, logged "holds a
 * non-manifest file", and returned TRUE -- permission to truncate. r19
 * findings at :2246/:2249.
 *
 * The fault is now reported separately, through the out-param this file
 * already uses for exactly this shape (sd_BucketDirExists,
 * sd_TargetExistsInBucketPath). Callers that refuse on any false are
 * unaffected; the one that distinguished now has something to distinguish on.
 * Third instance in this module of a two-valued answer collapsing a third
 * state onto the permissive value.
 */
/* #1124 r21: the out-param is gone -- see sd_InspectResult above. CLEAR means
 * "ours to destroy", HAZARD "something else is there", FAULT "could not tell". */
static sd_InspectResult sd_InspectManifestPathOverwritable(const char *path) {
    SD_TASK_SCRATCH SYS_FS_FSTAT st;
    memset(&st, 0, sizeof(st));
    if (SYS_FS_FileStat(path, &st) != SYS_FS_RES_SUCCESS) {
        SYS_FS_ERROR e = SYS_FS_Error();
        if (e != SYS_FS_ERROR_NO_PATH && e != SYS_FS_ERROR_NO_FILE) {
            LOG_E("[SD] #924 manifest-path stat failed err=%d - failing "
                  "safe rather than reading it as absent", (int)e);
            return SD_INSPECT_FAULT;
        }
        return SD_INSPECT_CLEAR;    /* genuinely absent: nothing to overwrite */
    }
    /* ⛔ #1124 r17: A DIRECTORY IS NOT OURS TO DESTROY, and this is checked
     * BEFORE the size shortcut below, because a directory stats with
     * fsize == 0 and would take it.
     *
     * This predicate was written to guard an OPEN-FOR-WRITE, where saying
     * "yes" about a directory is harmless -- the open simply fails. r16 reused
     * it to guard an UNLINK, where SYS_FS_FileDirectoryRemove removes
     * directories too, so the same "yes" authorises deleting one. Reusing a
     * predicate is only sound where the guarded ACTION is the same, and the
     * r16 PR argued the reuse was the SAFER choice on precisely the ground
     * that made it wrong. */
    if ((st.fattrib & SYS_FS_ATTR_DIR) != 0) {
        LOG_E("[SD] #924 the manifest path is a DIRECTORY - refusing to touch it");
        return SD_INSPECT_HAZARD;
    }
    if (st.fsize == 0u) {
        return SD_INSPECT_CLEAR;    /* nothing there to be destroyed either way */
    }

    /* #1368: SD_MANIFEST_PEEK_CHUNK, not SD_MANIFEST_LINE_MAX. The verdict
     * below is only trusted when the whole first line was visible, and
     * the _Static_assert tying SD_MANIFEST_LINE_MAX < SD_MANIFEST_PEEK_CHUNK
     * is what makes that check unable to fire on a record we wrote: at
     * SD_MANIFEST_LINE_MAX a maximum-length record of ours would sit at
     * the buffer's edge. Static (SD_TASK_SCRATCH), so +120 B of RAM, not
     * stack. */
    SD_TASK_SCRATCH char peek[SD_MANIFEST_PEEK_CHUNK];
    SYS_FS_HANDLE probeHandle = SYS_FS_FileOpen(path, SYS_FS_FILE_OPEN_READ);
    size_t peekRead;

    if (probeHandle == SYS_FS_HANDLE_INVALID) {
        LOG_E("[SD] #924 could not inspect the file at the manifest path "
              "(err=%d) - refusing to risk it", (int)SYS_FS_Error());
        return SD_INSPECT_FAULT;
    }
    peekRead = SYS_FS_FileRead(probeHandle, peek, sizeof(peek));
    /* ⛔ #1124 r12 review leg: this close result is NOT cosmetic, which is why
     * it is no longer discarded. FF_FS_LOCK is 10, so a handle that fails to
     * close keeps its lock slot -- and the slot is what some LATER open needs.
     * The failure then surfaces as an apparently spontaneous FR_LOCKED on a
     * DIFFERENT file, the same class of defect #924's own post-merge audit
     * found in the manifest/stream-file collision. Nothing here can release
     * the slot, so the diagnostic IS the remedy: it gives that later
     * FR_LOCKED a cause in the log instead of leaving it unexplained.
     *
     * The path is deliberately not printed: this buffer can be 87 characters
     * and Logger's content ceiling is 125, so naming it would push the line
     * over and truncate the TAIL -- losing the lock-slot explanation, which is
     * the only part worth having. The manifest open logs the path on the very
     * next line anyway. (Two sibling LOG_Es in this function ARE over that
     * ceiling at 169 and 199 bytes; they belong to #1110's sweep under the
     * same ruling that split this work, and are not touched here.) */
    if (SYS_FS_FileClose(probeHandle) != SYS_FS_RES_SUCCESS) {
        LOG_E("[SD] #924 manifest probe close failed (err=%d) - a FatFs lock "
              "slot may stick", (int)SYS_FS_Error());
    }
    if (peekRead == (size_t)-1) {
        LOG_E("[SD] #924 could not read the file at the manifest path - "
              "refusing to risk it");
        return SD_INSPECT_FAULT;
    }
    /* #1368 (#1124 Residual 12): "not a manifest" and "could not see the
     * first line" are different answers. A first line with no terminator
     * in a FULL read was never
     * inspected, so it is FAULT, not HAZARD: HAZARD tells
     * sd_RemoveStaleManifestAt to leave the file and let the truncation
     * proceed, which kept a stale size/CRC beside the new data. FAULT
     * refuses the truncation there, and at sd_OpenSessionManifest it is
     * the same "no sidecar" outcome HAZARD already had. */
    if (!SdManifest_FirstLineFullyVisible(peek, peekRead, sizeof(peek))) {
        /* log_budget: max=87 */
        LOG_E("[SD1124] unparsable manifest-path first line exceeds %u bytes",
              (unsigned)sizeof(peek));
        return SD_INSPECT_FAULT;
    }
    return SdManifest_FirstLineLooksLikeManifest(peek, peekRead)
            ? SD_INSPECT_CLEAR      /* one of ours */
            : SD_INSPECT_HAZARD;    /* a real file at this name: not ours */
}

/* Open this session's manifest. Called AT MOST ONCE per session -- see
 * manifestOpenAttempted. A failure is logged and the session continues
 * without a manifest: integrity bookkeeping must never be able to stop a
 * logging session. */
/* Remove one stale manifest, or explain why it was left. #1124 r16.
 *
 * Only ever removes something sd_ManifestPathSafeToOverwrite() already
 * considers ours to destroy -- the SAME predicate the create path uses -- so
 * this can never delete a user file that happens to occupy the manifest name.
 * Reusing that predicate rather than writing a second one is deliberate: two
 * predicates for "is this ours" would be free to disagree, and the create path
 * is the one whose judgement is already trusted.
 *
 * Absence is the common case and is NOT an error: the stat is what separates it
 * from a removal failure, so a session whose predecessor left no manifest logs
 * nothing at all.
 *
 * ⚠ No path in any message here, by this file's own convention: this buffer
 * reaches 87 characters and Logger's content ceiling is 125, so naming the
 * file would push the line over and truncate the TAIL -- which is the part
 * that says what went wrong.
 */
/* Remove the manifest at `path`, and say whether the data file it describes is
 * now SAFE TO TRUNCATE. #1124 r18.
 *
 * ⛔ r18 finding 2: this used to return void, so a failed removal was logged
 * and the caller truncated the data anyway -- a fail-OPEN on the one step that
 * exists to stop a stale record. The caller now refuses the truncation, so the
 * worst case is a session that does not log rather than a record that
 * confidently describes bytes that are gone.
 *
 * Only ever removes what sd_ManifestPathSafeToOverwrite() already considers
 * ours to destroy -- the SAME predicate the create path uses, so the two
 * cannot disagree about what is ours.
 *
 * ⚠ A NON-MANIFEST file at this name returns TRUE, deliberately. It is not a
 * manifest, so it cannot be mistaken for a correct record of the new data; a
 * reader gets garbage, which is detectable, rather than a validating lie. The
 * alternative is deleting a user file, which is strictly worse.
 *
 * ⚠ No path in any message, by this file's convention: the buffer reaches 87
 * characters against Logger's 125-byte content ceiling, so naming the file
 * would truncate the tail -- the part that says what went wrong.
 */
static sd_InspectResult sd_RemoveStaleManifestAt(const char *path) {
    SD_TASK_SCRATCH SYS_FS_FSTAT st;
    memset(&st, 0, sizeof(st));
    if (SYS_FS_FileStat(path, &st) != SYS_FS_RES_SUCCESS) {
        /* ⛔ #1124 r20 (:2246): A STAT FAULT IS NOT AN ABSENCE. This returned
         * true for EVERY failure, so an unreadable card read as "nothing there
         * -- nothing stale" and authorised the truncation. */
        const SYS_FS_ERROR e = SYS_FS_Error();
        if (e != SYS_FS_ERROR_NO_PATH && e != SYS_FS_ERROR_NO_FILE) {
            LOG_E("[SD1124] unreadable mfststat e=%d", (int)e);
            return SD_INSPECT_FAULT;
        }
        return SD_INSPECT_CLEAR;        /* genuinely absent -- nothing stale */
    }
    switch (sd_InspectManifestPathOverwritable(path)) {
        case SD_INSPECT_FAULT:
            /* ⛔ #1124 r20 (:2249): the inspector REFUSED because it could not
             * tell, and this arm reported that as "holds a non-manifest file"
             * and returned TRUE -- converting a refusal into permission. The
             * inspector was right; this caller discarded the distinction.
             * r21: the distinction is now in the VALUE, so discarding it needs
             * a `case` that says so rather than an ignored out-param. */
            LOG_E("[SD1124] unparsable inspect");
            return SD_INSPECT_FAULT;
        case SD_INSPECT_HAZARD:
            /* ⚠ Deliberately CLEAR, as this function's header argues: a
             * NON-manifest file at this name is not removed, and cannot be
             * mistaken for a correct record of the new data either. Deleting a
             * user file would be strictly worse. */
            LOG_E("[SD1124] note not a manifest - left as is");
            return SD_INSPECT_CLEAR;
        case SD_INSPECT_CLEAR:
        default:
            break;
    }
    if (SYS_FS_FileDirectoryRemove(path) != SYS_FS_RES_SUCCESS) {
        LOG_E("[SD1124] notours stale not removed e=%d",
              (int)SYS_FS_Error());
        return SD_INSPECT_HAZARD;       /* a stale record we could not clear */
    }
    LOG_I("[SD] #1124 removed a prior session's manifest for this name");
    return SD_INSPECT_CLEAR;
}

/* ⛔ #1124 r20: THE ONE DERIVATION OF THIS SESSION'S MANIFEST PATH.
 *
 * r19 finding 1 (and r18's finding 1 before it, which I said I had closed
 * structurally and had not): the gate derived the manifest name from
 * basename(dataPath) while sd_OpenSessionManifest derived it from
 * gpSDCardSettings->file. Those agree only while the configured name contains
 * no separator. For SD:FILE "sub/exp.csv" creation writes
 * <dir>/sub/exp.csv.mfst and the gate computed <dir>/exp.csv.mfst -- a
 * DIFFERENT capture's sidecar, which the gate would then refuse on or, with
 * the opt-in, delete.
 *
 * I had written in the r19 body that one resolved path was used for both. It
 * was not: I left the basename call in the gate and described the intent
 * instead of implementing it. So this is now ONE function that both callers
 * use, which is what makes the agreement structural rather than a property two
 * call sites have to keep remembering.
 *
 * Returns false when the name cannot be formed, which both callers must treat
 * as "no manifest can exist at that name" -- not as permission to proceed with
 * a destructive step.
 */
/* #1124 r21: the derivation, parameterised. The arm-time authorisation
 * snapshot (item 1) must resolve the path from the settings the CLIENT just
 * sent -- `pSettings`, which has not been copied into gpSDCardSettings yet at
 * that point in sd_UpdateSettingsImpl -- so the one derivation has to be
 * reachable without reading the globals. Still exactly one snprintf of this
 * shape in the module: sd_SessionManifestPath now calls through here rather
 * than formatting a second copy. */
static bool sd_ManifestPathFor(char *out, size_t outLen,
                               const char *dir, const char *file) {
    const int w = snprintf(out, outLen, "%.*s/%s" SD_MANIFEST_EXT,
                           (int)SdManifest_CanonicalDirLen(dir), dir, file);
    return (w >= 0) && ((size_t)w < outLen);
}

static bool sd_SessionManifestPath(char *out, size_t outLen) {
    return sd_ManifestPathFor(out, outLen, gpSDCardSettings->directory,
                              gpSDCardSettings->file);
}

/* ⛔ #1124 r20: does `name` look like a ROTATION PART of some other base?
 *
 * r19 finding 2 (r18's finding 2, returning through the opt-in exactly as I
 * predicted in the r19 body and then did not guard). SD:FILE "exp-1.csv",1
 * truncates a part that a PREVIOUS session recorded in exp.csv.mfst, and that
 * manifest is not at this target's manifest name, so nothing above sees it --
 * the record survives, still claiming bytes that have changed.
 *
 * The opt-in cannot authorise this. The user asked to overwrite exp-1.csv;
 * they did not ask to invalidate exp.csv.mfst, which they may not know exists.
 * So an opt-in whose target is a rotation part of an EXISTING manifest's base
 * is refused rather than honoured -- the same principle as everything else
 * here: refuse what cannot be proved safe, and never destroy a record on a
 * guess about whose it is.
 *
 * Split on the LAST '-' before the extension, because split parts are
 * "<base>-N<ext>" with N unpadded.
 */
/* ⛔⛔ #1124 r21 / ITEM 2 FOUND A LIVE DEFECT HERE. This returned `bool`, and
 * its last statement was
 *
 *     return (SYS_FS_FileStat(owner, &st) == SYS_FS_RES_SUCCESS);
 *
 * so EVERY stat failure -- including a genuine I/O fault on the owning
 * manifest -- read as "there is no owner", the permissive answer, and with the
 * overwrite opt-in that authorised the very truncation this function exists to
 * refuse. Written in r20, in the same round whose whole subject was this
 * class, two functions above the comment explaining it. That is the argument
 * for the type rather than another out-param: the shape reproduces itself
 * faster than the instances get fixed. */
static sd_InspectResult sd_NameIsRotationPartOfExistingManifest(const char *name) {
    char owner[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX
               + SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX
               + sizeof(SD_MANIFEST_EXT) + 2u];
    /* ⛔ #1124 r40 finding 3: THE LEAF ONLY, for both the extension and the
     * "-N". strrchr over the whole name took a dot in a DIRECTORY component
     * ("sub-1.csv/exp") as the extension, read "sub-1" as part 1 of "sub", and
     * refused a fresh capture as MANIFEST_NOT_OURS -- and missed the real
     * owner of "a.b/exp-1". generateFilename and extractBaseFilename take the
     * extension through sd_leafExtension (#1187); this parse must split the
     * name the way they built it, so it calls the same function. */
    const char *slash = strrchr(name, '/');
    const char *leaf = (slash != NULL) ? (slash + 1) : name;
    const char *dot = sd_leafExtension(name);
    const char *end = (dot != NULL) ? dot : (name + strlen(name));
    const char *dash = NULL;
    for (const char *q = leaf; q < end; q++) {
        if (*q == '-') { dash = q; }
    }
    if (dash == NULL || (dash + 1) >= end) {
        return SD_INSPECT_CLEAR;        /* no "-N" tail: not a part */
    }
    /* ⛔⛔ #1124 r28 AUDIT MEDIUM, BOTH LEGS: ONE PARSER, NOT A COPY OF ITS RULE.
     *
     * The suffix must be something generateFilename's "%u" can emit for a real
     * rotation part, and that rule lives in SdManifest_ParsePartIndexDigits
     * rather than here. A local copy was found at r28 still accepting PADDED
     * suffixes ("-01": it stripped them, found an unrelated `exp.csv.mfst` and
     * refused a fresh `exp-01.csv` even WITH the opt-in granted), and "-0"
     * (counter 0 emits the UNSUFFIXED name) and `-4294967296` (cannot fit
     * fileCounter) were accepted too. (Its other consumer, the foreign scan's
     * SdManifest_PartIndexOf, was removed by #1367.)
     *
     * ⚠ The digit loop in SD_DirHasBucketComponent (SCPIStorageSD.c) must do
     * the OPPOSITE: buckets are "P%03u", so `P001` is padded BY DESIGN, and
     * giving it this rule would break bucket matching. */
    if (SdManifest_ParsePartIndexDigits(dash + 1, end) == SDMANIFEST_PART_NONE) {
        return SD_INSPECT_CLEAR;        /* not a suffix any session emits */
    }
    /* Rebuild "<base><ext>.mfst" in the configured directory. */
    const int w = snprintf(owner, sizeof(owner), "%.*s/%.*s%s" SD_MANIFEST_EXT,
                           (int)SdManifest_CanonicalDirLen(gpSDCardSettings->directory),
                           gpSDCardSettings->directory,
                           (int)(dash - name), name,
                           (dot != NULL) ? dot : "");
    if (w < 0 || (size_t)w >= sizeof(owner)) {
        /* Cannot name it, so nothing could have created a manifest there
         * either: `owner` is sized at the MAXIMUM a configured directory plus
         * filename can contribute, so an overflow here means the settings
         * already exceed their own documented limits. */
        return SD_INSPECT_CLEAR;
    }
    SD_TASK_SCRATCH SYS_FS_FSTAT st;
    memset(&st, 0, sizeof(st));
    if (SYS_FS_FileStat(owner, &st) == SYS_FS_RES_SUCCESS) {
        return SD_INSPECT_HAZARD;       /* an existing manifest owns this base */
    }
    /* ⛔ r21: THE FIX. Separate "no such manifest" from "could not look". */
    const SYS_FS_ERROR e = SYS_FS_Error();
    if (e != SYS_FS_ERROR_NO_PATH && e != SYS_FS_ERROR_NO_FILE) {
        /* log_budget: max=86 -- a manifest path, as for `mfst` above. The old
         * bound said 90, and `owner` is now `ownr` so the line fits the
         * 125-byte ceiling with a full-length path. */
        LOG_E("[SD1124] unreadable ownr %s e=%d", owner, (int)e);
        return SD_INSPECT_FAULT;
    }
    return SD_INSPECT_CLEAR;
}

/* #1366 RAM: THE WALK ADDS NO STATIC BUFFERS. BSS is at its ceiling on this
 * target (see sd_TargetExistsInBucketPath): the first version of this walk
 * gave each callback its own SD_TASK_SCRATCH path, ~1.9 KB in all, and the link
 * failed with "Not enough memory for stack". So, as sd_TargetExistsInBucketPath
 * does, the paths are built in gSDCardData.filePath, split in two halves so
 * sd_DefNameDataInBucket can hold a bucket path and the joined path at once;
 * the stat buffer is automatic, as in sd_BucketDirExists, the same depth the
 * open path's #689 pre-walk already reaches; and the candidate itself lives in
 * gSDCardData.baseFilename (see the walk's call site).
 *
 * Safe for the same reason, and only in the same window: filePath is memset at
 * OPEN_FILE entry, the walk runs in the session's first open before the
 * pre-walk, and generateFilename writes the real path over it before anything
 * reads it. None of the walk's callees reads gSDCardData. */
#define SD_DEFNAME_SCRATCH_HALF (sizeof(gSDCardData.filePath) / 2u)
#define SD_DEFNAME_BUCKET_PATH_MAX \
        (SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1u \
         + (sizeof(SD_CARD_MANAGER_BUCKET_PREFIX) - 1u) + 3u + 1u)
_Static_assert(SD_DEFNAME_SCRATCH_HALF >= SD_SESSION_MANIFEST_PATH_MAX,
               "#1366: half of filePath must hold a session manifest path");
_Static_assert(SD_DEFNAME_SCRATCH_HALF
               >= SD_DEFNAME_BUCKET_PATH_MAX + SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1u,
               "#1366: half of filePath must hold a bucket path joined to a name");

/* #1366: what one SYS_FS_FileStat says about one path, for the default-name
 * walk. Anything but "no such file / no such path" from a failed stat is a
 * fault, never an absence -- the same rule every existence check here uses. */
/* One SYS_FS_FileStat mapped to absent / present / fault -- the only place
 * that mapping lives. *isDir says whether a PRESENT entry is a directory. */
static SdDefName_Stat sd_StatPath(const char *path, bool *isDir) {
    SYS_FS_FSTAT st;
    memset(&st, 0, sizeof(st));
    *isDir = false;
    if (SYS_FS_FileStat(path, &st) == SYS_FS_RES_SUCCESS) {
        *isDir = (st.fattrib & SYS_FS_ATTR_DIR) != 0;
        return SDDEFNAME_STAT_PRESENT;
    }
    const SYS_FS_ERROR e = SYS_FS_Error();
    if (e == SYS_FS_ERROR_NO_FILE || e == SYS_FS_ERROR_NO_PATH) {
        return SDDEFNAME_STAT_ABSENT;
    }
    LOG_E("[SD] #1366 stat '%.60s' failed e=%d", path, (int)e);
    return SDDEFNAME_STAT_FAULT;
}

static SdDefName_Stat sd_DefaultNameStat(const char *path) {
    bool isDir;
    return sd_StatPath(path, &isDir);
}

/* #1366: the four filesystem questions behind SdDefName_CheckCandidate
 * (Util/SdDefaultName.h), which owns the order they are asked in and what the
 * answers add up to. Each is one stat in the configured directory. A path that
 * does not fit is a FAULT, never an absence. */
static SdDefName_Stat sd_DefNameManifest(const char *candidate, void *ctx) {
    (void)ctx;
    char *path = gSDCardData.filePath;
    if (!sd_ManifestPathFor(path, SD_DEFNAME_SCRATCH_HALF,
                            gpSDCardSettings->directory, candidate)) {
        return SDDEFNAME_STAT_FAULT;
    }
    return sd_DefaultNameStat(path);
}

static SdDefName_Stat sd_DefNameBucketDir(unsigned bucket, void *ctx) {
    (void)ctx;
    char *path = gSDCardData.filePath;
    if (!sd_BuildBucketPath(path, SD_DEFNAME_SCRATCH_HALF,
                            gpSDCardSettings->directory, (uint32_t)bucket)) {
        return SDDEFNAME_STAT_FAULT;
    }
    bool fsError = false;
    const bool present = sd_BucketDirExists(path, &fsError);
    if (fsError) {
        return SDDEFNAME_STAT_FAULT;
    }
    return present ? SDDEFNAME_STAT_PRESENT : SDDEFNAME_STAT_ABSENT;
}

static SdDefName_Stat sd_DefNameDataInBucket(unsigned bucket, const char *candidate,
                                             void *ctx) {
    (void)ctx;
    char *bucketPath = gSDCardData.filePath;
    char *path = gSDCardData.filePath + SD_DEFNAME_SCRATCH_HALF;
    if (!sd_BuildBucketPath(bucketPath, SD_DEFNAME_SCRATCH_HALF,
                            gpSDCardSettings->directory, (uint32_t)bucket)) {
        return SDDEFNAME_STAT_FAULT;
    }
    /* Part 0's name, built the way sd_TargetExistsInBucketPath builds it: a
     * canonical "<bucket>/<name>" join, empty when it does not fit. */
    generateFilename(path, SD_DEFNAME_SCRATCH_HALF, 0u, bucketPath, candidate,
                     candidate);
    if (path[0] == '\0') {
        return SDDEFNAME_STAT_FAULT;
    }
    return sd_DefaultNameStat(path);
}

/* Generated names never end in "-<digits>", so this answers ABSENT for every
 * candidate today; it is asked anyway so the rule does not depend on the
 * naming scheme. A recorded part of a FOREIGN manifest is not one of these
 * questions: sd_TargetSafeToOpenForWrite still runs on the chosen name and
 * refuses it, so that case fails safe as a refusal. */
static SdDefName_Stat sd_DefNameRotationPart(const char *candidate, void *ctx) {
    (void)ctx;
    switch (sd_NameIsRotationPartOfExistingManifest(candidate)) {
        case SD_INSPECT_HAZARD: return SDDEFNAME_STAT_PRESENT;
        case SD_INSPECT_FAULT:  return SDDEFNAME_STAT_FAULT;
        case SD_INSPECT_CLEAR:
        default:                return SDDEFNAME_STAT_ABSENT;
    }
}

static const SdDefName_Checks sd_DefNameChecks = {   /* const: flash, not RAM */
    .manifest = sd_DefNameManifest,
    .bucketDir = sd_DefNameBucketDir,
    .dataInBucket = sd_DefNameDataInBucket,
    .rotationPart = sd_DefNameRotationPart,
    .maxBucket = SD_CARD_MANAGER_MAX_BUCKET,
    .ctx = NULL,
};

/* ---- #1367: the START-time part-name scan -------------------------------
 *
 * Operator direction (2026-12-05): a duplicate name gets a "_NNN" successor,
 * as Windows does, rather than a refusal -- in the subset that is safe while
 * no shipped client reads SD:FILE? (see sd_ChooseSessionName). Before a
 * session's first open this reads the NAMES in the configured directory and
 * in each existing #689 bucket, once, and answers three questions:
 *   - which candidates (the base and its _001.._063 successors) already have a
 *     rotation-part name on the card -- the PART mask;
 *   - which candidates are themselves taken -- a file or directory of that
 *     name anywhere, or its manifest in the configured directory -- the BASE
 *     mask. That is what SdDefName_CheckCandidate's manifest and
 *     data-in-bucket stats asked one candidate at a time, ~0.93 s per
 *     candidate on a card at the bucket ceiling (measured, #1367 PR body);
 *     the walk now asks only rotationPart, which stats nothing for a "_NNN"
 *     name, and tests/host pins that scan + probe give CheckCandidate's
 *     answer on every candidate;
 *   - under a ",1" grant, whether a part name of the base is ANOTHER
 *     session's file (SdPartScan.h, cases (i) and (ii)).
 * No manifest body is read. Any readdir or stat fault is a FAULT and START is
 * refused as unreadable: a scan that could not finish is not a clean scan.
 *
 * Bounds: at most SD_CARD_MANAGER_MAX_BUCKET + 1 directories, and at most
 * SD_PARTSCAN_DIR_READ_MAX entries per directory. #689 keeps a directory near
 * SD_CARD_MANAGER_MAX_DIR_FILES, but this walk reads EVERYTHING a user left in
 * the directory, so its bound is a CORRUPTION GUARD, not a capacity policy:
 * it exists only to stop an unterminated walk on a corrupt filesystem. It is
 * the value the removed scan used (SD_FOREIGN_SCAN_MAX_DIR_ENTRIES), and FAT
 * itself caps a directory at 65,536 32-byte entries. Audit r5: a 2048 cap
 * refused START in a healthy directory of 2,048 unrelated files, which logged
 * before #1367. A directory that large is slow to read (about 0.14 ms per
 * name on the bench card, so ~9 s at the bound, past START's 5 s wait); the
 * removed scan read the same entries and more. The timing on a card filled to
 * the bucket ceiling is in the #1367 PR body.
 *
 * Paths are built in gSDCardData.filePath's two halves, for the same reason
 * and in the same window as the #1366 walk (see SD_DEFNAME_SCRATCH_HALF): the
 * scan runs before that walk, and generateFilename writes the real path over
 * both afterwards. The stat buffer is automatic, as in CountDirEntries. */
#define SD_PARTSCAN_DIR_READ_MAX       65536u
_Static_assert(SD_PARTSCAN_DIR_READ_MAX >= 65536u,
               "#1367 r5: a corruption guard at FAT's directory limit, never a capacity cap");
_Static_assert(SD_CARD_MANAGER_DEFAULT_NAME_MAX <= SDPARTSCAN_MASK_BITS,
               "#1367: the taken-mask has one bit per candidate");
_Static_assert(SD_CARD_MANAGER_MAX_BUCKET <= SDNAMEFOLDERS_MAX,
               "#1532: one bit per folder");
_Static_assert(SDNAMEFOLDERS_TEXT > SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX
               && SDNAMEFOLDERS_TEXT > SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX,
               "#1532: the list must hold a full directory and name");
_Static_assert(SD_DEFNAME_SCRATCH_HALF
               >= SD_DEFNAME_BUCKET_PATH_MAX + SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 11u,
               "#1367: half of filePath must hold a bucket path joined to a part name");

/* #1367: the START pass's stat of a part manifest's DATA path, as the #1366
 * walk asks it. A directory there counts as present: it occupies the path. */
static SdDefName_Stat sd_PartGuardStat(const char *path, void *ctx) {
    (void)ctx;
    return sd_DefaultNameStat(path);
}

/* #1367 r6: the open-time guard's stat of a MANIFEST path. It reports the
 * entry's type, because a directory wearing a manifest's name is not a
 * manifest (SdPartGuard_Ask decides that, where tests/host can pin it). */
static SdPartGuard_Entry sd_PartGuardEntry(const char *path, void *ctx) {
    (void)ctx;
    bool isDir = false;
    switch (sd_StatPath(path, &isDir)) {
        case SDDEFNAME_STAT_PRESENT:
            return isDir ? SDPARTGUARD_ENTRY_DIR : SDPARTGUARD_ENTRY_FILE;
        case SDDEFNAME_STAT_ABSENT:
            return SDPARTGUARD_ENTRY_ABSENT;
        case SDDEFNAME_STAT_FAULT:
        default:
            return SDPARTGUARD_ENTRY_FAULT;
    }
}

/* Read one directory's names into `d` (SdPartScan_DirBegin already run).
 * ABSENT: it does not exist. PRESENT: read to the end. FAULT: could not be
 * read to the end. The decisions are SdPartScan_DirFeed's; this is only the
 * I/O. The ",1" check after the read (SdPartScan_DirFinish) is the caller's.
 *
 * Both of an entry's names are fed: `fname` (the long name) and, when it
 * differs, `altname` (the 8.3 name), because the stats the scan replaces
 * (sd_DefaultNameStat -> SYS_FS_FileStat) match either.
 *
 * noinline: SYS_FS_FSTAT carries a 256-byte name, and inlined into
 * sd_ChooseSessionName it sat in that frame for the whole walk, stacked on
 * the walk's own stat chain (-fstack-usage: 800 B frame). Out of line it is
 * live only while a directory is read -- which is also why DirFinish, whose
 * stat reaches sd_DefaultNameStat's own 320 B frame, runs in the caller after
 * this returns rather than under this frame. */
static __attribute__((noinline)) SdDefName_Stat sd_PartScanDir(
        const char *dirPath, const SdPartScan_Query *q, SdPartScan_Dir *d) {
    SYS_FS_HANDLE dh = SYS_FS_DirOpen(dirPath);
    if (dh == SYS_FS_HANDLE_INVALID) {
        const SYS_FS_ERROR e = SYS_FS_Error();
        if (e == SYS_FS_ERROR_NO_PATH || e == SYS_FS_ERROR_NO_FILE) {
            return SDDEFNAME_STAT_ABSENT;
        }
        LOG_E("[SD] #1367 scan open '%.50s' e=%d", dirPath, (int)e);
        return SDDEFNAME_STAT_FAULT;
    }
    bool readOk = true;
    SYS_FS_FSTAT st;
    memset(&st, 0, sizeof(st));
    for (uint32_t read = 0u; ; read++) {
        if (read >= SD_PARTSCAN_DIR_READ_MAX) {
            LOG_E("[SD] #1367 scan '%.50s' over %u entries",
                  dirPath, (unsigned)SD_PARTSCAN_DIR_READ_MAX);
            readOk = false;
            break;
        }
        if (SYS_FS_DirRead(dh, &st) == SYS_FS_RES_FAILURE) {
            LOG_E("[SD] #1367 scan read '%.50s' e=%d", dirPath, (int)SYS_FS_Error());
            readOk = false;
            break;
        }
        if (st.fname[0] == '\0') {
            break;                                  /* end of directory */
        }
        const bool isDir = (st.fattrib & SYS_FS_ATTR_DIR) != 0;
        SdPartScan_DirFeed(d, q, st.fname, isDir);
        st.altname[sizeof(st.altname) - 1u] = '\0';
        const size_t altLen = strlen(st.altname);
        if (altLen != 0u && (altLen != strlen(st.fname)
                             || !SdPartScan_EqFold(st.altname, st.fname, altLen))) {
            SdPartScan_DirFeed(d, q, st.altname, isDir);
        }
    }
    (void)SYS_FS_DirClose(dh);
    return readOk ? SDDEFNAME_STAT_PRESENT : SDDEFNAME_STAT_FAULT;
}

/* The configured directory, then EVERY bucket index 1..MAX_BUCKET, reading
 * past an absent one. #689 creates buckets in ascending order, but a bucket
 * deleted on a PC leaves a gap, and this session filling it (#689 picks the
 * first bucket with room) makes the buckets past it reachable by the
 * open-time existing-target search. Stopping at the gap chose a name whose
 * part already sat past it, and that session's rotation was then refused
 * (#1367 audit r6). The removed #1124 scan probed every index for the same
 * reason; an absent index costs one failed directory open, once per session.
 * Returns FAULT, or PRESENT when every directory that exists was read (or
 * *foreign is set, which refuses START).
 * *folders: the buckets holding any name of the family, and the absent ones
 * (#1532). */
static SdDefName_Stat sd_PartScan(const SdPartScan_Query *q, SdPartScan_Masks *masks,
                                  bool *foreign, SdFolderBits *folders) {
    char *dirPath = gSDCardData.filePath;
    masks->part = 0u;
    masks->base = 0u;
    *foreign = false;
    memset(folders, 0, sizeof(*folders));
    SdPartScan_Home home;           /* (i)'s carry: see SdPartScan_Home */
    memset(&home, 0, sizeof(home));
    for (uint32_t b = 0u; b <= SD_CARD_MANAGER_MAX_BUCKET; b++) {
        if (!sd_BuildBucketPath(dirPath, SD_DEFNAME_SCRATCH_HALF,
                                gpSDCardSettings->directory, b)) {
            return SDDEFNAME_STAT_FAULT;
        }
        SdPartScan_Dir d;
        SdPartScan_DirBegin(&d, *masks, (b != 0u));
        if (b != 0u) {
            SdPartScan_DirSetHome(&d, &home);
        }
        const SdDefName_Stat s = sd_PartScanDir(dirPath, q, &d);
        if (s == SDDEFNAME_STAT_FAULT) {
            return s;
        }
        if (s == SDDEFNAME_STAT_ABSENT) {
            if (!SdPartScan_ReadPastAbsent(b)) {
                folders->missing = UINT64_MAX;   /* #1532: not one of them */
                break;          /* no configured directory: no bucket under it */
            }
            SdNameFolders_Note(&folders->missing, (unsigned)b);
            continue;           /* a gap: later buckets may still exist */
        }
        *masks = d.masks;
        if (d.nameHere) {
            SdNameFolders_Note(&folders->named, (unsigned)b);
        }
        /* No stat runs under an open directory handle: the read closed it. */
        const SdPartScan_DirVerdict v = SdPartScan_DirFinish(
                &d, q, dirPath, sd_PartGuardStat, NULL,
                gSDCardData.filePath + SD_DEFNAME_SCRATCH_HALF, SD_DEFNAME_SCRATCH_HALF);
        if (v == SDPARTSCAN_DIR_FAULT) {
            LOG_E("[SD] #1367 ',1' check in '%.50s' unverifiable", dirPath);
            return SDDEFNAME_STAT_FAULT;
        }
        if (v == SDPARTSCAN_DIR_FOREIGN) {
            LOG_E("[SD] #1367 ',1' foreign part in '%.50s'", dirPath);
            *foreign = true;
            break;              /* the answer is known */
        }
        if (b == 0u) {
            SdPartScan_HomeFrom(&home, &d);
        }
    }
    return SDDEFNAME_STAT_PRESENT;
}

/* #1367 + #1366: CHOOSE THE SESSION'S NAME, or say why START must refuse.
 * Runs once, at the session's first open, before extractBaseFilename and
 * before anything derives the manifest path. Returns SD_REFUSE_NONE to
 * proceed (with gpSDCardSettings->file possibly advanced to a "_NNN" name).
 *
 * The rules, and why each is where it is:
 *  - ",1" GRANTED: the user named this file and asked to overwrite it, so the
 *    name never moves -- moving it would leave the OLD file under the name the
 *    client then downloads, a silent wrong-data result, because no shipped
 *    client reads SD:FILE?. Instead a foreign part name refuses START with
 *    SD_REFUSE_FOREIGN_PART, before anything is truncated. The authoritative
 *    check is SdPartGuard_Check at the truncating open; this is its early,
 *    loud form.
 *  - NO GRANT, DEFAULT NAME: #1366's walk, now also skipping a candidate whose
 *    part names exist.
 *  - NO GRANT, USER NAME: the name advances ONLY when the name itself and its
 *    manifest are free but a part name of it exists -- the case where today's
 *    first rotation is refused mid-session and logging stops. When the named
 *    file or its manifest exists, nothing changes: the open gate refuses it
 *    as TARGET_EXISTS, exactly as before. (Advancing there too is operator
 *    item (a), pending client support for SD:FILE?.)
 *  - A name containing '/' or with an empty stem is left alone: the feature is
 *    off for it and the gate decides, as before. */
static SdWriteRefuseReason sd_ChooseSessionName(SdName_Mode mode) {
    const bool onDefaultName = (mode == SDNAME_MODE_DEFAULT_WALK);
    const bool granted = (mode == SDNAME_MODE_GRANT_CHECK);
    char base[sizeof(gpSDCardSettings->file)];
    if (onDefaultName) {
        _Static_assert(sizeof(SD_CARD_MANAGER_DEFAULT_FILE) <= sizeof(base),
                       "#1367: the default name must fit the name field");
        memcpy(base, SD_CARD_MANAGER_DEFAULT_FILE, sizeof(SD_CARD_MANAGER_DEFAULT_FILE));
    } else {
        taskENTER_CRITICAL();
        memcpy(base, gpSDCardSettings->file, sizeof(base));
        taskEXIT_CRITICAL();
        base[sizeof(base) - 1u] = '\0';
    }
    if (base[0] == '\0' || strchr(base, '/') != NULL) {
        return SD_REFUSE_NONE;
    }
    const char *dot = strrchr(base, '.');
    SdPartScan_Query q;
    q.maxCand = SD_CARD_MANAGER_DEFAULT_NAME_MAX;
    q.stem = base;
    q.stemLen = (dot != NULL) ? (size_t)(dot - base) : strlen(base);
    q.ext = (dot != NULL) ? dot : "";
    q.granted = granted;
    if (q.stemLen == 0u) {
        return SD_REFUSE_NONE;
    }
    SdPartScan_Masks masks = { 0u, 0u };
    bool foreign = false;
    SdFolderBits folders;
    if (sd_PartScan(&q, &masks, &foreign, &folders) == SDDEFNAME_STAT_FAULT) {
        LOG_E("[SD] #1367 '%.40s' part names unverifiable - refusing", base);
        return SD_REFUSE_TARGET_UNREADABLE;
    }
    /* #1532: bound to the name this scan was for. If SD:FILE commits another
     * one meanwhile, the compare at the file change fails and the full search
     * runs. Rebound below when the walk moves the name. */
    if (!foreign) {
        SdNameFolders_Set(&gSDCardData.nameFolders, gpSDCardSettings->directory,
                          base, &folders);
    }
    if (granted) {
        return foreign ? SD_REFUSE_FOREIGN_PART : SD_REFUSE_NONE;
    }
    if (!onDefaultName) {
        if ((masks.part & 1u) == 0u) {
            return SD_REFUSE_NONE;          /* no part name: today's behaviour */
        }
        if ((masks.base & 1u) != 0u) {
            return SD_REFUSE_NONE;          /* the gate refuses it, as before */
        }
        const SdDefName_Cand c0 = SdDefName_Fold(
                SDDEFNAME_CAND_FREE, sd_DefNameChecks.rotationPart(base, sd_DefNameChecks.ctx));
        if (c0 == SDDEFNAME_CAND_TAKEN) {
            return SD_REFUSE_NONE;          /* the gate refuses it, as before */
        }
        if (c0 != SDDEFNAME_CAND_FREE) {
            LOG_E("[SD] #1367 '%.40s' unverifiable - refusing", base);
            return SD_REFUSE_TARGET_UNREADABLE;
        }
    }
    /* The candidate is built in baseFilename, which extractBaseFilename
     * overwrites right after this returns (#1366 RAM). */
    char *chosen = gSDCardData.baseFilename;
    _Static_assert(sizeof(gSDCardData.baseFilename) == sizeof(gpSDCardSettings->file),
                   "#1366: the walk's candidate buffer must match the name it "
                   "is committed to");
    SdPartScan_ProbeCtx probe = { &sd_DefNameChecks, masks.part | masks.base, 0u };
    unsigned tried = 0u;
    const SdDefName_Walk walk = SdDefName_WalkSequence(
            base, SD_CARD_MANAGER_DEFAULT_NAME_MAX, SdPartScan_Probe, &probe,
            chosen, sizeof(gSDCardData.baseFilename), &tried);
    if (walk == SDDEFNAME_WALK_FREE) {
        /* Commit under the SD:FILE name lock, and only if no SD:FILE
         * committed a name meanwhile: a name the user chose wins. */
        bool committed = false;
        taskENTER_CRITICAL();
        if (onDefaultName ? gpSDCardSettings->fileIsDefault
                          : (!gpSDCardSettings->fileIsDefault
                             && strncmp(gpSDCardSettings->file, base,
                                        sizeof(base)) == 0)) {
            /* #1426 r2: a grant is bound to the NAME it was staged with
             * (#1124). This session opened ungranted, so a grant staged now
             * came from an SD:FILE committed after the session consumed the
             * old one ("<same name>",1 in a #1367 user-name walk, or a
             * "<name>",1,1 restore in the default walk), naming the file left
             * behind. Carried over, the next START would overwrite a file nobody authorised.
             * Withdraw it with the rename, in the same section. */
            if (strncmp(gpSDCardSettings->file, chosen,
                        sizeof(gpSDCardSettings->file)) != 0) {
                gpSDCardSettings->overwriteExisting = false;
            }
            memcpy(gpSDCardSettings->file, chosen, sizeof(gpSDCardSettings->file));
            committed = true;
        }
        taskEXIT_CRITICAL();
        if (committed) {
            /* Same scan: it covers every candidate of the walk. */
            SdNameFolders_Set(&gSDCardData.nameFolders,
                              gpSDCardSettings->directory, chosen, &folders);
        }
        if (committed && tried > 1u) {
            LOG_I("[SD] #1367 '%.40s' taken - logging as '%.40s'", base, chosen);
        }
        return SD_REFUSE_NONE;
    }
    if (walk == SDDEFNAME_WALK_EXHAUSTED) {
        LOG_E("[SD] #1367 '%.40s' and its %u successors taken",
              base, (unsigned)(SD_CARD_MANAGER_DEFAULT_NAME_MAX - 1u));
        return onDefaultName ? SD_REFUSE_DEFAULT_NAMES_EXHAUSTED
                             : SD_REFUSE_TARGET_EXISTS;
    }
    LOG_E("[SD] #1367 '%.40s' unverifiable - refusing", chosen);
    return SD_REFUSE_TARGET_UNREADABLE;
}

/* ⛔ #1124 / OPERATOR RULING L=C: AN EXISTING TARGET IS REFUSED, NOT
 * TRUNCATED, unless the client explicitly asked to overwrite THIS target.
 * Returns false when the open must not proceed.
 *
 * WHY THE SHAPE CHANGED. Rounds 16, 17 and 18 each closed one case of "which
 * manifest describes the file I am about to destroy?" and each time the next
 * round found another: a subdirectory target whose manifest name drops the
 * directory, a split part belonging to a previous session's manifest, a
 * stat fault read as an absence, an 8.3 alias resolving to a different file.
 * They are not four bugs. They are one: THE CODE INFERS FILE IDENTITY FROM A
 * NAME, AND THE FILESYSTEM DOES NOT. The map from data path to manifest name
 * is not injective -- `DAQiFi/exp.csv`, `DAQiFi/sub/exp.csv` and
 * `DAQiFi/0/exp.csv` all name `DAQiFi/exp.csv.mfst` -- so no naming rule can
 * decide it, and three rounds of better naming rules is the evidence.
 *
 * So the destructive default goes away. Nothing here deletes anything it
 * cannot prove is its own:
 *   - the target data file exists  -> REFUSE (it is never truncated);
 *   - a manifest exists at the target's manifest name and is not this
 *     session's live one -> REFUSE (it is never removed);
 *   - either cannot be INSPECTED -> REFUSE, fail closed. A stat fault is not
 *     an absence; r18 finding 3 was exactly that conflation.
 * With no truncation and no deletion, there is no "which manifest describes
 * the overwritten bytes" question left to get wrong, which is what closes the
 * class rather than its fourth instance.
 *
 * The overwrite opt-in is the single place destruction is still possible, and
 * it is reached only by a client naming the target AND asking, in the same
 * command. See `overwriteExisting` in sd_card_manager.h.
 *
 * ⭐ ONE RESOLVED PATH FOR BOTH. The data path and the manifest name are
 * derived here from the SAME `dataPath` the caller is about to open, so the
 * two cannot disagree about which file is in question -- which is how r18
 * findings 1 and 4 arose (the creation path and the invalidation path each
 * re-derived the name, differently).
 */
static bool sd_TargetSafeToOpenForWrite(const char *dataPath) {
    char target[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX
                + SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX
                + sizeof(SD_MANIFEST_EXT) + 2u];
    bool overwriteAsked;

    /* ⛔ #1124 / RULING V=A: the SESSION'S authorisation, not the staged one.
     * The staged flag was cleared when this session armed (see the consume in
     * sd_UpdateSettingsImpl), so reading it here would refuse the session that
     * legitimately asked -- and would also let an SD:FILE from the other
     * transport grant or revoke permission mid-rotation. */
    taskENTER_CRITICAL();
    overwriteAsked = gSDCardData.overwriteAuthorizedForSession;
    taskEXIT_CRITICAL();

    /* ⛔ #1124 r21 / ITEM 1: THE GRANT MUST BE FOR THIS PATH, checked before
     * anything below acts on `overwriteAsked`. Reached only WITH the grant, so
     * a default session pays nothing for it. */
    if (overwriteAsked) {
        char authNow[SD_SESSION_MANIFEST_PATH_MAX];
        if (!sd_SessionManifestPath(authNow, sizeof(authNow))
                || gSDCardData.overwriteAuthorizedManifest[0] == '\0'
                || !SdManifest_PathsEqualCaseInsensitive(
                        authNow, gSDCardData.overwriteAuthorizedManifest)) {
            /* The configured directory or name moved between the grant and
             * this open, or the grant never recorded a subject. Either way the
             * client authorised a different file.
             *
             * ⚠ DEFENCE IN DEPTH, and deliberately so. #829's claim protocol
             * already makes a concurrent SD:FILE/SD:DIR fail while a session
             * holds `mode != MODE_NONE` (sd_card_manager_TryClaim consults
             * sd_card_manager_IsBusyLocked inside its own critical section),
             * so no CURRENT writer can move these fields mid-session. That is
             * a property of every writer that exists today, which is precisely
             * the kind of assumption this module has had to re-learn in four
             * consecutive rounds. This compare does not depend on it. */
            gSDCardData.writeRefuseReason = SD_REFUSE_AUTH_PATH_CHANGED;
            /* log_budget: max=87 */
            LOG_E("[SD1124] authpath '%s'", authNow);
            return false;
        }
    }

    /* #1367: NO SCAN OF OTHER CAPTURES' MANIFEST CONTENTS. #1124 read every
     * manifest the session's directory layout could reach and refused a target
     * any of them recorded; #1367 removed that scan (its cost and its accepted
     * residuals outweighed what it covered). Other captures are now found BY
     * NAME: under ",1", SdPartGuard_Check below asks each existing target's
     * four derivable owner paths. Two cases are therefore no longer refused.
     * In both, the other capture's record FAILS VERIFICATION (wrong length or
     * CRC), never a false clean result:
     *  - creating a file at a name another manifest records, after that data
     *    file was deleted and its manifest kept. Nothing is lost; the record
     *    is a false corruption report against bytes it never described.
     *  - truncating, under a ",1" grant, a file recorded by a manifest whose
     *    name is NOT derived from that file -- renamed or moved on a PC (audit
     *    r4). That capture's data IS lost, and its record's failure is true.
     *    (A manifest at a derived name -- "<file>.mfst", or its owner's -- is
     *    refused by the guard.)
     * Everything below still refuses as before. */

    /* ---- 1. the DATA file ------------------------------------------------
     * Checked FIRST and for the actual target, so a rotation part gets the
     * same treatment as a session's first file: both reach this one function
     * through the module's single truncating open. */
    SYS_FS_FSTAT dst;
    memset(&dst, 0, sizeof(dst));
    if (SYS_FS_FileStat(dataPath, &dst) == SYS_FS_RES_SUCCESS) {
        if (!overwriteAsked) {
            gSDCardData.writeRefuseReason = SD_REFUSE_TARGET_EXISTS;
            /* The #1124 tag leads, so it survives the logger's 125-byte clamp
             * truncating the tail, and a client can discriminate this refusal
             * from every other -200 by SYSTem:LOG?. */
            /* log_budget: max=90 */
            LOG_E("[SD1124] exists '%s'", dataPath);
            return false;
        }
        /* #1367: THE ",1" FOREIGN-PART TEST, AT THE TRUNCATING OPEN ITSELF.
         * The grant covers the named file and the session's own parts; it
         * cannot cover another capture's file that happens to sit at a name
         * this session writes. SdPartGuard_Check asks the three questions that
         * decide that (Util/SdPartScan.h, cases (i), (iii) and (ii)). Asked for every
         * existing target EXCEPT "<configured dir>/<file>", whose "<T>.mfst"
         * is this session's own manifest: that covers rotation parts in the
         * configured directory and in buckets, AND a first file that #689
         * placed in a bucket. The START-time scan (sd_ChooseSessionName) is
         * the early form of the same refusal; this one is what holds when the
         * scan could not have seen it. */
        {
            SD_TASK_SCRATCH char guardPath[SD_PARTGUARD_PATH_MAX];
            const char *gDir = gpSDCardSettings->directory;
            const size_t gDirLen = SdManifest_CanonicalDirLen(gDir);
            /* The named target's path, built by the writer that built
             * dataPath (counter 0 is "<dir>/<file>"); empty if it cannot be
             * formed, which then compares unequal and the test runs. */
            generateFilename(guardPath, sizeof(guardPath), 0u, gDir,
                             gpSDCardSettings->file, gpSDCardSettings->file);
            const bool isNamedTarget = (guardPath[0] != '\0')
                    && SdManifest_PathsEqualCaseInsensitive(dataPath, guardPath);
            if (!isNamedTarget) {
                const SdPartGuard g = SdPartGuard_Check(
                        dataPath, gDir, gDirLen, gpSDCardSettings->file,
                        sd_PartGuardEntry, NULL, guardPath, sizeof(guardPath));
                if (g != SDPARTGUARD_ALLOW) {
                    gSDCardData.writeRefuseReason = (g == SDPARTGUARD_FOREIGN)
                            ? SD_REFUSE_FOREIGN_PART
                            : SD_REFUSE_TARGET_UNREADABLE;
                    /* log_budget: max=90 -- a data path, as for "exists" above */
                    LOG_E("[SD1367] foreign? %d '%s'", (int)g, dataPath);
                    return false;
                }
            }
        }
    } else {
        SYS_FS_ERROR e = SYS_FS_Error();
        if (e != SYS_FS_ERROR_NO_PATH && e != SYS_FS_ERROR_NO_FILE) {
            /* FAIL CLOSED (r18 finding 3): an unreadable target is not an
             * absent one, and proceeding would truncate a file we could not
             * even look at, beside a manifest that still describes it. */
            gSDCardData.writeRefuseReason = SD_REFUSE_TARGET_UNREADABLE;
            /* log_budget: max=81 -- a DATA path: dir 40 + '/' + file 40, with
             * no ".mfst". The old bound said 90. */
            LOG_E("[SD1124] unreadable stat %s e=%d", dataPath, (int)e);
            return false;
        }
        /* Genuinely absent: creating it destroys nothing. Fall through -- a
         * stale manifest may still be sitting at its manifest name, which is
         * the remaining case below. */
    }

    /* ---- 2. a rotation part of SOMEONE ELSE'S manifest (r19 finding 2) ---
     * Checked even WITH the opt-in: the client authorised overwriting this
     * target, not invalidating a manifest belonging to a base they may never
     * have named. */
    const sd_InspectResult partOfOther =
            sd_NameIsRotationPartOfExistingManifest(gpSDCardSettings->file);
    if (partOfOther != SD_INSPECT_CLEAR) {
        /* FAULT and HAZARD both refuse; they differ only in the reason a
         * client is told, which is the whole point of keeping them apart. */
        gSDCardData.writeRefuseReason = (partOfOther == SD_INSPECT_FAULT)
                ? SD_REFUSE_TARGET_UNREADABLE
                : SD_REFUSE_MANIFEST_NOT_OURS;
        /* log_budget: max=90 */
        LOG_E("[SD1124] ourpart '%s'", dataPath);
        return false;
    }

    /* ---- 3. the MANIFEST name THIS SESSION writes ------------------------
     * Derived by the SAME function sd_OpenSessionManifest uses, so the gate
     * and the creation path cannot disagree about which sidecar is in
     * question. That disagreement was r18 finding 1 and r19 finding 1. */
    if (!sd_SessionManifestPath(target, sizeof(target))) {
        /* Cannot name it, so no session could have created it either: there is
         * nothing at that name to go stale. */
        return true;
    }

    /* THIS SESSION'S LIVE MANIFEST IS OFF LIMITS, and is not a collision:
     * removing it mid-session would destroy the records of every file already
     * logged. Compared the way the filesystem does, because FatFs's
     * duplicate-open lock is case-insensitive. */
    if (gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID) {
        char live[sizeof(target)];
        if (sd_SessionManifestPath(live, sizeof(live))
            && SdManifest_PathsEqualCaseInsensitive(target, live)) {
            return true;                /* ours, and open: leave it alone */
        }
    }

    SYS_FS_FSTAT mst;
    memset(&mst, 0, sizeof(mst));
    if (SYS_FS_FileStat(target, &mst) != SYS_FS_RES_SUCCESS) {
        SYS_FS_ERROR e = SYS_FS_Error();
        if (e != SYS_FS_ERROR_NO_PATH && e != SYS_FS_ERROR_NO_FILE) {
            gSDCardData.writeRefuseReason = SD_REFUSE_TARGET_UNREADABLE;
            /* ⛔⛔ #1124 r33: THESE THREE FAULT DIAGNOSTICS BUSTED THE 125-BYTE
             * LOG CEILING, and CI said so the moment it could run again --
             * worst cases 130/132/133. Two separate blind spots had hidden it:
             * `tools/lint/log_budget.py` is a firmware-wide lint that
             * tests/host's `make run` never invokes, so my local "suite green"
             * could not see it; and the branch had been CONFLICTING with main,
             * which stops pull_request workflows firing at all, so CI could
             * not say so either.
             *
             * ⭐ THE PATH IS NOW FIRST, AND THE ERROR CODE LAST. Logger.c
             * truncates at the ceiling with no marker, and the gate's own
             * argument is that whatever is written last is what gets lost. The
             * path is the actionable half -- an operator can act on
             * "D/P001/exp-7.csv" without the errno, not the reverse -- so if a
             * future edit ever pushes these over again, the cost is the code
             * rather than the name. (Nothing truncates today: all three fit.)
             *
             * ⚠ `unreadable` stays the SECOND token: PIN 17 requires it from
             * the closed FAULT class (SD1124_TOK_FAULT).
             *
             * log_budget: max=86 -- SD_SESSION_MANIFEST_PATH_MAX's content
             * length: dir 40 + '/' + file 40 + ".mfst". The old bound said 88,
             * which OVERSTATED the buffer as well as busting the ceiling. */
            LOG_E("[SD1124] unreadable mfst %s e=%d", target, (int)e);
            return false;
        }
        return true;                    /* no manifest at that name */
    }

    /* ⛔⛔ #1124 r40 finding 1: OURS BUT CLOSED -- recognised by OWNERSHIP, not
     * by the handle. After #1031's error recovery the manifest is closed and
     * the handle invalid, yet the session continues; without this the
     * continuation refused its own manifest, or with the grant DELETED it.
     *
     * ⛔ #1422 (operator ruling 2026-12-11): a manifest SHORTER than what we
     * wrote is ours too. That is what a card drop leaves -- the records still
     * in FatFs's cache never reached the card -- and refusing it ended the
     * session the recovery had just saved (E: 5 of 31 bench drops). The
     * resume rewrites the missing records. "We'd rather resume recording than
     * worry about someone putting in a different card", so no check here
     * tries to tell our short file from another card's.
     *
     * Any size is ours while NOTHING of ours is durable yet: the file there is
     * then whatever the create replaced, still on the card because nothing
     * has made the create durable (a drop before the first rotation's sync),
     * and the resume creates it again -- every record is held or counted, so
     * none is lost by that (audit r1 census).
     *
     * Still refused, WITH the grant too, once something IS durable: a file
     * LONGER than our own writes can have left it (manifestBytesClaim). That
     * refusal exists only against a swapped card or a foreign writer; per the
     * same ruling it is kept and listed for the operator's follow-up rather
     * than removed here. */
    if (gSDCardData.manifestOwnedBySession) {
        if (((mst.fattrib & SYS_FS_ATTR_DIR) == 0u)
                && ((gSDCardData.manifestBytesSynced == 0u)
                    || (mst.fsize <= gSDCardData.manifestBytesClaim))) {
            return true;                /* ours, closed by recovery */
        }
        gSDCardData.writeRefuseReason = SD_REFUSE_MANIFEST_NOT_OURS;
        /* log_budget: max=86 -- a manifest path, as for `mfst` above. */
        LOG_E("[SD1124] notours resumed '%s'", target);
        return false;
    }

    /* A manifest exists at this target's manifest name and it is not ours.
     * It may describe a DIFFERENT capture entirely -- that is the
     * non-injective map -- so it is not ours to remove on a guess. */
    if (!overwriteAsked) {
        gSDCardData.writeRefuseReason = SD_REFUSE_MANIFEST_NOT_OURS;
        /* log_budget: max=88 */
        LOG_E("[SD1124] notours '%s'", target);
        return false;
    }
    /* Explicitly authorised: now the existing predicate applies, and its verb
     * matches -- sd_RemoveStaleManifestAt unlinks, and it checks the content
     * and refuses a non-manifest file. */
    /* #1124 r20: a FAULT inside the removal is attributed to the unreadable
     * reason rather than left as whatever the reason happened to be. A refusal
     * reporting the wrong cause is the same silent-wrong-answer class as a
     * reason with no case in the text function. */
    const sd_InspectResult removal = sd_RemoveStaleManifestAt(target);
    if (removal != SD_INSPECT_CLEAR) {
        gSDCardData.writeRefuseReason = (removal == SD_INSPECT_FAULT)
                ? SD_REFUSE_TARGET_UNREADABLE
                : SD_REFUSE_MANIFEST_NOT_OURS;
        return false;
    }
    return true;
}

/* #1422: the record writer and its durability helpers are defined beside
 * sd_AppendManifestLine; the resume below rewrites through them. */
static bool sd_WriteManifestRecord(const char* line, int lineLen,
                                   bool countLine);
static void sd_HoldManifestRecord(const char* line, int lineLen);
static void sd_ManifestDurableAt(uint32_t bytes);
static void sd_ManifestLanded(void);
static void sd_SyncManifest(void);

static void sd_OpenSessionManifest(void) {
    /* ⛔ #1124 r13 / OPERATOR ITEM 8 = B: NO BUCKET-NAME REFUSAL HERE EITHER.
     *
     * r11 finding 4 withheld the manifest for a session whose configured
     * directory carried a rotation bucket's own name, because recorded names
     * were RELATIVE to that directory and so became ambiguous. This was that
     * guard's second half: the path the SD:DIR setter never saw, a value
     * already in NVM from before the check existed.
     *
     * Ruled B on 2026-10-27 (issuecomment-6450419546): full paths are
     * recorded, so the ambiguity is gone at its source and neither half has
     * anything left to guard. A stale NVM directory of any name now gets a
     * manifest like every other session -- which is the point: the old
     * behaviour silently cost those devices their sidecar.
     */
    /* ⛔ #1124 r12 finding 1: BOUND THE MANIFEST BY THE SAME CAPACITY RULE THE
     * DATA FILES OBEY, or it re-opens the #689 create wedge this module was
     * bucketed to escape.
     *
     * The manifest is built from gpSDCardSettings->directory, i.e. it always
     * lands in the PARENT -- never in the session's bucket. While bucket 0 is
     * active the parent IS the bucket, so #689's own roll-at-MAX_DIR_FILES
     * counts manifests and the budget holds. Once a session rolls into P001
     * the active bucket is a subdirectory and nothing consults the parent's
     * file count again, so one manifest per session accumulates there with no
     * ceiling at all. Hundreds of short sessions then take the parent past the
     * MAX_DIR_FILES files the budget above allows it -- each a 3-entry LFN --
     * and FatFs's O(directory size) create walks back toward the ~1,536-entry
     * wedge #689 was filed for.
     *
     * filesOnly, because the parent's budget has two independent terms and
     * bucket 0 being the parent means the combined count is ~MAX_DIR_FILES
     * before the first bucket exists -- keying on it would refuse every
     * manifest from the moment bucketing began. Files are the term a manifest
     * adds to.
     *
     * The SIDECAR is skipped, loudly; the logging is untouched. The data path
     * has its own refusal for a genuinely exhausted layout (startupDirFull),
     * and withholding an integrity record must never be what stops a capture.
     * An FS error takes this same path: CountDirEntries returns `cap` and sets
     * the flag, so unreadable reads as full, which is the safe direction for a
     * guard whose failure mode is re-entering a wedge.
     *
     * Costs one bounded directory scan per session, on the session's first
     * open only -- the same price #689 already accepts for advancing a bucket.
     *
     * ⚠ THIS BOUNDS THE DAMAGE; IT DOES NOT MAKE MANIFESTS ROTATE. Putting the
     * manifest in the session's own bucket would, and is the better end state,
     * but it MOVES the file host tooling globs for -- a layout change that
     * belongs with the r12 finding-2 ruling now with the operator, not smuggled
     * in beside it. */
    {
        bool parentFsError = false;
        const uint32_t parentFiles =
            CountDirEntries(gpSDCardSettings->directory,
                            SD_CARD_MANAGER_MAX_DIR_FILES, true,
                            &parentFsError);
        if (parentFsError
            || parentFiles >= SD_CARD_MANAGER_MAX_DIR_FILES) {
            /* log_budget: max=40 -- SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX */
            LOG_E("[SD] #924 prune '%s' or set a new SD:DIR: %u files, no manifest",
                  gpSDCardSettings->directory, (unsigned)parentFiles);
            return;
        }
    }
    /* ⛔ #1124 r10 finding 2: NO TRAILING-SEPARATOR CHECK BELONGS HERE, and
     * r9's was actively harmful. The manifest name is always `<something>` +
     * SD_MANIFEST_EXT, so the COMPLETED name cannot end in a separator however
     * the base is spelled -- it ends in the extension's last character.
     *
     * r9 validated the stripped INTERMEDIATE instead of the completed name,
     * which got it wrong in both directions. Measured against the real
     * extractBaseFilename():
     *
     *   SD:FILE      base      r9's check   manifest name   actually valid
     *   ".csv"       ""        REFUSED      ".mfst"         yes
     *   "sub/.csv"   "sub/"    REFUSED      "sub/.mfst"     yes
     *   "noext/"     "noext/"  REFUSED      "noext/.mfst"   yes
     *   "log.csv/"   "log"     passed       "log.mfst"      yes
     *
     * Three valid names refused -- and the one case r9 was written FOR,
     * "log.csv/", sailed through, because strrchr('.') truncates at the dot
     * and takes the trailing slash away with the extension. A check that
     * rejects what is legal while missing what it targeted is worse than no
     * check: it is the appearance of one.
     *
     * The real protection is at the point where a user-supplied name becomes a
     * STREAM-FILE path -- the PROCESS_STATE_OPEN_FILE guard -- because
     * "<dir>/log.csv/" names no file. That is where "log.csv/" is refused, and
     * it is the only place the question arises. Appending an extension answers
     * it here by construction, so stating that is the honest guard. */
    /* directory (<= 40) + '/' + file (<= 40) + ".mfst" + NUL. Sized from the
     * settings struct's own caps rather than from
     * SD_CARD_MANAGER_FILE_PATH_LEN_MAX (511), which would be a needlessly
     * large frame on a task whose stack this file already watches. */
    char path[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX
              + SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX
              + sizeof(SD_MANIFEST_EXT) + 2u];
    /* #1124 r20: the SAME derivation the gate uses -- see
     * sd_SessionManifestPath. Two call sites computing this independently is
     * what produced r18/r19 finding 1. */
    if (!sd_SessionManifestPath(path, sizeof(path))) {
        LOG_E("[SD] #924 manifest path too long for dir+base - no sidecar");
        return;
    }

    /* #924 (Qodo round 1): REFUSE A NAME THE FORMAT CANNOT REPRESENT, once,
     * here -- rather than emitting a line that cannot be parsed back.
     *
     * A manifest line is `<name>,<bytes>,0xCRC`, and the name is echoed raw.
     * SD_ValidatePathParam (SCPIStorageSD.c) rejects control characters, '\\'
     * and ':' but ACCEPTS a comma, so `SYST:STOR:SD:FILE "trial,1.csv"` is a
     * legal configured name whose record would read as FOUR fields -- and the
     * name a reader extracted from it would not identify any file, so
     * SD:CRC? / SD:GET on it would fail. A quoting rule would be the other
     * answer; refusing is chosen because it keeps the invariant that a
     * manifest which EXISTS is well-formed, which is what lets the companion
     * test treat an unparsable line as a defect rather than a possibility.
     *
     * The whole configured name is checked, not just the base: the extension
     * is taken from it too, so a comma can arrive in either half. CR and LF
     * are checked with it -- SD_ValidatePathParam already rejects them, so
     * that half is belt-and-braces against a future relaxation of that
     * validator, which would otherwise silently break this format. */
    /* ⛔ #1124 r14: THE WHOLE RECORDED PATH, NOT JUST THE FILE.
     *
     * r13 (operator item 8 = B) put the configured DIRECTORY into every
     * recorded name, which moved this guard's scope without moving the guard.
     * SD_ValidatePathParam rejects control characters, backslash and colon --
     * but NOT a comma -- so SD:DIR "trial,1" is accepted, and the line became
     *
     *     trial,1/exp.csv,20480,0x1A2B3C4D
     *
     * FOUR fields where the format has three: a parser reads the name as
     * "trial", the byte count as "1/exp.csv" and the CRC as "20480". Not a
     * truncation but a well-formed-looking LIE, which is worse.
     *
     * Both fields are checked because the recorded path is
     * <directory>/[<bucket>/]<file> and the bucket segment is generated as
     * "P%03u" -- it cannot carry a delimiter -- so directory and file are
     * between them the whole user-controlled surface. CR and LF are kept in
     * the set as belt-and-braces: SD_ValidatePathParam rejects them today, and
     * a future relaxation of that validator would otherwise silently break
     * this format.
     *
     * Refusing the sidecar, not truncating and not refusing the session: the
     * invariant worth keeping is that a manifest which EXISTS is well-formed,
     * because that is what lets the companion test treat an unparsable line as
     * a defect rather than a possibility.
     *
     * The diagnostic names the FIELD rather than echoing the value: the remedy
     * is to rename that field, the operator knows what they set, and a 40-byte
     * value would push this message into the tail Logger truncates. */
    const char *badField = NULL;
    if (strpbrk(gpSDCardSettings->directory, ",\r\n") != NULL) {
        badField = "SD:DIRectory";
    } else if (strpbrk(gpSDCardSettings->file, ",\r\n") != NULL) {
        badField = "SD:FILE";
    }
    if (badField != NULL) {
        /* log_budget: max=12 -- the argument is one of the literals "SD:DIRectory" / "SD:FILE" */
        LOG_E("[SD] #924 rename %s - a ',' CR or LF cannot appear in a "
              "manifest name, so this session gets no sidecar", badField);
        return;
    }

    /* #924 (round-5 audit): REFUSE A MANIFEST NOBODY COULD FETCH.
     *
     * The manifest's own basename is `<file>.mfst` -- the FULL configured name
     * plus the extension (#1124 r17) -- and every command that
     * retrieves a file -- SD:GET, SD:CRC?, SD:DELete -- validated its operand
     * against SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX (the `fileValid` check in
     * sd_card_manager_ProcessState). #1386 since raised that limit for a
     * name to SD_OPERAND_MAX (53, Util/SdOperand.h), so a 41-45 character
     * manifest name is now fetchable; this gate still uses the
     * old 40 and refuses it. That is conservative, never unsafe, and is left
     * as it was on purpose: relaxing it changes which sessions get a manifest,
     * which is a decision for the manifest's own owners, not a side effect of
     * #1386. `base` is the configured FILE with its
     * extension stripped, itself capped at that same 40. So a 40-char FILE
     * ending in ".csv" gives a 36-char base and a 41-char manifest name: ONE
     * over the cap, and THE MANIFEST THIS FEATURE WRITES CANNOT BE FETCHED BY
     * THE COMMAND THAT EXISTS TO FETCH IT. The configured directory supplies no
     * headroom, because the operand is validated after the directory is
     * stripped off.
     *
     * Derived, not a literal: the budget is the operand cap minus the
     * extension, so changing either constant moves this gate with it.
     *
     * WHY THIS REFUSES THE MANIFEST AND NOT THE `FILE`, which was the real
     * decision here:
     *   - Rejecting the FILE at set time would be the stronger guarantee, and
     *     it would BREAK WORKING CONFIGURATIONS: a 40-char FILE is legal today
     *     and has nothing to do with this feature. Narrowing a pre-existing
     *     accepted input to serve a new sidecar is a regression for every user
     *     who does not want the sidecar.
     *   - TRUNCATING the manifest name to fit would make two FILEs sharing a
     *     35-char prefix collide on one manifest, and the record would no
     *     longer be named after the file it describes -- trading an unfetchable
     *     record for a wrong one.
     *   - Refusing just the manifest is what this function ALREADY does for
     *     every other unusable name, and it is this file's stated contract:
     *     "integrity bookkeeping must never be able to stop a logging
     *     session." The session proceeds; the data file is untouched; the loss
     *     is confined to the new feature and it is logged.
     */
    {
        const size_t baseLen = strlen(gpSDCardSettings->file);
        if (!SdManifest_NameFitsOperand(
                baseLen, sizeof(SD_MANIFEST_EXT) - 1u,
                SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX)) {
            LOG_E("[SD] #924 no manifest: name needs %u chars, SD:GET takes "
                  "%u - shorten FILE",
                  (unsigned)(baseLen + sizeof(SD_MANIFEST_EXT) - 1u),
                  (unsigned)SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX);
            return;
        }
    }

    /* #924 (Qodo round 1): a stream file could resolve to the SAME
     * path as its own manifest. FatFs would refuse the duplicate write-open
     * (FF_FS_LOCK is 10), so the session would silently run with no integrity
     * records at all -- the failure mode this feature exists to remove,
     * reachable by choosing an unlucky filename. Compared as PATHS rather
     * than by testing the extension: filePath is the stream file that was
     * just opened, so this is exact for bucket 0 and for a rolled bucket
     * alike, with no reasoning about how the two names are built.
     *
     * #924 (post-merge audit, defect 2): compared CASE-INSENSITIVELY, because
     * FatFs's own duplicate-open detection is (FF_FS_LOCK, ffconf.h) -- `foo.
     * MFST` and `foo.mfst` name the same file to the filesystem even though a
     * byte-exact strcmp sees them as different. A configured stream name that
     * differed from the manifest path only in case used to pass this guard,
     * FatFs then refused the manifest's own open as the duplicate it is, and
     * manifestOpenAttempted latches on the first try -- so the whole session
     * ran with zero integrity records and no diagnostic. Comparing the way
     * the filesystem does is what makes this guard actually guard FatFs's
     * lock instead of a narrower byte-exact case of it. */
    /* ⚠ STRUCTURALLY IMPOSSIBLE NOW, and kept as a fail-closed assertion rather
     * than deleted. The manifest name is the data filename plus ".mfst", so it
     * is strictly longer than the data file's own name and cannot equal it --
     * and against a rotated part `<base>-N<ext>` equality would need
     * `<ext>.mfst` to equal `-N<ext>`, which differ at the first character.
     * Those are properties of the construction, not of today's inputs, which is
     * why this can be an assertion. If it ever fires, the naming scheme changed
     * and FatFs's case-insensitive duplicate-open lock would otherwise cost the
     * session its records with no diagnostic. */
    if (SdManifest_PathsEqualCaseInsensitive(path, gSDCardData.filePath)) {
        LOG_E("[SD] #924 manifest name equals the stream file - naming scheme "
              "broken, no sidecar");
        return;
    }

    /* #924 (post-merge audit, defect 1): SYS_FS_FILE_OPEN_WRITE truncates on
     * open (FatFs FA_CREATE_ALWAYS, ff.c) -- and up to here, nothing has
     * asked whether some file ALREADY sits at the primary `path` other than
     * the self-collision case just handled above. The module's own accepted
     * model (see the file-level comment above) is that reusing a base
     * filename across sessions overwrites the EARLIER SESSION'S OWN MANIFEST
     * at this exact path -- that is deliberate and stays untouched. What is
     * NOT accepted is destroying something else that happens to occupy this
     * name for any other reason: for instance, an earlier session whose
     * CONFIGURED stream name collided with ITS OWN manifest took the fallback
     * branch below and renamed its manifest out of the way, which means ITS
     * DATA FILE -- not a manifest at all -- is what still sits at the plain
     * `<file>.mfst` path this session just computed. Silently opening that
     * for WRITE would truncate real logged data with no warning, reachable
     * by configured filenames alone, no race required.
     *
     * ⛔ #1124 r17: the FALLBACK this paragraph used to name is GONE. There
     * is one manifest name now, so the remedy is to REFUSE rather than to
     * rename the manifest out of the way.
     *
     * Skipped when a self-collision already forces the fallback: the primary
     * path is not going to be used regardless of what sits in it, so
     * inspecting it would only cost an extra stat/open/read for nothing. */
    /* Something is already at this name and it does not look like a manifest.
     * With one name there is nowhere to fall back to, so REFUSE: opening it
     * SYS_FS_FILE_OPEN_WRITE would truncate whatever it is, and this path is
     * reachable from configured filenames alone. */
    const sd_InspectResult openInspect = sd_InspectManifestPathOverwritable(path);
    if (openInspect != SD_INSPECT_CLEAR) {
        /* Refuses on EITHER non-CLEAR value, which is right here: with one
         * name there is nowhere to fall back to, so "not a manifest" and
         * "could not tell" both mean no sidecar. The value is read so the log
         * says which. */
        /* log_budget: max=28 -- the longer of the two literals below. */
        LOG_E("[SD] #924 manifest name unusable (%s) - no sidecar",
              (openInspect == SD_INSPECT_FAULT) ? "could not inspect"
                                                : "holds a non-manifest file");
        return;
    }

    /* ⛔ #1124 r11 finding 2: RETRY ON A COLLISION THE COMPARATOR CANNOT SEE.
     *
     * The guard above compares the two REQUESTED long names. FatFs matches on
     * more than that: dir_find()'s SFN arm is
     *     if (!(dp->fn[NSFLAG] & NS_LOSS) && !memcmp(dp->dir, dp->fn, 11)) break;
     * so a requested name whose generated 8.3 form equals a STORED ALIAS
     * matches that entry. The manifest path can therefore resolve to the open
     * stream file while the two long strings differ, and FF_FS_LOCK (10,
     * ffconf.h) then refuses the open with FR_LOCKED.
     *
     * sd_ManifestPathSafeToOverwrite() ALMOST covers this -- f_stat uses the
     * same follow_path/dir_find, so it resolves the alias identically and
     * finds the stream file, whose first line is not a manifest. But it
     * returns TRUE early when st.fsize == 0, and this function runs right
     * after the stream file's FIRST open, when zero length is the LIKELY
     * state rather than the edge case. So the stat-based guard misses exactly
     * the common instance.
     *
     * Reacting to the OPEN's error closes the class instead of modelling 8.3
     * aliasing: whatever made the name resolve onto another open file,
     * FR_LOCKED/FR_EXIST is the filesystem telling us the name is unusable.
     *
     * ⛔ #1124 r17: that reaction is now a REFUSAL, not a retry. There is no
     * second name to retry with, so the two-attempt bound this paragraph used
     * to describe is gone along with the loop. */
    /* ⛔ #1124 r17: ONE NAME, SO NO RETRY. The two-candidate scheme is gone and
     * with it the `for (nameAttempt < 2)` loop that existed to try the second.
     *
     * WHY THE SCHEME HAD TO GO, not merely be patched (r16 audit, both legs):
     *   - `<base>.mfst` is ambiguous across data files. extractBaseFilename
     *     strips the LAST extension, so `alpha.csv` wanted `alpha.mfst` with
     *     fallback `alpha.csv.mfst` -- while `alpha.csv.json` wanted PRIMARY
     *     `alpha.csv.mfst`. One name, two different captures: cleaning up after
     *     one deleted the other's live record.
     *   - a session that SUCCEEDED on the primary left a previous session's
     *     FALLBACK standing, naming a data file this session had just
     *     truncated.
     * Both are properties of having two candidates, so neither survives having
     * one. `<datafile>.mfst` is derived from the COMPLETE data filename, so it
     * is unique exactly as far as the data filename is, and "is this the
     * manifest for that file?" is decidable from the name alone -- which is
     * also what lets the companion test key on it.
     *
     * A collision now REFUSES rather than retrying: there is no second name to
     * retry with, and looping on the same one would just fail twice.
     */
    if (gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID) {
        /* A prior handle that will not close keeps its FF_FS_LOCK slot. Refuse
         * rather than dropping the reference: that bounds leakage at ONE slot
         * for the life of the boot instead of one per failed close. */
        if (SYS_FS_FileClose(gSDCardData.manifestHandle) == SYS_FS_RES_FAILURE) {
            LOG_E("[SD] #924 no manifest: prior handle still will not close "
                  "(err=%d)", (int)SYS_FS_Error());
            return;
        }
        gSDCardData.manifestHandle = SYS_FS_HANDLE_INVALID;
        LOG_I("[SD] #924 recovered a manifest handle from a failed close");
    }

    gSDCardData.manifestHandle = SYS_FS_FileOpen(path, SYS_FS_FILE_OPEN_WRITE);
    if (gSDCardData.manifestHandle == SYS_FS_HANDLE_INVALID) {
        LOG_E("[SD] #924 could not open the manifest (err=%d) - session "
              "continues without one", (int)SYS_FS_Error());
        return;
    }
    /* ⛔ #1124 r17: the duplicate INVALID-handle guard that used to sit here is
     * DELETED, not relaxed. It existed because the retry loop had two exits and
     * a future third could have fallen through to the success bookkeeping with
     * no handle. There is no loop now -- the open above either returns or
     * leaves a valid handle -- so a second identical check is dead text, and
     * dead text is what the next reader reasons from. */
    gSDCardData.manifestLines = 0;
    /* #1124 r40: created, so ours -- and empty, so zero bytes are ours. */
    gSDCardData.manifestOwnedBySession = true;
    gSDCardData.manifestBytes = 0;
    sd_ManifestDurableAt(0u);     /* #1422: nothing written, nothing held */
    /* #1124 r11 finding 1: the fragment latch is a property of the OPEN FILE,
     * not of the session, so a successful open clears it. A later open cannot
     * inherit a fragment from an earlier file it never wrote to. The two
     * session-start resets are not sufficient on their own, because an open can
     * happen later than a session start. */
    gSDCardData.manifestFragmentPending = false;
    LOG_D("[SD] #924 manifest '%s' open\r\n", path);
}

/* ⛔⛔ #1124 r40 finding 1: REOPEN THIS SESSION'S MANIFEST AFTER #1031's
 * ERROR RECOVERY, for append.
 *
 * NOT through sd_OpenSessionManifest: that opens SYS_FS_FILE_OPEN_WRITE,
 * which truncates (FA_CREATE_ALWAYS), and would erase every record the
 * session made before the error. READ_PLUS opens an EXISTING file only.
 *
 * ⛔ #1422 (operator ruling 2026-12-11): RESUME, AND REWRITE WHAT THE DROP
 * LOST, so the index is complete. The file used to have to be exactly the size
 * we wrote, and a drop never leaves that: the records written since the last
 * sync were still in FatFs's cache. Now:
 *
 *   - its size is checked against the DURABLE boundary, manifestBytesSynced,
 *     a line end confirmed by a sync or close. Exactly there: append. Past it
 *     (a sync that reported failure but landed, or a fragment a successful
 *     close persisted): seek back to it and truncate, so nothing is written
 *     onto a partial line (#1124 r11) and nothing is recorded twice;
 *   - the held records (manifestPending) are written again from there, and
 *     any past the queue's capacity are reported by count;
 *   - nothing durable yet: created again, whatever is there. Every record
 *     written is held or counted, so none is lost by that; and what is there
 *     may be the file the create replaced, which a drop before the create
 *     became durable leaves on the card (audit r1 census);
 *   - the upper bound is manifestBytesClaim, not manifestBytes: a trim below
 *     is in FatFs's cache only, and a second drop before it is durable leaves
 *     the longer file, which is still ours (audit r1).
 *
 * Kept and listed for the operator's follow-up, not removed, once something
 * is durable: refusing a file shorter than the durable boundary or longer
 * than our own writes can have left it, and refusing to recreate one that is
 * missing. Our own writes and a card drop cannot produce any of these, so
 * they exist only against a swapped card. Each still lets the session
 * continue; only its later records go unrecorded, and that is logged.
 *
 * manifestFragmentPending is cleared because writing resumes AT the boundary:
 * below it there is no fragment, by the boundary's definition.
 *
 * noinline: called from ProcessState, and inlined there its path buffer would
 * join ProcessState's own frame and so the deepest chain of the SD task. */
static void __attribute__((noinline)) sd_ResumeSessionManifest(void) {
    char path[SD_SESSION_MANIFEST_PATH_MAX];
    if (gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID
            || !sd_SessionManifestPath(path, sizeof(path))) {
        return;
    }
    const uint32_t durable = gSDCardData.manifestBytesSynced;
    SYS_FS_HANDLE h = SYS_FS_FileOpen(path, (durable == 0u)
                                            ? SYS_FS_FILE_OPEN_WRITE
                                            : SYS_FS_FILE_OPEN_READ_PLUS);
    if (h == SYS_FS_HANDLE_INVALID) {
        LOG_E("[SD] #924 manifest not reopened after recovery (err=%d) - "
              "later parts unrecorded", (int)SYS_FS_Error());
        return;
    }
    const int32_t size = SYS_FS_FileSize(h);
    bool placed = (size >= 0)
            && ((uint32_t)size >= durable)
            && ((uint32_t)size <= gSDCardData.manifestBytesClaim);
    if (placed && ((uint32_t)size > durable)) {
        placed = (SYS_FS_FileSeek(h, (int32_t)durable, SYS_FS_SEEK_SET) >= 0)
                && (SYS_FS_FileTruncate(h) == SYS_FS_RES_SUCCESS);
    } else if (placed) {
        placed = (SYS_FS_FileSeek(h, 0, SYS_FS_SEEK_END) >= 0);
    }
    if (!placed) {
        (void)SYS_FS_FileClose(h);
        LOG_E("[SD] #924 manifest changed during recovery (%ld B, %lu durable, "
              "%lu written) - later parts unrecorded", (long)size,
              (unsigned long)durable,
              (unsigned long)gSDCardData.manifestBytesClaim);
        return;
    }
    gSDCardData.manifestHandle = h;
    gSDCardData.manifestBytes = durable;
    gSDCardData.manifestFragmentPending = false;
    gSDCardData.manifestSyncUnconfirmed = false;   /* a new handle */
    /* Only a fragment stops the rewrite: it leaves the sync below skipped, so
     * every record stays held for a later resume. A short line that WAS
     * terminated is contained to itself, as on the append path, so the
     * records after it are still written -- stopping there would let the sync
     * release them unwritten. */
    uint8_t rewritten = 0u;
    for (uint8_t i = 0u; (i < gSDCardData.manifestPendingCount)
                         && !gSDCardData.manifestFragmentPending; i++) {
        if (sd_WriteManifestRecord(gSDCardData.manifestPending[i],
                                   (int)gSDCardData.manifestPendingLen[i],
                                   false)) {
            rewritten++;
        }
    }
    if (gSDCardData.manifestUnheld != 0u) {
        LOG_E("[SD] #1422 manifest lacks %u record(s) lost with the card",
              (unsigned)gSDCardData.manifestUnheld);
    }
    LOG_I("[SD] #1422 manifest reopened at %lu B, %u record(s) rewritten",
          (unsigned long)durable, (unsigned)rewritten);
    sd_SyncManifest();
}


/* Append the line describing the file that has JUST been closed.
 *
 * Call it while filePath, currentFileBytes and fileCrcRunning still describe
 * that file -- i.e. after its SYS_FS_FileClose and before OPEN_FILE resets
 * them for the next one. A no-op when there is no manifest (open failed, or
 * this is not a streaming log), which is what keeps every caller a single
 * unconditional line. */
static void sd_AppendManifestLine(void) {
    if (gSDCardData.manifestHandle == SYS_FS_HANDLE_INVALID) {
        return;
    }
    /* ⛔ #1124 r13 / OPERATOR ITEM 8 = B: EVERY FILE BY ITS FULL PATH.
     *
     * Ruled on this PR 2026-10-27 (issuecomment-6450419546): the session file
     * list records every file by its full path, and the P###-folder-name
     * refusal is dropped. So the configured directory is NO LONGER stripped --
     * what goes in the manifest is exactly what SD:GET and SD:CRC take back.
     *
     * r11 recorded the name RELATIVE to SD:DIR, which is what created the
     * ambiguity the dropped refusal guarded: retrieval ALSO strips SD:DIR, so
     * with SD:DIR "P001" a rotated file at "P001/P001/exp-64.csv" was recorded
     * as "P001/exp-64.csv" and the second strip opened a different file, or
     * none. A full path is stripped exactly ONCE, so record-then-retrieve is
     * the identity for every directory name. Dropping the refusal is safe only
     * TOGETHER with this line -- the two are one ruling, and one pin.
     *
     * SdManifest_RelativeName() had no other caller and is gone. */
    uint32_t crc = CRC32_Finalize(gSDCardData.fileCrcRunning);
    SD_TASK_SCRATCH char line[SD_MANIFEST_LINE_MAX];
    int lineLen = SdManifest_FormatLine(line, sizeof(line),
                                        gSDCardData.filePath,
                                        gSDCardData.currentFileBytes, crc,
                                        gSDCardData.fileRecordIsPrefix);
    if (lineLen <= 0) {
        LOG_E("[SD] #924 manifest line did not fit - line omitted");
        return;
    }

    /* #1422: held BEFORE it is written, so a card drop that eats the write
     * (FatFs reports it written while it is only in its sector cache) still
     * leaves the text for the resume to rewrite. Released by the next sync
     * that succeeds -- the periodic flush's, normally, which runs outside
     * the rotation window (see sd_SyncManifest). Only a FULL queue syncs
     * here, inside the window: rotations are then outpacing the periodic
     * flush, and the next record could otherwise not be held. */
    sd_HoldManifestRecord(line, lineLen);
    /* #1124 r11 finding 1: an unterminated fragment is already in the file and
     * could not be closed, so writing here would FUSE this record onto it.
     * Nothing more is WRITTEN this session -- but the record is still held
     * above (#1422), so a resume after a card drop, which trims the fragment
     * away, rewrites it too, or counts it if the queue is full. Skipping the
     * hold as well would let that resume present an index with these records
     * silently missing. The handle is deliberately left open -- UNMOUNT_DISK
     * closes it, which is what flushes the directory entry for what DID land. */
    if (gSDCardData.manifestFragmentPending) {
        return;
    }
    (void)sd_WriteManifestRecord(line, lineLen, true);
    if (gSDCardData.manifestPendingCount >= SD_MANIFEST_PENDING_MAX) {
        sd_SyncManifest();
    }
}

/* #1422: write one formatted record at the manifest handle's position.
 * Shared by the append above and by the resume's rewrite, so both get the
 * same bounded completion and the same fragment rule (#1124 r11). Returns
 * true only when the whole line landed; countLine is false for a rewrite,
 * whose record was already counted when it was first written. */
static bool sd_WriteManifestRecord(const char* line, int lineLen,
                                   bool countLine) {
    /* #924 (Qodo round 1): A SHORT WRITE HAS ALREADY PUT BYTES ON THE CARD, so
     * "log it and give up" is not a no-op -- it leaves a headless FRAGMENT that
     * the NEXT append concatenates onto, turning one lost record into two
     * malformed ones and desynchronising every line after it. The earlier
     * revision did exactly that, and its comment ("not retried ... a retry
     * loop here would block the SD task inside the rotation window") justified
     * the wrong half: the hazard is not the retry, it is the fragment.
     *
     * So: finish the line with a BOUNDED completion loop, which keeps the
     * rotation-window argument intact -- at most SD_MANIFEST_WRITE_TRIES
     * writes, no waiting, no yielding.
     *
     * If it still cannot be completed, terminate the fragment with a newline
     * so the damage is CONTAINED to the one line rather than propagating.
     * That leaves a malformed line the companion test's "every line parses"
     * check reports, which is the honest outcome: the manifest says something
     * went wrong here, instead of silently misnaming every later file. */
    size_t off = 0u;
    unsigned tries = 0u;
    while (off < (size_t)lineLen && tries < SD_MANIFEST_WRITE_TRIES) {
        int wrote = (int)SYS_FS_FileWrite(gSDCardData.manifestHandle,
                                          (const void*)(line + off),
                                          (size_t)lineLen - off);
        if (wrote <= 0) {
            /* #1422 audit r3: Harmony returns -1 for a write that failed PART
             * WAY (sys_fs.c replaces the count whenever FatFs reports an
             * error), yet f_write has already advanced the file by the chunks
             * it copied (ff.c f_write: objsize grows per chunk; ABORT keeps
             * them). Ask FatFs how long the file now is, so those bytes are
             * counted: the claim must cover them, or a later reopen refuses
             * our own longer file, and the fragment test below must see them,
             * or it would think nothing landed. The manifest is only ever
             * appended at its end, so growth here is this line's. */
            const int32_t now = SYS_FS_FileSize(gSDCardData.manifestHandle);
            if ((now > 0) && ((uint32_t)now > gSDCardData.manifestBytes)) {
                const uint32_t landed = (uint32_t)now - gSDCardData.manifestBytes;
                const size_t left = (size_t)lineLen - off;
                off += (landed < left) ? (size_t)landed : left;
                gSDCardData.manifestBytes = (uint32_t)now;
                sd_ManifestLanded();
            }
            break;      /* error or no progress: retrying cannot help */
        }
        off += (size_t)wrote;
        gSDCardData.manifestBytes += (uint32_t)wrote;   /* #1124 r40 */
        sd_ManifestLanded();
        tries++;
    }

    if (off != (size_t)lineLen) {
        /* #1422 audit r2: a write that failed before any byte landed leaves
         * FatFs's "modified" flag clear (f_write returns before setting it),
         * so the close that follows is a no-op success -- and would release
         * this record, never written, from the held queue. Treat it as a
         * failed sync: nothing is confirmed until a write lands. A terminator
         * that lands below clears this again, as for any landed write. */
        gSDCardData.manifestSyncUnconfirmed = true;
        LOG_E("[SD] #924 manifest write short: %u of %d byte(s)",
              (unsigned)off, lineLen);
        /* ONLY when bytes actually landed. off == 0 means the very first write
         * failed outright, so there is no fragment to terminate and adding a
         * newline would invent a blank line the format does not have -- a
         * second defect introduced by the recovery for the first.
         *
         * ⛔ #1124 r11 finding 1 CORRECTS THE REST OF THIS COMMENT. It said the
         * newline was "best effort and deliberately unchecked ... a failure
         * HERE has no further remedy, and the loss is already logged above."
         * There IS a further remedy, and the missing one is the whole defect:
         *
         *   - the reason this arm runs is almost always a FULL CARD, and on a
         *     full card this newline fails too;
         *   - FatFs does not latch a write error, so manifestHandle stays
         *     usable afterwards;
         *   - so once anything frees clusters -- a truncation, a delete -- the
         *     NEXT record is written straight onto the unterminated fragment
         *     and the two FUSE into one line that looks well-formed and is
         *     wrong.
         *
         * "The loss is already logged" was true of the SHORT WRITE and said
         * nothing about the fragment it leaves behind. A reader can notice a
         * missing trailing newline; nothing lets a reader notice two records
         * fused into one, which is why that outcome is worse than a manifest
         * that simply stops early.
         *
         * So: check the terminator, and if it did not land, stop appending for
         * the rest of the session. */
        bool terminated = true;
        if (off > 0u) {
            static const char nl = '\n';
            terminated = ((int)SYS_FS_FileWrite(gSDCardData.manifestHandle,
                                                (const void*)&nl,
                                                sizeof(nl)) == (int)sizeof(nl));
            if (terminated) {
                gSDCardData.manifestBytes += (uint32_t)sizeof(nl); /* r40 */
                sd_ManifestLanded();
            }
        }
        if (!terminated) {
            gSDCardData.manifestFragmentPending = true;
            /* Remedy first -- Logger truncates the TAIL at 125 B. */
            LOG_E("[SD] #924 manifest stopped: fragment of %u byte(s) could not "
                  "be terminated", (unsigned)off);
        }
        return false;
    }
    if (countLine) {
        gSDCardData.manifestLines++;
    }
    return true;
}

/* #1422: keep a record's text until a sync confirms it. Past the queue's
 * capacity the record is counted instead, so a resume can say how many it
 * could not rewrite rather than present the gap as a complete index. */
static void sd_HoldManifestRecord(const char* line, int lineLen) {
    if (gSDCardData.manifestPendingCount < SD_MANIFEST_PENDING_MAX) {
        const uint8_t i = gSDCardData.manifestPendingCount;
        memcpy(gSDCardData.manifestPending[i], line, (size_t)lineLen);
        gSDCardData.manifestPendingLen[i] = (uint8_t)lineLen;
        gSDCardData.manifestPendingCount++;
    } else if (gSDCardData.manifestUnheld < UINT8_MAX) {
        gSDCardData.manifestUnheld++;
    }
}

/* #1422: everything written is now durable, so nothing needs rewriting, and
 * the card's size is `bytes` -- so that is also the most a reopen can find. */
static void sd_ManifestDurableAt(uint32_t bytes) {
    gSDCardData.manifestBytesSynced = bytes;
    gSDCardData.manifestBytesClaim = bytes;
    gSDCardData.manifestSyncUnconfirmed = false;
    gSDCardData.manifestPendingCount = 0u;
    gSDCardData.manifestUnheld = 0u;
}

/* #1422 audit r1: bytes landed. The card may now hold up to manifestBytes of
 * our writes, and FatFs has marked the file modified again, so the next sync
 * really writes the directory entry. */
static void sd_ManifestLanded(void) {
    if (gSDCardData.manifestBytes > gSDCardData.manifestBytesClaim) {
        gSDCardData.manifestBytesClaim = gSDCardData.manifestBytes;
    }
    gSDCardData.manifestSyncUnconfirmed = false;
}

/* #1422: make the records written so far durable, so a card drop can lose
 * only what comes after. Without this the manifest reached the card only at
 * its close, and a drop lost every record of the session (E: the on-card
 * manifest was 0 B after every bench drop).
 *
 * Called from the periodic flush, after the data file's own sync succeeded,
 * so a rotation pays nothing extra inside its window: #924 deliberately kept
 * a metadata flush out of that window ("No per-line FileSync",
 * docs/SD_SUBSYSTEM.md). Nothing held means nothing to make durable, so the
 * periodic flush of a session that has not rotated costs nothing either.
 *
 * Not while a fragment is pending: manifestBytes then ends inside a line, and
 * the durable boundary must be a line end, or a resume would write from the
 * middle of the fragment (#1124 r11). A failed sync is not logged here; the
 * records stay held, and the close or the resume that follows reports.
 *
 * ⛔ audit r1/r2: a success right after a FAILED sync or a failed record
 * write confirms nothing -- FatFs's modified flag is clear, so this sync did
 * no I/O (and with the card gone, validate still passes: diskio.c's
 * disk_status returns 0) -- and the records stay held until a write has
 * landed since (see manifestSyncUnconfirmed). */
static void sd_SyncManifest(void) {
    if ((gSDCardData.manifestHandle == SYS_FS_HANDLE_INVALID)
            || gSDCardData.manifestFragmentPending
            || ((gSDCardData.manifestPendingCount == 0u)
                && (gSDCardData.manifestUnheld == 0u))) {
        return;
    }
    if (SYS_FS_FileSync(gSDCardData.manifestHandle) != SYS_FS_RES_SUCCESS) {
        gSDCardData.manifestSyncUnconfirmed = true;
    } else if (!gSDCardData.manifestSyncUnconfirmed) {
        sd_ManifestDurableAt(gSDCardData.manifestBytes);
    }
}

/* Close the manifest. Idempotent, because UNMOUNT_DISK can be re-entered by
 * its own retry loop. */
static void sd_CloseSessionManifest(void) {
    if (gSDCardData.manifestHandle == SYS_FS_HANDLE_INVALID) {
        return;
    }
    if (SYS_FS_FileClose(gSDCardData.manifestHandle) == SYS_FS_RES_FAILURE) {
        /* #924 (Qodo round 2, finding 4): KEEP THE HANDLE. A FAILED CLOSE
         * LEAVES THE FILE OPEN IN BOTH LAYERS, so clearing the handle here
         * discarded the only reference to a live filesystem object and
         * consumed one of SYS_FS_MAX_FILES (10) slots with no way to retry.
         *
         * Why both layers still hold it, read from the vendor source rather
         * than assumed:
         *   - SYS_FS_FileClose sets `fileObj->inUse = false` ONLY on success
         *     (sys_fs.c:951-960); on failure the Harmony file object stays in
         *     use, so this handle is still VALID and a retry is well-defined.
         *   - it delegates to FatFs f_close, whose first act is f_sync
         *     ("Flush cached data", ff.c:4226); when that sync FAILS,
         *     `res != FR_OK` and the block doing `fp->obj.fs = 0` is SKIPPED
         *     (ff.c:4227-4242), so the FIL is not invalidated either.
         *
         * ⚠ THE SAME VENDOR FACT REFUTES THE ADJACENT FINDING AND CONFIRMS
         * THIS ONE. Round 2's finding 5 said a FileSync was needed before
         * this FileClose; it is not, because f_close syncs first -- and that
         * sync's FAILURE path is precisely what leaves the handle live here.
         * A reader who finds only that refutation will conclude this area is
         * clean. It is the same two lines and the opposite conclusion.
         *
         * Returning with the handle held is safe because this function's ONE
         * call site is in UNMOUNT_DISK, which the #603 branch below re-enters
         * on a failed unmount -- so the close is retried, and bounded by
         * SD_UNMOUNT_MAX_RETRIES rather than retried forever. The function
         * stays idempotent, which that call site's comment already relies on.
         */
        LOG_E("[SD] #924 manifest close failed (err=%d) - handle kept for "
              "retry", (int)SYS_FS_Error());
        return;
    }
    LOG_I("[SD] #924 manifest closed: %u file(s) recorded",
          (unsigned)gSDCardData.manifestLines);
    gSDCardData.manifestHandle = SYS_FS_HANDLE_INVALID;
    /* #1422: f_close synced it, so it is durable -- unless it ends in a
     * fragment, when the boundary stays at the last confirmed line end and a
     * resume trims back to it (see sd_SyncManifest); or unless a sync failed
     * with nothing written since, when this close was a no-op that confirms
     * nothing (audit r1, manifestSyncUnconfirmed). */
    if (!gSDCardData.manifestFragmentPending
            && !gSDCardData.manifestSyncUnconfirmed) {
        sd_ManifestDurableAt(gSDCardData.manifestBytes);
    }
}

/* #1797: is the volume SYS_FS_Mount just mounted FAT16 or FAT32? The type is
 * the one FatFs stored at that mount (FATFS_mount mounts at once), so this
 * reads no sector. It used to come from FATFS_getfree(), which reads the whole
 * FAT first when the card's FSInfo holds no valid free count -- 5.6 s on a
 * 32 GB card as sold, past STR:START's 5 s wait for the file, so such a card
 * never recorded. *type is what the unsupported-file-system line reports: 0
 * for no FAT file system (also exFAT), as before. Declared here, not in a
 * header, for the reason given at FATFS_getfree_cached() below. */
extern uint8_t FATFS_fs_type(uint8_t vol);
static bool sd_MountedFsIsFat(uint8_t *type) {
    *type = FATFS_fs_type(0U);
    return (*type == (uint8_t)FS_FAT16) || (*type == (uint8_t)FS_FAT32);
}

/* #1167: the card's free space, for SYST:STR:STATS? during an SD session.
 *
 * The reading comes ONLY from FatFs's in-RAM free-cluster count, through
 * FATFS_getfree_cached() -- never from SYS_FS_DriveSectorGet()/f_getfree(),
 * which scan the whole FAT when that count is not valid (seconds on a large
 * card, holding the SPI bus streaming uses). So no read here can start a scan
 * main did not already start. When the count is not valid nothing is
 * published: the last valid reading stays, and its age keeps growing.
 *
 * Written by the SD task only (sd_FreePublishCached) and by stream start
 * (sd_card_manager_ResetSessionFree); read by SCPI tasks. Every access to
 * gSdFree is one critical section, because the 64-bit value and the tick
 * must be read as a pair. */
typedef struct {
    uint64_t freeBytes;  /* the last valid reading */
    TickType_t tick;     /* xTaskGetTickCount() when it was taken */
    bool valid;          /* a reading exists since the last reset */
} sd_free_reading_t;

static sd_free_reading_t gSdFree;
static TickType_t gSdFreePollTick;   /* SD task only: last refresh attempt */
#define SD_FREE_REFRESH_MS 1000U

/* Declared here, not in a header: the definition is a patch to a vendored
 * MCC file (sys_fs_fat_interface.c, see docs/BUILD_AND_TOOLCHAIN.md). A
 * regeneration that drops it leaves this reference undefined, so the build
 * fails at LINK rather than losing the reading silently. Deliberately no
 * weak symbol and no fallback. */
extern bool FATFS_getfree_cached(uint8_t vol, uint32_t *tot_sec, uint32_t *free_sec);
/* #1801: same arrangement, a patch to the vendored ff.c. */
extern FRESULT f_syncvol(BYTE vol);
_Static_assert(SYS_FS_VOLUME_NUMBER == 1U,
               "#1167: the SD card is FatFs volume 0, the only volume");

static void sd_FreePublishCached(void) {
    uint32_t totalSectors = 0U;
    uint32_t freeSectors = 0U;
    if (!FATFS_getfree_cached(0U, &totalSectors, &freeSectors)) {
        return;   /* count not valid: keep the last reading, never scan */
    }
    uint64_t freeBytes = (uint64_t)freeSectors * SD_SECTOR_SIZE_BYTES;
    TickType_t now = xTaskGetTickCount();
    taskENTER_CRITICAL();
    gSdFree.freeBytes = freeBytes;
    gSdFree.tick = now;
    gSdFree.valid = true;
    taskEXIT_CRITICAL();
}

void sd_card_manager_ResetSessionFree(void) {
    taskENTER_CRITICAL();
    gSdFree.valid = false;
    gSdFree.freeBytes = 0U;
    gSdFree.tick = 0U;
    taskEXIT_CRITICAL();
}

void sd_card_manager_GetSessionFree(int64_t *freeBytes, int64_t *ageMs) {
    sd_free_reading_t r;
    taskENTER_CRITICAL();
    r = gSdFree;
    taskEXIT_CRITICAL();
    if (!r.valid) {
        *freeBytes = -1;
        *ageMs = -1;
        return;
    }
    /* Read after the copy, so the age is never negative; unsigned tick
     * subtraction is wrap-safe. */
    TickType_t now = xTaskGetTickCount();
    *freeBytes = (int64_t)r.freeBytes;
    *ageMs = (int64_t)((uint64_t)(TickType_t)(now - r.tick) * portTICK_PERIOD_MS);
}

void sd_card_manager_ProcessState() {
    /* #800: honour a teardown that raced a state store, before dispatching. */
    if (gSdTeardownRequested) {
        gSdTeardownRequested = false;
        /* #757: this override can land while a rotation window is open --
         * a STOP arriving between the rotation's close and OPEN_FILE. Forcing
         * DEINIT here means OPEN_FILE never runs, so the abort path that would
         * have closed the window and accounted for its bytes never runs
         * either: the flag stays set and the bytes vanish from SdDroppedBytes.
         * Route it through the same accounting every other abandon uses. */
        if (gSdRotating) {
            sd_AbandonRotationWindow("teardown during rotation");
        }
        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_DEINIT;
    }

    /* Check the application's current state. */

    switch (gSDCardData.currentProcessState) {
        case SD_CARD_MANAGER_PROCESS_STATE_INIT:
            /* #757: a rotation window never spans an INIT -- a rotation goes
             * WRITE_TO_FILE -> OPEN_FILE directly -- so reaching here with the
             * flag still set means the previous session was interrupted between
             * the rotation's close and the open that would have cleared it.
             * app_SDCardTask parking in SUSPENDED for a WiFi streaming session
             * (#589) is one way to get there, since it pumps neither this state
             * machine nor the driver.
             *
             * mode != WRITE already makes IsBufferAccepting() false in that
             * state, so nothing streams into a dead buffer -- but a STALE true
             * would survive into the next write session and make OPEN_FILE skip
             * the metadata and buffer reset on a FIRST open, which is exactly
             * the case the skip is not meant to cover. Clear it here so the
             * flag cannot outlive the session that set it. */
            gSdRotating = false;
            // Only initialize if SD is enabled AND has a valid operation mode
            // Just enabling SD without setting a mode (WRITE/READ/LIST) is valid - don't spam errors
            // GET_SPACE is allowed even when disabled (transient read-only query)
            if ((gpSDCardSettings->enable || gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_GET_SPACE)
                && gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_NONE) {
                sd_OpLatchRunning();   /* #1479: the operation starts here */
                // Validate directory and file settings.
                // #724: READ/CRC/DELETE operate on the transient `opFile`; WRITE
                // (logging) uses the persistent `file`. Validate the field the
                // active mode will actually open.
                bool isTransientOp =
                        (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_READ ||
                         gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_COMPUTE_CRC ||
                         gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_DELETE_FILE);
                const char* opName = isTransientOp ? gpSDCardSettings->opFile
                                                   : gpSDCardSettings->file;
                /* #799: validate the directory this op will actually use. For
                 * LIST that is the transient operand when present, so a listing
                 * of a valid directory is not refused because the persistent
                 * one happens to be empty (and vice versa). */
                const char* dirName = sd_ListDirTarget(gpSDCardSettings);
                bool dirValid = strlen(dirName) > 0 &&
                               strlen(dirName) <= SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX;
                /* #1386: an operand may be as long as the longest path the
                 * device writes; a logging name stays at the SD:FILE limit. */
                bool fileValid = strlen(opName) > 0 &&
                                strlen(opName) <= (isTransientOp
                                        ? SdOperand_Limit(gpSDCardSettings->opRooted)
                                        : (size_t)SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX);

                // LIST and FORMAT modes don't need a filename
                // DELETE, READ, WRITE, CRC need a filename. #724 (Qodo): include
                // COMPUTE_CRC so its opFile is validated upfront (consistent with
                // isTransientOp above) rather than only failing at file open.
                bool needsFile = (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_DELETE_FILE ||
                                 gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_READ ||
                                 gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_COMPUTE_CRC ||
                                 gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE);

                // GET_SPACE only needs to mount - no directory or file needed
                bool needsDir = (gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_GET_SPACE);

                // Reset error flag on valid configuration (allows new errors to be logged after fix)
                static bool errorLogged = false;

                if ((!needsDir || dirValid) && (!needsFile || fileValid)) {
                    errorLogged = false;  // Reset flag on successful validation
                    gSDCardData.mountRetryCount = 0;
                    gSDCardData.remountWaiting = false;   /* #1422 */
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_MOUNT_DISK;
                } else {
                    // Only log error once per enable, not continuously
                    if (!errorLogged) {
                        LOG_E("[%s:%d]Invalid SD Card Directory or file name (dir='%s', file='%s')",
                              __FILE__, __LINE__,
                              dirName,
                              opName);
                        errorLogged = true;
                    }
                }
            }
            break;
        case SD_CARD_MANAGER_PROCESS_STATE_MOUNT_DISK:
            /* #1422: between the attempts of a remount that is waiting for the
             * card, return to the SD task instead of sleeping in it. This task
             * also runs DRV_SDSPI_Tasks and SYS_FS_Tasks (app_SDCardTask), and
             * re-detecting a dropped card takes many of their passes; a
             * vTaskDelay here would allow one pass per attempt. */
            if (gSDCardData.remountWaiting
                    && (xTaskGetTickCount() - gSDCardData.remountLastTry)
                       < pdMS_TO_TICKS(SD_MOUNT_RETRY_DELAY_MS)) {
                break;
            }
            gSDCardData.sdCardWritePending = 0;
            gSDCardData.writeBufferLength = 0;
            gSDCardData.sdCardWriteBufferOffset = 0;
            {
                TickType_t mountStart = xTaskGetTickCount();
                int mountResult = SYS_FS_Mount(SD_CARD_MANAGER_DISK_DEV_NAME, SD_CARD_MANAGER_DISK_MOUNT_NAME, FAT, 0, NULL);
                SD_CheckFsOpDuration(mountStart, "SYS_FS_Mount", mountResult);
                if (mountResult != 0) {
                    const SYS_FS_ERROR mountErr = SYS_FS_Error();
                    const TickType_t now = xTaskGetTickCount();
                    gSDCardData.mountRetryCount++;
                    /* #1422: see sd_RemountStep. While it waits, samples that
                     * cannot be queued are counted as SD loss by the streaming
                     * task (Streaming_CountSdDrop), not dropped silently. */
                    const uint32_t waitedMs = gSDCardData.remountWaiting
                            ? (uint32_t)(now - gSDCardData.remountWaitStart) * portTICK_PERIOD_MS
                            : 0U;
                    const sd_remount_step_t step = sd_RemountStep(
                            gSDCardData.resumingAfterError, gpSDCardSettings->mode,
                            mountErr, gSDCardData.mountRetryCount, waitedMs);
                    if (step == SD_REMOUNT_WAIT) {
                        extern void DRV_SDSPI_DetectPollExpireNow(SYS_MODULE_OBJ object);
                        if (!gSDCardData.remountWaiting) {
                            gSDCardData.remountWaiting = true;
                            gSDCardData.remountWaitStart = now;
                            /* Re-detect now instead of on the next poll. */
                            DRV_SDSPI_DetectPollExpireNow(0);
                        }
                        gSDCardData.remountLastTry = now;
                        /* Next attempt after SD_MOUNT_RETRY_DELAY_MS, without
                         * blocking the task (see the top of this state). */
                        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_MOUNT_DISK;
                    } else if (step == SD_REMOUNT_GIVE_UP) {
                        if (gSDCardData.remountWaiting) {
                            LOG_E("[SD] card not back %u ms after a write error",
                                  (unsigned)waitedMs);
                        }
                        gSDCardData.remountWaiting = false;
                        LOG_E("[SD] Mount failed after %d attempts - check SD card is FAT32 formatted",
                              gSDCardData.mountRetryCount);
                        /* #613: roll the enable back so the armed-but-broken
                         * state can't persist - it blocked ALL streaming
                         * starts (SD logging rides alongside USB when
                         * enabled) with a bare -200, and left the detect
                         * path unable to recover a later hot-insert without
                         * a reboot. User re-runs ENAble 1 after fixing the
                         * card - which also restarts detection cleanly. */
                        /* #616: only the streaming/write arm path may clear
                         * enable here. A transient read-only query
                         * (GET_SPACE/READ/LIST/DELETE) also reaches
                         * MOUNT_DISK and must NOT disarm the user's SD. */
                        if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {
                            LOG_E("[SD] SD disabled - re-run SYST:STOR:SD:ENAble 1 after inserting/fixing the card");
                            gpSDCardSettings->enable = false;
                            /* #759: the card is gone; do not leave streaming
                             * aimed at it (see Streaming_SdInterfaceReleased). */
                            Streaming_SdInterfaceReleased();
                        }
                        gSDCardData.lastOperationSuccess = false;
                        sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);   /* #1474 */
                        gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                    } else {
                        // Retry mount after delay
                        vTaskDelay(pdMS_TO_TICKS(SD_MOUNT_RETRY_DELAY_MS));
                        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_MOUNT_DISK;
                    }
                } else {
                    gSDCardData.remountWaiting = false;   /* #1422 */
                    /* Mount was successful. Validate filesystem type,
                     * without a FAT scan (#1797, sd_MountedFsIsFat). */
                    uint8_t fsType = 0U;
                    if (sd_MountedFsIsFat(&fsType)) {
                        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_CURRENT_DRIVE;
                        gSDCardData.discMounted = true;
                    } else {
                        LOG_E("[SD] Unsupported filesystem (type=%d) - reformat as FAT32",
                              (int)fsType);
                        /* #613/#616: only the streaming/write arm path may clear
                         * enable; a read-only query must not disarm SD. */
                        if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {
                            gpSDCardSettings->enable = false;
                            /* #759: unusable filesystem is unusable card. */
                            Streaming_SdInterfaceReleased();
                        }
                        gSDCardData.lastOperationSuccess = false;
                        sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);   /* #1474 */
                        gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                        gSDCardData.discMounted = true;  // Mark mounted so ERROR→UNMOUNT can clean up
                        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                    }
                }
            }
            break;

        case SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK:
            /* #1532: every session end and every error recovery passes here,
             * and the card can be another one at the next mount. */
            SdNameFolders_Clear(&gSDCardData.nameFolders);
            if (gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID) {
                // --- Drain all in-flight data before closing file ---
                // 1. Flush pending writeBuffer (already extracted but not yet written)
                bool unmountDrainErrorLogged = false;
                /* #915: set whenever a loop exhausts its bounded retry count
                 * without reaching a terminal (success or error) outcome --
                 * the case neither the per-chunk error report below nor the
                 * loop's own bookkeeping otherwise catches. */
                bool unmountDrainCapped = false;
                {
                    int drainIter = 0;
                    while (gSDCardData.sdCardWritePending == 1 && drainIter < 100) {
                        int pendingLen = SDCardWrite();
                        if (pendingLen > 0 && (size_t)pendingLen >= gSDCardData.writeBufferLength) {
                            gSDCardData.currentFileBytes += gSDCardData.writeBufferLength;
                            SD_TakeMutexDebug(gSDCardData.wMutex, "unmount_pending_write");
                            gSDCardData.sdCardWritePending = 0;
                            gSDCardData.writeBufferLength = 0;
                            gSDCardData.sdCardWriteBufferOffset = 0;
                            xSemaphoreGive(gSDCardData.wMutex);
                        } else if (pendingLen > 0) {
                            gSDCardData.currentFileBytes += pendingLen;
                            SD_TakeMutexDebug(gSDCardData.wMutex, "unmount_partial_write");
                            gSDCardData.writeBufferLength -= pendingLen;
                            gSDCardData.sdCardWriteBufferOffset += pendingLen;
                            xSemaphoreGive(gSDCardData.wMutex);
                        } else {
                            if (!unmountDrainErrorLogged) {
                                unmountDrainErrorLogged = true;
                                LOG_E("[SD] Error flushing pending write before unmount");
                            }
                            /* #915: this chunk was already extracted from
                             * wCirbuf (WRITE_TO_FILE's own extract, still
                             * pending at STOP time), so it is gone from the
                             * ring whether or not the write below succeeded.
                             * Count it before clearing -- mirrors #825/#838's
                             * identical fix for the rotation-drain twin of
                             * this exact loop. */
                            Streaming_ReportSdDiscard(gSDCardData.writeBufferLength);
                            gSDCardData.sdCardWritePending = 0;
                            gSDCardData.writeBufferLength = 0;
                            gSDCardData.sdCardWriteBufferOffset = 0;
                            break;
                        }
                        drainIter++;
                    }
                    if (gSDCardData.sdCardWritePending == 1) {
                        /* #915: drainIter exhausted its bound without the
                         * flush reaching a terminal outcome. */
                        unmountDrainCapped = true;
                    }

                    // 2. Drain circular buffer — extract remaining data (NOT sector-aligned)
                    drainIter = 0;
                    while (CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf) > 0
                           && drainIter < 100) {
                        int writeLen = -2;
                        SD_TakeMutexDebug(gSDCardData.wMutex, "unmount_drain_loop");
                        if (gSDCardData.sdCardWritePending != 1) {
                            gSDCardData.sdCardWritePending = 1;
                            /* #738: runtime size, not the compile-time
                             * ceiling — see the WRITE_TO_FILE extract. This is
                             * the close-time drain, so an over-large extract
                             * loses the tail of the file outright. */
                            CircularBuf_ProcessBytes(&gSDCardData.wCirbuf, NULL,
                                gSDCardData.writeBufferSize, &writeLen);
                            sd_NoteRingDrained(true);   /* #1621 */
                            gSDCardData.totalBytesFlushPending += gSDCardData.writeBufferLength;
                            xSemaphoreGive(gSDCardData.wMutex);

                            // Write immediately, loop for partial writes
                            int innerIter = 0;
                            while (gSDCardData.sdCardWritePending == 1 && innerIter < 100) {
                                writeLen = SDCardWrite();
                                if (writeLen > 0 && (size_t)writeLen >= gSDCardData.writeBufferLength) {
                                    gSDCardData.currentFileBytes += gSDCardData.writeBufferLength;
                                    SD_TakeMutexDebug(gSDCardData.wMutex, "unmount_drain_complete");
                                    gSDCardData.sdCardWritePending = 0;
                                    gSDCardData.writeBufferLength = 0;
                                    gSDCardData.sdCardWriteBufferOffset = 0;
                                    xSemaphoreGive(gSDCardData.wMutex);
                                } else if (writeLen > 0) {
                                    gSDCardData.currentFileBytes += writeLen;
                                    SD_TakeMutexDebug(gSDCardData.wMutex, "unmount_drain_partial");
                                    gSDCardData.writeBufferLength -= writeLen;
                                    gSDCardData.sdCardWriteBufferOffset += writeLen;
                                    xSemaphoreGive(gSDCardData.wMutex);
                                } else {
                                    if (!unmountDrainErrorLogged) {
                                        unmountDrainErrorLogged = true;
                                        LOG_E("[SD] Error draining buffer before unmount");
                                    }
                                    /* #915: same obligation as the pending-flush
                                     * exit above -- this chunk already left
                                     * wCirbuf via CircularBuf_ProcessBytes, so
                                     * it is gone whether or not the write
                                     * reached the card. Mirrors #825/#838. */
                                    Streaming_ReportSdDiscard(gSDCardData.writeBufferLength);
                                    gSDCardData.sdCardWritePending = 0;
                                    gSDCardData.writeBufferLength = 0;
                                    gSDCardData.sdCardWriteBufferOffset = 0;
                                    break;
                                }
                                innerIter++;
                            }
                            if (gSDCardData.sdCardWritePending == 1) {
                                /* #915: innerIter exhausted its bound without
                                 * the write reaching a terminal outcome. */
                                unmountDrainCapped = true;
                            }
                        } else {
                            xSemaphoreGive(gSDCardData.wMutex);
                            break;
                        }
                        drainIter++;
                    }
                    if (CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf) > 0) {
                        /* #915: either drainIter exhausted its bound while the
                         * ring still had data, or the defensive
                         * "already pending" branch above broke out early --
                         * either way, what remains here was never extracted. */
                        unmountDrainCapped = true;
                    }
                }

                /* #915: account for anything the two drains above could not
                 * fully write out. A clean drain leaves both the pending
                 * chunk and the ring empty, so this is a no-op on every
                 * normal stop -- the report/log below are gated on
                 * `unmountStranded > 0u`, the same guard
                 * sd_AbandonRotationWindow uses for the identical rotation-
                 * time case. Only a loop that logged an error, or exhausted
                 * its bounded retry count without reaching a terminal
                 * outcome, can leave bytes behind here. This is the stop-
                 * time twin of #825/#838, which fixed only the rotation
                 * drain's version of this gap. */
                if (unmountDrainErrorLogged || unmountDrainCapped) {
                    SD_TakeMutexDebug(gSDCardData.wMutex, "unmount_strand");
                    size_t unmountStranded = CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf);
                    CircularBuf_Reset(&gSDCardData.wCirbuf);
                    sd_NoteRingDrained(false);   /* #1621 */
                    /* #915: THE PENDING CHUNK COUNTS TOO, and the count above
                     * cannot see it -- CircularBuf_ProcessBytes already handed
                     * that chunk out, so the ring no longer holds it. The two
                     * inner-loop exits are not symmetric: the ERROR exit
                     * reports it and clears the pending state, while the
                     * CAPPED exit (innerIter exhausted without a terminal
                     * outcome) only sets the flag. Without this, those bytes
                     * are lost silently -- the exact shape this whole change
                     * exists to close, surviving on one of its own new
                     * branches -- and sdCardWritePending is left SET with a
                     * stale length for whatever runs next.
                     *
                     * A no-op on the error path rather than a double count,
                     * because that path zeroes both fields before breaking.
                     * Inside the same critical section as the ring reset: the
                     * loop above mutates these two fields only under wMutex,
                     * and the strand total should describe one instant. */
                    if (gSDCardData.sdCardWritePending == 1) {
                        unmountStranded += gSDCardData.writeBufferLength;
                        gSDCardData.sdCardWritePending = 0;
                        gSDCardData.writeBufferLength = 0;
                        gSDCardData.sdCardWriteBufferOffset = 0;
                    }
                    xSemaphoreGive(gSDCardData.wMutex);
                    if (unmountStranded > 0u) {
                        Streaming_ReportSdDiscard(unmountStranded);
                        LOG_E("[SD] unmount drain incomplete: discarded %u buffered byte(s)",
                              (unsigned)unmountStranded);
                    }
                }

                // Flush filesystem buffers before closing
                SD_TakeMutexDebug(gSDCardData.wMutex, "unmount_pending_check");
                bool hasPendingData = gSDCardData.totalBytesFlushPending > 0;
                xSemaphoreGive(gSDCardData.wMutex);

                if (hasPendingData) {
                    LOG_D("[SD] Flushing %u bytes before unmount\r\n", (unsigned)gSDCardData.totalBytesFlushPending);
                    TickType_t syncStart = xTaskGetTickCount();
                    int syncResult = sd_SyncStreamFile();
                    SD_CheckFsOpDuration(syncStart, "FileSync(unmount)", syncResult);
                    if (syncResult != -1) {
                        SD_TakeMutexDebug(gSDCardData.wMutex, "unmount_flush");
                        gSDCardData.totalBytesFlushPending = 0;
                        xSemaphoreGive(gSDCardData.wMutex);
                        LOG_D("[SD] Flushed pending data before unmount\r\n");
                    } else {
                        LOG_E("[%s:%d]Error flushing before unmount", __FILE__, __LINE__);
                        /* ⛔ #1124 r10 finding 3: THE RECORD IS NOW SUSPECT.
                         * FF_FS_TINY is 0 (ffconf.h:226), so FatFs holds a
                         * per-file sector cache; a FileSync that failed leaves
                         * counted bytes possibly still in that cache, and the
                         * unmount below can discard them. */
                        gSDCardData.fileRecordIsPrefix = true;
                    }
                }

                LOG_D("[SD] Closing file '%s'\r\n", gSDCardData.filePath);
                if (sd_CloseStreamFile() == SYS_FS_RES_FAILURE) {
                    LOG_E("[SD] Failed to close file during unmount: '%s', error=%d", gSDCardData.filePath, SYS_FS_Error());
                    /* #1124 r10 finding 3: a close that FAILED did not flush
                     * the cache either, so the same doubt applies. */
                    gSDCardData.fileRecordIsPrefix = true;
                }
                gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
                sd_BookUnsyncedTail();   /* #1445 */
                /* #924: the SESSION'S LAST FILE gets its line here. The
                 * rotation path records every file it retires, but the final
                 * one is never rotated -- it is closed by this stop path -- so
                 * without this a session would always be one line short, and a
                 * session that never rotated would have an EMPTY manifest
                 * rather than the one-line one #924 requires.
                 *
                 * Deliberately AFTER the close and deliberately NOT gated on
                 * the close succeeding: withholding the record would make the
                 * manifest disagree with the file list in exactly the case a
                 * reader most needs it to agree. A close failure is reported on
                 * its own line AND now marks the record (see below).
                 *
                 * ⛔ #1124 r10 finding 3 CORRECTS THIS COMMENT. It used to say
                 * "the drains and the FileSync above have already run, so the
                 * bytes counted are the bytes sent to the card either way".
                 * That is false precisely when the FileSync FAILED. FF_FS_TINY
                 * is 0 (ffconf.h:226), so FatFs keeps a per-file sector cache;
                 * if the sync returned -1, or the close returned FAILURE,
                 * counted bytes may still be sitting in that cache when the
                 * unmount below discards them. The record would then OVERSTATE
                 * the bytes and carry a CRC over data the card never received
                 * -- the one failure mode a manifest exists to rule out.
                 * Both arms now set fileRecordIsPrefix, so the line is marked.
                 * (The rotation path's close-failure
                 * arm leaves fileHandle VALID and routes to ERROR ->
                 * UNMOUNT_DISK, so that file reaches this line instead of the
                 * rotation's -- it gets exactly one record either way, never
                 * two.) */
                sd_AppendManifestLine();
            }
            /* #924: and the manifest itself closes before the unmount, so its
             * directory entry and last cluster are flushed. Idempotent, which
             * matters because the retry branch below can re-enter this state. */
            sd_CloseSessionManifest();
            if (SYS_FS_Unmount(SD_CARD_MANAGER_DISK_MOUNT_NAME) == 0) {
                gSDCardData.discMounted = false;
                gLoggedUnmountFail = false;
                LOG_D("[SD] Unmounted successfully\r\n");
                /* #924 (round-2 audit HIGH): A SUCCESSFUL UNMOUNT IS A THIRD
                 * OWNER OF THIS HANDLE'S VALIDITY, and it invalidates it.
                 * SYS_FS_Unmount clears `inUse` for EVERY file object on the
                 * disk -- but only when the unmount itself SUCCEEDED
                 * (sys_fs.c:725-731). So here the retained handle is already
                 * stale AND its slot is already reclaimed: keeping it buys
                 * nothing and costs everything. sd_OpenSessionManifest would
                 * try to close it, SYS_FS_FileClose would refuse on its
                 * `inUse == false` guard (sys_fs.c:923-927), and the open would
                 * then decline a manifest for THIS session and every session
                 * after it -- turning a bounded one-slot leak into a PERMANENT
                 * loss of the feature, strictly worse than the defect the
                 * retention fixed.
                 *
                 * The retention is still right for the case it was written for:
                 * a close that fails while the volume is STILL MOUNTED, which
                 * the #603 branch below re-enters and retries. It is the
                 * SUCCESSFUL unmount that has to END the retention, because
                 * after it there is nothing left to retry against. */
                gSDCardData.manifestHandle = SYS_FS_HANDLE_INVALID;
            }
            if (gSDCardData.discMounted == true) {
                /* #603: retrying "untill success" wedged the manager forever
                 * when the card was physically removed while mounted - the
                 * unmount can never succeed, IsBusy() stays true, and every
                 * SD SCPI (including ENAble 0) rejects until reboot. Bound
                 * the retries, and skip them entirely when the card is
                 * confirmed absent; force-clear our mount state so the
                 * manager returns to idle (next insertion mounts fresh). */
                extern bool DRV_SDSPI_IsCardAttached(SYS_MODULE_OBJ object);
                gSDCardData.unmountRetryCount++;
                if (!DRV_SDSPI_IsCardAttached(0) ||
                    (gSDCardData.unmountRetryCount >= SD_UNMOUNT_MAX_RETRIES)) {
                    LOG_E("[SD] Unmount unrecoverable (card %s, %u attempts) - forcing state clear",
                          DRV_SDSPI_IsCardAttached(0) ? "present" : "absent",
                          (unsigned)gSDCardData.unmountRetryCount);
                    gSDCardData.discMounted = false;
                    gSDCardData.unmountRetryCount = 0;
                    gLoggedUnmountFail = false;
                    /* #924 (round-2 audit HIGH): and release it here too, for
                     * the OPPOSITE reason. This arm is reached with the unmount
                     * FAILED, so sys_fs.c:725 never ran and the file object is
                     * still in use -- the handle is a genuine reference to a
                     * still-open file. But we are giving up on the volume (card
                     * absent, or the retry bound spent), so the close can never
                     * succeed either, and holding the handle would block every
                     * future session's manifest.
                     *
                     * Clearing it here DOES leak one of SYS_FS_MAX_FILES (10)
                     * slots, and that is the deliberate trade: one slot in the
                     * genuinely unrecoverable case -- which is exactly the
                     * behaviour before the retention fix, and tolerable -- versus
                     * a permanent manifest outage. Logged so the leak is visible
                     * rather than inferred. */
                    if (gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID) {
                        LOG_E("[SD] #924 manifest handle released unclosed - one "
                              "file slot leaked until reboot");
                        gSDCardData.manifestHandle = SYS_FS_HANDLE_INVALID;
                    }
                    /* fall through to the cleanup branch below on next pass */
                    break;
                }
                if (!gLoggedUnmountFail) {
                    gLoggedUnmountFail = true;
                    LOG_E("[SD] Unmount failed, retrying");
                }
                vTaskDelay(pdMS_TO_TICKS(SD_UNMOUNT_RETRY_DELAY_MS));
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK;
            } else {
                gSDCardData.unmountRetryCount = 0;
                /* #1031: an ERROR-driven unmount of a write session that is
                 * still enabled is NOT the end of the session -- INIT below
                 * remounts and reopens straight away. Resetting the split state
                 * here sent that reopen back to the session's FIRST filename,
                 * opened WRITE_PLUS, which truncated everything recorded so far.
                 * Keep the session's base name and continue in the next part,
                 * so a write failure costs the bytes in flight, not the file.
                 *
                 * Only after this session has issued a write (sessionWriteIssued):
                 * a failure before that -- a failed first open, a mount that
                 * keeps failing -- is an ordinary restart of a session that
                 * recorded nothing. The counter advances when the current part
                 * holds something, or once past an empty part that a session
                 * start or rotation opened (#1124 r42, below), so repeated
                 * errors cannot run it up.
                 * Keyed on the session, NOT on baseFilename being non-empty: a
                 * name like ".csv" has an empty stem and still needs this
                 * (#1224 audit r3; it continues as "-1.csv"). A deliberate
                 * teardown always clears errorRemountPending in DEINIT first,
                 * so a new session still starts at its first file, and still
                 * overwrites it as before. */
                bool continueSession = gSDCardData.errorRemountPending &&
                        gSDCardData.sessionWriteIssued &&
                        gpSDCardSettings->enable &&
                        gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE;
                gSDCardData.errorRemountPending = false;
                /* #1365: RECOVERY HONOURS THE ROTATION CEILING.
                 *
                 * Rotation opens a next part only while
                 * fileCounter < SD_CARD_MANAGER_MAX_SPLIT_FILES (WRITE_TO_FILE's
                 * willRotate), so the last part a session can open is part
                 * MAX_SPLIT_FILES. Recovery used to advance with no such
                 * bound, so past part 10063 it reached indices above the
                 * part-suffix parser's ceiling (SDMANIFEST_PART_INDEX_MAX),
                 * the highest index a session is meant to write. (At the
                 * time that also put it outside #1124's foreign-record check,
                 * Residual 9; #1367 removed that check.)
                 *
                 * Same rule here: a failure at or past the ceiling ends the
                 * session instead of continuing. This tests the COUNTER, not
                 * r42's advance decision below: a part at the ceiling is the
                 * session's last, so there is no next part to continue in,
                 * and reopening it would only repeat r42's bounded same-name
                 * case. The unmount above already recorded the part.
                 *
                 * mode = NONE is what makes the stop terminal. Falling
                 * through to the reset with mode still WRITE would let INIT
                 * remount and start over at part 0 -- the session's own first
                 * part, which a ",1" grant lets it truncate. The gate's
                 * refusal at OPEN_FILE ends a session the same way. ERROR
                 * already set lastOperationSuccess = false and gave
                 * opCompleteSemaphore. The recovery flags left set here are
                 * cleared by the DEINIT that every later arm or teardown
                 * passes through (sd_card_manager_UpdateSettings), and with
                 * mode NONE an ERROR cannot set errorRemountPending again. */
                if (continueSession
                        && gSDCardData.fileCounter >= SD_CARD_MANAGER_MAX_SPLIT_FILES) {
                    LOG_E("[SD] write failed in part %u, at the part ceiling - session ends, earlier data kept",
                          (unsigned)gSDCardData.fileCounter);
                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                    continueSession = false;
                }
                if (continueSession) {
                    /* ⛔ #1124 r42 (r41 audit HIGH, blind leg): ADVANCE PAST AN
                     * EMPTY PART THAT A SESSION START OR ROTATION OPENED.
                     *
                     * This used to advance only when the part held bytes, and
                     * otherwise reopen the SAME name. Since #1124's gate, that
                     * reopen meets the session's own (empty) file as an
                     * existing target: without a ",1" it is refused, and the
                     * capture ENDS instead of continuing -- a first write that
                     * fails before any byte lands (and a drain with nothing to
                     * write) turned #1031's recovery into a stop.
                     *
                     * Advancing instead keeps the card and the manifest
                     * consistent: the empty part exists, the unmount above
                     * recorded it at 0 bytes (a true record), and the session
                     * continues under a NEW name. Reopening the same name
                     * would have produced a stale 0-byte record followed by a
                     * second one.
                     *
                     * BOUNDED, which is what the old byte test was for: an
                     * empty part that was ITSELF opened by a recovery means two
                     * failures with nothing landing between them. That one is
                     * not advanced past, so a card failing every write cannot
                     * run the counter up; it takes the old same-name path, as
                     * it did before r42. WITHOUT A ",1" GRANT the gate refuses
                     * that reopen and the session ends, so no name is recorded
                     * twice and a stretch of failures leaves at most one empty
                     * part. (#1124 r43) WITH a ",1" grant the session's
                     * overwrite authorization still holds, so the same empty
                     * name is reopened and recorded again on each such
                     * failure: the counter stays bounded, but the manifest can
                     * carry a stale 0-byte record for that name, which fails
                     * verification. This is the pre-r42 behaviour, narrowed
                     * by r42, not introduced by it. */
                    if ((gSDCardData.currentFileBytes > 0)
                            || !gSDCardData.partOpenedByRecovery) {
                        gSDCardData.fileCounter++;
                    }
                    gSDCardData.currentFileBytes = 0;
                    gSDCardData.resumingAfterError = true;
                    /* #1124 r40 finding 1: the manifest was closed above and
                     * the unmount invalidated its handle, but it is still this
                     * session's. Reopen it for append at the next stream-file
                     * open; manifestOpenAttempted stays set, so the create
                     * path -- which truncates -- is never taken twice. */
                    gSDCardData.manifestResumePending =
                            gSDCardData.manifestOwnedBySession;
                    LOG_E("[SD] write failed - session continues in part %u, earlier data kept",
                          (unsigned)gSDCardData.fileCounter);
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_INIT;
                    break;
                }
                // Reset file splitting state for next session
                /* #689: curBucket/bucketPath are left alone here, and that is
                 * harmless rather than deliberate -- resetting fileCounter is
                 * what matters, because the next session's first open takes the
                 * fileCounter==0 branch and re-enters bucket 0, re-establishing
                 * both.
                 *
                 * An earlier revision DID persist the cursor on purpose, to
                 * resume where the last session stopped instead of rescanning
                 * full buckets. That was removed: it survived a card swap or a
                 * PC-side reformat, it ignored space freed by deleting files,
                 * and it stopped the same base filename from overwriting. Do
                 * not reintroduce it without re-reading those three cases. */
                /* #1336: latch how this session ended before its split
                 * state is reset (see gSdSessionEndGen). */
                taskENTER_CRITICAL();
                gSdSessionEndCounter = gSDCardData.fileCounter;
                gSdSessionEndArmSeq = gSdWriteArmSeq;
                gSdSessionEndGen++;
                taskEXIT_CRITICAL();
                gSDCardData.fileCounter = 0;
                gSDCardData.currentFileBytes = 0;
                /* #924: the manifest's session state resets with the file
                 * splitting state it belongs to. manifestOpenAttempted is the
                 * one that matters -- it is what allows the NEXT session to
                 * open a manifest of its own, and what stopped THIS one from
                 * retrying a failed create at every rotation. */
                gSDCardData.manifestOpenAttempted = false;
                gSDCardData.manifestOwnedBySession = false;
                gSDCardData.manifestResumePending = false;
                gSDCardData.manifestBytes = 0;
                gSDCardData.manifestLines = 0;
                gSDCardData.manifestFragmentPending = false;
                sd_ManifestDurableAt(0u);   /* #1422 */
                memset(gSDCardData.baseFilename, 0, sizeof(gSDCardData.baseFilename));
                gSDCardData.fileSplittingEnabled = false;
                LOG_D("[SD] File splitting state reset for next session\r\n");

                sd_OpSignalTornDown();   /* #1474 */
                // Always go back to INIT after unmounting
                // INIT will decide whether to mount based on enable flag and mode
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_INIT;
            }
            break;

        case SD_CARD_MANAGER_PROCESS_STATE_CURRENT_DRIVE:
            if (!sd_SelectDrive()) {
                /* Error while setting current drive */
                LOG_E("[%s:%d]Error Setting SD Card drive", __FILE__, __LINE__);
                if (sd_DriveSelectStep(gSDCardData.driveSelectFailures)
                        == SD_DRIVE_SELECT_GIVE_UP) {
                    /* #1478: give up as a mount that ran out of retries does
                     * (MOUNT_DISK's SD_REMOUNT_GIVE_UP arm): only a logging
                     * write disables SD (#613/#616), every mode is disarmed,
                     * so INIT stops re-mounting. The count restarts, so the
                     * next armed command -- or ENAble 1 after a WRITE gave up
                     * -- gets a whole budget again. */
                    LOG_E("[SD] Drive select failed %u times - giving up",
                          (unsigned)gSDCardData.driveSelectFailures);
                    if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {
                        gpSDCardSettings->enable = false;
                        Streaming_SdInterfaceReleased();   /* #759 */
                    }
                    gSDCardData.lastOperationSuccess = false;
                    sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);   /* #1474 */
                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                    gSDCardData.driveSelectFailures = 0U;
                }
                /* #1474: a GET is terminated here and disarmed. Other modes
                 * keep the retry this path has always had, until the #1478
                 * bound above: ERROR -> UNMOUNT -> INIT re-mounts for a mode
                 * still set, which for a terminated GET would send the file
                 * after its own terminator. */
                if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_READ) {
                    sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);
                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                }
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
            } else if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_GET_SPACE) {
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_GET_SPACE;
            } else if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {
                /* #503: always clear startupDiskFull at the start of any
                 * WRITE attempt — both the check-skipped (floor == 0) and
                 * check-runs (floor > 0) paths must enter with a clean
                 * flag, otherwise a stale `true` from a previous
                 * rejection would mislabel a subsequent generic open
                 * failure as "disk full" in the SCPI log.  Also invalidate
                 * any cached space-query result from a prior op so
                 * SYST:STOR:SD:SPACe? doesn't surface a stale free-space
                 * value when the floor-check is bypassed (floor==0).
                 * Snapshot minFreeBytes under a critical section per
                 * docs/MCU_REFERENCE.md atomicity rules (64-bit read shared with the
                 * SCPI setter that writes under taskENTER_CRITICAL). */
                /* Reset 64-bit cached space fields under a single critical
                 * section so concurrent SCPI readers (e.g. SYST:STOR:SD:
                 * SPACe? from USB pri 7) can't observe a torn intermediate
                 * value while the bool + two uint64 stores happen on a
                 * 32-bit bus.  Same critical section captures the
                 * minFreeBytes snapshot — pairs with the SCPI setter's
                 * critical-section write. */
                uint64_t floor;
                taskENTER_CRITICAL();
                gSDCardData.startupDiskFull = false;
                gSDCardData.spaceResultValid = false;
                gSDCardData.spaceResultFreeBytes = 0;
                gSDCardData.spaceResultTotalBytes = 0;
                floor = gpSDCardSettings->minFreeBytes;
                taskEXIT_CRITICAL();
                /* #1167: a fresh session's free-space reading. O(1) RAM read
                 * of FatFs's count when it is valid, nothing otherwise -- so
                 * the floor == 0 start gains no scan and no latency. */
                sd_card_manager_ResetSessionFree();
                gSdFreePollTick = xTaskGetTickCount();
                sd_FreePublishCached();
                if (floor > 0) {
                    /* Consolidate disk-full check into WRITE init so a
                     * single UpdateSettings(WRITE) does one
                     * mount+check+open cycle instead of two. */
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_CHECK_DISK_FULL;
                } else {
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_CREATE_DIRECTORY;
                }
            } else {
                /* READ/LIST/DELETE path: skip the floor check and
                 * proceed to file open. */
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_CREATE_DIRECTORY;
            }
            break;

        case SD_CARD_MANAGER_PROCESS_STATE_CHECK_DISK_FULL:
        {
            /* #503: in-line disk-full check that replaces the prior
             * SCPI-side GET_SPACE preflight.  Same SYS_FS API as the
             * GET_SPACE state — only invoked when minFreeBytes > 0.
             * startupDiskFull was already cleared in CURRENT_DRIVE on
             * the WRITE branch (above). */
            uint32_t totalSectors = 0;
            uint32_t freeSectors = 0;
            if (SYS_FS_DriveSectorGet(SD_CARD_MANAGER_DISK_MOUNT_NAME, &totalSectors, &freeSectors) != SYS_FS_RES_SUCCESS) {
                LOG_E("[SD] STR:START disk-full preflight: SYS_FS_DriveSectorGet failed; continuing without check");
                /* Query failed — fall through to normal open path so the
                 * caller still sees a real WRITE attempt (not a silent
                 * disk-full rejection on a transient mount glitch). */
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_CREATE_DIRECTORY;
                break;
            }
            uint64_t freeBytes = (uint64_t)freeSectors * SD_SECTOR_SIZE_BYTES;
            uint64_t totalBytes = (uint64_t)totalSectors * SD_SECTOR_SIZE_BYTES;
            /* Single critical section covers all the cross-task state
             * touched here:
             *   - Snapshot the 64-bit floor (docs/MCU_REFERENCE.md atomicity — SCPI
             *     setter writes under taskENTER_CRITICAL).
             *   - Publish the 64-bit space cache (free/total/valid) so a
             *     concurrent reader sees the new triple coherently
             *     instead of half-published intermediate state.
             * Cached BEFORE the reject branch so the SCPI side's
             * friendly "disk full" log reads the real values via
             * sd_card_manager_GetSpaceInfo() regardless of pass/fail. */
            uint64_t floor;
            taskENTER_CRITICAL();
            floor = gpSDCardSettings->minFreeBytes;
            gSDCardData.spaceResultFreeBytes = freeBytes;
            gSDCardData.spaceResultTotalBytes = totalBytes;
            gSDCardData.spaceResultValid = true;
            taskEXIT_CRITICAL();
            /* #1167: the query above already did any scan (main's existing
             * behaviour), so the count is now valid: publish it, O(1). */
            sd_FreePublishCached();
            if (freeBytes < floor) {
                LOG_E("[SD] STR:START refused: %llu B free < %llu B floor",
                      (unsigned long long)freeBytes,
                      (unsigned long long)floor);
                gSDCardData.startupDiskFull = true;
                gSDCardData.lastOperationSuccess = false;
                gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                break;
            }
            gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_CREATE_DIRECTORY;
        }
            break;

        case SD_CARD_MANAGER_PROCESS_STATE_CREATE_DIRECTORY:
            /* #797: only a WRITE may create the directory. Every mode routes
             * through this state, so a read-only operation used to CREATE the
             * thing it had been asked to look at -- `SD:LISt? "TYPO"` made
             * TYPO, then truthfully reported it empty, and left it on the
             * card. Two bugs in one: a query that modifies the card, and a
             * host that cannot tell "that directory is empty" from "that
             * directory is not there", because the firmware had just made the
             * second answer into the first.
             *
             * With the create gone, DirOpen fails for a path that is not
             * there and the walk reports SD_LISTDIR_FAILED -- `I could not
             * look`, which is what #796's FAILED marker already means. A
             * WRITE still creates its target directory, so the first stream
             * after a format works exactly as before. */
            /* #797: only a WRITE may create the directory. Every mode routes
             * through this state, so a read-only operation used to CREATE the
             * thing it had been asked to look at -- `SD:LISt? "TYPO"` made
             * TYPO, then truthfully reported it empty, and left it on the
             * card. Two bugs in one: a query that modifies the card, and a
             * host that cannot tell "that directory is empty" from "that
             * directory is not there", because the firmware had just made the
             * second answer into the first.
             *
             * With the create gone, DirOpen fails for a path that is not there
             * and the walk reports SD_LISTDIR_FAILED -- `I could not look`,
             * which is what #796's FAILED marker already means. A WRITE still
             * creates its target directory, so the first stream after a format
             * works exactly as before.
             *
             * The state stores below are plain, like the other ~56 in this
             * function: #800's gSdTeardownRequested flag, consumed once per
             * iteration at the top, is what keeps a teardown from being
             * clobbered. An earlier revision of this PR guarded each store
             * here with its own critical section, which duplicated that
             * mechanism using precisely the per-site approach #800 argued
             * against.
             *
             * The critical section that DOES remain covers only the snapshot,
             * and for a different hazard: sd_card_manager_UpdateSettings()
             * memcpy's the WHOLE settings struct from SCPI (pri 7), so reading
             * the mode and the name separately -- or handing FatFs a pointer
             * into the live struct across a filesystem call -- can create a
             * directory under a torn name. Read both once, together. */
            {
                sd_card_manager_mode_t dirMode;
                char dirName[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1];

                taskENTER_CRITICAL();
                dirMode = gpSDCardSettings->mode;
                (void)strncpy(dirName, gpSDCardSettings->directory,
                              sizeof(dirName) - 1u);
                dirName[sizeof(dirName) - 1u] = '\0';
                taskEXIT_CRITICAL();

                if (dirMode != SD_CARD_MANAGER_MODE_WRITE) {
                    LOG_D("[SD] Not creating '%s': mode %d is read-only\r\n",
                          dirName, (int)dirMode);
                    gSDCardData.currentProcessState =
                            SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE;
                    break;
                }

                if (SYS_FS_DirectoryMake(dirName) == SYS_FS_RES_FAILURE) {
                    /* Read the error ONCE. SYS_FS_Error() returns a shared
                     * global, so calling it again for the log can report a
                     * different fault than the one that selected the branch --
                     * worse than no code at all, because it looks
                     * authoritative. */
                    SYS_FS_ERROR mkdirErr = SYS_FS_Error();

                    if (mkdirErr == SYS_FS_ERROR_EXIST) {
                        LOG_D("[SD] Directory '%s' already exists\r\n", dirName);
                        gSDCardData.currentProcessState =
                                SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE;
                    } else {
                        /* This branch is reached for EVERY DirectoryMake
                         * failure that is not EXIST -- media faults, a full
                         * root directory, an I/O error -- so the old
                         * "Invalid SD Card Directory name" sent operators
                         * after a naming problem that usually is not there. */
                        gSDCardData.currentProcessState =
                                SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                        LOG_E("[%s:%d]SD DirectoryMake('%s') failed, SYS_FS_Error=%d",
                              __FILE__, __LINE__, dirName, (int)mkdirErr);
                    }
                } else {
                    LOG_D("[SD] Created directory '%s'\r\n", dirName);
                    gSDCardData.currentProcessState =
                            SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE;
                }
            }
            break;

        case SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE:
            /* #1629 review: mark the pass, unless a teardown already moved the
             * state on since the dispatch above (then the next pass handles
             * it, as if it had landed before the dispatch). */
            taskENTER_CRITICAL();
            gSdOpenFilePass = (gSDCardData.currentProcessState ==
                               SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE);
            taskEXIT_CRITICAL();
            if (!gSdOpenFilePass) {
                break;
            }
            memset(gSDCardData.filePath, 0, sizeof (gSDCardData.filePath));
            LOG_D("[SD] Opening file, mode=%d\r\n", gpSDCardSettings->mode);
            /* ⛔ #1124 r9: REFUSE A NAME THAT IS NOT A FILE NAME, AT USE.
             *
             * Every arm below joins the configured directory to one of two
             * name operands, so the check belongs here -- once, before any
             * path is built -- rather than at each join. Which operand is
             * live depends on the mode, so the mode picks it.
             *
             * AT USE, not only in SD_ValidatePathParam: an NVM restore
             * populates the settings struct directly and never reaches the
             * SCPI setter. That route-around is what made a setter-only fix
             * unacceptable for the directory half, and it applies identically
             * here.
             *
             * REFUSE rather than strip -- the opposite of the directory half,
             * deliberately. "log.csv/" is not a redundant spelling of a file
             * name, it names no file, so stripping would invent a target the
             * caller never asked for. See SdManifest_NameIsUsable().
             *
             * Without this, FatFs refuses the open instead (it reads
             * "dir/log.csv/" as a directory), so the session loses its
             * manifest and the diagnostic blames the open rather than the
             * name. The failure was never silent; it pointed at the wrong
             * thing, which costs more to chase than it does to prevent. */
            {
                const sd_card_manager_mode_t nameMode = gpSDCardSettings->mode;
                const bool usesOperandName =
                        (nameMode == SD_CARD_MANAGER_MODE_READ
                         || nameMode == SD_CARD_MANAGER_MODE_COMPUTE_CRC
                         || nameMode == SD_CARD_MANAGER_MODE_DELETE_FILE);
                const char *const nameOperand = usesOperandName
                        ? gpSDCardSettings->opFile
                        : gpSDCardSettings->file;

                if (!SdManifest_NameIsUsable(nameOperand)) {
                    /* Remedy FIRST: Logger truncates the TAIL at 125 B
                     * (Logger.c), so the actionable half must survive a long
                     * name. 62 fixed bytes + a 53-byte name = 115 worst case
                     * (#1386: an operand name is up to SD_OPERAND_MAX).
                     * #1387: a rooted operand can reach SD_OPERAND_ROOTED_MAX,
                     * so the name is cut at 53 to keep that worst case. */
                    LOG_E("[SD1124] notafile '%.53s' ends in a separator",
                          nameOperand);
                    gSDCardData.writeRefuseReason = SD_REFUSE_NAME_NOT_A_FILE;
                    gSDCardData.lastOperationSuccess = false;
                    gSDCardData.currentProcessState =
                            SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                    break;
                }

                /* ⛔⛔⛔ #1124 r28 AUDIT HIGH x2: THE TWO CONFIGURATIONS WHOSE
                 * PATHS THIS ROW'S TEXTUAL COMPARISONS CANNOT BE TRUSTED ON.
                 *
                 * WRITE ONLY, and that asymmetry is the whole reason this is a
                 * separate block rather than two more lines inside
                 * SdManifest_NameIsUsable. Both rules exist to stop a session
                 * from CREATING a hazard:
                 *   - an alias-spelled path makes record comparison unsound,
                 *   - a name ending in the manifest extension makes this
                 *     session's data file another session's sidecar.
                 * Neither is a reason to refuse READING, CRC-ing or DELETING
                 * such a file. Folding them into NameIsUsable would have done
                 * exactly that, because this guard serves SD:GET, SD:CRC and
                 * SD:DELete through `opFile` as well -- and refusing to read a
                 * manifest, or to delete the very file that is in the way, is
                 * a worse outcome than the hazard. So: `usesOperandName`
                 * selects those modes, and this block is skipped for them.
                 *
                 * AT USE, not only in the SCPI setters, for the reason
                 * SD_ValidatePathParam's own header gives: an NVM restore
                 * populates the settings struct directly and never passes
                 * through a setter. That route-around is what made a
                 * setter-only fix unacceptable for the trailing-separator rule
                 * one block above, and it applies identically to these two.
                 * The setters refuse as well, so the operator gets an
                 * immediate SCPI error instead of a surprise at START. */
                if (!usesOperandName) {
                    /* ⚠ ONE CALL PER LINE, deliberately: each arm is a
                     * separate invariant and pin1124_mutate.sh neuters them
                     * INDEPENDENTLY. Folded into one `||` expression, a mutant
                     * that removes the directory arm leaves the call text
                     * present and the count-based pin cannot see it -- a pin
                     * that only counts call sites would pass while half the
                     * refusal was gone. */
                    const bool nonAsciiName =
                            SdManifest_PathHasNonAscii(nameOperand);
                    const bool nonAsciiDir =
                            SdManifest_PathHasNonAscii(gpSDCardSettings->directory);
                    const bool aliasInName =
                            SdManifest_PathHasAliasRisk(nameOperand);
                    const bool aliasInDir =
                            SdManifest_PathHasAliasRisk(gpSDCardSettings->directory);
                    if (nonAsciiName || nonAsciiDir) {
                        /* log_budget: max=40 */
                        LOG_E("[SD1124] nonascii at use '%s'", nameOperand);
                        gSDCardData.writeRefuseReason =
                                SD_REFUSE_NAME_NOT_ASCII;
                        gSDCardData.lastOperationSuccess = false;
                        gSDCardData.currentProcessState =
                                SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                        break;
                    }
                    if (aliasInName || aliasInDir) {
                        /* log_budget: max=40 */
                        LOG_E("[SD1124] alias risk in dir or name '%s'", nameOperand);
                        gSDCardData.writeRefuseReason =
                                SD_REFUSE_NAME_ALIAS_RISK;
                        gSDCardData.lastOperationSuccess = false;
                        gSDCardData.currentProcessState =
                                SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                        break;
                    }
                    if (SdManifest_NameReservedForManifests(nameOperand)) {
                        /* log_budget: max=40 */
                        LOG_E("[SD1124] mfstname '%s' is a manifest name", nameOperand);
                        gSDCardData.writeRefuseReason =
                                SD_REFUSE_NAME_IS_MANIFEST;
                        gSDCardData.lastOperationSuccess = false;
                        gSDCardData.currentProcessState =
                                SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                        break;
                    }
                }
            }
            if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {
                // Initialize file splitting if enabled
                /* #915: 64-bit read, same critical section as the write in
                 * SCPI_StorageSDMaxSizeSet -- this runs on app_SDCardTask
                 * (pri 5) and the USB SCPI task (pri 7) preempts it. The
                 * `> 0` test happens to survive a tear for every value the
                 * setter accepts (it rejects above 4 GB - 1, and the 0 case
                 * stores the non-zero FAT32 safe max), but that is a
                 * property of today's range checks, not of this line --
                 * widen the setter and this becomes a live bug silently. */
                uint64_t splitLimitAtOpen;
                taskENTER_CRITICAL();
                splitLimitAtOpen = gpSDCardSettings->maxFileSizeBytes;
                taskEXIT_CRITICAL();
                gSDCardData.fileSplittingEnabled = (splitLimitAtOpen > 0);

                // Extract base filename and generate actual filename with counter
                bool bucketOk = true;
                /* ⛔ #1124 r17: CAPTURED HERE, BECAUSE fileCounter STOPS MEANING THIS.
                 * The unique-target probe below increments fileCounter while searching
                 * for a free name, so by the time the data file is opened it can be
                 * non-zero for the session's FIRST file. A `fileCounter == 0` test at
                 * the open would therefore skip the manifest invalidation exactly when
                 * the session is reusing a name -- the case it exists for. Measured the
                 * increment at the probe loop before relying on this. */
                const bool isSessionFirstOpen = (gSDCardData.fileCounter == 0);
                /* #1366: set when the default-name walk below refuses the
                 * session. Routed into the gate's refusal at the open, so the
                 * session ends through the one policy-refusal path. */
                bool defaultNameRefused = false;
                /* Held here, not written to writeRefuseReason at the walk:
                 * sd_EnterBucket() resets that field to NONE on success, and
                 * it runs between the walk and the refusal branch, so the
                 * named reason would be lost (#1373 audit r1). The refusal
                 * branch below writes it. */
                SdWriteRefuseReason defaultNameRefuseReason = SD_REFUSE_NONE;
                if (isSessionFirstOpen) {
                    /* #1532: an earlier session's list never reaches this one,
                     * whichever path below runs. */
                    SdNameFolders_Clear(&gSDCardData.nameFolders);
                    /* #1366 + #1367: CHOOSE THE SESSION'S NAME before
                     * extractBaseFilename and before anything derives the
                     * manifest path, so the data file, its rotation parts and
                     * its manifest all follow it. Only for the session's first
                     * open -- never a rotation or an error recovery, which must
                     * keep the session's name -- and never for SD:BENCHmark's
                     * scratch name (uniqueTarget, #958), which has its own
                     * walk. The rules are at sd_ChooseSessionName. */
                    bool onDefaultName;
                    bool benchScratch;
                    bool grantedAtOpen;
                    taskENTER_CRITICAL();
                    onDefaultName = gpSDCardSettings->fileIsDefault;
                    benchScratch = gpSDCardSettings->uniqueTarget;
                    grantedAtOpen = gSDCardData.overwriteAuthorizedForSession;
                    taskEXIT_CRITICAL();
                    const SdName_Mode nameMode = SdName_ModeFor(
                            onDefaultName, isSessionFirstOpen, grantedAtOpen,
                            benchScratch, gSDCardData.resumingAfterError,
                            gSdRotating);
                    if (nameMode != SDNAME_MODE_NONE) {
                        defaultNameRefuseReason = sd_ChooseSessionName(nameMode);
                        defaultNameRefused =
                                (defaultNameRefuseReason != SD_REFUSE_NONE);
                    }
                    // First time opening - extract base filename
                    extractBaseFilename(gpSDCardSettings->file);
                    /* #689: ALWAYS scan from bucket 0. An earlier revision
                     * persisted a cursor across sessions to avoid re-walking
                     * buckets already passed, and that optimisation produced
                     * three separate defects: it survived a card swap or a
                     * PC-side reformat (first session on a fresh card landed in
                     * P0xx instead of the configured directory); it ignored
                     * space freed by deleting older files, refusing with "every
                     * bucket is full" while a writable one existed; and it made
                     * the same base filename stop overwriting, so repeated runs
                     * accumulated duplicate part names across buckets.
                     *
                     * The scan it avoided is cheap and bounded: at most
                     * MAX_BUCKET+1 CountDirEntries calls, each itself bounded to
                     * MAX_DIR_FILES entries -- a few hundred milliseconds once
                     * per session start, against sessions that run for minutes
                     * to hours. Paying it buys a cursor that cannot be stale,
                     * which is worth far more than the time it saves. */
                    bucketOk = sd_EnterBucket(gpSDCardSettings->directory, 0u);
                }

                // #689: roll into the next bucket while the active one is at its
                // ceiling, so FatFs never sees a large directory to scan. This
                // replaces the old hard refuse, which merely converted the wedge
                // into a dead stop: a long split session now keeps logging into
                // P001, P002, ... instead of ending at 64 files.
                //
                // A `while` rather than an `if` because the bucket we land in may
                // itself be populated from an earlier session. It is bounded on
                // BOTH axes — the highest bucket index, and how many we may skip
                // in a single open — because unbounded synchronous FS work inside
                // the SD task is the failure mode this issue is about.
                /* Re-opening a file that ALREADY EXISTS in this bucket adds no
                 * directory entry, so it must not be treated as a new one.
                 *
                 * The case that produced it: STR:START used to open the file
                 * once to prove readiness, let PrepareStreamingBuffers close
                 * it, then re-open for the actual stream. With the directory
                 * at exactly MAX-1 entries, that first open filled the bucket
                 * and the re-open rolled the live stream into P001 -- leaving
                 * a zero-byte file at the path the caller configured while the
                 * samples went elsewhere. #851 removed that double open, so
                 * STR:START no longer reaches here twice; the guard stays
                 * because re-opening an existing name is still ordinary (a
                 * session logging to a filename a previous one used, and the
                 * SD benchmark's own WRITE arm).
                 *
                 * Cheaper and more precise than tracking the pre-open: ask the
                 * filesystem whether the exact target is already there.
                 *
                 * The search spans buckets, forward from the ACTIVE one -- a
                 * session only ever moves forward -- and stops at the first
                 * ABSENT bucket, because buckets are created in ascending
                 * order. A fresh card therefore costs one directory stat.
                 *
                 * Stopping at the first gap is a DELIBERATE bound, not an
                 * oversight. Removing it means stat-ing all MAX_BUCKET+1
                 * buckets on EVERY open -- reintroducing exactly the
                 * O(directory) synchronous FS work inside the SD task that
                 * this issue exists to remove. Nothing in this firmware can
                 * create a gap (buckets are made in ascending order and only
                 * files are deleted), so reaching that state needs a whole
                 * P0xx directory removed on a PC while a later one survives,
                 * and the consequence is bounded: one extra copy of one part
                 * name, nothing overwritten.
                 *
                 * It must NOT be folded into the roll below, which was tried
                 * and is wrong: the roll only advances while a bucket is FULL,
                 * so it never runs when the active bucket has room -- and a
                 * bucket can have room while a LATER one still holds this
                 * part, e.g. after files are deleted from it PC-side. The roll
                 * would then skip the search entirely and create a duplicate
                 * part alongside the surviving original. Searching here covers
                 * both shapes with one mechanism; a newly created bucket is
                 * empty, so nothing the roll creates can hold the part. */
                bool reopenExisting = false;
                /* #958: never REOPEN a scratch name -- the pre-walk exists to
                 * find an existing part and reopen it, which is right for a
                 * split log and pointless for scratch.
                 *
                 * ⛔ SUPPRESS THE REOPEN, NOT THE WALK. An earlier revision
                 * of this fix gated the whole branch on `!uniqueTargetAtOpen`,
                 * which also removed its FAULT handling: both probes below
                 * refuse the open when the card cannot ANSWER (probeFsError /
                 * targetFsError -> SD_REFUSE_BUCKET_UNREADABLE), and a
                 * benchmark open silently lost that refusal. An adversarial
                 * audit found it in both legs (high/data_loss): a stat fault
                 * in this window refused BEFORE the open at the previous head,
                 * and afterwards fell through to the truncating WRITE_PLUS.
                 *
                 * The shape to recognise: the feature I wanted off (reopen)
                 * and a guard I wanted kept (fault refusal) shared one block,
                 * so turning the block off turned the guard off with it. Gate
                 * the ASSIGNMENT instead -- the probes still run, so their
                 * refusal paths still apply to a scratch open. */
                bool uniqueTargetAtOpen;
                taskENTER_CRITICAL();
                uniqueTargetAtOpen = gpSDCardSettings->uniqueTarget;
                taskEXIT_CRITICAL();
                if (bucketOk) {
                    uint32_t reuseBucket = gSDCardData.curBucket;
                    char probePath[SD_CARD_MANAGER_FILE_PATH_LEN_MAX + 1];
                    for (uint32_t probe = gSDCardData.curBucket;
                         probe <= SD_CARD_MANAGER_MAX_BUCKET; probe++) {
                        /* #1532: at a file change, skip a folder the START
                         * scan found no name of this session in. Asking costs
                         * a read of the whole folder, deleted entries
                         * included, and over ~20 folders that outlasts the SD
                         * buffer. A skipped folder is not asked whether it is
                         * readable either; the ones visited still refuse. A
                         * folder that does not exist ends the search, as the
                         * check below does. */
                        const SdFolderAsk ask = SdNameFolders_Ask(
                                &gSDCardData.nameFolders,
                                gpSDCardSettings->directory,
                                gpSDCardSettings->file, gSDCardData.fileCounter,
                                (unsigned)gSDCardData.curBucket, (unsigned)probe);
                        if (ask == SDFOLDER_END) {
                            break;
                        }
                        if (ask == SDFOLDER_SKIP) {
                            continue;
                        }
                        if (!sd_BuildBucketPath(probePath, sizeof(probePath),
                                                gpSDCardSettings->directory,
                                                probe)) {
                            break;
                        }
                        if (probe != gSDCardData.curBucket) {
                            bool probeFsError = false;
                            bool present = sd_BucketDirExists(probePath,
                                                              &probeFsError);
                            if (probeFsError) {
                                /* An unreadable bucket is NOT an absent one.
                                 * Ending the search here would create a
                                 * duplicate part on a card that is merely
                                 * failing, so refuse instead -- the same
                                 * fail-safe sd_EnterBucket applies to an
                                 * unreadable count. */
                                gSDCardData.writeRefuseReason =
                                        SD_REFUSE_BUCKET_UNREADABLE;
                                bucketOk = false;
                                break;
                            }
                            if (!present) {
                                break;
                            }
                        }
                        bool targetFsError = false;
                        bool found = sd_TargetExistsInBucketPath(probePath,
                                                                 &targetFsError);
                        if (targetFsError) {
                            gSDCardData.writeRefuseReason =
                                    SD_REFUSE_BUCKET_UNREADABLE;
                            bucketOk = false;
                            break;
                        }
                        if (found) {
                            /* #958: a scratch open never reopens. The probe
                             * still RAN, so the fault arms above still refuse;
                             * only the reuse is suppressed. */
                            if (!uniqueTargetAtOpen) {
                                reopenExisting = true;
                                reuseBucket = probe;
                            }
                            break;
                        }
                    }
                    /* Only re-enter when the part lives elsewhere: sd_EnterBucket
                     * re-counts and zeroes filesInCurBucket, so calling it for
                     * the bucket we are already in would forget the files this
                     * session has added and overshoot the per-bucket ceiling. */
                    if (reopenExisting && reuseBucket != gSDCardData.curBucket) {
                        bucketOk = sd_EnterBucket(gpSDCardSettings->directory,
                                                  reuseBucket);
                        reopenExisting = bucketOk;
                    }
                    /* The pre-walk borrowed filePath as scratch (see
                     * sd_TargetExistsInBucketPath). Hand it back EMPTY rather
                     * than holding the last probe path.
                     *
                     * Nothing reads it before generateFilename rewrites it
                     * below -- that invariant is why borrowing is safe at all
                     * -- but a later edit that adds a log or branch in between
                     * would silently pick up a plausible-looking WRONG path.
                     * Clearing costs one store and turns that from a silent
                     * wrong-file bug into an obviously empty one. */
                    gSDCardData.filePath[0] = '\0';
                }

                uint32_t advanced = 0u;
                while (bucketOk && !reopenExisting &&
                       (gSDCardData.bucketFileCountAtStart +
                        gSDCardData.filesInCurBucket) >= SD_CARD_MANAGER_MAX_DIR_FILES) {
                    if (gSDCardData.curBucket >= SD_CARD_MANAGER_MAX_BUCKET ||
                        advanced >= SD_CARD_MANAGER_BUCKET_ADVANCE_MAX) {
                        /* Genuinely out of buckets: the scan started at 0
                         * this session, so there is nothing behind us to find. */
                        gSDCardData.writeRefuseReason = SD_REFUSE_BUCKETS_EXHAUSTED;
                        bucketOk = false;
                        break;
                    }
                    bucketOk = sd_EnterBucket(gpSDCardSettings->directory,
                                              gSDCardData.curBucket + 1u);
                    advanced++;
                }

                // Buckets exhausted (or a bucket could not be created). Clean-stop
                // to IDLE with startupDirFull set, so SCPI_StartStreaming reports a
                // precise error rather than a silent wedge — mirrors the #503
                // disk-full clean-stop pattern.
                // #689: create into the ACTIVE BUCKET, not the raw configured
                // directory. For bucket 0 these are the same string, which is why
                // short sessions keep their existing on-card layout exactly.
                generateFilename(gSDCardData.filePath, sizeof(gSDCardData.filePath),
                               gSDCardData.fileCounter, gSDCardData.bucketPath,
                               gSDCardData.baseFilename, gpSDCardSettings->file);

                /* #958: SD:BENCHmark's name carries only a post-boot tick and a
                 * RAM sequence, both of which restart at boot, so a run after a
                 * reboot can land on a name an earlier run left behind -- and
                 * the open below truncates. Advance the discriminator past names
                 * that are taken.
                 *
                 * This must happen HERE and not where the name is built: the FAT
                 * volume is mounted only inside a session
                 * (SYS_FS_AUTOMOUNT_ENABLE is false), so every SYS_FS_FileStat()
                 * in that SCPI callback fails NO_FILESYSTEM -- which cannot be
                 * told apart from "the name is free".
                 *
                 * BEST EFFORT, and deliberately NOT a refusal -- but read the
                 * correction below before relying on the reason.
                 *
                 * ⛔ THE ORIGINAL JUSTIFICATION HERE WAS FALSE AND IS RETRACTED.
                 * It said `benchmark_*` has exactly one producer in the firmware,
                 * so a collision could only truncate a stale scratch file that is
                 * "throwaway by construction". THREE INDEPENDENT SOURCE READS
                 * DISPROVE THAT: `SCPI_StorageSDLoggingSet` accepts a
                 * benchmark-shaped name for an ordinary recording, and
                 * `SD_ValidatePathParam` rejects only an empty name, a leading
                 * separator, control characters, '\', ':' and '.'/'..' segments
                 * -- there is NO reserved prefix. Files can also be placed on the
                 * card externally. So the bytes a collision destroys may be a
                 * USER RECORDING, not a disposable scratch file. (I argued the
                 * false version myself and used it to deflate this finding's
                 * severity; it survived because nobody had read the accept path.)
                 *
                 * WHAT STILL ARGUES AGAINST A REFUSAL, on its own merits rather
                 * than on that premise: `mode` means both "armed" and "busy", so
                 * a terminal refusal has to say one without the other. Three
                 * audit rounds died arguing how to order that teardown, and an
                 * earlier revision of this fix shipped the race. There is also no
                 * bucket-advance available at this point to sidestep it.
                 *
                 * So the current behaviour is ASYMMETRIC, deliberately, and the
                 * two halves are decided differently:
                 *
                 * - EXHAUSTION -- every candidate within the bound was EXAMINED and
                 *   found occupied: open the last examined candidate and say so in
                 *   the log. The bound is SD_CARD_MANAGER_UNIQUE_TARGET_MAX, which
                 *   is now the bucket ceiling rather than the old fixed 17; the
                 *   value is deliberately NOT restated here, because a number
                 *   written beside the macro that defines it goes stale the moment
                 *   the macro changes and nothing fails.
                 *   That is a knowing trade of a possible user file against
                 *   reopening a concurrency defect. Refusing instead would wedge
                 *   SD:BENCHmark on any card holding a full bucket of old benchmark
                 *   files until someone cleared it by hand.
                 * - THE CARD CANNOT ANSWER -- a stat fault, so the candidate is
                 *   UNKNOWN: REFUSE. See the statFault arm further down, which sets
                 *   SD_REFUSE_BUCKET_UNREADABLE and logs "#958 '<leaf>' unverifiable
                 *   - refusing, retry or clear card". Refuse what you cannot verify;
                 *   proceed on what you can.
                 *
                 * DECIDED (operator, 2026-11-05) for the UNVERIFIABLE half only: the
                 * refusal STAYS, and the proposal to make it log-and-proceed is
                 * withdrawn. The decision was taken with the retraction above in
                 * view -- the bytes at risk may be a USER RECORDING, and in the
                 * unverifiable case we cannot know which, because the refusal fires
                 * precisely when the card could not tell us.
                 *
                 * The adversarial audit asked for the refusal in BOTH legs
                 * (`high`/data_loss). It is granted for the unverifiable half and
                 * NOT for exhaustion, which keeps the trade described above. The
                 * exhaustion half was not put to the operator and is not re-opened
                 * by this note; do not read the decision as wider than it is. */
                if (bucketOk && uniqueTargetAtOpen) {
                    /* WALK THE CANDIDATES. A codex audit found TWO defects here
                     * -- in BOTH legs independently, the blind one running with
                     * no brief at all -- after an earlier version of this guard
                     * shipped them:
                     *
                     * 1. It stopped at the last candidate it had STAT'ED, so
                     *    with candidates 0..MAX-1 occupied it truncated MAX-1
                     *    **while candidate MAX was free**. The code it replaced
                     *    advanced to MAX and CREATED it -- no loss at all. So
                     *    that guard REGRESSED the MAX-occupied case and merely
                     *    tied in the MAX+1 case: worse in one, better in none.
                     * 2. ANY stat failure set scratchNameFree, so one transient
                     *    SYS_FS_ERROR_DISK_ERR on a directory-sector read read
                     *    as "absent" and the WRITE_PLUS open then truncated a
                     *    file that does exist -- silently, because the fallback
                     *    log is skipped whenever the name reads free.
                     *
                     * THE INVARIANT, which #1 got backwards: never open a
                     * candidate this loop did not examine, AND never stop while
                     * an unexamined candidate is still within budget. So the
                     * budget is MAX advances = MAX+1 candidates EXAMINED, and
                     * the loop leaves only on a genuine absence or after
                     * examining the last one.
                     *
                     * Absence vs fault follows sd_TargetExistsInBucketPath's
                     * existing idiom above: only NO_FILE / NO_PATH mean absent.
                     * Anything else is the card failing to ANSWER, which is not
                     * permission to truncate. Here that distinction buys a
                     * SEPARATE LOG LINE and nothing more: the open below still
                     * happens and can still truncate. The refusal lives at the
                     * PRE-WALK instead (see the block above it) -- that site
                     * exits before the open through the established #689
                     * clean-stop, which this one cannot reach.
                     *
                     * ⛔ THIS PARAGRAPH CLAIMED "it REFUSES the operation"
                     * UNTIL 2026-10-16. Reverting attempt 3 took the code out
                     * and left the claim standing, which reinstated the exact
                     * defect the sentence that followed it criticised -- a
                     * comment promising a guarantee the code does not have. An
                     * adversarial audit found it in both legs. A comment is a
                     * claim: when the code it describes is reverted, the
                     * comment is part of what has to be reverted. */
                    bool scratchNameFree = false;
                    bool statFault = false;
                    uint32_t probes = 0u;  /* advances; EXAMINED = probes + 1 */
                    for (;;) {
                        SYS_FS_FSTAT st;
                        memset(&st, 0, sizeof(st));
                        if (SYS_FS_FileStat(gSDCardData.filePath, &st)
                                != SYS_FS_RES_SUCCESS) {
                            SYS_FS_ERROR e = SYS_FS_Error();
                            if (e == SYS_FS_ERROR_NO_FILE
                                    || e == SYS_FS_ERROR_NO_PATH) {
                                scratchNameFree = true;   /* genuinely absent */
                            } else {
                                statFault = true;         /* could not answer */
                            }
                            break;
                        }
                        /* Occupied. Stop only once every candidate we are
                         * willing to open has been examined, the last
                         * included. */
                        if (probes >= SD_CARD_MANAGER_UNIQUE_TARGET_MAX) {
                            break;
                        }
                        probes++;
                        gSDCardData.fileCounter++;
                        generateFilename(gSDCardData.filePath,
                                       sizeof(gSDCardData.filePath),
                                       gSDCardData.fileCounter,
                                       gSDCardData.bucketPath,
                                       gSDCardData.baseFilename,
                                       gpSDCardSettings->file);
                        if (gSDCardData.filePath[0] == '\0') {
                            break;   /* name unbuildable; NOT free */
                        }
                    }
                    /* NOT silent, and logged SEPARATELY because the remedies
                     * differ: one means the card is full of these names, the
                     * other means the card did not answer. Collapsing them was
                     * how defect 2 above stayed invisible.
                     *
                     * The LEAF goes first in both, at a fixed low offset, so a
                     * long bucket path cannot push the one identifying field
                     * past Logger's tail-truncating vsnprintf (Logger.c:398).
                     * The leaf is bounded by CONF_FILE_NAME_LEN_MAX (40) + '-'
                     * + 10 digits = 51, so %.51s cannot truncate it. Worst
                     * cases MEASURED: 111 and 107 bytes against the 125-byte
                     * ceiling (margins 14 and 18). */
                    const char *lostLeaf = strrchr(gSDCardData.filePath, '/');
                    lostLeaf = (lostLeaf != NULL) ? (lostLeaf + 1)
                                                  : gSDCardData.filePath;
                    /* ⛔ A REFUSAL WAS ATTEMPTED AT THIS SITE THREE TIMES
                     * AND WITHDRAWN BEFORE THE ONE BELOW SHIPPED. The attempts
                     * are recorded because the next reader will have the same
                     * idea and should know which shapes are already dead, and
                     * why the surviving one is not one of them. All three were
                     * found by an independent adversary, in both its steered
                     * and unsteered legs.
                     *
                     * 1. Logged the fault and opened anyway, while the comment
                     *    claimed an unanswered stat "is not permission to
                     *    truncate" -- a guarantee the code did not have.
                     * 2. Refused by MIRRORING the #689 bucket-unusable exit.
                     *    A copy of that exit releases the manager while the
                     *    benchmark's readiness poll is still sleeping, so a
                     *    concurrent STR:START claims it and the abandoned
                     *    benchmark writes its zero pattern into THAT session's
                     *    recording and tears it down.
                     * 3. Added startupDirFull to wake the caller. Fails twice
                     *    over: the flag is SHARED and an accepted START CLEARS
                     *    it (SCPIInterface.c:5836) before the failed poll
                     *    reads it; and when the caller does wake, its cleanup
                     *    (SCPIStorageSD.c:2148-2149) clears `mode` and calls
                     *    UpdateSettings UNCONDITIONALLY -- cancelling whatever
                     *    operation had legitimately claimed the manager
                     *    meanwhile. An in-flight SD:GET dies without
                     *    delivering its file.
                     *
                     * ⛔ A FOURTH CLAIM WAS WRONG HERE, AND THIS IS IT
                     * CORRECTED. The fault branch below reaches the EXISTING
                     * #689 clean-stop instead of building an exit, and the
                     * comment that shipped with it claimed that this "avoids
                     * the ownership race because the exit already has a
                     * caller-side arm". IT DOES NOT. Both audit legs showed
                     * why: that arm (SCPIStorageSD.c:2148-2149) clears `mode`
                     * and calls UpdateSettings UNCONDITIONALLY, so it tears
                     * down whatever claimed the manager while the benchmark
                     * slept -- an accepted SD:GET dies mid-download. The arm
                     * is not a mitigation; the arm IS the bug, and it is the
                     * same one attempt 3 hit from the other side.
                     *
                     * ⭐⭐ WHAT ACTUALLY DIFFERS, stated as a measurement
                     * rather than a mechanism: the race is PRE-EXISTING and
                     * this branch is a FOURTH DOOR INTO IT, not a new race.
                     * At the pre-#958 head the same clean-stop was already
                     * reachable by a benchmark through three other conditions
                     * -- buckets exhausted, bucket mkdir failed, bucket
                     * unreadable -- with no mode gating anywhere near it, and
                     * the unconditional teardown is base code
                     * (SCPIStorageSD.c:506, :1149, :1642). Attempts 1-3 each
                     * added a NEW defect; this one adds an entry condition to
                     * an old one.
                     *
                     * So reverting it does NOT buy a race-free benchmark --
                     * three doors stay open and the data loss comes back. On
                     * this path the trade is: an aborted SD:GET the operator
                     * can retry, against a destroyed recording they cannot.
                     * That is why it stays, and why the race is carried as a
                     * residual against #1161 rather than patched here: the fix
                     * is session identity, which is a structural change and
                     * not this PR's to make.
                     *
                     * WHAT THIS STILL COSTS, stated because the branch below
                     * is not symmetric: a stat fault REFUSES, but EXHAUSTION
                     * still opens and can truncate. That asymmetry is
                     * deliberate. A fault means the card could not answer and
                     * the candidate is UNKNOWN; exhaustion means every
                     * candidate was examined and found to be a file this
                     * feature itself wrote. Refusing the known case would wedge
                     * SD:BENCHmark on any card holding 65 old benchmark files
                     * until the operator cleared them by hand -- trading a
                     * scratch overwrite for a dead feature. Refuse what you
                     * cannot verify; proceed on what you can. */
                    if (!scratchNameFree) {
                        /* Exhaustion, not a fault: every candidate within the
                         * bound was EXAMINED and found occupied. Reusing one is
                         * a decision taken on evidence, and the bound is now
                         * the bucket ceiling, so this needs 65 same-stem files
                         * rather than 17. */
                        if (statFault) {
                            /* REFUSE. The card could not ANSWER, so this name
                             * is unverified and must not reach the truncating
                             * open -- that is the whole of both audit legs'
                             * request, and the distinction this branch already
                             * drew was previously worth only a log line.
                             *
                             * ⭐ NO NEW MECHANISM. It sets the same two
                             * fields every other refusal here sets and falls
                             * into the EXISTING #689 clean-stop a few lines
                             * below, which closes the rotation window, clears
                             * mode, returns to IDLE and signals
                             * opCompleteSemaphore -- and whose arrival the
                             * benchmark's readiness poll already has an arm
                             * for (#690/#988 arm 3). Reaching it is why
                             * generateFilename and this walk were moved ABOVE
                             * that block; nothing between them needed the
                             * order they had.
                             *
                             * Three earlier attempts BUILT an exit at this
                             * site and each introduced a defect -- a released
                             * manager mid-poll, then a shared flag an accepted
                             * START clears. This one builds nothing, which is
                             * the entire difference.
                             *
                             * Leaf first, as the sibling below: it is the one
                             * identifying field and Logger truncates the tail
                             * (Logger.c:398). 57 fixed + 51 leaf = 108 B worst
                             * case against the 125-byte ceiling, margin 17 --
                             * measured, and this time actually measured: the
                             * figures were 56/107/18 until #1110's audit
                             * checked them. The literal
                             * "[SD] #958 '%.51s' unverifiable - refusing,
                             * retry or clear card" is 62 chars, less the
                             * 5-char "%.51s" = 57 fixed, so the worst case is
                             * 108 and the margin 17. One byte, and the margin
                             * is still positive so nothing truncates -- but
                             * the sentence asserting "measured, not
                             * estimated" was the wrong one to be wrong in,
                             * which is why the derivation is spelled out here
                             * rather than just corrected. */
                            gSDCardData.writeRefuseReason =
                                    SD_REFUSE_BUCKET_UNREADABLE;
                            bucketOk = false;
                            LOG_E("[SD] #958 '%.51s' unverifiable"
                                  " - refusing, retry or clear card", lostLeaf);
                        } else {
                            LOG_E("[SD] #958 lost '%.51s'"
                                  " - all %u candidate names taken",
                                  lostLeaf, (unsigned)probes + 1u);
                        }
                    }
                }
                if (!bucketOk) {
                    /* #1029: this was a 5-substitution message (directory,
                     * bucketPath, curBucket, MAX_DIR_FILES, MAX_BUCKET) whose
                     * fixed text alone was already 207 bytes -- worst case
                     * ~298 against Logger's 125-byte ceiling, cut every time,
                     * always losing the remedy. `directory` was also
                     * redundant with `bucketPath`: sd_BuildBucketPath() builds
                     * the latter FROM the former, so it reads either
                     * "<directory>" (bucket 0) or "<directory>/P<NNN>" and
                     * carries the directory either way.
                     *
                     * An earlier draft of this comment justified that by
                     * claiming the arm is reached only after the roll advanced
                     * curBucket to SD_CARD_MANAGER_MAX_BUCKET. It is not --
                     * that is one of four paths here; the others are the
                     * initial sd_EnterBucket(dir, 0) above, the
                     * reopen-existing re-enter, and the probe loop's
                     * SD_REFUSE_BUCKET_UNREADABLE. On the first of those
                     * bucketPath is the bare directory with no "/P<NNN>" at
                     * all. The redundancy holds on all four paths; the
                     * reachability claim did not, and neither the worst-case
                     * length (the "/P<NNN>" form is the longer) nor this
                     * message depends on it.
                     *
                     * The one case bucketPath carries nothing is after the
                     * FORMAT reset further down, which clears it deliberately.
                     * Fall back to `directory` there (Qodo /improve on this
                     * PR, importance 8) rather than naming an empty string --
                     * it does not cost budget: `directory` is bounded to
                     * SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX (40), strictly
                     * shorter than bucketPath's own 45-byte worst case, which
                     * the budget below already accounts for.
                     *
                     * The three numeric
                     * fields are compile-time constants (SD_CARD_MANAGER_
                     * MAX_DIR_FILES == SD_CARD_MANAGER_MAX_BUCKET == 64) or a
                     * bounded 2-digit counter -- diagnostic, not remedial;
                     * a runtime SYST:DIAG query is the natural place for them
                     * if ever needed (#1000's own follow-up, #1001, is the
                     * nearest precedent for a dedicated diagnostic path).
                     * Shortened text below: 77 fixed bytes + bucketPath's
                     * 45-byte worst case = 122, margin 3. The remedy names the
                     * REGISTERED path in its legal short form
                     * (SYSTem:STORage:SD:MAXSize -> SYST:STOR:SD:MAXS): the
                     * bare "SD:MAXSize" printed before is not a registered
                     * command and answers -113, so the remedy was unusable.
                     * "new dir" pays the 7 bytes the real path costs.
                     *
                     * log_budget: max=45 -- as at the not-a-dir refusal
                     * above, and it covers BOTH arms of the ternary below:
                     * bucketPath's worst case is 45, and the fallback
                     * gpSDCardSettings->directory is at most
                     * SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX (40).
                     *
                     * THIS IS THE TIGHTEST OF THE THREE -- 77+45=122,
                     * margin 3 -- and the margin is held up by
                     * SD_CARD_MANAGER_MAX_BUCKET. "%03u" is a MINIMUM
                     * width: an unbounded uint32 bucket prints 10 digits,
                     * i.e. a 52-byte path and a 129-byte message, 4 OVER
                     * the ceiling. Raising MAX_BUCKET past 999999 re-opens
                     * exactly the truncation #1029 closed here. */
                    LOG_E("[SD] #689 bucket '%s' unusable - grow "
                          "SYST:STOR:SD:MAXS, new dir, or clear card",
                          gSDCardData.bucketPath[0] != '\0'
                              ? gSDCardData.bucketPath
                              : gpSDCardSettings->directory);
                    gSDCardData.startupDirFull = true;
                    gSDCardData.lastOperationSuccess = false;
                    if (gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID) {
                        (void)sd_CloseStreamFile();
                        gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
                        sd_BookUnsyncedTail();   /* #1445 */
                    }
                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                    /* #757: this exits OPEN_FILE without ever reaching the
                     * open, so the rotation window has to be closed here too --
                     * otherwise the encoder keeps filling a buffer that nothing
                     * will drain. */
                    sd_AbandonRotationWindow("no writable bucket");
                    /* ⛔ #1055 r9: PUBLISH IDLE *AFTER* THE ABANDON, NOT BEFORE.
                     *
                     * sd_AbandonRotationWindow() is what calls Streaming_ReportSdDiscard()
                     * for the bytes it drops, and streaming.c holds its session record
                     * until sd_card_manager_IsIdle(). Publishing IDLE first opened a
                     * window in which an emitter could observe idle, consume the record,
                     * and leave this discard in the live counters only -- absent from the
                     * session summary. So IsIdle has to mean "done reporting", and that
                     * is what this ordering makes true.
                     *
                     * This branch was the ONLY outlier. Swept 2026-10-26: every
                     * sd_AbandonRotationWindow() call site was checked for a preceding
                     * publish of an IsIdle state (IDLE or INIT). The others publish
                     * DEINIT, ERROR or OPEN_FILE first, or publish IDLE only AFTER
                     * abandoning -- e.g. the teardown-during-rotation site abandons and
                     * then sets DEINIT. So this is the file's own convention, restored
                     * here, not a new rule imposed on it.
                     *
                     * The move is safe in the other direction too: the callee reads
                     * neither currentProcessState nor gpSDCardSettings->mode (it touches
                     * only wMutex, gSdRotating, the write ring and the two reports), so
                     * nothing it does depends on the state having been published first.
                     * The semaphore give still happens last, so a waiter continues to
                     * observe IDLE before it is released. */
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
                    sd_OpSignalComplete(SD_CARD_MANAGER_MODE_WRITE);
                    break;
                }

                // Count the attempt, not the success: a failed create still costs
                // a directory entry scan, and over-counting only rolls us to a
                // fresh bucket sooner, which is the safe direction.
                /* A re-open of an existing target adds no directory entry, so
                 * it must not be counted -- the same reason the roll above skips
                 * it. Counting it inflated the estimate by one per session on
                 * the STR:START readiness path. */
                if (!reopenExisting) {
                    gSDCardData.filesInCurBucket++;
                }

                LOG_D("[SD] Opening file '%s' (counter=%u, splitting=%s)\r\n",
                     gSDCardData.filePath, gSDCardData.fileCounter,
                     gSDCardData.fileSplittingEnabled ? "enabled" : "disabled");

                /* Discard anything a previous session left in the buffer, so
                 * the first file of this one does not start with its tail.
                 *
                 * #757: skipped during a rotation -- the encoder has been
                 * filling this buffer for the NEW file ever since the rotation
                 * window opened, and clearing it here would throw away exactly
                 * the bytes that fix exists to keep. On a FIRST open (session
                 * start, not rotation) gSdRotating is false and this runs as it
                 * always did.
                 *
                 * #824: the header latch that used to be cleared alongside it
                 * is gone -- the header is written straight into the file
                 * below, so there is no ordering to arrange through the
                 * buffer and nothing to reset. */
                /* #1031: resuming after a write failure. What is still pending
                 * in the write buffer is the write that failed, and the ring
                 * holds what the encoder accepted during the remount; both are
                 * dropped below. Count them, so the gap the failure leaves in
                 * the recording is visible in SdDroppedBytes. The pending
                 * write may have partly landed before it failed, so this is
                 * an upper bound. */
                const bool resumedAfterError = gSDCardData.resumingAfterError;
                gSDCardData.partOpenedByRecovery = resumedAfterError;
                if (resumedAfterError) {
                    gSDCardData.resumingAfterError = false;
                    size_t stranded;
                    SD_TakeMutexDebug(gSDCardData.wMutex, "resume_count_stranded");
                    stranded = (gSDCardData.sdCardWritePending ?
                                gSDCardData.writeBufferLength : 0u) +
                               CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf);
                    xSemaphoreGive(gSDCardData.wMutex);
                    if (stranded > 0u) {
                        Streaming_ReportSdDiscard(stranded);
                    }
                }
                if (!gSdRotating) {
                    /* #757: reset the buffer's BOOKKEEPING, not its bytes.
                     *
                     * Neither zero was load-bearing: nothing reads either
                     * buffer past a length that is reset alongside it.
                     * CircularBuf_Reset already makes the circular buffer
                     * logically empty (head, tail, count) and no reader looks
                     * beyond count; the write buffer is only ever emitted as
                     * its first writeBufferLength bytes, reset a few lines
                     * below -- and the comment there records that the "junk
                     * bytes in the new file" bug was fixed by resetting
                     * sdCardWritePending/writeBufferLength, NOT by a memset.
                     *
                     * The cost was real: writeBuffer is the COHERENT (KSEG1,
                     * uncached) DMA buffer, ~78 KB when SD is the active
                     * interface, so this was an uncached write of every byte
                     * with no cache-line benefit -- inside the very window
                     * this issue is about. Measured ~4% of the loss on its
                     * own.
                     *
                     * The mutex is still taken: CircularBuf_Reset mutates
                     * state the streaming task reads. */
                    SD_TakeMutexDebug(gSDCardData.wMutex, "open_file_clear_buffer");
                    CircularBuf_Reset(&gSDCardData.wCirbuf);
                    sd_NoteRingDrained(false);   /* #1621 */
                    xSemaphoreGive(gSDCardData.wMutex);
                }

                // Reset write pipeline state for clean start.
                // Without this, a stale sdCardWritePending=1 from a previous
                // session causes the zeroed writeBuffer to be written to the
                // new file (producing junk bytes before real data).
                gSDCardData.sdCardWritePending = 0;
                gSDCardData.writeBufferLength = 0;
                gSDCardData.sdCardWriteBufferOffset = 0;

                /* ⛔ #1124 r18: EVERY truncating open invalidates ITS OWN target's
                 * manifest -- no first-open gate. The open below is FA_CREATE_ALWAYS,
                 * so it destroys whatever this name held, and from that instant any
                 * manifest describing it is wrong. Rotation reaches this same line,
                 * and its existing-target search can land on a previous session's
                 * first file, which has a manifest of its own; r17's "first open
                 * only" gate was a proxy that missed exactly that case.
                 *
                 * ⛔ AND A FAILED INVALIDATION REFUSES THE TRUNCATION. Leaving the
                 * handle INVALID routes this into the existing failed-open arm below,
                 * which also abandons the rotation window (#757) -- one refusal path
                 * rather than a second one written here. The generic "Failed to open"
                 * line fires too, and that is accurate: we did not open the file. */
                if (defaultNameRefused
                        || !sd_TargetSafeToOpenForWrite(gSDCardData.filePath)) {
                    /* #1366: the walk's reason, written last so nothing on the
                     * way here could overwrite it. */
                    if (defaultNameRefused) {
                        gSDCardData.writeRefuseReason = defaultNameRefuseReason;
                    }
                    /* ⛔ #1124 L=C: A POLICY REFUSAL IS TERMINAL, NOT
                     * TRANSIENT, AND MUST END THE SESSION.
                     *
                     * Leaving the handle INVALID alone routes this into the
                     * generic failed-open arm below, which is built for a
                     * TRANSIENT I/O error: it goes to ERROR, which unmounts
                     * and re-INITs with `mode` still WRITE, so the session
                     * re-arms and re-enters OPEN_FILE. For an I/O glitch that
                     * retry is right. For "the file exists and you did not ask
                     * to overwrite it" it can NEVER succeed, and the cost is
                     * not just a log loop:
                     * sd_card_manager_IsBusyLocked() tests `mode !=
                     * MODE_NONE` FIRST, so IsBusy() stays true for ever and
                     * every SD command is refused -- including the SD:DELete
                     * that would remove the file and the SD:FILE that would
                     * grant the opt-in. The refusal would wedge the card
                     * against its own remedy.
                     *
                     * So clear `mode` the way the #498 disk-full refusal does
                     * a few hundred lines up: that makes `openAborted` true in
                     * the #782 check below, which routes into the existing
                     * DEINIT teardown and breaks before the retry arm. One
                     * refusal path, reusing the teardown SCPI itself uses,
                     * rather than a second one written here.
                     *
                     * A blind 32-bit store needs no critical section on
                     * PIC32MZ (the read-decide-write below has one because it
                     * spans two variables). The reason reached the user before
                     * this point: the gate logged it with the [SD1124] tag,
                     * and writeRefuseReason carries it to
                     * SYSTem:STORage:SD:INFO?. */
                    gSDCardData.lastOperationSuccess = false;
                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                    gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
                } else {
                    // Use WRITE_PLUS to create/truncate file (overwrite mode)
                    gSDCardData.fileHandle = SYS_FS_FileOpen(gSDCardData.filePath,
                            (SYS_FS_FILE_OPEN_WRITE_PLUS));
                }

                /* #1437: SYST:STOR:SD:FAILNext 4 -- see gFailNextHoldRotationOpen.
                 * Only a ROTATION open that succeeded consumes the arm: the
                 * session's first open is not the case under test, and an
                 * invalid handle takes the failed-open path below unchanged. */
                bool holdThisOpen = false;
                if (gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID) {
                    taskENTER_CRITICAL();
                    if (gFailNextHoldRotationOpen && gSdRotating) {
                        gFailNextHoldRotationOpen = false;
                        holdThisOpen = true;
                    }
                    taskEXIT_CRITICAL();
                }
                if (holdThisOpen) {
                    LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext 4 consumed - "
                          "rotation open held up to %u ms. NOT a card fault.",
                          (unsigned)SD_FAILNEXT_ROTATION_HOLD_MS);
                    const TickType_t holdStart = xTaskGetTickCount();
                    /* mode is a 32-bit aligned field: one plain read is
                     * atomic, and the #782 check below re-reads it under its
                     * critical section, so nothing is decided here. */
                    while (((xTaskGetTickCount() - holdStart)
                            < pdMS_TO_TICKS(SD_FAILNEXT_ROTATION_HOLD_MS))
                           && (gpSDCardSettings->mode
                               == SD_CARD_MANAGER_MODE_WRITE)) {
                        vTaskDelay(pdMS_TO_TICKS(SD_FAILNEXT_ROTATION_POLL_MS));
                    }
                    /* log_budget: max=8 -- "timeout" or "teardown" */
                    LOG_E("[SD] TEST HOOK FAILNext 4 hold ended after %lu ms "
                          "(%s)", (unsigned long)pdTICKS_TO_MS(
                                  xTaskGetTickCount() - holdStart),
                          (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE)
                          ? "timeout" : "teardown");
                }

                /* #782: a teardown may have landed while this open was in
                 * flight. SCPI (pri 7) preempts this task (pri 5), and
                 * sd_card_manager_UpdateSettings() tears the session down by
                 * clearing mode and forcing currentProcessState = DEINIT. An
                 * unconditional assignment here overwrites that DEINIT, and
                 * the session is then stranded in WRITE_TO_FILE with
                 * mode == NONE: nothing re-arms a write, so IsBusy() stays
                 * true and every SD command is refused until something
                 * re-initialises the manager. Rotation made this likely
                 * because it re-enters OPEN_FILE roughly every MAXSize bytes.
                 * Re-check the mode we were dispatched on and honour the
                 * teardown instead of clobbering it.
                 *
                 * The check and the state write must be ONE atomic step. A
                 * plain "if (mode != WRITE) ... else state = WRITE_TO_FILE"
                 * only narrows the window: SCPI can still land between the
                 * comparison and the assignment, and the assignment then
                 * clobbers the DEINIT exactly as before. Both operands are
                 * 32-bit and individually atomic on PIC32MZ, but this is a
                 * read-decide-write across two variables, which is the case
                 * the project's atomicity rules reserve a critical section
                 * for. It spans one compare and one store; the file close and
                 * the log stay outside it. */
                bool openAborted;
                taskENTER_CRITICAL();
                openAborted = (gpSDCardSettings->mode
                               != SD_CARD_MANAGER_MODE_WRITE);
                gSDCardData.currentProcessState = openAborted
                        ? SD_CARD_MANAGER_PROCESS_STATE_DEINIT
                        : SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE;
                /* #757: close the window in the SAME critical section that
                 * opens WRITE_TO_FILE, so the handoff is atomic.
                 *
                 * Clearing it any earlier reopens this issue in miniature.
                 * Between a clear and the state assignment, gSdRotating is
                 * false while currentProcessState is still OPEN_FILE, so
                 * IsWriteReady() is false too and IsBufferAccepting() returns
                 * FALSE -- the encoder (pri 6) preempts this task (pri 5)
                 * right there and its packets are discarded. That gap was
                 * measurable: it is where the last few stray SdDroppedBytes in
                 * an otherwise clean rotation run came from.
                 *
                 * Only the success arm clears. On abort the flag stays set
                 * until sd_AbandonRotationWindow() below clears it AND
                 * accounts for what was buffered -- clearing it here would
                 * silently strand those bytes instead. */
                /* #824: latch whether THIS open must carry the streaming
                 * header, in the same critical section that clears the
                 * rotation flag -- the header write below needs the answer and
                 * the flag is gone by then. Both halves are load-bearing:
                 * gSdRotating excludes the session's first file, and
                 * gWriteSessionIsStreamingLog excludes a NON-streaming write
                 * session entirely, rotations included (see its definition). */
                /* #1031: a file opened to continue a session after a write
                 * failure needs the header too -- the encoder sent it once, at
                 * session start, so without this the part cannot be decoded on
                 * its own. That includes a resumed FIRST file, whose inline
                 * header went out in the very write that failed (#1224 audit
                 * r3). The cache is current: a resume only follows an issued
                 * write (sessionWriteIssued), and data exists only once the
                 * encoder has run and rebuilt it -- so the previous session's
                 * header cannot land here (#1224 audit r2). */
                /* #1437: on the abort path the live latch has already been
                 * cleared by the teardown that caused the abort, so "was this
                 * session a streaming log" is the latch OR what the teardown
                 * recorded when it cleared it (gStreamingLogAtTeardown). The
                 * path that is not aborting reads exactly what it always did. */
                bool openNeedsStreamHeader = (gSdRotating || resumedAfterError)
                        && (openAborted
                            ? (gWriteSessionIsStreamingLog
                               || gStreamingLogAtTeardown)
                            : gWriteSessionIsStreamingLog);
                /* #1124 r11: and snapshot the latch ON ITS OWN, for the #924
                 * manifest gate further down.
                 *
                 * It cannot read the global there. SCPI runs at priority 7 and
                 * this task at 5, so a SYST:STR:STOP arriving after this
                 * critical section reaches sd_UpdateSettingsImpl's teardown
                 * branch and clears gWriteSessionIsStreamingLog -- and the
                 * manifest gate is ~200 lines below us, on the far side of the
                 * header SYS_FS_FileWrite. A session that opened its first
                 * stream file and wrote its header would then get NO manifest,
                 * because the answer changed between the open and the gate.
                 *
                 * openAborted already covers a STOP that lands BEFORE this
                 * section: the open is abandoned to DEINIT and must not
                 * produce a manifest (it would also burn manifestOpenAttempted
                 * on a file with no content). This snapshot covers the window
                 * AFTER it, which is the half nothing was holding. Same reason
                 * openNeedsStreamHeader above is a snapshot and not a live
                 * read; the manifest gate simply had not followed suit. */
                bool openIsStreamingLog = gWriteSessionIsStreamingLog;
                if (!openAborted) {
                    gSdRotating = false;
                }
                taskEXIT_CRITICAL();

                if (openAborted
                        && (gSDCardData.fileHandle == SYS_FS_HANDLE_INVALID)) {
                    /* #1437: this arm is now for an abort with NO file: the
                     * #1124 policy refusal, or a teardown during an open that
                     * failed. An abort whose open SUCCEEDED is handled below
                     * it, and keeps the buffered bytes for the file it has.
                     *
                     * Deliberately do NOT close here. DEINIT -> UNMOUNT_DISK
                     * runs next and is the single owner of closing this
                     * handle: it drains, closes, and invalidates in one
                     * place. Closing here meant reasoning about UNMOUNT's
                     * gate (it skips its whole block when the handle is
                     * already INVALID), which is what produced two separate
                     * defects in review -- a discarded close result, then an
                     * invalidation that suppressed UNMOUNT's retry.
                     *
                     * Note this is about single ownership, not data
                     * recovery.
                     *
                     * #757 CHANGED THE SECOND HALF OF THAT REASONING. This
                     * comment used to say nothing could be pending, because
                     * the abort path never sets WRITE_TO_FILE so
                     * IsWriteReady() stays false and the streaming task
                     * cannot have written. That is no longer true: across a
                     * rotation the encoder writes on IsBufferAccepting(),
                     * which IS true during the open, so the buffer can hold
                     * the new file's header and some samples by the time we
                     * get here.
                     *
                     * On THIS arm those bytes are unrecoverable -- the session
                     * is being torn down and there is no handle to write them
                     * to -- but they must not vanish silently. Count them as SD drops so
                     * they appear in SdDroppedBytes like any other SD loss,
                     * and reset the buffer so the next session starts clean
                     * rather than inheriting a partial file's header. */
                    sd_AbandonRotationWindow("session torn down mid-open");
                    /* #924 (post-merge audit, defect 3): gSDCardData.filePath
                     * ALREADY names this new file -- generateFilename() set
                     * it above, before the abort was even detected -- but
                     * currentFileBytes/fileCrcRunning still describe the file
                     * this rotation was retiring, because the reset that
                     * normally pairs with a fresh open (below, in the
                     * non-aborted arm) is never reached on this path: it sits
                     * after the `break` two lines down.
                     *
                     * UNMOUNT_DISK closes gSDCardData.fileHandle and appends a
                     * manifest line for it UNCONDITIONALLY (see the #924
                     * block there), using whatever currentFileBytes/
                     * fileCrcRunning hold at that point. Left stale, that line
                     * would name the NEW, just-truncated (and, since
                     * WRITE_TO_FILE never runs for it, genuinely empty) file
                     * while carrying the OLD file's byte count and CRC -- a
                     * record that is wrong, not just incomplete: a consumer
                     * that trusts it would checksum-verify this file against a
                     * CRC that was never its own.
                     *
                     * Reset here, through the SAME helper the success arm
                     * uses below, so the line UNMOUNT_DISK writes describes
                     * the file that actually exists on the card: 0 bytes, the
                     * CRC of nothing. That is the true state of a file that
                     * was opened (truncating whatever was there) and then
                     * never written to before the session was torn down --
                     * not a placeholder standing in for missing data. */
                    SdManifest_FreshFileAccounting(&gSDCardData.currentFileBytes,
                                                   &gSDCardData.fileCrcRunning,
                                                   &gSDCardData.fileRecordIsPrefix);
                    LOG_I("[SD] open aborted: session torn down mid-open "
                          "(mode=%s)", sd_card_manager_GetModeName());
                    break;
                }

                if (openAborted) {
                    /* #1437: a teardown landed while this open was in flight,
                     * and the open SUCCEEDED. The file exists and its handle
                     * is valid, and DEINIT -> UNMOUNT_DISK, which runs next,
                     * drains wCirbuf into that handle and closes it with its
                     * manifest line. So the bytes the encoder buffered during
                     * the rotation window are NOT unrecoverable here, and
                     * discarding them (what this path used to do) left a
                     * 0-byte part and counted the tail as SD loss.
                     *
                     * Close the rotation window WITHOUT resetting the buffer,
                     * then fall through to the success arm's own steps --
                     * fresh per-file accounting and the stream header -- so the
                     * part UNMOUNT finishes starts with its header and carries
                     * an exact record. currentProcessState is DEINIT, set by
                     * the critical section above, so IsWriteReady() stays
                     * false and the only writer of this handle is this task. */
                    sd_EndRotationWindowKeepingBuffer();
                }

                /* State is already WRITE_TO_FILE from the block above (or
                 * DEINIT on the #1437 abort path), so nothing but THIS task
                 * writes this handle: WRITE_TO_FILE and UNMOUNT_DISK both run
                 * here, and the header written below is guaranteed to be the
                 * file's first bytes. */
                gSDCardData.totalBytesFlushPending = 0;
                gSDCardData.fileUnsyncedBytes = 0u;    /* #1445 */
                gSDCardData.fileSyncFailed = false;
                /* #924: arm this file's byte counter and running CRC in the
                 * same breath, through SdManifest_FreshFileAccounting (also
                 * called from the openAborted arm above -- see its own
                 * comment there for defect 3, the case this pairing exists to
                 * cover). The two fields describe the same bytes and are
                 * reset by the same event -- a NEW file -- so a later edit
                 * cannot move one without seeing the other. This runs for the
                 * session's first open and for every rotation open alike,
                 * which is exactly right: each file's CRC covers that file
                 * and nothing before it. */
                SdManifest_FreshFileAccounting(&gSDCardData.currentFileBytes,
                                               &gSDCardData.fileCrcRunning,
                                               &gSDCardData.fileRecordIsPrefix);
                gSDCardData.lastFlushMillis = pdTICKS_TO_MS(xTaskGetTickCount());

                if (gSDCardData.fileHandle == SYS_FS_HANDLE_INVALID) {
                    /* Could not open the file. Error out*/
                    /* #757: nothing will ever drain what the encoder buffered
                     * during this open, so account for it instead of leaving
                     * it to be silently overwritten by the next session. */
                    sd_AbandonRotationWindow("file open failed");
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                    LOG_E("[%s:%d]Failed to open SD Card file for writing: '%s'", __FILE__, __LINE__, gSDCardData.filePath);
                } else {
                    /* #824: write this file's self-describing header HERE,
                     * straight into the handle, instead of pushing it through
                     * the circular buffer from the streaming task.
                     *
                     * That indirection is what made rotation lossy. The header
                     * had to be at byte 0, so the rotation had to hand the
                     * encoder an EMPTY buffer -- and emptying it destroyed the
                     * ~3.6 KB the encoder had appended during the bounded
                     * pre-close drain (#822/#823). Writing it from the owning
                     * task removes the constraint rather than working around
                     * it: byte 0 is guaranteed by call order, so the buffer is
                     * left alone and its contents become this file's first
                     * data rows.
                     *
                     * ONLY FOR A ROTATION OF A STREAMING LOG, and that
                     * narrowness is doing three jobs at once (#824 audit
                     * rounds 2-3 and 5):
                     *   - the session's FIRST file is excluded, which is what
                     *     the old gSdFileWasReady latch produced: it was
                     *     initialised from IsWriteReady(), already true
                     *     because SCPI_StartStreaming waits for it, so the
                     *     SD-only header block never fired for file 1. Under
                     *     CSV/JSON the encoder's inline header lands there
                     *     instead; under protobuf the streaming task writes
                     *     file 1's sd_metadata ahead of its first data (#1177).
                     *   - and a NON-STREAMING write session is excluded by
                     *     the second half of the predicate, because this state
                     *     also serves SYST:STOR:SD:BENCHmark. An unconditional
                     *     fetch here prepended the last protobuf stream's
                     *     still-valid sd_metadata to the benchmark's output
                     *     file. The rotation test alone does NOT cover that
                     *     case -- it excludes the benchmark's first open and
                     *     nothing else, and the benchmark rotates through this
                     *     same path (#824 audit round 5).
                     *   - and it is why the cache can be cleared at session
                     *     START rather than at stop: a rotation cannot happen
                     *     before the encoder has run, so the live session has
                     *     always rebuilt it in time.
                     *
                     * A short or failed write is logged, not retried, and
                     * the session continues. FatFs returns short only on a
                     * disk error or a full volume, neither of which another
                     * immediate attempt fixes, and a retry loop here would
                     * block the SD task inside the rotation window that #757
                     * exists to keep short. The consequence is a file with an
                     * incomplete header rather than a dead session -- and
                     * currentFileBytes takes what actually landed, so the
                     * split threshold stays honest either way. */
                    const uint8_t* hdr = NULL;
                    size_t hdrLen = openNeedsStreamHeader
                                  ? Streaming_GetSdFileHeader(&hdr) : 0u;
                    if (hdrLen > 0u && hdr != NULL) {
                        TickType_t hdrStart = xTaskGetTickCount();
                        int hdrWritten = (int)SYS_FS_FileWrite(
                                gSDCardData.fileHandle, (const void*)hdr,
                                hdrLen);
                        SD_CheckFsOpDuration(hdrStart, "FileWrite(header)",
                                             hdrWritten);
                        if (hdrWritten < 0 || (size_t)hdrWritten != hdrLen) {
                            LOG_E("[SD] header write short: expected=%u "
                                  "written=%d ('%s')", (unsigned)hdrLen,
                                  hdrWritten, gSDCardData.filePath);
                        }
                        if (hdrWritten < 0) {
                            /* ⛔ #1124 r12 review leg: mark the record a
                             * PREFIX, because on an ERROR the committed count
                             * is destroyed before we can see it. Harmony's
                             * SYS_FS_FileWrite overwrites FatFs's partial `*bw`
                             * with 0xFFFFFFFF on any error (sys_fs.c) even
                             * though f_write accumulates it and keeps it across
                             * ABORT (ff.c) -- so bytes MAY be on the card that
                             * neither currentFileBytes nor fileCrcRunning below
                             * can account for, since the `hdrWritten > 0` arm
                             * does not run.
                             *
                             * Without this the manifest line for this file
                             * carries NO marker, which asserts the CRC covers
                             * the file exactly -- while the file may begin with
                             * unknown bytes the CRC never saw. ",PARTIAL" says
                             * precisely the true thing instead: the CRC is of
                             * the first `bytes` bytes and the file may be
                             * longer. This is the identical argument SdManifest.h
                             * already makes for the DATA write path; the header
                             * was the one write that never applied it, because
                             * it is the only stream-file byte range that does
                             * not pass through SDCardWrite().
                             *
                             * The clean short-write arm (0 <= hdrWritten <
                             * hdrLen) deliberately does NOT set this: there the
                             * reported count is trustworthy, the fold below
                             * covers exactly those bytes, and the record is
                             * genuinely exact. Marking it too would spend the
                             * marker's meaning on a case that does not need it.
                             *
                             * Safe to set here: the success arm's
                             * SdManifest_FreshFileAccounting() runs EARLIER in
                             * this same block, so nothing clears it afterwards,
                             * and it is reset per file rather than per session. */
                            gSDCardData.fileRecordIsPrefix = true;
                        }
                        if (hdrWritten > 0) {
                            gSDCardData.currentFileBytes += (uint32_t)hdrWritten;
                            sd_NoteStreamWrite((uint32_t)hdrWritten);   /* #1445 */
                            /* #924: the header is the only stream-file byte
                             * range that does NOT pass through SDCardWrite(),
                             * so it folds here -- beside the counter it
                             * already increments, for the same reason. A short
                             * header write folds what landed, so the CRC keeps
                             * describing the file that exists rather than the
                             * one intended. */
                            gSDCardData.fileCrcRunning = CRC32_Update(
                                    gSDCardData.fileCrcRunning, hdr,
                                    (size_t)hdrWritten);
                        }
                    }

                    /* #924: open the SESSION's integrity manifest, once.
                     *
                     * AT THE SESSION'S FIRST STREAM FILE, not at every open:
                     * manifestOpenAttempted is set before the attempt, so a
                     * create that FAILS is not retried at the next rotation.
                     * That is the property that keeps the added f_open(CREATE)
                     * count at exactly one per session, which is what makes
                     * this design safe where a per-file .crc32 sidecar is not
                     * (FatFs create is O(directory size) -- #689).
                     *
                     * AFTER the data file is open and its header written, so
                     * nothing about the manifest can delay or perturb the
                     * file the session is actually logging to.
                     *
                     * openIsStreamingLog, NOT the gWriteSessionIsStreamingLog
                     * global and NOT openNeedsStreamHeader:
                     *
                     *   - the global is stale by the time we get here. A STOP
                     *     between the #782 critical section and this line
                     *     clears it, and a session that did open its first
                     *     stream file would silently get no manifest (#1124
                     *     r11). openIsStreamingLog is that global captured in
                     *     the same critical section that decided openAborted,
                     *     so the gate answers the question as it stood when
                     *     this open was dispatched.
                     *   - openNeedsStreamHeader is ALSO gated on gSdRotating,
                     *     which is false for the session's first file -- the
                     *     very open this runs at -- so it is the wrong
                     *     snapshot, which is why a second one exists.
                     *
                     * The latch alone is the right question here ("is this
                     * write session a streaming log?"), and it is what keeps
                     * SYST:STOR:SD:BENCHmark, which shares this whole state,
                     * from producing a manifest (#824 audit round 5's case, in
                     * its #924 shape) -- a benchmark arms via the plain-write
                     * wrapper, so the latch is false at arm time and the
                     * snapshot carries that false forward unchanged. */
                    /* #1437: not on the abort path. A rotation's manifest is
                     * already open, so UNMOUNT_DISK records this part there;
                     * creating or resuming one now, during a teardown, is new
                     * work that this change does not take on. */
                    if (openAborted) {
                        /* nothing: see above */
                    } else if (openIsStreamingLog
                        && !gSDCardData.manifestOpenAttempted) {
                        gSDCardData.manifestOpenAttempted = true;
                        sd_OpenSessionManifest();
                    } else if (gSDCardData.manifestResumePending
                               && openIsStreamingLog) {
                        /* #1124 r40 finding 1: the continuation of a session
                         * whose manifest recovery closed. Once, like the
                         * create: a failed reopen is not retried per part. */
                        gSDCardData.manifestResumePending = false;
                        sd_ResumeSessionManifest();
                    }
                }
            } else if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_READ ||
                       gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_COMPUTE_CRC) {
                // READ/CRC: construct filename directly from settings (no splitting).
                // #724: open the transient operand (opFile), not the logging target.
                /* #1387: from the card root when the operand was "/<path>". */
                (void)sd_OperandPath(gSDCardData.filePath,
                        SD_CARD_MANAGER_FILE_PATH_LEN_MAX, gpSDCardSettings);
                LOG_D("[SD] Opening file for read: '%s'\r\n", gSDCardData.filePath);

                gSDCardData.fileHandle = SYS_FS_FileOpen(gSDCardData.filePath,
                        (SYS_FS_FILE_OPEN_READ));
                /* #914: read the FS error HERE, immediately, before anything
                 * else can run a filesystem operation. SYS_FS_Error() returns
                 * sys_fs.c's file-scope `errorValue` -- one global written from
                 * every FS call in the system -- and the failure path below
                 * calls sd_card_manager_DataReadyCB, which yields
                 * (vTaskDelay(1) on a partial write and on every retry, up to
                 * USB_TRANSFER_MAX_RETRIES on a stalled peer). Reading it after
                 * that can report another task's fault as this open's: worse
                 * than no code at all, because it looks authoritative. Same
                 * rule the SYS_FS_DirectoryMake branch above already states.
                 * Conditional so a successful open costs nothing. */
                const SYS_FS_ERROR openFsError =
                        (gSDCardData.fileHandle == SYS_FS_HANDLE_INVALID)
                        ? SYS_FS_Error() : SYS_FS_ERROR_OK;
                if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_COMPUTE_CRC) {
                    /* #306: invalidate prior result, arm the accumulator */
                    taskENTER_CRITICAL();
                    gSDCardData.crcResultValid = false;
                    taskEXIT_CRITICAL();
                    gSDCardData.crcRunning = CRC32_Init();
                    gSDCardData.crcLength = 0;
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_COMPUTE_CRC;
                } else {
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_READ_FROM_FILE;
                    /* fw#1265: a tagged GET frames the size measured here. */
                    if (gpSDCardSettings->opGetTagValid) {
                        gSdGetDeclared =
                                (gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID)
                                ? (int32_t) SYS_FS_FileSize(gSDCardData.fileHandle)
                                : -1;
                    }
                }

                if (gSDCardData.fileHandle == SYS_FS_HANDLE_INVALID) {
                    /* Could not open the file. Error out*/
                    /* #306 fix (wedge): reset mode so this op is terminal.
                     * This branch is shared by READ and COMPUTE_CRC; on a
                     * missing/unopenable file the INIT guard
                     * ((enable || GET_SPACE) && mode != NONE) would otherwise
                     * re-arm the op every ERROR->UNMOUNT->INIT cycle, wedging
                     * the SD subsystem (IsBusy() stuck true) until reboot.
                     * Mirrors the CRC read-error terminal path. Fixes the
                     * SYST:STOR:SD:CRC "missing" wedge and the pre-existing
                     * latent SD:GET open-fail wedge. */
                    /* #703: for a READ (SD:GET) the host is blocked waiting for
                     * the file bytes + a terminator; without one it hangs on a
                     * missing/unopenable file. (CRC has no streamed terminator
                     * — its result is queried via SD:CRC? — so only send one
                     * for READ.)
                     *
                     * #914: that terminator STAYS __END_OF_FILE__. What #914
                     * adds is the deferred SCPI error below, which is where
                     * this project puts errors ("All errors go through the
                     * error logging function and are never sent out in the
                     * stream", CLAUDE.md Standing Rules).
                     *
                     * ⚠ That rule is satisfied by the DRAIN BEING QUEUE-ONLY,
                     * which it was not when first written: the push emitted
                     * "**ERROR:" through the transport callback, so this
                     * comment cited the rule while the code broke it one
                     * command later (audit HIGH, both legs). The invariant is
                     * load-bearing, not stylistic -- see
                     * SCPI_DrainDeferredSdError in SCPIInterface.c before
                     * changing how the error is pushed.
                     *
                     * An earlier revision of this fix sent __TRANSFER_ERROR__
                     * here so an open failure and a mid-transfer read error
                     * would share one wire vocabulary. That is wrong for THIS
                     * call site, for three reasons:
                     *
                     * 1. It converts a wrong answer into a HANG for every
                     *    Python client. daqifi-python-core contains no
                     *    "__TRANSFER_ERROR__" literal anywhere: device.py's
                     *    sd_get_file() / sd_get_file_binary() and sdcard.py's
                     *    SdCardFileReceiver.receive() each block scanning for
                     *    __END_OF_FILE__ alone, so the other marker unblocks
                     *    nothing -- 30 s for the first two, 30 MINUTES for the
                     *    receiver. Before #914 this path already sent a
                     *    terminator all of them recognise. Replacing it breaks
                     *    the very property #914 is for ("the host is not left
                     *    waiting"). The mid-transfer site is NOT in that
                     *    position: its only alternatives are silence or a lie,
                     *    so its marker stays.
                     * 2. Nothing has been sent yet. The mid-transfer marker
                     *    exists because a plain EOF AFTER partial data makes a
                     *    truncated file look complete. Here the reply is zero
                     *    bytes long: there is no tail to lose.
                     * 3. It is the wrong channel, and it carries less. The
                     *    marker is framing; the deferred error below separates
                     *    a bad name (-256/-257) from unusable storage (-250),
                     *    which no second marker could express.
                     *
                     * So the wire for an open failure is byte-for-byte what it
                     * was before #914 -- one bare __END_OF_FILE__, no content
                     * -- and the #747 ambiguity ("empty file, or no file?") is
                     * closed one layer up: the owning transport announces
                     * `**ERROR: -256, "File name not found"` unprompted at its
                     * next command boundary (SCPI_DrainDeferredSdError,
                     * SCPIInterface.c), where pre-#914 firmware left SYST:ERR?
                     * reading 0,"No error". A zero-length reply is not silent
                     * on the wire either, to a client that knows the listed
                     * size: daqifi-core's SdCardFileReceiver throws
                     * SdCardEmptyTransferException on an EOF with no preceding
                     * bytes unless the listing says the file really is empty.
                     *
                     * Do NOT "fix" this by sending BOTH markers. A receiver
                     * that scans for both stops at the FIRST one and does not
                     * consume the rest (daqifi-core returns or throws the
                     * moment FindTerminalMarker hits), so the second marker is
                     * either left in the transport to corrupt the NEXT reply or
                     * silently dropped, depending on how the two writes land in
                     * the peer's read chunks -- nondeterministic corruption.
                     * And EOF first is worse still: earliest-match then reports
                     * a clean empty transfer, and #747 is back. */

                    /* #914: name the exact FS error in the log, and do it
                     * BEFORE the marker goes out. The SCPI code below now
                     * separates "the name is not there" from "the storage is
                     * not usable", but only the log separates NOT_READY from
                     * NO_FILESYSTEM from TOO_MANY_OPEN_FILES inside that second
                     * class -- and a transport stalling on its full retry
                     * budget must not delay the diagnosis. */
                    LOG_E("[%s:%d]Failed to open SD Card file for reading: '%s' (fs err=%d)",
                          __FILE__, __LINE__, gSDCardData.filePath, (int)openFsError);

                    /* #914 / #1474: latch, then terminate the GET. */
                    sd_get_fail_before_open(SdAsyncErrorForFsError(openFsError));
                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                }
            } else if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_LIST_DIRECTORY) {
                // LIST mode doesn't need to open a file, just list the directory
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_LIST_DIR;
            } else if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_DELETE_FILE) {
                // DELETE mode - construct file path and delete the specified file
                // Initialize to false to prevent reading stale success from previous operation
                gSDCardData.lastOperationSuccess = false;
                /* #1124: this inline strip was the ONLY one in the file, and it
                 * was correct the whole time -- it just propagated to nothing.
                 * That is the empirical case against fixing each construction
                 * site on its own, and the reason it is now one accessor. */
                // #724: delete the transient operand (opFile), not the logging target.
                // #1387: from the card root when the operand was "/<path>".
                int pathLen = sd_OperandPath(gSDCardData.filePath,
                        SD_CARD_MANAGER_FILE_PATH_LEN_MAX, gpSDCardSettings);

                // Validate path was not truncated
                if (pathLen < 0 || pathLen >= (int)SD_CARD_MANAGER_FILE_PATH_LEN_MAX) {
                    LOG_E("[SD] Delete path too long (need %d, max %d)\r\n", pathLen, SD_CARD_MANAGER_FILE_PATH_LEN_MAX - 1);
                    gSDCardData.lastOperationSuccess = false;
                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
                    sd_OpSignalComplete(SD_CARD_MANAGER_MODE_DELETE_FILE);
                    break;
                }

                // Reject path traversal attempts (e.g., "../" or "/..")
                if (strstr(gSDCardData.filePath, "..") != NULL) {
                    LOG_E("[SD] Delete path rejected (traversal attempt): '%s'\r\n", gSDCardData.filePath);
                    gSDCardData.lastOperationSuccess = false;
                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
                    sd_OpSignalComplete(SD_CARD_MANAGER_MODE_DELETE_FILE);
                    break;
                }

                LOG_D("[SD] Preparing to delete file: '%s'\r\n", gSDCardData.filePath);
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_DELETE_FILE;
            } else if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_FORMAT) {
                // FORMAT mode - erase all files on SD card
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_FORMAT;
            } else if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_NONE) {
                gSDCardData.fileHandle = SYS_FS_FileOpen(gSDCardData.filePath,
                        (SYS_FS_FILE_OPEN_READ));
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;

                if (gSDCardData.fileHandle == SYS_FS_HANDLE_INVALID) {
                    /* Could not open the file. Error out*/
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                    LOG_E("[%s:%d]Failed to open SD Card file: '%s'", __FILE__, __LINE__, gSDCardData.filePath);
                }
            }
            break;
        case SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE:
        {
            /* #782: this state had no exit for a cleared mode. Its only
             * transition to IDLE is the split-limit path below, which needs
             * writes that will never arrive once the session is torn down --
             * so a teardown that landed here left the manager busy forever,
             * refusing every SD command until something re-initialised it.
             *
             * The guard in OPEN_FILE should keep us out of that window, but
             * this is the state that has to be survivable: it is reachable
             * from any future caller that clears the mode, and being wrong
             * here is permanent rather than momentary.
             *
             * Route to DEINIT (-> UNMOUNT_DISK) rather than draining here:
             * that path already flushes the pending write buffer AND the
             * circular buffer before closing the file, without the
             * sector-alignment the steady-state loop uses, which is exactly
             * what a stop needs to avoid truncating a sub-sector tail. */
            if (gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_WRITE) {
                LOG_I("[SD] write session ended (mode=%s) - finalising",
                      sd_card_manager_GetModeName());
                gSDCardData.currentProcessState =
                        SD_CARD_MANAGER_PROCESS_STATE_DEINIT;
                break;
            }

            /* #1167: refresh the free-space reading about once a second.
             * RAM only, and nothing when the count is not valid. */
            {
                TickType_t nowTick = xTaskGetTickCount();
                if ((TickType_t)(nowTick - gSdFreePollTick)
                        >= pdMS_TO_TICKS(SD_FREE_REFRESH_MS)) {
                    gSdFreePollTick = nowTick;
                    sd_FreePublishCached();
                }
            }

            /* If read was success, try writing to the new file */
            int writeLen = -2;
            
            // Process multiple chunks per cycle for better throughput
            int chunksProcessed = 0;
            
            while (chunksProcessed < SD_CARD_MANAGER_MAX_CHUNKS_PER_CYCLE) {
                SD_TakeMutexDebug(gSDCardData.wMutex, "write_loop_check");
                uint32_t availBytes = CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf);
                if (availBytes >= SD_SECTOR_SIZE_BYTES
                        && gSDCardData.sdCardWritePending != 1) {
                    /* #738: bound by the buffer we ACTUALLY have, not the
                     * compile-time maximum. writeBufferSize is the runtime
                     * size auto-balance assigned (SD_CARD_MANAGER_CONF_WBUFFER_SIZE
                     * is only the 64 KB ceiling), and it collapses to the
                     * inactive-interface minimum whenever SD is not the active
                     * streaming interface. Extracting the ceiling into a
                     * smaller buffer is refused by CircularBufferToSDWrite, so
                     * the write fails and the data is dropped. Read under
                     * wMutex, which is the mutex sd_card_manager_SetWriteBuffer
                     * takes to change it. */
                    uint32_t wbufCap = gSDCardData.writeBufferSize;
                    uint32_t maxExtract = (availBytes < wbufCap) ? availBytes
                                                                 : wbufCap;
                    maxExtract = (maxExtract / SD_SECTOR_SIZE_BYTES) * SD_SECTOR_SIZE_BYTES;
                    /* Unreachable today: the branch above requires availBytes
                     * >= one sector, and writeBufferSize is floored at 512 (by
                     * PrepareStreamingBuffers, twice, and by the 64 KB init).
                     * Guarded anyway because this loop now DEPENDS on that
                     * floor, and the public setter only rejects size == 0 — a
                     * future caller passing a sub-sector size would truncate to
                     * 0 here, and extracting 0 after setting sdCardWritePending
                     * would leave the state machine waiting on a write that
                     * never had data (Qodo #748). */
                    if (maxExtract == 0) {
                        xSemaphoreGive(gSDCardData.wMutex);
                        LOG_E_ONCE(LOG_ONCE_SD_WBUF_SUBSECTOR,
                                   "[SD] write buffer below one sector - drain stalled");
                        break;
                    }
                    gSDCardData.sdCardWritePending = 1;
                    CircularBuf_ProcessBytes(&gSDCardData.wCirbuf, NULL, maxExtract, &writeLen);
                    sd_NoteRingDrained(true);   /* #1621 */
                    gSDCardData.totalBytesFlushPending += gSDCardData.writeBufferLength;
                    xSemaphoreGive(gSDCardData.wMutex);
                    chunksProcessed++;
                } else {
                    // No data available or write already pending, release mutex
                    xSemaphoreGive(gSDCardData.wMutex);
                    
                    // Note: sdCardWritePending check outside mutex is safe here because:
                    // 1. Only this task modifies sdCardWritePending
                    // 2. We're coordinating work within a single task, not between tasks
                    // If this changes in future, this will need mutex protection
                    if (gSDCardData.sdCardWritePending == 1) {
                        writeLen = SDCardWrite();
                        // Check error first: SDCardWrite returns int, but
                        // writeBufferLength is size_t (unsigned). Without this
                        // guard, -1 converts to SIZE_MAX and passes the >= check,
                        // silently discarding the data.
                        if (writeLen < 0) {
                            gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                            LOG_E("[%s:%d]Error Writing to SD Card", __FILE__, __LINE__);
                            break;
                        } else if ((size_t)writeLen >= gSDCardData.writeBufferLength) {
                            // Track bytes written for file splitting
                            gSDCardData.currentFileBytes += gSDCardData.writeBufferLength;

                            SD_TakeMutexDebug(gSDCardData.wMutex, "write_complete");
                            gSDCardData.sdCardWritePending = 0;
                            gSDCardData.writeBufferLength = 0;
                            gSDCardData.sdCardWriteBufferOffset = 0;
                            xSemaphoreGive(gSDCardData.wMutex);
                        } else if (writeLen > 0) {
                            // Partial write
                            gSDCardData.currentFileBytes += writeLen;

                            SD_TakeMutexDebug(gSDCardData.wMutex, "partial_write");
                            gSDCardData.writeBufferLength -= writeLen;
                            gSDCardData.sdCardWriteBufferOffset += writeLen;
                            xSemaphoreGive(gSDCardData.wMutex);
                            break;  // Partial write, don't process more chunks
                        } else {
                            // writeLen == 0: no progress — error out to avoid infinite retry
                            gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                            LOG_E("[%s:%d]Zero-byte write to SD Card", __FILE__, __LINE__);
                            break;
                        }
                    } else {
                        break;  // No more data to process
                    }
                }
            }

            /* #915: SNAPSHOT THE LIMIT, because this is the READ half of a
             * pair this change created. SCPI_StorageSDMaxSizeSet now writes
             * maxFileSizeBytes inside a critical section, which stops the
             * WRITE being torn -- but the field is uint64_t, so this read is
             * two 32-bit loads on PIC32MZ (docs/MCU_REFERENCE.md, "Atomicity & Concurrency
             * Rules": 64-bit always needs a critical section). The SCPI task
             * runs at priority 7 and this one at 5, so a setter landing
             * between the two loads yields a limit that was never written --
             * low half old, high half new. Protecting only the writer moves
             * the tear, it does not remove it.
             *
             * Snapshotted once and used for both the test and the log, so the
             * message cannot name a different limit from the one that fired. */
            uint64_t splitLimit;
            taskENTER_CRITICAL();
            splitLimit = gpSDCardSettings->maxFileSizeBytes;
            taskEXIT_CRITICAL();

            // Check if file size limit reached and rotation is needed
            if (gSDCardData.fileSplittingEnabled &&
                gSDCardData.currentFileBytes >= splitLimit) {
                bool rotationDrainErrorLogged = false;
                LOG_D("[SD] File size limit reached (%llu >= %llu), rotating to next file\r\n",
                     gSDCardData.currentFileBytes, splitLimit);

                // Complete any pending write from the chunk processing loop.
                // The loop can exit with sdCardWritePending=1 (4th chunk read
                // but not yet written). Flush it to the OLD file before closing.
                // Loop to handle partial writes (same logic as normal write path).
                while (gSDCardData.sdCardWritePending == 1) {
                    int pendingLen = SDCardWrite();
                    if (pendingLen < 0) {
                        LOG_E("[SD] Error flushing pending write before rotation");
                        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                        gSDCardData.sdCardWritePending = 0;
                        /* #825: same obligation as the drain loop below. This chunk was
                         * extracted from wCirbuf by the chunk loop (which exits with
                         * sdCardWritePending=1 on its 4th chunk -- see the comment above),
                         * so the bytes are already gone from the buffer. Nothing else can
                         * see them: the drain loop counts its OWN writeBufferLength, and
                         * the strand/abandon paths only count what is still in wCirbuf. */
                        Streaming_ReportSdDiscard(gSDCardData.writeBufferLength);
                        gSDCardData.writeBufferLength = 0;
                        gSDCardData.sdCardWriteBufferOffset = 0;
                        break;
                    } else if ((size_t)pendingLen >= gSDCardData.writeBufferLength) {
                        gSDCardData.currentFileBytes += gSDCardData.writeBufferLength;
                        SD_TakeMutexDebug(gSDCardData.wMutex, "rotation_pending_write");
                        gSDCardData.sdCardWritePending = 0;
                        gSDCardData.writeBufferLength = 0;
                        gSDCardData.sdCardWriteBufferOffset = 0;
                        xSemaphoreGive(gSDCardData.wMutex);
                    } else if (pendingLen > 0) {
                        // Partial write — update offset and retry
                        gSDCardData.currentFileBytes += pendingLen;
                        SD_TakeMutexDebug(gSDCardData.wMutex, "rotation_partial_write");
                        gSDCardData.writeBufferLength -= pendingLen;
                        gSDCardData.sdCardWriteBufferOffset += pendingLen;
                        xSemaphoreGive(gSDCardData.wMutex);
                    } else {
                        LOG_E("[SD] Zero-byte write during rotation flush");
                        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                        gSDCardData.sdCardWritePending = 0;
                        /* #825: same obligation as the drain loop below. This chunk was
                         * extracted from wCirbuf by the chunk loop (which exits with
                         * sdCardWritePending=1 on its 4th chunk -- see the comment above),
                         * so the bytes are already gone from the buffer. Nothing else can
                         * see them: the drain loop counts its OWN writeBufferLength, and
                         * the strand/abandon paths only count what is still in wCirbuf. */
                        Streaming_ReportSdDiscard(gSDCardData.writeBufferLength);
                        gSDCardData.writeBufferLength = 0;
                        gSDCardData.sdCardWriteBufferOffset = 0;
                        break;
                    }
                }

                // Drain circular buffer completely before rotation to prevent data loss
                SD_TakeMutexDebug(gSDCardData.wMutex, "drain_buffer_check");
                size_t bufferBytes = CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf);
                xSemaphoreGive(gSDCardData.wMutex);

                if (bufferBytes > 0) {
                    LOG_D("[SD] Draining %zu bytes from circular buffer before rotation\r\n", bufferBytes);
                    /* #822: drain the SNAPSHOT, not the live level.
                     *
                     * This loop used to run `while NumBytesAvailable() > 0`,
                     * i.e. until the buffer was empty. The streaming task keeps
                     * FILLING that buffer throughout, so above roughly
                     * 340 KB/s the drain never catches up: the loop keeps
                     * writing into the file it is trying to retire, and the
                     * rotation never completes. Measured on 11 channels at
                     * 2 kHz, one file grew to 8.7 MB against a 20,000 byte
                     * limit and only a single "size limit reached" ever
                     * appeared. Below that rate it merely overshoots -- 1.5x at
                     * 170 KB/s, 53x at 266 KB/s -- which is the same defect
                     * losing the race by less.
                     *
                     * Bytes that arrive after this point belong to the NEXT
                     * file, which is exactly the model #757 established when
                     * the rotation window began accepting encoder output for
                     * the new file. Draining the snapshot makes rotation
                     * bounded and its timing independent of throughput.
                     *
                     * `drained` counts what CircularBuf_ProcessBytes actually
                     * extracted, so a partial write cannot spin the loop. */
                    size_t drained = 0;
                    while (drained < bufferBytes
                           && gSDCardData.currentProcessState
                              != SD_CARD_MANAGER_PROCESS_STATE_ERROR
                           && CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf) > 0) {
                        int writeLen = -2;
                        SD_TakeMutexDebug(gSDCardData.wMutex, "drain_loop");
                        if (gSDCardData.sdCardWritePending != 1) {
                            gSDCardData.sdCardWritePending = 1;
                            /* #738: runtime size, not the compile-time
                             * ceiling — see the WRITE_TO_FILE extract. */
                            /* #822: cap the EXTRACTION at the snapshot too,
                             * not just the loop condition.
                             *
                             * Testing `drained < bufferBytes` before each
                             * iteration bounds how many times we extract, but
                             * not how much: ProcessBytes would take up to
                             * writeBufferSize, which is auto-balanced to ~78 KB
                             * (USB+SD) or ~124 KB (SD only). Against a snapshot
                             * of a few tens of KB a single extraction therefore
                             * swallowed the whole buffer INCLUDING bytes the
                             * producer added after the snapshot -- so the drain
                             * was still effectively unbounded in one pass, and
                             * that is where the residual file-size overshoot
                             * came from. */
                            size_t remaining = bufferBytes - drained;
                            uint32_t extractLen =
                                (remaining < (size_t)gSDCardData.writeBufferSize)
                                    ? (uint32_t)remaining
                                    : gSDCardData.writeBufferSize;
                            CircularBuf_ProcessBytes(&gSDCardData.wCirbuf, NULL,
                                extractLen, &writeLen);
                            sd_NoteRingDrained(true);   /* #1621 */
                            gSDCardData.totalBytesFlushPending += gSDCardData.writeBufferLength;
                            /* Advance by what was actually EXTRACTED, not by
                             * what the write below reports -- a partial write is
                             * retried against the same extracted chunk, and
                             * counting it there would let the loop run past the
                             * snapshot. */
                            drained += gSDCardData.writeBufferLength;
                            xSemaphoreGive(gSDCardData.wMutex);

                            // Write immediately, loop for partial writes
                            while (gSDCardData.sdCardWritePending == 1) {
                                writeLen = SDCardWrite();
                                if (writeLen < 0) {
                                    if (!rotationDrainErrorLogged) {
                                        rotationDrainErrorLogged = true;
                                        LOG_E("[SD] Error draining buffer before rotation");
                                    }
                                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                                    gSDCardData.sdCardWritePending = 0;
                                    /* #825: this chunk already left wCirbuf via CircularBuf_ProcessBytes,
                                     * so these bytes are gone whether or not they reached the card.
                                     * Count them BEFORE the length is cleared, or the loss is silent --
                                     * the same class #823 closed for the stranded remainder. */
                                    Streaming_ReportSdDiscard(gSDCardData.writeBufferLength);
                                    gSDCardData.writeBufferLength = 0;
                                    gSDCardData.sdCardWriteBufferOffset = 0;
                                    break;
                                } else if ((size_t)writeLen >= gSDCardData.writeBufferLength) {
                                    gSDCardData.currentFileBytes += gSDCardData.writeBufferLength;
                                    SD_TakeMutexDebug(gSDCardData.wMutex, "drain_complete");
                                    gSDCardData.sdCardWritePending = 0;
                                    gSDCardData.writeBufferLength = 0;
                                    gSDCardData.sdCardWriteBufferOffset = 0;
                                    xSemaphoreGive(gSDCardData.wMutex);
                                } else if (writeLen > 0) {
                                    gSDCardData.currentFileBytes += writeLen;
                                    gSDCardData.writeBufferLength -= writeLen;
                                    gSDCardData.sdCardWriteBufferOffset += writeLen;
                                } else {
                                    // writeLen == 0: no progress
                                    if (!rotationDrainErrorLogged) {
                                        rotationDrainErrorLogged = true;
                                        LOG_E("[SD] Zero-byte write draining buffer before rotation");
                                    }
                                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                                    gSDCardData.sdCardWritePending = 0;
                                    /* #825: this chunk already left wCirbuf via CircularBuf_ProcessBytes,
                                     * so these bytes are gone whether or not they reached the card.
                                     * Count them BEFORE the length is cleared, or the loss is silent --
                                     * the same class #823 closed for the stranded remainder. */
                                    Streaming_ReportSdDiscard(gSDCardData.writeBufferLength);
                                    gSDCardData.writeBufferLength = 0;
                                    gSDCardData.sdCardWriteBufferOffset = 0;
                                    break;
                                }
                            }
                        } else {
                            xSemaphoreGive(gSDCardData.wMutex);
                            break;
                        }
                    }
                }

                /* #757: open the rotation window BEFORE the sync and close,
                 * so the encoder keeps enqueuing throughout the slow part
                 * instead of having its packets refused and counted as loss.
                 *
                 * #824 REMOVED THE BUFFER RESET THAT USED TO LIVE HERE, and
                 * with it the last of the rotation's data loss.
                 *
                 * The drain above is bounded to a snapshot (#822 -- draining
                 * the live level livelocks against the producer above about
                 * 340 KB/s and stops rotation outright), so whatever the
                 * encoder appended DURING the drain is still in the buffer at
                 * this point. It used to be destroyed here and counted into
                 * SdDroppedBytes (#823): ~3.6 KB per rotation, unsaveable
                 * because it was newer than everything drained -- so it could
                 * not go into the old file -- and because the next file's
                 * header was about to be pushed through this same buffer, so
                 * it could not go into the new one either without landing
                 * ahead of that header.
                 *
                 * The header is no longer pushed through the buffer. The SD
                 * task writes it into the new file directly at open (see
                 * OPEN_FILE above), which happens on this task before any
                 * buffered byte can reach the new handle. The byte-0 ordering
                 * therefore holds by construction, the reset has nothing left
                 * to protect, and these bytes simply become the new file's
                 * first data rows.
                 *
                 * Conditional on actually rotating: the split-limit branch
                 * below never opens a new file, so promising a drain there
                 * would strand whatever accumulated.
                 *
                 * A plain store, no mutex: nothing here mutates buffer state
                 * any more, and gSdRotating is a bool -- an atomic store on
                 * PIC32MZ. It cannot open a gap either, because the flag is
                 * set while the old handle is still open, i.e. while
                 * IsBufferAccepting() is already true through IsWriteReady(). */
                const bool willRotate =
                        (gSDCardData.fileCounter < SD_CARD_MANAGER_MAX_SPLIT_FILES);
                if (willRotate) {
                    gSdRotating = true;
                }

                // Flush and close current file
                if (gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID) {
                    // Always sync before close - ensures all filesystem buffers flushed
                    // Not just our counter, but also FS driver and SD card controller caches
                    TickType_t syncStart = xTaskGetTickCount();
                    int syncResult = sd_SyncStreamFile();
                    SD_CheckFsOpDuration(syncStart, "FileSync(rotation)", syncResult);
                    if (syncResult == -1) {
                        LOG_E("[%s:%d]Error flushing before file rotation", __FILE__, __LINE__);
                    } else {
                        SD_TakeMutexDebug(gSDCardData.wMutex, "rotation_flush");
                        gSDCardData.totalBytesFlushPending = 0;
                        xSemaphoreGive(gSDCardData.wMutex);
                    }

                    // Close current file with error checking
                    if (sd_CloseStreamFile() == SYS_FS_RES_FAILURE) {
                        LOG_E("[%s:%d]Error closing file before rotation", __FILE__, __LINE__);
                        /* #757: the window was opened above, BEFORE this close,
                         * so that bytes produced during the sync are kept. This
                         * exit never reaches OPEN_FILE, which means nothing
                         * will ever drain them -- close the window here or the
                         * encoder buffers into a dead path until it fills.
                         * This is the one early exit the reordering introduced;
                         * the sync failure above only logs and falls through. */
                        sd_AbandonRotationWindow("file close failed");
                        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                        break;
                    }
                    gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
                    sd_BookUnsyncedTail();   /* #1445: a sync above failed */
                    LOG_D("[SD] Closed file '%s' (wrote %llu bytes)\r\n",
                         gSDCardData.filePath, gSDCardData.currentFileBytes);
                    /* #924: record the file this rotation has just RETIRED.
                     *
                     * This is the only point at which all three things the
                     * line needs are simultaneously true of the same file:
                     * filePath still holds the name generateFilename actually
                     * produced for it (OPEN_FILE overwrites it below),
                     * currentFileBytes is its final size (both drains above
                     * have completed), and fileCrcRunning covers exactly those
                     * bytes (OPEN_FILE re-arms it below). Moving this after
                     * the state advance would record the NEXT file's name
                     * against this file's numbers. */
                    sd_AppendManifestLine();
                }

                /* #757: open the buffer for the NEW file before the slow open.
                 *
                 * The previous ordering deferred both resets to OPEN_FILE so
                 * the streaming task could not burn its one-shot header flag
                 * before the new file existed. That ordering is precisely what
                 * made this window lossy: the flag stayed set, no handle
                 * existed, so the encoder was told sdSize == 0 and everything
                 * it produced during the open was discarded and counted.
                 *
                 * Reversing it is safe because the drain above emptied the
                 * buffer into the OLD file. Resetting the metadata here means
                 * the first thing the encoder puts into the now-empty buffer
                 * is the NEW file's header -- still at byte 0 -- and whatever
                 * it encodes during the open follows in order. The buffer
                 * reset is kept for the error paths where the drain could not
                 * complete; on the normal path it is a no-op. */
                if (willRotate) {
                    /* The window was already opened above, before the sync and
                     * close, so that everything the encoder produced during
                     * them is kept rather than discarded. All that remains is
                     * to advance to the next file. */
                    if (gSDCardData.currentProcessState
                        == SD_CARD_MANAGER_PROCESS_STATE_ERROR) {
                        /* #825: the drain above could not write its backlog and set
                         * ERROR. Advancing to OPEN_FILE would overwrite that state and
                         * report a failed rotation as a successful one -- the ERROR is
                         * what routes the session through UNMOUNT_DISK with
                         * lastOperationSuccess = false. Leave it standing.
                         *
                         * The #757 window was opened above, before the sync and close,
                         * and skipping OPEN_FILE means nothing will ever drain it, so
                         * close it here exactly as the file-close failure does. */
                        sd_AbandonRotationWindow("drain write failed");
                    } else {
                        gSDCardData.fileCounter++;
                        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE;
                    }
                } else {
                    LOG_E("[%s:%d]File counter limit reached (%d files). Stopping streaming.",
                          __FILE__, __LINE__, SD_CARD_MANAGER_MAX_SPLIT_FILES);
                    // Cleanly stop: close file if open and signal completion to prevent deadlock
                    if (gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID) {
                        TickType_t syncStart = xTaskGetTickCount();
                        int syncResult = sd_SyncStreamFile();
                        SD_CheckFsOpDuration(syncStart, "FileSync(limit_stop)", syncResult);
                        if (syncResult == -1) {
                            LOG_E("[SD] Failed to sync file at split limit, error=%d", SYS_FS_Error());
                        }
                        if (sd_CloseStreamFile() == SYS_FS_RES_FAILURE) {
                            LOG_E("[SD] Failed to close file at split limit, error=%d", SYS_FS_Error());
                        }
                        gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
                        sd_BookUnsyncedTail();   /* #1445 */
                    }
                    /* #825: the split limit means no further file will EVER be opened, so
                     * anything still in the circular buffer is unwritable -- and routing
                     * ERROR onward does not save it either: UNMOUNT_DISK guards its whole
                     * drain on `fileHandle != SYS_FS_HANDLE_INVALID` and the handle was
                     * just closed above. Count it here rather than let the next reset
                     * discard it silently, which is the same obligation the drain has.
                     * A clean stop already drained the buffer, so this is a no-op then.
                     * Mirrors the #823 stranded-remainder accounting in the rotation path. */
                    SD_TakeMutexDebug(gSDCardData.wMutex, "split_limit_strand");
                    size_t splitStranded = CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf);
                    CircularBuf_Reset(&gSDCardData.wCirbuf);
                    sd_NoteRingDrained(false);   /* #1621 */
                    xSemaphoreGive(gSDCardData.wMutex);
                    if (splitStranded > 0u) {
                        Streaming_ReportSdDiscard(splitStranded);
                        LOG_E("[SD] split limit reached: discarded %u unwritable buffered byte(s)",
                              (unsigned)splitStranded);
                    }
                    /* #825: do not clobber an ERROR the drain above set. This branch is
                     * the twin of the rotation tail: it too transitioned unconditionally,
                     * so a stop that failed to write its backlog reported as a clean one.
                     * Leaving ERROR standing routes the session through UNMOUNT_DISK with
                     * lastOperationSuccess = false.
                     *
                     * No sd_AbandonRotationWindow() here, unlike the rotation tail: the
                     * #757 window is armed only under `willRotate`, and this is the branch
                     * where that is false, so there is no open window to close. */
                    if (gSDCardData.currentProcessState
                        != SD_CARD_MANAGER_PROCESS_STATE_ERROR) {
                        gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
                    }
                    /* Signal either way -- the operation IS over, and skipping the give
                     * would hang the waiter, which is what this give exists to prevent. */
                    sd_OpSignalComplete(SD_CARD_MANAGER_MODE_WRITE);
                }
                break;  // Exit to reopen with new filename or error
            }
            uint64_t currentMillis = pdTICKS_TO_MS(xTaskGetTickCount());

            SD_TakeMutexDebug(gSDCardData.wMutex, "periodic_flush_check");
            bool needsFlush = (currentMillis - gSDCardData.lastFlushMillis > 5000 ||
                    gSDCardData.totalBytesFlushPending > SD_FLUSH_THRESHOLD) &&
                    gSDCardData.totalBytesFlushPending > 0;
            if (needsFlush) {
                xSemaphoreGive(gSDCardData.wMutex);

                TickType_t syncStart = xTaskGetTickCount();
                int syncResult = sd_SyncStreamFile();
                SD_CheckFsOpDuration(syncStart, "FileSync(periodic)", syncResult);
                if (syncResult == -1) {
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                    LOG_E("[%s:%d]Error flushing to SD Card", __FILE__, __LINE__);
                } else {
                    // Only reset counter after successful flush
                    SD_TakeMutexDebug(gSDCardData.wMutex, "periodic_flush_reset");
                    gSDCardData.totalBytesFlushPending = 0;
                    gSDCardData.lastFlushMillis = currentMillis;
                    xSemaphoreGive(gSDCardData.wMutex);
                    /* #1422: and the manifest's records since the last
                     * rotation, here rather than in the rotation window. */
                    sd_SyncManifest();
                }
            } else {
                xSemaphoreGive(gSDCardData.wMutex);
            }

        }
            break;
        case SD_CARD_MANAGER_PROCESS_STATE_READ_FROM_FILE:
        {
            // Take mutex to serialize access to gSDSharedBuffer
            if (gSDOpMutex) {
                SD_TakeMutexDebug(gSDOpMutex, "read_operation");
            }

            // Continuous loop for file transfer instead of one chunk per task tick.
            // Yields every 1 second to other tasks. Priority boosted to prevent preemption.
            // Diagnostic logging added for GitHub #146.

            uint32_t totalBytesRead = 0;
            uint32_t readCount = 0;

            // Boost task priority to match USB tasks for balanced time slicing
            TaskHandle_t currentTask = xTaskGetCurrentTaskHandle();
            UBaseType_t originalPriority = uxTaskPriorityGet(currentTask);
            vTaskPrioritySet(currentTask, 7);  // Same as USB tasks for round-robin scheduling

            // Track time for periodic yielding
            TickType_t lastYieldTime = xTaskGetTickCount();
            const TickType_t yieldInterval = pdMS_TO_TICKS(1000);

            // eofMarker / transferErrorMarker: file-scope now (#914), so the
            // open-failure path above can send eofMarker without a second copy
            // of the literal. transferErrorMarker is used only here, in the
            // mid-transfer read-error case.

            // Calculate safe read size based on buffer capacity
            size_t maxRead = gSdSharedBufferSize;
            if (maxRead > SD_READ_MAX_CHUNK_SIZE) maxRead = SD_READ_MAX_CHUNK_SIZE;
            maxRead = (maxRead / SD_READ_ALIGNMENT_SIZE) * SD_READ_ALIGNMENT_SIZE;

            /* fw#1265: a TAGGED GET runs its own transfer (sd_get_frame.h) and
             * the same teardown, and never reaches the untagged code below. */
            if (gpSDCardSettings->opGetTagValid) {
                sd_get_read_tagged(currentTask, originalPriority, maxRead);
                break;
            }

            if (maxRead == 0U) {
                /* #703: terminal, host-safe bail. This path previously skipped
                 * the mode=NONE reset (SD subsystem latched busy — every later
                 * SD command rejected), leaked the open file handle, and sent
                 * NO __END_OF_FILE__ (the host hung waiting for a terminator).
                 * With the SD-circular floor pinned >= SD_READ_ALIGNMENT_SIZE
                 * this is now practically unreachable, but keep it terminal as
                 * defense in depth. Mirror the normal-exit ordering:
                 * drain -> marker -> close -> priority -> mutex -> mode/state. */
                LOG_E("[SD] Buffer too small for read (%u < %u) - aborting GET",
                      (unsigned)gSdSharedBufferSize, (unsigned)SD_READ_ALIGNMENT_SIZE);
                sd_wait_usb_drain();
                sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ,
                        (uint8_t*)eofMarker, sizeof(eofMarker) - 1);
                if (gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID) {
                    (void)SYS_FS_FileClose(gSDCardData.fileHandle);
                    gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
                }
                vTaskPrioritySet(currentTask, originalPriority);

                // Release mutex on error path
                if (gSDOpMutex) {
                    xSemaphoreGive(gSDOpMutex);
                }

                gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
                break;
            }

            // Clear abort flag at start of transfer
            gTransferAbortRequested = false;

            // Read entire file in continuous loop
            while (1) {
                // Check for user-requested abort
                if (gTransferAbortRequested) {
                    gTransferAbortRequested = false;
                    LOG_E("[SD] Transfer ABORTED at %u bytes", totalBytesRead);
                    sd_wait_usb_drain();
                    /* Emit the terminator ONLY if no file content went out.
                     *
                     * That is #723's actual precedent: it made the PRE-transfer
                     * failures terminal (buffer-too-small, open-failure) — both
                     * of which have sent nothing — and #725 records why the
                     * mid-transfer case was deliberately left out:
                     *
                     *   "sending a plain EOF marker after partial data would
                     *    convert a detectable hang into a silently truncated
                     *    file that looks complete — the wrong trade for a
                     *    data-acquisition product"
                     *
                     * An earlier revision of this fix emitted it
                     * unconditionally, which contradicts that decision: a host
                     * would have accepted a truncated capture as a whole one.
                     * A hang is recoverable and visible; a short file that
                     * looks complete is neither.
                     *
                     * So: nothing sent -> terminate cleanly (the host learns
                     * the transfer produced no data). Partial data sent -> stay
                     * silent until #725 gives us a DISTINGUISHABLE terminator,
                     * which is the only thing that makes this case honest.
                     *
                     * Skipping the emit on the partial path also avoids a
                     * second stall: DataReadyCB retries for 10 s, and the abort
                     * is reached precisely when the peer is not draining. */
                    if (totalBytesRead == 0u) {
                        sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ,
                                (uint8_t*)eofMarker, sizeof(eofMarker) - 1);
                    } else {
                        /* #1039: the old form measured 137 bytes against the 125-byte
                         * ceiling, so the TAIL 12 bytes were cut: "ishable one)", leaving
                         * the message ending "...#725 tracks a distingu". Note what that
                         * does and does not cost -- the clause explaining WHY a missing
                         * terminator matters ("a plain EOF would look like a complete
                         * file") survived in full; the truncation destroyed the end of the
                         * #725 cross-reference. An earlier revision of this comment said
                         * the whole parenthetical was truncated away, which overstates a
                         * 12-byte tail cut by a factor of six.
                         *
                         * 103 bytes now (tools/lint/log_budget.py, worst case: %u of a
                         * uint32 is 10 digits), so nothing is cut. #725 still tracks the
                         * distinguishable terminator.
                         */
                        LOG_E("[SD] aborted after %u bytes - no terminator "
                              "sent; a plain EOF looks like a complete "
                              "file (#725)",
                              (unsigned)totalBytesRead);
                    }
                    if (gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID) {
                        SYS_FS_FileClose(gSDCardData.fileHandle);
                        gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
                    }
                    totalBytesRead = 0;
                    readCount = 0;
                    break;
                }

                // Abort if file handle became invalid
                if (gSDCardData.fileHandle == SYS_FS_HANDLE_INVALID) {
                    LOG_E("[SD] Transfer ABORTED: file handle invalid");
                    totalBytesRead = 0;
                    readCount = 0;
                    break;
                }

                // Read at maximum rate (backpressure handled by callback retry logic)
                size_t bytesRead = SYS_FS_FileRead(gSDCardData.fileHandle, gSdSharedBuffer, maxRead);

                if (bytesRead == (size_t) - 1) {
                    LOG_E("[SD] Transfer ERROR: %u MB, read#%u", totalBytesRead/(1024*1024), readCount);

                    // Wait for USB to drain any pending data before closing
                    sd_wait_usb_drain();

                    /* #725: send a DISTINGUISHABLE terminator, not silence and
                     * not __END_OF_FILE__.
                     *
                     * Sending nothing (the old behaviour) leaves the host
                     * waiting forever for a terminator that never arrives -- a
                     * hang, with no way to tell it from a slow transfer.
                     * Sending the normal EOF marker would be worse: the host
                     * would accept a TRUNCATED file as complete, which on a
                     * data-acquisition product means silently losing the tail
                     * of a measurement. #703/PR #723 made the PRE-transfer
                     * failures terminal for the same reason but deliberately
                     * left this path alone rather than take that trade.
                     *
                     * A separate marker lets the host do the right thing: stop
                     * waiting, and know the data is incomplete. */
                    sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ,
                            (uint8_t*)transferErrorMarker,
                            sizeof(transferErrorMarker) - 1);

                    // Close file handle to prevent resource leak
                    if (SYS_FS_FileClose(gSDCardData.fileHandle) == SYS_FS_RES_FAILURE) {
                        LOG_E("[SD] Failed to close file after read error, error=%d", SYS_FS_Error());
                    }
                    gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
                    totalBytesRead = 0;
                    readCount = 0;
                    break;

                } else if (bytesRead == 0) {
                    // End of file - wait for USB to drain before sending EOF marker
                    sd_wait_usb_drain();

                    // Send EOF marker using literal constant (safer than sprintf)
                    sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ,
                            (uint8_t*)eofMarker,
                            sizeof(eofMarker) - 1);

                    // Close file handle
                    if (SYS_FS_FileClose(gSDCardData.fileHandle) == SYS_FS_RES_FAILURE) {
                        LOG_E("[SD] Failed to close file after read complete, error=%d", SYS_FS_Error());
                    }
                    gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;

                    totalBytesRead = 0;
                    readCount = 0;
                    break;

                } else {
                    // Data chunk read successfully
                    totalBytesRead += bytesRead;
                    readCount++;

                    sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ,
                            gSdSharedBuffer,
                            bytesRead);

                    // Delay every 1 second to allow lower priority tasks to run
                    if ((xTaskGetTickCount() - lastYieldTime) >= yieldInterval) {
                        vTaskDelay(pdMS_TO_TICKS(1));
                        lastYieldTime = xTaskGetTickCount();
                    }
                }
            }

            // Restore original task priority
            vTaskPrioritySet(currentTask, originalPriority);

            // Release mutex - operation complete
            if (gSDOpMutex) {
                xSemaphoreGive(gSDOpMutex);
            }

            // Reset mode so IsBusy() returns false
            gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
            gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
        }
            break;
        case SD_CARD_MANAGER_PROCESS_STATE_LIST_DIR:
        {
            // Take mutex to serialize access to gSDSharedBuffer (used in callbacks)
            if (gSDOpMutex) {
                SD_TakeMutexDebug(gSDOpMutex, "list_operation");
            }

            /* #799: the operand directory when one was given, else the working
             * directory. The operand is NOT copied into the working directory
             * -- see sd_ListDirTarget().
             *
             * #1629 final gate r2: COPIED here, under a critical section, as
             * CREATE_DIRECTORY does, and the copy is what FatFs and the walk
             * see. sd_ListDirTarget() points INTO the live settings, and
             * SD:DIRectory is accepted once a teardown (SD:ENAble from the
             * other transport) has written DEINIT -- which can land while this
             * pass is inside SYS_FS_DirOpen, so the walk root would be built
             * from the new name after opening the old one. */
            char listTarget[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1];
            taskENTER_CRITICAL();
            (void)strncpy(listTarget, sd_ListDirTarget(gpSDCardSettings),
                          sizeof(listTarget) - 1u);
            listTarget[sizeof(listTarget) - 1u] = '\0';
            taskEXIT_CRITICAL();
            LOG_D("[SD] Listing directory: '%s'\r\n", listTarget);

            // List files in chunks using static callback
            ListDirResult listResult = ListFilesInDirectoryChunked(
                    listTarget,
                    gSDCardData.messageBuffer,
                    SD_CARD_MANAGER_CONF_RBUFFER_SIZE,
                    sd_listdir_send_chunk);
            LOG_D("[SD] Listing ended: %d (0=OK 1=INCOMPLETE 2=FAILED 3=ABORTED)\r\n",
                  (int)listResult);

            // Release mutex - operation complete
            if (gSDOpMutex) {
                xSemaphoreGive(gSDOpMutex);
            }

            /* Unchanged on purpose. This flag is file-local (no reader outside
             * this module) and no caller distinguishes list outcomes through
             * it; #794 puts the outcome where the HOST can see it, in the
             * reply's terminator, rather than in a flag nothing reads. */
            gSDCardData.lastOperationSuccess = true;  // List always succeeds (may return empty)
            // Reset mode to prevent re-triggering
            gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
            gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
            // Signal completion
            sd_OpSignalComplete(SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
        }
            break;

        case SD_CARD_MANAGER_PROCESS_STATE_DELETE_FILE:
        {
            LOG_D("[SD] Deleting file: '%s'\r\n", gSDCardData.filePath);

            // Delete the file (FAT f_unlink already calls sync_fs internally)
            if (SYS_FS_FileDirectoryRemove(gSDCardData.filePath) == SYS_FS_RES_SUCCESS) {
                LOG_D("[SD] File deleted successfully\r\n");
                gSDCardData.lastOperationSuccess = true;
            } else {
                SYS_FS_ERROR err = SYS_FS_Error();
                LOG_E("[SD] Failed to delete file '%s', error=%d\r\n", gSDCardData.filePath, err);
                gSDCardData.lastOperationSuccess = false;
            }

            // Reset mode to prevent re-triggering
            gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
            gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
            // Signal completion
            sd_OpSignalComplete(SD_CARD_MANAGER_MODE_DELETE_FILE);
        }
            break;

        case SD_CARD_MANAGER_PROCESS_STATE_FORMAT:
        {
            LOG_D("[SD] Formatting SD card at '%s'\r\n", SD_CARD_MANAGER_DISK_MOUNT_NAME);

            // Work buffer for the format (512 bytes required: one sector).
            static uint8_t formatWorkBuffer[512];

            /* #1359: the format re-partitions the WHOLE card, sized from the
             * CSD capacity. Refuse before touching the card if that capacity
             * is unavailable -- re-partitioning from a missing or zero size
             * is exactly what must not happen. */
            uint64_t cardBytes = 0;
            if (!sd_card_manager_GetCardCapacityBytes(&cardBytes)) {
                LOG_E("[SD] Format refused: card capacity (CSD) unavailable; card not touched");
                gSDCardData.lastOperationSuccess = false;
                gFormatStatus = -1;  // Failed
                gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
                sd_OpSignalComplete(SD_CARD_MANAGER_MODE_FORMAT);
                break;
            }

            // Estimate total sector writes for progress tracking
            // f_mkfs writes: VBR + FSINFO (4 sectors) + 1 FAT table + root dir cluster
            // FatFS defaults to n_fat=1 when SYS_FS_FORMAT_PARAM.n_fat is 0
            // Cluster size auto-selected by f_mkfs: sz_vol/0x20000 indexes cst32 table
            {
                /* #1359: size it from the card, which is what the new
                 * partition spans -- not the old volume (SYS_FS_DriveSectorGet),
                 * which may be a fraction of it. */
                uint32_t totalSec = (uint32_t)(cardBytes / SD_SECTOR_SIZE_BYTES);
                if (totalSec > 0) {
                    // Replicate f_mkfs auto-selection: n = sz_vol / 0x20000
                    // cst32[] = {1, 2, 4, 8, 16, 32, 0}, pau starts at 1 and doubles
                    uint32_t n = totalSec / 0x20000;
                    static const uint32_t cst32[] = {1, 2, 4, 8, 16, 32, 0};
                    uint32_t spc = 1;
                    for (int i = 0; cst32[i] && cst32[i] <= n; i++) {
                        spc <<= 1;
                    }
                    uint32_t clusters = totalSec / spc;
                    uint32_t fatSectors = (clusters * 4 + 8 + 511) / 512;
                    // reserved(32) + 1 FAT copy + root dir (1 cluster) + VBR/FSINFO (~4)
                    gFormatSectorsEstimate = 32 + fatSectors + spc + 10;
                    // Add 10% buffer so progress reaches ~90% before completion
                    gFormatSectorsEstimate += gFormatSectorsEstimate / 10;
                } else {
                    gFormatSectorsEstimate = 0;  // Unknown - progress unavailable
                }
            }

            // Enable disk write tracking and start format
            gDiskFormatSectorsWritten = 0;
            gDiskFormatTracking = true;
            gFormatStatus = 1;  // In progress

            /* #1359: format the WHOLE card as one new partition. The media
             * manager binds the volume to the FIRST USED MBR entry
             * (sys_fs_media_manager.c PopulateVolume: pt = partitionNum + 1),
             * and f_mkfs with pt != 0 formats INSIDE that entry at its
             * existing size (ff.c f_mkfs, the `ipart != 0` branch), so a card
             * that arrived with a small partition stayed small. With pt = 0,
             * f_mkfs sizes the volume from GET_SECTOR_COUNT -- diskio's media
             * geometry, i.e. the CSD capacity checked above -- and, only after
             * the filesystem is written, replaces the MBR with one entry
             * spanning the card (create_partition, the `else` branch at its
             * end). A failure before that point leaves the old table intact,
             * so the old binding is restored on failure. On success the card
             * has exactly one entry, in slot 1, which is what PopulateVolume
             * would bind on the next attach. FF_VOLUMES is 1 and the format
             * path maps the mount to logical drive 0 (FATFS_mkfs). */
            const BYTE savedPt = VolToPart[0].pt;
            VolToPart[0].pt = 0u;
            // Format the drive using FAT filesystem
            // Use SYS_FS_FORMAT_ANY to auto-select FAT16/FAT32 based on card size
            SYS_FS_FORMAT_PARAM opt = {
                .fmt = SYS_FS_FORMAT_ANY,
                /* #1359: on cards of 1 GiB and up, align the data area to
                 * 4 MiB (8192 sectors), an SD allocation-unit boundary; f_mkfs
                 * aligns the ABSOLUTE data-area LBA (ff.c: `b_data` rounded to
                 * sz_blk), so it holds although the partition starts at sector
                 * 63. Smaller cards keep alignment 1, the previous behaviour:
                 * there a 4 MiB alignment costs a large share of the card and
                 * can push f_mkfs to FAT12, which MOUNT_DISK refuses. Without
                 * a value sz_blk is 1 anyway: diskio.c does not answer
                 * GET_BLOCK_SIZE. */
                .align = (cardBytes >= SD_FORMAT_ALIGN_MIN_BYTES) ? 8192u : 1u,
                .au_size = 0  // Auto-select allocation unit size
            };
            const bool formatted =
                (SYS_FS_DriveFormat(SD_CARD_MANAGER_DISK_MOUNT_NAME, &opt,
                                    formatWorkBuffer, sizeof(formatWorkBuffer))
                 == SYS_FS_RES_SUCCESS);
            VolToPart[0].pt = formatted ? 1u : savedPt;

            if (formatted) {
                LOG_D("[SD] Format completed successfully\r\n");
                /* #689: a format destroys every bucket directory, so the
                 * bucketing state must go back to 0 rather than describe
                 * directories that no longer exist. The next session would
                 * re-enter bucket 0 anyway (it rescans from 0), so this is
                 * belt-and-braces for anything that reads the state before
                 * then -- not the load-bearing reset it was when the cursor
                 * persisted across sessions. */
                gSDCardData.curBucket = 0u;
                gSDCardData.bucketFileCountAtStart = 0u;
                gSDCardData.filesInCurBucket = 0u;
                /* bucketPath too, or the refusal LOG_E and the "bucket active"
                 * trace keep naming a P0xx directory the format just deleted --
                 * the state is cleared but its label still describes the old
                 * card, which is exactly the misdirection the reason codes
                 * exist to remove. */
                gSDCardData.bucketPath[0] = '\0';
                gSDCardData.lastOperationSuccess = true;
                gFormatStatus = 2;  // Success
            } else {
                LOG_E("[SD] Format failed, error=%d\r\n", SYS_FS_Error());
                gSDCardData.lastOperationSuccess = false;
                gFormatStatus = -1;  // Failed
            }

            gDiskFormatTracking = false;

            // Reset mode to prevent re-triggering
            gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
            gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
            // Signal completion
            sd_OpSignalComplete(SD_CARD_MANAGER_MODE_FORMAT);
        }
            break;

        case SD_CARD_MANAGER_PROCESS_STATE_GET_SPACE:
        {
            uint32_t totalSectors = 0;
            uint32_t freeSectors = 0;
            /* Invalidate cache before query under critical section so a
             * concurrent reader can't observe stale data labeled valid. */
            taskENTER_CRITICAL();
            gSDCardData.spaceResultValid = false;
            taskEXIT_CRITICAL();

            if (SYS_FS_DriveSectorGet(SD_CARD_MANAGER_DISK_MOUNT_NAME, &totalSectors, &freeSectors) == SYS_FS_RES_SUCCESS) {
                /* Publish the bool + two uint64 triple atomically so a
                 * concurrent SCPI reader (USB pri 7) doesn't see a torn
                 * intermediate state on the 32-bit bus.  Same pattern as
                 * CHECK_DISK_FULL's cache publish (#503). */
                uint64_t freeBytes = (uint64_t)freeSectors * SD_SECTOR_SIZE_BYTES;
                uint64_t totalBytes = (uint64_t)totalSectors * SD_SECTOR_SIZE_BYTES;
                taskENTER_CRITICAL();
                gSDCardData.spaceResultFreeBytes = freeBytes;
                gSDCardData.spaceResultTotalBytes = totalBytes;
                gSDCardData.spaceResultValid = true;
                taskEXIT_CRITICAL();
                gSDCardData.lastOperationSuccess = true;
                /* #1801: write a scan's count to FSInfo, or the unmount drops
                 * it and every SPACe? scans again (no write if it was valid).
                 * The answer above stands whatever this returns, but the write
                 * runs before the waiter is signalled, so it delays the reply. */
                if (f_syncvol(0U) != FR_OK) {
                    LOG_E("[SD] SPACe: free count not saved to the card");
                }
            } else {
                LOG_E("[SD] Failed to query drive space");
                /* spaceResultValid stays false from the pre-query
                 * invalidate above — no further critical section needed
                 * for a single-bool no-op store. */
                gSDCardData.lastOperationSuccess = false;
            }

            gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
            gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
            sd_OpSignalComplete(SD_CARD_MANAGER_MODE_GET_SPACE);
        }
            break;

        case SD_CARD_MANAGER_PROCESS_STATE_COMPUTE_CRC:
        {
            /* #306: fold the file into the CRC in bounded chunks per task
             * pass - no priority boost, no long loop: CRC is a background
             * diagnostic and must not starve streaming/WiFi. ~8 KB per pass
             * via the shared op buffer (serialized by gSDOpMutex). */
            if (gSDOpMutex) {
                SD_TakeMutexDebug(gSDOpMutex, "crc_operation");
            }
            /* #306 fix (OOB write) + Qodo #610: clamp each read to the ACTUAL
             * shared-buffer size, never past it. gSdSharedBuffer is the
             * SD-circular partition, which shrinks to STREAMING_SD_CIRCULAR_MIN
             * (512) whenever SD is not the active streaming target - a hardcoded
             * 2048 overruns into the adjacent streaming sample pool. */
            size_t crcChunk = (gSdSharedBufferSize < 2048u)
                              ? (size_t)gSdSharedBufferSize : 2048u;
            bool done = false;
            /* Qodo #610: if the pool has not been partitioned yet the buffer is
             * NULL / size 0. A 0-length read returns 0 and would falsely report
             * "read error before EOF" for a perfectly good file - fail the CRC
             * cleanly instead (mirrors the read-error terminal path below). */
            if (gSdSharedBuffer == NULL || crcChunk == 0u) {
                LOG_E("[SD] CRC: shared buffer unavailable (size=%u)",
                      (unsigned)gSdSharedBufferSize);
                if (gSDOpMutex) {
                    xSemaphoreGive(gSDOpMutex);
                }
                SYS_FS_FileClose(gSDCardData.fileHandle);
                gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
                gSDCardData.lastOperationSuccess = false;
                gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                gSDCardData.currentProcessState =
                        SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                break;
            }
            for (int pass = 0; pass < 4 && !done; pass++) {
                size_t rd = SYS_FS_FileRead(gSDCardData.fileHandle,
                                            gSdSharedBuffer, crcChunk);
                if ((int32_t)rd > 0) {
                    gSDCardData.crcRunning = CRC32_Update(gSDCardData.crcRunning,
                                                          gSdSharedBuffer, rd);
                    gSDCardData.crcLength += rd;
                } else {
                    done = true;
                }
            }
            if (gSDOpMutex) {
                xSemaphoreGive(gSDOpMutex);
            }
            if (done) {
                bool eof = SYS_FS_FileEOF(gSDCardData.fileHandle);
                SYS_FS_FileClose(gSDCardData.fileHandle);
                gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;
                if (eof) {
                    uint32_t crc = CRC32_Finalize(gSDCardData.crcRunning);
                    taskENTER_CRITICAL();
                    gSDCardData.crcResult = crc;
                    gSDCardData.crcResultValid = true;
                    taskEXIT_CRITICAL();
                    gSDCardData.lastOperationSuccess = true;
                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_IDLE;
                    sd_OpSignalComplete(SD_CARD_MANAGER_MODE_COMPUTE_CRC);
                } else {
                    LOG_E("[SD] CRC read error before EOF on '%s'", gSDCardData.filePath);
                    /* #306 fix (wedge): reset mode so this op is terminal -
                     * otherwise IsBusy() stays true forever and the INIT
                     * dispatch keeps re-arming COMPUTE_CRC, wedging the SD
                     * subsystem until reboot. Mirrors every other terminal
                     * error path. */
                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;
                    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_ERROR;
                }
            }
        }
            break;

        case SD_CARD_MANAGER_PROCESS_STATE_IDLE:
            /* #924 (round-2 audit HIGH): THE SINGLE TERMINATOR for the
             * manifest handle. Measured rather than recalled: this file has
             * TWELVE assignments of PROCESS_STATE_IDLE and ONE call to
             * sd_CloseSessionManifest(). Three successive fixes to this
             * lifecycle each enumerated the exits their author could see, and
             * each list agreed with the previous one and with nothing else --
             * so a fourth enumeration is the arm with the worse prior.
             *
             * This is a CHOKE POINT instead. Every path to IDLE, present or
             * future, is dispatched through this case on the next tick, so a
             * new exit added later inherits the close without anyone
             * remembering to add it. That is the property the enumerations
             * could not have.
             *
             * IT ALWAYS CLEARS, which is why it does not call
             * sd_CloseSessionManifest(): that function RETAINS the handle on a
             * failed close so UNMOUNT_DISK can retry it, and retrying from
             * here would re-attempt every tick forever and log each time.
             * There is no session left to retain for at IDLE, and holding the
             * handle is what blocks the NEXT session's manifest -- the defect
             * the retention itself introduced. So: attempt the close, report
             * what happened, release unconditionally. Bounded by construction,
             * because after one pass the guard below is false.
             *
             * The two specific releases (the successful unmount, and the #603
             * forced clear) are deliberately KEPT rather than replaced: they
             * act at the moment the fact is known, and this arm is the
             * backstop for every exit that reaches IDLE without passing
             * either. Stated that way rather than claiming the choke point
             * made them redundant -- it does not prove the #603 path reaches
             * IDLE, and this arm does not need it to. */
            if (gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID) {
                if (SYS_FS_FileClose(gSDCardData.manifestHandle)
                        == SYS_FS_RES_FAILURE) {
                    LOG_E("[SD] #924 manifest unclosed at IDLE (err=%d) - one "
                          "file slot leaked", (int)SYS_FS_Error());
                } else {
                    LOG_I("[SD] #924 manifest closed at session exit: %u "
                          "file(s) recorded",
                          (unsigned)gSDCardData.manifestLines);
                }
                gSDCardData.manifestHandle = SYS_FS_HANDLE_INVALID;
            }
            break;
        case SD_CARD_MANAGER_PROCESS_STATE_DEINIT:
            /* #1518: a FAILNext 3 drop the driver never found a quiet moment
             * for ends with its session. Left pending, it dropped the card
             * under the next one. */
            if (DRV_SDSPI_CancelDetach(0)) {
                LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext 3 - the requested "
                      "card drop did not happen - cancelled.");
            }
            /* #1031: a deliberate teardown ends the session; never continue it. */
            gSDCardData.errorRemountPending = false;
            gSDCardData.resumingAfterError = false;
            gSDCardData.partOpenedByRecovery = false;
            gSDCardData.sessionWriteIssued = false;
            gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK;
            break;
        case SD_CARD_MANAGER_PROCESS_STATE_ERROR:
            gSDCardData.errorRemountPending =
                    (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE);
            gSDCardData.lastOperationSuccess = false;
            sd_OpSignalFailed();
            gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK;
            break;

        default:
            break;
    }
    /* #1629 review: the pass is over, so nothing reads the staged name now.
     * Cleared here, not at the next pass's start: an OPEN_FILE exit to IDLE
     * followed by a park would otherwise hold SD:FILE refused until resume.
     * Keep this the last statement -- a return added above would skip it. */
    gSdOpenFilePass = false;
}

void sd_card_manager_SetWriteBuffer(uint8_t* buf, uint32_t size) {
    if (buf == NULL || size == 0) return;

    SD_TakeMutexDebug(gSDCardData.wMutex, "set_write_buffer");
    gSDCardData.writeBuffer = buf;
    gSDCardData.writeBufferSize = size;
    gSDCardData.writeBufferLength = 0;
    gSDCardData.sdCardWriteBufferOffset = 0;
    xSemaphoreGive(gSDCardData.wMutex);
}

/* #1279 r4: SD side of the coherent-DMA swap; same contract as the USB one
 * (UsbCdc_DmaSwapAcquire): scheduler suspended, never blocks.
 *
 * The SD write DMA reads writeBuffer inside SYS_FS_FileWrite, which is
 * synchronous in the SD task (disk_write spins to completion), and that
 * happens in WRITE_TO_FILE / UNMOUNT_DISK. So the region is idle when the
 * state machine is IDLE/INIT and no WRITE is armed (mode != WRITE; only the
 * write path touches writeBuffer, and a stale READ/LIST/DELETE mode must not
 * refuse a restore) -- a write is armed by a handler setting mode WRITE, and
 * handlers run on tasks, none of which runs suspended. The wMutex try-take proves no task is mid-copy into
 * writeBuffer (CircularBufferToSDWrite runs under it). */
bool sd_card_manager_DmaSwapAcquire(void) {
    if (xSemaphoreTake(gSDCardData.wMutex, 0) != pdTRUE) {
        return false;
    }
    bool idle = (gSDCardData.currentProcessState == SD_CARD_MANAGER_PROCESS_STATE_IDLE ||
                 gSDCardData.currentProcessState == SD_CARD_MANAGER_PROCESS_STATE_INIT) &&
                gpSDCardSettings != NULL &&
                gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_WRITE;
    if (!idle) {
        xSemaphoreGive(gSDCardData.wMutex);
        return false;
    }
    return true;                       /* wMutex stays held until Commit/Release */
}

void sd_card_manager_DmaSwapCommitAndRelease(uint8_t* buf, uint32_t size) {
    gSDCardData.writeBuffer = buf;
    gSDCardData.writeBufferSize = size;
    gSDCardData.writeBufferLength = 0;
    gSDCardData.sdCardWriteBufferOffset = 0;
    xSemaphoreGive(gSDCardData.wMutex);
}

void sd_card_manager_DmaSwapRelease(void) {
    xSemaphoreGive(gSDCardData.wMutex);
}

void sd_card_manager_SetCircularBuffer(uint8_t* buf, uint32_t size) {
    if (buf == NULL || size == 0) return;

    SD_TakeMutexDebug(gSDCardData.wMutex, "set_circular_buffer");
    gSdSharedBuffer = buf;
    gSdSharedBufferSize = size;
    CircularBuf_InitExternal(&gSDCardData.wCirbuf, CircularBufferToSDWrite,
                             gSdSharedBuffer, gSdSharedBufferSize);
    sd_NoteRingDrained(false);   /* #1621: a new, empty ring */
    xSemaphoreGive(gSDCardData.wMutex);
}

/* #1336 (#1451 audit r4): every byte WriteToBuffer has ever accepted, from ANY
 * caller, modulo 2^32. SD:BENCHmark compares the growth across its run with
 * the bytes it wrote itself: more means another producer -- a STR:START that
 * armed before the benchmark and adopted its file without arming again -- put
 * data into that file, so the run cannot vouch for it. Counting at the single
 * entry every producer uses couples the check to the write itself, not to any
 * one way a writer can join a session. Written only under wMutex; an aligned
 * 32-bit read is atomic on PIC32MZ. Never reset: callers use differences. */
static volatile uint32_t gSdAcceptedBytes = 0U;

uint32_t sd_card_manager_GetAcceptedBytes(void) {
    return gSdAcceptedBytes;
}

size_t sd_card_manager_WriteToBuffer(const char* pData, size_t len) {
    if (len == 0) return 0;
    if (gpSDCardSettings->enable != 1 || gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_WRITE) {
        return 0;
    }

    // All-or-nothing, NON-BLOCKING: returns 0 immediately when the full
    // packet doesn't fit (prevents the convoy effect of tiny partial
    // writes burning CPU on mutex cycles).  Retry policy is the CALLER's:
    // solo-SD streaming wraps this in Streaming_WriteWithRetry (#520
    // backpressure); multi-output streaming intentionally does NOT retry
    // (#534 — drop+count so a stalled SD can't block the USB path).  The
    // wMutex hold here is microseconds (free-space check + memcpy); the
    // SD task's slow f_write runs OUTSIDE the mutex, so a hung card makes
    // this return 0, never block.
    SD_TakeMutexDebug(gSDCardData.wMutex, "write_buffer_add");
    /* #757: the accept decision must be authoritative HERE, not merely where
     * the caller sized the write.
     *
     * The caller computes sdSize from IsBufferAccepting() at the top of its
     * iteration and writes later. Between those two points the SD task can
     * abandon the rotation window -- a bucket refusal, a teardown, a failed
     * create -- which resets this buffer. Without this re-check the in-flight
     * write lands in the freshly reset buffer, where nothing will drain it: it
     * is lost silently AND can prepend a partial row to the next session's
     * file. The enable/mode test above does not catch it, because mode is
     * still WRITE at that moment.
     *
     * Re-checking under the mutex that sd_AbandonRotationWindow() also holds
     * closes it: this either runs before the abandon (and those bytes are
     * counted by it) or after (and refuses). */
    if (!sd_card_manager_IsBufferAccepting()) {
        xSemaphoreGive(gSDCardData.wMutex);
        return 0;
    }
    if (CircularBuf_NumBytesFree(&gSDCardData.wCirbuf) < len) {
        /* #1621: a refused add is the ring at its fullest. */
        sd_NoteRingLevel((uint32_t)CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf),
                         gSDCardData.wCirbuf.buf_size);
        xSemaphoreGive(gSDCardData.wMutex);
        return 0;
    }
    size_t bytesAdded = CircularBuf_AddBytes(&gSDCardData.wCirbuf, (uint8_t*)pData, len);
    gSdAcceptedBytes += (uint32_t)bytesAdded;   /* #1336: under wMutex */
    sd_NoteRingLevel((uint32_t)CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf),
                     gSDCardData.wCirbuf.buf_size);   /* #1621 */
    xSemaphoreGive(gSDCardData.wMutex);
    return bytesAdded;
}

bool sd_card_manager_Deinit() {
    /* enable BEFORE the state, so the SD task can never observe
     * "DEINIT but still enabled" and re-arm off the stale flag. */
    gpSDCardSettings->enable = 0;
    gSdTeardownRequested = true;   /* #800: survives a racing state store */
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_DEINIT;
    return true;
}

/* #824: the real entry point. `arm` says what the CALLER is doing, and it is a
 * PARAMETER rather than a global precisely so that no other caller can consume
 * or clobber it (audit round 8). The three public wrappers below are the whole
 * API. */
/* #1362: does this sd_UpdateSettingsImpl() call need the forced DEINIT?
 *
 * No, in exactly one case: a mode-NONE call (a teardown or a plain setter such
 * as SD:ENAble) while the manager is already idle and the SD task cannot run
 * because the device is not powered. There is nothing to tear down, and the
 * DEINIT would never be stepped: app_SDCardTask parks in WAIT_POWER_UP without
 * calling sd_card_manager_ProcessState(), and DEINIT reads as busy, so every
 * later IsBusy() reader (SD:ENAble 0 among them) was refused until power-up.
 *
 * Skipping it applies nothing differently. The settings ARE the runtime config
 * object this function was handed (sd_card_manager_Init keeps the pointer), and
 * the setter has already written them. The DEINIT applies none of them: its
 * handler clears four session flags and steps UNMOUNT_DISK -> INIT, which does
 * nothing with mode NONE. Every operation or session re-enters this function,
 * which forces DEINIT itself, so the next one reads the settings fresh.
 *
 * An ARM (mode != NONE) always needs it, and so does a manager that is not
 * idle: that is GracefulShutdown's teardown, which it pumps itself. Pure, so
 * the host check compiles it from this file. */
static bool sd_ArmNeedsDeinit(sd_card_manager_mode_t mode, bool managerIdle,
                              bool powerAllowsSd) {
    return !((mode == SD_CARD_MANAGER_MODE_NONE) && managerIdle &&
             !powerAllowsSd);
}

static bool sd_UpdateSettingsImpl(sd_card_manager_settings_t *pSettings,
                                  SdWriteArmKind arm) {
    /* #589 P1: SD activity expected - restore the fast detect-poll cadence.
       (extern kept per the app_freertos.c pattern; prototype now also lives
       in drv_sdspi.h so signatures are checkable.) */
    extern void DRV_SDSPI_DetectPollKick(SYS_MODULE_OBJ object);
    DRV_SDSPI_DetectPollKick(0);

    /* #589: refuse to ARM an operation while the SD task is suspended.
     *
     * Every SCPI entry point checks this first, but the check and the arm are
     * not atomic: a WiFi FW-update or a bus-jam quarantine raised by a
     * higher-priority task in between would otherwise arm work into a stack
     * that is about to stop being pumped. This is the single choke point they
     * all pass through, so refusing here closes that window and, just as
     * importantly, means no operation can leave the state machine parked at
     * DEINIT for the rest of the session.
     *
     * mode NONE is deliberately exempt: it is how the timeout and shutdown
     * paths TEAR DOWN an operation (app_SDCard_GracefulShutdown uses exactly
     * that), and refusing it would strand the machine -- the failure this
     * issue is about.
     *
     * Residual, stated honestly: callers do not check this return, so a raced
     * arm still costs the caller its WaitForCompletion timeout. What it can
     * no longer do is corrupt the manager's state on the way.
     */
    /* The LIVE condition, same as the SCPI guard uses. The published flag
     * alone lags by up to one SD-task iteration, so a caller that lost the
     * race to WiFi claiming the bus could still be accepted here -- which is
     * the exact window this backstop exists to close. */
    /* #1439: and while the device is not powered, for the same reason:
     * app_SDCardTask parks in WAIT_POWER_UP and pumps nothing, so the
     * operation would never run and the DEINIT stored below would read as
     * busy until power-up. The same predicate the task leaves WAIT_POWER_UP
     * on (#1362), so the two cannot disagree. The SCPI entry points refuse
     * this first (SD_RefuseIfSuspended); this is the backstop for a power
     * drop between that check and the arm. */
    const bool unpowered = !app_SDCard_PowerAllowsSd();
    if (pSettings != NULL &&
        pSettings->mode != SD_CARD_MANAGER_MODE_NONE &&
        (app_SDCard_SpiOwnedByWifi() || SpiBusHealth_IsSdSuspended() ||
         unpowered)) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOG_E("SD op refused at arm time - the SD task is suspended or "
                  "in standby and cannot pump it (#589, #1439)\r\n");
        }
        /* CLEAR the requested mode, do not merely decline to copy it.
         * gpSDCardSettings is assigned from the caller's pointer on first use
         * below, and every SCPI caller passes
         * BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS) -- the same
         * live object -- having ALREADY written the mode into it before
         * calling. Returning without clearing would leave the refused
         * operation armed in the shared settings, and the SD task would run
         * it when it resumes. */
        /* A refused CRC must also INVALIDATE the cached result. The #306 fix
         * that does this lives further down, inside the block this early
         * return skips -- so without it a refused
         * `SYST:STOR:SD:CRC "new.bin"` would leave the previous file's
         * checksum valid, and `SYST:STOR:SD:CRC?` would hand it back as if it
         * belonged to the file just asked about. Refusing an operation must
         * not resurrect the exact staleness #306 removed. */
        if (pSettings->mode == SD_CARD_MANAGER_MODE_COMPUTE_CRC) {
            taskENTER_CRITICAL();
            gSDCardData.crcResultValid = false;
            taskEXIT_CRITICAL();
        }
        pSettings->mode = SD_CARD_MANAGER_MODE_NONE;
        return false;
    }

    /* #824: decide the "is this WRITE session a streaming log?" latch.
     *
     * Only an ARM answers it, and it answers by which wrapper it called. A
     * teardown (mode NONE) clears it. Everything else -- a caller reaching
     * this function via the generic sd_card_manager_UpdateSettings() wrapper
     * with `mode` still non-NONE -- leaves it alone.
     *
     * #915 removed the one caller that used to land here in exactly that
     * shape: SYST:STOR:SD:MAXSize called UpdateSettings() with `mode`
     * already WRITE, to no purpose but bouncing the state machine and
     * truncating the active log (UpdateSettings forces DEINIT ->
     * UNMOUNT_DISK -> ... -> OPEN_FILE unconditionally, regardless of what
     * it is "supposed" to leave alone). MAXSize is now a config-only write
     * that never calls this function at all. Every remaining
     * UpdateSettings() caller sets `mode = SD_CARD_MANAGER_MODE_NONE` before
     * calling, so the branch below is presently a defensive no-op rather
     * than a live path -- kept because `arm` is a per-call parameter this
     * function cannot require a future caller to get right.
     *
     * THIS USED TO BE INFERRED FROM THE MANAGER'S STATE, and every version of
     * that inference was wrong in a different window. Recorded so nobody
     * reintroduces one:
     *
     *   - "re-latch on every mode==WRITE call": SYST:STOR:SD:MAXSize during a
     *     live log re-latched "not a streaming log" and every rotation after
     *     it lost its header.
     *   - "clear on mode NONE, else leave alone": this file sets
     *     gpSDCardSettings->mode = MODE_NONE DIRECTLY in sixteen places that
     *     never reach here -- the OPEN_FILE no-writable-bucket path among
     *     them -- so a session could end with the latch still set, and the
     *     next benchmark inherited it (audit round 6).
     *   - "...unless currentProcessState == WRITE_TO_FILE": during a ROTATION
     *     the manager sits in OPEN_FILE, so a config update landing there was
     *     read as a new session (round 7).
     *   - "...or gSdRotating": that then let a benchmark ARMED during a
     *     rotation be read as a config update and inherit the latch (round 9).
     *
     * Each of the last three put a stale protobuf sd_metadata into a
     * benchmark output file, or took a header off a live log's split files.
     * The caller knows what it is doing; the state does not say.
     *
     * Placed AFTER the #589 refusal gate on purpose: that gate clears the
     * requested mode and returns, so a refused STR:START must not leave the
     * latch set for whatever arms WRITE next. At boot the latch is false by
     * the #409 scrub in sd_card_manager_Init(). */
    /* ⛔ #1124 r21 / ITEM 1: resolve the authorisation's subject BEFORE taking
     * the critical section. snprintf of an ~87-byte path with interrupts
     * disabled is far longer than this section needs to be held, and nothing
     * about the derivation needs the lock: it reads only fields the caller
     * owns and writes only this stack buffer. */
    if (pSettings != NULL) {
        char armManifest[SD_SESSION_MANIFEST_PATH_MAX];
        bool armManifestOk = sd_ManifestPathFor(armManifest,
                                                sizeof(armManifest),
                                                pSettings->directory,
                                                pSettings->file);

        taskENTER_CRITICAL();
        /* #1336 (#1451 r2): number every WRITE arm -- the two arm kinds, and
         * a generic update that carries mode WRITE too, so no path re-arms a
         * write unnumbered. See gSdWriteArmSeq. */
        if ((arm != SD_WRITE_ARM_NONE)
                || (pSettings->mode == SD_CARD_MANAGER_MODE_WRITE)) {
            gSdWriteArmSeq++;
            if (arm == SD_WRITE_ARM_PLAIN) {
                gSdPlainArmSeq = gSdWriteArmSeq;
            }
        }
        if (arm == SD_WRITE_ARM_STREAMING) {
            gWriteSessionIsStreamingLog = true;
        } else if (arm == SD_WRITE_ARM_PLAIN) {
            gWriteSessionIsStreamingLog = false;
        } else if (pSettings->mode == SD_CARD_MANAGER_MODE_NONE) {
            /* #1437: keep what is being cleared, in this same section. */
            gStreamingLogAtTeardown = gStreamingLogAtTeardown
                                      || gWriteSessionIsStreamingLog;
            gWriteSessionIsStreamingLog = false;
        }
        /* #1437: a WRITE-mode update starts a session, so the record of the
         * last one's teardown no longer applies. (After the chain above, not
         * before it: a WRITE update never takes its NONE arm.) */
        if (pSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {
            gStreamingLogAtTeardown = false;
        }
        /* #1650: any new operation means the claimed close is over. */
        if (pSettings->mode != SD_CARD_MANAGER_MODE_NONE) {
            gStreamingLogClosePending = false;
        }
        /* ⛔ #1124 / RULING V=A: CONSUME THE OVERWRITE AUTHORISATION HERE.
         *
         * One atomic transition: the session takes the staged flag and the
         * staged flag is cleared, inside the critical section that already
         * decides the arm kind. Doing it as two steps would be the #1182
         * read-modify-write race -- a concurrent SD:FILE between the read and
         * the clear would be lost, or worse, grant an authorisation the task
         * had already taken.
         *
         * Consumed for a WRITE arm only. The arm kinds are the session
         * boundary, which is what "one opt-in authorises one session" means;
         * a READ/LIST/CRC op is not a session and must not eat the flag.
         *
         * Cleared REGARDLESS of whether the session then succeeds. The ruling
         * accepts that trade explicitly: a session refused for an unrelated
         * reason (disk full, buckets exhausted) needs a fresh ",1" on retry.
         * The alternative -- an authorisation that survives a failure -- is
         * the thing that makes a stale one destructive later. */
        if ((arm == SD_WRITE_ARM_STREAMING) || (arm == SD_WRITE_ARM_PLAIN)) {
            const bool granted = pSettings->overwriteExisting;
            gSDCardData.overwriteAuthorizedForSession = granted;
            pSettings->overwriteExisting = false;
            /* ⛔ #1124 r21 / ITEM 1: BIND THE GRANT TO ITS SUBJECT IN THE SAME
             * ATOMIC TRANSITION as the grant itself. Published as two steps,
             * there is a window in which the flag is true while the recorded
             * subject is still the PREVIOUS session's -- i.e. an interval
             * where an authorisation reads as applying to a path nobody
             * authorised. Same argument as the consume above.
             *
             * A grant whose subject could not be formed keeps the flag but
             * leaves the subject EMPTY, which the compare at the open treats
             * as a mismatch and refuses. Fail-closed: not naming what you
             * authorised is not permission. */
            if (granted && armManifestOk) {
                memcpy(gSDCardData.overwriteAuthorizedManifest, armManifest,
                       sizeof(armManifest));
            } else {
                gSDCardData.overwriteAuthorizedManifest[0] = '\0';
            }
        }
        taskEXIT_CRITICAL();
    }

    if (pSettings != NULL && gpSDCardSettings != NULL) {
        memcpy(gpSDCardSettings, pSettings, sizeof (sd_card_manager_settings_t));
        /* #306 fix (stale CRC): a new CRC request must invalidate any prior
         * result immediately, so a CRC? query in the window before OPEN_FILE
         * cannot return the previous file's CRC (GetCrcResult is checked
         * before IsBusy in the SCPI query). */
        if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_COMPUTE_CRC) {
            taskENTER_CRITICAL();
            gSDCardData.crcResultValid = false;
            taskEXIT_CRITICAL();
        }

    }
    /* Drain any stale completion token, but only when idle. #1479: this can
     * still take a token a waiter has not consumed yet -- a finished operation
     * is idle before its waiter wakes -- so the token is only a wake-up hint;
     * the waiter finds its completion in its ticket's slot, which no drain
     * touches. Draining only saves that waiter a spurious wake. */
    if (sd_card_manager_IsIdle() && gSDCardData.opCompleteSemaphore != NULL) {
        xSemaphoreTake(gSDCardData.opCompleteSemaphore, 0);
    }
    /* #800: raise the sticky flag ONLY for an actual teardown.
     *
     * This function forces DEINIT on EVERY non-refused call -- arming a new
     * operation goes through here too, and DEINIT is how the machine restarts
     * into it. Raising the flag unconditionally would therefore let a request
     * belonging to one call be consumed during the next, re-asserting DEINIT
     * after the machine had already moved on. It happens to be harmless today
     * (every caller of this function wants DEINIT anyway, and nothing outside
     * the SD task advances the state -- sd_card_manager_Init runs once at
     * boot), but that is an argument from the current call graph, not from the
     * flag's own meaning.
     *
     * mode == NONE is the teardown signature -- it is how the timeout and
     * shutdown paths tear an operation down, and the reason the race in #800 is
     * reachable at all. Scoping the flag to it keeps the mechanism matching its
     * name, and keeps a future caller from inheriting a teardown it never asked
     * for. Arming paths keep the plain (clobberable) DEINIT they had before;
     * protecting those is a different problem from the one #800 describes. */
    /* #1362: neither the sticky teardown flag nor the DEINIT when there is
     * nothing to tear down and no task to step it (see sd_ArmNeedsDeinit). */
    if (gpSDCardSettings != NULL) {
        const bool needsDeinit =
                sd_ArmNeedsDeinit(gpSDCardSettings->mode,
                                  sd_card_manager_IsIdle(),
                                  app_SDCard_PowerAllowsSd());
        if (!needsDeinit) {
            return true;
        }
    }
    if (gpSDCardSettings == NULL ||
        gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_NONE) {
        gSdTeardownRequested = true;
    }
    gSDCardData.currentProcessState = SD_CARD_MANAGER_PROCESS_STATE_DEINIT;
    return true;
}

bool sd_card_manager_UpdateSettings(sd_card_manager_settings_t *pSettings) {
    return sd_UpdateSettingsImpl(pSettings, SD_WRITE_ARM_NONE);
}

bool sd_card_manager_UpdateSettingsForStreamingLog(
        sd_card_manager_settings_t *pSettings) {
    return sd_UpdateSettingsImpl(pSettings, SD_WRITE_ARM_STREAMING);
}

bool sd_card_manager_UpdateSettingsForPlainWrite(
        sd_card_manager_settings_t *pSettings) {
    return sd_UpdateSettingsImpl(pSettings, SD_WRITE_ARM_PLAIN);
}

bool sd_card_manager_WriteIsStreamingLog(void) {
    return gWriteSessionIsStreamingLog;      /* #851 -- see the header */
}

/* #860 / #1650 -- see the header. The predicate lives once, here; the read
 * and the claim are its only two callers. */
static inline bool sd_StreamingLogArmedUnlocked(
        const sd_card_manager_settings_t *sd) {
    return (sd != NULL) && sd->enable &&
           (sd->mode == SD_CARD_MANAGER_MODE_WRITE) &&
           gWriteSessionIsStreamingLog;
}

bool sd_card_manager_StreamingLogArmed(const sd_card_manager_settings_t *sd) {
    bool armed;
    taskENTER_CRITICAL();
    armed = sd_StreamingLogArmedUnlocked(sd);
    taskEXIT_CRITICAL();
    return armed;
}

bool sd_card_manager_RequestStreamingLogTeardown(sd_card_manager_settings_t *sd) {
    bool mine;
    taskENTER_CRITICAL();
    mine = sd_StreamingLogArmedUnlocked(sd);
    if (mine) {
        sd->mode = SD_CARD_MANAGER_MODE_NONE;
        gStreamingLogClosePending = true;
    }
    taskEXIT_CRITICAL();
    if (mine) {
        /* Outside the critical section: not O(1), and the claim is already
         * made. Its result is not checked because a teardown is never
         * refused -- sd_UpdateSettingsImpl's #589/#1439 refusal applies only
         * to mode != NONE, and this passes NONE. */
        (void)sd_card_manager_UpdateSettings(sd);
    }
    return mine;
}

bool sd_card_manager_StreamingLogClosePending(void) {
    return gStreamingLogClosePending && !sd_card_manager_IsIdle();
}

bool sd_card_manager_IsIdle() {
    return (gSDCardData.currentProcessState == SD_CARD_MANAGER_PROCESS_STATE_IDLE ||
            gSDCardData.currentProcessState == SD_CARD_MANAGER_PROCESS_STATE_INIT);
}

/* #782: from outside the manager every stuck state looks identical - the
 * command is refused with -200 and nothing says which state refused it. The
 * switch (rather than a lookup table) is deliberate: -Wswitch is an error
 * here, so a state added without a name fails the build instead of silently
 * reporting "UNKNOWN" from the field. */
const char *sd_card_manager_GetStateName(void) {
    switch (gSDCardData.currentProcessState) {
        case SD_CARD_MANAGER_PROCESS_STATE_INIT:             return "INIT";
        case SD_CARD_MANAGER_PROCESS_STATE_MOUNT_DISK:       return "MOUNT";
        case SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK:     return "UNMOUNT";
        case SD_CARD_MANAGER_PROCESS_STATE_CURRENT_DRIVE:    return "CURDRIVE";
        case SD_CARD_MANAGER_PROCESS_STATE_CHECK_DISK_FULL:  return "CHKFULL";
        case SD_CARD_MANAGER_PROCESS_STATE_CREATE_DIRECTORY: return "MKDIR";
        case SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE:        return "OPEN";
        case SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE:    return "WRITE";
        case SD_CARD_MANAGER_PROCESS_STATE_READ_FROM_FILE:   return "READ";
        case SD_CARD_MANAGER_PROCESS_STATE_LIST_DIR:         return "LISTDIR";
        case SD_CARD_MANAGER_PROCESS_STATE_DELETE_FILE:      return "DELETE";
        case SD_CARD_MANAGER_PROCESS_STATE_FORMAT:           return "FORMAT";
        case SD_CARD_MANAGER_PROCESS_STATE_GET_SPACE:        return "GETSPACE";
        case SD_CARD_MANAGER_PROCESS_STATE_COMPUTE_CRC:      return "CRC";
        case SD_CARD_MANAGER_PROCESS_STATE_DEINIT:           return "DEINIT";
        case SD_CARD_MANAGER_PROCESS_STATE_IDLE:             return "IDLE";
        case SD_CARD_MANAGER_PROCESS_STATE_ERROR:            return "ERROR";
    }
    /* Unreachable while the switch is exhaustive; keeps the compiler happy
     * about a corrupted value read from RAM. */
    return "UNKNOWN";
}

/* #782: sd_card_manager_IsBusy() is true when EITHER the requested mode is
 * still set OR the state machine is off idle - two independent causes that
 * produce the identical -200. Reporting the state alone cannot tell
 * "mode left armed with the machine parked at IDLE" from "machine genuinely
 * stuck mid-operation", and those need different fixes. */
const char *sd_card_manager_GetModeName(void) {
    if (gpSDCardSettings == NULL) {
        return "UNINIT";
    }
    switch (gpSDCardSettings->mode) {
        case SD_CARD_MANAGER_MODE_NONE:           return "NONE";
        case SD_CARD_MANAGER_MODE_READ:           return "READ";
        case SD_CARD_MANAGER_MODE_WRITE:          return "WRITE";
        case SD_CARD_MANAGER_MODE_LIST_DIRECTORY: return "LIST";
        case SD_CARD_MANAGER_MODE_DELETE_FILE:    return "DELETE";
        case SD_CARD_MANAGER_MODE_FORMAT:         return "FORMAT";
        case SD_CARD_MANAGER_MODE_GET_SPACE:      return "GETSPACE";
        case SD_CARD_MANAGER_MODE_COMPUTE_CRC:    return "CRC";
    }
    return "UNKNOWN";
}

/* #1479: true once `ticket`'s own completion is published; *opSucceeded
 * (if not NULL) is then that operation's result. */
static bool sd_OpTicketCollect(sd_card_manager_op_ticket_t ticket,
                               bool *opSucceeded) {
    bool done = false;
    taskENTER_CRITICAL();
    const sd_op_result_t *r = &gSdOpResult[sd_OpSlot(ticket.waiter)];
    if (ticket.gen != 0u && r->gen == ticket.gen) {
        done = true;
        if (opSucceeded != NULL) {
            *opSucceeded = r->ok;
        }
    }
    taskEXIT_CRITICAL();
    return done;
}

bool sd_card_manager_WaitForCompletionPumped(sd_card_manager_op_ticket_t ticket,
                                             uint32_t timeoutMs,
                                             bool *opSucceeded) {
    /* #780: identical to WaitForCompletion, except it keeps the USB write half
     * running while it waits.
     *
     * The caller here is app_USBDeviceTask, which is BOTH the SCPI host and the
     * task that drains the USB circular buffer. Blocking it outright stops the
     * drain that the SD task needs in order to hand over its reply, so a reply
     * larger than the idle buffer could only complete by burning the full
     * timeout. Pumping breaks that cycle: the producer's chunks keep leaving.
     *
     * Poll in short slices rather than one long block; each slice pumps. The
     * slice is the resolution of the timeout, so keep it small. */
    /* #1479: no "already idle, so done" shortcut. Idle says only that SOME
     * operation finished -- possibly not this one -- which is the defect. The
     * ticket's own record is the only evidence of completion. */
    TickType_t slice = pdMS_TO_TICKS(SD_WAIT_PUMP_SLICE_MS);
    if (slice == 0u) {
        slice = 1u;                 /* never a non-blocking take -- see above */
    }
    const TickType_t limit = (timeoutMs == 0) ? portMAX_DELAY
                                              : pdMS_TO_TICKS(timeoutMs);
    /* Measure ELAPSED ticks, not slices-attempted. Counting a full slice per
     * failed take over-counts: a 2-tick take returns after between just-over-1
     * and 2 ticks of wall time (the wait starts mid-tick), so the nominal
     * timeout could expire up to ~2x early. The caller documents "up to N ms";
     * honour it. */
    /* Only the USB reply path needs pumping. A TCP-targeted reply is drained by
     * a different task, so pumping USB there is pure waste on every slice -- and
     * it is the case where this runs on app_WifiTask rather than the USB task,
     * so not pumping also keeps the common path single-task. */
    /* #1479: the ticket's transport, not the live settings, which another
     * transport's arm may already have rewritten. */
    const bool toUsb = (ticket.waiter != SD_CARD_REPLY_WIFI_TCP);
    /* #1385: the only caller is SD:LISt? (SCPI_StorageSDListDir). Over USB it
     * runs on app_USBDeviceTask, which services a reopen (fw#1361) only
     * between commands, so before this a listing kept flowing to a NEW opener
     * for as long as this wait pumped. Once a reopen edge is latched,
     * UsbCdc_ReopenAbandonInCommand() marks the reply abandoned (the mark
     * fw#1361's recovery sets for a running LIST: the producer's DataReadyCB
     * loop checks it on every attempt and the walk unwinds on the abort it
     * requests, so the listing ends and this wait completes) and drops the
     * previous opener's queued and in-flight bytes at once, and this wait
     * stops pumping. Dropping only at the recovery, after the handler
     * returned, let the in-flight write reach the new opener (bench: 1024 B
     * per cycle). The latch is left for the recovery, which still runs when
     * this command returns. A success return does NOT check the latch -- an
     * edge in the slice the listing completes in would be missed here -- so
     * the caller re-checks it after this returns true (SCPI_StorageSDListDir,
     * audit r2). */
    bool pump = toUsb;
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        /* #1479: completion is this ticket's record, checked every slice, so
         * a token drained by another transport's arm costs one slice, not the
         * whole timeout; the token itself only cuts the slice short. */
        if (sd_OpTicketCollect(ticket, opSucceeded)) {
            return true;
        }
        if (limit != portMAX_DELAY) {
            /* Wrap-safe elapsed comparison (project rule: (now - start) < window). */
            if ((TickType_t)(xTaskGetTickCount() - start) >= limit) {
                break;
            }
        }
        (void)xSemaphoreTake(gSDCardData.opCompleteSemaphore, slice);
        if (pump && UsbCdc_ReopenAbandonInCommand()) {
            pump = false;
        }
        if (pump) {
            UsbCdc_PumpWrite();
        }
    }
    /* fw#1501 r2: the ticket stays pending; the caller's
     * sd_card_manager_OpTicketCancel() tears down and then releases it. */
    LOG_E("[SD] WaitForCompletion (pumped) timeout after %u ms\r\n", timeoutMs);
    return false;
}

bool sd_card_manager_WaitForCompletion(sd_card_manager_op_ticket_t ticket,
                                       uint32_t timeoutMs,
                                       bool *opSucceeded) {
    /* #1479: same loop as the pumped wait, without the pump: the ticket's
     * record is the completion, polled every slice, and the token only ends a
     * slice early. One long take would sleep through a completion whose token
     * another transport's arm drained. */
    const TickType_t slice = pdMS_TO_TICKS(SD_WAIT_POLL_SLICE_MS);
    const TickType_t limit = (timeoutMs == 0) ? portMAX_DELAY
                                              : pdMS_TO_TICKS(timeoutMs);
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        if (sd_OpTicketCollect(ticket, opSucceeded)) {
            return true;
        }
        if (limit != portMAX_DELAY
            && (TickType_t)(xTaskGetTickCount() - start) >= limit) {
            break;
        }
        (void)xSemaphoreTake(gSDCardData.opCompleteSemaphore, slice);
    }
    /* fw#1501 r2: the ticket stays pending -- see the pumped wait. */
    {
        LOG_E("[SD] WaitForCompletion timeout after %u ms\r\n", timeoutMs);
        // Reads/LIST work but writes hang has two known causes; name both so the
        // advisory isn't misleading (bench 2026-07-14 proved the directory case).
        // #689: creating a file in a directory holding many hundreds of files is
        //       O(dir size) in FatFs and can exceed this timeout — the common
        //       cause with small SD:MAXSize + long sessions. The #689 guard now
        //       refuses before this point, so if you see this, check dir size.
        // #589: a genuinely SPI-mode-incompatible card (e.g. some A2/SDXC) whose
        //       writes hang from power-up regardless of directory size.
        // #1029: the message below used to be 192 fixed bytes (no substitutions,
        // so it truncated identically on every firing) against Logger's 125-byte
        // effective ceiling -- both remedies (the #689 fix and the wiki pointer
        // for #589) were cut. Shortened to 123 bytes total (margin 2), keeping
        // both remedies; the narrative that used to live in the message text now
        // lives only in the two comment lines above, which never reach the wire.
        LOG_E("[SD] writes hang, reads OK - dir full (#689: grow "
              "SYST:STOR:SD:MAXS/clear card) or bad card (wiki: SD-Card-Compatibility)"
              "\r\n");
        return false;  // Timeout
    }
}

sd_card_manager_op_ticket_t sd_card_manager_OpTicketOpen(
        sd_card_manager_reply_target_t waiter, sd_card_manager_mode_t mode) {
    sd_card_manager_op_ticket_t t;
    bool wasPending;
    taskENTER_CRITICAL();
    wasPending = gSdOpTicketPending;
    gSdOpTicketSeq++;
    if (gSdOpTicketSeq == 0u) {
        gSdOpTicketSeq = 1u;          /* 0 means "no ticket" */
    }
    t.gen = gSdOpTicketSeq;
    t.waiter = waiter;
    gSdOpTicket = t;
    gSdOpTicketMode = mode;
    gSdOpTicketPending = true;
    taskEXIT_CRITICAL();
    if (wasPending) {
        /* Unreachable through the claim (TryClaim refuses while a ticket is
         * pending). Said loudly: the displaced waiter will now time out. */
        LOG_E("[SD] #1479: ticket opened over an unpublished one");
    }
    return t;
}

bool sd_card_manager_OpTicketSpace(sd_card_manager_op_ticket_t ticket,
                                   uint64_t *freeBytes, uint64_t *totalBytes) {
    bool valid = false;
    uint64_t freeLocal = 0u;
    uint64_t totalLocal = 0u;
    taskENTER_CRITICAL();
    const sd_op_result_t *r = &gSdOpResult[sd_OpSlot(ticket.waiter)];
    if (ticket.gen != 0u && r->gen == ticket.gen && r->spaceValid) {
        valid = true;
        freeLocal = r->freeBytes;
        totalLocal = r->totalBytes;
    }
    taskEXIT_CRITICAL();
    if (valid) {
        if (freeBytes != NULL) {
            *freeBytes = freeLocal;
        }
        if (totalBytes != NULL) {
            *totalBytes = totalLocal;
        }
    }
    return valid;
}

void sd_card_manager_OpTicketAbandon(sd_card_manager_op_ticket_t ticket) {
    taskENTER_CRITICAL();
    if (gSdOpTicketPending && gSdOpTicket.gen == ticket.gen) {
        gSdOpTicketPending = false;
    }
    taskEXIT_CRITICAL();
}

bool sd_card_manager_GetWriteFile(char *out, size_t outLen,
                                  uint32_t *counter, uint32_t *sessionEndGen) {
    bool ok = false;
    if (out == NULL || outLen == 0U || counter == NULL || sessionEndGen == NULL) {
        return false;
    }
    out[0] = '\0';
    /* One critical section, so the path, the counter and the generation are
     * one observation. The copy is bounded by outLen (at most
     * SD_BENCH_PATH_MAX + 1 bytes for the only caller). */
    taskENTER_CRITICAL();
    size_t n = strnlen(gSDCardData.filePath, outLen);
    if (n > 0U && n < outLen) {
        memcpy(out, gSDCardData.filePath, n + 1U);
        ok = true;
    }
    *counter = gSDCardData.fileCounter;
    *sessionEndGen = gSdSessionEndGen;
    taskEXIT_CRITICAL();
    return ok;
}

void sd_card_manager_GetSessionEnd(uint32_t *counter, uint32_t *sessionEndGen,
                                   uint32_t *armSeq) {
    if (counter == NULL || sessionEndGen == NULL || armSeq == NULL) {
        return;
    }
    taskENTER_CRITICAL();
    *counter = gSdSessionEndCounter;
    *sessionEndGen = gSdSessionEndGen;
    *armSeq = gSdSessionEndArmSeq;
    taskEXIT_CRITICAL();
}

uint32_t sd_card_manager_GetPlainArmSeq(void) {
    taskENTER_CRITICAL();
    const uint32_t seq = gSdPlainArmSeq;
    taskEXIT_CRITICAL();
    return seq;
}

bool sd_card_manager_StartupDiskFull(void) {
    /* #503: true iff the most recent WRITE-mode entry was rejected by
     * the in-line disk-full pre-check (free space below minFreeBytes).
     * Cleared on every subsequent WRITE attempt (synchronously by
     * sd_card_manager_ClearStartupDiskFull below, OR asynchronously
     * by the SD task on entering CURRENT_DRIVE's WRITE branch). */
    if (gpSDCardSettings == NULL) {
        return false;
    }
    return gSDCardData.startupDiskFull;
}

void sd_card_manager_ClearStartupDiskFull(void) {
    /* #503 follow-up to PR #508: SCPI callers MUST clear this
     * synchronously before kicking off a new WRITE attempt
     * (UpdateSettings + IsWriteReady poll).  Without that, the
     * poll's early-exit branch (introduced in the same PR) reads
     * a stale `true` from a previous disk-full rejection and
     * bails out instantly — a stuck-true flag would make every
     * subsequent STR:START fail with a misleading disk-full error
     * until the SD task asynchronously reaches CURRENT_DRIVE and
     * clears the flag itself.  The SD task still clears it on
     * every WRITE entry (defense-in-depth), but the synchronous
     * pre-clear here guarantees the early-exit poll observes
     * only the CURRENT request's outcome.
     *
     * No critical section: `startupDiskFull` is a single bool
     * stored as a single byte.  PIC32MZ MIPS32 `sb` (store-byte)
     * is one instruction with no read-modify-write, so a write
     * cannot tear across task preemption.  The `volatile`
     * qualifier on the field prevents the compiler from
     * optimising the read away across cross-task boundaries.
     *
     * No NULL guard on gpSDCardSettings: gSDCardData is an
     * independent file-scope static (zero-initialised in BSS),
     * always valid memory regardless of init state.  Clearing
     * the flag pre-init is harmless — and unconditional clear
     * is correct, since gating on settings init could leave the
     * flag stuck-true if SCPI ever runs before sd init. */
    gSDCardData.startupDiskFull = false;
}

SdWriteRefuseReason sd_card_manager_WriteRefuseReason(void) {
    return gSDCardData.writeRefuseReason;
}

const char* sd_card_manager_WriteRefuseText(void) {
    switch (gSDCardData.writeRefuseReason) {
        case SD_REFUSE_BUCKETS_EXHAUSTED:
            return "every directory bucket is full - use a different directory "
                   "or clear the card";
        case SD_REFUSE_BUCKET_MKDIR:
            return "the next directory bucket could not be created - the card "
                   "may be write-protected, full or faulty";
        case SD_REFUSE_BUCKET_UNREADABLE:
            return "a directory bucket could not be read - likely a card or "
                   "filesystem fault, not a full directory";
        case SD_REFUSE_BUCKET_NOT_DIR:
            return "a file is occupying a directory-bucket name - rename or "
                   "remove it, or log to a different directory";
        case SD_REFUSE_NAME_NOT_A_FILE:
            return "the configured logging name ends in a path separator, so "
                   "it names a directory and cannot be opened as a file";
        case SD_REFUSE_TARGET_EXISTS:
            return "the target file already exists - it is not overwritten "
                   "unless SYSTem:STORage:SD:FILE asked for it";
        case SD_REFUSE_TARGET_UNREADABLE:
            return "the target could not be inspected - likely a card or "
                   "filesystem fault; refused rather than assumed absent";
        case SD_REFUSE_MANIFEST_NOT_OURS:
            return "a previous session's manifest describes this name - it is "
                   "not removed unless SYSTem:STORage:SD:FILE asked for it";
        case SD_REFUSE_AUTH_PATH_CHANGED:
            return "the overwrite permission was given for a different "
                   "directory or filename - re-send SYSTem:STORage:SD:FILE "
                   "naming the file you mean";
        case SD_REFUSE_FOREIGN_RECORD:
        case SD_REFUSE_MANIFEST_UNPARSABLE:
            /* Retired by #1367 with the foreign-manifest scan and never set;
             * kept so the values after them do not renumber. */
            return "retired refusal reason - not produced by this firmware";
        case SD_REFUSE_NAME_NOT_ASCII:
            return "the configured directory or logging name contains "
                   "non-ASCII bytes - FatFs folds case by code page and can "
                   "store a pure-ASCII 8.3 alias for such a name, which a "
                   "later session may ask for by that name";
        case SD_REFUSE_NAME_ALIAS_RISK:
            return "the configured directory or logging name contains '~', so "
                   "it may be an 8.3 alias naming a different file than it "
                   "spells - use the long name";
        case SD_REFUSE_NAME_IS_MANIFEST:
            return "the configured logging name ends in '" SD_MANIFEST_EXT
                   "', which is the manifest extension - a data file by that "
                   "name is another session's integrity record";
        case SD_REFUSE_DEFAULT_NAMES_EXHAUSTED:
            return "every default logging name (" SD_CARD_MANAGER_DEFAULT_FILE
                   " and its numbered successors) is taken - name the log with "
                   "SYSTem:STORage:SD:FILE, or delete old default logs";
        case SD_REFUSE_FOREIGN_PART:
            return "overwrite refused: a rotation-part name of the configured "
                   "logging name is another capture's file (it has its own "
                   "manifest) - choose another name, or delete that capture";
        case SD_REFUSE_NONE:
        default:
            /* The enum documents NONE as "not refused", so returning a refusal
             * phrase here would make a diagnostic read as a failure when none
             * happened -- e.g. a caller logging this outside an active refusal.
             * Say plainly that there is nothing to report. */
            return "no refusal recorded";
    }
}

void sd_card_manager_ClearWriteRefuseReason(void) {
    /* #1480: a plain aligned store of a value not first read; same rationale as
     * sd_card_manager_ClearStartupDirFull(). Every recorded refusal ends its
     * session, so nothing can be mid-way through setting it while START or
     * SD:BENCH, holding the claim, clears it before publishing MODE_WRITE. */
    gSDCardData.writeRefuseReason = SD_REFUSE_NONE;
}

bool sd_card_manager_WriteArmRefused(void) {
    return (gSDCardData.writeRefuseReason != SD_REFUSE_NONE) &&
           (gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_WRITE);
}

/* "[SD] " 5 + cmd 9 + " refused (cont): " 17 + piece 84 = 115 <= 125 */
#define SD_REFUSAL_LOG_PIECE 84u

void sd_card_manager_LogWriteRefusal(const char* cmd) {
    char piece[SD_REFUSAL_LOG_PIECE + 1u];
    const char* t = LogChunk_Skip(sd_card_manager_WriteRefuseText());
    bool first = true;
    while (*t != '\0') {
        size_t k = LogChunk_Next(t, SD_REFUSAL_LOG_PIECE);
        memcpy(piece, t, k);
        piece[k] = '\0';
        if (first) {
            LOG_E("[SD] %.9s refused: %.84s", cmd, piece);
        } else {
            LOG_E("[SD] %.9s refused (cont): %.84s", cmd, piece);
        }
        first = false;
        t = LogChunk_Skip(t + k);
    }
}

bool sd_card_manager_StartupDirFull(void) {
    /* #689: true iff the most recent WRITE-mode file create was refused
     * because the target directory already holds >= SD_CARD_MANAGER_MAX_DIR_FILES
     * files. Read by SCPI_StartStreaming to surface a precise error. Same
     * single-byte volatile/no-critical-section rationale as StartupDiskFull. */
    return gSDCardData.startupDirFull;
}

void sd_card_manager_ClearStartupDirFull(void) {
    /* #689: SCPI callers clear this synchronously before each new WRITE attempt
     * (pairs with ClearStartupDiskFull), so the STR:START poll observes only the
     * current request's outcome and a stale `true` can't reject a later start. */
    gSDCardData.startupDirFull = false;
}

void sd_card_manager_SetFailNextWrite(bool arm) {
    /* #981: bench/test-only -- see gFailNextWrite's block comment near the top
     * of this file for what this is for, why it ships in every build, and the
     * rails that bound it. Reached only from SYST:STOR:SD:FAILNext.
     *
     * Deliberately NOT refused while streaming, unlike SYST:STR:BENCHmark's
     * guard: the accounting path this exercises (the unmount drain) runs at
     * the END of a live session, so a test has to be able to arm mid-stream
     * and then stop. Arming mid-stream is also harmless now -- ordinary writes
     * cannot take the arm; see the gate at the consume site. Nothing here
     * feeds a frequency cap or a buffer partition, so there is no admitted-rate
     * invariant for a mid-session change to break -- which is the whole reason
     * those other guards exist.
     *
     * A PLAIN STORE, and that is the whole justification: the atomicity rule
     * is about the OPERATION, not about the variable. This writes a value it
     * did not first read, so it is not a read-modify-write and needs no
     * critical section -- a single aligned bool store is one instruction on
     * PIC32MZ and cannot tear. That the CONSUMER does an RMW on the same flag
     * changes nothing here: the consumer's own taskENTER_CRITICAL masks
     * interrupts, so this task cannot be scheduled inside its test-and-clear,
     * and the two can therefore never interleave. The only orderings possible
     * are "arm lands before the test" (consumed) and "arm lands after the
     * clear" (survives to the next write) -- both correct one-shot semantics.
     * Same shape as sd_card_manager_ClearStartupDirFull above; a critical
     * section here would buy nothing and cost interrupt latency. */
    gFailNextWrite = arm;
}

void sd_card_manager_SetFailNextSessionWrite(bool arm) {
    gFailNextSessionWrite = arm;
}

bool sd_card_manager_FailNextSessionWriteArmed(void) {
    return gFailNextSessionWrite;
}

void sd_card_manager_SetFailNextHoldRotationOpen(bool arm) {
    gFailNextHoldRotationOpen = arm;
}

bool sd_card_manager_FailNextHoldRotationOpenArmed(void) {
    return gFailNextHoldRotationOpen;
}

bool sd_card_manager_FailNextWriteArmed(void) {
    /* #981: true only while an arm is outstanding. It self-clears the moment a
     * teardown-drain write consumes it (the only writes that may -- see the
     * gate in SDCardWrite), so a test can read this back to confirm the
     * injection actually fired rather than inferring it. A 1 after a stop means
     * no such write had data to issue, not that it fired silently. */
    return gFailNextWrite;
}

/* #1422: FAILNext 3. Placed after FailNextWriteArmed on purpose: the #981
 * host check reads SetFailNextWrite..FailNextWriteArmed as one range and
 * requires it to hold no critical section. */
void sd_card_manager_SetFailNextCardDrop(bool arm) {
    taskENTER_CRITICAL();
    gCardDropBytesSeen = 0U;
    gFailNextCardDrop = arm;
    taskEXIT_CRITICAL();
}

bool sd_card_manager_FailNextCardDropArmed(void) {
    return gFailNextCardDrop;
}

void sd_card_manager_InvalidateCrcResult(void) {
    taskENTER_CRITICAL();
    gSDCardData.crcResultValid = false;
    taskEXIT_CRITICAL();
}

bool sd_card_manager_GetCardCapacityBytes(uint64_t *capacityBytes) {
    /* #1359: the media manager's cached geometry pointer for the SD card
     * (media index 0; SYS_FS_MEDIA_NUMBER is 1). It is NULL while the card is
     * detached. The driver fills every table entry with numBlocks =
     * discCapacity (CSD-derived, 512-byte blocks) at card init, and zeroes
     * discCapacity when init fails, so 0 here means "no usable CSD". The
     * table is written only at attach, so two plain 32-bit reads suffice. */
    uint64_t bytes = 0;
    const SYS_FS_MEDIA_GEOMETRY *geo = SYS_FS_MEDIA_MANAGER_GetMediaGeometry(0);
    if (geo != NULL && geo->geometryTable != NULL) {
        bytes = (uint64_t)geo->geometryTable[0].numBlocks *
                (uint64_t)geo->geometryTable[0].blockSize;
    }
    if (capacityBytes != NULL) {
        *capacityBytes = bytes;
    }
    return bytes != 0u;
}

bool sd_card_manager_GetCrcResult(uint32_t *crc32, uint64_t *length) {
    bool valid;
    taskENTER_CRITICAL();
    valid = gSDCardData.crcResultValid;
    if (valid) {
        if (crc32 != NULL)  { *crc32  = gSDCardData.crcResult; }
        if (length != NULL) { *length = gSDCardData.crcLength; }
    }
    taskEXIT_CRITICAL();
    return valid;
}

bool sd_card_manager_GetSpaceInfo(uint64_t *freeBytes, uint64_t *totalBytes) {
    /* Snapshot the bool + two 64-bit fields under a single critical
     * section so callers can't observe a torn intermediate value when
     * the SD task is mid-publish in CHECK_DISK_FULL or GET_SPACE.
     * The SD task writes these three fields atomically (as a triple)
     * under the same critical section in those states.  Same pattern
     * as the minFreeBytes snapshot the SD task uses on the other
     * direction. */
    uint64_t freeLocal = 0;
    uint64_t totalLocal = 0;
    bool valid = false;

    taskENTER_CRITICAL();
    valid = gSDCardData.spaceResultValid;
    if (valid) {
        freeLocal = gSDCardData.spaceResultFreeBytes;
        totalLocal = gSDCardData.spaceResultTotalBytes;
    }
    taskEXIT_CRITICAL();

    if (!valid) {
        LOG_I("SD GetSpaceInfo: result not yet available");
        return false;
    }
    if (freeBytes != NULL) {
        *freeBytes = freeLocal;
    }
    if (totalBytes != NULL) {
        *totalBytes = totalLocal;
    }
    return true;
}

/* #829: the busy predicate without the claim flag, so TryClaim can consult it
 * from inside its own critical section. */
static bool sd_card_manager_IsBusyLocked(void);

/* #829: SCPI-side exclusive claim, separate from `mode`.
 *
 * `mode` cannot be used as the claim. gpSDCardSettings ALIASES the runtime
 * config the SCPI handlers write (sd_card_manager_Init takes
 * &gpBoardRuntimeConfig->sdCardConfig, and UpdateSettings' memcpy is a
 * self-copy), and PROCESS_STATE_INIT starts work as soon as
 * `mode != MODE_NONE`. So writing mode early to reserve the manager also
 * makes the operation startable -- and app_SDCardTask (pri 5) preempts
 * app_WifiTask (pri 2), so a TCP command could have its operation begin on
 * STALE opFile/opDirectory/replyTarget before the handler filled them.
 *
 * This flag reserves the manager without arming anything. Handlers claim it,
 * fill the operands, write `mode` LAST as before, arm, and then release the
 * flag -- by which point `mode != MODE_NONE` keeps IsBusy() true, so there is
 * no gap. Error paths release it with mode still MODE_NONE.
 */
static volatile bool gSdScpiClaim = false;

bool sd_card_manager_TryClaim(void) {
    bool got;
    /* #1479: the middle term -- no waited operation's completion still
     * unpublished. A finished operation is idle (mode NONE, state IDLE) a
     * moment BEFORE it publishes; an arm in that gap would re-stamp the
     * ticket, and the old completion would then be published under the new
     * operation's name. */
    taskENTER_CRITICAL();
    got = !gSdScpiClaim && !gSdOpTicketPending && !sd_card_manager_IsBusyLocked();
    if (got) {
        gSdScpiClaim = true;
        gUsbReplyAbandoned = false;   /* fw#1361: nothing is running; a new request */
    }
    taskEXIT_CRITICAL();
    return got;
}

void sd_card_manager_ReleaseClaim(void) {
    taskENTER_CRITICAL();
    gSdScpiClaim = false;
    taskEXIT_CRITICAL();
}

/* fw#1501 r2: a timed-out wait's teardown, bound to ITS operation. While the
 * ticket is pending no other handler can claim (TryClaim), but the late
 * completion of this very operation clears `pending` -- so the teardown takes
 * the claim in the same critical section that sees the ticket still pending,
 * and holds it until `mode` is cleared. If the ticket is no longer pending,
 * this operation has ended and whatever runs now is someone else's: nothing
 * is touched. */
void sd_card_manager_OpTicketCancel(sd_card_manager_op_ticket_t ticket,
                                    sd_card_manager_settings_t *cfg) {
    bool ours;
    taskENTER_CRITICAL();
    ours = !gSdScpiClaim && gSdOpTicketPending
           && gSdOpTicket.gen == ticket.gen;
    if (ours) {
        gSdScpiClaim = true;
    }
    taskEXIT_CRITICAL();
    if (ours && cfg != NULL) {
        cfg->mode = SD_CARD_MANAGER_MODE_NONE;
        (void)sd_card_manager_UpdateSettings(cfg);
    }
    sd_card_manager_OpTicketAbandon(ticket);
    if (ours) {
        sd_card_manager_ReleaseClaim();
    }
}

/* #1629: may SD:FILE (or SD:DIRectory) stage the logging target now? Pure, so
 * the host check compiles it.
 *
 * On a powered board SD:ENAble (either value) passes the manager through
 * DEINIT and UNMOUNT_DISK on its way back to INIT (sd_ArmNeedsDeinit), and
 * IsBusy() counts both as busy. So an SD:FILE
 * sent straight after SD:ENAble 1 was refused, and the recording went to the
 * name staged before. Staging a name rewrites the settings' `file`,
 * `fileIsDefault` and `overwriteExisting`, which the SD task reads in OPEN_FILE
 * and through a session's open file. So those two settling states are
 * accepted only with no mode set, no file of a session open, and no OPEN_FILE
 * pass running (`sessionFileOpen` carries the last two): a teardown can write
 * DEINIT while a preempted OPEN_FILE pass is still building its name (#1629
 * review). A recording that is still closing and every other busy state are
 * still refused, as before. */
static bool sd_NameStageBusy(sd_card_manager_mode_t mode,
                             sd_card_manager_processState_t state,
                             bool sessionFileOpen) {
    if (mode != SD_CARD_MANAGER_MODE_NONE || sessionFileOpen) {
        return true;
    }
    switch (state) {
        case SD_CARD_MANAGER_PROCESS_STATE_IDLE:
        case SD_CARD_MANAGER_PROCESS_STATE_INIT:
        case SD_CARD_MANAGER_PROCESS_STATE_DEINIT:
        case SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK:
            return false;
        default:
            return true;
    }
}

bool sd_card_manager_NameStageBusy(void) {
    bool busy;
    taskENTER_CRITICAL();
    busy = gSdScpiClaim || (gpSDCardSettings == NULL) ||
           sd_NameStageBusy(gpSDCardSettings->mode,
                            gSDCardData.currentProcessState,
                            gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID ||
                            gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID ||
                            gSdOpenFilePass);
    taskEXIT_CRITICAL();
    return busy;
}

bool sd_card_manager_IsBusy(void) {
    if (gSdScpiClaim) {
        return true;          /* #829: reserved by a SCPI handler, not yet armed */
    }
    return sd_card_manager_IsBusyLocked();
}

unsigned sd_card_manager_DefaultNameCount(void) {
    return (unsigned)SD_CARD_MANAGER_DEFAULT_NAME_MAX;
}

static bool sd_card_manager_IsBusyLocked(void) {
    // If SD manager hasn't been initialized yet, treat as busy/unavailable.
    // Intentionally true: prevents WiFi FW update or other SPI consumers from
    // starting before SD init completes during early boot.
    if (gpSDCardSettings == NULL) {
        return true;
    }

    // Note: This function is not fully atomic (no mutex). The two checks below
    // could see inconsistent state if modified by another task between them.
    // This is acceptable for pre-operation checks where false negatives during
    // brief state transitions are tolerable.

    // Busy if any operation mode is active (WRITE, READ, LIST, DELETE, FORMAT)
    // Mode is set when operation starts and cleared when complete
    if (gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_NONE) {
        return true;
    }

    // Also check state machine for transient states during initialization
    switch (gSDCardData.currentProcessState) {
        case SD_CARD_MANAGER_PROCESS_STATE_IDLE:
        case SD_CARD_MANAGER_PROCESS_STATE_INIT:
            return false;
        default:
            return true;
    }
}


bool sd_card_manager_IsWriteReady(void) {
    return gpSDCardSettings != NULL
        && gpSDCardSettings->enable
        && gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE
        && gSDCardData.currentProcessState == SD_CARD_MANAGER_PROCESS_STATE_WRITE_TO_FILE
        && gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID;
}

/* #757: may the streaming task keep filling the SD circular buffer?
 *
 * DELIBERATELY WEAKER than sd_card_manager_IsWriteReady(). That one answers
 * "is there a file I can write to right now", which is the correct question
 * for transport health (streaming.c's #397 auto-stop must NOT think a stuck
 * open is healthy) and for the session-start latch. This one answers "will
 * anything ever consume what I put in the buffer", which is the correct
 * question for the ENCODER -- and the two differ for exactly the duration of
 * a size rotation.
 *
 * During a rotation the old handle is closed before the new one is opened, and
 * the open is slow: a FatFs create is O(N) in directory occupancy, which is
 * why the loss this fixes grew with the number of files on the card. Whatever
 * is in the buffer across that window belongs to the NEW file, so accepting
 * writes is safe.
 *
 * #824: the buffer is no longer emptied at the rotation, and it no longer has
 * to be. The header is written into the new file by OPEN_FILE on this task
 * before any buffered byte can reach it, so byte 0 is guaranteed by call
 * order rather than by handing the encoder an empty buffer.
 *
 * Returns false once the open resolves, in both directions: on success the
 * WRITE_TO_FILE arm above takes over, and on failure or teardown the flag is
 * cleared so nothing keeps buffering into a path that will never drain. */
bool sd_card_manager_IsBufferAccepting(void) {
    if (sd_card_manager_IsWriteReady()) {
        return true;
    }
    return gpSDCardSettings != NULL
        && gpSDCardSettings->enable
        && gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE
        && gSdRotating;
}

/* #703: is the SD read scratch large enough for SD:GET to make progress?
 * The read chunk is floor-aligned to SD_READ_ALIGNMENT_SIZE, so anything below
 * that yields maxRead==0 and the read bails. Reads the SAME variable the read
 * loop uses (gSdSharedBufferSize, a 32-bit aligned scalar -> atomic read on
 * PIC32MZ) so the SCPI-side pre-check faithfully mirrors what the SD task will
 * see. The floor fix keeps this true; this is the host-visible fail-loud guard. */
bool sd_card_manager_ReadBufferReady(void) {
    return gSdSharedBufferSize >= SD_READ_ALIGNMENT_SIZE;
}

/* #1279: a 32-bit aligned scalar, so a plain load is atomic on PIC32MZ; its
 * only writers are sd_card_manager_SetWriteBuffer (under wMutex) and init. */
uint32_t sd_card_manager_GetWriteBufferSize(void) {
    return gSDCardData.writeBufferSize;
}

/* #703: is an async SD op in flight that touches a STREAMING-POOL buffer the
 * partitioner (PrepareStreamingBuffers -> StreamingBufferPool_Partition) re-sizes
 * and pointer-swaps? TWO distinct-but-real hazards, hence three modes:
 *   - READ (SD:GET) and COMPUTE_CRC read the SD *circular* buffer (gSdSharedBuffer)
 *     with a chunk size computed ONCE up front — a mid-transfer swap makes their
 *     next FileRead overflow the shrunk region into adjacent partitions.
 *   - LIST_DIRECTORY does NOT read gSdSharedBuffer (it formats into the fixed
 *     512 B gSDCardData.messageBuffer). Its hazard is on the OUTPUT side: the
 *     listing chunks are written into the streaming-pool USB/WiFi *output*
 *     circular buffer (DataReadyCB -> sd_reply_write_usb/tcp ->
 *     UsbCdc_WriteToBuffer / wifi_tcp_server), the SAME buffer PrepareStreamingBuffers
 *     swaps via UsbCdc_SetWriteBuffer / wifi_tcp_server_SetWriteBuffer — a
 *     mid-listing swap races that output. (Audit note #723: the earlier comment
 *     wrongly attributed LIST's inclusion to the SD-circular read; the real reason
 *     is the output-buffer swap, so LIST correctly stays in the set.)
 * All three must block a re-partition. Deliberately NARROWER than IsBusy():
 * excludes WRITE (logging is the partition's intended consumer), GET_SPACE,
 * DELETE/FORMAT (touch no re-partitioned buffer), and post-stop unmount transients
 * (mode NONE) — so it won't spuriously reject a stream start right after an SD
 * session stops. #1337: also true, in any mode, while an aborted SD transfer is
 * still pending; see the body. */
extern bool DRV_SDSPI_AbortedXferIsPending(SYS_MODULE_OBJ object);   /* #1337 */

bool sd_card_manager_AbortedXferPending(void) {
    return DRV_SDSPI_AbortedXferIsPending(DRV_SDSPI_INDEX_0);
}

bool sd_card_manager_BufferOpInFlight(void) {
    /* #1337: an aborted SD transfer the SPI driver still holds can still write
     * its receive buffer, which may be pool memory (an SD:GET read's chunk), so
     * the pool must not be re-partitioned under it. Refused, never waited for:
     * both callers fail with an error at once, so a transfer that never lands
     * keeps refusing loudly instead of blocking the SCPI task. Whatever the SD
     * mode, since the transfer outlives the operation that started it. */
    if (sd_card_manager_AbortedXferPending()) {
        return true;
    }
    if (gpSDCardSettings == NULL) {
        return false;
    }
    switch (gpSDCardSettings->mode) {
        case SD_CARD_MANAGER_MODE_READ:
        case SD_CARD_MANAGER_MODE_COMPUTE_CRC:
        case SD_CARD_MANAGER_MODE_LIST_DIRECTORY:
            return true;
        default:
            return false;
    }
}

/* #703: non-blocking acquire of the SD op mutex (the SAME mutex the READ/LIST/CRC
 * ProcessState loops take — read_operation/list_operation — before they touch the
 * buffers the partitioner swaps: READ/CRC the SD circular, LIST the USB/WiFi output
 * circular; see sd_card_manager_BufferOpInFlight above). The streaming partitioner
 * calls this right before it re-partitions and pointer-swaps those buffers, and
 * holds it across the swap, to close the TOCTOU that BufferOpInFlight()-at-entry
 * alone leaves open: an SD op can arm on the OTHER
 * SCPI task (USB pri 7 vs TCP pri 2) between the entry check and the swap. With the
 * lock held: a swap can't begin while an op holds it (try-lock fails -> caller
 * aborts, fail-fast, no multi-second block), and an op that arms during the swap
 * blocks at its read_operation take until the swap completes -> it then computes its
 * read chunk from the NEW buffer size (consistent, no overflow). Returns true if the
 * lock was acquired (caller MUST pair with Unlock) or if the mutex doesn't exist yet
 * (early boot — no SD op machinery, nothing to guard). */
bool sd_card_manager_TryLockBuffer(void) {
    if (gSDOpMutex == NULL) {
        return true;
    }
    return xSemaphoreTake(gSDOpMutex, 0) == pdTRUE;
}

void sd_card_manager_UnlockBuffer(void) {
    if (gSDOpMutex != NULL) {
        xSemaphoreGive(gSDOpMutex);
    }
}

void sd_card_manager_AbortTransfer(void) {
    gTransferAbortRequested = true;
}

bool sd_card_manager_AbortUsbReply(void) {
    const sd_card_manager_settings_t* s = gpSDCardSettings;
    if ((s != NULL) && (s->replyTarget == SD_CARD_REPLY_USB) &&
        ((s->mode == SD_CARD_MANAGER_MODE_READ) ||
         (s->mode == SD_CARD_MANAGER_MODE_LIST_DIRECTORY))) {
        gUsbReplyAbandoned = true;
        gTransferAbortRequested = true;
        return true;
    }
    return false;
}

bool sd_card_manager_UsbReplyAbandoned(void) {
    return gUsbReplyAbandoned;
}

int sd_card_manager_GetFormatStatus(void) {
    return gFormatStatus;
}

void sd_card_manager_SetFormatPending(void) {
    gDiskFormatSectorsWritten = 0;
    gFormatSectorsEstimate = 0;
    gFormatStatus = 1;
}

void sd_card_manager_ClearFormatStatus(void) {
    gFormatStatus = 0;
}

int sd_card_manager_GetFormatProgress(void) {
    if (gFormatStatus == 2) return 100;
    if (gFormatStatus != 1 || gFormatSectorsEstimate == 0) return 0;
    uint32_t pct = (gDiskFormatSectorsWritten * 100) / gFormatSectorsEstimate;
    return (pct > 99) ? 99 : (int)pct;  // Cap at 99 until actually complete
}

size_t sd_card_manager_GetWriteBuffFreeSize() {
    static bool logged = false;
    if (!logged) {
        LOG_D("SD_MGR: GetWriteBuffFreeSize: enable=%d, mode=%d (WRITE=%d)",
              gpSDCardSettings->enable, gpSDCardSettings->mode, SD_CARD_MANAGER_MODE_WRITE);
        logged = true;
    }

    if (gpSDCardSettings->enable != 1 || gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_WRITE) {
        return 0;
    }

    // Must protect circular buffer access with mutex
    SD_TakeMutexDebug(gSDCardData.wMutex, "get_free_size");
    size_t freeSize = CircularBuf_NumBytesFree(&gSDCardData.wCirbuf);
    xSemaphoreGive(gSDCardData.wMutex);

    if (!logged) {
        LOG_D("SD_MGR: Returning freeSize=%u", freeSize);
    }

    return freeSize;
}

// --- SD Write Metrics ---
static sd_card_write_metrics_t gSdWriteMetrics = {0};

/* #1621: when the ring first held a full sector with no drain since. Written
 * only under wMutex (producer add, consumer extract, swap, and the adoption of
 * a metrics reset in sd_RingSyncEpoch). */
static bool gSdRingSectorWaiting = false;
static TickType_t gSdRingSectorSince = 0;

/* #1621 (fw#1643 r1): the metrics reset takes no mutex, because STATS:CLEar
 * runs mid-stream and the #1353 gate forbids it to block there. It bumps
 * gSdRingEpoch and stamps gSdRingResetTick together, in one critical section.
 * The note functions still run under wMutex: each first adopts a new epoch
 * (sd_RingSyncEpoch restarts the stamp from the reset), and stores a new max
 * only if the epoch is still the one its reading began in. So nothing
 * measured before a reset is recorded after it. volatile: read outside a
 * critical section, and the compiler must not move that read. */
static volatile uint32_t gSdRingEpoch = 0u;
static TickType_t gSdRingResetTick = 0;
static uint32_t gSdRingSeenEpoch = 0u;   /* under wMutex */
/* fw#1643: set by SD:BENCHmark, cleared only by the next reset (a session arm
 * or STATS:CLEar). The bench writes and drains this ring like a stream but is
 * not one, and the SD task can still be draining bench data after the bench
 * returns (its 5 s idle wait timed out, or it stalled), so no time-bracketed
 * resume is safe: nothing is stored until something that IS a session resets.
 * Changed only with an epoch bump in the same critical section, so a reading
 * that began before the change is discarded too. */
static volatile bool gSdRingPaused = false;

/* Under wMutex: adopt a reset made since this side last looked. A reset does
 * not change the ring, so gSdRingSectorWaiting stays as the last add or drain
 * left it -- it must NOT be re-derived from the level here, because the
 * consumer calls this after its extraction and would see the drained level.
 * Only the stamp moves: a sector waiting since before the reset waits from
 * the reset. A stamp already after the reset (a note that raced it) is kept.
 * Returns the epoch the caller's reading belongs to. */
static uint32_t sd_RingSyncEpoch(void) {
    taskENTER_CRITICAL();
    uint32_t epoch = gSdRingEpoch;
    TickType_t resetTick = gSdRingResetTick;
    taskEXIT_CRITICAL();
    if (epoch != gSdRingSeenEpoch) {
        gSdRingSeenEpoch = epoch;
        /* Wrap-safe "stamp is before the reset". */
        if (gSdRingSectorWaiting && ((int32_t)(gSdRingSectorSince - resetTick) < 0)) {
            gSdRingSectorSince = resetTick;
        }
    }
    return epoch;
}

/* Producer, under wMutex: the ring now holds `used` of `size` bytes. */
static void sd_NoteRingLevel(uint32_t used, uint32_t size) {
    const uint32_t epoch = sd_RingSyncEpoch();
    if (!gSdRingSectorWaiting && used >= SD_SECTOR_SIZE_BYTES) {
        gSdRingSectorWaiting = true;
        gSdRingSectorSince = xTaskGetTickCount();
    }
    /* Aligned 32-bit read; the critical section is taken only for a new max. */
    if (used > gSdWriteMetrics.ringFillMaxBytes) {
        taskENTER_CRITICAL();
        if ((epoch == gSdRingEpoch) && !gSdRingPaused
                && (used > gSdWriteMetrics.ringFillMaxBytes)) {
            gSdWriteMetrics.ringFillMaxBytes = used;
            gSdWriteMetrics.ringMinFreeBytes = (size > used) ? (size - used) : 0u;
        }
        taskEXIT_CRITICAL();
    }
}

/* Consumer, under wMutex, after an extraction (record=true) or a reset/swap
 * (record=false: discarding is not draining, so it ends the wait unmeasured).
 * What it records is the longest GAP BETWEEN DRAINS while at least a sector
 * was buffered: after each drain the stamp restarts for what is left, so a
 * backlog larger than one extraction is reported as its longest single gap,
 * not as the total time its newest bytes waited. */
static void sd_NoteRingDrained(bool record) {
    const uint32_t epoch = sd_RingSyncEpoch();
    /* After the sync, so `now` is never before the reset tick it adopted. */
    TickType_t now = xTaskGetTickCount();
    if (record && gSdRingSectorWaiting) {
        uint32_t waitedMs = (uint32_t)pdTICKS_TO_MS(now - gSdRingSectorSince);
        if (waitedMs > gSdWriteMetrics.ringDrainWaitMaxMs) {
            taskENTER_CRITICAL();
            if ((epoch == gSdRingEpoch) && !gSdRingPaused
                    && (waitedMs > gSdWriteMetrics.ringDrainWaitMaxMs)) {
                gSdWriteMetrics.ringDrainWaitMaxMs = waitedMs;
            }
            taskEXIT_CRITICAL();
        }
    }
    /* What is left waits from now. */
    gSdRingSectorWaiting =
        (CircularBuf_NumBytesAvailable(&gSDCardData.wCirbuf) >= SD_SECTOR_SIZE_BYTES);
    gSdRingSectorSince = now;
}

void sd_card_manager_TrackWrite(uint32_t sectors, bool success, uint32_t elapsedMs, bool alignedCopy) {
    taskENTER_CRITICAL();
    gSdWriteMetrics.writeCallCount++;
    gSdWriteMetrics.writeSectorCount += sectors;
    gSdWriteMetrics.writeBytesTotal += (uint64_t)sectors * 512ULL;
    if (!success) {
        gSdWriteMetrics.writeErrors++;
    }
    if (elapsedMs > gSdWriteMetrics.writeMaxLatencyMs) {
        gSdWriteMetrics.writeMaxLatencyMs = elapsedMs;
    }
    if (alignedCopy) {
        gSdWriteMetrics.writeAlignedCopies++;
    }
    taskEXIT_CRITICAL();
}

void sd_card_manager_GetWriteMetricsSnapshot(sd_card_write_metrics_t* out) {
    taskENTER_CRITICAL();
    *out = gSdWriteMetrics;
    taskEXIT_CRITICAL();
}

void sd_card_manager_ResetWriteMetrics(void) {
    taskENTER_CRITICAL();
    memset(&gSdWriteMetrics, 0, sizeof(gSdWriteMetrics));
    taskEXIT_CRITICAL();
}

void sd_card_manager_ResetRingMetrics(void) {
    /* #1621 (fw#1643 r1): a critical section only, no mutex -- STATS:CLEar
     * calls this mid-stream (tools/lint/scpi_stream_gate.py EXEMPT re-checks
     * the body). The stamp restarts lazily: the next producer add or consumer
     * drain adopts the new epoch under wMutex and counts a gap in progress
     * from gSdRingResetTick (sd_RingSyncEpoch). */
    taskENTER_CRITICAL();
    gSdWriteMetrics.ringFillMaxBytes = 0u;
    gSdWriteMetrics.ringMinFreeBytes = 0u;
    gSdWriteMetrics.ringDrainWaitMaxMs = 0u;
    gSdRingResetTick = xTaskGetTickCount();
    gSdRingPaused = false;   /* fw#1643: a reset ends a benchmark's pause */
    gSdRingEpoch++;
    taskEXIT_CRITICAL();
}

void sd_card_manager_PauseRingMetrics(void) {
    /* fw#1643: SD:BENCHmark calls this once it owns the run, and nothing in
     * the benchmark undoes it (see gSdRingPaused). A critical section only;
     * the epoch bump discards a reading begun before the pause. */
    taskENTER_CRITICAL();
    gSdRingPaused = true;
    gSdRingEpoch++;
    taskEXIT_CRITICAL();
}

