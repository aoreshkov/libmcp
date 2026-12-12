/* SPDX-License-Identifier: Apache-2.0 */
/* Streamable HTTP: the adapter (fake responder) and the built-in server (loopback). */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#endif

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "kamak/http.h"
#include "sys.h"
#include "test_alloc.h"
#include "utest.h"

#if !defined(_WIN32)
#  include <arpa/inet.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/time.h>
#  include <unistd.h>
#endif

#define META                                                                                       \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{}}"

/* ---- Fake responder -------------------------------------------------------- */

typedef struct resp {
    kamak__mutex mu;
    int status;
    size_t body_len;
    char headers[1024];
    char body[16384];
    size_t len;
    int ended;
} resp;

static kamak_status r_start(void *ctx, int status, const kamak_header *h, size_t n, size_t body_len)
{
    resp *r = ctx;
    kamak__mutex_lock(&r->mu);
    r->status = status;
    r->body_len = body_len;
    size_t off = 0;
    for (size_t i = 0; i < n; i++) {
        int k = snprintf(r->headers + off, sizeof r->headers - off, "%.*s: %.*s\n",
                         (int)h[i].name.len, h[i].name.ptr, (int)h[i].value.len, h[i].value.ptr);
        if (k > 0 && (size_t)k < sizeof r->headers - off) {
            off += (size_t)k;
        }
    }
    kamak__mutex_unlock(&r->mu);
    return KAMAK_OK;
}

static kamak_status r_write(void *ctx, const void *data, size_t len)
{
    resp *r = ctx;
    kamak__mutex_lock(&r->mu);
    if (len < sizeof r->body - r->len) {
        memcpy(r->body + r->len, data, len);
        r->len += len;
        r->body[r->len] = '\0';
    }
    kamak__mutex_unlock(&r->mu);
    return KAMAK_OK;
}

static void r_end(void *ctx)
{
    resp *r = ctx;
    kamak__mutex_lock(&r->mu);
    r->ended++;
    kamak__mutex_unlock(&r->mu);
}

static void resp_init(resp *r)
{
    memset(r, 0, sizeof *r);
    kamak__mutex_init(&r->mu);
}

/* ---- Server under test ------------------------------------------------------ */

typedef struct deferred {
    kamak__mutex mu;
    kamak_call *call;
    int cancelled_seen;
} deferred;

static deferred g_def;

static void tsleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    (void)nanosleep(&ts, NULL);
#endif
}

static atomic_int g_slow_running;

/* A synchronous handler that takes a while. */
static kamak_status h_slow(kamak_call *call, void *user)
{
    (void)user;
    atomic_store(&g_slow_running, 1);
    tsleep_ms(1500);
    atomic_store(&g_slow_running, 0);
    return kamak_call_add_text(call, KAMAK_STR("slow"));
}

static kamak_status h_text(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, KAMAK_STR("ok"));
}

static kamak_status h_progress(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_progress(call, 1, 2, KAMAK_STR("")) != KAMAK_OK) {
        return KAMAK_ERR_INTERNAL;
    }
    return kamak_call_add_text(call, KAMAK_STR("done"));
}

static kamak_status h_defer(kamak_call *call, void *user)
{
    (void)user;
    kamak__mutex_lock(&g_def.mu);
    g_def.call = call;
    kamak__mutex_unlock(&g_def.mu);
    return KAMAK_PENDING;
}

static kamak_server *make_server(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    o.list_changed = KAMAK_LIST_TOOLS;
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return NULL;
    }
    static const struct {
        const char *name;
        kamak_handler_fn fn;
    } tools[] = {{"text", h_text}, {"progress", h_progress}, {"defer", h_defer}, {"slow", h_slow}};
    for (size_t i = 0; i < sizeof tools / sizeof tools[0]; i++) {
        kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
        t.name = kamak_str_from_cstr(tools[i].name);
        t.fn = tools[i].fn;
        if (kamak_server_add_tool(srv, &t) != KAMAK_OK) {
            kamak_server_destroy(srv);
            return NULL;
        }
    }
    if (kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

#define TOOL_CALL(id, name)                                                                        \
    "{\"jsonrpc\":\"2.0\",\"id\":" id ",\"method\":\"tools/call\",\"params\":{\"name\":\"" name    \
    "\",\"arguments\":{}," META "}}"

typedef struct req_builder {
    kamak_header h[12];
    size_t n;
    kamak_http_request req;
} req_builder;

static void rb_init(req_builder *b, const char *method, const char *body)
{
    memset(b, 0, sizeof *b);
    kamak_http_request r = KAMAK_HTTP_REQUEST_INIT;
    r.method = kamak_str_from_cstr(method);
    r.body = kamak_str_from_cstr(body);
    b->req = r;
}

static void rb_hdr(req_builder *b, const char *name, const char *value)
{
    b->h[b->n].name = kamak_str_from_cstr(name);
    b->h[b->n].value = kamak_str_from_cstr(value);
    b->n++;
    b->req.headers = b->h;
    b->req.header_count = b->n;
}

/* A well-formed MCP POST for `method` (and Mcp-Name `name`, if any). */
static void rb_mcp(req_builder *b, const char *body, const char *method, const char *name)
{
    rb_init(b, "POST", body);
    rb_hdr(b, "Host", "localhost:3001");
    rb_hdr(b, "Content-Type", "application/json; charset=utf-8");
    rb_hdr(b, "Accept", "application/json, text/event-stream");
    rb_hdr(b, "MCP-Protocol-Version", "2026-07-28");
    rb_hdr(b, "Mcp-Method", method);
    if (name != NULL) {
        rb_hdr(b, "Mcp-Name", name);
    }
}

static int handle(kamak_http_endpoint *ep, req_builder *b, resp *r)
{
    kamak_http_responder res = {r_start, r_write, r_end, r};
    kamak_http_exchange *x = NULL;
    kamak_status st = kamak_http_handle(ep, &b->req, &res, &x);
    if (st == KAMAK_PENDING) {
        kamak_http_exchange_close(x);
    }
    return st == KAMAK_OK || st == KAMAK_PENDING ? r->status : -1;
}

/* ---- Adapter ---------------------------------------------------------------- */

/* A heap copy of the first `n` bytes of *src with struct_size set to `n`, as a
 * caller built against an older header passes it: under ASan, any read past
 * `n` fails the test. */
static void *short_copy(const void *src, size_t n)
{
    void *p = malloc(n);
    if (p != NULL) {
        memcpy(p, src, n);
        uint32_t size = (uint32_t)n;
        memcpy(p, &size, sizeof size);
    }
    return p;
}

UTEST(http_adapter, reads_only_the_callers_struct_size)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    req_builder b;
    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    kamak_http_request *req = short_copy(&b.req, offsetof(kamak_http_request, principal));
    ASSERT_TRUE(req != NULL);
    resp r;
    resp_init(&r);
    kamak_http_responder res = {r_start, r_write, r_end, &r};
    kamak_http_exchange *x = NULL;
    kamak_status st = kamak_http_handle(ep, req, &res, &x);
    EXPECT_TRUE(st == KAMAK_OK || st == KAMAK_PENDING);
    if (st == KAMAK_PENDING) {
        kamak_http_exchange_close(x);
    }
    EXPECT_EQ(200, r.status);
    free(req);

    /* Structs from a newer libkamak are refused as such. */
    b.req.struct_size = (uint32_t)(sizeof b.req + 8);
    resp_init(&r);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_handle(ep, &b.req, &res, &x));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_endpoint_metadata(ep, &b.req, &res));
    EXPECT_EQ(0, r.status);
    kamak_http_endpoint_destroy(ep);
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    o.struct_size = (uint32_t)(sizeof o + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_endpoint_create(srv, &o, &ep));
    kamak_auth_resource_options a = KAMAK_AUTH_RESOURCE_OPTIONS_INIT;
    a.struct_size = (uint32_t)(sizeof a + 8);
    o.struct_size = (uint32_t)sizeof o;
    o.auth = &a;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_endpoint_create(srv, &o, &ep));
    EXPECT_TRUE(ep == NULL);
    kamak_http_server_options so = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    so.struct_size = (uint32_t)(sizeof so + 8);
    kamak_http_server *hs = NULL;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_server_create(srv, &so, &hs));
    EXPECT_TRUE(hs == NULL);
    kamak_server_destroy(srv);
}

UTEST(http_adapter, transport_rules)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    req_builder b;
    resp r;

    rb_init(&b, "GET", "");
    rb_hdr(&b, "Host", "localhost");
    resp_init(&r);
    EXPECT_EQ(405, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.headers, "Allow: GET, POST, DELETE") != NULL); /* sessions on */
    EXPECT_EQ(1, r.ended);

    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    b.h[0].value = KAMAK_STR("attacker.example");
    resp_init(&r);
    EXPECT_EQ(403, handle(ep, &b, &r));

    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    rb_hdr(&b, "Origin", "https://attacker.example");
    resp_init(&r);
    EXPECT_EQ(403, handle(ep, &b, &r));

    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    rb_hdr(&b, "Origin", "http://127.0.0.1:5173");
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));

    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    b.h[1].value = KAMAK_STR("text/plain");
    resp_init(&r);
    EXPECT_EQ(415, handle(ep, &b, &r));

    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    b.h[2].value = KAMAK_STR("application/json");
    resp_init(&r);
    EXPECT_EQ(406, handle(ep, &b, &r));

    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    b.h[2].value = KAMAK_STR("*/*");
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));

    kamak_http_endpoint_destroy(ep);
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    o.max_body_bytes = 16;
    static const kamak_str hosts[] = {KAMAK_STR_INIT("mcp.example.com")};
    o.allowed_hosts = hosts;
    o.allowed_host_count = 1;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    b.h[0].value = KAMAK_STR("mcp.example.com:443");
    resp_init(&r);
    EXPECT_EQ(413, handle(ep, &b, &r));
    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    resp_init(&r);
    EXPECT_EQ(403, handle(ep, &b, &r)); /* localhost is no longer allowed */
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_adapter, json_sse_202_400_404)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    req_builder b;
    resp r;

    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.headers, "Content-Type: application/json") != NULL);
    EXPECT_EQ(r.len, r.body_len);
    EXPECT_TRUE(strstr(r.body, "\"text\":\"ok\"") != NULL);

    rb_mcp(&b,
           "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":"
           "\"progress\",\"arguments\":{},\"_meta\":{\"progressToken\":\"p\","
           "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
           "\"io.modelcontextprotocol/clientCapabilities\":{}}}}",
           "tools/call", "progress");
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.headers, "Content-Type: text/event-stream") != NULL);
    EXPECT_TRUE(strstr(r.headers, "X-Accel-Buffering: no") != NULL);
    EXPECT_EQ(KAMAK_HTTP_STREAM, r.body_len);
    EXPECT_TRUE(strncmp(r.body, "event: message\ndata: {", 22) == 0);
    EXPECT_TRUE(strstr(r.body, "notifications/progress") != NULL);
    EXPECT_TRUE(strstr(r.body, "\"text\":\"done\"}") != NULL);
    EXPECT_EQ(1, r.ended);

    rb_mcp(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/whatever\"}",
           "notifications/whatever", NULL);
    resp_init(&r);
    EXPECT_EQ(202, handle(ep, &b, &r));
    EXPECT_EQ((size_t)0, r.len);

    rb_mcp(&b, TOOL_CALL("3", "text"), "tools/call", "other");
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.body, "-32020") != NULL);

    rb_mcp(&b, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"nope\",\"params\":{" META "}}", "nope",
           NULL);
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r));

    rb_mcp(&b, "{not json", "tools/call", NULL);
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.body, "-32700") != NULL);
    EXPECT_EQ((size_t)0, kamak_http_endpoint_open_count(ep));
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

/* ---- Legacy sessions (2025-11-25) -------------------------------------------- */

#define INIT_BODY                                                                                  \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":"     \
    "\"2025-11-25\",\"capabilities\":{},\"clientInfo\":{\"name\":\"c\",\"version\":\"1\"}}}"

/* A legacy POST: no Mcp-Method; the session (if any) and its version. */
static void rb_legacy(req_builder *b, const char *body, const char *sid)
{
    rb_init(b, "POST", body);
    rb_hdr(b, "Host", "localhost:3001");
    rb_hdr(b, "Content-Type", "application/json");
    rb_hdr(b, "Accept", "application/json, text/event-stream");
    if (sid != NULL) {
        rb_hdr(b, "Mcp-Session-Id", sid);
        rb_hdr(b, "MCP-Protocol-Version", "2025-11-25");
    }
}

/* The Mcp-Session-Id response header into sid (33 bytes); false if absent. */
static bool session_of(const resp *r, char *sid)
{
    const char *h = strstr(r->headers, "Mcp-Session-Id: ");
    if (h == NULL) {
        return false;
    }
    h += 16;
    size_t n = strcspn(h, "\n");
    if (n != 32) {
        return false;
    }
    memcpy(sid, h, 32);
    sid[32] = '\0';
    return true;
}

