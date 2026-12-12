/* SPDX-License-Identifier: Apache-2.0 */
/*
 * JSON facade backed by yyjson.
 *
 * The bundled yyjson is compiled into this translation unit with `yyjson_api`
 * defined as `static`, so none of its symbols escape libkamak. This avoids
 * clashes when an application links its own copy of yyjson, in both static and
 * shared builds. With KAMAK_SYSTEM_YYJSON (the KAMAK_USE_SYSTEM_YYJSON build
 * option, for distributions), libkamak links an installed yyjson instead.
 *
 * This file is the replaceable JSON backend and is therefore exempt from the
 * freestanding check (scripts/check_freestanding.cmake).
 */

#if !defined(KAMAK_SYSTEM_YYJSON)
/* yyjson configuration: strict RFC 8259 only, no file I/O, no extras. An
 * installed yyjson keeps its own configuration: libkamak passes no reader or
 * writer flag that relaxes RFC 8259, so the non-standard parts stay unused. */
#  define YYJSON_DISABLE_NON_STANDARD 1
#  define YYJSON_DISABLE_UTILS 1
#  define YYJSON_DISABLE_FILE 1
#  define YYJSON_DISABLE_INCR_READER 1
#  define yyjson_api static
#endif

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wpragmas"
#  pragma GCC diagnostic ignored "-Wunknown-warning-option"
#  pragma GCC diagnostic ignored "-Wconversion"
#  pragma GCC diagnostic ignored "-Wsign-conversion"
#  pragma GCC diagnostic ignored "-Wcast-qual"
#  pragma GCC diagnostic ignored "-Wshadow"
#  pragma GCC diagnostic ignored "-Wmissing-prototypes"
#  pragma GCC diagnostic ignored "-Wunused-function"
#  pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#  pragma GCC diagnostic ignored "-Wformat-nonliteral"
#  pragma GCC diagnostic ignored "-Wcast-align"
#  pragma GCC diagnostic ignored "-Wpedantic"
#  pragma GCC diagnostic ignored "-Wstrict-prototypes"
#  pragma GCC diagnostic ignored "-Wvla"
#  pragma GCC diagnostic ignored "-Wunused-parameter"
#  pragma GCC diagnostic ignored "-Wunused-macros"
#  pragma GCC diagnostic ignored "-Wdouble-promotion"
#  pragma GCC diagnostic ignored "-Wfloat-equal"
#  pragma GCC diagnostic ignored "-Wundef"
#elif defined(_MSC_VER)
#  pragma warning(push, 0)
#endif

#if defined(KAMAK_SYSTEM_YYJSON)
#  include <yyjson.h>
#else
#  include "yyjson.c" /* NOLINT(bugprone-suspicious-include): single-TU vendoring keeps yyjson symbols internal */
#endif

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#  pragma warning(pop)
#endif

/* The oldest yyjson release the backend is tested with (CMakeLists.txt checks it too). */
#if !defined(YYJSON_VERSION_HEX) || YYJSON_VERSION_HEX < 0x000A00
#  error "libkamak needs yyjson 0.10.0 or later"
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "internal.h"
#include "kamak/json.h"

_Static_assert(sizeof(yyjson_arr_iter) <= sizeof(kamak_json_iter), "kamak_json_iter too small");
_Static_assert(sizeof(yyjson_obj_iter) <= sizeof(kamak_json_iter), "kamak_json_iter too small");

/* ------------------------------------------------------------------------- */
/* Allocator bridge                                                          */
/* ------------------------------------------------------------------------- */

static void *bridge_malloc(void *ctx, size_t size)
{
    const kamak_allocator *a = ctx;
    return a->alloc_fn(a->ctx, size != 0 ? size : 1);
}

static void *bridge_realloc(void *ctx, void *ptr, size_t old_size, size_t size)
{
    const kamak_allocator *a = ctx;
    if (ptr == NULL) {
        return bridge_malloc(ctx, size);
    }
    return a->realloc_fn(a->ctx, ptr, old_size, size != 0 ? size : 1);
}

static void bridge_free(void *ctx, void *ptr)
{
    const kamak_allocator *a = ctx;
    if (ptr != NULL) {
        a->free_fn(a->ctx, ptr);
    }
}

