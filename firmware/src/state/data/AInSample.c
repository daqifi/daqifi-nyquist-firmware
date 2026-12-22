/*! @file AInSample.c
 * @brief Analog input sample queue and object pool implementation.
 *
 * Implements a FreeRTOS queue for streaming analog input samples between the
 * ADC interrupt handler and the streaming task. Uses an object pool with O(1)
 * free list allocation to eliminate heap overhead at high sample rates.
 *
 * Two initialization paths:
 * - AInSampleList_InitializeExternal(): Pool memory from StreamingBufferPool
 *   (static BSS, zero fragmentation). Used at boot and re-partitioned at each
 *   stream start. FreeRTOS queue is reused across sessions.
 * - AInSampleList_Initialize(): Legacy heap allocation path (fallback only).
 *
 * Performance characteristics:
 * - Queue: Standard FreeRTOS queue (thread-safe, ISR-safe)
 * - Pool allocation: O(1) via free list (no fragmentation, deterministic timing)
 * - Pool size: Configurable (default DEFAULT_AIN_SAMPLE_COUNT = 1100)
 *
 * @author Javier Longares Abaiz - When Technology becomes art.
 * @web www.javierlongares.com
 */

/* LOG_LVL must precede EVERY include: a transitive Logger.h inclusion
 * bakes the LOG_* macros at first sight of the header (Qodo #608). */
#define LOG_LVL LOG_LEVEL_ERROR   /* compile ceiling: ERROR-only — LOG_E compiled in; LOG_D/LOG_I stripped from the binary (per-sample hot path) */

#include "AInSample.h"
#include "FreeRTOS.h"
#include "queue.h"
#include <string.h>  // For memset
#include "Util/Logger.h"

//! Ticks to wait for QUEUE OPERATIONS
#define AINSAMPLE_QUEUE_TICKS_TO_WAIT               0  // No delay

//! Queue handler for Analog inputs
static QueueHandle_t analogInputsQueue;
//! Size of the queue, in number of items
static uint32_t queueSize = 0;

// =============================================================================
// Object Pool (from StreamingBufferPool static BSS, or FreeRTOS heap fallback)
// =============================================================================
static uint8_t* samplePoolBase = NULL;   // Raw byte pointer (stride-indexed)
static uint32_t poolCapacity = 0;
static size_t poolElementStride = 0;     // Bytes per element (runtime-sized)
static volatile uint32_t poolAllocCount = 0;     // Currently allocated (in use)
static volatile uint32_t poolMaxAllocCount = 0;  // High-water mark (max ever in use)

// =============================================================================
// Free List Data Structures (O(1) allocation/deallocation)
// =============================================================================
static int16_t freeHead = -1;
static int16_t* nextFree = NULL;

static SemaphoreHandle_t poolMutex = NULL;

/* #1231: the `needed` of the last REPORTED resize-skip, so the LOG_E marks the
 * transition rather than firing on every stream start. 0 means "no clamp
 * currently reported". Guarded by poolMutex like the rest of this state.
 *
 * ⭐ WHERE IT IS RESET, stated because a reader should not have to derive it:
 *   - at BOOT, by this static initializer -- so the FIRST clamp after a reset
 *     always reports;
 *   - whenever a grow SUCCEEDS (ClampReportDue with clamped=false), so a clamp
 *     that stops and later returns reports again as a fresh event;
 *   - NOT when no grow is ATTEMPTED (maxSize <= queueSize). That case is not
 *     evidence the heap recovered -- nothing was asked of it -- so clearing
 *     there would re-report an unchanged clamp after any session that happened
 *     not to grow. Deliberate, and the host test pins it.
 * There is no other writer: the pool can be re-partitioned many times without
 * a reboot, and that is exactly the repetition this latch exists to quieten. */
static size_t sLastClampNeeded = 0u;