static bool open_session(kamak_http_endpoint *ep, char *sid)
{
    req_builder b;
    resp r;
    rb_legacy(&b, INIT_BODY, NULL);
    resp_init(&r);
    if (handle(ep, &b, &r) != 200 || !session_of(&r, sid)) {
        return false;
    }
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", sid);
    resp_init(&r);
    return handle(ep, &b, &r) == 202;
}

#define INIT_BATCHES                                                                               \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":"     \
    "\"2025-03-26\",\"capabilities\":{},\"clientInfo\":{\"name\":\"c\",\"version\":\"1\"}}}"
#define LEGACY_CALL(id, name)                                                                      \
    "{\"jsonrpc\":\"2.0\",\"id\":" id ",\"method\":\"tools/call\",\"params\":{\"name\":\"" name    \
    "\",\"_meta\":{\"progressToken\":\"p\"}}}"

/* Appends text to buf, a string of *len bytes; false if it does not fit. */
static bool append(char *buf, size_t cap, size_t *len, const char *text)
{
    size_t n = strlen(text);
    if (n >= cap - *len) {
        return false;
    }
    memcpy(buf + *len, text, n + 1);
    *len += n;
    return true;
}

/* A POST of 2025-03-26, which has no MCP-Protocol-Version header. */
static int post_0326(kamak_http_endpoint *ep, const char *body, const char *sid, const char *authz,
                     resp *r)
{
    req_builder b;
    rb_legacy(&b, body, NULL);
    if (sid != NULL) {
        rb_hdr(&b, "Mcp-Session-Id", sid);
    }
    if (authz != NULL) {
        rb_hdr(&b, "Authorization", authz);
    }
    resp_init(r);
    return handle(ep, &b, r);
}

UTEST(http_adapter, batches)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    static const char pings[] = "[{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"},"
                                "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"ping\"}]";
    resp r;
    char sid[33];
    /* initialize must not be in one, and no session starts. */
    EXPECT_EQ(400, post_0326(ep, "[" INIT_BATCHES "]", NULL, NULL, &r));
    EXPECT_EQ((size_t)0, kamak_http_endpoint_session_count(ep));
    ASSERT_EQ(200, post_0326(ep, INIT_BATCHES, NULL, NULL, &r));
    ASSERT_TRUE(session_of(&r, sid));
    EXPECT_EQ(202, post_0326(ep,
                             "[{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"},"
                             "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/whatever\"}]",
                             sid, NULL, &r));
    EXPECT_EQ((size_t)0, r.len);
    EXPECT_EQ(200, post_0326(ep, pings, sid, NULL, &r));
    EXPECT_TRUE(strstr(r.headers, "Content-Type: application/json") != NULL);
    EXPECT_STREQ("[{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{}},"
                 "{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{}}]",
                 r.body);
    EXPECT_EQ(1, r.ended);
    /* Errors travel as HTTP 200, unless the batch itself is refused. */
    EXPECT_EQ(200, post_0326(ep, "[{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"nope\"},5]", sid,
                             NULL, &r));
    EXPECT_TRUE(strstr(r.body, "-32601") != NULL);
    EXPECT_EQ(400, post_0326(ep, "[]", sid, NULL, &r));
    /* With progress, a stream whose last event is the array. */
    EXPECT_EQ(200, post_0326(ep, "[" LEGACY_CALL("5", "progress") "," LEGACY_CALL("6", "text") "]",
                             sid, NULL, &r));
    EXPECT_TRUE(strstr(r.headers, "Content-Type: text/event-stream") != NULL);
    EXPECT_TRUE(strncmp(r.body, "event: message\ndata: {", 22) == 0);
    EXPECT_TRUE(strstr(r.body, "event: message\ndata: [{\"jsonrpc\":\"2.0\",\"id\":5,") != NULL);
    EXPECT_EQ(1, r.ended);
    req_builder b;
    rb_legacy(&b, pings, sid); /* MCP-Protocol-Version: 2025-11-25 */
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.body, "does not match the session") != NULL);
    EXPECT_TRUE(r.body[0] == '{');

    /* Another revision refuses them. */
    ASSERT_TRUE(open_session(ep, sid));
    rb_legacy(&b, pings, sid);
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.body, "batch requests are not supported") != NULL);
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_adapter, legacy_sessions)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    req_builder b;
    resp r;

    /* initialize opens a session and names it; failures open none. */
    rb_legacy(&b,
              "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
              "\"protocolVersion\":\"2025-11-25\"}}",
              NULL);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.body, "-32602") != NULL);
    EXPECT_TRUE(strstr(r.headers, "Mcp-Session-Id") == NULL);
    EXPECT_EQ((size_t)0, kamak_http_endpoint_session_count(ep));
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));
    EXPECT_EQ((size_t)1, kamak_http_endpoint_session_count(ep));

    /* Requests of the session: legacy results, errors with HTTP 200. */
    rb_legacy(&b,
              "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":"
              "\"text\",\"arguments\":{}}}",
              sid);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.body, "\"text\":\"ok\"") != NULL);
    EXPECT_TRUE(strstr(r.body, "resultType") == NULL);
    EXPECT_TRUE(strstr(r.headers, "Mcp-Session-Id") == NULL); /* named once */
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"nope\"}", sid);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.body, "-32601") != NULL);
    /* A mismatched MCP-Protocol-Version: 400. */
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"ping\"}", sid);
    b.h[4].value = KAMAK_STR("2025-06-18");
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    /* An unknown session: 404. */
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"ping\"}",
              "0123456789abcdef0123456789abcdef");
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r));
    /* Without a session, a legacy request is a malformed stateless one; no session stays. */
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"ping\"}", NULL);
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    EXPECT_EQ((size_t)1, kamak_http_endpoint_session_count(ep));

    /* GET: needs a session; one stream per session; it carries list_changed. */
    rb_init(&b, "GET", "");
    rb_hdr(&b, "Host", "localhost");
    rb_hdr(&b, "Accept", "text/event-stream");
    resp_init(&r);
    EXPECT_EQ(405, handle(ep, &b, &r));
    rb_hdr(&b, "Mcp-Session-Id", sid);
    rb_hdr(&b, "MCP-Protocol-Version", "2025-11-25");
    resp stream;
    resp_init(&stream);
    kamak_http_responder res = {r_start, r_write, r_end, &stream};
    kamak_http_exchange *gx = NULL;
    ASSERT_EQ(KAMAK_PENDING, kamak_http_handle(ep, &b.req, &res, &gx));
    EXPECT_EQ(200, stream.status);
    EXPECT_TRUE(strstr(stream.headers, "text/event-stream") != NULL);
    resp_init(&r);
    EXPECT_EQ(409, handle(ep, &b, &r));
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("late");
    t.fn = h_text;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    kamak__mutex_lock(&stream.mu);
    EXPECT_TRUE(strstr(stream.body, "notifications/tools/list_changed") != NULL);
    kamak__mutex_unlock(&stream.mu);
    /* DELETE ends the session and its stream; the id is then unknown. */
    rb_init(&b, "DELETE", "");
    rb_hdr(&b, "Host", "localhost");
    rb_hdr(&b, "Mcp-Session-Id", sid);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    EXPECT_EQ((size_t)0, kamak_http_endpoint_session_count(ep));
    EXPECT_EQ(1, stream.ended);
    kamak_http_exchange_close(gx);
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r));
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"ping\"}", sid);
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r));
    kamak_http_endpoint_destroy(ep);

    /* Full: the least recently used idle session makes room; idle ones expire. */
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    o.max_sessions = 2;
    o.session_idle_timeout_ms = 30;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    char a[33];
    char c[33];
    char d[33];
    ASSERT_TRUE(open_session(ep, a));
    ASSERT_TRUE(open_session(ep, c));
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"ping\"}", a);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r)); /* a is now the most recent */
    ASSERT_TRUE(open_session(ep, d));
    EXPECT_EQ((size_t)2, kamak_http_endpoint_session_count(ep));
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"ping\"}", c);
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r)); /* c was evicted */
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"ping\"}", a);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    for (int i = 0; i < 100 && kamak_http_endpoint_session_count(ep) != 0; i++) {
        kamak__mutex m;
        kamak__cond cv;
        kamak__mutex_init(&m);
        kamak__cond_init(&cv);
        kamak__mutex_lock(&m);
        kamak__cond_timedwait(&cv, &m, 10);
        kamak__mutex_unlock(&m);
        kamak__cond_dispose(&cv);
        kamak__mutex_dispose(&m);
        kamak_http_endpoint_keepalive(ep);
    }
    EXPECT_EQ((size_t)0, kamak_http_endpoint_session_count(ep));
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_adapter, transport_errors_have_no_id)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    req_builder b;
    resp r;
    rb_init(&b, "GET", "");
    rb_hdr(&b, "Host", "localhost");
    rb_hdr(&b, "Mcp-Session-Id", "0123456789abcdef0123456789abcdef");
    resp_init(&r);
    EXPECT_EQ(406, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.body, "{\"jsonrpc\":\"2.0\",\"error\":{") == r.body);
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}",
              "0123456789abcdef0123456789abcdef");
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.body, "\"error\":{") != NULL);
    EXPECT_TRUE(strstr(r.body, "\"id\"") == NULL);
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

/* A GET or DELETE of session sid with the given MCP-Protocol-Version headers. */
static void rb_session(req_builder *b, const char *method, const char *sid, const char *v1,
                       const char *v2)
{
    rb_init(b, method, "");
    rb_hdr(b, "Host", "localhost");
    rb_hdr(b, "Accept", "text/event-stream");
    rb_hdr(b, "Mcp-Session-Id", sid);
    if (v1 != NULL) {
        rb_hdr(b, "MCP-Protocol-Version", v1);
    }
    if (v2 != NULL) {
        rb_hdr(b, "mcp-protocol-version", v2);
    }
}

UTEST(http_adapter, get_and_delete_check_the_protocol_version)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));
    req_builder b;
    resp r;

    /* Another revision, or the header twice: 400, and the session stays. */
    rb_session(&b, "GET", sid, "2025-06-18", NULL);
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.body, "MCP-Protocol-Version") != NULL);
    rb_session(&b, "GET", sid, "2025-11-25", "2025-11-25");
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    rb_session(&b, "DELETE", sid, "2025-06-18", NULL);
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    rb_session(&b, "DELETE", sid, "2025-11-25", "2025-11-25");
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    EXPECT_EQ((size_t)1, kamak_http_endpoint_session_count(ep));

    /* The session's revision (surrounding whitespace aside), or none: accepted. */
    rb_session(&b, "GET", sid, " 2025-11-25\t", NULL);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    rb_session(&b, "GET", sid, NULL, NULL);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    rb_session(&b, "DELETE", sid, "2025-11-25", NULL);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    EXPECT_EQ((size_t)0, kamak_http_endpoint_session_count(ep));
    EXPECT_EQ((size_t)0, kamak_http_endpoint_open_count(ep));
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

typedef struct race_ctx {
    kamak_http_endpoint *ep;
    char sid[33];
    atomic_int ready;
    atomic_int go;
    bool end_all; /* end_subscriptions instead of DELETE */
} race_ctx;

static void race_wait(race_ctx *c)
{
    atomic_fetch_add(&c->ready, 1);
    while (atomic_load(&c->go) == 0) {
    }
}

static void race_get(void *arg)
{
    race_ctx *c = arg;
    req_builder b;
    rb_session(&b, "GET", c->sid, NULL, NULL);
    resp r;
    resp_init(&r);
    kamak_http_responder res = {r_start, r_write, r_end, &r};
    kamak_http_exchange *x = NULL;
    race_wait(c);
    if (kamak_http_handle(c->ep, &b.req, &res, &x) == KAMAK_PENDING) {
        kamak_http_exchange_close(x);
    }
}

static void race_end(void *arg)
{
    race_ctx *c = arg;
    req_builder b;
    rb_session(&b, "DELETE", c->sid, NULL, NULL);
    resp r;
    resp_init(&r);
    race_wait(c);
    if (c->end_all) {
        kamak_http_endpoint_end_subscriptions(c->ep);
    } else {
        (void)handle(c->ep, &b, &r);
    }
}

