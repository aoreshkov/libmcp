/* SPDX-License-Identifier: Apache-2.0 */
#include "schema_check.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "yyjson.h"

/* Not on Windows, where MinGW checks against the MSVCRT printf dialect. */
#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)
#  define PRINTF_LIKE(f, a) __attribute__((format(printf, f, a)))
#else
#  define PRINTF_LIKE(f, a)
#endif

enum {
    MAX_DEPTH = 256,   /* nested schema applications while validating */
    MAX_NESTING = 512, /* nesting of the JSON documents themselves */
    PTR_CAP = 512,     /* JSON Pointer buffer for messages */
    MSG_CAP = 512,
    SHORT_CAP = 72, /* values quoted in messages are cut to this length */
};

struct schema_check {
    yyjson_doc *doc;
    yyjson_val *defs; /* the root $defs object, or NULL */
};

/* ------------------------------------------------------------------------- */
/* JSON Pointer buffer                                                       */
/* ------------------------------------------------------------------------- */

typedef struct {
    char s[PTR_CAP];
    size_t len;
} ptr_buf;

static void ptr_putc(ptr_buf *p, char c)
{
    if (p->len + 1 < PTR_CAP) {
        p->s[p->len++] = c;
        p->s[p->len] = '\0';
    }
}

/* Appends "/" and an escaped reference token; returns the length to restore. */
static size_t ptr_push(ptr_buf *p, const char *seg, size_t n)
{
    size_t mark = p->len;
    ptr_putc(p, '/');
    for (size_t i = 0; i < n; i++) {
        if (seg[i] == '~') {
            ptr_putc(p, '~');
            ptr_putc(p, '0');
        } else if (seg[i] == '/') {
            ptr_putc(p, '~');
            ptr_putc(p, '1');
        } else {
            ptr_putc(p, seg[i]);
        }
    }
    return mark;
}

static size_t ptr_push_key(ptr_buf *p, yyjson_val *key)
{
    return ptr_push(p, yyjson_get_str(key), yyjson_get_len(key));
}

static size_t ptr_push_index(ptr_buf *p, size_t i)
{
    char num[24];
    int n = snprintf(num, sizeof num, "%zu", i);
    return ptr_push(p, num, n > 0 ? (size_t)n : 0);
}

static void ptr_pop(ptr_buf *p, size_t mark)
{
    p->len = mark;
    p->s[mark] = '\0';
}

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static bool key_is(yyjson_val *key, const char *name)
{
    return yyjson_equals_str(key, name);
}

/* Writes a compact rendering of v, cut to SHORT_CAP bytes. */
static void short_json(yyjson_val *v, char *out, size_t cap)
{
    size_t len = 0;
    char *text = yyjson_val_write(v, 0, &len);
    if (text == NULL) {
        (void)snprintf(out, cap, "(value)");
        return;
    }
    if (len < cap && len <= SHORT_CAP) {
        memcpy(out, text, len + 1);
    } else {
        size_t keep = (cap - 4 < SHORT_CAP ? cap - 4 : SHORT_CAP);
        memcpy(out, text, keep);
        memcpy(out + keep, "...", 4);
    }
    free(text);
}

static const char *type_name(yyjson_val *v)
{
    switch (yyjson_get_type(v)) {
    case YYJSON_TYPE_NULL:
        return "null";
    case YYJSON_TYPE_BOOL:
        return "boolean";
    case YYJSON_TYPE_NUM:
        return yyjson_is_real(v) ? "number" : "integer";
    case YYJSON_TYPE_STR:
        return "string";
    case YYJSON_TYPE_ARR:
        return "array";
    case YYJSON_TYPE_OBJ:
        return "object";
    default:
        return "unknown";
    }
}

static bool is_integral(yyjson_val *v)
{
    if (yyjson_is_int(v)) {
        return true;
    }
    if (yyjson_is_real(v)) {
        double d = yyjson_get_real(v);
        return isfinite(d) && d == trunc(d);
    }
    return false;
}

static bool num_equal(yyjson_val *a, yyjson_val *b)
{
    if (yyjson_is_int(a) && yyjson_is_int(b)) {
        if (yyjson_is_uint(a) == yyjson_is_uint(b)) {
            return yyjson_is_uint(a) ? yyjson_get_uint(a) == yyjson_get_uint(b)
                                     : yyjson_get_sint(a) == yyjson_get_sint(b);
        }
        uint64_t u = yyjson_is_uint(a) ? yyjson_get_uint(a) : yyjson_get_uint(b);
        int64_t s = yyjson_is_sint(a) ? yyjson_get_sint(a) : yyjson_get_sint(b);
        return s >= 0 && (uint64_t)s == u;
    }
    return yyjson_get_num(a) == yyjson_get_num(b);
}

