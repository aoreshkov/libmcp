/* SPDX-License-Identifier: Apache-2.0 */
/* Streamable HTTP client transport (libcurl) against the built-in server over loopback. */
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp/client.h"
#include "mcp/http.h"
#include "mcp/http_client.h"
#include "mcp/server.h"
#include "sys.h"
#include "utest.h"

#if !MCP_HAS_HTTP_CLIENT

UTEST(http_client, unavailable_without_libcurl)
{
    mcp_http_client_options o = MCP_HTTP_CLIENT_OPTIONS_INIT;
    o.url = "http://127.0.0.1:1/mcp";
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_http_client_transport_create(&o, &tr));
}

#else

#  include <curl/curl.h>

#  if !defined(_WIN32)
#    include <arpa/inet.h>
#    include <netinet/in.h>
#    include <sys/socket.h>
#    include <unistd.h>
#  endif

UTEST(http_client, output_transport_needs_its_struct_size)
{
    mcp_http_client_options o = MCP_HTTP_CLIENT_OPTIONS_INIT;
    o.url = "http://127.0.0.1:1/mcp";
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    tr.struct_size = 0; /* not initialized with MCP_CLIENT_TRANSPORT_INIT */
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_http_client_transport_create(&o, &tr));
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_http_client_transport_create(&o, NULL));
}

static mcp_status h_echo(mcp_call *call, void *user)
{
    (void)user;
    mcp_status st = mcp_call_progress(call, 1, 2, MCP_STR("half")); /* makes the response SSE */
    if (st != MCP_OK) {
        return st;
    }
    mcp_str v = {NULL, 0};
    if (mcp_json_get_string(mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("region")), &v) !=
        MCP_OK) {
        v = MCP_STR("none");
    }
    return mcp_call_add_text(call, v);
}

static mcp_status h_plain(mcp_call *call, void *user)
{
    (void)user;
    return mcp_call_add_text(call, MCP_STR("plain")); /* a JSON response */
}

static mcp_status h_confirm(mcp_call *call, void *user)
{
    (void)user;
    if (mcp_call_input_response(call, MCP_STR("confirm")) == NULL) {
        mcp_json_mut *schema = mcp_json_mut_parse(
            mcp_call_builder(call),
            MCP_STR("{\"type\":\"object\",\"properties\":{\"ok\":{\"type\":\"boolean\"}}}"));
        mcp_status st =
            mcp_call_request_elicitation(call, MCP_STR("confirm"), MCP_STR("Sure?"), schema);
        if (st == MCP_OK) {
            st = mcp_call_set_state(call, "s1", 2);
        }
        return st == MCP_OK ? MCP_INPUT_REQUIRED : st;
    }
    return mcp_call_add_text(call, MCP_STR("confirmed"));
}

static _Atomic(mcp_call *) g_parked;

static void sleep_ms(uint32_t ms)
{
    mcp__mutex m;
    mcp__cond c;
    mcp__mutex_init(&m);
    mcp__cond_init(&c);
    mcp__mutex_lock(&m);
    mcp__cond_timedwait(&c, &m, ms);
    mcp__mutex_unlock(&m);
    mcp__cond_dispose(&c);
    mcp__mutex_dispose(&m);
}

static mcp_status h_park(mcp_call *call, void *user)
{
    (void)user;
    atomic_store(&g_parked, call);
    return MCP_PENDING;
}

static mcp_status h_finish(mcp_call *call, void *user)
{
    (void)user;
    mcp_call *p = atomic_exchange(&g_parked, NULL);
    bool cancelled = false;
    if (p != NULL) {
        /* The client closed the stream: the server notices on its next write or poll. */
        for (int i = 0; i < 200 && !mcp_call_is_cancelled(p); i++) {
            sleep_ms(5);
        }
        cancelled = mcp_call_is_cancelled(p);
        mcp_call_complete(p, MCP_OK);
    }
    return mcp_call_add_text(call, cancelled ? MCP_STR("cancelled") : MCP_STR("not cancelled"));
}