/* A stream being opened while DELETE or shutdown ends it must not stay listed. */
UTEST(http_adapter, get_racing_delete_leaves_no_stale_stream)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    race_ctx c;
    memset(&c, 0, sizeof c);
    /* Without stream resumption, then with it: a left stream then waits for a resume. */
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    for (int pass = 0; pass < 2; pass++) {
        o.sse_replay_bytes = pass == 0 ? 0 : 65536;
        ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &c.ep));
        uint64_t until = kamak__mono_ms() + 1000;
        for (int i = 0; i < 20000 && kamak__mono_ms() < until; i++) {
            ASSERT_TRUE(open_session(c.ep, c.sid));
            c.end_all = (i & 1) != 0;
            atomic_store(&c.ready, 0);
            atomic_store(&c.go, 0);
            kamak__thread g;
            kamak__thread d;
            ASSERT_EQ(KAMAK_OK, kamak__thread_create(&g, race_get, &c));
            ASSERT_EQ(KAMAK_OK, kamak__thread_create(&d, race_end, &c));
            while (atomic_load(&c.ready) != 2) {
            }
            atomic_store(&c.go, 1);
            kamak__thread_join(&g);
            kamak__thread_join(&d);
            if (c.end_all) {
                req_builder b;
                resp r;
                rb_session(&b, "DELETE", c.sid, NULL, NULL);
                resp_init(&r);
                EXPECT_EQ(200, handle(c.ep, &b, &r));
            }
            kamak_http_endpoint_keepalive(c.ep); /* walks the open list */
            ASSERT_EQ((size_t)0, kamak_http_endpoint_open_count(c.ep));
        }
        kamak_http_endpoint_destroy(c.ep);
    }
    kamak_server_destroy(srv);
}

UTEST(http_adapter, disconnect_cancels_and_streams_keep_alive)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak__mutex_init(&g_def.mu);
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    req_builder b;
    resp r;
    resp_init(&r);
    kamak_http_responder res = {r_start, r_write, r_end, &r};

    /* A deferred call; the client goes away before it completes. */
    rb_mcp(&b, TOOL_CALL("1", "defer"), "tools/call", "defer");
    kamak_http_exchange *x = NULL;
    ASSERT_EQ(KAMAK_PENDING, kamak_http_handle(ep, &b.req, &res, &x));
    ASSERT_TRUE(x != NULL);
    EXPECT_EQ((size_t)1, kamak_http_endpoint_open_count(ep));
    kamak_http_exchange_close(x);
    ASSERT_TRUE(g_def.call != NULL);
    EXPECT_TRUE(kamak_call_is_cancelled(g_def.call));
    kamak_call_complete(g_def.call, KAMAK_OK);
    g_def.call = NULL;
    EXPECT_EQ(0, r.status); /* nothing reached the gone client */
    EXPECT_EQ(0, r.ended);
    EXPECT_EQ((size_t)0, kamak_http_endpoint_open_count(ep));

    /* A subscription: keep-alive comments, then a graceful end. */
    resp_init(&r);
    rb_mcp(&b,
           "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"subscriptions/listen\",\"params\":{" META
           ",\"notifications\":{\"toolsListChanged\":true}}}",
           "subscriptions/listen", NULL);
    ASSERT_EQ(KAMAK_PENDING, kamak_http_handle(ep, &b.req, &res, &x));
    EXPECT_EQ(200, r.status);
    EXPECT_TRUE(strstr(r.body, "notifications/subscriptions/acknowledged") != NULL);
    kamak_http_endpoint_keepalive(ep);
    EXPECT_TRUE(strstr(r.body, "\n\n: keepalive\n\n") != NULL);
    kamak_http_endpoint_end_subscriptions(ep);
    EXPECT_TRUE(strstr(r.body, "\"id\":9,\"result\":{\"resultType\":\"complete\"") != NULL);
    EXPECT_EQ(1, r.ended);
    kamak_http_exchange_close(x);
    EXPECT_EQ((size_t)0, kamak_server_subscription_count(srv));
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

/* ---- Stream resumption ------------------------------------------------------- */

static kamak_http_endpoint *replay_endpoint(kamak_server *srv, size_t bytes, uint32_t timeout_ms)
{
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    o.sse_replay_bytes = bytes;
    o.sse_replay_timeout_ms = timeout_ms;
    kamak_http_endpoint *ep = NULL;
    return kamak_http_endpoint_create(srv, &o, &ep) == KAMAK_OK ? ep : NULL;
}

/* Starts the deferred tool in the session, with a progress token; the call is in g_def. */
static kamak_http_exchange *start_deferred(kamak_http_endpoint *ep, const char *sid, resp *r)
{
    req_builder b;
    rb_legacy(&b, LEGACY_CALL("7", "defer"), sid);
    resp_init(r);
    kamak_http_responder res = {r_start, r_write, r_end, r};
    kamak_http_exchange *x = NULL;
    kamak__mutex_lock(&g_def.mu);
    g_def.call = NULL;
    kamak__mutex_unlock(&g_def.mu);
    return kamak_http_handle(ep, &b.req, &res, &x) == KAMAK_PENDING ? x : NULL;
}

/* The stream number of the first event id in body, or 0. */
static unsigned long long stream_of(const char *body)
{
    const char *p = strstr(body, "id: ");
    return p != NULL ? strtoull(p + 4, NULL, 10) : 0;
}

/* GET with Last-Event-ID "<stream>-<seq>"; the exchange if the stream goes on. */
static int resume(kamak_http_endpoint *ep, const char *sid, const char *last_id, resp *r,
                  kamak_http_exchange **out)
{
    req_builder b;
    rb_session(&b, "GET", sid, "2025-11-25", NULL);
    rb_hdr(&b, "Last-Event-ID", last_id);
    resp_init(r);
    kamak_http_responder res = {r_start, r_write, r_end, r};
    *out = NULL;
    kamak_status st = kamak_http_handle(ep, &b.req, &res, out);
    return st == KAMAK_OK || st == KAMAK_PENDING ? r->status : -1;
}

UTEST(http_adapter, a_resumed_stream_replays_and_carries_on)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak__mutex_init(&g_def.mu);
    kamak_http_endpoint *ep = replay_endpoint(srv, 65536, 0);
    ASSERT_TRUE(ep != NULL);
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));

    resp r;
    kamak_http_exchange *x = start_deferred(ep, sid, &r);
    ASSERT_TRUE(x != NULL);
    ASSERT_TRUE(g_def.call != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_call_progress(g_def.call, 1, 3, KAMAK_STR("one")));
    EXPECT_EQ(200, r.status);
    unsigned long long no = stream_of(r.body);
    ASSERT_TRUE(no != 0);
    char id[64];
    (void)snprintf(id, sizeof id, "id: %llu-1\nevent: message\ndata: ", no);
    EXPECT_TRUE(strstr(r.body, id) != NULL);

    /* The client goes away: the call goes on, and what it sends meanwhile is kept. */
    kamak_http_exchange_close(x);
    EXPECT_FALSE(kamak_call_is_cancelled(g_def.call));
    ASSERT_EQ(KAMAK_OK, kamak_call_progress(g_def.call, 2, 3, KAMAK_STR("two")));
    EXPECT_TRUE(strstr(r.body, "two") == NULL);
    EXPECT_EQ(0, r.ended);
    kamak_http_endpoint_keepalive(ep); /* no keep-alive for the gone connection */
    EXPECT_TRUE(strstr(r.body, "keepalive") == NULL);

    /* Ids that do not resume: malformed, an unknown stream, a future event, another session. */
    resp g;
    kamak_http_exchange *y = NULL;
    static const char *const bad[] = {"x",    "1",     "-1",      "1-",
                                      "01-1", "1-1-1", "99999-1", "18446744073709551616-1"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        EXPECT_EQ(400, resume(ep, sid, bad[i], &g, &y));
        EXPECT_TRUE(y == NULL);
    }
    char last[64];
    (void)snprintf(last, sizeof last, "%llu-9", no);
    EXPECT_EQ(400, resume(ep, sid, last, &g, &y));
    char other[33];
    ASSERT_TRUE(open_session(ep, other));
    (void)snprintf(last, sizeof last, "%llu-1", no);
    EXPECT_EQ(400, resume(ep, other, last, &g, &y));
    EXPECT_EQ(404, resume(ep, "0123456789abcdef0123456789abcdef", last, &g, &y));

    /* Resumed after the first event: the second is replayed, and the stream goes on. */
    EXPECT_EQ(200, resume(ep, sid, last, &g, &y));
    ASSERT_TRUE(y != NULL);
    EXPECT_TRUE(strstr(g.headers, "text/event-stream") != NULL);
    EXPECT_TRUE(strstr(g.body, "one") == NULL);
    (void)snprintf(id, sizeof id, "id: %llu-2\n", no);
    EXPECT_TRUE(strstr(g.body, id) != NULL);
    EXPECT_TRUE(strstr(g.body, "two") != NULL);
    EXPECT_EQ(0, g.ended);
    kamak_http_endpoint_keepalive(ep);
    EXPECT_TRUE(strstr(g.body, ": keepalive") != NULL);

    /* A second resume while the first still carries the stream: the first ends. */
    resp g2;
    kamak_http_exchange *y2 = NULL;
    (void)snprintf(last, sizeof last, "%llu-2", no);
    EXPECT_EQ(200, resume(ep, sid, last, &g2, &y2));
    ASSERT_TRUE(y2 != NULL);
    EXPECT_EQ(1, g.ended);
    EXPECT_TRUE(strstr(g2.body, "data:") == NULL); /* nothing after event 2 yet */
    kamak_http_exchange_close(y);

    /* The response arrives on the resumed stream, which then ends. */
    ASSERT_EQ(KAMAK_OK, kamak_call_add_text(g_def.call, KAMAK_STR("finished")));
    kamak_call_complete(g_def.call, KAMAK_OK);
    g_def.call = NULL;
    (void)snprintf(id, sizeof id, "id: %llu-3\n", no);
    EXPECT_TRUE(strstr(g2.body, id) != NULL);
    EXPECT_TRUE(strstr(g2.body, "finished") != NULL);
    EXPECT_EQ(1, g2.ended);
    EXPECT_TRUE(strstr(r.body, "finished") == NULL);
    kamak_http_exchange_close(y2);

    /* Delivered: nothing left to resume. */
    EXPECT_EQ(400, resume(ep, sid, last, &g, &y));
    EXPECT_EQ((size_t)0, kamak_http_endpoint_open_count(ep));
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_adapter, a_response_stored_while_away_is_replayed_whole)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak__mutex_init(&g_def.mu);
    kamak_http_endpoint *ep = replay_endpoint(srv, 65536, 0);
    ASSERT_TRUE(ep != NULL);
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));
    resp r;
    kamak_http_exchange *x = start_deferred(ep, sid, &r);
    ASSERT_TRUE(x != NULL && g_def.call != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_call_progress(g_def.call, 1, 2, KAMAK_STR("one")));
    unsigned long long no = stream_of(r.body);
    kamak_http_exchange_close(x);
    ASSERT_EQ(KAMAK_OK, kamak_call_add_text(g_def.call, KAMAK_STR("finished")));
    kamak_call_complete(g_def.call, KAMAK_OK);
    g_def.call = NULL;
    EXPECT_EQ(0, r.ended);

    /* The whole rest at once, and the response ends: no exchange to keep. */
    resp g;
    kamak_http_exchange *y = NULL;
    char last[64];
    (void)snprintf(last, sizeof last, "%llu-1", no);
    EXPECT_EQ(200, resume(ep, sid, last, &g, &y));
    EXPECT_TRUE(y == NULL);
    EXPECT_TRUE(strstr(g.body, "finished") != NULL);
    EXPECT_TRUE(strstr(g.body, "one") == NULL);
    EXPECT_EQ(1, g.ended);
    EXPECT_EQ(400, resume(ep, sid, last, &g, &y));

    /* Another one never resumed: destroying the endpoint releases it. */
    x = start_deferred(ep, sid, &r);
    ASSERT_TRUE(x != NULL && g_def.call != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_call_progress(g_def.call, 1, 2, KAMAK_STR("one")));
    kamak_http_exchange_close(x);
    kamak_call_complete(g_def.call, KAMAK_OK);
    g_def.call = NULL;
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_adapter, an_unresumed_stream_expires_and_old_events_are_dropped)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak__mutex_init(&g_def.mu);
    /* Room for about one event. */
    kamak_http_endpoint *ep = replay_endpoint(srv, 1, 20);
    ASSERT_TRUE(ep != NULL);
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));
    resp r;
    kamak_http_exchange *x = start_deferred(ep, sid, &r);
    ASSERT_TRUE(x != NULL && g_def.call != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_call_progress(g_def.call, 1, 3, KAMAK_STR("one")));
    ASSERT_EQ(KAMAK_OK, kamak_call_progress(g_def.call, 2, 3, KAMAK_STR("two")));
    unsigned long long no = stream_of(r.body);
    kamak_http_exchange_close(x);
    ASSERT_EQ(KAMAK_OK, kamak_call_progress(g_def.call, 3, 3, KAMAK_STR("three")));

    /* Event 2 was dropped for event 3: a resume after event 1 would miss it. */
    resp g;
    kamak_http_exchange *y = NULL;
    char last[64];
    (void)snprintf(last, sizeof last, "%llu-1", no);
    EXPECT_EQ(400, resume(ep, sid, last, &g, &y));
    (void)snprintf(last, sizeof last, "%llu-2", no);
    EXPECT_EQ(200, resume(ep, sid, last, &g, &y));
    ASSERT_TRUE(y != NULL);
    EXPECT_TRUE(strstr(g.body, "three") != NULL);
    kamak_http_exchange_close(y);

    /* Not resumed in time: the call is cancelled. */
    EXPECT_FALSE(kamak_call_is_cancelled(g_def.call));
    tsleep_ms(40);
    kamak_http_endpoint_keepalive(ep);
    EXPECT_TRUE(kamak_call_is_cancelled(g_def.call));
    EXPECT_EQ(400, resume(ep, sid, last, &g, &y));
    kamak_call_complete(g_def.call, KAMAK_OK);
    g_def.call = NULL;
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

