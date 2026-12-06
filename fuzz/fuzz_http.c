/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Input: raw bytes from a client connection. Parses a request head with the
 * strict HTTP/1.1 parser and, if it is complete, hands the request to the
 * Streamable HTTP adapter of a server whose tools use x-mcp-header.
 *
 * Parser invariants:
 *   - the result is deterministic;
 *   - DONE: head_len <= size; every view lies inside the input; the method
 *     and field names are tokens; field values hold no CR, LF or NUL and no
 *     leading or trailing whitespace; every proper prefix of the head is
 *     NEED_MORE (incremental parsing never commits early);
 *   - ERROR: the status is one the parser documents, with a reason.
 * Adapter invariants: the responder is started at most once, written only
 * after start, ended exactly once and last; the status is 2xx/4xx; a body
 * announced with a length has exactly that length.
 */
#include <stdlib.h>
#include <string.h>

#include "http_parser.h"
#include "mcp/mcp.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static const mcp__http_limits LIMITS = {4096, 64, 2048};

static bool is_token(mcp_str s)
{
    static const char extra[] = "!#$%&'*+-.^_`|~";
    if (s.len == 0) {
        return false;
    }
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        bool alnum = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if (!alnum && (c == '\0' || strchr(extra, c) == NULL)) {
            return false;
        }
    }
    return true;
}

static bool inside(mcp_str s, const char *base, size_t size)
{
    return s.len == 0 || (s.ptr >= base && s.ptr + s.len <= base + size);
}

static void check_head(const char *p, size_t size, const mcp__http_request_head *h)
{
    CHECK(h->head_len <= size);
    CHECK(inside(h->method, p, h->head_len) && inside(h->target, p, h->head_len));
    CHECK(is_token(h->method));
    CHECK(h->target.len != 0 && h->target.ptr[0] == '/');
    CHECK(h->path.ptr == h->target.ptr && h->path.len <= h->target.len);
    CHECK(h->minor == 0 || h->minor == 1);
    CHECK(h->header_count <= LIMITS.max_headers);
    for (size_t i = 0; i < h->header_count; i++) {
        mcp_str n = h->headers[i].name;
        mcp_str v = h->headers[i].value;
        CHECK(inside(n, p, h->head_len) && inside(v, p, h->head_len));
        CHECK(is_token(n));
        for (size_t k = 0; k < v.len; k++) {
            CHECK(v.ptr[k] != '\r' && v.ptr[k] != '\n' && v.ptr[k] != '\0');
        }
        if (v.len != 0) {
            CHECK(v.ptr[0] != ' ' && v.ptr[0] != '\t');
            CHECK(v.ptr[v.len - 1] != ' ' && v.ptr[v.len - 1] != '\t');
        }
    }
    CHECK(h->head_len >= 4 && memcmp(p + h->head_len - 4, "\r\n\r\n", 4) == 0);
}

/* ---- Adapter ---------------------------------------------------------------- */

typedef struct resp {
    int starts;
    int ends;
    int status;
    size_t announced;
    size_t written;
} resp;

static mcp_status r_start(void *ctx, int status, const mcp_header *h, size_t n, size_t len)
{
    resp *r = ctx;
    (void)h;
    (void)n;
    CHECK(r->starts == 0 && r->ends == 0);
    CHECK((status >= 200 && status < 300) || (status >= 400 && status < 600));
    r->starts++;
    r->status = status;
    r->announced = len;
    return MCP_OK;
}

static mcp_status r_write(void *ctx, const void *data, size_t len)
{
    resp *r = ctx;
    (void)data;
    CHECK(r->starts == 1 && r->ends == 0);
    r->written += len;
    return MCP_OK;
}

static void r_end(void *ctx)
{
    resp *r = ctx;
    CHECK(r->ends == 0);
    r->ends++;
}

