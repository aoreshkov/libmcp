/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Client engine: a scripted transport checks the wire behaviour (per-request
 * _meta, headers, version retry, multi round-trip rules, cancellation, cache,
 * x-mcp-header filtering); the in-memory transport runs the client against
 * the server engine end to end.
 */
/* These tests cover deprecated features (logging, sampling, roots) too. */
#define KAMAK_NO_DEPRECATION_WARNINGS

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kamak/client.h"
#include "kamak/server.h"
#include "test_alloc.h"
#include "utest.h"

/* ------------------------------------------------------------------------- */
/* Scripted transport                                                        */
/* ------------------------------------------------------------------------- */

enum { MAX_SENT = 16, MAX_HDRS = 24 };

typedef struct sent {
    uint64_t exchange;
    char *body;
    char *hname[MAX_HDRS];
    char *hvalue[MAX_HDRS];
    size_t hcount;
} sent;

typedef struct script {
    kamak_client *client;
    sent msgs[MAX_SENT];
    size_t count;
    uint64_t cancelled[MAX_SENT];
    size_t cancel_count;
    bool destroyed;
    kamak_status fail_send;
} script;

static char *dupz(kamak_str s)
{
    char *p = malloc(s.len + 1);
    if (p != NULL) {
        memcpy(p, s.ptr, s.len);
        p[s.len] = '\0';
    }
    return p;
}

static void s_attach(void *ctx, kamak_client *client)
{
    ((script *)ctx)->client = client;
}

static kamak_status s_send(void *ctx, const kamak_client_message *m)
{
    script *s = ctx;
    if (s->fail_send != KAMAK_OK) {
        return s->fail_send;
    }
    if (s->count == MAX_SENT) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    sent *x = &s->msgs[s->count++];
    x->exchange = m->exchange;
    x->body = dupz(m->body);
    for (size_t i = 0; i < m->header_count && i < MAX_HDRS; i++) {
        x->hname[i] = dupz(m->headers[i].name);
        x->hvalue[i] = dupz(m->headers[i].value);
        x->hcount++;
    }
    return KAMAK_OK;
}

static void s_cancel(void *ctx, uint64_t exchange)
{
    script *s = ctx;
    s->cancelled[s->cancel_count++] = exchange;
}

static kamak_status s_poll(void *ctx, int timeout_ms)
{
    (void)ctx;
    (void)timeout_ms;
    return KAMAK_OK;
}

/* s_fds reports g_fd_count descriptors (7, 8, ...) and g_fd_wait. */
static size_t g_fd_count;
static int g_fd_wait = -1;

static kamak_status s_fds(void *ctx, kamak_poll_fd *fds, size_t cap, size_t *count, int *timeout_ms)
{
    (void)ctx;
    for (size_t i = 0; i < g_fd_count && i < cap; i++) {
        fds[i] = (kamak_poll_fd){(intptr_t)(7 + i), i == 0 ? KAMAK_POLL_IN : KAMAK_POLL_OUT};
    }
    *count = g_fd_count;
    *timeout_ms = g_fd_wait;
    return KAMAK_OK;
}

static bool g_with_fds; /* make_client gives the transport s_fds */

static void s_destroy(void *ctx)
{
    ((script *)ctx)->destroyed = true;
}

static void script_free(script *s)
{
    for (size_t i = 0; i < s->count; i++) {
        free(s->msgs[i].body);
        for (size_t k = 0; k < s->msgs[i].hcount; k++) {
            free(s->msgs[i].hname[k]);
            free(s->msgs[i].hvalue[k]);
        }
    }
    memset(s, 0, sizeof *s);
}

static const char *hdr_of(const sent *x, const char *name)
{
    for (size_t i = 0; i < x->hcount; i++) {
        if (strcmp(x->hname[i], name) == 0) {
            return x->hvalue[i];
        }
    }
    return NULL;
}

static bool has(const char *hay, const char *needle)
{
    return hay != NULL && strstr(hay, needle) != NULL;
}

static uint64_t g_now = 1000;

static uint64_t fake_now(void *user)
{
    (void)user;
    return g_now;
}

static kamak_status g_input_status;
static char g_last_input[512];
static int g_inputs;
static kamak_client_input *g_held;
static kamak_client_input *g_held_all[4];
static size_t g_held_count;
static bool g_cancel_in_callback; /* cancels the request, then answers */
static kamak_status g_late_status;

/* Destroying the client from a callback. */
static script *g_destroy; /* set: on_elicit destroys this script's client */
static int g_destroys;
static bool g_destroyed_early; /* the transport was destroyed inside the callback */

static void destroy_now(void)
{
    g_destroys++;
    kamak_client_destroy(g_destroy->client);
    g_destroyed_early |= g_destroy->destroyed;
}

static kamak_status on_elicit(kamak_client_input *in, void *user)
{
    (void)user;
    g_inputs++;
    if (g_destroy != NULL) {
        destroy_now();
        return g_input_status;
    }
    kamak_str k = kamak_client_input_key(in);
    snprintf(g_last_input, sizeof g_last_input, "%.*s", (int)k.len, k.ptr);
    if (g_cancel_in_callback) {
        kamak_client_request_cancel(kamak_client_input_request(in));
        g_late_status = kamak_client_input_respond(in, KAMAK_STR("{}"));
        return KAMAK_OK;
    }
    if (g_input_status == KAMAK_PENDING) {
        g_held = in;
        if (g_held_count < sizeof g_held_all / sizeof g_held_all[0]) {
            g_held_all[g_held_count++] = in;
        }
        return KAMAK_PENDING;
    }
    if (g_input_status != KAMAK_OK) {
        return g_input_status;
    }
    return kamak_client_input_respond(
        in, KAMAK_STR("{\"action\":\"accept\",\"content\":{\"ok\":true}}"));
}

static char g_session[64];
static int g_session_calls;

static void s_session(void *ctx, kamak_str version)
{
    (void)ctx;
    g_session_calls++;
    snprintf(g_session, sizeof g_session, "%.*s", (int)version.len, version.ptr);
}

/* The wire tests speak the modern era only (no probe); the era tests set their own. */
static const kamak_str modern_only[] = {{KAMAK_PROTOCOL_LATEST, sizeof KAMAK_PROTOCOL_LATEST - 1}};
static const kamak_str *g_versions = modern_only;
static size_t g_version_count = 1;
static const kamak_allocator *g_alloc; /* NULL: the default */

static kamak_client *make_client(script *s, unsigned flags, bool elicit)
{
    memset(s, 0, sizeof *s);
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.attach = s_attach;
    tr.send = s_send;
    tr.cancel = s_cancel;
    tr.poll = s_poll;
    tr.destroy = s_destroy;
    tr.session = s_session;
    tr.fds = g_with_fds ? s_fds : NULL;
    tr.ctx = s;
    tr.flags = flags;
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("test-client");
    o.info.version = KAMAK_STR("1.0");
    o.now_ms_fn = fake_now;
    o.versions = g_versions;
    o.version_count = g_version_count;
    o.allocator = g_alloc;
    if (elicit) {
        o.on_elicit = on_elicit;
    }
    kamak_client *c = NULL;
    if (kamak_client_create(&o, &tr, &c) != KAMAK_OK) {
        return NULL;
    }
    g_input_status = KAMAK_OK;
    g_inputs = 0;
    g_held = NULL;
    g_held_count = 0;
    g_cancel_in_callback = false;
    g_late_status = KAMAK_OK;
    return c;
}

static kamak_status reply(script *s, size_t i, const char *payload)
{
    /* payload: the members after "id": e.g. "\"result\":{...}" */
    char buf[2048];
    const char *body = s->msgs[i].body;
    const char *id = strstr(body, "\"id\":");
    long n = id != NULL ? strtol(id + 5, NULL, 10) : 0;
    snprintf(buf, sizeof buf, "{\"jsonrpc\":\"2.0\",\"id\":%ld,%s}", n, payload);
    return kamak_client_deliver(s->client, s->msgs[i].exchange, kamak_str_from_cstr(buf));
}

static long id_of(const sent *x)
{
    const char *id = strstr(x->body, "\"id\":");
    return id != NULL ? strtol(id + 5, NULL, 10) : -1;
}

/* ------------------------------------------------------------------------- */
/* Wire behaviour                                                            */
/* ------------------------------------------------------------------------- */

UTEST(client, meta_and_http_headers)
{
    script s;
    kamak_client *c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, true);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.log = true;
    o.log_level = KAMAK_LOG_WARNING;
    ASSERT_EQ(KAMAK_OK, kamak_client_read_resource(c, KAMAK_STR("file:///a b.txt"), &o, &rq));
    ASSERT_EQ(1u, s.count);
    const sent *x = &s.msgs[0];
    EXPECT_TRUE(has(x->body, "\"method\":\"resources/read\""));
    EXPECT_TRUE(has(x->body, "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\""));
    EXPECT_TRUE(has(x->body, "\"io.modelcontextprotocol/clientCapabilities\":{\"elicitation\":"
                             "{\"form\":{}}}"));
    EXPECT_TRUE(has(x->body, "\"io.modelcontextprotocol/clientInfo\":{\"name\":\"test-client\""));
    EXPECT_TRUE(has(x->body, "\"io.modelcontextprotocol/logLevel\":\"warning\""));
    EXPECT_STREQ("2026-07-28", hdr_of(x, "MCP-Protocol-Version"));
    EXPECT_STREQ("resources/read", hdr_of(x, "Mcp-Method"));
    EXPECT_STREQ("file:///a b.txt", hdr_of(x, "Mcp-Name"));
    EXPECT_FALSE(kamak_client_request_done(rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 0, "\"result\":{\"resultType\":\"complete\",\"contents\":[]}"));
    EXPECT_TRUE(kamak_client_request_done(rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_request_status(rq));
    EXPECT_TRUE(kamak_client_request_result(rq) != NULL);
    kamak_client_request_free(rq);

    /* A name that is not plain ASCII is base64-encoded. */
    ASSERT_EQ(KAMAK_OK,
              kamak_client_get_prompt(c, KAMAK_STR("caf\xc3\xa9"), KAMAK_STR(""), NULL, &rq));
    EXPECT_STREQ("=?base64?Y2Fmw6k=?=", hdr_of(&s.msgs[1], "Mcp-Name"));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    EXPECT_TRUE(s.destroyed);
    script_free(&s);
}

UTEST(client, stdio_sends_no_headers_and_cancels_by_notification)
{
    script s;
    kamak_client *c = make_client(&s, 0, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("slow"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(0u, s.msgs[0].hcount);
    EXPECT_TRUE(has(s.msgs[0].body, "\"arguments\":{}"));
    kamak_client_request_cancel(rq);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_client_request_status(rq));
    ASSERT_EQ(2u, s.count);
    EXPECT_TRUE(has(s.msgs[1].body, "\"method\":\"notifications/cancelled\""));
    EXPECT_TRUE(has(s.msgs[1].body, "\"requestId\":1"));
    EXPECT_EQ(0u, s.msgs[1].exchange);
    EXPECT_EQ(0u, s.cancel_count);
    /* A late response is ignored. */
    EXPECT_EQ(KAMAK_OK, reply(&s, 0, "\"result\":{\"content\":[]}"));
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, http_cancel_closes_the_exchange)
{
    script s;
    kamak_client *c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("slow"), KAMAK_STR(""), NULL, &rq));
    kamak_client_request_free(rq); /* free while in flight cancels */
    EXPECT_EQ(1u, s.count);
    ASSERT_EQ(1u, s.cancel_count);
    EXPECT_EQ(s.msgs[0].exchange, s.cancelled[0]);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, version_retry_once)
{
    script s;
    kamak_client *c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK,
              reply(&s, 0,
                    "\"error\":{\"code\":-32022,\"message\":\"Unsupported protocol version\","
                    "\"data\":{\"supported\":[\"2026-07-28\"],\"requested\":\"x\"}}"));
    ASSERT_EQ(2u, s.count);
    EXPECT_NE(id_of(&s.msgs[0]), id_of(&s.msgs[1]));
    EXPECT_NE(s.msgs[0].exchange, s.msgs[1].exchange);
    EXPECT_STREQ("2026-07-28", hdr_of(&s.msgs[1], "MCP-Protocol-Version"));
    /* A second rejection is surfaced. */
    EXPECT_EQ(KAMAK_OK, reply(&s, 1,
                              "\"error\":{\"code\":-32022,\"message\":\"no\","
                              "\"data\":{\"supported\":[\"2026-07-28\"],\"requested\":\"x\"}}"));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_request_status(rq));
    EXPECT_EQ(-32022, kamak_client_request_error_code(rq));
    kamak_client_request_free(rq);
    /* No common version: surfaced immediately. */
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 2,
                              "\"error\":{\"code\":-32022,\"message\":\"no\","
                              "\"data\":{\"supported\":[\"2030-01-01\"],\"requested\":\"x\"}}"));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_request_status(rq));
    EXPECT_EQ(3u, s.count);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, input_required_rounds)
{
    script s;
    kamak_client *c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, true);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK,
              kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR("{\"x\":1}"), NULL, &rq));
    EXPECT_EQ(KAMAK_OK,
              reply(&s, 0,
                    "\"result\":{\"resultType\":\"input_required\",\"inputRequests\":{\"confirm\":"
                    "{\"method\":\"elicitation/create\",\"params\":{\"message\":\"ok?\"}}},"
                    "\"requestState\":\"opaque-\\\"state\\\"\"}"));
    EXPECT_EQ(1, g_inputs);
    EXPECT_STREQ("confirm", g_last_input);
    ASSERT_EQ(2u, s.count);
    const char *retry = s.msgs[1].body;
    EXPECT_NE(id_of(&s.msgs[0]), id_of(&s.msgs[1]));
    EXPECT_TRUE(has(retry, "\"inputResponses\":{\"confirm\":{\"action\":\"accept\""));
    EXPECT_TRUE(has(retry, "\"requestState\":\"opaque-\\\"state\\\"\""));
    EXPECT_TRUE(has(retry, "\"arguments\":{\"x\":1}"));
    /* Next round without requestState: the retry omits it. */
    EXPECT_EQ(KAMAK_OK,
              reply(&s, 1,
                    "\"result\":{\"resultType\":\"input_required\",\"inputRequests\":{\"again\":"
                    "{\"method\":\"elicitation/create\",\"params\":{\"message\":\"sure?\"}}}}"));
    ASSERT_EQ(3u, s.count);
    EXPECT_FALSE(has(s.msgs[2].body, "requestState"));
    EXPECT_TRUE(has(s.msgs[2].body, "\"inputResponses\":{\"again\":"));
    EXPECT_FALSE(has(s.msgs[2].body, "\"confirm\""));
    /* State only: retried at once, without inputResponses. */
    EXPECT_EQ(
        KAMAK_OK,
        reply(&s, 2, "\"result\":{\"resultType\":\"input_required\",\"requestState\":\"s2\"}"));
    ASSERT_EQ(4u, s.count);
    EXPECT_FALSE(has(s.msgs[3].body, "inputResponses"));
    EXPECT_TRUE(has(s.msgs[3].body, "\"requestState\":\"s2\""));
    EXPECT_EQ(KAMAK_OK, reply(&s, 3, "\"result\":{\"content\":[]}"));
    EXPECT_EQ(KAMAK_OK, kamak_client_request_status(rq));
    kamak_client_request_free(rq);

    /* An unrelated request carries none of it. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("u"), KAMAK_STR(""), NULL, &rq));
    EXPECT_FALSE(has(s.msgs[4].body, "inputResponses"));
    EXPECT_FALSE(has(s.msgs[4].body, "requestState"));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, input_required_failures)
{
    script s;
    kamak_client *c = make_client(&s, 0, true);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    /* An input request the client has no callback for. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK,
              reply(&s, 0,
                    "\"result\":{\"resultType\":\"input_required\",\"inputRequests\":{\"r\":"
                    "{\"method\":\"roots/list\"}}}"));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    /* A callback error fails the request. */
    g_input_status = KAMAK_ERR_IO;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK,
              reply(&s, 1,
                    "\"result\":{\"resultType\":\"input_required\",\"inputRequests\":{\"e\":"
                    "{\"method\":\"elicitation/create\",\"params\":{}}}}"));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    /* Neither inputRequests nor requestState. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 2, "\"result\":{\"resultType\":\"input_required\"}"));
    EXPECT_EQ(KAMAK_ERR_PROTOCOL, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    /* Too many rounds. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    size_t first = s.count - 1;
    for (size_t i = 0; i < 9 && !kamak_client_request_done(rq); i++) {
        EXPECT_EQ(KAMAK_OK, reply(&s, first + i,
                                  "\"result\":{\"resultType\":\"input_required\",\"requestState\":"
                                  "\"again\"}"));
    }
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    /* Unknown result type. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, s.count - 1, "\"result\":{\"resultType\":\"task\"}"));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, asynchronous_input_response)
{
    script s;
    kamak_client *c = make_client(&s, 0, true);
    ASSERT_TRUE(c != NULL);
    g_input_status = KAMAK_PENDING;
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK,
              reply(&s, 0,
                    "\"result\":{\"resultType\":\"input_required\",\"inputRequests\":{\"e\":"
                    "{\"method\":\"elicitation/create\",\"params\":{}}}}"));
    EXPECT_EQ(1u, s.count);
    ASSERT_TRUE(g_held != NULL);
    EXPECT_EQ(rq, kamak_client_input_request(g_held));
    EXPECT_TRUE(kamak_client_input_params(g_held) != NULL);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_input_respond(g_held, KAMAK_STR("[1]")));
    /* Malformed JSON is refused without spoiling the answers already collected. */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_input_respond(g_held, KAMAK_STR("{nope")));
    EXPECT_EQ(KAMAK_OK, kamak_client_input_respond(g_held, KAMAK_STR("{\"action\":\"decline\"}")));
    ASSERT_EQ(2u, s.count);
    EXPECT_TRUE(has(s.msgs[1].body, "\"inputResponses\":{\"e\":{\"action\":\"decline\"}}"));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