/* Sends progress from another thread while the test resumes and leaves the stream. */
static void send_steps(void *arg)
{
    kamak_call *call = arg;
    kamak_status st = KAMAK_OK;
    for (int i = 0; i < 200 && st == KAMAK_OK; i++) {
        st = kamak_call_progress(call, i, 200, KAMAK_STR("step"));
    }
    if (st == KAMAK_OK) {
        st = kamak_call_add_text(call, KAMAK_STR("finished"));
    }
    kamak_call_complete(call, st);
}

UTEST(http_adapter, resumes_race_a_call_sending_from_another_thread)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak__mutex_init(&g_def.mu);
    kamak_http_endpoint *ep = replay_endpoint(srv, (size_t)1 << 20, 0);
    ASSERT_TRUE(ep != NULL);
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));
    for (int round = 0; round < 20; round++) {
        resp r;
        kamak_http_exchange *x = start_deferred(ep, sid, &r);
        ASSERT_TRUE(x != NULL && g_def.call != NULL);
        kamak_call *call = g_def.call;
        g_def.call = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_call_progress(call, 0, 200, KAMAK_STR("start")));
        unsigned long long no = stream_of(r.body);
        char last[64];
        (void)snprintf(last, sizeof last, "%llu-1", no);
        kamak__thread th;
        ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, send_steps, call));
        /* Leave and resume until the response has come through. */
        kamak_http_exchange_close(x);
        bool finished = false;
        resp *g = malloc(sizeof *g);
        ASSERT_TRUE(g != NULL);
        for (int i = 0; i < 100000 && !finished; i++) {
            kamak_http_exchange *y = NULL;
            int status = resume(ep, sid, last, g, &y);
            kamak__mutex_lock(&g->mu);
            finished = strstr(g->body, "finished") != NULL;
            kamak__mutex_unlock(&g->mu);
            kamak_http_exchange_close(y);
            if (status == 400) {
                break; /* delivered to the previous resume */
            }
            EXPECT_EQ(200, status);
        }
        kamak__thread_join(&th);
        free(g);
        kamak_http_endpoint_keepalive(ep);
    }
    EXPECT_EQ((size_t)0, kamak_http_endpoint_open_count(ep));
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_adapter, without_replay_a_last_event_id_opens_the_session_stream)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak__mutex_init(&g_def.mu);
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));
    resp r;
    kamak_http_exchange *x = start_deferred(ep, sid, &r);
    ASSERT_TRUE(x != NULL && g_def.call != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_call_progress(g_def.call, 1, 2, KAMAK_STR("one")));
    EXPECT_TRUE(strstr(r.body, "id:") == NULL); /* events carry no id */
    kamak_http_exchange_close(x);
    EXPECT_TRUE(kamak_call_is_cancelled(g_def.call));
    kamak_call_complete(g_def.call, KAMAK_OK);
    g_def.call = NULL;
    resp g;
    kamak_http_exchange *y = NULL;
    EXPECT_EQ(200, resume(ep, sid, "1-1", &g, &y));
    ASSERT_TRUE(y != NULL);
    kamak_http_exchange_close(y);
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

/* ---- Resumption of the session's own stream -------------------------------------- */

/* Adds or removes the tool "late": a tools/list_changed for every session. */
static bool toggle_tool(kamak_server *srv)
{
    if (kamak_server_remove_tool(srv, KAMAK_STR("late")) == KAMAK_OK) {
        return true;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("late");
    t.fn = h_text;
    return kamak_server_add_tool(srv, &t) == KAMAK_OK;
}

/* Opens the session's stream with a plain GET: the exchange, or NULL (the status is in r). */
static kamak_http_exchange *open_stream(kamak_http_endpoint *ep, const char *sid, resp *r)
{
    req_builder b;
    rb_session(&b, "GET", sid, "2025-11-25", NULL);
    resp_init(r);
    kamak_http_responder res = {r_start, r_write, r_end, r};
    kamak_http_exchange *x = NULL;
    return kamak_http_handle(ep, &b.req, &res, &x) == KAMAK_PENDING ? x : NULL;
}

/* How many times text occurs in the body of r. */
static int count_in(resp *r, const char *text)
{
    int n = 0;
    kamak__mutex_lock(&r->mu);
    for (const char *p = strstr(r->body, text); p != NULL; p = strstr(p + 1, text)) {
        n++;
    }
    kamak__mutex_unlock(&r->mu);
    return n;
}

static int delete_session(kamak_http_endpoint *ep, const char *sid)
{
    req_builder b;
    resp r;
    rb_session(&b, "DELETE", sid, "2025-11-25", NULL);
    resp_init(&r);
    return handle(ep, &b, &r);
}

#define LIST_CHANGED "notifications/tools/list_changed"

UTEST(http_adapter, the_session_stream_resumes_from_its_last_event_id)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_endpoint *ep = replay_endpoint(srv, 65536, 0);
    ASSERT_TRUE(ep != NULL);
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));
    resp s;
    kamak_http_exchange *x = open_stream(ep, sid, &s);
    ASSERT_TRUE(x != NULL);
    EXPECT_EQ(200, s.status);
    ASSERT_TRUE(toggle_tool(srv));
    unsigned long long no = stream_of(s.body);
    ASSERT_TRUE(no != 0);
    char id[64];
    (void)snprintf(id, sizeof id, "id: %llu-1\nevent: message\ndata: ", no);
    EXPECT_TRUE(strstr(s.body, id) != NULL);
    EXPECT_EQ(1, count_in(&s, LIST_CHANGED));

    /* The client goes away: what the session sends meanwhile is kept. */
    kamak_http_exchange_close(x);
    ASSERT_TRUE(toggle_tool(srv));
    EXPECT_EQ(1, count_in(&s, LIST_CHANGED));
    kamak_http_endpoint_keepalive(ep);
    EXPECT_EQ(0, count_in(&s, "keepalive"));
    EXPECT_EQ((size_t)1, kamak_http_endpoint_open_count(ep));

    /* Resumed after event 1: event 2 is replayed, and the stream goes on. */
    resp g;
    kamak_http_exchange *y = NULL;
    char last[64];
    (void)snprintf(last, sizeof last, "%llu-1", no);
    EXPECT_EQ(200, resume(ep, sid, last, &g, &y));
    ASSERT_TRUE(y != NULL);
    (void)snprintf(id, sizeof id, "id: %llu-2\n", no);
    EXPECT_TRUE(strstr(g.body, id) != NULL);
    EXPECT_EQ(1, count_in(&g, LIST_CHANGED));
    ASSERT_TRUE(toggle_tool(srv));
    (void)snprintf(id, sizeof id, "id: %llu-3\n", no);
    EXPECT_TRUE(strstr(g.body, id) != NULL);
    kamak_http_endpoint_keepalive(ep);
    EXPECT_EQ(1, count_in(&g, ": keepalive"));

    /* While a resume carries it, a new stream is refused. */
    resp r;
    EXPECT_TRUE(open_stream(ep, sid, &r) == NULL);
    EXPECT_EQ(409, r.status);

    /* A second resume while the first still carries the stream: the first ends. */
    resp g2;
    kamak_http_exchange *y2 = NULL;
    (void)snprintf(last, sizeof last, "%llu-3", no);
    EXPECT_EQ(200, resume(ep, sid, last, &g2, &y2));
    ASSERT_TRUE(y2 != NULL);
    EXPECT_EQ(1, g.ended);
    EXPECT_TRUE(strstr(g2.body, "data:") == NULL);
    kamak_http_exchange_close(y);
    ASSERT_TRUE(toggle_tool(srv));
    (void)snprintf(id, sizeof id, "id: %llu-4\n", no);
    EXPECT_TRUE(strstr(g2.body, id) != NULL);

    /* DELETE ends the session, and with it the resume that carries its stream. */
    EXPECT_EQ(200, delete_session(ep, sid));
    EXPECT_EQ(1, g2.ended);
    kamak_http_exchange_close(y2);
    EXPECT_EQ((size_t)0, kamak_http_endpoint_open_count(ep));
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_adapter, a_left_session_stream_is_replaced_or_expires)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_endpoint *ep = replay_endpoint(srv, 65536, 20);
    ASSERT_TRUE(ep != NULL);
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));

    /* A resume while the first connection still carries the stream: that one ends. */
    resp s;
    kamak_http_exchange *x = open_stream(ep, sid, &s);
    ASSERT_TRUE(x != NULL);
    ASSERT_TRUE(toggle_tool(srv));
    unsigned long long no = stream_of(s.body);
    char last[64];
    (void)snprintf(last, sizeof last, "%llu-1", no);
    resp g;
    kamak_http_exchange *y = NULL;
    EXPECT_EQ(200, resume(ep, sid, last, &g, &y));
    ASSERT_TRUE(y != NULL);
    EXPECT_EQ(1, s.ended);
    kamak_http_exchange_close(x); /* the stream stays: the resume carries it */
    ASSERT_TRUE(toggle_tool(srv));
    EXPECT_EQ(1, count_in(&g, LIST_CHANGED));
    EXPECT_EQ(1, count_in(&s, LIST_CHANGED));
    kamak_http_exchange_close(y);

    /* A plain GET replaces a stream its client left; the old one cannot be resumed. */
    resp s2;
    kamak_http_exchange *x2 = open_stream(ep, sid, &s2);
    ASSERT_TRUE(x2 != NULL);
    EXPECT_EQ(200, s2.status);
    EXPECT_EQ(400, resume(ep, sid, last, &g, &y));
    ASSERT_TRUE(toggle_tool(srv));
    EXPECT_EQ(1, count_in(&s2, LIST_CHANGED));
    unsigned long long no2 = stream_of(s2.body);
    EXPECT_TRUE(no2 != 0 && no2 != no);

    /* Not resumed in time: the stream ends, and so does the session once idle. */
    kamak_http_exchange_close(x2);
    tsleep_ms(40);
    kamak_http_endpoint_keepalive(ep);
    (void)snprintf(last, sizeof last, "%llu-1", no2);
    EXPECT_EQ(400, resume(ep, sid, last, &g, &y));
    EXPECT_EQ((size_t)0, kamak_http_endpoint_open_count(ep));

    /* One left when the endpoint is destroyed is released. */
    x = open_stream(ep, sid, &s);
    ASSERT_TRUE(x != NULL);
    ASSERT_TRUE(toggle_tool(srv));
    kamak_http_exchange_close(x);
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

/* Sends list_changed notifications from another thread. */
static atomic_int g_toggles_done;

static void toggle_many(void *arg)
{
    for (int i = 0; i < 400; i++) {
        if (!toggle_tool(arg)) {
            break;
        }
    }
    atomic_store(&g_toggles_done, 1);
}

UTEST(http_adapter, session_stream_resumes_race_a_sender_on_another_thread)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_endpoint *ep = replay_endpoint(srv, (size_t)1 << 20, 0);
    ASSERT_TRUE(ep != NULL);
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));
    resp *g = malloc(sizeof *g);
    ASSERT_TRUE(g != NULL);
    kamak_http_exchange *x = open_stream(ep, sid, g);
    ASSERT_TRUE(x != NULL);
    ASSERT_TRUE(toggle_tool(srv));
    unsigned long long no = stream_of(g->body);
    char last[64];
    (void)snprintf(last, sizeof last, "%llu-1", no);
    atomic_store(&g_toggles_done, 0);
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, toggle_many, srv));
    /* Leave and resume while the notifications come. */
    kamak_http_exchange_close(x);
    int resumes = 0;
    while (atomic_load(&g_toggles_done) == 0 || resumes == 0) {
        kamak_http_exchange *y = NULL;
        EXPECT_EQ(200, resume(ep, sid, last, g, &y));
        kamak_http_exchange_close(y);
        resumes++;
    }
    kamak__thread_join(&th);
    /* All of them were kept: 401 events, the last after event 400. */
    kamak_http_exchange *y = NULL;
    (void)snprintf(last, sizeof last, "%llu-400", no);
    EXPECT_EQ(200, resume(ep, sid, last, g, &y));
    char id[64];
    (void)snprintf(id, sizeof id, "id: %llu-401\n", no);
    EXPECT_TRUE(strstr(g->body, id) != NULL);
    EXPECT_EQ(1, count_in(g, LIST_CHANGED));
    kamak_http_exchange_close(y);
    free(g);
    EXPECT_EQ(200, delete_session(ep, sid));
    EXPECT_EQ((size_t)0, kamak_http_endpoint_open_count(ep));
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

