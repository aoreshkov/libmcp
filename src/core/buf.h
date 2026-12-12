/* SPDX-License-Identifier: Apache-2.0 */
/* Growable byte buffer (internal). Always keeps a trailing NUL after len bytes. */
#ifndef KAMAK_BUF_H
#define KAMAK_BUF_H

#include "internal.h"

typedef struct kamak__buf {
    char *data;
    size_t len;
    size_t cap; /* allocated bytes, including room for the trailing NUL */
    size_t max; /* 0 = unlimited; otherwise len may never exceed max */
    const kamak_allocator *alloc;
} kamak__buf;

KAMAK__HIDDEN void kamak__buf_init(kamak__buf *b, const kamak_allocator *alloc, size_t max);
KAMAK__HIDDEN void kamak__buf_dispose(kamak__buf *b);
KAMAK__HIDDEN kamak_status kamak__buf_reserve(kamak__buf *b, size_t extra);
KAMAK__HIDDEN kamak_status kamak__buf_append(kamak__buf *b, const void *data, size_t n);
KAMAK__HIDDEN kamak_status kamak__buf_append_byte(kamak__buf *b, char c);
KAMAK__HIDDEN void kamak__buf_clear(kamak__buf *b);
/* Removes the first n bytes (n <= len), shifting the rest down. */
KAMAK__HIDDEN void kamak__buf_consume(kamak__buf *b, size_t n);

#endif /* KAMAK_BUF_H */
