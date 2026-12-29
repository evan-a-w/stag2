#ifndef STAG_SYNC_H
#define STAG_SYNC_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>

typedef struct {
    SRWLOCK lock;
} stag_mutex_t;

#define STAG_MUTEX_INITIALIZER { SRWLOCK_INIT }

static inline int stag_mutex_init(stag_mutex_t *m) {
    InitializeSRWLock(&m->lock);
    return 0;
}

static inline void stag_mutex_destroy(stag_mutex_t *m) {
    (void)m;
}

static inline void stag_mutex_lock(stag_mutex_t *m) {
    AcquireSRWLockExclusive(&m->lock);
}

static inline void stag_mutex_unlock(stag_mutex_t *m) {
    ReleaseSRWLockExclusive(&m->lock);
}

typedef struct {
    CONDITION_VARIABLE cv;
} stag_cond_t;

static inline int stag_cond_init(stag_cond_t *c) {
    InitializeConditionVariable(&c->cv);
    return 0;
}

/* Windows SleepConditionVariableSRW timeouts are natively monotonic ms. */
static inline int stag_cond_init_monotonic(stag_cond_t *c) {
    InitializeConditionVariable(&c->cv);
    return 0;
}

static inline void stag_cond_destroy(stag_cond_t *c) {
    (void)c;
}

static inline void stag_cond_signal(stag_cond_t *c) {
    WakeConditionVariable(&c->cv);
}

static inline void stag_cond_broadcast(stag_cond_t *c) {
    WakeAllConditionVariable(&c->cv);
}

static inline void stag_cond_wait(stag_cond_t *c, stag_mutex_t *m) {
    (void)SleepConditionVariableSRW(&c->cv, &m->lock, INFINITE, 0);
}

typedef struct {
    uint64_t end_ms;
} stag_deadline_t;

static inline stag_deadline_t stag_deadline_after_ms(uint64_t timeout_ms) {
    uint64_t now = GetTickCount64();
    uint64_t end = timeout_ms > UINT64_MAX - now ? UINT64_MAX : now + timeout_ms;
    stag_deadline_t d = { end };
    return d;
}

/* Returns true if woken before deadline (including spurious wakeups),
   false on timeout or error. */
static inline bool stag_cond_timedwait_until(stag_cond_t *c,
                                             stag_mutex_t *m,
                                             stag_deadline_t deadline) {
    uint64_t now = GetTickCount64();
    if (now >= deadline.end_ms) return false;
    uint64_t rem = deadline.end_ms - now;
    /* Never pass INFINITE (0xffffffffu) by accident for huge timeouts. */
    DWORD wait_ms = rem >= UINT64_C(0xffffffff) ? (DWORD)0xfffffffeu : (DWORD)rem;
    if (SleepConditionVariableSRW(&c->cv, &m->lock, wait_ms, 0)) {
        return true;
    }
    if (GetLastError() == ERROR_TIMEOUT) {
        return GetTickCount64() < deadline.end_ms;
    }
    return false;
}

typedef struct {
    HANDLE handle;
} stag_thread_t;

typedef struct {
    void *(*fn)(void *);
    void *arg;
} stag_thread_start_t;

static inline unsigned __stdcall stag_thread_trampoline(void *param) {
    stag_thread_start_t start = *(stag_thread_start_t *)param;
    free(param);
    (void)start.fn(start.arg);
    return 0u;
}

static inline int stag_thread_create(stag_thread_t *t, void *(*fn)(void *), void *arg) {
    stag_thread_start_t *start = (stag_thread_start_t *)malloc(sizeof *start);
    if (!start) return -1;
    start->fn = fn;
    start->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, stag_thread_trampoline, start, 0, NULL);
    if (h == 0) {
        free(start);
        return -1;
    }
    t->handle = (HANDLE)h;
    return 0;
}

static inline int stag_thread_join(stag_thread_t t) {
    DWORD rc = WaitForSingleObject(t.handle, INFINITE);
    CloseHandle(t.handle);
    return rc == WAIT_OBJECT_0 ? 0 : -1;
}

static inline void stag_sleep_ms(uint32_t ms) {
    Sleep((DWORD)ms);
}

static inline void stag_thread_yield(void) {
    (void)SwitchToThread();
}

#else

#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>

