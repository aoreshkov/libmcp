/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Platform services the portable code may call through function pointers or
 * these declarations. Implemented in platform_*.c, the only hosted files.
 * A freestanding port replaces those files, or injects its own callbacks via
 * the option structs (e.g. mcp_server_options.random_fn / now_ms_fn).
 */
#ifndef MCP_PLATFORM_H
#define MCP_PLATFORM_H

#include "internal.h"

/* Fills buf with n bytes from the OS CSPRNG. Never falls back to a weak source. */
MCP__HIDDEN mcp_status mcp__os_random(void *buf, size_t n);

/* Wall-clock time in milliseconds since the Unix epoch. */
MCP__HIDDEN uint64_t mcp__os_time_ms(void);

/* Monotonic milliseconds from an arbitrary origin. */
MCP__HIDDEN uint64_t mcp__os_mono_ms(void);

#endif /* MCP_PLATFORM_H */
