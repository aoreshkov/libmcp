/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file json.h
 * @brief JSON reading and building.
 *
 * libmcp exposes JSON through opaque handles so that the backend (currently
 * yyjson) can change without breaking the API.
 *
 * - Reading: mcp_json_parse() produces an immutable ::mcp_json_doc. Every
 *   ::mcp_json pointer obtained from it is borrowed and stays valid until
 *   mcp_json_doc_free().
 * - Building: an ::mcp_json_builder owns every ::mcp_json_mut created from it.
 *   Constructors return NULL on failure and record the first error in the
 *   builder ("sticky" error), so a whole tree can be built and checked once with
 *   mcp_json_builder_status().
 *
 * The parser is strict RFC 8259 plus I-JSON (RFC 7493) rules: well-formed
 * UTF-8, no unpaired surrogate escapes, no NaN/Infinity, no comments or
 * trailing commas, and (by default) no duplicate object member names. Input is
 * bounded by ::mcp_json_limits.
 */
#ifndef MCP_JSON_H
#define MCP_JSON_H

#include "mcp/core.h"

MCP_BEGIN_DECLS

/** JSON value kinds. Integers and reals are both ::MCP_JSON_NUMBER. */
typedef enum mcp_json_type {
    MCP_JSON_INVALID = 0, /**< Returned for a NULL value pointer. */
    MCP_JSON_NULL = 1,
    MCP_JSON_BOOL = 2,
    MCP_JSON_NUMBER = 3,
    MCP_JSON_STRING = 4,
    MCP_JSON_ARRAY = 5,
    MCP_JSON_OBJECT = 6
} mcp_json_type;

/** Resource limits applied by mcp_json_parse(). */
typedef struct mcp_json_limits {
    uint32_t struct_size;       /**< sizeof(mcp_json_limits); set by #MCP_JSON_LIMITS_INIT. */
    uint32_t max_depth;         /**< Maximum nesting of arrays/objects. Default 64. */
    size_t max_input_bytes;     /**< Maximum document size. Default 4 MiB. */
    size_t max_string_bytes;    /**< Maximum decoded length of one string or key. Default 1 MiB. */
    size_t max_container_items; /**< Maximum elements of one array or members of one object. Default
                                   100000. */
    bool allow_duplicate_keys; /**< Accept repeated member names (first one wins). Default false. */
} mcp_json_limits;

/** Default limits, suitable for MCP messages received from untrusted peers. */
#define MCP_JSON_LIMITS_INIT                                                                       \
    {(uint32_t)sizeof(mcp_json_limits),                                                            \
     64u,                                                                                          \
     (size_t)4 * 1024 * 1024,                                                                      \
     (size_t)1024 * 1024,                                                                          \
     (size_t)100000,                                                                               \
     false}

/** Details of a parse failure. */
typedef struct mcp_json_error {
    mcp_status status; /**< Same value mcp_json_parse() returned. */
    size_t offset;     /**< Byte offset in the input where the problem was detected. */
    char message[96];  /**< NUL-terminated English description. */
} mcp_json_error;

/* ------------------------------------------------------------------------- */
/* Reading                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct mcp_json_doc mcp_json_doc; /**< A parsed, immutable document. */
typedef struct mcp_json mcp_json;         /**< A value inside an ::mcp_json_doc. */

/**
 * Parses @p len bytes at @p data. The input is not modified and need not be
 * NUL-terminated.
 *
 * @param data   The JSON text.
 * @param len    Its length in bytes.
 * @param limits NULL selects #MCP_JSON_LIMITS_INIT.
 * @param alloc  Allocator for the document; must outlive it. NULL for the default.
 * @param out    Receives the document on success; set to NULL on failure.
 * @param err    Optional; filled on failure.
 * @return MCP_OK, MCP_ERR_PARSE, MCP_ERR_INVALID_UTF8, MCP_ERR_LIMIT_EXCEEDED,
 *         MCP_ERR_DUPLICATE_KEY, MCP_ERR_NO_MEMORY or MCP_ERR_INVALID_ARGUMENT.
 */
MCP_NODISCARD MCP_API mcp_status mcp_json_parse(const char *data, size_t len,
                                                const mcp_json_limits *limits,
                                                const mcp_allocator *alloc, mcp_json_doc **out,
                                                mcp_json_error *err);

/** Frees @p doc and invalidates every value borrowed from it. */
MCP_API void mcp_json_doc_free(mcp_json_doc *doc);

/** The root value of @p doc. */
MCP_API const mcp_json *mcp_json_doc_root(const mcp_json_doc *doc);

/** The kind of @p v; ::MCP_JSON_INVALID if @p v is NULL. */
MCP_API mcp_json_type mcp_json_type_of(const mcp_json *v);

/** True if @p v is a number with no fractional part or exponent that fits int64 or uint64. */
MCP_API bool mcp_json_is_integer(const mcp_json *v);

/** The value of a boolean. Fails with MCP_ERR_TYPE_MISMATCH for any other kind. */
MCP_NODISCARD MCP_API mcp_status mcp_json_get_bool(const mcp_json *v, bool *out);

/** Fails with MCP_ERR_TYPE_MISMATCH for non-integers and MCP_ERR_OUT_OF_RANGE beyond int64. */
MCP_NODISCARD MCP_API mcp_status mcp_json_get_int64(const mcp_json *v, int64_t *out);

/** Any number, converted to double. */
MCP_NODISCARD MCP_API mcp_status mcp_json_get_double(const mcp_json *v, double *out);

/** The string's bytes. The slice is NUL-terminated and borrowed from the document. */
MCP_NODISCARD MCP_API mcp_status mcp_json_get_string(const mcp_json *v, mcp_str *out);