/* ---- Built-in server over loopback ------------------------------------------ */

#if defined(_WIN32)
typedef SOCKET tsock;
#  define TBAD INVALID_SOCKET
static void tclose(tsock s)
{
    closesocket(s);
}
static bool trecv_timed_out(void)
{
    return WSAGetLastError() == WSAETIMEDOUT;
}
#else
typedef int tsock;
#  define TBAD (-1)
static void tclose(tsock s)
{
    close(s);
}
static bool trecv_timed_out(void)
{
    return errno == EAGAIN; /* EWOULDBLOCK is the same on every system here */
}
#endif

/*
 * A send to a connection the server has closed must fail, not raise SIGPIPE and end the
 * whole test run: MSG_NOSIGNAL on send where it exists (Linux, BSDs), SO_NOSIGPIPE on the
 * socket elsewhere (macOS).
 */
#if defined(MSG_NOSIGNAL)
#  define TSEND_FLAGS MSG_NOSIGNAL
#else
#  define TSEND_FLAGS 0
#endif
static void tnosigpipe(tsock s)
{
#if defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)s;
#endif
}

/* Connects to the server under test. Reads on the socket give up after 30 s. */
static tsock tconnect(uint16_t port)
{
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == TBAD) {
        return TBAD;
    }
    tnosigpipe(s);
#if defined(_WIN32)
    DWORD tv = 30000;
#else
    struct timeval tv = {30, 0};
#endif
    (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        tclose(s);
        return TBAD;
    }
    return s;
}

static bool tsend(tsock s, const char *data)
{
    size_t len = strlen(data);
    while (len != 0) {
        long n = (long)send(s, data, (int)len, TSEND_FLAGS);
        if (n <= 0) {
            return false;
        }
        data += n;
        len -= (size_t)n;
    }
    return true;
}

/*
 * Reads until `until` appears (or EOF/limit). Returns bytes read: 0, with an empty buf, if the
 * server went silent before that, so that the caller's checks fail.
 */
static size_t trecv_until(tsock s, char *buf, size_t cap, const char *until)
{
    size_t len = 0;
    buf[0] = '\0';
    while (len + 1 < cap && (until == NULL || strstr(buf, until) == NULL)) {
        long n = (long)recv(s, buf + len, (int)(cap - 1 - len), 0);
        if (n < 0 && trecv_timed_out()) {
            (void)fprintf(stderr, "no data for 30 s, waiting for %s; got: %s\n",
                          until != NULL ? until : "the end", buf);
            buf[0] = '\0';
            return 0;
        }
        if (n <= 0) {
            break;
        }
        len += (size_t)n;
        buf[len] = '\0';
    }
    return len;
}

static kamak_status g_run_status = KAMAK_ERR_INTERNAL;

static void run_server(void *arg)
{
    g_run_status = kamak_http_server_run(arg);
}

static char g_post[2048];

static const char *post(const char *body, const char *method, const char *name, const char *extra)
{
    char name_hdr[128] = "";
    if (name != NULL) {
        (void)snprintf(name_hdr, sizeof name_hdr, "Mcp-Name: %s\r\n", name);
    }
    (void)snprintf(g_post, sizeof g_post,
                   "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                   "Accept: application/json, text/event-stream\r\n"
                   "MCP-Protocol-Version: 2026-07-28\r\nMcp-Method: %s\r\n%s%s"
                   "Content-Length: %zu\r\n\r\n%s",
                   method, name_hdr, extra, strlen(body), body);
    return g_post;
}

UTEST(http_server, keep_alive_chunked_errors_and_drain)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    o.healthz = true;
    o.workers = 2;
    o.header_timeout_ms = 300;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &o, &hs));
    uint16_t port = kamak_http_server_port(hs);
    ASSERT_NE(0, port);
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));

    static char buf[16384];
    tsock s = tconnect(port);
    ASSERT_TRUE(s != TBAD);
    /* Two pipelined requests on one connection. */
    char two[4096];
    (void)snprintf(two, sizeof two, "%s", post(TOOL_CALL("1", "text"), "tools/call", "text", ""));
    (void)snprintf(two + strlen(two), sizeof two - strlen(two),
                   "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n");
    ASSERT_TRUE(tsend(s, two));
    trecv_until(s, buf, sizeof buf, "ok\n");
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 200 OK\r\n", 17) == 0);
    EXPECT_TRUE(strstr(buf, "\"text\":\"ok\"") != NULL);
    EXPECT_TRUE(strstr(buf, "Content-Type: text/plain") != NULL);

    /* A streamed response uses chunked encoding. */
    ASSERT_TRUE(
        tsend(s, post("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":"
                      "{\"name\":\"progress\",\"arguments\":{},\"_meta\":{\"progressToken\":"
                      "1,\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
                      "\"io.modelcontextprotocol/clientCapabilities\":{}}}}",
                      "tools/call", "progress", "")));
    trecv_until(s, buf, sizeof buf, "\r\n0\r\n\r\n");
    EXPECT_TRUE(strstr(buf, "Transfer-Encoding: chunked") != NULL);
    EXPECT_TRUE(strstr(buf, "notifications/progress") != NULL);
    EXPECT_TRUE(strstr(buf, "\r\n0\r\n\r\n") != NULL);

    /* Unknown path, then a smuggling attempt closes the connection. */
    ASSERT_TRUE(tsend(s, "GET /nope HTTP/1.1\r\nHost: x\r\n\r\n"));
    trecv_until(s, buf, sizeof buf, "not found\n");
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 404", 12) == 0);
    ASSERT_TRUE(tsend(s, "POST /mcp HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\n"
                         "Transfer-Encoding: chunked\r\n\r\n"));
    trecv_until(s, buf, sizeof buf, NULL);
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 400", 12) == 0);
    EXPECT_TRUE(strstr(buf, "Connection: close") != NULL);
    tclose(s);

    /* Expect: 100-continue. */
    s = tconnect(port);
    ASSERT_TRUE(s != TBAD);
    const char *full =
        post(TOOL_CALL("3", "text"), "tools/call", "text", "Expect: 100-continue\r\n");
    const char *body = strstr(full, "\r\n\r\n") + 4;
    char head[2048];
    memcpy(head, full, (size_t)(body - full));
    head[body - full] = '\0';
    ASSERT_TRUE(tsend(s, head));
    trecv_until(s, buf, sizeof buf, "\r\n\r\n");
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 100 Continue\r\n\r\n", 25) == 0);
    ASSERT_TRUE(tsend(s, body));
    trecv_until(s, buf, sizeof buf, "}}}");
    EXPECT_TRUE(strstr(buf, "\"text\":\"ok\"") != NULL);
    tclose(s);

    /* An incomplete request times out with 408. */
    s = tconnect(port);
    ASSERT_TRUE(s != TBAD);
    ASSERT_TRUE(tsend(s, "POST /mcp HTTP/1.1\r\nHost"));
    trecv_until(s, buf, sizeof buf, NULL);
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 408", 12) == 0);
    tclose(s);

    /* A body over the limit gets 413, readable although the body is left
       unread: closing at once would reset the connection and could lose it. */
    s = tconnect(port);
    ASSERT_TRUE(s != TBAD);
    {
        static char big[32768 + 256];
        int hl = snprintf(big, sizeof big,
                          "POST /mcp HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
                          "Content-Length: 999999999\r\n\r\n");
        memset(big + hl, 'x', sizeof big - 1 - (size_t)hl);
        big[sizeof big - 1] = '\0';
        ASSERT_TRUE(tsend(s, big));
        tsleep_ms(100); /* answered: more body arrives after the server stopped reading */
        (void)tsend(s, big + hl);
    }
    tsleep_ms(200); /* read only after the server is done with the connection */
    trecv_until(s, buf, sizeof buf, "too large\n");
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 413", 12) == 0);
    tclose(s);

    /* An open subscription ends gracefully on stop. */
    s = tconnect(port);
    ASSERT_TRUE(s != TBAD);
    ASSERT_TRUE(
        tsend(s, post("{\"jsonrpc\":\"2.0\",\"id\":\"L\",\"method\":\"subscriptions/listen\","
                      "\"params\":{" META ",\"notifications\":{\"toolsListChanged\":true}}}",
                      "subscriptions/listen", NULL, "")));
    trecv_until(s, buf, sizeof buf, "acknowledged");
    EXPECT_TRUE(strstr(buf, "acknowledged") != NULL);
    kamak_http_server_stop(hs);
    trecv_until(s, buf, sizeof buf, NULL);
    EXPECT_TRUE(strstr(buf, "\"id\":\"L\",\"result\":{\"resultType\":\"complete\"") != NULL);
    tclose(s);
    kamak__thread_join(&th);
    EXPECT_EQ(KAMAK_OK, g_run_status);
    EXPECT_EQ((size_t)0, kamak_server_subscription_count(srv));
    /* Stopping closed the listener: the server does not run again. */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_server_run(hs));
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

/* A connection that never sends a request does not get the keep-alive idle time. */
UTEST(http_server, a_silent_connection_is_closed_after_the_header_timeout)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    o.healthz = true;
    o.header_timeout_ms = 200;
    o.idle_timeout_ms = 20000;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &o, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));

    tsock a = tconnect(kamak_http_server_port(hs));
    tsock b = tconnect(kamak_http_server_port(hs));
    ASSERT_TRUE(a != TBAD && b != TBAD);
    char buf[512];
    ASSERT_TRUE(tsend(b, "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n"));
    EXPECT_LT((size_t)0, trecv_until(b, buf, sizeof buf, "ok\n"));
    uint64_t t0 = kamak__mono_ms();
    EXPECT_EQ((size_t)0, trecv_until(a, buf, sizeof buf, NULL));
    EXPECT_LT(kamak__mono_ms() - t0, (uint64_t)10000);
    /* Between requests it does. */
    ASSERT_TRUE(tsend(b, "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n"));
    EXPECT_LT((size_t)0, trecv_until(b, buf, sizeof buf, "ok\n"));
    tclose(a);
    tclose(b);

    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    EXPECT_EQ(KAMAK_OK, g_run_status);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

/* Connects to [::1]. *no_ipv6: this machine has no IPv6 loopback. */
static tsock tconnect6(uint16_t port, bool *no_ipv6)
{
    struct sockaddr_in6 a;
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6;
    a.sin6_addr.s6_addr[15] = 1;
    *no_ipv6 = true;
    tsock s = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (s == TBAD) {
        return TBAD;
    }
    tnosigpipe(s);
    tsock probe = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (probe != TBAD) {
        *no_ipv6 = bind(probe, (struct sockaddr *)&a, sizeof a) != 0;
        tclose(probe);
    }
    a.sin6_port = htons(port);
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        tclose(s);
        return TBAD;
    }
    return s;
}

UTEST(http_server, listens_on_every_address_of_the_host)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    kamak_http_server *hs = NULL;
    bool no_ipv6 = false;

    /* A name with several addresses: one port on each. */
    o.host = "localhost";
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &o, &hs));
    uint16_t port = kamak_http_server_port(hs);
    EXPECT_NE(0, (int)port);
    tsock s = tconnect(port);
    EXPECT_TRUE(s != TBAD);
    tclose(s);
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC; /* some C libraries find ::1 only when asked for IPv6 alone */
    hints.ai_socktype = SOCK_STREAM;
    bool has_ipv6 = false;
    if (getaddrinfo("localhost", NULL, &hints, &res) == 0) {
        for (const struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
            has_ipv6 = has_ipv6 || ai->ai_family == AF_INET6;
        }
        freeaddrinfo(res);
    }
    if (has_ipv6) {
        s = tconnect6(port, &no_ipv6);
        EXPECT_TRUE(s != TBAD || no_ipv6);
        if (s != TBAD) {
            tclose(s);
        }
    }

    /* A port that is taken on one of them is refused. */
    kamak_http_server *second = NULL;
    o.port = port;
    EXPECT_EQ(KAMAK_ERR_IO, kamak_http_server_create(srv, &o, &second));
    s = tconnect6(port, &no_ipv6);
    if (s != TBAD) {
        tclose(s);
    }
    kamak_http_server_destroy(hs);

    /* "::" takes both. */
    o.host = "::";
    o.port = 0;
    if (!no_ipv6) {
        ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &o, &hs));
        port = kamak_http_server_port(hs);
        s = tconnect6(port, &no_ipv6);
        EXPECT_TRUE(s != TBAD);
        tclose(s);
#if !defined(__OpenBSD__)
        s = tconnect(port);
        EXPECT_TRUE(s != TBAD);
        tclose(s);
#endif
        kamak_http_server_destroy(hs);
    }
    kamak_server_destroy(srv);
}

