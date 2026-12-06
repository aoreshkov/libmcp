/* SPDX-License-Identifier: Apache-2.0 */
/* Growable byte buffer (internal). Always keeps a trailing NUL after len bytes. */
#ifndef MCP_BUF_H
#define MCP_BUF_H

#include "internal.h"

typedef struct mcp__buf {
    char *data;
    size_t len;
    size_t cap; /* allocated bytes, including room for the trailing NUL */
    size_t max; /* 0 = unlimited; otherwise len may never exceed max */
    const mcp_allocator *alloc;
} mcp__buf;

MCP__HIDDEN void mcp__buf_init(mcp__buf *b, const mcp_allocator *alloc, size_t max);
MCP__HIDDEN void mcp__buf_dispose(mcp__buf *b);
MCP__HIDDEN mcp_status mcp__buf_reserve(mcp__buf *b, size_t extra);
MCP__HIDDEN mcp_status mcp__buf_append(mcp__buf *b, const void *data, size_t n);
MCP__HIDDEN mcp_status mcp__buf_append_byte(mcp__buf *b, char c);
MCP__HIDDEN void mcp__buf_clear(mcp__buf *b);
/* Removes the first n bytes (n <= len), shifting the rest down. */
MCP__HIDDEN void mcp__buf_consume(mcp__buf *b, size_t n);

#endif /* MCP_BUF_H */
