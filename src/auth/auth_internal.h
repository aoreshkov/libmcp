/* SPDX-License-Identifier: Apache-2.0 */
/* Authorization internals: the resource server checks used by the HTTP adapter. */
#ifndef MCP_AUTH_INTERNAL_H
#define MCP_AUTH_INTERNAL_H

#include "mcp/auth.h"
#include "mcp/json.h"
#include "mcp/protocol.h"

#include "internal.h"

typedef struct mcp__auth_rs mcp__auth_rs;

/* Validates and copies the options. */
MCP__HIDDEN mcp_status mcp__auth_rs_create(const mcp_allocator *alloc,
                                           const mcp_auth_resource_options *o, mcp__auth_rs **out);
MCP__HIDDEN void mcp__auth_rs_destroy(mcp__auth_rs *rs);

/* The Protected Resource Metadata document (JSON). */
MCP__HIDDEN mcp_str mcp__auth_rs_metadata(const mcp__auth_rs *rs);
/* The path at which the document is served ("/.well-known/oauth-protected-resource/mcp"). */
MCP__HIDDEN mcp_str mcp__auth_rs_metadata_path(const mcp__auth_rs *rs);

/* The verdict on one request. */
typedef struct mcp__auth_outcome {
    int status;      /* 0: authorized; otherwise the HTTP status to answer with */
    char *challenge; /* the WWW-Authenticate value to send, or NULL */
    char *buf;       /* owns the views below */
    mcp_str principal;
    mcp_str scopes; /* granted, space-separated */
} mcp__auth_outcome;

/*
 * Checks a request: its Authorization header, the token (through verify),
 * then the scopes the operation in `body` (parsed with `limits`) needs. `now` is the wall clock in
 * seconds since the Unix epoch. Release the outcome with
 * mcp__auth_outcome_dispose().
 */
MCP__HIDDEN void mcp__auth_rs_check(const mcp__auth_rs *rs, const mcp_header *headers,
                                    size_t header_count, mcp_str body,
                                    const mcp_json_limits *limits, int64_t now,
                                    mcp__auth_outcome *out);
MCP__HIDDEN void mcp__auth_outcome_dispose(const mcp__auth_rs *rs, mcp__auth_outcome *o);

/* True if the space-separated list `list` contains `scope`. */
MCP__HIDDEN bool mcp__auth_scope_in(mcp_str list, mcp_str scope);

#endif /* MCP_AUTH_INTERNAL_H */
