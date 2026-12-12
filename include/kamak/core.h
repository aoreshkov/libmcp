/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file core.h
 * @brief Status codes, strings, allocators, arenas and version information.
 *
 * Conventions used by every libkamak header:
 *
 * - Functions that can fail return ::kamak_status and are marked #KAMAK_NODISCARD.
 * - Strings are UTF-8 and passed as ::kamak_str (pointer + length). They need not be
 *   NUL-terminated unless a function says otherwise.
 * - A `const kamak_allocator *` argument may be NULL, meaning kamak_allocator_default().
 * - Destroy and free functions accept NULL and do nothing.
 * - Option structs start with `uint32_t struct_size` and are initialised with the
 *   matching `*_INIT` macro, so fields can be added without breaking the ABI. The
 *   library reads only `struct_size` bytes, filling defaults for later fields, and
 *   refuses a struct larger than it knows with ::KAMAK_ERR_UNSUPPORTED. A struct the
 *   library fills in (a transport from its constructor) is initialised the same
 *   way, and the library writes only `struct_size` bytes of it. An option struct
 *   points to another extensible struct (NULL: its defaults) rather than
 *   embedding it, and the library copies it at create.
 * - The `*_INIT` macros work in C11 and in C++11 and later.
 * - Every callback takes a `void *` the application chose. It comes first,
 *   unless the callback is about a libkamak object (a call, a request, an
 *   input request), which then comes first and the pointer last. Structs of
 *   callbacks that a transport or framework implements (::kamak_sink,
 *   ::kamak_http_responder, ::kamak_client_transport) call it `ctx`; options
 *   call it `user`.
 * - Objects that act (servers, clients, transports, endpoints) are released
 *   with `*_destroy`; values and results (JSON documents, builders, client
 *   requests) with `*_free`.
 * - Strings handed to the operating system or libcurl (paths, URLs, argv,
 *   OAuth values) are NUL-terminated `const char *`; protocol data is
 *   ::kamak_str.
 * - Status queries (kamak_client_request_status(), kamak_json_builder_status())
 *   and functions whose status is advisory (kamak_server_notify_list_changed(),
 *   kamak_call_fail()) are not #KAMAK_NODISCARD.
 * - Getters take a const handle, except those that lock or sweep internal
 *   state (the counters of a server or HTTP endpoint).
 */
#ifndef KAMAK_CORE_H
#define KAMAK_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kamak/export.h"

KAMAK_BEGIN_DECLS

/* ------------------------------------------------------------------------- */
/* Status codes                                                              */
/* ------------------------------------------------------------------------- */

/**
 * Result of a libkamak operation. The numeric values are part of the ABI: new
 * codes are only ever appended.
 */
typedef enum kamak_status {
    KAMAK_OK = 0,                    /**< Success. */
    KAMAK_ERR_INVALID_ARGUMENT = 1,  /**< A required argument was NULL or out of its domain. */
    KAMAK_ERR_NO_MEMORY = 2,         /**< The allocator returned NULL. */
    KAMAK_ERR_LIMIT_EXCEEDED = 3,    /**< A configured size, depth or count limit was hit. */
    KAMAK_ERR_INVALID_UTF8 = 4,      /**< Input text was not well-formed UTF-8. */
    KAMAK_ERR_PARSE = 5,             /**< Input could not be parsed (JSON, base64, ...). */
    KAMAK_ERR_TYPE_MISMATCH = 6,     /**< A value had a different type than requested. */
    KAMAK_ERR_NOT_FOUND = 7,         /**< A looked-up item does not exist. */
    KAMAK_ERR_OUT_OF_RANGE = 8,      /**< A value does not fit the requested representation. */
    KAMAK_ERR_DUPLICATE_KEY = 9,     /**< A JSON object contained the same member name twice. */
    KAMAK_ERR_BUFFER_TOO_SMALL = 10, /**< The caller-supplied output buffer is too small. */
    KAMAK_ERR_UNSUPPORTED = 11,      /**< The operation is not supported by this build or peer. */
    KAMAK_ERR_IO = 12,               /**< A transport or operating-system I/O error. */
    KAMAK_ERR_PROTOCOL = 13,         /**< The peer violated the MCP or JSON-RPC specification. */
    KAMAK_ERR_INTERNAL = 14,         /**< An internal invariant failed; please report a bug. */
    /* Handler outcomes: not errors. Returned only by request handlers (see kamak/server.h). */
    KAMAK_PENDING = 15, /**< The handler deferred; it will call kamak_call_complete() later. */
    KAMAK_INPUT_REQUIRED = 16, /**< The handler needs client input (multi round-trip request). */
    /* Client request outcomes (see kamak/client.h). */
    KAMAK_ERR_RPC = 17,         /**< The peer answered with a JSON-RPC error. */
    KAMAK_ERR_CANCELLED = 18,   /**< The request was cancelled before it completed. */
    KAMAK_ERR_TIMEOUT = 19,     /**< The request did not complete in time. */
    KAMAK_ERR_UNAUTHORIZED = 20 /**< The server refused the request, and authorization failed. */
} kamak_status;

