/* SPDX-License-Identifier: Apache-2.0 */
/* Strict HTTP/1.1 request-head parser. See http_parser.h. */
#include "http_parser.h"

static bool is_tchar(unsigned char c)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
        return true;
    }
    switch (c) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return true;
    default:
        return false;
    }
}

/* field-vchar / SP / HTAB, including obs-text (RFC 9110 section 5.5). */
static bool is_value_char(unsigned char c)
{
    return (c >= 0x20 && c != 0x7f) || c == '\t';
}

static unsigned char lower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c - 'A' + 'a') : c;
}

bool mcp__http_ieq(mcp_str a, mcp_str b)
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

bool mcp__http_host_is_loopback(mcp_str host)
{
    if (mcp__http_ieq(host, MCP_STR("localhost")) || mcp_str_eq(host, MCP_STR("[::1]"))) {
        return true;
    }
    if (host.len < 4 || memcmp(host.ptr, "127.", 4) != 0) {
        return false;
    }
    for (size_t i = 4; i < host.len; i++) {
        if (host.ptr[i] != '.' && (host.ptr[i] < '0' || host.ptr[i] > '9')) {
            return false;
        }
    }
    return true;
}

const mcp_header *mcp__http_find(const mcp_header *headers, size_t count, mcp_str name)
{
    for (size_t i = 0; i < count; i++) {
        if (mcp__http_ieq(headers[i].name, name)) {
            return &headers[i];
        }
    }
    return NULL;
}

static size_t count_headers(const mcp_header *headers, size_t count, mcp_str name)
{
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        n += mcp__http_ieq(headers[i].name, name) ? 1u : 0u;
    }
    return n;
}

bool mcp__http_list_has(mcp_str value, mcp_str token)
{
    size_t i = 0;
    while (i <= value.len) {
        size_t start = i;
        while (i < value.len && value.ptr[i] != ',') {
            i++;
        }
        mcp_str item = {value.ptr + start, i - start};
        while (item.len != 0 && (item.ptr[0] == ' ' || item.ptr[0] == '\t')) {
            item.ptr++;
            item.len--;
        }
        while (item.len != 0 && (item.ptr[item.len - 1] == ' ' || item.ptr[item.len - 1] == '\t')) {
            item.len--;
        }
        if (mcp__http_ieq(item, token)) {
            return true;
        }
        i++; /* past the comma (or the end) */
    }
    return false;
}

const char *mcp__http_reason(int status)
{
    switch (status) {
    case 100:
        return "Continue";
    case 200:
        return "OK";
    case 202:
        return "Accepted";
    case 204:
        return "No Content";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 406:
        return "Not Acceptable";
    case 408:
        return "Request Timeout";
    case 411:
        return "Length Required";
    case 413:
        return "Content Too Large";
    case 414:
        return "URI Too Long";
    case 415:
        return "Unsupported Media Type";
    case 417:
        return "Expectation Failed";
    case 431:
        return "Request Header Fields Too Large";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
    case 503:
        return "Service Unavailable";
    case 505:
        return "HTTP Version Not Supported";
    default:
        return "Unknown";
    }
}

static mcp__http_parse fail(mcp__http_request_head *out, int status, const char *reason)
{
    out->status = status;
    out->reason = reason;
    return MCP__HTTP_ERROR;
}

/* Incomplete input: an error if the head already exceeds its limit. */
static mcp__http_parse more(mcp__http_request_head *out, size_t used, const mcp__http_limits *lim,
                            bool in_request_line)
{
    if (used >= lim->max_head_bytes) {
        return in_request_line ? fail(out, 414, "request line too long")
                               : fail(out, 431, "request header section too large");
    }
    return MCP__HTTP_NEED_MORE;
}