/* #1231: should THIS clamp be reported? Updates *pLastReported.
 *
 * Extracted rather than left inline for one reason: the property is a
 * SEQUENCE over calls -- report once, re-report when the request changes,
 * re-report after the clamp lifts -- and a sequence inline in a 120-line
 * FreeRTOS-dependent function is reachable only from a bench run. As six
 * lines over one caller-owned size_t with no includes of its own it is
 * host-testable AS ITSELF, so tests/host splices it verbatim instead of
 * modelling it. (Same arrangement as #1201's StopRequestedSince.)
 *
 *   clamped == false            the heap stretched, so forget any clamp
 *   needed  == *pLastReported   the same clamp we already reported: quiet
 *   otherwise                   a new or changed clamp: report it once
 */
static inline bool ClampReportDue(size_t needed, bool clamped,
                                  size_t *pLastReported) {
    if (!clamped) {
        *pLastReported = 0u;
        return false;
    }
    if (needed == *pLastReported) {
        return false;
    }
    *pLastReported = needed;
    return true;
}
/* #1349: can the sample queue be grown to `slots` entries without reaching
 * vApplicationMallocFailedHook?
 *
 * The grow below deletes the old queue and then creates the larger one. A
 * failed xQueueCreate calls pvPortMalloc, and configUSE_MALLOC_FAILED_HOOK is
 * 1: the hook disables interrupts and loops forever, so the configASSERT after
 * the create is never reached and the board stops until reset. TOTAL free heap
 * (xPortGetFreeHeapSize) says nothing about the largest CONTIGUOUS block, so a
 * heap split into pieces that are each too small passes the total check and
 * still halts. Hence this takes the largest free block as well, and the caller
 * decides BEFORE any delete or allocation.
 *
 * The queue is one heap block: the queue struct (80 bytes, the same constant
 * as `needed` below), the item storage, and the 8-byte heap_4 block header,
 * rounded up to the 8-byte heap alignment. Both inputs are measured before the
 * old queue is freed, which is conservative: freeing it may merge it with a
 * neighbour. A refusal is the existing clamp arm, not a stop.
 *
 * Not closed: the check and the create are separate, and another task that
 * allocates from the heap does not take poolMutex, so an allocation can still
 * land between them. This narrows the window; it does not remove it.
 *
 * Kept as a pure function over its four inputs, with no includes of its own, so
 * tests/host splices it verbatim instead of modelling it (as ClampReportDue). */
static inline bool QueueGrowFits(size_t slots, size_t slotBytes,
                                 size_t freeHeap, size_t largestFreeBlock) {
    size_t needed = slots * slotBytes + 80u;
    size_t block = (needed + 8u + 7u) & ~(size_t)7u;
    return (freeHeap >= needed + 1024u) && (largestFreeBlock >= block);
}
static volatile bool poolActive = false;
static bool poolOwnsMemory = false;  // false = external (StreamingBufferPool)

/* #1390 r7 (audit r6, HIGH): the queue handle and queueSize change TOGETHER,
 * under one critical section, and a replaced queue is DETACHED before it is
 * deleted. A reader that inspects the queue (IsEmpty, Size) captures the
 * handle and reads it inside one critical section of its own, so on this
 * single-core part the delete can never land between its capture and its
 * use: the detach needs the CPU, and the reader holds it. Streaming_ClearStats
 * is such a reader, and runs on a different task from the START path that
 * replaces the queue, at either priority. */
static void AInSampleList_Publish(QueueHandle_t q, uint32_t size) {
    taskENTER_CRITICAL();
    analogInputsQueue = q;
    queueSize = size;
    taskEXIT_CRITICAL();
}

static QueueHandle_t AInSampleList_Detach(void) {
    taskENTER_CRITICAL();
    QueueHandle_t q = analogInputsQueue;
    analogInputsQueue = NULL;
    queueSize = 0;
    taskEXIT_CRITICAL();
    return q;
}

