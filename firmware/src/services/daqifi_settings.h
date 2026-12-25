/* 
 * File:   DaqifiSettings.h
 * Author: Daniel
 *
 * Created on May 13, 2016, 12:09 PM
 */

#ifndef _DAQIFI_NVM_SETTINGS_H
#define	_DAQIFI_NVM_SETTINGS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include "configuration.h"
#include "definitions.h"
#include "wdrv_winc_common.h"
#include "wdrv_winc_authctx.h"
#include "../../state/runtime/AInRuntimeConfig.h"
#include "socket.h"
#include "wifi_services/wifi_manager.h"
#include "Util/MD5.h"   /* #1672: legacy MD5 checksum size + fallback */



//TODO(Daqifi): Add this back
//#include "../../state/runtime/AInRuntimeConfig.h"
#define DEFAULT_WIFI_NETWORK_MODE WIFI_MANAGER_NETWORK_MODE_AP
#define DEFAULT_WIFI_AP_SSID "DAQiFi" //TODO(Daqifi): Relocate in proper place
#define DEFAULT_WIFI_AP_SECURITY_MODE WIFI_MANAGER_SECURITY_MODE_OPEN //TODO(Daqifi): Relocate in proper place
#define DEFAULT_WIFI_WPA_PSK_PASSKEY "12345678" //TODO(Daqifi): Relocate in proper place
#define DEFAULT_NETWORK_IP_ADDRESS		"192.168.1.1" //TODO(Daqifi): Relocate in proper place
#define DEFAULT_NETWORK_IP_MASK	"255.255.255.0" //TODO(Daqifi): Relocate in proper place
#define DEFAULT_NETWORK_GATEWAY_IP_ADDRESS	"192.168.1.1" //TODO(Daqifi): Relocate in proper place
#define DEFAULT_TCP_PORT 9760 //TODO(Daqifi): Relocate in proper place
#define DEFAULT_NETWORK_HOST_NAME   "DAQiFi"  //TODO(Daqifi): Relocate in proper place

// Version strings moved to version.h (single source of truth)
#define BOARD_VARIANT       1       //TODO(Daqifi) : Relocate to proper location
#define MAX_AV_NETWORK_SSID 8

// User-definable device friendly name (#14). Buffer size MUST match the
// protobuf field DaqifiOutMessage.friendly_device_name (char[32]); the
// stored string is always NUL-terminated, so the usable length is 31.
#define FRIENDLY_DEVICE_NAME_SIZE 32


#define NVM_PROGRAM_UNLOCK_KEY1 0xAA996655
#define NVM_PROGRAM_UNLOCK_KEY2 0x556699AA

// We store settings at the end of program flash
/* Row size for MZ device is 2Kbytes */
/* Page size for MZ device is 16Kbytes */

#define KSEG0_PROGRAM_MEM_BASE_END __KSEG0_PROGRAM_MEM_BASE + __KSEG0_PROGRAM_MEM_LENGTH
#define RESERVED_SETTINGS_SPACE (128*1024)  // 128kB
#define RESERVED_SETTINGS_ADDR KSEG0_PROGRAM_MEM_BASE_END - RESERVED_SETTINGS_SPACE // RESERVED_SETTINGS_SPACE from end of prog memory (0x9D1E0000))

#define TOP_LEVEL_SETTINGS_ADDR RESERVED_SETTINGS_ADDR
#define TOP_LEVEL_SETTINGS_SIZE NVM_FLASH_PAGESIZE  // 16KB allotment - uses ~512 bytes

#define WIFI_SETTINGS_ADDR TOP_LEVEL_SETTINGS_ADDR + TOP_LEVEL_SETTINGS_SIZE
#define WIFI_SETTINGS_SIZE NVM_FLASH_PAGESIZE  // 16KB allotment - uses ~512 bytes

#define FAINCAL_SETTINGS_ADDR WIFI_SETTINGS_ADDR + WIFI_SETTINGS_SIZE    
#define FAINCAL_SETTINGS_SIZE NVM_FLASH_PAGESIZE // 16KB allotment - uses ~512 bytes

