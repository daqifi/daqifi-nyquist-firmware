#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "Util/ArrayWrapper.h"
#include "../board/AInConfig.h"
#ifdef __cplusplus
extern "C" {
#endif

    /**
     * State machine states for analog input task processing
     */
    typedef enum e_AInTaskState {
        AINTASK_INITIALIZING,
        AINTASK_IDLE,
        AINTASK_CONVSTART,
        AINTASK_BUSY,
        AINTASK_CONVCOMPLETE,
        AINTASK_DISABLED
    } AInTaskState_t;

    typedef struct s_AInModData {
        AInTaskState_t AInTaskState;
    } AInModData;

    // Define a storage class for analog input data
    ARRAYWRAPPERDEF(AInModDataArray, AInModData, MAX_AIN_MOD);

    /**
     * Contains a single analog input sample with timestamp and value.
     * Used internally by BoardData for per-channel latest values.
     * NOT used inside the streaming sample pool (see AInPublicSampleList_t).
     */
    typedef struct s_AInSample {
        /**
         * The Processor tick count
         */
        uint32_t Timestamp;

        /**
         * The channel that generated this sample
         */
        uint8_t Channel;

        /**
         * The value of the channel
         */
        uint32_t Value;
    } AInSample;

    /**
     * Channel mapping: built at stream start, maps packed indices to
     * board config channel IDs and array indices.
     *
     * Stored globally in streaming.c, used by ISR and all encoders.
     */
    typedef struct {
        uint8_t count;                                    /**< Number of enabled public channels */
        uint8_t channelIds[MAX_AIN_PUBLIC_CHANNELS];      /**< Packed index -> DaqifiAdcChannelId */
        uint8_t configIndices[MAX_AIN_PUBLIC_CHANNELS];   /**< Packed index -> board config array index */
        /**
         * #541: packed-index bitmask of MC12bADC Type 1 (dedicated-module)
         * channels.  These are read directly from the ADC result register
         * (per-input ARDY gate) by the deferred streaming task instead of
         * through the BOARDDATA_AIN_LATEST cache — fresh-per-tick by
         * construction, independent of the shared-scan EOS interrupt.
         * uint16_t is sufficient: MAX_AIN_PUBLIC_CHANNELS == 16.
         */
        uint16_t t1DirectMask;
        /** Packed index -> ADCHS hardware channel number; valid only where
         *  the corresponding t1DirectMask bit is set. */
        uint8_t hwChannelIds[MAX_AIN_PUBLIC_CHANNELS];
    } AInChannelMapping;

    /**
     * Compact streaming sample: shared timestamp + packed channel values.
     *
     * Runtime-sized via flexible array member. Each sample is
     * (8 + channelCount * 4) bytes. At stream start, the pool element
     * stride is computed from the number of enabled public channels.
     *
     * Size comparison (16 channels):
     *   Old: 208 bytes (16 × 12-byte AInSample + 16 bools)
     *   New:  72 bytes (8-byte header + 16 × 4-byte values)
     *
     * Size at low channel counts:
     *   1ch: 12 bytes | 4ch: 24 bytes | 8ch: 40 bytes
     */
    typedef struct {
        uint32_t Timestamp;        /**< Shared timestamp for all channels in this sample */
        uint16_t validMask;        /**< Bitmask: bit j = Values[j] is valid */
        uint8_t  channelCount;     /**< Number of Values[] entries (= mapping.count, <= MAX_AIN_PUBLIC_CHANNELS) */
        /** #1390: the stats epoch (Streaming_StatsEpoch()) this sample was
         *  produced in. A sample queued before a SYSTem:STReam:STATS:CLEar
         *  belongs to the cleared stats, so it is neither added to the new
         *  TotalSamplesStreamed nor counted in StopDiscardedSamples. Takes
         *  half of what was a uint16_t channelCount, so the header stays
         *  8 bytes and no pool element grows. */
        uint8_t  statsEpoch;
        /** Packed channel values [0..channelCount-1]. In a session with the
         *  digital port enabled, Values[channelCount] is one more slot: the
         *  tick's digital sample (#1570, AInSample_DioSlot). */
        uint32_t Values[];
    } AInPublicSampleList_t;

    /* #1390: the 8-byte header is assumed by the pool stride
     * (AInSampleList_ElementSize) and documented above; pin it. */
    _Static_assert(sizeof(AInPublicSampleList_t) == 8u,
                   "AInPublicSampleList_t header must stay 8 bytes");
    _Static_assert(MAX_AIN_PUBLIC_CHANNELS <= 255,
                   "channelCount is a uint8_t");

    /**
     * Compute the per-element byte size for a given channel count.
     * Used by pool partitioning and allocation.
     */
    static inline size_t AInSampleList_ElementSize(uint8_t channelCount) {
        return sizeof(AInPublicSampleList_t) + (size_t)channelCount * sizeof(uint32_t);
    }

    /**
     * #1570: the pool stride for a streaming session. A session with the
     * digital port enabled carries each tick's digital sample INSIDE the
     * tick's set, in one slot after the analog values, so the two can never be
     * paired wrongly or lost separately. At least one slot, as before: a
     * digital-only session (no analog channels) uses the slot it already had.
     */
    static inline size_t AInSampleList_StreamElementSize(uint8_t channelCount,
                                                         bool dioInSet) {
        unsigned slots = (unsigned)channelCount + (dioInSet ? 1u : 0u);
        if (slots == 0u) {
            slots = 1u;
        }
        return sizeof(AInPublicSampleList_t) + (size_t)slots * sizeof(uint32_t);
    }

    /* #1570: the digital sample in its set's slot: pin values in the low 16
     * bits, the valid-pin mask in the high 16 (DIOSample's Mask). The port
     * has 16 pins, so both fit. */
    _Static_assert(MAX_AIN_PUBLIC_CHANNELS + 1u <= 255u,
                   "#1570: the digital slot index must fit channelCount's type");
    static inline uint32_t AInSample_PackDio(uint16_t mask, uint32_t values) {
        return ((uint32_t)mask << 16) | (values & 0xFFFFu);
    }
    static inline uint16_t AInSample_DioMask(uint32_t slot) {
        return (uint16_t)(slot >> 16);
    }
    static inline uint32_t AInSample_DioValues(uint32_t slot) {
        return slot & 0xFFFFu;
    }
    /** The digital slot of a set from a session with the digital port on
     *  (only then is the slot allocated: AInSampleList_StreamElementSize). */
    static inline uint32_t* AInSample_DioSlot(AInPublicSampleList_t* set) {
        return &set->Values[set->channelCount];
    }

    /**
     * #1727: a sample queue item is the slot's INDEX in the pool, not a
     * pointer, and the queue's storage is carved in the streaming pool next to
     * the slots and their free list (StreamingBufferPool_GetSamplePool). So a
     * slot costs its element, its free-list index and its queue item, and no
     * heap. MAX_AIN_SAMPLE_COUNT must stay below the item type's range.
     */
    typedef uint16_t AInSampleQueueItem_t;

    /** #1727: the pool bytes one sample slot costs, for every layout calculation. */
    static inline size_t AInSampleList_SlotBytes(size_t elementSize) {
        return elementSize + sizeof(int16_t) + sizeof(AInSampleQueueItem_t);
    }

    // Define a storage class for analog input channels

    /**
     * Default sample pool depth.
     * Used when no runtime override is configured (MemoryConfig.samplePoolCount = 0).
     *
     * Memory per sample depends on enabled channel count
     * (AInSampleList_SlotBytes; #1727 added the 2-byte queue item):
     *   1ch: 16 bytes (12 data + 2 nextFree + 2 queue item)
     *   8ch: 44 bytes (40 data + 2 nextFree + 2 queue item)
     *  16ch: 76 bytes (72 data + 2 nextFree + 2 queue item)
     *
     * Default 1100 @ 16ch = ~81 KB (was 231 KB before compact pool).
     * At 1ch, same 194KB pool yields ~14,000 samples.
     */
#define DEFAULT_AIN_SAMPLE_COUNT 1100
#define MIN_AIN_SAMPLE_COUNT     100
#define MAX_AIN_SAMPLE_COUNT     10000
    _Static_assert(MAX_AIN_SAMPLE_COUNT <= 32767,
                   "#1727: slot indices are int16_t in the free list and uint16_t in the queue");
    ARRAYWRAPPERDEF(AInSampleArray, AInSample, MAX_AIN_CHANNEL);

    /**
     * @brief Initializes the Analog Input Sample List queue.
     *
     * This function initializes the queue with a maximum size.
     *
     * @param maxSize Maximum number of items the queue can hold.
     */
    void AInSampleList_Initialize(size_t maxSize, bool dropOnOverflow);

    /**
     * @brief Initializes using externally-provided pool memory.
     *
     * Like AInSampleList_Initialize but uses caller-provided memory for
     * the sample pool, the free list AND the queue's storage (#1727), all from
     * StreamingBufferPool. The queue is (re)created statically over queueMem,
     * so this path uses no heap.
     *
     * @param poolMem       Pre-allocated byte array for sample pool
     * @param freeMem       Pre-allocated array of int16_t[maxSize]
     * @param queueMem      Pre-allocated array of AInSampleQueueItem_t[maxSize]
     * @param maxSize       Number of samples the arrays can hold
     * @param elementSize   Bytes per sample element (from AInSampleList_ElementSize)
     */
    void AInSampleList_InitializeExternal(void* poolMem, int16_t* freeMem,
                                           AInSampleQueueItem_t* queueMem,
                                           size_t maxSize, size_t elementSize);

    /**
     * @brief Destroys the Analog Input Sample List queue.
     * 
     * This function frees all items in the queue and deletes the queue.
     */
    void AInSampleList_Destroy(void);

    /**
     * @brief Adds a new data sample to the queue.
     * 
     * This function adds a new data sample to the queue.
     * 
     * @param pData Pointer to the data sample to be added.
     * @return True if the data was successfully added, false otherwise.
     */
    bool AInSampleList_PushBack(const AInPublicSampleList_t* pData);

    /**
     * @brief Removes and returns the first data sample from the queue.
     * 
     * This function removes the first data sample from the queue and assigns it
     * to the provided pointer.
     * 
     * @param ppData Pointer to where the removed data sample will be stored.
     * @return True if a data sample was successfully removed, false otherwise.
     */
    bool AInSampleList_PopFront(AInPublicSampleList_t** ppData);

    /**
     * @brief Peeks at the first data sample in the queue without removing it.
     * 
     * This function retrieves the first data sample in the queue without removing it.
     * 
     * @param ppData Pointer to where the peeked data sample will be stored.
     * @return True if a data sample was successfully retrieved, false otherwise.
     */
    bool AInSampleList_PeekFront(AInPublicSampleList_t** ppData);

    /**
     * @brief Gets the current number of items in the queue.
     * 
     * @return The number of items in the queue.
     */
    size_t AInSampleList_Size(void);

    /**
     * @brief Checks if the queue is empty.
     * 
     * @return True if the queue is empty, false otherwise.
     */
    bool AInSampleList_IsEmpty(void);

    /**
     * @brief Allocates a sample structure from the pre-allocated object pool.
     *
     * Uses O(1) free list allocation to eliminate heap allocation overhead.
     * The returned structure is zero-initialized.
     *
     * @return Pointer to allocated sample, or NULL if pool is exhausted.
     */
    AInPublicSampleList_t* AInSampleList_AllocateFromPool(void);

    /**
     * @brief Returns a sample structure to the object pool.
     *
     * Uses O(1) free list deallocation to eliminate heap free overhead.
     * Safe to call with NULL or non-pool pointers (will be ignored).
     *
     * @param pSample Pointer to sample structure to return to pool.
     */
    void AInSampleList_FreeToPool(AInPublicSampleList_t* pSample);

    /**
     * @brief Returns the current pool capacity (number of samples).
     */
    size_t AInSampleList_PoolCapacity(void);

    /**
     * @brief Returns the number of samples currently allocated (in use).
     */
    uint32_t AInSampleList_PoolInUse(void);

    /**
     * @brief Returns the peak pool usage (max samples ever simultaneously in use).
     */
    uint32_t AInSampleList_PoolMaxUsed(void);

    /**
     * @brief Resets the peak usage counter to current usage.
     */
    void AInSampleList_PoolResetMaxUsed(void);

    /**
     * @brief Returns the current per-element stride in bytes.
     * This is the runtime element size used for pool indexing.
     */
    size_t AInSampleList_PoolElementSize(void);

#ifdef __cplusplus
}
#endif
