/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Internal helpers shared by libmcp sources. Not installed. Every symbol here
 * uses the mcp__ prefix and has hidden visibility.
 *
 * This header must stay freestanding-clean: no OS or stdio headers.
 */
#ifndef MCP_INTERNAL_H
#define MCP_INTERNAL_H

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "mcp/core.h"

#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32) && !defined(__CYGWIN__)
#  define MCP__HIDDEN __attribute__((visibility("hidden")))
#else
#  define MCP__HIDDEN /* PE/COFF: symbols are not exported without dllexport */
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define MCP__LIKELY(x) __builtin_expect(!!(x), 1)
#  define MCP__UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#  define MCP__LIKELY(x) (x)
#  define MCP__UNLIKELY(x) (x)
#endif

/* MSVC's C mode has no max_align_t; double has its strictest fundamental alignment. */
#if defined(_MSC_VER) && !defined(__clang__)
typedef double mcp__max_align_t;
#else
typedef max_align_t mcp__max_align_t;
#endif

#define MCP__ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* Internal invariant check. Traps in debug builds; compiled out with NDEBUG. */
#ifdef NDEBUG
#  define MCP__ASSERT(cond) ((void)0)
#elif defined(__GNUC__) || defined(__clang__)
#  define MCP__ASSERT(cond) ((cond) ? (void)0 : __builtin_trap())
#elif defined(_MSC_VER)
#  define MCP__ASSERT(cond) ((cond) ? (void)0 : __debugbreak())
#else
#  define MCP__ASSERT(cond) ((void)0)
#endif

/* Propagates a non-OK status. */
#define MCP__TRY(expr)                                                                             \
    do {                                                                                           \
        mcp_status mcp__try_status_ = (expr);                                                      \
        if (mcp__try_status_ != MCP_OK) {                                                          \
            return mcp__try_status_;                                                               \
        }                                                                                          \
    } while (0)

/* ---- Checked size arithmetic. Each returns true on overflow. ---- */

#if defined(__has_include)
#  if __has_include(<stdckdint.h>) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#    include <stdckdint.h>
#    define MCP__HAVE_STDCKDINT 1
#  endif
#endif

static inline bool mcp__add_overflow(size_t a, size_t b, size_t *r)
{
#if defined(MCP__HAVE_STDCKDINT)
    return ckd_add(r, a, b);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_add_overflow(a, b, r);
#else
    *r = a + b;
    return *r < a;
#endif
}

static inline bool mcp__mul_overflow(size_t a, size_t b, size_t *r)
{
#if defined(MCP__HAVE_STDCKDINT)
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

/* ---- Allocation through an mcp_allocator (NULL means the default). ---- */

static inline const mcp_allocator *mcp__alloc_or_default(const mcp_allocator *a)
{
    return a != NULL ? a : mcp_allocator_default();
}

/* Returns NULL for size 0, like a failed allocation, so callers handle one case. */
static inline void *mcp__malloc(const mcp_allocator *a, size_t size)
{
    if (size == 0) {
        return NULL;
    }
    a = mcp__alloc_or_default(a);
    return a->alloc_fn(a->ctx, size);
}

static inline void *mcp__calloc(const mcp_allocator *a, size_t count, size_t size)
{
    size_t total;
    if (mcp__mul_overflow(count, size, &total)) {
        return NULL;
    }
    void *p = mcp__malloc(a, total);
    if (p != NULL) {
        memset(p, 0, total);
    }
    return p;
}

/* @p count elements of @p size bytes, uninitialized; NULL if the size overflows. */
static inline void *mcp__malloc_n(const mcp_allocator *a, size_t count, size_t size)
{
    size_t total;
    return mcp__mul_overflow(count, size, &total) ? NULL : mcp__malloc(a, total);
}

/* @p len bytes and a terminating NUL; NULL if the size overflows. */
static inline char *mcp__malloc_str(const mcp_allocator *a, size_t len)
{
    size_t total;
    return mcp__add_overflow(len, 1, &total) ? NULL : (char *)mcp__malloc(a, total);
}

/* @p count elements of @p size bytes from @p arena; NULL if the size overflows. */
static inline void *mcp__arena_alloc_n(mcp_arena *arena, size_t count, size_t size)
{
    size_t total;
    return mcp__mul_overflow(count, size, &total) ? NULL : mcp_arena_alloc(arena, total, 0);
}

static inline void *mcp__realloc(const mcp_allocator *a, void *ptr, size_t old_size,
                                 size_t new_size)
{
    if (ptr == NULL) {
        return mcp__malloc(a, new_size);
    }
    if (new_size == 0) {
        return NULL;
    }
    a = mcp__alloc_or_default(a);
    return a->realloc_fn(a->ctx, ptr, old_size, new_size);
}

static inline void mcp__free(const mcp_allocator *a, void *ptr)
{
    if (ptr == NULL) {
        return;
    }
    a = mcp__alloc_or_default(a);
    a->free_fn(a->ctx, ptr);
}

/* Validates the struct_size header of a public option struct. */
#define MCP__OPTS_VALID(p, type)                                                                   \
    ((p) != NULL && (p)->struct_size >= offsetof(type, struct_size) + sizeof(uint32_t) &&          \
     (p)->struct_size <= sizeof(type))

/* The status for a struct MCP__OPTS_VALID refused: one larger than this build knows comes from a
 * caller compiled against a newer libmcp. */
#define MCP__OPTS_ERROR(p, type)                                                                   \
    ((p) != NULL && (p)->struct_size > sizeof(type) ? MCP_ERR_UNSUPPORTED                          \
                                                    : MCP_ERR_INVALID_ARGUMENT)

/* An extensible struct the library fills in (such as a transport from its constructor): the caller
 * sets its struct_size first, which must at least cover the struct_size member. */
#define MCP__OUT_VALID(p) ((p) != NULL && (p)->struct_size >= sizeof(uint32_t))

/* Writes the first min(caller's struct_size, @p size) bytes of @p src to @p out, a struct that
 * MCP__OUT_VALID accepted, and sets its struct_size (the first member) to that count. An older
 * caller's shorter struct is never written past its end. */
static inline void mcp__out_copy(void *out, const void *src, size_t size)
{
    uint32_t have;
    memcpy(&have, out, sizeof have);
    uint32_t n = have < size ? have : (uint32_t)size;
    memcpy(out, src, n);
    memcpy(out, &n, sizeof n);
}

/* Copies the struct_size bytes of @p in over the defaults into @p out (NULL @p in: the defaults).
 * Fails as MCP__OPTS_ERROR would for a bad struct_size. */
struct mcp_json_limits;
mcp_status mcp__json_limits_resolve(const struct mcp_json_limits *in, struct mcp_json_limits *out);

#endif /* MCP_INTERNAL_H */
