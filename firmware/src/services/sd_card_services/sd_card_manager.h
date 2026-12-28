#ifndef _SD_CARD_MANAGER_H    /* Guard against multiple inclusion */
#define _SD_CARD_MANAGER_H

#include <stdlib.h>
#include <string.h>

// Harmony
#include "configuration.h"
#include "definitions.h"
#include "services/daqifi_settings.h"
#include "Util/CircularBuffer.h"
#include "Util/SdOperand.h"   /* #1386: SD_OPERAND_MAX sizes opFile */

#define SD_CARD_MANAGER_CONF_RBUFFER_SIZE 512   // Small buffer, send directory listings in chunks
#define SD_CARD_MANAGER_CONF_WBUFFER_SIZE 65536  // 64KB DMA write buffer max (coherent, sector-aligned)
#define SD_CARD_MANAGER_MIN_WBUFFER_SIZE  512   // Min DMA write buffer (1 sector, when SD not streaming)
#define SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE (32U * 1024U)  // Default SD circular buffer size

#define SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX 40
#define SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX 40

/* #1366: the logging name a fresh boot starts on. While the session is still
 * on it (settings.fileIsDefault), START advances to the first free name in
 * default.bin, default_001.bin, ... instead of refusing an existing file.
 * See Util/SdDefaultName.h. */
#define SD_CARD_MANAGER_DEFAULT_FILE "default.bin"

/* #689 rotation-bucket directory name prefix: buckets are
 * "<prefix><%03u>" ("P001", "P002", ...). Deliberately 8.3-clean so FatFs
 * stores each as ONE directory entry; the full rationale sits with the
 * bucket machinery in sd_card_manager.c.
 *
 * IN THE HEADER, not that .c file, since #1124 r11 finding 4: the SD:DIR
 * setter must refuse a configured directory that carries a bucket's own name,
 * or the #924 manifest's recorded names stop round-tripping through
 * SD:GET/SD:CRC. That check and this prefix have to be the SAME string --
 * a second copy in the SCPI file is exactly the drift that would reopen the
 * defect while every test still passed. */
#define SD_CARD_MANAGER_BUCKET_PREFIX      "P"

// File size limits for automatic splitting (FAT32 protection)
// FAT32 max: 2^32 - 1 bytes (4GB - 1 byte)
// Safety margin: 100MB to account for filesystem metadata and overhead
#define SD_CARD_MANAGER_FAT32_MAX_FILE_SIZE 4294967295ULL  // 4GB - 1 byte
#define SD_CARD_MANAGER_FAT32_SAFETY_MARGIN (100ULL * 1024ULL * 1024ULL)  // 100MB
#define SD_CARD_MANAGER_FAT32_SAFE_MAX_FILE_SIZE (SD_CARD_MANAGER_FAT32_MAX_FILE_SIZE - SD_CARD_MANAGER_FAT32_SAFETY_MARGIN)  // 4GB - 100MB

// Performance tuning parameters
// WriteToBuffer timeout/wait removed — now non-blocking, callers use
// Streaming_WriteWithRetry for uniform backpressure across all interfaces
#define SD_CARD_MANAGER_MAX_CHUNKS_PER_CYCLE 4     // Max chunks to process per task cycle (4 * 5KB = 20KB)
#define SD_CARD_MANAGER_TASK_DELAY_MS 1            // Task delay for SD card processing (reduced from 5ms)

// Device paths for SD card operations
#define SD_CARD_MANAGER_DISK_DEV_NAME      "/dev/mmcblka1"

