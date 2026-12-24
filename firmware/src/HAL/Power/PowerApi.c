/*! @file PowerApi.c
 *
 * This file implements the functions to manage power API
 */
#define LOG_LVL LOG_LEVEL_POWER
#define LOG_MODULE LOG_MODULE_POWER

#include "HAL/Power/PowerApi.h"
#include "HAL/Power/PowerSetGate.h"   /* #1481: PowerSet_ClearIfSatisfied */
#include <string.h>  /* memset (#409 retained-RAM defensive init) */
#include "definitions.h"
#include "state/board/BoardConfig.h"
#include "state/data/BoardData.h"
#include "HAL/ADC.h"
#include "HAL/BQ24297/BQ24297.h"
#include "Util/Logger.h"
#include "../../services/wifi_services/wifi_manager.h"
#include "../../services/UsbCdc/UsbCdc.h"
#include "../../services/daqifi_settings.h"  // #454: load autoPowerOnUsb from NVM
#include "../../services/sd_card_services/sd_card_manager.h"
#include "../../services/SCPI/SCPIInterface.h"  // SCPI_StopStreamingForPowerDown
#include "../../services/streaming.h"  // #1485: Streaming_IsActiveOn*Interface

static void Power_FinishStreamingBeforeRailsOff(void);
#include "driver/usb/usbhs/src/plib_usbhs_header.h"
#include <xc.h>
//typedef enum
//{
//    /* Source of clock is internal fast RC */
//    SYS_CLK_SOURCE_FRC,
//
//    /* Source of clock is internal fast RC multiplied by system PLL */
//    SYS_CLK_SOURCE_FRC_SYSPLL,
//
//    /* Source of clock is primary oscillator */
//    SYS_CLK_SOURCE_PRIMARY,
//
//    /* Source of clock is primary oscillator multiplied by
//    the System PLL value and divided by the divisor configured by software */
//    SYS_CLK_SOURCE_PRIMARY_SYSPLL,
//
//    /* Source of clock is secondary oscillator */
//    SYS_CLK_SOURCE_SECONDARY,
//
//    /* Source of clock is internal low power RC */
//    SYS_CLK_SOURCE_LPRC,
//
//    /* Source of clock is internal fast RC divided by the divisor
//    configured in software */
//    SYS_CLK_SOURCE_FRC_BY_16,
//
//    /* Source of clock is internal fast RC divided by the divisor
//    configured in software */
//    SYS_CLK_SOURCE_FRC_BY_DIV,
//
//    /* Source of clock is backup fast RC */
//    SYS_CLK_SOURCE_BKP_FRC,
//
//    /* Source of clock is USB PLL output configured in software */
//    SYS_CLK_SOURCE_UPLL,
//
//    /* Source of clock is none*/
//    SYS_CLK_SOURCE_NONE,
//
//} CLK_SOURCES_SYSTEM;
#define SYS_CLK_CONFIG_FREQ_ERROR_LIMIT     10
#define SYS_CLK_CONFIG_PRIMARY_XTAL         24000000ul
/* Battery Management Thresholds
 * - BATT_EXT_DOWN_TH (15%): Below this, external power rails disabled to conserve battery
 * - BATT_LOW_TH (5%): Critical level - device must shut down
 * - BATT_HYST (10%): Hysteresis prevents oscillation at threshold boundaries
 */
#define BATT_EXT_DOWN_TH 15.0  /* External power disabled below this */
#define BATT_LOW_TH 5.0        /* Critical shutdown threshold */
/* #564: chargePct sentinel — no valid ADC reading yet. The low/critical
 * comparisons guard on battVoltageValid (chargePct holds UNKNOWN exactly when
 * !battVoltageValid), so a stale UNKNOWN never reads as a dead battery. */
#define BATT_CHARGE_UNKNOWN (-1)

/* #1485: the standby health read (Power_StandbyHealthSample).
 * REF_SETTLE: measured on one NQ1 in standby (2026-12-14, #1485), the
 * monitors read settled ~7 ms after EN_Vref and up to 11 % high before that;
 * 20 ms is ~3x that, fixed rather than polled because the 2.5VREF monitor is
 * ratiometric to the reference it would be checking and reads 2.5012 even
 * unsettled. SCAN: the #1443 idle re-arm bound for one scan. WAIT: the
 * caller's bound -- one power-task pass (~100 ms), the settle and the scan,
 * with margin. REUSE: a client polling quickly does not cycle the reference
 * continuously. */
#define POWER_HEALTH_REF_SETTLE_MS  20u
#define POWER_HEALTH_SCAN_MS        50u
#define POWER_HEALTH_WAIT_MS        1500u
#define POWER_HEALTH_REUSE_MS       1000u

/* Written by the power task (sHealthGen/Ok/Tick, inside one critical
 * section) and by requesters (sHealthWanted); every field is one aligned
 * 32-bit or smaller store. A requester snapshots sHealthGen and waits for it
 * to move, so any number of requesters are served by one scan. */
static volatile bool sHealthWanted = false;
static volatile uint32_t sHealthGen = 0u;
static volatile bool sHealthOk = false;
static volatile TickType_t sHealthTick = 0u;
#define BATT_HYST 10.0         /* Must charge 10% above threshold to re-enable */

//! Pointer to a data structure for storing the configuration data
static tPowerConfig *pConfig;
//! Pointer to a data structure with all the data fields
static tPowerData *pData;
//! Pointer to a data structure with all the write variable data fields
static tPowerWriteVars *pWriteVariables;

/* #1071: power-state handoff across SYSTem:REboot.
 *
 * SYSTem:REboot ends in RCON_SoftwareReset() (SCPI_Reset), and Power_Init()
 * wipes tPowerData (#409), so a reboot used to come back in STANDBY with WiFi
 * and the front end unpowered. SCPI_Reset() now calls Power_ArmRebootRestore()
 * just before the reset, and the next Power_Init() consumes the handoff once.
 * *RST shares SCPI_Reset but does not arm the handoff (see SCPI_Reset).
 *
 * Which boots see it. Every boot consumes and clears the block, so a boot that
 * does not directly follow an armed reset finds no valid handoff and comes up
 * in STANDBY -- true without qualification for a power-on, brown-out or PICkit
 * reflash, none of which this SRAM class survives. It is NOT true for an MCLR
 * on a bootloader-linked image (#1081 adversarial audit round 1, falsifying an
 * earlier revision of this comment and of the PowerApi.h doc, which both
 * claimed MCLR unconditionally came up in STANDBY like the other three). MCLR
 * does not clear this SRAM -- the #409 note below relies on exactly that
 * survival for pData/pWriteVariables -- and the bootloader's forced-entry
 * check runs, and waits out an unconditional 2 s window, before the
 * application (and this file's Power_ConsumeRebootRestore()) ever executes:
 * BOOTLOADER_LEGACY is undefined project-wide, so Bootloader_Tasks() always
 * calls ForceBootloadFunc (bootloader.c:373-384) instead of the #ifdef'd
 * legacy trigger check, and that callback is APP_Bootloader_ForceEvent, whose
 * body ends in an unconditional DelayMs(2000) (bootloader/firmware/src/app.c:
 * 131-143) before it returns and lets the bootloader decide whether to jump to
 * the application. An MCLR asserted after an armed SYSTem:REboot but inside
 * that window leaves the handoff intact, so the application boot that
 * eventually follows -- not the one directly after the armed reset -- still
 * consumes and restores it. The outcome stays bounded: only a power-up is
 * ever armed (see "What it carries" below), so a stale replay is gated by the
 * normal STANDBY power-up path like any other request, never an unsafe or
 * unbounded state, and it needs physical MCLR/ICSP access inside that narrow
 * window. A firmware update through the USB bootloader is a related but
 * separate case, and IS one where a boot that does not directly follow the
 * armed reset still restores. The bootloader never writes the two trusted
 * words (see Placement), so when the bootloader entered from an armed
 * SYSTem:REboot stays for an update instead of jumping straight to the
 * application, the newly loaded application's first boot consumes the
 * handoff and restores the pre-reboot power state. That is benign, since the
 * replay is one request that the state machine gates like any other, but that
 * boot is a restore, not a STANDBY boot.
 *
 * The handoff is armed explicitly rather than inferred from the RCON reset
 * cause. On a bootloader-linked image the USB bootloader runs first on every
 * reset and clears RCON.SWR before it jumps here (Bootloader_Initialize,
 * bootloader/.../framework/bootloader/src/bootloader.c:318-320), so an SWR
 * gate would never fire on a released unit. The RCON flags are also
 * hardware-set and never hardware-cleared (DS60001320H Register 6-1), so a
 * set SWR says nothing about which reset came last.
 *
 * What it carries. The request to replay, and the SYSTem:POWer:AUTO:EXTernal
 * setting (autoExtPowerEnabled) at arm time. That setting is runtime-only and
 * Power_Init() resets it to 1 on every boot. Left to that reset, a board
 * restored into POWERED_UP_EXT_DOWN with auto recovery off would come back
 * with it on, and the next Power_HandlePoweredUpExtDownState() pass
 * (Power_Tasks() runs the state machine once per 1000 ms) would turn EN_5_10V
 * on and move it to POWERED_UP whenever USB power was present or the battery
 * read 25 % or more, undoing the user's AUTO:EXTernal 0 (#1081 adversarial
 * audit, round 1). Before #1071 a reboot could not reach that gate on its
 * own, since it always came back in STANDBY. The setting rides only with an
 * armed handoff, as part of the power state being restored: a reboot headed
 * to STANDBY, and *RST, still come back with the default. A carried 0 can
 * only keep EN_5_10V off, as that recovery is all it gates, so it is as
 * benign as the request on the bootloader-update path described above.
 *
 * Placement. `persistent` keeps our crt0 from clearing the block (XC32
 * DS50002799E 18.2.8) and implies `coherent`, so the arming stores bypass the
 * write-back D-cache. XC32 then requires a 16-byte-aligned address; this is
 * the same construct as force_bootloader_flag, one cache line below it. The
 * bootloader's startup runs before ours, and in the shipped
 * usb_bootloader.X.production.hex every .dinit record lies below 0x80000A30,
 * its stack starts at 0x8007FFE8 and grows down (its main() saves ra at
 * 0x8007FFE4, so words 0-1 here are padding), and nothing stores at or above
 * 0x8007FFE8 except the flag. The trusted words 2-3 sit at 0x8007FFE8 and
 * 0x8007FFEC. A bootloader that did write them would break the check word,
 * which reads as "not armed" and falls back to STANDBY, never to a wrong
 * state. (An unaligned `noload` slot above the flag failed to link this image
 * with xc32-ld v4.60: exit 5, no diagnostic.) */
