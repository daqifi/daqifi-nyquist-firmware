#define LOG_LVL     LOG_LEVEL_SCPI
#define LOG_MODULE  LOG_MODULE_SCPI

/* ************************************************************************** */
/** Descriptive File Name

  @Company
    Company Name

  @File Name
    filename.c

  @Summary
    Brief description of the file.

  @Description
    Describe the purpose of this file.
 */
/* ************************************************************************** */

/* ************************************************************************** */
/* ************************************************************************** */
/* Section: Included Files                                                    */
/* ************************************************************************** */
/* ************************************************************************** */
#include "SCPIStorageSD.h"
#include "SDSuspendReasons.h"  /* #1001: measured reason strings */
#include "Util/SpiBusHealth.h"
/* #1124 r11 finding 4: SdManifest_DirShadowsBucketName, used by the SD:DIR
 * setter. Header-only, same text layer sd_card_manager.c builds its paths
 * with -- so the rule the manifest relies on is enforced from the one
 * definition, not restated here. */
#include "Util/SdManifest.h"
#include "Util/SdDefaultName.h"   /* #1426: SdFile_DefaultRestorable */
#include "Util/SdReplyFraming.h"   /* #1399: listing timeout framing */
#include "Util/SdBenchReport.h"    /* #1336: BENCH? 1 reports the file */
#include "Util/SdOperand.h"        /* #1386: operand limit + path rules */
#include "services/streaming.h"
#include "SCPIInterface.h"
#include "../sd_card_services/sd_card_manager.h"
#include "../sd_card_services/sd_get_frame.h"  /* fw#1265: sd_get_tag_parse */
#include "../wifi_services/wifi_tcp_server.h"  /* #598 ContextIsTcp */
#include "../wifi_services/wifi_manager.h"     /* #589 FW-update owner */
#include "app_freertos.h"                       /* #589 live SPI-owner test */
#include "state/data/BoardData.h"                /* #756 round 3: WAIT_POWER_UP gate */
#include "../../state/runtime/BoardRuntimeConfig.h"
#include "system/fs/sys_fs_media_manager.h"
#include "system/fs/sys_fs.h"
#include "Util/Logger.h"
#include "../UsbCdc/UsbCdc.h"
// SPI coordination removed from enable level - both WiFi and SD can be enabled concurrently
// SPI coordination handled at operation level when needed
#include <string.h>
#include "driver/sdspi/drv_sdspi.h"

/* Weak fallback: if Harmony regenerates drv_sdspi.c and removes our custom
 * DRV_SDSPI_GetCID(), the linker uses this stub instead. The SCPI command
 * returns an error rather than crashing. */
bool __attribute__((weak)) DRV_SDSPI_GetCID(uint8_t* cidBuffer, size_t bufLen) {
    (void)cidBuffer; (void)bufLen;
    return false;
}

#define SCPI_SD_LIST_TIMEOUT_MS 10000
#define SCPI_SD_DELETE_TIMEOUT_MS 5000
#define SCPI_SD_FORMAT_TIMEOUT_MS 30000
#define SCPI_SD_SPACE_TIMEOUT_MS 10000
/* #1217: SD:PROTect waits this long for the driver to drop the card for
 * re-init (one detect poll on a quiet driver, a few ms). */
#define SCPI_SD_PROTECT_APPLY_MS 2000U

/* #943: the two numbers that bound SYST:STOR:SD:BENCHmark's per-chunk write
 * loop. STALL_TIMEOUT_MS is now measured as ELAPSED TICKS since the last byte
 * the SD task accepted; until #943 the loop accumulated POLL_MS once per
 * iteration and compared that against 10000, which counted iterations and only
 * read as milliseconds because the poll is nominally 5 ms -- vTaskDelay
 * guarantees AT LEAST its argument, so under preemption 2000 iterations could
 * span far more than 10 s of wall clock.
 *
 * STALL_TIMEOUT_MS bounds the WHOLE per-chunk iteration -- acquiring the
 * shared SCPI response buffer AND getting bytes accepted by the SD task --
 * rather than each stage carrying its own separately-guessed number. An
 * earlier revision of this change gave the take a private BUF_TIMEOUT_MS of
 * 2000; that was withdrawn because no fixed number can be justified as "above
 * every legitimate peer hold" (see the loop, and the caller enumeration in
 * the #946 PR body) and two independent bounds are harder to reason about
 * than one. */
#define SCPI_SD_BENCH_STALL_TIMEOUT_MS 10000U
#define SCPI_SD_BENCH_STALL_POLL_MS    5U

/* #756 item 4 -> A (operator 2026-10-25): the bounded presence-recheck WAIT and
 * its USB pump cadence are WITHDRAWN, so SD_PRESENCE_RECHECK_BOUND_MS,
 * SD_PRESENCE_RECHECK_POLL_MS, SD_PRESENCE_PUMP_MS and the derived
 * SD_PRESENCE_PUMPS_PER_SAMPLE are gone with them rather than left defined and
 * unused -- a dead constant reads as a live one, and these four carried a long
 * justification that would have outlived the mechanism it justified.
 *
 * The reasoning they held is not lost: it is on the call site in
 * SCPI_CheckSDCardPresent(), stated as why the wait went, and the Makefile pins
 * that the function can no longer block. */

/* ************************************************************************** */
/* ************************************************************************** */
/* Section: File Scope or Global Data                                         */
/* ************************************************************************** */
/* ************************************************************************** */





/* ************************************************************************** */
/* ************************************************************************** */
// Section: Local Functions                                                   */
/* ************************************************************************** */
/* ************************************************************************** */




/* ************************************************************************** */
/* ************************************************************************** */
// Section: Interface Functions                                               */
/* ************************************************************************** */

/* ************************************************************************** */
#define LAN_ACTIVE_ERROR_MSG "\r\nError !! Please Disable LAN\r\n"
#define SD_CARD_NOT_ENABLED_ERROR_MSG "\r\nError !! Please Enabled SD Card\r\n"
#define SD_CARD_NOT_PRESENT_ERROR_MSG "\r\nError !! No SD Card Detected\r\n"

// Log format for SD busy errors - use LOG_SD_BUSY("COMMAND") for consistency.
// #782: the state/mode pair is what makes a refusal actionable - every busy
// state returns the same -200, so without it "busy" cannot be told from
// "wedged". Both are logged because IsBusy() has two independent causes.
#define LOG_SD_BUSY(cmd) LOG_E("SD:" cmd " - SD card busy, state=%s mode=%s\r\n", \
                               sd_card_manager_GetStateName(), \
                               sd_card_manager_GetModeName())

/* #589: refuse immediately when the SD task is suspended.
 *
 * While WiFi streaming (or a WiFi FW update, or the jam quarantine) owns
 * SPI4, app_SDCardTask parks in APP_SD_STATE_SUSPENDED and pumps neither
 * DRV_SDSPI_Tasks() nor sd_card_manager_ProcessState(). Arming an operation
 * then cannot work: nothing advances the state machine, so the caller waits
 * out the whole WaitForCompletion timeout (10 s for LIST/SPACe, measured
 * 10.38 s on the bench) and gets a -200 whose hint blames "#689: directory
 * too large" -- which is wrong, and reproduces on an empty card.
 *
 * Worse, sd_card_manager_UpdateSettings() parks the machine at DEINIT on the
 * way in, so every LATER command fails instantly at the IsBusy guard for the
 * rest of the session and reports a state that looks wedged.
 *
 * Refusing up front costs the caller nothing it could have had, and says
 * something true. Same spirit as #782 adding state/mode to LOG_SD_BUSY: every
 * refusal returns -200, so the log line is what makes it actionable.
 *
 * NOT applied to SYST:STOR:SD:ENAble -- that is the manual escape hatch and
 * must keep working -- nor to pure config/result reads.
 */
const char *SD_SuspendReasonText(void)
{
    /* #985: ONE flat snapshot of all four flags, taken here, ahead of every
     * branch -- and the branches below read NOTHING but these locals.
     *
     * It used to decide WHETHER it was suspended from one pair of reads
     * (app_SDCard_SpiOwnedByWifi(), which internally ORs WiFi-streaming, the
     * FW update and the quarantine, then SpiBusHealth_IsSdSuspended()) and
     * then WHICH cause to name from a second, later pair -- the quarantine
     * and the FW update, read again. The four are independent and
     * asynchronous, so a cause that ENDED between the two pairs was reported
     * as a different one: a FW update that opened the gate and completed
     * before its own re-read fell through to the WiFi-streaming string,
     * telling the operator to stop a stream that was not running. No single
     * read was wrong; the verdict was assembled out of reads taken at
     * different instants.
     *
     * A snapshot can still be STALE -- any of these can change the instant
     * after it is read -- and that is fine and unchanged: these flags are for
     * REPORTING, not synchronisation (SD_RefuseIfSuspended below says the
     * same). What a snapshot cannot be is self-contradictory. Whatever this
     * names, it observed.
     *
     * No critical section, deliberately. Each read is a plain aligned load,
     * already atomic on PIC32MZ, and a lock would not make the four MUTUALLY
     * consistent anyway -- their writers are three unsynchronised tasks, so
     * the set is never guaranteed to describe one instant. What is achievable
     * is that the verdict is built from exactly one read of each, which is
     * this.
     *
     * app_SDCard_SpiOwnedByWifi() is deliberately NOT called here: it
     * composes three of these four internally, so calling it and also reading
     * the parts is two samples of the same state, which is the defect itself.
     * Its WiFi-streaming term is exposed separately as
     * app_SDCard_WifiStreamActive() (app_freertos.c) so this can read it once
     * without duplicating the IsEnabled/ActiveInterface derivation. */
    const bool quarantined = SpiBusHealth_IsSdQuarantined();
    const bool fwUpdate    = wifi_manager_IsWifiFirmwareUpdateActive();
    const bool wifiStream  = app_SDCard_WifiStreamActive();
    const bool suspended   = SpiBusHealth_IsSdSuspended();

    /* Quarantine first: it is the one that does NOT clear on its own. */
    if (quarantined) {
        /* 76 characters, against a ceiling of 84 for THIS FILE'S callers --
         * and that scope is the whole of what has been audited, so read it
         * narrowly. Logger formats with vsnprintf(buf, LOG_MESSAGE_SIZE - 2,
         * ...), 125 bytes survive, and the longest prefix interpolating a
         * reason in SCPIStorageSD.c is 39 characters plus a CRLF. At 94 -- its
         * length until #986 -- the line was cut at "then SYST:STOR:SD:ENAb",
         * losing the command that clears a quarantine from the message whose
         * entire job is to name it.
         *
         * NOT SAFE EVERYWHERE, and an earlier revision of this comment implied
         * it was. This function is declared in the shared header, and one of
         * its callers -- SCPI_StartStreamingClaimed's #942 refusal
         * (SCPIInterface.c) -- used to interpolate it into an 88-character
         * prefix, which left 35: short of even the shortest reachable reason
         * (46), so all three were cut, the shortest included. #1000 fixed
         * that call site by shortening ITS prefix (27 characters, not the
         * reason strings here) rather than this function's return values --
         * shortening the reasons was never the available lever, since the
         * ceiling is shared across callers with different prefix costs. This
         * function's two other SCPIInterface.c callers (the "SD suspended: %s"
         * prefix, 40 characters) were already within budget for all four
         * reachable strings here (measured, not just assumed: 118 worst case
         * against the same 125-byte ceiling) and needed no change.
         *
         * NOT guarded by a test. Three attempts at one were each defeated in
         * review -- a grep for the reason's own words matched the string it
         * replaced, a hash of the function collapsed whitespace inside the
         * literals, and a copy in the test can drift from this line. #1001:
         * the strings are now macros in SDSuspendReasons.h and a
         * _Static_assert there measures each with sizeof against
         * SD_SUSPEND_REASON_MAX (76), the bound the callers' log_budget
         * annotations assume. */
        return SD_SUSPEND_REASON_QUARANTINE;
    }
    if (fwUpdate) {
        return SD_SUSPEND_REASON_FW_UPDATE;
    }
    if (wifiStream) {
        return SD_SUSPEND_REASON_WIFI_STREAM;
    }
    if (suspended) {
        /* #985: suspended, with not one of the three owners set in THIS
         * snapshot. Reachable, and until now it was the silent default.
         * app_SDCardTask publishes the flag as `state == SUSPENDED ||
         * app_SDCard_SpiOwnedByWifi()` once per loop iteration
         * (app_freertos.c), so when the owner clears, the flag stays true
         * until that task next runs, sees the bus released and leaves
         * SUSPENDED -- a window in which the pump really is parked and there
         * really is no owner to name. The old shape returned the
         * WiFi-streaming string here, asserting the one thing this snapshot
         * flatly does not show, and sending the operator to stop a stream
         * that is not running.
         *
         * Says only what was observed: the task has not resumed. 47
         * characters, one more than the WiFi-streaming string above and well
         * inside the 84 the note above derives for this file's callers. */
        return SD_SUSPEND_REASON_NOT_RESUMED;
    }
    return NULL;
}


/* #589: arm an SD operation, or report why it could not be armed.
 *
 * sd_card_manager_UpdateSettings() refuses while the SD task is suspended, and
 * NO caller historically checked its return -- so a command whose guard passed
 * and then lost a race to a WiFi FW-update or a quarantine would either report
 * SUCCESS having armed nothing (FORmat, CRC and GET return OK immediately) or
 * sit out its WaitForCompletion timeout. Both are worse than saying no.
 *
 * #964: `onRefused`, when non-NULL, runs on the REFUSAL path ONLY, and runs
 * while the claim is STILL HELD. It exists for state a caller published
 * BEFORE the arm and must retract if the arm is refused -- the same problem
 * #955 solved for `mode`, for the one field only the caller knows about.
 * FORmat is the only such caller (SCPI_StorageSDFormat publishes
 * SetFormatPending() before arming); the other five reach this through the
 * SD_ArmOrRefuse() wrapper below and pass NULL.
 *
 * Deliberately NOT unconditional. Under the claim a previously COMPLETED
 * format's terminal status (2/-1) may still be parked awaiting a FORmat?
 * read -- mode is already MODE_NONE by then, so TryClaim succeeds. Clearing
 * format state from a refused CRC/GET/LISt/DELete/SPACe would destroy a
 * result those commands never published. Only the publisher retracts.
 */
static bool SD_ArmOrRefuseWithCleanup(scpi_t *context, const char *cmd,
                                      sd_card_manager_settings_t *cfg,
                                      void (*onRefused)(void))
{
    /* #829: the arm is where ownership hands over from the SCPI claim flag to
     * `mode`. Release on BOTH paths and there is no gap: on success `mode !=
     * MODE_NONE` already keeps IsBusy() true, and on failure `mode` is put
     * back to MODE_NONE first, HERE, under the claim. Centralised so no entry
     * point can leak the flag.
     *
     * #955: that clear used to be the CALLER's, executed after this function
     * had already released. Between the release and the caller's store the
     * other SCPI transport (USB pri 7 preempts WiFi pri 2, no shared dispatch
     * mutex) could TryClaim successfully, arm its own operation, and be
     * preempted back -- whereupon the first caller's unowned store put `mode`
     * to MODE_NONE and silently killed an operation that had legitimately
     * armed. Clearing before the release closes that window: while the claim
     * is held nobody else can be the owner, and once it is released `mode` is
     * already the value the next owner may overwrite. */
    if (sd_card_manager_UpdateSettings(cfg)) {
        sd_card_manager_ReleaseClaim();
        return true;
    }
    cfg->mode = SD_CARD_MANAGER_MODE_NONE;
    /* #964: retract caller-published state HERE, under the claim, for exactly
     * the reason #955 moved the `mode` clear here -- past the release it is an
     * unowned write and can land on the NEXT owner's state. */
    if (onRefused != NULL) {
        onRefused();
    }
    sd_card_manager_ReleaseClaim();
    const char *why = SD_SuspendReasonText();
    LOG_E("SD:%s - could not arm the operation: %s\r\n", cmd,
          why ? why : "the SD task is not accepting work");
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    return false;
}

/* The five commands with no pre-arm published state. Kept as its own name so
 * their call sites stay free of a NULL that would say nothing. */
static bool SD_ArmOrRefuse(scpi_t *context, const char *cmd,
                           sd_card_manager_settings_t *cfg)
{
    return SD_ArmOrRefuseWithCleanup(context, cmd, cfg, NULL);
}

/* #829: ATOMIC claim of the SD manager, modelled on the #736 BENCH interlock.
 *
 * Every SD entry point checked sd_card_manager_IsBusy() and then wrote `mode`
 * as two separate steps. USB SCPI (pri 7) preempts WiFi SCPI (pri 2) with no
 * shared dispatch mutex, so both callers could pass the check and both write
 * the shared operand fields -- including `replyTarget`/`replyGeneration`,
 * which decide WHICH INTERFACE the reply is written to. #598/#599 guard the
 * delivery of an async reply; they do not guard this window.
 *
 * IsBusy() is true whenever `mode != MODE_NONE`, so writing `mode` IS the
 * claim. Doing both under one critical section makes exactly one caller the
 * owner; the loser refuses instead of overwriting the winner.
 *
 * Ordering matters as much as atomicity -- the #736 comment learned that the
 * hard way. Callers must claim BEFORE touching any shared field. Parsing and
 * validation may precede it (they only read the SCPI context), but every write
 * to opDirectory/opFile/opRooted/replyTarget/replyGeneration must follow it, and any
 * failure path after a successful claim must release with MODE_NONE.
 *
 * Note the pre-existing taskENTER_CRITICAL around those operand writes guards
 * a TORN write, not this race: it makes each write atomic without deciding
 * which caller's value survives.
 */
/* #1479: the transport this command waits on -- its completion slot. */
static sd_card_manager_reply_target_t SD_WaiterOf(const scpi_t *context)
{
    return wifi_tcp_server_ContextIsTcp(context) ? SD_CARD_REPLY_WIFI_TCP
                                                 : SD_CARD_REPLY_USB;
}

static bool SD_ClaimOrRefuse(scpi_t *context, const char *cmd)
{
    /* Takes no cfg/mode: the claim is a flag inside the manager, and `mode`
     * is written by the CALLER after its operands (see sd_card_manager.h).
     * Passing them here would suggest this function arms something. */
    bool busy = !sd_card_manager_TryClaim();
    if (busy) {
        /* LOG_SD_BUSY() concatenates a string LITERAL ("SD:" cmd " - ..."), so
         * it cannot take this const char* -- format the name instead. */
        LOG_E("SD:%s - SD card busy, state=%s mode=%s\r\n", cmd,
              sd_card_manager_GetStateName(),
              sd_card_manager_GetModeName());
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return false;
    }
    return true;
}

static bool SD_RefuseIfSuspended(scpi_t *context, const char *cmd)
{
    /* #1439: not powered first. The SD task parks in WAIT_POWER_UP and pumps
     * nothing, so the operation could never run: the caller would wait out
     * its timeout (LISt?, SPACe?, DELete), or get OK without waiting for an
     * operation that never happened (GET, CRC, FORmat: a GET armed in
     * STANDBY was measured to deliver nothing, then or after power-up), and
     * the manager would read as busy until power-up, refusing SD:ENAble 0.
     *
     * Strict: a power-up that is requested but not yet applied is refused
     * too. Letting it through was measured to give a silent EMPTY listing
     * (the mount loses the SPI bus to WiFi init), so the honest answer is
     * -200 until SYSTem:POWer:STATe? reads 1. */
    if (!app_SDCard_PowerAllowsSd()) {
        /* log_budget: max=9 -- cmd is a literal from the callers below, the
         * longest is "BENCHmark" */
        LOG_E("SD:%s refused - device in STANDBY; SYST:POW:STAT 1 first\r\n",
              cmd);
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return true;
    }
    /* The LIVE condition, not SpiBusHealth_IsSdSuspended(): the SD task runs
     * at priority 5 and this runs at 7, so a single USB packet holding
     * `STR:INT 1`, `STR:START ...` and an SD command can execute end to end
     * before the SD task next runs and publishes anything. The flag is right
     * for REPORTING what the task is doing; for REFUSING, the question is
     * whether WiFi owns the bus now, which is answerable directly. */
    if (!app_SDCard_SpiOwnedByWifi() && !SpiBusHealth_IsSdSuspended()) {
        return false;
    }
    const char *why = SD_SuspendReasonText();
    LOG_E("SD:%s refused - SD suspended: %s\r\n", cmd,
          why ? why : "SPI4 is owned elsewhere");
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    return true;
}

/**
 * @brief Check if SD card media is present
 * @param context SCPI context for error reporting
 * @return true if present, false if not (error already pushed to context)
 *
 * #756 Part A: a negative read here can be STALE, not just false. The SDSPI
 * detect FSM polls at a fast 1 s cadence normally, but backs off to as much as
 * 5 s after DRV_SDSPI_DETECT_BACKOFF_AFTER_POLLS (10) consecutive no-card
 * polls, so a card inserted during the backoff can read DETACHED for seconds.
 *
 * SO THIS KICKS THE DETECT POLL AND DOES NOT WAIT. The kick
 * (DRV_SDSPI_DetectPollExpireNow) expires the backoff immediately, so the next
 * query sees the true state; this call answers from what is known NOW.
 *
 * ⛔ A BOUNDED RE-CHECK WAIT WAS TRIED HERE OVER THREE ROUNDS AND WITHDRAWN --
 * operator ruling 2026-10-25 (item 4 -> A), recorded on PR #1094 and on #756.
 * It is worth saying why, because "just wait a bit for the card" is the obvious
 * design and it is wrong:
 *
 *   - Over USB this function runs ON the USB task, so every tick waited is a
 *     tick not spent draining the CDC. With SD enabled, no card, and a USB
 *     stream running, SD:LISt?/SPACe? parked that task: the ring filled, the
 *     encoder blocked, and the sample pool overflowed. ACQUIRED SAMPLES LOST.
 *     Pumping USB inside the wait reduced the window 20x and did not change
 *     the kind of defect -- a smaller permanent loss is still permanent, which
 *     is what the round-3 HIGH said.
 *   - The wait re-entered the SCPI layer, so SD:FILE ownership had to be
 *     revalidated after it: the wait created the invariant it then had to
 *     defend (round-4 HIGH).
 *   - It was gated to exclude TCP, and #756's originally reported symptom came
 *     in over TCP -- and the issue's own first line records that symptom as not
 *     reproducible on main. The wait never covered the case that motivated it.
 *
 * The client retries both SDKs already perform (SD_LIST_MAX_RETRIES,
 * SdCardOperations.cs:53) are what cover a slow init, not a longer bound here.
 *
 * ⚠ The remaining question -- "is this answer FRESH?" -- is deliberately NOT
 * answered by this call, and is not meant to be. It belongs to the two tickets
 * this ruling filed: one for a free-space reading during an SD logging run, one
 * for a status query that reports the AGE of its presence answer. A caller that
 * needs freshness should use that, not a call that blocks to manufacture it.
 *
 * Pinned in tests/host/Makefile: this function must contain no delay, no USB
 * pump and no loop, checked on COMMENT-STRIPPED source -- so that explaining
 * the withdrawal here cannot trip the pin that enforces it.
 */
static bool SCPI_CheckSDCardPresent(scpi_t *context) {
    if (SYS_FS_MEDIA_MANAGER_MediaStatusGet(SD_CARD_MANAGER_DISK_DEV_NAME)) {
        return true;
    }

    /* ⛔ #756 item 4 -> A, OPERATOR RULING 2026-10-25 (recorded on this PR and
     * on #756): the bounded re-check WAIT is WITHDRAWN. The kick stays; nothing
     * blocks. A negative answer may therefore be the last-known state, and the
     * NEXT query sees the kicked result.
     *
     * Why the wait went, in the order the evidence arrived:
     *   - r3 HIGH, both legs: the pump REDUCES the stale window; the finding was
     *     that the loss is PERMANENT, and a smaller permanent window is still
     *     permanent. Shrinking it was never the fix.
     *   - r4 HIGH, both legs: the wait re-entered the SCPI layer, so SD:FILE
     *     ownership had to be revalidated after it -- the wait created the
     *     invariant it then had to defend.
     *   - #756's own first line records the originally reported symptom as NOT
     *     reproducible on main, and it was reported over WiFi/TCP, which the
     *     wait had already excluded. So the wait was never covering the case it
     *     was asked to cover.
     *
     * This also makes USB and TCP behave identically, which they did not while
     * the withdrawn gate excluded only TCP. "Is it fresh?" is a question for
     * the two follow-up tickets this ruling filed, not a property of this call:
     * one for a free-space reading during a logging run, one for a status query
     * that reports the AGE of its presence answer. */
    DRV_SDSPI_DetectPollExpireNow(0);
    LOG_E("SD - No SD card detected\r\n");
    context->interface->write(context, SD_CARD_NOT_PRESENT_ERROR_MSG, strlen(SD_CARD_NOT_PRESENT_ERROR_MSG));
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    return false;
}


/* #612: shared validation for SCPI-provided SD file/directory names. The
 * rules and their history live with the function, in Util/SdOperand.h
 * (#1386 moved it there so the host suite compiles the real predicate). */
static bool SD_ValidatePathParam(const char *p, size_t len, bool isFileName)
{
    return SdOperand_ValidatePath(p, len, isFileName);
}

/* #747: SYST:STOR:SD:LISt? prints every entry as "<directory>/<name>", but the
 * operand sites below prepend the configured directory themselves — so handing
 * back the exact string the device just printed builds "DAQiFi/DAQiFi/<name>"
 * and the open fails. Before #914, ANY open failure on this path answered
 * SD:GET with a bare __END_OF_FILE__ and left SYST:ERR? reading "No error" —
 * indistinguishable from an empty file, which is what made #747 read as a
 * device fault rather than a rejected path. Since #914 the TERMINATOR is
 * unchanged — still a bare __END_OF_FILE__, the marker every shipped client
 * recognises, so the reply still ends promptly — but the failure is no longer
 * silent: the SD task latches -256 "File name not found" and the owning
 * transport announces it at its next command boundary (also readable via
 * SYST:ERR?; SYST:LOG? names the underlying filesystem error) — loud, but
 * still a failure. This function is what makes the double-prefixed case above
 * actually OPEN instead: it strips the redundant "<directory>/" so the
 * round-trip succeeds outright. An operand this function does NOT recognize
 * (e.g. SD:LISt? "OTHER" then SD:GET "OTHER/f.csv", where OTHER is not the
 * configured directory) still hits the #914 loud-failure path, not this one —
 * restoring that round-trip is #914 Part B, tracked separately.
 *
 * Accept the round-trip form by dropping ONE leading "<directory>/". Traversal
 * stays impossible: the prefix must match the device's own configured
 * directory exactly, and SD_ValidatePathParam still rejects absolute paths and
 * "." / ".." segments in what remains.
 *
 * Case-sensitive on purpose — this normalizes the exact form the device emits,
 * not arbitrary user spellings. Returns the (possibly advanced) pointer and
 * updates *pLen. */
/* ⛔⛔ #1124 r21 AUDIT HIGH (:972, blind leg): THE CONFIGURED-DIRECTORY
 * GENERATION.
 *
 * SD:FILE resolves its operand against the configured directory EARLY --
 * SD_StripConfiguredDir() accepts the "<dir>/<name>" form SD:LISt? prints --
 * and commits the name plus its overwrite authorisation LATE, in a critical
 * section near the end. Between those two points the function leaves the
 * critical section several times (SCPI_ParamCharacters, SD_ValidatePathParam,
 * the opt-in parse), and USB SCPI at priority 7 preempts WiFi SCPI at 2 with
 * no cross-transport dispatch mutex. So:
 *
 *   SD:FILE "D1/log.csv",1   strips against D1 -> "log.csv"
 *   (preempted)  SD:DIR D2   commits a new directory
 *   SD:FILE resumes          commits "log.csv" + the grant, now under D2
 *
 * The client authorised D1/log.csv and D2/log.csv became overwritable. Same
 * class as r20 item 1, which bound the grant to its resolved path on the SD
 * side; this is the SCPI side of the same hole, and the r19 "SD:DIR withdraws
 * the authorisation" rule does not close it because the withdrawal happens
 * BEFORE the late commit re-grants it.
 *
 * A counter rather than re-reading the directory and comparing strings: the
 * question is "did it CHANGE", and two edits that return to the same value
 * must still invalidate a resolution made between them. Incremented inside
 * the same critical section as every directory write, so a reader cannot see
 * a new directory with an old generation. Wrapping is harmless -- the compare
 * is for equality, and 2^32 directory writes between two statements of one
 * function is not a reachable state. */
static volatile uint32_t gSdDirGeneration = 0u;

/* ⛔⛔ #1124 r22 AUDIT HIGH (:2862): does `dir` carry a form where the TEXT
 * and the PATH can diverge?
 *
 * The foreign-record guard compared recorded names textually, and every record
 * this firmware writes is canonical, so that is sound -- while the configured
 * directory is itself canonical. (#1367 removed that guard. This refusal is
 * kept: the grant-subject compare and the recorded-part check still compare
 * paths textually, and relaxing it would change what the setter accepts.) These forms break it, because FatFs resolves
 * them and the text does not:
 *   - "D//sub"   a duplicated separator: an empty path component
 *   - "D/./sub"  or "D/../sub": '.' and '..' components
 *   - "D/"       a trailing separator
 * SdManifest_CanonicalDirLen strips a trailing slash at every construction, so
 * that one is already handled downstream -- it is refused here anyway, because
 * the point of this predicate is that the GRANT is only given where the
 * comparison it relies on is exact, and listing all four keeps that argument
 * readable rather than depending on which ones happen to be absorbed.
 *
 * ⚠ REFUSE THE FORM, DO NOT MODEL THE EQUIVALENCE. Normalising here, or
 * teaching the comparator FatFs's full equivalence set, is the treadmill that
 * cost rounds 16-19. Refusing the handful of spellings where text and path
 * part company is bounded, checkable, and only ever costs an opt-in. */
