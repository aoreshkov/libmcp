/* SPDX-License-Identifier: Apache-2.0 */
/* Platform layer: CSPRNG, wall clock and monotonic clock. */
/* Feature-test macro for getrandom, arc4random_buf and clock_gettime. */
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#  define _DEFAULT_SOURCE 1 // NOLINT(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#endif

#include "platform.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>

// bcrypt.h needs the types from windows.h.
#  include <bcrypt.h>
#  if defined(_MSC_VER)
#    pragma comment(lib, "bcrypt")
#  endif
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#  include <stdlib.h>
#  include <time.h>
#  define KAMAK__HAVE_ARC4RANDOM 1
#else
#  include <errno.h>
#  include <sys/random.h>
#  include <time.h>
#endif

kamak_status kamak__os_random(void *buf, size_t n)
{
    if (buf == NULL && n != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
#if defined(_WIN32)
    unsigned char *p = buf;
    while (n > 0) {
        ULONG chunk = n > 0x7fffffffu ? 0x7fffffffu : (ULONG)n;
        if (!BCRYPT_SUCCESS(BCryptGenRandom(NULL, p, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
            return KAMAK_ERR_IO;
        }
        p += chunk;
        n -= chunk;
    }
    return KAMAK_OK;
#elif defined(KAMAK__HAVE_ARC4RANDOM)
    arc4random_buf(buf, n);
    return KAMAK_OK;
#else
    unsigned char *p = buf;
    while (n > 0) {
        ssize_t got = getrandom(p, n, 0);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return KAMAK_ERR_IO;
        }
        p += (size_t)got;
        n -= (size_t)got;
    }
    return KAMAK_OK;
#endif
}

uint64_t kamak__os_time_ms(void)
{
#if defined(_WIN32)
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; /* 100 ns since 1601 */
    return (t - UINT64_C(116444736000000000)) / 10000u;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

uint64_t kamak__os_mono_ms(void)
{
#if defined(_WIN32)
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}