/* Waits for the very request whose input it is asked for. */
static kamak_status g_wait_in_callback;
static kamak_status on_elicit_wait(kamak_client_input *in, void *user)
{
    (void)user;
    kamak_client_request *rq = kamak_client_input_request(in);
    g_wait_in_callback = kamak_client_wait(rq);
    return kamak_client_input_respond(in, KAMAK_STR("{\"action\":\"decline\"}"));
}

UTEST(client, wait_returns_when_input_is_held)
{
    static const char ask[] =
        "\"result\":{\"resultType\":\"input_required\",\"inputRequests\":{\"e\":"
        "{\"method\":\"elicitation/create\",\"params\":{}}}}";
    script s;
    kamak_client *c = make_client(&s, 0, true);
    ASSERT_TRUE(c != NULL);
    g_input_status = KAMAK_PENDING;
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 0, ask));
    /* No timeout: this used to block forever. The request stays open. */
    EXPECT_EQ(KAMAK_PENDING, kamak_client_wait(rq));
    EXPECT_EQ(KAMAK_PENDING, kamak_client_wait(rq));
    EXPECT_FALSE(kamak_client_request_done(rq));
    ASSERT_TRUE(g_held != NULL);
    EXPECT_EQ(rq, kamak_client_input_request(g_held));
    EXPECT_EQ(KAMAK_OK, kamak_client_input_respond(g_held, KAMAK_STR("{\"action\":\"decline\"}")));
    ASSERT_EQ(2u, s.count);
    EXPECT_EQ(KAMAK_OK, reply(&s, 1, "\"result\":{\"resultType\":\"complete\",\"content\":[]}"));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);

    /* One of two answered: the other is still held. */
    g_held_count = 0;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 2,
                              "\"result\":{\"resultType\":\"input_required\",\"inputRequests\":{"
                              "\"a\":{\"method\":\"elicitation/create\",\"params\":{}},"
                              "\"b\":{\"method\":\"elicitation/create\",\"params\":{}}}}"));
    ASSERT_EQ(2u, g_held_count);
    EXPECT_EQ(KAMAK_OK, kamak_client_input_respond(g_held_all[0], KAMAK_STR("{}")));
    EXPECT_EQ(KAMAK_PENDING, kamak_client_wait(rq));
    kamak_client_input_fail(g_held_all[1], KAMAK_ERR_IO);
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
    kamak_client_request_free(rq);

    /* A timeout that has passed ends the request. */
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.timeout_ms = 50;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), &o, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, s.count - 1, ask));
    EXPECT_EQ(KAMAK_PENDING, kamak_client_wait(rq));
    g_now += 50;
    EXPECT_EQ(KAMAK_ERR_TIMEOUT, kamak_client_wait(rq));
    kamak_client_input_fail(g_held, KAMAK_ERR_CANCELLED);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, wait_in_the_input_callback)
{
    script s = {0};
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.attach = s_attach;
    tr.send = s_send;
    tr.cancel = s_cancel;
    tr.poll = s_poll;
    tr.destroy = s_destroy;
    tr.ctx = &s;
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("test-client");
    o.info.version = KAMAK_STR("1.0");
    o.now_ms_fn = fake_now;
    o.versions = modern_only;
    o.version_count = 1;
    o.on_elicit = on_elicit_wait;
    kamak_client *c = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &c));
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    g_wait_in_callback = KAMAK_OK;
    EXPECT_EQ(KAMAK_OK,
              reply(&s, 0,
                    "\"result\":{\"resultType\":\"input_required\",\"inputRequests\":{\"e\":"
                    "{\"method\":\"elicitation/create\",\"params\":{}}}}"));
    EXPECT_EQ(KAMAK_PENDING, g_wait_in_callback);
    EXPECT_EQ(2u, s.count); /* answered: the retry went out */
    EXPECT_EQ(KAMAK_PENDING, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

static const char two_inputs[] = "\"result\":{\"resultType\":\"input_required\",\"inputRequests\":{"
                                 "\"a\":{\"method\":\"elicitation/create\",\"params\":{}},"
                                 "\"b\":{\"method\":\"elicitation/create\",\"params\":{}}}}";

enum held_end { END_TIMEOUT, END_CLOSED, END_CANCEL, END_FREE, END_SIBLING, END_DESTROY };

/*
 * A held input handle outlives its request: answering or failing it after the
 * request ended returns KAMAK_ERR_CANCELLED and frees it, and nothing leaks.
 */
static void held_input_outlives(int *utest_result, enum held_end how, bool answer)
{
    test_alloc ta;
    test_alloc_init(&ta, -1);
    g_alloc = &ta.base;
    script s;
    kamak_client *c = make_client(&s, 0, true);
    g_alloc = NULL;
    ASSERT_TRUE(c != NULL);
    g_input_status = KAMAK_PENDING;
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.timeout_ms = 50;
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), &o, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 0, two_inputs));
    ASSERT_EQ(2u, g_held_count);
    kamak_client_input *a = g_held_all[0];
    kamak_client_input *b = g_held_all[1];
    kamak_status want = KAMAK_ERR_CANCELLED;
    switch (how) {
    case END_TIMEOUT:
        g_now += 50;
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 0));
        want = KAMAK_ERR_TIMEOUT;
        break;
    case END_CLOSED:
        kamak_client_transport_closed(c, KAMAK_ERR_IO);
        want = KAMAK_ERR_IO;
        break;
    case END_CANCEL:
        kamak_client_request_cancel(rq);
        break;
    case END_FREE:
        kamak_client_request_free(rq);
        rq = NULL;
        break;
    case END_SIBLING:
        kamak_client_input_fail(a, KAMAK_ERR_IO); /* consumes a */
        a = NULL;
        want = KAMAK_ERR_IO;
        break;
    case END_DESTROY:
        break;
    }
    if (rq != NULL && how != END_DESTROY) {
        EXPECT_TRUE(kamak_client_request_done(rq));
        EXPECT_EQ(want, kamak_client_request_status(rq));
    }
    if (how != END_DESTROY) {
        kamak_client_input *held[2] = {a, b};
        for (size_t i = 0; i < 2; i++) {
            if (held[i] == NULL) {
                continue;
            }
            EXPECT_TRUE(kamak_client_input_request(held[i]) == NULL);
            EXPECT_TRUE(kamak_client_input_params(held[i]) == NULL);
            if (answer) {
                EXPECT_EQ(KAMAK_ERR_CANCELLED,
                          kamak_client_input_respond(held[i], KAMAK_STR("{}")));
            } else {
                kamak_client_input_fail(held[i], KAMAK_ERR_CANCELLED);
            }
        }
        EXPECT_EQ(1u, s.count); /* no retry went out */
    }
    kamak_client_request_free(rq);
    kamak_client_destroy(c); /* END_DESTROY: frees the handles still held */
    script_free(&s);
    EXPECT_EQ(0, ta.live);
}

UTEST(client, held_input_after_timeout)
{
    held_input_outlives(utest_result, END_TIMEOUT, true);
    held_input_outlives(utest_result, END_TIMEOUT, false);
}

UTEST(client, held_input_after_transport_closed)
{
    held_input_outlives(utest_result, END_CLOSED, true);
    held_input_outlives(utest_result, END_CLOSED, false);
}

UTEST(client, held_input_after_cancel)
{
    held_input_outlives(utest_result, END_CANCEL, true);
    held_input_outlives(utest_result, END_CANCEL, false);
}

UTEST(client, held_input_after_request_free)
{
    held_input_outlives(utest_result, END_FREE, true);
    held_input_outlives(utest_result, END_FREE, false);
}

UTEST(client, held_input_after_sibling_fails)
{
    held_input_outlives(utest_result, END_SIBLING, true);
    held_input_outlives(utest_result, END_SIBLING, false);
}

UTEST(client, held_input_freed_by_destroy)
{
    held_input_outlives(utest_result, END_DESTROY, true);
}

UTEST(client, input_answered_after_cancel_in_callback)
{
    test_alloc ta;
    test_alloc_init(&ta, -1);
    g_alloc = &ta.base;
    script s;
    kamak_client *c = make_client(&s, 0, true);
    g_alloc = NULL;
    ASSERT_TRUE(c != NULL);
    g_cancel_in_callback = true;
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 0, two_inputs));
    EXPECT_EQ(1, g_inputs); /* the second callback never runs */
    EXPECT_EQ(KAMAK_ERR_CANCELLED, g_late_status);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_client_request_status(rq));
    EXPECT_EQ(1u, s.count);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
    EXPECT_EQ(0, ta.live);
}

static int g_done_calls;

static void on_done_free(kamak_client_request *rq, void *user)
{
    (void)user;
    g_done_calls++;
    kamak_client_request_free(rq);
}

UTEST(client, poll_fds_reports_descriptors_and_the_nearest_deadline)
{
    script s;
    kamak_client *c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, false);
    ASSERT_TRUE(c != NULL);
    kamak_poll_fd fds[4];
    size_t n = 9;
    int wait = 9;
    /* Without the transport's fds callback. */
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_poll_fds(c, fds, 4, &n, &wait));
    EXPECT_EQ((size_t)0, n);
    EXPECT_EQ(0, wait);
    kamak_client_destroy(c);
    script_free(&s);

    g_with_fds = true;
    g_fd_count = 3;
    g_fd_wait = -1;
    c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, false);
    g_with_fds = false;
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_poll_fds(NULL, fds, 4, &n, &wait));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_poll_fds(c, NULL, 4, &n, &wait));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_poll_fds(c, fds, 4, NULL, &wait));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_poll_fds(c, fds, 4, &n, NULL));

    /* Nothing in flight, and the transport sets no limit. */
    ASSERT_EQ(KAMAK_OK, kamak_client_poll_fds(c, fds, 4, &n, &wait));
    EXPECT_EQ((size_t)3, n);
    EXPECT_EQ(-1, wait);
    EXPECT_EQ((intptr_t)7, fds[0].fd);
    EXPECT_EQ(KAMAK_POLL_IN, fds[0].events);
    EXPECT_EQ((intptr_t)9, fds[2].fd);
    EXPECT_EQ(KAMAK_POLL_OUT, fds[2].events);

    /* Too little room: the count says how much is needed. */
    EXPECT_EQ(KAMAK_ERR_BUFFER_TOO_SMALL, kamak_client_poll_fds(c, fds, 2, &n, &wait));
    EXPECT_EQ((size_t)3, n);
    EXPECT_EQ(0, wait);
    EXPECT_EQ(KAMAK_ERR_BUFFER_TOO_SMALL, kamak_client_poll_fds(c, NULL, 0, &n, &wait));
    EXPECT_EQ((size_t)3, n);

    /* A request's deadline, then the transport's own limit when that is nearer. */
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.timeout_ms = 50;
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_prompts(c, KAMAK_STR(""), &o, &rq));
    ASSERT_EQ(KAMAK_OK, kamak_client_poll_fds(c, fds, 4, &n, &wait));
    EXPECT_EQ(50, wait);
    g_now += 30;
    ASSERT_EQ(KAMAK_OK, kamak_client_poll_fds(c, fds, 4, &n, &wait));
    EXPECT_EQ(20, wait);
    g_fd_wait = 5;
    ASSERT_EQ(KAMAK_OK, kamak_client_poll_fds(c, fds, 4, &n, &wait));
    EXPECT_EQ(5, wait);
    g_fd_wait = -1;
    g_now += 20; /* the deadline has passed: drive the client at once */
    ASSERT_EQ(KAMAK_OK, kamak_client_poll_fds(c, fds, 4, &n, &wait));
    EXPECT_EQ(0, wait);
    EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 0));
    EXPECT_EQ(KAMAK_ERR_TIMEOUT, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_poll_fds(c, fds, 4, &n, &wait));
    EXPECT_EQ(-1, wait);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, exchange_end_timeout_and_free_in_callback)
{
    script s;
    kamak_client *c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_prompts(c, KAMAK_STR(""), NULL, &rq));
    kamak_client_exchange_end(c, s.msgs[0].exchange, KAMAK_OK, 502);
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_request_status(rq));
    EXPECT_EQ(502, kamak_client_request_http_status(rq));
    kamak_client_request_free(rq);

    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.timeout_ms = 50;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_prompts(c, KAMAK_STR(""), &o, &rq));
    g_now += 49;
    EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 0));
    EXPECT_FALSE(kamak_client_request_done(rq));
    g_now += 1;
    EXPECT_EQ(KAMAK_ERR_TIMEOUT, kamak_client_wait(rq));
    EXPECT_EQ(1u, s.cancel_count);
    kamak_client_request_free(rq);

    g_done_calls = 0;
    o.timeout_ms = 0;
    o.on_done = on_done_free;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_prompts(c, KAMAK_STR(""), &o, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, s.count - 1, "\"result\":{\"prompts\":[]}"));
    EXPECT_EQ(1, g_done_calls);
    kamak_client_transport_closed(c, KAMAK_ERR_IO); /* nothing left in flight */

    /* A failing send completes the request at once. */
    s.fail_send = KAMAK_ERR_IO;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_prompts(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

static char g_note[256];
static double g_progress[2];

static void on_note(kamak_client *c, kamak_client_request *rq, kamak_str method,
                    const kamak_json *params, void *user)
{
    (void)c;
    (void)params;
    (void)user;
    snprintf(g_note, sizeof g_note, "%s:%.*s", rq != NULL ? "rq" : "client", (int)method.len,
             method.ptr);
}

static void on_progress(kamak_client_request *rq, double progress, double total, kamak_str message,
                        void *user)
{
    (void)rq;
    (void)message;
    (void)user;
    g_progress[0] = progress;
    g_progress[1] = total;
}

UTEST(client, notifications_progress_and_subscriptions)
{
    script s;
    kamak_client *c = make_client(&s, 0, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_progress;
    o.on_notification = on_note;
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), &o, &rq));
    EXPECT_TRUE(has(s.msgs[0].body, "\"progressToken\":1"));
    EXPECT_EQ(KAMAK_OK,
              kamak_client_deliver(c, 0,
                                   KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
                                             "progress\",\"params\":{\"progressToken\":1,"
                                             "\"progress\":2,\"total\":4}}")));
    EXPECT_EQ(2.0, g_progress[0]);
    EXPECT_EQ(4.0, g_progress[1]);
    kamak_client_request_free(rq);

    kamak_listen_filter f = KAMAK_LISTEN_FILTER_INIT;
    f.tools_list_changed = true;
    static const kamak_str uris[] = {KAMAK_STR_INIT("file:///x")};
    f.resource_uris = uris;
    f.resource_uri_count = 1;
    ASSERT_EQ(KAMAK_OK, kamak_client_listen(c, &f, &o, &rq));
    const sent *lx = &s.msgs[s.count - 1]; /* after the cancellation of the call */
    EXPECT_TRUE(has(lx->body, "\"notifications\":{\"toolsListChanged\":true,"
                              "\"resourceSubscriptions\":[\"file:///x\"]}"));
    char note[256];
    snprintf(note, sizeof note,
             "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\",\"params\":{"
             "\"_meta\":{\"io.modelcontextprotocol/subscriptionId\":%ld}}}",
             id_of(lx));
    EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, 0, kamak_str_from_cstr(note)));
    EXPECT_STREQ("rq:notifications/tools/list_changed", g_note);
    kamak_client_request_free(rq);

    /* Not correlated: goes to the client callback (none set: dropped). */
    g_note[0] = '\0';
    EXPECT_EQ(KAMAK_OK,
              kamak_client_deliver(c, 0, KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":\"x\"}")));
    EXPECT_STREQ("", g_note);
    /* Garbage and server requests are dropped. */
    EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, 0, KAMAK_STR("{nope")));
    EXPECT_EQ(KAMAK_OK, kamak_client_deliver(
                            c, 0, KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}")));
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, cache_ttl_scope_and_invalidation)
{
    script s;
    kamak_client *c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 0,
                              "\"result\":{\"resultType\":\"complete\",\"ttlMs\":100,"
                              "\"cacheScope\":\"private\",\"tools\":[]}"));
    kamak_client_request_free(rq);
    /* Fresh: served from the cache. */
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_TRUE(kamak_client_request_done(rq));
    EXPECT_TRUE(kamak_client_request_cached(rq));
    EXPECT_EQ(1u, s.count);
    kamak_client_request_free(rq);
    /* Different params: not served. */
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR("page2"), NULL, &rq));
    EXPECT_EQ(2u, s.count);
    kamak_client_request_free(rq);
    /* Another authorization context: private entries are not shared. */
    ASSERT_EQ(KAMAK_OK, kamak_client_set_auth_context(c, KAMAK_STR("other")));
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(3u, s.count);
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_set_auth_context(c, KAMAK_STR("")));
    /* A private result is cached for the context it was asked under, not the current one. */
    ASSERT_EQ(KAMAK_OK, kamak_client_set_auth_context(c, KAMAK_STR("alice")));
    ASSERT_EQ(KAMAK_OK, kamak_client_list_prompts(c, KAMAK_STR(""), NULL, &rq));
    size_t asked = s.count - 1;
    ASSERT_EQ(KAMAK_OK, kamak_client_set_auth_context(c, KAMAK_STR("bob")));
    EXPECT_EQ(KAMAK_OK, reply(&s, asked,
                              "\"result\":{\"ttlMs\":100,\"cacheScope\":\"private\","
                              "\"prompts\":[]}"));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_list_prompts(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_FALSE(kamak_client_request_cached(rq)); /* bob: not served alice's result */
    EXPECT_EQ(asked + 2, s.count);
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_set_auth_context(c, KAMAK_STR("alice")));
    ASSERT_EQ(KAMAK_OK, kamak_client_list_prompts(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_TRUE(kamak_client_request_cached(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_set_auth_context(c, KAMAK_STR("")));
    /* A list_changed notification invalidates. */
    EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, 0,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":"
                                                       "\"notifications/tools/list_changed\"}")));
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_FALSE(kamak_client_request_cached(rq));
    EXPECT_EQ(KAMAK_OK,
              reply(&s, 3, "\"result\":{\"ttlMs\":100,\"cacheScope\":\"public\",\"tools\":[]}"));
    kamak_client_request_free(rq);
    /* Expiry. */
    g_now += 100;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_FALSE(kamak_client_request_cached(rq));
    kamak_client_request_free(rq);
    /* ttlMs 0 and bypass. */
    ASSERT_EQ(KAMAK_OK, kamak_client_read_resource(c, KAMAK_STR("file:///r"), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, s.count - 1, "\"result\":{\"ttlMs\":0,\"contents\":[]}"));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_read_resource(c, KAMAK_STR("file:///r"), NULL, &rq));
    EXPECT_FALSE(kamak_client_request_cached(rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, s.count - 1, "\"result\":{\"ttlMs\":1000,\"contents\":[]}"));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_read_resource(c, KAMAK_STR("file:///r"), NULL, &rq));
    EXPECT_TRUE(kamak_client_request_cached(rq));
    kamak_client_request_free(rq);
    EXPECT_EQ(KAMAK_OK, kamak_client_deliver(
                            c, 0,
                            KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/resources/"
                                      "updated\",\"params\":{\"uri\":\"file:///r\"}}")));
    ASSERT_EQ(KAMAK_OK, kamak_client_read_resource(c, KAMAK_STR("file:///r"), NULL, &rq));
    EXPECT_FALSE(kamak_client_request_cached(rq));
    kamak_client_request_free(rq);
    kamak_client_cache_clear(c);
    kamak_client_destroy(c);
    script_free(&s);
}

