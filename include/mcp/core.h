/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file core.h
 * @brief Status codes, strings, allocators, arenas and version information.
 *
 * Conventions used by every libmcp header:
 *
 * - Functions that can fail return ::mcp_status and are marked #MCP_NODISCARD.
 * - Strings are UTF-8 and passed as ::mcp_str (pointer + length). They need not be
 *   NUL-terminated unless a function says otherwise.
 * - A `const mcp_allocator *` argument may be NULL, meaning mcp_allocator_default().
 * - Destroy and free functions accept NULL and do nothing.
 * - Option structs start with `uint32_t struct_size` and are initialised with the
 *   matching `*_INIT` macro, so fields can be added without breaking the ABI. The
 *   library reads only `struct_size` bytes, filling defaults for later fields, and
 *   refuses a struct larger than it knows with ::MCP_ERR_UNSUPPORTED. A struct the
 *   library fills in (a transport from its constructor) is initialised the same
 *   way, and the library writes only `struct_size` bytes of it. An option struct
 *   points to another extensible struct (NULL: its defaults) rather than
 *   embedding it, and the library copies it at create.
 * - The `*_INIT` macros work in C11 and in C++11 and later.
 * - Every callback takes a `void *` the application chose. It comes first,
 *   unless the callback is about a libmcp object (a call, a request, an
 *   input request), which then comes first and the pointer last. Structs of
 *   callbacks that a transport or framework implements (::mcp_sink,
 *   ::mcp_http_responder, ::mcp_client_transport) call it `ctx`; options
 *   call it `user`.
 * - Objects that act (servers, clients, transports, endpoints) are released
 *   with `*_destroy`; values and results (JSON documents, builders, client
 *   requests) with `*_free`.
 * - Strings handed to the operating system or libcurl (paths, URLs, argv,
 *   OAuth values) are NUL-terminated `const char *`; protocol data is
 *   ::mcp_str.
 * - Status queries (mcp_client_request_status(), mcp_json_builder_status())
 *   and functions whose status is advisory (mcp_server_notify_list_changed(),
 *   mcp_call_fail()) are not #MCP_NODISCARD.
 * - Getters take a const handle, except those that lock or sweep internal
 *   state (the counters of a server or HTTP endpoint).
 */
#ifndef MCP_CORE_H
#define MCP_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mcp/export.h"

MCP_BEGIN_DECLS

/* ------------------------------------------------------------------------- */
/* Status codes                                                              */
/* ------------------------------------------------------------------------- */

/**
 * Result of a libmcp operation. The numeric values are part of the ABI: new
 * codes are only ever appended.
 */
typedef enum mcp_status {
    MCP_OK = 0,                    /**< Success. */
    MCP_ERR_INVALID_ARGUMENT = 1,  /**< A required argument was NULL or out of its domain. */
    MCP_ERR_NO_MEMORY = 2,         /**< The allocator returned NULL. */
    MCP_ERR_LIMIT_EXCEEDED = 3,    /**< A configured size, depth or count limit was hit. */
    MCP_ERR_INVALID_UTF8 = 4,      /**< Input text was not well-formed UTF-8. */
    MCP_ERR_PARSE = 5,             /**< Input could not be parsed (JSON, base64, ...). */
    MCP_ERR_TYPE_MISMATCH = 6,     /**< A value had a different type than requested. */
    MCP_ERR_NOT_FOUND = 7,         /**< A looked-up item does not exist. */
    MCP_ERR_OUT_OF_RANGE = 8,      /**< A value does not fit the requested representation. */
    MCP_ERR_DUPLICATE_KEY = 9,     /**< A JSON object contained the same member name twice. */
    MCP_ERR_BUFFER_TOO_SMALL = 10, /**< The caller-supplied output buffer is too small. */
    MCP_ERR_UNSUPPORTED = 11,      /**< The operation is not supported by this build or peer. */
    MCP_ERR_IO = 12,               /**< A transport or operating-system I/O error. */
    MCP_ERR_PROTOCOL = 13,         /**< The peer violated the MCP or JSON-RPC specification. */
    MCP_ERR_INTERNAL = 14,         /**< An internal invariant failed; please report a bug. */
    /* Handler outcomes: not errors. Returned only by request handlers (see mcp/server.h). */
    MCP_PENDING = 15,        /**< The handler deferred; it will call mcp_call_complete() later. */
    MCP_INPUT_REQUIRED = 16, /**< The handler needs client input (multi round-trip request). */
    /* Client request outcomes (see mcp/client.h). */
    MCP_ERR_RPC = 17,         /**< The peer answered with a JSON-RPC error. */
    MCP_ERR_CANCELLED = 18,   /**< The request was cancelled before it completed. */
    MCP_ERR_TIMEOUT = 19,     /**< The request did not complete in time. */
    MCP_ERR_UNAUTHORIZED = 20 /**< The server refused the request, and authorization failed. */
} mcp_status;

