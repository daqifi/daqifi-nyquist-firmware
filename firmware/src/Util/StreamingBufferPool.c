#define LOG_LVL LOG_LEVEL_DEBUG
#define LOG_MODULE LOG_MODULE_GENERAL

#include "StreamingBufferPool.h"
#include "Logger.h"
#include "state/data/AInSample.h"
#include <string.h>

/* Static pool array — lives in BSS, not heap. No fragmentation risk,
 * no malloc, no fatal hook. Size must fit in RAM alongside .data,
 * FreeRTOS heap (75KB), and coherent pool (92KB).
 * Trimmed 1KB from 194KB (#665) to make room for the DIO-peripheral epic's
 * static footprint (SPI1 mutex + DIO ownership registry) — the device was at
 * the RAM edge and the extra statics overflowed the main stack region. 1KB is
 * ~13 samples off the stream-time partition; negligible to throughput.
 *
 * Trimmed a further 512 B (#824) to pay for streaming.c's gSdHeaderBytes, the
 * per-session SD file header that rotation now writes straight into each new
 * file. Same reason as #665 — without it the link fails with "Not enough
 * memory for stack (8208 bytes needed, 7816 available)" — and the cost is
 * nil in practice, not merely small: at 16 channels this is ~7 slots off a
 * PARTITIONED depth that already exceeds the usable one by ~500, because the
 * FreeRTOS sample queue is what clamps it (#828).
 *
 * Trimmed a further 512 B (#925) to pay for app_freertos.c's gSdBusRecoveries,
 * the SPI-bus leak-watchdog recovery counter. Same mechanism again, and the
 * margin is worth stating precisely because it is so small -- but state only
 * what was observed. On main at 78a0ab07 the link SUCCEEDS; adding the single
 * uint32_t made it FAIL with "Not enough memory for stack (8208 bytes needed,
 * 8200 bytes available)". The requirement is fixed, so main had at least the
 * 8208 and the addition left it 8 bytes short.
 *
 * That does NOT establish how much main had spare, and an earlier revision of
 * this comment asserted "8 bytes" as if it did -- an audit caught the algebra:
 * spare_on_main = (what the counter actually occupies) - 8, and a 4-byte
 * static can occupy 4 or 8 after alignment, so the answer is somewhere around
 * zero and was never measured. The operative fact needs no such number:
 * ONE uint32_t did not fit, so any future static must come with its own
 * payment. Cost as above: ~7 more slots off a
 * partitioned capacity that is not the binding constraint.
 *
 * Trimmed a further 512 B (#958) to pay for SCPIStorageSD.c's
 * gBenchNameSeq, the per-boot discriminator in SYST:STOR:SD:BENCHmark's
 * scratch filename. Third payment, same mechanism, same nil cost.
 *
 * WHAT WAS OBSERVED THIS TIME, because it differs from the two above and
 * the difference is the reason this comment insists on the rule anyway:
 * the link SUCCEEDED without the payment. On the #958 branch head the map
 * reported `stack 0x8007dde8 0x21f8 8696  Reserved for stack` against a
 * _min_stack_size of 8192, i.e. 504 bytes of slack, so the 4-byte static
 * fitted with room to spare.
 *
 * The payment is made regardless, and not as ceremony. 504 bytes is slack
 * on ONE branch base at ONE moment; the merge target is main plus whatever
 * else lands first, and the paragraph above records a head where a single
 * uint32_t did not fit at all. A static that is funded cannot be the one
 * that breaks someone else's link.
 *
 * AND THE COST IS NOT NIL IN EVERY CONFIGURATION, which the two paragraphs
 * above say and the pre-merge audit on #1027 showed to be false. The "~7
 * slots nobody can use" argument holds only where the PARTITIONED capacity
 * exceeds the FreeRTOS sample queue's depth, because the usable depth is the
 * lesser of the two (#828). At 16 channels that is USB-only (1579), WiFi-only
 * (1127) and SD-only (1939), all above the 1100-slot default queue.
 *
 * USB+SD is the exception: 1081, BELOW 1100, so there the pool is the binding
 * constraint and these three payments cost USABLE slots: 5, 7 and 7, 19
 * between them (#1045). #824 cost only 5 because the capacity before it was
 * 1101, one slot above the queue, so five of its seven slots were already
 * unusable. From the formula in docs/MEMORY_ARCHITECTURE.md, pool minus
 * 116088 B of USB+SD circulars, over 74, clamped at the 1100-slot queue:
 *
 *     pool      capacity   usable   cost
 *     197632    1101       1100     --    (before #824)
 *     197120    1095       1095     5     (#824)
 *     196608    1088       1088     7     (#925)
 *     196096    1081       1081     7     (#958)
 *
 * The earlier two paragraphs claimed nil cost for #824 and #925
 * as well, and were wrong in that column for the same reason. It is still the
 * right trade -- 19 slots of burst absorption against a link that fails to
 * build -- but it is a trade, not a free lunch, and the number belongs here
 * rather than being discovered by whoever next wonders why USB+SD reports a
 * lower SamplePoolCount than the other three.
 *
 * Trimmed a further 2048 B (#999) to pay for the two per-transport
 * ScpiContextStorage instances -- UsbCdc.c's gUsbScpiStorage and
 * wifi_tcp_server.c's gTcpScpiStorage, 546 B each -- that replace the single
 * pair of SCPI parse/error-queue arrays USB and TCP used to share. Same
 * mechanism as #824/#925, and measured the same way (E): in a SHA-pinned
 * worktree, identical steps, base 1faf6758d links (rc=0, hex produced) and
 * head 937528950 does not, failing with "Not enough memory for stack (8208
 * bytes needed, 8176 bytes available)". Zero compile errors -- every
 * translation unit builds; only the link fails. The 8208 is not a mystery
 * number: it is the project's stack-size 8192 plus stackguard 16
 * (configurations.xml), so the requirement is fixed and only "available"
 * moves.
 *
 * Why 2048 and not another 512, when the shortfall is 32 bytes: because the
 * two link reports together show the map is NOT "you lose what you add".
 * Adding 546 B of .bss dropped available by 24 B (8200 -> 8176), the rest
 * landing in slack elsewhere -- XC32 best-fit places .bss.* sections into
 * holes, so the stack's candidate hole is not a running total of BSS. That
 * cuts both ways (I): freeing N bytes here is not guaranteed to hand N bytes
 * to that hole either. The only trim-direction evidence is #824, where 512 B
 * recovered at least 392 (7816 -> >=8208); read pessimistically against this
 * PR's own 24/546 figure instead, 512 B would recover ~23 and STILL FAIL, and
 * 1024 B would clear 32 by ~13. 2048 B clears it under both readings. None of
 * that is a measurement of the margin the trim actually buys, and no such
 * measurement is claimed -- the link is the arbiter.
 *
 * Cost, on the same basis as above: 2048/74 = ~28 slots at 16 channels,
 * taking the USB-only partitioned capacity 1586 -> 1558 against a usable
 * depth of 1100 that the FreeRTOS sample queue, not the partition, sets
 * (#828). Do NOT pay for a future static by shrinking SCPI_INPUT_BUFFER_LENGTH
 * or SCPI_ERROR_QUEUE_SIZE instead: those sizes are what keep the two
 * transports from corrupting each other's in-flight command text and error
 * queues (#999), and 512 is already pinned by #100/#263.
 *
 * ⛔⛔ THIS MERGE PAYS FOR BOTH SIDES' STATICS, AND THAT TAKES A SEVENTH TOKEN.
 *
 * Both parents arrived here with a SIX-token definition evaluating to 193536, and
 * with the SAME token multiset -- so the totals matched, the multisets matched, and
 * taking either side looked free. It is not: the sixth token stands for a DIFFERENT
 * PAYMENT on each side.
 *
 *     this branch's 6th : #956's -512U, for wifiTcpOverBytesExtra and
 *                         wifiTcpInflightOverflow -- two uint32_t in the client
 *                         struct inside the static gTcpServerContext.
 *                         (main has 0 references to either.)
 *     main's 6th        : #914's -512U, for sd_card_manager.c's gSdAsyncError[],
 *                         a 2-element array of {int32_t code; uint32_t generation;}
 *                         carrying a GET open-failure's deferred SCPI error.
 *                         (this branch has 0 references to it.)
 *
 * The merged tree contains BOTH static sets, so both payments are owed:
 *
 *     198656  (194 * 1024)
 *      -1024  #665      -512  #824      -512  #925     -2048  #999
 *       -512  #958      -512  #956      -512  #914
 *     = 193024, SEVEN tokens
 *
 * ⭐ Agreeing on 193536 -- which both parents printed -- would have left 512 B
 * unpaid and one of the two static sets unaccounted for. The branch's own earlier
 * paragraph predicted exactly this one level down ("taking either side, or
 * 'agreeing' on 194048, silently DROPS one 512 B payment"); it is the same failure
 * with 193536 substituted, and it is the THIRD time this line has been miscounted.
 * ⛔ A line-level or total-level check CANNOT see it: equal sums and equal
 * multisets from different derivations. Only the PROVENANCE of each token
 * distinguishes them, and provenance lives in this comment, not in the expression.
 * Count against the macro and against what each token PAYS FOR -- never against the
 * previous revision of this comment, and never against the total alone.
 *
 * Token ORDER keeps this branch's stated rule: trims appear in the order they landed
 * on main, so a new payment APPENDS and nothing above it renumbers. #914 landed on
 * main (984b26fe5) after #956 was written here, so #914 is last.
 *
 * SIZING, unchanged from both parents: each scalar-or-small-array addition is paid at
 * the 512 B quantum #824/#925/#958/#914 used, not byte-exactly, because BSS growth
 * does not map 1:1 onto stack-region "available". THE LINK IS THE ARBITER, not the
 * arithmetic -- so this merge was relinked rather than reasoned about, and
 * .bss.gPoolStorage was read out of the image (see the push note on the row).
 *
 * ⚠ EVERY COLUMN FIGURE IN THIS FILE AND IN docs/MEMORY_ARCHITECTURE.md IS NOW ONE
 * PAYMENT STALER. main's side published, at 193536: USB-only 1544, WiFi-only 1093,
 * SD-only 1904, USB+SD 1046. By the file's own rule (512/74 = ~7 slots at 16
 * channels) each drops ~7 again: USB-only ~1537, WiFi-only ~1086, SD-only ~1897,
 * USB+SD ~1039. DERIVED BY THAT RULE FROM THE PUBLISHED FIGURES -- not recomputed
 * from the buffer table and not measured. Only the USB-only column reproduces
 * exactly from (pool - circulars)/74, so the buffer set behind the other three is
 * not established and all four are approximate. Recompute before relying on them.
 *
 * ⭐ THE LOAD-BEARING CONSEQUENCE IS ROBUST TO THAT +/-1, and it is main's side's
 * point carried forward: TWO columns are pool-bound rather than one. WiFi-only
 * crossed below the 1100-slot queue clamp at the previous payment and stays there;
 * USB+SD was already below it. So this payment costs ~7 USABLE slots in each of two
 * columns, not "nil in practice" as the older #824/#925 paragraphs claim. It remains
 * the right trade -- burst absorption against a link that fails to build -- but it is
 * a trade, and there is no longer a column with headroom.
 *
 * Trimmed a further 2560 B (#1124) to pay for the SD task's manifest-scan
 * buffers, moved from its stack to static storage (SD_TASK_SCRATCH in
 * sd_card_manager.c: 13 buffers, ~2.4 KB) because the manifest gate's scan
 * chain left SDCardTask 8 words of stack headroom on the bench, against 448 on
 * main. Measured the same way as #999 (E): with the buffers static and no
 * payment, the link fails "Not enough memory for stack (8208 bytes needed,
 * 5816 bytes available)"; with -2560U it links and the map reserves 8360 B for
 * the stack (152 B over the 8208). 2560 is the smallest 512 B multiple above
 * the 2392 B shortfall; the link, not that arithmetic, is what showed it
 * suffices. Only the buffers that measurably set a frame on the deepest chain
 * were moved (the rest stayed on the stack), to keep this payment small.
 *
 * Cost, on the same rule: 2560/74 = ~35 slots at 16 channels in every column,
 * and USABLE slots in the two pool-bound columns (WiFi-only, USB+SD). USB-only
 * recomputes exactly to (190464 - 79224)/74 = 1503. The other columns are
 * derived, not measured -- see docs/MEMORY_ARCHITECTURE.md.
 *
 * Trimmed a further 512 B (#1368) to pay for one more SD_TASK_SCRATCH buffer:
 * sd_InspectManifestPathOverwritable's `peek` grew from SD_MANIFEST_LINE_MAX
 * (136) to SD_MANIFEST_PEEK_CHUNK (256), +120 B of .bss, so that its new
 * "first line not fully visible" FAULT can never fire on a record this
 * firmware wrote. Measured (E): on main 4a0de594 plus that change and no
 * payment, the link fails "Not enough memory for stack (8208 bytes needed,
 * 8152 bytes available)"; with -512U it links (see the PR for the map
 * figures). 512 B is the smallest quantum above the 56 B shortfall, the
 * same quantum #824/#925/#958/#956/#914 used; the link, not that arithmetic,
 * showed it suffices. Cost on this file's rule: 512/74 = ~7 slots at 16
 * channels, USABLE slots in the two pool-bound columns. */