static char g_warning[512];

static void on_warning(void *user, kamak_str message)
{
    (void)user;
    snprintf(g_warning, sizeof g_warning, "%.*s", (int)message.len, message.ptr);
}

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

/* A legacy-only client whose initialize shows the capabilities it declares. */
static kamak_status create_with_extra(script *s, kamak_str extra, const kamak_allocator *alloc,
                                      kamak_client **out)
{
    memset(s, 0, sizeof *s);
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.send = s_send;
    tr.destroy = s_destroy;
    tr.ctx = s;
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("c");
    o.info.version = KAMAK_STR("1");
    static const kamak_str legacy[] = {
        {KAMAK_PROTOCOL_2025_11_25, sizeof KAMAK_PROTOCOL_2025_11_25 - 1}};
    o.versions = legacy;
    o.version_count = 1;
    o.allocator = alloc;
    o.extra_capabilities = extra;
    return kamak_client_create(&o, &tr, out);
}

UTEST(client, extra_capabilities_copy_is_checked)
{
    script s;
    kamak_client *c = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, create_with_extra(&s, (kamak_str){NULL, 5}, NULL, &c));
    EXPECT_TRUE(c == NULL);
    EXPECT_TRUE(s.destroyed);

    /* Large enough to need its own arena block. Any failed allocation fails create. */
    static char extra[4096];
    int n = snprintf(extra, sizeof extra, "{\"extensions\":{\"x\":\"%3000s\"}}", "");
    ASSERT_TRUE(n > 0 && (size_t)n < sizeof extra);
    bool done = false;
    for (long at = 0; at < 1000 && !done; at++) {
        test_alloc ta;
        test_alloc_init(&ta, at);
        c = NULL;
        kamak_status st = create_with_extra(&s, (kamak_str){extra, (size_t)n}, &ta.base, &c);
        if (st == KAMAK_OK) {
            done = ta.failures == 0;
            ta.fail_at = -1; /* create passed it: the rest must not fail */
            kamak_client_request *rq = NULL;
            ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
            ASSERT_EQ(1u, s.count);
            EXPECT_TRUE(has(s.msgs[0].body, "\"extensions\":{\"x\":"));
            kamak_client_request_free(rq);
            kamak_client_destroy(c);
        } else {
            EXPECT_EQ(KAMAK_ERR_NO_MEMORY, st);
            EXPECT_TRUE(c == NULL);
        }
        script_free(&s);
        EXPECT_EQ(0, ta.live);
    }
    EXPECT_TRUE(done);
}

UTEST(client, reads_only_the_callers_struct_size)
{
    script s;
    memset(&s, 0, sizeof s);
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.send = s_send;
    tr.destroy = s_destroy;
    tr.ctx = &s;
    kamak_client_options full = KAMAK_CLIENT_OPTIONS_INIT;
    full.info.name = KAMAK_STR("c");
    full.info.version = KAMAK_STR("1");
    kamak_client_options *o = short_copy(&full, offsetof(kamak_client_options, omit_client_info));
    ASSERT_TRUE(o != NULL);
    kamak_client *c = NULL;
    EXPECT_EQ(KAMAK_OK, kamak_client_create(o, &tr, &c));
    free(o);
    kamak_client_destroy(c);
    EXPECT_TRUE(s.destroyed);

    s.destroyed = false;
    o = short_copy(&full, sizeof(uint32_t)); /* no info: refused without reading on */
    ASSERT_TRUE(o != NULL);
    c = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_create(o, &tr, &c));
    free(o);
    EXPECT_TRUE(c == NULL);
    EXPECT_TRUE(s.destroyed);

    /* Structs from a newer libkamak are refused as such; the transport is still consumed. */
    s.destroyed = false;
    full.struct_size = (uint32_t)(sizeof full + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_create(&full, &tr, &c));
    EXPECT_TRUE(s.destroyed);
    full.struct_size = (uint32_t)sizeof full;
    s.destroyed = false;
    tr.struct_size = (uint32_t)(sizeof tr + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_create(&full, &tr, &c));
    EXPECT_TRUE(s.destroyed);
    tr.struct_size = (uint32_t)sizeof tr;
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&full, &tr, &c));
    kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    ro.struct_size = (uint32_t)(sizeof ro + 8);
    kamak_client_request *rq = NULL;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_list_tools(c, KAMAK_STR(""), &ro, &rq));
    EXPECT_TRUE(rq == NULL);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, json_limits_struct_size_is_checked_at_create)
{
    script s;
    memset(&s, 0, sizeof s);
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.send = s_send;
    tr.destroy = s_destroy;
    tr.ctx = &s;
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("c");
    o.info.version = KAMAK_STR("1");
    kamak_json_limits lim = {.max_depth = 8}; /* struct_size left at 0 */
    o.limits = &lim;
    kamak_client *c = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_create(&o, &tr, &c));
    EXPECT_TRUE(c == NULL);
    EXPECT_TRUE(s.destroyed); /* the transport is consumed on failure too */
    s.destroyed = false;
    lim.struct_size = (uint32_t)(sizeof lim + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_create(&o, &tr, &c));
    EXPECT_TRUE(s.destroyed);
    s.destroyed = false;
    lim.struct_size = (uint32_t)offsetof(kamak_json_limits, max_input_bytes); /* an older struct */
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &c));
    kamak_client_destroy(c);
    EXPECT_TRUE(s.destroyed);
    script_free(&s);
}

UTEST(client, invalid_tool_headers_are_excluded)
{
    script s;
    memset(&s, 0, sizeof s);
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.attach = s_attach;
    tr.send = s_send;
    tr.ctx = &s;
    tr.flags = KAMAK_CLIENT_TRANSPORT_HTTP;
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("c");
    o.info.version = KAMAK_STR("1");
    o.on_warning = on_warning;
    o.versions = modern_only;
    o.version_count = 1;
    kamak_client *c = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &c));
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK,
              reply(&s, 0,
                    "\"result\":{\"ttlMs\":0,\"tools\":["
                    "{\"name\":\"ok\",\"inputSchema\":{\"type\":\"object\",\"properties\":{"
                    "\"r\":{\"type\":\"string\",\"x-mcp-header\":\"Region\"},"
                    "\"n\":{\"type\":\"integer\",\"x-mcp-header\":\"N\"},"
                    "\"o\":{\"type\":\"object\",\"properties\":{\"b\":{\"type\":\"boolean\","
                    "\"x-mcp-header\":\"B\"}}}}}},"
                    "{\"name\":\"num\",\"inputSchema\":{\"type\":\"object\",\"properties\":{"
                    "\"s\":{\"type\":\"number\",\"x-mcp-header\":\"S\"}}}},"
                    "{\"name\":\"dup\",\"inputSchema\":{\"type\":\"object\",\"properties\":{"
                    "\"a\":{\"type\":\"string\",\"x-mcp-header\":\"X\"},"
                    "\"b\":{\"type\":\"string\",\"x-mcp-header\":\"x\"}}}},"
                    "{\"name\":\"plain\",\"inputSchema\":{\"type\":\"object\"}}]}"));
    ASSERT_EQ(KAMAK_OK, kamak_client_request_status(rq));
    const kamak_json *tools =
        kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("tools"));
    ASSERT_EQ(2u, kamak_json_size(tools));
    kamak_str n0;
    kamak_str n1;
    ASSERT_EQ(KAMAK_OK,
              kamak_json_get_string(
                  kamak_json_obj_get(kamak_json_arr_get(tools, 0), KAMAK_STR("name")), &n0));
    ASSERT_EQ(KAMAK_OK,
              kamak_json_get_string(
                  kamak_json_obj_get(kamak_json_arr_get(tools, 1), KAMAK_STR("name")), &n1));
    EXPECT_TRUE(kamak_str_eq(n0, KAMAK_STR("ok")));
    EXPECT_TRUE(kamak_str_eq(n1, KAMAK_STR("plain")));
    EXPECT_TRUE(has(g_warning, "dup"));
    kamak_client_request_free(rq);

    /* Header parameters of a known tool are mirrored and encoded. */
    ASSERT_EQ(KAMAK_OK,
              kamak_client_call_tool(c, KAMAK_STR("ok"),
                                     KAMAK_STR("{\"r\":\" padded\",\"n\":-7,\"o\":{\"b\":false},"
                                               "\"q\":\"x\"}"),
                                     NULL, &rq));
    const sent *x = &s.msgs[1];
    EXPECT_STREQ("=?base64?IHBhZGRlZA==?=", hdr_of(x, "Mcp-Param-Region"));
    EXPECT_STREQ("-7", hdr_of(x, "Mcp-Param-N"));
    EXPECT_STREQ("false", hdr_of(x, "Mcp-Param-B"));
    EXPECT_STREQ("ok", hdr_of(x, "Mcp-Name"));
    EXPECT_EQ(3u + 3u, x->hcount);
    kamak_client_request_free(rq);
    /* Null and missing values are omitted; sentinel look-alikes are encoded. */
    ASSERT_EQ(KAMAK_OK,
              kamak_client_call_tool(c, KAMAK_STR("ok"),
                                     KAMAK_STR("{\"r\":\"=?base64?x?=\",\"n\":null}"), NULL, &rq));
    x = &s.msgs[2];
    EXPECT_STREQ("=?base64?PT9iYXNlNjQ/eD89?=", hdr_of(x, "Mcp-Param-Region"));
    EXPECT_TRUE(hdr_of(x, "Mcp-Param-N") == NULL);
    EXPECT_TRUE(hdr_of(x, "Mcp-Param-B") == NULL);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

/* HeaderMismatch (-32020) on tools/call: refresh tools/list, then retry once. */
static const char mismatch[] =
    "\"error\":{\"code\":-32020,\"message\":\"Header mismatch: Mcp-Param-Region missing\"}";
static const char geo_old[] =
    "\"result\":{\"ttlMs\":60000,\"tools\":[{\"name\":\"geo\",\"inputSchema\":"
    "{\"type\":\"object\",\"properties\":{\"region\":{\"type\":\"string\"}}}}]}";
static const char geo_new[] =
    "\"result\":{\"tools\":[{\"name\":\"geo\",\"inputSchema\":{\"type\":\"object\","
    "\"properties\":{\"region\":{\"type\":\"string\",\"x-mcp-header\":\"Region\"}}}}]}";

/* Calls geo and answers HeaderMismatch: *out is pending, with the refresh on the wire. */
static void call_geo_mismatch(int *utest_result, script *s, kamak_client_request **out)
{
    size_t at = s->count;
    *out = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(s->client, KAMAK_STR("geo"),
                                               KAMAK_STR("{\"region\":\"eu\"}"), NULL, out));
    EXPECT_EQ(at + 1, s->count);
    EXPECT_EQ(KAMAK_OK, reply(s, at, mismatch));
    EXPECT_FALSE(kamak_client_request_done(*out));
    EXPECT_EQ(at + 2, s->count);
}

