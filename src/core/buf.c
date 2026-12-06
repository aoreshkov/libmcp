/* SPDX-License-Identifier: Apache-2.0 */
#include "buf.h"

void mcp__buf_init(mcp__buf *b, const mcp_allocator *alloc, size_t max)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->max = max;
    b->alloc = mcp__alloc_or_default(alloc);
}

void mcp__buf_dispose(mcp__buf *b)
{
    mcp__free(b->alloc, b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

mcp_status mcp__buf_reserve(mcp__buf *b, size_t extra)
{
    size_t need;
    if (mcp__add_overflow(b->len, extra, &need)) {
        return MCP_ERR_LIMIT_EXCEEDED;
    }
    if (b->max != 0 && need > b->max) {
        return MCP_ERR_LIMIT_EXCEEDED;
    }
    if (mcp__add_overflow(need, 1, &need)) { /* trailing NUL */
        return MCP_ERR_LIMIT_EXCEEDED;
    }
    if (need <= b->cap) {
        return MCP_OK;
    }
    size_t new_cap = b->cap < 64 ? 64 : b->cap;
    while (new_cap < need) {
        if (mcp__mul_overflow(new_cap, 2, &new_cap)) {
            new_cap = need;
            break;
        }
    }
    char *p = mcp__realloc(b->alloc, b->data, b->cap, new_cap);
    if (p == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    b->data = p;
    b->cap = new_cap;
    return MCP_OK;
}

mcp_status mcp__buf_append(mcp__buf *b, const void *data, size_t n)
{
    if (n == 0) {
        return MCP_OK;
    }
    MCP__TRY(mcp__buf_reserve(b, n));
    memcpy(b->data + b->len, data, n);
    b->len += n;
    b->data[b->len] = '\0';
    return MCP_OK;
}

mcp_status mcp__buf_append_byte(mcp__buf *b, char c)
{
    return mcp__buf_append(b, &c, 1);
}

void mcp__buf_clear(mcp__buf *b)
{
    b->len = 0;
    if (b->data != NULL) {
        b->data[0] = '\0';
    }
}

void mcp__buf_consume(mcp__buf *b, size_t n)
{
    MCP__ASSERT(n <= b->len);
    if (n >= b->len) {
        mcp__buf_clear(b);
        return;
    }
    memmove(b->data, b->data + n, b->len - n);
    b->len -= n;
    b->data[b->len] = '\0';
}
