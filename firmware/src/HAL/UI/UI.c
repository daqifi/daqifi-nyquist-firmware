/* ************************************************************************** */
/** UI.c

  @Company
    DAQifi

  @File Name
    UI.c

  @Summary
    This file contains user interface (LED and button) handling functions.
 */
/* ************************************************************************** */

#include "UI.h"
#include "LedPattern.h"
#include <string.h>  /* memset (#409 retained-RAM defensive init) */
#include "state/runtime/StreamingRuntimeConfig.h"

#define UI_TASK_CALLING_PRD 100 //  100ms
//!  Multiply by clock divider due to the slower clock frequency when "off"
//!  This multiplier value is the square of SYS_CLK_DIV_PWR_SAVE
#define UI_POWER_ON_TASK_CALLING_PRD (UI_TASK_CALLING_PRD * 4)      
 //!  ~1 second (+250 ms are required for power on sequence)                                                                   
#define BUTTON_POWER_ON_TH (1000/UI_POWER_ON_TASK_CALLING_PRD)  
#define BUTTON_POWER_OFF_TH (1000/UI_TASK_CALLING_PRD)  //  ~1 second
//! Identify pattern: LEDs flash for this long, then stay off for as long
#define IDENTIFY_HALF_PERIOD_MS 1000

//! Pointer to the data structure where the UI configuration parameters
// will be stored
static tUIConfig *gpConfig;
//! Pointer to the data structure where the UI read variables will be stored
static tUIReadVars *gpReadVariables;
//! Pointer to the data structure where the UI Power Data will be stored
static tPowerData *gpPowerData;
//! Set by SCPI (SYSTem:IDENtify), read by LED_Tasks. A single aligned byte,
// written by one task and read by another, so no lock is needed.
static volatile bool gIdentifyActive = false;

void UI_SetIdentify(bool enable)
{
    gIdentifyActive = enable;
}

bool UI_GetIdentify(void)
{
    return gIdentifyActive;
}

/*! Drives the identify pattern on both LEDs. The flash toggles once per
 * LED_Tasks call (~100 ms), i.e. ~5 flashes in the 1 s on-phase; the phase
 * itself is timed from the tick count so a slow Power_Tasks pass cannot
 * stretch it.
 * @param[in] restart true on the first call after identify was turned on
 */
static void LED_IdentifyTasks(bool restart)
{
    static TickType_t startTick = 0;
    static bool flashOn = false;
    TickType_t elapsed;

    if (restart) {
        startTick = xTaskGetTickCount();
        flashOn = false;
    }
    elapsed = xTaskGetTickCount() - startTick;
    if ((elapsed / pdMS_TO_TICKS(IDENTIFY_HALF_PERIOD_MS)) % 2 == 0) {
        flashOn = !flashOn;
    } else {
        flashOn = false;
    }
    GPIO_PinWrite(gpConfig->LED1_Pin, flashOn);
    GPIO_PinWrite(gpConfig->LED2_Pin, flashOn);
}

void UI_Init(
                tUIConfig *pConfigInit,
                tUIReadVars *pReadVarsInit,
                tPowerData *pPowerDataInit )
{
    gpConfig = pConfigInit;
    gpReadVariables = pReadVarsInit;
    gpPowerData = pPowerDataInit;

    /* Defensive zero of the UI read-vars struct (LED1/LED2/button bools).
     * Lives in retained RAM; without this, button state could be
     * misread immediately at boot before the first GPIO read. See #409. */
    memset(pReadVarsInit, 0, sizeof(*pReadVarsInit));
}

