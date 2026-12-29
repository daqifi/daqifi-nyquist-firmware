/* ==========================================================================
 * test_1787_give_yields.c -- issue #1787
 *
 * SCPI_ResponseBuf_Give (SCPIInterface.c) must YIELD after giving the shared
 * SCPI response buffer.
 *
 * Why the give alone is not enough (V, both in this repo's sources):
 *  - FreeRTOS_tasks.c xTaskPriorityDisinherit lowers an inherited priority
 *    only when the holder holds no mutex at all ("Only disinherit if no other
 *    mutexes are held"). WifiTask runs every TCP command inside
 *    gProcessStateMutex (wifi_manager.c wifi_manager_ProcessStateImpl), so
 *    after a USB wait it keeps USB's priority 7 through the give.
 *  - FreeRTOS_tasks.c xTaskRemoveFromEventList requests a switch only when the
 *    woken task's priority is strictly HIGHER than the running task's. At
 *    7 == 7 there is none, and the next queued TCP command took the buffer
 *    back in the same tick. On hardware a USB query waited 30.7 s.
 *
 * The SHIPPED function is spliced out of SCPIInterface.c by the Makefile
 * (gen_1787_give.h). xSemaphoreGive and taskYIELD are recorded, so the test
 * pins the order: give, THEN yield, on every give. Without the yield line the
 * first case FAILS.
 * ========================================================================== */

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "test_framework.h"

typedef void * SemaphoreHandle_t;

static char gLog[64];
static void LogOp(char op) {
    size_t n = strlen(gLog);
    if (n + 1u < sizeof(gLog)) {
        gLog[n] = op;
        gLog[n + 1u] = '\0';
    }
}
static int xSemaphoreGive(SemaphoreHandle_t h) { (void) h; LogOp('G'); return 1; }
/* unused: so the pre-fix function, which never yields, still builds and has
 * to FAIL. */
__attribute__((unused)) static void taskYIELD(void) { LogOp('Y'); }

static int gMutexObj;
static SemaphoreHandle_t gScpiRespMutex;

#include "gen_1787_give.h"

static void give_then_yield(void) {
    gLog[0] = '\0';
    gScpiRespMutex = &gMutexObj;
    SCPI_ResponseBuf_Give();
    ASSERT_TRUE(strcmp(gLog, "GY") == 0);
    if (strcmp(gLog, "GY") != 0) {
        printf("    ops: '%s' (want 'GY')\n", gLog);
    }
}

static void every_give_yields(void) {
    gLog[0] = '\0';
    gScpiRespMutex = &gMutexObj;
    for (int i = 0; i < 3; i++) {
        SCPI_ResponseBuf_Give();
    }
    ASSERT_TRUE(strcmp(gLog, "GYGYGY") == 0);
}

/* No buffer, nothing to give: no yield either. */
static void no_mutex_no_ops(void) {
    gLog[0] = '\0';
    gScpiRespMutex = NULL;
    SCPI_ResponseBuf_Give();
    ASSERT_EQ(0, (int) strlen(gLog));
}

int main(void) {
    printf("#1787 SCPI_ResponseBuf_Give yields to an equal-priority waiter\n");
    RUN(give_then_yield);
    RUN(every_give_yields);
    RUN(no_mutex_no_ops);
    return TEST_SUMMARY();
}
