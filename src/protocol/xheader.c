/* SPDX-License-Identifier: Apache-2.0 */
#include "xheader.h"

#include <string.h>

#include "base64.h"

bool mcp__http_tchar(unsigned char c)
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

bool mcp__ascii_ieq(mcp_str a, mcp_str b)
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

#define MCP__HDR_MAX_DEPTH 32

typedef struct hdr_walk {
    mcp_arena *arena;
    mcp__hdr_param params[MCP__MAX_HDR_PARAMS];
    size_t count;
    mcp_str path[MCP__HDR_MAX_DEPTH];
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

static void walk_schema(hdr_walk *w, const mcp_json *schema, bool reachable, bool root);

static void walk_each_value(hdr_walk *w, const mcp_json *container)
{
    mcp_json_iter it;
    const mcp_json *v;
    mcp_str k;
    if (mcp_json_obj_iter_init(container, &it)) {
        while (walking(w) && (v = mcp_json_obj_iter_next(&it, &k)) != NULL) {
            walk_schema(w, v, false, false);
        }
    } else if (mcp_json_arr_iter_init(container, &it)) {
        while (walking(w) && (v = mcp_json_arr_iter_next(&it)) != NULL) {
            walk_schema(w, v, false, false);
        }
    }
}

static void record_header(hdr_walk *w, const mcp_json *schema, const mcp_json *hdr)
{
    mcp_str name;
    mcp_str type;
    if (mcp_json_get_string(hdr, &name) != MCP_OK) {
        fail(w, "x-mcp-header is not a string");
        return;
    }
    if (name.len == 0) {
        fail(w, "x-mcp-header is empty");
        return;
    }
    for (size_t i = 0; i < name.len; i++) {
        if (!mcp__http_tchar((unsigned char)name.ptr[i])) {
            fail(w, "x-mcp-header is not an HTTP token");
            return;
        }
    }
    if (mcp_json_get_string(mcp_json_obj_get(schema, MCP_STR("type")), &type) != MCP_OK ||
        !(mcp_str_eq(type, MCP_STR("string")) || mcp_str_eq(type, MCP_STR("integer")) ||
          mcp_str_eq(type, MCP_STR("boolean")))) {
        fail(w, "x-mcp-header annotates a parameter that is not a string, integer or boolean");
        return;
    }
    for (size_t i = 0; i < w->count; i++) {
        if (mcp__ascii_ieq(w->params[i].header, name)) {
            fail(w, "x-mcp-header values are not unique");
            return;
        }
    }
    if (w->count == MCP__MAX_HDR_PARAMS) {
        fail(w, "too many x-mcp-header annotations");
        return;
    }
    mcp__hdr_param *hp = &w->params[w->count++];
    hp->depth = w->depth;
    hp->header = name;
    hp->path = NULL;
    if (w->arena == NULL) {
        return; /* validation only */
    }
    mcp_str *copy = mcp_arena_alloc(w->arena, w->depth * sizeof(mcp_str), 0);
    mcp_str hcopy = mcp_arena_strdup(w->arena, name);
    if (copy == NULL || hcopy.ptr == NULL) {
        w->oom = true;
        return;
    }
    for (size_t i = 0; i < w->depth; i++) {
        copy[i] = mcp_arena_strdup(w->arena, w->path[i]);
        if (copy[i].ptr == NULL) {
            w->oom = true;
            return;
        }
    }
    hp->path = copy;
    hp->header = hcopy;
}

static void walk_properties(hdr_walk *w, const mcp_json *props, bool reachable)
{
    mcp_json_iter pit;
    const mcp_json *prop;
    mcp_str name;
    if (!mcp_json_obj_iter_init(props, &pit)) {
        fail(w, "\"properties\" is not an object");
        return;
    }
    while (walking(w) && (prop = mcp_json_obj_iter_next(&pit, &name)) != NULL) {
        if (reachable && w->depth < MCP__HDR_MAX_DEPTH) {
            w->path[w->depth++] = name;
            walk_schema(w, prop, true, false);
            w->depth--;
        } else {
            walk_schema(w, prop, false, false);
        }
    }
}

static void walk_schema(hdr_walk *w, const mcp_json *schema, bool reachable, bool root)
{
    if (!walking(w) || mcp_json_type_of(schema) != MCP_JSON_OBJECT) {
        return; /* boolean schemas carry no annotations */
    }
    const mcp_json *hdr = mcp_json_obj_get(schema, MCP_STR("x-mcp-header"));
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
    mcp_json_iter it;
    const mcp_json *v;
    mcp_str k;
    (void)mcp_json_obj_iter_init(schema, &it);
    while (walking(w) && (v = mcp_json_obj_iter_next(&it, &k)) != NULL) {
        if (mcp_str_eq(k, MCP_STR("properties"))) {
            walk_properties(w, v, reachable);
            continue;
        }
        bool done = false;
        for (size_t i = 0; i < MCP__ARRAY_LEN(single) && !done; i++) {
            if (mcp_str_eq(k, mcp_str_from_cstr(single[i]))) {
                if (mcp_json_type_of(v) == MCP_JSON_ARRAY) {
                    walk_each_value(w, v); /* draft-04 style tuple items */
                } else {
                    walk_schema(w, v, false, false);
                }
                done = true;
            }
        }
        for (size_t i = 0; i < MCP__ARRAY_LEN(multi) && !done; i++) {
            if (mcp_str_eq(k, mcp_str_from_cstr(multi[i]))) {
                walk_each_value(w, v);
                done = true;
            }
        }
    }
}

mcp_status mcp__xhdr_collect(const mcp_allocator *alloc, mcp_arena *arena, const mcp_json *schema,
                             mcp__hdr_param **out, size_t *count, const char **reason)
{
    *count = 0;
    if (out != NULL) {
        *out = NULL;
    }
    if (reason != NULL) {
        *reason = NULL;
    }
    hdr_walk *w = mcp__calloc(alloc, 1, sizeof *w);
    if (w == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    w->arena = out != NULL ? arena : NULL;
    walk_schema(w, schema, true, true);
    mcp_status st = w->oom ? MCP_ERR_NO_MEMORY : w->reason ? MCP_ERR_INVALID_ARGUMENT : MCP_OK;
    if (reason != NULL) {
        *reason = w->reason;
    }
    if (st == MCP_OK && w->count != 0 && out != NULL) {
        *out = mcp_arena_alloc(arena, w->count * sizeof **out, 0);
        if (*out == NULL) {
            st = MCP_ERR_NO_MEMORY;
        } else {
            memcpy(*out, w->params, w->count * sizeof **out);
        }
    }
    if (st == MCP_OK) {
        *count = w->count;
    }
    mcp__free(alloc, w);
    return st;
}

const mcp_json *mcp__xhdr_lookup(const mcp_json *arguments, const mcp__hdr_param *p)
{
    const mcp_json *v = arguments;
    for (size_t k = 0; k < p->depth && v != NULL; k++) {
        v = mcp_json_type_of(v) == MCP_JSON_OBJECT ? mcp_json_obj_get(v, p->path[k]) : NULL;
    }
    return v;
}

/* ------------------------------------------------------------------------- */
/* Value encoding                                                            */
/* ------------------------------------------------------------------------- */

static bool plain_safe(mcp_str v)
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

mcp_status mcp__xhdr_encode(mcp_arena *arena, mcp_str value, mcp_str *out)
{
    if (plain_safe(value)) {
        *out = mcp_arena_strdup(arena, value);
        return out->ptr != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
    }
    size_t n = mcp__base64_encoded_len(value.len, MCP__B64_STD);
    if (n == SIZE_MAX || n > SIZE_MAX - 16) {
        return MCP_ERR_LIMIT_EXCEEDED;
    }
    char *buf = mcp_arena_alloc(arena, n + 12, 1);
    if (buf == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    memcpy(buf, "=?base64?", 9);
    size_t len = 0;
    MCP__TRY(mcp__base64_encode(value.ptr, value.len, MCP__B64_STD, buf + 9, n + 1, &len));
    buf[9 + len] = '?';
    buf[9 + len + 1] = '=';
    buf[9 + len + 2] = '\0';
    *out = (mcp_str){buf, 9 + len + 2};
    return MCP_OK;
}

mcp_status mcp__xhdr_render(mcp_arena *arena, const mcp_json *value, mcp_str *out, bool *present)
{
    *present = false;
    char num[32];
    switch (mcp_json_type_of(value)) {
    case MCP_JSON_STRING: {
        mcp_str s;
        MCP__TRY(mcp_json_get_string(value, &s));
        *present = true;
        return mcp__xhdr_encode(arena, s, out);
    }
    case MCP_JSON_BOOL: {
        bool b = false;
        MCP__TRY(mcp_json_get_bool(value, &b));
        *present = true;
        *out = b ? MCP_STR("true") : MCP_STR("false");
        return MCP_OK;
    }
    case MCP_JSON_NUMBER: {
        int64_t i = 0;
        const int64_t safe = ((int64_t)1 << 53) - 1;
        if (!mcp_json_is_integer(value) || mcp_json_get_int64(value, &i) != MCP_OK || i > safe ||
            i < -safe) {
            return MCP_OK; /* not an integer header value */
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
        *out = mcp_arena_strdup(arena, (mcp_str){num + at, sizeof num - at});
        *present = out->ptr != NULL;
        return *present ? MCP_OK : MCP_ERR_NO_MEMORY;
    }
    default:
        return MCP_OK;
    }
}