/** Returns a static, human-readable name for @p status (never NULL). */
MCP_API const char *mcp_status_str(mcp_status status);

/* ------------------------------------------------------------------------- */
/* Strings                                                                   */
/* ------------------------------------------------------------------------- */

/** A borrowed UTF-8 string slice. `ptr` may be NULL only when `len` is 0. */
typedef struct mcp_str {
    const char *ptr; /**< First byte. */
    size_t len;      /**< Length in bytes. */
} mcp_str;

/** Builds an ::mcp_str from a string literal without calling strlen. */
#ifdef __cplusplus
#  define MCP_STR(lit) (mcp_str{"" lit, sizeof(lit) - 1})
#else
#  define MCP_STR(lit) ((mcp_str){"" lit, sizeof(lit) - 1})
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
 * @def MCP_STRUCT_INIT
 * A @p T with only its struct_size set.
 *
 * @def MCP_STRUCT_INIT1
 * A @p T with its struct_size and member @p m1 set to @p v1.
 *
 * @def MCP_STRUCT_INIT2
 * A @p T with its struct_size, @p m1 set to @p v1 and @p m2 set to @p v2.
 */
#if defined(__cplusplus)
#  define MCP_STRUCT_INIT(T)                                                                       \
      ([]() -> T {                                                                                 \
        T mcp_init_v_{};                                                                           \
        mcp_init_v_.struct_size = static_cast<uint32_t>(sizeof(T));                                \
        return mcp_init_v_;                                                                        \
      }())
#  define MCP_STRUCT_INIT1(T, m1, v1)                                                              \
      ([]() -> T {                                                                                 \
        T mcp_init_v_{};                                                                           \
        mcp_init_v_.struct_size = static_cast<uint32_t>(sizeof(T));                                \
        mcp_init_v_.m1 = (v1);                                                                     \
        return mcp_init_v_;                                                                        \
      }())
#  define MCP_STRUCT_INIT2(T, m1, v1, m2, v2)                                                      \
      ([]() -> T {                                                                                 \
        T mcp_init_v_{};                                                                           \
        mcp_init_v_.struct_size = static_cast<uint32_t>(sizeof(T));                                \
        mcp_init_v_.m1 = (v1);                                                                     \
        mcp_init_v_.m2 = (v2);                                                                     \
        return mcp_init_v_;                                                                        \
      }())
#else
#  define MCP_STRUCT_INIT(T) {.struct_size = (uint32_t)sizeof(T)}
#  define MCP_STRUCT_INIT1(T, m1, v1) {.struct_size = (uint32_t)sizeof(T), .m1 = (v1)}
#  define MCP_STRUCT_INIT2(T, m1, v1, m2, v2)                                                      \
      {.struct_size = (uint32_t)sizeof(T), .m1 = (v1), .m2 = (v2)}
#endif
/** @} */

/** Brace initializer for an ::mcp_str member of a static or aggregate initializer. */
#define MCP_STR_INIT(lit) {"" lit, sizeof(lit) - 1}