void AInSampleList_Initialize(size_t maxSize, bool dropOnOverflow){

    (void)dropOnOverflow;

    // Destroy previous resources if re-initializing (any size change or same size).
    // Must destroy before creating new queue to prevent orphaning the old handle.
    if (samplePoolBase != NULL) {
        AInSampleList_Destroy();
    }

    // Clamp pool size to compile-time limits
    if (maxSize < MIN_AIN_SAMPLE_COUNT) maxSize = MIN_AIN_SAMPLE_COUNT;
    if (maxSize > MAX_AIN_SAMPLE_COUNT) maxSize = MAX_AIN_SAMPLE_COUNT;

    // Heap fallback uses max-size elements (all 16 channels)
    size_t elemSize = AInSampleList_ElementSize(MAX_AIN_PUBLIC_CHANNELS);

    // Clamp further to what the heap can actually fit.
    if (samplePoolBase == NULL) {
        size_t perSample = elemSize + sizeof(int16_t);
        size_t heapAvail = xPortGetFreeHeapSize();
        // Reserve 10KB for queue + FreeRTOS overhead + alignment padding
        size_t usable = (heapAvail > 10240) ? (heapAvail - 10240) : 0;
        uint32_t maxFit = (uint32_t)(usable / perSample);

        if (maxSize > maxFit) {
            maxSize = (maxFit >= MIN_AIN_SAMPLE_COUNT) ? maxFit : MIN_AIN_SAMPLE_COUNT;
        }
    }

    {
        QueueHandle_t created = xQueueCreate(maxSize, sizeof(AInPublicSampleList_t *));
        configASSERT(created != NULL);
        AInSampleList_Publish(created, maxSize);
    }

    // Allocate pool from heap with max-channel element size
    if (samplePoolBase == NULL) {
        poolCapacity = maxSize;
        poolElementStride = elemSize;

        samplePoolBase = (uint8_t*)pvPortMalloc(poolCapacity * poolElementStride);
        if (samplePoolBase == NULL) {
            LOG_E("Sample pool alloc failed (%u samples, %u bytes)",
                  (unsigned)poolCapacity,
                  (unsigned)(poolCapacity * poolElementStride));
            vQueueDelete(AInSampleList_Detach());
            poolCapacity = 0;
            configASSERT(0);
            return;
        }

        nextFree = (int16_t*)pvPortMalloc(poolCapacity * sizeof(int16_t));
        if (nextFree == NULL) {
            vPortFree(samplePoolBase);
            samplePoolBase = NULL;
            vQueueDelete(AInSampleList_Detach());
            poolCapacity = 0;
            LOG_E("Sample pool nextFree alloc failed");
            configASSERT(0);
            return;
        }
        poolOwnsMemory = true;
    }

    // Initialize object pool mutex
    if (poolMutex == NULL) {
        poolMutex = xSemaphoreCreateMutex();
        configASSERT(poolMutex != NULL);
    }

    // Build free list chain: 0 → 1 → 2 → ... → N-1 → -1
    for (uint32_t i = 0; i < poolCapacity - 1; i++) {
        nextFree[i] = (int16_t)(i + 1);
    }
    nextFree[poolCapacity - 1] = -1;  // End of list
    freeHead = 0;  // Start at first entry

    poolActive = true;
}