#define POWER_REBOOT_HANDOFF_ADDR        (FORCE_BOOTLOADER_FLAG_ADDR - 16)
#define POWER_REBOOT_HANDOFF_MAGIC       0x1071B007u
#define POWER_REBOOT_HANDOFF_MAGIC_WORD  2u  /* words 0-1 are padding, never read */
#define POWER_REBOOT_HANDOFF_REQ_WORD    3u  /* payload in 15:0, complement in 31:16 */
/* Payload bits 7:0 hold the POWER_STATE_REQUEST to replay, DO_POWER_UP or
 * DO_POWER_UP_EXT_DOWN (no request value reaches bit 8). Bit 8 is set when
 * SYSTem:POWer:AUTO:EXTernal was 0; clear means the default, so a missing bit
 * never switches recovery off. Bits 15:9 are zero. The complement covers all
 * sixteen bits, so a flipped flag fails the check like any other corruption,
 * and a payload with any other bit set is rejected as not armed, as a flagged
 * payload is by an image that predates the flag. */
#define POWER_REBOOT_HANDOFF_AUTOEXT_OFF 0x0100u

static volatile uint32_t sRebootHandoff[4]
    __attribute__((persistent, coherent, address(POWER_REBOOT_HANDOFF_ADDR)));

void Power_ArmRebootRestore(void) {
    /* Replay where the board is HEADED, not only where it is: a request the
     * power task has not acted on yet wins over powerState. SYSTem:POWer:STATe
     * 0 only posts DO_POWER_DOWN, and Power_UpdateState() acts on it at its
     * next pass (Power_Tasks() gates it at 1000 ms), so a power-down sent just
     * before SYSTem:REboot can still read POWERED_UP here. Replaying that
     * would bring back up a unit the user had just switched off.
     *
     * The request is read before powerState. Every handler that consumes a
     * request writes powerState first and clears the request after, so a
     * NO_CHANGE read here means powerState already reflects it. Each read is
     * one aligned 32-bit load, atomic on PIC32MZ.
     *
     * SCPI_Reset() calls this inside the critical section that ends in
     * RCON_SoftwareReset(), after its settle delay (Qodo /agentic_review
     * finding on PR #1081), so no task can post a request between these
     * reads and the reset: a power-down posted at any point before the
     * reset is seen here, not replaced on the next boot by the power-up it
     * followed. */
    const POWER_STATE_REQUEST pending = pData->requestedPowerState;
    POWER_STATE_REQUEST replay = NO_CHANGE;   /* headed to STANDBY: none */

    if (pending == DO_POWER_UP || pending == DO_POWER_UP_EXT_DOWN) {
        replay = pending;
    } else if (pending == NO_CHANGE) {
        const POWER_STATE now = pData->powerState;
        if (now == POWERED_UP) {
            replay = DO_POWER_UP;
        } else if (now == POWERED_UP_EXT_DOWN) {
            replay = DO_POWER_UP_EXT_DOWN;
        }
    }
    /* else DO_POWER_DOWN: headed to STANDBY, nothing to replay. */

    if (replay == NO_CHANGE) {
        /* Leave the block exactly as Power_ConsumeRebootRestore() does, so
         * the next boot is the plain STANDBY boot every reset had before
         * #1071. Magic first, so it never vouches for the request word. */
        sRebootHandoff[POWER_REBOOT_HANDOFF_MAGIC_WORD] = 0;
        sRebootHandoff[POWER_REBOOT_HANDOFF_REQ_WORD] = 0;
    } else {
        /* Carry SYSTem:POWer:AUTO:EXTernal with the request (see "What it
         * carries"). autoExtPowerEnabled is a bool, one byte load, and once
         * Power_Init() has returned its only writer is SCPI_SetAutoExtPower(),
         * task code that cannot run inside the caller's critical section, so
         * this reads the setting the reset leaves behind. */
        uint32_t payload = (uint32_t)replay & 0xFFu;
        if (!pData->autoExtPowerEnabled) {
            payload |= POWER_REBOOT_HANDOFF_AUTOEXT_OFF;
        }
        /* Request word before the magic, so the magic never vouches for a
         * stale request word. */
        sRebootHandoff[POWER_REBOOT_HANDOFF_REQ_WORD] =
                payload | ((~payload & 0xFFFFu) << 16);
        sRebootHandoff[POWER_REBOOT_HANDOFF_MAGIC_WORD] =
                POWER_REBOOT_HANDOFF_MAGIC;
    }
    /* The caller resets straight after this returns, with no settle delay in
     * between. The block is coherent (uncached), so these stores bypass the
     * D-cache, and SYNC makes the core complete them before any later load or
     * store, the RSWRST access in RCON_SoftwareReset() that triggers the
     * reset included. */
    _sync();
}

/* Runs on every boot and always disarms the handoff, so it can only ever apply
 * to the boot straight after an armed reset. The replay is a request, handled
 * by the STANDBY state machine exactly like SYSTem:POWer:STATe: Power_Up()
 * sequences the rails and Power_HasSufficientPower() still gates it. */
static void Power_ConsumeRebootRestore(void) {
    const uint32_t magic = sRebootHandoff[POWER_REBOOT_HANDOFF_MAGIC_WORD];
    const uint32_t word = sRebootHandoff[POWER_REBOOT_HANDOFF_REQ_WORD];

    sRebootHandoff[POWER_REBOOT_HANDOFF_MAGIC_WORD] = 0;
    sRebootHandoff[POWER_REBOOT_HANDOFF_REQ_WORD] = 0;

    if (magic != POWER_REBOOT_HANDOFF_MAGIC ||
        (word >> 16) != (~word & 0xFFFFu)) {
        return;  /* not armed (see "Which boots see it" above) */
    }
    const uint32_t payload = word & 0xFFFFu;
    /* Clear only the AUTO:EXT flag and compare the rest as an integer, before
     * any cast to the enum. That admits exactly four payloads, DO_POWER_UP and
     * DO_POWER_UP_EXT_DOWN each with the flag clear or set; any other bit set
     * leaves a value that is neither request. */
    const uint32_t req = payload & ~POWER_REBOOT_HANDOFF_AUTOEXT_OFF;
    if (req != (uint32_t)DO_POWER_UP && req != (uint32_t)DO_POWER_UP_EXT_DOWN) {
        return;  /* only a power-up is ever armed; anything else is invalid */
    }
    pData->requestedPowerState = (POWER_STATE_REQUEST)req;
    /* #1081 adversarial audit round 1: put back the AUTO:EXTernal setting the
     * board had when it was armed (see "What it carries"). This overrides the
     * default Power_Init() set before calling here, and every return above
     * leaves that default, so an unarmed or corrupt handoff still gives the
     * plain STANDBY boot with auto recovery on. A clear flag restores the
     * default too, so a board rebooted with the setting untouched recovers
     * exactly as before. */
    pData->autoExtPowerEnabled =
            ((payload & POWER_REBOOT_HANDOFF_AUTOEXT_OFF) == 0u);
    /* #454: latch the power-up as the AUTOOn promote does when it issues its
     * own DO_POWER_UP. The replay bypasses that path, because
     * Power_HandleStandbyState() only promotes on NO_CHANGE, so this counts
     * the restored power-up as this VBUS session's promote. When #1081 added
     * it, it was also what kept a button long-press after the reboot from
     * being undone with AUTOOn on and VBUS present; since #1084 a button
     * long-press with USB present sets the latch itself (Button_Tasks,
     * UI.c), as SYSTem:POWer:STATe 0 always did. */
    pData->autoPromotedThisVbusSession = true;
}

///*! 
// * Funtion to write in power channel
// */
//static void Power_Write( void );
/*!
 * Function to active power capabilities
 * @param enableExtPower If true, enable 5V/10V external power. If false, keep external power disabled.
 */
