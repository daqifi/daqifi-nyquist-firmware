/* 
 * File:   PowerApi.h
 * Author: Daniel
 *
 * Created on January 11, 2017, 7:06 PM
 */

#ifndef POWERAPI_H
#define	POWERAPI_H

#include "configuration.h"
#include "definitions.h"
#include "HAL/BQ24297/BQ24297.h"
#include "HAL/Power/PowerStates.h"

#ifdef	__cplusplus
extern "C" {
#endif

/* POWER_STATE and POWER_STATE_REQUEST live in PowerStates.h (#1481), which
 * has no includes, so the host tests can include them. */

 /*! @enum EXT_POWER_SOURCE
 * @brief Enumeration with the possible power source
 */
typedef enum
{      
    /* No power detected. */ 
    NO_EXT_POWER,
    /* Unknown source */         
    UNKNOWN_EXT_POWER,
    /* 2 amp external charger */
    CHARGER_1A_EXT_POWER,
    /* 2 amp external charger */
    CHARGER_2A_EXT_POWER,
    /* 100mA USB power */
    USB_100MA_EXT_POWER,
    /* 500mA USB power */
    USB_500MA_EXT_POWER,
} EXT_POWER_SOURCE;
 
/*! @struct sPowerConfig
 * @brief Power configuration 
 */
typedef struct sPowerConfig{

    GPIO_PORT EN_Vref_Ch;
    GPIO_PIN EN_Vref_Bit;
    GPIO_PORT EN_3_3V_Ch; 
    GPIO_PIN EN_3_3V_Bit; 
    GPIO_PORT EN_5_10V_Ch; 
    GPIO_PIN EN_5_10V_Bit; 
    GPIO_PORT EN_12V_Ch; 
    GPIO_PIN EN_12V_Bit; 
    GPIO_PORT USB_Dp_Ch; 
    GPIO_PIN USB_Dp_Bit; 
    GPIO_PORT USB_Dn_Ch; 
    GPIO_PIN USB_Dn_Bit;

   tBQ24297Config BQ24297Config;

} tPowerConfig;

/*! @struct sPowerData
 * @brief Power data 
 */
typedef struct sPowerData{

    /* #564: tri-state. BATT_CHARGE_UNKNOWN (-1) until the VBATT ADC produces a
     * valid reading (it reads a stale 0 at cold boot); 0..100 once known. Signed
     * so UNKNOWN is distinguishable from a real 0% — naked `chargePct < THRESH`
     * comparisons must check known-first (chargePct >= 0). volatile: written by
     * app_PowerAndUITask, read cross-task (SCPI battery query, protobuf
     * batt_status) — same treatment as powerState (#410). 16-bit read is atomic
     * on PIC32MZ. */
    volatile int16_t chargePct;
    /* volatile: written by app_PowerAndUITask (pri 7), read across loop
     * iterations by app_WifiTask (pri 2) and app_SDCardTask (pri 5).
     * Function-call compiler-barriers in those loops currently force
     * re-loads each iteration at -O3, so this is defense-in-depth
     * against future inlining or refactoring. See #410. */
    volatile POWER_STATE powerState;
    volatile POWER_STATE_REQUEST requestedPowerState;
    EXT_POWER_SOURCE externalPowerSource;

    // Variables below are meant to be updated externally
    bool USBSleep;
    bool battLow;
    bool shutdownNotified;  /* Set by the UI task on a power-down request; releases Power_Down() (#1618: no LED warning first) */
    double battVoltage;
    /* #564: false until the VBATT ADC has produced a real reading (>0.1V).
     * At cold boot the ADC may not be powered/sampled yet, so battVoltage
     * (and the chargePct derived from it) read a stale 0 — which must NOT be
     * treated as a dead battery.  chargePct-based demotions are gated on this;
     * the BQ24297 vsysStat (I2C, valid before the ADC) is the authoritative
     * critical-battery signal until the voltage measurement validates. */
    bool battVoltageValid;
    bool pONBattPresent;
    /* SYSTem:POWer:AUTO:EXTernal: let the state machine re-enable external
     * power from POWERED_UP_EXT_DOWN on USB power or a recovered battery.
     * Runtime-only, never saved to NVM: Power_Init() sets it true on every
     * boot, and a #1071 reboot restore then puts back the value the board
     * had when SYSTem:REboot armed it (#1081 adversarial audit round 1). */
    bool autoExtPowerEnabled;
    /* #454: Auto-transition STANDBY → POWERED_UP whenever VBUS (USB) is
     * present.  Default false (opt-in).  Loaded from NVM at boot
     * (TopLevelSettings.autoPowerOnUsb); persisted via SYST:POW:AUTOOn:SAVE. */
    bool autoPowerOnUsb;
    /* #454 tracking: have we already auto-promoted during the current
     * VBUS session?  Set when we issue the auto DO_POWER_UP request,
     * cleared when VBUS goes away or AUTOOn is re-set (SYSTem:POWer:AUTOOn,
     * :LOAD).  Prevents re-promote after the user manually returns to
     * STANDBY while USB stays plugged in, so the manual power-offs write
     * it: SYSTem:POWer:STATe 0 (SCPI_SetPowerState) sets it
     * unconditionally, and a button long-press (Button_Tasks, UI.c; #1084)
     * sets it only WHEN USB is present and otherwise leaves it untouched,
     * since without USB there is no session to suppress and clearing here
     * would drop a suppression this function's own re-arm already owns.
     * Also set by a #1071 reboot restore, which powers the board up on its
     * own without going through the auto-promote.
     *
     * ⛔ EVERY WRITER OF THIS FIELD WRITES A CONSTANT, and that is load
     * bearing rather than incidental.  The writers, BY NAME because line
     * numbers in these two files do not survive a rebase:
     *
     *   Power_ConsumeRebootRestore()  = true   (#1071 replay)
     *   Power_HandleStandbyState()    = false  (re-arm, VBUS absent)
     *                                 = true   (on issuing the auto promote)
     *   SCPI_SetPowerState()          = true   (STATe 0)
     *   SCPI_SetAutoPowerOnUsb()      = false
     *   SCPI_LoadAutoPowerOnUsb()     = false  (re-arm)
     *   Button_Tasks() (UI.c, #1084)  = true, ONLY when VBUS is present
     *
     * An earlier revision of the button path assigned the cached
     * `BQ24297Data.status.pgStat` directly, which made it the only writer
     * able to produce EITHER value -- and therefore the only one able to
     * drop a suppression another writer had legitimately set.  A stale-false
     * reading cleared it, and the STANDBY pass then auto-promoted the board
     * straight back up, cancelling the very button shutdown #1084 exists to
     * make stick (audit on #1092, blind leg).
     *
     * Clearing belongs to Power_HandleStandbyState()'s re-arm, which reads
     * VBUS in its own fresh context.  A caller working from the cache may
     * DELAY the suppression but must never undo it. */
    bool autoPromotedThisVbusSession;

    tBQ24297Data BQ24297Data;

} tPowerData;

/*! @struct sPowerWriteVars
 * @brief Power write variables 
 */
typedef struct sPowerWriteVars
{
   unsigned char EN_Vref_Val;
   unsigned char EN_3_3V_Val;
   unsigned char EN_5_10V_Val;
   unsigned char EN_12V_Val;
   tBQ24297WriteVars BQ24297WriteVars;
} tPowerWriteVars;

/*! Initialice power 
 * @param[in] pInitConfig Pointer to power configuration
 * @param[in] pInitData   Pointer to power data 
 * @param[in] pInitVars   Pointer to write variables 
 */
 void Power_Init(                                                           
                        tPowerConfig *pInitConfig,                          
                        tPowerData *pInitData,                              
                        tPowerWriteVars *pInitVars); 
 
/*! This function manages the power task
 */
void Power_Tasks( void );

/*! Function to update USB sleep mode
 * @param[in] sleep Boolean to indicate if sleep mode is enable
 */
void Power_USB_Sleep_Update( bool sleep ); 
/*!
 * Writes the state 
 */
void Power_Write( void );

/*! #1071: arm the power-state restore for the boot that follows an imminent
 * RCON_SoftwareReset(). Called for SYSTem:REboot only, not for *RST.
 *
 * Records where the board is headed (a pending power request if there is
 * one, otherwise the current powerState) in a retained-RAM handoff that the
 * next Power_Init() consumes exactly once, replaying the power-up through the
 * normal STANDBY path. A board headed to STANDBY, including one whose
 * DO_POWER_DOWN the power task has not acted on yet, leaves the handoff
 * unarmed. A power-on, brown-out or PICkit reset finds no valid handoff and
 * comes up in STANDBY as it always has -- an MCLR on a bootloader-linked
 * image does NOT reliably: the bootloader's forced-entry check runs an
 * unconditional ~2 s window before the application ever sees the handoff,
 * and MCLR does not clear the SRAM it lives in, so an MCLR inside that
 * window leaves an armed handoff for the application boot that eventually
 * follows to consume (#1081 adversarial audit round 1; see the "Which boots
 * see it" note in PowerApi.c for the citations). The outcome stays bounded
 * to a gated power-up replay, never an unsafe state, and needs physical
 * MCLR/ICSP access inside that narrow window. A firmware update through the
 * USB bootloader does not clear an armed handoff either (see PowerApi.c).
 *
 * An armed handoff also carries the SYSTem:POWer:AUTO:EXTernal setting, so a
 * board restored into POWERED_UP_EXT_DOWN with auto recovery off stays there
 * instead of being promoted to POWERED_UP on its first power-task pass. A
 * reboot that leaves the handoff unarmed comes back with the default, on.
 *
 * Call it with task switching already disabled, immediately before
 * RCON_SoftwareReset() (SCPI_Reset holds a critical section): it takes no
 * lock of its own and ends with a SYNC so its stores are in SRAM first.
 */
void Power_ArmRebootRestore( void );

/*! #1092 r6: is VBUS present RIGHT NOW, read straight from the USB PHY?
 *
 * Side-effect free, and nothing in it can block (one PHY register, no I2C and
 * no mutex), so it is safe on the button path and on the shutdown pass. Use
 * this -- never the CACHED BQ24297Data.status.pgStat -- whenever a decision
 * must reflect VBUS at a particular instant: the cache can be stale in either
 * direction, and a stale FALSE and a truthful FALSE demand opposite actions
 * while being indistinguishable from it.
 */
bool Power_IsVbusPresentFresh( void );

/* #1481: completed power-downs since boot (Power_Down() bumps it, once per
 * completion). Compare two reads for inequality only; it wraps. */
uint32_t Power_DownCount( void );

/* #1618: is the battery low? The charger's VSYS_STAT bit, or a VALID charge
 * reading below the conservation threshold: 15% in POWERED_UP (the
 * POWERED_UP -> POWERED_UP_EXT_DOWN demote's own predicate), and in
 * POWERED_UP_EXT_DOWN the 25% the rails need to come back, so it stays true
 * for as long as low battery keeps them off. The low-battery LED uses the
 * same call. It reads cached status only (no I2C) and does not look at
 * external power: callers that care whether the board is on battery check
 * that themselves. */
bool Power_BatteryIsLow( void );

/*!
 * #1485: a fresh reading of the monitoring channels while in STANDBY.
 * Standby turns the ADC reference off, so no monitor converts there and the
 * snapshot freezes. This asks the power task -- the only writer of the rails
 * -- to turn the reference on, let it settle, scan the monitors once, and turn
 * it off again (about 25 ms). A sample taken in the last second is reused.
 * Waits at most ~1.5 s. Task context only (not an ISR, not the power task).
 * Returns true when a fresh sample is in BOARDDATA_AIN_LATEST; false when the
 * board is not in standby (the powered scan is live there), when a power
 * transition is pending or a stream is still enabled (both end the call at
 * once, before or during the wait), or when the scan or the wait failed.
 */
bool Power_StandbyHealthSample( void );

/*!
 * #1485: the battery percentage for a VBATT reading, by the same linear map
 * the powered path uses (3.17 V = 0 %, 3.868 V = 100 %); -1 for a reading at
 * or below 0.1 V, which means the channel was not sampled. Pure.
 */
int16_t Power_ChargePctFromVoltage( double voltage );


#ifdef	__cplusplus
}
#endif

#endif	/* POWERAPI_H */


