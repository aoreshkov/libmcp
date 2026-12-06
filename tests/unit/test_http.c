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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp/http.h"
#include "sys.h"
#include "test_alloc.h"
#include "utest.h"

#if !defined(_WIN32)
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#define META                                                                                       \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{}}"

/* ---- Fake responder -------------------------------------------------------- */

typedef struct resp {
    mcp__mutex mu;
    int status;
    size_t body_len;
    char headers[1024];
    char body[16384];
    size_t len;
    int ended;
} resp;

static mcp_status r_start(void *ctx, int status, const mcp_header *h, size_t n, size_t body_len)
{
    resp *r = ctx;
    mcp__mutex_lock(&r->mu);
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
    mcp__mutex_unlock(&r->mu);
    return MCP_OK;
}

static mcp_status r_write(void *ctx, const void *data, size_t len)
{
    resp *r = ctx;
    mcp__mutex_lock(&r->mu);
    if (len < sizeof r->body - r->len) {
        memcpy(r->body + r->len, data, len);
        r->len += len;
        r->body[r->len] = '\0';
    }
    mcp__mutex_unlock(&r->mu);
    return MCP_OK;
}

static void r_end(void *ctx)
{
    resp *r = ctx;
    mcp__mutex_lock(&r->mu);
    r->ended++;
    mcp__mutex_unlock(&r->mu);
}

static void resp_init(resp *r)
{
    memset(r, 0, sizeof *r);
    mcp__mutex_init(&r->mu);
}

/* ---- Server under test ------------------------------------------------------ */

typedef struct deferred {
    mcp__mutex mu;
    mcp_call *call;
    int cancelled_seen;
} deferred;

static deferred g_def;

static mcp_status h_text(mcp_call *call, void *user)
{
    (void)user;
    return mcp_call_add_text(call, MCP_STR("ok"));
}

static mcp_status h_progress(mcp_call *call, void *user)
{
    (void)user;
    if (mcp_call_progress(call, 1, 2, MCP_STR("")) != MCP_OK) {
        return MCP_ERR_INTERNAL;
    }
    return mcp_call_add_text(call, MCP_STR("done"));
}

static mcp_status h_defer(mcp_call *call, void *user)
{
    (void)user;
    mcp__mutex_lock(&g_def.mu);
    g_def.call = call;
    mcp__mutex_unlock(&g_def.mu);
    return MCP_PENDING;
}

static mcp_server *make_server(void)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("t");
    o.info.version = MCP_STR("1");
    o.list_changed = MCP_LIST_TOOLS;
    mcp_server *srv = NULL;
    if (mcp_server_create(&o, &srv) != MCP_OK) {
        return NULL;
    }
    static const struct {
        const char *name;
        mcp_handler_fn fn;
    } tools[] = {{"text", h_text}, {"progress", h_progress}, {"defer", h_defer}};
    for (size_t i = 0; i < sizeof tools / sizeof tools[0]; i++) {
        mcp_tool_def t = MCP_TOOL_DEF_INIT;
        t.name = mcp_str_from_cstr(tools[i].name);
        t.fn = tools[i].fn;
        if (mcp_server_add_tool(srv, &t) != MCP_OK) {
            mcp_server_destroy(srv);
            return NULL;
        }
    }
    if (mcp_server_start(srv) != MCP_OK) {
        mcp_server_destroy(srv);
        return NULL;
    }
    return srv;
}

#define TOOL_CALL(id, name)                                                                        \
    "{\"jsonrpc\":\"2.0\",\"id\":" id ",\"method\":\"tools/call\",\"params\":{\"name\":\"" name    \
    "\",\"arguments\":{}," META "}}"

typedef struct req_builder {
    mcp_header h[12];
    size_t n;
    mcp_http_request req;
} req_builder;

static void rb_init(req_builder *b, const char *method, const char *body)
{
    memset(b, 0, sizeof *b);
    mcp_http_request r = MCP_HTTP_REQUEST_INIT;
    r.method = mcp_str_from_cstr(method);
    r.body = mcp_str_from_cstr(body);
    b->req = r;
}

