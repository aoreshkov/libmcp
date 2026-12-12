/* SPDX-License-Identifier: Apache-2.0 */
#include "kamak/protocol.h"
#include "deprecation.h"
#include "internal.h"

static const char *const level_names[] = {"debug", "info",     "notice", "warning",
                                          "error", "critical", "alert",  "emergency"};

const char *kamak_log_level_name(kamak_log_level level)
{
    unsigned i = (unsigned)level;
    return i < KAMAK__ARRAY_LEN(level_names) ? level_names[i] : NULL;
}

kamak_status kamak_log_level_parse(kamak_str name, kamak_log_level *out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(level_names); i++) {
        if (kamak_str_eq(name, kamak_str_from_cstr(level_names[i]))) {
            *out = (kamak_log_level)i;
            return KAMAK_OK;
        }
    }
    return KAMAK_ERR_NOT_FOUND;
}

int kamak_protocol_version_era(kamak_str version)
{
    static const char *const legacy[] = {KAMAK_PROTOCOL_2025_11_25, KAMAK_PROTOCOL_2025_06_18,
                                         KAMAK_PROTOCOL_2025_03_26};
    if (kamak_str_eq(version, KAMAK_STR(KAMAK_PROTOCOL_2026_07_28))) {
        return 1;
    }
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(legacy); i++) {
        if (kamak_str_eq(version, kamak_str_from_cstr(legacy[i]))) {
            return 0;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/* Trace context (W3C Trace Context and W3C Baggage)                         */
/* ------------------------------------------------------------------------- */

/* n lowercase hex digits at p; *nonzero is set if any digit is not '0'. */
static bool lower_hex(const char *p, size_t n, bool *nonzero)
{
    for (size_t i = 0; i < n; i++) {
        char ch = p[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
            return false;
        }
        if (ch != '0') {
            *nonzero = true;
        }
    }
    return true;
}

/* version "-" trace-id "-" parent-id "-" trace-flags, with the W3C rules for
 * future versions (which may append "-" and more fields). */
static bool traceparent_ok(kamak_str s)
{
    if (s.len < 55) {
        return false;
    }
    for (size_t i = 0; i < s.len; i++) {
        if ((unsigned char)s.ptr[i] <= 0x20 || (unsigned char)s.ptr[i] >= 0x7f) {
            return false;
        }
    }
    const char *p = s.ptr;
    bool any = false;
    bool trace_id = false;
    bool parent_id = false;
    if (!lower_hex(p, 2, &any) || (p[0] == 'f' && p[1] == 'f') || p[2] != '-' || p[35] != '-' ||
        p[52] != '-' || !lower_hex(p + 3, 32, &trace_id) || !trace_id ||
        !lower_hex(p + 36, 16, &parent_id) || !parent_id || !lower_hex(p + 53, 2, &any)) {
        return false;
    }
    if (p[0] == '0' && p[1] == '0') {
        return s.len == 55;
    }
    return s.len == 55 || p[55] == '-';
}

static bool is_ows(char ch)
{
    return ch == ' ' || ch == '\t';
}

/* The next comma-separated member of s from *pos, without surrounding OWS. */
static kamak_str next_member(kamak_str s, size_t *pos)
{
    size_t b = *pos;
    size_t e = b;
    while (e < s.len && s.ptr[e] != ',') {
        e++;
    }
    *pos = e + 1;
    while (b < e && is_ows(s.ptr[b])) {
        b++;
    }
    while (e > b && is_ows(s.ptr[e - 1])) {
        e--;
    }
    return (kamak_str){s.ptr + b, e - b};
}

static bool printable(kamak_str s)
{
    for (size_t i = 0; i < s.len; i++) {
        unsigned char ch = (unsigned char)s.ptr[i];
        if ((ch < 0x20 && ch != '\t') || ch >= 0x7f) {
            return false;
        }
    }
    return true;
}

/* key "=" value, key: lcalpha/digit then [a-z0-9_-*\/@] (at most 256),
 * value: 1-256 chars of %x20-2B / %x2D-3C / %x3E-7E, not ending in a space. */
static bool tracestate_member_ok(kamak_str m)
{
    size_t eq = 0;
    while (eq < m.len && m.ptr[eq] != '=') {
        eq++;
    }
    if (eq == 0 || eq > 256 || eq >= m.len) {
        return false;
    }
    char first = m.ptr[0];
    if (!((first >= 'a' && first <= 'z') || (first >= '0' && first <= '9'))) {
        return false;
    }
    for (size_t i = 1; i < eq; i++) {
        char ch = m.ptr[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' ||
              ch == '*' || ch == '/' || ch == '@')) {
            return false;
        }
    }
    size_t vlen = m.len - eq - 1;
    if (vlen == 0 || vlen > 256 || m.ptr[m.len - 1] == ' ') {
        return false;
    }
    for (size_t i = eq + 1; i < m.len; i++) {
        unsigned char ch = (unsigned char)m.ptr[i];
        if (ch < 0x20 || ch > 0x7e || ch == ',' || ch == '=') {
            return false;
        }
    }
    return true;
}

static bool tracestate_ok(kamak_str s)
{
    if (!printable(s)) {
        return false;
    }
    size_t members = 0;
    for (size_t pos = 0; pos <= s.len;) {
        kamak_str m = next_member(s, &pos);
        if (m.len == 0) {
            continue; /* empty list members are allowed */
        }
        if (++members > 32 || !tracestate_member_ok(m)) {
            return false;
        }
    }
    return true;
}

static bool tchar(char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
           ch == '!' || ch == '#' || ch == '$' || ch == '%' || ch == '&' || ch == '\'' ||
           ch == '*' || ch == '+' || ch == '-' || ch == '.' || ch == '^' || ch == '_' ||
           ch == '`' || ch == '|' || ch == '~';
}

static bool baggage_octet(char ch)
{
    unsigned char c = (unsigned char)ch;
    return c >= 0x21 && c <= 0x7e && c != '"' && c != ',' && c != ';' && c != '\\';
}

/* key OWS "=" OWS value *(OWS ";" OWS property); properties are only checked
 * for printable characters. */
static bool baggage_member_ok(kamak_str m)
{
    size_t i = 0;
    while (i < m.len && tchar(m.ptr[i])) {
        i++;
    }
    if (i == 0) {
        return false;
    }
    while (i < m.len && is_ows(m.ptr[i])) {
        i++;
    }
    if (i >= m.len || m.ptr[i] != '=') {
        return false;
    }
    i++;
    while (i < m.len && is_ows(m.ptr[i])) {
        i++;
    }
    while (i < m.len && baggage_octet(m.ptr[i])) {
        i++;
    }
    while (i < m.len && is_ows(m.ptr[i])) {
        i++;
    }
    return i == m.len || m.ptr[i] == ';';
}

static bool baggage_ok(kamak_str s)
{
    if (s.len > 8192 || !printable(s)) {
        return false;
    }
    size_t members = 0;
    for (size_t pos = 0; pos <= s.len;) {
        kamak_str m = next_member(s, &pos);
        if (++members > 64 || !baggage_member_ok(m)) {
            return false;
        }
    }
    return true;
}

bool kamak_trace_context_valid(const kamak_trace_context *trace)
{
    if (trace == NULL) {
        return false;
    }
    if (trace->traceparent.len != 0 && !traceparent_ok(trace->traceparent)) {
        return false;
    }
    if (trace->tracestate.len != 0 &&
        (trace->traceparent.len == 0 || !tracestate_ok(trace->tracestate))) {
        return false;
    }
    return trace->baggage.len == 0 || baggage_ok(trace->baggage);
}

/* ------------------------------------------------------------------------- */
/* Deprecated features                                                       */
/* ------------------------------------------------------------------------- */

static const char *const deprecation_names[] = {NULL,       "roots",
                                                "sampling", "sampling-include-context",
                                                "logging",  "dynamic-client-registration",
                                                "http-sse"};

const char *kamak_deprecation_name(kamak_deprecation feature)
{
    unsigned i = (unsigned)feature;
    return i < KAMAK__ARRAY_LEN(deprecation_names) ? deprecation_names[i] : NULL;
}

void kamak__deprecated(kamak_deprecation_fn fn, void *user, kamak__atomic *seen,
                       kamak_deprecation feature, const char *detail)
{
    if (fn == NULL) {
        return;
    }
    long bit = 1L << (unsigned)feature;
    for (;;) {
        long old = kamak__atomic_load(seen);
        if ((old & bit) != 0) {
            return;
        }
        if (kamak__atomic_cas(seen, old, old | bit)) {
            break;
        }
    }
    fn(user, feature, kamak_str_from_cstr(detail));
}