static mcp_server *make_server(void)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("srv");
    o.info.version = MCP_STR("1");
    mcp_server *srv = NULL;
    if (mcp_server_create(&o, &srv) != MCP_OK) {
        return NULL;
    }
    static const struct {
        const char *name;
        mcp_handler_fn fn;
    } tools[] = {{"echo", h_echo},
                 {"plain", h_plain},
                 {"confirm", h_confirm},
                 {"park", h_park},
                 {"finish", h_finish}};
    mcp_status st = MCP_OK;
    for (size_t i = 0; st == MCP_OK && i < sizeof tools / sizeof tools[0]; i++) {
        mcp_tool_def t = MCP_TOOL_DEF_INIT;
        t.name = mcp_str_from_cstr(tools[i].name);
        t.fn = tools[i].fn;
        if (i == 0) {
            t.input_schema = MCP_STR("{\"type\":\"object\",\"properties\":{\"region\":{\"type\":"
                                     "\"string\",\"x-mcp-header\":\"Region\"}}}");
        }
        st = mcp_server_add_tool(srv, &t);
    }
    if (st == MCP_OK) {
        st = mcp_server_start(srv);
    }
    if (st != MCP_OK) {
        mcp_server_destroy(srv);
        return NULL;
    }
    return srv;
}

static void run_server(void *arg)
{
    if (mcp_http_server_run(arg) != MCP_OK) {
        return;
    }
}

static mcp_status accept_all(mcp_client_input *in, void *user)
{
    (void)user;
    return mcp_client_input_respond(in,
                                    MCP_STR("{\"action\":\"accept\",\"content\":{\"ok\":true}}"));
}

static int g_progress;

static void on_progress(mcp_client_request *rq, double progress, double total, mcp_str message,
                        void *user)
{
    (void)rq;
    (void)progress;
    (void)total;
    (void)message;
    (void)user;
    g_progress++;
}

static mcp_client *connect_to(const char *url, const mcp_header *headers, size_t count)
{
    mcp_http_client_options ho = MCP_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.headers = headers;
    ho.header_count = count;
    ho.connect_timeout_ms = 2000;
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    if (mcp_http_client_transport_create(&ho, &tr) != MCP_OK) {
        return NULL;
    }
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("http-test");
    o.info.version = MCP_STR("1");
    o.on_elicit = accept_all;
    o.request_timeout_ms = 10000;
    mcp_client *c = NULL;
    return mcp_client_create(&o, &tr, &c) == MCP_OK ? c : NULL;
}

static bool first_text(const mcp_client_request *rq, const char *want)
{
    const mcp_json *content = mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("content"));
    mcp_str t;
    return mcp_json_get_string(mcp_json_obj_get(mcp_json_arr_get(content, 0), MCP_STR("text")),
                               &t) == MCP_OK &&
           mcp_str_eq(t, mcp_str_from_cstr(want));
}

