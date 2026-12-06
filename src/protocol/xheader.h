/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Request metadata headers shared by the server (validation) and the client
 * (generation): x-mcp-header annotations of tool input schemas and the value
 * encoding of `Mcp-Name` and `Mcp-Param-*` headers.
 */
#ifndef MCP_XHEADER_H
#define MCP_XHEADER_H

#include "internal.h"
#include "mcp/json.h"

/* A tool parameter mirrored into an `Mcp-Param-{header}` HTTP header. */
typedef struct mcp__hdr_param {
    mcp_str header; /* the x-mcp-header value */
    mcp_str *path;  /* chain of `properties` keys from the schema root */
    size_t depth;
} mcp__hdr_param;

#define MCP__MAX_HDR_PARAMS 64

/* RFC 9110 tchar. */
MCP__HIDDEN bool mcp__http_tchar(unsigned char c);

/* ASCII case-insensitive equality. */
MCP__HIDDEN bool mcp__ascii_ieq(mcp_str a, mcp_str b);

/*
 * Validates the x-mcp-header annotations of a tool input schema: each must sit
 * on a property reachable from the root through `properties` keys only, name
 * a non-empty HTTP token that is unique case-insensitively, and annotate a
 * string, integer or boolean. On success the annotations are copied into
 * @p arena (*out may be NULL when *count is 0). Returns MCP_OK,
 * MCP_ERR_INVALID_ARGUMENT with a static *reason for an invalid schema, or
 * MCP_ERR_NO_MEMORY.
 */
MCP__HIDDEN mcp_status mcp__xhdr_collect(const mcp_allocator *alloc, mcp_arena *arena,
                                         const mcp_json *schema, mcp__hdr_param **out,
                                         size_t *count, const char **reason);

/* The value at the parameter's path in @p arguments, or NULL. */
MCP__HIDDEN const mcp_json *mcp__xhdr_lookup(const mcp_json *arguments, const mcp__hdr_param *p);

/*
 * Encodes a header value: as-is when it is visible ASCII with no leading or
 * trailing whitespace and does not look like the sentinel, otherwise as
 * `=?base64?{base64 of the UTF-8 bytes}?=`. The result is in @p arena.
 */
MCP__HIDDEN mcp_status mcp__xhdr_encode(mcp_arena *arena, mcp_str value, mcp_str *out);

/*
 * Renders a JSON value as an `Mcp-Param-*` header value: strings encoded with
 * mcp__xhdr_encode(), integers in decimal, booleans as `true`/`false`. Sets
 * *present to false (and succeeds) for null, objects, arrays and integers
 * outside the JavaScript safe range, which are not mirrored.
 */
MCP__HIDDEN mcp_status mcp__xhdr_render(mcp_arena *arena, const mcp_json *value, mcp_str *out,
                                        bool *present);

#endif /* MCP_XHEADER_H */
