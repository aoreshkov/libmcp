/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Hosted threading primitives for the transports (internal): mutex, condition
 * variable, thread and a monotonic clock, over Win32 or POSIX threads.
 * Include after defining _POSIX_C_SOURCE (POSIX, plus _DARWIN_C_SOURCE on
 * Apple) or WIN32_LEAN_AND_MEAN.
 */
#ifndef KAMAK_TRANSPORT_SYS_H
#define KAMAK_TRANSPORT_SYS_H

#include "internal.h"
#include "platform.h"

#if defined(__APPLE__) && defined(_POSIX_C_SOURCE) && !defined(_DARWIN_C_SOURCE)
#  error "define _DARWIN_C_SOURCE before including sys.h (pthread_cond_timedwait_relative_np)"
#endif

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <process.h>
#  include <windows.h>
#else
#  include <errno.h>
#  include <pthread.h>
#  include <time.h>
#endif

#if defined(_WIN32)
typedef struct kamak__mutex {
    SRWLOCK lock;
} kamak__mutex;
typedef struct kamak__cond {
    CONDITION_VARIABLE cond;
} kamak__cond;
/* Must stay in place (not be moved or freed) until joined. */
typedef struct kamak__thread {
    HANDLE handle;
    void (*fn)(void *);
    void *arg;
} kamak__thread;

static inline void kamak__mutex_init(kamak__mutex *m)
{
    InitializeSRWLock(&m->lock);
}
static inline void kamak__mutex_dispose(kamak__mutex *m)
{
    (void)m;
}
static inline void kamak__mutex_lock(kamak__mutex *m)
{
    AcquireSRWLockExclusive(&m->lock);
}
static inline void kamak__mutex_unlock(kamak__mutex *m)
{
    ReleaseSRWLockExclusive(&m->lock);
}
static inline void kamak__cond_init(kamak__cond *c)
{
    InitializeConditionVariable(&c->cond);
}
static inline void kamak__cond_dispose(kamak__cond *c)
{
    (void)c;
}
static inline void kamak__cond_wait(kamak__cond *c, kamak__mutex *m)
{
    SleepConditionVariableSRW(&c->cond, &m->lock, INFINITE, 0);
}
/* Waits at most ms milliseconds (spurious wake-ups possible). */
static inline void kamak__cond_timedwait(kamak__cond *c, kamak__mutex *m, uint32_t ms)
{
    SleepConditionVariableSRW(&c->cond, &m->lock, ms, 0);
}
static inline void kamak__cond_signal(kamak__cond *c)
{
    WakeConditionVariable(&c->cond);
}
static inline void kamak__cond_broadcast(kamak__cond *c)
{
    WakeAllConditionVariable(&c->cond);
}

static unsigned __stdcall kamak__thread_trampoline(void *p)
{
    const kamak__thread *t = p;
    t->fn(t->arg);
    return 0;
}

static inline kamak_status kamak__thread_create(kamak__thread *t, void (*fn)(void *), void *arg)
{
    t->fn = fn;
    t->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, kamak__thread_trampoline, t, 0, NULL);
    if (h == 0) {
        return KAMAK_ERR_IO;
    }
    t->handle = (HANDLE)h;
    return KAMAK_OK;
}
static inline void kamak__thread_join(kamak__thread *t)
{
    WaitForSingleObject(t->handle, INFINITE);
    CloseHandle(t->handle);
}
#else
typedef struct kamak__mutex {
    pthread_mutex_t lock;
} kamak__mutex;
typedef struct kamak__cond {
    pthread_cond_t cond;
#  if !defined(__APPLE__)
    clockid_t clock; /* the clock of timed waits' absolute deadlines */
#  endif
} kamak__cond;
/* Must stay in place (not be moved or freed) until joined. */
typedef struct kamak__thread {
    pthread_t handle;
    void (*fn)(void *);
    void *arg;
} kamak__thread;

static inline void kamak__mutex_init(kamak__mutex *m)
{
    pthread_mutex_init(&m->lock, NULL);
}
static inline void kamak__mutex_dispose(kamak__mutex *m)
{
    pthread_mutex_destroy(&m->lock);
}
static inline void kamak__mutex_lock(kamak__mutex *m)
{
    pthread_mutex_lock(&m->lock);
}
static inline void kamak__mutex_unlock(kamak__mutex *m)
{
    pthread_mutex_unlock(&m->lock);
}
/* Timed waits use the monotonic clock where the condvar can, so a wall-clock
 * step does not stretch them; macOS waits for a relative time instead. */
static inline void kamak__cond_init(kamak__cond *c)
{
#  if defined(__APPLE__)
    pthread_cond_init(&c->cond, NULL);
#  else
    pthread_condattr_t attr;
    c->clock = CLOCK_REALTIME;
    if (pthread_condattr_init(&attr) == 0) {
        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&c->cond, &attr) == 0) {
            c->clock = CLOCK_MONOTONIC;
            pthread_condattr_destroy(&attr);
            return;
        }
        pthread_condattr_destroy(&attr);
    }
    pthread_cond_init(&c->cond, NULL);
#  endif
}
static inline void kamak__cond_dispose(kamak__cond *c)
{
    pthread_cond_destroy(&c->cond);
}
static inline void kamak__cond_wait(kamak__cond *c, kamak__mutex *m)
{
    pthread_cond_wait(&c->cond, &m->lock);
}
/* Waits at most ms milliseconds (spurious wake-ups possible). */
static inline void kamak__cond_timedwait(kamak__cond *c, kamak__mutex *m, uint32_t ms)
{
#  if defined(__APPLE__)
    struct timespec rel = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    (void)pthread_cond_timedwait_relative_np(&c->cond, &m->lock, &rel);
#  else
    struct timespec ts;
    if (clock_gettime(c->clock, &ts) != 0) {
        /* No deadline to wait for: return at once, as a spurious wake-up. */
        return;
    }
    ts.tv_sec += (time_t)(ms / 1000u);
    ts.tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    (void)pthread_cond_timedwait(&c->cond, &m->lock, &ts);
#  endif
}
static inline void kamak__cond_signal(kamak__cond *c)
{
    pthread_cond_signal(&c->cond);
}
static inline void kamak__cond_broadcast(kamak__cond *c)
{
    pthread_cond_broadcast(&c->cond);
}

static void *kamak__thread_trampoline(void *p)
{
    const kamak__thread *t = p;
    t->fn(t->arg);
    return NULL;
}

static inline kamak_status kamak__thread_create(kamak__thread *t, void (*fn)(void *), void *arg)
{
    t->fn = fn;
    t->arg = arg;
    return pthread_create(&t->handle, NULL, kamak__thread_trampoline, t) == 0 ? KAMAK_OK
                                                                              : KAMAK_ERR_IO;
}
static inline void kamak__thread_join(kamak__thread *t)
{
    (void)pthread_join(t->handle, NULL);
}
#endif

static inline uint64_t kamak__mono_ms(void)
{
    return kamak__os_mono_ms();
}

#endif /* KAMAK_TRANSPORT_SYS_H */