static yyjson_alc make_alc(const kamak_allocator *a)
{
    KAMAK__ASSERT(a != NULL);
    yyjson_alc alc;
    alc.malloc = bridge_malloc;
    alc.realloc = bridge_realloc;
    alc.free = bridge_free;
    /* Drops const without -Wcast-qual noise; only ever read back as const. */
    alc.ctx = (void *)(uintptr_t)a; /* NOLINT(performance-no-int-to-ptr) */
    return alc;
}

/* ------------------------------------------------------------------------- */
/* Handles                                                                   */
/* ------------------------------------------------------------------------- */

struct kamak_json_doc {
    yyjson_doc *doc;
    const kamak_allocator *alloc;
    yyjson_alc alc;
};

struct kamak_json_builder {
    yyjson_mut_doc *doc;
    const kamak_allocator *alloc;
    yyjson_alc alc;
    kamak_status status;
};

/* Opaque public value types are yyjson values in disguise. */
static inline yyjson_val *V(const kamak_json *v)
{
    /* Const-dropping cast; uintptr_t avoids -Wcast-qual. */
    return (yyjson_val *)(uintptr_t)v; // NOLINT(performance-no-int-to-ptr)
}

static inline const kamak_json *PV(yyjson_val *v)
{
    return (const kamak_json *)v;
}

static inline yyjson_mut_val *MV(const kamak_json_mut *v)
{
    /* Const-dropping cast; uintptr_t avoids -Wcast-qual. */
    return (yyjson_mut_val *)(uintptr_t)v; // NOLINT(performance-no-int-to-ptr)
}

static inline kamak_json_mut *PMV(yyjson_mut_val *v)
{
    return (kamak_json_mut *)v;
}

/* ------------------------------------------------------------------------- */
/* Parsing                                                                   */
/* ------------------------------------------------------------------------- */

static void set_error(kamak_json_error *err, kamak_status status, size_t offset, const char *msg)
{
    if (err == NULL) {
        return;
    }
    err->status = status;
    err->offset = offset;
    (void)snprintf(err->message, sizeof err->message, "%s", msg != NULL ? msg : "");
}