/* JSON equality as JSON Schema defines it: numbers by value, objects unordered. */
static bool json_equal(yyjson_val *a, yyjson_val *b)
{
    yyjson_type t = yyjson_get_type(a);
    if (t != yyjson_get_type(b)) {
        return false;
    }
    switch (t) {
    case YYJSON_TYPE_NULL:
        return true;
    case YYJSON_TYPE_BOOL:
        return yyjson_get_bool(a) == yyjson_get_bool(b);
    case YYJSON_TYPE_NUM:
        return num_equal(a, b);
    case YYJSON_TYPE_STR:
        return yyjson_get_len(a) == yyjson_get_len(b) &&
               memcmp(yyjson_get_str(a), yyjson_get_str(b), yyjson_get_len(a)) == 0;
    case YYJSON_TYPE_ARR: {
        if (yyjson_arr_size(a) != yyjson_arr_size(b)) {
            return false;
        }
        yyjson_arr_iter ia = yyjson_arr_iter_with(a);
        yyjson_arr_iter ib = yyjson_arr_iter_with(b);
        yyjson_val *x;
        while ((x = yyjson_arr_iter_next(&ia)) != NULL) {
            if (!json_equal(x, yyjson_arr_iter_next(&ib))) {
                return false;
            }
        }
        return true;
    }
    case YYJSON_TYPE_OBJ: {
        if (yyjson_obj_size(a) != yyjson_obj_size(b)) {
            return false;
        }
        yyjson_obj_iter it = yyjson_obj_iter_with(a);
        yyjson_val *key;
        while ((key = yyjson_obj_iter_next(&it)) != NULL) {
            yyjson_val *other = yyjson_obj_getn(b, yyjson_get_str(key), yyjson_get_len(key));
            if (other == NULL || !json_equal(yyjson_obj_iter_get_val(key), other)) {
                return false;
            }
        }
        return true;
    }
    default:
        return false;
    }
}

/* Finds the first repeated object key in v; on success `where` names it. */
static bool find_duplicate(yyjson_val *v, ptr_buf *where, unsigned depth)
{
    if (depth > MAX_NESTING) {
        return false; /* reported by the validator's own depth limit */
    }
    if (yyjson_is_arr(v)) {
        yyjson_arr_iter it = yyjson_arr_iter_with(v);
        yyjson_val *x;
        size_t i = 0;
        while ((x = yyjson_arr_iter_next(&it)) != NULL) {
            size_t mark = ptr_push_index(where, i++);
            if (find_duplicate(x, where, depth + 1)) {
                return true;
            }
            ptr_pop(where, mark);
        }
    } else if (yyjson_is_obj(v)) {
        yyjson_obj_iter it = yyjson_obj_iter_with(v);
        yyjson_val *key;
        while ((key = yyjson_obj_iter_next(&it)) != NULL) {
            size_t mark = ptr_push_key(where, key);
            yyjson_obj_iter prev = yyjson_obj_iter_with(v);
            yyjson_val *k2;
            while ((k2 = yyjson_obj_iter_next(&prev)) != key) {
                if (yyjson_equals_strn(k2, yyjson_get_str(key), yyjson_get_len(key))) {
                    return true;
                }
            }
            if (find_duplicate(yyjson_obj_iter_get_val(key), where, depth + 1)) {
                return true;
            }
            ptr_pop(where, mark);
        }
    }
    return false;
}

/* "#/$defs/<name>" only; names containing '/' or '~' are not supported. */
static yyjson_val *resolve_ref(yyjson_val *defs, yyjson_val *ref)
{
    static const char prefix[] = "#/$defs/";
    const size_t plen = sizeof prefix - 1;
    const char *s = yyjson_get_str(ref);
    size_t n = yyjson_get_len(ref);
    if (!yyjson_is_obj(defs) || n <= plen || memcmp(s, prefix, plen) != 0) {
        return NULL;
    }
    for (size_t i = plen; i < n; i++) {
        if (s[i] == '/' || s[i] == '~') {
            return NULL;
        }
    }
    return yyjson_obj_getn(defs, s + plen, n - plen);
}

/* ------------------------------------------------------------------------- */
/* Formats                                                                   */
/* ------------------------------------------------------------------------- */

static bool is_alpha(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_digit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

static bool is_hex(unsigned char c)
{
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool is_unreserved(unsigned char c)
{
    return is_alpha(c) || is_digit(c) || c == '-' || c == '.' || c == '_' || c == '~';
}

static bool is_sub_delim(unsigned char c)
{
    return c != '\0' && strchr("!$&'()*+,;=", c) != NULL;
}

static size_t find_char(const char *s, size_t from, size_t to, char c)
{
    while (from < to && s[from] != c) {
        from++;
    }
    return from;
}

/* Every byte is unreserved, a sub-delim, listed in extra, or part of "%HH". */
static bool uri_run(const char *s, size_t n, const char *extra)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '%') {
            if (i + 2 >= n || !is_hex((unsigned char)s[i + 1]) ||
                !is_hex((unsigned char)s[i + 2])) {
                return false;
            }
            i += 2;
        } else if (!is_unreserved(c) && !is_sub_delim(c) &&
                   (c == '\0' || strchr(extra, c) == NULL)) {
            return false;
        }
    }
    return true;
}