/** Returns a static, human-readable name for @p status (never NULL). */
KAMAK_API const char *kamak_status_str(kamak_status status);

/* ------------------------------------------------------------------------- */
/* Strings                                                                   */
/* ------------------------------------------------------------------------- */

/** A borrowed UTF-8 string slice. `ptr` may be NULL only when `len` is 0. */
typedef struct kamak_str {
    const char *ptr; /**< First byte. */
    size_t len;      /**< Length in bytes. */
} kamak_str;

/** Builds an ::kamak_str from a string literal without calling strlen. */
#ifdef __cplusplus
#  define KAMAK_STR(lit) (kamak_str{"" lit, sizeof(lit) - 1})
#else
#  define KAMAK_STR(lit) ((kamak_str){"" lit, sizeof(lit) - 1})
#endif

/**
 * @name Extensible-struct initializers
 * What the `*_INIT` macros expand to: a struct of type @p T with its
 * struct_size set, the listed members set, and everything else zero. C uses
 * designated initializers. C++ gets them only in C++20, and compilers then
 * warn about the members left out, so there a lambda value-initializes the
 * struct and assigns the members instead (C++11 and later; a constant
 * expression from C++17).
 * @{
 *
 * @def KAMAK_STRUCT_INIT
 * A @p T with only its struct_size set.
 *
 * @def KAMAK_STRUCT_INIT1
 * A @p T with its struct_size and member @p m1 set to @p v1.
 *
 * @def KAMAK_STRUCT_INIT2
 * A @p T with its struct_size, @p m1 set to @p v1 and @p m2 set to @p v2.
 */
#if defined(__cplusplus)
#  define KAMAK_STRUCT_INIT(T)                                                                     \
      ([]() -> T {                                                                                 \
        T kamak_init_v_{};                                                                         \
        kamak_init_v_.struct_size = static_cast<uint32_t>(sizeof(T));                              \
        return kamak_init_v_;                                                                      \
      }())
#  define KAMAK_STRUCT_INIT1(T, m1, v1)                                                            \
      ([]() -> T {                                                                                 \
        T kamak_init_v_{};                                                                         \
        kamak_init_v_.struct_size = static_cast<uint32_t>(sizeof(T));                              \
        kamak_init_v_.m1 = (v1);                                                                   \
        return kamak_init_v_;                                                                      \
      }())
#  define KAMAK_STRUCT_INIT2(T, m1, v1, m2, v2)                                                    \
      ([]() -> T {                                                                                 \
        T kamak_init_v_{};                                                                         \
        kamak_init_v_.struct_size = static_cast<uint32_t>(sizeof(T));                              \
        kamak_init_v_.m1 = (v1);                                                                   \
        kamak_init_v_.m2 = (v2);                                                                   \
        return kamak_init_v_;                                                                      \
      }())
#else
#  define KAMAK_STRUCT_INIT(T) {.struct_size = (uint32_t)sizeof(T)}
#  define KAMAK_STRUCT_INIT1(T, m1, v1) {.struct_size = (uint32_t)sizeof(T), .m1 = (v1)}
#  define KAMAK_STRUCT_INIT2(T, m1, v1, m2, v2)                                                    \
      {.struct_size = (uint32_t)sizeof(T), .m1 = (v1), .m2 = (v2)}
