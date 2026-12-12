/* SPDX-License-Identifier: Apache-2.0 */
#include "sort.h"

static void sift_down(const void **a, size_t start, size_t end, kamak__ptr_cmp cmp, void *ctx)
{
    size_t root = start;
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= end) {
            return;
        }
        if (child + 1 < end && cmp(a[child], a[child + 1], ctx) < 0) {
            child++;
        }
        if (cmp(a[root], a[child], ctx) >= 0) {
            return;
        }
        const void *tmp = a[root];
        a[root] = a[child];
        a[child] = tmp;
        root = child;
    }
}

void kamak__sort_ptrs(const void **items, size_t n, kamak__ptr_cmp cmp, void *ctx)
{
    if (n < 2) {
        return;
    }
    for (size_t i = n / 2; i-- > 0;) {
        sift_down(items, i, n, cmp, ctx);
    }
    for (size_t end = n - 1; end > 0; end--) {
        const void *tmp = items[0];
        items[0] = items[end];
        items[end] = tmp;
        sift_down(items, 0, end, cmp, ctx);
    }
}

size_t kamak__bsearch_ptrs(const void *key, const void *const *items, size_t n, kamak__ptr_cmp cmp,
                           void *ctx)
{
    size_t lo = 0;
    size_t hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = cmp(key, items[mid], ctx);
        if (c == 0) {
            return mid;
        }
        if (c < 0) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return SIZE_MAX;
}