/** Number of array elements or object members; 0 for any other kind. */
MCP_API size_t mcp_json_size(const mcp_json *v);

/** Member @p key of object @p obj, or NULL if absent or @p obj is not an object. */
MCP_API const mcp_json *mcp_json_obj_get(const mcp_json *obj, mcp_str key);

/** Element @p index of array @p arr, or NULL. May be O(n); prefer iterators for loops. */
MCP_API const mcp_json *mcp_json_arr_get(const mcp_json *arr, size_t index);

/** Iterator state for arrays and objects. Treat as opaque. */
typedef struct mcp_json_iter {
    uintptr_t opaque_[4]; /**< Private. */
} mcp_json_iter;

/** Starts iterating array @p arr. Returns false if @p arr is not an array. */
MCP_API bool mcp_json_arr_iter_init(const mcp_json *arr, mcp_json_iter *it);

/** Next element, or NULL at the end. */
MCP_API const mcp_json *mcp_json_arr_iter_next(mcp_json_iter *it);

/** Starts iterating object @p obj in document order. Returns false if not an object. */
MCP_API bool mcp_json_obj_iter_init(const mcp_json *obj, mcp_json_iter *it);

/** Next member's value (and its name in @p key if non-NULL), or NULL at the end. */
MCP_API const mcp_json *mcp_json_obj_iter_next(mcp_json_iter *it, mcp_str *key);

/** Deep structural equality. Object member order is ignored. */
MCP_API bool mcp_json_equal(const mcp_json *a, const mcp_json *b);

/**
 * Serialises @p v compactly (no whitespace, no raw newlines) into a new
 * NUL-terminated buffer allocated with @p alloc. Free it with mcp_free().
 */
MCP_NODISCARD MCP_API mcp_status mcp_json_write(const mcp_json *v, const mcp_allocator *alloc,
                                                char **out, size_t *out_len);

/* ------------------------------------------------------------------------- */
/* Building                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct mcp_json_builder mcp_json_builder; /**< Owns a tree of mutable values. */
typedef struct mcp_json_mut mcp_json_mut;         /**< A value owned by a builder. */

/** Creates a builder. @p alloc must outlive it. */
MCP_NODISCARD MCP_API mcp_status mcp_json_builder_create(const mcp_allocator *alloc,
                                                         mcp_json_builder **out);

/** Frees @p b and every value created from it. */
MCP_API void mcp_json_builder_free(mcp_json_builder *b);

/** The first error any operation on @p b reported, or MCP_OK. */
MCP_API mcp_status mcp_json_builder_status(const mcp_json_builder *b);

/**
 * @name Value constructors
 * Each returns a new value owned by @p b, or NULL once @p b has failed (see
 * mcp_json_builder_status()).
 * @{
 */
/** A `null`. */
MCP_API mcp_json_mut *mcp_json_mut_null(mcp_json_builder *b);
/** A `true` or `false`. */
MCP_API mcp_json_mut *mcp_json_mut_bool(mcp_json_builder *b, bool value);
/** An integer. */
MCP_API mcp_json_mut *mcp_json_mut_int64(mcp_json_builder *b, int64_t value);
/** Fails (NULL, MCP_ERR_INVALID_ARGUMENT) for NaN and infinities, which JSON cannot represent. */
MCP_API mcp_json_mut *mcp_json_mut_double(mcp_json_builder *b, double value);
/** Copies @p value. Fails with MCP_ERR_INVALID_UTF8 for malformed text. */
MCP_API mcp_json_mut *mcp_json_mut_string(mcp_json_builder *b, mcp_str value);
/** An empty array. */
MCP_API mcp_json_mut *mcp_json_mut_array(mcp_json_builder *b);
/** An empty object. */
MCP_API mcp_json_mut *mcp_json_mut_object(mcp_json_builder *b);
/** @} */

/** Deep-copies an immutable value into the builder. */
MCP_API mcp_json_mut *mcp_json_mut_copy(mcp_json_builder *b, const mcp_json *v);

/** Parses @p text with default limits and copies the result into the builder. */
MCP_API mcp_json_mut *mcp_json_mut_parse(mcp_json_builder *b, mcp_str text);

/**
 * Sets member @p key of @p obj to @p value, replacing any existing member with
 * that name. @p key is copied. A NULL @p value propagates the builder's error.
 */
MCP_NODISCARD MCP_API mcp_status mcp_json_mut_obj_put(mcp_json_builder *b, mcp_json_mut *obj,
                                                      mcp_str key, mcp_json_mut *value);

/** Appends @p value to @p arr. A NULL @p value propagates the builder's error. */
MCP_NODISCARD MCP_API mcp_status mcp_json_mut_arr_push(mcp_json_builder *b, mcp_json_mut *arr,
                                                       mcp_json_mut *value);

/** Type of a builder value; #MCP_JSON_INVALID for NULL. */
MCP_API mcp_json_type mcp_json_mut_type_of(const mcp_json_mut *v);

/** Member @p key of object @p obj, or NULL if absent or @p obj is not an object. */
MCP_API mcp_json_mut *mcp_json_mut_obj_get(mcp_json_mut *obj, mcp_str key);

/** Borrows the bytes of a builder string value (valid while the builder lives). */
MCP_NODISCARD MCP_API mcp_status mcp_json_mut_get_string(const mcp_json_mut *v, mcp_str *out);

/** Serialises @p v like mcp_json_write(). Fails if the builder holds an error. */
MCP_NODISCARD MCP_API mcp_status mcp_json_mut_write(const mcp_json_builder *b,
                                                    const mcp_json_mut *v,
                                                    const mcp_allocator *alloc, char **out,
                                                    size_t *out_len);

MCP_END_DECLS

#endif /* MCP_JSON_H */