static bool all_digits(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (!is_digit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

/* dec-octet "." dec-octet "." dec-octet "." dec-octet (RFC 3986 section 3.2.2) */
static bool valid_ipv4(const char *s, size_t n)
{
    size_t i = 0;
    for (int part = 0; part < 4; part++) {
        if (part > 0) {
            if (i >= n || s[i] != '.') {
                return false;
            }
            i++;
        }
        size_t start = i;
        unsigned v = 0;
        while (i < n && is_digit((unsigned char)s[i]) && i - start < 3) {
            v = v * 10 + (unsigned)(s[i] - '0');
            i++;
        }
        if (i == start || v > 255 || (i - start > 1 && s[start] == '0')) {
            return false;
        }
    }
    return i == n;
}

static bool valid_ipv6(const char *s, size_t n)
{
    unsigned groups = 0;
    bool gap = false;
    size_t i = 0;
    if (n >= 2 && s[0] == ':' && s[1] == ':') {
        gap = true;
        i = 2;
    } else if (n > 0 && s[0] == ':') {
        return false;
    }
    while (i < n) {
        size_t j = i;
        while (j < n && is_hex((unsigned char)s[j])) {
            j++;
        }
        if (j < n && s[j] == '.') { /* trailing IPv4 address: two groups */
            if (!valid_ipv4(s + i, n - i)) {
                return false;
            }
            groups += 2;
            break;
        }
        if (j == i || j - i > 4) {
            return false;
        }
        groups++;
        i = j;
        if (i == n) {
            break;
        }
        if (s[i] != ':') {
            return false;
        }
        i++;
        if (i < n && s[i] == ':') {
            if (gap) {
                return false;
            }
            gap = true;
            i++;
        } else if (i == n) {
            return false; /* a single trailing ':' */
        }
    }
    return gap ? groups <= 7 : groups == 8;
}

/* "[" ( IPv6address / IPvFuture ) "]" without the brackets */
static bool valid_ip_literal(const char *s, size_t n)
{
    if (n > 0 && (s[0] == 'v' || s[0] == 'V')) {
        size_t i = 1;
        while (i < n && is_hex((unsigned char)s[i])) {
            i++;
        }
        if (i == 1 || i >= n || s[i] != '.' || i + 1 == n) {
            return false;
        }
        for (i++; i < n; i++) {
            unsigned char c = (unsigned char)s[i];
            if (!is_unreserved(c) && !is_sub_delim(c) && c != ':') {
                return false;
            }
        }
        return true;
    }
    return valid_ipv6(s, n);
}

/* [ userinfo "@" ] host [ ":" port ] */
static bool valid_authority(const char *s, size_t n)
{
    size_t h = 0;
    size_t at = find_char(s, 0, n, '@');
    if (at < n) {
        if (!uri_run(s, at, ":")) {
            return false;
        }
        h = at + 1;
    }
    size_t port;
    if (h < n && s[h] == '[') {
        size_t close = find_char(s, h, n, ']');
        if (close == n || !valid_ip_literal(s + h + 1, close - h - 1)) {
            return false;
        }
        port = close + 1;
        if (port < n && s[port] != ':') {
            return false;
        }
    } else {
        port = find_char(s, h, n, ':');
        if (!uri_run(s + h, port - h, "")) {
            return false;
        }
    }
    return port >= n || all_digits(s + port + 1, n - port - 1);
}

/* RFC 3986 section 3: scheme ":" hier-part [ "?" query ] [ "#" fragment ] */
static bool format_uri(const char *s, size_t n)
{
    if (n == 0 || !is_alpha((unsigned char)s[0])) {
        return false;
    }
    size_t i = 1;
    while (i < n && (is_alpha((unsigned char)s[i]) || is_digit((unsigned char)s[i]) ||
                     s[i] == '+' || s[i] == '-' || s[i] == '.')) {
        i++;
    }
    if (i == n || s[i] != ':') {
        return false;
    }
    i++;
    size_t hash = find_char(s, i, n, '#');
    if (hash < n && !uri_run(s + hash + 1, n - hash - 1, ":@/?")) {
        return false;
    }
    n = hash;
    size_t query = find_char(s, i, n, '?');
    if (query < n && !uri_run(s + query + 1, n - query - 1, ":@/?")) {
        return false;
    }
    n = query;
    if (n - i >= 2 && s[i] == '/' && s[i + 1] == '/') {
        size_t start = i + 2;
        size_t end = find_char(s, start, n, '/');
        if (!valid_authority(s + start, end - start)) {
            return false;
        }
        i = end;
    }
    return uri_run(s + i, n - i, ":@/");
}

/* varchar = ALPHA / DIGIT / "_" / pct-encoded */
static bool template_varchar(const char *e, size_t n, size_t *i)
{
    unsigned char c = (unsigned char)e[*i];
    if (is_alpha(c) || is_digit(c) || c == '_') {
        (*i)++;
        return true;
    }
    if (c == '%' && *i + 2 < n && is_hex((unsigned char)e[*i + 1]) &&
        is_hex((unsigned char)e[*i + 2])) {
        *i += 3;
        return true;
    }
    return false;
}

/* RFC 6570 section 2.2: [ operator ] variable-list, without the braces */
static bool template_expression(const char *e, size_t n)
{
    size_t i = 0;
    if (n == 0) {
        return false;
    }
    if (strchr("+#./;?&", e[0]) != NULL) {
        i++; /* the reserved operators "=,!@|" then fail as a varchar */
    }
    for (;;) {
        if (i >= n || !template_varchar(e, n, &i)) {
            return false;
        }
        while (i < n) {
            if (e[i] == '.') {
                i++;
                if (i >= n || !template_varchar(e, n, &i)) {
                    return false;
                }
            } else if (!template_varchar(e, n, &i)) {
                break;
            }
        }
        if (i < n && e[i] == ':') { /* prefix: 1-9 followed by up to three digits */
            size_t start = ++i;
            if (i >= n || e[i] < '1' || e[i] > '9') {
                return false;
            }
            while (i < n && is_digit((unsigned char)e[i]) && i - start < 4) {
                i++;
            }
        } else if (i < n && e[i] == '*') {
            i++;
        }
        if (i == n) {
            return true;
        }
        if (e[i] != ',') {
            return false;
        }
        i++;
    }
}

/* RFC 6570 section 2: literals and expressions */
static bool format_uri_template(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == '{') {
            size_t close = find_char(s, i + 1, n, '}');
            if (close == n || !template_expression(s + i + 1, close - i - 1)) {
                return false;
            }
            i = close + 1;
        } else if (c == '%') {
            if (i + 2 >= n || !is_hex((unsigned char)s[i + 1]) ||
                !is_hex((unsigned char)s[i + 2])) {
                return false;
            }
            i += 3;
        } else if (c < 0x80 && (c <= 0x20 || c == 0x7F || strchr("\"'<>\\^`{|}", c) != NULL)) {
            return false;
        } else {
            i++; /* bytes >= 0x80 are ucschar / iprivate; the parser checked UTF-8 */
        }
    }
    return true;
}