kamak_status kamak__json_limits_resolve(const kamak_json_limits *in, kamak_json_limits *out)
{
    const kamak_json_limits def = KAMAK_JSON_LIMITS_INIT;
    *out = def;
    if (in == NULL) {
        return KAMAK_OK;
    }
    if (in->struct_size < sizeof(uint32_t)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (in->struct_size > sizeof *out) {
        return KAMAK_ERR_UNSUPPORTED; /* caller compiled against a newer libkamak */
    }
    memcpy(out, in, in->struct_size);
    out->struct_size = (uint32_t)sizeof *out;
    return KAMAK_OK;
}

/*
 * Cheap pre-scan that bounds nesting depth before the parser allocates
 * anything, so "[[[[..." cannot be used to amplify memory use. String contents
 * are skipped; malformed input is left for the parser to diagnose.
 */
static kamak_status prescan_depth(const char *s, size_t n, uint32_t max_depth, uint32_t *depth_out,
                                  size_t *bad_offset)
{
    uint32_t depth = 0;
    uint32_t max_seen = 0;
    bool in_string = false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (in_string) {
            if (c == '\\') {
                i++;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        switch (c) {
        case '"':
            in_string = true;
            break;
        case '[':
        case '{':
            if (depth == max_depth) {
                *bad_offset = i;
                return KAMAK_ERR_LIMIT_EXCEEDED;
            }
            depth++;
            if (depth > max_seen) {
                max_seen = depth;
            }
            break;
        case ']':
        case '}':
            if (depth > 0) {
                depth--;
            }
            break;
        default:
            break;
        }
    }
    *depth_out = max_seen;
    return KAMAK_OK;
}

static int key_cmp(const void *pa, const void *pb)
{
    yyjson_val *a = *(yyjson_val *const *)pa;
    yyjson_val *b = *(yyjson_val *const *)pb;
    size_t la = yyjson_get_len(a);
    size_t lb = yyjson_get_len(b);
    if (la != lb) {
        return la < lb ? -1 : 1;
    }
    return memcmp(yyjson_get_str(a), yyjson_get_str(b), la);
}

typedef struct walk_scratch {
    const kamak_allocator *alloc;
    yyjson_val **keys;
    size_t keys_cap;
} walk_scratch;

static kamak_status check_object_keys(yyjson_val *obj, walk_scratch *ws)
{
    size_t n = yyjson_obj_size(obj);
    if (n < 2) {
        return KAMAK_OK;
    }
    if (n <= 8) {
        yyjson_val *keys[8];
        size_t k = 0;
        yyjson_obj_iter it;
        yyjson_obj_iter_init(obj, &it);
        yyjson_val *key;
        while ((key = yyjson_obj_iter_next(&it)) != NULL) {
            for (size_t j = 0; j < k; j++) {
                if (key_cmp((const void *)&keys[j], (const void *)&key) == 0) {
                    return KAMAK_ERR_DUPLICATE_KEY;
                }
            }
            keys[k++] = key;
        }
        return KAMAK_OK;
    }
    if (n > ws->keys_cap) {
        size_t bytes;
        if (kamak__mul_overflow(n, sizeof(yyjson_val *), &bytes)) {
            return KAMAK_ERR_LIMIT_EXCEEDED;
        }
        /* keys_cap passed the same check when it was set, so its size cannot overflow. */
        yyjson_val **p = (yyjson_val **)kamak__realloc(ws->alloc, (void *)ws->keys,
                                                       ws->keys_cap * sizeof(yyjson_val *), bytes);
        if (p == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        ws->keys = p;
        ws->keys_cap = n;
    }
    size_t k = 0;
    yyjson_obj_iter it;
    yyjson_obj_iter_init(obj, &it);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&it)) != NULL) {
        ws->keys[k++] = key;
    }
    qsort((void *)ws->keys, k, sizeof(yyjson_val *), key_cmp);
    for (size_t j = 1; j < k; j++) {
        if (key_cmp((const void *)&ws->keys[j - 1], (const void *)&ws->keys[j]) == 0) {
            return KAMAK_ERR_DUPLICATE_KEY;
        }
    }
    return KAMAK_OK;
}

typedef struct walk_frame {
    bool is_obj;
    union {
        yyjson_arr_iter arr;
        yyjson_obj_iter obj;
    } it;
} walk_frame;

static kamak_status check_value(yyjson_val *v, const kamak_json_limits *lim, walk_scratch *ws,
                                const char **why)
{
    if (yyjson_is_str(v)) {
        if (yyjson_get_len(v) > lim->max_string_bytes) {
            *why = "string exceeds max_string_bytes";
            return KAMAK_ERR_LIMIT_EXCEEDED;
        }
    } else if (yyjson_is_arr(v)) {
        if (yyjson_arr_size(v) > lim->max_container_items) {
            *why = "array exceeds max_container_items";
            return KAMAK_ERR_LIMIT_EXCEEDED;
        }
    } else if (yyjson_is_obj(v)) {
        if (yyjson_obj_size(v) > lim->max_container_items) {
            *why = "object exceeds max_container_items";
            return KAMAK_ERR_LIMIT_EXCEEDED;
        }
        if (!lim->allow_duplicate_keys) {
            kamak_status st = check_object_keys(v, ws);
            if (st != KAMAK_OK) {
                *why = st == KAMAK_ERR_DUPLICATE_KEY ? "duplicate object member name"
                                                     : "out of memory checking member names";
                return st;
            }
        }
    }
    return KAMAK_OK;
}

