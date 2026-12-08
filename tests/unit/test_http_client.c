/* SPDX-License-Identifier: Apache-2.0 */
/* Streamable HTTP client transport (libcurl) against the built-in server over loopback. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include <stdatomic.h>
#include <stdio.h>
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
    mcp_client_transport tr;
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_http_client_transport_create(&o, &tr));
}

#else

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
    mcp_client_transport tr;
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
    mcp_client_transport tr;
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

UTEST(http_client, errors)
{
    mcp_client_transport tr;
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
