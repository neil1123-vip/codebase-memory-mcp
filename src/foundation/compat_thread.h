/*
 * compat_thread.h — Portable threading: pthreads on POSIX, Win32 threads on Windows.
 *
 * Provides: thread create/join, mutex, aligned allocation.
 * All have zero overhead on POSIX (thin inlines or macros).
 */
#ifndef CBM_COMPAT_THREAD_H
#define CBM_COMPAT_THREAD_H

#include <stddef.h>
#include <stdint.h>

/* ── Thread ───────────────────────────────────────────────────── */

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef struct {
    HANDLE handle;
} cbm_thread_t;

#else /* POSIX */

#include <pthread.h>

typedef struct {
    pthread_t handle;
} cbm_thread_t;

#endif

/* Create a thread with the given stack size (0 = OS default).
 * fn receives arg. Returns 0 on success. */
int cbm_thread_create(cbm_thread_t *t, size_t stack_size, void *(*fn)(void *), void *arg);

/* Wait for thread to finish. Returns 0 on success. */
int cbm_thread_join(cbm_thread_t *t);

/* For owners that cannot return an outstanding join to their caller (e.g.
 * a worker referencing the caller's stack). Never discard a live thread. */
void cbm_thread_join_required(cbm_thread_t *t);

#ifdef CBM_ENABLE_TEST_SEAMS
/* Only affects calls made by the current thread. Returns the unused count. */
int cbm_thread_fail_creates_for_testing(int count);
int cbm_thread_fail_joins_for_testing(int count);
int cbm_thread_fail_detaches_for_testing(int count);
#endif

/* Detach thread so resources are freed on exit. Returns 0 on success. */
int cbm_thread_detach(cbm_thread_t *t);

/* ── Mutex ────────────────────────────────────────────────────── */

#ifdef _WIN32

typedef struct {
    CRITICAL_SECTION cs;
} cbm_mutex_t;
typedef CONDITION_VARIABLE cbm_cond_t;

#else

typedef struct {
    pthread_mutex_t mtx;
} cbm_mutex_t;
typedef pthread_cond_t cbm_cond_t;

#endif

void cbm_mutex_init(cbm_mutex_t *m);
void cbm_mutex_lock(cbm_mutex_t *m);
void cbm_mutex_unlock(cbm_mutex_t *m);
void cbm_mutex_destroy(cbm_mutex_t *m);

/* Hold the mutex for both wait and broadcast. Recheck the predicate after
 * every wake. Deadlines use cbm_now_ms(), UINT64_MAX waits indefinitely.
 * Returns 0 for a wake, ETIMEDOUT for expiry, another errno on failure. */
int cbm_cond_init(cbm_cond_t *cond);
int cbm_cond_wait_until(cbm_cond_t *cond, cbm_mutex_t *mutex, uint64_t deadline_ms);
void cbm_cond_broadcast(cbm_cond_t *cond);
void cbm_cond_destroy(cbm_cond_t *cond);

/* ── Aligned allocation ───────────────────────────────────────── */

/* Allocate size bytes aligned to alignment boundary.
 * Returns 0 on success, non-zero on failure. *ptr receives the allocation. */
int cbm_aligned_alloc(void **ptr, size_t alignment, size_t size);

/* Free memory from cbm_aligned_alloc. */
void cbm_aligned_free(void *ptr);

#endif /* CBM_COMPAT_THREAD_H */