static void Power_Up(bool enableExtPower);
/*!
 * Function to turn off power capabilities
 */
static void Power_Down(void);

/* #1481: completed power-downs since boot. Power_Down() is the one writer (the
 * power task; an aligned 32-bit store is atomic on PIC32MZ) and wrap is
 * harmless -- readers compare two values for inequality, never order. It lives
 * here rather than in tPowerData so that no copy of that struct
 * (BoardData_Set(BOARDDATA_POWER_DATA, ...) memcpys the whole thing, including
 * onto itself) can ever write back a stale value. SYST:POW:STAT 0 reads it to
 * learn whether its power-down happened (PowerSet_DownOutcome). */
static volatile uint32_t sPowerDownCount = 0u;
/*!
 * Function to upate power state
 */
static void Power_UpdateState(void);
/*!
 * Function to update charge percentage
 */
static void Power_UpdateChgPct(void);
/*!
 * Function to update power status from GPIO and ADC (no I2C)
 */
static void Power_UpdateStatusFromGPIO(void);
/*!
 * Function to update the configuration
 */
static void Power_Update_Settings(void);

// Removed generic GPIO functions - using Harmony macros instead

bool ReadGpioPinStateLatched(GPIO_PORT port, uint32_t mask) {
    return GPIO_PortLatchRead(port)& (1 << mask);
}

/* #1616: select the protected 5.5 V rail's current limit (AP2553 U15 on NQ1).
 * high: CUR_SEL driven LOW, R_LIM = 39 kOhm, ~0.61-0.73 A.
 * low:  CUR_SEL released (input), R_LIM = 239 kOhm, ~0.11-0.14 A.
 * The pin is NEVER driven high (out of the AP2553's specified range): the latch
 * is cleared BEFORE the pin is made an output, so it goes input -> output-low
 * with no high step. No-op on a variant whose PowerConfig does not set
 * CUR_SEL_Driven. Only Power_Init() and Power_Write() call this, so the high
 * limit is selected exactly while the 5 V rail is on. */
static void Power_SelectRailCurrentLimit(bool high) {
    if (!pConfig->CUR_SEL_Driven) {
        return;
    }
    if (high) {
        GPIO_PinClear(pConfig->CUR_SEL_Pin);         /* latch 0 first (no pin change while input) */
        GPIO_PinOutputEnable(pConfig->CUR_SEL_Pin);  /* input -> output-low */
    } else {
        GPIO_PinInputEnable(pConfig->CUR_SEL_Pin);   /* release: low limit */
        GPIO_PinClear(pConfig->CUR_SEL_Pin);         /* keep the latch 0 for the next enable */
    }
}

void Power_Init(
        tPowerConfig *pInitConfig,
        tPowerData *pInitData,
        tPowerWriteVars *pInitVars) {
    pConfig = pInitConfig;
    pData = pInitData;
    pWriteVariables = pInitVars;

    /* #1616: release CUR_SEL first, before anything here or later can turn
     * the 5 V rail on. The bootloader's SYS_PORTS_Initialize makes RK6 an
     * output at latch 0 and GPIO_Initialize never changes its direction, so
     * after a bootloader handoff RK6 is driven low from reset until this line
     * (CRC, settings load, scheduler start). That window is harmless: the
     * rail is off throughout (GPIO_Initialize latches PWR_5V_EN low and only
     * Power_Write turns it on), and the AP2553's limit only matters while it
     * conducts. Without this release RK6 would stay driven for the whole run. */
    Power_SelectRailCurrentLimit(false);

    /* Defensive zero-init for retained-RAM safety (#409). tPowerData and
     * tPowerWriteVars live in COHERENTBSS / kseg0 best-fit .bss.* — neither
     * is zeroed by crt0, so values survive MCLR / IPE flash unless we wipe
     * them here. */
    memset(pData, 0, sizeof(*pData));
    memset(pWriteVariables, 0, sizeof(*pWriteVariables));

    // NOTE: This is called before the RTOS is running.
    // Don't call any RTOS functions here!

    /* Auto external power recovery (SYSTem:POWer:AUTO:EXTernal) is on by
     * default at every boot; the setting is never saved to NVM. A #1071
     * reboot restore puts back the pre-reboot value, so this default must be
     * set before the Power_ConsumeRebootRestore() call below. */
    pData->autoExtPowerEnabled = true;

    /* #454: seed autoPowerOnUsb from NVM-persisted TopLevelSettings.
     * Power_Init runs AFTER app_freertos.c's TopLevelSettings load
     * (line 465), so the latest NVM value is already in NVM and we
     * just re-fetch it here.  On load failure (uninitialized NVM),
     * fall back to the safe default (false).  pData->autoPromotedThis
     * VbusSession was already zeroed by the memset above. */
    {
        DaqifiSettings nvm;
        memset(&nvm, 0, sizeof(nvm));
        if (daqifi_settings_LoadFromNvm(DaqifiSettings_TopLevelSettings, &nvm)) {
            pData->autoPowerOnUsb = nvm.settings.topLevelSettings.autoPowerOnUsb;
        } else {
            pData->autoPowerOnUsb = false;
        }
    }

    /* #1071: re-request the power state an armed SYSTem:REboot left behind
     * (*RST does not arm), with its AUTO:EXTernal setting. Plain stores are
     * enough: the power task and the SCPI transports, which read and write
     * these fields, are created by app_TasksCreate() after this returns. */
    Power_ConsumeRebootRestore();

    BQ24297_InitHardware(
            &pConfig->BQ24297Config,
            &pWriteVariables->BQ24297WriteVars,
            &(pData->BQ24297Data));

    // CRITICAL: Force 3.3V rail ON regardless of initial config
    // The microcontroller is running, so 3.3V must already be on
    // This ensures it stays on during USB disconnect.
    //
    // Order matters — RH12 must NEVER be driven LOW (see Power_Write
    // for the full rationale). Set the latch HIGH first while the pin
    // is still input (no pin change yet), THEN enable output, so the
    // pin transitions HiZ → output-HIGH directly with no LOW glitch.
    PWR_3_3V_EN_Set();           // LATH bit 12 = 1 (no pin change yet — still input)
    PWR_3_3V_EN_OutputEnable();  // TRIS bit 12 = 0 (output, drives high)
    pWriteVariables->EN_3_3V_Val = true;
}

/* #1485: the power task's half of Power_StandbyHealthSample. The rails have
 * one writer, this task, so the reference is driven here and never from the
 * requester. Refused (no rail touched) unless the board is in STANDBY with no
 * power change pending: a pending power-up makes the data fresh anyway, and a
 * transition requested during the settle is serviced on the next pass, after
 * EN_Vref is put back. Power_Up() sets EN_Vref itself, so it cannot be left
 * off by an interleaving. */
/* #1485 r2: drive the ADC reference pin and NOTHING else. Power_Write()
 * reconciles every rail against pWriteVariables, and after a cold boot with
 * no power cycle those are Power_Init's zeroes, not the pins: EN_12V_Val=false
 * is "12 V ON" for that active-low enable while GPIO init left RH15 high
 * (off), so an all-rail write here turned the 12 V rail on and left it on
 * (fw#1499 r1 audit, both legs). This mirrors Power_Write's EN_Vref branch
 * only, and keeps EN_Vref_Val in step with the pin. */
static void Power_DriveVrefOnly(bool on) {
    pWriteVariables->EN_Vref_Val = on;
    if (on) {
        PWR_VREF_EN_OutputEnable();
        PWR_VREF_EN_Set();
    } else {
        PWR_VREF_EN_Clear();
    }
}

static void Power_ServiceStandbyHealth(void) {
    /* A sample past its reuse time is dropped here, on every pass (~100 ms).
     * Judged only by tick age at the next request, it would read as recent
     * again for 1 s once per 2^32 ticks (49.7 days). */
    taskENTER_CRITICAL();
    if (sHealthOk && (xTaskGetTickCount() - sHealthTick) >=
            pdMS_TO_TICKS(POWER_HEALTH_REUSE_MS)) {
        sHealthOk = false;
    }
    taskEXIT_CRITICAL();
    if (!sHealthWanted) {
        return;
    }
    sHealthWanted = false;
    bool ok = false;
    if (pData->powerState == STANDBY &&
        pData->requestedPowerState == NO_CHANGE) {
        /* Put back exactly the pin state found -- off in standby, but read
         * rather than assumed. */
        const bool vrefWas = ReadGpioPinStateLatched(pConfig->EN_Vref_Ch,
                                                     pConfig->EN_Vref_Bit);
        Power_DriveVrefOnly(true);
        vTaskDelay(pdMS_TO_TICKS(POWER_HEALTH_REF_SETTLE_MS));
        ok = ADC_StandbyMonitorScan(POWER_HEALTH_SCAN_MS);
        Power_DriveVrefOnly(vrefWas);
        if (!ok) {
            LOG_E("[POWER] standby health read: no monitor scan stored "
                  "within %u ms (#1485)", (unsigned)POWER_HEALTH_SCAN_MS);
        }
    }
    taskENTER_CRITICAL();
    if (ok) {
        sHealthTick = xTaskGetTickCount();
    }
    sHealthOk = ok;
    sHealthGen++;
    taskEXIT_CRITICAL();
}