static void rb_hdr(req_builder *b, const char *name, const char *value)
{
    b->h[b->n].name = mcp_str_from_cstr(name);
    b->h[b->n].value = mcp_str_from_cstr(value);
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

static int handle(mcp_http_endpoint *ep, req_builder *b, resp *r)
{
    mcp_http_responder res = {r_start, r_write, r_end, r};
    mcp_http_exchange *x = NULL;
    mcp_status st = mcp_http_handle(ep, &b->req, &res, &x);
    if (st == MCP_PENDING) {
        mcp_http_exchange_close(x);
    }
    return st == MCP_OK || st == MCP_PENDING ? r->status : -1;
}

/* ---- Adapter ---------------------------------------------------------------- */

UTEST(http_adapter, transport_rules)
{
    mcp_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    mcp_http_endpoint *ep = NULL;
    ASSERT_EQ(MCP_OK, mcp_http_endpoint_create(srv, NULL, &ep));
    req_builder b;
    resp r;

    rb_init(&b, "GET", "");
    rb_hdr(&b, "Host", "localhost");
    resp_init(&r);
    EXPECT_EQ(405, handle(ep, &b, &r));
    EXPECT_TRUE(strstr(r.headers, "Allow: GET, POST, DELETE") != NULL); /* sessions on */
    EXPECT_EQ(1, r.ended);

    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    b.h[0].value = MCP_STR("attacker.example");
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
    b.h[1].value = MCP_STR("text/plain");
    resp_init(&r);
    EXPECT_EQ(415, handle(ep, &b, &r));

    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    b.h[2].value = MCP_STR("application/json");
    resp_init(&r);
    EXPECT_EQ(406, handle(ep, &b, &r));

    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    b.h[2].value = MCP_STR("*/*");
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));

    mcp_http_endpoint_destroy(ep);
    mcp_http_options o = MCP_HTTP_OPTIONS_INIT;
    o.max_body_bytes = 16;
    static const mcp_str hosts[] = {MCP_STR_INIT("mcp.example.com")};
    o.allowed_hosts = hosts;
    o.allowed_host_count = 1;
    ASSERT_EQ(MCP_OK, mcp_http_endpoint_create(srv, &o, &ep));
    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    b.h[0].value = MCP_STR("mcp.example.com:443");
    resp_init(&r);
    EXPECT_EQ(413, handle(ep, &b, &r));
    rb_mcp(&b, TOOL_CALL("1", "text"), "tools/call", "text");
    resp_init(&r);
    EXPECT_EQ(403, handle(ep, &b, &r)); /* localhost is no longer allowed */
    mcp_http_endpoint_destroy(ep);
    mcp_server_destroy(srv);
}

UTEST(http_adapter, json_sse_202_400_404)
{
    mcp_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    mcp_http_endpoint *ep = NULL;
    ASSERT_EQ(MCP_OK, mcp_http_endpoint_create(srv, NULL, &ep));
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
    EXPECT_EQ(MCP_HTTP_STREAM, r.body_len);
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
    EXPECT_EQ((size_t)0, mcp_http_endpoint_open_count(ep));
    mcp_http_endpoint_destroy(ep);
    mcp_server_destroy(srv);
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

static bool open_session(mcp_http_endpoint *ep, char *sid)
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

UTEST(http_adapter, legacy_sessions)
{
    mcp_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    mcp_http_endpoint *ep = NULL;
    ASSERT_EQ(MCP_OK, mcp_http_endpoint_create(srv, NULL, &ep));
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
    EXPECT_EQ((size_t)0, mcp_http_endpoint_session_count(ep));
    char sid[33];
    ASSERT_TRUE(open_session(ep, sid));
    EXPECT_EQ((size_t)1, mcp_http_endpoint_session_count(ep));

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
    b.h[4].value = MCP_STR("2025-06-18");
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
    EXPECT_EQ((size_t)1, mcp_http_endpoint_session_count(ep));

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
    mcp_http_responder res = {r_start, r_write, r_end, &stream};
    mcp_http_exchange *gx = NULL;
    ASSERT_EQ(MCP_PENDING, mcp_http_handle(ep, &b.req, &res, &gx));
    EXPECT_EQ(200, stream.status);
    EXPECT_TRUE(strstr(stream.headers, "text/event-stream") != NULL);
    resp_init(&r);
    EXPECT_EQ(409, handle(ep, &b, &r));
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("late");
    t.fn = h_text;
    ASSERT_EQ(MCP_OK, mcp_server_add_tool(srv, &t));
    mcp__mutex_lock(&stream.mu);
    EXPECT_TRUE(strstr(stream.body, "notifications/tools/list_changed") != NULL);
    mcp__mutex_unlock(&stream.mu);
    /* DELETE ends the session and its stream; the id is then unknown. */
    rb_init(&b, "DELETE", "");
    rb_hdr(&b, "Host", "localhost");
    rb_hdr(&b, "Mcp-Session-Id", sid);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    EXPECT_EQ((size_t)0, mcp_http_endpoint_session_count(ep));
    EXPECT_EQ(1, stream.ended);
    mcp_http_exchange_close(gx);
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r));
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"ping\"}", sid);
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r));
    mcp_http_endpoint_destroy(ep);

    /* Full: the least recently used idle session makes room; idle ones expire. */
    mcp_http_options o = MCP_HTTP_OPTIONS_INIT;
    o.max_sessions = 2;
    o.session_idle_timeout_ms = 30;
    ASSERT_EQ(MCP_OK, mcp_http_endpoint_create(srv, &o, &ep));
    char a[33];
    char c[33];
    char d[33];
    ASSERT_TRUE(open_session(ep, a));
    ASSERT_TRUE(open_session(ep, c));
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"ping\"}", a);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r)); /* a is now the most recent */
    ASSERT_TRUE(open_session(ep, d));
    EXPECT_EQ((size_t)2, mcp_http_endpoint_session_count(ep));
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"ping\"}", c);
    resp_init(&r);
    EXPECT_EQ(404, handle(ep, &b, &r)); /* c was evicted */
    rb_legacy(&b, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"ping\"}", a);
    resp_init(&r);
    EXPECT_EQ(200, handle(ep, &b, &r));
    for (int i = 0; i < 100 && mcp_http_endpoint_session_count(ep) != 0; i++) {
        mcp__mutex m;
        mcp__cond cv;
        mcp__mutex_init(&m);
        mcp__cond_init(&cv);
        mcp__mutex_lock(&m);
        mcp__cond_timedwait(&cv, &m, 10);
        mcp__mutex_unlock(&m);
        mcp__cond_dispose(&cv);
        mcp__mutex_dispose(&m);
        mcp_http_endpoint_keepalive(ep);
    }
    EXPECT_EQ((size_t)0, mcp_http_endpoint_session_count(ep));
    mcp_http_endpoint_destroy(ep);
    mcp_server_destroy(srv);
}

