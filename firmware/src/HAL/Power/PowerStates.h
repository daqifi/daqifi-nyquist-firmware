#ifndef POWER_STATES_H
#define POWER_STATES_H

/* The power state and request enums, moved verbatim out of PowerApi.h
 * (#1481) so a header with no Harmony includes can name them: PowerSetGate.h
 * and the host tests include this file alone. */

#ifdef __cplusplus
extern "C" {
#endif

/*! @enum POWER_STATE
 * @brief Enumeration with the possible power states 
 */
typedef enum
 {  
    /* Standby/Off state - MCU on if USB powered, off if battery powered */
    STANDBY = 0,
    /* Board fully powered. Monitor for any changes/faults */ 
    POWERED_UP,
    /* Board partially powered. External power disabled (low battery mode) */         
    POWERED_UP_EXT_DOWN,
 } POWER_STATE;
 
 /*! @enum POWER_STATE_REQUEST
 * @brief Enumeration with the possible power states request
 */
typedef enum
{      
    /* No change.  This is the default status which allows power task to handle board power state.*/
    NO_CHANGE,
    /* Board fully powered. */ 
    DO_POWER_UP,
    /* Board partially powered. External power disabled. */         
    DO_POWER_UP_EXT_DOWN,
    /* Power down. */
    DO_POWER_DOWN
} POWER_STATE_REQUEST;

#ifdef __cplusplus
}
#endif

#endif /* POWER_STATES_H */