/* May a requester wait for a standby health sample? The wait blocks the
 * caller, and on the USB task that stops the transmit pump, so it must never
 * overlap a stream. STANDBY is published while a running stream is still being
 * drained: the request covers a SCPI/button power-down, the stream check the
 * critical-battery one, which posts no request. */
static bool Power_HealthWaitAllowed(void) {
    return pData->powerState == STANDBY &&
           pData->requestedPowerState == NO_CHANGE &&
           !Streaming_IsActiveOnNonWifiInterface() &&
           !Streaming_IsActiveOnWifiInterface();
}

bool Power_StandbyHealthSample(void) {
    if (!Power_HealthWaitAllowed()) {
        return false;
    }
    taskENTER_CRITICAL();
    const bool recent = sHealthOk &&
        (xTaskGetTickCount() - sHealthTick) < pdMS_TO_TICKS(POWER_HEALTH_REUSE_MS);
    const uint32_t gen = sHealthGen;
    if (!recent) {
        sHealthWanted = true;
    }
    taskEXIT_CRITICAL();
    if (recent) {
        return true;
    }
    const TickType_t t0 = xTaskGetTickCount();
    while (sHealthGen == gen) {
        /* Re-checked on every poll, so a power-up posted meanwhile releases
         * this caller before a stream can start: STANDBY is left only through
         * a posted request, which stays pending across Power_Up()'s 200 ms of
         * delays, and a stream START refuses until Power_Up() has published
         * the powered state. The request left in sHealthWanted is harmless:
         * the power task refuses it outside STANDBY. */
        if (!Power_HealthWaitAllowed()) {
            return false;
        }
        if ((xTaskGetTickCount() - t0) > pdMS_TO_TICKS(POWER_HEALTH_WAIT_MS)) {
            LOG_E("[POWER] standby health read: not serviced within %u ms (#1485)",
                  (unsigned)POWER_HEALTH_WAIT_MS);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return sHealthOk;
}

int16_t Power_ChargePctFromVoltage(double voltage) {
    if (!(voltage > 0.1)) {
        return BATT_CHARGE_UNKNOWN;
    }
    if (voltage < 3.17) {
        return 0;
    }
    if (voltage > 3.868) {
        return 100;
    }
    return (int16_t)(142.92 * voltage - 452.93);
}

void Power_Tasks(void) {
    /* Initialize battery management if needed */
    if (pData->BQ24297Data.initComplete == false) {
        BQ24297_Config_Settings();
    }

    /* Manage IINLIM state machine — runs every Power_Tasks() call (~100ms)
     * Detects VBUS edges and adjusts IINLIM based on USB enumeration status */
    if (pData->BQ24297Data.initComplete) {
        USBHS_VBUS_LEVEL vbusLevel = PLIB_USBHS_VBUSLevelGet(USBHS_ID_0);
        bool vbusPresent =
            (vbusLevel == USBHS_VBUS_BELOW_VBUSVALID) ||
            (vbusLevel == USBHS_VBUS_VALID);
        BQ24297_ManageIINLIM(vbusPresent);
    }

    /* #193: Interrupt-driven BQ24297 fault monitoring.
     * The INT pin (RA4) change-notification ISR sets intFlag on any fault /
     * charge-status / power-good change. Consume it here (~100ms cadence) for
     * an immediate status refresh. Clear the flag BEFORE the I2C reads so an
     * INT that fires during the read is not lost (it stays set and is handled
     * next cycle). intFlag is a volatile bool — single-byte atomic on PIC32MZ,
     * one ISR writer / one task clearer — so no critical section is needed.
     * I2C stays task-context and mutex-protected inside the read functions. */
    if (pData->BQ24297Data.initComplete && pData->BQ24297Data.intFlag) {
        pData->BQ24297Data.intFlag = false;
        BQ24297_UpdateStatus();
        BQ24297_UpdateBatteryStatus();
    }

    /* #193 fallback: periodic REG09 fault refresh (~5s) in case a CN edge was
     * missed. Cheap belt-and-suspenders — the INT path above handles the
     * common case within ~100ms. */
    static TickType_t lastFaultPollTime = 0;
    TickType_t nowFault = xTaskGetTickCount();
    if (pData->BQ24297Data.initComplete &&
        (nowFault - lastFaultPollTime) >= pdMS_TO_TICKS(5000)) {
        lastFaultPollTime = nowFault;
        BQ24297_UpdateStatus();
        BQ24297_UpdateBatteryStatus();
    }

    /* #1485: a standby health read, if one was asked for. Before the state
     * update, so a sample asked for while a transition is pending is refused
     * by its own check rather than taken across it. */
    Power_ServiceStandbyHealth();

    /* Update power state at 1 second intervals */
    static TickType_t lastUpdateTime = 0;
    TickType_t currentTime = xTaskGetTickCount();
    if ((currentTime - lastUpdateTime) >= pdMS_TO_TICKS(1000)) {
        lastUpdateTime = currentTime;
        Power_UpdateState();
    }
}

void Power_USB_Sleep_Update(bool sleep) {
    pData->USBSleep = sleep;
}

void Power_Write(void) {
    // Current power state values

    bool EN_3_3V_Val_Current;
    bool EN_5_10V_Val_Current;
    bool EN_12V_Val_Current;
    bool EN_Vref_Val_Current;

    EN_3_3V_Val_Current = ReadGpioPinStateLatched(pConfig->EN_3_3V_Ch, pConfig->EN_3_3V_Bit);
    EN_12V_Val_Current = ReadGpioPinStateLatched(pConfig->EN_12V_Ch, pConfig->EN_12V_Bit);
    EN_Vref_Val_Current = ReadGpioPinStateLatched(pConfig->EN_Vref_Ch, pConfig->EN_Vref_Bit);

    // Check to see if we are changing the state of this power pin
    if (EN_3_3V_Val_Current != pWriteVariables->EN_3_3V_Val) {

        // CRITICAL: Never drive RH12 LOW — even momentarily.
        // RH12 (PWR_3_3V_EN) is held high externally by:
        //   - USB power (forces EN high while VBUS present)
        //   - Power-button press (pulses EN high)
        //   - MCU output-high (firmware self-hold)
        // and is pulled low by an external pulldown only when all three
        // sources release. The MCU's only legal moves are output-HIGH or
        // input (HiZ). A LOW pulse from the MCU could short an active
        // external source and disturb the rail/latch.
        //
        // Subtle ordering: at cold boot LATH bit 12 = 0 (initial 0xa114).
        // If we did OutputEnable first, the pin would transition HiZ →
        // output-LOW for one instruction before _Set() drives it high —
        // a brief but real LOW glitch on RH12. Set the latch HIGH FIRST
        // (no-op while pin is still input), THEN enable output, so the
        // pin transitions HiZ → output-HIGH directly.
        if (pWriteVariables->EN_3_3V_Val) {
            PWR_3_3V_EN_Set();           // LATH bit 12 = 1 (still input — no pin change yet)
            PWR_3_3V_EN_OutputEnable();  // TRIS bit 12 = 0 (output, drives high)
        } else {
            // Disable: HiZ. Pulldown drops the line if no other source
            // (USB / button / MCU) is asserting it. Never drive low.
            PWR_3_3V_EN_InputEnable();
        }

    }

    // Check to see if we are changing the state of these power pins
    // #1616: the high current limit is selected only while the rail is on:
    // after PWR_5V_EN goes high, and released before it goes low. The read,
    // the compare and both writes sit in one critical section because
    // Power_Write also runs on the SCPI transports (SYSTem:FORce5V5POWer):
    // a rail-off preempting between PWR_5V_EN_Set() and the select would
    // otherwise leave CUR_SEL driven low with the rail off. Single SFR
    // stores only.
    taskENTER_CRITICAL();
    EN_5_10V_Val_Current = ReadGpioPinStateLatched(pConfig->EN_5_10V_Ch, pConfig->EN_5_10V_Bit);
    if (EN_5_10V_Val_Current != pWriteVariables->EN_5_10V_Val) {
        // PWR_5V_EN uses Port D, bit 0
        if (pWriteVariables->EN_5_10V_Val) {
            PWR_5V_EN_OutputEnable();
            PWR_5V_EN_Set();
            Power_SelectRailCurrentLimit(true);
        } else {
            Power_SelectRailCurrentLimit(false);
            PWR_5V_EN_Clear();
        }
    }
    taskEXIT_CRITICAL();
    
    if (EN_12V_Val_Current != pWriteVariables->EN_12V_Val) {
        // PWR_12V_EN uses Port H, bit 15
        if (pWriteVariables->EN_12V_Val) {
            PWR_12V_EN_OutputEnable();
            PWR_12V_EN_Set();
        } else {
            PWR_12V_EN_Clear();
        }
    }

    // Check to see if we are changing the state of this power pin
    if (EN_Vref_Val_Current != pWriteVariables->EN_Vref_Val) {
        // PWR_VREF_EN uses Port J, bit 15
        if (pWriteVariables->EN_Vref_Val) {
            PWR_VREF_EN_OutputEnable();
            PWR_VREF_EN_Set();
        } else {
            PWR_VREF_EN_Clear();
        }
    }

}

static void Power_Up(bool enableExtPower) {
    /* #1485: a timed-out standby health scan keeps its hold so a late result
     * cannot reach a user slot; leaving STANDBY releases it, before any
     * stream can start. */
    ADC_ReleaseHealthScanHold();

    /* Wait for battery management initialization with timeout
     * Prevents indefinite blocking if BQ24297 fails to initialize
     * Timeout: 5 seconds (50 x 100ms)
     */
    int initTimeout = 50;
    while (!pData->BQ24297Data.initComplete && initTimeout > 0) {
        vTaskDelay(pdMS_TO_TICKS(100));
        initTimeout--;
    }
    
    if (initTimeout == 0) {
        LOG_E("Power_Up: BQ24297 initialization timeout - proceeding anyway");
    }

    /* Power sequencing delay - allows voltage regulators to stabilize */
    vTaskDelay(pdMS_TO_TICKS(50));

    /* Enable 3.3V rail (critical - MCU power) */
    pWriteVariables->EN_3_3V_Val = true;
    Power_Write();
    
    /* 5V/10V External Power Rail Decision
     * Enable when:
     *   - User requested (enableExtPower=true) AND
     *   - Either external power present OR battery sufficient
     * Keep disabled when:
     *   - User wants conservation mode (enableExtPower=false) OR
     *   - Battery too low for safe operation
     */
    if (enableExtPower) {
        /* User wants external power - check if we should enable it
         * Use GPIO/ADC to get current status (no I2C) */
        Power_UpdateStatusFromGPIO();
        bool hasExternalPower = pData->BQ24297Data.status.pgStat;

        if (hasExternalPower) {
            /* External power present - always safe to enable */
            pWriteVariables->EN_5_10V_Val = true;
        } else if (!pData->battVoltageValid || pData->chargePct >= BATT_EXT_DOWN_TH) {
            /* Battery has sufficient charge, OR the VBATT ADC hasn't validated
             * yet (cold boot) so chargePct is a stale 0% — don't refuse the rail
             * and demote to EXT_DOWN on phantom data.  Power-up already required
             * BQ vsysStat to clear, so the battery is above SYS_MIN here. #564. */
            pWriteVariables->EN_5_10V_Val = true;
        } else {
            /* Battery too low - don't enable external power to avoid immediate re-transition */
            pWriteVariables->EN_5_10V_Val = false;
        }
    } else {
        /* User explicitly wants external power disabled (state 2) */
        pWriteVariables->EN_5_10V_Val = false;
    }
    Power_Write();
    vTaskDelay(pdMS_TO_TICKS(50));

    // 12V Enable (set low to turn on, set as input (or high if configured
    // as open collector) to turn off)
    pWriteVariables->EN_12V_Val = false;
    Power_Write();
    vTaskDelay(pdMS_TO_TICKS(50));

    // Vref Enable
    pWriteVariables->EN_Vref_Val = true;
    Power_Write();
    vTaskDelay(pdMS_TO_TICKS(50));

    /* #1485: no value from before or during standby may be answered as a
     * measurement of the powered board. After the Vref delay, so a result
     * that still lands behind this call was converted with a settled
     * reference; before the powered state is published, so no reader sees
     * POWERED_UP with an old slot still marked as converted. */
    BoardData_AInForgetConverted();

    // Set power state based on actual hardware outcome
    // If we requested external power but couldn't enable it due to low battery,
    // we should be in POWERED_UP_EXT_DOWN state to reflect reality
    if (enableExtPower && pWriteVariables->EN_5_10V_Val) {
        // External power was requested AND successfully enabled
        pData->powerState = POWERED_UP;
    } else {
        // External power was either not requested OR couldn't be enabled
        pData->powerState = POWERED_UP_EXT_DOWN;
    }
    // Don't reset requestedPowerState here - let the state machine handle it
}

void Power_Down(void) {

    /* Warn if SD card operations still in progress — data may be lost */
    if (sd_card_manager_IsBusy()) {
        LOG_E("[POWER] Power_Down with SD busy - potential data loss");
    }

    /* Disable external power rails */
    pWriteVariables->EN_5_10V_Val = false;   /* 5V/10V off */
    pWriteVariables->EN_12V_Val = true;      /* 12V off (inverted logic) */
    pWriteVariables->EN_Vref_Val = false;    /* ADC reference off */
    
    /* 3.3V rail handling - special case
     * Setting to false triggers HiZ mode in Power_Write()
     * This allows pulldown resistor to control the rail
     * Also enables button-based power control
     */
    pWriteVariables->EN_3_3V_Val = false;
    Power_Write();  /* Executes HiZ transition */

    pData->powerState = STANDBY;
    /* #1481: publish the clear and the completion count as ONE step. Two
     * plain stores leave a gap a priority-7 USB waiter can be time-sliced
     * into (audit r3): it would read NO_CHANGE with the count not yet
     * advanced, i.e. CANCELLED, for a down that ran. The waiter reads both
     * under its own critical section, so it sees neither or both. Power_Down()
     * runs only on the power task (the STANDBY handler in Power_Tasks), never
     * from an ISR or inside another critical section.
     *
     * Ordering: taskENTER/EXIT_CRITICAL are out-of-line calls into
     * FreeRTOS_tasks.c, so with LTO off the compiler cannot move these stores
     * across them (1); and both objects are volatile, so the two stores keep
     * their order regardless (2). If LTO is ever enabled, re-check (1); (2)
     * alone still orders the two stores. */
    taskENTER_CRITICAL();
    pData->requestedPowerState = NO_CHANGE;
    sPowerDownCount++;
    taskEXIT_CRITICAL();
}

uint32_t Power_DownCount(void) {
    return sPowerDownCount;
}

/*
 * Update power status from GPIO and ADC (no I2C)
 *
 * Replaces I2C polling with:
 *   - USB VBUS detection for external power (pgStat equivalent)
 *   - ADC battery voltage for vsysStat equivalent
 *   - BATT_MAN_STAT GPIO for charging status
 *
 * This eliminates I2C bus hang risk during normal operation.
 * The previous I2C polling (~70 reads/sec on USB power) caused intermittent
 * hangs in PowerAndUITask, leading to LED unresponsiveness (issue #172).
 *
 * Future: Issue #173 tracks adding interrupt-driven I2C for scenarios that
 * require BQ24297 register access (config changes, detailed diagnostics).
 */
/* ⛔ #1092 r4b: pgStat ALONE, from the USB PHY, with NOTHING ELSE ON THE PATH.
 *
 * This exists because the shutdown pass needs a fresh VBUS reading and must not
 * be preceded by an unbounded transaction. Power_UpdateStatusFromGPIO() -- which
 * r4 originally called here -- is NOT safe for that: it also runs
 * Power_UpdateChgPct() and BQ24297_Read_I2C(REG08), and that read takes the I2C
 * mutex with portMAX_DELAY (BQ24297.c:459) before a blocking Harmony transfer.
 * Two unbounded waits. A held-low SCL5, or any task holding that mutex, would
 * hang Power_Down() with the rails and the MCU self-hold still on.
 *
 * ⛔ r4's comment claimed this path was "one PHY read, no I2C". That was FALSE
 * and I wrote it without reading the callee -- the register names were right
 * there in the function I was citing. A claim about what a function does is a
 * claim about its CALLEES, and the cost of checking was one grep.
 *
 * Kept as the single derivation of pgStat rather than duplicated at the two
 * call sites, so a threshold change cannot reach one and miss the other. */
static void Power_RefreshVbusFromPhy(void) {
    pData->BQ24297Data.status.pgStat = Power_IsVbusPresentFresh();
}

/* ⛔ #1092 r6: THE ONE DERIVATION OF "IS VBUS PRESENT", and deliberately
 * SIDE-EFFECT FREE so a caller can ask without mutating the power cache.
 *
 * Public because the LATCH DECISION BELONGS AT THE MOMENT OF THE PRESS, not on
 * some later pass. r4b re-armed the suppression latch on the first STANDBY pass
 * that OBSERVED VBUS absent, and r5 found that nothing guarantees such a pass
 * exists: a battery-only long-press held while USB is plugged in means every
 * pass from then on sees VBUS, so the latch set by the press is never cleared
 * and the board sits in STANDBY. Keying on an observation that may never occur
 * cannot be made robust by ordering it better.
 *
 * So both posters of DO_POWER_DOWN now set the latch from a FRESH read taken
 * WHEN THE POWER-OFF IS REQUESTED: latch = "was VBUS present at that moment?".
 * Every case falls out of that one rule:
 *   - USB present at press  -> latched -> the shutdown sticks (#1084);
 *   - battery-only press    -> not latched -> a later plug-in auto-promotes
 *                              (#454), with no re-arm pass required;
 *   - stale CACHE at press  -> irrelevant, the PHY is read directly (the r2
 *                              residual, fixed at its source rather than
 *                              compensated for);
 *   - VBUS cycled while in  -> the standby re-arm still clears it, which is
 *     STANDBY                 why that re-arm is KEPT as belt and braces.
 *
 * Reads one USB PHY register. No I2C, no mutex, nothing that can block -- which
 * is what makes it safe to call from the button path and is pinned by
 * tests/host/pin_1092_no_blocking_before_powerdown.py. */
bool Power_IsVbusPresentFresh(void) {
    /* Read directly from USB hardware register - more reliable than software events
     * which may not trigger correctly for wall chargers without USB data lines.
     *
     * Use USBHS_VBUS_BELOW_VBUSVALID threshold (~4.0V) instead of USBHS_VBUS_VALID
     * (~4.75V) to handle wall chargers with minor voltage sag. This aligns better
     * with BQ24297's pgStat threshold (3.88V) for external power detection. */
    USBHS_VBUS_LEVEL vbusLevel = PLIB_USBHS_VBUSLevelGet(USBHS_ID_0);
    return (vbusLevel >= USBHS_VBUS_BELOW_VBUSVALID);
}

static void Power_UpdateStatusFromGPIO(void) {
    /* Update battery voltage and charge percentage from ADC */
    Power_UpdateChgPct();

    /* Update external power status from hardware VBUS detection. */
    Power_RefreshVbusFromPhy();
    bool hasExternalPower = pData->BQ24297Data.status.pgStat;

    /* vsysStat — the BQ24297's authoritative low-battery signal (REG08 bit0:
     * 1 = BAT < VSYSMIN 3.0V). #564: read it over I2C; do NOT synthesize it from
     * the PIC ADC battVoltage. battVoltage reads a stale 0 before the ADC samples
     * (cold boot / STANDBY), which made this line force vsysStat=1 → a healthy
     * 3.97V battery looked dead → Power_HasSufficientPower() refused battery-only
     * power-up (USB masked it via pgStat). The BQ correctly reports the real
     * battery. Mutex-protected, cheap; on a read failure keep the last value
     * rather than clobbering with bad data. #564: gate on initComplete — before
     * the BQ driver is configured the read just fails (+ spams the I2C error log)
     * every ~100ms; the memset-0 vsysStat default is the safe "not-low" value
     * until then. */
    if (pData->BQ24297Data.initComplete) {
        uint8_t reg08;
        if (BQ24297_Read_I2C(0x08, &reg08)) {
            pData->BQ24297Data.status.vsysStat = (bool)(reg08 & 0x01);
        }
    }

    /* Read charging status from BATT_MAN_STAT GPIO
     * BQ24297 STAT pin: LOW = charging, HIGH = not charging/complete
     * Map to chgStat: 0=not charging, 1=pre-charge, 2=fast charge, 3=done */
    bool isCharging = !BATT_MAN_STAT_Get();  /* Active low */
    if (isCharging) {
        pData->BQ24297Data.status.chgStat = 2;  /* Fast charging */
    } else if (hasExternalPower && pData->chargePct >= 95.0f) {
        pData->BQ24297Data.status.chgStat = 3;  /* Charge complete */
    } else {
        pData->BQ24297Data.status.chgStat = 0;  /* Not charging */
    }

    /* Update external power source type
     * Without I2C, we can't distinguish USB types, so assume USB 500mA when VBUS present */
    if (hasExternalPower) {
        pData->externalPowerSource = USB_500MA_EXT_POWER;
    } else {
        pData->externalPowerSource = NO_EXT_POWER;
    }
}

/*
 * Rate-limited status update helper
 * Uses GPIO and ADC instead of I2C to avoid bus hang risk
 *
 * @param updateIntervalMs Minimum time between updates (ms)
 * @param lastUpdateTime Pointer to timestamp of last update
 * @return true if update performed, false if rate-limited
 */
static bool Power_UpdateStatusIfNeeded(uint32_t updateIntervalMs, TickType_t* lastUpdateTime) {
    TickType_t currentTime = xTaskGetTickCount();
    if ((currentTime - *lastUpdateTime) >= pdMS_TO_TICKS(updateIntervalMs)) {
        *lastUpdateTime = currentTime;
        Power_UpdateStatusFromGPIO();
        return true;
    }
    return false;
}

/*
 * Check if system has sufficient power to operate
 * Returns true if:
 *   - Battery voltage > 3.0V (vsysStat = 0) OR
 *   - External power present (pgStat = 1)
 */
static bool Power_HasSufficientPower(void) {
    return (!pData->BQ24297Data.status.vsysStat || pData->BQ24297Data.status.pgStat);
}

/*
 * STANDBY State Handler
 * 
 * Responsibilities:
 *   - Process power-up requests from user
 *   - Execute power-down sequence when needed
 *   - Monitor battery and external power
 *   - Update status (faster on USB for button response)
 */
static void Power_HandleStandbyState(void) {
    /* ⛔ #1092 r4: REFRESH VBUS BEFORE ANY LATCH DECISION, because the two
     * things this handler must get right want OPPOSITE answers from a FALSE
     * cached reading:
     *
     *   - a stale FALSE while VBUS is really present must NOT clear a latch a
     *     press just set, or the shutdown is undone (the r2 residual);
     *   - a truthful FALSE must clear it, or a battery press followed by a
     *     quick plug-in strands the board in STANDBY (the r3 regression).
     *
     * Those are indistinguishable from the CACHED pgStat: both read false and
     * then true. So no predicate over the cache can serve both -- the
     * ambiguity is entirely an artifact of reading a stale value, and the fix
     * is to stop reading one.
     *
     * ⛔ THIS MUST BE THE PHY READ ALONE, NOT THE FULL STATUS REFRESH. r4
     * called Power_UpdateStatusFromGPIO() here and that was a HIGH of its own:
     * the shutdown pass runs below, and that helper reaches
     * BQ24297_Read_I2C(REG08), which waits on the I2C mutex with portMAX_DELAY
     * (BQ24297.c:459) and then on a blocking Harmony transfer. Putting either
     * ahead of Power_Down() means a stuck I2C bus leaves the rails and the MCU
     * self-hold ON -- the exact failure this row is about, reintroduced by its
     * own fix. Nothing on the path from here to Power_Down() may block
     * unboundedly; tests/host/pin_1092_no_blocking_before_powerdown.py checks the
     * CALLEES transitively, so renaming a wrapper cannot defeat it. */
    Power_RefreshVbusFromPhy();

    /* #454: Auto-power-up on VBUS-present.  Fires at boot (if USB
     * plugged at power-on) and on VBUS-rising mid-session (cable
     * inserted while device is in STANDBY on battery).  Suppressed
     * after the user explicitly returns to STANDBY in the same VBUS
     * session — only re-arms when VBUS goes away and comes back.
     * Skipped on battery-only (pgStat=0).  */
    /* ⛔ #1092 r4: THE RE-ARM IS EVALUATED ON EVERY STANDBY PASS, not only on
     * passes with no request outstanding. It used to live inside the gate
     * below, and r3's two changes together made that unreachable exactly when
     * it was needed:
     *
     *   battery only, AUTOOn 1, long-press and KEEP HOLDING (the button holds
     *   the MCU up). The shutdown pass runs with DO_POWER_DOWN still pending
     *   -- r3 stopped clearing it in the common handler -- so the gate below
     *   is false and the re-arm never evaluates. USB goes in before the next
     *   ~1 s pass, the button is released, and every later pass sees VBUS. The
     *   latch that the press set unconditionally is therefore never cleared,
     *   and the board sits in STANDBY instead of auto-powering on.
     *
     * The baseline did not have this because it re-armed on the shutdown pass
     * (its request had already been cleared). So the regression came from r3's
     * two fixes INTERACTING, not from either alone -- the deferred clear made
     * the gate false on the one pass the unconditional set depended on.
     *
     * THE PROPERTY, stated so it cannot be re-derived wrongly: a latch set by
     * a press must be cleared by the FIRST observation of VBUS absent,
     * whichever pass makes it. Hoisting the re-arm out of the gate is what
     * makes that true regardless of what request is outstanding.
     *
     * Deliberately NOT gated on autoPowerOnUsb either: if AUTOOn is turned on
     * after the VBUS-absent period, the latch should already be armed. */
    if (!pData->BQ24297Data.status.pgStat) {
        pData->autoPromotedThisVbusSession = false;
    }
    if (pData->autoPowerOnUsb && pData->requestedPowerState == NO_CHANGE) {
        bool vbusPresent = pData->BQ24297Data.status.pgStat;
        if (vbusPresent && !pData->autoPromotedThisVbusSession) {
            /* VBUS present, haven't auto-promoted in this session yet.
             * #1481 audit r5: post only if still nothing is pending, as one
             * step -- a request that won the race keeps its value, and this
             * pass neither logs nor latches (a later pass may promote). */
            bool posted;
            taskENTER_CRITICAL();
            posted = PowerSet_SetIfIdle(&pData->requestedPowerState,
                                        DO_POWER_UP);
            taskEXIT_CRITICAL();
            if (posted) {
                LOG_I("Power: auto-power-up on USB (#454)");
                pData->autoPromotedThisVbusSession = true;
            }
        }
    }

    /* Priority 1: Handle user power-up requests.
     * #1481 audit r5: read the request ONCE and clear only that request when
     * done (compare-and-clear, one critical section). Power_Up() stores
     * powerState as its last statement, so between that store and the clear
     * the SCPI gate sees POWERED_UP with this up pending and accepts a POW 0;
     * an unconditional clear here erased it. */
    const POWER_STATE_REQUEST upReq = pData->requestedPowerState;
    if (upReq == DO_POWER_UP || upReq == DO_POWER_UP_EXT_DOWN) {

        /* Refresh power status from GPIO/ADC before power-up decision.
         *
         * ⚠ #1092 r4b: NOT redundant with the entry refresh, and the r4 comment
         * that said so was wrong twice over. The entry call refreshes pgStat
         * ONLY; this one also updates the battery ADC, reads vsysStat over I2C
         * and derives chgStat -- and Power_HasSufficientPower() below consults
         * vsysStat. The unbounded I2C wait that makes the full refresh unsafe
         * on the shutdown path is acceptable here: this arm is powering UP, so
         * a stuck bus delays a power-up instead of stranding a power-down with
         * the rails on. */
        Power_UpdateStatusFromGPIO();

        if (Power_HasSufficientPower()) {
            // Power up with or without external power based on request
            bool enableExtPower = (upReq == DO_POWER_UP);
            Power_Up(enableExtPower);
            taskENTER_CRITICAL();
            PowerSet_ClearIfSatisfied(&pData->requestedPowerState, upReq);
            taskEXIT_CRITICAL();
            return;
        } else {
            // Insufficient power for power-up request
            LOG_D("Power_UpdateState: Insufficient power - battery < 3.0V and no external power");
            pData->shutdownNotified = false;
            taskENTER_CRITICAL();
            PowerSet_ClearIfSatisfied(&pData->requestedPowerState, upReq);
            taskEXIT_CRITICAL();
        }
    }
    
    /* Execute power-down sequence (one-shot flag)
     * shutdownNotified is set by UI task after LED warning sequence completes
     * This ensures user is notified before shutdown */
    if (pData->shutdownNotified == true) {
        Power_FinishStreamingBeforeRailsOff();
        Power_Down();
        pData->shutdownNotified = false;  /* Clear flag to prevent repeated calls */
        
        /* Exit early on battery to conserve power */
        if (!pData->BQ24297Data.status.pgStat) {
            return;
        }
    }
    
    /* Status update with adaptive rate
     * - 100ms on USB: Better button/command responsiveness
     * - 1000ms on battery: Conserve power
     */
    static TickType_t lastStandbyUpdate = 0;
    uint32_t updateInterval = pData->BQ24297Data.status.pgStat ? 100 : 1000;
    if (Power_UpdateStatusIfNeeded(updateInterval, &lastStandbyUpdate)) {
        Power_Update_Settings();
    }
}

/*
 * POWERED_UP State Handler
 * 
 * All power rails enabled, monitoring for:
 *   - Battery drops below conservation threshold (15%)
 *   - User requests for state changes
 *   - Regular status updates
 */
static void Power_HandlePoweredUpState(void) {
    /* Clear a redundant request (already in this state). #1481: compare and
     * clear as ONE step, so a POW 0 posted between the read and the clear is
     * not erased (the SCPI gate posts under a critical section too). */
    taskENTER_CRITICAL();
    PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP);
    taskEXIT_CRITICAL();
    
    // Rate limit status updates
    static TickType_t lastStatusUpdate = 0;
    if (Power_UpdateStatusIfNeeded(1000, &lastStatusUpdate)) {
        Power_Update_Settings();
    }
    
    bool hasExternalPower = pData->BQ24297Data.status.pgStat;
    
    /* User-requested transition to conservation mode */
    if (pData->requestedPowerState == DO_POWER_UP_EXT_DOWN) {
        pWriteVariables->EN_5_10V_Val = false;
        Power_Write();
        pData->powerState = POWERED_UP_EXT_DOWN;
        /* #1481 audit r5: compare-and-clear -- a POW 0 posted while
         * Power_Write() ran is a newer request, not this one. */
        taskENTER_CRITICAL();
        PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP_EXT_DOWN);
        taskEXIT_CRITICAL();
    }
    /* Automatic transition when battery needs conservation */
    else if (!hasExternalPower) {
        /* Refresh power status from GPIO/ADC before threshold decision */
        Power_UpdateStatusFromGPIO();

        /* Demote to conservation mode on either:
         *   - the BQ's authoritative critical signal (vsysStat = BAT < SYS_MIN),
         *     REGARDLESS of chargePct validity — so a critically low battery is
         *     caught even before the VBATT ADC has sampled (EXT_DOWN then shuts
         *     to STANDBY on the same vsysStat). Without this, the critical path
         *     was unreachable while chargePct was UNKNOWN (Qodo #564). OR
         *   - a VALID chargePct below the conservation threshold. #564: only act
         *     on chargePct once the ADC reading is valid — at cold boot it reads
         *     a stale 0% that must not force a spurious demote/shutdown. */
        if (pData->BQ24297Data.status.vsysStat ||
            (pData->battVoltageValid && pData->chargePct < BATT_EXT_DOWN_TH)) {
            LOG_D("Power_UpdateState: Battery low (vsysStat=%u, %d%%), transitioning to POWERED_UP_EXT_DOWN",
                  pData->BQ24297Data.status.vsysStat, pData->chargePct);
            pWriteVariables->EN_5_10V_Val = false;
            Power_Write();
            pData->powerState = POWERED_UP_EXT_DOWN;
        }
    }
}