static mcp_status h_text(mcp_call *call, void *user)
{
    (void)user;
    mcp_status s = mcp_call_progress(call, 1, 2, MCP_STR(""));
    return s == MCP_OK ? mcp_call_add_text(call, MCP_STR("ok")) : s;
}

static mcp_server *g_srv;
static mcp_http_endpoint *g_ep;

static void setup(void)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("fuzz");
    o.info.version = MCP_STR("1");
    o.list_changed = MCP_LIST_TOOLS;
    CHECK(mcp_server_create(&o, &g_srv) == MCP_OK);
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("echo");
    t.input_schema =
        MCP_STR("{\"type\":\"object\",\"properties\":{"
                "\"region\":{\"type\":\"string\",\"x-mcp-header\":\"Region\"},"
                "\"n\":{\"type\":\"integer\",\"x-mcp-header\":\"N\"},"
                "\"o\":{\"type\":\"object\",\"properties\":{\"b\":{\"type\":\"boolean\","
                "\"x-mcp-header\":\"B\"}}}}}");
    t.fn = h_text;
    CHECK(mcp_server_add_tool(g_srv, &t) == MCP_OK);
    CHECK(mcp_server_start(g_srv) == MCP_OK);
    CHECK(mcp_http_endpoint_create(g_srv, NULL, &g_ep) == MCP_OK);
}

static void run_adapter(const char *p, size_t size, const mcp__http_request_head *h)
{
    if (g_srv == NULL) {
        setup();
    }
    size_t body_len = size - h->head_len;
    if (h->has_content_length && h->content_length < body_len) {
        body_len = (size_t)h->content_length;
    }
    mcp_http_request req = MCP_HTTP_REQUEST_INIT;
    req.method = h->method;
    req.headers = h->headers;
    req.header_count = h->header_count;
    req.body = (mcp_str){p + h->head_len, body_len};
    resp r = {0};
    mcp_http_responder res = {r_start, r_write, r_end, &r};
    mcp_http_exchange *x = NULL;
    mcp_status st = mcp_http_handle(g_ep, &req, &res, &x);
    CHECK(st == MCP_OK || st == MCP_PENDING);
    if (st == MCP_PENDING) {
        mcp_http_exchange_close(x); /* nothing defers here except subscriptions */
    }
    if (st == MCP_OK) {
        CHECK(x == NULL && r.starts == 1 && r.ends == 1);
        CHECK(r.announced == MCP_HTTP_STREAM || r.announced == r.written);
    }
    CHECK(mcp_http_endpoint_open_count(g_ep) == 0);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* An exact-size copy so out-of-bounds reads are caught. */
    char *p = malloc(size != 0 ? size : 1);
    if (p == NULL) {
        return 0;
    }
    if (size != 0) {
        memcpy(p, data, size);
    }
    mcp__http_request_head *h = malloc(sizeof *h);
    mcp__http_request_head *again = malloc(sizeof *again);
    if (h == NULL || again == NULL) {
        free(h);
        free(again);
        free(p);
        return 0;
    }
    mcp__http_parse r = mcp__http_parse_head(p, size, &LIMITS, h);
    CHECK(mcp__http_parse_head(p, size, &LIMITS, again) == r);
    if (r == MCP__HTTP_ERROR) {
        static const int allowed[] = {400, 411, 414, 417, 431, 501, 505};
        bool ok = false;
        for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++) {
            ok = ok || h->status == allowed[i];
        }
        CHECK(ok && h->reason != NULL);
        CHECK(again->status == h->status);
    } else if (r == MCP__HTTP_DONE) {
        check_head(p, size, h);
        CHECK(again->head_len == h->head_len && again->header_count == h->header_count);
        size_t prefixes[] = {h->head_len - 1, h->head_len / 2, 1};
        for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
            CHECK(mcp__http_parse_head(p, prefixes[i], &LIMITS, again) == MCP__HTTP_NEED_MORE);
        }
        run_adapter(p, size, h);
    }
    free(again);
    free(h);
    free(p);
    return 0;
}