/* Provide C++ Compatibility */
#ifdef __cplusplus
extern "C" {
#endif

    typedef enum {
        SD_CARD_MANAGER_MODE_NONE,
        SD_CARD_MANAGER_MODE_READ,
        SD_CARD_MANAGER_MODE_WRITE,
        SD_CARD_MANAGER_MODE_LIST_DIRECTORY,
        SD_CARD_MANAGER_MODE_DELETE_FILE,
        SD_CARD_MANAGER_MODE_FORMAT,
        SD_CARD_MANAGER_MODE_GET_SPACE,
        SD_CARD_MANAGER_MODE_COMPUTE_CRC,   /**< #306: CRC32 of a stored file */
    } sd_card_manager_mode_t;

    /** #598: which interface receives async READ/LIST output data. */
    typedef enum {
        SD_CARD_REPLY_USB = 0,      /**< default - preserves legacy behavior */
        SD_CARD_REPLY_WIFI_TCP = 1,
    } sd_card_manager_reply_target_t;

    typedef struct {
        bool enable;
        sd_card_manager_mode_t mode;
        sd_card_manager_reply_target_t replyTarget;  /**< #598 */
        /* #599: TCP connection generation captured when a WIFI_TCP reply was
         * requested (SCPI GET/LIST).  sd_card_manager_DataReadyCB refuses to
         * write (and aborts the transfer) if the live connection no longer
         * matches this value, so an async GET/LIST reply cannot leak into a
         * different client that inherited the single TCP slot.  Meaningless
         * (and left 0) when replyTarget == SD_CARD_REPLY_USB. */
        uint32_t replyGeneration;
        char directory[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1];
        /* #799 part 3: transient operand directory for SD:LISt?, kept SEPARATE
         * from `directory` (the persistent working directory) for the same
         * reason #724 split opFile out of `file`: a QUERY must not change the
         * device. Listing a directory used to copy the operand into
         * `directory`, silently redirecting SD:GET / SD:DELete / SD:CRC and the
         * next logging session -- a browse or a typo repointed all of them, and
         * SD:DELete would then delete a same-named file somewhere else and
         * report success. Empty means "list the working directory". Callers
         * that want to MOVE the working directory use SD:DIRectory (part 2). */
        char opDirectory[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1];
        char file[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
        /* #724: transient operand filename for the READ (SD:GET) / COMPUTE_CRC /
         * DELETE ops. Kept SEPARATE from `file` (the persistent logging target set
         * by SD:FILE) so downloading/CRC'ing/deleting a file no longer clobbers the
         * logging target — previously all four wrote `file`, so a GET/DELETE
         * followed by an SD-armed stream (without re-setting SD:FILE) truncated the
         * just-referenced file. The READ/CRC/DELETE path construction and the INIT
         * filename validation use this field for those modes; WRITE uses `file`.
         *
         * #1386: sized for the longest path the device itself writes -- a
         * bucketed split part, "P###/" + a 40-char name + "-9999" -- not for
         * the 40-char SD:FILE limit, so every listed file can be named.
         * SD_OPERAND_MAX (Util/SdOperand.h) is that length.
         *
         * #1387: or, when `opRooted`, a path from the card ROOT -- the
         * operand arrived as "/<path>" and this holds "<path>" -- which may
         * be as long as a full directory plus a relative operand,
         * SD_OPERAND_ROOTED_MAX. */
        char opFile[SD_OPERAND_ROOTED_MAX + 1];
        /* #1387: `opFile` is relative to the card root, not to `directory`.
         * Written with opFile, under the #829 claim, by every writer of
         * opFile (SD:GET, SD:CRC, SD:DELete), so a rooted operand cannot
         * leak into the next op. */
        bool opRooted;
        /* fw#1265: the OPTIONAL host-chosen tag of
         * `SYSTem:STORage:SD:GET "f.bin",<tag>`, and whether one was given.
         * `opGetTagValid` is a separate flag because tag 0 is a real tag: "0
         * means absent" would hand a host that asked for framing the untagged
         * wire format. Both are written under the #829 claim on every ARMED
         * GET (see SCPI_StorageSDGetData), so a tagged GET cannot leak its tag
         * into a later untagged one. */
        uint32_t opGetTag;
        bool opGetTagValid;
        uint64_t maxFileSizeBytes;  // Max file size before auto-split (0 = unlimited)
        // Pre-start free-space floor (#498).  When > 0, SYST:STR:START
        // for SD-output sessions runs a SYS_FS_DriveSectorGet() check
        // and rejects with SCPI -200 if the card has fewer than this
        // many bytes free.  0 = no pre-start check (legacy behavior).
        uint64_t minFreeBytes;
        /* #958: the WRITE target is SD:BENCHmark's scratch name. Prefer a name
         * no file already uses, instead of truncating whatever is there.
         * Not a rule for every WRITE: ordinary logging opens an existing
         * target DELIBERATELY (the #689 pre-walk reopens a split part in
         * place). Default false. */
        bool uniqueTarget;
        /* ⛔ #1124 / OPERATOR RULING L=C: an existing data file is REFUSED, not
         * truncated, unless the client has explicitly asked to overwrite THIS
         * target. Staged by the optional second parameter of
         * SYSTem:STORage:SD:FILE and reported by SYSTem:STORage:SD:FILE?.
         *
         * It is bound to the NAME it authorises, which is why it rides SD:FILE
         * rather than being a global mode: a standing "overwrite anything"
         * switch would still be in force when a later SD:FILE named a
         * different file, and the user who authorised destroying `scratch.csv`
         * never authorised destroying `experiment.csv`.
         *
         * Each SD:FILE invocation fully determines it -- omitting the
         * parameter clears it -- so an existing one-argument client gets
         * refuse-by-default, which is the ruling's intent. An SD:DIR change
         * withdraws it too: the authorisation is bound to the RESOLVED target
         * (dir + file), because one granted under `scratch` must not follow a
         * later SD:DIR onto `archive/log.csv` (r19 finding 4).
         *
         * ⛔ CONSUMED AT SESSION START -- OPERATOR RULING V=A, 2026-10-28.
         * One opt-in authorises ONE session: the arm latches this into
         * gSDCardData.overwriteAuthorizedForSession and clears THIS field in
         * the same critical section, so a later session needs a fresh ",1" and
         * SD:FILE? reports 0 once consumed. It stays in force for that
         * session's own rotation parts, because the gate reads the session's
         * copy rather than this one.
         *
         * It is cleared even when the session is then refused for an unrelated
         * reason, so a retry needs a fresh ",1". The ruling accepts that trade
         * explicitly; the alternative is an authorisation that outlives the
         * failure it was granted for.
         *
         * An earlier revision of this comment said the opt-in was consumed
         * while the implementation left it persistent until renamed. The r19
         * audit found the contradiction -- the text and the code disagreed and
         * each could be cited as the specification. The ruling settled it in
         * favour of this text, and the code now matches. */
        bool overwriteExisting;
        /* #1366: true while the logging name is still the boot default, i.e.
         * no SYSTem:STORage:SD:FILE has committed a name since boot. While it
         * is true, the first open of a session picks the first FREE name in
         * default.bin, default_001.bin, ... (Util/SdDefaultName.h) and commits
         * it to `file`, so SD:FILE? reports the name the session used.
         * Cleared by any SD:FILE that commits a name -- including an explicit
         * "default.bin" -- so a name the user chose keeps the #1124
         * refuse-by-default rule exactly. Not cleared by SD:BENCHmark's
         * temporary scratch name; that path sets uniqueTarget, which the walk
         * skips. Written under the same critical section as `file`. */
        bool fileIsDefault;
        /* #1217: SD:PROTect. true = CRC checking on and every block written
         * as its own CMD24 (a stray block is refused, ~1/3 the throughput);
         * false = CRC off, CMD25 multi-block (fast, a stray block is
         * programmed). Applied by the driver at media init. Default false (#1234). */
        bool crcProtect;
    } sd_card_manager_settings_t;


    /**
     * @brief Initializes the SD card manager module with the provided settings.
     *
     * This function sets up the SD card manager by initializing internal data structures,
     * configuring the circular buffer, and preparing the module for operation.
     * It should be called before using any other functions in the SD card manager.
     *
     * @param[in] pSettings Pointer to the sd_card_manager_settings_t structure containing
     *                      configuration settings for the SD card manager.
     *
     * @return Returns true if initialization is successful; otherwise, returns false.
     *
     * @note This function is not thread-safe and should be called once during system initialization.
     */
    bool sd_card_manager_Init(sd_card_manager_settings_t *pSettings);

    /**
     * @brief Deinitializes the SD card manager module and releases resources.
     *
     * This function stops any ongoing operations, unmounts the SD card, and cleans up
     * internal data structures. After calling this function, the SD card manager functions
     * should not be used unless re-initialized with sd_card_manager_Init().
     *
     * @return Returns true if deinitialization is successful; otherwise, returns false.
     *
     * @note Ensure that all write operations are completed before calling this function
     *       to prevent data loss.
     */
    bool sd_card_manager_Deinit(void);

    /**
     * @brief Updates the settings of the SD card manager at runtime.
     *
     * This function allows changing the SD card manager's configuration while it is running.
     * It applies the new settings and reinitializes internal states as necessary.
     *
     * @param[in] pSettings Pointer to the sd_card_manager_settings_t structure containing
     *                      the new configuration settings.
     *
     * @return Returns true if the settings are updated successfully; otherwise, returns false.
     *
     * @warning Updating settings during active operations may lead to undefined behavior.
     *          It is recommended to stop ongoing operations before calling this function.
     */
    bool sd_card_manager_UpdateSettings(sd_card_manager_settings_t *pSettings);

    /**
     * @brief Processes the SD card manager's state machine.
     *
     * This function should be called periodically, preferably in the main loop or a dedicated
     * task. It handles state transitions and performs actions such as mounting the SD card,
     * reading/writing files, and handling errors.
     *
     * @note This function is non-blocking and will return immediately if no action is required.
     */
    void sd_card_manager_ProcessState(void);

    /**
     * @brief Writes data to the SD card manager's write buffer.
     *
     * This function adds data to the internal circular buffer for writing to the SD card.
     * NON-BLOCKING and all-or-nothing: if the buffer does not have enough space for the
     * full packet, it returns 0 immediately (no partial write, no wait). Retry policy
     * belongs to the caller: solo-SD streaming wraps this in Streaming_WriteWithRetry
     * (#520 backpressure); multi-output streaming intentionally does not retry (#534 —
     * drop+count so a stalled SD cannot block the USB path).
     *
     * @param[in] pData Pointer to the data to be written.
     * @param[in] len   Length of the data in bytes.
     *
     * @return len on success, 0 if the full packet did not fit (or SD not in write mode).
     *
     * @note This function is thread-safe and can be called from multiple contexts.
     *       Ensure that the SD card manager is initialized and in write mode before calling.
     */
    size_t sd_card_manager_WriteToBuffer(const char* pData, size_t len);

    /**
     * @brief Retrieves the amount of free space available in the write buffer.
     *
     * This function returns the number of bytes currently available in the SD card manager's
     * internal circular write buffer.
     *
     * @return The number of free bytes in the write buffer.
     *
     * @note This function can be used to check if there is enough space before attempting
     *       to write data using sd_card_manager_WriteToBuffer().
     */
    size_t sd_card_manager_GetWriteBuffFreeSize(void);

    /**
     * @brief Reinitialize the SD circular buffer with a new memory region.
     *
     * Called at each stream start after StreamingBufferPool re-partition.
     * Must only be called when streaming is stopped (no concurrent writes).
     *
     * @param buf   Pointer to new buffer memory (from StreamingBufferPool)
     * @param size  Buffer size in bytes
     */
    void sd_card_manager_SetCircularBuffer(uint8_t* buf, uint32_t size);

    /**
     * @brief Reinitialize the SD DMA write buffer with a new size.
     *
     * The buffer pointer comes from CoherentPool (DMA-safe).
     * Called at each stream start to optimize DMA size for active interfaces.
     * Must only be called when streaming is stopped and SD is idle.
     *
     * @param buf   Pointer to coherent buffer memory
     * @param size  Buffer size in bytes
     */
    void sd_card_manager_SetWriteBuffer(uint8_t* buf, uint32_t size);

    /**
     * #1279 r4: SD side of the coherent-DMA swap (see UsbCdc_DmaSwapAcquire).
     * Scheduler suspended only; never blocks. Acquire returns true with wMutex
     * held only if the SD write DMA region is idle; then exactly one of
     * Commit (installs the new region) or Release.
     */
    bool sd_card_manager_DmaSwapAcquire(void);
    void sd_card_manager_DmaSwapCommitAndRelease(uint8_t* buf, uint32_t size);
    void sd_card_manager_DmaSwapRelease(void);

    /**
     * @brief Checks if the SD card manager is currently idle (not processing any operation).
     *
     * @return true if idle, false if busy processing an operation
     */
    bool sd_card_manager_IsIdle(void);

    /**
     * @brief Returns the manager's current process state as a short name.
     *
     * Diagnostic only (#782). Every busy state refuses SCPI commands with the
     * same -200, so the name is what distinguishes "draining a write" from
     * "stuck unmounting". Returns a pointer to a string literal - never NULL,
     * safe to log directly.
     *
     * The value is a snapshot: the manager runs on its own task, so the state
     * may already have advanced by the time the caller uses it.
     *
     * @return State name, e.g. "IDLE", "WRITE", "UNMOUNT"
     */
    const char *sd_card_manager_GetStateName(void);

    /**
     * @brief Returns the manager's currently requested mode as a short name.
     *
     * Diagnostic only (#782), and the necessary companion to
     * sd_card_manager_GetStateName(): sd_card_manager_IsBusy() reports busy
     * when EITHER the mode is still set OR the state machine is off idle, so
     * the state alone cannot distinguish those two causes.
     *
     * Returns a pointer to a string literal - never NULL, safe to log
     * directly. "UNINIT" means settings are not yet bound.
     *
     * @return Mode name, e.g. "NONE", "WRITE", "FORMAT"
     */
    const char *sd_card_manager_GetModeName(void);

    /**
     * @brief #1479: binds one waited SD operation to its own completion.
     *
     * The completion token and lastOperationSuccess are shared by every
     * operation, so a waiter could lose its own token to another transport's
     * arm and then read that operation's result. A ticket fixes the binding:
     * the handler opens it under the claim, immediately before it writes
     * `mode`; the SD task publishes {generation, success} into the waiting
     * transport's own slot when the operation completes; and the wait accepts
     * only a record carrying its own generation. The token is only a wake-up
     * hint now.
     *
     * At most one ticket is unpublished at a time: sd_card_manager_TryClaim()
     * refuses while one is, so no new arm can re-stamp the ticket between an
     * operation going idle and its completion being published.
     */
    typedef struct {
        uint32_t gen;                                /**< 0 = no ticket */
        sd_card_manager_reply_target_t waiter;       /**< the slot it reads */
    } sd_card_manager_op_ticket_t;

    /**
     * @brief #1479: open the ticket for the operation about to be armed.
     *
     * Call with the claim held, after the operands are filled and BEFORE
     * `mode` is written (a written mode is what starts the SD task). Every
     * exit that does not reach a wait must call
     * sd_card_manager_OpTicketAbandon(); a wait that times out leaves it
     * pending, and the caller must then call sd_card_manager_OpTicketCancel().
     *
     * @param waiter  the transport the waiting handler runs on
     * @param mode    the operation being armed
     */
    sd_card_manager_op_ticket_t sd_card_manager_OpTicketOpen(
            sd_card_manager_reply_target_t waiter, sd_card_manager_mode_t mode);

    /** @brief #1479: give up a ticket whose operation was not armed or whose
     *  wait ended. A completion that arrives later publishes nothing. */
    void sd_card_manager_OpTicketAbandon(sd_card_manager_op_ticket_t ticket);

    /** @brief fw#1501 r2: after a wait timed out -- clear `mode` in `cfg` and
     *  apply it, but only while `ticket` is still pending (its operation may
     *  still run), holding the claim across the teardown so no other
     *  operation can be armed and then cleared; then abandon the ticket. */
    void sd_card_manager_OpTicketCancel(sd_card_manager_op_ticket_t ticket,
                                        sd_card_manager_settings_t *cfg);

    /** @brief #1479: the free/total bytes a completed SPACe? query published
     *  with its own result. False unless `ticket`'s record is published and
     *  holds a valid reading; the shared cache is not consulted, since another
     *  operation may have cleared it after the publish. */
    bool sd_card_manager_OpTicketSpace(sd_card_manager_op_ticket_t ticket,
                                       uint64_t *freeBytes, uint64_t *totalBytes);

    /**
     * @brief Waits for the operation `ticket` names to complete.
     *
     * @param[in]  ticket      from sd_card_manager_OpTicketOpen()
     * @param[in]  timeoutMs   Maximum time to wait in milliseconds (0 = forever)
     * @param[out] opSucceeded that operation's own result; may be NULL
     * @return true if THAT operation completed, false on timeout (the ticket
     *         is still pending: call sd_card_manager_OpTicketCancel())
     *
     * #1474: a result is final -- once it is published the operation can no
     * longer run. A drive select that failed and will be retried (#1478)
     * publishes nothing; the retry's own result does.
     */
    bool sd_card_manager_WaitForCompletion(sd_card_manager_op_ticket_t ticket,
                                           uint32_t timeoutMs,
                                           bool *opSucceeded);

    /* #780: use this instead when the CALLER is app_USBDeviceTask and the
     * operation produces a reply through sd_card_manager_DataReadyCB. That task
     * also drains the USB circular buffer, so a plain block stops the drain the
     * SD task needs to finish -- a reply larger than the idle buffer then takes
     * the full timeout to deliver. This variant pumps the USB write half while
     * waiting. WiFi/TCP callers do not need it (a different task drains).
     * #1479: same ticket contract as sd_card_manager_WaitForCompletion(). */
    bool sd_card_manager_WaitForCompletionPumped(sd_card_manager_op_ticket_t ticket,
                                                 uint32_t timeoutMs,
                                                 bool *opSucceeded);

    /**
     * @brief #1336: the path of the file a WRITE session has open, as
     * SD:LISt? spells it, with the part counter and the session-end generation
     * observed at the same instant.
     *
     * @return false (out = "") when no path is set or it does not fit outLen;
     *         a path is never truncated. counter and sessionEndGen are always
     *         written.
     */
    bool sd_card_manager_GetWriteFile(char *out, size_t outLen,
                                      uint32_t *counter, uint32_t *sessionEndGen);

    /**
     * @brief #1336: the part counter the most recent session ended with, the
     * session-end generation, and the write-arm count at that end, read
     * together.
     */
    void sd_card_manager_GetSessionEnd(uint32_t *counter, uint32_t *sessionEndGen,
                                       uint32_t *armSeq);

    /**
     * @brief #1336: the number of the last PLAIN write arm (the arm count
     * just after it). Only SD:BENCHmark arms a plain write, one at a time, so
     * the benchmark reads its own arm's number here after arming. Equal to a
     * later GetSessionEnd() armSeq means no other write was armed between.
     */
    uint32_t sd_card_manager_GetPlainArmSeq(void);

    /* #1336 (#1451 audit r4): bytes WriteToBuffer has accepted from every
     * caller since boot, modulo 2^32 -- compare differences only. */
    uint32_t sd_card_manager_GetAcceptedBytes(void);

    /**
     * @brief Whether the last WRITE-mode entry was rejected by the
     *        in-line disk-full pre-check (free space below
     *        settings.minFreeBytes).  Used by SCPI_StartStreaming to
     *        distinguish "disk full" from a generic open failure when
     *        IsWriteReady() never succeeds.  Cleared on every
     *        subsequent WRITE attempt.  See #503.
     *
     * @return true if the most recent WRITE attempt failed because of
     *         the configured minFreeBytes floor; false otherwise.
     */
    bool sd_card_manager_StartupDiskFull(void);

    /**
     * @brief Synchronously clear the disk-full flag before starting a
     *        new WRITE attempt.  Callers (e.g. SCPI_StartStreaming)
     *        MUST invoke this before sd_card_manager_UpdateSettings()
     *        when their post-update polling loop relies on
     *        StartupDiskFull() to short-circuit — otherwise a stale
     *        `true` from a prior rejection causes the poll to exit
     *        instantly before the SD task has had a chance to process
     *        the new request and clear the flag itself.  See #503,
     *        the PR #508 follow-up race fix.
     */
    void sd_card_manager_ClearStartupDiskFull(void);

    /**
     * @brief #689: true if the most recent WRITE attempt was refused because
     *        the target directory already holds >= SD_CARD_MANAGER_MAX_DIR_FILES
     *        files (FatFs file-create is O(dir size) and wedges the SD op
     *        timeout on very large directories). Read by SCPI_StartStreaming to
     *        surface a precise "directory too full" error. Cleared on every
     *        subsequent WRITE attempt.
     */
    /* #689: WHY a WRITE create was refused. The boolean below stays the control
     * signal (behaviour unchanged); this reports which condition set it, so a
     * caller can say what actually happened instead of always blaming a full
     * directory. Reported, never acted on. */
    typedef enum {
        SD_REFUSE_NONE = 0,          /* not refused */
        SD_REFUSE_BUCKETS_EXHAUSTED, /* every bucket up to the ceiling is full */
        SD_REFUSE_BUCKET_MKDIR,      /* the bucket directory could not be created */
        SD_REFUSE_BUCKET_UNREADABLE, /* a bucket could not be counted OR stat'd (FS fault) */
        SD_REFUSE_BUCKET_NOT_DIR,    /* a non-directory occupies the bucket name */
        SD_REFUSE_NAME_NOT_A_FILE,   /* #1124: the configured name ends in '/' */
        /* #1124 L=C: the target already exists and no overwrite was asked for.
         * Appended at the END -- these values cross the SCPI boundary through
         * sd_card_manager_WriteRefuseReasonText(), so renumbering would change
         * what an existing client is told. */
        SD_REFUSE_TARGET_EXISTS,
        /* #1124 L=C, FAIL CLOSED: the target could not be INSPECTED. A stat
         * fault is not an absence; treating it as one is r18 finding 3, and it
         * would let a truncation proceed beside a manifest that still
         * describes the old bytes. */
        SD_REFUSE_TARGET_UNREADABLE,
        /* #1124 L=C: a manifest exists at this target's manifest name and this
         * session cannot prove it is its own. Refused rather than deleted --
         * r18 findings 1 and 4 are both wrong-DELETION bugs reached through a
         * name, and C's answer to a destructive default is to refuse. */
        SD_REFUSE_MANIFEST_NOT_OURS,
        /* ⛔ #1124 r21 item 1: the overwrite opt-in was granted for a
         * DIFFERENT resolved path than the one about to be truncated. The
         * grant arrives in one command naming one target and is consumed
         * later, on another task; if the configured directory or name moved in
         * between, the permission is for a file nobody asked about. Refused
         * rather than re-interpreted. Appended at the END, as above: these
         * values cross the SCPI boundary. */
        SD_REFUSE_AUTH_PATH_CHANGED,
        /* RETIRED by #1367, never produced: #1124 r21 item 3's refusal when
         * another capture's manifest recorded this exact path. The foreign-
         * manifest scan that raised it was removed; such a write now shows up
         * as a failed verification of the other record. Kept so the values
         * after it do not renumber -- they cross the SCPI boundary. */
        SD_REFUSE_FOREIGN_RECORD,
        /* RETIRED by #1367, never produced: a manifest found by that scan
         * could not be read or parsed. Kept for the same reason. */
        SD_REFUSE_MANIFEST_UNPARSABLE,
        /* ⛔ #1124 r28 AUDIT HIGH, BOTH LEGS (SCPIStorageSD.c:1119 /
         * SdManifest.h:501): the configured directory or name contains '~', so
         * it may be a FatFs 8.3 ALIAS. An alias names the same file as a long
         * name while comparing textually UNEQUAL to it, and every record
         * comparison in this row is textual -- so a session configured by
         * alias can truncate a file another manifest records under its long
         * name, and a session configured by alias WRITES records that a later
         * long-named session cannot match either. Refused on the ordinary
         * creation path too, not only for the opt-in: that was the defect.
         * Appended at the END -- these values cross the SCPI boundary through
         * sd_card_manager_WriteRefuseReasonText(). */
        SD_REFUSE_NAME_ALIAS_RISK,
        /* ⛔ #1124 r28 AUDIT HIGH (sd_card_manager.c:3894): the configured
         * logging name ends in the manifest extension, so this session's own
         * manifest name would be "<name>.mfst.mfst" while the DATA file it
         * writes occupies "<name>" -- which is exactly the manifest name of a
         * differently-configured session. One session's data file is then
         * another's sidecar: recording `exp.csv.mfst` leaves
         * `exp.csv.mfst.mfst` describing it, and a later `exp.csv` session
         * recreates `exp.csv.mfst` as its own manifest while that record
         * survives, asserting the old size and CRC over unrelated bytes. */
        SD_REFUSE_NAME_IS_MANIFEST,
        /* ⛔ #1124 r30 AUDIT HIGH, blind leg (SCPIStorageSD.c:1165): the
         * configured directory or name contains non-ASCII bytes. FatFs folds
         * case by the OEM code page and can store a PURE-ASCII 8.3 alias for
         * such a name -- ExCvt[0x02] is 'E' in the CP437 table we ship, with
         * no "~N" tail -- so a later session asking for that ASCII name
         * resolves to this file through the alias while every textual record
         * comparison says they are different. Refused on the ordinary creation
         * path too, not only for the opt-in: creation is what manufactures the
         * alias. Appended at the END; these values cross the SCPI boundary. */
        SD_REFUSE_NAME_NOT_ASCII,
        /* #1366: on the default name, every candidate up to the bound
         * (SD_CARD_MANAGER_DEFAULT_NAME_MAX in sd_card_manager.c) is taken.
         * Appended at the END; these values cross the SCPI boundary. */
        SD_REFUSE_DEFAULT_NAMES_EXHAUSTED,
        /* #1367: under a ",1" grant, a rotation-part name of the configured
         * name is another session's file -- the first file of a session named
         * after it, or a part of a same-named session configured in that
         * bucket -- so the grant cannot cover truncating it. Refused at START
         * by the part-name scan, and at the truncating open by
         * SdPartGuard_Check. Appended at the END. */
        SD_REFUSE_FOREIGN_PART,
    } SdWriteRefuseReason;

    SdWriteRefuseReason sd_card_manager_WriteRefuseReason(void);

    /* Human-readable form of the above, so every caller words the same cause
     * the same way instead of each inventing its own (which is how the
     * "directory too full" wording ended up on media faults). */
    const char* sd_card_manager_WriteRefuseText(void);

    /** @brief #1480: clear the recorded refusal before a new WRITE attempt,
     *         alongside sd_card_manager_ClearStartupDirFull(), so a refused
     *         START reports only THIS request's reason. */
    void sd_card_manager_ClearWriteRefuseReason(void);

    /** @brief #1480: true when THIS write arm ended on a recorded policy
     *         refusal: a reason is recorded AND the arm is gone
     *         (`mode != MODE_WRITE`). Both, because the #689 bucket walk records
     *         a reason transiently and then succeeds on the next bucket
     *         (sd_EnterBucket resets it), with `mode` still WRITE. */
    bool sd_card_manager_WriteArmRefused(void);

    /** @brief #1480: log the recorded refusal reason in full. The reason texts
     *         run to ~200 bytes against Logger's 125-byte ceiling, so they go out
     *         as word-split LOG_E lines, the first prefixed
     *         "[SD] <cmd> refused: " and the rest "[SD] <cmd> refused (cont): ".
     *         `cmd` is at most 9 characters ("STR:START", "SD:BENCH"); test
     *         parsers key on "STR:START refused". */
    void sd_card_manager_LogWriteRefusal(const char* cmd);

    bool sd_card_manager_StartupDirFull(void);

    /** @brief #689: synchronously clear the directory-full flag before a new
     *         WRITE attempt (pairs with sd_card_manager_ClearStartupDiskFull). */
    void sd_card_manager_ClearStartupDirFull(void);

    /**
     * @brief #981: BENCH/TEST-ONLY fault injection -- force ONE SD write,
     *        issued during the NEXT teardown drain, to fail.
     *
     * This is a diagnostic, in the same category as SYSTem:STReam:BENCHmark
     * and SYSTem:STORage:SD:BENCHmark: it deliberately changes device
     * behaviour, it ships in every build, and it is documented for bench use
     * only. Production code must never call it. It exists because the SD
     * failure-accounting paths (Streaming_ReportSdDiscard in the unmount
     * drain, #915/#979) were otherwise unprovable on the bench without
     * filling a ~2 GB card at ~300-500 KB/s -- one to two hours per
     * regression run.
     *
     * NOT "whichever write comes next" -- an earlier revision of this comment
     * said that, and it was wrong in the unsafe direction. SDCardWrite() has
     * five call sites, and three of them (the ordinary WRITE_TO_FILE write
     * and both rotation-splitting drains) answer a failed write by setting
     * currentProcessState = ERROR, and the pre-existing (not introduced by
     * this hook) ERROR -> UNMOUNT_DISK -> INIT -> OPEN_FILE(WRITE_PLUS) path
     * then re-opens the SAME base filename with fileCounter reset to 0, which
     * TRUNCATES it -- destroying already-recorded data, not merely ending the
     * session. Letting an SCPI-armable, network-reachable command reach that
     * on a shipped device is exactly what this API must not do, so the
     * consume site in SDCardWrite() gates on currentProcessState ==
     * UNMOUNT_DISK: the arm can be taken ONLY by one of the two drains that
     * run inside a teardown that is already happening (a session STOP, or a
     * teardown already in flight for some other reason), never by the
     * ordinary write or a rotation drain. Neither of those two safe sites
     * sets ERROR or starts a remount, so no arm taken through this API can
     * cause the truncation above. The full call-site table, the axis this
     * corrects (accounting vs session-integrity are independent properties --
     * an earlier revision conflated them), and the coverage given up (the
     * rotation drains' #825/#838 twins stay source-review-only) are in
     * gFailNextWrite's block comment and at the consume site, both in
     * sd_card_manager.c.
     *
     * PRACTICAL CONSEQUENCE: arm whenever you like, including mid-stream --
     * ordinary writes will not take it, so streaming continues unaffected --
     * then STOP the session (or otherwise let a teardown happen). An unmount
     * drain consumes it, logs LOG_E naming this hook, reports the abandoned
     * chunk via Streaming_ReportSdDiscard, and returns -1 so its caller takes
     * its ordinary write-failure path. It is a ONE-SHOT: the arm is gone the
     * instant a qualifying write consumes it, whether or not the caller
     * recovers. It is also cleared by every reset (an explicit #409 scrub in
     * sd_card_manager_Init), so SYST:REBoot or a power cycle always disarms
     * it. If SYST:STOR:SD:FAILNext? still reads 1 after a stop, no teardown
     * write had data to issue this time -- the arm is intact; retry rather
     * than treat it as failed.
     *
     * SCPI: SYSTem:STORage:SD:FAILNext <0|1>  (2 arms the separate
     * live-session one-shot, sd_card_manager_SetFailNextSessionWrite)
     *
     * @param arm true to arm the one-shot, false to disarm without consuming.
     */
    void sd_card_manager_SetFailNextWrite(bool arm);

    /** @brief #981: true while a SetFailNextWrite arm is still outstanding;
     *         false once a write has consumed it (or it was never armed).
     *         Bench/test diagnostic only -- see above. */
    bool sd_card_manager_FailNextWriteArmed(void);

    /** @brief #1031: arm/disarm the one-shot that fails the next write of a
     *         LIVE session (SYST:STOR:SD:FAILNext 2). Bench/test only; same
     *         rails as SetFailNextWrite, without its teardown-only gate --
     *         safe since a failed session write continues the session in its
     *         next file part instead of truncating the current one. */
    void sd_card_manager_SetFailNextSessionWrite(bool arm);

    /** @brief #1031: true while a SetFailNextSessionWrite arm is outstanding. */
    bool sd_card_manager_FailNextSessionWriteArmed(void);

    /** @brief #1422: arm (true) or disarm a one-shot CARD DROP in the next
     *         live session (SYST:STOR:SD:FAILNext 3): once the session has
     *         written 64 KiB, the SD driver drops the card and holds it
     *         detached for 1.5 s. The driver acts only when it is idle at a
     *         detect poll, so a fast session may end first; the drop is then
     *         cancelled and logged (#1518). Bench/test only; same rails as the
     *         two arms above. */
    void sd_card_manager_SetFailNextCardDrop(bool arm);

    /** @brief #1422: true while a SetFailNextCardDrop arm is outstanding. */
    bool sd_card_manager_FailNextCardDropArmed(void);

    /** @brief #1437: arm/disarm the one-shot that holds the next rotation's
     *         file open, so a teardown can land inside it
     *         (SYST:STOR:SD:FAILNext 4). Bench/test only; same rails. */
    void sd_card_manager_SetFailNextHoldRotationOpen(bool arm);

    /** @brief #1437: true while a SetFailNextHoldRotationOpen arm is
     *         outstanding. */
    bool sd_card_manager_FailNextHoldRotationOpenArmed(void);

    /**
     * @brief Checks if the SD card manager is busy with an active operation.
     *
     * This should be called before starting any new SD operation to prevent
     * conflicts. Returns true if:
     * - Actively writing/logging to SD card
     * - Delete, format, list, or read operation is in progress
     *
     * @note This function is not fully atomic - it checks mode and state separately.
     *       This is acceptable for the intended use case (pre-operation check) where
     *       occasional false negatives during state transitions are tolerable.
     *
     * @return true if busy, false if available for new operations
     */
    bool sd_card_manager_IsBusy(void);

    /* #1629: IsBusy() for SD:FILE and SD:DIRectory, which only stage the
     * logging target: also false while
     * the manager settles through DEINIT/UNMOUNT with no mode set, no file
     * of a session open and no OPEN_FILE pass running (the window right after
     * SD:ENAble). */
    bool sd_card_manager_NameStageBusy(void);

    /* #1426: how many names of the default sequence (default.bin,
     * default_001.bin, ...) START's walk may commit. SD:FILE's restore of the
     * default mode accepts exactly these (SdFile_DefaultRestorable), so the
     * two use one bound. */
    unsigned sd_card_manager_DefaultNameCount(void);

/* #829: reserve the SD manager for a SCPI handler WITHOUT arming an
 * operation. `mode` cannot serve as the claim -- PROCESS_STATE_INIT starts
 * work as soon as mode != MODE_NONE, and gpSDCardSettings aliases the struct
 * the handlers write, so an early mode write would let app_SDCardTask (pri 5)
 * begin on stale operands ahead of app_WifiTask (pri 2).
 *
 * Handlers: TryClaim -> fill operands -> write mode -> arm -> ReleaseClaim.
 * Any failure after a successful claim must ReleaseClaim with mode unchanged. */
bool sd_card_manager_TryClaim(void);
void sd_card_manager_ReleaseClaim(void);

/* #824: WHAT IS THIS CALL DOING? Three entry points, and the choice decides
 * whether the rotated split files of the resulting WRITE session carry this
 * session's self-describing header.
 *
 *   ...ForStreamingLog()  arming a WRITE that IS a streaming log  -> header
 *   ...ForPlainWrite()    arming a WRITE that is NOT one          -> no header
 *   ...UpdateSettings()   not arming a write session at all       -> unchanged
 *
 * The third case is the one worth spelling out: a CONFIG SETTER such as
 * SYST:STOR:SD:MAXSize calls UpdateSettings() with `mode` already WRITE,
 * without arming anything. It must not re-answer a question only an arm can
 * answer -- doing so cost a running log its rotation headers. So "leave it
 * alone" is the default, and the two arming forms are the only things that
 * change the latch (a teardown to mode NONE also clears it).
 *
 * WHY THE KIND IS A PARAMETER, and not state inspected here: every attempt to
 * INFER it from the manager's own state was wrong in a different window.
 * A global one-shot flag set just before the arm was stealable, because
 * SYST:STOR:SD:BENCHmark took no #829 claim at the time (#736; #925 later gave
 * it one, but only across its own arm) and could consume
 * another transport's declaration (audit round 8). Testing
 * currentProcessState missed the rotation window, where the manager sits in
 * OPEN_FILE rather than WRITE_TO_FILE (round 7), and adding gSdRotating to
 * that test then let a benchmark armed DURING a rotation inherit the latch
 * (round 9). Each of those put a stale protobuf sd_metadata into a benchmark
 * output file. The caller knows; nothing else reliably does. */
bool sd_card_manager_UpdateSettingsForStreamingLog(
        sd_card_manager_settings_t *pSettings);
bool sd_card_manager_UpdateSettingsForPlainWrite(
        sd_card_manager_settings_t *pSettings);

/* #851: is the WRITE session currently armed a STREAMING LOG?
 *
 * The read side of the latch above. `mode == WRITE` alone does not say WHOSE
 * write it is -- SYST:STOR:SD:BENCHmark arms one too, and its #829 claim
 * (#925) covers only the arm, not the run -- so a caller that closes "the
 * WRITE" on the strength of the mode can tear down another consumer's file.
 * SCPI_StartStreaming needs exactly this distinction on the two abort paths
 * that run between stopping the previous session and arming its own SD.
 *
 * Latched at the arm and cleared on teardown, so it describes the session that
 * is open right now, not the last one that asked. A plain read of a volatile
 * bool: 8-bit loads are atomic on PIC32MZ and the caller pairs it with its own
 * read of `mode`, which is the same snapshot-not-a-lock contract every other
 * reader of these two fields has. */
bool sd_card_manager_WriteIsStreamingLog(void);

/* #860 / #1650: is `sd`'s armed WRITE a STREAMING LOG, right now?
 *
 * enable && mode == WRITE alone does not say WHOSE write it is: exactly two
 * sites arm WRITE, SCPI_StartStreamingClaimed()'s SD arm and
 * SYST:STOR:SD:BENCHmark, and the #851 latch above is what separates them.
 * One critical section, so the composite is a snapshot (the latch is written
 * under one in sd_UpdateSettingsImpl). O(1), never blocks. */
bool sd_card_manager_StreamingLogArmed(const sd_card_manager_settings_t *sd);

/* #860 / #1650: if `sd`'s armed WRITE is still a streaming log, CLAIM it
 * (mode = NONE, in the same critical section as the test -- the store is the
 * claim, so testing and storing separately would let a benchmark arm between
 * them and lose its session) and request the close: DEINIT -> UNMOUNT ->
 * close, which drains the ring and finishes the file and its manifest.
 * Returns whether this caller claimed it; false means it was not a streaming
 * log or another caller already claimed it.
 *
 * Does NOT wait for the close: SYST:STR:STOP waits for sd_card_manager_IsIdle
 * itself, and the #397 transport auto-stop must not, since it runs on the
 * encoder task. Never blocks: sd_UpdateSettingsImpl takes no mutex, only short
 * critical sections and a zero-timeout semaphore take, so it is safe from
 * streaming_Task. The one place both stop paths
 * tear the log down, so they cannot drift apart. */
bool sd_card_manager_RequestStreamingLogTeardown(sd_card_manager_settings_t *sd);

/* #1650: is a streaming log's close, claimed by EITHER stop path, still
 * running? True from a successful RequestStreamingLogTeardown until the
 * manager is idle (or the next operation is armed). SYST:STR:STOP waits on
 * this as well as on its own claim, so a STOP arriving after the #397
 * auto-stop still returns only once the close is done, as STOP always has. */
bool sd_card_manager_StreamingLogClosePending(void);

    /**
     * @brief #703: is the SD read scratch buffer large enough for SD:GET?
     *
     * SD:GET reads into the streaming pool's SD circular buffer, floor-aligned
     * to the read chunk size; below one alignment unit the read bails. A non-SD
     * stream can shrink that buffer, so a SCPI GET handler can call this to fail
     * loudly (synchronous SCPI error) instead of arming an async read that
     * bails silently.
     *
     * @return true if SD:GET can proceed, false if the buffer is too small
     */
    bool sd_card_manager_ReadBufferReady(void);

    /**
     * @brief Runtime size of the SD DMA write buffer, in bytes (#1279).
     *
     * The size the last partition installed (sd_card_manager_SetWriteBuffer),
     * not the compile-time ceiling SD_CARD_MANAGER_CONF_WBUFFER_SIZE. It
     * bounds every card write the logging drain issues, and auto-balance drops
     * it to SD_CARD_MANAGER_MIN_WBUFFER_SIZE whenever SD is not a streaming
     * consumer, so it is half of what SCPI_RestoreIdleSdBuffers() tests.
     */
    uint32_t sd_card_manager_GetWriteBufferSize(void);

    /**
     * @brief #703: is an SD op actively streaming into the shared SD buffer?
     *
     * True while an SD:GET read / CRC / directory LIST is in flight — the ops
     * that read into the SD circular buffer with a chunk size fixed up front.
     * The streaming partitioner must not re-size / pointer-swap that buffer
     * while one of these runs, or the stale chunk overflows adjacent partitions.
     * Narrower than sd_card_manager_IsBusy(): excludes WRITE, GET_SPACE,
     * DELETE/FORMAT and idle/unmount transients. #1337: also true, in any mode,
     * while an aborted SD transfer is still pending in the SPI driver.
     *
     * @return true if a buffer-streaming SD op is in flight
     */
    bool sd_card_manager_BufferOpInFlight(void);

    /**
     * @brief #1337: is an SD transfer the driver's watchdog gave up on still
     * pending in the SPI driver? Its DMA can still write its receive buffer,
     * which may be streaming-pool memory (an SD:GET read's chunk).
     */
    bool sd_card_manager_AbortedXferPending(void);

    /**
     * @brief #703: non-blocking acquire of the SD op mutex around a buffer swap.
     *
     * The streaming partitioner calls this immediately before it re-partitions
     * and pointer-swaps the SD circular buffer, and holds it across the swap, to
     * close the TOCTOU that a BufferOpInFlight() check at function entry leaves
     * open (an SD op can arm on the other SCPI task in the interim). Non-blocking:
     * returns false immediately if an SD READ/LIST/CRC currently holds the lock,
     * so the caller can fail-fast instead of blocking for a multi-second transfer.
     *
     * @return true if the lock was taken (caller MUST call Unlock) or the mutex
     *         does not exist yet (early boot); false if an SD op holds it.
     */
    bool sd_card_manager_TryLockBuffer(void);

    /** @brief #703: release the lock taken by sd_card_manager_TryLockBuffer(). */
    void sd_card_manager_UnlockBuffer(void);

    /**
     * @brief Checks if the SD card file is open and ready to accept write data.
     *
     * Returns true only after the file has been opened and the write buffer
     * has been cleared. Use this to defer writes that must land in the file
     * (e.g., metadata headers) rather than risk being cleared during file open.
     *
     * @return true if file is open and in WRITE_TO_FILE state, false otherwise
     */
    bool sd_card_manager_IsWriteReady(void);

    /* #757: may the streaming task keep filling the SD circular buffer?
     * Weaker than IsWriteReady: also true across a size rotation, where the
     * old handle is closed before the slow new open completes but the drained
     * buffer will still be written to the new file. Use this for the ENCODER
     * gate only -- transport health must keep using IsWriteReady, or a stuck
     * open reads as healthy. */
    bool sd_card_manager_IsBufferAccepting(void);

    /**
     * @brief Gets the result of the last GET_SPACE operation.
     *
     * Call after sd_card_manager_WaitForCompletion() returns true
     * following a MODE_GET_SPACE request.
     *
     * @param[out] freeBytes  Free bytes on the SD card
     * @param[out] totalBytes Total bytes on the SD card
     * @return true if valid result available, false otherwise
     */
    bool sd_card_manager_GetSpaceInfo(uint64_t *freeBytes, uint64_t *totalBytes);

    /**
     * @brief The card's physical capacity, from its CSD register (#1359).
     *
     * This is the whole card, not the mounted volume: SD:SPACe? reports the
     * volume, which is only as large as the partition it lives in. The value
     * is the SDSPI driver's media geometry (computed from the CSD at card
     * init), the same number FatFs's GET_SECTOR_COUNT uses to size a new
     * partition table.
     *
     * @param[out] capacityBytes  capacity in bytes; 0 on failure
     * @return false if no card is attached or its CSD gave no capacity
     */
    bool sd_card_manager_GetCardCapacityBytes(uint64_t *capacityBytes);

    /**
     * @brief Gets the result of the last COMPUTE_CRC operation (#306).
     *
     * Call after sd_card_manager_WaitForCompletion() (or poll while
     * IsBusy()) following a MODE_COMPUTE_CRC request.
     *
     * @param[out] crc32   IEEE 802.3 CRC-32 of the file contents
     * @param[out] length  File length in bytes that was hashed
     * @return true if a valid result is available, false otherwise
     */
    bool sd_card_manager_GetCrcResult(uint32_t *crc32, uint64_t *length);

    /**
     * #589/#306: drop any cached CRC result.
     *
     * Call this whenever a CRC request is REFUSED. The refusal means no new
     * checksum will be produced, and leaving the previous file's result
     * readable would let SYST:STOR:SD:CRC? hand it back as though it belonged
     * to the file just asked about -- the staleness #306 removed.
     */
    void sd_card_manager_InvalidateCrcResult(void);

    /**
     * @brief Requests abort of an in-progress SD file transfer (GET).
     *
     * Sets a flag checked by the read loop. The transfer will stop at the
     * next iteration, close the file, and return to idle. No-op if no
     * transfer is active.
     */
    void sd_card_manager_AbortTransfer(void);

    /** fw#1361 item 4: abort a GET/LIST whose reply goes to USB (a new USB
     *  opener must not receive it). Returns true if one was running. The rest
     *  of that reply is dropped, not padded: a tagged GET ends with no end
     *  line, as when the transport stops accepting bytes. */
    bool sd_card_manager_AbortUsbReply(void);

    /** fw#1361 item 4: the USB reply of the current READ/LIST was abandoned
     *  by a new USB opener; sd_card_manager_DataReadyCB sends nothing more of
     *  it. */
    bool sd_card_manager_UsbReplyAbandoned(void);

    /**
     * @brief Returns the current format operation status.
     *
     * @return 0 = idle (no format), 1 = in progress, 2 = completed OK, -1 = failed
     */
    int sd_card_manager_GetFormatStatus(void);

    /**
     * @brief Sets format status to in-progress before the SD task picks it up.
     *
     * Call from the SCPI handler immediately before setting MODE_FORMAT
     * to eliminate the race window where FORmat? would return idle.
     */
    void sd_card_manager_SetFormatPending(void);

    /**
     * @brief Clears format status back to idle (0).
     *
     * Called after FORmat? reads a terminal status (2=success, -1=failed)
     * to prevent stale results on subsequent queries.
     */
    void sd_card_manager_ClearFormatStatus(void);

    /**
     * @brief Returns estimated format progress as a percentage (0-100).
     *
     * Based on sector write counting in the disk I/O layer. Returns 0 when
     * idle or failed, 0-99 during format, 100 when complete. The estimate
     * may not be perfectly linear but gives useful progress indication.
     *
     * @return 0-100 percentage
     */
    int sd_card_manager_GetFormatProgress(void);

    /**
     * @brief Callback function invoked when data is ready after read or directory listing operations.
     *
     * This weakly linked function should be implemented by the user to handle data received
     * from read operations or directory listings. It provides the mode of operation, a pointer
     * to the data buffer, and the length of the data.
     *
     * @param[in] mode       The operation mode that triggered the callback (read or list directory).
     * @param[in] pDataBuff  Pointer to the buffer containing the data.
     * @param[in] dataLen    Length of the data in bytes.
     *
     * @note This function is called from the context of the SD card manager's state machine.
     *       Processing within this callback should be kept minimal to prevent blocking the state machine.
     *
     * @return the number of bytes the transport ACCEPTED: dataLen, or fewer
     *         when it gave up (peer stopped reading, or the requesting
     *         connection is gone), possibly 0. It was `void`; fw#1265's tagged
     *         GET needs it to know whether its padding and end line were
     *         actually taken. The untagged callers ignore it, so their path is
     *         unchanged.
     */
    size_t sd_card_manager_DataReadyCB(sd_card_manager_mode_t mode, uint8_t *pDataBuff, size_t dataLen);

    /**
     * @brief SD write metrics for diagnosing performance and errors.
     */
    typedef struct {
        uint32_t writeCallCount;      /**< Total disk_write invocations */
        uint32_t writeSectorCount;    /**< Total sectors written */
        uint64_t writeBytesTotal;     /**< Total bytes confirmed written to card */
        uint32_t writeErrors;         /**< disk_write returned error */
        uint32_t writeMaxLatencyMs;   /**< Worst-case single write latency */
        uint32_t writeAlignedCopies;  /**< Writes needing aligned buffer copy */
        /* #1621: the SD circular ring, measured where it fills and drains, so
         * "did a card stall outlast the ring" is read, not inferred. */
        uint32_t ringFillMaxBytes;    /**< Most bytes the ring held (producer side, incl. a refused add) */
        uint32_t ringMinFreeBytes;    /**< Ring free space at that high-water mark */
        uint32_t ringDrainWaitMaxMs;  /**< Longest gap between drains while a full sector was
                                           buffered: spans f_write + f_sync + a split's close/open +
                                           scheduling, unlike writeMaxLatencyMs (one disk_write) */
    } sd_card_write_metrics_t;

    /**
     * @brief Hook called from diskio.c after each disk_write().
     * @param sectors  Number of sectors in this write
     * @param success  true if write succeeded
     * @param elapsedMs  Write duration in milliseconds
     * @param alignedCopy  true if cacheable→aligned buffer copy was needed
     */
    void sd_card_manager_TrackWrite(uint32_t sectors, bool success, uint32_t elapsedMs, bool alignedCopy);

    /**
     * @brief Get atomic snapshot of SD write metrics (for SCPI stats).
     * @param out  Destination struct to fill with current values.
     */
    void sd_card_manager_GetWriteMetricsSnapshot(sd_card_write_metrics_t* out);

    /**
     * @brief Reset SD write metrics (for session start / ClearStats).
     */
    void sd_card_manager_ResetWriteMetrics(void);

    /**
     * @brief Zero the three SD ring metrics and restart the drain-gap stamp
     *        (#1621). A critical section only, no mutex: STATS:CLEar calls it
     *        mid-stream. The SD task adopts the reset under wMutex at its next
     *        add or drain. Also called at each session arm (START, THR,
     *        WIFI:FINd) after the re-partition, once the previous session has
     *        stopped.
     */
    void sd_card_manager_ResetRingMetrics(void);

    /**
     * @brief Stop recording the SD ring metrics until the next
     *        sd_card_manager_ResetRingMetrics (a session arm or STATS:CLEar)
     *        (fw#1643). SD:BENCHmark calls it, so a benchmark after STOP, and
     *        the drain of its data after it returns, leave the finished
     *        session's values alone. Critical section only. Does not clear
     *        the values.
     */
    void sd_card_manager_PauseRingMetrics(void);

    /**
     * @brief #1167: the card's free space as last read during an SD session,
     *        for SYST:STR:STATS?. No SD/SPI I/O: copies the last reading the
     *        SD task published from FatFs's in-RAM free-cluster count.
     * @param freeBytes  Free bytes at the last valid reading, or -1 if there
     *                   has been none since the stream started.
     * @param ageMs      ms since that reading (it grows while the count is
     *                   unavailable or the session has ended), or -1.
     */
    void sd_card_manager_GetSessionFree(int64_t *freeBytes, int64_t *ageMs);

    /**
     * @brief #1167: forget the free-space reading (at stream start).
     */
    void sd_card_manager_ResetSessionFree(void);

    /* #914: libscpi error codes, kept as plain ints here so this header needs
     * no SCPI dependency. SCPIInterface.c static-asserts each against the real
     * libscpi value. Three, not one: an open failure that is really a storage
     * outage must not be reported to the host as a missing file NAME -- that
     * is not coarse, it is a specific wrong answer, and it undercuts the point
     * of #914 (be MORE specific than the -200 every other SD refusal uses, not
     * differently wrong). The mapping is SdAsyncErrorForFsError() in
     * sd_card_manager.c. */
    #define SD_ASYNC_ERR_FILE_NOT_FOUND   (-256)  /* SCPI_ERROR_FILE_NAME_NOT_FOUND */
    #define SD_ASYNC_ERR_FILE_NAME_ERROR  (-257)  /* SCPI_ERROR_FILE_NAME_ERROR */
    #define SD_ASYNC_ERR_MASS_STORAGE     (-250)  /* SCPI_ERROR_MASS_STORAGE_ERROR */

    /**
     * @brief Record a SCPI error code for a failure this task detected AFTER
     *        the SCPI handler that armed the operation already returned OK
     *        (e.g. a GET whose file will not open). ONE SLOT PER REPLY TARGET,
     *        one-deep and newest-wins within a slot — see the definition in
     *        sd_card_manager.c for why the SD task cannot push into a scpi_t's
     *        error queue directly, and why the slots are per-transport.
     * @param scpiError   A negative libscpi error code (SD_ASYNC_ERR_*).
     * @param target      Which transport's reply this failure belongs to.
     * @param generation  The TCP connection generation the operation was armed
     *                    for (settings->replyGeneration, #599); 0 for USB.
     */
    void sd_card_manager_LatchAsyncError(int32_t scpiError,
                                         sd_card_manager_reply_target_t target,
                                         uint32_t generation);

    /**
     * @brief Take and clear the pending deferred error for `target`, if any.
     *        Called once per command boundary by SCPI_DrainDeferredSdError.
     * @param target      The caller's transport.
     * @param generation  The generation of the connection that issued the
     *                    caller's command (wifi_tcp_server_GetIssuerGeneration());
     *                    0 for USB.
     * @return The latched code, or 0 if nothing is pending for `target` or the
     *         pending one belongs to a previous connection — in which case it
     *         is DISCARDED, not held, since it can never match again.
     */
    int32_t sd_card_manager_TakeAsyncError(sd_card_manager_reply_target_t target,
                                           uint32_t generation);

    /* Provide C++ Compatibility */
#ifdef __cplusplus
}
#endif

#endif /* _SD_CARD_H */

/* *****************************************************************************
 End of File
 */