/* Iterative post-parse walk enforcing string, container and key limits. */
static kamak_status walk_limits(yyjson_val *root, uint32_t depth, const kamak_json_limits *lim,
                                const kamak_allocator *alloc, const char **why)
{
    walk_scratch ws = {alloc, NULL, 0};
    kamak_status st = check_value(root, lim, &ws, why);
    if (st != KAMAK_OK || depth == 0) {
        kamak__free(alloc, (void *)ws.keys);
        return st;
    }

    walk_frame *stack = kamak__calloc(alloc, depth, sizeof *stack);
    if (stack == NULL) {
        kamak__free(alloc, (void *)ws.keys);
        *why = "out of memory";
        return KAMAK_ERR_NO_MEMORY;
    }
    size_t top = 0;
    stack[0].is_obj = yyjson_is_obj(root);
    if (stack[0].is_obj) {
        yyjson_obj_iter_init(root, &stack[0].it.obj);
    } else {
        yyjson_arr_iter_init(root, &stack[0].it.arr);
    }
    top = 1;

    while (top > 0 && st == KAMAK_OK) {
        walk_frame *f = &stack[top - 1];
        yyjson_val *child;
        if (f->is_obj) {
            yyjson_val *key = yyjson_obj_iter_next(&f->it.obj);
            if (key == NULL) {
                top--;
                continue;
            }
            st = check_value(key, lim, &ws, why);
            if (st != KAMAK_OK) {
                break;
            }
            child = yyjson_obj_iter_get_val(key);
        } else {
            child = yyjson_arr_iter_next(&f->it.arr);
            if (child == NULL) {
                top--;
                continue;
            }
        }
        st = check_value(child, lim, &ws, why);
        if (st != KAMAK_OK) {
            break;
        }
        if (yyjson_is_ctn(child)) {
            if (top >= depth) { /* cannot happen: prescan bounded the depth */
                *why = "nesting deeper than pre-scan";
                st = KAMAK_ERR_INTERNAL;
                break;
            }
            walk_frame *nf = &stack[top++];
            nf->is_obj = yyjson_is_obj(child);
            if (nf->is_obj) {
                yyjson_obj_iter_init(child, &nf->it.obj);
            } else {
                yyjson_arr_iter_init(child, &nf->it.arr);
            }
        }
    }
    kamak__free(alloc, stack);
    kamak__free(alloc, (void *)ws.keys);
    return st;
}

/* yyjson error codes are `static const` objects, not enumerators: no switch. */
static kamak_status map_read_error(yyjson_read_code code)
{
    if (code == YYJSON_READ_ERROR_MEMORY_ALLOCATION) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (code == YYJSON_READ_ERROR_INVALID_PARAMETER) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return KAMAK_ERR_PARSE;
}