#if !defined(_WIN32)
/*
 * The event loop sleeps between events. It used to drain its wake pipe with
 * recv(), which fails on a pipe: after the first response the pipe stayed
 * readable and the loop spun on a whole core.
 */
UTEST(http_server, idles_after_a_request)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    o.healthz = true;
    o.workers = 1;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &o, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));

    static char buf[4096];
    tsock s = tconnect(kamak_http_server_port(hs));
    ASSERT_TRUE(s != TBAD);
    ASSERT_TRUE(tsend(s, post(TOOL_CALL("1", "text"), "tools/call", "text", "")));
    trecv_until(s, buf, sizeof buf, "}}}");
    EXPECT_TRUE(strstr(buf, "\"text\":\"ok\"") != NULL);
    tclose(s);

    /* Half a second of nothing: the process should use next to no CPU time. */
    struct timespec pause = {0, 100 * 1000 * 1000};
    (void)nanosleep(&pause, NULL);
    clock_t before = clock();
    pause.tv_nsec = 500 * 1000 * 1000;
    (void)nanosleep(&pause, NULL);
    double used_ms = (double)(clock() - before) * 1000.0 / CLOCKS_PER_SEC;
    EXPECT_LT(used_ms, 150.0);

    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    EXPECT_EQ(KAMAK_OK, g_run_status);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

/* CPU time the process uses in `ms` of wall time. */
static double cpu_ms_over(unsigned ms)
{
    clock_t before = clock();
    tsleep_ms(ms);
    return (double)(clock() - before) * 1000.0 / CLOCKS_PER_SEC;
}

/*
 * A client resets its connection while a synchronous handler runs. The dead
 * socket keeps reporting POLLHUP/POLLERR, so it must leave the poll set until
 * the handler returns, or the loop spins on a whole core meanwhile.
 */
UTEST(http_server, reset_during_a_handler_does_not_spin)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    o.workers = 1;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &o, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));

    tsock s = tconnect(kamak_http_server_port(hs));
    ASSERT_TRUE(s != TBAD);
    ASSERT_TRUE(tsend(s, post(TOOL_CALL("1", "slow"), "tools/call", "slow", "")));
    for (int i = 0; i < 200 && atomic_load(&g_slow_running) == 0; i++) {
        tsleep_ms(10);
    }
    ASSERT_EQ(1, atomic_load(&g_slow_running));
    struct linger lg = {1, 0}; /* close with RST */
    ASSERT_EQ(0, setsockopt(s, SOL_SOCKET, SO_LINGER, &lg, sizeof lg));
    tclose(s);

    tsleep_ms(100);
    EXPECT_LT(cpu_ms_over(500), 150.0);
    EXPECT_EQ(1, atomic_load(&g_slow_running)); /* measured while the handler ran */

    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    EXPECT_EQ(KAMAK_OK, g_run_status);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

/*
 * A client pipelines requests that are answered inline (404) and never reads
 * the answers. The loop must sleep while the output is stuck, and drop the
 * client once its responses stay unread past the write timeout: with
 * max_connections 1, a second client is served only then.
 */
UTEST(http_server, unread_responses_do_not_spin_and_time_out)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    o.healthz = true;
    o.workers = 1;
    o.max_connections = 1;
    o.idle_timeout_ms = 200; /* the stale deadline the loop used to spin on */
    o.drain_timeout_ms = 500;
    o.max_header_bytes = 1024;
    kamak_http_options ho = KAMAK_HTTP_OPTIONS_INIT;
    ho.max_body_bytes = 1024; /* a small input buffer: the jam comes sooner */
    o.http = &ho;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &o, &hs));
    uint16_t port = kamak_http_server_port(hs);
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));

    tsock a = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ASSERT_TRUE(a != TBAD);
    int small = 4096;
    (void)setsockopt(a, SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(0, connect(a, (struct sockaddr *)&addr, sizeof addr));
    ASSERT_EQ(0, fcntl(a, F_SETFL, fcntl(a, F_GETFL) | O_NONBLOCK));

    /* Send until nothing more is taken: the server's output is stuck. */
    static const char one[] = "GET /x HTTP/1.1\r\nHost: x\r\n\r\n";
    static char block[(sizeof one - 1) * 2048];
    for (size_t i = 0; i < sizeof block; i += sizeof one - 1) {
        memcpy(block + i, one, sizeof one - 1);
    }
    bool jammed = false;
    size_t off = 0;
    for (int rounds = 0; rounds < 4096 && !jammed; rounds++) {
        long n = (long)send(a, block + off, sizeof block - off, 0);
        if (n > 0) {
            off = (off + (size_t)n) % sizeof block;
            continue;
        }
        struct pollfd p = {a, POLLOUT, 0};
        jammed = poll(&p, 1, 300) == 0;
    }
    ASSERT_TRUE(jammed);

    tsleep_ms(300); /* past the idle deadline */
    EXPECT_LT(cpu_ms_over(500), 150.0);

    /* The only slot frees up once the write timeout passes. */
    tsock b = tconnect(port);
    ASSERT_TRUE(b != TBAD);
    struct timeval tv = {10, 0};
    ASSERT_EQ(0, setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv));
    ASSERT_TRUE(tsend(b, "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n"));
    static char buf[4096];
    trecv_until(b, buf, sizeof buf, "ok\n");
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 200", 12) == 0);
    tclose(b);
    tclose(a);

    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    EXPECT_EQ(KAMAK_OK, g_run_status);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}
#endif

/* The adapter options the built-in server points at get the usual struct_size checks. */
UTEST(http_server, adapter_options_struct_size_is_checked)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    kamak_http_options ho = {0}; /* struct_size left at 0 */
    o.http = &ho;
    kamak_http_server *hs = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_server_create(srv, &o, &hs));
    EXPECT_TRUE(hs == NULL);
    ho.struct_size = (uint32_t)(sizeof ho + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_server_create(srv, &o, &hs));
    EXPECT_TRUE(hs == NULL);
    kamak_server_destroy(srv);
}

/* With max_body_bytes at SIZE_MAX the input limit saturates instead of wrapping. */
UTEST(http_server, accepts_the_largest_body_limit)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    o.workers = 1;
    o.header_timeout_ms = 300;
    kamak_http_options ho = KAMAK_HTTP_OPTIONS_INIT;
    ho.max_body_bytes = SIZE_MAX;
    o.http = &ho;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &o, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));

    /* A body larger than the default header limit, padded with JSON whitespace. */
    static const char call[] = TOOL_CALL("1", "text");
    enum { PAD = 20000 };
    static char body[PAD + sizeof call];
    body[0] = '{';
    memset(body + 1, ' ', PAD);
    memcpy(body + 1 + PAD, call + 1, sizeof call - 1);
    static char req[sizeof body + 512];
    (void)snprintf(req, sizeof req,
                   "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                   "Accept: application/json, text/event-stream\r\n"
                   "MCP-Protocol-Version: 2026-07-28\r\nMcp-Method: tools/call\r\n"
                   "Mcp-Name: text\r\nContent-Length: %lu\r\n\r\n%s",
                   (unsigned long)strlen(body), body);
    tsock s = tconnect(kamak_http_server_port(hs));
    ASSERT_TRUE(s != TBAD);
    ASSERT_TRUE(tsend(s, req));
    static char buf[4096];
    trecv_until(s, buf, sizeof buf, "}}}");
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 200", 12) == 0);
    EXPECT_TRUE(strstr(buf, "\"text\":\"ok\"") != NULL);
    tclose(s);

    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    EXPECT_EQ(KAMAK_OK, g_run_status);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

static atomic_int g_completed;

static void complete_later(void *arg)
{
    (void)arg;
    tsleep_ms(200);
    kamak__mutex_lock(&g_def.mu);
    kamak_call *call = g_def.call;
    g_def.call = NULL;
    kamak__mutex_unlock(&g_def.mu);
    atomic_store(&g_completed, 1);
    kamak_call_complete(call, KAMAK_OK);
}

static bool deferred_call_waiting(void)
{
    kamak__mutex_lock(&g_def.mu);
    bool waiting = g_def.call != NULL;
    kamak__mutex_unlock(&g_def.mu);
    return waiting;
}

/*
 * The client leaves while a deferred handler holds its call, and the server
 * shuts down. The handler completes later; destroying the server must wait
 * for it instead of freeing the endpoint the completion still uses.
 */
UTEST(http_server, destroy_waits_for_a_cancelled_deferred_call)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak__mutex_init(&g_def.mu);
    g_def.call = NULL;
    atomic_store(&g_completed, 0);
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    o.workers = 1;
    o.drain_timeout_ms = 200;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &o, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));

    tsock s = tconnect(kamak_http_server_port(hs));
    ASSERT_TRUE(s != TBAD);
    ASSERT_TRUE(tsend(s, post(TOOL_CALL("1", "defer"), "tools/call", "defer", "")));
    for (int i = 0; i < 200 && !deferred_call_waiting(); i++) {
        tsleep_ms(10);
    }
    ASSERT_TRUE(deferred_call_waiting());
    tclose(s);
    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    EXPECT_EQ(KAMAK_OK, g_run_status);

    kamak__thread completer;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&completer, complete_later, NULL));
    kamak_http_server_destroy(hs);
    EXPECT_EQ(1, atomic_load(&g_completed));
    kamak__thread_join(&completer);
    kamak_server_destroy(srv);
}

/* Every allocation failure is survived: each response still ends once, nothing leaks. */
UTEST(http_adapter, oom_sweep)
{
    test_alloc ta;
    test_alloc_init(&ta, -1);
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    o.allocator = &ta.base;
    o.list_changed = KAMAK_LIST_TOOLS;
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&o, &srv));
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("progress");
    t.fn = h_progress;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    long baseline = ta.live;
    bool completed = false;
    for (long k = 0; k < 400 && !completed; k++) {
        ta.fail_at = ta.calls + k;
        long failures = ta.failures;
        kamak_http_endpoint *ep = NULL;
        if (kamak_http_endpoint_create(srv, NULL, &ep) != KAMAK_OK) {
            continue;
        }
        req_builder b;
        resp r;
        resp_init(&r);
        rb_mcp(&b,
               "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":"
               "\"progress\",\"arguments\":{},\"_meta\":{\"progressToken\":\"p\","
               "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
               "\"io.modelcontextprotocol/clientCapabilities\":{}}}}",
               "tools/call", "progress");
        (void)handle(ep, &b, &r);
        EXPECT_EQ(1, r.ended);
        resp_init(&r);
        rb_mcp(&b,
               "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"subscriptions/listen\",\"params\":{" META
               ",\"notifications\":{\"toolsListChanged\":true}}}",
               "subscriptions/listen", NULL);
        kamak_http_responder res = {r_start, r_write, r_end, &r};
        kamak_http_exchange *x = NULL;
        kamak_status st = kamak_http_handle(ep, &b.req, &res, &x);
        EXPECT_TRUE(st == KAMAK_OK || st == KAMAK_PENDING);
        kamak_http_endpoint_end_subscriptions(ep);
        kamak_http_exchange_close(x);
        EXPECT_EQ(1, r.ended);
        EXPECT_EQ((size_t)0, kamak_server_subscription_count(srv));
        kamak_http_endpoint_destroy(ep);
        EXPECT_EQ(baseline, ta.live);
        completed = ta.failures == failures; /* the whole sequence ran without a failure */
    }
    EXPECT_TRUE(completed);
    ta.fail_at = -1;
    kamak_server_destroy(srv);
    EXPECT_EQ(0, ta.live);
}

/* ---- Authorization (resource server) ----------------------------------------- */

#define RESOURCE "https://mcp.example.com/mcp"
#define PRM_URL "https://mcp.example.com/.well-known/oauth-protected-resource/mcp"

/* Over the 64 KiB limit: a failed setter leaves the grant as it was. */
static kamak_status verify_huge(kamak_auth_grant *g)
{
    static char big[70000];
    memset(big, 'a', sizeof big);
    kamak_str huge = {big, sizeof big};
    char scopes[sizeof big + 16];
    int n = snprintf(scopes, sizeof scopes, "mcp:tools %.*s", (int)sizeof big, big);
    if (kamak_auth_grant_set_subject(g, KAMAK_STR("carol")) != KAMAK_OK ||
        kamak_auth_grant_add_scopes(g, KAMAK_STR("mcp:read")) != KAMAK_OK ||
        kamak_auth_grant_set_subject(g, huge) != KAMAK_ERR_LIMIT_EXCEEDED ||
        kamak_auth_grant_add_scopes(g, (kamak_str){scopes, (size_t)n}) !=
            KAMAK_ERR_LIMIT_EXCEEDED ||
        kamak_auth_grant_add_audience(g, KAMAK_STR(RESOURCE)) != KAMAK_OK) {
        return KAMAK_ERR_INTERNAL;
    }
    return KAMAK_OK;
}

