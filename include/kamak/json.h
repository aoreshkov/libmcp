/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file json.h
 * @brief JSON reading and building.
 *
 * libkamak exposes JSON through opaque handles so that the backend (currently
 * yyjson) can change without breaking the API.
 *
 * - Reading: kamak_json_parse() produces an immutable ::kamak_json_doc. Every
 *   ::kamak_json pointer obtained from it is borrowed and stays valid until
 *   kamak_json_doc_free().
 * - Building: an ::kamak_json_builder owns every ::kamak_json_mut created from it.
 *   Constructors return NULL on failure and record the first error in the
 *   builder ("sticky" error), so a whole tree can be built and checked once with
 *   kamak_json_builder_status().
 *
 * The parser is strict RFC 8259 plus I-JSON (RFC 7493) rules: well-formed
 * UTF-8, no unpaired surrogate escapes, no NaN/Infinity, no comments or
 * trailing commas, and (by default) no duplicate object member names. Input is
 * bounded by ::kamak_json_limits.
 */
#ifndef KAMAK_JSON_H
#define KAMAK_JSON_H

#include "kamak/core.h"

KAMAK_BEGIN_DECLS

/** JSON value kinds. Integers and reals are both ::KAMAK_JSON_NUMBER. */
typedef enum kamak_json_type {
    KAMAK_JSON_INVALID = 0, /**< Returned for a NULL value pointer. */
    KAMAK_JSON_NULL = 1,
    KAMAK_JSON_BOOL = 2,
    KAMAK_JSON_NUMBER = 3,
    KAMAK_JSON_STRING = 4,
    KAMAK_JSON_ARRAY = 5,
    KAMAK_JSON_OBJECT = 6
} kamak_json_type;

/** Resource limits applied by kamak_json_parse(). */
typedef struct kamak_json_limits {
    uint32_t struct_size;       /**< sizeof(kamak_json_limits); set by #KAMAK_JSON_LIMITS_INIT. */
    uint32_t max_depth;         /**< Maximum nesting of arrays/objects. Default 64. */
    size_t max_input_bytes;     /**< Maximum document size. Default 4 MiB. */
    size_t max_string_bytes;    /**< Maximum decoded length of one string or key. Default 1 MiB. */
    size_t max_container_items; /**< Maximum elements of one array or members of one object. Default
                                   100000. */
    bool allow_duplicate_keys; /**< Accept repeated member names (first one wins). Default false. */
} kamak_json_limits;

/** Default limits, suitable for MCP messages received from untrusted peers. */
#define KAMAK_JSON_LIMITS_INIT                                                                     \
    {(uint32_t)sizeof(kamak_json_limits),                                                          \
     64u,                                                                                          \
     (size_t)4 * 1024 * 1024,                                                                      \
     (size_t)1024 * 1024,                                                                          \
     (size_t)100000,                                                                               \
     false}

/** Details of a parse failure. */
typedef struct kamak_json_error {
    kamak_status status; /**< Same value kamak_json_parse() returned. */
    size_t offset;       /**< Byte offset in the input where the problem was detected. */
    char message[96];    /**< NUL-terminated English description. */
} kamak_json_error;

/* ------------------------------------------------------------------------- */
/* Reading                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct kamak_json_doc kamak_json_doc; /**< A parsed, immutable document. */
typedef struct kamak_json kamak_json;         /**< A value inside an ::kamak_json_doc. */

/**
 * Parses @p len bytes at @p data. The input is not modified and need not be
 * NUL-terminated.
 *
 * @param data   The JSON text.
 * @param len    Its length in bytes.
 * @param limits NULL selects #KAMAK_JSON_LIMITS_INIT.
 * @param alloc  Allocator for the document; must outlive it. NULL for the default.
 * @param out    Receives the document on success; set to NULL on failure.
 * @param err    Optional; filled on failure.
 * @return KAMAK_OK, KAMAK_ERR_PARSE, KAMAK_ERR_INVALID_UTF8, KAMAK_ERR_LIMIT_EXCEEDED,
 *         KAMAK_ERR_DUPLICATE_KEY, KAMAK_ERR_NO_MEMORY or KAMAK_ERR_INVALID_ARGUMENT.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_parse(const char *data, size_t len,
                                                        const kamak_json_limits *limits,
                                                        const kamak_allocator *alloc,
                                                        kamak_json_doc **out,
                                                        kamak_json_error *err);

/** Frees @p doc and invalidates every value borrowed from it. */
KAMAK_API void kamak_json_doc_free(kamak_json_doc *doc);

/** The root value of @p doc. */
KAMAK_API const kamak_json *kamak_json_doc_root(const kamak_json_doc *doc);

/** The kind of @p v; ::KAMAK_JSON_INVALID if @p v is NULL. */
KAMAK_API kamak_json_type kamak_json_type_of(const kamak_json *v);

/** True if @p v is a number with no fractional part or exponent that fits int64 or uint64. */
KAMAK_API bool kamak_json_is_integer(const kamak_json *v);

/** The value of a boolean. Fails with KAMAK_ERR_TYPE_MISMATCH for any other kind. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_get_bool(const kamak_json *v, bool *out);

/** Fails with KAMAK_ERR_TYPE_MISMATCH for non-integers and KAMAK_ERR_OUT_OF_RANGE beyond int64. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_get_int64(const kamak_json *v, int64_t *out);

/** Any number, converted to double. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_get_double(const kamak_json *v, double *out);

/** The string's bytes. The slice is NUL-terminated and borrowed from the document. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_get_string(const kamak_json *v, kamak_str *out);

/** Number of array elements or object members; 0 for any other kind. */
KAMAK_API size_t kamak_json_size(const kamak_json *v);