/*
 * POWERED_UP_EXT_DOWN State Handler (Conservation Mode)
 * 
 * Core system powered, external rails disabled to save battery
 * Monitoring for:
 *   - Battery recovery (charge > 25% with hysteresis)
 *   - External power connection
 *   - Critical battery level (<5%)
 */
/* Stop a live stream and let its SD log finalise while the rails are still up
 * (SCPI_StopStreamingForPowerDown). Bounded; the power-off goes ahead either
 * way, because on battery it cannot wait indefinitely, but an unfinished
 * close is reported, never silent. */
static void Power_FinishStreamingBeforeRailsOff(void) {
    if (!SCPI_StopStreamingForPowerDown()) {
        /* log_budget: max=8 -- sd_card_manager_GetStateName(): longest is "GETSPACE"/"CURDRIVE" */
        LOG_E("[POWER] SD log not finalised in time (state=%s) - powering off anyway",
              sd_card_manager_GetStateName());
    }
}

/* May the external rails come back on? USB power, or a battery that charged
 * above the threshold plus hysteresis. #1556: never on the percentage while the
 * charger reports the battery under 3.0 V -- with OBDiag 0 the percentage
 * stands still during a stream, and an old one kept this state from reaching
 * its critical check, so the SD log was never closed. */
static bool Power_BatteryRecovered(void) {
    return pData->BQ24297Data.status.pgStat ||
           (!pData->BQ24297Data.status.vsysStat &&
            pData->chargePct >= (BATT_EXT_DOWN_TH + BATT_HYST));
}

