/* SPDX-License-Identifier: Apache-2.0 */
#include "xheader.h"

#include <string.h>

#include "base64.h"

bool kamak__http_tchar(unsigned char c)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
        return true;
    }
    static const char extra[] = "!#$%&'*+-.^_`|~";
    for (size_t i = 0; i + 1 < sizeof extra; i++) {
        if ((unsigned char)extra[i] == c) {
            return true;
        }
    }
    return false;
}

static unsigned char lower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c - 'A' + 'a') : c;
}

bool kamak__ascii_ieq(kamak_str a, kamak_str b)
{
    if (a.len != b.len) {
        return false;
    }
    for (size_t i = 0; i < a.len; i++) {
        if (lower((unsigned char)a.ptr[i]) != lower((unsigned char)b.ptr[i])) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Schema walk                                                               */
/* ------------------------------------------------------------------------- */

#define KAMAK__HDR_MAX_DEPTH 32

typedef struct hdr_walk {
    kamak_arena *arena;
    kamak__hdr_param params[KAMAK__MAX_HDR_PARAMS];
    size_t count;
    kamak_str path[KAMAK__HDR_MAX_DEPTH];
    size_t depth;
    const char *reason; /* NULL while valid */
    bool oom;
} hdr_walk;

static void fail(hdr_walk *w, const char *reason)
{
    if (w->reason == NULL) {
        w->reason = reason;
    }
}

static bool walking(const hdr_walk *w)
{
    return w->reason == NULL && !w->oom;
}

static void walk_schema(hdr_walk *w, const kamak_json *schema, bool reachable, bool root);

static void walk_each_value(hdr_walk *w, const kamak_json *container)
{
    kamak_json_iter it;
    const kamak_json *v;
    kamak_str k;
    if (kamak_json_obj_iter_init(container, &it)) {
        while (walking(w) && (v = kamak_json_obj_iter_next(&it, &k)) != NULL) {
            walk_schema(w, v, false, false);
        }
    } else if (kamak_json_arr_iter_init(container, &it)) {
        while (walking(w) && (v = kamak_json_arr_iter_next(&it)) != NULL) {
            walk_schema(w, v, false, false);
        }
    }
}

static void record_header(hdr_walk *w, const kamak_json *schema, const kamak_json *hdr)
{
    kamak_str name;
    kamak_str type;
    if (kamak_json_get_string(hdr, &name) != KAMAK_OK) {
        fail(w, "x-mcp-header is not a string");
        return;
    }
    if (name.len == 0) {
        fail(w, "x-mcp-header is empty");
        return;
    }
    for (size_t i = 0; i < name.len; i++) {
        if (!kamak__http_tchar((unsigned char)name.ptr[i])) {
            fail(w, "x-mcp-header is not an HTTP token");
            return;
        }
    }
    if (kamak_json_get_string(kamak_json_obj_get(schema, KAMAK_STR("type")), &type) != KAMAK_OK ||
        !(kamak_str_eq(type, KAMAK_STR("string")) || kamak_str_eq(type, KAMAK_STR("integer")) ||
          kamak_str_eq(type, KAMAK_STR("boolean")))) {
        fail(w, "x-mcp-header annotates a parameter that is not a string, integer or boolean");
        return;
    }
    for (size_t i = 0; i < w->count; i++) {
        if (kamak__ascii_ieq(w->params[i].header, name)) {
            fail(w, "x-mcp-header values are not unique");
            return;
        }
    }
    if (w->count == KAMAK__MAX_HDR_PARAMS) {
        fail(w, "too many x-mcp-header annotations");
        return;
    }
    kamak__hdr_param *hp = &w->params[w->count++];
    hp->depth = w->depth;
    hp->header = name;
    hp->path = NULL;
    if (w->arena == NULL) {
        return; /* validation only */
    }
    kamak_str *copy = kamak__arena_alloc_n(w->arena, w->depth, sizeof(kamak_str));
    kamak_str hcopy = kamak_arena_strdup(w->arena, name);
    if (copy == NULL || hcopy.ptr == NULL) {
        w->oom = true;
        return;
    }
    for (size_t i = 0; i < w->depth; i++) {
        copy[i] = kamak_arena_strdup(w->arena, w->path[i]);
        if (copy[i].ptr == NULL) {
            w->oom = true;
            return;
        }
    }
    hp->path = copy;
    hp->header = hcopy;
}

static void walk_properties(hdr_walk *w, const kamak_json *props, bool reachable)
{
    kamak_json_iter pit;
    const kamak_json *prop;
    kamak_str name;
    if (!kamak_json_obj_iter_init(props, &pit)) {
        fail(w, "\"properties\" is not an object");
        return;
    }
    while (walking(w) && (prop = kamak_json_obj_iter_next(&pit, &name)) != NULL) {
        if (reachable && w->depth < KAMAK__HDR_MAX_DEPTH) {
            w->path[w->depth++] = name;
            walk_schema(w, prop, true, false);
            w->depth--;
        } else {
            walk_schema(w, prop, false, false);
        }
    }
}

static void walk_schema(hdr_walk *w, const kamak_json *schema, bool reachable, bool root)
{
    if (!walking(w) || kamak_json_type_of(schema) != KAMAK_JSON_OBJECT) {
        return; /* boolean schemas carry no annotations */
    }
    const kamak_json *hdr = kamak_json_obj_get(schema, KAMAK_STR("x-mcp-header"));
    if (hdr != NULL) {
        if (!reachable || root) {
            fail(w, "x-mcp-header is not reachable through \"properties\" alone");
            return;
        }
        record_header(w, schema, hdr);
    }
    static const char *const single[] = {"items",
                                         "additionalProperties",
                                         "not",
                                         "if",
                                         "then",
                                         "else",
                                         "contains",
                                         "propertyNames",
                                         "unevaluatedItems",
                                         "unevaluatedProperties",
                                         "additionalItems"};
    static const char *const multi[] = {
        "allOf", "anyOf",       "oneOf",           "prefixItems", "patternProperties",
        "$defs", "definitions", "dependentSchemas"};
    kamak_json_iter it;
    const kamak_json *v;
    kamak_str k;
    (void)kamak_json_obj_iter_init(schema, &it);
    while (walking(w) && (v = kamak_json_obj_iter_next(&it, &k)) != NULL) {
        if (kamak_str_eq(k, KAMAK_STR("properties"))) {
            walk_properties(w, v, reachable);
            continue;
        }
        bool done = false;
        for (size_t i = 0; i < KAMAK__ARRAY_LEN(single) && !done; i++) {
            if (kamak_str_eq(k, kamak_str_from_cstr(single[i]))) {
                if (kamak_json_type_of(v) == KAMAK_JSON_ARRAY) {
                    walk_each_value(w, v); /* draft-04 style tuple items */
                } else {
                    walk_schema(w, v, false, false);
                }
                done = true;
            }
        }
        for (size_t i = 0; i < KAMAK__ARRAY_LEN(multi) && !done; i++) {
            if (kamak_str_eq(k, kamak_str_from_cstr(multi[i]))) {
                walk_each_value(w, v);
                done = true;
            }
        }
    }
}

kamak_status kamak__xhdr_collect(const kamak_allocator *alloc, kamak_arena *arena,
                                 const kamak_json *schema, kamak__hdr_param **out, size_t *count,
                                 const char **reason)
{
    *count = 0;
    if (out != NULL) {
        *out = NULL;
    }
    if (reason != NULL) {
        *reason = NULL;
    }
    hdr_walk *w = kamak__calloc(alloc, 1, sizeof *w);
    if (w == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    w->arena = out != NULL ? arena : NULL;
    walk_schema(w, schema, true, true);
    kamak_status st = w->oom      ? KAMAK_ERR_NO_MEMORY
                      : w->reason ? KAMAK_ERR_INVALID_ARGUMENT
                                  : KAMAK_OK;
    if (reason != NULL) {
        *reason = w->reason;
    }
    if (st == KAMAK_OK && w->count != 0 && out != NULL) {
        *out = kamak__arena_alloc_n(arena, w->count, sizeof **out);
        if (*out == NULL) {
            st = KAMAK_ERR_NO_MEMORY;
        } else {
            memcpy(*out, w->params, w->count * sizeof **out);
        }
    }
    if (st == KAMAK_OK) {
        *count = w->count;
    }
    kamak__free(alloc, w);
    return st;
}

const kamak_json *kamak__xhdr_lookup(const kamak_json *arguments, const kamak__hdr_param *p)
{
    const kamak_json *v = arguments;
    for (size_t k = 0; k < p->depth && v != NULL; k++) {
        v = kamak_json_type_of(v) == KAMAK_JSON_OBJECT ? kamak_json_obj_get(v, p->path[k]) : NULL;
    }
    return v;
}

/* ------------------------------------------------------------------------- */
/* Value encoding                                                            */
/* ------------------------------------------------------------------------- */

static bool plain_safe(kamak_str v)
{
    for (size_t i = 0; i < v.len; i++) {
        unsigned char c = (unsigned char)v.ptr[i];
        if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    if (v.len != 0 && (v.ptr[0] == ' ' || v.ptr[v.len - 1] == ' ')) {
        return false;
    }
    static const char pre[] = "=?base64?";
    size_t pl = sizeof pre - 1;
    bool sentinel = v.len >= pl + 2 && memcmp(v.ptr, pre, pl) == 0 && v.ptr[v.len - 2] == '?' &&
                    v.ptr[v.len - 1] == '=';
    return !sentinel;
}

kamak_status kamak__xhdr_encode(kamak_arena *arena, kamak_str value, kamak_str *out)
{
    if (plain_safe(value)) {
        *out = kamak_arena_strdup(arena, value);
        return out->ptr != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    }
    size_t n = kamak__base64_encoded_len(value.len, KAMAK__B64_STD);
    if (n == SIZE_MAX || n > SIZE_MAX - 16) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    char *buf = kamak_arena_alloc(arena, n + 12, 1);
    if (buf == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(buf, "=?base64?", 9);
    size_t len = 0;
    KAMAK__TRY(kamak__base64_encode(value.ptr, value.len, KAMAK__B64_STD, buf + 9, n + 1, &len));
    buf[9 + len] = '?';
    buf[9 + len + 1] = '=';
    buf[9 + len + 2] = '\0';
    *out = (kamak_str){buf, 9 + len + 2};
    return KAMAK_OK;
}

kamak_status kamak__xhdr_render(kamak_arena *arena, const kamak_json *value, kamak_str *out,
                                bool *present)
{
    *present = false;
    char num[32];
    switch (kamak_json_type_of(value)) {
    case KAMAK_JSON_STRING: {
        kamak_str s;
        KAMAK__TRY(kamak_json_get_string(value, &s));
        *present = true;
        return kamak__xhdr_encode(arena, s, out);
    }
    case KAMAK_JSON_BOOL: {
        bool b = false;
        KAMAK__TRY(kamak_json_get_bool(value, &b));
        *present = true;
        *out = b ? KAMAK_STR("true") : KAMAK_STR("false");
        return KAMAK_OK;
    }
    case KAMAK_JSON_NUMBER: {
        int64_t i = 0;
        const int64_t safe = ((int64_t)1 << 53) - 1;
        if (!kamak_json_is_integer(value) || kamak_json_get_int64(value, &i) != KAMAK_OK ||
            i > safe || i < -safe) {
            return KAMAK_OK; /* not an integer header value */
        }
        size_t at = sizeof num;
        uint64_t u = i < 0 ? (uint64_t)(-i) : (uint64_t)i;
        do {
            num[--at] = (char)('0' + (int)(u % 10));
            u /= 10;
        } while (u != 0);
        if (i < 0) {
            num[--at] = '-';
        }
        *out = kamak_arena_strdup(arena, (kamak_str){num + at, sizeof num - at});
        *present = out->ptr != NULL;
        return *present ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    }
    default:
        return KAMAK_OK;
    }
}
