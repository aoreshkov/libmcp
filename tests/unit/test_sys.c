/* SPDX-License-Identifier: Apache-2.0 */
/* The transports' threading layer (src/transport/sys.h). */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DARWIN_C_SOURCE
#endif

#include "sys.h"
#include "utest.h"

UTEST(sys, timed_wait_times_out)
{
    kamak__mutex mu;
    kamak__cond cv;
    kamak__mutex_init(&mu);
    kamak__cond_init(&cv);
#if defined(__linux__)
    /* A wall-clock step must not stretch the wait. */
    EXPECT_TRUE(cv.clock == CLOCK_MONOTONIC);
#endif
    kamak__mutex_lock(&mu);
    uint64_t start = kamak__mono_ms();
    uint64_t now = start;
    /* Spurious wake-ups are allowed: wait until 50 ms have passed. */
    while (now - start < 50) {
        kamak__cond_timedwait(&cv, &mu, (uint32_t)(50 - (now - start)));
        now = kamak__mono_ms();
    }
    kamak__mutex_unlock(&mu);
    EXPECT_GE(now - start, (uint64_t)50);
    EXPECT_LT(now - start, (uint64_t)5000);
    kamak__cond_dispose(&cv);
    kamak__mutex_dispose(&mu);
}