static bool SD_DirHasNonCanonicalForm(const char *dir)
{
    size_t len;

    if (dir == NULL) {
        return false;
    }
    len = strlen(dir);
    if (len == 0u) {
        return false;
    }
    /* ⛔⛔ #1124 r24 AUDIT HIGH (:1111): '~' ANYWHERE IN THE DIRECTORY, TOO.
     *
     * r22 refused the opt-in for a '~' in the FILENAME, because a FatFs 8.3
     * alias names the same file as a long name while comparing unequal to it.
     * I applied that to the name and stopped there -- but the guard compares
     * whole PATHS, so an alias in a DIRECTORY component diverges in exactly
     * the same way and by exactly the same mechanism. A restriction derived
     * from a property of path text has no business being scoped to one
     * component of the path.
     *
     * Checked over the whole string rather than per component: '~' is not
     * legal in any position for this purpose, so there is nothing a split
     * would add. */
    if (strchr(dir, '~') != NULL) {
        return true;
    }
    /* ⛔⛔ #1124 r25 AUDIT HIGH (SdManifest.h:258): NON-ASCII IS A FORM WE
     * REFUSE, because our case-folding and FatFs's do not agree on it.
     *
     * SdManifest_FoldChar folds ASCII only -- 'A'-'Z' -> 'a'-'z' -- and says so
     * in its own header. FatFs on a FAT volume folds the OEM code page (CP437
     * here), where e.g. 0x82 and 0x90 are the same character and our folder
     * leaves them distinct. So two names FatFs considers equal compare unequal
     * to us, which is the same divergence as an 8.3 alias and the same
     * consequence: a record naming our file is not matched.
     *
     * ⚠ REFUSE THE FORM; DO NOT MODEL CP437. Teaching the comparator a code
     * page would mean carrying a 128-entry table that has to agree with
     * whatever FF_CODE_PAGE is set to -- a fifth naming rule, and one that
     * silently goes wrong if that setting changes. Refusing the grant for a
     * non-ASCII name costs nothing anyone needs: this is the destructive
     * opt-in, not ordinary logging, which still accepts these names.
     *
     * Bytes are tested unsigned: `char` is signed on this target, so a plain
     * `c > 0x7E` comparison would be FALSE for every high byte -- the check
     * would pass everything it exists to catch. */
    {
        const unsigned char *u = (const unsigned char *)dir;
        size_t i;
        for (i = 0u; u[i] != '\0'; i++) {
            if ((u[i] < 0x20u) || (u[i] > 0x7Eu)) {
                return true;
            }
        }
    }
    if (dir[len - 1u] == '/') {
        return true;                    /* trailing separator */
    }
    if (strstr(dir, "//") != NULL) {
        return true;                    /* empty component */
    }
    /* '.' or '..' as a whole component, at any position. */
    {
        const char *p = dir;
        while (p != NULL) {
            const char *end = strchr(p, '/');
            const size_t seg = (end != NULL) ? (size_t)(end - p) : strlen(p);
            if ((seg == 1u && p[0] == '.')
                    || (seg == 2u && p[0] == '.' && p[1] == '.')) {
                return true;
            }
            p = (end != NULL) ? (end + 1) : NULL;
        }
    }
    return false;
}

/* ⛔⛔ #1124 r21 AUDIT HIGH (:2874): does any component of `dir` wear a
 * ROTATION BUCKET's name?
 *
 * (#1367 removed the foreign-record scan this was written for. The narrowing
 * is kept so the opt-in's accepted set does not change; the text below is the
 * original reasoning.)
 *
 * This exists to NARROW the overwrite opt-in rather than widen the
 * foreign-record scan, which is the agreed shape. The scan looks for foreign
 * manifests in the CONFIGURED directory, and that is only the complete set of
 * relevant places while two things hold: the configured directory is not
 * itself a bucket (if SD:DIR were `D/P001`, the manifest owning the records in
 * it lives in the PARENT, `D`, which is not scanned), and the configured name
 * carries no subdirectory (`sub/exp.csv` puts our manifest in `D/sub`, also
 * not scanned). Refusing the OPT-IN in both cases restores the invariant
 * without a recursive walk -- and only the opt-in is refused, so ordinary
 * refuse-by-default logging in such a layout keeps working exactly as before.
 *
 * Derived from SD_CARD_MANAGER_BUCKET_PREFIX and case-folded, and it accepts
 * the prefix plus ONE OR MORE digits rather than exactly the three that
 * "%03u" emits today: over-matching only refuses a few more opt-ins, which is
 * the safe direction for a destructive grant, and it keeps holding if the
 * bucket ceiling ever passes 999. */
static bool SD_DirHasBucketComponent(const char *dir)
{
    const char bucketChar = SD_CARD_MANAGER_BUCKET_PREFIX[0];
    const char *p = dir;

    if (dir == NULL) {
        return false;
    }
    while (*p != '\0') {
        const char *end = strchr(p, '/');
        const size_t len = (end != NULL) ? (size_t)(end - p) : strlen(p);
        if (len >= 2u
                && SdManifest_FoldChar(p[0]) == SdManifest_FoldChar(bucketChar)) {
            bool allDigits = true;
            size_t i;
            for (i = 1u; i < len; i++) {
                if ((p[i] < '0') || (p[i] > '9')) {
                    allDigits = false;
                    break;
                }
            }
            if (allDigits) {
                return true;
            }
        }
        if (end == NULL) {
            break;
        }
        p = end + 1;
    }
    return false;
}

static const char* SD_StripConfiguredDir(const char *p, size_t *pLen,
                                         const char *directory)
{
    if (p == NULL || pLen == NULL || directory == NULL) {
        return p;
    }
    size_t dirLen = strlen(directory);
    while (dirLen > 0u && directory[dirLen - 1u] == '/') {
        dirLen--;                    /* configured dir may carry a trailing '/' */
    }
    /* Need at least one character after "<dir>/" — a bare "DAQiFi/" is not a
     * filename and must fall through to the existing validation. */
    if (dirLen == 0u || *pLen <= dirLen + 1u) {
        return p;
    }
    if (strncmp(p, directory, dirLen) != 0 || p[dirLen] != '/') {
        return p;
    }
    *pLen -= (dirLen + 1u);
    p += dirLen + 1u;
    /* A configured directory carrying its own trailing slash makes the listing
     * print "<dir>//<name>" (it concatenates dirPath verbatim with "%s/%s"),
     * so one more separator can be left over here. Without this the remainder
     * starts with '/' and SD_ValidatePathParam rejects it as an absolute path
     * — the device's own output still would not round-trip (audit #749).
     * Traversal is unaffected: the validator below still runs, and it rejects
     * "." and ".." as whole segments regardless of how many slashes precede
     * them. */
    while (*pLen > 1u && *p == '/') {
        p++;
        (*pLen)--;
    }
    return p;
}

/* #1387: resolve the file operand of SD:GET, SD:CRC and SD:DELete. A leading
 * '/' anchors it at the card ROOT (Util/SdOperand.h): drop the '/' and set
 * *pRooted, and the manager opens the path as given instead of under the
 * configured directory. Anything else gets the #747 strip, exactly as before.
 * The caller then applies SdOperand_Limit(*pRooted) and the path rules to
 * what is returned, which is why a bare "/" (length 0) and "//x" (absolute
 * after the '/') are refused there rather than here. SD:GET must refuse the
 * empty rooted operand itself, before its no-operand fallback. */
static const char* SD_ResolveOperand(const char *p, size_t *pLen,
                                     const char *directory, bool *pRooted)
{
    *pRooted = SdOperand_IsRooted(p, *pLen);
    if (*pRooted) {
        (*pLen)--;
        return p + 1;
    }
    return SD_StripConfiguredDir(p, pLen, directory);
}

/* #1777: called right AFTER SD_ClaimOrRefuse succeeded in SD:GET, SD:CRC and
 * SD:DELete. Returns TRUE when it HAS REFUSED, like SD_RefuseIfSuspended, and
 * then the claim is already released here.
 *
 * SD_ResolveOperand strips "<dir>/" against the LIVE directory before the
 * claim, and the SD task joins opFile to the directory it reads at OPEN_FILE
 * (sd_OperandPath). A USB SD:DIRectory (priority 7) can preempt a TCP handler
 * (priority 2) between the strip and the claim, and the command would then act
 * on the same name in the NEW directory -- a DELete deleting a file nobody
 * named, answered OK. Under the claim the setter is refused
 * (sd_card_manager_NameStageBusy, checked in the same critical section as its
 * write and its gSdDirGeneration bump), so the directory cannot move after
 * this compare: the same snapshot-and-recheck SD:FILE makes with
 * dirGenAtStrip. `dirGenAtResolve` is gSdDirGeneration read BEFORE
 * SD_ResolveOperand, so any directory write between that read and the claim
 * is seen. `exempt` is true when the operand did not depend on the directory:
 * a rooted operand ("/<path>"), or SD:GET with no operand at all, which reads
 * the logging file in whatever directory is configured when the SD task opens
 * it.
 *
 * `invalidateCrc` is true for SD:CRC only: a refused CRC request must drop the
 * cached result (sd_card_manager_InvalidateCrcResult's contract), or CRC?
 * would hand back the previous file's checksum. It runs BEFORE the release, so
 * it cannot erase a result another transport arms and completes after it. A
 * refused GET or DELete leaves a good cached CRC alone. */
static bool SD_RefuseIfDirMoved(scpi_t *context, const char *cmd,
                                uint32_t dirGenAtResolve, bool exempt,
                                bool invalidateCrc)
{
    if (exempt || gSdDirGeneration == dirGenAtResolve) {
        return false;
    }
    if (invalidateCrc) {
        sd_card_manager_InvalidateCrcResult();
    }
    sd_card_manager_ReleaseClaim();
    /* log_budget: max=6 */
    LOG_E("SD:%s refused: SD:DIRectory changed while the operand was resolved; resend", cmd);
    SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    return true;
}

scpi_result_t SCPI_StorageSDEnableSet(scpi_t * context){
    int param1;
    scpi_result_t result = SCPI_RES_ERR;
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    if (param1 != 0) {
        // Enable SD card
        LOG_D("SD:ENAble - Enabling SD card manager\r\n");
        // #589: manual re-enable clears a bus-jam quarantine (user has
        // presumably reseated or replaced the card). First: the SD task does
        // not run the driver while quarantined, and the #1217 wait below needs
        // it to.
        if (SpiBusHealth_IsSdQuarantined()) {
            SpiBusHealth_SetSdQuarantine(false);
            Streaming_QuesExternalClear(STREAMING_QUES_SPI_BUS_FAULT);
        }
        /* #1217: never mount while an SD:PROTect change is pending, or the
         * driver's re-init lands under the mounted volume at its next quiet
         * poll. Checked and set under the same exclusion SD:PROTect uses. */
        for (uint32_t waited = 0U; ; waited += 10U) {
            bool enabled = false;
            taskENTER_CRITICAL();
            if (!DRV_SDSPI_CrcModePending(0)) {
                pSDCardRuntimeConfig->enable = true;
                enabled = true;
            }
            taskEXIT_CRITICAL();
            if (enabled) {
                break;
            }
            if (waited >= SCPI_SD_PROTECT_APPLY_MS) {
                LOG_E("SD:ENAble - SD:PROTect change not yet applied; power up, stop WiFi stream, retry");
                SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
                result = SCPI_RES_ERR;
                goto __exit_point;
            }
            if (waited == 0U) {
                DRV_SDSPI_DetectPollExpireNow(0);
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    } else {
        // Disable SD card - check if busy first to prevent data loss
        if (sd_card_manager_IsBusy()) {
            LOG_SD_BUSY("ENAble");
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        LOG_D("SD:ENAble - Disabling SD card manager\r\n");
        pSDCardRuntimeConfig->enable = false;

        /* #759: the card is going away -- do not leave streaming aimed at it.
         * The same release is needed from the SD task's two internal
         * auto-disables (mount failure, unsupported filesystem), which an
         * adversarial audit found the first version of this fix had missed, so
         * the logic lives in one helper rather than three copies. */
        Streaming_SdInterfaceReleased();
    }
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_NONE;
    sd_card_manager_UpdateSettings(pSDCardRuntimeConfig);
    result = SCPI_RES_OK;
__exit_point:
    return result;
}
/* #1217: SYSTem:STORage:SD:PROTect <0|1>
 *
 * 0 (default): CRC off and CMD25 multi-block writes, as before #1217. Fast,
 * but a stray block is programmed over its target sector.
 * 1: the card runs with CRC checking on and every block is written as its own
 * CMD24. A block the card captured from bus traffic fails its CRC and is
 * refused; an abandoned write is resynced. Costs about two thirds of the SD
 * write throughput (CMD25 cannot be used: a CRC reject inside it left the
 * bench card unresponsive until power-cycled), and its per-sector bus lock
 * starves a WiFi control session during SD logging (#1234), which is why it
 * is not the default.
 *
 * Only while SD is disabled and idle: the driver applies it by
 * re-initializing the card, which a mounted volume would lose. Runtime only,
 * like the other SD settings. */
scpi_result_t SCPI_StorageSDProtectSet(scpi_t * context){
    int32_t param1;
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    if ((param1 != 0) && (param1 != 1)) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    /* Never let the card be mounted with a re-init still queued behind it.
     * There are two mount paths, and two transports (USB, TCP) can race them:
     *  - SD:ENAble 1 sets `enable` only inside a critical section and only with
     *    no request pending; the enable check and the request below share that
     *    exclusion, so whichever lands first, the other refuses or waits.
     *  - SD:SPACe? mounts with SD disabled. It holds the manager claim while it
     *    checks for a pending request and arms; this holds the claim while it
     *    makes one, so the two cannot interleave. */
    bool conflict = !sd_card_manager_IsIdle() || !sd_card_manager_TryClaim();
    if (!conflict) {
        taskENTER_CRITICAL();
        if (pSDCardRuntimeConfig->enable) {
            conflict = true;
        } else if (pSDCardRuntimeConfig->crcProtect != (param1 == 1)) {
            pSDCardRuntimeConfig->crcProtect = (param1 == 1);
            DRV_SDSPI_SetCrcMode(0, pSDCardRuntimeConfig->crcProtect);
        }
        taskEXIT_CRITICAL();
        sd_card_manager_ReleaseClaim();
    }
    if (conflict) {
        LOG_E("SD:PROTect - disable SD first (SD:ENAble 0) and let it go idle");
        SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);
        return SCPI_RES_ERR;
    }
    /* Return only once the driver has dropped the card for re-init: from then
     * on any mount goes through a media init that applies the new mode. The
     * driver does that at its first detect poll with no I/O in progress; the
     * kick makes that the next pass. Checked even when the value did not
     * change: an earlier request may still be pending. */
    DRV_SDSPI_DetectPollExpireNow(0);
    for (uint32_t waited = 0U;
         DRV_SDSPI_CrcModePending(0) && (waited < SCPI_SD_PROTECT_APPLY_MS);
         waited += 10U) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (DRV_SDSPI_CrcModePending(0)) {
        /* The SD task is not running the driver: standby, or SPI handed to
         * WiFi streaming. The setting stands and applies when it next runs. */
        LOG_E("SD:PROTect - set, not yet applied; power up, stop WiFi stream, retry");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t SCPI_StorageSDProtectGet(scpi_t * context){
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    SCPI_ResultInt32(context, pSDCardRuntimeConfig->crcProtect ? 1 : 0);
    return SCPI_RES_OK;
}

scpi_result_t SCPI_StorageSDEnableGet(scpi_t * context){
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    SCPI_ResultInt32(context, pSDCardRuntimeConfig->enable ? 1 : 0);
    return SCPI_RES_OK;
}

/* #981: SYSTem:STORage:SD:FAILNext <0|1|2|4> -- BENCH/TEST-ONLY fault injection.
 * (1: a teardown-drain write fails, #981. 2: a live-session write fails,
 * #1031. 4: the next rotation open is held so a teardown lands inside it,
 * #1437. 0 disarms all.)
 *
 * Arms a ONE-SHOT that makes ONE SD write fail, so an automated test can
 * exercise the write-failure accounting (Streaming_ReportSdDiscard) without
 * running the bench card out of space -- the only other way to make a write
 * fail, and one to two hours per run at the card's ~300-500 KB/s write rate.
 *
 * IT IS NOT "THE NEXT WRITE", AND THE DIFFERENCE IS A SAFETY PROPERTY, not a
 * detail. sd_card_manager.c consumes the arm ONLY on a write issued while the
 * manager is already in UNMOUNT_DISK -- i.e. by one of the two drains that run
 * inside a teardown that is already happening. The other three SDCardWrite()
 * call sites (the ordinary WRITE_TO_FILE write and BOTH rotation drains)
 * answer a failed write by setting currentProcessState = ERROR, and the
 * pre-existing ERROR -> UNMOUNT_DISK -> INIT -> OPEN_FILE(WRITE_PLUS) path
 * then re-opens the SAME base filename with fileCounter reset to 0, which
 * TRUNCATES it -- destroying already-recorded data, not merely ending the
 * session. (#1031 since made that remount continue the session in its next
 * file part instead; the gate is unchanged, and `FAILNext 2` arms the
 * live-session sites separately -- see gFailNextSessionWrite.) Letting an SCPI-armable, network-reachable command trigger that on
 * a shipped device is the thing the gate exists to prevent. The full argument,
 * the per-call-site table and the coverage this gate gives up (the rotation
 * drains' #825/#838 twins, which stay source-review-only) are in
 * gFailNextWrite's block comment and at the consume site in sd_card_manager.c.
 *
 * PRACTICAL CONSEQUENCE FOR A TEST: arm whenever you like, including
 * mid-stream -- ordinary writes will not take it -- then STOP the session. An
 * unmount drain consumes it, reports the abandoned chunk, and SdDroppedBytes
 * moves. Arming and merely streaming injects nothing; SYST:STOR:SD:FAILNext?
 * still reading 1 means the arm is intact, not that it fired silently.
 *
 * Deliberately a NEW command rather than another value on an existing one, on
 * CLAUDE.md's own rule-4 exemption ("genuinely orthogonal ... can't be
 * expressed as a value/arg"). SYST:STOR:SD:BENCHmark PERFORMS a write now and
 * takes <size_kb>,<pattern>; this ARMS a latch consumed later by somebody
 * else's write, and folding it in would tangle it with that command's
 * testInProgress claim. SYST:STR:BENCHmark is an ordered level enum about the
 * streaming pipeline (cap bypass, ADC bypass) and -- decisively -- refuses to
 * change while streaming, which is exactly when this must be armable.
 *
 * It ships in every build for the same reason SYST:STR:BENCHmark and
 * SYST:STR:TEST:PATtern do; the full argument is in gFailNextWrite's comment
 * block in sd_card_manager.c, alongside the rails (one-shot, reset-scrubbed,
 * single-writer, loudly logged, readable back) that bound it, the rejected
 * alternative of gating it on benchmark mode, and the reason it is not
 * restricted by transport.
 *
 * IT IS PUBLISHED, and that is accepted rather than overlooked. SCPI_Help
 * enumerates every scpi_commands[] entry whose callback is not
 * SCPI_NotImplemented, so HELP lists this; and tools/lint/scpi_wiki_sync.py
 * FAILS CI for any registered command with no wiki row -- its only escape
 * hatch is a "NOT IMPLEMENTED" row for an UNregistered command, which this is
 * not. So it must get a wiki row, marked bench/test-only, exactly as
 * SYST:STR:BENCHmark and SYST:STOR:SD:BENCHmark already are. Hiding a shipped
 * command from its own reference would be worse than documenting it: the
 * command would still be reachable, just undiscoverable by the support
 * engineer trying to explain a customer's log. (The wiki is a separate repo,
 * so that edit cannot ride in this PR and must be pushed before merge.) */
scpi_result_t SCPI_StorageSDFailNextSet(scpi_t * context) {
    int32_t param1;

    /* #1013: ARMING is USB-ONLY. SCPI over TCP has no authentication for any
     * command, so this is not a new hole in an otherwise-closed surface --
     * what is new is a command whose entire PURPOSE is to make a write fail.
     * Every other SCPI command over TCP asks the device to do its job; this
     * one asks it to break. Anyone who can reach the soft AP could arm a
     * silent SD write failure on a logging device, and the only trace is a
     * LOG_E nobody reads until the data is already missing. Requiring
     * physical USB makes arming cost presence at the bench, which is where
     * the hook is meant to be used and is a property no password would add.
     *
     * Reuses #598's transport predicate -- already used twice in this file,
     * at SCPI_StorageSDGetData and the LISt handler -- rather than inventing
     * a gate. A compile-time gate was the alternative and is not available:
     * there is no release/bench build-variant distinction in this project to
     * hook into, which is exactly why this hook ships in the release binary
     * in the first place.
     *
     * BEFORE the parameter is read, deliberately: a command that will not be
     * honoured should do no work and leave no state. libscpi discards the
     * rest of the command line once the handler returns an error.
     *
     * The QUERY (SCPI_StorageSDFailNextGet) is deliberately NOT gated. It is
     * read-only, and it answers "is a fault injector armed on this device?"
     * -- health visibility that a remote operator has every reason to want.
     * Hiding it would satisfy the letter of a transport restriction while
     * concealing the hazard, which inverts this project's stated SCPI rule:
     * error on config problems, inform on state. */
    if (wifi_tcp_server_ContextIsTcp(context)) {
        LOG_E("[SD] SYST:STOR:SD:FAILNext refused over TCP - USB only. "
              "Arming a write failure requires bench presence.");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }

    if (!SCPI_ParamInt32(context, &param1, TRUE)) {
        return SCPI_RES_ERR;
    }
    /* Range-checked rather than the usual "non-zero means true", because a
     * typo in a test script that silently armed a write failure is a worse
     * outcome here than an error the script can see. */
    /* #1437: 4 holds the next rotation open (gFailNextHoldRotationOpen in
     * sd_card_manager.c); #1422: 3 drops the card in the next live session. */
    if (param1 < 0 || param1 > 4) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    /* #1031: 2 arms the live-session one-shot instead. Each value leaves
     * exactly one arm outstanding; 0 disarms all of them. */
    sd_card_manager_SetFailNextWrite(param1 == 1);
    sd_card_manager_SetFailNextSessionWrite(param1 == 2);
    sd_card_manager_SetFailNextCardDrop(param1 == 3);
    sd_card_manager_SetFailNextHoldRotationOpen(param1 == 4);
    /* Log BOTH edges. Logging only the arm would leave an arm-then-disarm
     * sequence reading, in SYST:LOG?, as a device that is still armed -- which
     * is the scarier half of the truth and the half a support engineer would
     * act on. LOG_E (not LOG_E_ONCE/LOG_E_SESSION) on purpose: this appearing
     * in a field log at all is the signal, and must never be deduplicated. */
    if (param1 == 4) {
        LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext 4 ARMED - the next "
              "rotation open will be held. Bench use only.");
    } else if (param1 == 3) {
        LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext 3 ARMED - the next "
              "session will lose its card for 1.5 s. Bench use only.");
    } else if (param1 == 2) {
        LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext 2 ARMED - the next "
              "session write will be forced to fail. Bench use only.");
    } else if (param1 != 0) {
        /* 121 bytes, 4 under Logger's 125-byte ceiling. Was 135 and therefore
         * truncated with no error and no marker, losing "use only." -- the
         * bench-only caveat, i.e. the remedy. Kept short per #1025/#1039:
         * the full SCPI spelling stays (it is the grep token) and so does
         * "NOT a card fault"'s counterpart "Bench use only". */
        LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext ARMED - one write in the "
              "next teardown drain will be forced to fail. Bench use only.");
    } else {
        LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext DISARMED - no write "
              "failure is pending.");
    }
    return SCPI_RES_OK;
}

/* #981: 1 while the one-shot above is still outstanding, 0 once a write has
 * consumed it (or it was never armed) -- so a test can confirm the injection
 * fired instead of inferring it from downstream counters. */
scpi_result_t SCPI_StorageSDFailNextGet(scpi_t * context) {
    /* #1031: reports WHICH arm is outstanding, 2 = live-session write;
     * #1422: 3 = card drop; #1437: 4 = rotation-open hold. */
    SCPI_ResultInt32(context,
                     sd_card_manager_FailNextHoldRotationOpenArmed() ? 4 :
                     sd_card_manager_FailNextCardDropArmed() ? 3 :
                     sd_card_manager_FailNextSessionWriteArmed() ? 2 :
                     sd_card_manager_FailNextWriteArmed() ? 1 : 0);
    return SCPI_RES_OK;
}

// Global variables for benchmark results.
// Defined here rather than beside SCPI_StorageSDBenchmark because
// SCPI_StorageSDLoggingSet below reads testInProgress to reject an SD:FILE
// that would race the benchmark's target (#736).
typedef struct {
    uint32_t totalBytesWritten;
    uint32_t totalTimeMs;
    uint32_t writeSpeedBps;
    bool testInProgress;
    bool resultAvailable;
} SDBenchmarkResults_t;

/* volatile: written by the SCPI task running a benchmark and read by the
 * OTHER transport's SCPI task (SCPI_StorageSDLoggingSet's guard below, and
 * the benchmark's own re-entrancy claim). Per docs/MCU_REFERENCE.md a value written by
 * one task and read by another needs volatile so the compiler cannot cache
 * it in a register. volatile does NOT make the read-modify-write atomic —
 * the claim still takes a critical section (#736). */
static volatile SDBenchmarkResults_t gSDBenchmarkResults = {0};

/* #1336: the file the last completed benchmark wrote, as SD:LISt? spells it,
 * and how many files the run produced. "" and 0 whenever the firmware cannot
 * vouch for them (Util/SdBenchReport.h lists the cases). Not volatile and not
 * in gSDBenchmarkResults, so it can be copied with memcpy: every write and
 * every read that a query acts on is inside a critical section instead,
 * together with resultAvailable. */
static char gSDBenchmarkPath[SD_BENCH_PATH_MAX + 1U];
static uint32_t gSDBenchmarkParts = 0U;

/* #958: what actually makes the benchmark's scratch filename unique within
 * one boot. The FreeRTOS tick alone cannot -- it is 32-bit and wraps after
 * 49.7 days of uptime -- so the name carries a counter that is never reset
 * while the board is up.
 *
 * Not volatile, and not shared: every read and write happens on whichever
 * SCPI task holds the `testInProgress` claim, and that claim admits one
 * runner at a time. It is incremented under a critical section regardless,
 * because an increment is a read-modify-write and CLAUDE.md's atomicity
 * rule prescribes one for those. The alternative is a reachability argument
 * -- 'only the claim holder can reach this line' -- and reachability
 * arguments have a poor record in this repo (see #896). One critical
 * section per benchmark command is not a cost worth reasoning about.
 *
 * PAID FOR: StreamingBufferPool.c's STATIC_POOL_SIZE was trimmed 512 B for
 * these four bytes, the third payment in that comment's list after #824
 * and #925. Note the link SUCCEEDED without it -- 504 bytes of stack slack
 * on this branch base -- and the payment was made anyway, for the reason
 * stated there. */
static uint32_t gBenchNameSeq = 0;

