/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Internal helpers shared by libkamak sources. Not installed. Every symbol here
 * uses the kamak__ prefix and has hidden visibility.
 *
 * This header must stay freestanding-clean: no OS or stdio headers.
 */
#ifndef KAMAK_INTERNAL_H
#define KAMAK_INTERNAL_H

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "kamak/core.h"

#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32) && !defined(__CYGWIN__)
#  define KAMAK__HIDDEN __attribute__((visibility("hidden")))
#else
#  define KAMAK__HIDDEN /* PE/COFF: symbols are not exported without dllexport */
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define KAMAK__LIKELY(x) __builtin_expect(!!(x), 1)
#  define KAMAK__UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#  define KAMAK__LIKELY(x) (x)
#  define KAMAK__UNLIKELY(x) (x)
#endif

/* MSVC's C mode has no max_align_t; double has its strictest fundamental alignment. */
#if defined(_MSC_VER) && !defined(__clang__)
typedef double kamak__max_align_t;
#else
typedef max_align_t kamak__max_align_t;
#endif

#define KAMAK__ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* Internal invariant check. Traps in debug builds; compiled out with NDEBUG. */
#ifdef NDEBUG
#  define KAMAK__ASSERT(cond) ((void)0)
#elif defined(__GNUC__) || defined(__clang__)
#  define KAMAK__ASSERT(cond) ((cond) ? (void)0 : __builtin_trap())
#elif defined(_MSC_VER)
#  define KAMAK__ASSERT(cond) ((cond) ? (void)0 : __debugbreak())
#else
#  define KAMAK__ASSERT(cond) ((void)0)
#endif

/* Propagates a non-OK status. */
#define KAMAK__TRY(expr)                                                                           \
    do {                                                                                           \
        kamak_status kamak__try_status_ = (expr);                                                  \
        if (kamak__try_status_ != KAMAK_OK) {                                                      \
            return kamak__try_status_;                                                             \
        }                                                                                          \
    } while (0)

/* ---- Checked size arithmetic. Each returns true on overflow. ---- */

#if defined(__has_include)
#  if __has_include(<stdckdint.h>) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#    include <stdckdint.h>
#    define KAMAK__HAVE_STDCKDINT 1
#  endif
#endif

static inline bool kamak__add_overflow(size_t a, size_t b, size_t *r)
{
#if defined(KAMAK__HAVE_STDCKDINT)
    return ckd_add(r, a, b);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_add_overflow(a, b, r);
#else
    *r = a + b;
    return *r < a;
#endif
}

static inline bool kamak__mul_overflow(size_t a, size_t b, size_t *r)
{
#if defined(KAMAK__HAVE_STDCKDINT)
    return ckd_mul(r, a, b);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_mul_overflow(a, b, r);
#else
    if (a != 0 && b > SIZE_MAX / a) {
        return true;
    }
    *r = a * b;
    return false;
#endif
}

/* ---- Allocation through an kamak_allocator (NULL means the default). ---- */

static inline const kamak_allocator *kamak__alloc_or_default(const kamak_allocator *a)
{
    return a != NULL ? a : kamak_allocator_default();
}

/* Returns NULL for size 0, like a failed allocation, so callers handle one case. */
static inline void *kamak__malloc(const kamak_allocator *a, size_t size)
{
    if (size == 0) {
        return NULL;
    }
    a = kamak__alloc_or_default(a);
    return a->alloc_fn(a->ctx, size);
}

static inline void *kamak__calloc(const kamak_allocator *a, size_t count, size_t size)
{
    size_t total;
    if (kamak__mul_overflow(count, size, &total)) {
        return NULL;
    }
    void *p = kamak__malloc(a, total);
    if (p != NULL) {
        memset(p, 0, total);
    }
    return p;
}

/* @p count elements of @p size bytes, uninitialized; NULL if the size overflows. */
static inline void *kamak__malloc_n(const kamak_allocator *a, size_t count, size_t size)
{
    size_t total;
    return kamak__mul_overflow(count, size, &total) ? NULL : kamak__malloc(a, total);
}

/* @p len bytes and a terminating NUL; NULL if the size overflows. */
static inline char *kamak__malloc_str(const kamak_allocator *a, size_t len)
{
    size_t total;
    return kamak__add_overflow(len, 1, &total) ? NULL : (char *)kamak__malloc(a, total);
}

/* @p count elements of @p size bytes from @p arena; NULL if the size overflows. */
static inline void *kamak__arena_alloc_n(kamak_arena *arena, size_t count, size_t size)
{
    size_t total;
    return kamak__mul_overflow(count, size, &total) ? NULL : kamak_arena_alloc(arena, total, 0);
}

static inline void *kamak__realloc(const kamak_allocator *a, void *ptr, size_t old_size,
                                   size_t new_size)
{
    if (ptr == NULL) {
        return kamak__malloc(a, new_size);
    }
    if (new_size == 0) {
        return NULL;
    }
    a = kamak__alloc_or_default(a);
    return a->realloc_fn(a->ctx, ptr, old_size, new_size);
}

static inline void kamak__free(const kamak_allocator *a, void *ptr)
{
    if (ptr == NULL) {
        return;
    }
    a = kamak__alloc_or_default(a);
    a->free_fn(a->ctx, ptr);
}

/* Validates the struct_size header of a public option struct. */
#define KAMAK__OPTS_VALID(p, type)                                                                 \
    ((p) != NULL && (p)->struct_size >= offsetof(type, struct_size) + sizeof(uint32_t) &&          \
     (p)->struct_size <= sizeof(type))

/* The status for a struct KAMAK__OPTS_VALID refused: one larger than this build knows comes from a
 * caller compiled against a newer libkamak. */
#define KAMAK__OPTS_ERROR(p, type)                                                                 \
    ((p) != NULL && (p)->struct_size > sizeof(type) ? KAMAK_ERR_UNSUPPORTED                        \
                                                    : KAMAK_ERR_INVALID_ARGUMENT)

/* An extensible struct the library fills in (such as a transport from its constructor): the caller
 * sets its struct_size first, which must at least cover the struct_size member. */
#define KAMAK__OUT_VALID(p) ((p) != NULL && (p)->struct_size >= sizeof(uint32_t))

/* Writes the first min(caller's struct_size, @p size) bytes of @p src to @p out, a struct that
 * KAMAK__OUT_VALID accepted, and sets its struct_size (the first member) to that count. An older
 * caller's shorter struct is never written past its end. */
static inline void kamak__out_copy(void *out, const void *src, size_t size)
{
    uint32_t have;
    memcpy(&have, out, sizeof have);
    uint32_t n = have < size ? have : (uint32_t)size;
    memcpy(out, src, n);
    memcpy(out, &n, sizeof n);
}

/* Copies the struct_size bytes of @p in over the defaults into @p out (NULL @p in: the defaults).
 * Fails as KAMAK__OPTS_ERROR would for a bad struct_size. */
struct kamak_json_limits;
kamak_status kamak__json_limits_resolve(const struct kamak_json_limits *in,
                                        struct kamak_json_limits *out);

#endif /* KAMAK_INTERNAL_H */