void AInSampleList_InitializeExternal(void* poolMem, int16_t* freeMem,
                                       size_t maxSize, size_t elementSize) {
    if (poolMem == NULL || freeMem == NULL || maxSize == 0 || elementSize == 0) {
        LOG_E("Sample pool external init: NULL or zero (0x%08X, 0x%08X, %u, %u)",
              (unsigned)(uintptr_t)poolMem, (unsigned)(uintptr_t)freeMem,
              (unsigned)maxSize, (unsigned)elementSize);
        /* #950: by the time this path is reached, StreamingBufferPool_Partition
         * has already re-carved gPoolStorage and reassigned this address range
         * -- typically to the USB or WiFi circular buffer. Simply returning
         * here used to leave the PREVIOUS samplePoolBase/poolCapacity/nextFree
         * (and poolActive) untouched, so AllocateFromPool kept handing out
         * slots computed from an offset that now belongs to a live transport
         * ring -- and the caller (PrepareStreamingBuffers, SCPIInterface.c)
         * reported success and armed streaming on top of that. Invalidate the
         * pool instead of leaving it aliasing: same poolActive-first ordering
         * AInSampleList_Destroy() uses (atomic write, no mutex needed) so a
         * concurrently-running Allocate/FreeToPool cannot race the pointer
         * clear below, and AllocateFromPool then returns NULL until the next
         * successful (re)init.
         *
         * PrepareStreamingBuffers ALSO refuses now (same ticket, same branch),
         * so the caller does not arm at all. An earlier revision of this
         * comment said the refusal "still needs a change in SCPIInterface.c",
         * which was true when the branch was split and stopped being true when
         * the two halves landed together. The invalidation is not made
         * redundant by the refusal: it is what makes the refusal safe to
         * return from, since the re-carve has already happened by the time
         * either of them runs. */
        if (poolOwnsMemory) {
            /* #950: NOTHING TO DO, and that is the whole of it.
             *
             * The aliasing this function's bail-out exists to prevent is
             * specific to an EXTERNAL pool: that one is a slice of
             * StreamingBufferPool's static gPoolStorage, so the re-partition
             * that brought us here has already handed its address range to a
             * transport ring. A heap-owned pool is a separate pvPortMalloc'd
             * block (see AInSampleList_Initialize above). A re-carve of
             * gPoolStorage cannot reassign it, it aliases nothing, and no
             * caller will use it either -- the caller refuses the start.
             *
             * Three earlier revisions of this branch did something here and
             * each was wrong in a new way: an inline free left the sample
             * queue holding pointers into freed memory and stranded the
             * separately-allocated free list; delegating to
             * AInSampleList_Destroy fixed both and then deleted the queue,
             * so the next valid init re-created it through the path that
             * skips the freeHeap >= needed + 1024 reserve. The common factor
             * was treating a pool that is not in danger as if it were.
             * Leaving it alone removes the hazard by removing the code. */
            return;
        }
        poolActive = false;
        if (poolMutex != NULL) {
            xSemaphoreTake(poolMutex, portMAX_DELAY);
        }
        samplePoolBase = NULL;
        nextFree = NULL;
        poolCapacity = 0;
        poolElementStride = 0;
        freeHead = -1;
        /* #950, second half: the two USE counters are pool state too, and
         * leaving them is the same defect one field over. A pool with no
         * slots has nothing allocated and has never had anything allocated,
         * so `SYST:MEM:FREE?` must not answer SamplePoolCount=0 beside
         * SamplePoolMaxUsed=1 -- an incoherent pair a reader can only resolve
         * by guessing which field lied. The successful path below already
         * zeroes both for exactly this reason; the bail-out returned before
         * reaching it. Found on hardware: the companion test's phase-2 check
         * read a high-water mark carried over from its own phase 1 and could
         * not tell that from a sample allocated out of the invalidated pool. */
        poolAllocCount = 0;
        poolMaxAllocCount = 0;
        if (poolMutex != NULL) {
            xSemaphoreGive(poolMutex);
        }
        return;
    }

    if (maxSize > MAX_AIN_SAMPLE_COUNT) maxSize = MAX_AIN_SAMPLE_COUNT;
    /* #931: maxSize here is the capacity StreamingBufferPool_Partition
     * ACTUALLY carved for poolMem/freeMem (via
     * StreamingBufferPool_GetSamplePool) -- it is never a "give me at least
     * this many" request, unlike the heap-fallback path above. Clamping it
     * UP, as this line used to (to MIN_AIN_SAMPLE_COUNT), builds the free-list
     * chain past the end of freeMem and, once allocation reaches those slots,
     * writes sample data past the end of poolMem -- both run off the end of
     * the static gPoolStorage[] array into whatever the linker placed next in
     * BSS. Partition legitimately returns fewer than MIN when manual
     * SYST:MEM:*:BUFfer sizes consume most of the pool; a smaller pool still
     * works correctly, it just has less burst-absorption headroom. Clamping
     * DOWN (above) stays safe -- it only uses less than the caller was given.
     * AInSampleList_Initialize()'s heap path (above) keeps its own up-clamp
     * because it allocates memory sized to maxSize AFTER the clamp; here the
     * memory is fixed-size and caller-owned, so inflating the count is a
     * straightforward overrun rather than a request for more. Inform, don't
     * hide (SCPI data-visibility rule) instead of silently under-provisioning. */
    if (maxSize < MIN_AIN_SAMPLE_COUNT) {
        LOG_E("Sample pool: %u slots, below min %u - less burst headroom",
              (unsigned)maxSize, (unsigned)MIN_AIN_SAMPLE_COUNT);
    }

    // Create mutex if first call (boot-time malloc)
    if (poolMutex == NULL) {
        poolMutex = xSemaphoreCreateMutex();
        configASSERT(poolMutex != NULL);
    }

    // Serialize reconfiguration — blocks any in-flight alloc/free
    xSemaphoreTake(poolMutex, portMAX_DELAY);
    poolActive = false;

    // Drain existing queue if present (reuse it to avoid runtime malloc)
    if (analogInputsQueue != NULL) {
        AInPublicSampleList_t* pStale;
        while (xQueueReceive(analogInputsQueue, &pStale, 0) == pdTRUE) {
            // Drain — old pool memory is being replaced
        }

        /* Reuse the existing queue when the new size fits (avoids a runtime
         * malloc); only recreate it when the new size exceeds the current
         * capacity.
         *
         * ⛔ #1231: THIS COMMENT USED TO SAY the grow "can only happen via
         * explicit SYST:MEM:SAMP:POOL > boot default", AND THAT WAS FALSE.
         * StreamingBufferPool_Partition carves as many slots as the pool fits
         * (samplePoolCount == 0 means MAXIMIZE) and then calls us, so EVERY
         * STREAM START reaches this branch with no SCPI command involved --
         * which is what SCPIInterface.c's own #828 comment at the MEM:FREE?
         * reporting site has always said. Measured on an NQ1 that had just
         * been flashed and rebooted, driving only SYST:STR:THRoughput: the
         * skip below fired on every run, with neither SYST:MEM:SAMP:POOL nor
         * MEM:AUTO issued at any point.
         *
         * The two comments had drifted apart, and the wrong one was the one
         * sitting AT the branch -- so a reader who trusted it concluded the
         * log line meant somebody had set a pool size, and went looking for a
         * command that was never sent. */
        if (maxSize > queueSize) {
            size_t needed = maxSize * sizeof(AInPublicSampleList_t*) + 80;
            size_t freeHeap = xPortGetFreeHeapSize();
            /* #1349: the largest CONTIGUOUS block, not just the total, decides
             * whether the create below can succeed; see QueueGrowFits. */
            HeapStats_t heapStats;
            vPortGetHeapStats(&heapStats);
            if (!QueueGrowFits(maxSize, sizeof(AInPublicSampleList_t*), freeHeap,
                               heapStats.xSizeOfLargestFreeBlockInBytes)) {
                /* ⛔ #1231: EMITTED ONLY WHEN THE CLAMP CHANGES.
                 *
                 * This used to fire on EVERY stream start on a healthy device
                 * -- the partition asks to maximize, the heap will not stretch
                 * that far, and the pool is clamped to the queue it already
                 * has. Measured: present on every SYST:STR:THRoughput run
                 * across two firmware images, while the same runs reported
                 * QueueDropped=0 and the full sample count. Nothing was denied
                 * that anybody asked for.
                 *
                 * An error that fires on every healthy run is saturated: it
                 * says nothing on the day capacity really IS denied, which is
                 * the same objection #1164 raises about SamplePoolClampedSlots.
                 * And per this project's stated principle the operator reads
                 * SYSTem:LOG? to learn what went wrong, so an unconditional
                 * entry there is actively misleading.
                 *
                 * ⚠ DEMOTING TO LOG_I WOULD HAVE DELETED IT, which is why the
                 * fix is this and not that. This file sets
                 *     #define LOG_LVL LOG_LEVEL_ERROR
                 * at the top, deliberately -- "LOG_D/LOG_I stripped from the
                 * binary (per-sample hot path)" -- so LOG_I here compiles to
                 * NOTHING and no runtime SYSTem:LOG:LEVel could bring it back.
                 * The transition is the actionable event anyway: that the
                 * clamp exists is already queryable through #828's
                 * SamplePoolPartitioned/SamplePoolClampedSlots in
                 * SYSTem:MEMory:FREE?, whereas a CHANGE in it is not.
                 *
                 * `needed` is the key because it is what the partition asked
                 * for: constant while the channel configuration is, so a
                 * steady setup reports once and then stays quiet, and a
                 * reconfiguration that clamps differently reports again. The
                 * else-arm below clears it so a clamp that stops and later
                 * returns is reported as a fresh event rather than swallowed.
                 *
                 * The static is written under poolMutex, taken above before
                 * this block, so it needs no critical section of its own. */
                if (ClampReportDue(needed, true, &sLastClampNeeded)) {
                    LOG_E("Sample queue resize skipped: need %u, heap free %u, largest %u",
                          (unsigned)needed, (unsigned)freeHeap,
                          (unsigned)heapStats.xSizeOfLargestFreeBlockInBytes);
                }
                maxSize = queueSize;  // Keep old queue, clamp pool to fit
            } else {
                /* #1231: the grow SUCCEEDED, so forget any reported clamp -- one
                 * that returns later is a new event and must report again. */
                (void)ClampReportDue(0u, false, &sLastClampNeeded);
                LOG_I("Sample queue resize: %u -> %u slots (heap free %u)",
                      (unsigned)queueSize, (unsigned)maxSize, (unsigned)freeHeap);
                /* #1390 r7: detach before delete, publish together. */
                vQueueDelete(AInSampleList_Detach());
                QueueHandle_t grown = xQueueCreate(maxSize, sizeof(AInPublicSampleList_t*));
                configASSERT(grown != NULL);
                AInSampleList_Publish(grown, maxSize);
            }
        }
    } else {
        // First init — must create queue (boot-time malloc, heap is fresh)
        QueueHandle_t first = xQueueCreate(maxSize, sizeof(AInPublicSampleList_t *));
        configASSERT(first != NULL);
        AInSampleList_Publish(first, maxSize);
    }

    // Swap to externally provided memory (from StreamingBufferPool)
    samplePoolBase = (uint8_t*)poolMem;
    nextFree = freeMem;
    poolCapacity = maxSize;
    poolElementStride = elementSize;
    poolOwnsMemory = false;
    poolAllocCount = 0;
    poolMaxAllocCount = 0;

    // Build free list chain
    for (uint32_t i = 0; i < poolCapacity - 1; i++) {
        nextFree[i] = (int16_t)(i + 1);
    }
    nextFree[poolCapacity - 1] = -1;
    freeHead = 0;

    poolActive = true;
    xSemaphoreGive(poolMutex);

    LOG_I("Sample pool: %u samples x %u bytes (external memory)",
          (unsigned)poolCapacity, (unsigned)poolElementStride);
}