UTEST(client, header_mismatch_refreshes_tools_and_retries_once)
{
    script s;
    kamak_client *c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 0, geo_old));
    kamak_client_request_free(rq);

    /* The old schema has no x-mcp-header: no Mcp-Param-Region. */
    call_geo_mismatch(utest_result, &s, &rq);
    ASSERT_TRUE(rq != NULL);
    EXPECT_TRUE(hdr_of(&s.msgs[1], "Mcp-Param-Region") == NULL);
    const sent *x = &s.msgs[2];
    EXPECT_TRUE(has(x->body, "\"method\":\"tools/list\""));
    EXPECT_FALSE(has(x->body, "cursor"));
    EXPECT_STREQ("tools/list", hdr_of(x, "Mcp-Method"));
    /* The tool is not on the first page: the next page is fetched. */
    EXPECT_EQ(KAMAK_OK, reply(&s, 2,
                              "\"result\":{\"tools\":[{\"name\":\"other\",\"inputSchema\":"
                              "{\"type\":\"object\"}}],\"nextCursor\":\"p2\"}"));
    ASSERT_EQ(4u, s.count);
    EXPECT_TRUE(has(s.msgs[3].body, "\"cursor\":\"p2\""));
    EXPECT_FALSE(kamak_client_request_done(rq));
    /* Found, with a new header: the call is sent again with a new id. */
    EXPECT_EQ(KAMAK_OK, reply(&s, 3, geo_new));
    ASSERT_EQ(5u, s.count);
    x = &s.msgs[4];
    EXPECT_TRUE(has(x->body, "\"method\":\"tools/call\""));
    EXPECT_STREQ("eu", hdr_of(x, "Mcp-Param-Region"));
    EXPECT_NE(id_of(&s.msgs[1]), id_of(x));
    EXPECT_NE(s.msgs[1].exchange, x->exchange);
    EXPECT_EQ(KAMAK_OK, reply(&s, 4, "\"result\":{\"content\":[]}"));
    EXPECT_EQ(KAMAK_OK, kamak_client_request_status(rq));
    kamak_client_request_free(rq);

    /* The cached tools/list was dropped: the application's next list goes to the server. */
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(6u, s.count);
    EXPECT_FALSE(kamak_client_request_cached(rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 5, geo_new));
    kamak_client_request_free(rq);

    /* A second HeaderMismatch is surfaced: one retry only. */
    call_geo_mismatch(utest_result, &s, &rq);
    ASSERT_TRUE(rq != NULL);
    EXPECT_STREQ("eu", hdr_of(&s.msgs[6], "Mcp-Param-Region"));
    EXPECT_EQ(KAMAK_OK, reply(&s, 7, geo_new));
    ASSERT_EQ(9u, s.count);
    EXPECT_EQ(KAMAK_OK, reply(&s, 8, mismatch));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_request_status(rq));
    EXPECT_EQ(-32020, kamak_client_request_error_code(rq));
    EXPECT_EQ(9u, s.count);
    kamak_client_request_free(rq);

    /* A failed refresh leaves the HeaderMismatch error. */
    call_geo_mismatch(utest_result, &s, &rq);
    ASSERT_TRUE(rq != NULL);
    EXPECT_EQ(KAMAK_OK, reply(&s, 10, "\"error\":{\"code\":-32603,\"message\":\"boom\"}"));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_request_status(rq));
    EXPECT_EQ(-32020, kamak_client_request_error_code(rq));
    EXPECT_EQ(11u, s.count);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, header_mismatch_refresh_ends_with_the_call)
{
    script s;
    kamak_client *c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, false);
    ASSERT_TRUE(c != NULL);
    /* Cancelling the call stops the refresh; its late answer is ignored. */
    kamak_client_request *rq = NULL;
    call_geo_mismatch(utest_result, &s, &rq);
    ASSERT_TRUE(rq != NULL);
    kamak_client_request_cancel(rq);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_client_request_status(rq));
    ASSERT_EQ(1u, s.cancel_count);
    EXPECT_EQ(s.msgs[1].exchange, s.cancelled[0]);
    EXPECT_EQ(KAMAK_OK, reply(&s, 1, geo_new));
    EXPECT_EQ(2u, s.count);
    kamak_client_request_free(rq);

    /* Freeing it does the same. */
    call_geo_mismatch(utest_result, &s, &rq);
    ASSERT_TRUE(rq != NULL);
    kamak_client_request_free(rq);
    ASSERT_EQ(2u, s.cancel_count);
    EXPECT_EQ(s.msgs[3].exchange, s.cancelled[1]);
    EXPECT_EQ(KAMAK_OK, reply(&s, 3, geo_new));
    EXPECT_EQ(4u, s.count);

    /* So does its timeout. */
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.timeout_ms = 100;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("geo"), KAMAK_STR("{}"), &o, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 4, mismatch));
    ASSERT_EQ(6u, s.count);
    g_now += 1000;
    EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 0));
    EXPECT_EQ(KAMAK_ERR_TIMEOUT, kamak_client_request_status(rq));
    EXPECT_EQ(3u, s.cancel_count);
    kamak_client_request_free(rq);

    /* A closed transport fails the call with the HeaderMismatch error. */
    call_geo_mismatch(utest_result, &s, &rq);
    ASSERT_TRUE(rq != NULL);
    kamak_client_transport_closed(c, KAMAK_ERR_IO);
    EXPECT_TRUE(kamak_client_request_done(rq));
    EXPECT_EQ(-32020, kamak_client_request_error_code(rq));
    kamak_client_request_free(rq);

    /* Destroying the client mid-refresh frees both. */
    call_geo_mismatch(utest_result, &s, &rq);
    ASSERT_TRUE(rq != NULL);
    kamak_client_destroy(c);
    script_free(&s);

    /* Over stdio there are no headers to fix: no refresh. */
    c = make_client(&s, 0, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("geo"), KAMAK_STR("{}"), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 0, mismatch));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_request_status(rq));
    EXPECT_EQ(1u, s.count);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, argument_validation)
{
    script s;
    kamak_client *c = make_client(&s, 0, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak_client_request_start(c, KAMAK_STR("x"), KAMAK_STR("[]"), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak_client_request_start(c, KAMAK_STR(""), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR("\"s\""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak_client_call_tool(c, KAMAK_STR(""), KAMAK_STR(""), NULL, &rq));
    EXPECT_TRUE(rq == NULL);
    EXPECT_EQ(0u, s.count);
    ASSERT_EQ(KAMAK_OK,
              kamak_client_request_start(c, KAMAK_STR("custom/x"),
                                         KAMAK_STR("{\"_meta\":{\"k\":1},\"a\":2}"), NULL, &rq));
    EXPECT_TRUE(has(s.msgs[0].body, "\"_meta\":{\"k\":1,\"io.modelcontextprotocol/"));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);

    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.send = s_send;
    tr.destroy = s_destroy;
    tr.ctx = &s;
    kamak_client *bad = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_create(&o, &tr, &bad)); /* no info */
    EXPECT_TRUE(s.destroyed);
    EXPECT_TRUE(bad == NULL);
}

/* ------------------------------------------------------------------------- */
/* End to end with the server engine                                         */
/* ------------------------------------------------------------------------- */

static kamak_status h_echo(kamak_call *call, void *user)
{
    (void)user;
    kamak_status st = kamak_call_progress(call, 1, 2, KAMAK_STR("half"));
    if (st != KAMAK_OK) {
        return st;
    }
    const kamak_json *r = kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("region"));
    kamak_str v = {NULL, 0};
    if (kamak_json_get_string(r, &v) != KAMAK_OK) {
        v = KAMAK_STR("none");
    }
    return kamak_call_add_text(call, v);
}

static kamak_status h_confirm(kamak_call *call, void *user)
{
    (void)user;
    const kamak_json *resp = kamak_call_input_response(call, KAMAK_STR("confirm"));
    const void *state = NULL;
    size_t len = 0;
    if (resp == NULL || !kamak_call_state(call, &state, &len)) {
        kamak_json_builder *b = kamak_call_builder(call);
        kamak_json_mut *schema = kamak_json_mut_parse(
            b, KAMAK_STR("{\"type\":\"object\",\"properties\":{\"ok\":{\"type\":\"boolean\"}}}"));
        kamak_status st =
            kamak_call_request_elicitation(call, KAMAK_STR("confirm"), KAMAK_STR("Sure?"), schema);
        if (st == KAMAK_OK) {
            st = kamak_call_set_state(call, "s1", 2);
        }
        return st == KAMAK_OK ? KAMAK_INPUT_REQUIRED : st;
    }
    return kamak_call_add_text(call, len == 2 && memcmp(state, "s1", 2) == 0
                                         ? KAMAK_STR("confirmed")
                                         : KAMAK_STR("bad state"));
}

static kamak_server *e2e_server(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("srv");
    o.info.version = KAMAK_STR("1");
    o.list_changed = KAMAK_LIST_TOOLS;
    o.logging = true;
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return NULL;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("echo");
    t.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"region\":{\"type\":"
                               "\"string\",\"x-mcp-header\":\"Region\"},\"n\":{\"type\":"
                               "\"integer\",\"x-mcp-header\":\"N\"}}}");
    t.fn = h_echo;
    kamak_status st = kamak_server_add_tool(srv, &t);
    kamak_tool_def t2 = KAMAK_TOOL_DEF_INIT;
    t2.name = KAMAK_STR("confirm");
    t2.fn = h_confirm;
    if (st == KAMAK_OK) {
        st = kamak_server_add_tool(srv, &t2);
    }
    if (st == KAMAK_OK) {
        st = kamak_server_start(srv);
    }
    if (st != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

static kamak_client *e2e_client(kamak_server *srv, bool http, const kamak_allocator *alloc)
{
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    if (kamak_memory_transport_create(srv, http, &tr) != KAMAK_OK) {
        return NULL;
    }
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.allocator = alloc;
    o.info.name = KAMAK_STR("e2e");
    o.info.version = KAMAK_STR("1");
    o.on_elicit = on_elicit;
    kamak_client *c = NULL;
    return kamak_client_create(&o, &tr, &c) == KAMAK_OK ? c : NULL;
}

static char g_complete_seen[160];

/* Answers completion/complete with what it was asked, so the test sees the params arrive. */
static kamak_status h_complete(kamak_call *call, void *user)
{
    (void)user;
    kamak_str name;
    kamak_str value;
    kamak_call_completion_argument(call, &name, &value);
    kamak_str region;
    if (kamak_json_get_string(kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("region")),
                              &region) != KAMAK_OK) {
        region = KAMAK_STR("");
    }
    kamak_str desc;
    if (kamak_json_get_string(
            kamak_json_obj_get(kamak_call_client_info(call), KAMAK_STR("description")), &desc) !=
        KAMAK_OK) {
        desc = KAMAK_STR("");
    }
    snprintf(g_complete_seen, sizeof g_complete_seen, "%s|%.*s|%.*s=%.*s|%.*s|%.*s",
             kamak_call_completion_is_prompt(call) ? "prompt" : "resource",
             (int)kamak_call_name(call).len, kamak_call_name(call).ptr, (int)name.len, name.ptr,
             (int)value.len, value.ptr, (int)region.len, region.ptr, (int)desc.len, desc.ptr);
    kamak_status st = kamak_call_add_completion(call, KAMAK_STR("paris"));
    return st == KAMAK_OK ? kamak_call_set_completion_total(call, 1, false) : st;
}

/* Description and icons of both implementations travel; completion/complete has a starter. */
UTEST(client, completion_and_implementation_details)
{
    kamak_server_options so = KAMAK_SERVER_OPTIONS_INIT;
    so.info.name = KAMAK_STR("srv");
    so.info.version = KAMAK_STR("1");
    so.info.description = KAMAK_STR("A test server");
    so.info.icons = KAMAK_STR("[{\"src\":\"https://example.com/s.png\",\"sizes\":[\"48x48\"]}]");
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&so, &srv));
    ASSERT_EQ(KAMAK_OK, kamak_server_set_completion(srv, h_complete, NULL));
    kamak_prompt_def pd = KAMAK_PROMPT_DEF_INIT;
    pd.name = KAMAK_STR("weather");
    pd.fn = h_complete;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_prompt(srv, &pd));
    kamak_resource_template_def td = KAMAK_RESOURCE_TEMPLATE_DEF_INIT;
    td.uri_template = KAMAK_STR("file:///{path}");
    td.name = KAMAK_STR("files");
    td.fn = h_complete;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_resource_template(srv, &td));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    /* Icons are checked like those of tools: an array of objects with a `src`. */
    kamak_server *bad = NULL;
    so.info.icons = KAMAK_STR("[{\"sizes\":[]}]");
    EXPECT_NE(KAMAK_OK, kamak_server_create(&so, &bad));
    so.info.icons = KAMAK_STR("{}");
    EXPECT_NE(KAMAK_OK, kamak_server_create(&so, &bad));
    EXPECT_TRUE(bad == NULL);

    for (int http = 0; http < 2; http++) {
        kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
        ASSERT_EQ(KAMAK_OK, kamak_memory_transport_create(srv, http != 0, &tr));
        kamak_client_options co = KAMAK_CLIENT_OPTIONS_INIT;
        co.info.name = KAMAK_STR("e2e");
        co.info.version = KAMAK_STR("1");
        co.info.description = KAMAK_STR("A test client");
        co.info.icons = KAMAK_STR("[{\"src\":\"data:image/png;base64,AA==\"}]");
        kamak_client *c = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_client_create(&co, &tr, &c));

        kamak_client_request *rq = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
        EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
        kamak_client_request_free(rq);
        const kamak_json *info = kamak_client_server_info(c);
        kamak_str t = KAMAK_STR("");
        EXPECT_EQ(KAMAK_OK,
                  kamak_json_get_string(kamak_json_obj_get(info, KAMAK_STR("description")), &t));
        EXPECT_TRUE(kamak_str_eq(t, KAMAK_STR("A test server")));
        const kamak_json *icon =
            kamak_json_arr_get(kamak_json_obj_get(info, KAMAK_STR("icons")), 0);
        EXPECT_EQ(KAMAK_OK, kamak_json_get_string(kamak_json_obj_get(icon, KAMAK_STR("src")), &t));
        EXPECT_TRUE(kamak_str_eq(t, KAMAK_STR("https://example.com/s.png")));

        g_complete_seen[0] = '\0';
        ASSERT_EQ(KAMAK_OK, kamak_client_complete(c, true, KAMAK_STR("weather"), KAMAK_STR("city"),
                                                  KAMAK_STR("pa"), KAMAK_STR("{\"region\":\"eu\"}"),
                                                  NULL, &rq));
        EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
        EXPECT_STREQ("prompt|weather|city=pa|eu|A test client", g_complete_seen);
        const kamak_json *cmp =
            kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("completion"));
        EXPECT_EQ(KAMAK_OK,
                  kamak_json_get_string(
                      kamak_json_arr_get(kamak_json_obj_get(cmp, KAMAK_STR("values")), 0), &t));
        EXPECT_TRUE(kamak_str_eq(t, KAMAK_STR("paris")));
        kamak_client_request_free(rq);
        ASSERT_EQ(KAMAK_OK,
                  kamak_client_complete(c, false, KAMAK_STR("file:///{path}"), KAMAK_STR("path"),
                                        KAMAK_STR(""), KAMAK_STR(""), NULL, &rq));
        EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
        EXPECT_STREQ("resource|file:///{path}|path=||A test client", g_complete_seen);
        kamak_client_request_free(rq);

        /* Refused before anything is sent. */
        rq = (kamak_client_request *)&rq;
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
                  kamak_client_complete(c, true, KAMAK_STR(""), KAMAK_STR("city"), KAMAK_STR(""),
                                        KAMAK_STR(""), NULL, &rq));
        EXPECT_TRUE(rq == NULL);
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
                  kamak_client_complete(c, true, KAMAK_STR("weather"), KAMAK_STR(""), KAMAK_STR(""),
                                        KAMAK_STR(""), NULL, &rq));
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
                  kamak_client_complete(c, true, KAMAK_STR("weather"), KAMAK_STR("city"),
                                        KAMAK_STR(""), KAMAK_STR("[1]"), NULL, &rq));
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
                  kamak_client_complete(NULL, true, KAMAK_STR("weather"), KAMAK_STR("city"),
                                        KAMAK_STR(""), KAMAK_STR(""), NULL, &rq));
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
                  kamak_client_complete(c, true, KAMAK_STR("weather"), KAMAK_STR("city"),
                                        KAMAK_STR(""), KAMAK_STR(""), NULL, NULL));
        kamak_client_destroy(c);
    }

    /* A client's icons are checked at create. */
    const char *const bad_icons[] = {"[{\"src\":1}]", "[1]", "{}", "[", "\"x\""};
    for (size_t i = 0; i < sizeof bad_icons / sizeof bad_icons[0]; i++) {
        kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
        ASSERT_EQ(KAMAK_OK, kamak_memory_transport_create(srv, false, &tr));
        kamak_client_options co = KAMAK_CLIENT_OPTIONS_INIT;
        co.info.name = KAMAK_STR("e2e");
        co.info.version = KAMAK_STR("1");
        co.info.icons = kamak_str_from_cstr(bad_icons[i]);
        kamak_client *c = NULL;
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_create(&co, &tr, &c));
        EXPECT_TRUE(c == NULL);
    }
    kamak_server_destroy(srv);
}

