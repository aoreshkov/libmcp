/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Platform layer: the default allocator backed by the C library. This is one of
 * the few files allowed to use hosted headers (see scripts/check_freestanding.cmake).
 */
#include <stdlib.h>

#include "internal.h"

static void *libc_alloc(void *ctx, size_t size)
{
    (void)ctx;
    return malloc(size);
}

static void *libc_realloc(void *ctx, void *ptr, size_t old_size, size_t new_size)
{
    (void)ctx;
    (void)old_size;
    return realloc(ptr, new_size);
}

static void libc_free(void *ctx, void *ptr)
{
    (void)ctx;
    free(ptr);
}

static const kamak_allocator libc_allocator = {libc_alloc, libc_realloc, libc_free, NULL};

const kamak_allocator *kamak_allocator_default(void)
{
    return &libc_allocator;
}
