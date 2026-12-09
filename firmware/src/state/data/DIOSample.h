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

    /**
     * Historical wrapper retained as a type name for encoder/BoardData
     * compatibility. The internals are dead — samples flow through a
     * static FreeRTOS queue in DIOSample.c. `_unused` exists because
     * empty structs are not portable C.
     */
    typedef struct s_DIOSampleList
    {
        uint8_t _unused;
    } DIOSampleList;

    /**
    * Initializes the list
    * @param list The list to initialize
    * @param maxSize The maximum number of items in the list
    * @param dropOnOverFlow Set true to drop the first element when adding to a full list (false to error out)
    */
    void DIOSampleList_Initialize(DIOSampleList* list, size_t maxSize, bool dropOnOverflow);

    /**
     * Destroys the list
     * @param list The list to destroy
     */
    void DIOSampleList_Destroy(DIOSampleList* list);

    /**
     * Adds data to the back of the list
     * @param list The list to add to
     * @param data The sample to add
     * @return True on success, false on failure
     */
    bool DIOSampleList_PushBack(DIOSampleList* list, const DIOSample* data);

    /**
     * Removes and returns the first item in the list
     * @param list The list to modify
     * @param data [out] Storage for the returned data
     * @return True on success, false on failure
     */
    bool DIOSampleList_PopFront(DIOSampleList* list, DIOSample* data);
    bool DIOSampleList_PeekFront(DIOSampleList* list, DIOSample* data);

    /**
     * Gets the number of items currently in the list
     * @param list The list to query
     * @return The current size of the list
     */
    size_t DIOSampleList_Size(DIOSampleList* list);
    
    /**
     * Indicates whether there is data in the list
     * @param list The list to check
     * @return True if the list is empty, false otherwise
     */
    bool DIOSampleList_IsEmpty(DIOSampleList* list);
    
#ifdef __cplusplus
}
#endif