/* #1727: + 4400 B from the FreeRTOS heap. The sample queue's item storage
 * moved from the heap into this pool (AInSampleList_SlotBytes), so
 * configTOTAL_HEAP_SIZE gave up the boot queue's block (1100 slots x 4 B
 * pointer items + its 80 B struct = 4480 B) and the pool takes the 4400 B of
 * storage back here; the StaticQueue_t (~80 B) is in AInSample.c's BSS. */
#define STATIC_POOL_SIZE ((194U * 1024U) - 1024U - 512U - 512U - 512U - 2048U - 512U - 512U - 2560U - 512U + 4400U)
static uint8_t gPoolStorage[STATIC_POOL_SIZE];

_Static_assert(sizeof(AInSampleQueueItem_t) == sizeof(uint16_t),
               "#1727: the pool header hands out the queue storage as uint16_t");

/* The overcommit fallback below carves these four minimums and expects the
 * remainder to host the sample pool — so the minimums must comfortably fit.
 * Compile-time guard complements the runtime "too small for minimums" check. */
_Static_assert(STREAMING_USB_ACTIVE_MIN + STREAMING_WIFI_MIN +
               ENCODER_BUFFER_MIN + STREAMING_SD_CIRCULAR_MIN < STATIC_POOL_SIZE,
               "fallback minimum buffers must fit the streaming pool");