static size_t bytes_not(const void *p, size_t n, unsigned char v)
{
    size_t bad = 0;
    for (size_t i = 0; i < n; i++) {
        bad += ((const unsigned char *)p)[i] != v;
    }
    return bad;
}

/* A transport constructor writes only the struct_size bytes its caller set, so an older, shorter
 * kamak_client_transport is never written past its end, and refuses a struct_size of 0. */
UTEST(client, transport_constructors_write_only_the_callers_struct_size)
{
    kamak_server *srv = e2e_server();
    ASSERT_TRUE(srv != NULL);
    struct {
        kamak_client_transport tr;
        unsigned char after[32];
    } box;
    memset(&box, 0xAB, sizeof box);
    box.tr.struct_size = 0; /* not initialized with KAMAK_CLIENT_TRANSPORT_INIT */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_memory_transport_create(srv, false, &box.tr));
    EXPECT_EQ(0u, bytes_not((const char *)&box + 4, sizeof box - 4, 0xAB));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_memory_transport_create(srv, false, NULL));

    /* A caller built when the struct ended before `session`. */
    size_t old = offsetof(kamak_client_transport, session);
    box.tr.struct_size = (uint32_t)old;
    ASSERT_EQ(KAMAK_OK, kamak_memory_transport_create(srv, false, &box.tr));
    EXPECT_EQ(old, (size_t)box.tr.struct_size);
    EXPECT_EQ(0u, bytes_not((const char *)&box + old, sizeof box - old, 0xAB));
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("old");
    o.info.version = KAMAK_STR("1");
    kamak_client *c = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &box.tr, &c)); /* the short transport works */
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);

    /* A caller built against a newer, longer struct: this library's part is filled in. */
    memset(&box, 0xAB, sizeof box);
    box.tr.struct_size = (uint32_t)sizeof box;
    ASSERT_EQ(KAMAK_OK, kamak_memory_transport_create(srv, false, &box.tr));
    EXPECT_EQ(sizeof box.tr, (size_t)box.tr.struct_size);
    EXPECT_EQ(0u, bytes_not(box.after, sizeof box.after, 0xAB));
    box.tr.destroy(box.tr.ctx);
    kamak_server_destroy(srv);
}

static bool text_is(const kamak_client_request *rq, const char *want)
{
    const kamak_json *content =
        kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("content"));
    kamak_str t;
    return kamak_json_get_string(
               kamak_json_obj_get(kamak_json_arr_get(content, 0), KAMAK_STR("text")), &t) ==
               KAMAK_OK &&
           kamak_str_eq(t, kamak_str_from_cstr(want));
}

static void e2e_run(int *utest_result, bool http)
{
    kamak_server *srv = e2e_server();
    ASSERT_TRUE(srv != NULL);
    kamak_client *c = e2e_client(srv, http, NULL);
    ASSERT_TRUE(c != NULL);
    g_input_status = KAMAK_OK;
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_EQ(2u, kamak_json_size(
                      kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("tools"))));
    kamak_client_request_free(rq);
    /* The server validates Mcp-Param-* against the body (over HTTP). */
    g_progress[0] = 0;
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_progress;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("echo"),
                                               KAMAK_STR("{\"region\":\"\xe4\xb8\x96\xe7\x95\x8c\","
                                                         "\"n\":42}"),
                                               &o, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(text_is(rq, "\xe4\xb8\x96\xe7\x95\x8c"));
    EXPECT_EQ(1.0, g_progress[0]);
    kamak_client_request_free(rq);
    /* Multi round-trip with sealed state. */
    g_inputs = 0;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("confirm"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(text_is(rq, "confirmed"));
    EXPECT_EQ(1, g_inputs);
    kamak_client_request_free(rq);
    /* Unknown tool: a JSON-RPC error. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("nope"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_wait(rq));
    EXPECT_EQ(-32602, kamak_client_request_error_code(rq));
    kamak_client_request_free(rq);
    /* A subscription: acknowledgement, a notification, then cancellation. */
    g_note[0] = '\0';
    kamak_listen_filter f = KAMAK_LISTEN_FILTER_INIT;
    f.tools_list_changed = true;
    o.on_progress = NULL;
    o.on_notification = on_note;
    ASSERT_EQ(KAMAK_OK, kamak_client_listen(c, &f, &o, &rq));
    for (int i = 0; i < 100 && !has(g_note, "acknowledged"); i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 10));
    }
    EXPECT_STREQ("rq:notifications/subscriptions/acknowledged", g_note);
    ASSERT_EQ(KAMAK_OK, kamak_server_remove_tool(srv, KAMAK_STR("confirm")));
    for (int i = 0; i < 100 && !has(g_note, "list_changed"); i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 10));
    }
    EXPECT_STREQ("rq:notifications/tools/list_changed", g_note);
    kamak_client_request_cancel(rq);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    kamak_server_destroy(srv);
}

UTEST(client_e2e, http)
{
    e2e_run(utest_result, true);
}

UTEST(client_e2e, stdio)
{
    e2e_run(utest_result, false);
}

/* The server adds an x-mcp-header after the client listed the tool: refresh, then retry. */
UTEST(client_e2e, header_mismatch_after_a_schema_change)
{
    kamak_server *srv = e2e_server();
    ASSERT_TRUE(srv != NULL);
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("geo");
    t.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"region\":{\"type\":"
                               "\"string\"}}}");
    t.fn = h_echo;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    kamak_client *c = e2e_client(srv, true, NULL);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_server_remove_tool(srv, KAMAK_STR("geo")));
    t.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"region\":{\"type\":"
                               "\"string\",\"x-mcp-header\":\"Region\"}}}");
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("geo"),
                                               KAMAK_STR("{\"region\":\"eu\"}"), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(text_is(rq, "eu"));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    kamak_server_destroy(srv);
}

UTEST(client_e2e, oom_sweep)
{
    kamak_server *srv = e2e_server();
    ASSERT_TRUE(srv != NULL);
    test_alloc ta;
    test_alloc_init(&ta, -1);
    bool completed = false;
    for (long k = 0; k < 2000 && !completed; k++) {
        ta.fail_at = ta.calls + k;
        long failures = ta.failures;
        kamak_client *c = e2e_client(srv, true, &ta.base);
        if (c != NULL) {
            g_input_status = KAMAK_OK;
            kamak_client_request *rq = NULL;
            if (kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq) == KAMAK_OK) {
                (void)kamak_client_wait(rq);
                kamak_client_request_free(rq);
            }
            if (kamak_client_call_tool(c, KAMAK_STR("confirm"), KAMAK_STR(""), NULL, &rq) ==
                KAMAK_OK) {
                kamak_status st = kamak_client_wait(rq);
                if (ta.failures == failures) {
                    EXPECT_EQ(KAMAK_OK, st);
                    completed = true;
                }
                kamak_client_request_free(rq);
            }
            kamak_client_destroy(c);
        }
        EXPECT_EQ(0, ta.live);
    }
    EXPECT_TRUE(completed);
    kamak_server_destroy(srv);
}

/* ------------------------------------------------------------------------- */
/* Eras: the probe, the initialize handshake and the legacy session           */
/* ------------------------------------------------------------------------- */

static const kamak_str dual[] = {{KAMAK_PROTOCOL_LATEST, sizeof KAMAK_PROTOCOL_LATEST - 1},
                                 {KAMAK_PROTOCOL_2025_11_25, sizeof KAMAK_PROTOCOL_2025_11_25 - 1}};
static const kamak_str legacy_only[] = {
    {KAMAK_PROTOCOL_2025_11_25, sizeof KAMAK_PROTOCOL_2025_11_25 - 1}};

static kamak_client *make_era_client(script *s, unsigned flags, const kamak_str *versions, size_t n)
{
    g_versions = versions;
    g_version_count = n;
    kamak_client *c = make_client(s, flags, true);
    g_versions = modern_only;
    g_version_count = 1;
    g_session[0] = '\0';
    g_session_calls = 0;
    return c;
}

static const char init_ok[] =
    "\"result\":{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{\"tools\":{}},"
    "\"serverInfo\":{\"name\":\"old\",\"version\":\"9\"},\"instructions\":\"hi\"}";