UTEST(http_adapter, disconnect_cancels_and_streams_keep_alive)
{
    mcp_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    mcp__mutex_init(&g_def.mu);
    mcp_http_endpoint *ep = NULL;
    ASSERT_EQ(MCP_OK, mcp_http_endpoint_create(srv, NULL, &ep));
    req_builder b;
    resp r;
    resp_init(&r);
    mcp_http_responder res = {r_start, r_write, r_end, &r};

    /* A deferred call; the client goes away before it completes. */
    rb_mcp(&b, TOOL_CALL("1", "defer"), "tools/call", "defer");
    mcp_http_exchange *x = NULL;
    ASSERT_EQ(MCP_PENDING, mcp_http_handle(ep, &b.req, &res, &x));
    ASSERT_TRUE(x != NULL);
    EXPECT_EQ((size_t)1, mcp_http_endpoint_open_count(ep));
    mcp_http_exchange_close(x);
    ASSERT_TRUE(g_def.call != NULL);
    EXPECT_TRUE(mcp_call_is_cancelled(g_def.call));
    mcp_call_complete(g_def.call, MCP_OK);
    g_def.call = NULL;
    EXPECT_EQ(0, r.status); /* nothing reached the gone client */
    EXPECT_EQ(0, r.ended);
    EXPECT_EQ((size_t)0, mcp_http_endpoint_open_count(ep));

    /* A subscription: keep-alive comments, then a graceful end. */
    resp_init(&r);
    rb_mcp(&b,
           "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"subscriptions/listen\",\"params\":{" META
           ",\"notifications\":{\"toolsListChanged\":true}}}",
           "subscriptions/listen", NULL);
    ASSERT_EQ(MCP_PENDING, mcp_http_handle(ep, &b.req, &res, &x));
    EXPECT_EQ(200, r.status);
    EXPECT_TRUE(strstr(r.body, "notifications/subscriptions/acknowledged") != NULL);
    mcp_http_endpoint_keepalive(ep);
    EXPECT_TRUE(strstr(r.body, "\n\n: keepalive\n\n") != NULL);
    mcp_http_endpoint_end_subscriptions(ep);
    EXPECT_TRUE(strstr(r.body, "\"id\":9,\"result\":{\"resultType\":\"complete\"") != NULL);
    EXPECT_EQ(1, r.ended);
    mcp_http_exchange_close(x);
    EXPECT_EQ((size_t)0, mcp_server_subscription_count(srv));
    mcp_http_endpoint_destroy(ep);
    mcp_server_destroy(srv);
}

/* ---- Built-in server over loopback ------------------------------------------ */

#if defined(_WIN32)
typedef SOCKET tsock;
#  define TBAD INVALID_SOCKET
static void tclose(tsock s)
{
    closesocket(s);
}
#else
typedef int tsock;
#  define TBAD (-1)
static void tclose(tsock s)
{
    close(s);
}
#endif