/* RFC 4648 section 4: standard alphabet, padded */
static bool format_byte(const char *s, size_t n)
{
    if (n % 4 != 0) {
        return false;
    }
    size_t pad = 0;
    if (n > 0 && s[n - 1] == '=') {
        pad = s[n - 2] == '=' ? 2 : 1;
    }
    for (size_t i = 0; i < n - pad; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!is_alpha(c) && !is_digit(c) && c != '+' && c != '/') {
            return false;
        }
    }
    return true;
}

bool schema_check_format(const char *format, const char *s, size_t len)
{
    if (strcmp(format, "uri") == 0) {
        return format_uri(s, len);
    }
    if (strcmp(format, "uri-template") == 0) {
        return format_uri_template(s, len);
    }
    if (strcmp(format, "byte") == 0) {
        return format_byte(s, len);
    }
    return false;
}

static bool known_format(yyjson_val *v)
{
    return key_is(v, "uri") || key_is(v, "uri-template") || key_is(v, "byte");
}

static bool known_type(yyjson_val *v)
{
    static const char *const names[] = {"null",   "boolean", "object", "array",
                                        "number", "string",  "integer"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (key_is(v, names[i])) {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------------- */
/* Schema loading: every keyword must be one this validator implements       */
/* ------------------------------------------------------------------------- */

typedef struct {
    yyjson_val *defs;
    char *err;
    size_t err_size;
    ptr_buf where; /* JSON Pointer into the schema */
} lint_ctx;

PRINTF_LIKE(2, 3) static bool lint_fail(lint_ctx *lc, const char *fmt, ...)
{
    char msg[MSG_CAP];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (lc->err != NULL && lc->err_size > 0) {
        (void)snprintf(lc->err, lc->err_size, "schema at '%s': %s", lc->where.s, msg);
    }
    return false;
}

static bool lint_schema(lint_ctx *lc, yyjson_val *s);

static bool lint_schema_map(lint_ctx *lc, yyjson_val *map)
{
    if (!yyjson_is_obj(map)) {
        return lint_fail(lc, "must be an object");
    }
    yyjson_obj_iter it = yyjson_obj_iter_with(map);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&it)) != NULL) {
        size_t mark = ptr_push_key(&lc->where, key);
        if (!lint_schema(lc, yyjson_obj_iter_get_val(key))) {
            return false;
        }
        ptr_pop(&lc->where, mark);
    }
    return true;
}