UTEST(client_era, http_4xx_falls_back_to_initialize)
{
    script s;
    kamak_client *c = make_era_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, dual, 2);
    ASSERT_TRUE(c != NULL);
    /* The probe, not tools/list, goes first. */
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    ASSERT_EQ(1u, s.count);
    EXPECT_TRUE(has(s.msgs[0].body, "\"method\":\"server/discover\""));
    EXPECT_STREQ("2026-07-28", hdr_of(&s.msgs[0], "MCP-Protocol-Version"));
    EXPECT_FALSE(kamak_client_request_done(rq));
    /* A 400 without a modern error body: legacy. */
    kamak_client_exchange_end(c, s.msgs[0].exchange, KAMAK_ERR_IO, 400);
    ASSERT_EQ(2u, s.count);
    EXPECT_TRUE(has(s.msgs[1].body, "\"method\":\"initialize\""));
    EXPECT_TRUE(has(s.msgs[1].body, "\"protocolVersion\":\"2025-11-25\""));
    EXPECT_TRUE(has(s.msgs[1].body, "\"clientInfo\":{\"name\":\"test-client\""));
    EXPECT_TRUE(has(s.msgs[1].body, "\"capabilities\":{\"elicitation\":{\"form\":{}}}"));
    EXPECT_FALSE(has(s.msgs[1].body, "_meta"));
    EXPECT_EQ(0u, s.msgs[1].hcount);
    ASSERT_EQ(KAMAK_OK, reply(&s, 1, init_ok));
    /* initialized, then the queued request in the legacy shape. */
    ASSERT_EQ(4u, s.count);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", s.msgs[2].body);
    EXPECT_EQ(0u, s.msgs[2].exchange);
    EXPECT_STREQ("2025-11-25", hdr_of(&s.msgs[2], "MCP-Protocol-Version"));
    EXPECT_TRUE(has(s.msgs[3].body, "\"method\":\"tools/list\",\"params\":{}"));
    EXPECT_EQ(1u, s.msgs[3].hcount);
    EXPECT_STREQ("2025-11-25", hdr_of(&s.msgs[3], "MCP-Protocol-Version"));
    EXPECT_STREQ("2025-11-25", g_session);
    EXPECT_STREQ("2025-11-25", kamak_client_protocol_version(c).ptr);
    kamak_str instr = kamak_client_server_instructions(c);
    EXPECT_TRUE(kamak_str_eq(instr, KAMAK_STR("hi")));
    EXPECT_TRUE(kamak_json_obj_get(kamak_client_server_capabilities(c), KAMAK_STR("tools")) !=
                NULL);
    /* A legacy result has no resultType: complete, and never cached. */
    ASSERT_EQ(KAMAK_OK, reply(&s, 3, "\"result\":{\"tools\":[]}"));
    EXPECT_EQ(KAMAK_OK, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    /* The era is kept: the next request goes straight out. */
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    ASSERT_EQ(5u, s.count);
    EXPECT_TRUE(has(s.msgs[4].body, "\"method\":\"ping\""));
    /* Cancelling sends notifications/cancelled even over HTTP (and closes the stream). */
    kamak_client_request_cancel(rq);
    ASSERT_EQ(6u, s.count);
    EXPECT_TRUE(has(s.msgs[5].body, "notifications/cancelled"));
    EXPECT_EQ(1u, s.cancel_count);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, discover_result_keeps_the_client_modern)
{
    script s;
    kamak_client *c = make_era_client(&s, 0, dual, 2);
    ASSERT_TRUE(c != NULL);
    /* The application's own discover is the probe. */
    kamak_client_request *d = NULL;
    kamak_client_request *t = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &d));
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &t));
    ASSERT_EQ(1u, s.count);
    ASSERT_EQ(KAMAK_OK, reply(&s, 0,
                              "\"result\":{\"supportedVersions\":[\"2026-07-28\"],\"capabilities\":"
                              "{\"tools\":{}},\"_meta\":{\"io.modelcontextprotocol/serverInfo\":"
                              "{\"name\":\"new\",\"version\":\"1\"}}}"));
    EXPECT_EQ(KAMAK_OK, kamak_client_request_status(d));
    ASSERT_EQ(2u, s.count);
    EXPECT_TRUE(has(s.msgs[1].body, "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\""));
    kamak_str name = {NULL, 0};
    EXPECT_EQ(KAMAK_OK,
              kamak_json_get_string(
                  kamak_json_obj_get(kamak_client_server_info(c), KAMAK_STR("name")), &name));
    EXPECT_TRUE(kamak_str_eq(name, KAMAK_STR("new")));
    kamak_client_request_free(d);
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, unsupported_version_error_is_modern)
{
    script s;
    static const kamak_str two_modern[] = {
        {"2027-01-01", 10}, {"2026-07-28", 10}, {"2025-11-25", 10}};
    kamak_client *c = make_era_client(&s, 0, two_modern, 3);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *t = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &t));
    ASSERT_EQ(1u, s.count);
    EXPECT_TRUE(has(s.msgs[0].body, "\"io.modelcontextprotocol/protocolVersion\":\"2027-01-01\""));
    ASSERT_EQ(KAMAK_OK,
              reply(&s, 0,
                    "\"error\":{\"code\":-32022,\"message\":\"x\",\"data\":{\"supported\":"
                    "[\"2026-07-28\"],\"requested\":\"2027-01-01\"}}"));
    /* The engine's probe retried once with 2026-07-28 ... */
    ASSERT_EQ(2u, s.count);
    EXPECT_TRUE(has(s.msgs[1].body, "\"method\":\"server/discover\""));
    EXPECT_TRUE(has(s.msgs[1].body, "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\""));
    ASSERT_EQ(KAMAK_OK, reply(&s, 1,
                              "\"result\":{\"supportedVersions\":[\"2026-07-28\"],"
                              "\"capabilities\":{}}"));
    /* ... then sent tools/list in the modern shape. */
    ASSERT_EQ(3u, s.count);
    EXPECT_TRUE(has(s.msgs[2].body, "\"method\":\"tools/list\""));
    EXPECT_TRUE(has(s.msgs[2].body, "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\""));
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, stdio_probe_errors_and_timeouts_mean_legacy)
{
    /* Any other JSON-RPC error: legacy; the application's discover gets UNSUPPORTED. */
    script s;
    kamak_client *c = make_era_client(&s, 0, dual, 2);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *d = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &d));
    ASSERT_EQ(KAMAK_OK, reply(&s, 0, "\"error\":{\"code\":-32601,\"message\":\"no\"}"));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_request_status(d));
    ASSERT_EQ(2u, s.count);
    EXPECT_TRUE(has(s.msgs[1].body, "\"method\":\"initialize\""));
    kamak_client_request_free(d);
    kamak_client_destroy(c);
    script_free(&s);

    /* A malformed DiscoverResult: legacy. */
    c = make_era_client(&s, 0, dual, 2);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *t = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &t));
    ASSERT_EQ(KAMAK_OK, reply(&s, 0, "\"result\":{}"));
    ASSERT_EQ(2u, s.count);
    EXPECT_TRUE(has(s.msgs[1].body, "\"method\":\"initialize\""));
    /* initialize fails: the queued request fails with UNSUPPORTED. */
    ASSERT_EQ(KAMAK_OK, reply(&s, 1, "\"error\":{\"code\":-32600,\"message\":\"nope\"}"));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_request_status(t));
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);

    /* No answer within the probe timeout: legacy. */
    c = make_era_client(&s, 0, dual, 2);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &t));
    g_now += 30001;
    EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 0));
    ASSERT_EQ(3u, s.count); /* discover, its cancellation, initialize */
    EXPECT_TRUE(has(s.msgs[1].body, "notifications/cancelled"));
    EXPECT_TRUE(has(s.msgs[2].body, "\"method\":\"initialize\""));
    /* The server picks a version the client does not know. */
    ASSERT_EQ(KAMAK_OK, reply(&s, 2,
                              "\"result\":{\"protocolVersion\":\"2024-11-05\","
                              "\"capabilities\":{},\"serverInfo\":{\"name\":\"a\","
                              "\"version\":\"1\"}}"));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_request_status(t));
    EXPECT_EQ(3u, s.count); /* no initialized */
    kamak_client_request_free(t);
    /* That is final: later requests fail at once, and nothing more is sent. */
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &t));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_request_status(t));
    EXPECT_EQ(3u, s.count);
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);

    /* A broken connection is not a legacy signal. */
    c = make_era_client(&s, 0, dual, 2);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &t));
    kamak_client_transport_closed(c, KAMAK_ERR_IO);
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_request_status(t));
    EXPECT_EQ(1u, s.count);
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, freeing_the_probing_discover_keeps_the_probe)
{
    script s;
    kamak_client *c = make_era_client(&s, 0, dual, 2);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *d = NULL;
    kamak_client_request *t = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &d));
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &t));
    kamak_client_request_free(d); /* the engine finishes it */
    EXPECT_EQ(1u, s.count);
    ASSERT_EQ(KAMAK_OK, reply(&s, 0,
                              "\"result\":{\"supportedVersions\":[\"2026-07-28\"],"
                              "\"capabilities\":{}}"));
    ASSERT_EQ(2u, s.count);
    EXPECT_TRUE(has(s.msgs[1].body, "tools/list"));
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, legacy_server_requests_and_session_expiry)
{
    script s;
    kamak_client *c = make_era_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, legacy_only, 1);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *t = NULL;
    /* Legacy only: no probe. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), NULL, &t));
    ASSERT_EQ(1u, s.count);
    EXPECT_TRUE(has(s.msgs[0].body, "\"method\":\"initialize\""));
    ASSERT_EQ(KAMAK_OK, reply(&s, 0, init_ok));
    ASSERT_EQ(3u, s.count);
    uint64_t ex = s.msgs[2].exchange;
    /* ping from the server, on the call's stream: answered by the engine. */
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, ex,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":\"p\","
                                                       "\"method\":\"ping\"}")));
    ASSERT_EQ(4u, s.count);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"id\":\"p\",\"result\":{}}", s.msgs[3].body);
    EXPECT_STREQ("2025-11-25", hdr_of(&s.msgs[3], "MCP-Protocol-Version"));
    /* A method without a callback: -32601. */
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, ex,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":5,"
                                                       "\"method\":\"roots/list\"}")));
    ASSERT_EQ(5u, s.count);
    EXPECT_TRUE(has(s.msgs[4].body, "\"id\":5,\"error\":{\"code\":-32601"));
    /* elicitation/create goes to on_elicit, answered at once. */
    g_inputs = 0;
    ASSERT_EQ(KAMAK_OK,
              kamak_client_deliver(c, ex,
                                   KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":"
                                             "\"elicitation/create\",\"params\":{\"mode\":"
                                             "\"form\",\"message\":\"m\",\"requestedSchema\":"
                                             "{\"type\":\"object\"}}}")));
    EXPECT_EQ(1, g_inputs);
    EXPECT_STREQ("", g_last_input);
    ASSERT_EQ(6u, s.count);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"id\":6,\"result\":{\"action\":\"accept\",\"content\":"
                 "{\"ok\":true}}}",
                 s.msgs[5].body);
    /* ... or later; then the server cancels it and the answer is dropped. */
    g_input_status = KAMAK_PENDING;
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, ex,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":"
                                                       "\"elicitation/create\",\"params\":{}}")));
    ASSERT_TRUE(g_held != NULL);
    EXPECT_TRUE(kamak_client_input_request(g_held) == t);
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, 0,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":"
                                                       "\"notifications/cancelled\",\"params\":"
                                                       "{\"requestId\":7}}")));
    EXPECT_EQ(KAMAK_OK, kamak_client_input_respond(g_held, KAMAK_STR("{\"action\":\"cancel\"}")));
    EXPECT_EQ(6u, s.count);
    /* A pending one answered with an error. */
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, 0,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":"
                                                       "\"elicitation/create\",\"params\":{}}")));
    EXPECT_TRUE(kamak_client_input_request(g_held) == NULL);
    kamak_client_input_fail(g_held, KAMAK_ERR_CANCELLED);
    ASSERT_EQ(7u, s.count);
    EXPECT_TRUE(has(s.msgs[6].body, "\"id\":8,\"error\":{\"code\":-32603"));
    /* One still pending when the client is destroyed is freed with it. */
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, 0,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":"
                                                       "\"elicitation/create\",\"params\":{}}")));
    /* 404: the session expired; a new initialize, then the call again. */
    kamak_client_exchange_end(c, ex, KAMAK_ERR_IO, 404);
    EXPECT_FALSE(kamak_client_request_done(t));
    EXPECT_STREQ("", g_session);
    ASSERT_EQ(8u, s.count);
    EXPECT_TRUE(has(s.msgs[7].body, "\"method\":\"initialize\""));
    ASSERT_EQ(KAMAK_OK, reply(&s, 7, init_ok));
    ASSERT_EQ(10u, s.count);
    EXPECT_TRUE(has(s.msgs[9].body, "\"method\":\"tools/call\""));
    /* A second 404 fails the request. */
    kamak_client_exchange_end(c, s.msgs[9].exchange, KAMAK_ERR_IO, 404);
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_request_status(t));
    EXPECT_EQ(404, kamak_client_request_http_status(t));
    EXPECT_EQ(3, g_session_calls);
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, concurrent_404s_wait_for_one_new_session)
{
    script s;
    kamak_client *c = make_era_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, legacy_only, 1);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *t1 = NULL;
    kamak_client_request *t2 = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("a"), KAMAK_STR(""), NULL, &t1));
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("b"), KAMAK_STR(""), NULL, &t2));
    ASSERT_EQ(KAMAK_OK, reply(&s, 0, init_ok));
    ASSERT_EQ(4u, s.count); /* initialize, initialized, both calls */
    EXPECT_TRUE(has(s.msgs[2].body, "\"name\":\"b\""));
    EXPECT_TRUE(has(s.msgs[3].body, "\"name\":\"a\""));
    /* Both calls hit the expired session; one new initialize serves both. */
    kamak_client_exchange_end(c, s.msgs[2].exchange, KAMAK_ERR_IO, 404);
    ASSERT_EQ(5u, s.count);
    EXPECT_TRUE(has(s.msgs[4].body, "\"method\":\"initialize\""));
    kamak_client_exchange_end(c, s.msgs[3].exchange, KAMAK_ERR_IO, 404);
    EXPECT_FALSE(kamak_client_request_done(t1));
    EXPECT_EQ(5u, s.count);
    ASSERT_EQ(KAMAK_OK, reply(&s, 4, init_ok));
    ASSERT_EQ(8u, s.count);
    EXPECT_TRUE(has(s.msgs[6].body, "\"name\":\"b\""));
    EXPECT_TRUE(has(s.msgs[7].body, "\"name\":\"a\""));
    ASSERT_EQ(KAMAK_OK, reply(&s, 6, "\"result\":{\"content\":[]}"));
    ASSERT_EQ(KAMAK_OK, reply(&s, 7, "\"result\":{\"content\":[]}"));
    EXPECT_EQ(KAMAK_OK, kamak_client_request_status(t1));
    EXPECT_EQ(KAMAK_OK, kamak_client_request_status(t2));
    kamak_client_request_free(t1);
    kamak_client_request_free(t2);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, ping_before_initialized_is_answered)
{
    script s;
    kamak_client *c = make_era_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, legacy_only, 1);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *t = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &t));
    ASSERT_EQ(1u, s.count);
    uint64_t ex = s.msgs[0].exchange;
    /* 2025-11-25 lets the server ping before initialized. */
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, ex,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":\"p\","
                                                       "\"method\":\"ping\"}")));
    ASSERT_EQ(2u, s.count);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"id\":\"p\",\"result\":{}}", s.msgs[1].body);
    EXPECT_TRUE(hdr_of(&s.msgs[1], "MCP-Protocol-Version") == NULL);
    /* Anything else is refused, even with a callback; notifications get nothing. */
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, ex,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":"
                                                       "\"elicitation/create\",\"params\":{}}")));
    ASSERT_EQ(3u, s.count);
    EXPECT_TRUE(has(s.msgs[2].body, "\"id\":3,\"error\":{\"code\":-32601"));
    ASSERT_EQ(KAMAK_OK,
              kamak_client_deliver(c, ex, KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":\"ping\"}")));
    EXPECT_EQ(3u, s.count);
    EXPECT_EQ(0, g_inputs);
    ASSERT_EQ(KAMAK_OK, reply(&s, 0, init_ok));
    ASSERT_EQ(5u, s.count);
    EXPECT_TRUE(has(s.msgs[4].body, "\"method\":\"tools/list\""));
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);
}

static const kamak_str batch_versions[] = {
    {KAMAK_PROTOCOL_2025_11_25, sizeof KAMAK_PROTOCOL_2025_11_25 - 1},
    {KAMAK_PROTOCOL_2025_03_26, sizeof KAMAK_PROTOCOL_2025_03_26 - 1}};

/* A client in a session of the given revision, with two pings in flight (s->msgs[2] and [3]). */
static kamak_client *batch_client(script *s, const char *version, kamak_client_request *rq[2],
                                  const kamak_client_request_options *o)
{
    kamak_client *c = make_era_client(s, KAMAK_CLIENT_TRANSPORT_HTTP, batch_versions, 2);
    char init[256];
    (void)snprintf(init, sizeof init,
                   "\"result\":{\"protocolVersion\":\"%s\",\"capabilities\":{},\"serverInfo\":{"
                   "\"name\":\"old\",\"version\":\"9\"}}",
                   version);
    if (c == NULL || kamak_client_ping(c, o, &rq[0]) != KAMAK_OK ||
        kamak_client_ping(c, o, &rq[1]) != KAMAK_OK || reply(s, 0, init) != KAMAK_OK ||
        s->count != 4) {
        kamak_client_destroy(c);
        return NULL;
    }
    return c;
}

/* Both answers, the last one sent first, around a ping of the server's and an invalid message. */
static const char *batch_of_answers(const script *s)
{
    static char buf[512];
    (void)snprintf(buf, sizeof buf,
                   "[{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"n\":2}},[],"
                   "{\"jsonrpc\":\"2.0\",\"id\":\"p\",\"method\":\"ping\"},"
                   "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"n\":1}}]",
                   id_of(&s->msgs[3]), id_of(&s->msgs[2]));
    return buf;
}

UTEST(client_era, batches_are_taken_in_2025_03_26)
{
    script s;
    kamak_client_request *rq[2] = {NULL, NULL};
    kamak_client *c = batch_client(&s, "2025-03-26", rq, NULL);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, 0, KAMAK_STR("[]")));
    EXPECT_EQ(4u, s.count);
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, 0, kamak_str_from_cstr(batch_of_answers(&s))));
    for (int i = 0; i < 2; i++) {
        ASSERT_TRUE(kamak_client_request_done(rq[i]));
        EXPECT_EQ(KAMAK_OK, kamak_client_request_status(rq[i]));
        int64_t n = 0;
        EXPECT_EQ(KAMAK_OK,
                  kamak_json_get_int64(
                      kamak_json_obj_get(kamak_client_request_result(rq[i]), KAMAK_STR("n")), &n));
        EXPECT_EQ(2 - i, (int)n); /* the newest request was sent first */
        kamak_client_request_free(rq[i]);
    }
    ASSERT_EQ(5u, s.count);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"id\":\"p\",\"result\":{}}", s.msgs[4].body);
    kamak_client_destroy(c);
    script_free(&s);

    /* Nowhere else. */
    c = batch_client(&s, "2025-11-25", rq, NULL);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, 0, kamak_str_from_cstr(batch_of_answers(&s))));
    EXPECT_FALSE(kamak_client_request_done(rq[0]));
    EXPECT_FALSE(kamak_client_request_done(rq[1]));
    EXPECT_EQ(4u, s.count);
    kamak_client_request_free(rq[0]);
    kamak_client_request_free(rq[1]);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, scripted_transport_session_hook)
{
    /* Without the session hook nothing breaks (stdio transports). */
    script s;
    memset(&s, 0, sizeof s);
    kamak_client *c = make_era_client(&s, 0, legacy_only, 1);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *t = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_set_log_level(c, KAMAK_LOG_WARNING, NULL, &t));
    ASSERT_EQ(KAMAK_OK, reply(&s, 0, init_ok));
    ASSERT_EQ(3u, s.count);
    EXPECT_TRUE(has(s.msgs[2].body, "\"method\":\"logging/setLevel\",\"params\":{\"level\":"
                                    "\"warning\"}"));
    EXPECT_EQ(0u, s.msgs[2].hcount);
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);
}

static kamak_client *legacy_e2e_client(kamak_server *srv, const kamak_str *versions, size_t n)
{
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    if (kamak_memory_transport_create(srv, false, &tr) != KAMAK_OK) {
        return NULL;
    }
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("e2e");
    o.info.version = KAMAK_STR("1");
    o.on_elicit = on_elicit;
    o.on_notification = on_note;
    o.versions = versions;
    o.version_count = n;
    kamak_client *c = NULL;
    return kamak_client_create(&o, &tr, &c) == KAMAK_OK ? c : NULL;
}

UTEST(client_e2e, legacy_session)
{
    kamak_server *srv = e2e_server();
    ASSERT_TRUE(srv != NULL);
    kamak_client *c = legacy_e2e_client(srv, legacy_only, 1);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_EQ(2u, kamak_json_size(
                      kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("tools"))));
    EXPECT_STREQ("2025-11-25", kamak_client_protocol_version(c).ptr);
    kamak_client_request_free(rq);
    /* Progress in the legacy shape. */
    g_progress[0] = 0;
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_progress;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("echo"),
                                               KAMAK_STR("{\"region\":\"eu\"}"), &o, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(text_is(rq, "eu"));
    EXPECT_EQ(1.0, g_progress[0]);
    kamak_client_request_free(rq);
    /* The server's input request arrives as elicitation/create, answered at once ... */
    g_inputs = 0;
    g_input_status = KAMAK_OK;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("confirm"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(text_is(rq, "confirmed"));
    EXPECT_EQ(1, g_inputs);
    kamak_client_request_free(rq);
    /* ... or later. */
    g_input_status = KAMAK_PENDING;
    g_held = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("confirm"), KAMAK_STR(""), NULL, &rq));
    for (int i = 0; i < 200 && g_held == NULL; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 10));
    }
    ASSERT_TRUE(g_held != NULL);
    EXPECT_EQ(KAMAK_OK,
              kamak_client_input_respond(g_held, KAMAK_STR("{\"action\":\"accept\","
                                                           "\"content\":{\"ok\":true}}")));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(text_is(rq, "confirmed"));
    kamak_client_request_free(rq);
    g_input_status = KAMAK_OK;
    /* ping, logging/setLevel; server/discover is not a method of the session. */
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_set_log_level(c, KAMAK_LOG_ERROR, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_wait(rq));
    EXPECT_EQ(-32601, kamak_client_request_error_code(rq));
    kamak_client_request_free(rq);
    /* list_changed reaches the client through the session's channel. */
    g_note[0] = '\0';
    ASSERT_EQ(KAMAK_OK, kamak_server_remove_tool(srv, KAMAK_STR("confirm")));
    for (int i = 0; i < 100 && !has(g_note, "list_changed"); i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 10));
    }
    EXPECT_STREQ("client:notifications/tools/list_changed", g_note);
    /* Cancelling a call that waits for the client. */
    kamak_tool_def t2 = KAMAK_TOOL_DEF_INIT;
    t2.name = KAMAK_STR("confirm");
    t2.fn = h_confirm;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t2));
    g_input_status = KAMAK_PENDING;
    g_held = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("confirm"), KAMAK_STR(""), NULL, &rq));
    for (int i = 0; i < 200 && g_held == NULL; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 10));
    }
    ASSERT_TRUE(g_held != NULL);
    kamak_client_request_cancel(rq);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    g_input_status = KAMAK_OK;
    kamak_client_destroy(c); /* frees the unanswered input request */
    kamak_server_destroy(srv);
}