#if defined(CLOCK_MONOTONIC) && !defined(__APPLE__)
#define STAG_SYNC_WAIT_CLOCK CLOCK_MONOTONIC
#define STAG_SYNC_USE_MONOTONIC_COND 1
#else
#define STAG_SYNC_WAIT_CLOCK CLOCK_REALTIME
#define STAG_SYNC_USE_MONOTONIC_COND 0
#endif

typedef struct {
    pthread_mutex_t lock;
} stag_mutex_t;

#define STAG_MUTEX_INITIALIZER { PTHREAD_MUTEX_INITIALIZER }

static inline int stag_mutex_init(stag_mutex_t *m) {
    return pthread_mutex_init(&m->lock, NULL);
}

static inline void stag_mutex_destroy(stag_mutex_t *m) {
    (void)pthread_mutex_destroy(&m->lock);
}

static inline void stag_mutex_lock(stag_mutex_t *m) {
    (void)pthread_mutex_lock(&m->lock);
}

static inline void stag_mutex_unlock(stag_mutex_t *m) {
    (void)pthread_mutex_unlock(&m->lock);
}

typedef struct {
    pthread_cond_t cv;
} stag_cond_t;

static inline int stag_cond_init(stag_cond_t *c) {
    return pthread_cond_init(&c->cv, NULL);
}

static inline int stag_cond_init_monotonic(stag_cond_t *c) {
#if STAG_SYNC_USE_MONOTONIC_COND
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) return -1;
    int rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (rc == 0) rc = pthread_cond_init(&c->cv, &attr);
    (void)pthread_condattr_destroy(&attr);
    return rc;
#else
    return pthread_cond_init(&c->cv, NULL);
#endif
}

static inline void stag_cond_destroy(stag_cond_t *c) {
    (void)pthread_cond_destroy(&c->cv);
}

static inline void stag_cond_signal(stag_cond_t *c) {
    (void)pthread_cond_signal(&c->cv);
}

static inline void stag_cond_broadcast(stag_cond_t *c) {
    (void)pthread_cond_broadcast(&c->cv);
}

static inline void stag_cond_wait(stag_cond_t *c, stag_mutex_t *m) {
    (void)pthread_cond_wait(&c->cv, &m->lock);
}

typedef struct {
    struct timespec ts;
    bool valid;
} stag_deadline_t;

static inline stag_deadline_t stag_deadline_after_ms(uint64_t timeout_ms) {
    stag_deadline_t d;
    d.ts.tv_sec = 0;
    d.ts.tv_nsec = 0;
    d.valid = (clock_gettime(STAG_SYNC_WAIT_CLOCK, &d.ts) == 0);
    if (d.valid) {
        uint64_t add_sec = timeout_ms / UINT64_C(1000);
        uint64_t add_nsec = (timeout_ms % UINT64_C(1000)) * UINT64_C(1000000);
        uint64_t total_nsec = (uint64_t)d.ts.tv_nsec + add_nsec;
        add_sec += total_nsec / UINT64_C(1000000000);
        d.ts.tv_nsec = (long)(total_nsec % UINT64_C(1000000000));
        uint64_t cur_sec = d.ts.tv_sec > 0 ? (uint64_t)d.ts.tv_sec : 0u;
        if (add_sec > (uint64_t)INT64_MAX - cur_sec) {
            d.ts.tv_sec = (time_t)INT64_MAX;
        } else {
            d.ts.tv_sec = (time_t)(cur_sec + add_sec);
        }
    }
    return d;
}

static inline bool stag_cond_timedwait_until(stag_cond_t *c,
                                             stag_mutex_t *m,
                                             stag_deadline_t deadline) {
    if (!deadline.valid) return false;
    return pthread_cond_timedwait(&c->cv, &m->lock, &deadline.ts) == 0;
}

typedef struct {
    pthread_t handle;
} stag_thread_t;

static inline int stag_thread_create(stag_thread_t *t, void *(*fn)(void *), void *arg) {
    return pthread_create(&t->handle, NULL, fn, arg) == 0 ? 0 : -1;
}

static inline int stag_thread_join(stag_thread_t t) {
    return pthread_join(t.handle, NULL) == 0 ? 0 : -1;
}

static inline void stag_sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    (void)nanosleep(&ts, NULL);
}

static inline void stag_thread_yield(void) {
    (void)sched_yield();
}

#endif /* _WIN32 */

#endif /* STAG_SYNC_H */