static void Power_HandlePoweredUpExtDownState(void) {
    /* #1481: clear a request this state already satisfies, the mirror of the
     * POWERED_UP handler's. Without it a DO_POWER_UP_EXT_DOWN can stay pending
     * here indefinitely -- POWERED_UP's battery demote sets EXT_DOWN without
     * consuming one posted meanwhile -- and the SCPI gate refuses any other
     * up-request while one is pending. Compare and clear as one step, so a
     * POW 0 posted between the read and the clear is not erased. First,
     * before auto-recovery, which leaves this state without consuming it. */
    taskENTER_CRITICAL();
    PowerSet_ClearIfSatisfied(&pData->requestedPowerState,
                              DO_POWER_UP_EXT_DOWN);
    taskEXIT_CRITICAL();

    /* Rate limit status updates - uses GPIO/ADC, no I2C */
    static TickType_t lastExtDownUpdate = 0;
    Power_UpdateStatusIfNeeded(1000, &lastExtDownUpdate);

    bool hasExternalPower = pData->BQ24297Data.status.pgStat;

    /* Check for automatic recovery if auto external power control is enabled */
    if (pData->autoExtPowerEnabled) {
        /* Check recovery conditions (with hysteresis to prevent oscillation) */
        if (Power_BatteryRecovered()) {
            /* Auto-recovery - re-enable external power */
            LOG_D("Auto-recovery: Enabling external power - %s, battery at %d%%",
                  hasExternalPower ? "external power present" : "battery recovered", pData->chargePct);
            pWriteVariables->EN_5_10V_Val = true;
            Power_Write();
            pData->powerState = POWERED_UP;
            return;  /* Exit early after state change */
        }
    }

    /* Handle user power state change requests */
    if (pData->requestedPowerState == DO_POWER_UP) {
        /* Refresh power status from GPIO/ADC before decision */
        Power_UpdateStatusFromGPIO();
        hasExternalPower = pData->BQ24297Data.status.pgStat;

        /* Check recovery conditions (with hysteresis to prevent oscillation) */
        if (Power_BatteryRecovered()) {
            /* Manual recovery - re-enable external power */
            LOG_D("Manual recovery: Enabling external power - %s, battery at %d%%",
                  hasExternalPower ? "external power present" : "battery sufficient", pData->chargePct);
            pWriteVariables->EN_5_10V_Val = true;
            Power_Write();
            pData->powerState = POWERED_UP;
        } else {
            /* Cannot enable external power due to low battery */
            LOG_D("Power_HandlePoweredUpExtDownState: Cannot enable external power - battery at %d%%, needs %u%%",
                  pData->chargePct, (unsigned)(BATT_EXT_DOWN_TH + BATT_HYST));
        }
        /* #1481 audit r5: compare-and-clear -- the GPIO refresh and
         * Power_Write() above can run while a POW 0 is posted; it is a newer
         * request and must survive to Power_UpdateState's down check. */
        taskENTER_CRITICAL();
        PowerSet_ClearIfSatisfied(&pData->requestedPowerState, DO_POWER_UP);
        taskEXIT_CRITICAL();
    }
    /* Critical battery check - must shut down to prevent damage.
     * #564: rely on the BQ24297 vsysStat (REG08, I2C — valid before the ADC
     * powers up) as the authoritative critical signal: it asserts when the
     * battery can no longer hold the system above SYS_MIN (3.0V).  The
     * chargePct (ADC-derived) path is only consulted once the voltage reading
     * has validated, so a stale 0% at cold boot can't force a false shutdown. */
    else if (!hasExternalPower &&
             (pData->BQ24297Data.status.vsysStat ||
              (pData->battVoltageValid && pData->chargePct < BATT_LOW_TH))) {
        LOG_D("Power_UpdateState: Battery critically low (vsysStat=%u, %d%%), transitioning to STANDBY",
              pData->BQ24297Data.status.vsysStat, pData->chargePct);

        /* #1226: this path does not go through Power_Down(), so finish the
         * stream and its SD log here too, while the rails are still up.
         * STANDBY is published FIRST, as the button/SCPI path does before its
         * own call: a START that has not pinned its stop generation yet then
         * fails its entry power check, and one that has is cancelled by the
         * generation bump inside the stop (#1226 audit r2). */
        pData->powerState = STANDBY;
        Power_FinishStreamingBeforeRailsOff();

        /* Explicitly disable all external rails before shutdown */
        pWriteVariables->EN_5_10V_Val = false;
        pWriteVariables->EN_12V_Val = true;     /* Inverted logic - true = off */
        pWriteVariables->EN_Vref_Val = false;
        Power_Write();

        pData->shutdownNotified = false;
        pData->powerState = STANDBY;
    }
}