UTEST(client_e2e, dual_client_against_a_legacy_only_server)
{
    kamak_server_options so = KAMAK_SERVER_OPTIONS_INIT;
    so.info.name = KAMAK_STR("old");
    so.info.version = KAMAK_STR("1");
    so.versions = legacy_only;
    so.version_count = 1;
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&so, &srv));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_client *c = legacy_e2e_client(srv, dual, 2);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq)); /* waits for initialize */
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    EXPECT_STREQ("2025-11-25", kamak_client_protocol_version(c).ptr);
    kamak_client_destroy(c);
    kamak_server_destroy(srv);
}

UTEST(client_e2e, dual_client_against_a_dual_server_stays_modern)
{
    kamak_server *srv = e2e_server();
    ASSERT_TRUE(srv != NULL);
    kamak_client *c = legacy_e2e_client(srv, dual, 2);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_STREQ("2026-07-28", kamak_client_protocol_version(c).ptr);
    EXPECT_TRUE(kamak_client_server_capabilities(c) != NULL);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    kamak_server_destroy(srv);
}

static kamak_status r_doc(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_resource_text(call, kamak_call_name(call), KAMAK_STR("text/plain"),
                                        KAMAK_STR("v1"));
}

UTEST(client_e2e, legacy_resource_subscriptions)
{
    kamak_server_options so = KAMAK_SERVER_OPTIONS_INIT;
    so.info.name = KAMAK_STR("srv");
    so.info.version = KAMAK_STR("1");
    so.resource_updates = true;
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&so, &srv));
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("test://doc");
    r.name = KAMAK_STR("doc");
    r.fn = r_doc;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_resource(srv, &r));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_client *c = legacy_e2e_client(srv, legacy_only, 1);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    /* Not subscribed: no notification. */
    ASSERT_EQ(KAMAK_OK, kamak_client_read_resource(c, KAMAK_STR("test://doc"), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    g_note[0] = '\0';
    ASSERT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("test://doc")));
    EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 20));
    EXPECT_STREQ("", g_note);
    /* Subscribed (twice: idempotent): one notification per update. */
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_client_subscribe_resource(c, KAMAK_STR("test://doc"), NULL, &rq));
        EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
        kamak_client_request_free(rq);
    }
    ASSERT_EQ(KAMAK_OK, kamak_client_subscribe_resource(c, KAMAK_STR("test://other"), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("test://doc")));
    for (int i = 0; i < 100 && g_note[0] == '\0'; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 10));
    }
    EXPECT_STREQ("client:notifications/resources/updated", g_note);
    /* Unsubscribed: quiet again. */
    ASSERT_EQ(KAMAK_OK, kamak_client_unsubscribe_resource(c, KAMAK_STR("test://doc"), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_unsubscribe_resource(c, KAMAK_STR("test://never"), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    g_note[0] = '\0';
    ASSERT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("test://doc")));
    EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 20));
    EXPECT_STREQ("", g_note);
    /* Invalid params. */
    ASSERT_EQ(KAMAK_OK, kamak_client_request_start(c, KAMAK_STR("resources/subscribe"),
                                                   KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_wait(rq));
    EXPECT_EQ(-32602, kamak_client_request_error_code(rq));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    kamak_server_destroy(srv);
}

/* ------------------------------------------------------------------------- */
/* Extra _meta, trace context and the deprecation hook                       */
/* ------------------------------------------------------------------------- */

#define TP_A "00-0af7651916cd43dd8448eb211c80319c-00f067aa0ba902b7-01"
#define TP_B "00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01"

static kamak_client_request_options traced(const char *meta, const char *traceparent)
{
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.meta = kamak_str_from_cstr(meta);
    o.trace.traceparent = kamak_str_from_cstr(traceparent);
    return o;
}

UTEST(client, request_meta_and_trace_context)
{
    script s;
    kamak_client *c = make_client(&s, KAMAK_CLIENT_TRANSPORT_HTTP, true);
    ASSERT_TRUE(c != NULL);
    /* The options' strings are copied: the caller's buffers may change. */
    char meta[] = "{\"com.example/flag\":true,\"note\":{\"a\":[1]}}";
    char tp[] = TP_A;
    char ts[] = "rojo=00f067aa0ba902b7";
    char bg[] = "userId=alice";
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.meta = kamak_str_from_cstr(meta);
    o.trace.traceparent = kamak_str_from_cstr(tp);
    o.trace.tracestate = kamak_str_from_cstr(ts);
    o.trace.baggage = kamak_str_from_cstr(bg);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), &o, &rq));
    memset(meta, 'x', sizeof meta - 1);
    memset(tp, 'x', sizeof tp - 1);
    memset(ts, 'x', sizeof ts - 1);
    memset(bg, 'x', sizeof bg - 1);
    ASSERT_EQ(1u, s.count);
    const char *body = s.msgs[0].body;
    EXPECT_TRUE(has(body, "\"com.example/flag\":true"));
    EXPECT_TRUE(has(body, "\"note\":{\"a\":[1]}"));
    EXPECT_TRUE(has(body, "\"traceparent\":\"" TP_A "\""));
    EXPECT_TRUE(has(body, "\"tracestate\":\"rojo=00f067aa0ba902b7\""));
    EXPECT_TRUE(has(body, "\"baggage\":\"userId=alice\""));
    EXPECT_TRUE(has(body, "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\""));
    /* Every round of the request carries them. */
    ASSERT_EQ(KAMAK_OK, reply(&s, 0,
                              "\"result\":{\"resultType\":\"input_required\","
                              "\"requestState\":\"st\"}"));
    ASSERT_EQ(2u, s.count);
    body = s.msgs[1].body;
    EXPECT_TRUE(has(body, "\"requestState\":\"st\""));
    EXPECT_TRUE(has(body, "\"com.example/flag\":true"));
    EXPECT_TRUE(has(body, "\"traceparent\":\"" TP_A "\""));
    EXPECT_TRUE(has(body, "\"baggage\":\"userId=alice\""));
    kamak_client_request_free(rq);

    /* The trace context is not part of the cache key. */
    kamak_client_request_options a = traced("", TP_A);
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), &a, &rq));
    ASSERT_EQ(3u, s.count);
    EXPECT_FALSE(has(s.msgs[2].body, "tracestate"));
    EXPECT_EQ(KAMAK_OK, reply(&s, 2,
                              "\"result\":{\"resultType\":\"complete\",\"ttlMs\":1000,"
                              "\"cacheScope\":\"private\",\"tools\":[]}"));
    kamak_client_request_free(rq);
    kamak_client_request_options b = traced("", TP_B);
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), &b, &rq));
    EXPECT_TRUE(kamak_client_request_cached(rq));
    EXPECT_EQ(3u, s.count);
    kamak_client_request_free(rq);

    /* Members of params._meta given by the application stay, under the engine's. */
    ASSERT_EQ(KAMAK_OK, kamak_client_request_start(c, KAMAK_STR("x/y"),
                                                   KAMAK_STR("{\"_meta\":{\"own\":1}}"), &a, &rq));
    EXPECT_TRUE(has(s.msgs[3].body, "\"own\":1"));
    EXPECT_TRUE(has(s.msgs[3].body, "\"traceparent\":\"" TP_A "\""));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, request_meta_and_trace_are_checked)
{
    script s;
    kamak_client *c = make_client(&s, 0, false);
    ASSERT_TRUE(c != NULL);
    static const char *const bad_meta[] = {
        "{\"progressToken\":1}",
        "{\"io.modelcontextprotocol/logLevel\":\"debug\"}",
        "{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\"}",
        "{\"traceparent\":\"" TP_A "\"}",
        "{\"baggage\":\"k=v\"}",
        "[1]",
        "\"text\"",
        "{",
    };
    kamak_client_request *rq = NULL;
    for (size_t i = 0; i < sizeof bad_meta / sizeof bad_meta[0]; i++) {
        kamak_client_request_options o = traced(bad_meta[i], NULL);
        rq = (kamak_client_request *)&s; /* must be reset */
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_ping(c, &o, &rq));
        EXPECT_TRUE(rq == NULL);
    }
    /* A tracestate needs a traceparent; syntax is checked; NULL with a length. */
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.trace.tracestate = KAMAK_STR("rojo=1");
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_ping(c, &o, &rq));
    o = traced("", "00-00000000000000000000000000000000-00f067aa0ba902b7-01");
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_ping(c, &o, &rq));
    o = (kamak_client_request_options)KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.meta = (kamak_str){NULL, 3};
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_ping(c, &o, &rq));
    o = (kamak_client_request_options)KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.trace.baggage = (kamak_str){NULL, 3};
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_ping(c, &o, &rq));
    EXPECT_EQ(0u, s.count);
    /* An empty object is fine. */
    o = traced("{}", NULL);
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, &o, &rq));
    EXPECT_EQ(1u, s.count);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, legacy_requests_carry_meta_and_trace_context)
{
    script s;
    kamak_client *c = make_era_client(&s, 0, legacy_only, 1);
    ASSERT_TRUE(c != NULL);
    kamak_client_request_options o = traced("{\"com.example/flag\":true}", TP_A);
    o.trace.baggage = KAMAK_STR("k=v");
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), &o, &rq));
    ASSERT_EQ(1u, s.count);
    EXPECT_TRUE(has(s.msgs[0].body, "\"method\":\"initialize\""));
    EXPECT_FALSE(has(s.msgs[0].body, "traceparent"));
    ASSERT_EQ(KAMAK_OK, reply(&s, 0, init_ok));
    ASSERT_EQ(3u, s.count);
    const char *body = s.msgs[2].body;
    EXPECT_TRUE(has(body, "\"method\":\"tools/call\""));
    EXPECT_TRUE(has(body, "\"com.example/flag\":true"));
    EXPECT_TRUE(has(body, "\"traceparent\":\"" TP_A "\""));
    EXPECT_TRUE(has(body, "\"baggage\":\"k=v\""));
    EXPECT_FALSE(has(body, "io.modelcontextprotocol/protocolVersion"));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

typedef struct client_dep_log {
    unsigned count[8];
    unsigned total;
} client_dep_log;

static void client_on_dep(void *user, kamak_deprecation feature, kamak_str detail)
{
    client_dep_log *d = user;
    if ((unsigned)feature < 8 && detail.len != 0) {
        d->count[feature]++;
    }
    d->total++;
}

static kamak_status on_input_none(kamak_client_input *in, void *user)
{
    (void)in;
    (void)user;
    return KAMAK_OK;
}

static kamak_client *make_dep_client(script *s, client_dep_log *d, bool deprecated)
{
    memset(s, 0, sizeof *s);
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.attach = s_attach;
    tr.send = s_send;
    tr.destroy = s_destroy;
    tr.ctx = s;
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("c");
    o.info.version = KAMAK_STR("1");
    o.versions = modern_only;
    o.version_count = 1;
    o.on_deprecation = client_on_dep;
    o.deprecation_user = d;
    if (deprecated) {
        o.on_sample = on_input_none;
        o.on_roots = on_input_none;
    }
    kamak_client *c = NULL;
    return kamak_client_create(&o, &tr, &c) == KAMAK_OK ? c : NULL;
}

UTEST(client, deprecation_hook_reports_each_feature_once)
{
    script s;
    client_dep_log d;
    memset(&d, 0, sizeof d);
    kamak_client *c = make_dep_client(&s, &d, false);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(0u, d.total);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    kamak_client_request_free(rq);
    EXPECT_EQ(0u, d.total);
    kamak_client_destroy(c);
    script_free(&s);

    c = make_dep_client(&s, &d, true);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(1u, d.count[KAMAK_DEPRECATION_SAMPLING]);
    EXPECT_EQ(1u, d.count[KAMAK_DEPRECATION_ROOTS]);
    EXPECT_EQ(2u, d.total);
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.log = true;
    o.log_level = KAMAK_LOG_ERROR;
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, &o, &rq));
        kamak_client_request_free(rq);
        ASSERT_EQ(KAMAK_OK, kamak_client_set_log_level(c, KAMAK_LOG_INFO, NULL, &rq));
        kamak_client_request_free(rq);
    }
    EXPECT_EQ(1u, d.count[KAMAK_DEPRECATION_LOGGING]);
    EXPECT_EQ(3u, d.total);
    kamak_client_destroy(c);
    script_free(&s);
}

/* ------------------------------------------------------------------------- */
/* Destroying the client from a callback                                     */
/* ------------------------------------------------------------------------- */

static void done_destroys(kamak_client_request *rq, void *user)
{
    (void)rq;
    (void)user;
    destroy_now();
}

static void note_destroys(kamak_client *c, kamak_client_request *rq, kamak_str method,
                          const kamak_json *params, void *user)
{
    (void)c;
    (void)rq;
    (void)method;
    (void)params;
    (void)user;
    destroy_now();
}

static void progress_destroys(kamak_client_request *rq, double progress, double total,
                              kamak_str message, void *user)
{
    (void)rq;
    (void)progress;
    (void)total;
    (void)message;
    (void)user;
    destroy_now();
}

enum destroy_how {
    DESTROY_DONE,
    DESTROY_CACHED,
    DESTROY_CANCEL,
    DESTROY_CLOSED,
    DESTROY_TIMEOUT,
    DESTROY_WAIT,
    DESTROY_NOTIFICATION,
    DESTROY_PROGRESS,
    DESTROY_INPUT,
    DESTROY_INPUT_HELD,
    DESTROY_INPUT_FAIL,
    DESTROY_PROBE,
    DESTROY_SERVER_REQUEST,
    DESTROY_HOW_COUNT
};

/*
 * A callback destroys the client: the call it runs in returns normally, no
 * other callback runs, and nothing is used after it was freed or leaks.
 */
static void destroy_in_callback(int *utest_result, enum destroy_how how)
{
    test_alloc ta;
    test_alloc_init(&ta, -1);
    g_alloc = &ta.base;
    script s;
    kamak_client *c = how == DESTROY_PROBE            ? make_era_client(&s, 0, dual, 2)
                      : how == DESTROY_SERVER_REQUEST ? make_era_client(&s, 0, legacy_only, 1)
                                                      : make_client(&s, 0, true);
    g_alloc = NULL;
    ASSERT_TRUE(c != NULL);
    g_destroys = 0;
    g_destroyed_early = false;
    kamak_client_request *rq = NULL;
    if (how == DESTROY_CACHED) {
        ASSERT_EQ(KAMAK_OK, kamak_client_list_prompts(c, KAMAK_STR(""), NULL, &rq));
        ASSERT_EQ(KAMAK_OK, reply(&s, 0, "\"result\":{\"ttlMs\":1000,\"prompts\":[]}"));
        kamak_client_request_free(rq);
    }
    if (how == DESTROY_INPUT_FAIL) {
        g_input_status = KAMAK_PENDING;
    }
    /* Two requests whose every callback destroys the client: only one may run. */
    g_destroy = &s;
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_done = done_destroys;
    o.on_progress = progress_destroys;
    o.on_notification = note_destroys;
    o.timeout_ms = 50;
    kamak_client_request *other = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("a"), KAMAK_STR(""), &o, &rq));
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("b"), KAMAK_STR(""), &o, &other));
    size_t at = how == DESTROY_CACHED ? 1 : 0;
    const char *note = NULL;
    switch (how) {
    case DESTROY_DONE:
        EXPECT_EQ(KAMAK_OK, reply(&s, at, "\"result\":{\"content\":[]}"));
        break;
    case DESTROY_CACHED:
        EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_client_list_prompts(c, KAMAK_STR(""), &o, &rq));
        EXPECT_TRUE(rq == NULL);
        break;
    case DESTROY_CANCEL:
        kamak_client_request_cancel(rq);
        break;
    case DESTROY_CLOSED:
        kamak_client_transport_closed(c, KAMAK_ERR_IO);
        break;
    case DESTROY_TIMEOUT:
        g_now += 50;
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 0));
        break;
    case DESTROY_WAIT:
        g_now += 50;
        /* The status of the one waited for: timed out, or ended by the other's callback. */
        EXPECT_NE(KAMAK_OK, kamak_client_wait(rq));
        break;
    case DESTROY_NOTIFICATION:
        /* On an exchange of its own, so that it belongs to the request. */
        EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, s.msgs[at].exchange,
                                                 KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":"
                                                           "\"notifications/message\"}")));
        break;
    case DESTROY_PROGRESS:
        note = "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\",\"params\":{"
               "\"progressToken\":1,\"progress\":1}}";
        EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, 0, kamak_str_from_cstr(note)));
        break;
    case DESTROY_INPUT_HELD:
        g_input_status = KAMAK_PENDING; /* the handle is never answered */
        EXPECT_EQ(KAMAK_OK, reply(&s, at, two_inputs));
        break;
    case DESTROY_INPUT:
        EXPECT_EQ(KAMAK_OK, reply(&s, at, two_inputs));
        break;
    case DESTROY_INPUT_FAIL:
        g_destroy = NULL;
        EXPECT_EQ(KAMAK_OK, reply(&s, at, two_inputs));
        g_destroy = &s;
        ASSERT_TRUE(g_held != NULL);
        kamak_client_input_fail(g_held, KAMAK_ERR_IO); /* on_done destroys the client */
        break;
    case DESTROY_PROBE:
        /* Both wait for the probe; its failure ends them. */
        kamak_client_exchange_end(c, s.msgs[0].exchange, KAMAK_ERR_NO_MEMORY, 0);
        break;
    case DESTROY_SERVER_REQUEST:
        ASSERT_EQ(KAMAK_OK, reply(&s, 0, init_ok));
        EXPECT_EQ(KAMAK_OK,
                  kamak_client_deliver(c, 0,
                                       KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":"
                                                 "\"elicitation/create\",\"params\":{}}")));
        break;
    case DESTROY_HOW_COUNT:
        break;
    }
    g_destroy = NULL;
    EXPECT_EQ(1, g_destroys);
    EXPECT_FALSE(g_destroyed_early);
    EXPECT_TRUE(s.destroyed);
    for (size_t i = 0; i < s.count; i++) {
        EXPECT_FALSE(has(s.msgs[i].body, "\"id\":6")); /* no answer from a destroyed client */
    }
    script_free(&s);
    EXPECT_EQ(0, ta.live);
}

