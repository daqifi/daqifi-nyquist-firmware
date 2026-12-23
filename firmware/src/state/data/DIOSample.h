#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

    /**
     * Contains DIO information for a given time
     */
    typedef struct s_DIOSample
    {
        /**
         * The Processor tick count
         */
        uint32_t Timestamp;
        
        /**
         * The mask indicating which ids (i.e. bits) are valid for this sample
         */
        uint16_t Mask;

        /**
         * #1390: the stats epoch (Streaming_StatsEpoch()) this sample was
         * produced in -- see AInPublicSampleList_t.statsEpoch. Sits in what
         * was padding before Values, so the sample does not grow.
         */
        uint8_t statsEpoch;

        /**
         * Storage for the values
         */
        uint32_t Values;
    } DIOSample;

    _Static_assert(sizeof(DIOSample) == 12u,
                   "#1390: statsEpoch must stay in DIOSample's padding");

    /* #1570: the digital-sample queue (DIOSampleList) is retired: a tick's
     * digital sample rides in its analog set (AInSample_DioSlot). */
    
#ifdef __cplusplus
}
#endif