kamak_status kamak_json_parse(const char *data, size_t len, const kamak_json_limits *limits,
                              const kamak_allocator *alloc, kamak_json_doc **out,
                              kamak_json_error *err)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (out == NULL || (data == NULL && len != 0)) {
        set_error(err, KAMAK_ERR_INVALID_ARGUMENT, 0, "invalid argument");
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_json_limits lim;
    kamak_status st = kamak__json_limits_resolve(limits, &lim);
    if (st != KAMAK_OK) {
        set_error(err, st, 0, "invalid kamak_json_limits.struct_size");
        return st;
    }
    if (len > lim.max_input_bytes) {
        set_error(err, KAMAK_ERR_LIMIT_EXCEEDED, lim.max_input_bytes,
                  "input exceeds max_input_bytes");
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    if (len == 0) {
        set_error(err, KAMAK_ERR_PARSE, 0, "empty input");
        return KAMAK_ERR_PARSE;
    }
    kamak_str text = {data, len};
    if (!kamak_utf8_valid(text)) {
        set_error(err, KAMAK_ERR_INVALID_UTF8, 0, "input is not valid UTF-8");
        return KAMAK_ERR_INVALID_UTF8;
    }
    uint32_t depth = 0;
    size_t bad = 0;
    st = prescan_depth(data, len, lim.max_depth, &depth, &bad);
    if (st != KAMAK_OK) {
        set_error(err, st, bad, "nesting exceeds max_depth");
        return st;
    }

    alloc = kamak__alloc_or_default(alloc);
    kamak_json_doc *d = kamak__malloc(alloc, sizeof *d);
    if (d == NULL) {
        set_error(err, KAMAK_ERR_NO_MEMORY, 0, "out of memory");
        return KAMAK_ERR_NO_MEMORY;
    }
    d->alloc = alloc;
    d->alc = make_alc(alloc);

    yyjson_read_err rerr;
    memset(&rerr, 0, sizeof rerr);
    /* Without YYJSON_READ_INSITU yyjson does not write to the input. */
    d->doc = yyjson_read_opts((char *)(uintptr_t)data, len, /* NOLINT(performance-no-int-to-ptr) */
                              YYJSON_READ_NOFLAG, &d->alc, &rerr);
    if (d->doc == NULL) {
        st = map_read_error(rerr.code);
        set_error(err, st, rerr.pos, rerr.msg);
        kamak__free(alloc, d);
        return st;
    }

    const char *why = NULL;
    st = walk_limits(yyjson_doc_get_root(d->doc), depth, &lim, alloc, &why);
    if (st != KAMAK_OK) {
        set_error(err, st, 0, why);
        yyjson_doc_free(d->doc);
        kamak__free(alloc, d);
        return st;
    }
    *out = d;
    return KAMAK_OK;
}

void kamak_json_doc_free(kamak_json_doc *doc)
{
    if (doc == NULL) {
        return;
    }
    yyjson_doc_free(doc->doc);
    kamak__free(doc->alloc, doc);
}

const kamak_json *kamak_json_doc_root(const kamak_json_doc *doc)
{
    return doc != NULL ? PV(yyjson_doc_get_root(doc->doc)) : NULL;
}

/* ------------------------------------------------------------------------- */
/* Accessors                                                                 */
/* ------------------------------------------------------------------------- */

kamak_json_type kamak_json_type_of(const kamak_json *v)
{
    switch (yyjson_get_type(V(v))) {
    case YYJSON_TYPE_NULL:
        return KAMAK_JSON_NULL;
    case YYJSON_TYPE_BOOL:
        return KAMAK_JSON_BOOL;
    case YYJSON_TYPE_NUM:
        return KAMAK_JSON_NUMBER;
    case YYJSON_TYPE_STR:
        return KAMAK_JSON_STRING;
    case YYJSON_TYPE_ARR:
        return KAMAK_JSON_ARRAY;
    case YYJSON_TYPE_OBJ:
        return KAMAK_JSON_OBJECT;
    default:
        return KAMAK_JSON_INVALID;
    }
}

bool kamak_json_is_integer(const kamak_json *v)
{
    return yyjson_is_int(V(v));
}

kamak_status kamak_json_get_bool(const kamak_json *v, bool *out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!yyjson_is_bool(V(v))) {
        return KAMAK_ERR_TYPE_MISMATCH;
    }
    *out = yyjson_get_bool(V(v));
    return KAMAK_OK;
}

kamak_status kamak_json_get_int64(const kamak_json *v, int64_t *out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (yyjson_is_sint(V(v))) {
        *out = yyjson_get_sint(V(v));
        return KAMAK_OK;
    }
    if (yyjson_is_uint(V(v))) {
        uint64_t u = yyjson_get_uint(V(v));
        if (u > (uint64_t)INT64_MAX) {
            return KAMAK_ERR_OUT_OF_RANGE;
        }
        *out = (int64_t)u;
        return KAMAK_OK;
    }
    return KAMAK_ERR_TYPE_MISMATCH;
}

kamak_status kamak_json_get_double(const kamak_json *v, double *out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!yyjson_is_num(V(v))) {
        return KAMAK_ERR_TYPE_MISMATCH;
    }
    *out = yyjson_get_num(V(v));
    return KAMAK_OK;
}

kamak_status kamak_json_get_string(const kamak_json *v, kamak_str *out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!yyjson_is_str(V(v))) {
        return KAMAK_ERR_TYPE_MISMATCH;
    }
    out->ptr = yyjson_get_str(V(v));
    out->len = yyjson_get_len(V(v));
    return KAMAK_OK;
}

size_t kamak_json_size(const kamak_json *v)
{
    if (yyjson_is_arr(V(v))) {
        return yyjson_arr_size(V(v));
    }
    if (yyjson_is_obj(V(v))) {
        return yyjson_obj_size(V(v));
    }
    return 0;
}

const kamak_json *kamak_json_obj_get(const kamak_json *obj, kamak_str key)
{
    if (!yyjson_is_obj(V(obj)) || (key.ptr == NULL && key.len != 0)) {
        return NULL;
    }
    return PV(yyjson_obj_getn(V(obj), key.ptr != NULL ? key.ptr : "", key.len));
}

const kamak_json *kamak_json_arr_get(const kamak_json *arr, size_t index)
{
    return PV(yyjson_arr_get(V(arr), index));
}