static bool lint_schema_list(lint_ctx *lc, yyjson_val *list)
{
    if (!yyjson_is_arr(list) || yyjson_arr_size(list) == 0) {
        return lint_fail(lc, "must be a non-empty array");
    }
    yyjson_arr_iter it = yyjson_arr_iter_with(list);
    yyjson_val *x;
    size_t i = 0;
    while ((x = yyjson_arr_iter_next(&it)) != NULL) {
        size_t mark = ptr_push_index(&lc->where, i++);
        if (!lint_schema(lc, x)) {
            return false;
        }
        ptr_pop(&lc->where, mark);
    }
    return true;
}

static bool lint_keyword(lint_ctx *lc, yyjson_val *key, yyjson_val *v)
{
    if (key_is(key, "$schema") || key_is(key, "$comment") || key_is(key, "description") ||
        key_is(key, "title")) {
        return yyjson_is_str(v) ? true : lint_fail(lc, "must be a string");
    }
    /* The document's identifier (the extension schemas carry one): at the root only,
     * where it changes nothing, since every $ref is a "#/$defs/<name>" fragment. */
    if (key_is(key, "$id") && strcmp(lc->where.s, "/$id") == 0) {
        return yyjson_is_str(v) ? true : lint_fail(lc, "must be a string");
    }
    if (key_is(key, "default") || key_is(key, "examples") || key_is(key, "deprecated") ||
        key_is(key, "readOnly") || key_is(key, "writeOnly") || key_is(key, "const")) {
        return true;
    }
    if (key_is(key, "$defs") || key_is(key, "properties")) {
        return lint_schema_map(lc, v);
    }
    if (key_is(key, "items") || key_is(key, "additionalProperties") ||
        key_is(key, "propertyNames") || key_is(key, "not")) {
        return lint_schema(lc, v);
    }
    if (key_is(key, "anyOf") || key_is(key, "allOf")) {
        return lint_schema_list(lc, v);
    }
    if (key_is(key, "type")) {
        if (yyjson_is_str(v)) {
            return known_type(v) ? true : lint_fail(lc, "unknown type");
        }
        if (!yyjson_is_arr(v) || yyjson_arr_size(v) == 0) {
            return lint_fail(lc, "must be a string or a non-empty array");
        }
        yyjson_arr_iter it = yyjson_arr_iter_with(v);
        yyjson_val *x;
        while ((x = yyjson_arr_iter_next(&it)) != NULL) {
            if (!yyjson_is_str(x) || !known_type(x)) {
                return lint_fail(lc, "unknown type in list");
            }
        }
        return true;
    }
    if (key_is(key, "required")) {
        if (!yyjson_is_arr(v)) {
            return lint_fail(lc, "must be an array");
        }
        yyjson_arr_iter it = yyjson_arr_iter_with(v);
        yyjson_val *x;
        while ((x = yyjson_arr_iter_next(&it)) != NULL) {
            if (!yyjson_is_str(x)) {
                return lint_fail(lc, "must list strings");
            }
        }
        return true;
    }
    if (key_is(key, "$ref")) {
        if (!yyjson_is_str(v) || resolve_ref(lc->defs, v) == NULL) {
            return lint_fail(lc, "unsupported or unresolved reference (only \"#/$defs/<name>\")");
        }
        return true;
    }
    if (key_is(key, "enum")) {
        return yyjson_is_arr(v) ? true : lint_fail(lc, "must be an array");
    }
    if (key_is(key, "minimum") || key_is(key, "maximum")) {
        return yyjson_is_num(v) ? true : lint_fail(lc, "must be a number");
    }
    if (key_is(key, "maxItems")) {
        return yyjson_is_uint(v) ? true : lint_fail(lc, "must be a non-negative integer");
    }
    if (key_is(key, "format")) {
        return yyjson_is_str(v) && known_format(v) ? true : lint_fail(lc, "unsupported format");
    }
    return lint_fail(lc, "unsupported keyword \"%s\"", yyjson_get_str(key));
}

static bool lint_schema(lint_ctx *lc, yyjson_val *s)
{
    if (yyjson_is_bool(s)) {
        return true;
    }
    if (!yyjson_is_obj(s)) {
        return lint_fail(lc, "a schema must be an object or a boolean");
    }
    yyjson_obj_iter it = yyjson_obj_iter_with(s);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&it)) != NULL) {
        size_t mark = ptr_push_key(&lc->where, key);
        if (!lint_keyword(lc, key, yyjson_obj_iter_get_val(key))) {
            return false;
        }
        ptr_pop(&lc->where, mark);
    }
    return true;
}

static yyjson_doc *parse(const char *text, size_t len, yyjson_read_err *err)
{
    /* Without YYJSON_READ_INSITU yyjson does not write to the input. */
    /* NOLINTNEXTLINE(performance-no-int-to-ptr) */
    return yyjson_read_opts((char *)(uintptr_t)text, len, 0, NULL, err);
}

