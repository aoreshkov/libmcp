/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Hosted threading primitives for the transports (internal): mutex, condition
 * variable, thread and a monotonic clock, over Win32 or POSIX threads.
 * Include after defining _POSIX_C_SOURCE (POSIX) or WIN32_LEAN_AND_MEAN.
 */
#ifndef MCP_TRANSPORT_SYS_H
#define MCP_TRANSPORT_SYS_H

#include "internal.h"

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
typedef struct mcp__mutex {
    SRWLOCK lock;
} mcp__mutex;
typedef struct mcp__cond {
    CONDITION_VARIABLE cond;
} mcp__cond;
/* Must stay in place (not be moved or freed) until joined. */
typedef struct mcp__thread {
    HANDLE handle;
    void (*fn)(void *);
    void *arg;
} mcp__thread;

static inline void mcp__mutex_init(mcp__mutex *m)
{
    InitializeSRWLock(&m->lock);
}
static inline void mcp__mutex_dispose(mcp__mutex *m)
{
    (void)m;
}
static inline void mcp__mutex_lock(mcp__mutex *m)
{
    AcquireSRWLockExclusive(&m->lock);
}
static inline void mcp__mutex_unlock(mcp__mutex *m)
{
    ReleaseSRWLockExclusive(&m->lock);
}
static inline void mcp__cond_init(mcp__cond *c)
{
    InitializeConditionVariable(&c->cond);
}
static inline void mcp__cond_dispose(mcp__cond *c)
{
    (void)c;
}
static inline void mcp__cond_wait(mcp__cond *c, mcp__mutex *m)
{
    SleepConditionVariableSRW(&c->cond, &m->lock, INFINITE, 0);
}
/* Waits at most ms milliseconds (spurious wake-ups possible). */
static inline void mcp__cond_timedwait(mcp__cond *c, mcp__mutex *m, uint32_t ms)
{
    SleepConditionVariableSRW(&c->cond, &m->lock, ms, 0);
}
static inline void mcp__cond_signal(mcp__cond *c)
{
    WakeConditionVariable(&c->cond);
}
static inline void mcp__cond_broadcast(mcp__cond *c)
{
    WakeAllConditionVariable(&c->cond);
}

static unsigned __stdcall mcp__thread_trampoline(void *p)
{
    const mcp__thread *t = p;
    t->fn(t->arg);
    return 0;
}

static inline mcp_status mcp__thread_create(mcp__thread *t, void (*fn)(void *), void *arg)
{
    t->fn = fn;
    t->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, mcp__thread_trampoline, t, 0, NULL);
    if (h == 0) {
        return MCP_ERR_IO;
    }
    t->handle = (HANDLE)h;
    return MCP_OK;
}
static inline void mcp__thread_join(mcp__thread *t)
{
    WaitForSingleObject(t->handle, INFINITE);
    CloseHandle(t->handle);
}
static inline uint64_t mcp__mono_ms(void)
{
    return (uint64_t)GetTickCount64();
}
#else
typedef struct mcp__mutex {
    pthread_mutex_t lock;
} mcp__mutex;
typedef struct mcp__cond {
    pthread_cond_t cond;
} mcp__cond;
/* Must stay in place (not be moved or freed) until joined. */
typedef struct mcp__thread {
    pthread_t handle;
    void (*fn)(void *);
    void *arg;
} mcp__thread;

static inline void mcp__mutex_init(mcp__mutex *m)
{
    pthread_mutex_init(&m->lock, NULL);
}
static inline void mcp__mutex_dispose(mcp__mutex *m)
{
    pthread_mutex_destroy(&m->lock);
}
static inline void mcp__mutex_lock(mcp__mutex *m)
{
    pthread_mutex_lock(&m->lock);
}
static inline void mcp__mutex_unlock(mcp__mutex *m)
{
    pthread_mutex_unlock(&m->lock);
}
static inline void mcp__cond_init(mcp__cond *c)
{
    pthread_cond_init(&c->cond, NULL);
}
static inline void mcp__cond_dispose(mcp__cond *c)
{
    pthread_cond_destroy(&c->cond);
}
static inline void mcp__cond_wait(mcp__cond *c, mcp__mutex *m)
{
    pthread_cond_wait(&c->cond, &m->lock);
}
static inline void mcp__cond_timedwait(mcp__cond *c, mcp__mutex *m, uint32_t ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ms / 1000u);
    ts.tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    (void)pthread_cond_timedwait(&c->cond, &m->lock, &ts);
}
static inline void mcp__cond_signal(mcp__cond *c)
{
    pthread_cond_signal(&c->cond);
}
static inline void mcp__cond_broadcast(mcp__cond *c)
{
    pthread_cond_broadcast(&c->cond);
}

static void *mcp__thread_trampoline(void *p)
{
    const mcp__thread *t = p;
    t->fn(t->arg);
    return NULL;
}

static inline mcp_status mcp__thread_create(mcp__thread *t, void (*fn)(void *), void *arg)
{
    t->fn = fn;
    t->arg = arg;
    return pthread_create(&t->handle, NULL, mcp__thread_trampoline, t) == 0 ? MCP_OK : MCP_ERR_IO;
}
static inline void mcp__thread_join(mcp__thread *t)
{
    (void)pthread_join(t->handle, NULL);
}
static inline uint64_t mcp__mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
#endif

#endif /* MCP_TRANSPORT_SYS_H */
