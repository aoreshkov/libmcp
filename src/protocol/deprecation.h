/* SPDX-License-Identifier: Apache-2.0 */
/* Reporting deprecated features once per object (internal). */
#ifndef MCP_DEPRECATION_H
#define MCP_DEPRECATION_H

#include "atomic.h"
#include "internal.h"
#include "mcp/protocol.h"

/*
 * Calls @p fn for @p feature unless @p seen already has its bit; sets the bit.
 * Thread-safe: one call per feature even under contention.
 */
MCP__HIDDEN void mcp__deprecated(mcp_deprecation_fn fn, void *user, mcp__atomic *seen,
                                 mcp_deprecation feature, const char *detail);

struct mcp_client;

/* Reports @p feature through the client's on_deprecation hook (for its transports). */
MCP__HIDDEN void mcp__client_deprecated(struct mcp_client *c, mcp_deprecation feature,
                                        const char *detail);

#endif /* MCP_DEPRECATION_H */