/** Member @p key of object @p obj, or NULL if absent or @p obj is not an object. */
KAMAK_API const kamak_json *kamak_json_obj_get(const kamak_json *obj, kamak_str key);

/** Element @p index of array @p arr, or NULL. May be O(n); prefer iterators for loops. */
KAMAK_API const kamak_json *kamak_json_arr_get(const kamak_json *arr, size_t index);

/** Iterator state for arrays and objects. Treat as opaque. */
typedef struct kamak_json_iter {
    uintptr_t opaque_[4]; /**< Private. */
} kamak_json_iter;

/** Starts iterating array @p arr. Returns false if @p arr is not an array. */
KAMAK_API bool kamak_json_arr_iter_init(const kamak_json *arr, kamak_json_iter *it);

/** Next element, or NULL at the end. */
KAMAK_API const kamak_json *kamak_json_arr_iter_next(kamak_json_iter *it);

/** Starts iterating object @p obj in document order. Returns false if not an object. */
KAMAK_API bool kamak_json_obj_iter_init(const kamak_json *obj, kamak_json_iter *it);

/** Next member's value (and its name in @p key if non-NULL), or NULL at the end. */
KAMAK_API const kamak_json *kamak_json_obj_iter_next(kamak_json_iter *it, kamak_str *key);

/** Deep structural equality. Object member order is ignored. */
KAMAK_API bool kamak_json_equal(const kamak_json *a, const kamak_json *b);

/**
 * Serialises @p v compactly (no whitespace, no raw newlines) into a new
 * NUL-terminated buffer allocated with @p alloc. Free it with kamak_free().
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_write(const kamak_json *v,
                                                        const kamak_allocator *alloc, char **out,
                                                        size_t *out_len);

/* ------------------------------------------------------------------------- */
/* Building                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct kamak_json_builder kamak_json_builder; /**< Owns a tree of mutable values. */
typedef struct kamak_json_mut kamak_json_mut;         /**< A value owned by a builder. */

/** Creates a builder. @p alloc must outlive it. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_builder_create(const kamak_allocator *alloc,
                                                                 kamak_json_builder **out);

/** Frees @p b and every value created from it. */
KAMAK_API void kamak_json_builder_free(kamak_json_builder *b);

/** The first error any operation on @p b reported, or KAMAK_OK. */
KAMAK_API kamak_status kamak_json_builder_status(const kamak_json_builder *b);

/**
 * @name Value constructors
 * Each returns a new value owned by @p b, or NULL once @p b has failed (see
 * kamak_json_builder_status()).
 * @{
 */
/** A `null`. */
KAMAK_API kamak_json_mut *kamak_json_mut_null(kamak_json_builder *b);
/** A `true` or `false`. */
KAMAK_API kamak_json_mut *kamak_json_mut_bool(kamak_json_builder *b, bool value);
/** An integer. */
KAMAK_API kamak_json_mut *kamak_json_mut_int64(kamak_json_builder *b, int64_t value);
/** Fails (NULL, KAMAK_ERR_INVALID_ARGUMENT) for NaN and infinities, which JSON cannot represent. */
KAMAK_API kamak_json_mut *kamak_json_mut_double(kamak_json_builder *b, double value);
/** Copies @p value. Fails with KAMAK_ERR_INVALID_UTF8 for malformed text. */
KAMAK_API kamak_json_mut *kamak_json_mut_string(kamak_json_builder *b, kamak_str value);
/** An empty array. */
KAMAK_API kamak_json_mut *kamak_json_mut_array(kamak_json_builder *b);
/** An empty object. */
KAMAK_API kamak_json_mut *kamak_json_mut_object(kamak_json_builder *b);
/** @} */

/** Deep-copies an immutable value into the builder. */
KAMAK_API kamak_json_mut *kamak_json_mut_copy(kamak_json_builder *b, const kamak_json *v);

/** Parses @p text with default limits and copies the result into the builder. */
KAMAK_API kamak_json_mut *kamak_json_mut_parse(kamak_json_builder *b, kamak_str text);

/**
 * Sets member @p key of @p obj to @p value, replacing any existing member with
 * that name. @p key is copied. A NULL @p value propagates the builder's error.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_mut_obj_put(kamak_json_builder *b,
                                                              kamak_json_mut *obj, kamak_str key,
                                                              kamak_json_mut *value);

/** Appends @p value to @p arr. A NULL @p value propagates the builder's error. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_mut_arr_push(kamak_json_builder *b,
                                                               kamak_json_mut *arr,
                                                               kamak_json_mut *value);

/** Type of a builder value; #KAMAK_JSON_INVALID for NULL. */
KAMAK_API kamak_json_type kamak_json_mut_type_of(const kamak_json_mut *v);

/** Member @p key of object @p obj, or NULL if absent or @p obj is not an object. */
KAMAK_API kamak_json_mut *kamak_json_mut_obj_get(kamak_json_mut *obj, kamak_str key);

/** Borrows the bytes of a builder string value (valid while the builder lives). */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_mut_get_string(const kamak_json_mut *v,
                                                                 kamak_str *out);

/** Serialises @p v like kamak_json_write(). Fails if the builder holds an error. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_mut_write(const kamak_json_builder *b,
                                                            const kamak_json_mut *v,
                                                            const kamak_allocator *alloc,
                                                            char **out, size_t *out_len);

KAMAK_END_DECLS

#endif /* KAMAK_JSON_H */