static uint8_t* gPool = NULL;
static uint32_t gPoolSize = 0;

/* Current partition offsets and sizes */
static uint32_t gUsbSize = 0;
static uint32_t gWifiSize = 0;
static uint32_t gEncoderSize = 0;
static uint32_t gSdCircularSize = 0;
static uint32_t gSampleCount = 0;
static size_t gSampleElementSize = 0;  /* Runtime per-element byte size */

bool StreamingBufferPool_Init(uint32_t defaultUsbSize, uint32_t defaultWifiSize,
                              uint32_t defaultEncoderSize, uint32_t defaultSdCircularSize,
                              uint32_t defaultSampleCount) {
    if (gPool != NULL) return true;

    /* Static array — no heap allocation, no fragmentation, no fatal hook.
     * Lives in BSS alongside FreeRTOS heap and coherent pool. */
    gPool = gPoolStorage;
    gPoolSize = STATIC_POOL_SIZE;
    LOG_I("StreamingBufferPool: %u bytes (static)", (unsigned)gPoolSize);

    StreamingBufferPool_Partition(defaultUsbSize, defaultWifiSize,
                                  defaultEncoderSize, defaultSdCircularSize,
                                  defaultSampleCount, 0);
    return true;
}

void StreamingBufferPool_Partition(uint32_t usbSize, uint32_t wifiSize,
                                   uint32_t encoderSize, uint32_t sdCircularSize,
                                   uint32_t sampleCount,
                                   size_t sampleElementSize) {
    if (gPool == NULL) return;

    /* Default to max-channel element size (16ch = 72 bytes) for boot init */
    if (sampleElementSize == 0) {
        sampleElementSize = AInSampleList_ElementSize(MAX_AIN_PUBLIC_CHANNELS);
    }

    /* Per-sample memory cost: data element + free-list index + queue item */
    size_t sampleBytes = AInSampleList_SlotBytes(sampleElementSize);

    /* Clamp buffer minimums */
    if (usbSize < STREAMING_USB_MIN) usbSize = STREAMING_USB_MIN;
    if (wifiSize < STREAMING_WIFI_MIN) wifiSize = STREAMING_WIFI_MIN;
    if (encoderSize < ENCODER_BUFFER_MIN) encoderSize = ENCODER_BUFFER_MIN;
    if (sdCircularSize < STREAMING_SD_CIRCULAR_MIN) sdCircularSize = STREAMING_SD_CIRCULAR_MIN;

    /* Ensure buffers fit in pool — fall back to minimums if needed.
     * #549: when USB was requested active (size above its inactive floor),
     * keep it at STREAMING_USB_ACTIVE_MIN rather than STREAMING_USB_MIN so a
     * degraded partition never advertises/validates 4096 yet hands back a
     * 2048-byte active USB ring. This only triggers on a manual buffer
     * over-config (auto-balance is sized to fit); LOG_E it so the silent
     * override is diagnosable. */
    uint32_t bufTotal = usbSize + wifiSize + encoderSize + sdCircularSize;
    if (bufTotal > gPoolSize) {
        LOG_E("Streaming buffers overcommit pool (%u > %u) - falling back to minimums",
              (unsigned)bufTotal, (unsigned)gPoolSize);
        usbSize = (usbSize > STREAMING_USB_MIN) ? STREAMING_USB_ACTIVE_MIN
                                                : STREAMING_USB_MIN;
        wifiSize = STREAMING_WIFI_MIN;
        encoderSize = ENCODER_BUFFER_MIN;
        sdCircularSize = STREAMING_SD_CIRCULAR_MIN;
        bufTotal = usbSize + wifiSize + encoderSize + sdCircularSize;
    }

    /* Guard against pool too small for even the minimums */
    if (bufTotal >= gPoolSize) {
        LOG_E("Pool too small: %u bytes, need %u for minimums",
              (unsigned)gPoolSize, (unsigned)bufTotal);
        gUsbSize = 0; gWifiSize = 0; gEncoderSize = 0;
        gSdCircularSize = 0; gSampleCount = 0;
        return;
    }

    /* Remaining space goes to sample pool (minus alignment padding) */
    uint32_t alignedBufTotal = (bufTotal + 3U) & ~3U;  /* align sample start */
    uint32_t remaining = gPoolSize - alignedBufTotal;
    uint32_t maxSamples = (uint32_t)(remaining / sampleBytes);
    if (maxSamples > MAX_AIN_SAMPLE_COUNT) maxSamples = MAX_AIN_SAMPLE_COUNT;

    if (sampleCount == 0 || sampleCount > maxSamples) {
        sampleCount = maxSamples;
    }
    if (sampleCount < MIN_AIN_SAMPLE_COUNT && maxSamples >= MIN_AIN_SAMPLE_COUNT) {
        sampleCount = MIN_AIN_SAMPLE_COUNT;
    }

    gUsbSize = usbSize;
    gWifiSize = wifiSize;
    gEncoderSize = encoderSize;
    gSdCircularSize = sdCircularSize;
    gSampleCount = sampleCount;
    gSampleElementSize = sampleElementSize;

    LOG_I("Pool partition: USB=%u WiFi=%u enc=%u sdCirc=%u samples=%ux%u (of %u max, %u pool)",
          (unsigned)usbSize, (unsigned)wifiSize, (unsigned)encoderSize,
          (unsigned)sdCircularSize, (unsigned)sampleCount, (unsigned)sampleElementSize,
          (unsigned)maxSamples, (unsigned)gPoolSize);
}