#define UAINCAL_SETTINGS_ADDR FAINCAL_SETTINGS_ADDR + FAINCAL_SETTINGS_SIZE
#define UAINCAL_SETTINGS_SIZE NVM_FLASH_PAGESIZE // 16KB allotment - uses ~512 bytes
#ifdef	__cplusplus
extern "C" {
#endif

    /**
     * Stores the master board settings
     */
    typedef struct sTopLevelSettings {
        /**
         * The type of board: 1=Nq1, 2=Nq2, 3=Nq3
         */
        uint8_t boardVariant;

        /**
         * The board hardware revision
         */
        char boardHardwareRev[16];

        /**
         * The board firmware revision
         */
        char boardFirmwareRev[16];

        /**
         * Selected calibration values: 0=factory, 1=user
         */
        bool calVals;

        /**
         * Voltage output precision for CSV/JSON/SCPI encoders.
         * 0 = integer millivolts, 1-10 = volts with N decimal places.
         * Default: the board's DefaultVoltagePrecision (NQ1 4, NQ2 7, NQ3 6)
         */
        uint8_t voltagePrecision;

        /**
         * #454: when true, auto-transition STANDBY → POWERED_UP whenever
         * VBUS (USB) is present.  Fires at boot (if USB is plugged in
         * at power-on) and on VBUS-rising edge mid-session.  Default
         * false for back-compat.
         */
        bool autoPowerOnUsb;

        /**
         * #14: user-definable device friendly name, emitted in the
         * protobuf/JSON info message when set (empty string = unset).
         * NUL-terminated; sized to match the proto field (char[32]).
         */
        char friendlyDeviceName[FRIENDLY_DEVICE_NAME_SIZE];

    } TopLevelSettings;

    

    /**
     * A polymorphic wrapper for daqifi settings
     */
    typedef union uDaqifiSettingsImpl {
        TopLevelSettings topLevelSettings;
        wifi_manager_settings_t wifi;
        AInCalArray factAInCalParams;
        AInCalArray userAInCalParams;

        // TODO: Other settings here
    } DaqifiSettingsImpl;

    /**
     * Defines the wifi settings
     */
    typedef enum eDaqifiSettingsType {
        DaqifiSettings_TopLevelSettings,
        DaqifiSettings_Wifi,
        DaqifiSettings_FactAInCalParams,
        DaqifiSettings_UserAInCalParams,
    } DaqifiSettingsType;

    /**
     * Size of the NVM integrity checksum field. #306: this used to hold a
     * 16-byte MD5; it now holds a 4-byte CRC32 (Util/CRC32) in the first 4
     * bytes, with the remaining bytes zero. The field is kept at the MD5
     * digest size so the on-NVM struct layout is byte-identical to pre-#306
     * releases — a device upgrading from MD5 firmware still reads its stored
     * settings via the CRC32-fails -> MD5-fallback path in daqifi_settings.c
     * (see daqifi_settings_LoadFromNvm). #1672: that fallback now uses
     * Util/MD5 instead of wolfSSL, which is no longer built. Dropping the
     * fallback is #306 phase 2, once all fielded devices have re-saved with
     * CRC32.
     */
#define DAQIFI_SETTINGS_CHECKSUM_SIZE MD5_DIGEST_SIZE
    _Static_assert(DAQIFI_SETTINGS_CHECKSUM_SIZE == 16u,
                   "the stored settings layout depends on a 16-byte checksum field");

    /**
     * The wrapper for all Daqifi NVM settings
     */
    typedef struct sDaqifiSettings {
        /**
         * Integrity checksum of this structure's `settings` payload — how the
         * system determines whether stored values are valid. CRC32 since #306
         * (was MD5); see DAQIFI_SETTINGS_CHECKSUM_SIZE above.
         */
        uint8_t checksum[DAQIFI_SETTINGS_CHECKSUM_SIZE];

        /**
         * The type of settings stored in this object
         */
        DaqifiSettingsType type;

        /**
         * The actual settings
         */
        DaqifiSettingsImpl settings;

    } DaqifiSettings;

    /**
     * Loads the specified NVM settings into the provided storage
     * @param type The type of settings to load
     * @param settings The location to store the settings
     * @return True on success, false otheriwse
     */
    bool daqifi_settings_LoadFromNvm(DaqifiSettingsType type, DaqifiSettings* settings);

    /**
     * Loads the specified factory default settings into the provided storage
     * @param type The type of settings to load
     * @param settings The location to store the settings
     * @return True on success, false otheriwse
     */
    bool daqifi_settings_LoadFactoryDeafult(DaqifiSettingsType type, DaqifiSettings* settings);

    /**
     * Saves the provided NVM settins
     * @param settings The settings to save
     * @return True on success, false otherwise
     */
    bool daqifi_settings_SaveToNvm(DaqifiSettings* settings);

    /**
     * #1153: the decision a daqifi_settings_Update() callback hands back,
     * distinguishing "save this" from the two ways a sequence can end
     * WITHOUT a save -- which daqifi_settings_Update()'s own bool return
     * cannot otherwise tell apart (both would otherwise collapse to the
     * same "false", and a caller recovering from a REPORTED SaveToNvm
     * failure -- e.g. ADCUseCalSetClaimed's #1152 readback-verification
     * dance -- needs to know whether a save was even attempted before
     * deciding whether that recovery applies).
     */
    typedef enum eDaqifiSettingsUpdateDecision {
        /** Apply the callback's changes: daqifi_settings_Update() calls
         *  daqifi_settings_SaveToNvm() and returns ITS result. */
        DAQIFI_SETTINGS_UPDATE_SAVE,
        /** Nothing needs persisting (e.g. the load already succeeded and
         *  the caller had nothing to change) -- daqifi_settings_Update()
         *  returns true without calling SaveToNvm(). */
        DAQIFI_SETTINGS_UPDATE_OK_NO_SAVE,
        /** Abort before any save (e.g. the load failed and there is no
         *  usable record to modify, or a pre-save validation failed) --
         *  daqifi_settings_Update() returns false without calling
         *  SaveToNvm(). */
        DAQIFI_SETTINGS_UPDATE_FAIL,
    } DaqifiSettingsUpdateDecision;

    /**
     * #1153: the callback daqifi_settings_Update() invokes between its load
     * and its (possible) save.
     *
     * @param settings On entry, holds whatever daqifi_settings_LoadFromNvm
     *        produced (zeroed if @p loaded is false), with `.type` already
     *        normalized to the `type` daqifi_settings_Update() was called
     *        with -- never the possibly-corrupt stored type (#1152). The
     *        callback may read and modify it freely; if it returns
     *        DAQIFI_SETTINGS_UPDATE_SAVE, this exact struct is what gets
     *        persisted.
     * @param loaded True if the load succeeded, false if it failed (bad
     *        checksum, blank flash, etc.) -- the callback decides what
     *        that means for its own record type (e.g. fall back to
     *        daqifi_settings_LoadFactoryDeafult(), or abort).
     * @param context Caller-supplied, passed through unchanged.
     * @return What daqifi_settings_Update() should do next.
     */
    typedef DaqifiSettingsUpdateDecision (*DaqifiSettingsUpdateFn)(
            DaqifiSettings* settings, bool loaded, void* context);

    /**
     * #1153: run a load-modify-save sequence as ONE atomic unit, so a
     * concurrent transport's own load-modify-save on the SAME settings
     * record cannot interleave with this one and have one of its fields
     * silently reverted (the #1153 defect: every TopLevelSettings saver
     * does LoadFromNvm -> modify one field -> SaveToNvm with no
     * synchronization, so a stale load on one transport can revert a
     * field another transport just saved).
     *
     * Takes the nvm.c recursive mutex (nvm_Lock()) across the WHOLE
     * sequence below, not just across the save:
     *
     *   nvm_Lock()
     *   loaded = daqifi_settings_LoadFromNvm(type, settings)   // or zeroed
     *   settings->type = type                                 // #1152 normalize
     *   decision = fn(settings, loaded, context)
     *   switch (decision) {
     *     SAVE:        result = daqifi_settings_SaveToNvm(settings); break;
     *     OK_NO_SAVE:  result = true; break;
     *     FAIL:        result = false; break;
     *   }
     *   nvm_Unlock()
     *   return result
     *
     * Recursive because daqifi_settings_SaveToNvm() itself calls
     * daqifi_settings_ClearNvm() -- see nvm_Lock()'s doc comment in nvm.h
     * for why the mutex must be recursive rather than this deadlocking on
     * every single call, boot's included.
     *
     * @param type The settings record to load, pass to @p fn, and
     *             possibly save -- the same type is used for all three.
     * @param settings Caller-owned scratch; on return holds whatever was
     *             loaded (or left by @p fn / LoadFactoryDeafult on a failed
     *             load), exactly as a plain LoadFromNvm + SaveToNvm call
     *             pair would have left it. Passing the caller's own buffer
     *             (rather than an internal one) lets callers that need the
     *             resulting record afterward -- e.g. app_SystemInit()'s
     *             boot sequences -- read it straight out, with no extra
     *             copy.
     * @param fn   Applies the caller's modification and decides whether to
     *             save; see DaqifiSettingsUpdateFn.
     * @param context Passed through to @p fn unchanged; may be NULL.
     * @return True if the sequence completed with nothing to persist, or
     *         completed and daqifi_settings_SaveToNvm() reported success.
     *         False if @p fn returned DAQIFI_SETTINGS_UPDATE_FAIL, or it
     *         returned SAVE and daqifi_settings_SaveToNvm() reported
     *         failure.
     */
    bool daqifi_settings_Update(DaqifiSettingsType type, DaqifiSettings* settings,
            DaqifiSettingsUpdateFn fn, void* context);

    /**
     * #1153: accessors so a caller whose load-modify-save sequence cannot
     * be expressed through a single daqifi_settings_Update() callback --
     * ADCUseCalSetClaimed() in SCPIADC.c is the one case today, because its
     * sequence is interleaved with a separate NVM read
     * (daqifi_settings_ValidateADCCalBank) and a #1152 readback-recovery
     * path that must run AFTER the save but OUTSIDE this lock -- can still
     * hold the SAME nvm.c recursive mutex across its own load-through-save
     * span. Thin wrappers over nvm_Lock()/nvm_Unlock() (nvm.h) so callers
     * in services/SCPI do not need to depend on the HAL/NVM layer directly.
     * See nvm_Lock()'s doc comment for the recursion/blocking contract.
     */
    void daqifi_settings_Lock(void);
    void daqifi_settings_Unlock(void);

    /**
     * #909: Re-stamp a loaded TopLevelSettings image with THIS build's
     * revision strings.
     *
     * Until #909 the bootloader erased the whole program flash on every
     * in-app update, so the TopLevel page never survived one: boot always
     * took the "load failed -> factory defaults" branch, and those defaults
     * stamp FIRMWARE_REVISION. The reported revision therefore advanced as a
     * SIDE EFFECT of the settings being destroyed. Now that the page
     * survives, a loaded image still carries the PREVIOUS build's strings,
     * and InitBoardConfig copies them straight into the live board config --
     * which is what CONF:CAPabilities:JSON?'s identity.firmware_rev reports.
     * Without this the device would report its old version forever after an
     * update.
     *
     * Lives here rather than in the caller so that FIRMWARE_REVISION /
     * HARDWARE_REVISION stay knowledge of this module, which is the only
     * place that stamps them today.
     *
     * IN MEMORY ONLY -- this writes no NVM, deliberately, and the caller must
     * not add a save on its behalf. daqifi_settings_SaveToNvm erases the
     * TopLevel page before writing it, so a save here would put a window on
     * the post-update boot in which a failed write leaves the page blank and
     * the next boot falls back to factory defaults -- losing exactly the
     * settings #909 exists to preserve. Nothing needs the write: boot re-stamps
     * on every startup, and SaveToNvm already re-stamps both revision strings
     * on any ordinary TopLevel save, so the persisted copy self-heals.
     *
     * @param pTopLevelSettings The loaded image to refresh; NULL is a no-op
     */
    void daqifi_settings_RefreshTopLevelRevisions(
            TopLevelSettings* pTopLevelSettings);

    /**
     * Clears the provided settings type from NVM
     * @param type The type of settings to clear
     * @return True on success, false otherwise
     */
    bool daqifi_settings_ClearNvm(DaqifiSettingsType type);
    /**
     * Loads the ADC calibration settings
     * @param type The type of settings to load
     * @param channelRuntimeConfig Channel config into which to load the saved settings
     * @return True on success, false otherwise
     */
    bool daqifi_settings_LoadADCCalSettings(DaqifiSettingsType type, AInRuntimeArray* channelRuntimeConfig);

    /**
     * Answers whether an ADC calibration bank is loadable, WITHOUT installing
     * it into any runtime array.
     *
     * This is the first half of daqifi_settings_LoadADCCalSettings: that
     * function validates the stored record (daqifi_settings_LoadFromNvm) and
     * resolves the bank, then copies CalM/CalB into the caller's array in a
     * loop that cannot fail. Splitting the validation out lets a caller prove
     * a bank is good BEFORE it mutates anything, so the runtime install is
     * never attempted unless the bank was already proven loadable -- THIS
     * COMMAND'S OWN failure path cannot leave a half-applied install.
     *
     * NOT a guarantee that the runtime array and NVM stay in agreement in
     * general: it proves only that the bank was loadable at the moment it
     * looked. An unclaimed saver, or a save that reports success when it did
     * not land, can still make them disagree afterwards -- that is the
     * accepted #1153 residual, which this function does not close.
     *
     * Deliberately a separate function rather than a NULL `channelRuntimeConfig`
     * overload on LoadADCCalSettings: a NULL passed by accident would silently
     * skip the install and still return true, which is the silent-permissive
     * shape this file should not grow.
     *
     * Its DaqifiSettings scratch lives in this function's own frame, so a
     * caller that validates and then installs pays max(), not sum(), of the two
     * frames -- unlike a scratch buffer held in the caller across both steps,
     * which costs MAX_AIN_RUNTIME_CHANNEL*2 doubles (768 B) for the whole call
     * including every successful one.
     *
     * @param type The calibration bank to check (FactAInCalParams or
     *             UserAInCalParams; any other type answers false)
     * @return True if the bank's stored record validates and the type names a
     *         calibration bank, false otherwise
     */
    bool daqifi_settings_ValidateADCCalBank(DaqifiSettingsType type);

    /**
     * Answers whether the COMMITTED top-level record in NVM already equals the
     * record a caller intended to persist.
     *
     * Exists because daqifi_settings_SaveToNvm can report failure over a write
     * that LANDED: it stages into the shared global gTempFflashBuffer and
     * nvm_WriteRowtoAddr's success test is a readback comparison against that
     * same buffer, so any concurrent settings writer on another transport can
     * make the comparison fail without touching the flash. This function reads
     * the medium independently -- LoadFromNvm into this function's own local,
     * never through the staging buffer -- and requires checksum validation, the
     * expected top-level type (which rides out of LoadFromNvm uncovered by the
     * checksum), and equality of the SELECTOR FIELD `calVals`.
     *
     * ⛔ Deliberately NOT whole-payload equality. Other fields of this record
     * have other legitimate owners, and SaveToNvm auto-captures
     * voltagePrecision and friendlyDeviceName on every save, so a payload
     * comparison answers a strictly stronger question than the caller asks and
     * is false whenever anyone else writes.
     *
     * ⛔ THIS IS NOT TRANSACTION SAFETY, and a caller must not claim it is.
     * Another top-level writer can overwrite the record after this returns; a
     * save prepared earlier elsewhere can land after the caller has returned;
     * the caller's own subsequent work may still re-read other pages; and a
     * save that HANGS never reaches this check at all. What it closes is the
     * specific demonstrated interleaving: a readback comparison corrupted by a
     * concurrent writer, over a write that succeeded.
     *
     * @param expected The record the caller handed to SaveToNvm. Only its
     *                 `settings.topLevelSettings.calVals` field is the
     *                 comparand -- see above (and
     *                 daqifi_settings.c:424-437, the implementation) for why
     *                 a whole-payload compare is deliberately NOT used.
     * @return True only if a valid top-level record is committed, its
     *         stored type is DaqifiSettings_TopLevelSettings, and its
     *         `calVals` equals `expected`'s. False on NULL, on no valid
     *         record, on an unexpected stored type, or on a DIFFERENT
     *         `calVals`. Every OTHER payload field (voltagePrecision,
     *         friendlyDeviceName, ...) is NOT compared, by design, so a
     *         difference there does not make this return false.
     */
    bool daqifi_settings_TopLevelMatchesCommitted(const DaqifiSettings* expected);

    /**
     * Saves the ADC calibration settings
     * @param type The type of settings to save
     * @param channelRuntimeConfig Channel config from which to save the settings
     * @return True on success, false otherwise
     */
    bool daqifi_settings_SaveADCCalSettings(DaqifiSettingsType type, AInRuntimeArray* channelRuntimeConfig);

    /**
     * #908: Records that the factory ADC-calibration NVM page does not
     * hold a valid calibration. Called from boot when the factory-cal
     * load fails (daqifi_settings_LoadADCCalSettings), leaving the
     * runtime CalM/CalB at their identity defaults; also called from
     * SCPIADC.c's CalSaveCommon when a CONF:ADC:SAVEFcal FAILS, since
     * daqifi_settings_SaveToNvm erases the target page before writing its
     * replacement record, so a failed write can leave the page erased or
     * partially written rather than restoring its prior state.
     */
    void daqifi_settings_MarkFactoryCalMissing(void);

    /**
     * #908: Records that the factory ADC-calibration NVM page now holds a
     * real calibration -- called after a SUCCESSFUL CONF:ADC:SAVEFcal
     * (SCPIADC.c's CalSaveCommon), so a capability query between the save
     * and the next reboot reports the slot as present rather than the
     * stale boot-time reading. Neither this nor
     * daqifi_settings_MarkFactoryCalMissing persists anything; each is
     * called only when its own caller has independently confirmed the
     * state (a failed boot load, or a successful save) from the real NVM
     * operation, never from each other or from a stored flag.
     */
    void daqifi_settings_ClearFactoryCalMissing(void);

    /**
     * #908: True when the factory ADC calibration is currently missing --
     * either boot found no valid factory calibration and it has not since
     * been established by a successful CONF:ADC:SAVEFcal (see
     * daqifi_settings_MarkFactoryCalMissing /
     * daqifi_settings_ClearFactoryCalMissing). Reported, inverted, as
     * identity.cal.factory_present in CONF:CAP:JSON?.
     * @return true if the factory calibration is missing, false otherwise
     */
    bool daqifi_settings_FactoryCalIsMissing(void);

    /**
     * #1185: the factory calibration page's OWN state, which
     * daqifi_settings_FactoryCalIsMissing() cannot give -- that flag is
     * true for an erased page AND for a populated page that fails
     * validation, so "never calibrated" (normal on a new unit) and
     * "calibration corrupt" (needs attention) read the same.
     */
    typedef enum {
        DAQIFI_FACTORY_SLOT_UNKNOWN = 0, /* not probed since boot */
        DAQIFI_FACTORY_SLOT_BLANK,       /* every byte erased (0xFF) */
        DAQIFI_FACTORY_SLOT_VALID,       /* passes CRC32 / legacy MD5 */
        DAQIFI_FACTORY_SLOT_INVALID      /* holds data that FAILS validation */
    } DaqifiFactorySlotState;

    /**
     * #1185: classify the factory page from the medium and remember the
     * answer. Called at boot after the factory load, and by SCPIADC.c's
     * RefreshFactoryCalPresence after a SAVEFcal/LOADFcal, so the reported
     * state follows the page and never lags it. Touches no coefficients.
     * Task context only (it reads the page into its own stack frame).
     */
    DaqifiFactorySlotState daqifi_settings_ProbeFactoryCalSlot(void);

    /** #1185: the state recorded by the last probe (UNKNOWN before any). */
    DaqifiFactorySlotState daqifi_settings_GetFactoryCalSlot(void);

    /** #1185 r1: classify the factory page WITHOUT publishing the result. */
    DaqifiFactorySlotState daqifi_settings_ClassifyFactoryCalSlot(void);

    /**
     * #1185 r1: publish factory_present (inverted: `missing`) and
     * factory_slot together, in ONE store, so no reader sees one updated
     * and the other not.
     */
    void daqifi_settings_PublishFactoryCal(bool missing,
                                           DaqifiFactorySlotState slot);

    /**
     * #1185 r1: read both from ONE load. Returns the slot state and, if
     * `missing` is non-NULL, stores the missing flag consistent with it.
     */
    DaqifiFactorySlotState daqifi_settings_GetFactoryCal(bool* missing);

    /**
     * #908 (Qodo item 3): which calibration bank the live coefficients were
     * last successfully loaded from.
     *
     * ⚠ This answers a DIFFERENT question from
     * daqifi_settings_FactoryCalIsMissing, which reports whether the factory
     * NVM slot is populated. Conflating the two is the defect Qodo reported:
     * a failed SAVEFcal sets the missing flag, and reporting that as
     * source:"identity" claimed the device was uncalibrated while it carried
     * on measuring with unchanged non-identity coefficients.
     *
     * ⚠ Nor does it imply calibration is in effect -- a bank can load
     * successfully and contain identity. Pair it with
     * daqifi_settings_CalIsIdentity to answer that.
     *
     * @return DaqifiSettings_FactAInCalParams or
     *         DaqifiSettings_UserAInCalParams (factory until a load succeeds)
     */
    DaqifiSettingsType daqifi_settings_GetActiveCalBank(void);

    /**
     * #908: bracket a write to the live CalM/CalB so a concurrent
     * CONF:CAP:JSON? cannot report a composite that never existed.
     *
     * EVERY writer of the live coefficients must call Begin before its first
     * store and End after its last -- the bank load, CONF:ADC:chanCALM and
     * chanCALB. ⚠ Two independent setters are sufficient to manufacture a
     * fiction even though one is not: an early-exiting identity scan can read
     * channel 0 as identity, then one setter clears a later channel while
     * another sets channel 0, and the scan concludes "all identity" -- a view
     * that held at no instant.
     *
     * The counter itself is private, so a caller can neither forget to pair
     * these nor set it directly.
     */
    void daqifi_settings_BeginCalWrite(void);
    void daqifi_settings_EndCalWrite(void);

    /**
     * #908 (Qodo item 3): true when every channel's live coefficients are the
     * identity pair (CalM == 1.0f, CalB == 0.0f), i.e. no calibration is in
     * effect and readings are unscaled.
     *
     * A question about the RUNTIME ARRAY, not about NVM, and the one the
     * CONF:CAP:JSON? "source" key is named after. Uses exact float comparison
     * deliberately: the identity defaults are assigned as 1.0f/0.0f, so an
     * uncalibrated channel is bit-identical to them, whereas an epsilon would
     * answer the weaker "is it nearly identity" and misreport a real
     * coefficient close to unity as no calibration at all.
     *
     * @param channelRuntimeConfig the live AIn runtime array; NULL or empty
     *        reads as identity, since no channel then carries calibration
     * @return true if no calibration is in effect
     */
    bool daqifi_settings_CalIsIdentity(const AInRuntimeArray* channelRuntimeConfig);

    /**
     * #908: what CONF:CAP:JSON?'s identity.cal.source reports.
     *
     * Operator ruling, 2026-10-25 (item 3): the wire values are
     * {factory, user, none}. NONE means every channel's live coefficients are
     * CalM = 1 / CalB = 0 -- no correction applied -- whichever bank was
     * selected.
     *
     * Operator ruling, 2026-10-27: a FOURTH value, UNKNOWN -> "unknown", for
     * the unstable-read path ONLY.
     *
     * ⚠ WHY A FOURTH VALUE RATHER THAN REUSING NONE. The three above are all
     * positive claims about the coefficients: NONE asserts that every channel
     * is identity and readings are unscaled. The seqlock reader can exhaust
     * its retries without ever completing a coherent scan, and it then knows
     * NOTHING about the coefficients -- so answering NONE there states a fact
     * the device never established, and states the one a client is most likely
     * to act on ("this device is uncalibrated"). UNKNOWN is the absence of an
     * answer, which is a different kind of thing from any of the three.
     *
     * ⛔ UNKNOWN IS NOT A SYNONYM FOR "IDENTITY" OR FOR "BUSY". It means the
     * read did not complete. A caller that cannot handle it should retry, not
     * substitute a value -- collapsing it into NONE is exactly the defect it
     * exists to prevent.
     *
     * Appended rather than inserted, so FACTORY and USER keep their numbering
     * (CLAUDE.md: append new values at the end, never renumber). NONE stays 0,
     * which means a zero-initialised DaqifiCalSource still reads as NONE
     * rather than UNKNOWN -- pre-existing, and deliberately not changed here,
     * because moving it would renumber the other two.
     */
    typedef enum eDaqifiCalSource {
        DAQIFI_CAL_SOURCE_NONE = 0,
        DAQIFI_CAL_SOURCE_FACTORY,
        DAQIFI_CAL_SOURCE_USER,
        DAQIFI_CAL_SOURCE_UNKNOWN,
    } DaqifiCalSource;

    /**
     * #908 (codex-r6): the cal source as ONE coherent answer.
     *
     * ⚠ Use this rather than pairing daqifi_settings_CalIsIdentity() with
     * daqifi_settings_GetActiveCalBank() yourself. Those are two reads, and a
     * higher-priority CONF:ADC:LOADcal / LOADFcal between them -- or part-way
     * through the identity scan -- produces a pair the device never had:
     * identity measured against one bank, attributed to the other.
     *
     * Detects interference rather than excluding it, so it takes no critical
     * section: a seqlock read requiring an EVEN generation that is UNCHANGED
     * across the scan. A bank comparison is NOT sufficient -- the bank is
     * published last, so it cannot see a load that is still in progress.
     * Bounded retries; on exhaustion reports UNKNOWN (#908 r10), never NONE:
     * NONE would claim every channel is identity, which a reader that never
     * completed a coherent scan does not know.
     *
     * @param channelRuntimeConfig the live AIn runtime array
     * @return the source to report
     */
    DaqifiCalSource daqifi_settings_GetCalSource(const AInRuntimeArray* channelRuntimeConfig);

    /**
     * #14: Sets the runtime device friendly name cache. The value is
     * persisted to NVM only on the next TopLevelSettings save (which
     * captures this cache automatically). Truncated to fit
     * FRIENDLY_DEVICE_NAME_SIZE and always NUL-terminated. A NULL or
     * empty string clears the name.
     * @param name The friendly name to store (may be NULL to clear)
     */
    void daqifi_settings_SetFriendlyName(const char* name);

    /**
     * #625: True when @p name is a valid friendly name — printable ASCII
     * (0x20..0x7E) with no NUL-region overrun and none of the
     * JSON-structural characters '"' or '\\'. Used by the SCPI setter to
     * reject unsafe input before it can corrupt the JSON info message.
     * A NULL pointer or a field with no terminator returns false.
     * @param name Candidate name (scanned up to FRIENDLY_DEVICE_NAME_SIZE)
     * @return true if safe to store and emit, false otherwise
     */
    bool daqifi_settings_FriendlyNameIsValid(const char* name);

    /**
     * #14: Returns a pointer to the runtime device friendly name cache
     * (NUL-terminated; empty string when unset). Never returns NULL.
     */
    const char* daqifi_settings_GetFriendlyName(void);

    /**
     * #14: Seeds the runtime friendly-name cache from a loaded
     * TopLevelSettings blob (called at boot after NVM load).
     * @param name The NVM-stored name (may be empty)
     */
    void daqifi_settings_SeedFriendlyName(const char* name);


#ifdef	__cplusplus
}
#endif

#endif	/* DAQIFISETTINGS_H */

