/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Platform services the portable code may call through function pointers or
 * these declarations. Implemented in platform_*.c, the only hosted files.
 * A freestanding port replaces those files, or injects its own callbacks via
 * the option structs (e.g. kamak_server_options.random_fn / now_ms_fn).
 */
#ifndef KAMAK_PLATFORM_H
#define KAMAK_PLATFORM_H

#include "internal.h"

/* Fills buf with n bytes from the OS CSPRNG. Never falls back to a weak source. */
KAMAK__HIDDEN kamak_status kamak__os_random(void *buf, size_t n);

/* Wall-clock time in milliseconds since the Unix epoch. */
KAMAK__HIDDEN uint64_t kamak__os_time_ms(void);

/* Monotonic milliseconds from an arbitrary origin. */
KAMAK__HIDDEN uint64_t kamak__os_mono_ms(void);

#endif /* KAMAK_PLATFORM_H */