#endif
/** @} */

/** Brace initializer for an ::kamak_str member of a static or aggregate initializer. */
#define KAMAK_STR_INIT(lit) {"" lit, sizeof(lit) - 1}

/** Wraps a NUL-terminated string. NULL yields the empty slice {NULL, 0}. */
KAMAK_API kamak_str kamak_str_from_cstr(const char *s);

/** Byte-wise equality of two slices. */
KAMAK_API bool kamak_str_eq(kamak_str a, kamak_str b);

/** Returns true if @p s is well-formed UTF-8 (RFC 3629: no overlongs, no surrogates). */
KAMAK_API bool kamak_utf8_valid(kamak_str s);

/* ------------------------------------------------------------------------- */
/* Memory                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * A pluggable allocator. Every allocation libkamak makes goes through one of these.
 *
 * - `alloc_fn` returns memory aligned for any object type (like malloc), or NULL.
 *   It is never called with size 0.
 * - `realloc_fn` receives the block's current size in @p old_size. It is never
 *   called with a NULL pointer or a new size of 0.
 * - `free_fn` is never called with NULL.
 */
typedef struct kamak_allocator {
    void *(*alloc_fn)(void *ctx, size_t size); /**< Allocates @p size bytes. */
    /** Resizes the block at @p ptr from @p old_size to @p new_size bytes. */
    void *(*realloc_fn)(void *ctx, void *ptr, size_t old_size, size_t new_size);
    void (*free_fn)(void *ctx, void *ptr); /**< Frees the block at @p ptr. */
    void *ctx;                             /**< Passed to the three functions. */
} kamak_allocator;

/** The allocator used when NULL is passed: the C library's malloc/realloc/free. */
KAMAK_API const kamak_allocator *kamak_allocator_default(void);

/**
 * Frees memory that libkamak returned to the caller (for example the output of
 * kamak_json_write()). @p alloc must be the allocator passed to that function.
 */
KAMAK_API void kamak_free(const kamak_allocator *alloc, void *ptr);

/**
 * A bump allocator. Allocations are released all at once by kamak_arena_reset()
 * or kamak_arena_destroy(). Not thread-safe.
 */
typedef struct kamak_arena kamak_arena;

/**
 * Creates an arena.
 *
 * @param alloc      Backing allocator (NULL for the default). Must outlive the arena.
 * @param block_size Preferred size of each backing block; 0 selects 4 KiB.
 * @param max_bytes  Cap on the total bytes the arena may obtain from @p alloc;
 *                   0 means unlimited. Allocations beyond the cap fail.
 * @param out        Receives the arena.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_arena_create(const kamak_allocator *alloc,
                                                          size_t block_size, size_t max_bytes,
                                                          kamak_arena **out);

/** Destroys @p arena and every allocation made from it. */
KAMAK_API void kamak_arena_destroy(kamak_arena *arena);

/**
 * Allocates @p size bytes aligned to @p align: a power of two no greater than
 * `alignof(max_align_t)`, or 0 for that maximum. Returns NULL on exhaustion, on
 * overflow, on any other @p align, or if @p size is 0.
 */
KAMAK_API void *kamak_arena_alloc(kamak_arena *arena, size_t size, size_t align);

/** Copies @p s into the arena and NUL-terminates it. Returns {NULL, 0} on failure. */
KAMAK_API kamak_str kamak_arena_strdup(kamak_arena *arena, kamak_str s);

/** Releases all allocations but keeps the first block for reuse. */
KAMAK_API void kamak_arena_reset(kamak_arena *arena);

/** Bytes currently obtained from the backing allocator (for limits and metrics). */
KAMAK_API size_t kamak_arena_footprint(const kamak_arena *arena);

/* ------------------------------------------------------------------------- */
/* Version                                                                   */
/* ------------------------------------------------------------------------- */

/** The library version as "MAJOR.MINOR.PATCH" (the run-time value, not the header's). */
KAMAK_API const char *kamak_version_string(void);

/** The library version as (MAJOR << 16) | (MINOR << 8) | PATCH. */
KAMAK_API uint32_t kamak_version_number(void);

KAMAK_END_DECLS

#endif /* KAMAK_CORE_H */
