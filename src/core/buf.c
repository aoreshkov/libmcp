/* SPDX-License-Identifier: Apache-2.0 */
#include "buf.h"

void kamak__buf_init(kamak__buf *b, const kamak_allocator *alloc, size_t max)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->max = max;
    b->alloc = kamak__alloc_or_default(alloc);
}

void kamak__buf_dispose(kamak__buf *b)
{
    kamak__free(b->alloc, b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

kamak_status kamak__buf_reserve(kamak__buf *b, size_t extra)
{
    size_t need;
    if (kamak__add_overflow(b->len, extra, &need)) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    if (b->max != 0 && need > b->max) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    if (kamak__add_overflow(need, 1, &need)) { /* trailing NUL */
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    if (need <= b->cap) {
        return KAMAK_OK;
    }
    size_t new_cap = b->cap < 64 ? 64 : b->cap;
    while (new_cap < need) {
        if (kamak__mul_overflow(new_cap, 2, &new_cap)) {
            new_cap = need;
            break;
        }
    }
    char *p = kamak__realloc(b->alloc, b->data, b->cap, new_cap);
    if (p == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    b->data = p;
    b->cap = new_cap;
    return KAMAK_OK;
}

kamak_status kamak__buf_append(kamak__buf *b, const void *data, size_t n)
{
    if (n == 0) {
        return KAMAK_OK;
    }
    KAMAK__TRY(kamak__buf_reserve(b, n));
    memcpy(b->data + b->len, data, n);
    b->len += n;
    b->data[b->len] = '\0';
    return KAMAK_OK;
}

kamak_status kamak__buf_append_byte(kamak__buf *b, char c)
{
    return kamak__buf_append(b, &c, 1);
}

void kamak__buf_clear(kamak__buf *b)
{
    b->len = 0;
    if (b->data != NULL) {
        b->data[0] = '\0';
    }
}

void kamak__buf_consume(kamak__buf *b, size_t n)
{
    KAMAK__ASSERT(n <= b->len);
    if (n >= b->len) {
        kamak__buf_clear(b);
        return;
    }
    memmove(b->data, b->data + n, b->len - n);
    b->len -= n;
    b->data[b->len] = '\0';
}