schema_check *schema_check_load(const char *text, size_t len, char *err, size_t err_size)
{
    lint_ctx lc;
    memset(&lc, 0, sizeof lc);
    lc.err = err;
    lc.err_size = err_size;

    yyjson_read_err rerr;
    yyjson_doc *doc = parse(text, len, &rerr);
    if (doc == NULL) {
        lint_fail(&lc, "invalid JSON at byte %zu: %s", rerr.pos, rerr.msg);
        return NULL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    lc.defs = yyjson_obj_get(root, "$defs");
    bool ok;
    if (find_duplicate(root, &lc.where, 0)) {
        ok = lint_fail(&lc, "duplicate key");
    } else {
        ok = yyjson_is_obj(root) ? lint_schema(&lc, root) : lint_fail(&lc, "must be an object");
    }
    schema_check *sc = ok ? calloc(1, sizeof *sc) : NULL;
    if (sc == NULL) {
        if (ok) {
            lint_fail(&lc, "out of memory");
        }
        yyjson_doc_free(doc);
        return NULL;
    }
    sc->doc = doc;
    sc->defs = yyjson_is_obj(lc.defs) ? lc.defs : NULL;
    return sc;
}

schema_check *schema_check_load_file(const char *path, char *err, size_t err_size)
{
    size_t len;
    char *text = schema_check_read_file(path, &len);
    if (text == NULL) {
        (void)snprintf(err, err_size, "cannot read %s", path);
        return NULL;
    }
    schema_check *sc = schema_check_load(text, len, err, err_size);
    free(text);
    return sc;
}

void schema_check_free(schema_check *sc)
{
    if (sc != NULL) {
        yyjson_doc_free(sc->doc);
        free(sc);
    }
}

bool schema_check_has_def(const schema_check *sc, const char *def)
{
    return sc->defs != NULL && yyjson_obj_get(sc->defs, def) != NULL;
}

/* ------------------------------------------------------------------------- */
/* Validation                                                                */
/* ------------------------------------------------------------------------- */

typedef struct {
    yyjson_val *defs;
    schema_check_report_fn *report;
    void *report_ctx;
    bool quiet; /* inside anyOf: stop at the first failure and report nothing */
    unsigned depth;
    ptr_buf where; /* JSON Pointer into the instance */
} vctx;

PRINTF_LIKE(2, 3) static bool fail(vctx *vc, const char *fmt, ...)
{
    if (vc->quiet || vc->report == NULL) {
        return false;
    }
    char msg[MSG_CAP];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    vc->report(vc->report_ctx, vc->where.s, msg);
    return false;
}

static bool type_matches(yyjson_val *inst, yyjson_val *name)
{
    if (key_is(name, "object")) {
        return yyjson_is_obj(inst);
    }
    if (key_is(name, "array")) {
        return yyjson_is_arr(inst);
    }
    if (key_is(name, "string")) {
        return yyjson_is_str(inst);
    }
    if (key_is(name, "boolean")) {
        return yyjson_is_bool(inst);
    }
    if (key_is(name, "null")) {
        return yyjson_is_null(inst);
    }
    if (key_is(name, "number")) {
        return yyjson_is_num(inst);
    }
    if (key_is(name, "integer")) {
        return is_integral(inst);
    }
    return false;
}

static bool check(vctx *vc, yyjson_val *inst, yyjson_val *s);

static bool check_type(vctx *vc, yyjson_val *inst, yyjson_val *t)
{
    if (yyjson_is_str(t)) {
        return type_matches(inst, t)
                   ? true
                   : fail(vc, "expected %s, got %s", yyjson_get_str(t), type_name(inst));
    }
    char want[128] = "";
    yyjson_arr_iter it = yyjson_arr_iter_with(t);
    yyjson_val *x;
    while ((x = yyjson_arr_iter_next(&it)) != NULL) {
        if (type_matches(inst, x)) {
            return true;
        }
        size_t used = strlen(want);
        (void)snprintf(want + used, sizeof want - used, "%s%s", used ? " or " : "",
                       yyjson_get_str(x));
    }
    return fail(vc, "expected %s, got %s", want, type_name(inst));
}

static bool check_properties(vctx *vc, yyjson_val *inst, yyjson_val *props)
{
    bool ok = true;
    yyjson_obj_iter it = yyjson_obj_iter_with(props);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&it)) != NULL) {
        yyjson_val *member = yyjson_obj_getn(inst, yyjson_get_str(key), yyjson_get_len(key));
        if (member == NULL) {
            continue;
        }
        size_t mark = ptr_push_key(&vc->where, key);
        ok = check(vc, member, yyjson_obj_iter_get_val(key)) && ok;
        ptr_pop(&vc->where, mark);
        if (!ok && vc->quiet) {
            break;
        }
    }
    return ok;
}