UTEST(http_client, loopback_end_to_end)
{
    mcp_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    mcp_http_server_options so = MCP_HTTP_SERVER_OPTIONS_INIT;
    so.workers = 4;
    mcp_http_server *hs = NULL;
    ASSERT_EQ(MCP_OK, mcp_http_server_create(srv, &so, &hs));
    mcp__thread th;
    ASSERT_EQ(MCP_OK, mcp__thread_create(&th, run_server, hs));
    char url[64];
    (void)snprintf(url, sizeof url, "http://127.0.0.1:%u/mcp", (unsigned)mcp_http_server_port(hs));
    const mcp_header extra[] = {{MCP_STR("X-Test"), MCP_STR("1")},
                                {MCP_STR("X-Empty"), MCP_STR("")}};
    mcp_client *c = connect_to(url, extra, 2);
    ASSERT_TRUE(c != NULL);

    mcp_client_request *rq = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_discover(c, NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    EXPECT_EQ(0, mcp_client_request_http_status(rq)); /* set only for a failed exchange */
    mcp_client_request_free(rq);
    /* The listing teaches the client the Mcp-Param-* headers the server checks. */
    ASSERT_EQ(MCP_OK, mcp_client_list_tools(c, MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    mcp_client_request_free(rq);

    /* Concurrent requests: SSE (progress), JSON, a non-ASCII header value (base64). */
    mcp_client_request_options ro = MCP_CLIENT_REQUEST_OPTIONS_INIT;
    ro.on_progress = on_progress;
    g_progress = 0;
    mcp_client_request *a = NULL;
    mcp_client_request *b = NULL;
    mcp_client_request *d = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("echo"), MCP_STR("{\"region\":\"us-west1\"}"),
                                           &ro, &a));
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("plain"), MCP_STR(""), NULL, &b));
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("echo"),
                                           MCP_STR("{\"region\":\" \\u00e9t\\u00e9 \"}"), &ro, &d));
    EXPECT_EQ(MCP_OK, mcp_client_wait(a));
    EXPECT_EQ(MCP_OK, mcp_client_wait(b));
    EXPECT_EQ(MCP_OK, mcp_client_wait(d));
    EXPECT_TRUE(first_text(a, "us-west1"));
    EXPECT_TRUE(first_text(b, "plain"));
    EXPECT_TRUE(first_text(d, " \xc3\xa9t\xc3\xa9 "));
    EXPECT_EQ(2, g_progress);
    mcp_client_request_free(a);
    mcp_client_request_free(b);
    mcp_client_request_free(d);

    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("confirm"), MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "confirmed"));
    mcp_client_request_free(rq);

    /* An error response arrives as JSON with a 4xx status. */
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("missing"), MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_ERR_RPC, mcp_client_wait(rq));
    mcp_client_request_free(rq);

    /* Cancelling closes the stream; the server sees the request cancelled. */
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("park"), MCP_STR(""), NULL, &rq));
    for (int i = 0; i < 400 && atomic_load(&g_parked) == NULL; i++) {
        EXPECT_EQ(MCP_OK, mcp_client_poll(c, 5));
    }
    mcp_client_request_cancel(rq);
    EXPECT_EQ(MCP_ERR_CANCELLED, mcp_client_request_status(rq));
    mcp_client_request_free(rq);
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("finish"), MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "cancelled"));
    mcp_client_request_free(rq);

    /* A request still in flight at destroy is dropped cleanly. */
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("park"), MCP_STR(""), NULL, &rq));
    for (int i = 0; i < 400 && atomic_load(&g_parked) == NULL; i++) {
        EXPECT_EQ(MCP_OK, mcp_client_poll(c, 5));
    }
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
    mcp_call *p = atomic_exchange(&g_parked, NULL);
    if (p != NULL) {
        mcp_call_complete(p, MCP_OK);
    }

    mcp_http_server_stop(hs);
    mcp__thread_join(&th);
    mcp_http_server_destroy(hs);
    mcp_server_destroy(srv);
}

static char g_note[128];

static void on_note(mcp_client *c, mcp_client_request *rq, mcp_str method, const mcp_json *params,
                    void *user)
{
    (void)c;
    (void)params;
    (void)user;
    (void)snprintf(g_note, sizeof g_note, "%s%.*s", rq != NULL ? "rq:" : "", (int)method.len,
                   method.ptr);
}