void Button_Tasks( void )
{
    // Number of times the function has consecutively detected a button press
    static uint16_t buttonPressCount = 0;   
    // One shot variable to ensure only action is performed if the user 
    // holds the button for a long period of time
    static bool oneShot = false;    
    
    gpReadVariables->button = GPIO_PinRead(gpConfig->button_Pin);
    
    if(gpReadVariables->button)
    {
        buttonPressCount++;
        switch(gpPowerData->powerState){
            case STANDBY:
                if((buttonPressCount > BUTTON_POWER_ON_TH) && !oneShot)
                {
                    // Signal board to power up
                    gpPowerData->requestedPowerState = DO_POWER_UP;
                    oneShot = true;
                }
                break;
                
            case POWERED_UP:
            case POWERED_UP_EXT_DOWN:
                if((buttonPressCount > BUTTON_POWER_OFF_TH) && !oneShot)
                {
                    // User requested power down.  Allow board to turn 
                    // off without LED indication.
                    gpPowerData->shutdownNotified = true;   
                    // Signal board to power off
                    gpPowerData->requestedPowerState = DO_POWER_DOWN;
                    // #454/#1084: with USB present, latch the per-VBUS-session
                    // auto-promote suppression, as SYSTem:POWer:STATe 0 does,
                    // so with AUTOOn on the STANDBY pass that runs this
                    // power-down does not promote the board straight back up.
                    //
                    // ⛔ SET ONLY, NEVER CLEAR. An earlier revision of this
                    // assigned pgStat directly:
                    //
                    //   autoPromotedThisVbusSession = BQ24297Data.status.pgStat;
                    //
                    // which also WRITES FALSE on a stale-false reading, and
                    // that clear cancels the very shutdown this fix exists to
                    // make stick (audit on #1092, blind leg, INTRODUCED):
                    //
                    //   boot on USB      -> auto-promote sets the latch true
                    //   unplug           -> still POWERED_UP, so nothing clears
                    //                       it, but cached pgStat goes false
                    //   USB back during  -> this site wrote FALSE from the
                    //   the ~1.1 s hold     stale reading, dropping a valid
                    //                       suppression
                    //   Power_Tasks      -> refreshes pgStat true, consumes
                    //                       DO_POWER_DOWN -> STANDBY
                    //   next pass        -> vbusPresent && !latch -> AUTO-PROMOTE
                    //
                    // i.e. the user held the button with USB connected and the
                    // board came back up: #1084's own symptom, reached through
                    // the cache instead of through the missing latch. A
                    // previous revision of this comment called that window
                    // acceptable ("that plug-in then counts as a new
                    // session"); it is not, because the cost is the shutdown.
                    //
                    // Clearing is NOT this path's job and never needed to be.
                    // Power_HandleStandbyState() owns the VBUS-session
                    // lifecycle and re-arms on any STANDBY pass without VBUS
                    // (PowerApi.c, "VBUS gone -- re-arm auto-promote for next
                    // plug-in"), reading pgStat in its own fresh context. So a
                    // genuine battery-only press leaves the latch alone here,
                    // that pass clears it, and a later plug-in still
                    // auto-promotes -- the round-1 battery-only gap stays
                    // closed without this site deciding anything.
                    //
                    // This also makes it the only writer of this latch that
                    // writes a CONSTANT, like every other one (PowerApi.c,
                    // SCPIInterface.c): a stale cache can now delay the
                    // suppression, never undo it.
                    /* ⛔ #1092 r3: SET UNCONDITIONALLY. This was gated on
                     * the cached pgStat, which left the r2 residual: a
                     * stale-FALSE reading at press time means the latch is not
                     * set, Power_Tasks then refreshes pgStat to true, and the
                     * next STANDBY pass auto-promotes the board back up --
                     * #1084's own symptom, reached through the cache rather
                     * than through a missing fix.
                     *
                     * r2 framed that as unfixable from here ("you cannot set a
                     * latch you do not know you need"). You can: set it
                     * ALWAYS, because the two errors are not symmetric.
                     * ⛔ #1092 r6: DECIDED HERE, FROM A FRESH PHY READ, rather
                     * than set unconditionally and corrected later.
                     *
                     * r2 set it only `if (pgStat)` -- the CACHED reading -- and
                     * a stale FALSE then let the next pass undo the shutdown.
                     * r3/r4b set it unconditionally and leaned on
                     * Power_HandleStandbyState re-arming on the first STANDBY
                     * pass that OBSERVED VBUS absent. r5 found that no such
                     * pass is guaranteed: hold the button on battery, plug USB
                     * in before the handler's next ~1 s pass, release, and
                     * every pass from then on sees VBUS -- so the latch is
                     * never cleared and the board sits in STANDBY. A rule
                     * keyed on an observation that may never happen cannot be
                     * fixed by ordering it better.
                     *
                     * The press is the moment the user's intent exists, so the
                     * question is answered at the press: latch = "is VBUS
                     * present RIGHT NOW". Battery-only presses set nothing, so
                     * a later plug-in auto-promotes (#454) with no re-arm pass
                     * required; a press with USB present latches, which is
                     * #1084. Power_IsVbusPresentFresh() reads the PHY directly,
                     * so the cache cannot be stale in either direction -- r2's
                     * residual is gone at its source instead of compensated
                     * for. The standby re-arm is KEPT, and is now belt and
                     * braces for the one case this cannot see: VBUS cycled
                     * while already in STANDBY.
                     *
                     * Still never a CLEAR of a latch someone else set: the only
                     * way this writes false is VBUS genuinely absent at the
                     * press, and a press on battery is exactly when no
                     * suppression is wanted. */
                    gpPowerData->autoPromotedThisVbusSession =
                            Power_IsVbusPresentFresh();
                    oneShot = true;
                }
                break;
            default:
                break;
        }
    }
    else
    {
        buttonPressCount = 0;
        oneShot = false;
    }   
}

