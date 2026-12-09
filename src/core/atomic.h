/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Minimal atomics (internal): a reference count, a flag and a spinlock.
 *
 * Built on compiler intrinsics rather than <stdatomic.h> because MSVC's C11
 * atomics are still experimental. Every operation is sequentially consistent;
 * the engine uses them only on cold paths (request registration, cancellation).
 * Freestanding-clean: no OS calls.
 */
#ifndef MCP_ATOMIC_H
#define MCP_ATOMIC_H

#include "internal.h"

#if defined(_MSC_VER) && !defined(__clang__)
#  include <intrin.h>
typedef struct mcp__atomic {
    volatile long v;
} mcp__atomic;

static inline long mcp__atomic_load(const mcp__atomic *a)
{
    /* A read-modify-write of 0 is a sequentially consistent load. */
    return _InterlockedOr((volatile long *)&a->v, 0);
}
static inline void mcp__atomic_store(mcp__atomic *a, long value)
{
    (void)_InterlockedExchange(&a->v, value);
}
/* Returns the new value. */
static inline long mcp__atomic_add(mcp__atomic *a, long delta)
{
    return _InterlockedExchangeAdd(&a->v, delta) + delta;
}
/* Returns the previous value. */
static inline long mcp__atomic_exchange(mcp__atomic *a, long value)
{
    return _InterlockedExchange(&a->v, value);
}
static inline bool mcp__atomic_cas(mcp__atomic *a, long expected, long desired)
{
    return _InterlockedCompareExchange(&a->v, desired, expected) == expected;
}
static inline void mcp__cpu_relax(void)
{
#  if defined(_M_X64) || defined(_M_IX86)
    _mm_pause();
#  elif defined(_M_ARM64) || defined(_M_ARM)
    __yield();
#  endif
}
#elif defined(__GNUC__) || defined(__clang__)
typedef struct mcp__atomic {
    long v;
} mcp__atomic;

static inline long mcp__atomic_load(const mcp__atomic *a)
{
    return __atomic_load_n(&a->v, __ATOMIC_SEQ_CST);
}
static inline void mcp__atomic_store(mcp__atomic *a, long value)
{
    __atomic_store_n(&a->v, value, __ATOMIC_SEQ_CST);
}
static inline long mcp__atomic_add(mcp__atomic *a, long delta)
{
    return __atomic_add_fetch(&a->v, delta, __ATOMIC_SEQ_CST);
}
static inline long mcp__atomic_exchange(mcp__atomic *a, long value)
{
    return __atomic_exchange_n(&a->v, value, __ATOMIC_SEQ_CST);
}
static inline bool mcp__atomic_cas(mcp__atomic *a, long expected, long desired)
{
    return __atomic_compare_exchange_n(&a->v, &expected, desired, false, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
}
static inline void mcp__cpu_relax(void)
{
#  if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#  elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#  endif
}
#else
#  error "libmcp needs GCC/Clang __atomic builtins or MSVC Interlocked intrinsics"
#endif

#define MCP__ATOMIC_INIT(x) {(x)}

/* Test-and-test-and-set spinlock for very short critical sections. */
typedef struct mcp__spinlock {
    mcp__atomic locked;
} mcp__spinlock;

static inline void mcp__spin_lock(mcp__spinlock *l)
{
    for (;;) {
        if (mcp__atomic_exchange(&l->locked, 1) == 0) {
            return;
        }
        while (mcp__atomic_load(&l->locked) != 0) {
            mcp__cpu_relax();
        }
    }
}

static inline void mcp__spin_unlock(mcp__spinlock *l)
{
    mcp__atomic_store(&l->locked, 0);
}

#endif /* MCP_ATOMIC_H */