UTEST(http_client, legacy_session_loopback)
{
    mcp_server_options sopt = MCP_SERVER_OPTIONS_INIT;
    sopt.info.name = MCP_STR("srv");
    sopt.info.version = MCP_STR("1");
    sopt.list_changed = MCP_LIST_TOOLS;
    mcp_server *srv = NULL;
    ASSERT_EQ(MCP_OK, mcp_server_create(&sopt, &srv));
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("confirm");
    t.fn = h_confirm;
    ASSERT_EQ(MCP_OK, mcp_server_add_tool(srv, &t));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    mcp_http_server_options so = MCP_HTTP_SERVER_OPTIONS_INIT;
    so.workers = 2;
    mcp_http_server *hs = NULL;
    ASSERT_EQ(MCP_OK, mcp_http_server_create(srv, &so, &hs));
    mcp__thread th;
    ASSERT_EQ(MCP_OK, mcp__thread_create(&th, run_server, hs));
    char url[64];
    (void)snprintf(url, sizeof url, "http://127.0.0.1:%u/mcp", (unsigned)mcp_http_server_port(hs));

    mcp_http_client_options ho = MCP_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.connect_timeout_ms = 2000;
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    ASSERT_EQ(MCP_OK, mcp_http_client_transport_create(&ho, &tr));
    static const mcp_str legacy[] = {{MCP_PROTOCOL_2025_11_25, sizeof MCP_PROTOCOL_2025_11_25 - 1}};
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("http-test");
    o.info.version = MCP_STR("1");
    o.on_elicit = accept_all;
    o.on_notification = on_note;
    o.request_timeout_ms = 10000;
    o.versions = legacy;
    o.version_count = 1;
    mcp_client *c = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_create(&o, &tr, &c));

    /* initialize, then the call with the session id; the server's elicitation/create
       arrives on the call's stream and the answer goes back in its own POST. */
    mcp_client_request *rq = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("confirm"), MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "confirmed"));
    EXPECT_STREQ("2025-11-25", mcp_client_protocol_version(c).ptr);
    mcp_client_request_free(rq);
    /* Errors arrive with HTTP 200: the session survives them. */
    ASSERT_EQ(MCP_OK, mcp_client_discover(c, NULL, &rq));
    EXPECT_EQ(MCP_ERR_RPC, mcp_client_wait(rq));
    EXPECT_EQ(-32601, mcp_client_request_error_code(rq));
    mcp_client_request_free(rq);
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("missing"), MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_ERR_RPC, mcp_client_wait(rq));
    mcp_client_request_free(rq);
    ASSERT_EQ(MCP_OK, mcp_client_ping(c, NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    mcp_client_request_free(rq);
    /* list_changed arrives on the session's GET stream. */
    g_note[0] = '\0';
    mcp_tool_def t2 = MCP_TOOL_DEF_INIT;
    t2.name = MCP_STR("plain");
    t2.fn = h_plain;
    for (int i = 0; i < 400 && g_note[0] == '\0'; i++) {
        if (i == 20) {
            ASSERT_EQ(MCP_OK, mcp_server_add_tool(srv, &t2)); /* once the stream is up */
        }
        EXPECT_EQ(MCP_OK, mcp_client_poll(c, 5));
    }
    EXPECT_STREQ("notifications/tools/list_changed", g_note);
    /* Destroying the client ends the session with a DELETE (and does not hang). */
    mcp_client_destroy(c);

    mcp_http_server_stop(hs);
    mcp__thread_join(&th);
    mcp_http_server_destroy(hs);
    mcp_server_destroy(srv);
}

/* ---- A scripted legacy server over raw sockets ---------------------------------------- */

#  if defined(_WIN32)
typedef SOCKET tsock;
#    define TBAD INVALID_SOCKET
static void tclose(tsock s)
{
    closesocket(s);
}
#  else
typedef int tsock;
#    define TBAD (-1)
static void tclose(tsock s)
{
    close(s);
}
#  endif

#  define NOTE                                                                                     \
      "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"                                           \
      "message\",\"params\":{\"level\":\"info\",\"data\":\"x\"}}"

typedef struct fake {
    tsock listener;
    uint16_t port;
    mcp__thread th;
    atomic_int stop;
    int listen_streams;     /* the first GETs: a stream with an event id, then closed */
    bool break_call;        /* tools/call: a stream with an event id, closed before the result */
    atomic_int gets;        /* GETs answered */
    char last_event_id[64]; /* the Last-Event-ID of the latest GET; written before gets grows */
    atomic_int armed;       /* the broken tools/call stream was sent */
    CURLM *other;           /* configure_fail adds the armed easy handle here */
    int failed_adds;
    char req[16384];
} fake;

static fake g_fake;

/* Reads one request (head and Content-Length body) into buf. */
static bool read_request(tsock s, char *buf, size_t cap)
{
    size_t len = 0;
    buf[0] = '\0';
    char *body = NULL;
    size_t want = 0;
    for (;;) {
        if (body == NULL && (body = strstr(buf, "\r\n\r\n")) != NULL) {
            body += 4;
            const char *cl = strstr(buf, "Content-Length: ");
            want = cl != NULL ? (size_t)strtoul(cl + 16, NULL, 10) : 0;
        }
        if (body != NULL && len - (size_t)(body - buf) >= want) {
            return true;
        }
        if (len + 1 >= cap) {
            return false;
        }
        long n = (long)recv(s, buf + len, (int)(cap - 1 - len), 0);
        if (n <= 0) {
            return false;
        }
        len += (size_t)n;
        buf[len] = '\0';
    }
}

/* Copies the value of header @p name ("\r\nName: ") of @p req into @p out ("" if absent). */
static void header_value(const char *req, const char *name, char *out, size_t cap)
{
    out[0] = '\0';
    const char *h = strstr(req, name);
    if (h == NULL) {
        return;
    }
    h += strlen(name);
    size_t n = strcspn(h, "\r");
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, h, n);
    out[n] = '\0';
}