/**
 * @brief Destroys the sample queue and resets the object pool.
 *
 * Thread safety note: We do NOT take poolMutex at the top of this function.
 * Instead, we use poolActive (32-bit atomic write on PIC32MZ) as a fast-path
 * guard that immediately blocks new AllocateFromPool/FreeToPool calls without
 * mutex contention. The mutex is only taken later (step 5) as a synchronization
 * barrier to ensure in-flight operations complete before freeing memory.
 * This is safe because Destroy is only called from Streaming_Start (task context,
 * streaming stopped) when no ISR or task is allocating from the pool.
 *
 * Teardown sequence (order matters):
 * 1. Block new pool operations (poolActive = false — atomic on PIC32MZ)
 * 2. Atomically capture and nullify queue handle
 * 3. Drain remaining samples
 * 4. Delete FreeRTOS queue
 * 5. Take mutex as barrier, free pool memory
 */
void AInSampleList_Destroy()
{
    // Step 1: Block new pool operations (atomic 32-bit write, no mutex needed)
    poolActive = false;

    // Step 2: Atomically capture and nullify queue handle (and its size)
    QueueHandle_t q = AInSampleList_Detach();

    // Step 3 & 4: Drain queue and delete (using captured handle)
    if (q != NULL) {
        AInPublicSampleList_t* pData;
        while (xQueueReceive(q, &pData, 0) == pdTRUE) {
            // Just drain — we're about to free the whole pool
        }
        vQueueDelete(q);
    }

    // Step 5: Free pool memory with proper synchronization.
    // Take mutex as barrier if available; free unconditionally either way
    // to prevent heap leaks if mutex creation failed during init.
    if (poolMutex != NULL) {
        xSemaphoreTake(poolMutex, portMAX_DELAY);
    }
    if (poolOwnsMemory) {
        if (samplePoolBase != NULL) {
            vPortFree(samplePoolBase);
        }
        if (nextFree != NULL) {
            vPortFree(nextFree);
        }
    }
    samplePoolBase = NULL;
    nextFree = NULL;
    poolCapacity = 0;
    poolElementStride = 0;
    freeHead = -1;
    if (poolMutex != NULL) {
        xSemaphoreGive(poolMutex);
    }
}