static tsock tconnect(uint16_t port)
{
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == TBAD) {
        return TBAD;
    }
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
        long n = (long)send(s, data, (int)len, 0);
        if (n <= 0) {
            return false;
        }
        data += n;
        len -= (size_t)n;
    }
    return true;
}

/* Reads until `until` appears (or EOF/limit). Returns bytes read. */
static size_t trecv_until(tsock s, char *buf, size_t cap, const char *until)
{
    size_t len = 0;
    buf[0] = '\0';
    while (len + 1 < cap && (until == NULL || strstr(buf, until) == NULL)) {
        long n = (long)recv(s, buf + len, (int)(cap - 1 - len), 0);
        if (n <= 0) {
            break;
        }
        len += (size_t)n;
        buf[len] = '\0';
    }
    return len;
}

static mcp_status g_run_status = MCP_ERR_INTERNAL;

static void run_server(void *arg)
{
    g_run_status = mcp_http_server_run(arg);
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
    mcp_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    mcp_http_server_options o = MCP_HTTP_SERVER_OPTIONS_INIT;
    o.healthz = true;
    o.workers = 2;
    o.header_timeout_ms = 300;
    mcp_http_server *hs = NULL;
    ASSERT_EQ(MCP_OK, mcp_http_server_create(srv, &o, &hs));
    uint16_t port = mcp_http_server_port(hs);
    ASSERT_NE(0, port);
    mcp__thread th;
    ASSERT_EQ(MCP_OK, mcp__thread_create(&th, run_server, hs));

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

    /* An open subscription ends gracefully on stop. */
    s = tconnect(port);
    ASSERT_TRUE(s != TBAD);
    ASSERT_TRUE(
        tsend(s, post("{\"jsonrpc\":\"2.0\",\"id\":\"L\",\"method\":\"subscriptions/listen\","
                      "\"params\":{" META ",\"notifications\":{\"toolsListChanged\":true}}}",
                      "subscriptions/listen", NULL, "")));
    trecv_until(s, buf, sizeof buf, "acknowledged");
    EXPECT_TRUE(strstr(buf, "acknowledged") != NULL);
    mcp_http_server_stop(hs);
    trecv_until(s, buf, sizeof buf, NULL);
    EXPECT_TRUE(strstr(buf, "\"id\":\"L\",\"result\":{\"resultType\":\"complete\"") != NULL);
    tclose(s);
    mcp__thread_join(&th);
    EXPECT_EQ(MCP_OK, g_run_status);
    EXPECT_EQ((size_t)0, mcp_server_subscription_count(srv));
    mcp_http_server_destroy(hs);
    mcp_server_destroy(srv);
}

/* Every allocation failure is survived: each response still ends once, nothing leaks. */
UTEST(http_adapter, oom_sweep)
{
    test_alloc ta;
    test_alloc_init(&ta, -1);
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("t");
    o.info.version = MCP_STR("1");
    o.allocator = &ta.base;
    o.list_changed = MCP_LIST_TOOLS;
    mcp_server *srv = NULL;
    ASSERT_EQ(MCP_OK, mcp_server_create(&o, &srv));
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("progress");
    t.fn = h_progress;
    ASSERT_EQ(MCP_OK, mcp_server_add_tool(srv, &t));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    long baseline = ta.live;
    bool completed = false;
    for (long k = 0; k < 400 && !completed; k++) {
        ta.fail_at = ta.calls + k;
        long failures = ta.failures;
        mcp_http_endpoint *ep = NULL;
        if (mcp_http_endpoint_create(srv, NULL, &ep) != MCP_OK) {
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
        mcp_http_responder res = {r_start, r_write, r_end, &r};
        mcp_http_exchange *x = NULL;
        mcp_status st = mcp_http_handle(ep, &b.req, &res, &x);
        EXPECT_TRUE(st == MCP_OK || st == MCP_PENDING);
        mcp_http_endpoint_end_subscriptions(ep);
        mcp_http_exchange_close(x);
        EXPECT_EQ(1, r.ended);
        EXPECT_EQ((size_t)0, mcp_server_subscription_count(srv));
        mcp_http_endpoint_destroy(ep);
        EXPECT_EQ(baseline, ta.live);
        completed = ta.failures == failures; /* the whole sequence ran without a failure */
    }
    EXPECT_TRUE(completed);
    ta.fail_at = -1;
    mcp_server_destroy(srv);
    EXPECT_EQ(0, ta.live);
}