void LED_Tasks(bool streamingFlag)
{
    static uint16_t sequenceNum = 0;
    static int8_t currentPattern = 0;
    static int8_t repeatSeq = 0;
    static int8_t repeatSeqNum = 0;
    // If we've gotten in this function, the period is at least 1
    static uint32_t periodCount = 1;    
    static bool errorDisplayPending = false;
    static bool begunErrorDisplay = false;
    static bool wasIdentifying = false;
    
    volatile bool pluggedIn = false;
    volatile bool poweredOn = false;
    volatile bool charging = false;
    volatile bool streaming = false;
    volatile bool battLow = false;
    volatile bool genError = false;
    // Lowest allowable period is 1
    uint32_t period = 1;                
    
    
    // Assign nicer variable names to make the code below more readable
    pluggedIn = gpPowerData->BQ24297Data.status.pgStat;
       
    poweredOn = (gpPowerData->powerState == POWERED_UP ||                    
                 gpPowerData->powerState == POWERED_UP_EXT_DOWN);

    charging = ((gpPowerData->BQ24297Data.status.chgStat == CHG_STAT_PRECHARGE)
            || (gpPowerData->BQ24297Data.status.chgStat == CHG_STAT_FASTCHARGE));

    streaming = streamingFlag;
    
    // #1618: the power manager's own low-battery predicate, not VSYS_STAT
    // alone (see Power_BatteryIsLow). Only the on-battery rows use it.
    battLow = Power_BatteryIsLow();

    genError = false;
    
    // Code below tests currentPattern to make sure another sequence is not
    // currently running (like a mutex).
    // 0 means no sequence is executing.  A number above 0 means that array 
    // number is executing.
    
    // If we are directed to power down, turn off LEDs
    if(gpPowerData->requestedPowerState == DO_POWER_DOWN){
        // Reset and take over any other sequence
        repeatSeq = 0;
        repeatSeqNum = 0;
        sequenceNum = 0;
        currentPattern = 0; 
        // Release the power task to run Power_Down() now, with no LED
        // warning first. That is deliberate (#1618): the only posters are the
        // button, which sets this itself, and SYSTem:POWer:STATe 0, which the
        // host asked for and which waits a bounded 2 s for the power-down.
        // The battery shutdown that nobody asks for does not come through
        // here: POWERED_UP_EXT_DOWN goes straight to STANDBY at 5%, and the
        // low-battery pattern (10/11, from 15%) is its warning. That warning
        // is only as early as the charge reading: with a frozen reading
        // (OBDiag 0 while streaming) VSYS_STAT alone raises it, a few seconds
        // before the shutdown.
        gpPowerData->shutdownNotified = true;
    }
    // If we are directed to power up, turn on LED
    else if(gpPowerData->requestedPowerState == DO_POWER_UP){
        repeatSeq = 0;
        repeatSeqNum = 0;
        sequenceNum = 0;
        currentPattern = 4; // Take over any other sequence and turn on power LED
    }
    else
    {
        // #1618: one pure function picks the pattern (LedPattern.h, host
        // tested over every input). A running sequence still finishes before
        // a new pattern starts; a state with no pattern ends it at once.
        const int8_t wanted = LED_SelectPattern(pluggedIn, poweredOn,
                                                charging, streaming, battLow);
        if (wanted == LED_PATTERN_NONE) {
            currentPattern = 0;
        } else if (LED_PatternTakesOver(wanted, currentPattern)) {
            // A low-battery warning starts at once, from its first step.
            repeatSeq = 0;
            repeatSeqNum = 0;
            sequenceNum = 0;
            currentPattern = wanted;
        } else if (currentPattern == 0) {
            currentPattern = wanted;
        }
    }
    
    // If we have an error, we want to allow the sequence to complete at 
    // least once, then repeat with the error at the end
    // Only generate an error if plugged in/powered on
    if(genError && !errorDisplayPending && (pluggedIn || poweredOn))    
    {
        repeatSeq++;
        errorDisplayPending = true;
        begunErrorDisplay = false;
    }
    // If we are at the beginning of the sequence and the beginning of the 
    // repeat, display error
    if(begunErrorDisplay || (repeatSeqNum == 0 && sequenceNum==0            
                        && errorDisplayPending))  
    {
        begunErrorDisplay = true;
        
        // Display the error sequence as this is the first repetition of this state
        if(gpConfig->LED1_Ind.period[1])
        {
            // If the error pattern specifies a rate, it is a pattern that
            // should overwrite the current pattern for LED 1
            GPIO_PinWrite(gpConfig->LED1_Pin,                                  
                        gpConfig->LED1_Ind.patterns[1][sequenceNum]);
        }
        else
        {
            // Otherwise keep displaying the current pattern for LED 1
            if(gpConfig->LED1_Ind.period[currentPattern])
            {
                GPIO_PinWrite(gpConfig->LED1_Pin,                                  
                        gpConfig->LED1_Ind.patterns[currentPattern][sequenceNum]);
            }
        }
        
        if(gpConfig->LED2_Ind.period[1])
        {
            // If the error pattern specifies a rate, it is a pattern that should overwrite the current pattern for LED 2
            GPIO_PinWrite(gpConfig->LED2_Pin,                                  
                        gpConfig->LED2_Ind.patterns[1][sequenceNum]);
        }
        else
        {
            // Otherwise keep displaying the current pattern for LED 2
            if(gpConfig->LED2_Ind.period[currentPattern])
            {
                GPIO_PinWrite(gpConfig->LED2_Pin,                                  
                        gpConfig->LED2_Ind.patterns[currentPattern][sequenceNum]);
            }
        }
        
    }
    else
    {
        // Otherwise display the states as normal
        if(gpConfig->LED1_Ind.period[currentPattern])
        {
            GPIO_PinWrite(gpConfig->LED1_Pin,                                      
                    gpConfig->LED1_Ind.patterns[currentPattern][sequenceNum]);
        }
        if(gpConfig->LED2_Ind.period[currentPattern])
        {
            GPIO_PinWrite(gpConfig->LED2_Pin,                                      
                    gpConfig->LED2_Ind.patterns[currentPattern][sequenceNum]);
        }
    }

    period = gpConfig->LED1_Ind.period[currentPattern];
    if(gpConfig->LED2_Ind.period[currentPattern] > period)
    {
        period = gpConfig->LED2_Ind.period[currentPattern];
    }

    // Identify overrides whatever the state machine above just wrote; the
    // state machine keeps running underneath so the normal pattern resumes
    // when identify is turned off.
    if (gIdentifyActive) {
        LED_IdentifyTasks(!wasIdentifying);
        wasIdentifying = true;
    } else {
        wasIdentifying = false;
    }

    // Update global LED values
    gpReadVariables->LED1 = GPIO_PinRead(gpConfig->LED1_Pin);
    gpReadVariables->LED2 = GPIO_PinRead(gpConfig->LED2_Pin);
    
    // If we've waited the defined period time, execute sequence otherwise
    //exit and wait longer
    // >= rather than ==: rows have different periods since #1618 (row 3 is 4),
    // so a pattern change can leave periodCount above the new period. With ==
    // the count would then never match again and the LEDs would stop
    // advancing until it wrapped.
    if(periodCount >= period){
        periodCount = 1; // Reset period count to 1
        // If we are currently in a sequence, increase the sequence number
        // if we are beyond the maximum sequence number, reset the sequence
        // If sequence number has incremented past maximum, wrap back around
        if (sequenceNum == MAX_SEQ_NUM-1)  
        {
            sequenceNum = 0;
            repeatSeqNum++;     // Increase the repeatSeqNum value to show how many times we've displayed the sequence
            if (begunErrorDisplay)  // If we haven't displayed the error, don't reset the pending flags
            {
                errorDisplayPending = false;     
                begunErrorDisplay = false;
            }
        }
        else
        {
            sequenceNum ++;     // Increase sequence number to advance to the next display values
        }

        // If we've reached the required number of repetitions, reset all values
        if(repeatSeqNum > repeatSeq+1){
            repeatSeq = 0;
            repeatSeqNum = 0;
            sequenceNum = 0;
            currentPattern = 0;
        }
    }
    else
    {
        periodCount++;   // Increment period count if we are waiting
    }
}