/*
 * Main Power State Machine
 * 
 * State transitions:
 *   STANDBY -> POWERED_UP: User request with sufficient power
 *   POWERED_UP -> POWERED_UP_EXT_DOWN: Battery < 15% or user request
 *   POWERED_UP_EXT_DOWN -> POWERED_UP: Battery > 25% or external power
 *   POWERED_UP_EXT_DOWN -> STANDBY: Battery < 5% (critical)
 *   Any state -> STANDBY: User power-down request
 */
static void Power_UpdateState(void) {
    static POWER_STATE lastLoggedState = -1;
    /* #334/#637: WiFi's enabled state captured on the way into STANDBY, so
     * we know whether to bring it back up on the way out. */
    static bool sWifiEnabledPreStandby = false;

    /* Monitor 3.3V rail state (debug/diagnostic) */
    static bool last3v3State = false;
    static bool first3v3Check = true;
    bool current3v3State = ReadGpioPinStateLatched(pConfig->EN_3_3V_Ch, pConfig->EN_3_3V_Bit);
    
    if (first3v3Check || (current3v3State != last3v3State)) {
        last3v3State = current3v3State;
        first3v3Check = false;
    }
    
    // Log state changes
    if (pData->powerState != lastLoggedState) {
        LOG_D("Power_UpdateState: State changed from %d to %d", lastLoggedState, pData->powerState);

        /* #334/#637: keep WiFi silent in STANDBY — no beacon, no STA
         * reconnect. Hold the WINC in reset (CHIP_EN/RESET_N low, via the
         * deep-power-down latch) on the way in; on the way out restore it
         * ONLY if it was enabled before standby. wifi_manager_PowerOn()
         * force-sets isEnabled=1, so an unconditional restore would turn
         * WiFi on for a user who had it off; and Deinit (inside PowerOff)
         * clears isEnabled, so the pre-standby value must be captured first.
         * The (POWER_STATE)-1 sentinel skips first-boot: the normal WiFi
         * init path owns the initial power-up, and PowerOff/PowerOn are
         * NULL-guarded no-ops before wifi_manager is initialized anyway. */
        if (lastLoggedState != (POWER_STATE)-1) {
            if (pData->powerState == STANDBY) {
                sWifiEnabledPreStandby = wifi_manager_IsEnabled();
                wifi_manager_PowerOff();
            } else if (lastLoggedState == STANDBY && sWifiEnabledPreStandby) {
                wifi_manager_PowerOn();
            }
        }

        lastLoggedState = pData->powerState;
    }
    
    /* Common handler: Power-down request (works in any state) */
    if (pData->requestedPowerState == DO_POWER_DOWN) {
        pData->powerState = STANDBY;
        /* ⛔ #1092 r3: THE REQUEST IS **NOT** CLEARED HERE. It used to be, and
         * that single line made the STANDBY handler power the board UP instead
         * of executing the power-down it was delegated.
         *
         * NO_CHANGE conflated two states -- "nothing was requested" and "a
         * request was just consumed" -- and only one consumer reads the field
         * that way: Power_HandleStandbyState's auto-promote gate
         * (`autoPowerOnUsb && requestedPowerState == NO_CHANGE`). Clearing here
         * handed that gate the first meaning while the second was true, so with
         * AUTOOn on and VBUS present the same pass took the auto-promote arm,
         * called Power_Up() and `return`ed -- jumping clean over the
         * `shutdownNotified` block that calls Power_Down(). The delegation in
         * the old comment below never happened.
         *
         * Leaving DO_POWER_DOWN pending makes that gate correct again by
         * construction: the request still says what was asked for, so the
         * auto-promote cannot fire in this pass, and Power_Down() clears it at
         * the point it is actually serviced. No new enum value and no new flag
         * -- the third state simply stops existing.
         *
         * This is the pattern the file already states for the power-UP side:
         * "Don't reset requestedPowerState here - let the state machine handle
         * it" (Power_Up). Power_ConsumeRebootRestore's `pending == NO_CHANGE`
         * fallback to powerState is a second place already shaped around this
         * conflation. */
        /* Actual power-down is executed by the STANDBY handler, which clears
         * the request inside Power_Down(). */
    }
    
    /* Delegate to state-specific handlers */
    switch (pData->powerState) {
        case STANDBY:
            Power_HandleStandbyState();
            break;
            
        case POWERED_UP:
            Power_HandlePoweredUpState();
            break;
            
        case POWERED_UP_EXT_DOWN:
            Power_HandlePoweredUpExtDownState();
            break;
            
        default:
            LOG_E("Power_UpdateState: Unknown power state %d", pData->powerState);
            break;
    }

}