void StreamingBufferPool_GetEncoder(uint8_t** buf, uint32_t* size) {
    *buf = (gPool != NULL) ? gPool + gUsbSize + gWifiSize : NULL;
    *size = gEncoderSize;
}

void StreamingBufferPool_GetSdCircular(uint8_t** buf, uint32_t* size) {
    *buf = (gPool != NULL) ? gPool + gUsbSize + gWifiSize + gEncoderSize : NULL;
    *size = gSdCircularSize;
}

void StreamingBufferPool_GetUsb(uint8_t** buf, uint32_t* size) {
    *buf = gPool;
    *size = gUsbSize;
}

void StreamingBufferPool_GetWifi(uint8_t** buf, uint32_t* size) {
    *buf = (gPool != NULL) ? gPool + gUsbSize : NULL;
    *size = gWifiSize;
}

void StreamingBufferPool_GetSamplePool(void** poolBuf, int16_t** nextFreeBuf,
                                        uint16_t** queueBuf,
                                        uint32_t* count, size_t* elementSize) {
    if (gPool == NULL || gSampleCount == 0 || gSampleElementSize == 0) {
        *poolBuf = NULL;
        *nextFreeBuf = NULL;
        *queueBuf = NULL;
        *count = 0;
        *elementSize = 0;
        return;
    }
    /* Layout: [USB | WiFi | encoder | SD_circular | <align> | samplePool[count]
     *          | <align> | nextFree[count] | queue[count]]  (#1727: queue) */
    uintptr_t base = (uintptr_t)gPool;
    uintptr_t off = (uintptr_t)(gUsbSize + gWifiSize + gEncoderSize + gSdCircularSize);

    /* Align sample pool start to 4 bytes (uint32_t members) */
    off = (off + 3U) & ~3U;

    uintptr_t nextFreeOff = off + (uintptr_t)gSampleCount * gSampleElementSize;
    /* int16_t needs 2-byte alignment */
    nextFreeOff = (nextFreeOff + 1U) & ~1U;

    /* #1727: the queue's items follow the free list; both are 2-byte, so it
     * stays 2-aligned. */
    uintptr_t queueOff = nextFreeOff + gSampleCount * sizeof(int16_t);

    /* Bounds check (all values are offsets from pool start, not addresses) */
    uintptr_t end = queueOff + gSampleCount * sizeof(uint16_t);
    if (end > gPoolSize) {
        *poolBuf = NULL; *nextFreeBuf = NULL; *queueBuf = NULL;
        *count = 0; *elementSize = 0;
        return;
    }

    *poolBuf = (void*)(base + off);
    *nextFreeBuf = (int16_t*)(base + nextFreeOff);
    *queueBuf = (uint16_t*)(base + queueOff);
    *count = gSampleCount;
    *elementSize = gSampleElementSize;
}

uint32_t StreamingBufferPool_TotalSize(void)  { return gPoolSize; }
uint32_t StreamingBufferPool_UsbSize(void)    { return gUsbSize; }
uint32_t StreamingBufferPool_WifiSize(void)   { return gWifiSize; }
uint32_t StreamingBufferPool_EncoderSize(void) { return gEncoderSize; }
uint32_t StreamingBufferPool_SdCircularSize(void) { return gSdCircularSize; }
uint32_t StreamingBufferPool_SampleCount(void) { return gSampleCount; }