static void reply(tsock s, int status, const char *headers, const char *type, const char *body)
{
    char head[512];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d X\r\n%sContent-Type: %s\r\n", status, headers,
                     type);
    if (strcmp(type, "text/event-stream") != 0) {
        n += snprintf(head + n, sizeof head - (size_t)n, "Content-Length: %lu\r\n",
                      (unsigned long)strlen(body));
    }
    n += snprintf(head + n, sizeof head - (size_t)n, "Connection: close\r\n\r\n");
    (void)send(s, head, n, 0);
    (void)send(s, body, (int)strlen(body), 0);
}

static void serve_fake(void *arg)
{
    fake *f = arg;
    char body[512];
    char id[32];
    while (!atomic_load(&f->stop)) {
        tsock s = accept(f->listener, NULL, NULL);
        if (s == TBAD) {
            break;
        }
        if (atomic_load(&f->stop) || !read_request(s, f->req, sizeof f->req)) {
            tclose(s);
            continue;
        }
        /* The JSON-RPC id, as written: the server echoes it. */
        id[0] = '\0';
        const char *ip = strstr(f->req, "\"id\":");
        if (ip != NULL) {
            ip += 5;
            size_t n = strcspn(ip, ",}");
            if (n < sizeof id) {
                memcpy(id, ip, n);
                id[n] = '\0';
            }
        }
        if (strncmp(f->req, "GET ", 4) == 0) {
            header_value(f->req, "\r\nLast-Event-ID: ", f->last_event_id, sizeof f->last_event_id);
            if (atomic_load(&f->gets) < f->listen_streams) {
                reply(s, 200, "", "text/event-stream", "id: abc\nretry: 1\ndata: " NOTE "\n\n");
            } else {
                reply(s, 405, "", "text/plain", "");
            }
            atomic_fetch_add(&f->gets, 1);
        } else if (strncmp(f->req, "DELETE ", 7) == 0) {
            reply(s, 200, "", "text/plain", "");
        } else if (strstr(f->req, "\"method\":\"initialize\"") != NULL) {
            (void)snprintf(body, sizeof body,
                           "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":"
                           "\"2025-11-25\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{"
                           "\"name\":\"fake\",\"version\":\"1\"}}}",
                           id);
            reply(s, 200, "Mcp-Session-Id: s1\r\n", "application/json", body);
        } else if (f->break_call && strstr(f->req, "\"method\":\"tools/call\"") != NULL) {
            atomic_store(&f->armed, 1);
            reply(s, 200, "", "text/event-stream", "id: e1\nretry: 1\ndata: " NOTE "\n\n");
        } else if (id[0] != '\0') {
            (void)snprintf(body, sizeof body, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}", id);
            reply(s, 200, "", "application/json", body);
        } else {
            reply(s, 202, "", "text/plain", "");
        }
        tclose(s);
    }
}

static fake *fake_start(int listen_streams, bool break_call)
{
    fake *f = &g_fake;
    memset(f, 0, sizeof *f);
    f->listen_streams = listen_streams;
    f->break_call = break_call;
#  if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return NULL;
    }
#  endif
    f->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (f->listener == TBAD) {
        return NULL;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    if (bind(f->listener, (struct sockaddr *)&a, sizeof a) != 0 || listen(f->listener, 8) != 0 ||
        getsockname(f->listener, (struct sockaddr *)&a, &len) != 0 ||
        mcp__thread_create(&f->th, serve_fake, f) != MCP_OK) {
        tclose(f->listener);
        return NULL;
    }
    f->port = ntohs(a.sin_port);
    return f;
}

static void fake_stop(fake *f)
{
    atomic_store(&f->stop, 1);
    /* Wake the accept() so that it sees the stop flag. */
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s != TBAD) {
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(f->port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)connect(s, (struct sockaddr *)&a, sizeof a);
        tclose(s);
    }
    mcp__thread_join(&f->th);
    tclose(f->listener);
#  if defined(_WIN32)
    WSACleanup();
#  endif
}