bool AInSampleList_PushBack(const AInPublicSampleList_t* pData){
    if (pData == NULL) {
        return false;
    }

    // Atomically capture queue handle to prevent TOCTOU race with Destroy
    taskENTER_CRITICAL();
    QueueHandle_t q = analogInputsQueue;
    taskEXIT_CRITICAL();

    if (q == NULL) {
        return false;
    }

    BaseType_t queueResult = xQueueSend(q, &pData, AINSAMPLE_QUEUE_TICKS_TO_WAIT);
    return queueResult == pdTRUE;
}
bool AInSampleList_PopFront( AInPublicSampleList_t** ppData)
{
    if (ppData == NULL) {
        return false;
    }

    // Atomically capture queue handle to prevent TOCTOU race with Destroy
    taskENTER_CRITICAL();
    QueueHandle_t q = analogInputsQueue;
    taskEXIT_CRITICAL();

    if (q == NULL) {
        return false;
    }

    BaseType_t queueResult = xQueueReceive(q, ppData, AINSAMPLE_QUEUE_TICKS_TO_WAIT);
    return queueResult == pdTRUE;
}

bool AInSampleList_PeekFront(AInPublicSampleList_t** ppData)
{
    if (ppData == NULL) {
        return false;
    }

    // Atomically capture queue handle to prevent TOCTOU race with Destroy
    taskENTER_CRITICAL();
    QueueHandle_t q = analogInputsQueue;
    taskEXIT_CRITICAL();

    if (q == NULL) {
        return false;
    }

    BaseType_t queueResult = xQueuePeek(q, ppData, AINSAMPLE_QUEUE_TICKS_TO_WAIT);
    return queueResult == pdTRUE;
}