/** Wraps a NUL-terminated string. NULL yields the empty slice {NULL, 0}. */
MCP_API mcp_str mcp_str_from_cstr(const char *s);

/** Byte-wise equality of two slices. */
MCP_API bool mcp_str_eq(mcp_str a, mcp_str b);

/** Returns true if @p s is well-formed UTF-8 (RFC 3629: no overlongs, no surrogates). */
MCP_API bool mcp_utf8_valid(mcp_str s);

/* ------------------------------------------------------------------------- */
/* Memory                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * A pluggable allocator. Every allocation libmcp makes goes through one of these.
 *
 * - `alloc_fn` returns memory aligned for any object type (like malloc), or NULL.
 *   It is never called with size 0.
 * - `realloc_fn` receives the block's current size in @p old_size. It is never
 *   called with a NULL pointer or a new size of 0.
 * - `free_fn` is never called with NULL.
 */
typedef struct mcp_allocator {
    void *(*alloc_fn)(void *ctx, size_t size); /**< Allocates @p size bytes. */
    /** Resizes the block at @p ptr from @p old_size to @p new_size bytes. */
    void *(*realloc_fn)(void *ctx, void *ptr, size_t old_size, size_t new_size);
    void (*free_fn)(void *ctx, void *ptr); /**< Frees the block at @p ptr. */
    void *ctx;                             /**< Passed to the three functions. */
} mcp_allocator;

/** The allocator used when NULL is passed: the C library's malloc/realloc/free. */
MCP_API const mcp_allocator *mcp_allocator_default(void);

/**
 * Frees memory that libmcp returned to the caller (for example the output of
 * mcp_json_write()). @p alloc must be the allocator passed to that function.
 */
MCP_API void mcp_free(const mcp_allocator *alloc, void *ptr);

/**
 * A bump allocator. Allocations are released all at once by mcp_arena_reset()
 * or mcp_arena_destroy(). Not thread-safe.
 */
typedef struct mcp_arena mcp_arena;

/**
 * Creates an arena.
 *
 * @param alloc      Backing allocator (NULL for the default). Must outlive the arena.
 * @param block_size Preferred size of each backing block; 0 selects 4 KiB.
 * @param max_bytes  Cap on the total bytes the arena may obtain from @p alloc;
 *                   0 means unlimited. Allocations beyond the cap fail.
 * @param out        Receives the arena.
 */
MCP_NODISCARD MCP_API mcp_status mcp_arena_create(const mcp_allocator *alloc, size_t block_size,
                                                  size_t max_bytes, mcp_arena **out);

/** Destroys @p arena and every allocation made from it. */
MCP_API void mcp_arena_destroy(mcp_arena *arena);

/**
 * Allocates @p size bytes aligned to @p align: a power of two no greater than
 * `alignof(max_align_t)`, or 0 for that maximum. Returns NULL on exhaustion, on
 * overflow, on any other @p align, or if @p size is 0.
 */
MCP_API void *mcp_arena_alloc(mcp_arena *arena, size_t size, size_t align);

/** Copies @p s into the arena and NUL-terminates it. Returns {NULL, 0} on failure. */
MCP_API mcp_str mcp_arena_strdup(mcp_arena *arena, mcp_str s);

/** Releases all allocations but keeps the first block for reuse. */
MCP_API void mcp_arena_reset(mcp_arena *arena);

/** Bytes currently obtained from the backing allocator (for limits and metrics). */
MCP_API size_t mcp_arena_footprint(const mcp_arena *arena);

/* ------------------------------------------------------------------------- */
/* Version                                                                   */
/* ------------------------------------------------------------------------- */

/** The library version as "MAJOR.MINOR.PATCH" (the run-time value, not the header's). */
MCP_API const char *mcp_version_string(void);

/** The library version as (MAJOR << 16) | (MINOR << 8) | PATCH. */
MCP_API uint32_t mcp_version_number(void);

MCP_END_DECLS

#endif /* MCP_CORE_H */