static kamak_status verify_token(void *ctx, kamak_str token, kamak_auth_grant *g)
{
    (void)ctx;
    if (kamak_str_eq(token, KAMAK_STR("huge"))) {
        return verify_huge(g);
    }
    static const struct {
        const char *token, *sub, *aud, *scopes;
        int64_t exp;
        kamak_status st;
    } table[] = {
        {"good", "alice", RESOURCE, "mcp:read  mcp:tools", 4102444800, KAMAK_OK},
        {"bob", "bob", RESOURCE, "mcp:read", 0, KAMAK_OK},
        {"wrongaud", "alice", "https://other.example/mcp", "mcp:read mcp:tools", 0, KAMAK_OK},
        {"expired", "alice", RESOURCE, "mcp:read mcp:tools", 1000, KAMAK_OK},
        {"down", "", "", "", 0, KAMAK_ERR_IO},
    };
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) {
        if (kamak_str_eq(token, kamak_str_from_cstr(table[i].token))) {
            if (kamak_auth_grant_set_subject(g, kamak_str_from_cstr(table[i].sub)) != KAMAK_OK ||
                kamak_auth_grant_add_audience(g, KAMAK_STR("https://unrelated.example")) !=
                    KAMAK_OK ||
                kamak_auth_grant_add_audience(g, kamak_str_from_cstr(table[i].aud)) != KAMAK_OK ||
                kamak_auth_grant_add_scopes(g, kamak_str_from_cstr(table[i].scopes)) != KAMAK_OK) {
                return KAMAK_ERR_INTERNAL;
            }
            kamak_auth_grant_set_expiry(g, table[i].exp);
            return table[i].st;
        }
    }
    return KAMAK_ERR_NOT_FOUND;
}

static kamak_status op_scopes(void *ctx, kamak_str method, kamak_str name, const kamak_str **scopes,
                              size_t *count)
{
    (void)ctx;
    static const kamak_str tools[] = {KAMAK_STR_INIT("mcp:tools")};
    static const kamak_str prompts[] = {KAMAK_STR_INIT("mcp:prompts")};
    if (kamak_str_eq(method, KAMAK_STR("prompts/get"))) {
        *scopes = prompts;
        *count = 1;
    }
    if (kamak_str_eq(method, KAMAK_STR("tools/call")) && kamak_str_eq(name, KAMAK_STR("text"))) {
        *scopes = tools;
        *count = 1;
    }
    return KAMAK_OK;
}

static kamak_status h_whoami(kamak_call *call, void *user)
{
    (void)user;
    char text[128];
    kamak_str p = kamak_call_principal(call);
    int k = snprintf(text, sizeof text, "%.*s|%d|%d", (int)p.len, p.ptr,
                     kamak_call_has_scope(call, KAMAK_STR("mcp:tools")),
                     kamak_call_has_scope(call, KAMAK_STR("mcp")));
    return kamak_call_add_text(call, (kamak_str){text, (size_t)k});
}

static kamak_server *make_auth_server(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return NULL;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("text");
    t.fn = h_text;
    kamak_tool_def w = KAMAK_TOOL_DEF_INIT;
    w.name = KAMAK_STR("whoami");
    w.fn = h_whoami;
    if (kamak_server_add_tool(srv, &t) != KAMAK_OK || kamak_server_add_tool(srv, &w) != KAMAK_OK ||
        kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

static const kamak_str auth_servers[] = {KAMAK_STR_INIT("https://auth.example.com")};
static const kamak_str required_scopes[] = {KAMAK_STR_INIT("mcp:read")};
static const kamak_str supported_scopes[] = {KAMAK_STR_INIT("mcp:read"),
                                             KAMAK_STR_INIT("mcp:tools")};

static kamak_auth_resource_options auth_options(void)
{
    kamak_auth_resource_options a = KAMAK_AUTH_RESOURCE_OPTIONS_INIT;
    a.resource = KAMAK_STR(RESOURCE);
    a.authorization_servers = auth_servers;
    a.authorization_server_count = 1;
    a.scopes_supported = supported_scopes;
    a.scopes_supported_count = 2;
    a.required_scopes = required_scopes;
    a.required_scope_count = 1;
    a.resource_name = KAMAK_STR("Test \"server\"");
    a.verify = verify_token;
    a.operation_scopes = op_scopes;
    return a;
}

static int call_with(kamak_http_endpoint *ep, const char *authz, const char *tool, resp *r)
{
    req_builder b;
    char body[256];
    (void)snprintf(body, sizeof body,
                   "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":"
                   "\"%s\",\"arguments\":{}," META "}}",
                   tool);
    rb_mcp(&b, body, "tools/call", tool);
    if (authz != NULL) {
        rb_hdr(&b, "Authorization", authz);
    }
    resp_init(r);
    return handle(ep, &b, r);
}

UTEST(http_auth, metadata_reads_only_the_callers_struct_size)
{
    kamak_server *srv = make_auth_server();
    ASSERT_TRUE(srv != NULL);
    kamak_auth_resource_options a = auth_options();
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    o.auth = &a;
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    req_builder b;
    rb_init(&b, "GET", "");
    kamak_http_request *req = short_copy(&b.req, sizeof(uint32_t)); /* no method */
    ASSERT_TRUE(req != NULL);
    resp r;
    resp_init(&r);
    kamak_http_responder res = {r_start, r_write, r_end, &r};
    EXPECT_EQ(KAMAK_OK, kamak_http_endpoint_metadata(ep, req, &res));
    EXPECT_EQ(405, r.status);
    free(req);
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_auth, challenges_and_grants)
{
    kamak_server *srv = make_auth_server();
    ASSERT_TRUE(srv != NULL);
    kamak_auth_resource_options a = auth_options();
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    o.auth = &a;
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    resp r;

    EXPECT_EQ(401, call_with(ep, NULL, "text", &r));
    EXPECT_TRUE(strstr(r.headers, "WWW-Authenticate: Bearer scope=\"mcp:read\", "
                                  "resource_metadata=\"" PRM_URL "\"\n") != NULL);
    EXPECT_EQ(400, call_with(ep, "Basic YWxpY2U6cHc=", "text", &r));
    EXPECT_TRUE(strstr(r.headers, "error=\"invalid_request\"") != NULL);
    EXPECT_EQ(400, call_with(ep, "Bearer two tokens", "text", &r));
    EXPECT_EQ(400, call_with(ep, "Bearer ", "text", &r));
    EXPECT_EQ(401, call_with(ep, "Bearer nope", "text", &r));
    EXPECT_TRUE(strstr(r.headers, "error=\"invalid_token\"") != NULL);
    EXPECT_TRUE(strstr(r.headers, "resource_metadata=\"" PRM_URL "\"") != NULL);
    EXPECT_EQ(401, call_with(ep, "Bearer wrongaud", "text", &r));
    EXPECT_TRUE(strstr(r.headers, "not issued for this resource") != NULL);
    EXPECT_EQ(401, call_with(ep, "Bearer expired", "text", &r));
    EXPECT_TRUE(strstr(r.headers, "expired") != NULL);
    EXPECT_EQ(503, call_with(ep, "Bearer down", "text", &r));

    /* A valid token without the operation's scope: 403 naming every scope it needs. */
    EXPECT_EQ(403, call_with(ep, "Bearer bob", "text", &r));
    EXPECT_TRUE(strstr(r.headers,
                       "WWW-Authenticate: Bearer error=\"insufficient_scope\", "
                       "scope=\"mcp:read mcp:tools\", resource_metadata=\"" PRM_URL "\"") != NULL);
    EXPECT_EQ(200, call_with(ep, "Bearer bob", "whoami", &r));
    EXPECT_TRUE(strstr(r.body, "bob|0|0") != NULL);
    EXPECT_EQ(200, call_with(ep, "bearer  good", "text", &r)); /* the scheme is case-insensitive */
    EXPECT_EQ(200, call_with(ep, "Bearer good", "whoami", &r));
    EXPECT_TRUE(strstr(r.body, "alice|1|0") != NULL);
    EXPECT_EQ(200, call_with(ep, "Bearer huge", "whoami", &r)); /* subject and scopes unchanged */
    EXPECT_TRUE(strstr(r.body, "carol|0|0") != NULL);

    /* Two Authorization headers are refused. */
    req_builder b;
    rb_mcp(&b, TOOL_CALL("1", "whoami"), "tools/call", "whoami");
    rb_hdr(&b, "Authorization", "Bearer good");
    rb_hdr(&b, "Authorization", "Bearer bob");
    resp_init(&r);
    EXPECT_EQ(400, handle(ep, &b, &r));
    /* Host validation comes first. */
    rb_mcp(&b, TOOL_CALL("1", "whoami"), "tools/call", "whoami");
    b.h[0].value = KAMAK_STR("attacker.example");
    resp_init(&r);
    EXPECT_EQ(403, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.headers, "WWW-Authenticate") == NULL);

    /* The metadata document. */
    kamak_str path = kamak_http_endpoint_metadata_path(ep);
    EXPECT_TRUE(kamak_str_eq(path, KAMAK_STR("/.well-known/oauth-protected-resource/mcp")));
    rb_init(&b, "GET", "");
    kamak_http_responder res = {r_start, r_write, r_end, &r};
    resp_init(&r);
    EXPECT_EQ(KAMAK_OK, kamak_http_endpoint_metadata(ep, &b.req, &res));
    EXPECT_EQ(200, r.status);
    EXPECT_EQ(1, r.ended);
    EXPECT_STREQ("{\"resource\":\"https://mcp.example.com/mcp\",\"authorization_servers\":["
                 "\"https://auth.example.com\"],\"scopes_supported\":[\"mcp:read\",\"mcp:tools\"],"
                 "\"bearer_methods_supported\":[\"header\"],\"resource_name\":\"Test "
                 "\\\"server\\\"\"}",
                 r.body);
    EXPECT_TRUE(strstr(r.headers, "Access-Control-Allow-Origin: *") != NULL);
    rb_init(&b, "OPTIONS", "");
    resp_init(&r);
    EXPECT_EQ(KAMAK_OK, kamak_http_endpoint_metadata(ep, &b.req, &res));
    EXPECT_EQ(204, r.status);
    rb_init(&b, "POST", "{}");
    resp_init(&r);
    EXPECT_EQ(KAMAK_OK, kamak_http_endpoint_metadata(ep, &b.req, &res));
    EXPECT_EQ(405, r.status);
    kamak_http_endpoint_destroy(ep);

    /* Without auth: no document. */
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    EXPECT_EQ((size_t)0, kamak_http_endpoint_metadata_path(ep).len);
    rb_init(&b, "GET", "");
    resp_init(&r);
    EXPECT_EQ(KAMAK_OK, kamak_http_endpoint_metadata(ep, &b.req, &res));
    EXPECT_EQ(404, r.status);
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_auth, batches_need_the_scopes_of_everything_in_them)
{
    kamak_server *srv = make_auth_server();
    ASSERT_TRUE(srv != NULL);
    kamak_auth_resource_options a = auth_options();
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    o.auth = &a;
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    static const char *const refused[] = {
        "[" LEGACY_CALL("2", "text") "]",
        "[" LEGACY_CALL("2", "whoami") "," LEGACY_CALL("3", "text") "]",
        "[" LEGACY_CALL("2", "text") "," LEGACY_CALL("3", "whoami") "]",
        "[1,{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}," LEGACY_CALL(
            "3", "text") "]",
    };
    static const char both[] = "[" LEGACY_CALL("2", "whoami") "," LEGACY_CALL("3", "text") "]";
    resp r;
    char sid[33];
    ASSERT_EQ(200, post_0326(ep, INIT_BATCHES, NULL, "Bearer bob", &r)); /* mcp:read only */
    ASSERT_TRUE(session_of(&r, sid));
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        EXPECT_EQ(403, post_0326(ep, refused[i], sid, "Bearer bob", &r));
        EXPECT_TRUE(strstr(r.headers, "error=\"insufficient_scope\", "
                                      "scope=\"mcp:read mcp:tools\"") != NULL);
        EXPECT_TRUE(strstr(r.body, "\"result\"") == NULL);
    }
    /* The challenge names the scopes of all of them, once each. */
    EXPECT_EQ(
        403,
        post_0326(
            ep,
            "[" LEGACY_CALL(
                "2", "text") ",{\"jsonrpc\":\"2.0\",\"id\":3,"
                             "\"method\":\"prompts/get\",\"params\":{\"name\":\"p\"}}," LEGACY_CALL(
                                 "4", "text") "]",
            sid, "Bearer bob", &r));
    EXPECT_TRUE(strstr(r.headers, "scope=\"mcp:read mcp:tools mcp:prompts\"") != NULL);
    EXPECT_EQ(200, post_0326(ep, "[" LEGACY_CALL("2", "whoami") "]", sid, "Bearer bob", &r));
    EXPECT_TRUE(strstr(r.body, "bob|0|0") != NULL);
    /* More messages than a batch may hold: the scopes are not looked at, and nothing runs. */
    static char big[16384];
    size_t len = 0;
    for (int i = 0; i < 101; i++) {
        ASSERT_TRUE(append(big, sizeof big, &len, i == 0 ? "[" : ","));
        ASSERT_TRUE(append(big, sizeof big, &len, LEGACY_CALL("2", "text")));
    }
    ASSERT_TRUE(append(big, sizeof big, &len, "]"));
    EXPECT_EQ(400, post_0326(ep, big, sid, "Bearer bob", &r));
    EXPECT_TRUE(strstr(r.body, "\"result\"") == NULL);

    ASSERT_EQ(200, post_0326(ep, INIT_BATCHES, NULL, "Bearer good", &r));
    ASSERT_TRUE(session_of(&r, sid));
    EXPECT_EQ(200, post_0326(ep, both, sid, "Bearer good", &r));
    EXPECT_TRUE(strstr(r.body, "alice|1|0") != NULL);
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_auth, sessions_are_bound_to_the_principal)
{
    kamak_server *srv = make_server(); /* serves the legacy revisions too */
    ASSERT_TRUE(srv != NULL);
    kamak_auth_resource_options a = auth_options();
    a.operation_scopes = NULL;
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    o.auth = &a;
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    req_builder b;
    resp r;
    rb_legacy(&b, INIT_BODY, NULL);
    rb_hdr(&b, "Authorization", "Bearer good");
    resp_init(&r);
    ASSERT_EQ(200, handle(ep, &b, &r));
    char sid[33];
    ASSERT_TRUE(session_of(&r, sid));
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", sid);
    rb_hdr(&b, "Authorization", "Bearer good");
    resp_init(&r);
    EXPECT_EQ(202, handle(ep, &b, &r));

    static const char ping[] = "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}";
    rb_legacy(&b, ping, sid);
    rb_hdr(&b, "Authorization", "Bearer bob");
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r)); /* another principal */
    rb_init(&b, "GET", "");
    rb_hdr(&b, "Host", "localhost");
    rb_hdr(&b, "Accept", "text/event-stream");
    rb_hdr(&b, "Mcp-Session-Id", sid);
    rb_hdr(&b, "Authorization", "Bearer bob");
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r));
    b.h[3].value = KAMAK_STR("Bearer nope");
    resp_init(&r);
    EXPECT_EQ(401, handle(ep, &b, &r));
    rb_init(&b, "DELETE", "");
    rb_hdr(&b, "Host", "localhost");
    rb_hdr(&b, "Mcp-Session-Id", sid);
    rb_hdr(&b, "Authorization", "Bearer bob");
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r));
    rb_legacy(&b, ping, sid);
    rb_hdr(&b, "Authorization", "Bearer good");
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    b.h[5].value = KAMAK_STR("Bearer bob");
    b.req.principal = KAMAK_STR("alice"); /* ignored with auth */
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r));
    kamak_http_endpoint_destroy(ep);

    /* Without auth, the integrator's principal binds the session. */
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, NULL, &ep));
    rb_legacy(&b, INIT_BODY, NULL);
    b.req.principal = KAMAK_STR("carol");
    resp_init(&r);
    ASSERT_EQ(200, handle(ep, &b, &r));
    ASSERT_TRUE(session_of(&r, sid));
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", sid);
    b.req.principal = KAMAK_STR("carol");
    resp_init(&r);
    EXPECT_EQ(202, handle(ep, &b, &r));
    rb_legacy(&b, ping, sid);
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r)); /* anonymous */
    b.req.principal = KAMAK_STR("carol");
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