bool kamak_json_arr_iter_init(const kamak_json *arr, kamak_json_iter *it)
{
    if (it == NULL) {
        return false;
    }
    memset(it, 0, sizeof *it);
    yyjson_arr_iter yi;
    if (!yyjson_arr_iter_init(V(arr), &yi)) {
        return false;
    }
    memcpy(it->opaque_, &yi, sizeof yi);
    return true;
}

const kamak_json *kamak_json_arr_iter_next(kamak_json_iter *it)
{
    if (it == NULL) {
        return NULL;
    }
    yyjson_arr_iter yi;
    memcpy(&yi, it->opaque_, sizeof yi);
    if (yi.idx >= yi.max) {
        return NULL;
    }
    yyjson_val *v = yyjson_arr_iter_next(&yi);
    memcpy(it->opaque_, &yi, sizeof yi);
    return PV(v);
}

bool kamak_json_obj_iter_init(const kamak_json *obj, kamak_json_iter *it)
{
    if (it == NULL) {
        return false;
    }
    memset(it, 0, sizeof *it);
    yyjson_obj_iter yi;
    if (!yyjson_obj_iter_init(V(obj), &yi)) {
        return false;
    }
    memcpy(it->opaque_, &yi, sizeof yi);
    return true;
}

const kamak_json *kamak_json_obj_iter_next(kamak_json_iter *it, kamak_str *key)
{
    if (it == NULL) {
        return NULL;
    }
    yyjson_obj_iter yi;
    memcpy(&yi, it->opaque_, sizeof yi);
    if (yi.idx >= yi.max) {
        return NULL;
    }
    yyjson_val *k = yyjson_obj_iter_next(&yi);
    memcpy(it->opaque_, &yi, sizeof yi);
    if (k == NULL) {
        return NULL;
    }
    if (key != NULL) {
        key->ptr = yyjson_get_str(k);
        key->len = yyjson_get_len(k);
    }
    return PV(yyjson_obj_iter_get_val(k));
}

bool kamak_json_equal(const kamak_json *a, const kamak_json *b)
{
    if (a == NULL || b == NULL) {
        return a == b;
    }
    return yyjson_equals(V(a), V(b));
}

static kamak_status map_write_error(yyjson_write_code code)
{
    if (code == YYJSON_WRITE_ERROR_MEMORY_ALLOCATION) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (code == YYJSON_WRITE_ERROR_INVALID_STRING) {
        return KAMAK_ERR_INVALID_UTF8;
    }
    return KAMAK_ERR_INVALID_ARGUMENT;
}

