/* SPDX-License-Identifier: Apache-2.0 */
/* Test allocator: counts live blocks and can fail the N-th allocation. */
#ifndef KAMAK_TEST_ALLOC_H
#define KAMAK_TEST_ALLOC_H

#include <stdlib.h>

#include "kamak/core.h"

typedef struct test_alloc {
    kamak_allocator base;
    long live;     /* allocations minus frees */
    long calls;    /* allocation attempts (alloc + realloc) */
    long fail_at;  /* fail exactly this attempt (0-based); -1 = never */
    long failures; /* number of injected failures */
} test_alloc;

static void *test_alloc_fn(void *ctx, size_t size)
{
    test_alloc *t = ctx;
    if (size == 0) {
        abort(); /* contract: never called with 0 */
    }
    if (t->calls++ == t->fail_at) {
        t->failures++;
        return NULL;
    }
    void *p = malloc(size);
    if (p != NULL) {
        t->live++;
    }
    return p;
}

static void *test_realloc_fn(void *ctx, void *ptr, size_t old_size, size_t new_size)
{
    test_alloc *t = ctx;
    (void)old_size;
    if (ptr == NULL || new_size == 0) {
        abort(); /* contract */
    }
    if (t->calls++ == t->fail_at) {
        t->failures++;
        return NULL;
    }
    return realloc(ptr, new_size);
}

static void test_free_fn(void *ctx, void *ptr)
{
    test_alloc *t = ctx;
    if (ptr == NULL) {
        abort(); /* contract */
    }
    t->live--;
    free(ptr);
}

static inline void test_alloc_init(test_alloc *t, long fail_at)
{
    t->base.alloc_fn = test_alloc_fn;
    t->base.realloc_fn = test_realloc_fn;
    t->base.free_fn = test_free_fn;
    t->base.ctx = t;
    t->live = 0;
    t->calls = 0;
    t->fail_at = fail_at;
    t->failures = 0;
}

#endif /* KAMAK_TEST_ALLOC_H */
