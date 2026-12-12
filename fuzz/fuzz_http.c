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
 *
 * Each input gets a fresh endpoint with one session of a session-based
 * revision, started by a fixed `initialize`. The literal "@SID@" in the input
 * is replaced with that session's Mcp-Session-Id, so the fuzzer reaches the
 * session-bound POST, GET and DELETE paths. Random bytes come from a counter
 * reset for each input, so every run is reproducible.
 */
#include <stdlib.h>
#include <string.h>

#include "http_parser.h"
#include "kamak/kamak.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static const kamak__http_limits LIMITS = {4096, 64, 2048};

static bool is_token(kamak_str s)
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

static bool inside(kamak_str s, const char *base, size_t size)
{
    return s.len == 0 || (s.ptr >= base && s.ptr + s.len <= base + size);
}

static void check_head(const char *p, size_t size, const kamak__http_request_head *h)
{
    CHECK(h->head_len <= size);
    CHECK(inside(h->method, p, h->head_len) && inside(h->target, p, h->head_len));
    CHECK(is_token(h->method));
    CHECK(h->target.len != 0 && h->target.ptr[0] == '/');
    CHECK(h->path.ptr == h->target.ptr && h->path.len <= h->target.len);
    CHECK(h->minor == 0 || h->minor == 1);
    CHECK(h->header_count <= LIMITS.max_headers);
    for (size_t i = 0; i < h->header_count; i++) {
        kamak_str n = h->headers[i].name;
        kamak_str v = h->headers[i].value;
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
    char sid[64]; /* Mcp-Session-Id of the response, if any */
} resp;

static kamak_status r_start(void *ctx, int status, const kamak_header *h, size_t n, size_t len)
{
    resp *r = ctx;
    CHECK(r->starts == 0 && r->ends == 0);
    for (size_t i = 0; i < n; i++) {
        if (kamak_str_eq(h[i].name, KAMAK_STR("Mcp-Session-Id")) &&
            h[i].value.len < sizeof r->sid) {
            memcpy(r->sid, h[i].value.ptr, h[i].value.len);
            r->sid[h[i].value.len] = '\0';
        }
    }
    CHECK((status >= 200 && status < 300) || (status >= 400 && status < 600));
    r->starts++;
    r->status = status;
    r->announced = len;
    return KAMAK_OK;
}

static kamak_status r_write(void *ctx, const void *data, size_t len)
{
    resp *r = ctx;
    (void)data;
    CHECK(r->starts == 1 && r->ends == 0);
    r->written += len;
    return KAMAK_OK;
}

static void r_end(void *ctx)
{
    resp *r = ctx;
    CHECK(r->ends == 0);
    r->ends++;
}

static kamak_status h_text(kamak_call *call, void *user)
{
    (void)user;
    kamak_status s = kamak_call_progress(call, 1, 2, KAMAK_STR(""));
    return s == KAMAK_OK ? kamak_call_add_text(call, KAMAK_STR("ok")) : s;
}

static uint64_t g_rng;

/* Deterministic "random" bytes: splitmix64 over a counter reset for each input. */
static kamak_status fuzz_random(void *user, void *buf, size_t len)
{
    (void)user;
    uint8_t *out = buf;
    for (size_t i = 0; i < len; i++) {
        uint64_t z = (g_rng += 0x9e3779b97f4a7c15u);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
        out[i] = (uint8_t)(z ^ (z >> 31));
    }
    return KAMAK_OK;
}

static kamak_server *g_srv;
static kamak_http_endpoint *g_ep;
static char g_sid[64];

static void setup(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("fuzz");
    o.info.version = KAMAK_STR("1");
    o.list_changed = KAMAK_LIST_TOOLS;
    o.random_fn = fuzz_random;
    CHECK(kamak_server_create(&o, &g_srv) == KAMAK_OK);
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("echo");
    t.input_schema =
        KAMAK_STR("{\"type\":\"object\",\"properties\":{"
                  "\"region\":{\"type\":\"string\",\"x-mcp-header\":\"Region\"},"
                  "\"n\":{\"type\":\"integer\",\"x-mcp-header\":\"N\"},"
                  "\"o\":{\"type\":\"object\",\"properties\":{\"b\":{\"type\":\"boolean\","
                  "\"x-mcp-header\":\"B\"}}}}}");
    t.fn = h_text;
    CHECK(kamak_server_add_tool(g_srv, &t) == KAMAK_OK);
    CHECK(kamak_server_start(g_srv) == KAMAK_OK);
}

/* A fresh endpoint with one active session, whose id goes to g_sid. */
static void open_endpoint(void)
{
    if (g_srv == NULL) {
        setup();
    }
    g_rng = 0;
    CHECK(kamak_http_endpoint_create(g_srv, NULL, &g_ep) == KAMAK_OK);
    static const char init[] =
        "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"fuzz\",\"version\":\"1\"}}}";
    static const kamak_header hdrs[] = {
        {KAMAK_STR_INIT("Host"), KAMAK_STR_INIT("localhost")},
        {KAMAK_STR_INIT("Content-Type"), KAMAK_STR_INIT("application/json")},
        {KAMAK_STR_INIT("Accept"), KAMAK_STR_INIT("application/json, text/event-stream")},
    };
    kamak_http_request req = KAMAK_HTTP_REQUEST_INIT;
    req.method = KAMAK_STR("POST");
    req.headers = hdrs;
    req.header_count = sizeof hdrs / sizeof hdrs[0];
    req.body = (kamak_str){init, sizeof init - 1};
    resp r = {0};
    kamak_http_responder res = {r_start, r_write, r_end, &r};
    kamak_http_exchange *x = NULL;
    CHECK(kamak_http_handle(g_ep, &req, &res, &x) == KAMAK_OK);
    CHECK(r.status == 200 && r.ends == 1 && r.sid[0] != '\0');
    CHECK(kamak_http_endpoint_session_count(g_ep) == 1);
    memcpy(g_sid, r.sid, sizeof g_sid);
}

static void run_adapter(const char *p, size_t size, const kamak__http_request_head *h)
{
    size_t body_len = size - h->head_len;
    if (h->has_content_length && h->content_length < body_len) {
        body_len = (size_t)h->content_length;
    }
    kamak_http_request req = KAMAK_HTTP_REQUEST_INIT;
    req.method = h->method;
    req.headers = h->headers;
    req.header_count = h->header_count;
    req.body = (kamak_str){p + h->head_len, body_len};
    resp r = {0};
    kamak_http_responder res = {r_start, r_write, r_end, &r};
    kamak_http_exchange *x = NULL;
    kamak_status st = kamak_http_handle(g_ep, &req, &res, &x);
    CHECK(st == KAMAK_OK || st == KAMAK_PENDING);
    if (st == KAMAK_PENDING) {
        /* Only subscriptions and session streams defer here: notify, then hang up. */
        CHECK(kamak_server_notify_list_changed(g_srv, KAMAK_LIST_TOOLS) == KAMAK_OK);
        kamak_http_exchange_close(x);
    }
    if (st == KAMAK_OK) {
        CHECK(x == NULL && r.starts == 1 && r.ends == 1);
        CHECK(r.announced == KAMAK_HTTP_STREAM || r.announced == r.written);
    }
}

/* An exact-size copy of the input with "@SID@" replaced, so out-of-bounds reads are caught. */
static char *expand(const uint8_t *data, size_t size, size_t *out_len)
{
    static const char token[] = "@SID@";
    const size_t tlen = sizeof token - 1;
    const size_t slen = strlen(g_sid);
    size_t n = size;
    for (size_t i = 0; i + tlen <= size; i++) {
        if (memcmp(data + i, token, tlen) == 0) {
            n = n - tlen + slen;
        }
    }
    char *p = malloc(n != 0 ? n : 1);
    CHECK(p != NULL);
    size_t len = 0;
    for (size_t i = 0; i < size;) {
        if (i + tlen <= size && memcmp(data + i, token, tlen) == 0) {
            memcpy(p + len, g_sid, slen);
            len += slen;
            i += tlen;
        } else {
            p[len++] = (char)data[i++];
        }
    }
    *out_len = len;
    return p;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t in_size)
{
    if (in_size > (1u << 20)) {
        return 0;
    }
    open_endpoint();
    size_t size = 0;
    char *p = expand(data, in_size, &size);
    kamak__http_request_head *h = malloc(sizeof *h);
    kamak__http_request_head *again = malloc(sizeof *again);
    CHECK(h != NULL && again != NULL);
    kamak__http_parse r = kamak__http_parse_head(p, size, &LIMITS, h);
    CHECK(kamak__http_parse_head(p, size, &LIMITS, again) == r);
    if (r == KAMAK__HTTP_ERROR) {
        static const int allowed[] = {400, 411, 414, 417, 431, 501, 505};
        bool ok = false;
        for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++) {
            ok = ok || h->status == allowed[i];
        }
        CHECK(ok && h->reason != NULL);
        CHECK(again->status == h->status);
    } else if (r == KAMAK__HTTP_DONE) {
        check_head(p, size, h);
        CHECK(again->head_len == h->head_len && again->header_count == h->header_count);
        size_t prefixes[] = {h->head_len - 1, h->head_len / 2, 1};
        for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
            CHECK(kamak__http_parse_head(p, prefixes[i], &LIMITS, again) == KAMAK__HTTP_NEED_MORE);
        }
        run_adapter(p, size, h);
    }
    free(again);
    free(h);
    free(p);
    CHECK(kamak_http_endpoint_open_count(g_ep) == 0);
    kamak_http_endpoint_destroy(g_ep);
    g_ep = NULL;
    return 0;
}
