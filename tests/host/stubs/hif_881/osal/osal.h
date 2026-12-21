#ifndef HIF881_OSAL_H
#define HIF881_OSAL_H
/* #881 host-test stub: a counting semaphore that never blocks. */
#include <stdint.h>
typedef void *OSAL_SEM_HANDLE_TYPE;
typedef enum { OSAL_RESULT_FALSE = 0, OSAL_RESULT_FAIL = 0, OSAL_RESULT_TRUE = 1, OSAL_RESULT_SUCCESS = 1 } OSAL_RESULT;
typedef enum { OSAL_SEM_TYPE_BINARY, OSAL_SEM_TYPE_COUNTING } OSAL_SEM_TYPE;
#define OSAL_WAIT_FOREVER 0xFFFFFFFFu
static inline OSAL_RESULT OSAL_SEM_Create(OSAL_SEM_HANDLE_TYPE *s, OSAL_SEM_TYPE t, uint8_t max, uint8_t init)
{ static int sem; (void)t; (void)max; (void)init; *s = &sem; return OSAL_RESULT_TRUE; }
static inline OSAL_RESULT OSAL_SEM_Delete(OSAL_SEM_HANDLE_TYPE *s) { *s = 0; return OSAL_RESULT_TRUE; }
static inline OSAL_RESULT OSAL_SEM_Pend(OSAL_SEM_HANDLE_TYPE *s, uint32_t w) { (void)s; (void)w; return OSAL_RESULT_TRUE; }
static inline OSAL_RESULT OSAL_SEM_Post(OSAL_SEM_HANDLE_TYPE *s) { (void)s; return OSAL_RESULT_TRUE; }
/* nmspi.c's bus lock (test_881_spi_socket.c): single-threaded, never blocks. */
typedef void *OSAL_MUTEX_HANDLE_TYPE;
static inline OSAL_RESULT OSAL_MUTEX_Create(OSAL_MUTEX_HANDLE_TYPE *m) { static int mtx; *m = &mtx; return OSAL_RESULT_TRUE; }
static inline OSAL_RESULT OSAL_MUTEX_Delete(OSAL_MUTEX_HANDLE_TYPE *m) { *m = 0; return OSAL_RESULT_TRUE; }
/* osal_mutex_hook observes lock (1) and unlock (0), like osal_crit_hook. */
static void (*osal_mutex_hook)(int locking);
static inline OSAL_RESULT OSAL_MUTEX_Lock(OSAL_MUTEX_HANDLE_TYPE *m, uint32_t w)
{ (void)m; (void)w; if (osal_mutex_hook) osal_mutex_hook(1); return OSAL_RESULT_TRUE; }
static inline OSAL_RESULT OSAL_MUTEX_Unlock(OSAL_MUTEX_HANDLE_TYPE *m)
{ (void)m; if (osal_mutex_hook) osal_mutex_hook(0); return OSAL_RESULT_TRUE; }
/* #1428 r10: socket.c's discard count is a critical section. A test may set
 * osal_crit_hook to observe entry (1) and exit (0); nothing else happens. */
typedef enum { OSAL_CRIT_TYPE_LOW, OSAL_CRIT_TYPE_HIGH } OSAL_CRIT_TYPE;
typedef int OSAL_CRITSECT_DATA_TYPE;
static void (*osal_crit_hook)(int entering);
static inline OSAL_CRITSECT_DATA_TYPE OSAL_CRIT_Enter(OSAL_CRIT_TYPE t)
{ (void)t; if (osal_crit_hook) osal_crit_hook(1); return 0; }
static inline void OSAL_CRIT_Leave(OSAL_CRIT_TYPE t, OSAL_CRITSECT_DATA_TYPE s)
{ (void)t; (void)s; if (osal_crit_hook) osal_crit_hook(0); }
#endif