static bool check_required(vctx *vc, yyjson_val *inst, yyjson_val *names)
{
    bool ok = true;
    yyjson_arr_iter it = yyjson_arr_iter_with(names);
    yyjson_val *name;
    while ((name = yyjson_arr_iter_next(&it)) != NULL) {
        if (yyjson_obj_getn(inst, yyjson_get_str(name), yyjson_get_len(name)) == NULL) {
            ok = fail(vc, "missing required property \"%s\"", yyjson_get_str(name));
            if (vc->quiet) {
                break;
            }
        }
    }
    return ok;
}

static bool check_additional(vctx *vc, yyjson_val *inst, yyjson_val *s, yyjson_val *extra)
{
    yyjson_val *props = yyjson_obj_get(s, "properties");
    bool ok = true;
    yyjson_obj_iter it = yyjson_obj_iter_with(inst);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&it)) != NULL) {
        if (props != NULL &&
            yyjson_obj_getn(props, yyjson_get_str(key), yyjson_get_len(key)) != NULL) {
            continue;
        }
        size_t mark = ptr_push_key(&vc->where, key);
        if (yyjson_is_false(extra)) {
            ok = fail(vc, "unexpected property");
        } else {
            ok = check(vc, yyjson_obj_iter_get_val(key), extra) && ok;
        }
        ptr_pop(&vc->where, mark);
        if (!ok && vc->quiet) {
            break;
        }
    }
    return ok;
}

static bool check_items(vctx *vc, yyjson_val *inst, yyjson_val *items)
{
    bool ok = true;
    yyjson_arr_iter it = yyjson_arr_iter_with(inst);
    yyjson_val *x;
    size_t i = 0;
    while ((x = yyjson_arr_iter_next(&it)) != NULL) {
        size_t mark = ptr_push_index(&vc->where, i++);
        ok = check(vc, x, items) && ok;
        ptr_pop(&vc->where, mark);
        if (!ok && vc->quiet) {
            break;
        }
    }
    return ok;
}

/* Every member name, as a string instance, against `names`. */
static bool check_property_names(vctx *vc, yyjson_val *inst, yyjson_val *names)
{
    bool ok = true;
    yyjson_obj_iter it = yyjson_obj_iter_with(inst);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&it)) != NULL) {
        size_t mark = ptr_push_key(&vc->where, key);
        ok = check(vc, key, names) && ok;
        ptr_pop(&vc->where, mark);
        if (!ok && vc->quiet) {
            break;
        }
    }
    return ok;
}

static bool check_not(vctx *vc, yyjson_val *inst, yyjson_val *sub)
{
    bool was_quiet = vc->quiet;
    vc->quiet = true;
    bool matched = check(vc, inst, sub);
    vc->quiet = was_quiet;
    return matched ? fail(vc, "matches a schema it must not match") : true;
}

static bool check_any_of(vctx *vc, yyjson_val *inst, yyjson_val *list)
{
    bool was_quiet = vc->quiet;
    bool matched = false;
    vc->quiet = true;
    yyjson_arr_iter it = yyjson_arr_iter_with(list);
    yyjson_val *alt;
    while (!matched && (alt = yyjson_arr_iter_next(&it)) != NULL) {
        matched = check(vc, inst, alt);
    }
    vc->quiet = was_quiet;
    return matched ? true
                   : fail(vc, "matches none of the %zu anyOf alternatives", yyjson_arr_size(list));
}

static bool check_all_of(vctx *vc, yyjson_val *inst, yyjson_val *list)
{
    bool ok = true;
    yyjson_arr_iter it = yyjson_arr_iter_with(list);
    yyjson_val *sub;
    while ((sub = yyjson_arr_iter_next(&it)) != NULL) {
        ok = check(vc, inst, sub) && ok;
        if (!ok && vc->quiet) {
            break;
        }
    }
    return ok;
}