/* Opens a session for `principal`; on success fills sid. */
static bool open_session_as(kamak_http_endpoint *ep, kamak_str principal, char sid[33])
{
    req_builder b;
    resp r;
    rb_legacy(&b, INIT_BODY, NULL);
    b.req.principal = principal;
    resp_init(&r);
    return handle(ep, &b, &r) == 200 && session_of(&r, sid);
}

static int ping_as(kamak_http_endpoint *ep, kamak_str principal, const char *sid)
{
    req_builder b;
    resp r;
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}", sid);
    b.req.principal = principal;
    resp_init(&r);
    return handle(ep, &b, &r);
}

/* A full table makes room with a session of the same principal first. */
UTEST(http_auth, a_principal_evicts_its_own_sessions_first)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    o.max_sessions = 3;
    kamak_http_endpoint *ep = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    char alice[33];
    char bob[5][33];
    ASSERT_TRUE(open_session_as(ep, KAMAK_STR("alice"), alice)); /* the least recently used */
    for (size_t i = 0; i < 5; i++) {
        ASSERT_TRUE(open_session_as(ep, KAMAK_STR("bob"), bob[i]));
    }
    EXPECT_EQ((size_t)3, kamak_http_endpoint_session_count(ep));
    EXPECT_EQ(404, ping_as(ep, KAMAK_STR("bob"), bob[2]));
    EXPECT_EQ(200, ping_as(ep, KAMAK_STR("bob"), bob[3]));
    EXPECT_EQ(200, ping_as(ep, KAMAK_STR("bob"), bob[4]));
    EXPECT_EQ(200, ping_as(ep, KAMAK_STR("alice"), alice));

    /* A principal without sessions still gets in: the least recently used one goes. */
    char carol[33];
    ASSERT_TRUE(open_session_as(ep, KAMAK_STR("carol"), carol));
    EXPECT_EQ(404, ping_as(ep, KAMAK_STR("bob"), bob[3]));
    EXPECT_EQ(200, ping_as(ep, KAMAK_STR("bob"), bob[4]));
    EXPECT_EQ(200, ping_as(ep, KAMAK_STR("alice"), alice));
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_auth, options_are_validated)
{
    kamak_server *srv = make_auth_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    kamak_auth_resource_options a;
    o.auth = &a;
    kamak_http_endpoint *ep = NULL;
    static const kamak_str bad_scope[] = {KAMAK_STR_INIT("a\"b")};
    static const kamak_str http_as[] = {KAMAK_STR_INIT("http://auth.example.com")};
    static const char *const bad_resources[] = {"http://mcp.example.com/mcp",
                                                "mcp.example.com",
                                                "https://mcp.example.com/mcp#f",
                                                "https://mcp.example.com/mcp?x=1",
                                                "https://user@mcp.example.com/",
                                                "https:///mcp",
                                                ""};
    for (size_t i = 0; i < sizeof bad_resources / sizeof bad_resources[0]; i++) {
        a = auth_options();
        a.resource = kamak_str_from_cstr(bad_resources[i]);
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_endpoint_create(srv, &o, &ep));
    }
    a = auth_options();
    a.authorization_server_count = 0;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_endpoint_create(srv, &o, &ep));
    a = auth_options();
    a.authorization_servers = http_as;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_endpoint_create(srv, &o, &ep));
    a = auth_options();
    a.required_scopes = bad_scope;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_endpoint_create(srv, &o, &ep));
    a = auth_options();
    a.verify = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_endpoint_create(srv, &o, &ep));

    /* Loopback http, a root resource and an explicit metadata URL. */
    a = auth_options();
    a.resource = KAMAK_STR("http://127.0.0.1:8080/");
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    EXPECT_TRUE(kamak_str_eq(kamak_http_endpoint_metadata_path(ep),
                             KAMAK_STR("/.well-known/oauth-protected-resource")));
    kamak_http_endpoint_destroy(ep);
    /* Any 127.x.y.z host is loopback, as for the OAuth client; another http host is not. */
    a.resource = KAMAK_STR("http://127.0.0.2:8080/mcp");
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    kamak_http_endpoint_destroy(ep);
    a.resource = KAMAK_STR("http://127.example:8080/mcp");
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_endpoint_create(srv, &o, &ep));
    /* Trailing slashes are left out of the derived URI, as the client leaves them out. */
    a.resource = KAMAK_STR("https://mcp.example.com/mcp//");
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    EXPECT_TRUE(kamak_str_eq(kamak_http_endpoint_metadata_path(ep),
                             KAMAK_STR("/.well-known/oauth-protected-resource/mcp")));
    {
        resp r;
        EXPECT_EQ(401, call_with(ep, NULL, "text", &r));
        EXPECT_TRUE(strstr(r.headers, "resource_metadata=\"" PRM_URL "\"") != NULL);
    }
    kamak_http_endpoint_destroy(ep);
    a.resource = KAMAK_STR("http://127.0.0.1:8080/");
    a.metadata_url = KAMAK_STR("https://mcp.example.com/meta/prm.json");
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &ep));
    EXPECT_TRUE(kamak_str_eq(kamak_http_endpoint_metadata_path(ep), KAMAK_STR("/meta/prm.json")));
    resp r;
    EXPECT_EQ(401, call_with(ep, NULL, "text", &r));
    EXPECT_TRUE(strstr(r.headers, "resource_metadata=\"https://mcp.example.com/meta/prm.json\"") !=
                NULL);
    kamak_http_endpoint_destroy(ep);
    kamak_server_destroy(srv);
}

UTEST(http_auth, builtin_server_routes_the_metadata)
{
    kamak_server *srv = make_auth_server();
    ASSERT_TRUE(srv != NULL);
    kamak_auth_resource_options a = auth_options();
    a.resource = KAMAK_STR("http://127.0.0.1/mcp");
    static const kamak_str audiences[] = {KAMAK_STR_INIT(RESOURCE)}; /* what verify reports */
    a.audiences = audiences;
    a.audience_count = 1;
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    kamak_http_options ho = KAMAK_HTTP_OPTIONS_INIT;
    ho.auth = &a;
    o.http = &ho;
    o.workers = 1;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &o, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));
    static char buf[8192];
    tsock s = tconnect(kamak_http_server_port(hs));
    ASSERT_TRUE(s != TBAD);
    ASSERT_TRUE(tsend(s, "GET /.well-known/oauth-protected-resource/mcp HTTP/1.1\r\n"
                         "Host: 127.0.0.1\r\n\r\n"));
    trecv_until(s, buf, sizeof buf, "\\\"\"}"); /* the end of resource_name */
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 200", 12) == 0);
    EXPECT_TRUE(strstr(buf, "\"resource\":\"http://127.0.0.1/mcp\"") != NULL);
    ASSERT_TRUE(tsend(s, post(TOOL_CALL("1", "whoami"), "tools/call", "whoami", "")));
    trecv_until(s, buf, sizeof buf, "}}");
    EXPECT_TRUE(strncmp(buf, "HTTP/1.1 401 Unauthorized\r\n", 27) == 0);
    EXPECT_TRUE(strstr(buf, "resource_metadata=\"http://127.0.0.1/.well-known/"
                            "oauth-protected-resource/mcp\"") != NULL);
    ASSERT_TRUE(tsend(s, post(TOOL_CALL("2", "whoami"), "tools/call", "whoami",
                              "Authorization: Bearer good\r\n")));
    trecv_until(s, buf, sizeof buf, "}]");
    EXPECT_TRUE(strstr(buf, "alice|1|0") != NULL);
    tclose(s);
    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    EXPECT_EQ(KAMAK_OK, g_run_status);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

/* ---- initialize racing eviction ---------------------------------------------- */

typedef struct evict_ctx {
    kamak_http_endpoint *ep;
    atomic_int ready;
    atomic_int go;
} evict_ctx;

static void evict_init(void *arg)
{
    evict_ctx *c = arg;
    req_builder b;
    resp r;
    rb_legacy(&b, INIT_BODY, NULL);
    resp_init(&r);
    atomic_fetch_add(&c->ready, 1);
    while (atomic_load(&c->go) == 0) {
    }
    (void)handle(c->ep, &b, &r);
}

/* With room for one session, each initialize may evict the other's session as soon as it is
 * active. An evicted session must not stay linked in the server (LSan and TSan watch this). */
UTEST(http_adapter, initialize_racing_eviction_leaves_no_session_behind)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    o.max_sessions = 1;
    evict_ctx c;
    memset(&c, 0, sizeof c);
    ASSERT_EQ(KAMAK_OK, kamak_http_endpoint_create(srv, &o, &c.ep));
    uint64_t until = kamak__mono_ms() + 2000;
    for (int i = 0; i < 20000 && kamak__mono_ms() < until; i++) {
        atomic_store(&c.ready, 0);
        atomic_store(&c.go, 0);
        kamak__thread t1;
        kamak__thread t2;
        ASSERT_EQ(KAMAK_OK, kamak__thread_create(&t1, evict_init, &c));
        ASSERT_EQ(KAMAK_OK, kamak__thread_create(&t2, evict_init, &c));
        while (atomic_load(&c.ready) != 2) {
        }
        atomic_store(&c.go, 1);
        kamak__thread_join(&t1);
        kamak__thread_join(&t2);
        ASSERT_LE(kamak_http_endpoint_session_count(c.ep), (size_t)1);
    }
    kamak_http_endpoint_destroy(c.ep);
    kamak_server_destroy(srv);
}