/* Checks the fields that frame the message and sets the derived flags. */
static mcp__http_parse finish(mcp__http_request_head *out)
{
    const mcp_header *h = out->headers;
    size_t n = out->header_count;

    size_t hosts = count_headers(h, n, MCP_STR("Host"));
    const mcp_header *host = mcp__http_find(h, n, MCP_STR("Host"));
    if (hosts > 1 || (out->minor == 1 && hosts == 0) || (host != NULL && host->value.len == 0)) {
        return fail(out, 400, "exactly one non-empty Host header is required");
    }

    const mcp_header *te = mcp__http_find(h, n, MCP_STR("Transfer-Encoding"));
    size_t cls = count_headers(h, n, MCP_STR("Content-Length"));
    if (te != NULL && cls != 0) {
        return fail(out, 400, "both Transfer-Encoding and Content-Length");
    }
    if (te != NULL) {
        return mcp__http_list_has(te->value, MCP_STR("chunked"))
                   ? fail(out, 411, "chunked request bodies are not accepted; send Content-Length")
                   : fail(out, 501, "unsupported Transfer-Encoding");
    }
    if (cls > 1) {
        return fail(out, 400, "duplicate Content-Length");
    }
    const mcp_header *cl = cls == 1 ? mcp__http_find(h, n, MCP_STR("Content-Length")) : NULL;
    if (cl != NULL) {
        mcp_str v = cl->value;
        if (v.len == 0 || v.len > 18) {
            return fail(out, 400, "invalid Content-Length");
        }
        uint64_t len = 0;
        for (size_t i = 0; i < v.len; i++) {
            unsigned char c = (unsigned char)v.ptr[i];
            if (c < '0' || c > '9') {
                return fail(out, 400, "invalid Content-Length");
            }
            len = len * 10 + (uint64_t)(c - '0');
        }
        out->content_length = len;
        out->has_content_length = true;
    }

    const mcp_header *conn = mcp__http_find(h, n, MCP_STR("Connection"));
    if (out->minor == 1) {
        out->keep_alive = conn == NULL || !mcp__http_list_has(conn->value, MCP_STR("close"));
    } else {
        out->keep_alive = conn != NULL && mcp__http_list_has(conn->value, MCP_STR("keep-alive"));
    }

    const mcp_header *expect = mcp__http_find(h, n, MCP_STR("Expect"));
    if (expect != NULL) {
        if (!mcp__http_ieq(expect->value, MCP_STR("100-continue"))) {
            return fail(out, 417, "unsupported expectation");
        }
        out->expect_continue = out->minor == 1;
    }
    return MCP__HTTP_DONE;
}