size_t AInSampleList_Size()
{
    /* #1390 r7: handle, size and the read under one critical section, so the
     * queue cannot be replaced or deleted between them (see Publish/Detach).
     * uxQueueSpacesAvailable nests its own critical section, which this port
     * supports (uxCriticalNesting, FreeRTOS_tasks.c vTaskEnterCritical). */
    size_t n = 0;
    taskENTER_CRITICAL();
    QueueHandle_t q = analogInputsQueue;
    if (q != NULL && queueSize != 0) {
        n = queueSize - uxQueueSpacesAvailable(q);
    }
    taskEXIT_CRITICAL();
    return n;
}

bool AInSampleList_IsEmpty()
{
    /* #1390 r7 (audit r6, HIGH): capture and read under ONE critical section.
     * The old form captured, left the section, then peeked: a reader at lower
     * priority than the START path could be preempted in between and peek a
     * queue that START had just deleted. A detached (NULL) queue is empty:
     * the replace path has already drained it. */
    bool empty = true;
    taskENTER_CRITICAL();
    QueueHandle_t q = analogInputsQueue;
    if (q != NULL) {
        empty = (uxQueueMessagesWaiting(q) == 0u);
    }
    taskEXIT_CRITICAL();
    return empty;
}


// ============================================================================
// Object Pool Implementation (dynamically allocated from heap)
// ============================================================================

