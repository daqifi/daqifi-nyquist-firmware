/* #1390 r7 (PR #1414 audit r6, HIGH): no reader can reach a freed AIn queue.
 *
 * WHAT WAS WRONG (by reading; never reproduced on a board). START replaces the
 * AIn sample queue (AInSampleList_InitializeExternal: vQueueDelete, then
 * xQueueCreate). PR #1414 made Streaming_ClearStats read that queue through
 * AInSampleList_IsEmpty, and STATS:CLEar runs on a different task from START,
 * at either priority. IsEmpty captured the handle inside a critical section,
 * LEFT it, and then peeked: a reader preempted in that gap could peek a queue
 * START had just deleted. Size() had the same gap, and also read queueSize
 * outside any section, so it could pair a new handle with an old size.
 *
 * THE FIX (r7): the handle and its size change together, only in
 * AInSampleList_Publish / AInSampleList_Detach, and a replaced queue is
 * detached before it is deleted. A reader captures the handle and reads the
 * queue inside ONE critical section.
 *
 * THIS TEST SPLICES THE REAL FUNCTIONS (Publish, Detach, Size, IsEmpty; the
 * Makefile extracts them verbatim and fails the build if it cannot). The
 * Makefile also pins, comment-stripped, that nothing else in AInSample.c
 * writes the handle or the size, and that the grow path is
 * Detach -> delete -> create -> Publish, which is what writer_replace() below
 * runs.
 *
 * THE MODEL. On this single-core part a context switch can only happen where
 * the critical-section nesting returns to 0, so the fake taskEXIT_CRITICAL
 * runs a "preemption" hook exactly there, and so does the fake vQueueDelete
 * when it returns. A deleted fake queue counts any later touch as a violation.
 *
 * Four mutants are kept as code, each of which must FAIL the leg that exists
 * to catch it:
 *
 *   IsEmpty_r6     the r6 reader: capture, leave the section, then read
 *   Size_r6        the r6 Size: size read outside, handle captured, then read
 *   Publish_split  handle and size published in two separate sections
 *   Detach_keep    zeroes the size but leaves the handle published
 */
#include <stdio.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "test_framework.h"

/* ---- fakes for the FreeRTOS surface the spliced code uses ---------------- */
typedef unsigned UBaseType_t;
typedef struct FakeQ { unsigned cap; unsigned count; int deleted; } FakeQ;
typedef FakeQ *QueueHandle_t;

static int crit;               /* critical-section nesting */
static int violations;         /* touches of a deleted queue, or a published delete */
static void (*preempt_hook)(void);
static int in_hook;

static void maybe_preempt(void)
{
    if (preempt_hook != NULL && !in_hook && crit == 0) {
        in_hook = 1;
        preempt_hook();
        in_hook = 0;
    }
}

#define taskENTER_CRITICAL() (crit++)
#define taskEXIT_CRITICAL() do { crit--; maybe_preempt(); } while (0)
#define configASSERT(x) ASSERT_TRUE(x)

static FakeQ g_pool[64];
static unsigned g_pool_used;

static QueueHandle_t xQueueCreate(unsigned n, size_t itemSize)
{
    (void)itemSize;
    FakeQ *q = &g_pool[g_pool_used++ % 64u];
    q->cap = n;
    q->count = 0;
    q->deleted = 0;
    return q;
}

static UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q)
{
    crit++;                     /* the real one nests its own section */
    if (q->deleted) {
        violations++;
    }
    UBaseType_t r = q->count;
    crit--;
    return r;
}

static UBaseType_t uxQueueSpacesAvailable(QueueHandle_t q)
{
    crit++;
    if (q->deleted) {
        violations++;
    }
    UBaseType_t r = q->cap - q->count;
    crit--;
    return r;
}

/* The module's statics, exactly as AInSample.c declares them. */
static QueueHandle_t analogInputsQueue;
static uint32_t queueSize = 0;

static void vQueueDelete(QueueHandle_t q)
{
    if (q == NULL || q == analogInputsQueue) {
        violations++;           /* deleting a queue a reader can still find */
    }
    if (q != NULL) {
        q->deleted = 1;
    }
    maybe_preempt();
}

#include "gen_1390_queue_swap.h"

/* ---- mutants, kept as code ----------------------------------------------- */
static bool IsEmpty_r6(void)
{
    taskENTER_CRITICAL();
    QueueHandle_t q = analogInputsQueue;
    taskEXIT_CRITICAL();
    if (q == NULL) {
        return true;
    }
    return uxQueueMessagesWaiting(q) == 0u;
}

static size_t Size_r6(void)
{
    if (queueSize == 0) {
        return 0;
    }
    taskENTER_CRITICAL();
    QueueHandle_t q = analogInputsQueue;
    taskEXIT_CRITICAL();
    if (q == NULL) {
        return 0;
    }
    return queueSize - uxQueueSpacesAvailable(q);
}

static void Publish_split(QueueHandle_t q, uint32_t size)
{
    taskENTER_CRITICAL();
    analogInputsQueue = q;
    taskEXIT_CRITICAL();
    taskENTER_CRITICAL();
    queueSize = size;
    taskEXIT_CRITICAL();
}

static QueueHandle_t Detach_keep(void)
{
    taskENTER_CRITICAL();
    QueueHandle_t q = analogInputsQueue;
    queueSize = 0;
    taskEXIT_CRITICAL();
    return q;
}

/* ---- the writer: the grow path's order, parameterised ------------------- */
typedef void (*publish_fn)(QueueHandle_t, uint32_t);
typedef QueueHandle_t (*detach_fn)(void);
static publish_fn g_publish = AInSampleList_Publish;
static detach_fn g_detach = AInSampleList_Detach;
static unsigned g_grow_to = 20u;