kamak_status kamak_json_write(const kamak_json *v, const kamak_allocator *alloc, char **out,
                              size_t *out_len)
{
    if (out == NULL || v == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    alloc = kamak__alloc_or_default(alloc);
    yyjson_alc alc = make_alc(alloc);
    yyjson_write_err werr;
    size_t len = 0;
    char *s = yyjson_val_write_opts(V(v), YYJSON_WRITE_NOFLAG, &alc, &len, &werr);
    if (s == NULL) {
        return map_write_error(werr.code);
    }
    *out = s;
    if (out_len != NULL) {
        *out_len = len;
    }
    return KAMAK_OK;
}

/* ------------------------------------------------------------------------- */
/* Builder                                                                   */
/* ------------------------------------------------------------------------- */

kamak_status kamak_json_builder_create(const kamak_allocator *alloc, kamak_json_builder **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    alloc = kamak__alloc_or_default(alloc);
    kamak_json_builder *b = kamak__malloc(alloc, sizeof *b);
    if (b == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    b->alloc = alloc;
    b->alc = make_alc(alloc);
    b->status = KAMAK_OK;
    b->doc = yyjson_mut_doc_new(&b->alc);
    if (b->doc == NULL) {
        kamak__free(alloc, b);
        return KAMAK_ERR_NO_MEMORY;
    }
    *out = b;
    return KAMAK_OK;
}

void kamak_json_builder_free(kamak_json_builder *b)
{
    if (b == NULL) {
        return;
    }
    yyjson_mut_doc_free(b->doc);
    kamak__free(b->alloc, b);
}

kamak_status kamak_json_builder_status(const kamak_json_builder *b)
{
    return b != NULL ? b->status : KAMAK_ERR_INVALID_ARGUMENT;
}

/* Records the first error and returns NULL, for use in constructors. */
static kamak_json_mut *builder_fail(kamak_json_builder *b, kamak_status st)
{
    if (b->status == KAMAK_OK) {
        b->status = st;
    }
    return NULL;
}

static kamak_json_mut *builder_result(kamak_json_builder *b, yyjson_mut_val *v)
{
    return v != NULL ? PMV(v) : builder_fail(b, KAMAK_ERR_NO_MEMORY);
}

kamak_json_mut *kamak_json_mut_null(kamak_json_builder *b)
{
    if (b == NULL || b->status != KAMAK_OK) {
        return NULL;
    }
    return builder_result(b, yyjson_mut_null(b->doc));
}

kamak_json_mut *kamak_json_mut_bool(kamak_json_builder *b, bool value)
{
    if (b == NULL || b->status != KAMAK_OK) {
        return NULL;
    }
    return builder_result(b, yyjson_mut_bool(b->doc, value));
}

kamak_json_mut *kamak_json_mut_int64(kamak_json_builder *b, int64_t value)
{
    if (b == NULL || b->status != KAMAK_OK) {
        return NULL;
    }
    return builder_result(b, yyjson_mut_sint(b->doc, value));
}

kamak_json_mut *kamak_json_mut_double(kamak_json_builder *b, double value)
{
    if (b == NULL || b->status != KAMAK_OK) {
        return NULL;
    }
    if (!isfinite(value)) {
        return builder_fail(b, KAMAK_ERR_INVALID_ARGUMENT);
    }
    return builder_result(b, yyjson_mut_real(b->doc, value));
}

kamak_json_mut *kamak_json_mut_string(kamak_json_builder *b, kamak_str value)
{
    if (b == NULL || b->status != KAMAK_OK) {
        return NULL;
    }
    if (value.ptr == NULL && value.len != 0) {
        return builder_fail(b, KAMAK_ERR_INVALID_ARGUMENT);
    }
    if (!kamak_utf8_valid(value)) {
        return builder_fail(b, KAMAK_ERR_INVALID_UTF8);
    }
    return builder_result(
        b, yyjson_mut_strncpy(b->doc, value.ptr != NULL ? value.ptr : "", value.len));
}

kamak_json_mut *kamak_json_mut_array(kamak_json_builder *b)
{
    if (b == NULL || b->status != KAMAK_OK) {
        return NULL;
    }
    return builder_result(b, yyjson_mut_arr(b->doc));
}

kamak_json_mut *kamak_json_mut_object(kamak_json_builder *b)
{
    if (b == NULL || b->status != KAMAK_OK) {
        return NULL;
    }
    return builder_result(b, yyjson_mut_obj(b->doc));
}

kamak_json_mut *kamak_json_mut_copy(kamak_json_builder *b, const kamak_json *v)
{
    if (b == NULL || b->status != KAMAK_OK) {
        return NULL;
    }
    if (v == NULL) {
        return builder_fail(b, KAMAK_ERR_INVALID_ARGUMENT);
    }
    return builder_result(b, yyjson_val_mut_copy(b->doc, V(v)));
}

kamak_json_type kamak_json_mut_type_of(const kamak_json_mut *v)
{
    switch (yyjson_mut_get_type(MV(v))) {
    case YYJSON_TYPE_NULL:
        return KAMAK_JSON_NULL;
    case YYJSON_TYPE_BOOL:
        return KAMAK_JSON_BOOL;
    case YYJSON_TYPE_NUM:
        return KAMAK_JSON_NUMBER;
    case YYJSON_TYPE_STR:
        return KAMAK_JSON_STRING;
    case YYJSON_TYPE_ARR:
        return KAMAK_JSON_ARRAY;
    case YYJSON_TYPE_OBJ:
        return KAMAK_JSON_OBJECT;
    default:
        return KAMAK_JSON_INVALID;
    }
}

kamak_json_mut *kamak_json_mut_obj_get(kamak_json_mut *obj, kamak_str key)
{
    if (!yyjson_mut_is_obj(MV(obj)) || (key.ptr == NULL && key.len != 0)) {
        return NULL;
    }
    yyjson_mut_val *v = yyjson_mut_obj_getn(MV(obj), key.len != 0 ? key.ptr : "", key.len);
    return v != NULL ? PMV(v) : NULL;
}

kamak_status kamak_json_mut_get_string(const kamak_json_mut *v, kamak_str *out)
{
    if (v == NULL || out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!yyjson_mut_is_str(MV(v))) {
        return KAMAK_ERR_TYPE_MISMATCH;
    }
    out->ptr = yyjson_mut_get_str(MV(v));
    out->len = yyjson_mut_get_len(MV(v));
    return KAMAK_OK;
}

kamak_json_mut *kamak_json_mut_parse(kamak_json_builder *b, kamak_str text)
{
    if (b == NULL || b->status != KAMAK_OK) {
        return NULL;
    }
    kamak_json_doc *doc = NULL;
    kamak_status st = kamak_json_parse(text.ptr, text.len, NULL, b->alloc, &doc, NULL);
    if (st != KAMAK_OK) {
        return builder_fail(b, st);
    }
    kamak_json_mut *copy = kamak_json_mut_copy(b, kamak_json_doc_root(doc));
    kamak_json_doc_free(doc);
    return copy;
}

/* Common prologue for container mutators: validates and propagates errors. */
static kamak_status builder_check(kamak_json_builder *b, const kamak_json_mut *container,
                                  const kamak_json_mut *value)
{
    if (b == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (b->status != KAMAK_OK) {
        return b->status;
    }
    if (container == NULL || value == NULL) {
        b->status = KAMAK_ERR_INVALID_ARGUMENT;
        return b->status;
    }
    return KAMAK_OK;
}

kamak_status kamak_json_mut_obj_put(kamak_json_builder *b, kamak_json_mut *obj, kamak_str key,
                                    kamak_json_mut *value)
{
    KAMAK__TRY(builder_check(b, obj, value));
    if (!yyjson_mut_is_obj(MV(obj)) || (key.ptr == NULL && key.len != 0)) {
        b->status = KAMAK_ERR_INVALID_ARGUMENT;
        return b->status;
    }
    if (!kamak_utf8_valid(key)) {
        b->status = KAMAK_ERR_INVALID_UTF8;
        return b->status;
    }
    yyjson_mut_val *k = yyjson_mut_strncpy(b->doc, key.ptr != NULL ? key.ptr : "", key.len);
    if (k == NULL) {
        b->status = KAMAK_ERR_NO_MEMORY;
        return b->status;
    }
    if (!yyjson_mut_obj_put(MV(obj), k, MV(value))) {
        b->status = KAMAK_ERR_INTERNAL;
        return b->status;
    }
    return KAMAK_OK;
}

kamak_status kamak_json_mut_arr_push(kamak_json_builder *b, kamak_json_mut *arr,
                                     kamak_json_mut *value)
{
    KAMAK__TRY(builder_check(b, arr, value));
    if (!yyjson_mut_is_arr(MV(arr))) {
        b->status = KAMAK_ERR_INVALID_ARGUMENT;
        return b->status;
    }
    if (!yyjson_mut_arr_append(MV(arr), MV(value))) {
        b->status = KAMAK_ERR_INTERNAL;
        return b->status;
    }
    return KAMAK_OK;
}

kamak_status kamak_json_mut_write(const kamak_json_builder *b, const kamak_json_mut *v,
                                  const kamak_allocator *alloc, char **out, size_t *out_len)
{
    if (b == NULL || out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (b->status != KAMAK_OK) {
        return b->status; /* report the root cause, e.g. a constructor that ran out of memory */
    }
    if (v == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    alloc = kamak__alloc_or_default(alloc);
    yyjson_alc alc = make_alc(alloc);
    yyjson_write_err werr;
    size_t len = 0;
    char *s = yyjson_mut_val_write_opts(MV(v), YYJSON_WRITE_NOFLAG, &alc, &len, &werr);
    if (s == NULL) {
        return map_write_error(werr.code);
    }
    *out = s;
    if (out_len != NULL) {
        *out_len = len;
    }
    return KAMAK_OK;
}