UTEST(client, destroy_from_a_callback)
{
    for (int how = 0; how < DESTROY_HOW_COUNT; how++) {
        destroy_in_callback(utest_result, (enum destroy_how)how);
    }
}

static void done_destroys_client(kamak_client_request *rq, void *user)
{
    (void)rq;
    kamak_client **c = user;
    kamak_client_destroy(*c);
    *c = NULL;
}

/* The same from a message of a batch: the ones after it are not for anybody. */
UTEST(client_era, destroy_inside_a_batch)
{
    script s;
    kamak_client *c = NULL;
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_done = done_destroys_client;
    o.user = &c;
    kamak_client_request *rq[2] = {NULL, NULL};
    c = batch_client(&s, "2025-03-26", rq, &o);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, 0, kamak_str_from_cstr(batch_of_answers(&s))));
    EXPECT_TRUE(c == NULL);
    EXPECT_TRUE(s.destroyed);
    ASSERT_EQ(5u, s.count); /* the other request's cancellation, and no answer to the ping */
    EXPECT_TRUE(has(s.msgs[4].body, "notifications/cancelled"));
    script_free(&s);
}

/* The same from inside a transport's poll, which goes on after the callback. */
UTEST(client_e2e, destroy_while_waiting)
{
    for (int http = 0; http < 2; http++) {
        kamak_server *srv = e2e_server();
        ASSERT_TRUE(srv != NULL);
        kamak_client *c = e2e_client(srv, http != 0, NULL);
        ASSERT_TRUE(c != NULL);
        kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
        o.on_done = done_destroys_client;
        o.user = &c;
        kamak_client_request *rq = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), &o, &rq));
        EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
        EXPECT_TRUE(c == NULL);
        kamak_server_destroy(srv);
    }
}

/* ------------------------------------------------------------------------- */
/* What the server may and may not make the client do                        */
/* ------------------------------------------------------------------------- */

UTEST(client_era, a_freed_discover_runs_no_callbacks)
{
    script s;
    kamak_client *c = make_era_client(&s, 0, dual, 2);
    ASSERT_TRUE(c != NULL);
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_progress;
    o.on_notification = on_note;
    kamak_client_request *d = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, &o, &d));
    kamak_client_request_free(d); /* the engine still finishes the probe */
    g_progress[0] = 0;
    g_note[0] = '\0';
    EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, 0,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":"
                                                       "\"notifications/progress\",\"params\":{"
                                                       "\"progressToken\":1,\"progress\":7}}")));
    EXPECT_EQ(KAMAK_OK,
              kamak_client_deliver(c, s.msgs[0].exchange,
                                   KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":"
                                             "\"notifications/message\",\"params\":{}}")));
    EXPECT_EQ(0.0, g_progress[0]);
    EXPECT_STREQ("", g_note);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, server_cancels_a_subscription)
{
    for (int http = 0; http < 2; http++) {
        script s;
        kamak_client *c = make_client(&s, http != 0 ? KAMAK_CLIENT_TRANSPORT_HTTP : 0, false);
        ASSERT_TRUE(c != NULL);
        kamak_listen_filter f = KAMAK_LISTEN_FILTER_INIT;
        f.tools_list_changed = true;
        kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
        o.on_notification = on_note;
        kamak_client_request *l = NULL;
        kamak_client_request *t = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_client_listen(c, &f, &o, &l));
        ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &t));
        uint64_t ex[2] = {http != 0 ? s.msgs[0].exchange : 0, http != 0 ? s.msgs[1].exchange : 0};
        char note[160];
        /* A server may cancel nothing but a subscription, and only one there is. */
        const long ignored[] = {id_of(&s.msgs[1]), 999};
        for (size_t i = 0; i < 2; i++) {
            snprintf(note, sizeof note,
                     "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{"
                     "\"requestId\":%ld}}",
                     ignored[i]);
            EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, ex[1], kamak_str_from_cstr(note)));
        }
        EXPECT_FALSE(kamak_client_request_done(l));
        EXPECT_FALSE(kamak_client_request_done(t));
        g_note[0] = '\0';
        snprintf(note, sizeof note,
                 "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{"
                 "\"requestId\":%ld}}",
                 id_of(&s.msgs[0]));
        EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, ex[0], kamak_str_from_cstr(note)));
        ASSERT_TRUE(kamak_client_request_done(l));
        EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_client_request_status(l));
        EXPECT_FALSE(kamak_client_request_done(t));
        /* The stream is closed over HTTP; the server's own cancellation is not answered. */
        EXPECT_EQ(2u, s.count);
        EXPECT_EQ(http != 0 ? 1u : 0u, s.cancel_count);
        kamak_client_request_free(l);
        kamak_client_request_free(t);
        kamak_client_destroy(c);
        script_free(&s);
    }
}

/* In the legacy era a server only cancels its own requests, whose ids may equal the client's. */
UTEST(client_era, legacy_cancellation_is_not_for_the_clients_requests)
{
    script s;
    kamak_client *c = make_era_client(&s, 0, legacy_only, 1);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *l = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_request_start(c, KAMAK_STR("subscriptions/listen"),
                                                   KAMAK_STR(""), NULL, &l));
    ASSERT_EQ(KAMAK_OK, reply(&s, 0, init_ok));
    char note[160];
    snprintf(note, sizeof note,
             "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{"
             "\"requestId\":%ld}}",
             id_of(&s.msgs[s.count - 1]));
    EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, 0, kamak_str_from_cstr(note)));
    EXPECT_FALSE(kamak_client_request_done(l));
    kamak_client_request_free(l);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, legacy_malformed_answer_may_be_retried)
{
    script s;
    kamak_client *c = make_era_client(&s, 0, legacy_only, 1);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *t = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), NULL, &t));
    ASSERT_EQ(KAMAK_OK, reply(&s, 0, init_ok));
    size_t sent_before = s.count;
    g_input_status = KAMAK_PENDING;
    ASSERT_EQ(KAMAK_OK, kamak_client_deliver(c, 0,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":"
                                                       "\"elicitation/create\",\"params\":{}}")));
    ASSERT_TRUE(g_held != NULL);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_input_respond(g_held, KAMAK_STR("{bad")));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_input_respond(g_held, KAMAK_STR("[1]")));
    EXPECT_EQ(sent_before, s.count);
    EXPECT_EQ(KAMAK_OK, kamak_client_input_respond(g_held, KAMAK_STR("{\"action\":\"decline\"}")));
    ASSERT_EQ(sent_before + 1, s.count);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"id\":7,\"result\":{\"action\":\"decline\"}}",
                 s.msgs[sent_before].body);
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client_era, legacy_input_required_is_refused)
{
    script s;
    kamak_client *c = make_era_client(&s, 0, legacy_only, 1);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *t = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), NULL, &t));
    ASSERT_EQ(KAMAK_OK, reply(&s, 0, init_ok));
    size_t last = s.count - 1;
    EXPECT_EQ(KAMAK_OK, reply(&s, last, two_inputs));
    EXPECT_EQ(0, g_inputs);
    EXPECT_EQ(KAMAK_ERR_PROTOCOL, kamak_client_request_status(t));
    EXPECT_EQ(last + 1, s.count);
    kamak_client_request_free(t);
    kamak_client_destroy(c);
    script_free(&s);
}

UTEST(client, input_requests_per_round_are_limited)
{
    for (int n = 16; n <= 17; n++) {
        script s;
        kamak_client *c = make_client(&s, 0, true);
        ASSERT_TRUE(c != NULL);
        char payload[1800] = "\"result\":{\"resultType\":\"input_required\",\"inputRequests\":{";
        for (int i = 0; i < n; i++) {
            size_t len = strlen(payload);
            snprintf(payload + len, sizeof payload - len,
                     "%s\"k%d\":{\"method\":\"elicitation/create\",\"params\":{}}",
                     i != 0 ? "," : "", i);
        }
        size_t len = strlen(payload);
        snprintf(payload + len, sizeof payload - len, "}}");
        kamak_client_request *rq = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
        EXPECT_EQ(KAMAK_OK, reply(&s, 0, payload));
        if (n == 16) {
            EXPECT_EQ(16, g_inputs);
            EXPECT_FALSE(kamak_client_request_done(rq));
            EXPECT_EQ(2u, s.count);
        } else {
            EXPECT_EQ(0, g_inputs);
            EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_client_request_status(rq));
            EXPECT_EQ(1u, s.count);
        }
        kamak_client_request_free(rq);
        kamak_client_destroy(c);
        script_free(&s);
    }
}

UTEST(client, input_request_limit_option)
{
    script s;
    memset(&s, 0, sizeof s);
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.attach = s_attach;
    tr.send = s_send;
    tr.ctx = &s;
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("c");
    o.info.version = KAMAK_STR("1");
    o.versions = modern_only;
    o.version_count = 1;
    o.on_elicit = on_elicit;
    o.max_input_requests = 1;
    g_inputs = 0;
    kamak_client *c = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &c));
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 0, two_inputs));
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_client_request_status(rq));
    EXPECT_EQ(0, g_inputs);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

/* What passed the client's own limits is not parsed again under the default ones. */
UTEST(client, raised_limits_apply_to_filtered_and_cached_results)
{
    script s;
    memset(&s, 0, sizeof s);
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.attach = s_attach;
    tr.send = s_send;
    tr.ctx = &s;
    tr.flags = KAMAK_CLIENT_TRANSPORT_HTTP;
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_depth = 128;
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("c");
    o.info.version = KAMAK_STR("1");
    o.versions = modern_only;
    o.version_count = 1;
    o.limits = &lim;
    kamak_client *c = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &c));
    char deep[161];
    memset(deep, '[', 80); /* the default max_depth is 64 */
    memset(deep + 80, ']', 80);
    deep[160] = '\0';
    char payload[1024];
    snprintf(payload, sizeof payload,
             "\"result\":{\"ttlMs\":1000,\"x\":%s,\"tools\":["
             "{\"name\":\"bad\",\"inputSchema\":{\"type\":\"object\",\"properties\":{"
             "\"s\":{\"type\":\"number\",\"x-mcp-header\":\"S\"}}}},"
             "{\"name\":\"ok\",\"inputSchema\":{\"type\":\"object\"}}]}",
             deep);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, 0, payload));
    EXPECT_EQ(KAMAK_OK, kamak_client_request_status(rq));
    EXPECT_EQ(1u, kamak_json_size(
                      kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("tools"))));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_TRUE(kamak_client_request_cached(rq));
    kamak_client_request_free(rq);

    snprintf(payload, sizeof payload,
             "\"result\":{\"supportedVersions\":[\"2026-07-28\"],\"capabilities\":{\"x\":%s}}",
             deep);
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, reply(&s, s.count - 1, payload));
    EXPECT_EQ(KAMAK_OK, kamak_client_request_status(rq));
    EXPECT_TRUE(kamak_json_obj_get(kamak_client_server_capabilities(c), KAMAK_STR("x")) != NULL);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    script_free(&s);
}

/* A response to a request sent before a change notification is not cached. */
UTEST(client, change_notification_before_the_response)
{
    script s;
    kamak_client *c = make_client(&s, 0, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *tools = NULL;
    kamak_client_request *r = NULL;
    kamak_client_request *q = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &tools));
    ASSERT_EQ(KAMAK_OK, kamak_client_read_resource(c, KAMAK_STR("file:///r"), NULL, &r));
    ASSERT_EQ(KAMAK_OK, kamak_client_read_resource(c, KAMAK_STR("file:///q"), NULL, &q));
    EXPECT_EQ(KAMAK_OK, kamak_client_deliver(c, 0,
                                             KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":"
                                                       "\"notifications/tools/list_changed\"}")));
    EXPECT_EQ(KAMAK_OK, kamak_client_deliver(
                            c, 0,
                            KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/resources/"
                                      "updated\",\"params\":{\"uri\":\"file:///r\"}}")));
    EXPECT_EQ(KAMAK_OK, reply(&s, 0, "\"result\":{\"ttlMs\":1000,\"tools\":[]}"));
    EXPECT_EQ(KAMAK_OK, reply(&s, 1, "\"result\":{\"ttlMs\":1000,\"contents\":[]}"));
    EXPECT_EQ(KAMAK_OK, reply(&s, 2, "\"result\":{\"ttlMs\":1000,\"contents\":[]}"));
    EXPECT_EQ(KAMAK_OK, kamak_client_request_status(tools));
    kamak_client_request_free(tools);
    kamak_client_request_free(r);
    kamak_client_request_free(q);
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &tools));
    EXPECT_FALSE(kamak_client_request_cached(tools));
    ASSERT_EQ(KAMAK_OK, kamak_client_read_resource(c, KAMAK_STR("file:///r"), NULL, &r));
    EXPECT_FALSE(kamak_client_request_cached(r));
    /* Another resource is not affected, and the next response is cached again. */
    ASSERT_EQ(KAMAK_OK, kamak_client_read_resource(c, KAMAK_STR("file:///q"), NULL, &q));
    EXPECT_TRUE(kamak_client_request_cached(q));
    EXPECT_EQ(KAMAK_OK, reply(&s, 3, "\"result\":{\"ttlMs\":1000,\"tools\":[]}"));
    kamak_client_request_free(tools);
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &tools));
    EXPECT_TRUE(kamak_client_request_cached(tools));
    kamak_client_request_free(tools);
    kamak_client_request_free(r);
    kamak_client_request_free(q);
    kamak_client_destroy(c);
    script_free(&s);
}

/* A transport must reach at least up to ctx; nothing past its struct_size is read. */
UTEST(client, transport_struct_size_is_checked)
{
    script s;
    memset(&s, 0, sizeof s);
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.send = s_send;
    tr.destroy = s_destroy;
    tr.ctx = &s;
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("c");
    o.info.version = KAMAK_STR("1");
    const size_t sizes[] = {sizeof(uint32_t), offsetof(kamak_client_transport, cancel),
                            offsetof(kamak_client_transport, ctx),
                            offsetof(kamak_client_transport, flags)};
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        kamak_client_transport *t = short_copy(&tr, sizes[i]);
        ASSERT_TRUE(t != NULL);
        kamak_client *c = NULL;
        bool ok = sizes[i] >= offsetof(kamak_client_transport, flags);
        EXPECT_EQ(ok ? KAMAK_OK : KAMAK_ERR_INVALID_ARGUMENT, kamak_client_create(&o, t, &c));
        EXPECT_TRUE(ok == (c != NULL));
        free(t);
        kamak_client_destroy(c);
        EXPECT_TRUE(ok == s.destroyed);
    }
    s.destroyed = false;
    tr.send = NULL;
    kamak_client *c = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_client_create(&o, &tr, &c));
    EXPECT_TRUE(s.destroyed);
    script_free(&s);
}
