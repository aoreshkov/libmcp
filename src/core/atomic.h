/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Minimal atomics (internal): a reference count, a flag and a spinlock.
 *
 * Built on compiler intrinsics rather than <stdatomic.h> because MSVC's C11
 * atomics are still experimental. Every operation is sequentially consistent;
 * the engine uses them only on cold paths (request registration, cancellation).
 * Freestanding-clean: no OS calls.
 */
#ifndef KAMAK_ATOMIC_H
#define KAMAK_ATOMIC_H

#include "internal.h"

#if defined(_MSC_VER) && !defined(__clang__)
#  include <intrin.h>
typedef struct kamak__atomic {
    volatile long v;
} kamak__atomic;

static inline long kamak__atomic_load(const kamak__atomic *a)
{
    /* A read-modify-write of 0 is a sequentially consistent load. */
    return _InterlockedOr((volatile long *)&a->v, 0);
}
static inline void kamak__atomic_store(kamak__atomic *a, long value)
{
    (void)_InterlockedExchange(&a->v, value);
}
/* Returns the new value. */
static inline long kamak__atomic_add(kamak__atomic *a, long delta)
{
    return _InterlockedExchangeAdd(&a->v, delta) + delta;
}
/* Returns the previous value. */
static inline long kamak__atomic_exchange(kamak__atomic *a, long value)
{
    return _InterlockedExchange(&a->v, value);
}
static inline bool kamak__atomic_cas(kamak__atomic *a, long expected, long desired)
{
    return _InterlockedCompareExchange(&a->v, desired, expected) == expected;
}
static inline void kamak__cpu_relax(void)
{
#  if defined(_M_X64) || defined(_M_IX86)
    _mm_pause();
#  elif defined(_M_ARM64) || defined(_M_ARM)
    __yield();
#  endif
}
#elif defined(__GNUC__) || defined(__clang__)
typedef struct kamak__atomic {
    long v;
} kamak__atomic;

static inline long kamak__atomic_load(const kamak__atomic *a)
{
    return __atomic_load_n(&a->v, __ATOMIC_SEQ_CST);
}
static inline void kamak__atomic_store(kamak__atomic *a, long value)
{
    __atomic_store_n(&a->v, value, __ATOMIC_SEQ_CST);
}
static inline long kamak__atomic_add(kamak__atomic *a, long delta)
{
    return __atomic_add_fetch(&a->v, delta, __ATOMIC_SEQ_CST);
}
static inline long kamak__atomic_exchange(kamak__atomic *a, long value)
{
    return __atomic_exchange_n(&a->v, value, __ATOMIC_SEQ_CST);
}
static inline bool kamak__atomic_cas(kamak__atomic *a, long expected, long desired)
{
    return __atomic_compare_exchange_n(&a->v, &expected, desired, false, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
}
static inline void kamak__cpu_relax(void)
{
#  if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#  elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#  endif
}
#else
#  error "libkamak needs GCC/Clang __atomic builtins or MSVC Interlocked intrinsics"
#endif

#define KAMAK__ATOMIC_INIT(x) {(x)}

/* Test-and-test-and-set spinlock for very short critical sections. */
typedef struct kamak__spinlock {
    kamak__atomic locked;
} kamak__spinlock;

static inline void kamak__spin_lock(kamak__spinlock *l)
{
    for (;;) {
        if (kamak__atomic_exchange(&l->locked, 1) == 0) {
            return;
        }
        while (kamak__atomic_load(&l->locked) != 0) {
            kamak__cpu_relax();
        }
    }
}

static inline void kamak__spin_unlock(kamak__spinlock *l)
{
    kamak__atomic_store(&l->locked, 0);
}

#endif /* KAMAK_ATOMIC_H */