static bool check_keyword(vctx *vc, yyjson_val *inst, yyjson_val *s, yyjson_val *key, yyjson_val *v)
{
    char shown[SHORT_CAP + 8];
    if (key_is(key, "type")) {
        return check_type(vc, inst, v);
    }
    if (key_is(key, "properties")) {
        return yyjson_is_obj(inst) ? check_properties(vc, inst, v) : true;
    }
    if (key_is(key, "required")) {
        return yyjson_is_obj(inst) ? check_required(vc, inst, v) : true;
    }
    if (key_is(key, "additionalProperties")) {
        return yyjson_is_obj(inst) ? check_additional(vc, inst, s, v) : true;
    }
    if (key_is(key, "items")) {
        return yyjson_is_arr(inst) ? check_items(vc, inst, v) : true;
    }
    if (key_is(key, "propertyNames")) {
        return yyjson_is_obj(inst) ? check_property_names(vc, inst, v) : true;
    }
    if (key_is(key, "not")) {
        return check_not(vc, inst, v);
    }
    if (key_is(key, "$ref")) {
        return check(vc, inst, resolve_ref(vc->defs, v));
    }
    if (key_is(key, "anyOf")) {
        return check_any_of(vc, inst, v);
    }
    if (key_is(key, "allOf")) {
        return check_all_of(vc, inst, v);
    }
    if (key_is(key, "const")) {
        if (json_equal(inst, v)) {
            return true;
        }
        short_json(v, shown, sizeof shown);
        return fail(vc, "expected the constant %s", shown);
    }
    if (key_is(key, "enum")) {
        yyjson_arr_iter it = yyjson_arr_iter_with(v);
        yyjson_val *x;
        while ((x = yyjson_arr_iter_next(&it)) != NULL) {
            if (json_equal(inst, x)) {
                return true;
            }
        }
        short_json(inst, shown, sizeof shown);
        return fail(vc, "%s is not one of the allowed values", shown);
    }
    if (key_is(key, "minimum")) {
        if (!yyjson_is_num(inst) || yyjson_get_num(inst) >= yyjson_get_num(v)) {
            return true;
        }
        return fail(vc, "%g is less than the minimum %g", yyjson_get_num(inst), yyjson_get_num(v));
    }
    if (key_is(key, "maximum")) {
        if (!yyjson_is_num(inst) || yyjson_get_num(inst) <= yyjson_get_num(v)) {
            return true;
        }
        return fail(vc, "%g is greater than the maximum %g", yyjson_get_num(inst),
                    yyjson_get_num(v));
    }
    if (key_is(key, "maxItems")) {
        if (!yyjson_is_arr(inst) || yyjson_arr_size(inst) <= yyjson_get_uint(v)) {
            return true;
        }
        return fail(vc, "%zu items, at most %llu allowed", yyjson_arr_size(inst),
                    (unsigned long long)yyjson_get_uint(v));
    }
    if (key_is(key, "format")) {
        if (!yyjson_is_str(inst) ||
            schema_check_format(yyjson_get_str(v), yyjson_get_str(inst), yyjson_get_len(inst))) {
            return true;
        }
        short_json(inst, shown, sizeof shown);
        return fail(vc, "%s is not a valid %s", shown, yyjson_get_str(v));
    }
    return true; /* annotations; anything else was rejected when loading */
}

static bool check(vctx *vc, yyjson_val *inst, yyjson_val *s)
{
    if (yyjson_is_bool(s)) {
        return yyjson_get_bool(s) ? true : fail(vc, "no value is allowed here");
    }
    if (vc->depth >= MAX_DEPTH) {
        return fail(vc, "schema applied too deeply (more than %d levels)", MAX_DEPTH);
    }
    vc->depth++;
    bool ok = true;
    yyjson_obj_iter it = yyjson_obj_iter_with(s);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&it)) != NULL) {
        ok = check_keyword(vc, inst, s, key, yyjson_obj_iter_get_val(key)) && ok;
        if (!ok && vc->quiet) {
            break;
        }
    }
    vc->depth--;
    return ok;
}

bool schema_check_text(const schema_check *sc, const char *def, const char *text, size_t len,
                       schema_check_report_fn *report, void *ctx)
{
    vctx vc;
    memset(&vc, 0, sizeof vc);
    vc.defs = sc->defs;
    vc.report = report;
    vc.report_ctx = ctx;

    yyjson_val *s = sc->defs != NULL ? yyjson_obj_get(sc->defs, def) : NULL;
    if (s == NULL) {
        return fail(&vc, "no definition \"%s\" in the schema", def);
    }
    yyjson_read_err err;
    yyjson_doc *doc = parse(text, len, &err);
    if (doc == NULL) {
        return fail(&vc, "invalid JSON at byte %zu: %s", err.pos, err.msg);
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool ok = true;
    if (find_duplicate(root, &vc.where, 0)) {
        ok = fail(&vc, "duplicate key");
        ptr_pop(&vc.where, 0);
    }
    ok = check(&vc, root, s) && ok;
    yyjson_doc_free(doc);
    return ok;
}

char *schema_check_read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    size_t cap = 4096;
    size_t n = 0; /* bytes read; always < cap, leaving room for the NUL */
    char *buf = malloc(cap);
    bool ok = buf != NULL;
    while (ok) {
        size_t want = cap - n - 1;
        size_t got = fread(buf + n, 1, want, f);
        n += got;
        if (got < want) { /* end of file or error */
            ok = ferror(f) == 0;
            break;
        }
        char *bigger = realloc(buf, cap * 2);
        ok = bigger != NULL;
        if (ok) {
            buf = bigger;
            cap *= 2;
        }
    }
    (void)fclose(f);
    if (!ok) {
        free(buf);
        return NULL;
    }
    buf[n] = '\0';
    *len = n;
    return buf;
}