AInPublicSampleList_t* AInSampleList_AllocateFromPool() {
    if (!poolActive || poolMutex == NULL) {
        return NULL;
    }

    AInPublicSampleList_t* result = NULL;
    xSemaphoreTake(poolMutex, portMAX_DELAY);

    // O(1) allocation: pop from free list head (stride-based indexing)
    if (freeHead >= 0 && samplePoolBase != NULL && poolElementStride > 0) {
        int idx = freeHead;
        freeHead = nextFree[idx];  // Move head to next free
        result = (AInPublicSampleList_t*)(samplePoolBase + (size_t)idx * poolElementStride);
        // Track usage high-water mark (atomic 32-bit RMW under mutex)
        poolAllocCount++;
        if (poolAllocCount > poolMaxAllocCount) {
            poolMaxAllocCount = poolAllocCount;
        }
        // Clear entire element to ensure no stale data
        memset(result, 0, poolElementStride);
    }

    xSemaphoreGive(poolMutex);

    return result;
}

void AInSampleList_FreeToPool(AInPublicSampleList_t* pSample) {
    if (pSample == NULL || !poolActive || poolMutex == NULL ||
        samplePoolBase == NULL || poolElementStride == 0) {
        return;
    }

    // Stride-based index: byte offset / element stride
    ptrdiff_t byteOff = (uint8_t*)pSample - samplePoolBase;
    if (byteOff < 0 || byteOff % (ptrdiff_t)poolElementStride != 0) {
        return;  // Not aligned to our pool stride
    }
    ptrdiff_t index = byteOff / (ptrdiff_t)poolElementStride;

    if ((uint32_t)index >= poolCapacity) {
        return;  // Not from our pool
    }

    // O(1) deallocation: push to free list head.
    // Guard against double-free: if poolAllocCount is already 0, returning
    // early prevents free-list corruption (duplicate entries would cause the
    // same slot to be handed out twice, leading to torn data). The counter
    // check is inside the mutex so no TOCTOU race.
    xSemaphoreTake(poolMutex, portMAX_DELAY);
    if (poolAllocCount == 0) {
        xSemaphoreGive(poolMutex);
        return;
    }
    poolAllocCount--;
    nextFree[index] = freeHead;
    freeHead = (int16_t)index;
    xSemaphoreGive(poolMutex);
}

uint32_t AInSampleList_PoolInUse(void) {
    return poolAllocCount;
}

uint32_t AInSampleList_PoolMaxUsed(void) {
    return poolMaxAllocCount;
}

void AInSampleList_PoolResetMaxUsed(void) {
    poolMaxAllocCount = poolAllocCount;
}

size_t AInSampleList_PoolCapacity(void) {
    return poolCapacity;
}

uint32_t AInSampleList_QueueCapacity(void) {
    return queueSize;   /* aligned 32-bit read */
}

size_t AInSampleList_PoolElementSize(void) {
    return poolElementStride;
}