static void Power_UpdateChgPct(void) {
    /* Read battery voltage from ADC */
    size_t index = ADC_FindChannelIndex(ADC_CHANNEL_VBATT);
    const AInSample *pAnalogSample = BoardData_Get(
            BOARDDATA_AIN_LATEST,
            index);
    if (NULL != pAnalogSample) {
        float newVoltage = ADC_ConvertToVoltage(pAnalogSample);
        /* Validate reading (ignore noise near 0V).  A reading <=0.1V means the
         * VBATT ADC isn't powered/sampled yet (cold boot) — don't trust it.
         * #564: track validity per-reading — clear it when the reading is
         * invalid/missing so a stale value can't be trusted later (e.g. battery
         * removed). chargePct then reads UNKNOWN, and the critical decision
         * falls back to the BQ vsysStat (authoritative). */
        if (newVoltage > 0.1) {
            pData->battVoltage = newVoltage;
            pData->battVoltageValid = true;
        } else {
            pData->battVoltageValid = false;
        }
    } else {
        pData->battVoltageValid = false;
    }

    /* Convert voltage to percentage using linear approximation
     * Valid range: 3.17V (0%) to 3.868V (100%)
     * Formula: percentage = 142.92 * voltage - 452.93
     *
     * #564: until the VBATT ADC has produced a real reading, battVoltage is a
     * stale 0 — report UNKNOWN, NOT 0%, so no consumer treats it as a dead
     * battery. (The power-up gate uses the BQ's authoritative vsysStat, not this.)
     */
    /* #1485: the map itself is Power_ChargePctFromVoltage, shared with the
     * standby BAT:LEVel? read so the two cannot drift. */
    pData->chargePct = pData->battVoltageValid
        ? Power_ChargePctFromVoltage(pData->battVoltage)
        : BATT_CHARGE_UNKNOWN;
}

static void Power_Update_Settings(void) {
    /* Update power settings based on current status
     *
     * NOTE: External power source is now updated in Power_UpdateStatusFromGPIO()
     * I2C-based BQ24297 calls (AutoSetILim, SetPowerMode) are only done during
     * initial configuration in BQ24297_Config_Settings() to avoid I2C bus hangs.
     *
     * Charging is configured once at startup. The BQ24297 handles charging
     * autonomously based on its hardware configuration.
     */

    /* Nothing to do here anymore - status updates happen in Power_UpdateStatusFromGPIO()
     * and BQ24297 configuration happens once at init */
}


