/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Sorting and binary search over arrays of pointers (internal). Heapsort:
 * O(n log n) worst case, no recursion, no allocation. Freestanding-clean
 * replacement for qsort/bsearch.
 */
#ifndef KAMAK_SORT_H
#define KAMAK_SORT_H

#include "internal.h"

typedef int (*kamak__ptr_cmp)(const void *a, const void *b, void *ctx);

KAMAK__HIDDEN void kamak__sort_ptrs(const void **items, size_t n, kamak__ptr_cmp cmp, void *ctx);

/* Index of an element equal to key in a sorted array, or SIZE_MAX. cmp(key, item). */
KAMAK__HIDDEN size_t kamak__bsearch_ptrs(const void *key, const void *const *items, size_t n,
                                         kamak__ptr_cmp cmp, void *ctx);

#endif /* KAMAK_SORT_H */