scpi_result_t SCPI_StorageSDLoggingSet(scpi_t * context) {
    /* #747: NULL, not indeterminate. SCPI_ParamCharacters(..., mandatory=false)
     * leaves pBuff untouched when the argument is omitted, and the operand
     * normalizer is called unconditionally. fileLen is 0 in that case so the
     * normalizer returns before dereferencing anything, but merely READING an
     * indeterminate pointer is undefined — and this file is built at -O3.
     * Initializing costs nothing and makes the NULL guard meaningful. */
    const char* pBuff = NULL;
    size_t fileLen = 0;
 
    scpi_result_t result = SCPI_RES_ERR;
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    /* #1253: NOT gated on SD being enabled or a card being detected. This only
     * stages the name the next log opens. A refusal here used to leave the
     * PREVIOUS session's name staged, so the next start reopened that file
     * with WRITE_PLUS and truncated it: the old recording was destroyed and
     * the requested file never created. (libscpi did queue -200 for the
     * refusal, parser.c, but a client that does not poll SYST:ERR? after
     * SD:FILE never sees it, and nothing stopped the stale name being used.)
     * Whether a card is really there is decided where it matters, at start:
     * SCPI_StartStreaming refuses with -200 when the file cannot be opened,
     * and that refusal leaves the previous file untouched. */

    // Check if SD card is busy with another operation
    /* NOT gated on the #589 suspension: this command only STAGES the logging
     * target name. It sets no mode and calls no sd_card_manager_UpdateSettings,
     * so it needs nothing from the suspended SD task, and refusing it would
     * stop a client preparing the next session while WiFi streams.
     * #1629: nor on the settling right after SD:ENAble (see
     * sd_card_manager_NameStageBusy). */

    if (sd_card_manager_NameStageBusy()) {
        LOG_SD_BUSY("FILE");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* #736: a running benchmark OWNS the logging target. sd_card_manager_IsBusy()
     * above does not cover it — the benchmark publishes its temp name and only
     * then sets mode=WRITE and calls sd_card_manager_UpdateSettings(), and IsBusy()
     * stays false across that whole span (mode NONE, state IDLE), so an SD:FILE
     * from the other transport is accepted right in the middle of it.
     * UpdateSettings() snapshots the settings by memcpy at call time, so such a
     * command could make the benchmark open and overwrite the USER'S file instead
     * of benchmark_XXXX.dat.
     *
     * Rejecting is the honest answer rather than a smaller race window: the
     * benchmark restores the target on exit, so a set accepted during it would be
     * discarded moments later anyway — the caller would be told "OK" about a
     * change that does not survive. Failing tells them to retry, and it makes the
     * benchmark's save/restore pairing airtight instead of merely narrow. */
    if (gSDBenchmarkResults.testInProgress) {
        SCPI_ExecutionError(context,
                            "SYST:STOR:SD:FILE: rejected, benchmark in progress");
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    SCPI_ParamCharacters(context, &pBuff, &fileLen, false);
    /* #1124 r21 (:972): snapshot the directory generation IMMEDIATELY before
     * the resolution that depends on it, and re-check it at the commit. */
    const uint32_t dirGenAtStrip = gSdDirGeneration;
    /* #747: accept the "<directory>/<name>" form SD:LISt? prints. Before the
     * length check, so a max-length name is not rejected for the prefix. */
    if (SdOperand_IsRooted(pBuff, fileLen)) {
        /* #1387: "/<path>" names a file from the card root. The logging
         * target is always staged under SD:DIRectory, so the path must name
         * the CONFIGURED directory: "/<dir>/<name>" stages <name>, exactly as
         * "<dir>/<name>" does. Any other rooted path is refused rather than
         * re-resolved under the current directory -- that re-resolution is
         * the #1387 hazard, and moving the directory is SD:DIRectory's job.
         * A directory change after this resolution is caught at the commit
         * by the generation snapshotted above. */
        const char *afterRoot = pBuff + 1;
        size_t rootLen = fileLen - 1u;
        const char *staged = SD_StripConfiguredDir(afterRoot, &rootLen,
                pSDCardRuntimeConfig->directory);
        if (staged == afterRoot) {
            LOG_E("SD:FILE - a '/' path must be in SD:DIRectory");
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        pBuff = staged;
        fileLen = rootLen;
    } else {
        pBuff = SD_StripConfiguredDir(pBuff, &fileLen, pSDCardRuntimeConfig->directory);
    }

    /* ⛔ #1124 L=C: the OPTIONAL OVERWRITE OPT-IN, read from every invocation
     * and DEFAULTING TO 0 WHEN OMITTED.
     *
     * Defaulting to 0 is what makes this fail safe. An existing one-argument
     * client keeps working and gets refuse-by-default, which is the ruling's
     * intent; and a bare `SD:FILE` (no arguments at all) WITHDRAWS a previous
     * authorisation rather than silently carrying it forward onto whatever the
     * target happens to be by then.
     *
     * It rides this setter rather than being a standing mode because the
     * authorisation is bound to the NAME it authorises: a global "overwrite
     * anything" switch would still be in force when a later SD:FILE named a
     * different file, and a user who authorised destroying scratch.csv never
     * authorised destroying experiment.csv.
     *
     * Parsed here but APPLIED only after every validation below has passed, so
     * a rejected command changes nothing. */
    int overwriteParam = 0;
    if (!SCPI_ParamInt32(context, &overwriteParam, FALSE)) {
        /* #1426 r1: FALSE means omitted OR malformed ("ON", a quoted "1").
         * Only omitted defaults to 0; a malformed one has already queued its
         * error and must not fall through to a commit. */
        if (SCPI_ParamErrorOccurred(context)) {
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        overwriteParam = 0;
    }
    if (overwriteParam != 0 && overwriteParam != 1) {
        LOG_E("SD:FILE - overwrite flag must be 0 or 1, got %d", overwriteParam);
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    const bool overwriteAsked = (overwriteParam == 1);

    /* #1426: the OPTIONAL default-mode flag, the third field SD:FILE? reports.
     * Parsed like the overwrite flag (omitted = 0, anything but 0/1 refused),
     * and it exists so that sending SD:FILE?'s reply back restores the whole
     * state: without it a client that saves and restores the staging takes the
     * device off the default name, and the next START refuses the existing
     * default.bin instead of walking to the next free name.
     *
     * 1 is accepted only for what a device on the default name can report: a
     * name the walk can have committed (default.bin, default_001.bin, ...;
     * SdFile_DefaultRestorable), with either overwrite value. Marking an arbitrary
     * chosen name "default" would make the next START walk past a file the
     * client named on purpose. Refused here, before anything is committed.
     * pBuff is already past the configured-directory strip, so the name is
     * checked in the same form the commit below stores. */
    int defaultParam = 0;
    if (!SCPI_ParamInt32(context, &defaultParam, FALSE)) {
        if (SCPI_ParamErrorOccurred(context)) {   /* malformed, as above */
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        defaultParam = 0;
    }
    if (defaultParam != 0 && defaultParam != 1) {
        LOG_E("SD:FILE - default flag must be 0 or 1, got %d", defaultParam);
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    const bool defaultAsked = (defaultParam == 1);
    if (defaultAsked
            && !SdFile_DefaultRestorable(pBuff, fileLen,
                                         SD_CARD_MANAGER_DEFAULT_FILE,
                                         sd_card_manager_DefaultNameCount())) {
        /* log_budget: max=40 */
        LOG_E("[SD1426] default flag refused for this name");
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* ⛔⛔ #1124 r21 AUDIT HIGH (:2874 / :2905): THE OPT-IN'S SCOPE.
     *
     * (#1367 removed the foreign-record scan. These narrowings are kept so the
     * opt-in accepts exactly what it did; the reasoning below is #1124's.)
     *
     * The foreign-record scan read the CONFIGURED directory, and that is the
     * complete set of places a relevant manifest can live only while the two
     * conditions below hold. Rather than make the scan recursive -- more I/O,
     * and a second naming rule to get wrong -- the destructive opt-in is
     * refused in exactly the layouts that break the argument. Ordinary
     * refuse-by-default logging in those layouts is untouched.
     *
     * Checked BEFORE anything is committed, so a refused command changes
     * nothing, and checked for the opt-in ONLY. */
    if (overwriteAsked) {
        /* ⛔⛔ #1124 r22 AUDIT HIGH (:1129): THE GRANT BINDS TO THE RESOLVED
         * TARGET, SO THE WHITELIST MUST VALIDATE THAT -- NOT THE OPERAND.
         *
         * r21 ran these checks only when an operand was present, and the
         * no-operand branch below still applied the grant. So `SD:FILE "",1`
         * handed the opt-in to whatever name was ALREADY staged -- including a
         * `sub/exp.csv` that the '/' rule had just refused on its own command.
         * The restriction was enforced on the act of NAMING and the grant
         * escaped through the act of NOT naming.
         *
         * The rule is now the simple one: ",1" REQUIRES A NON-EMPTY OPERAND
         * THAT PASSES THE WHITELIST ITSELF. A grant that names nothing cannot
         * be checked against anything, and an unexaminable grant is not
         * permission -- the same principle as an empty authorised subject
         * being a refusal on the SD side. */
        if (fileLen == 0) {
            /* log_budget: max=40 */
            LOG_E("[SD1124] scope grant needs a name");
            SCPI_ExecutionError(context,
                                "SYST:STOR:SD:FILE: overwrite requires the "
                                "filename in the same command - send "
                                "SYST:STOR:SD:FILE \"<name>\",1");
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        /* ⛔ #1124 r22 AUDIT HIGH (:2862): '~' is refused because a FatFs 8.3
         * ALIAS ("LONGFI~1.CSV") names the same file as a long name while
         * comparing unequal to it, which is exactly the divergence the textual
         * record comparison cannot see.
         *
         * ⚠ HONESTLY: this check did not exist. It was described as part of the
         * agreed whitelist and was never written -- the second time in this row
         * that a rule lived only in prose (the '/' rule was the first, found by
         * r21's audit). The audit asking "find out why it isn't firing" has the
         * answer "because it was never there", and that is worth saying plainly
         * rather than presenting this as a repair. */
        /* ⛔ r30: THE ASCII REFUSAL USED TO BE HERE TOO, and being here was the
         * same defect as the '~' one. r25 added it to the opt-in only, on the
         * reasoning that our folder is ASCII and FatFs folds CP437, so the
         * GRANT must not be given for a name we cannot compare. True, and
         * insufficient: the hazard is CREATED on the ungranted route, because
         * the alias FatFs stores for an accented name can be pure ASCII
         * (ExCvt[0x02] is 'E' in the TBL_CT437 we ship), and a later session
         * may legitimately ask for that ASCII name. It is now unconditional,
         * below, beside the '~' and '.mfst' arms. Do not re-add it here. */
        /* ⛔ r28: THE '~' REFUSAL USED TO BE HERE, AND BEING HERE WAS THE
         * DEFECT. It is now unconditional, below, with the length and
         * SD_ValidatePathParam checks -- see the block headed "ALIAS RISK AND
         * MANIFEST-NAME COLLISION ARE NOT OPT-IN QUESTIONS". Scoping it to the
         * grant protected only the destructive route, while ordinary
         * refuse-by-default logging both accepted an alias-spelled target and
         * WROTE records spelled that way. Do not re-add it here: a second copy
         * would make the general rule look conditional again. */
        if (SD_DirHasNonCanonicalForm(pSDCardRuntimeConfig->directory)) {
            /* log_budget: max=40 */
            LOG_E("[SD1124] scope dir form not canonical");
            SCPI_ExecutionError(context,
                                "SYST:STOR:SD:FILE: overwrite not allowed while "
                                "SYST:STOR:SD:DIR contains '~', '//', a '.' or "
                                "'..' component, a trailing '/', or any "
                                "non-ASCII byte");
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        if (memchr(pBuff, '/', fileLen) != NULL) {
            /* The manifest for `sub/exp.csv` lives in <dir>/sub, which the
             * #1124 scan did not read (kept after #1367 removed the scan). */
            /* log_budget: max=40 */
            LOG_E("[SD1124] scope name has a separator");
            SCPI_ExecutionError(context,
                                "SYST:STOR:SD:FILE: overwrite not allowed for a "
                                "name containing '/' - set SYST:STOR:SD:DIR to "
                                "that directory and name the file alone");
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        if (SD_DirHasBucketComponent(pSDCardRuntimeConfig->directory)) {
            /* Logging INTO a rotation bucket: the manifest owning records in
             * it sits in the parent, which the #1124 scan did not read (kept
             * after #1367 removed the scan). */
            /* log_budget: max=40 */
            LOG_E("[SD1124] scope dir is a bucket");
            SCPI_ExecutionError(context,
                                "SYST:STOR:SD:FILE: overwrite not allowed while "
                                "the configured directory is a rotation bucket "
                                "(P###) - log to its parent instead");
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
    }

    if (fileLen > 0) {
        if (fileLen > SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX) {
            LOG_E("SD:FILE - Filename too long: %zu bytes, max: %zu\r\n",
                  fileLen, (size_t)SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX);
            /* #1253: the specific code, as the path validation below uses,
             * rather than libscpi's generic -200 fallback. */
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        if (!SD_ValidatePathParam(pBuff, fileLen, true)) {   /* #612 */
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        /* ⛔⛔⛔ #1124 r28 AUDIT HIGH x2: ALIAS RISK AND MANIFEST-NAME COLLISION
         * ARE NOT OPT-IN QUESTIONS.
         *
         * Both refusals were previously scoped to the overwrite grant (the '~'
         * one literally, since r22) or absent (the extension one). The grant
         * is the wrong scope for either, because neither hazard needs a grant
         * to be reached:
         *
         *   '~'  (:1119 / SdManifest.h:501) -- an 8.3 alias names the same file
         *        as a long name while comparing textually unequal to it, and
         *        all record matching here is textual. Without the opt-in a
         *        session still ROTATES, and a rotated part recreates a name
         *        whose record goes unmatched. Worse, a session
         *        configured by alias WRITES records spelled by alias, which no
         *        later long-named session can match -- so the hazard outlives
         *        the session that created it. See SdManifest_PathHasAliasRisk,
         *        which also records the false claim this corrects.
         *
         *   .mfst (:3894) -- the manifest name is "<file>" + SD_MANIFEST_EXT,
         *        so a DATA file named "exp.csv.mfst" is the manifest name of a
         *        session configured as "exp.csv". Recording the former leaves
         *        "exp.csv.mfst.mfst" describing it; a later "exp.csv" session
         *        then recreates "exp.csv.mfst" as its own manifest while that
         *        record survives, asserting the dead capture's size and CRC
         *        over a file it never saw. Refusing the name is the only fix
         *        that does not require the scan to decide which of two
         *        plausible owners a ".mfst.mfst" belongs to.
         *
         * ⭐ The extension refusal also makes an invariant true rather than
         * assumed: a manifest is identified by name AND by first-line content
         * (the #1368 inspector; #1124's foreign scan did the same before #1367
         * removed it), and those two can only agree if no data file bears the
         * manifest extension. Now none can.
         *
         * Refused for the NAME here and for the DIRECTORY in
         * SCPI_StorageSDDirectorySet; both are re-checked AT USE in
         * sd_card_manager.c, because an NVM restore reaches neither setter. */
        /* ⚠ THE LENGTH-TAKING ENTRY POINTS, NOT THE strlen ONES.
         * SCPI_ParamCharacters returns a pointer INTO the command buffer with
         * a length and NO terminator -- which is why SD_ValidatePathParam
         * above takes a length, and why the '~' check this replaces was
         * written with memchr. strlen here would read past the operand. */
        if (SdManifest_PathHasNonAsciiLen(pBuff, fileLen)) {
            /* log_budget: max=40 */
            LOG_E("[SD1124] nonascii in the name");
            SCPI_ExecutionError(context,
                                "SYST:STOR:SD:FILE: a name containing "
                                "non-ASCII bytes is refused - FatFs folds case "
                                "by code page and can store a pure-ASCII 8.3 "
                                "alias for it, which a later session may ask "
                                "for by that name");
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        if (SdManifest_PathHasAliasRiskLen(pBuff, fileLen)) {
            /* log_budget: max=40 */
            LOG_E("[SD1124] alias risk: the name has a tilde");
            SCPI_ExecutionError(context,
                                "SYST:STOR:SD:FILE: a name containing '~' is "
                                "refused - it may be an 8.3 alias of a "
                                "different file; use the long name");
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        if (SdManifest_NameReservedForManifestsLen(pBuff, fileLen)) {
            /* log_budget: max=40 */
            LOG_E("[SD1124] mfstname refused in SD:FILE");
            SCPI_ExecutionError(context,
                                "SYST:STOR:SD:FILE: a name ending in '"
                                SD_MANIFEST_EXT "' is refused - that is the "
                                "manifest extension, and such a file is "
                                "another session's integrity record");
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        /* #736: make the write atomic w.r.t. the other SCPI transport and the
         * benchmark's restore. Without this the copy can be preempted
         * mid-name — USB SCPI (pri 7) preempts WiFi SCPI (pri 2) and there is
         * no cross-transport dispatch mutex — and a reader that takes a
         * critical section still sees the write RESUME afterwards, splicing
         * the tail of one name onto another. Two fixed-size ops on a 41-byte
         * field; the reader side is SCPI_StorageSDBenchmark's restore. */
        /* Re-validate the benchmark guard HERE, under the same critical
         * section as the write. The check near the top of this function is
         * only a fast path: SCPI_ParamCharacters and SD_ValidatePathParam
         * both run between it and this point, and neither of
         * them is in a critical section. So WiFi SCPI (pri 2) can pass the
         * early check while no benchmark exists, be preempted by USB SCPI
         * (pri 7) starting one, and then resume PAST the now-stale check and
         * overwrite `file` while the benchmark is mid-session.
         *
         * That is not a cosmetic race. gpSDCardSettings is the SAME struct
         * instance (BoardRunTimeConfig_Get returns the one object), so the SD
         * task's next pass would open the name written here and stream the
         * benchmark's synthetic pattern into the user's real log — the exact
         * silent-corruption class #728 exists to close, reopened through this
         * guard. The exit compare would then legitimately not match and skip
         * the restore, so neither transport ever learns of the collision.
         *
         * Checking and writing under one critical section makes it atomic,
         * mirroring the benchmark's own claim (#736 audit round 7). */
        bool benchOwnsTarget;
        bool dirMoved;
        bool nameBusy;
        taskENTER_CRITICAL();
        benchOwnsTarget = gSDBenchmarkResults.testInProgress;
        /* #1629 review: the busy test above ran in its own critical section;
         * re-take it here, under the one that commits, so a session arm or an
         * OPEN_FILE pass that began in between cannot see the new name.
         * Critical sections nest. */
        nameBusy = sd_card_manager_NameStageBusy();
        /* #1124 r21 (:972): the operand was resolved against a directory that
         * must still be the current one, re-checked HERE, under the same
         * critical section that commits the name and the grant. Outside it the
         * check would be another stale fast path, which is the defect. */
        dirMoved = (gSdDirGeneration != dirGenAtStrip);
        if (!benchOwnsTarget && !dirMoved && !nameBusy) {
            memcpy(pSDCardRuntimeConfig->file, pBuff, fileLen);
            pSDCardRuntimeConfig->file[fileLen] = '\0';
            /* #1366: a committed name is a chosen name -- including an
             * explicit "default.bin" -- so the session no longer walks to a
             * free default name and the #1124 refuse-by-default rule applies.
             * #1426: unless this command is the restore of a default-mode
             * state (",0,1", validated above), which puts the walk back.
             * Same critical section as the name, so the SD task never sees
             * the new name with the old flag. */
            pSDCardRuntimeConfig->fileIsDefault = defaultAsked;
            /* #1124: written under the SAME critical section as the name, so
             * no reader can ever observe this name with the other name's
             * authorisation. They are one decision and must be one write. */
            pSDCardRuntimeConfig->overwriteExisting = overwriteAsked;
        }
        taskEXIT_CRITICAL();
        if (nameBusy) {
            LOG_SD_BUSY("FILE");
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        if (dirMoved) {
            /* log_budget: max=40 */
            LOG_E("[SD1124] scope dir moved during validation");
            SCPI_ExecutionError(context,
                                "SYST:STOR:SD:FILE: rejected, SYST:STOR:SD:DIR "
                                "changed while this name was being validated - "
                                "re-send it");
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        if (benchOwnsTarget) {
            SCPI_ExecutionError(context,
                                "SYST:STOR:SD:FILE: rejected, benchmark claimed "
                                "the target during validation");
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        LOG_D("SD:FILE - Set filename to '%s' (%zu bytes) dir='%s'\r\n",
              pSDCardRuntimeConfig->file, fileLen, pSDCardRuntimeConfig->directory);
    } else {
        /* #1124: no name given, so the authorisation still updates -- a bare
         * SD:FILE withdraws it (overwriteAsked is false unless this call
         * passed 1). Same critical section discipline as above. */
        bool nameBusy;
        taskENTER_CRITICAL();
        /* #1629 review: re-checked under the committing section, as above. */
        nameBusy = sd_card_manager_NameStageBusy();
        if (!nameBusy) {
            pSDCardRuntimeConfig->overwriteExisting = overwriteAsked;
        }
        taskEXIT_CRITICAL();
        if (nameBusy) {
            LOG_SD_BUSY("FILE");
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        LOG_D("SD:FILE - No filename provided, using existing: '%s'\r\n", pSDCardRuntimeConfig->file);
    }

    // Note: Mode is set to WRITE when streaming actually starts (in SCPI_StartStreaming)
    // This allows other SD operations (list, delete, etc.) to work after setting filename
    result = SCPI_RES_OK;
__exit_point:
    return result;
}

/**
 * @brief Query the staged SD logging filename (#1176)
 *
 * Command: SYST:STOR:SD:FILE?
 * Reply:   "<name>",<overwrite>,<isDefault>      e.g.  "default.bin",0,1
 *
 * Field 2 (#1124 L=C) is the staged overwrite authorisation that SD:FILE's
 * optional second parameter sets: 1 = the next session may replace an
 * existing target of this name, 0 = it refuses one. It is consumed when a
 * session starts, so it reads 0 again afterwards. The name stays FIRST, so a
 * client that reads only the first field is unaffected; one that matches the
 * whole reply line sees the extra field. Sending the whole reply back,
 * SD:FILE "<name>",<overwrite>, restores both the name and the flag.
 *
 * Field 3 (#1426) is the #1366 default-name mode: 1 = the session is still on
 * the boot default, so the next START walks default.bin, default_001.bin, ...
 * to the first free name (the name reported is then the last one the walk
 * committed, or default.bin); 0 = the name was chosen by an SD:FILE. Sending
 * the whole three-field reply back restores the mode too: SD:FILE accepts
 * isDefault=1 only with a name of that sequence (either overwrite value). Before #1426
 * a client could not tell the two apart, and restoring the name made it a
 * chosen one, so the next START refused the existing default.bin.
 * ⚠ A client must send field 3 only to a device whose reply carried it:
 * firmware without it runs the setter (commits the name, leaves the default
 * mode) and only then refuses the extra parameter with -108.
 *
 * SD:FILE is a setter that only STAGES the name the next log opens, and
 * SD:ENAble preserves it, so a host that changed it had no way to read the
 * original back and restore it.
 *
 * Contract: the reply is the stored name verbatim, UNLESS the setter's
 * configured-directory strip (SD_StripConfiguredDir) would alter it -- i.e. the
 * stored name itself begins with "<directory>/" (reachable via
 * SD:FILE "<dir>/<dir>/x", which stores "<dir>/x"). Then the reply is
 * "<directory>/<name>" (directory's trailing slashes trimmed), so the setter's
 * single strip removes exactly what was added. Either way, sending the reply
 * back to SD:FILE re-stores exactly the current name, while SD:DIRectory is
 * unchanged. The setter strips BEFORE its length check, so the longer reply is
 * accepted. Quote characters cannot be stored in the field (#1175), so a name
 * made only of 7-bit printable characters round-trips through the quoted text
 * reply. A name containing a byte >= 0x80 is still reported verbatim, but the
 * quoted form cannot carry it back: libscpi's quoted-string parser
 * (skipQuoteProgramData, lexer.c) accepts only 7-bit ASCII, while the setter
 * accepts such bytes when they arrive as an IEEE 488.2 arbitrary block
 * (SCPI_ParamCharacters returns the block payload; SD_ValidatePathParam only
 * rejects control characters, backslash, ':' and '"'). Restore such a name with
 * the block form, #<n><len><bytes>, not the quoted string.
 *
 * While a benchmark owns the target this reports its temporary name, which is
 * what the device is configured to write; the setter refuses until it ends.
 */
scpi_result_t SCPI_StorageSDLoggingGet(scpi_t * context) {
    const sd_card_manager_settings_t* pSDCardRuntimeConfig =
            BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    char snapshot[sizeof(pSDCardRuntimeConfig->file)];
    char dirSnap[sizeof(pSDCardRuntimeConfig->directory)];
    bool overwrite;
    bool isDefault;

    /* Same snapshot-under-critical-section as SCPI_StorageSDDirectoryGet: the
     * setter publishes the name from the other transport's SCPI task. The
     * directory is snapshotted in the SAME section so the pair is consistent.
     * #1124: so is the overwrite authorisation -- the setter writes name and
     * flag together, and a reader that split them could report this name with
     * the previous name's authorisation. #1426: and the default-name mode,
     * which the setter and the walk's commit also write with the name. */
    taskENTER_CRITICAL();
    memcpy(snapshot, pSDCardRuntimeConfig->file, sizeof(snapshot));
    memcpy(dirSnap, pSDCardRuntimeConfig->directory, sizeof(dirSnap));
    overwrite = pSDCardRuntimeConfig->overwriteExisting;
    isDefault = pSDCardRuntimeConfig->fileIsDefault;
    taskEXIT_CRITICAL();
    snapshot[sizeof(snapshot) - 1u] = '\0';
    dirSnap[sizeof(dirSnap) - 1u] = '\0';

    /* Ask the setter's own strip whether it would alter this name; if so,
     * prefix "<dir>/" so the strip undoes exactly that. Using the strip itself
     * (not a copy of its predicate) keeps getter and setter from drifting. */
    size_t len = strlen(snapshot);
    const char *stripped = SD_StripConfiguredDir(snapshot, &len, dirSnap);
    if (stripped != snapshot) {
        size_t dirLen = strlen(dirSnap);
        while (dirLen > 0u && dirSnap[dirLen - 1u] == '/') {
            dirLen--;
        }
        char reply[sizeof(dirSnap) + 1u + sizeof(snapshot)];
        memcpy(reply, dirSnap, dirLen);
        reply[dirLen] = '/';
        memcpy(&reply[dirLen + 1u], snapshot, strlen(snapshot) + 1u);
        SCPI_ResultText(context, reply);
        SCPI_ResultInt32(context, overwrite ? 1 : 0);
        SCPI_ResultInt32(context, isDefault ? 1 : 0);
        return SCPI_RES_OK;
    }

    SCPI_ResultText(context, snapshot);
    SCPI_ResultInt32(context, overwrite ? 1 : 0);
    SCPI_ResultInt32(context, isDefault ? 1 : 0);
    return SCPI_RES_OK;
}

/* #306: start an async CRC32 computation over a stored file. Result via
 * SYST:STOR:SD:CRC? - mirrors the GET_SPACE request/query split so the SCPI
 * task never blocks on a multi-second file scan. */
scpi_result_t SCPI_StorageSDCrcStart(scpi_t * context) {
    /* #747: NULL, not indeterminate. SCPI_ParamCharacters(..., mandatory=false)
     * leaves pBuff untouched when the argument is omitted, and the operand
     * normalizer is called unconditionally. fileLen is 0 in that case so the
     * normalizer returns before dereferencing anything, but merely READING an
     * indeterminate pointer is undefined — and this file is built at -O3.
     * Initializing costs nothing and makes the NULL guard meaningful. */
    const char* pBuff = NULL;
    size_t fileLen = 0;
    sd_card_manager_settings_t* pSDCardRuntimeConfig =
            (sd_card_manager_settings_t*) BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    if (!pSDCardRuntimeConfig->enable) {
        context->interface->write(context, SD_CARD_NOT_ENABLED_ERROR_MSG, strlen(SD_CARD_NOT_ENABLED_ERROR_MSG));
        return SCPI_RES_ERR;
    }

    if (sd_card_manager_IsBusy()) {
        LOG_SD_BUSY("CRC");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    // #888: no second SCPI_ErrorPush here -- the -224 that used to sit on this
    // branch queued a SECOND code on top of the one libscpi had already
    // pushed, so a client that DRAINS SYST:ERR? saw two errors for one command
    // and the last one it read was the wrong one. Same remedy and the same
    // safety argument as #885's in SCPIADC.c (ADCChanRangeSetClaimed): removing
    // a push is only safe if the callee always queues, and with mandatory=TRUE
    // SCPI_ParamCharacters does -- its ONLY FALSE exits are the !value/!len
    // -310 (unreachable, we pass two real addresses) and SCPI_Parameter
    // returning FALSE, which queues on every one of ITS reachable exits:
    // absent -109 (parser.c:713), bad separator -103 (:723), unusable token
    // type -150 (:746). Note the shape differs from the integer parsers: once
    // SCPI_Parameter succeeds, SCPI_ParamCharacters cannot fail (parser.c:
    // 1182-1196 has no failing arm), so an unquoted token like BANANA parses
    // as a filename rather than reaching this branch at all.
    //
    // Evidence status: source-level only. This branch could NOT be exercised
    // on the #888 bench run -- with no card inserted the sd_card_manager_IsBusy
    // guard above returns -200 first (`SD:CRC - SD card busy, state=DEINIT`,
    // COM7 2026-09-18), so the parse is never reached. The four sibling sites
    // that ARE reachable without a card were measured going from two queue
    // entries to one; this one and SD:BENCHmark below rest on the argument.
    if (!SCPI_ParamCharacters(context, &pBuff, &fileLen, TRUE)) {
        return SCPI_RES_ERR;
    }
    /* #747: accept the "<directory>/<name>" form SD:LISt? prints; #1387: or a
     * "/<path>" from the card root. */
    bool rooted;
    const uint32_t dirGen = gSdDirGeneration;   /* #1777: re-checked under the claim */
    pBuff = SD_ResolveOperand(pBuff, &fileLen, pSDCardRuntimeConfig->directory, &rooted);
    /* #1386: up to the longest path the device writes (SD_OPERAND_MAX). */
    if (fileLen == 0 || fileLen > SdOperand_Limit(rooted)) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    if (!SD_ValidatePathParam(pBuff, fileLen, true)) {   /* #612: CRC was the deferred site (post-#610-merge) */
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    /* #829: claim before writing the shared operand. Validation above only
     * reads the SCPI context, so it stays ahead of the claim -- which also
     * preserves the #610 behaviour that a MALFORMED request is rejected
     * without disturbing a cached CRC. */
    if (!SD_ClaimOrRefuse(context, "CRC")) {
        return SCPI_RES_ERR;
    }
    if (SD_RefuseIfDirMoved(context, "CRC", dirGen, rooted, true)) {   /* #1777 */
        return SCPI_RES_ERR;
    }
    /* #724: transient operand, not the logging target `file`. */
    memcpy(pSDCardRuntimeConfig->opFile, pBuff, fileLen);
    pSDCardRuntimeConfig->opFile[fileLen] = '\0';
    pSDCardRuntimeConfig->opRooted = rooted;   /* #1387 */
    /* Suspension is checked HERE, after the operand has been parsed and
     * validated. Checking earlier meant a MALFORMED CRC request also hit the
     * refusal -- and the refusal invalidates the cached result, so a typo
     * issued during a WiFi stream destroyed a perfectly good CRC the user had
     * already computed. A request that was never well-formed should not have
     * that side effect.
     *
     * The invalidation itself is required: the refusal short-circuits
     * sd_card_manager_UpdateSettings, and the #306 fix that clears
     * crcResultValid when a new CRC is armed lives inside it. Without this,
     * SYST:STOR:SD:CRC? would hand back the PREVIOUS file's checksum as the
     * answer to the request just refused (bench-confirmed before the fix). */
    if (SD_RefuseIfSuspended(context, "CRC")) {
        sd_card_manager_InvalidateCrcResult();
        sd_card_manager_ReleaseClaim();  /* #829 release */
        return SCPI_RES_ERR;
    }

    /* Presence is probed AFTER the suspension check, not before. While the SD
     * task is suspended nothing refreshes the SDSPI attach cache that this
     * reads, so a card inserted during a WiFi stream still reads DETACHED --
     * and answering "No SD Card Detected" sends the user after a card that is
     * sitting in the slot. "SD suspended" is both true and actionable; the
     * stale probe is neither.
     *
     * #756: this USED to hold the #829 claim across
     * SCPI_CheckSDCardPresent's bounded re-check, so every other SD command
     * from either transport saw a spurious "SD card busy" for up to 500 ms.
     *
     * The re-check was WITHDRAWN (operator ruling 2026-10-25, item 4 -> A),
     * so the presence check no longer blocks and the claim is now held only
     * for the work itself. The hazard this paragraph described is retired.
     *
     * The ordering it was accepted under is UNCHANGED and still deliberate:
     * the #829 claim-before-operand ordering this file depends on makes
     * checking presence before the claim its own hazard (a malformed request
     * would then also disturb a cached CRC, which is exactly what the comment
     * above this block exists to avoid). That stands on its own merits, not
     * because a blocking window forced it. */
    if (!SCPI_CheckSDCardPresent(context)) {
        sd_card_manager_ReleaseClaim();  /* #829 release */
        return SCPI_RES_ERR;
    }

    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_COMPUTE_CRC;  /* #829: LAST write */
    if (!SD_ArmOrRefuse(context, "CRC", pSDCardRuntimeConfig)) {
        /* #955: `mode` is cleared inside SD_ArmOrRefuse, under the claim. */
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

/* #306: CRC result query. "BUSY" while computing; "0xXXXXXXXX,<bytes>" when
 * done; -230 (data corrupt/stale) if no valid result exists. */
scpi_result_t SCPI_StorageSDCrcGet(scpi_t * context) {
    uint32_t crc;
    uint64_t len;
    if (sd_card_manager_GetCrcResult(&crc, &len)) {
        char out[40];
        snprintf(out, sizeof(out), "0x%08lX,%llu",
                 (unsigned long)crc, (unsigned long long)len);
        SCPI_ResultText(context, out);
        return SCPI_RES_OK;
    }
    if (sd_card_manager_IsBusy()) {
        SCPI_ResultText(context, "BUSY");
        return SCPI_RES_OK;
    }
    SCPI_ErrorPush(context, SCPI_ERROR_DATA_CORRUPT);
    return SCPI_RES_ERR;
}

/* Defined further down with the #854 reasoning; the tagged-GET refusal below
 * asks the same question. */
static bool SD_StreamingIsLive(void);

/* fw#1265 round 4: the tagged GET that is armed-but-not-started, see
 * sd_get_pending_t and SCPI_StorageSDGetLineEnd. */
static sd_get_pending_t gSdGetPending;

/* SYSTem:STORage:SD:GET "<file>"[,<tag>]
 *
 * fw#1265: with a tag the SD task answers `#SDGET <tag>\r\n`, an IEEE 488.2
 * definite-length block of the file's `<n>` bytes, then `__END_OF_FILE__ OK <n>`
 * or `__END_OF_FILE__ FAILED <reason>` (docs/SD_SUBSYSTEM.md has the grammar;
 * sd_get_frame.h is the implementation). Without a tag it behaves exactly as it
 * did before #1265.
 *
 * THE CONTRACT (this is the command's help text: this firmware stores no
 * per-command help, and HELP only lists the patterns). THE HOST MUST STAY QUIET
 * from sending a tagged GET until it has read the end line. The firmware holds
 * no output and queues no verdict, so anything sent in the meantime behaves as
 * it does for an untagged GET and may land inside the block. A host should
 * also pick a fresh tag for every request, so a reply cannot be mistaken for an
 * earlier one's.
 *
 * A tagged GET does not START when this handler returns: it arms as pending
 * and SCPI_StorageSDGetLineEnd starts it once the transport has finished the
 * command LINE (the line's other replies and the next prompt are already
 * queued). So `*IDN?;:SYST:STOR:SD:GET "f.bin",7` answers `*IDN?`, prints the
 * prompt, and only then sends `#SDGET 7`; the line's own output never lands
 * inside the block.
 *
 * Tag: a plain decimal 0..4294967295 (0 is a real tag). A negative, malformed or
 * out-of-range tag is refused here, before anything is claimed or armed.
 *
 * A TAGGED GET IS REFUSED (-221, no SD activity) while a stream is running:
 * a stream writes to the same transport unprompted, and would land inside the
 * block. An UNTAGGED GET during a stream is unchanged (see the PR for what that
 * does on each interface). */
scpi_result_t SCPI_StorageSDGetData(scpi_t * context) {
    /* #747: NULL, not indeterminate. SCPI_ParamCharacters(..., mandatory=false)
     * leaves pBuff untouched when the argument is omitted, and the operand
     * normalizer is called unconditionally. fileLen is 0 in that case so the
     * normalizer returns before dereferencing anything, but merely READING an
     * indeterminate pointer is undefined — and this file is built at -O3.
     * Initializing costs nothing and makes the NULL guard meaningful. */
    const char* pBuff = NULL;
    size_t fileLen = 0;
    scpi_result_t result = SCPI_RES_ERR;
    sd_card_manager_settings_t* pSDCardRuntimeConfig = (sd_card_manager_settings_t*) BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
  
    if (!pSDCardRuntimeConfig->enable) {
        context->interface->write(context, SD_CARD_NOT_ENABLED_ERROR_MSG, strlen(SD_CARD_NOT_ENABLED_ERROR_MSG));
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Check if SD card is busy with another operation
    if (SD_RefuseIfSuspended(context, "GET")) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    if (sd_card_manager_IsBusy()) {
        LOG_SD_BUSY("GET");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Check if SD card is present
    if (!SCPI_CheckSDCardPresent(context)) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* #1279: read through the idle-size SD buffer, not the 4 KB one a WiFi or
     * USB stream left behind -- the read chunk is min(SD circular, 16 KB), so
     * that buffer cut every read to a quarter of its idle size. Best effort:
     * on false (a stream is live, the other transport holds a claim, a reply
     * could not be sent out of a transport ring before the re-partition reset
     * it, or the re-partition failed) the GET proceeds through the buffers it
     * has, which
     * is correct and only slower; refusing would break a GET during a live
     * non-SD stream. Before the ReadBufferReady() check below, which a restore
     * can only help. */
    (void)SCPI_RestoreIdleSdBuffers();

    /* #703: SD:GET reads into the streaming pool's SD circular buffer, which the
     * auto-balancer shrinks after a non-SD stream. If it collapsed below the read
     * minimum, fail loudly and synchronously here (SCPI -200 + LOG_E) rather than
     * arming an async read that bails on the SD task. The floor fix keeps this
     * from ever tripping in practice; it's the host-visible mirror of the SD-task
     * terminal bail so a client gets an error instead of a bare EOF marker. */
    if (!sd_card_manager_ReadBufferReady()) {
        LOG_E("[SD] GET rejected: read buffer too small - start an SD-logging "
              "session or reboot to restore the SD buffer");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* fw#1265 round 2: a parameter list libscpi's PRELIMINARY parser could not
     * tokenize reaches this handler as an EMPTY list, not as an error. For
     * `"f.csv",5,` (a trailing comma) scpiParser_parseAllProgramData
     * (libscpi parser.c:1459-1489) hits a token it cannot lex, sets the
     * program-data token to UNKNOWN with length 0 and
     * `numberOfParameters = -1` (parser.c:1477-1479), and SCPI_Parse points
     * param_list.lex_state at that zero-length data (parser.c:221-223). Every
     * optional read below then takes SCPI_Parameter's `pos >= buffer + len`
     * exit (parser.c:711-718): FALSE, nothing pushed, token PROGRAM_MNEMONIC,
     * exactly what an ABSENT parameter returns. So both the filename and the tag
     * read as absent, and the handler would arm an UNTAGGED GET of the
     * configured default file while the host waits for a `#SDGET` header that
     * never comes. The field is `context->parser_state.numberOfParameters`
     * (types.h:260), re-derived for every program unit
     * (parser.c:1505-1512); it is 0 for a command with no parameters and
     * never negative for a list that has parameters. ONE well-formed line also
     * reports -1: a header followed by whitespace and nothing else
     * (`SYST:STOR:SD:GET ` + CRLF), because parseProgramData finds no token in
     * the empty remainder. That line has no parameters, not a malformed one, and
     * on main it reads the default file, so it must stay byte-identical: the
     * program-data token's `ptr` (set to the first byte after the header's
     * whitespace, parser.c:1467) tells the two apart, since in the empty case it
     * points at the line terminator. SCPI_Input NUL-terminates the buffer it
     * hands to SCPI_Parse (parser.c:322, :338), so the byte is always readable.
     * -151 is the code libscpi itself raises for a parameter that does not lex
     * (parser.c:746-748). Before anything is claimed or armed.
     *
     * This applies to an UNTAGGED line too, on purpose: the collapse hides
     * whether the host asked for a tag, and `"f.csv",` on main (4c340b1c) armed
     * the default file the same way. A WELL-FORMED line is unaffected. */
    if (context->parser_state.numberOfParameters < 0) {
        const char *rest = context->parser_state.programData.ptr;
        if (rest == NULL ||
            (*rest != '\0' && *rest != '\r' && *rest != '\n' && *rest != ';')) {
            SCPI_ErrorPush(context, SCPI_ERROR_INVALID_STRING_DATA);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
    }

    SCPI_ParamCharacters(context, &pBuff, &fileLen, false);
    /* #747: accept the "<directory>/<name>" form SD:LISt? prints. Before the
     * length check, so a max-length name is not rejected for carrying the
     * prefix the device itself emitted. #1387: or a "/<path>" from the card
     * root. */
    bool rooted;
    /* #1777: no operand reads the logging file, so a directory move does not
     * make it act on a name the client did not mean. Taken from the INPUT, not
     * from fileLen after the resolve (which the #747 strip never empties
     * anyway, see SD_StripConfiguredDir), so "<dir>/" can never qualify. */
    const bool noOperand = (fileLen == 0u);
    const uint32_t dirGen = gSdDirGeneration;   /* #1777: re-checked under the claim */
    pBuff = SD_ResolveOperand(pBuff, &fileLen, pSDCardRuntimeConfig->directory, &rooted);
    /* #1387: a bare "/" names no file. Refuse it here: an empty operand is
     * GET's no-operand form, which reads the configured logging file, so a
     * "/" would otherwise download that file and report success. CRC and
     * DELete refuse an empty operand already. (The #747 strip never leaves
     * an empty operand, so only the rooted form can reach this.) */
    if (rooted && fileLen == 0u) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* fw#1265: the OPTIONAL tag, the 2nd parameter. Whether one was given is
     * its own flag: tag 0 is a real tag.
     *
     * With no 2nd parameter SCPI_Parameter(..., FALSE) returns FALSE, pushes
     * nothing and leaves the token PROGRAM_MNEMONIC (libscpi parser.c, the
     * `state->pos >= buffer + len` branch), so an untagged GET passes through
     * here unchanged. FALSE with token type UNKNOWN is the other kind of FALSE,
     * a 2nd parameter that would not lex: libscpi has already pushed its error,
     * and the GET is refused rather than silently downgraded to an untagged
     * one the host would then wait on for a header that never comes.
     *
     * The token's TEXT is parsed by sd_get_tag_parse and not converted by
     * SCPI_ParamToInt32, which saturates and reports success. All of this runs
     * before the #829 claim and before anything is armed, so a refusal costs
     * one error and no transfer. */
    bool haveTag = false;
    uint32_t tagValue = 0u;
    scpi_parameter_t tagTok;
    if (SCPI_Parameter(context, &tagTok, FALSE)) {
        haveTag = true;
        /* Plain decimal only. SCPI_ParamIsNumber would also pass #H/#B/#Q
         * tokens, and libscpi hands those over WITHOUT their prefix (lexer.c,
         * `token->ptr += 2`), so `#H10` would be echoed as tag 10, not 16. */
        if (tagTok.type != SCPI_TOKEN_DECIMAL_NUMERIC_PROGRAM_DATA) {
            SCPI_ErrorPush(context, SCPI_ERROR_DATA_TYPE_ERROR);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        switch (sd_get_tag_parse(tagTok.ptr, (size_t) tagTok.len, &tagValue)) {
        case SD_GET_TAG_OK:
            break;
        case SD_GET_TAG_RANGE:
            SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);
            result = SCPI_RES_ERR;
            goto __exit_point;
        case SD_GET_TAG_NEGATIVE:
        case SD_GET_TAG_MALFORMED:
        default:
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        /* A 3rd parameter would be left unread, and libscpi would push -108
         * AFTER this handler armed the transfer, onto the same transport. */
        scpi_parameter_t extraTok;
        if (SCPI_Parameter(context, &extraTok, FALSE)) {
            SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
    } else if (tagTok.type == SCPI_TOKEN_UNKNOWN) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* fw#1265: a TAGGED GET is refused while a stream is running, with no SD
     * activity (nothing claimed, opened or written). A tagged transfer
     * promises the bytes between its header and end line are the file; a
     * running stream writes to the same transport unprompted, from another
     * task, and would land inside the block. -221 "Settings conflict": the
     * request conflicts with the stream, and unlike the -200 this handler uses
     * for "SD busy" a host can tell the two apart.
     *
     * An UNTAGGED GET makes no such promise and is not refused here; see the
     * PR for what it does today. A stream that STARTS between this check and
     * the end of the command line is caught again by SCPI_StorageSDGetLineEnd
     * (same -221); one that starts after the transfer began is not (no hook in
     * the streaming start, by design): it is the host's part of the contract
     * above. */
    if (haveTag && SD_StreamingIsLive()) {
        LOG_E("[SD] GET tag %u refused: streaming is live - SYST:STR:STOP first",
              (unsigned) tagValue);
        SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* #1689 (PR #1715 audit r6): the file is part of this message's reply, and
     * a reply already cut has nowhere to go -- the -400 is queued, and the SD
     * task's bytes would bypass the cut latch onto the link that just stalled.
     * This handler writes nothing before it arms, so only an EARLIER command in
     * the message can have cut the reply by here: start nothing, and leave the
     * claim and the operands untouched (neither is taken yet). Covers the
     * untagged and the tagged form; a cut LATER in the line is the tagged
     * form's line-end check (SCPI_StorageSDGetLineEnd). */
    if (context->reply_cut) {
        LOG_E("[SD] GET not started: the reply was cut");
        SCPI_ReplyCutLoss(context);
        result = SCPI_RES_OK;
        goto __exit_point;
    }

    /* #829: claim before the operand and replyTarget writes below. replyTarget
     * decides which interface this file is delivered to, so a lost race here
     * sends a client's file to the OTHER transport. The two validation paths
     * inside the block release the claim before bailing. */
    if (!SD_ClaimOrRefuse(context, "GET")) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    if (SD_RefuseIfDirMoved(context, "GET", dirGen, rooted || noOperand, false)) {   /* #1777 */
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    if (fileLen > 0) {
        /* #1386: up to the longest path the device writes (SD_OPERAND_MAX).
         * This refusal used to push nothing, so libscpi answered a generic
         * -200 and nothing said why; it is -224 like CRC and DELete. */
        if (fileLen > SdOperand_Limit(rooted)) {
            sd_card_manager_ReleaseClaim();  /* #829 release */
            LOG_E("SD:GET - file operand too long: %u chars, max %u",
                  (unsigned)fileLen, (unsigned)SdOperand_Limit(rooted));
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        if (!SD_ValidatePathParam(pBuff, fileLen, true)) {   /* #612 */
            sd_card_manager_ReleaseClaim();  /* #829 release */
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        /* #724: write the transient operand, NOT the logging target `file`. */
        memcpy(pSDCardRuntimeConfig->opFile, pBuff, fileLen);
        pSDCardRuntimeConfig->opFile[fileLen] = '\0';
        pSDCardRuntimeConfig->opRooted = rooted;   /* #1387 */
    } else {
        /* #724: legacy no-argument GET operated on the current filename; preserve
         * that by copying the logging target into opFile (without clobbering it).
         * snprintf guarantees NUL-termination within the destination bound. */
        snprintf(pSDCardRuntimeConfig->opFile, sizeof(pSDCardRuntimeConfig->opFile),
                 "%s", pSDCardRuntimeConfig->file);
        /* #1387: the logging target lives under the configured directory. */
        pSDCardRuntimeConfig->opRooted = false;
    }
    /* fw#1265: BOTH fields on every armed GET, under the claim, so a previous
     * tagged GET cannot leak its tag into this one. The earlier bails release
     * the claim and return before arming, so `mode` never becomes READ on those
     * paths and the fields are never read stale. */
    pSDCardRuntimeConfig->opGetTag = haveTag ? tagValue : 0u;
    pSDCardRuntimeConfig->opGetTagValid = haveTag;
    /* #598: route the async file data back to the interface that asked.
     * #599: capture the requesting TCP connection's generation so the SD
     * reply can't leak into a different client that later inherits the slot. */
    const bool getOverTcp = wifi_tcp_server_ContextIsTcp(context);
    pSDCardRuntimeConfig->replyTarget = getOverTcp
            ? SD_CARD_REPLY_WIFI_TCP : SD_CARD_REPLY_USB;
    pSDCardRuntimeConfig->replyGeneration =
            getOverTcp ? wifi_tcp_server_GetIssuerGeneration() : 0u;
    if (haveTag) {
        /* fw#1265 round 4: DO NOT arm yet. The claim is held, the operands are
         * filled, and `mode` is still MODE_NONE -- so the SD task has nothing to
         * start (a written `mode` IS what starts it, see the #829 comment on
         * sd_card_manager_TryClaim). The issuing transport finishes this command
         * LINE first (the line's other replies, then the prompt microrl writes
         * after execute returns) and then calls SCPI_StorageSDGetLineEnd, which
         * writes `mode` and arms. Arming here let the SD task queue the header
         * and bytes while the epilogue's flush was still blocked, and the prompt
         * then landed INSIDE the declared block (r3 audit, blind leg).
         *
         * The pending record always resolves: LineEnd either arms or releases
         * the claim with an SCPI error. An untagged GET never reaches here. */
        sd_get_pending_set(&gSdGetPending, context, getOverTcp,
                           pSDCardRuntimeConfig->replyGeneration);
        result = SCPI_RES_OK;
        goto __exit_point;
    }
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_READ;  /* #829: LAST write */
    if (!SD_ArmOrRefuse(context, "GET", pSDCardRuntimeConfig)) {
        /* #955: `mode` is cleared inside SD_ArmOrRefuse, under the claim. */
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    result = SCPI_RES_OK;
__exit_point:
    return result;
}

/* fw#1265 round 4: start (or resolve) the TAGGED GET this transport armed as
 * pending on the command line that just ended.
 *
 * Called by the transport AFTER microrl has run the line's execute callback and
 * written the next prompt (microrl.c new_line_handler: execute, microrl_clear,
 * line_done), on the transport's own task: UsbCdc.c microrl_lineDone and
 * wifi_tcp_server.c microrl_lineDone. The prompt is therefore already in the
 * write ring ahead of anything the SD task queues from here on. Every untagged
 * line returns at the first statement.
 *
 * It always RESOLVES, whatever the rest of the line did (a later command that
 * failed does not matter: the transfer was requested and is started):
 *  - normally: write `mode` LAST and arm, which hands the claim to `mode`;
 *  - a stream started meanwhile (`...GET "f",7;:SYST:STR:START` on this line,
 *    or the other transport): -221, the same refusal the handler gives, and no
 *    header was emitted;
 *  - the requesting transport is gone (a TCP connection that changed or
 *    closed, USB no longer configured): nothing can be delivered, so the claim
 *    is released and -200 recorded;
 *  - the arm itself refused (SD task suspended): SD_ArmOrRefuse's own -200.
 * Every refusal releases the claim and leaves `mode` MODE_NONE, so nothing is
 * ever left armed-but-waiting. No header is emitted on a refusal (the SD task
 * never saw the request), so no `FAILED <reason>` end line exists for it: that
 * vocabulary (read, size, open, buffer, abort) belongs to a transfer the SD
 * task started. */
void SCPI_StorageSDGetLineEnd(scpi_t * context) {
    bool overTcp = false;
    uint32_t generation = 0u;
    if (!sd_get_pending_take(&gSdGetPending, context, &overTcp, &generation)) {
        return;
    }
    sd_card_manager_settings_t* pSDCardRuntimeConfig = (sd_card_manager_settings_t*) BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    /* #1689 (PR #1715 audit r4): this line's reply was cut and its -400
     * queued (cut_lost survives SCPI_Parse() until the next message). The
     * transfer is part of that reply: start nothing on a link that stalled,
     * and release the claim so the next SD command is accepted. No header is
     * sent, so no end marker either: the client sees a timeout, and the -400
     * on its next error read. A reply the message's line end made whole
     * queued nothing and arms as normal. */
    if (context->cut_lost) {
        pSDCardRuntimeConfig->opGetTagValid = false;
        sd_card_manager_ReleaseClaim();
        LOG_E("[SD] tagged GET dropped at end of line: its reply was cut");
        return;
    }
    if (SD_StreamingIsLive()) {
        pSDCardRuntimeConfig->opGetTagValid = false;
        sd_card_manager_ReleaseClaim();
        LOG_E("[SD] tagged GET dropped at end of line: a stream started");
        SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);
        return;
    }
    if (overTcp ? !wifi_tcp_server_ConnIsCurrent(generation) : !UsbCdc_IsConfigured()) {
        pSDCardRuntimeConfig->opGetTagValid = false;
        sd_card_manager_ReleaseClaim();
        LOG_E("[SD] tagged GET dropped at end of line: its transport is gone");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return;
    }
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_READ;  /* #829: LAST write */
    if (!SD_ArmOrRefuse(context, "GET", pSDCardRuntimeConfig)) {
        /* fw#1265 r4: refused. `mode` was cleared and the claim released inside
         * SD_ArmOrRefuse (#955), which also pushed the -200 (SD task suspended).
         * Nothing is left pending and nothing is armed, so there is nothing more
         * to resolve here. */
        return;
    }
}

scpi_result_t SCPI_StorageSDListDir(scpi_t * context){
    /* #747: NULL, not indeterminate. SCPI_ParamCharacters(..., mandatory=false)
     * leaves pBuff untouched when the argument is omitted, and the operand
     * normalizer is called unconditionally. fileLen is 0 in that case so the
     * normalizer returns before dereferencing anything, but merely READING an
     * indeterminate pointer is undefined — and this file is built at -O3.
     * Initializing costs nothing and makes the NULL guard meaningful. */
    const char* pBuff = NULL;
    size_t fileLen = 0;
    scpi_result_t result = SCPI_RES_ERR;
    sd_card_manager_settings_t* pSDCardRuntimeConfig = (sd_card_manager_settings_t*) BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
   

    if (!pSDCardRuntimeConfig->enable) {
        LOG_E("SD:LIST? - SD card not enabled\r\n");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Refuse before probing the card: while the SD task is suspended the
    // presence check reads a cached attach flag that nothing is refreshing,
    // so asking it first would answer from stale state.
    if (SD_RefuseIfSuspended(context, "LISt")) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Check if SD card is actually present and mounted
    if (!SCPI_CheckSDCardPresent(context)) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Check if SD card is busy with another operation
    if (sd_card_manager_IsBusy()) {
        LOG_SD_BUSY("LISt");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Get optional directory parameter
    SCPI_ParamCharacters(context, &pBuff, &fileLen, false);

    /* #829: claim BEFORE the operand and replyTarget writes below. Parsing
     * above only reads the SCPI context, so it is safe ahead of the claim;
     * everything from here down is owner-only, and the two validation failures
     * inside the block release the claim before bailing. */
    if (!SD_ClaimOrRefuse(context, "LISt")) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    if (fileLen > 0) {
        /* #799: bound against the field actually written (opDirectory), not
         * its sibling. They are the same size today, so this is not a live
         * overflow -- but checking one buffer and filling another is how a
         * later divergence becomes one silently. */
        if (fileLen >= sizeof(pSDCardRuntimeConfig->opDirectory)) {
            LOG_E("SD:LIST? - Directory path too long: %d bytes, max: %d\r\n", 
                  fileLen, sizeof(pSDCardRuntimeConfig->opDirectory) - 1);
            sd_card_manager_ReleaseClaim();  /* #829 release */
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        /* ⛔ #1124 r10 finding 1: THIS IS A DIRECTORY OPERAND, despite the
         * length variable being called `fileLen`. It fills opDirectory (see
         * the sizeof() above), so LISt? "DAQiFi/" must be ACCEPTED and
         * stripped at use, not refused.
         *
         * r9 passed `true` here because the six call sites were classified by
         * the NAME of their length variable instead of by the FIELD they write.
         * Five said `fileLen`, so five were called file operands; this one is
         * misnamed. Classifying by a name rather than by a destination is what
         * produced the very regression r9 had parameterised the validator to
         * avoid. The pin now keys on the role TABLE below, not on the count. */
        if (!SD_ValidatePathParam(pBuff, fileLen, false)) {   /* #612 */
            sd_card_manager_ReleaseClaim();  /* #829 release */
            SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
        /* #799 part 3: the operand goes to the TRANSIENT field, not to the
         * persistent working directory. A query must not change the device.
         *
         * This used to memcpy into pSDCardRuntimeConfig->directory and leave it
         * there, which made SD:LISt? the only way to move the working
         * directory -- and it moved it as a SIDE EFFECT. One browse, or a typo,
         * silently redirected SD:GET, SD:DELete, SD:CRC and the next logging
         * session. The DELete case was the sharp one: the caller named a file,
         * the device deleted a same-named file somewhere else, and replied
         * success. Callers that want to MOVE the working directory now use
         * SD:DIRectory (part 2, already shipped).
         *
         * The client survey the issue asked for came back clean: daqifi-core
         * only ever sends the no-operand form, and python-core's
         * sd_list_files(dir) is a standalone listing that nothing chains into a
         * GET.
         *
         * On the critical section: it is NOT doing what the same guard does for
         * `directory`, and the rationale copied from parts 1-2 would be wrong
         * here. That field has a getter (SD:DIRectory?) reachable from the
         * OTHER SCPI transport, so an unguarded two-step write really can be
         * observed torn. `opDirectory` has no getter -- nothing outside the SD
         * manager reads it -- and a writer-only critical section cannot make a
         * reader's read coherent anyway; it only makes the WRITE indivisible
         * with respect to task switches.
         *
         * What actually keeps the SD task from reading this mid-update is the
         * IsBusy() interlock above: a second listing is refused while one is in
         * flight, so the field is not rewritten under a running LIST_DIRECTORY.
         *
         * The guard is kept regardless -- it costs a few instructions and keeps
         * all three sites that touch these path fields symmetric, so the next
         * person to add one inherits the safe shape rather than having to
         * work out which fields have external readers. */
        taskENTER_CRITICAL();
        memcpy(pSDCardRuntimeConfig->opDirectory, pBuff, fileLen);
        pSDCardRuntimeConfig->opDirectory[fileLen] = '\0';
        taskEXIT_CRITICAL();
    } else {
        /* No operand: list the working directory. Clearing is what makes the
         * operand transient -- otherwise the PREVIOUS listing's operand would
         * silently serve this one, which is the same defect wearing a
         * different hat. */
        taskENTER_CRITICAL();
        pSDCardRuntimeConfig->opDirectory[0] = '\0';
        taskEXIT_CRITICAL();
    }
    
    /* #1115: sd_card_manager_DataReadyCB() (app_freertos.c) delivers this
     * listing's bytes through sd_reply_write_usb/tcp, which write straight
     * into UsbCdc_WriteToBuffer()/wifi_tcp_server_WriteBuffer() -- NOT
     * context->interface->write() (SCPI_USB_Write/SCPI_TCP_Write) -- because
     * that callback runs on the SD task with no scpi_t* of its own. So
     * neither pending_delimiter nor line_open is tracked for those bytes,
     * and a ';' armed for THIS unit (processCommand(), parser.c) would sit
     * un-flushed until the listing's own bytes have already gone out, then
     * land AFTER them at the deferred end-of-message writeNewLine() instead
     * of before them -- corrupting the response
     * ("1\r\n__END_OF_LIST__ OK;\r\n" instead of
     * "1;\r\n__END_OF_LIST__ OK\r\n"). Flush it NOW, through the real funnel,
     * strictly before arming the SD task below (pSDCardRuntimeConfig->mode
     * is the SD task's own signal to start, so nothing from DataReadyCB can
     * reach the wire ahead of this call). A zero-length write carries no
     * payload of its own either way -- see writeData()'s matching #1115
     * comment (parser.c) for the other half of this mechanism. */
    context->interface->write(context, "", 0);

    /* #1689 (PR #1715 audit r4, finding 2): that flush is a write, and can be
     * the one that cuts this message's reply. The listing's bytes go out past
     * the funnel (the SD task has no scpi_t), so the cut latch cannot stop
     * them: do not arm. Release the claim, so the next SD command is not
     * refused as busy, and report the lost listing. Nothing else was set up
     * yet (no ticket, no framing record, `mode` unwritten). No second error:
     * the cut queued -400, and SCPI_RES_OK keeps processCommand from adding
     * -200. */
    if (context->reply_cut) {
        sd_card_manager_ReleaseClaim();  /* #829 release */
        LOG_E("SD:LIST? - not started: the reply was cut");
        SCPI_ReplyCutLoss(context);
        result = SCPI_RES_OK;
        goto __exit_point;
    }

    /* #1399: this listing's framing record starts empty. Safe to clear here:
     * the claim and the IsBusy() refusal above mean no other reply is in
     * flight, and the SD task cannot write a byte of THIS one until `mode`
     * is set below. The generation it returns is how the timeout finds this
     * listing's record even if another listing has reset it since. */
    const uint32_t framingGen = sd_reply_FramingReset();

    // Set mode to LIST_DIRECTORY and let sd_card_manager handle it
    const bool listOverTcp = wifi_tcp_server_ContextIsTcp(context);   /* #598 */
    pSDCardRuntimeConfig->replyTarget = listOverTcp
            ? SD_CARD_REPLY_WIFI_TCP : SD_CARD_REPLY_USB;
    pSDCardRuntimeConfig->replyGeneration =
            listOverTcp ? wifi_tcp_server_GetIssuerGeneration() : 0u;   /* #599, #1073 */
    /* #1479: bind this listing's completion to this wait, before `mode`. */
    const sd_card_manager_op_ticket_t ticket = sd_card_manager_OpTicketOpen(
            SD_WaiterOf(context), SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_LIST_DIRECTORY;  /* #829: LAST write */
    if (!SD_ArmOrRefuse(context, "LISt", pSDCardRuntimeConfig)) {
        /* #955: `mode` is cleared inside SD_ArmOrRefuse, under the claim.
         * `result` is already SCPI_RES_ERR from its initialiser -- do not add
         * an assignment here, that would be a behaviour change. */
        sd_card_manager_OpTicketAbandon(ticket);
        goto __exit_point;
    }

    // Wait for sd_card_manager to complete listing (up to 10 seconds for large
    // directories). #780: PUMPED — a listing is delivered through DataReadyCB
    // while we wait, and over USB this same task is what drains it. A plain
    // block deadlocks the two until the timeout fires, so every listing larger
    // than the idle USB buffer took exactly 10 s and reported failure.
    bool listed = false;
    if (!sd_card_manager_WaitForCompletionPumped(ticket, SCPI_SD_LIST_TIMEOUT_MS,
                                                 &listed)) {
        LOG_E("SD:LIST? - Operation timeout\r\n");
        /* fw#1501 r2: clears `mode` only while THIS listing's ticket holds. */
        sd_card_manager_OpTicketCancel(ticket, pSDCardRuntimeConfig);
        /* #1399: frame the error against what actually reached the wire.
         * The listing's bytes went out past the funnel, so line_open has not
         * followed them; sd_card_manager_DataReadyCB() recorded the line
         * state of the bytes the transport accepted instead.
         *  - Nothing accepted (the SD task never got to the listing): leave
         *    the state alone. Forcing line_open = TRUE here would make
         *    SCPI_ErrorEmit() (error.c) prepend a spurious blank line, which
         *    is the #1115 round-2 finding.
         *  - Accepted, last byte LF: the line is closed; no lead.
         *  - Accepted, stalled mid-entry: the line is open, so the error
         *    starts on a line of its own instead of being glued onto the
         *    half-written entry (the residual #1115 had to accept).
         * Clearing the mode does not stop a listing in progress, so the
         * record is read by closing it: the SD task writes nothing more of
         * this listing (its next attempt aborts it), and the record is final
         * when read -- no listing byte can land between it and the error. */
        SdReplyFraming_ReconcileTimeout(sd_reply_FramingClose(framingGen),
                                        &context->line_open,
                                        &context->unit_output,
                                        &context->msg_payload);
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* #1385 (audit r2): a reopen latched while this listing ran means its
     * opener has gone. The pumped wait may have seen the edge and abandoned
     * the listing, or may not have -- the edge can land in the very slice the
     * listing completes in, or after it -- so decide here, once, before the
     * parser's end-of-message flush: drop the previous opener's queued and
     * in-flight bytes and return OK without marking output. No error is
     * pushed: the queue now belongs to the new session. The recovery still
     * runs when this command returns and counts the edge. USB only: a TCP
     * listing has no reopen edge. Returning without marking output does NOT
     * stop the line ending: processCommand (parser.c) marks an empty
     * successful query's line open itself, so writeNewLine still writes a
     * CRLF. SCPI_USB_Flush (UsbCdc.c) drops that while the latch is set
     * (audit r3); this re-check is what lets the listing stop here rather
     * than run its success path. */
    if (!listOverTcp && UsbCdc_ReopenAbandonInCommand()) {
        result = SCPI_RES_OK;
        goto __exit_point;
    }

    /* #1474: LIST_DIR always reports success -- a directory it could not read
     * is its FAILED marker -- so a failure here means LIST_DIR never ran: the
     * mount or the drive select failed, the saved file or directory name was
     * refused, or the operation was torn down. It can no longer run either (sd_OpSignalFailed,
     * sd_OpSignalTornDown), so no listing byte was or will be sent and the
     * framing state needs no reconciling. Before this the reply was a blank
     * line and no error. */
    if (!listed) {
        SCPI_ExecutionError(context, "SYST:STOR:SD:LISt?: nothing listed (no mount, refused or cancelled)");
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* #1115: the listing completed and its bytes (ending in one of
     * sd_card_manager.c's SD_LIST_END_OK/INCOMPLETE/FAILED markers, none of
     * which end in SCPI_LINE_ENDING) already went out through the same
     * bypass. Reconcile line_open by hand to what SCPI_TrackLineOpen()
     * (SCPIInterface.c) would have computed had this gone through the
     * funnel like every other direct writer -- so the deferred
     * end-of-message writeNewLine() (parser.c) still closes the line, and a
     * unit after this one in the same compound message still gets its own
     * leading ';' (processCommand(), parser.c, reads first_output, which
     * the same call now reconciles against line_open). */
    context->line_open = TRUE;
    /* #1400: and that open line is the listing's LAST line (its end marker),
     * so a following unit's ';' starts a new line rather than landing on the
     * marker ("__END_OF_LIST__ OK;1"). A lone SD:LISt? is unchanged: the
     * end-of-message line ending closes the marker line as before. */
    context->line_multiline = TRUE;
    /* #1403: the listing is this unit's payload, written past the funnel.
     * unit_output keeps a stray-parameter refusal from withdrawing a reply
     * that DID reach the wire (processCommand(), parser.c). */
    context->unit_output = TRUE;
    context->msg_payload = TRUE;

    result = SCPI_RES_OK;
__exit_point:
    return result;

}

/* #854: is a streaming session live right now?
 *
 * SYST:STOR:SD:BENCHmark arms SD_CARD_MANAGER_MODE_WRITE on the SHARED SD
 * settings, and streaming_Task recomputes its SD routing from that mode on
 * EVERY task wake (streaming.c, the "SD card logging enabled" override):
 *
 *     enable && mode == WRITE && ActiveInterface != WiFi  ->  hasSD
 *
 * So a benchmark started during a USB-only session -- one that never asked
 * for SD at all -- flips that session's hasSD true, and its encoded rows go
 * into benchmark_<tick>.dat beside the requested pattern. Three things are
 * wrong at once: the artifact no longer matches `size_kb x 1024` bytes of the
 * pattern; `writeSpeedBps` times a card that is absorbing someone else's
 * writes and reports the result as the card's speed; and the session's rows
 * land in a file the user never named, which the benchmark's own exit restore
 * then erases the last pointer to.
 *
 * `IsEnabled || Running`, not `&&`: the two flags are set (and cleared) in
 * separate steps at start and stop, so an `&&` test leaves a window open in
 * both directions. Same form as SCPI_SetStreamFormat's #619 guard and
 * SCPI_ADCChanEnableSet's #116 guard.
 *
 * Read under a critical section so the PAIR is one snapshot. Each flag is
 * individually atomic on PIC32MZ, but reading them a few instructions apart
 * can straddle a start that sets IsEnabled between the two loads. That is a
 * snapshot and not a lock -- see the arm site for what remains. */
static bool SD_StreamingIsLive(void) {
    const StreamingRuntimeConfig *cfg =
            (const StreamingRuntimeConfig *)BoardRunTimeConfig_Get(
                    BOARDRUNTIME_STREAMING_CONFIGURATION);
    bool live;
    taskENTER_CRITICAL();
    live = (cfg->IsEnabled || (cfg->Running != 0u));
    taskEXIT_CRITICAL();
    return live;
}

/**
 * @brief Perform SD card write speed benchmark
 * 
 * This function tests SD card write performance by writing a specified amount
 * of test data to the SD card and measuring the time taken.
 * 
 * Usage: STOR:SD:BENCH <size_kb> [,<pattern>]
 *   size_kb: Size of test data in kilobytes (1-1024)
 *   pattern: Optional test pattern (0=zeros, 1=sequential, 2=random)
 * 
 * Example: STOR:SD:BENCH 1024      # Write 1MB of zeros
 *          STOR:SD:BENCH 512,1     # Write 512KB of sequential data
 */
scpi_result_t SCPI_StorageSDBenchmark(scpi_t * context) {
    /* #589: the benchmark arms a WRITE like any other SD operation, so
     * it is refused while the SD task is suspended for the same reason.
     * It has no IsBusy fast-path guard at entry (#736: a running benchmark
     * OWNS the logging target, and re-entrancy is excluded by its own
     * testInProgress flag), which is why it needed naming separately. It DOES
     * take the #829 manager claim at the arm, like every other SD command --
     * see the block above the mode write. */
    if (SD_RefuseIfSuspended(context, "BENCHmark")) {
        return SCPI_RES_ERR;
    }
    int32_t testSizeKB = 0;
    int32_t pattern = 0;
    scpi_result_t result = SCPI_RES_ERR;
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    /* #728: the benchmark writes its temp name into the SHARED logging target
     * (`file`) because it runs through mode=WRITE — the real logging path —
     * so it cannot use the `opFile` side-channel #724 added for the READ /
     * CRC / DELETE operands. Left as-is, a later SD-armed stream that does not
     * re-issue SYST:STOR:SD:FILE logs into benchmark_XXXX.dat instead of the
     * user's target: the same silent data-loss class as #724.
     *
     * The whole benchmark runs synchronously inside this callback (write loop,
     * then mode=NONE), so a save/restore is sufficient — no completion
     * callback needed. Restored at __exit_point on every path. */
    char savedLogFile[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1];
    char benchLogFile[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1] = {0};
    bool logFileClobbered = false;
    uint32_t benchNameSeq = 0;    /* #958: this run's name discriminator */
    bool ownsBenchFlag = false;   /* #736: did THIS call claim testInProgress? */
    /* Size MUST match the struct field, which is [LEN_MAX + 1] — LEN_MAX (40)
     * is the longest ACCEPTED name and the field carries a 41st byte for the
     * terminator. Sizing this [LEN_MAX] silently dropped the 40th character of
     * a legal max-length target on restore (#736 audit).
     * memcpy, not snprintf("%s"): equal-sized buffers make GCC flag the format
     * as possibly truncating (-Werror=format-truncation). Copying the whole
     * fixed-size buffer carries the terminator with it; the explicit NUL is
     * belt-and-braces if `file` were ever unterminated. */
    /* Under the same critical section the SD:FILE setter and the restore path
     * use. A guarded writer does not protect an unguarded reader: this is a
     * 41-byte multi-word copy, so USB SCPI (pri 7) landing a SYST:STOR:SD:FILE
     * mid-copy would leave savedLogFile holding a prefix of the old name and a
     * suffix of the new one — a filename no command ever selected, which the
     * restore would then write back. All three sites that touch `file` are now
     * symmetric (#736 audit). */
    /* NB: the snapshot itself happens AFTER the ownership claim below, not
     * here — see the comment at that point for why. */
    
    // Check if SD card is enabled
    if (!pSDCardRuntimeConfig->enable) {
        context->interface->write(context, SD_CARD_NOT_ENABLED_ERROR_MSG, strlen(SD_CARD_NOT_ENABLED_ERROR_MSG));
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    
    // Double-check that SD card is actually present
    if (!SCPI_CheckSDCardPresent(context)) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    
    // Check if a test is already in progress
    if (gSDBenchmarkResults.testInProgress) {
        SCPI_ExecutionError(context, "SYST:STOR:SD:BENCH: benchmark already in progress");
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* #854: refuse while a streaming session is live -- see SD_StreamingIsLive
     * for the coupling. A refusal, rather than a narrower window, is the only
     * option available here: unlike SCPI_StartStreaming (#851) the benchmark
     * has no "stop the previous session" step to arm below, and it cannot arm
     * a write the streaming task would ignore, because that task routes on the
     * shared mode and not on the arming caller.
     *
     * This is a fast path only, like the testInProgress check above it --
     * parameter parsing follows, and USB SCPI (pri 7) preempts WiFi SCPI
     * (pri 2) with no shared dispatch mutex. The authoritative tests are the
     * one folded into the ownership claim below and the one at the arm.
     *
     * Before parsing, deliberately: the command is refused whatever its
     * operands say, and the enable / card-present rejects above return before
     * parsing too. */
    if (SD_StreamingIsLive()) {
        SCPI_ExecutionError(context,
                            "SYST:STOR:SD:BENCH: rejected, streaming is active "
                            "(stop streaming first)");
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Get test size parameter (required)
    //
    // #888: no second SCPI_ErrorPush here. The -109 that used to sit here was
    // not just redundant but usually WRONG: `SD:BENCHmark BANANA` would report
    // -104 followed by a spurious -109 "Missing parameter" when the parameter
    // was present. Safe to delete because SCPI_ParamInt32 -> ParamSignUInt32
    // queues on every reachable failure exit -- the walk is written out in
    // full on ADCChanRangeSetClaimed (SCPIADC.c) and applies verbatim here.
    //
    // Evidence status: source-level only, like the SD:CRC site above. With no
    // card inserted SCPI_CheckSDCardPresent returns first ("Error !! No SD
    // Card Detected", -200, COM7 2026-09-18), so the #888 bench run could not
    // reach this parse either way -- which is why the "would report" above is
    // conditional rather than a measurement.
    // The goto stays exactly as it was.
    if (!SCPI_ParamInt32(context, &testSizeKB, TRUE)) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    
    // Validate test size (1KB to 1024KB)
    if (testSizeKB < 1 || testSizeKB > 1024) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        context->interface->write(context, "\r\nError: Test size must be 1-1024 KB\r\n", 38);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    
    // Get optional pattern parameter
    // #876: an unparseable pattern (`BENCH 64,BANANA`) rejects instead of
    // running pattern 0 and attributing the result to it. Same exit as the
    // range check below, i.e. BEFORE the atomic claim.
    pattern = 0; // Default to zeros
    if (SCPI_OptionalParamInt32(context, &pattern) == SCPI_OPT_BAD) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    
    // Validate pattern
    if (pattern < 0 || pattern > 2) {
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        context->interface->write(context, "\r\nError: Pattern must be 0-2\r\n", 30);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    
    /* #736 audit: ATOMIC test-and-set, and it must come BEFORE any write to
     * gSDBenchmarkResults. The early `if (testInProgress)` reject above is only
     * a fast path — parameter parsing sits between it and this point, and USB
     * SCPI (pri 7) preempts WiFi SCPI (pri 2) with no shared dispatch mutex, so
     * two BENCH invocations could both pass that check and both enter. Claiming
     * the flag under a critical section makes exactly one of them the owner; the
     * loser rejects here instead of running a second benchmark concurrently
     * (which would also corrupt the save/restore pairing this PR relies on).
     *
     * Ordering matters as much as atomicity: the counter reset used to run
     * ahead of the claim, so a loser zeroed totalBytesWritten/totalTimeMs/
     * writeSpeedBps and then bailed — destroying a completed run's results, or
     * letting BENCH? read resultAvailable=true beside zeroed counters, from a
     * call that never ran. Everything below this point is owner-only. */
    bool benchAlreadyRunning;
    bool streamWentLive;
    taskENTER_CRITICAL();
    /* #854: the streaming test belongs INSIDE this critical section, not
     * beside it. Split out, it would be a second check-then-act on the same
     * decision -- and the whole point of claiming under a critical section is
     * that the claim is taken only when the conditions to run were true at
     * the instant of the claim. Folding it in means a claimed benchmark never
     * exists concurrently with a session that was ALREADY live; only a start
     * that publishes IsEnabled afterwards can still overlap, and that is what
     * the arm-time test below is for.
     *
     * The helper is CALLED rather than its predicate re-typed here, even
     * though it takes a critical section of its own. FreeRTOS critical
     * sections nest -- vTaskEnterCritical counts into
     * pxCurrentTCB->uxCriticalNesting (FreeRTOS_tasks.c) and only the
     * outermost exit re-enables interrupts -- so the read still happens with
     * this section held. Inlining the test instead would have put a second
     * copy of `IsEnabled || Running` two hundred lines from the first, which
     * is how the two drift apart. */
    streamWentLive = SD_StreamingIsLive();
    benchAlreadyRunning = gSDBenchmarkResults.testInProgress;
    if (!benchAlreadyRunning && !streamWentLive) {
        gSDBenchmarkResults.testInProgress = true;
    }
    taskEXIT_CRITICAL();
    if (benchAlreadyRunning) {
        SCPI_ExecutionError(context, "SYST:STOR:SD:BENCH: benchmark already in progress");
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    if (streamWentLive) {
        /* Reported separately from the fast path above so the log says which
         * of the two observed it: reaching HERE means streaming started while
         * this command was parsing its operands, which is a different fact
         * about the device from "streaming was already running". */
        SCPI_ExecutionError(context,
                            "SYST:STOR:SD:BENCH: rejected, streaming started "
                            "during parameter validation");
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    ownsBenchFlag = true;
    /* fw#1643: the benchmark fills and drains the SD ring like a stream, but
     * STR:STATS?'s SD ring fields describe the last SESSION: stop recording
     * them. Deliberately never resumed here -- the SD task can still be
     * draining bench data after this callback returns (idle-wait timeout,
     * stall exit) -- so the next session arm or STATS:CLEar resumes it. */
    sd_card_manager_PauseRingMetrics();

    /* #1279: measure the CARD, not the previous stream's partition. A WiFi or
     * USB stream leaves the SD circular at 4 KB and the SD DMA write buffer at
     * 512 B, and this benchmark drains through both, so without this it
     * reported ~4.5x below the card's speed until the next SD stream or a
     * reboot. A no-op unless they are small.
     *
     * After the testInProgress claim, so a second BENCHmark has already been
     * refused and cannot re-partition under this one; before the SD claim and
     * the arm, because the re-partition refuses while the SD manager has a
     * mode armed. Refusing on failure is the point: a result taken through the
     * small buffers is the wrong answer this ticket exists to stop. That
     * includes refusing rather than discarding a reply still queued for the
     * host (an earlier reply in the same message, or this command's echo) that
     * the restore could not send first -- see SCPI_RestoreIdleSdBuffers. */
    if (!SCPI_RestoreIdleSdBuffers()) {
        SCPI_ExecutionError(context,
                            "SYST:STOR:SD:BENCH: rejected, could not restore "
                            "the idle SD buffers after a non-SD stream - retry");
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* Snapshot the logging target HERE, after the claim — not at function
     * entry. SCPI_StorageSDLoggingSet rejects SD:FILE only once testInProgress
     * is set, so an SD:FILE from the other transport arriving during parameter
     * parsing is legitimately ACCEPTED. Snapshotting at entry captured the
     * pre-command name, and the exit restore then reverted the change the
     * device had just acknowledged — a silent lost update, and an arbitrary
     * boundary (rejected after the claim, silently discarded before it).
     *
     * Taking it after the claim makes the rule consistent in both directions:
     * an SD:FILE that is ACCEPTED always takes effect, and one that is
     * REJECTED never does. Under the same critical section as every other
     * reader of the field (Qodo #736). */
    taskENTER_CRITICAL();
    memcpy(savedLogFile, pSDCardRuntimeConfig->file, sizeof(savedLogFile));
    taskEXIT_CRITICAL();
    savedLogFile[sizeof(savedLogFile) - 1] = '\0';

    // Initialize benchmark results (owner-only — see the ordering note above)
    /* #1336: one critical section, flag first. The numbers used to be zeroed
     * BEFORE resultAvailable was cleared, so a query from the other transport
     * between the stores could read "available" with zeroed numbers -- and,
     * now that a path is reported, pair them with the previous run's file. */
    taskENTER_CRITICAL();
    gSDBenchmarkResults.resultAvailable = false;
    gSDBenchmarkResults.totalBytesWritten = 0;
    gSDBenchmarkResults.totalTimeMs = 0;
    gSDBenchmarkResults.writeSpeedBps = 0;
    gSDBenchmarkPath[0] = '\0';
    gSDBenchmarkParts = 0U;
    taskEXIT_CRITICAL();
    
    /* Create the test file name in our OWN buffer first, then publish it under
     * one critical section.
     *
     * benchLogFile is the sentinel the exit compare uses to tell "still ours"
     * from "someone else set a new target while we ran" (#728). Building it by
     * writing `file` and then reading `file` back was two separate unguarded
     * statements, so an SD:FILE landing between them would seed the sentinel
     * with the INTERLOPER's name — and sd_card_manager_IsBusy() is still false
     * here (mode is not set to WRITE until below), so such a command IS
     * accepted. The exit compare would then match and silently revert the
     * user's accepted target. Seeding from our own string instead makes the
     * sentinel un-poisonable, and makes this the fourth symmetric `file` site
     * (#736 audit round 6).
     *
     * #958: the tick is used WHOLE. It used to be masked to 16 bits, so the
     * name repeated every 65536 ticks -- 65.5 s at the 1 kHz tick -- and the
     * open this name is about to be armed against TRUNCATES
     * (SYS_FS_FILE_OPEN_WRITE_PLUS, sd_card_manager.c OPEN_FILE). Two
     * benchmarks 65.5 s apart on one board therefore targeted the same file
     * and the second destroyed the first's, with no error, no log line and
     * nothing a client could have done about it. The three python tests that
     * snapshot `benchmark_*.dat` before a run and delete only the set
     * difference (test_728 / test_851 / test_943) cannot defend against that:
     * their protection is about which files they REMOVE, and this loss happens
     * inside the open.
     *
     * WITHIN ONE BOOT THE NAME CANNOT REPEAT, and what guarantees that is the
     * SEQUENCE field, not the tick. gBenchNameSeq is incremented once per
     * named run and never reset while the board is up, so two runs of one boot
     * cannot produce the same name however long that boot has lasted.
     *
     * The tick alone does NOT give that, and the first revision of this
     * comment claimed it did. TickType_t is 32-bit here
     * (configTICK_TYPE_WIDTH_IN_BITS is TICK_TYPE_WIDTH_32_BITS,
     * FreeRTOSConfig.h:125), so it wraps after 49.7 days of uptime and two
     * runs exactly one wrap apart would share a value. What that first
     * revision actually established is narrower and still true: CONSECUTIVE
     * runs cannot share a tick, because this callback cannot run to completion
     * in under a tick. Its LAST step is the drain-and-close wait below
     * (`while (!sd_card_manager_IsIdle() && idleWait < 500) vTaskDelay(10)`),
     * and the close it waits for happens in the SD task. The loop cannot exit
     * without entering: the `mode = MODE_NONE` +
     * sd_card_manager_UpdateSettings() immediately above it forces
     * currentProcessState = DEINIT, and sd_card_manager_IsIdle() is IDLE-or-
     * INIT only (sd_card_manager.c:3801), so the first test is false and the
     * body runs -- one vTaskDelay(10) is ten ticks. The re-entrancy interlock
     * (`testInProgress`, claimed above) means the next run's name is not built
     * until this one has returned, so two names built on the SUCCESS PATH are
     * >= 10 ticks apart, whichever transport calls it -- USB SCPI at priority 7
     * or WiFi SCPI at 2 -- because it comes from the wait, not from who
     * preempts whom.
     *
     * SUCCESS PATH is the operative qualifier, and an earlier revision of this
     * comment left it out. The name is published a few lines below, and six
     * `goto __exit_point` paths between there and the drain wait return without
     * ever reaching it -- the claim failure, the #854 arm-time re-check, the
     * SD_ArmOrRefuse failure, a suspend during the arm, and both
     * response-buffer failures. Each of those has already published a name and
     * pays none of the ten ticks, so two runs a few ticks apart is reachable.
     * The pre-merge audit on #1027 found this stated as a flat guarantee.
     *
     * It no longer matters for uniqueness -- that is the sequence's job, and the
     * sequence advances on every one of those paths too, because it advances
     * before the name is built. It is corrected because a comment that
     * overstates a guarantee is what the next reader relies on instead of the
     * code. None of it says anything about two runs a WRAP apart, which is the
     * gap Qodo found on this PR's first review.
     *
     * The tick stays as the LEADING field because it is the half a human and
     * the companion test can read: test_958_benchmark_scratch_name_unique.py
     * asserts it advances by roughly the elapsed wall clock, and that is the
     * arm which actually discriminates pre-#958 firmware from post. The
     * sequence makes the name unique; the tick makes it legible.
     *
     * WHAT THIS DOES NOT FIX, and it is the other half of #958: a reboot
     * restarts the sequence at 1 (it is pre-incremented, so 0 is never
     * produced) and the tick at 0, so NEITHER field distinguishes one boot
     * from another, and a run after a reboot can land on the name of a file
     * left on the card before it and truncate it silently.
     *
     * Precisely when, because the first revision of this paragraph was not
     * precise: it is NOT that every boot's first run shares one name. The
     * tick above is sampled HERE, at naming time, not at boot -- so two
     * first-runs collide only when they arrive at the same post-boot offset,
     * and benchmark_5000_1.dat and benchmark_10000_1.dat are different names.
     * A coincidence nothing prevents rather than a certainty, which is all the
     * defect needs. No counter kept in RAM can fix that half; only asking the
     * card can. The
     * issue's preferred shape -- stat the candidate, advance a discriminator
     * when it exists, refuse after a bounded number of attempts -- is the fix
     * for that and it CANNOT be implemented at this site: the FAT volume is
     * not mounted here. The SD task mounts it only inside a session
     * (sd_card_manager.c:1457, reached only when `mode != MODE_NONE`, :1398)
     * and unmounts it at the end of one (:1715); SYS_FS_AUTOMOUNT_ENABLE is
     * false (configuration.h:98). A SYS_FS_FileStat() from this callback --
     * which runs with the manager IDLE, i.e. unmounted -- therefore fails.
     * `directory` (default "DAQiFi", CommonRuntimeDefaults.h:160) carries no
     * "/mnt/" prefix, so SYS_FS_GetDisk() takes its "assume the default
     * volume" branch (sys_fs.c:196-206) rather than its named-mount-point
     * branch, and finds `gSYSFSCurrentMountPoint.inUse == false` --
     * SYS_FS_ERROR_NO_FILESYSTEM (sys_fs.c:205), not NO_PATH / NO_FILE. That
     * error is also what a `directory` written WITH a "/mnt/" prefix would
     * get here, by the sibling branch (sys_fs.c:191, SYS_FS_ERROR_INVALID_NAME
     * for a `/mnt/` path matching no in-use volume) -- same conclusion either
     * way: neither is the "genuinely absent" NO_PATH / NO_FILE that
     * sd_BucketDirExists() treats as free. Failing safe on it (the required
     * convention) would refuse EVERY benchmark; reading it as "name is free"
     * would be a probe that answers nothing. The existence question can only
     * be asked where the volume is mounted, which is the SD task -- see the
     * follow-up on #958 for the shape that does it there, at the point the
     * final path is resolved, without touching the shared truncating open. */
    taskENTER_CRITICAL();
    benchNameSeq = ++gBenchNameSeq;
    taskEXIT_CRITICAL();
    snprintf(benchLogFile, SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX,
             "benchmark_%lu_%lu.dat", (unsigned long)xTaskGetTickCount(),
             (unsigned long)benchNameSeq);
    benchLogFile[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX] = '\0';
    taskENTER_CRITICAL();
    memcpy(pSDCardRuntimeConfig->file, benchLogFile, sizeof(benchLogFile));
    pSDCardRuntimeConfig->file[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX] = '\0';
    /* #958: set with the name it qualifies, in the same critical section. */
    pSDCardRuntimeConfig->uniqueTarget = true;
    /* ⛔ #1124 r40 AUDIT HIGH: SWAPPING THE NAME WITHDRAWS THE OVERWRITE GRANT,
     * as SD:DIRectory's change has done since r19 (see its RULING V=A block).
     * A ",1" staged by SD:FILE authorises the name it was given with. Left
     * set here, this arm consumes it and binds it to the benchmark's own
     * name: the scratch file is unique-suffixed, but the gate checks the
     * UNSUFFIXED manifest, so an earlier capture's benchmark_<t>_<n>.dat.mfst
     * would be removed under a grant given for a different file. Same
     * critical section as the name write, so no reader sees the benchmark
     * name carrying the old grant. A user who wanted that grant re-issues
     * SD:FILE ... ,1 -- the same cost the per-session consume already has.
     * The exit restore below clears it again, which is a no-op today (SD:FILE
     * is refused while benchmark owns the target, so nothing can stage a
     * grant in between); it is there so that EVERY write of the target name
     * decides the grant in the same critical section, which
     * tests/host/check_1124_r41_name_grant.py pins without exemptions. */
    pSDCardRuntimeConfig->overwriteExisting = false;
    taskEXIT_CRITICAL();
    logFileClobbered = true;   /* #728: restore the logging target on exit */

    /* #925: take the manager's #829 claim across the arm, the same way every
     * other SD entry point in this file does (SD_ClaimOrRefuse -> operands ->
     * `mode` LAST -> SD_ArmOrRefuse, which releases on both of its paths).
     *
     * BENCHmark used to be the ONE arm that took no #829 claim. That was
     * defensible while the flag only had to serialise SCPI handlers against
     * each other: #736's testInProgress interlock already excludes a second
     * benchmark, and this callback owns the logging target for its duration.
     * It stopped being defensible when #925 added the shared-SPI4
     * exclusive-lock leak watchdog to app_SDCardTask. That watchdog holds THIS
     * flag across its "still idle, still holding the lock" re-check AND its
     * DRV_SDSPI_ReleaseBus() call, specifically so that no SCPI command can
     * arm inside the unwind -- and ReleaseBus resets the SDSPI
     * transfer/detect/command FSM, which unmounts the card. Every other SD
     * command was excluded by the claim; this one was not, so a BENCHmark
     * arriving from the pri-7 USB SCPI task could arm a WRITE that the pri-5
     * SD task then tore down underneath it, mid-benchmark. Taking the same
     * flag here closes that hole by reusing an already-vetted primitive rather
     * than inventing a second interlock.
     *
     * SD_ClaimOrRefuse()/SD_ArmOrRefuse() are not reused verbatim only because
     * the benchmark arms through sd_card_manager_UpdateSettingsForPlainWrite()
     * (#824) instead of the generic sd_card_manager_UpdateSettings() that
     * SD_ArmOrRefuse wraps. The claim/write-mode-last/arm/release SHAPE is
     * identical -- see SCPI_StorageSDCrcStart for the wrapped form.
     *
     * Placed before the #854 streaming re-check below so both refusals are
     * covered by one claim and the arm sequence is contiguous: nothing between
     * this point and sd_card_manager_UpdateSettingsForPlainWrite() blocks or
     * yields, so the window the watchdog has to exclude is a handful of
     * stores.
     *
     * A refusal here is safe on exactly the same argument as the #854 refusal
     * below: it lands on the shared __exit_point with `logFileClobbered`
     * already true (so the user's logging target is restored) and
     * `ownsBenchFlag` true (so testInProgress is cleared), and nothing has
     * been armed -- `mode` is still MODE_NONE and the SD task does no work
     * without it (sd_card_manager.c:1397), so the clobbered name is inert.
     *
     * The message is deliberately distinct from the streaming refusals: from
     * the bench, "the manager is busy / the bus is being unwound" and
     * "streaming started while arming" are different device facts and want
     * different next actions. */
    if (!sd_card_manager_TryClaim()) {
        SCPI_ExecutionError(context,
                            "SYST:STOR:SD:BENCH: rejected, the SD manager is "
                            "busy (another SD command, or the #925 leak "
                            "watchdog is unwinding the SPI4 lock) - retry");
        /* LOG_SD_BUSY() takes a string literal; format the state instead, the
         * same way SD_ClaimOrRefuse does for its named commands. */
        LOG_E("SD:BENCH - could not claim the SD manager, state=%s mode=%s\r\n",
              sd_card_manager_GetStateName(),
              sd_card_manager_GetModeName());
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* #854: re-validate at the ARM, not only at the claim.
     *
     * The OWNERSHIP claim above (testInProgress -- not the #829 manager claim
     * just taken, which observes no streaming state at all) is the last point
     * at which this callback observed the streaming flags, and everything
     * between there and here -- the target
     * snapshot, the counter reset, building and publishing benchmark_<tick>
     * -- is preemptible by the other transport's SCPI task. A START landing
     * in that gap would publish IsEnabled and then find mode == WRITE waiting
     * for it, which is exactly the adoption this issue is about. Re-testing
     * immediately before the mode write is the same "re-validate at the arm,
     * not just at the gate" shape #845 gave SCPI_StartStreaming's cap inputs.
     *
     * Why refusing HERE is safe even though `file` has already been
     * clobbered, and it is NOT the reason you would guess. The manager does
     * not keep a private copy to fall back on: sd_card_manager_Init stores
     * the caller's POINTER (`gpSDCardSettings = pSettings`,
     * sd_card_manager.c:1012) and app_freertos.c:447 hands it
     * `&gpBoardRuntimeConfig->sdCardConfig` -- the very object
     * BoardRunTimeConfig_Get returns here (BoardRuntimeConfig.c:59). The two
     * ALIAS, which is also why UpdateSettings' memcpy is a self-copy for every
     * SCPI caller. So the benchmark name written above is visible to the SD
     * task the instant it is written.
     *
     * It is INERT, which is the actual guarantee. The SD task does no work
     * unless `mode != SD_CARD_MANAGER_MODE_NONE` (sd_card_manager.c:1397), and
     * this refusal returns BEFORE the `mode = WRITE` write below -- so `mode`
     * is still whatever it was when the enable/present/claim checks passed,
     * and the only mode that would open `file` is the WRITE this refusal
     * declines to arm (READ / CRC / DELETE open the transient `opFile`
     * instead, :1407). logFileClobbered then restores the name at
     * __exit_point, under the same critical section every other writer uses.
     *
     * It DOES leave the result counters zeroed, so a `BENCH?` afterwards
     * reports "no benchmark result available" rather than the previous run's
     * numbers. That is the existing contract for every post-claim failure --
     * the not-ready timeout, the buffer-take failure and the write failure all
     * do the same -- and it is the right side of the line the ordering comment
     * at the claim draws: destroying results is only wrong for a caller that
     * never became the owner. This one did.
     *
     * WHAT THIS DOES NOT CATCH, and it is much bigger than it looks. An
     * earlier revision of this comment said the residual was "the few
     * instructions between this test and the mode write". That is wrong by
     * about three orders of magnitude, and the adversarial audit on PR #855
     * is what corrected it.
     *
     * SCPI_StartStreaming publishes IsEnabled LAST. It arms SD -- `mode =
     * WRITE` plus sd_card_manager_UpdateSettingsForStreamingLog
     * (SCPIInterface.c:4329-4330) -- and then waits for the file to open in a
     * `readyWait < 500` loop of `vTaskDelay(10 ms)` (:4338), i.e. up to FIVE
     * SECONDS, all before `IsEnabled = true` at :4508. `Running` is set later
     * still, inside Streaming_Start. So for that entire span both flags read
     * false and every test in this function -- fast path, claim and this one
     * -- sees "no stream".
     *
     * The consequence is the #728 hazard from the other direction: this
     * callback has already published benchmark_<tick>.dat into the SHARED
     * `file` (the manager aliases it, see below), so a START arriving in that
     * span opens the BENCHMARK'S name and logs the user's session into it.
     *
     * That race is pre-existing and is NOT widened here: the clobber, its
     * duration and START's ordering are all unchanged by this PR, and these
     * guards only ever refuse more than before. Closing it needs the gate on
     * START's side -- an exported "benchmark in progress" accessor -- which is
     * #739, closed won't-fix. Note though that #739 was decided against a
     * "~10 ms teardown window"; THIS window is a different and much larger one,
     * which is worth knowing before inheriting that decision. The evidence is
     * posted on #739 rather than acted on here.
     *
     * What this test DOES catch is a session that was already fully live when
     * this callback reached the arm -- the ordinary single-transport case, and
     * any START that got as far as publishing IsEnabled while we were between
     * the claim and here. */
    if (SD_StreamingIsLive()) {
        /* #829: every failure path after a successful claim releases it with
         * `mode` still MODE_NONE -- same contract SD_ArmOrRefuse's refusal arm
         * honours. Leaking it here would wedge the manager: IsBusy() would
         * stay true for every later SD command AND the #925 watchdog's
         * TryClaim would fail forever, disarming the leak recovery. */
        sd_card_manager_ReleaseClaim();
        SCPI_ExecutionError(context,
                            "SYST:STOR:SD:BENCH: rejected, streaming started "
                            "while arming the benchmark");
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Set SD card to write mode
    /* #690: this WRITE-mode open goes through the #689 dir-file-cap guard too.
     * Clear the flag first so the poll observes only THIS request's outcome
     * (mirrors SCPI_StartStreaming / the #503 disk-full pattern). */
    sd_card_manager_ClearStartupDirFull();
    sd_card_manager_ClearWriteRefuseReason();   /* #1480: twin of STR:START's */
    /* #1336 (#1451 r4): the accepted-byte count BEFORE the arm, so every byte
     * the session takes -- this run's or another producer's -- lands after
     * it. Compared at the end with the bytes this run wrote. */
    const uint32_t benchAccepted0 = sd_card_manager_GetAcceptedBytes();
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_WRITE;  /* #829: LAST write */
    /* #824: the benchmark ARMS a write session and it is NOT a streaming log,
     * so it says so. Staying silent here is what let a benchmark inherit a
     * live log's header cache and prepend that stream's protobuf sd_metadata
     * to a rotated benchmark_*.dat part (audit rounds 5, 6, 9) -- output that
     * no longer matches the requested pattern. */
    bool benchArmed = sd_card_manager_UpdateSettingsForPlainWrite(pSDCardRuntimeConfig);
    /* #829/#925/#936: the arm above can be refused by the same #589 suspend
     * check SD_ArmOrRefuse guards every other SD-arming command with (WiFi
     * streaming owns SPI4, a WiFi FW update is in progress, or the bus is
     * quarantined after a jam) -- so, unlike before, its return is now
     * checked and acted on below, mirroring SD_ArmOrRefuse's contract in
     * full: release the claim on BOTH paths, AND clear `mode` back to
     * MODE_NONE, under the claim, on the refused one. SD_ArmOrRefuse itself
     * is not reused verbatim because it wraps sd_card_manager_UpdateSettings(),
     * not the ...ForPlainWrite() arm this callback needs. The
     * SCPI_StartStreaming SD-arm twin, #942, still discards its return.
     *
     * WHEN THE ARM SUCCEEDS, ownership has handed over from the claim flag
     * to `mode`, which is now MODE_WRITE and keeps IsBusy() true -- so there
     * is no gap between releasing (below, after this comment) and the
     * manager being busy.
     *
     * ON THE REFUSED PATH nothing was armed, so `mode` must go back to
     * MODE_NONE -- and #955 is that it must go back BEFORE the release, not
     * after. The callee's own #589 gate already reset it before returning
     * false (sd_UpdateSettingsImpl, sd_card_manager.c:3566), so the explicit
     * clear in the `!benchArmed` arm below is a second write of the same
     * value; it is kept anyway so the invariant is provable HERE rather than
     * by reading the callee, and so a future second refusal path inside
     * sd_UpdateSettingsImpl that forgot the clear cannot silently break this
     * site. What is NOT optional is its position: a clear executed after the
     * release is an unowned write that can erase a second transport's
     * freshly armed operation (#955) -- the same defect this ticket fixed at
     * every other SD-arming site in this file.
     *
     * The release therefore happens in BOTH arms below, exactly as
     * SD_ArmOrRefuse does it -- one release in the `!benchArmed` arm
     * (immediately after the clear), one in the armed arm further down.
     * Delete either one and the manager wedges permanently on that path --
     * IsBusy() stays true for every later SD command AND the #925 watchdog's
     * own TryClaim then fails forever too, which disarms the leak recovery.
     * Hoisting the clear back above the release would reopen #955.
     *
     * Released rather than held for the whole benchmark on purpose: the write
     * loop below yields for seconds, and the flag is a reservation for ARMING,
     * not a session lock -- no other SD command holds it across its operation
     * either.
     *
     * Deliberately NOT accompanied by an argument that the #925 watchdog
     * cannot act while this callback runs. Earlier revisions of this
     * comment each asserted such an argument and each was false; the
     * callback's own lifetime is unbounded (#943), so no version of that
     * claim is true. The watchdog's own recovery conditions are documented
     * at its site in app_freertos.c. */
    if (!benchArmed) {
        /* #955: clear under the claim, THEN release -- see the comment
         * block above this `if`. */
        pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_NONE;
        sd_card_manager_ReleaseClaim();

        /* Report the refusal now instead of falling into the "wait for file
         * ready" loop below: nothing was armed, so that loop can only time
         * out at its full 5 s and then blame the wrong thing -- a
         * "SPI-mode incompatible" card diagnosis -- for what is actually the
         * SD task not running at all.
         *
         * `mode` was already put back to MODE_NONE a few lines above, under
         * the claim (#955), and the callee's #589 gate had already done the
         * same before returning false -- so that store is belt-and-braces,
         * not a correction of a stale value. It is the ORDERING that
         * matters: before the release, never after.
         *
         * logFileClobbered and ownsBenchFlag are already both true at this
         * point (set above, before the claim), so __exit_point still
         * restores the caller's logging target and clears the testInProgress
         * re-entrancy flag correctly -- the same "arm-time refusal lands here
         * having clobbered `file` but never armed a WRITE" shape __exit_point's
         * own comment already documents for the #854 streaming check just
         * above this one. One difference from that #854 path: this one has
         * already called sd_card_manager_ClearStartupDirFull() (just above
         * the mode=WRITE write), so it is the first refusal to reach
         * __exit_point with that flag cleared. Benign -- it is a transient
         * advisory the SD task re-raises on its next failing open, and its
         * only cross-module reader additionally gates on mode==WRITE, which
         * this path cleared before releasing the claim -- but noted so a
         * future audit does not have to re-derive it. */
        const char *why = SD_SuspendReasonText();
        LOG_E("SD:BENCH - could not arm the operation: %s\r\n",
              why ? why : "the SD task is not accepting work");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    /* Armed: ownership has handed over from the claim flag to `mode`, which
     * is MODE_WRITE and keeps IsBusy() true -- so there is no gap between
     * releasing here and the manager being busy. Released rather than held
     * for the whole benchmark on purpose: the write loop below yields for
     * seconds, and the flag is a reservation for ARMING, not a session lock.
     * #955: the twin release lives in the `!benchArmed` arm above; both must
     * exist. */
    sd_card_manager_ReleaseClaim();
    /* #1336 (#1451 r2): this run's own write-arm number. Only a benchmark
     * arms a PLAIN write, and testInProgress (still held -- the release above
     * frees only the arming claim) admits one at a time, so no arm since this
     * run's can have replaced it. Read after the refusal test and the release
     * that #1160 requires to follow the arm directly. */
    const uint32_t benchArmSeq = sd_card_manager_GetPlainArmSeq();

    // Wait for file to be open and ready before writing
    {
        int readyWait = 0;
        /* #988: did THIS request's arm die while we were waiting for it?
         *
         * The benchmark published `mode = MODE_WRITE` a few lines above and
         * nothing in this callback touches it again before the cascade below,
         * so any OTHER value observed during the wait is proof that something
         * outside this callback destroyed the arm. That is a fact about THIS
         * request. It is what #983 could not get out of the poll, and it is the
         * whole of #988.
         *
         * WHAT #983 TRIED AND WITHDREW, written down so it is not tried again.
         * Three rounds latched what the poll OBSERVED -- a live suspend reason
         * -- and each found the same defect from a new angle: an ambient
         * condition is not evidence about this request. A live WiFi owner can
         * be sampled and then vanish without the SD task ever suspending (the
         * streaming task's dead-transport auto-stop runs at priority 6 and
         * beats the SD task at 5 to its own ownership check), and a latch set
         * from that blames a suspension for what may be a genuine card fault.
         * `mode` has no such problem: this callback is the only thing that put
         * WRITE there, so a transition AWAY from it cannot be someone else's
         * weather.
         *
         * WHO ELSE CAN MOVE `mode` WHILE THIS ARM IS IN FLIGHT -- established,
         * not assumed:
         *
         *   app_freertos.c's app_SDCard_GracefulShutdown() -- ONE function,
         *     called from BOTH teardown branches of app_SDCardTask's
         *     APP_SD_STATE_PROCESS case: "power state dropped" (->
         *     APP_SD_STATE_WAIT_POWER_UP) and the WiFi / FW-update /
         *     quarantine case (-> APP_SD_STATE_SUSPENDED). It stores MODE_NONE
         *     directly, with no claim, and calls UpdateSettings(). Only the
         *     SECOND publishes anything SD_SuspendReasonText() can see, which
         *     is exactly why the first was invisible to #953.
         *   sd_card_manager.c's OPEN_FILE bucket refusal (:2164-2170) -- sets
         *     startupDirFull AND clears `mode`, so on the #690 path this latch
         *     and that recorded verdict are BOTH true. Arm 1 of the cascade
         *     below is what keeps the verdict.
         *   sd_card_manager.c's two MOUNT_DISK failures (:1483 mount failed,
         *     :1510 unsupported filesystem) and the CHECK_DISK_FULL free-space
         *     floor (:1866) -- WRITE-mode paths that clear `mode` after logging
         *     their own precise cause.
         *   SCPI_StorageSDEnableSet (this file, :506) -- `SD:ENAble 1` from the
         *     other transport clears `mode` with no busy check, by design: it
         *     is the #589 manual escape hatch.
         *   The remaining ELEVEN of sd_card_manager.c's sixteen direct
         *     `gpSDCardSettings->mode = MODE_NONE` stores are terminal steps of
         *     a READ / LIST / DELETE / FORMAT / GET_SPACE / CRC operation and
         *     are reachable only when `mode` already IS that operation, i.e.
         *     only once this arm is already gone. (Sixteen re-counted against
         *     the current file rather than taken from that file's own #871
         *     comment.)
         *
         * The other SCPI transport cannot reach its own `mode` store while this
         * arm stands. Every other SD entry point here runs SD_ClaimOrRefuse ->
         * operands -> `mode` LAST (the claim protocol in sd_card_manager.h),
         * and sd_card_manager_TryClaim() fails while IsBusyLocked() is true,
         * which `mode != MODE_NONE` alone makes true. SD:ENAble is the
         * documented exception listed above.
         *
         * NO CRITICAL SECTION, deliberately. `mode` is a plain enum, and the
         * size and alignment were MEASURED rather than assumed: compiled by
         * xc32-gcc v4.60 for 32MZ2048EFM144 at -O3, sizeof is 4 and its offset
         * inside a `{bool enable; <the enum> mode; ...}` struct is 4 (this
         * project passes no -fshort-enums). An aligned 32-bit load is atomic on
         * PIC32MZ. The project's rule reserves a critical section for a
         * read-modify-write or a multi-word object; this is one aligned load
         * compared against one constant. There is nothing to make
         * CONSISTENT either: it is a single variable, and `armTornDown` is a
         * stack local of this task that no other context can see. Nor can the
         * load be hoisted out of the loop -- each iteration calls three
         * functions in other translation units and this project builds without
         * -flto, so the compiler must assume any of them may write through a
         * pointer that escaped via BoardRunTimeConfig_Get(). The
         * sd_card_manager_IsWriteReady() call in the loop condition already
         * reads this same field under exactly that assumption.
         *
         * IT LATCHES BUT DOES NOT `break`, unlike the #690 early-exit above it,
         * and the difference is load-bearing. Breaking would end the wait at
         * the instant the teardown becomes visible -- which is also the instant
         * at which whatever caused it is still visible -- so the cascade would
         * never reach the case #988 exists for: a suspension that starts AND
         * ENDS inside the wait, leaving a dead arm and no owner left to name.
         * Waiting out the rest of the poll costs this request nothing it could
         * have had (nothing restores MODE_WRITE for it) and is what the code
         * did before #988 anyway.
         *
         * THE LOOP IS NOT THE ONLY READ. Its sample point and its exit are
         * different instants -- the body samples `mode` and then yields 10 ms
         * before the condition is re-tested -- so a teardown in that last delay
         * would be latched by nobody. A reconciliation read at the head of the
         * `!IsWriteReady()` block below ORs one final sample in; its own comment
         * has the two exits that reach it. Read them together: this latch is
         * "torn down, observed during the wait", that one is "torn down, and the
         * wait ended before the loop could see it".
         *
         * RESIDUAL, pre-existing and unchanged -- stated so it is not mistaken
         * for something this latch introduced. The loop's exit condition is
         * still sd_card_manager_IsWriteReady(), which asks whether SOME write
         * is ready, not whether THIS one is. If the arm is torn down and a
         * different caller then arms a WRITE whose file opens inside the
         * remaining wait, the loop exits "ready" and the benchmark writes into
         * that session's file. That is the #728 hazard from the other
         * direction, it belongs to #739's family (closed won't-fix), and the
         * condition here is byte-identical before and after #988 -- the latch
         * neither opens nor widens it. */
        bool armTornDown = false;
        /* #1480 r1: the wait ended on a recorded refusal. The manager ended
         * the session itself, so the teardown below must not run: mode is no
         * longer ours, and a GET admitted on the other transport after the
         * refusal would be cancelled by it. */
        bool armRefused = false;
        while (!sd_card_manager_IsWriteReady() && readyWait < 500) {
            /* #690: early-exit. #1480: a recorded policy refusal is the same
             * kind of verdict; see the twin in SCPI_StartStreaming. */
            if (sd_card_manager_StartupDirFull() || sd_card_manager_WriteArmRefused()) {
                /* Not the #690 latch -> the recorded refusal (the latch
                 * clears only on a new arm, so this re-read agrees). */
                armRefused = !sd_card_manager_StartupDirFull();
                break;
            }
            if (pSDCardRuntimeConfig->mode != SD_CARD_MANAGER_MODE_WRITE) {
                armTornDown = true;                   /* #988: latch, keep waiting */
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            readyWait++;
        }
        if (!sd_card_manager_IsWriteReady()) {
            /* #988: RECONCILIATION READ -- one last sample of `mode`, because
             * the loop above cannot have taken it.
             *
             * The loop samples `mode` at the TOP of its body and then yields for
             * 10 ms before re-testing its condition, so its last observation and
             * its exit are not the same instant. Two exits land in that gap:
             *
             *   the bound. On the iteration where readyWait is 499 the body
             *     samples `mode`, delays 10 ms, increments to 500 -- and
             *     `readyWait < 500` is now false, so the body never runs again.
             *     A teardown inside that final delay is sampled by nobody.
             *   a readiness flip. The sd_card_manager_IsWriteReady() in the
             *     `while` condition and the one in this `if` are two separate
             *     calls, and this task can be preempted between them, so the
             *     loop can exit "ready" and this `if` still find it false --
             *     again with the teardown unobserved.
             *
             * Both leave a genuinely dead arm with armTornDown false, and the
             * cascade below then walks past arm 3 into the card advisory: the
             * exact mis-diagnosis #988 exists to stop, at the one timing
             * boundary the in-loop latch alone cannot see. A read here is as
             * late as the information can be taken: no vTaskDelay separates it
             * from the cascade, which is the next statement. (A preemption can
             * still land between the two -- nothing short of a critical section
             * over the whole cascade would change that, and the cascade calls
             * into two other modules. What is closed is the 10 ms hole, not
             * every instruction boundary.)
             *
             * THE `||` IS LOAD-BEARING; this must not become a plain assignment.
             * The loop's latch is a FACT already established ("mode left the
             * MODE_WRITE this callback published"), and nothing makes it untrue
             * later. `mode` can read WRITE again at this instant if a different
             * caller armed its own operation after the teardown -- an
             * assignment would erase the loop's finding on exactly the
             * interleaving that most needs it. Only ever OR.
             *
             * AFTER THE LOOP, NOT BEFORE IT. A read taken before the wait
             * describes the arm this callback just published and can say
             * nothing about a teardown that has not happened yet; the whole
             * defect is that the wait's last 10 ms are unobserved, and only a
             * read downstream of them observes anything.
             *
             * THE ARM ORDER IS UNTOUCHED. This changes only WHEN armTornDown
             * may become true, never which arm consumes it. Arm 1 still re-reads
             * sd_card_manager_StartupDirFull() itself, first, so the recorded
             * #690 verdict still outranks this; arm 2 still outranks it for the
             * reason set out below. And it cannot fire falsely: this callback
             * published MODE_WRITE and never touches `mode` again before here,
             * so any other value is proof that something outside the callback
             * destroyed the arm -- the same inference the in-loop latch makes,
             * one sample later.
             *
             * WHAT IT STILL DOES NOT CLOSE, so the next reader does not mistake
             * it for a general fix: a teardown whose ENTIRE mode-is-NONE window
             * falls between two samples -- another caller claiming and arming
             * its own WRITE in the gap -- is invisible to the loop AND to this
             * read, which would see the re-armed WRITE. That is the same
             * "IsWriteReady() asks whether SOME write is ready" interleaving the
             * RESIDUAL note above the loop already scopes out (#728, #739
             * closed won't-fix), seen from the diagnosis side; the outcome is an
             * execution error either way and only the message is imprecise.
             * Naming it properly needs a per-request arm generation owned by the
             * SD manager -- new shared state with its own writers and orderings
             * -- which is a design, not this reconciliation. */
            armTornDown = armTornDown ||
                          (pSDCardRuntimeConfig->mode != SD_CARD_MANAGER_MODE_WRITE);

            /* #953/#988: FOUR arms, and the ORDER is still the substance.
             *
             * Reaching here means the file never opened. Four different things
             * cause that and each wants a different next action from the
             * operator, so the cascade is ordered by what each arm can TELL
             * THEM: a named request-specific cause first, a named ambient
             * cause second, an unnamed request-specific fact third, an
             * inference last.
             *
             * 1. StartupDirFull is a RECORDED VERDICT, and it is necessarily
             *    THIS request's. sd_card_manager_ClearStartupDirFull() ran
             *    synchronously a few lines above the mode=WRITE write, and the
             *    only writer is the SD task's own OPEN_FILE refusal
             *    (sd_card_manager.c:2164 -- this citation read :2070 until
             *    #988 re-checked it against the current file) -- which cannot
             *    run while that task
             *    is suspended, and which no other SD command can reach in this
             *    window because `mode` is WRITE and keeps IsBusy() true. So a
             *    `true` here PROVES the SD task ran, attempted the open, and
             *    refused it for a named reason. It is also the condition the
             *    loop's #690 early-exit `break` above stops for. It stays
             *    first.
             *
             *    #953's ticket proposed putting the suspend test first. That
             *    would re-diagnose this arm whenever a suspend merely landed
             *    AFTER the refusal -- telling the operator to stop streaming
             *    for a card that will refuse the open identically once
             *    streaming stops. That is the same mis-diagnosis this issue is
             *    about, pointed the other way, and it would have silently
             *    narrowed #690. Ordered as below, each fix moves exactly one
             *    cell of its own input space and no more: #953 one quadrant of
             *    (suspended x dirFull), #988 one cell of (suspended x dirFull
             *    x tornDown) -- each the one it was filed for.
             *
             *    #988 MAKES THIS ARM'S PRIMACY LOAD-BEARING TWICE OVER. That
             *    same OPEN_FILE refusal clears `mode` as part of itself
             *    (sd_card_manager.c:2164-2170 raises startupDirFull and then
             *    stores MODE_NONE), so arm 3's latch is ALSO set on every #690
             *    path. Re-reading the flag HERE rather than inferring anything
             *    from the loop's exit is what keeps the refusal reported as
             *    the cause and the teardown as merely how the SD task carried
             *    it out -- whichever of the two the poll happened to see
             *    first.
             *
             * 2. Otherwise, a live suspend reason -- THIS is #953. The
             *    `!benchArmed` branch above already reports a suspend that was
             *    present at the arm (#936/#955); a suspend that lands DURING
             *    this wait was covered by nothing. Once app_SDCardTask parks
             *    in APP_SD_STATE_SUSPENDED it pumps neither DRV_SDSPI_Tasks()
             *    nor sd_card_manager_ProcessState() (app_freertos.c), so
             *    IsWriteReady() can never become true and the wait can only
             *    end at its full 5 s -- blaming the card for a task that
             *    stopped running.
             *
             *    #988 DELIBERATELY LEFT THIS ABOVE ARM 3, even though arm 3
             *    knows the stronger FACT. Arm 3 proves the arm is dead; this
             *    one only observes who owns SPI4 now. But the arms are ranked
             *    by what the operator can DO with the message, and this is the
             *    only arm that can name an owner AND the command that clears
             *    it ("SYST:STR:STOP first", "reseat the card, then
             *    SYST:STOR:SD:ENAble 1"). Where both fire they almost always
             *    describe one event: the WiFi / FW-update / quarantine
             *    teardown kills the arm and publishes the suspension through
             *    the SAME app_SDCard_GracefulShutdown() call. So putting arm 3
             *    first would silence this one in precisely the case #953
             *    shipped for -- that path stores MODE_NONE on its way into
             *    APP_SD_STATE_SUSPENDED, so the latch is ALWAYS set there --
             *    and would have reverted #953 while claiming to extend it.
             *    The residual this arm carries (naming an owner that did not
             *    cause the teardown) is the shipped #953 behaviour, unchanged
             *    by #988, and its recommended action stays correct either way.
             *
             * 3. Otherwise, THIS request's arm was torn down and nothing names
             *    a cause -- #988. Its input has TWO writers, the poll loop's
             *    latch and the reconciliation read immediately above this
             *    cascade, and both set it on the same evidence: a transition
             *    away from the MODE_WRITE this callback itself published. So
             *    unlike arm 2 it cannot be someone else's weather; what it
             *    cannot do is say who. Its domain is what is left after arm 2:
             *    the power-state teardown, which publishes no suspension at
             *    all (app_SDCardTask goes to APP_SD_STATE_WAIT_POWER_UP, and
             *    the flag it publishes is `state == SUSPENDED ||
             *    app_SDCard_SpiOwnedByWifi()`, false in both terms) -- that is
             *    the gap #988 was filed for; a teardown by SD:ENAble from the
             *    other transport; a mount or filesystem failure; and the
             *    transient case where the owner has already gone again.
             *
             *    The message claims only the fact, and prints the manager's
             *    state/mode as breadcrumbs -- the #782 pattern, and what
             *    separates "torn down to NONE" from "another command has it
             *    now". Those two are a third, later sample, descriptive only:
             *    they do not steer the branch, and `mode` can even read WRITE
             *    again if a different caller re-armed meanwhile, which is why
             *    the wording says SD is NOW in that state rather than that it
             *    was.
             *
             * 4. Only with none of the above is the card diagnosis honest: the
             *    SD task was running, recorded no refusal, nothing owned the
             *    bus, and this request's arm was still standing -- and the
             *    open still never completed. A genuinely SPI-incompatible card
             *    lands here and nowhere else: its WRITE open failure goes to
             *    PROCESS_STATE_ERROR WITHOUT clearing `mode`
             *    (sd_card_manager.c:2358-2365), so arm 3 cannot swallow it.
             *
             * Sampled ONCE, before the cascade, rather than called again
             * inside the arm that logs it: a second call could observe a
             * different owner (or none) and print a reason other than the one
             * that steered the branch. */
            const char *why = SD_SuspendReasonText();
            if (sd_card_manager_StartupDirFull()) {
                /* #690: name the real cause instead of the card advisory.
                 * #689: the flag covers every "no writable location" cause, not
                 * just fullness — an FS fault reaching here would otherwise be
                 * reported as a full directory and send the operator to clear a
                 * card that is not the problem. */
                LOG_E("SD:BENCH refused (#689): %s\r\n",
                      sd_card_manager_WriteRefuseText());
            } else if (sd_card_manager_WriteRefuseReason() != SD_REFUSE_NONE) {
                /* #1480: a recorded refusal of THIS request's open, ranked with
                 * the #689 verdict above it and above the live suspend reason;
                 * see the twin in SCPI_StartStreaming. */
                sd_card_manager_LogWriteRefusal("SD:BENCH");
            } else if (why != NULL) {
                LOG_E("SD:BENCH - could not complete the arm: %s\r\n", why);
            } else if (armTornDown) {
                /* #988/#986: 109 bytes at worst against Logger's usable 125
                 * (LOG_MESSAGE_SIZE 128, clamped at LOG_MESSAGE_SIZE - 3 in
                 * Logger.c) -- 93 of literal, plus the longest state name
                 * ("CURDRIVE", 8) and the longest mode name ("GETSPACE", 8).
                 * Measured over every string those two switches can return,
                 * not eyeballed; 16 bytes of margin. */
                /* log_budget: max=8,8 */
                LOG_E("SD:BENCH - the write arm was torn down before the file "
                      "opened (SD now state=%s mode=%s) - retry\r\n",
                      sd_card_manager_GetStateName(),
                      sd_card_manager_GetModeName());
            } else {
                LOG_E("SD:BENCH - File not ready after timeout\r\n");
                LOG_E("SD:BENCH - if reads/LIST work but writes hang, the card is "
                      "likely SPI-mode incompatible (wiki: SD-Card-Compatibility)\r\n");
            }
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            /* #953: this teardown is NOT a no-op under a suspend -- which is
             * the natural worry, since sd_card_manager_UpdateSettings() DOES
             * refuse while the SD task is suspended and
             * SD_ArmOrRefuseWithCleanup above depends on exactly that. The
             * gate is `mode != MODE_NONE && suspended` (sd_UpdateSettingsImpl,
             * sd_card_manager.c), and mode NONE is DELIBERATELY exempt -- its
             * own comment says NONE is how the timeout and shutdown paths TEAR
             * DOWN an operation, and refusing it would strand the machine. The
             * store below runs first, so this call passes the gate, raises
             * gSdTeardownRequested and parks the machine at DEINIT exactly as
             * it does un-suspended. Unchanged by #953; written down so the
             * next reader need not re-derive it.
             * #1480 r1: skipped after a recorded refusal (armRefused). */
            if (!armRefused) {
                pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_NONE;
                sd_card_manager_UpdateSettings(pSDCardRuntimeConfig);
            }
            result = SCPI_RES_ERR;
            goto __exit_point;
        }
    }

    /* #1336: the run's first file is open now, and nothing has been written
     * to it, so it cannot have rotated yet: record its path, the part counter
     * and the session-end generation as one observation. The path is kept
     * only if its name is this run's own scratch name -- the readiness wait
     * above can be satisfied by ANOTHER session's write (the #728/#739
     * residual described at that loop), and reporting that session's file
     * would invite a client to delete it. */
    uint32_t benchFirstCounter = 0U;
    uint32_t benchEndGen0 = 0U;
    const bool benchFileOwn =
            sd_card_manager_GetWriteFile(gSDBenchmarkPath, sizeof(gSDBenchmarkPath),
                                         &benchFirstCounter, &benchEndGen0)
            && SdBenchReport_LeafIsOwn(gSDBenchmarkPath, benchLogFile);

    // Start benchmark timing
    uint32_t startTime = xTaskGetTickCount();

    // #347 / #350: take and release the shared SCPI response buffer PER
    // CHUNK. A large benchmark can run for many seconds; holding the shared
    // mutex across the whole loop would make every other SCPI command
    // (on either transport) wait for the benchmark to finish. Per-chunk
    // take/give lets other SCPI callbacks interleave between 512-byte
    // SD writes without losing the stack-safety properties of the shared
    // buffer pattern.
    const uint32_t kTestBufferChunk = 512;  // benchmark writes in 512 B blocks
    uint32_t bytesToWrite = testSizeKB * 1024;
    uint32_t bytesWritten = 0;
    
    while (bytesWritten < bytesToWrite) {
        uint32_t chunkSize = (bytesToWrite - bytesWritten > kTestBufferChunk) ?
                            kTestBufferChunk : (bytesToWrite - bytesWritten);

        /* #943: ONE deadline for the whole iteration. lastProgressTick is
         * sampled HERE, before the take, so SCPI_SD_BENCH_STALL_TIMEOUT_MS
         * bounds "this chunk made no progress" across both stages the
         * iteration can wait in. Acquiring the buffer is not progress, so it
         * spends the same budget; a late take leaves the write loop little or
         * none of it, and that is intended -- at that point the iteration HAS
         * made no progress for the full timeout, which is the condition the
         * bound exists to catch.
         *
         * What this bound is NOT: it is not sized to exceed every legitimate
         * hold of gScpiRespMutex by a peer SCPI callback. It cannot be. The
         * shape of the problem is one callback holding the buffer across N
         * transport writes, each of which SCPI_WriteWithRetry bounds at ~1 s
         * (SCPI_WRITE_MAX_RETRIES 200 x SCPI_WRITE_RETRY_DELAY_MS 5) against a
         * host that stopped reading -- so such a caller's hold is ~N seconds.
         * The full caller enumeration is in the #946 PR body; the ranking below
         * is current as of #947 and each entry states the N it comes from.
         *
         *   SCPI_GetCommandHistory (SYSTem:LOG:CMDHistory?) -- 1 header + up to
         *     SCPI_CMD_HISTORY_SIZE(10) entries = up to 11 writes, ~11 s. This
         *     is the long tail now, and it is the one entry here that still
         *     exceeds SCPI_SD_BENCH_STALL_TIMEOUT_MS.
         *   SCPI_Help (HELP) -- one write per 2048 B flush of the ~8 KB command
         *     list plus a trailing write per section, ~5-7 writes, ~7 s.
         *   SCPI_SysInfoTextGet (SYSTem:INFo?) -- ~3 s, and it USED to head
         *     this list at ~90 s. It holds the buffer across ~90 writes and
         *     discarded every return value, so a stalled host bought ~90
         *     consecutive 1 s waits. #947 made each write checked (a short
         *     return means its whole retry budget was already spent, so the
         *     next section would only spend another) and put a
         *     SCPI_SYSINFO_WRITE_BUDGET_MS(2000) deadline across the held
         *     region; worst case is now that budget plus one in-flight retry
         *     budget. Do not re-derive ~90 s from the write count -- the count
         *     is unchanged, the accounting is not.
         *   (The UART getters -- SCPI_UartRead / SCPI_UartCount -- used to
         *     belong on this list too, transitively blocked behind
         *     UserUart_Write's own 15 s hold of the UART mutex; #948 reordered
         *     them to sample the UART state before taking the shared buffer, so
         *     their hold is now the same short formatting-only duration as
         *     every other short caller.)
         *
         * A concurrent SCPI command on the OTHER transport can
         * therefore abort a benchmark. That trade is deliberate: a budget big
         * enough to dominate that tail would be ~2 minutes of hang on a
         * genuine deadlock, which is barely distinguishable from the
         * portMAX_DELAY this replaces, and the quiescence rule already says
         * not to issue SCPI during a benchmarked run. (#947 shrank the tail
         * from ~90 s to ~11 s, which narrows that gap but does not close it,
         * and is not on its own a reason to retune this constant -- SD:BENCH
         * would still abort against a SYSTem:LOG:CMDHistory? issued on a
         * stalled transport.) The abort is a clean, logged SCPI error; the old
         * behaviour was an unbounded hang.
         *
         * Single call, not a re-take loop: xSemaphoreTake blocks the task
         * rather than spinning, and zero time has elapsed since
         * lastProgressTick, so this IS the full budget -- a poll-and-retry
         * loop against the same deadline has the identical worst case with
         * more code. NULL means either "mutex missing" or "the wait expired";
         * SCPI_ResponseBuf_TakeTimeout deliberately merges those and the
         * benchmark can act on neither, so both abort here. */
        TickType_t lastProgressTick = xTaskGetTickCount();
        uint8_t* testBuffer = (uint8_t*)SCPI_ResponseBuf_TakeTimeout(
            SCPI_SD_BENCH_STALL_TIMEOUT_MS);
        if (testBuffer == NULL) {
            /* Deliberately distinct from the drain message below: the remedies
             * differ. This one means a peer SCPI callback held the shared
             * response buffer, NOT that the card is slow -- so it must not
             * point at the SD-card-compatibility page. */
            /* #1039: was 137 bytes against the 125-byte ceiling. The CAUSE --
             * that another SCPI command held the buffer, which is what stops
             * this being read as a slow card -- sat in the truncated tail, so
             * it leads now. 120 bytes.
             */
            LOG_E("SD:BENCH - a concurrent SCPI command held the response "
                  "buffer; not free in %u ms at %u/%u bytes\r\n",
                  (unsigned int)SCPI_SD_BENCH_STALL_TIMEOUT_MS,
                  bytesWritten, bytesToWrite);
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_NONE;
            sd_card_manager_UpdateSettings(pSDCardRuntimeConfig);
            result = SCPI_RES_ERR;
            goto __exit_point;  // Take failed — nothing to Give
        }

        // Fill buffer based on pattern
        switch (pattern) {
            case 0: // All zeros
                memset(testBuffer, 0x00, chunkSize);
                break;
            case 1: // Sequential
                for (uint32_t i = 0; i < chunkSize; i++) {
                    testBuffer[i] = (uint8_t)((bytesWritten + i) & 0xFF);
                }
                break;
            case 2: // Pseudo-random
                for (uint32_t i = 0; i < chunkSize; i++) {
                    testBuffer[i] = (uint8_t)(((bytesWritten + i) * 1103515245 + 12345) & 0xFF);
                }
                break;
        }

        // Write to SD card, pacing the producer to the drain rate: this
        // task (USB SCPI, pri 7) fills the SD circular buffer far faster
        // than the SD task (pri 5) drains it, so "buffer momentarily full"
        // is the NORMAL steady state of a throughput benchmark - not a
        // failure. The pre-2026-07-04 code aborted on the first short
        // write, which killed every benchmark at exactly the circular
        // buffer size (32768) and was misdiagnosed as a card problem.
        // Only a sustained stall (no drain progress for
        // SCPI_SD_BENCH_STALL_TIMEOUT_MS) is an error.
        /* #943: what this iteration does and does not bound.
         *
         * BOUNDED, and this is new: both waits the iteration performs, under
         * ONE deadline. lastProgressTick is sampled before the take, so the
         * take and this loop share a single SCPI_SD_BENCH_STALL_TIMEOUT_MS
         * budget measured since the last accepted byte -- elapsed being read
         * from the tick counter, not counted in iterations. This loop exits at
         * its first iteration at or after that deadline. (At or after, not
         * exactly: the deadline is tested once per poll, and the poll is what
         * preemption can stretch. What it can no longer do is stretch the
         * DEADLINE, which is the #943 defect.)
         *
         * That makes SCPI_SD_BENCH_STALL_TIMEOUT_MS the whole per-chunk bound
         * rather than the per-no-progress-run bound, because
         * sd_card_manager_WriteToBuffer is all-or-nothing: it returns 0 or the
         * full length it was offered (sd_card_manager.c, "All-or-nothing,
         * NON-BLOCKING"), so at most ONE iteration can make progress and that
         * iteration ends the loop. The reset on progress below is kept anyway
         * -- it is what the comment above claims the rule is, and it keeps the
         * loop correct if that callee ever starts accepting partial writes.
         *
         * NOT bounded, and deliberately not claimed to be: the callback as a
         * whole. A card that keeps accepting bytes keeps the benchmark
         * running, which is the thing being measured. Nor does this cover
         * waits inside callees -- WriteToBuffer takes the SD write mutex via
         * SD_TakeMutexDebug, which logs at 30 s and then waits portMAX_DELAY
         * (sd_card_manager.c). That hold is microseconds by design (the slow
         * f_write runs outside it), but it is that module's property to state,
         * not this loop's.
         *
         * The stall this bound exists for is an OPEN_FILE refusal: "no
         * writable bucket" sets mode = NONE and parks the manager in IDLE,
         * with no automatic transition back into work, and WriteToBuffer
         * returns 0 for every later call because mode is no longer WRITE. The
         * reachable shape is a ROTATION open failing mid-benchmark; a refusal
         * on the FIRST open is caught by the IsWriteReady / StartupDirFull
         * gate above, before this loop is entered. */
        size_t written = 0;
        while (written < chunkSize) {
            size_t w = sd_card_manager_WriteToBuffer(
                (const char*)testBuffer + written, chunkSize - written);
            if (w == 0U) {
                /* Unsigned difference, deliberately. TickType_t is uint32_t
                 * here (configTICK_TYPE_WIDTH_IN_BITS = TICK_TYPE_WIDTH_32_BITS)
                 * and neither operand promotes to a signed type, so the
                 * subtraction is modulo 2^32 and yields the true elapsed count
                 * even when the tick counter wrapped between the two samples
                 * (~49 days at configTICK_RATE_HZ 1000) -- provided the true
                 * elapsed is itself under 2^32 ticks, which it is, because
                 * this loop exits at 10,000. Compare only the DIFFERENCE:
                 * comparing the two tick values against each other is what
                 * breaks across the wrap. */
                if ((TickType_t)(xTaskGetTickCount() - lastProgressTick) >=
                        pdMS_TO_TICKS(SCPI_SD_BENCH_STALL_TIMEOUT_MS)) {
                    break;  /* leaves written < chunkSize -> stall error below */
                }
                vTaskDelay(pdMS_TO_TICKS(SCPI_SD_BENCH_STALL_POLL_MS));
            } else {
                written += w;
                lastProgressTick = xTaskGetTickCount();
            }
        }
        SCPI_ResponseBuf_Give();

        if (written != chunkSize) {
            LOG_E("SD:BENCH - drain stalled >%u ms at %u/%u bytes\r\n",
                  (unsigned int)SCPI_SD_BENCH_STALL_TIMEOUT_MS,
                  bytesWritten, bytesToWrite);
            LOG_E("SD:BENCH - if reads/LIST work but writes stall, the card is "
                  "likely SPI-mode incompatible (wiki: SD-Card-Compatibility)\r\n");
            SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
            pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_NONE;
            sd_card_manager_UpdateSettings(pSDCardRuntimeConfig);
            result = SCPI_RES_ERR;
            goto __exit_point;
        }

        bytesWritten += written;
    }

    // Trigger flush: set mode to NONE so SD task drains buffer and closes file
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_NONE;
    sd_card_manager_UpdateSettings(pSDCardRuntimeConfig);

    // Wait for SD card manager to fully drain, close file, and go idle
    {
        int idleWait = 0;
        while (!sd_card_manager_IsIdle() && idleWait < 500) {
            vTaskDelay(pdMS_TO_TICKS(10));
            idleWait++;
        }
        if (idleWait >= 500) {
            LOG_E("SD:BENCH - SD idle timeout after 5s\r\n");
            LOG_E("SD:BENCH - if reads/LIST work but writes hang, the card is "
                  "likely SPI-mode incompatible (wiki: SD-Card-Compatibility)\r\n");
        }
    }

    // Capture end time after full pipeline completion
    uint32_t endTime = xTaskGetTickCount();
    gSDBenchmarkResults.totalTimeMs = (endTime - startTime) * portTICK_PERIOD_MS;
    gSDBenchmarkResults.totalBytesWritten = bytesWritten;
    
    if (gSDBenchmarkResults.totalTimeMs > 0) {
        gSDBenchmarkResults.writeSpeedBps = (bytesWritten * 1000) / gSDBenchmarkResults.totalTimeMs;
    }
    
    /* #1336: the file is vouched for only if exactly one session ended since
     * the snapshot above, no other write was armed between this run's arm and
     * that end (so the session is this run's), no byte but this run's was
     * accepted since the arm (#1451 r4: a START armed EARLIER can adopt the
     * file without arming again), and the part counter never moved, so
     * the run wrote that one file and no other (SdBenchReport_Parts). If the
     * idle wait timed out the session may not have ended, and the count is 0.
     * A 0 withdraws the path:
     * the report is both or neither. Published with resultAvailable in one
     * critical section, so a query never pairs this run's numbers with
     * another run's file. */
    {
        uint32_t endCounter = 0U;
        uint32_t endGen = 0U;
        uint32_t endArmSeq = 0U;
        sd_card_manager_GetSessionEnd(&endCounter, &endGen, &endArmSeq);
        /* After the idle wait: the session is closed, so nothing more can
         * reach its file. Unsigned difference: the counter wraps. */
        const uint32_t benchAccepted =
                (uint32_t)(sd_card_manager_GetAcceptedBytes() - benchAccepted0);
        const uint32_t parts = benchFileOwn
                ? SdBenchReport_Parts(benchFirstCounter, endCounter, benchEndGen0, endGen,
                                      benchArmSeq, endArmSeq,
                                      benchAccepted, bytesWritten)
                : 0U;
        taskENTER_CRITICAL();
        gSDBenchmarkParts = parts;
        if (parts == 0U) {
            gSDBenchmarkPath[0] = '\0';
        }
        gSDBenchmarkResults.resultAvailable = true;
        taskEXIT_CRITICAL();
    }
    
    // Send immediate results
    char resultStr[128];
    snprintf(resultStr, sizeof(resultStr), 
             "\r\nBenchmark complete: %u bytes in %u ms = %u bytes/sec\r\n",
             (unsigned int)gSDBenchmarkResults.totalBytesWritten,
             (unsigned int)gSDBenchmarkResults.totalTimeMs,
             (unsigned int)gSDBenchmarkResults.writeSpeedBps);
    context->interface->write(context, resultStr, strlen(resultStr));
    
    result = SCPI_RES_OK;
    
__exit_point:
    /* #736 audit r4: clear the re-entrancy guard only AFTER the target is
     * restored, and clear it on every path from one place.
     *
     * It used to be cleared before this block — with a full
     * context->interface->write() of the result string in between — so the
     * `if (testInProgress)` guard at the top of this function was open for
     * milliseconds while `file` still held benchmark_XXXX.dat. A second
     * SYST:STOR:SD:BENCH from the other transport could enter there, capture
     * the UNRESTORED benchmark name as "the user's target", and overwrite
     * `file` with its own; this callback would then find the name no longer
     * its own, skip the restore by the deliberate "theirs wins" rule, and the
     * real target would be gone for good. Keeping the flag set until the
     * restore completes closes that window.
     *
     * #728: put the user's logging target back before returning, on EVERY
     * path — normal completion, the not-ready timeout, the buffer-take
     * failure, the write failure and the #854 arm-time streaming refusal all
     * land here.
     *
     * Restoring the FIELD is sufficient, and an earlier revision of this
     * comment said the opposite -- that "the manager keeps its own memcpy'd
     * copy, so restoring only the runtime config would leave the benchmark
     * name live inside sd_card_manager". There is no such copy.
     * sd_card_manager_Init stores the caller's POINTER (`gpSDCardSettings =
     * pSettings`, sd_card_manager.c:1012) and app_freertos.c:447 hands it
     * `&gpBoardRuntimeConfig->sdCardConfig` -- the same object
     * BoardRunTimeConfig_Get returns here (BoardRuntimeConfig.c:59). The two
     * ALIAS, which is why UpdateSettings' memcpy is a self-copy for every SCPI
     * caller, and why the block below can deliberately skip UpdateSettings
     * without stranding the name. That contradiction -- a paragraph arguing
     * re-publication is essential, sitting above a block explaining why it is
     * deliberately omitted -- is how the wrong belief was visible.
     *
     * What restoring the name CANNOT undo is a file already OPEN under it: the
     * handle outlives the field. That is the real reason this runs only after
     * the idle poll above, not the phantom second copy.
     *
     * The early parameter / enable / present / streaming errors return before
     * the name is overwritten, so the flag keeps this a no-op for them. The
     * #854 arm-time refusal is the one path that lands here having clobbered
     * `file` while never arming a WRITE against it -- inert, because the SD
     * task needs `mode != MODE_NONE` to act at all (sd_card_manager.c:1397). */
    /* #736 audit: restore ONLY if the field still holds the name we wrote.
     * Once the manager reaches IDLE (polled just above), SD:FILE from the
     * OTHER transport is accepted — USB and WiFi run separate SCPI contexts
     * with no shared dispatch mutex, and this callback yields in vTaskDelay.
     * An unconditional restore would silently revert a target the user just
     * set successfully. If someone changed it, theirs wins and we leave it. */
    if (logFileClobbered) {
        /* Compare AND restore inside one critical section. Split, this is a
         * check-then-act on a field another SCPI context can rewrite: the
         * compare could read a half-written name, or a new target could land
         * between the compare and the memcpy and be silently clobbered
         * (#736 audit r2 + Qodo TOCTOU). Both transports' SCPI tasks are
         * below the syscall-priority ceiling, so a critical section excludes
         * them; the region is two fixed-size buffer ops on a 41-byte field.
         *
         * Terminator goes at [LEN_MAX], the field's LAST byte, not
         * [LEN_MAX - 1]: LEN_MAX (40) is the longest name the setter ACCEPTS
         * and the field is [LEN_MAX + 1] to hold its NUL. */
        taskENTER_CRITICAL();
        if (strncmp(pSDCardRuntimeConfig->file, benchLogFile,
                    SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX + 1) == 0) {
            memcpy(pSDCardRuntimeConfig->file, savedLogFile, sizeof(savedLogFile));
            pSDCardRuntimeConfig->file[SD_CARD_MANAGER_CONF_FILE_NAME_LEN_MAX] = '\0';
            /* #1124 r41: the restored name carries no grant (see the swap). */
            pSDCardRuntimeConfig->overwriteExisting = false;
        }
        /* #958: cleared unconditionally -- the rule belongs to the scratch
         * name, not to whatever replaced it, so a target someone else set on
         * the other transport must not inherit it. */
        pSDCardRuntimeConfig->uniqueTarget = false;
        taskEXIT_CRITICAL();
        /* Deliberately NOT sd_card_manager_UpdateSettings(): it unconditionally
         * forces currentProcessState = DEINIT, so publishing here would kick the
         * manager out of the IDLE state this callback just waited for, and
         * follow-on SD commands that gate on IsBusy() could be refused
         * (Qodo #736). Not publishing is also what SD:FILE itself does — the
         * setter only writes the runtime field and lets whoever arms SD
         * publish it (SCPI_StartStreaming and friends all call UpdateSettings).
         * So the restored name reaches the manager the same way any other
         * SD:FILE would. */
    }
    /* Only the invocation that CLAIMED the flag may clear it. The
     * "benchmark already in progress" early-reject also lands here, and an
     * unconditional clear would wipe the OTHER benchmark's in-progress flag —
     * turning the re-entrancy guard into a way to defeat itself. */
    if (ownsBenchFlag) {
        gSDBenchmarkResults.testInProgress = false;
    }
    return result;
}

/**
 * @brief Query SD card benchmark results
 *
 * Returns the results of the last benchmark test in CSV format:
 *   STOR:SD:BENCH?    <bytes_written>,<time_ms>,<speed_bps>
 *   STOR:SD:BENCH? 1  <bytes_written>,<time_ms>,<speed_bps>,"<path>",<parts>
 *
 * The no-argument reply is byte-identical to the reply before #1336: released
 * clients parse it as exactly three fields. <path> is the file the run wrote,
 * as SD:LISt? spells it, and <parts> how many files the reply vouches for
 * (today always 1); "" and 0 when the firmware cannot vouch for them -- which
 * includes any run that produced more than one file (Util/SdBenchReport.h).
 * Any argument
 * other than 1 is -224.
 */
scpi_result_t SCPI_StorageSDBenchmarkQuery(scpi_t * context) {
    char resultStr[SD_BENCH_REPLY_MAX];
    char path[SD_BENCH_PATH_MAX + 1U];
    int32_t detailArg = 0;
    bool detail = false;

    switch (SCPI_OptionalParamInt32(context, &detailArg)) {
        case SCPI_OPT_BAD:
            return SCPI_RES_ERR;          /* libscpi queued the parse error */
        case SCPI_OPT_ABSENT:
            break;
        default:
            if (detailArg != 1) {
                SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
                return SCPI_RES_ERR;
            }
            detail = true;
            break;
    }

    /* One observation of the result and its file (see gSDBenchmarkPath). */
    uint32_t bytes = 0U;
    uint32_t ms = 0U;
    uint32_t bps = 0U;
    uint32_t parts = 0U;
    taskENTER_CRITICAL();
    const bool available = gSDBenchmarkResults.resultAvailable;
    if (available) {
        bytes = gSDBenchmarkResults.totalBytesWritten;
        ms = gSDBenchmarkResults.totalTimeMs;
        bps = gSDBenchmarkResults.writeSpeedBps;
        parts = gSDBenchmarkParts;
        memcpy(path, gSDBenchmarkPath, sizeof(path));
    }
    taskEXIT_CRITICAL();
    if (!available) {
        path[0] = '\0';
    }
    path[SD_BENCH_PATH_MAX] = '\0';

    if (!available) {
        SCPI_ExecutionError(context, "SYST:STOR:SD:BENCH?: no benchmark result available");
    }
    size_t len = SdBenchReport_Format(resultStr, sizeof(resultStr), bytes, ms, bps,
                                      detail, path, parts);
    context->interface->write(context, resultStr, len);

    return available ? SCPI_RES_OK : SCPI_RES_ERR;
}

/**
 * @brief Delete a file from the SD card
 *
 * Usage: SYST:STOR:SD:DELete "filename"
 *
 * Example: SYST:STOR:SD:DEL "test.csv"
 */
scpi_result_t SCPI_StorageSDDelete(scpi_t * context) {
    /* #747: NULL, not indeterminate. SCPI_ParamCharacters(..., mandatory=false)
     * leaves pBuff untouched when the argument is omitted, and the operand
     * normalizer is called unconditionally. fileLen is 0 in that case so the
     * normalizer returns before dereferencing anything, but merely READING an
     * indeterminate pointer is undefined — and this file is built at -O3.
     * Initializing costs nothing and makes the NULL guard meaningful. */
    const char* pBuff = NULL;
    size_t fileLen = 0;
    scpi_result_t result = SCPI_RES_ERR;
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    if (!pSDCardRuntimeConfig->enable) {
        LOG_E("SD:DELete - SD card not enabled\r\n");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Check if SD card is busy with another operation
    if (SD_RefuseIfSuspended(context, "DELete")) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    if (sd_card_manager_IsBusy()) {
        LOG_SD_BUSY("DELete");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Check if SD card is present
    if (!SCPI_CheckSDCardPresent(context)) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Get filename parameter (required)
    SCPI_ParamCharacters(context, &pBuff, &fileLen, false);
    /* #747: accept the "<directory>/<name>" form SD:LISt? prints. BEFORE the
     * length check, like the other three operand sites: the prefix costs 7
     * bytes against a 40-byte limit, so checking first rejects listed paths
     * whose filename is 34-40 characters — a length SD:FILE accepts and which
     * GET/CRC round-trip, leaving DELETE the odd one out (audit #749).
     * #1387: or a "/<path>" from the card root, which names the directory the
     * client LISTED instead of whichever one is configured now. */
    bool rooted;
    const uint32_t dirGen = gSdDirGeneration;   /* #1777: re-checked under the claim */
    pBuff = SD_ResolveOperand(pBuff, &fileLen, pSDCardRuntimeConfig->directory, &rooted);

    /* #1386: up to the longest path the device writes (SD_OPERAND_MAX). The
     * path rules below, not the length, keep DELete inside the tree. */
    if (fileLen == 0 || fileLen > SdOperand_Limit(rooted)) {
        LOG_E("SD:DELete - file operand length %u, must be 1..%u",
              (unsigned)fileLen, (unsigned)SdOperand_Limit(rooted));
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Set the filename
    if (!SD_ValidatePathParam(pBuff, fileLen, true)) {   /* #612 */
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        goto __exit_point;
    }
    /* #829: claim before writing the shared operand -- otherwise a second
     * caller could overwrite opFile between this write and the mode
     * assignment, and the winner would delete the LOSER's filename. */
    if (!SD_ClaimOrRefuse(context, "DELete")) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    if (SD_RefuseIfDirMoved(context, "DELete", dirGen, rooted, false)) {   /* #1777 */
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    /* #724: delete the transient operand, not the logging target `file`. */
    memcpy(pSDCardRuntimeConfig->opFile, pBuff, fileLen);
    pSDCardRuntimeConfig->opFile[fileLen] = '\0';
    pSDCardRuntimeConfig->opRooted = rooted;   /* #1387 */
    LOG_D("SD:DELete - Deleting file '%s'\r\n", pSDCardRuntimeConfig->opFile);

    /* #1479: bind this delete's completion and result to this wait. */
    const sd_card_manager_op_ticket_t ticket = sd_card_manager_OpTicketOpen(
            SD_WaiterOf(context), SD_CARD_MANAGER_MODE_DELETE_FILE);
    // Set mode to DELETE and trigger the operation
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_DELETE_FILE;  /* #829: LAST write */
    if (!SD_ArmOrRefuse(context, "DELete", pSDCardRuntimeConfig)) {
        /* #955: `mode` is cleared inside SD_ArmOrRefuse, under the claim. */
        sd_card_manager_OpTicketAbandon(ticket);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Wait for sd_card_manager to complete deletion (up to 5 seconds)
    bool deleted = false;
    if (!sd_card_manager_WaitForCompletion(ticket, SCPI_SD_DELETE_TIMEOUT_MS,
                                           &deleted)) {
        LOG_E("SD:DELete - Operation timeout\r\n");
        sd_card_manager_OpTicketCancel(ticket, pSDCardRuntimeConfig);  /* fw#1501 r2 */
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Check if THIS delete succeeded (#1479: its own result, not the last one)
    if (!deleted) {
        SCPI_ExecutionError(context, "SYST:STOR:SD:DELete: delete operation failed");
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    result = SCPI_RES_OK;
__exit_point:
    return result;
}

/**
 * @brief Format the SD card (erase all files)
 *
 * Usage: SYST:STOR:SD:FORmat
 *
 * WARNING: This will erase ALL files on the SD card!
 */
scpi_result_t SCPI_StorageSDFormat(scpi_t * context) {
    scpi_result_t result = SCPI_RES_ERR;
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    if (!pSDCardRuntimeConfig->enable) {
        LOG_E("SD:FORmat - SD card not enabled\r\n");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Check if SD card is busy with another operation
    if (SD_RefuseIfSuspended(context, "FORmat")) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    if (sd_card_manager_IsBusy()) {
        LOG_SD_BUSY("FORmat");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Check if SD card is present
    if (!SCPI_CheckSDCardPresent(context)) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    LOG_D("SD:FORmat - Formatting SD card (erasing all files)\r\n");

    // Set mode to FORMAT and trigger the operation (non-blocking)
    // Poll SYST:STOR:SD:FORmat? for status and progress percentage
    /* #829: claim BEFORE SetFormatPending(). That call publishes "format in
     * progress" to FORmat? queries, so a caller that then loses the claim
     * would have advertised a format nobody is going to run. Claiming first
     * means only the owner ever publishes. */
    if (!SD_ClaimOrRefuse(context, "FORmat")) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    sd_card_manager_SetFormatPending();  // Immediately visible to FORmat? queries
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_FORMAT;  /* #829: LAST write */
    /* This one reported SUCCESS on a refused arm -- it returns OK without
     * waiting, so the client believed a format had started when nothing had
     * been queued at all. That is the worst of the three shapes. */
    /* #964: the retraction of SetFormatPending() now runs INSIDE the helper,
     * under the claim, beside the `mode` clear. It used to run here, after
     * SD_ArmOrRefuse had already released -- an unowned write. In that gap
     * the other SCPI transport (USB pri 7 preempts WiFi pri 2, no shared
     * dispatch mutex) could claim, publish and successfully arm ITS format,
     * and this late store would then report "no format in progress" over a
     * format that was really running, or erase its terminal result before any
     * client read it. Passing the setter itself keeps publish-before-arm
     * ordering intact -- see the #829 note above, which the #964 analysis
     * confirms rather than reverses. */
    if (!SD_ArmOrRefuseWithCleanup(context, "FORmat", pSDCardRuntimeConfig,
                                   sd_card_manager_ClearFormatStatus)) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    result = SCPI_RES_OK;
__exit_point:
    return result;
}

/**
 * @brief Set maximum file size for automatic file splitting
 *
 * Command: SYST:STOR:SD:MAXSize <bytes>
 * Example: SYST:STOR:SD:MAXSize 4185448858  (3.9GB)
 *          SYST:STOR:SD:MAXSize 0           (unlimited)
 */
scpi_result_t SCPI_StorageSDMaxSizeSet(scpi_t * context) {
    scpi_result_t result = SCPI_RES_ERR;
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    int64_t maxSizeBytes;
    // #888: no second SCPI_ErrorPush here -- `SD:MAXSize BANANA` reported -104
    // (libscpi's, correct) followed by a spurious -224, and the bare command
    // reported -109 then that same -224 (bench A/B 2026-09-18). Safe because
    // SCPI_ParamInt64 -> ParamSignUInt64 -> ParamSignToUInt64 is structurally
    // identical to the 32-bit pair whose exits ADCChanRangeSetClaimed
    // (SCPIADC.c) walks in full -- same arms, same codes, and the #880
    // whole-token patch is applied to both decimal arms there too
    // (parser.c:869-878) -- so that proof carries over unchanged.
    if (!SCPI_ParamInt64(context, &maxSizeBytes, TRUE)) {
        goto __exit_point;
    }

    // Validate range (0 = unlimited, or >= minimum size)
    if (maxSizeBytes < 0) {
        LOG_E("SD:MAXSize - Invalid size: %lld (must be >= 0)\r\n", maxSizeBytes);
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        goto __exit_point;
    }

    // Minimum file size protection: Prevent rapid rotation and filesystem stress
    const uint64_t MIN_FILE_SIZE = 1000;  // 1000 bytes minimum
    if (maxSizeBytes > 0 && (uint64_t)maxSizeBytes < MIN_FILE_SIZE) {
        LOG_E("[%s:%d]SD:MAXSize - Size %llu too small (minimum %llu bytes)",
              __FILE__, __LINE__, (uint64_t)maxSizeBytes, MIN_FILE_SIZE);
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        goto __exit_point;
    }

    // FAT32 filesystem limit protection: 4GB hard limit
    const uint64_t FAT32_MAX_FILE_SIZE = 4294967295ULL;  // 4GB - 1 byte
    if (maxSizeBytes > 0 && (uint64_t)maxSizeBytes > FAT32_MAX_FILE_SIZE) {
        LOG_E("SD:MAXSize - Requested size %lld exceeds FAT32 limit (%llu bytes).\r\n",
              (long long)maxSizeBytes, (unsigned long long)FAT32_MAX_FILE_SIZE);
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        goto __exit_point;
    }

    // If user sets 0, use safe filesystem maximum (3.9GB for FAT32)
    uint64_t storedMaxSizeBytes = (maxSizeBytes == 0)
            ? SD_CARD_MANAGER_FAT32_SAFE_MAX_FILE_SIZE  // 3.9GB safe default
            : (uint64_t)maxSizeBytes;

    // 64-bit shared write needs a critical section per docs/MCU_REFERENCE.md atomicity
    // rules — PIC32MZ's 32-bit data bus tears 64-bit stores under task
    // preemption. maxFileSizeBytes is read live by WRITE_TO_FILE from
    // app_SDCardTask on every pass; without this, that reader could see a
    // torn intermediate value.
    taskENTER_CRITICAL();
    pSDCardRuntimeConfig->maxFileSizeBytes = storedMaxSizeBytes;
    taskEXIT_CRITICAL();

    if (maxSizeBytes == 0) {
        LOG_D("SD:MAXSize - Using filesystem maximum: %llu bytes (3.9GB)\r\n",
              storedMaxSizeBytes);
    } else {
        LOG_D("SD:MAXSize - Set max file size to %llu bytes\r\n",
              storedMaxSizeBytes);
    }

    /* #915: Config-only write — do NOT call sd_card_manager_UpdateSettings()
     * here. UpdateSettings() unconditionally forces SD state to
     * DEINIT -> UNMOUNT_DISK -> INIT -> OPEN_FILE, which closes any active
     * WRITE file, resets fileCounter to 0, and on the next open truncates it
     * with SYS_FS_FILE_OPEN_WRITE_PLUS -- destroying an in-progress log
     * while this command still returns SCPI_RES_OK. Inside an open rotation
     * window it is worse: OPEN_FILE additionally resets the circular buffer,
     * discarding up to 32 KB uncounted.
     *
     * maxFileSizeBytes is consulted LIVE off this same aliased struct by
     * WRITE_TO_FILE on every pass (gpSDCardSettings points at the identical
     * object this function just wrote), so a config-only write already
     * takes effect for the next size check -- bouncing the state machine
     * buys nothing but data loss. Same reasoning SCPI_StorageSDMinFreeSet
     * documents for the same struct. */
    result = SCPI_RES_OK;

__exit_point:
    return result;
}

/**
 * @brief Read the SD working directory (#799)
 *
 * Command: SYST:STOR:SD:DIRectory?
 *
 * This field is the device's SD working directory: logging writes into it,
 * and SD:GET, SD:DELete and SD:CRC interpret their operands relative to it.
 * Until now there was no way to READ it -- so a host was subject to a value
 * it could neither observe before an operation nor restore afterwards, and
 * the only way to change it was the side effect of a SD:LISt? query.
 *
 * This getter is deliberately the first of the three pieces in #799: it is
 * purely additive, it breaks nothing, and it is what makes the other two
 * testable at all. Stopping SD:LISt? from writing the field (#799 part 3) is
 * a behaviour change that needs a client survey first and is NOT done here.
 */
scpi_result_t SCPI_StorageSDDirectoryGet(scpi_t * context) {
    sd_card_manager_settings_t* pSDCardRuntimeConfig =
            BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    char snapshot[sizeof(pSDCardRuntimeConfig->directory)];

    /* Copy under a critical section, then emit. SCPI runs on two transports
     * (USB pri 7, WiFi TCP pri 2), so the setter below can be writing this
     * buffer while this reads it. See the setter for what a reader would
     * otherwise observe. */
    taskENTER_CRITICAL();
    memcpy(snapshot, pSDCardRuntimeConfig->directory, sizeof(snapshot));
    taskEXIT_CRITICAL();
    snapshot[sizeof(snapshot) - 1u] = '\0';

    SCPI_ResultText(context, snapshot);
    return SCPI_RES_OK;
}

/**
 * @brief Set the SD working directory explicitly (#799)
 *
 * Command: SYST:STOR:SD:DIRectory "<path>"
 *
 * Before this, the ONLY way to change the working directory was to issue a
 * SD:LISt? for its side effect -- a query changing device state, which also
 * made an ordinary browse silently retarget the next SD:GET, SD:DELete,
 * SD:CRC and capture. Having a real setter means changing it is something a
 * caller ASKS for.
 *
 * Validation is deliberately the same pair SD:LISt? already applies to the
 * same field -- the length bound and SD_ValidatePathParam (#612) -- rather
 * than a second, subtly different rule for the same value.
 */
scpi_result_t SCPI_StorageSDDirectorySet(scpi_t * context) {
    sd_card_manager_settings_t* pSDCardRuntimeConfig =
            BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    const char *pBuff = NULL;
    size_t pathLen = 0;

    if (!SCPI_ParamCharacters(context, &pBuff, &pathLen, TRUE)) {
        return SCPI_RES_ERR;   /* libscpi has already pushed the parse error */
    }

    if (pathLen >= sizeof(pSDCardRuntimeConfig->directory)) {
        LOG_E("SD:DIRectory - path too long: %lu bytes, max %lu",
              (unsigned long)pathLen,
              (unsigned long)(sizeof(pSDCardRuntimeConfig->directory) - 1));
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    if (!SD_ValidatePathParam(pBuff, pathLen, false)) {   /* #612 */
        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }

    /* ⛔⛔⛔ #1124 r28 AUDIT HIGH, BOTH LEGS (:1119 / SdManifest.h:501): '~' IN
     * THE DIRECTORY IS REFUSED HERE, UNCONDITIONALLY.
     *
     * It was refused only as part of the overwrite opt-in's whitelist, via
     * SD_DirHasNonCanonicalForm, and that scope was the defect. This setter is
     * where a session's directory is NAMED, and the hazard needs no grant:
     *
     *   - naming the ALIAS ("LONGDI~1") makes every record comparison compare
     *     it against a long-named record and return "not ours", so rotation
     *     recreates a recorded part with no exact check -- main :1119;
     *   - naming the alias also makes this session WRITE records spelled by
     *     alias, which a later session naming the long directory cannot match
     *     -- blind :501, and the reason the PR's residual claim that
     *     "a device-written manifest cannot contain the form" was FALSE.
     *
     * Refusing at the setter makes that claim true by construction. The same
     * refusal runs AT USE in sd_card_manager.c, because an NVM restore
     * populates this struct without passing through here -- the route-around
     * SD_ValidatePathParam's own header documents.
     *
     * Length-taking form: pBuff is the raw SCPI operand with no terminator. */
    if (SdManifest_PathHasNonAsciiLen(pBuff, pathLen)) {
        /* log_budget: max=40 */
        LOG_E("[SD1124] nonascii in the directory");
        SCPI_ExecutionError(context,
                            "SYST:STOR:SD:DIRectory: a path containing "
                            "non-ASCII bytes is refused - FatFs folds case by "
                            "code page and can store a pure-ASCII 8.3 alias "
                            "for it");
        return SCPI_RES_ERR;
    }
    if (SdManifest_PathHasAliasRiskLen(pBuff, pathLen)) {
        /* log_budget: max=40 */
        LOG_E("[SD1124] alias risk: the directory has a tilde");
        SCPI_ExecutionError(context,
                            "SYST:STOR:SD:DIRectory: a path containing '~' is "
                            "refused - it may be an 8.3 alias of a different "
                            "directory; use the long name");
        return SCPI_RES_ERR;
    }

    /* ⛔ #1124 r13 / OPERATOR ITEM 8 = B: THE BUCKET-NAME REFUSAL IS GONE.
     *
     * r11 finding 4 refused an SD:DIR carrying a rotation bucket's own name,
     * because the manifest recorded names RELATIVE to SD:DIR: with SD:DIR
     * "P001" a rotated file at "P001/P001/<name>" was recorded as
     * "P001/<name>", and handing that back to SD:GET made
     * SD_StripConfiguredDir remove the leading "P001/" as though it were the
     * configured-directory prefix, retrieving a different file or none.
     *
     * Ruled B on 2026-10-27 (issuecomment-6450419546): record every file by
     * its FULL path instead, and drop this refusal. That removes the ambiguity
     * at its source rather than forbidding a directory name over it -- a full
     * path is stripped exactly once, so the round trip is the identity. The
     * two halves are ONE ruling: dropping this is safe only because
     * sd_AppendManifestLine now records gSDCardData.filePath verbatim, and a
     * pin in tests/host/Makefile holds both so neither reverts alone.
     */

    /* Refuse while an SD operation owns the card -- which includes an active
     * logging session, since NameStageBusy() is true for any mode != NONE.
     *
     * #1629 review: the SAME test as SD:FILE, not IsBusy(). SD:FILE accepts
     * the DEINIT/UNMOUNT_DISK settle after SD:ENAble; with SD:DIR still on
     * IsBusy() a batched `SD:ENAble 1`, `SD:DIR "b"`, `SD:FILE "x",1` refused
     * the directory and accepted the name, so the overwrite grant landed on
     * the OLD directory's file. The SD task reads `directory` only in
     * CREATE_DIRECTORY, OPEN_FILE and LIST_DIR, and in INIT only with a mode
     * set. NameStageBusy refuses all of them by the state word, but a
     * teardown from the other transport rewrites that word while such a pass
     * may still be running: OPEN_FILE is covered by gSdOpenFilePass, and
     * CREATE_DIRECTORY and LIST_DIR copy the directory under a critical
     * section before their first filesystem call.
     *
     * The directory is re-read at every file OPEN, not just the first, so
     * retargeting it mid-session would land the next rotated part
     * ("<name>-1.csv", generateFilename) in a different folder from the part
     * before it. That splits one logical capture across two directories,
     * where the tooling that reassembles a split set groups by name WITHIN a
     * directory. Rejecting costs the caller nothing -- set the directory
     * before starting -- and is the same guard SD:FILE applies. */


    /* Config-only write, deliberately NOT followed by
     * sd_card_manager_UpdateSettings(): that call forces the SD state machine
     * to DEINIT -> UNMOUNT_DISK, closing any open file and truncating it on
     * the next open. SCPI_StorageSDMinFreeSet documents the same reasoning for
     * the same struct. The manager holds a POINTER to this very object
     * (gpSDCardSettings = pSettings, sd_card_manager.c), so the write is
     * visible to it without any notification. */
    /* Publish as ONE indivisible update. The copy and the terminator are two
     * steps over a buffer another task reads (the getter above, the SD
     * manager's dirValid check, SD_StripConfiguredDir), and SCPI runs on two
     * transports at different priorities.
     *
     * To be precise about the hazard, because it is NOT an overrun: every
     * writer stores at most 40 characters plus a terminator into a 41-byte
     * array, so a NUL always exists at index <= 40 and strlen cannot run off
     * the end. What a reader CAN see is a SPLICED path -- when the previous
     * name was longer than the new one, the old tail survives past the bytes
     * just copied and the old terminator ends it, so a reader between the two
     * steps observes new-prefix + old-suffix. That is a well-formed string
     * naming the wrong directory, which for SD:DELete is the worse outcome of
     * the two. The copy is <= 41 bytes, so the section is short. */
    /* The busy test and the write share ONE critical section. Checked
     * separately, an SD operation could arm in between and the write would
     * land in a session that had just started -- the exact case the check
     * exists to prevent. NameStageBusy() only reads flags, handles and
     * currentProcessState under its own (nested) critical section, so it is
     * safe here; the log stays outside. */
    bool busy;
    taskENTER_CRITICAL();
    busy = sd_card_manager_NameStageBusy();
    if (!busy) {
        memcpy(pSDCardRuntimeConfig->directory, pBuff, pathLen);
        pSDCardRuntimeConfig->directory[pathLen] = '\0';
        /* #1124 r21 (:972): inside the SAME critical section as the write, so
         * no reader can observe the new directory carrying the old
         * generation. See gSdDirGeneration. */
        gSdDirGeneration++;
        /* ⛔ #1124 r19 finding 4 / RULING V=A: A DIRECTORY CHANGE WITHDRAWS THE
         * OVERWRITE AUTHORISATION.
         *
         * The authorisation is bound to the RESOLVED target, dir + file, not to
         * the filename alone. Without this, `SD:FILE "log.csv",1` granted under
         * one directory silently made `<newdir>/log.csv` overwritable after an
         * `SD:DIR` -- a file the client never named and may not know exists.
         * The r19 audit found exactly that transfer.
         *
         * Withdrawing rather than re-resolving is deliberate: it needs no
         * stored path to compare against, it cannot be defeated by changing
         * the directory and changing it back, and the recovery is one explicit
         * command (re-issue SD:FILE with ",1"), which is the same cost as the
         * per-session consume already imposes. Cleared in the SAME critical
         * section as the directory write, so no reader can observe the new
         * directory still carrying the old authorisation. */
        pSDCardRuntimeConfig->overwriteExisting = false;
    }
    taskEXIT_CRITICAL();

    if (busy) {
        LOG_SD_BUSY("DIRectory");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

/**
 * @brief Query maximum file size setting
 *
 * Command: SYST:STOR:SD:MAXSize?
 * Returns: <bytes> (0 = unlimited)
 */
scpi_result_t SCPI_StorageSDMaxSizeGet(scpi_t * context) {
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    /* #915: 64-bit READ needs the same critical section as the write in
     * SCPI_StorageSDMaxSizeSet -- two 32-bit loads on PIC32MZ. The two SCPI
     * interfaces are separate tasks at different priorities (USB pri 7,
     * WiFi pri 2), so a USB setter preempts a WiFi getter mid-read and this
     * query can otherwise return a half-old/half-new value that was never
     * stored. Snapshot, then format outside the section. */
    uint64_t maxSizeSnapshot;
    taskENTER_CRITICAL();
    maxSizeSnapshot = pSDCardRuntimeConfig->maxFileSizeBytes;
    taskEXIT_CRITICAL();

    SCPI_ResultUInt64(context, maxSizeSnapshot);
    return SCPI_RES_OK;
}

/**
 * @brief Set minimum free space floor for SYST:STR:START (#498)
 *
 * Command: SYST:STOR:SD:MINFree <bytes>
 *   Default: 0 (no pre-start check; legacy behavior)
 *   Typical: 52428800 (50 MB) — refuses to start a long log run on a
 *            card with less than 50 MB headroom.
 *
 * When > 0, SYST:STR:START for SD-output sessions runs
 * SYS_FS_DriveSectorGet() before arming the streaming timer and
 * returns SCPI -200 if the free space is below this floor.  Catches
 * the "started a 4-hour log on a near-full card" failure mode that
 * otherwise drops samples silently after disk-full mid-run.
 */
scpi_result_t SCPI_StorageSDMinFreeSet(scpi_t * context) {
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    // Parse as uint64 directly — storage is uint64; SCPI_ParamInt64
    // would reject values above INT64_MAX.
    uint64_t minFreeBytes;
    // #888: no second SCPI_ErrorPush here -- same defect and same argument as
    // the SD:MAXSize setter above; SCPI_ParamUInt64 reaches the same
    // ParamSignUInt64 / ParamSignToUInt64 pair, differing only in `sign`.
    if (!SCPI_ParamUInt64(context, &minFreeBytes, TRUE)) {
        return SCPI_RES_ERR;
    }
    // 64-bit shared write needs critical section per docs/MCU_REFERENCE.md
    // atomicity rules — PIC32MZ's 32-bit data bus tears 64-bit
    // stores under task preemption.  The runtime config is read
    // by SCPI_StartStreaming from a different task and by the
    // SCPI getter from this task; without the critical section,
    // a concurrent reader could see a torn intermediate value.
    taskENTER_CRITICAL();
    pSDCardRuntimeConfig->minFreeBytes = minFreeBytes;
    taskEXIT_CRITICAL();
    // Config-only write — do NOT call sd_card_manager_UpdateSettings()
    // here.  UpdateSettings() unconditionally forces SD state to
    // DEINIT → UNMOUNT_DISK, which closes any active WRITE file and
    // on next open truncates with WRITE_PLUS.  MINFree is consulted
    // only at SYST:STR:START, so a config-only write is correct;
    // bouncing the SD state machine during an active logging session
    // would cause silent data loss.
    return SCPI_RES_OK;
}

/**
 * @brief Query minimum free space floor
 *
 * Command: SYST:STOR:SD:MINFree?
 * Returns: <bytes> (0 = no pre-start check)
 */
scpi_result_t SCPI_StorageSDMinFreeGet(scpi_t * context) {
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    // 64-bit shared read also under critical section — pairs with the
    // setter (same field, same PIC32MZ tearing risk under preemption).
    uint64_t minFreeBytes;
    taskENTER_CRITICAL();
    minFreeBytes = pSDCardRuntimeConfig->minFreeBytes;
    taskEXIT_CRITICAL();
    SCPI_ResultUInt64(context, minFreeBytes);
    return SCPI_RES_OK;
}

/**
 * @brief Query SD card free and total space
 *
 * Command: SYST:STOR:SD:SPACe?
 * Returns: <free_bytes>,<total_bytes>
 *
 * Routes through SD card manager state machine for fresh values.
 * Rejected when SD manager is busy (e.g., active streaming session).
 */
scpi_result_t SCPI_StorageSDSpaceGet(scpi_t * context) {
    scpi_result_t result = SCPI_RES_ERR;
    sd_card_manager_settings_t* pSDCardRuntimeConfig = BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);

    // Refuse before probing the card -- see SCPI_StorageSDListDir.
    if (SD_RefuseIfSuspended(context, "SPACe")) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    if (!SCPI_CheckSDCardPresent(context)) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    if (sd_card_manager_IsBusy()) {
        LOG_SD_BUSY("SPACe");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    // Set mode to GET_SPACE and let sd_card_manager handle mount/query/unmount
    /* #829: atomic claim -- the plain assignment could race a second caller
     * that had already passed the IsBusy() fast path above. */
    if (!SD_ClaimOrRefuse(context, "SPACe")) {
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    /* #1217: this mounts even with SD disabled, so it must not run while an
     * SD:PROTect change is pending: the re-init would land under the mount.
     * Checked under the claim, which SD:PROTect also takes to make a request. */
    if (DRV_SDSPI_CrcModePending(0)) {
        sd_card_manager_ReleaseClaim();
        LOG_E("SD:SPACe - SD:PROTect change not yet applied; retry");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }
    /* #1479: bind this query's completion and result to this wait. */
    const sd_card_manager_op_ticket_t ticket = sd_card_manager_OpTicketOpen(
            SD_WaiterOf(context), SD_CARD_MANAGER_MODE_GET_SPACE);
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_GET_SPACE;  /* #829: LAST write */
    if (!SD_ArmOrRefuse(context, "SPACe", pSDCardRuntimeConfig)) {
        /* #955: `mode` is cleared inside SD_ArmOrRefuse, under the claim. */
        sd_card_manager_OpTicketAbandon(ticket);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    bool queried = false;
    if (!sd_card_manager_WaitForCompletion(ticket, SCPI_SD_SPACE_TIMEOUT_MS,
                                           &queried)) {
        LOG_E("[SD] SPACe? - Operation timeout");
        sd_card_manager_OpTicketCancel(ticket, pSDCardRuntimeConfig);  /* fw#1501 r2 */
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    if (!queried) {                 /* #1479: this query's own result */
        LOG_E("[SD] SPACe? - Query failed");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    uint64_t freeBytes = 0;
    uint64_t totalBytes = 0;
    /* #1479: this query's own reading, published with its result. */
    if (!sd_card_manager_OpTicketSpace(ticket, &freeBytes, &totalBytes)) {
        LOG_E("[SD] SPACe? - No valid result");
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    SCPI_ResultUInt64(context, freeBytes);
    SCPI_ResultUInt64(context, totalBytes);
    result = SCPI_RES_OK;

__exit_point:
    return result;
}

scpi_result_t SCPI_StorageSDAbort(scpi_t * context) {
    sd_card_manager_AbortTransfer();
    return SCPI_RES_OK;
}

scpi_result_t SCPI_StorageSDFormatQuery(scpi_t * context) {
    int status = sd_card_manager_GetFormatStatus();
    SCPI_ResultInt32(context, status);
    SCPI_ResultInt32(context, sd_card_manager_GetFormatProgress());
    // Clear terminal states after reading to avoid stale results
    if (status == 2 || status == -1) {
        sd_card_manager_ClearFormatStatus();
    }
    return SCPI_RES_OK;
}

/**
 * @brief SCPI handler for SYST:STOR:SD:INFO?
 *
 * Returns SD card identification from the CID register, then the #1359 CSD
 * capacity, then the two #1217 driver fields LAST:
 *   MID,OEM,ProductName,Revision,SerialNumber,MfgDate,CapacityBytes,CrcOn,Resyncs
 *
 * Example response: 27,"SM","EC2QT",8.0,1234567890,2023-07,31914983424,0,0
 *
 * #1419: CrcOn,Resyncs MUST stay the last two fields. Released clients
 * (daqifi-core's SdCardOperations.TryReadCardCrcMode) read this reply from the
 * END -- the quoted OEM/ProductName fields are the card's own text and may hold
 * a comma -- taking the last field as the resync count and the one before it
 * as the CRC flag, which is how they confirm SD:PROTect. A new field goes
 * before CrcOn,Resyncs, never after them.
 */
scpi_result_t SCPI_StorageSDInfo(scpi_t * context) {
    uint8_t cid[16];

    /* #1271: DRV_SDSPI_GetCID() below only copies the driver's static CID
     * buffer (zeros before any card was read, otherwise the LAST card read,
     * which may since have been removed), so its false return can never mean
     * "no card". Ask the media layer first, exactly as SD:SPACe? / SD:LISt?
     * do, so an absent card is an error and not a plausible-looking reply.
     *
     * While SPI4 belongs to WiFi (SD task suspended) nothing refreshes the
     * attach cache, so that presence check is skipped: a negative there could
     * be stale. What the bypass guarantees is narrower than "a card is
     * present": the reply is built only from a buffer that holds a genuine CID
     * read, never from the never-populated all-zero buffer. During the bypass
     * it may still describe the last card read, which can have been removed
     * since. Both early returns come before the response-buffer take below, so
     * no Give is owed on those paths. */
    if (!app_SDCard_SpiOwnedByWifi() && !SpiBusHealth_IsSdSuspended()
            && !SCPI_CheckSDCardPresent(context)) {
        return SCPI_RES_ERR;
    }

    /* A CID that was ever read has bit 0 of its last byte set: the CID
     * register ends CRC7[7:1] then "not used, always 1" [0:0] (SD Physical
     * Layer Simplified Spec v9.10, section 5.2, Table 5-2). The driver stores
     * the data-block token at gDrvSDSPICidData[0] and the 16 CID bytes, MSB
     * first, from [1], so cid[15] is that CRC7|1 byte (the driver does not
     * strip it). An all-zero buffer, i.e. no CID ever read since boot, has
     * bit 0 clear and so cannot be a real CID. */
    if (!DRV_SDSPI_GetCID(cid, sizeof(cid)) || (cid[15] & 0x01U) == 0U) {
        LOG_E("[SD] Card info not available (no CID read or driver support missing)");
        SCPI_ErrorPush(context, SCPI_ERROR_HARDWARE_MISSING);
        return SCPI_RES_ERR;
    }

    /* CID register layout (MSB first as read from card, bytes already in
     * big-endian order from the driver):
     *   [0]      Manufacturer ID (MID)
     *   [1..2]   OEM/Application ID (OID) - 2 ASCII chars
     *   [3..7]   Product Name (PNM) - 5 ASCII chars
     *   [8]      Product Revision (PRV) - BCD: high=major, low=minor
     *   [9..12]  Product Serial Number (PSN) - 32-bit big-endian
     *   [13..14] Manufacturing Date (MDT) - bits [11:4]=year+2000, [3:0]=month
     *   [15]     CRC7 + stop bit
     */
    uint8_t mid = cid[0];

    char oid[3];
    oid[0] = (char)cid[1];
    oid[1] = (char)cid[2];
    oid[2] = '\0';

    char pnm[6];
    memcpy(pnm, &cid[3], 5);
    pnm[5] = '\0';

    uint8_t prv_major = (cid[8] >> 4) & 0x0F;
    uint8_t prv_minor = cid[8] & 0x0F;

    uint32_t psn = ((uint32_t)cid[9] << 24) | ((uint32_t)cid[10] << 16) |
                   ((uint32_t)cid[11] << 8) | (uint32_t)cid[12];

    /* MDT: [13] bits 7..4 are reserved, bits 3..0 are year[11:8]
     *      [14] bits 7..4 are year[7:4], bits 3..0 are month[3:0] */
    uint16_t mdt_raw = ((uint16_t)(cid[13] & 0x0F) << 8) | (uint16_t)cid[14];
    uint16_t mdt_year = 2000 + ((mdt_raw >> 4) & 0xFF);
    uint8_t mdt_month = mdt_raw & 0x0F;

    /* #1098: format the reply into the shared SCPI response scratch buffer
     * (#347) instead of a stack-local char[80]. The CID line is ~40 B, so the
     * same bytes go out either way -- this changes only where they are built.
     *
     * Take/Give contract (SCPIInterface.h): a non-NULL Take MUST be matched by
     * exactly one Give on every exit path; a NULL Take by none. Note that the
     * format-error branch below is now one of those paths -- before this change
     * it returned with no buffer held and so had nothing to release. The
     * DRV_SDSPI_GetCID failure above still returns before any take, and
     * correctly does NOT give.
     *
     * oid[], pnm[] and cid[] stay on the stack deliberately: they are a driver
     * output buffer and two short field fragments consumed as %s arguments
     * below, not response-sized reply buffers, which is what #347's shared
     * buffer exists to displace. */
    char* result = (char*)SCPI_ResponseBuf_Take();
    if (result == NULL) {
        /* #1098: report it, matching the format-error branch below and the
         * project rule that every error reaches the log and the SCPI error
         * queue (CLAUDE.md). Nothing is held on this path -- the take failed --
         * so the push costs no held-mutex time. */
        LOG_E("[SD] Card info: response buffer unavailable");
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    /* #1217: the two LAST fields -- whether the card is running with CRC
     * checking on (1/0), and how many abandoned writes the driver has
     * resynced since boot. Last because released clients read them from the
     * end of the reply (#1419, see the function comment). */
    bool crcOn = false;
    uint32_t resyncs = 0U;
    DRV_SDSPI_GetCrcStats(0, &crcOn, &resyncs);
    /* #1359: the card's physical capacity in bytes, from its CSD (0 if
     * unavailable). SD:SPACe? reports the mounted VOLUME, which is only as
     * large as its partition; this is the whole card, the size SD:FORmat now
     * partitions to. It sits BEFORE CrcOn,Resyncs (#1419): appending it after
     * them moved the CRC flag out of the position released clients read. */
    uint64_t capBytes = 0;
    (void)sd_card_manager_GetCardCapacityBytes(&capBytes);
    int len = snprintf(result, SCPI_RESPONSE_BUF_SIZE,
                       "%u,\"%s\",\"%s\",%u.%u,%lu,%u-%02u,%llu,%u,%lu",
                       mid, oid, pnm,
                       prv_major, prv_minor,
                       (unsigned long)psn,
                       mdt_year, mdt_month,
                       (unsigned long long)capBytes,
                       crcOn ? 1u : 0u, (unsigned long)resyncs);

    if (len < 0 || (size_t)len >= SCPI_RESPONSE_BUF_SIZE) {
        /* Released before the log/push: nothing below reads `result`, and
         * holding the shared buffer across LOG_E buys other callbacks' latency
         * for no benefit (#947). */
        SCPI_ResponseBuf_Give();
        LOG_E("[SD] CID format error (len=%d)", len);
        SCPI_ErrorPush(context, SCPI_ERROR_SYSTEM_ERROR);
        return SCPI_RES_ERR;
    }

    context->interface->write(context, result, (size_t)len);
    context->interface->write(context, "\r\n", 2);

    SCPI_ResponseBuf_Give();
    return SCPI_RES_OK;
}

/* *****************************************************************************
 End of File
 */