mcp__http_parse mcp__http_parse_head(const char *buf, size_t len, const mcp__http_limits *limits,
                                     mcp__http_request_head *out)
{
    memset(out, 0, sizeof *out);
    const unsigned char *p = (const unsigned char *)buf;
    size_t max_headers =
        limits->max_headers < MCP__HTTP_MAX_HEADERS ? limits->max_headers : MCP__HTTP_MAX_HEADERS;
    size_t i = 0;

    /* Empty lines before the request line (at most a few). */
    for (int k = 0; k < 4; k++) {
        if (i < len && p[i] == '\r') {
            if (i + 1 == len) {
                return MCP__HTTP_NEED_MORE;
            }
            if (p[i + 1] != '\n') {
                return fail(out, 400, "bare CR");
            }
            i += 2;
        } else {
            break;
        }
    }
    size_t start = i;

    /* method SP */
    while (i < len && is_tchar(p[i])) {
        i++;
    }
    if (i == len) {
        return more(out, i - start, limits, true);
    }
    if (i == start || p[i] != ' ') {
        return fail(out, 400, "invalid method");
    }
    out->method = (mcp_str){buf + start, i - start};
    i++;

    /* request-target SP */
    size_t tstart = i;
    while (i < len && p[i] > 0x20 && p[i] < 0x7f) {
        if (i - tstart >= limits->max_target_bytes) {
            return fail(out, 414, "request target too long");
        }
        i++;
    }
    if (i == len) {
        return more(out, i - start, limits, true);
    }
    if (i == tstart || p[i] != ' ') {
        return fail(out, 400, "invalid request target");
    }
    out->target = (mcp_str){buf + tstart, i - tstart};
    if (out->target.ptr[0] != '/') {
        return fail(out, 400, "only origin-form request targets are accepted");
    }
    out->path = out->target;
    for (size_t k = 0; k < out->target.len; k++) {
        if (out->target.ptr[k] == '?') {
            out->path.len = k;
            break;
        }
        if (out->target.ptr[k] == '#') {
            return fail(out, 400, "fragment in request target");
        }
    }
    i++;

    /* HTTP-version CRLF */
    static const char ver[] = "HTTP/1.";
    size_t avail = len - i;
    if (avail < sizeof ver - 1 + 3) {
        /* Validate what is there, then wait. */
        for (size_t k = 0; k < avail && k < sizeof ver - 1; k++) {
            if (p[i + k] != (unsigned char)ver[k]) {
                return k >= 5 ? fail(out, 505, "unsupported HTTP version") /* "HTTP/" matched */
                              : fail(out, 400, "invalid HTTP version");
            }
        }
        if (avail > sizeof ver - 1 && p[i + 7] != '0' && p[i + 7] != '1') {
            return fail(out, 505, "unsupported HTTP version");
        }
        if (avail > sizeof ver && p[i + 8] != '\r') {
            return fail(out, 400, "invalid request line ending");
        }
        return more(out, len - start, limits, true);
    }
    if (memcmp(p + i, "HTTP/", 5) != 0) {
        return fail(out, 400, "invalid HTTP version");
    }
    if (memcmp(p + i, ver, sizeof ver - 1) != 0 || (p[i + 7] != '0' && p[i + 7] != '1')) {
        return fail(out, 505, "unsupported HTTP version");
    }
    out->minor = p[i + 7] - '0';
    i += sizeof ver - 1 + 1;
    if (p[i] != '\r' || p[i + 1] != '\n') {
        return fail(out, 400, "invalid request line ending");
    }
    i += 2;

    /* header fields */
    for (;;) {
        if (i - start > limits->max_head_bytes) {
            return fail(out, 431, "request header section too large");
        }
        if (i == len) {
            return more(out, i - start, limits, false);
        }
        if (p[i] == '\r') {
            if (i + 1 == len) {
                return more(out, i - start, limits, false);
            }
            if (p[i + 1] != '\n') {
                return fail(out, 400, "bare CR");
            }
            out->head_len = i + 2;
            if (out->head_len - start > limits->max_head_bytes) {
                return fail(out, 431, "request header section too large");
            }
            return finish(out);
        }
        if (p[i] == ' ' || p[i] == '\t') {
            return fail(out, 400, "obsolete line folding");
        }
        size_t nstart = i;
        while (i < len && is_tchar(p[i])) {
            i++;
        }
        if (i == len) {
            return more(out, i - start, limits, false);
        }
        if (i == nstart || p[i] != ':') {
            return fail(out, 400,
                        p[i] == ' ' || p[i] == '\t' ? "whitespace before colon"
                                                    : "invalid field name");
        }
        mcp_str name = {buf + nstart, i - nstart};
        i++;
        while (i < len && (p[i] == ' ' || p[i] == '\t')) {
            i++;
        }
        size_t vstart = i;
        while (i < len && p[i] != '\r') {
            if (!is_value_char(p[i])) {
                return fail(out, 400,
                            p[i] == '\n' ? "bare LF" : "invalid character in field value");
            }
            i++;
        }
        if (i + 1 >= len) {
            return more(out, i - start, limits, false);
        }
        if (p[i + 1] != '\n') {
            return fail(out, 400, "bare CR");
        }
        size_t vend = i;
        while (vend > vstart && (p[vend - 1] == ' ' || p[vend - 1] == '\t')) {
            vend--;
        }
        if (out->header_count == max_headers) {
            return fail(out, 431, "too many header fields");
        }
        out->headers[out->header_count].name = name;
        out->headers[out->header_count].value = (mcp_str){buf + vstart, vend - vstart};
        out->header_count++;
        i += 2;
    }
}