static void writer_replace(void)
{
    vQueueDelete(g_detach());
    QueueHandle_t grown = xQueueCreate(g_grow_to, sizeof(void *));
    g_publish(grown, g_grow_to);
    g_grow_to += 5u;
}

/* ---- readers run at every preemption point inside the writer ----------- */
static int g_torn;              /* a size that does not match its handle */

static void reader_at_preemption(void)
{
    /* What a reader sees here must be self-consistent: either no queue and
     * size 0, or a live queue whose capacity is the published size. */
    if (analogInputsQueue == NULL ? queueSize != 0u
                                  : (analogInputsQueue->deleted
                                     || queueSize != analogInputsQueue->cap)) {
        g_torn++;
    }
    (void)AInSampleList_IsEmpty();
    (void)AInSampleList_Size();
}

static void setup(unsigned cap, unsigned count)
{
    violations = 0;
    g_torn = 0;
    crit = 0;
    preempt_hook = NULL;
    g_publish = AInSampleList_Publish;
    g_detach = AInSampleList_Detach;
    g_grow_to = cap + 10u;
    QueueHandle_t q = xQueueCreate(cap, sizeof(void *));
    q->count = count;
    AInSampleList_Publish(q, cap);
}

/* ---- reader legs: the writer preempts the reader ------------------------ */
typedef bool (*empty_fn)(void);
typedef size_t (*size_fn)(void);

static int run_isempty(empty_fn f, bool *result)
{
    setup(10u, 3u);
    preempt_hook = writer_replace;
    *result = f();
    preempt_hook = NULL;
    return violations;
}

static int run_size(size_fn f, size_t *result)
{
    setup(10u, 3u);
    preempt_hook = writer_replace;
    *result = f();
    preempt_hook = NULL;
    return violations;
}

TEST(isempty_reads_the_queue_it_captured_before_any_replace)
{
    bool empty = true;
    ASSERT_EQ(run_isempty(AInSampleList_IsEmpty, &empty), 0);
    ASSERT_FALSE(empty);        /* it read the 3 queued samples */
}

TEST(mutant_r6_isempty_peeks_a_deleted_queue)
{
    bool empty = true;
    ASSERT_TRUE(run_isempty(IsEmpty_r6, &empty) > 0);
}

TEST(size_reads_the_queue_it_captured_before_any_replace)
{
    size_t n = 0;
    ASSERT_EQ(run_size(AInSampleList_Size, &n), 0);
    ASSERT_EQ(n, (size_t)3u);
}

TEST(mutant_r6_size_reads_a_deleted_queue)
{
    size_t n = 0;
    ASSERT_TRUE(run_size(Size_r6, &n) > 0);
}

TEST(a_detached_queue_reads_as_empty_and_size_zero)
{
    setup(10u, 3u);
    QueueHandle_t q = AInSampleList_Detach();
    ASSERT_TRUE(AInSampleList_IsEmpty());
    ASSERT_EQ(AInSampleList_Size(), (size_t)0u);
    ASSERT_EQ(queueSize, (uint32_t)0u);
    vQueueDelete(q);
    ASSERT_EQ(violations, 0);
}

/* ---- writer legs: a reader preempts the writer at every point ---------- */
static void run_writer(publish_fn p, detach_fn d)
{
    setup(10u, 3u);
    g_publish = p;
    g_detach = d;
    preempt_hook = reader_at_preemption;
    writer_replace();
    preempt_hook = NULL;
}

TEST(the_grow_path_never_exposes_a_freed_or_torn_queue)
{
    run_writer(AInSampleList_Publish, AInSampleList_Detach);
    ASSERT_EQ(violations, 0);
    ASSERT_EQ(g_torn, 0);
    ASSERT_TRUE(analogInputsQueue != NULL);
    ASSERT_EQ(queueSize, analogInputsQueue->cap);
}

TEST(mutant_split_publish_exposes_a_torn_size)
{
    run_writer(Publish_split, AInSampleList_Detach);
    ASSERT_TRUE(g_torn > 0);
}

TEST(mutant_detach_that_keeps_the_handle_exposes_a_freed_queue)
{
    run_writer(AInSampleList_Publish, Detach_keep);
    ASSERT_TRUE(violations > 0);
}

/* The model itself: a preemption fires only where nesting returns to 0. */
static int g_hook_calls;
static void count_hook(void) { g_hook_calls++; }

TEST(the_fake_preempts_only_at_nesting_zero)
{
    crit = 0;
    g_hook_calls = 0;
    preempt_hook = count_hook;
    taskENTER_CRITICAL();
    taskENTER_CRITICAL();
    taskEXIT_CRITICAL();
    ASSERT_EQ(g_hook_calls, 0);
    taskEXIT_CRITICAL();
    ASSERT_EQ(g_hook_calls, 1);
    preempt_hook = NULL;
}

int main(void)
{
    printf("#1390 r7: AIn queue swap vs its readers\n");
    RUN(isempty_reads_the_queue_it_captured_before_any_replace);
    RUN(mutant_r6_isempty_peeks_a_deleted_queue);
    RUN(size_reads_the_queue_it_captured_before_any_replace);
    RUN(mutant_r6_size_reads_a_deleted_queue);
    RUN(a_detached_queue_reads_as_empty_and_size_zero);
    RUN(the_grow_path_never_exposes_a_freed_or_torn_queue);
    RUN(mutant_split_publish_exposes_a_torn_size);
    RUN(mutant_detach_that_keeps_the_handle_exposes_a_freed_queue);
    RUN(the_fake_preempts_only_at_nesting_zero);
    return TEST_SUMMARY();
}