/* configure: once the broken stream was sent, the next transfer cannot be added to the
   transport's multi handle (it already belongs to another one), so it fails to start. */
static void configure_fail(void *user, void *easy)
{
    fake *f = user;
    if (atomic_exchange(&f->armed, 0) != 0) {
        (void)curl_multi_add_handle(f->other, easy);
        f->failed_adds++;
    }
}

static mcp_client *fake_client(fake *f, uint32_t connect_timeout_ms, bool fail_armed)
{
    char url[64];
    (void)snprintf(url, sizeof url, "http://127.0.0.1:%u/mcp", (unsigned)f->port);
    mcp_http_client_options ho = MCP_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.connect_timeout_ms = connect_timeout_ms;
    if (fail_armed) {
        ho.configure = configure_fail;
        ho.user = f;
    }
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    if (mcp_http_client_transport_create(&ho, &tr) != MCP_OK) {
        return NULL;
    }
    static const mcp_str legacy[] = {{MCP_PROTOCOL_2025_11_25, sizeof MCP_PROTOCOL_2025_11_25 - 1}};
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("http-test");
    o.info.version = MCP_STR("1");
    o.request_timeout_ms = 5000;
    o.versions = legacy;
    o.version_count = 1;
    mcp_client *c = NULL;
    return mcp_client_create(&o, &tr, &c) == MCP_OK ? c : NULL;
}

UTEST(http_client, session_stream_resumes_after_last_event_id)
{
    fake *f = fake_start(1, false);
    ASSERT_TRUE(f != NULL);
    /* The largest connect timeout: on Windows it must not wrap to a negative long. */
    mcp_client *c = fake_client(f, UINT32_MAX, false);
    ASSERT_TRUE(c != NULL);
    mcp_client_request *rq = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_ping(c, NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    mcp_client_request_free(rq);
    /* The session's stream ends cleanly after event "abc": the client reconnects from it. */
    for (int i = 0; i < 400 && atomic_load(&f->gets) < 2; i++) {
        EXPECT_EQ(MCP_OK, mcp_client_poll(c, 5));
    }
    EXPECT_EQ(2, atomic_load(&f->gets));
    EXPECT_STREQ("abc", f->last_event_id);
    mcp_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, failed_resume_ends_its_exchange)
{
    fake *f = fake_start(0, true);
    ASSERT_TRUE(f != NULL);
    f->other = curl_multi_init();
    ASSERT_TRUE(f->other != NULL);
    mcp_client *c = fake_client(f, 2000, true);
    ASSERT_TRUE(c != NULL);
    /* The call's stream breaks after event "e1"; its resumption cannot start, which ends the
       call at once (not at its timeout). */
    mcp_client_request *rq = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("x"), MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_ERR_IO, mcp_client_wait(rq));
    EXPECT_EQ(1, f->failed_adds);
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
    fake_stop(f);
    (void)curl_multi_cleanup(f->other);
}

UTEST(http_client, errors)
{
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    mcp_http_client_options o = MCP_HTTP_CLIENT_OPTIONS_INIT;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_http_client_transport_create(&o, &tr)); /* no URL */
    o.url = "http://127.0.0.1:1/mcp";
    o.struct_size = (uint32_t)(sizeof o + 8); /* from a newer libmcp */
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_http_client_transport_create(&o, &tr));
    o.struct_size = (uint32_t)sizeof o;
    o.url = "ftp://127.0.0.1/mcp";
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_http_client_transport_create(&o, &tr));
    o.url = "http://127.0.0.1:1/mcp";
    const mcp_header bad[] = {{MCP_STR("X-Bad"), MCP_STR("a\r\nInjected: 1")}};
    o.headers = bad;
    o.header_count = 1;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_http_client_transport_create(&o, &tr));
    const mcp_header bad_name[] = {{MCP_STR("X:Bad"), MCP_STR("a")}};
    o.headers = bad_name;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_http_client_transport_create(&o, &tr));

    /* Nothing listens on port 1: the request fails with an I/O error. */
    mcp_client *c = connect_to("http://127.0.0.1:1/mcp", NULL, 0);
    ASSERT_TRUE(c != NULL);
    mcp_client_request *rq = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_list_tools(c, MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_ERR_IO, mcp_client_wait(rq));
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
}

#endif
