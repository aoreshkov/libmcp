/* SPDX-License-Identifier: Apache-2.0 */
/* Server engine tests through an in-memory sink (no transport). */
/* These tests cover deprecated features (logging, sampling, roots) too. */
#define MCP_NO_DEPRECATION_WARNINGS

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp/server.h"
#include "test_alloc.h"
#include "utest.h"

#define TRY(expr)                                                                                  \
    do {                                                                                           \
        mcp_status try_st_ = (expr);                                                               \
        if (try_st_ != MCP_OK) {                                                                   \
            return try_st_;                                                                        \
        }                                                                                          \
    } while (0)

/* ---- In-memory sink ------------------------------------------------------- */

enum { MAX_MSGS = 64 };

typedef struct capture {
    char *msgs[MAX_MSGS];
    unsigned flags[MAX_MSGS];
    size_t count;
    size_t done;
} capture;

static mcp_status cap_send(void *ctx, mcp_str message, unsigned flags)
{
    capture *c = ctx;
    if (c->count == MAX_MSGS) {
        return MCP_ERR_LIMIT_EXCEEDED;
    }
    char *copy = malloc(message.len + 1);
    if (copy == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    memcpy(copy, message.ptr, message.len);
    copy[message.len] = '\0';
    c->flags[c->count] = flags;
    c->msgs[c->count++] = copy;
    return MCP_OK;
}

static void cap_done(void *ctx)
{
    ((capture *)ctx)->done++;
}

static void cap_reset(capture *c)
{
    for (size_t i = 0; i < c->count; i++) {
        free(c->msgs[i]);
    }
    memset(c, 0, sizeof *c);
}

static const char *cap_last(const capture *c)
{
    return c->count == 0 ? "" : c->msgs[c->count - 1];
}

#define META                                                                                       \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{}}"
#define META_ELICIT                                                                                \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{\"elicitation\":{}}}"

static mcp_status dispatch_p(mcp_server *srv, mcp_conn *conn, capture *c, const char *json,
                             const char *principal)
{
    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = mcp_str_from_cstr(json);
    in.conn = conn;
    if (principal != NULL) {
        in.principal = mcp_str_from_cstr(principal);
    }
    mcp_sink sink = {cap_send, cap_done, c};
    return mcp_server_dispatch(srv, &in, &sink);
}

static mcp_status dispatch(mcp_server *srv, capture *c, const char *json)
{
    return dispatch_p(srv, NULL, c, json, NULL);
}

/* Extracts the "requestState" string of the last message into out. */
static bool last_state(const capture *c, char *out, size_t cap)
{
    const char *p = strstr(cap_last(c), "\"requestState\":\"");
    if (p == NULL) {
        return false;
    }
    p += strlen("\"requestState\":\"");
    const char *end = strchr(p, '"');
    if (end == NULL || (size_t)(end - p) >= cap) {
        return false;
    }
    memcpy(out, p, (size_t)(end - p));
    out[end - p] = '\0';
    return true;
}

static mcp_server *new_server(const mcp_server_options *opts)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    if (opts != NULL) {
        o = *opts;
    }
    if (o.info.name.len == 0) {
        o.info.name = MCP_STR("t");
        o.info.version = MCP_STR("1");
    }
    mcp_server *srv = NULL;
    return mcp_server_create(&o, &srv) == MCP_OK ? srv : NULL;
}

/* ---- Handlers -------------------------------------------------------------- */

static mcp_status h_text(mcp_call *call, void *user)
{
    return mcp_call_add_text(call, mcp_str_from_cstr(user != NULL ? user : "ok"));
}

static mcp_status h_status(mcp_call *call, void *user)
{
    (void)call;
    return *(mcp_status *)user;
}

static mcp_status h_fail(mcp_call *call, void *user)
{
    (void)user;
    return mcp_call_fail(call, -32042, MCP_STR("custom failure"), NULL);
}

static mcp_call *g_pending;
static mcp_status h_pending(mcp_call *call, void *user)
{
    (void)user;
    g_pending = call;
    return MCP_PENDING;
}

/* Always asks for more input; stores the round number as state. */
static mcp_status h_ask(mcp_call *call, void *user)
{
    (void)user;
    const void *data = NULL;
    size_t len = 0;
    if (mcp_call_round(call) > 0) {
        if (!mcp_call_state(call, &data, &len) || len != 4 || memcmp(data, "rnd", 3) != 0 ||
            ((const char *)data)[3] != (char)('0' + mcp_call_round(call) - 1)) {
            return mcp_call_fail(call, -32603, MCP_STR("state mismatch"), NULL);
        }
        if (mcp_call_input_response(call, MCP_STR("q")) == NULL) {
            return mcp_call_fail(call, -32602, MCP_STR("no response"), NULL);
        }
    }
    char st[4] = {'r', 'n', 'd', (char)('0' + mcp_call_round(call))};
    mcp_json_builder *b = mcp_call_builder(call);
    mcp_json_mut *schema = mcp_json_mut_object(b);
    mcp_status s =
        mcp_json_mut_obj_put(b, schema, MCP_STR("type"), mcp_json_mut_string(b, MCP_STR("object")));
    if (s == MCP_OK) {
        s = mcp_call_request_elicitation(call, MCP_STR("q"), MCP_STR("more?"), schema);
    }
    if (s == MCP_OK) {
        s = mcp_call_set_state(call, st, sizeof st);
    }
    return s == MCP_OK ? MCP_INPUT_REQUIRED : s;
}

static mcp_status h_progress(mcp_call *call, void *user)
{
    mcp_status *results = user;
    results[0] = mcp_call_progress(call, 1, 10, MCP_STR(""));
    results[1] = mcp_call_progress(call, 1, 10, MCP_STR("")); /* not increasing */
    results[2] = mcp_call_progress(call, 2, -1, MCP_STR("two"));
    results[3] = mcp_call_log_text(call, MCP_LOG_INFO, MCP_STR("l"), MCP_STR("info"));
    results[4] = mcp_call_log_text(call, MCP_LOG_ERROR, MCP_STR("l"), MCP_STR("error"));
    results[5] = mcp_call_log_enabled(call, MCP_LOG_WARNING) ? MCP_OK : MCP_ERR_NOT_FOUND;
    return mcp_call_add_text(call, MCP_STR("done"));
}

static mcp_status h_no_structured(mcp_call *call, void *user)
{
    (void)user;
    return mcp_call_add_text(call, MCP_STR("forgot structuredContent"));
}

static mcp_status add_tool(mcp_server *srv, const char *name, mcp_handler_fn fn, void *user)
{
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = mcp_str_from_cstr(name);
    t.fn = fn;
    t.user = user;
    return mcp_server_add_tool(srv, &t);
}

#define CALL(id, name, extra)                                                                      \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"tools/call\",\"params\":{" META              \
    ",\"name\":\"" name "\"" extra "}}"

/* ---- Tests ------------------------------------------------------------------------ */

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

UTEST(server, reads_only_the_callers_struct_size)
{
    mcp_server_options full = MCP_SERVER_OPTIONS_INIT;
    full.info.name = MCP_STR("t");
    full.info.version = MCP_STR("1");
    mcp_server_options *o = short_copy(&full, offsetof(mcp_server_options, instructions));
    ASSERT_TRUE(o != NULL);
    mcp_server *srv = NULL;
    ASSERT_EQ(MCP_OK, mcp_server_create(o, &srv));
    free(o);
    o = short_copy(&full, sizeof(uint32_t)); /* no info: refused without reading on */
    ASSERT_TRUE(o != NULL);
    mcp_server *bad = NULL;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_create(o, &bad));
    free(o);
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));

    mcp_inbound in_full = MCP_INBOUND_INIT;
    in_full.message = MCP_STR("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\","
                              "\"params\":{" META "}}");
    mcp_inbound *in = short_copy(&in_full, offsetof(mcp_inbound, principal));
    ASSERT_TRUE(in != NULL);
    capture c = {0};
    mcp_sink sink = {cap_send, cap_done, &c};
    EXPECT_EQ(MCP_OK, mcp_server_dispatch(srv, in, &sink));
    free(in);
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\"") != NULL);

    /* Structs from a newer libmcp are refused as such. */
    in_full.struct_size = (uint32_t)(sizeof in_full + 8);
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_server_dispatch(srv, &in_full, &sink));
    cap_reset(&c);
    mcp_server_destroy(srv);
    full.struct_size = (uint32_t)(sizeof full + 8);
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_server_create(&full, &srv));
    EXPECT_TRUE(srv == NULL);
    srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.struct_size = (uint32_t)(sizeof t + 8);
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_server_add_tool(srv, &t));
    mcp_resource_def r = MCP_RESOURCE_DEF_INIT;
    r.struct_size = (uint32_t)(sizeof r + 8);
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_server_add_resource(srv, &r));
    mcp_resource_template_def rt = MCP_RESOURCE_TEMPLATE_DEF_INIT;
    rt.struct_size = (uint32_t)(sizeof rt + 8);
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_server_add_resource_template(srv, &rt));
    mcp_prompt_def p = MCP_PROMPT_DEF_INIT;
    p.struct_size = (uint32_t)(sizeof p + 8);
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_server_add_prompt(srv, &p));
    mcp_server_destroy(srv);
}

UTEST(server, lifecycle_and_registration_errors)
{
    mcp_server *srv = NULL;
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_create(&o, &srv)); /* info missing */
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_create(NULL, &srv));
    mcp_str bad_version = MCP_STR("2024-11-05"); /* not implemented */
    o.info.name = MCP_STR("t");
    o.info.version = MCP_STR("1");
    o.versions = &bad_version;
    o.version_count = 1;
    ASSERT_EQ(MCP_ERR_UNSUPPORTED, mcp_server_create(&o, &srv));

    srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    ASSERT_NE(MCP_OK, dispatch(srv, &c, "{}")); /* not started */
    ASSERT_EQ(MCP_OK, add_tool(srv, "ok_tool-1.x", h_text, NULL));
    ASSERT_EQ(MCP_ERR_DUPLICATE_KEY, add_tool(srv, "ok_tool-1.x", h_text, NULL));
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, add_tool(srv, "bad name", h_text, NULL));
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, add_tool(srv, "", h_text, NULL));
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, add_tool(srv, "nofn", NULL, NULL));
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("schema");
    t.fn = h_text;
    t.input_schema = MCP_STR("{\"type\":\"string\"}");
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_add_tool(srv, &t));
    t.input_schema = MCP_STR("{not json");
    ASSERT_NE(MCP_OK, mcp_server_add_tool(srv, &t));

    mcp_resource_def r = MCP_RESOURCE_DEF_INIT;
    r.uri = MCP_STR("no-scheme");
    r.name = MCP_STR("r");
    r.fn = h_text;
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_add_resource(srv, &r));
    mcp_resource_template_def rt = MCP_RESOURCE_TEMPLATE_DEF_INIT;
    rt.uri_template = MCP_STR("x://{a*}");
    rt.name = MCP_STR("rt");
    rt.fn = h_text;
    ASSERT_EQ(MCP_ERR_UNSUPPORTED, mcp_server_add_resource_template(srv, &rt));

    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_start(srv));
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_set_completion(srv, h_text, NULL));
    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = MCP_STR("{}");
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_dispatch(srv, &in, NULL));
    in.struct_size = 0;
    mcp_sink sink = {cap_send, cap_done, &c};
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_dispatch(srv, &in, &sink));
    mcp_server_destroy(srv);
    mcp_server_destroy(NULL);
}

UTEST(server, capabilities_follow_registrations)
{
    mcp_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(MCP_OK, add_tool(srv, "only", h_text, NULL));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    ASSERT_EQ(
        MCP_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\",\"params\":{" META
                 "}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"capabilities\":{\"tools\":{}}") != NULL);
    cap_reset(&c);
    /* A feature that is not offered is an unknown method. */
    ASSERT_EQ(MCP_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"prompts/list\",\"params\":{" META
                       "}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "-32601") != NULL);
    ASSERT_EQ((size_t)1, c.done);
    ASSERT_EQ((unsigned)(MCP_SINK_FINAL | MCP_SINK_NOT_FOUND), c.flags[0]);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

UTEST(server, pagination_walks_every_item_once)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.page_size = 2;
    mcp_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    const char *names[] = {"t0", "t1", "t2", "t3", "t4"};
    for (size_t i = 0; i < 5; i++) {
        ASSERT_EQ(MCP_OK, add_tool(srv, names[i], h_text, NULL));
    }
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    char cursor[64] = "";
    size_t seen = 0;
    for (int page = 0; page < 10; page++) {
        char req[512];
        if (cursor[0] == '\0') {
            snprintf(req, sizeof req,
                     "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{" META
                     "}}");
        } else {
            snprintf(req, sizeof req,
                     "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{" META
                     ",\"cursor\":\"%s\"}}",
                     cursor);
        }
        ASSERT_EQ(MCP_OK, dispatch(srv, &c, req));
        const char *m = cap_last(&c);
        for (size_t i = 0; i < 5; i++) {
            char needle[32];
            snprintf(needle, sizeof needle, "\"name\":\"%s\"", names[i]);
            if (strstr(m, needle) != NULL) {
                seen |= (size_t)1 << i;
            }
        }
        const char *nc = strstr(m, "\"nextCursor\":\"");
        if (nc == NULL) {
            ASSERT_EQ(2, page); /* 2 + 2 + 1 */
            break;
        }
        nc += strlen("\"nextCursor\":\"");
        size_t n = (size_t)(strchr(nc, '"') - nc);
        ASSERT_LT(n, sizeof cursor);
        memcpy(cursor, nc, n);
        cursor[n] = '\0';
        cap_reset(&c);
    }
    ASSERT_EQ((size_t)0x1f, seen);
    cap_reset(&c);
    /* A cursor past the end is invalid. */
    ASSERT_EQ(MCP_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{" META
                       ",\"cursor\":\"bWNwMQAAAGQ\"}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "Invalid cursor") != NULL);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

UTEST(server, handler_errors)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    mcp_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    mcp_status internal = MCP_ERR_INTERNAL;
    ASSERT_EQ(MCP_OK, add_tool(srv, "internal", h_status, &internal));
    ASSERT_EQ(MCP_OK, add_tool(srv, "fail", h_fail, NULL));
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("typed");
    t.fn = h_no_structured;
    t.output_schema = MCP_STR("{\"type\":\"object\"}");
    ASSERT_EQ(MCP_OK, mcp_server_add_tool(srv, &t));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL(1, "internal", "")));
    ASSERT_STREQ(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}",
        cap_last(&c));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL("s", "fail", "")));
    ASSERT_STREQ("{\"jsonrpc\":\"2.0\",\"id\":\"s\",\"error\":{\"code\":-32042,\"message\":"
                 "\"custom failure\"}}",
                 cap_last(&c));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL(3, "typed", "")));
    ASSERT_TRUE(strstr(cap_last(&c), "-32603") != NULL);
    cap_reset(&c);
    /* Results and errors from the client are ignored: no reply. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, "{\"jsonrpc\":\"2.0\",\"id\":9,\"result\":{}}"));
    ASSERT_EQ((size_t)0, c.count);
    ASSERT_EQ((size_t)1, c.done);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

UTEST(server, deferred_completion_and_cancellation)
{
    mcp_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(MCP_OK, add_tool(srv, "later", h_pending, NULL));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    mcp_conn *conn = NULL;
    ASSERT_EQ(MCP_OK, mcp_conn_create(srv, &conn));
    capture c = {0};

    /* Completed later with a result. */
    g_pending = NULL;
    ASSERT_EQ(MCP_PENDING, dispatch_p(srv, conn, &c, CALL(1, "later", ""), NULL));
    ASSERT_TRUE(g_pending != NULL);
    ASSERT_EQ((size_t)1, mcp_conn_inflight(conn));
    ASSERT_EQ((size_t)0, c.done);
    ASSERT_EQ(MCP_OK, mcp_call_add_text(g_pending, MCP_STR("late")));
    mcp_call_complete(g_pending, MCP_OK);
    ASSERT_EQ((size_t)0, mcp_conn_inflight(conn));
    ASSERT_EQ((size_t)1, c.done);
    ASSERT_TRUE(strstr(cap_last(&c), "\"text\":\"late\"") != NULL);
    cap_reset(&c);

    /* Cancelled by the client: nothing more is sent for it. */
    capture n = {0};
    ASSERT_EQ(MCP_PENDING, dispatch_p(srv, conn, &c, CALL(2, "later", ""), NULL));
    ASSERT_FALSE(mcp_call_is_cancelled(g_pending));
    ASSERT_EQ(MCP_OK, dispatch_p(srv, conn, &n,
                                 "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
                                 "cancelled\",\"params\":{\"requestId\":3}}",
                                 NULL));
    ASSERT_FALSE(mcp_call_is_cancelled(g_pending)); /* other id */
    ASSERT_EQ(MCP_OK, dispatch_p(srv, conn, &n,
                                 "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
                                 "cancelled\",\"params\":{\"requestId\":2,\"reason\":\"bye\"}}",
                                 NULL));
    ASSERT_TRUE(mcp_call_is_cancelled(g_pending));
    ASSERT_EQ((size_t)0, n.count);
    ASSERT_EQ(MCP_OK, mcp_call_add_text(g_pending, MCP_STR("ignored")));
    mcp_call_complete(g_pending, MCP_OK);
    ASSERT_EQ((size_t)0, c.count);
    ASSERT_EQ((size_t)1, c.done);
    cap_reset(&c);
    cap_reset(&n);

    /* Destroying the connection cancels; the call outlives it safely. */
    ASSERT_EQ(MCP_PENDING, dispatch_p(srv, conn, &c, CALL(4, "later", ""), NULL));
    mcp_call *orphan = g_pending;
    mcp_conn_destroy(conn);
    ASSERT_TRUE(mcp_call_is_cancelled(orphan));
    mcp_call_complete(orphan, MCP_OK);
    ASSERT_EQ((size_t)0, c.count);
    ASSERT_EQ((size_t)1, c.done);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

UTEST(server, progress_and_log_threshold)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.logging = true;
    mcp_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    mcp_status r[6];
    ASSERT_EQ(MCP_OK, add_tool(srv, "p", h_progress, r));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    ASSERT_EQ(MCP_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/"
                       "call\",\"params\":{\"name\":\"p\",\"_meta\":{"
                       "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
                       "\"io.modelcontextprotocol/clientCapabilities\":{},\"progressToken\":7,"
                       "\"io.modelcontextprotocol/logLevel\":\"warning\"}}}"));
    ASSERT_EQ(MCP_OK, r[0]);
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, r[1]);
    ASSERT_EQ(MCP_OK, r[2]);
    ASSERT_EQ(MCP_OK, r[3]);
    ASSERT_EQ(MCP_OK, r[4]);
    ASSERT_EQ(MCP_OK, r[5]);
    ASSERT_EQ((size_t)4, c.count); /* progress 1, progress 2, error log, result */
    ASSERT_STREQ("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
                 "progress\",\"params\":{\"progressToken\":7,\"progress\":1.0,\"total\":10.0}}",
                 c.msgs[0]);
    ASSERT_STREQ(
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
        "progress\",\"params\":{\"progressToken\":7,\"progress\":2.0,\"message\":\"two\"}}",
        c.msgs[1]);
    ASSERT_TRUE(strstr(c.msgs[2], "\"level\":\"error\"") != NULL);
    ASSERT_EQ(0u, c.flags[0] & MCP_SINK_FINAL);
    ASSERT_EQ((unsigned)MCP_SINK_FINAL, c.flags[3] & MCP_SINK_FINAL);
    cap_reset(&c);

    /* Without a token or a level: no notifications at all. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL(2, "p", "")));
    ASSERT_EQ((size_t)1, c.count);
    ASSERT_EQ(MCP_ERR_NOT_FOUND, r[5]);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

/* ---- Multi round-trip requests ---------------------------------------------------------- */

static uint64_t g_now = 1000000;
static uint64_t fake_now(void *user)
{
    (void)user;
    return g_now;
}

static mcp_server *mrtr_server(const mcp_state_key *keys, size_t nkeys, uint32_t max_rounds)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.state_keys = keys;
    o.state_key_count = nkeys;
    o.state_ttl_ms = 1000;
    o.now_ms_fn = fake_now;
    if (max_rounds != 0) {
        o.max_input_rounds = max_rounds;
    }
    mcp_server *srv = new_server(&o);
    if (srv == NULL || add_tool(srv, "ask", h_ask, NULL) != MCP_OK ||
        mcp_server_start(srv) != MCP_OK) {
        mcp_server_destroy(srv);
        return NULL;
    }
    return srv;
}

#define ASK(id)                                                                                    \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"tools/call\",\"params\":{" META_ELICIT       \
    ",\"name\":\"ask\"}}"

static mcp_status ask_retry(mcp_server *srv, capture *c, const char *state, const char *principal)
{
    char req[2048];
    snprintf(req, sizeof req,
             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{" META_ELICIT
             ",\"name\":\"ask\",\"inputResponses\":{\"q\":{\"action\":\"accept\"}},"
             "\"requestState\":\"%s\"}}",
             state);
    return dispatch_p(srv, NULL, c, req, principal);
}

UTEST(server, mrtr_expiry_principal_and_rounds)
{
    mcp_state_key k1 = {1, {0}};
    memset(k1.key, 0x11, sizeof k1.key);
    mcp_server *srv = mrtr_server(&k1, 1, 2);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    char state[1024];

    ASSERT_EQ(MCP_OK, dispatch_p(srv, NULL, &c, ASK(1), "alice"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"resultType\":\"input_required\"") != NULL);
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);

    /* Bound to the principal. */
    ASSERT_EQ(MCP_OK, ask_retry(srv, &c, state, "bob"));
    ASSERT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, ask_retry(srv, &c, state, NULL));
    ASSERT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
    cap_reset(&c);

    /* Round 1, then round 2, then the limit. */
    ASSERT_EQ(MCP_OK, ask_retry(srv, &c, state, "alice"));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, ask_retry(srv, &c, state, "alice"));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, ask_retry(srv, &c, state, "alice"));
    ASSERT_TRUE(strstr(cap_last(&c), "Too many input rounds") != NULL);
    cap_reset(&c);

    /* Expiry. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, ASK(1)));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    g_now += 1001;
    ASSERT_EQ(MCP_OK, ask_retry(srv, &c, state, NULL));
    ASSERT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

UTEST(server, mrtr_key_rotation)
{
    mcp_state_key k1 = {1, {0}};
    mcp_state_key k2 = {2, {0}};
    memset(k1.key, 0x11, sizeof k1.key);
    memset(k2.key, 0x22, sizeof k2.key);
    mcp_state_key ring[2] = {k2, k1};
    mcp_server *old_srv = mrtr_server(&k1, 1, 0);
    mcp_server *new_srv = mrtr_server(ring, 2, 0);
    mcp_server *other = mrtr_server(&k2, 1, 0);
    ASSERT_TRUE(old_srv != NULL && new_srv != NULL && other != NULL);
    capture c = {0};
    char state[1024];
    ASSERT_EQ(MCP_OK, dispatch(old_srv, &c, ASK(1)));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, ask_retry(other, &c, state, NULL)); /* key 1 retired */
    ASSERT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, ask_retry(new_srv, &c, state, NULL)); /* still in the ring */
    ASSERT_TRUE(strstr(cap_last(&c), "input_required") != NULL);
    ASSERT_TRUE(last_state(&c, state, sizeof state)); /* resealed under key 2 */
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, ask_retry(other, &c, state, NULL));
    ASSERT_TRUE(strstr(cap_last(&c), "input_required") != NULL);
    cap_reset(&c);
    /* Flipping any single character breaks it. */
    size_t n = strlen(state);
    for (size_t i = 0; i < n; i += 7) {
        char saved = state[i];
        state[i] = saved == 'A' ? 'B' : 'A';
        ASSERT_EQ(MCP_OK, ask_retry(new_srv, &c, state, NULL));
        ASSERT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
        cap_reset(&c);
        state[i] = saved;
    }
    mcp_server_destroy(old_srv);
    mcp_server_destroy(new_srv);
    mcp_server_destroy(other);
}

/* ---- Allocation failure ---------------------------------------------------------------- */

UTEST(server, oom_sweep)
{
    static const char *const requests[] = {
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\",\"params\":{" META "}}",
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{" META "}}",
        CALL(3, "hello", ",\"arguments\":{\"x\":[1,2,{\"y\":null}]}"),
        CALL(4, "nope", ""),
        ASK(5),
        "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/list\"}",
        "not json",
    };
    long completed = 0;
    for (long fail = 0; fail < 100000; fail++) {
        test_alloc ta;
        test_alloc_init(&ta, fail);
        mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
        o.allocator = &ta.base;
        o.instructions = MCP_STR("hi");
        mcp_server *srv = NULL;
        bool ok = false;
        o.info.name = MCP_STR("t");
        o.info.version = MCP_STR("1");
        if (mcp_server_create(&o, &srv) == MCP_OK) {
            ok = add_tool(srv, "hello", h_text, (void *)(uintptr_t)"world") == MCP_OK &&
                 add_tool(srv, "ask", h_ask, NULL) == MCP_OK && mcp_server_start(srv) == MCP_OK;
            if (ok) {
                for (size_t i = 0; i < sizeof requests / sizeof requests[0]; i++) {
                    capture c = {0};
                    mcp_status st = dispatch(srv, &c, requests[i]);
                    if (st == MCP_ERR_NO_MEMORY) {
                        ASSERT_EQ((size_t)0, c.done);
                        ASSERT_EQ((size_t)0, c.count);
                    } else {
                        ASSERT_EQ(MCP_OK, st);
                        ASSERT_EQ((size_t)1, c.done);
                        ASSERT_LE(c.count, (size_t)1);
                    }
                    cap_reset(&c);
                }
            }
            mcp_server_destroy(srv);
        }
        ASSERT_EQ(0, ta.live);
        if (ta.failures == 0) {
            completed = fail;
            break;
        }
    }
    ASSERT_GT(completed, 10);
}

/* ---- Completion from other threads (exercised by the tsan preset) ----------------------- */

#if !defined(_WIN32)
#  include <pthread.h>

enum { THREADS = 8 };
static mcp_call *g_calls[THREADS];
static size_t g_call_count;

static mcp_status h_collect(mcp_call *call, void *user)
{
    (void)user;
    g_calls[g_call_count++] = call;
    return MCP_PENDING;
}

typedef struct locked_capture {
    pthread_mutex_t lock;
    capture c;
} locked_capture;

static mcp_status locked_send(void *ctx, mcp_str message, unsigned flags)
{
    locked_capture *lc = ctx;
    pthread_mutex_lock(&lc->lock);
    mcp_status st = cap_send(&lc->c, message, flags);
    pthread_mutex_unlock(&lc->lock);
    return st;
}

static void locked_done(void *ctx)
{
    locked_capture *lc = ctx;
    pthread_mutex_lock(&lc->lock);
    lc->c.done++;
    pthread_mutex_unlock(&lc->lock);
}

static void *complete_thread(void *arg)
{
    mcp_call *call = arg;
    if (mcp_call_add_text(call, MCP_STR("from a thread")) != MCP_OK) {
        mcp_call_complete(call, MCP_ERR_INTERNAL);
        return NULL;
    }
    mcp_call_complete(call, MCP_OK);
    return NULL;
}

UTEST(server, complete_and_cancel_from_threads)
{
    mcp_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(MCP_OK, add_tool(srv, "bg", h_collect, NULL));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    mcp_conn *conn = NULL;
    ASSERT_EQ(MCP_OK, mcp_conn_create(srv, &conn));
    locked_capture lc;
    memset(&lc, 0, sizeof lc);
    pthread_mutex_init(&lc.lock, NULL);
    mcp_sink sink = {locked_send, locked_done, &lc};
    g_call_count = 0;
    for (int i = 0; i < THREADS; i++) {
        char req[256];
        snprintf(req, sizeof req, CALL(% d, "bg", ""), i);
        mcp_inbound in = MCP_INBOUND_INIT;
        in.message = mcp_str_from_cstr(req);
        in.conn = conn;
        ASSERT_EQ(MCP_PENDING, mcp_server_dispatch(srv, &in, &sink));
    }
    ASSERT_EQ((size_t)THREADS, g_call_count);
    pthread_t th[THREADS];
    for (int i = 0; i < THREADS; i++) {
        ASSERT_EQ(0, pthread_create(&th[i], NULL, complete_thread, g_calls[i]));
    }
    mcp_conn_cancel_all(conn); /* races with the completions */
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
    }
    ASSERT_EQ((size_t)THREADS, lc.c.done);
    ASSERT_LE(lc.c.count, (size_t)THREADS);
    ASSERT_EQ((size_t)0, mcp_conn_inflight(conn));
    mcp_conn_destroy(conn);
    cap_reset(&lc.c);
    pthread_mutex_destroy(&lc.lock);
    mcp_server_destroy(srv);
}
#endif

/* ---- Result-building APIs per kind ------------------------------------------------------- */

static mcp_status h_resource(mcp_call *call, void *user)
{
    mcp_status *misuse = user;
    misuse[0] = mcp_call_add_text(call, MCP_STR("wrong kind"));
    misuse[1] = mcp_call_set_cache(call, (mcp_cache_hint){-1, MCP_CACHE_PUBLIC});
    misuse[2] = mcp_call_set_result_field(call, MCP_STR("contents"),
                                          mcp_json_mut_null(mcp_call_builder(call)));
    TRY(mcp_call_add_resource_blob(call, MCP_STR("x://r"), MCP_STR("application/octet-stream"),
                                   "\x00\x01\xfe", 3));
    TRY(mcp_call_set_cache(call, (mcp_cache_hint){60000, MCP_CACHE_PUBLIC}));
    return mcp_call_set_result_field(call, MCP_STR("extra"),
                                     mcp_json_mut_bool(mcp_call_builder(call), true));
}

static mcp_status h_prompt(mcp_call *call, void *user)
{
    mcp_status *misuse = user;
    mcp_json_builder *b = mcp_call_builder(call);
    misuse[3] = mcp_call_add_message(call, (mcp_role)7, NULL);
    misuse[4] = mcp_call_add_completion(call, MCP_STR("wrong kind"));
    TRY(mcp_call_set_description(call, MCP_STR("desc")));
    mcp_json_mut *img = mcp_json_mut_object(b);
    TRY(mcp_json_mut_obj_put(b, img, MCP_STR("type"), mcp_json_mut_string(b, MCP_STR("image"))));
    TRY(mcp_json_mut_obj_put(b, img, MCP_STR("data"), mcp_json_mut_string(b, MCP_STR("AA=="))));
    TRY(mcp_json_mut_obj_put(b, img, MCP_STR("mimeType"),
                             mcp_json_mut_string(b, MCP_STR("image/png"))));
    TRY(mcp_call_add_message(call, MCP_ROLE_ASSISTANT, img));
    return mcp_call_add_message_text(call, MCP_ROLE_USER, MCP_STR("hi"));
}

static mcp_status h_complete(mcp_call *call, void *user)
{
    mcp_status *misuse = user;
    misuse[5] = mcp_call_set_description(call, MCP_STR("wrong kind"));
    for (int i = 0; i < 105; i++) {
        char v[8];
        snprintf(v, sizeof v, "v%d", i);
        TRY(mcp_call_add_completion(call, mcp_str_from_cstr(v)));
    }
    return mcp_call_set_completion_total(call, 500, false);
}

static mcp_status h_sampling(mcp_call *call, void *user)
{
    (void)user;
    if (mcp_call_round(call) > 0) {
        return mcp_call_add_text(call, MCP_STR("sampled"));
    }
    mcp_json_builder *b = mcp_call_builder(call);
    TRY(mcp_call_request_input(call, MCP_STR("roots"), MCP_STR("roots/list"), NULL));
    mcp_json_mut *params = mcp_json_mut_object(b);
    TRY(mcp_json_mut_obj_put(b, params, MCP_STR("maxTokens"), mcp_json_mut_int64(b, 10)));
    TRY(mcp_json_mut_obj_put(b, params, MCP_STR("messages"), mcp_json_mut_array(b)));
    TRY(mcp_call_request_input(call, MCP_STR("s"), MCP_STR("sampling/createMessage"), params));
    if (mcp_call_request_input(call, MCP_STR("s"), MCP_STR("roots/list"), NULL) !=
            MCP_ERR_DUPLICATE_KEY &&
        mcp_call_request_input(call, MCP_STR("s"), MCP_STR("roots/list"), NULL) !=
            MCP_ERR_INVALID_ARGUMENT) {
        return MCP_ERR_INTERNAL;
    }
    if (mcp_call_request_input(call, MCP_STR("z"), MCP_STR("ping"), NULL) == MCP_OK) {
        return MCP_ERR_INTERNAL;
    }
    return MCP_INPUT_REQUIRED;
}

static mcp_status h_require(mcp_call *call, void *user)
{
    (void)user;
    if (mcp_call_require(call, MCP_CLIENT_CAP_SAMPLING | MCP_CLIENT_CAP_ELICITATION_URL) !=
        MCP_OK) {
        return MCP_ERR_UNSUPPORTED;
    }
    return mcp_call_add_text(call, MCP_STR("unreachable"));
}

UTEST(server, result_building_apis)
{
    mcp_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    mcp_status misuse[6];
    for (int i = 0; i < 6; i++) {
        misuse[i] = MCP_OK;
    }
    mcp_resource_def r = MCP_RESOURCE_DEF_INIT;
    r.uri = MCP_STR("x://r");
    r.name = MCP_STR("r");
    r.size = 3;
    r.annotations = MCP_STR("{\"priority\":0.5}");
    r.icons = MCP_STR("[{\"src\":\"https://example.com/i.png\"}]");
    r.meta = MCP_STR("{\"k\":1}");
    r.fn = h_resource;
    r.user = misuse;
    ASSERT_EQ(MCP_OK, mcp_server_add_resource(srv, &r));
    mcp_prompt_def p = MCP_PROMPT_DEF_INIT;
    p.name = MCP_STR("p");
    p.fn = h_prompt;
    p.user = misuse;
    ASSERT_EQ(MCP_OK, mcp_server_add_prompt(srv, &p));
    ASSERT_EQ(MCP_OK, mcp_server_set_completion(srv, h_complete, misuse));
    ASSERT_EQ(MCP_OK, add_tool(srv, "sample", h_sampling, NULL));
    ASSERT_EQ(MCP_OK, add_tool(srv, "require", h_require, NULL));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};

    ASSERT_EQ(
        MCP_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/list\",\"params\":{" META
                 "}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"size\":3") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"annotations\":{\"priority\":0.5}") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"icons\":[{\"src\":\"https://example.com/i.png\"}]") !=
                NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"_meta\":{\"k\":1}") != NULL);
    cap_reset(&c);

    ASSERT_EQ(
        MCP_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/read\",\"params\":{" META
                 ",\"uri\":\"x://r\"}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"blob\":\"AAH+\"") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"ttlMs\":60000,\"cacheScope\":\"public\"") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"extra\":true") != NULL);
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, misuse[0]);
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, misuse[1]);
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, misuse[2]);
    cap_reset(&c);

    ASSERT_EQ(MCP_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"prompts/get\",\"params\":{" META
                       ",\"name\":\"p\"}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"description\":\"desc\"") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "{\"role\":\"assistant\",\"content\":{\"type\":\"image\"") !=
                NULL);
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, misuse[3]);
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, misuse[4]);
    cap_reset(&c);

    ASSERT_EQ(
        MCP_OK,
        dispatch(
            srv, &c,
            "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"completion/complete\",\"params\":{" META
            ",\"ref\":{\"type\":\"ref/"
            "prompt\",\"name\":\"p\"},\"argument\":{\"name\":\"a\",\"value\":\"\"}}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"v99\"]") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"v100\"") == NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"total\":500") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"hasMore\":true") != NULL);
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, misuse[5]);
    cap_reset(&c);
    /* Completion for an unknown prompt or a resource that is not a template. */
    ASSERT_EQ(
        MCP_OK,
        dispatch(
            srv, &c,
            "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"completion/complete\",\"params\":{" META
            ",\"ref\":{\"type\":\"ref/"
            "prompt\",\"name\":\"nope\"},\"argument\":{\"name\":\"a\",\"value\":\"\"}}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "-32602") != NULL);
    cap_reset(&c);
    ASSERT_EQ(
        MCP_OK,
        dispatch(
            srv, &c,
            "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"completion/complete\",\"params\":{" META
            ",\"ref\":{\"type\":\"ref/bogus\"},\"argument\":{\"name\":\"a\",\"value\":\"\"}}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "-32602") != NULL);
    cap_reset(&c);

    /* Sampling and roots need their capabilities... */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL(7, "sample", "")));
    ASSERT_TRUE(strstr(cap_last(&c), "-32021") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"roots\":{}") != NULL);
    cap_reset(&c);
    /* ...and with them both requests go out. */
    ASSERT_EQ(
        MCP_OK,
        dispatch(
            srv, &c,
            "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/"
            "call\",\"params\":{\"name\":\"sample\",\"_meta\":{"
            "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
            "\"io.modelcontextprotocol/clientCapabilities\":{\"sampling\":{},\"roots\":{}}}}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"roots\":{\"method\":\"roots/list\"") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"method\":\"sampling/createMessage\"") != NULL);
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL(9, "require", "")));
    ASSERT_TRUE(strstr(cap_last(&c), "-32021") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"sampling\":{}") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"url\":{}") != NULL);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

static mcp_status h_res_text(mcp_call *call, void *user)
{
    return mcp_call_add_resource_text(call, MCP_STR("x://a"), MCP_STR(""),
                                      mcp_str_from_cstr((const char *)user));
}

UTEST(server, descriptor_validation)
{
    mcp_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.fn = h_text;
    t.name = MCP_STR("hdr_ok");
    t.input_schema = MCP_STR("{\"type\":\"object\",\"properties\":{"
                             "\"region\":{\"type\":\"string\",\"x-mcp-header\":\"Region\"},"
                             "\"n\":{\"type\":\"integer\",\"x-mcp-header\":\"X-N\"}}}");
    t.annotations.title = MCP_STR("T");
    t.annotations.read_only = MCP_HINT_TRUE;
    t.annotations.destructive = MCP_HINT_FALSE;
    t.annotations.idempotent = MCP_HINT_TRUE;
    t.annotations.open_world = MCP_HINT_FALSE;
    t.icons = MCP_STR("[{\"src\":\"data:image/png;base64,AA==\",\"mimeType\":\"image/png\"}]");
    t.meta = MCP_STR("{\"m\":true}");
    ASSERT_EQ(MCP_OK, mcp_server_add_tool(srv, &t));

    static const char *const bad_schemas[] = {
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\",\"x-mcp-header\":\"\"}}}",
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\",\"x-mcp-header\":\"has "
        "space\"}}}",
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"object\",\"x-mcp-header\":\"A\"}}}",
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\",\"x-mcp-header\":\"A\"},"
        "\"b\":{\"type\":\"string\",\"x-mcp-header\":\"a\"}}}",
        "{\"type\":\"object\",\"properties\":[]}",
        "[]",
    };
    for (size_t i = 0; i < sizeof bad_schemas / sizeof bad_schemas[0]; i++) {
        mcp_tool_def b = MCP_TOOL_DEF_INIT;
        b.fn = h_text;
        b.name = MCP_STR("bad");
        b.input_schema = mcp_str_from_cstr(bad_schemas[i]);
        EXPECT_NE(MCP_OK, mcp_server_add_tool(srv, &b));
    }
    mcp_tool_def bi = MCP_TOOL_DEF_INIT;
    bi.fn = h_text;
    bi.name = MCP_STR("bad_icons");
    bi.icons = MCP_STR("[{\"mimeType\":\"image/png\"}]");
    ASSERT_NE(MCP_OK, mcp_server_add_tool(srv, &bi));
    bi.icons = MCP_STR("{}");
    ASSERT_NE(MCP_OK, mcp_server_add_tool(srv, &bi));
    bi.icons = MCP_STR("");
    bi.meta = MCP_STR("[]");
    ASSERT_NE(MCP_OK, mcp_server_add_tool(srv, &bi));
    bi.meta = MCP_STR("");
    bi.output_schema = MCP_STR("[]"); /* must be a JSON object... */
    ASSERT_NE(MCP_OK, mcp_server_add_tool(srv, &bi));
    bi.output_schema = MCP_STR("{\"type\":\"array\"}"); /* ...but any schema (2026-07-28) */
    ASSERT_EQ(MCP_OK, mcp_server_add_tool(srv, &bi));

    mcp_prompt_arg dup[2] = {{MCP_STR_INIT("a"), {NULL, 0}, {NULL, 0}, false},
                             {MCP_STR_INIT("a"), {NULL, 0}, {NULL, 0}, false}};
    mcp_prompt_def p = MCP_PROMPT_DEF_INIT;
    p.name = MCP_STR("p");
    p.fn = h_text;
    p.args = dup;
    p.arg_count = 2;
    ASSERT_NE(MCP_OK, mcp_server_add_prompt(srv, &p));
    p.arg_count = 1;
    ASSERT_EQ(MCP_OK, mcp_server_add_prompt(srv, &p));
    ASSERT_EQ(MCP_ERR_DUPLICATE_KEY, mcp_server_add_prompt(srv, &p));

    mcp_resource_template_def rt = MCP_RESOURCE_TEMPLATE_DEF_INIT;
    rt.uri_template = MCP_STR("x://{a}");
    rt.name = MCP_STR("rt");
    rt.fn = h_res_text;
    rt.user = (void *)(uintptr_t)"template";
    ASSERT_EQ(MCP_OK, mcp_server_add_resource_template(srv, &rt));
    ASSERT_EQ(MCP_ERR_DUPLICATE_KEY, mcp_server_add_resource_template(srv, &rt));
    mcp_resource_def r = MCP_RESOURCE_DEF_INIT;
    r.uri = MCP_STR("x://a");
    r.name = MCP_STR("a");
    r.fn = h_res_text;
    r.user = (void *)(uintptr_t)"static";
    ASSERT_EQ(MCP_OK, mcp_server_add_resource(srv, &r));
    ASSERT_EQ(MCP_ERR_DUPLICATE_KEY, mcp_server_add_resource(srv, &r));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));

    capture c = {0};
    ASSERT_EQ(MCP_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{" META
                       "}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"annotations\":{\"title\":\"T\",\"readOnlyHint\":true,"
                                     "\"destructiveHint\":false,\"idempotentHint\":true,"
                                     "\"openWorldHint\":false}") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"_meta\":{\"m\":true}") != NULL);
    cap_reset(&c);
    /* A static resource wins over a template that also matches. */
    ASSERT_EQ(
        MCP_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/read\",\"params\":{" META
                 ",\"uri\":\"x://a\"}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"text\":\"static\"") != NULL);
    cap_reset(&c);
    ASSERT_EQ(
        MCP_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"resources/read\",\"params\":{" META
                 ",\"uri\":\"x://b\"}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"text\":\"template\"") != NULL);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

/* ---- Option validation, state limits, legacy errors, allocator use ---------------------- */

UTEST(server, json_limits_struct_size_is_checked_at_create)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("t");
    o.info.version = MCP_STR("1");
    mcp_server *srv = NULL;
    mcp_json_limits lim = {.max_depth = 64}; /* struct_size left at 0 */
    o.limits = &lim;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_create(&o, &srv));
    EXPECT_TRUE(srv == NULL);
    lim = (mcp_json_limits)MCP_JSON_LIMITS_INIT;
    lim.struct_size = (uint32_t)(sizeof lim + 8);
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_server_create(&o, &srv));
    EXPECT_TRUE(srv == NULL);

    /* An older, shorter mcp_json_limits: only its own fields are read. */
    lim = (mcp_json_limits)MCP_JSON_LIMITS_INIT;
    lim.struct_size = (uint32_t)offsetof(mcp_json_limits, max_input_bytes);
    lim.max_depth = 4;       /* enough for the request below, not for six levels */
    lim.max_input_bytes = 1; /* beyond struct_size: ignored */
    ASSERT_EQ(MCP_OK, mcp_server_create(&o, &srv));
    /* Copied by create: later changes to the caller's struct are not seen. */
    lim = (mcp_json_limits)MCP_JSON_LIMITS_INIT;
    lim.max_input_bytes = 1;
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    ASSERT_EQ(MCP_OK, dispatch(srv, &c,
                               "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\","
                               "\"params\":{" META "}}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\"") != NULL);
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, "[[[[[[1]]]]]]"));
    EXPECT_TRUE(strstr(cap_last(&c), "-32600") != NULL); /* the depth limit, not -32700 */
    cap_reset(&c);
    mcp_server_destroy(srv);
}

/* Sets a good state, then fails to replace it with one past max_state_bytes (8). */
static mcp_status h_state_keep(mcp_call *call, void *user)
{
    (void)user;
    if (mcp_call_round(call) > 0) {
        const void *data = NULL;
        size_t len = 0;
        if (!mcp_call_state(call, &data, &len) || len != 4 || memcmp(data, "good", 4) != 0) {
            return mcp_call_fail(call, -32603, MCP_STR("state lost"), NULL);
        }
        return mcp_call_add_text(call, MCP_STR("kept"));
    }
    if (mcp_call_set_state(call, "good", 4) != MCP_OK ||
        mcp_call_set_state(call, "too long!", 9) != MCP_ERR_LIMIT_EXCEEDED) {
        return mcp_call_fail(call, -32603, MCP_STR("set_state"), NULL);
    }
    mcp_json_builder *b = mcp_call_builder(call);
    mcp_json_mut *schema = mcp_json_mut_object(b);
    mcp_status s =
        mcp_json_mut_obj_put(b, schema, MCP_STR("type"), mcp_json_mut_string(b, MCP_STR("object")));
    if (s == MCP_OK) {
        s = mcp_call_request_elicitation(call, MCP_STR("q"), MCP_STR("more?"), schema);
    }
    return s == MCP_OK ? MCP_INPUT_REQUIRED : s;
}

static mcp_server *state_server(size_t max_state_bytes, const char *name, mcp_handler_fn fn)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.max_state_bytes = max_state_bytes;
    mcp_server *srv = new_server(&o);
    if (srv == NULL || add_tool(srv, name, fn, NULL) != MCP_OK || mcp_server_start(srv) != MCP_OK) {
        mcp_server_destroy(srv);
        return NULL;
    }
    return srv;
}

UTEST(server, failed_state_replacement_keeps_the_earlier_state)
{
    mcp_server *srv = state_server(8, "ask", h_state_keep);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    char state[1024];
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, ASK(1)));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, ask_retry(srv, &c, state, NULL));
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"kept\"") != NULL);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

UTEST(server, state_limit_near_size_max_does_not_wrap)
{
    mcp_server *srv = state_server(SIZE_MAX, "ask", h_ask);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    char state[1024];
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, ASK(1)));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, ask_retry(srv, &c, state, NULL));
    EXPECT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") == NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "\"resultType\":\"input_required\"") != NULL);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

static mcp_status legacy_send(mcp_server *srv, mcp_session *s, capture *c, const char *json)
{
    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = mcp_str_from_cstr(json);
    in.session = s;
    mcp_sink sink = {cap_send, cap_done, c};
    return mcp_server_dispatch(srv, &in, &sink);
}

UTEST(server, legacy_missing_capability_is_invalid_params)
{
    mcp_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(MCP_OK, add_tool(srv, "require", h_require, NULL));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    mcp_session *s = NULL;
    ASSERT_EQ(MCP_OK, mcp_session_create(srv, &s));
    capture c = {0};
    ASSERT_EQ(MCP_OK, legacy_send(srv, s, &c,
                                  "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                                  "\"params\":{\"protocolVersion\":\"2025-11-25\","
                                  "\"capabilities\":{},\"clientInfo\":{\"name\":\"c\","
                                  "\"version\":\"1\"}}}"));
    ASSERT_TRUE(mcp_session_is_active(s));
    ASSERT_EQ(
        MCP_OK,
        legacy_send(srv, s, &c, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, legacy_send(srv, s, &c,
                                  "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                                  "\"params\":{\"name\":\"require\"}}"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(strstr(c.msgs[0], "\"code\":-32602") != NULL);
    EXPECT_TRUE(strstr(c.msgs[0], "\"requiredCapabilities\"") != NULL);
    EXPECT_EQ(0u, c.flags[0] & MCP_SINK_REJECTED); /* HTTP 200, as legacy errors travel */
    cap_reset(&c);
    mcp_session_destroy(s);
    mcp_server_destroy(srv);
}

UTEST(server, legacy_session_keeps_the_capabilities_it_was_told)
{
    mcp_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(MCP_OK, add_tool(srv, "only", h_text, NULL));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    mcp_session *s = NULL;
    ASSERT_EQ(MCP_OK, mcp_session_create(srv, &s));
    capture c = {0};
    /* Answered before initialize too. */
    ASSERT_EQ(MCP_OK,
              legacy_send(srv, s, &c, "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"ping\"}"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(strstr(c.msgs[0], "\"result\":{}") != NULL);
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, legacy_send(srv, s, &c,
                                  "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                                  "\"params\":{\"protocolVersion\":\"2025-11-25\","
                                  "\"capabilities\":{},\"clientInfo\":{\"name\":\"c\","
                                  "\"version\":\"1\"}}}"));
    ASSERT_TRUE(strstr(c.msgs[0], "\"tools\":{") != NULL);
    cap_reset(&c);
    /* The last tool goes: the session still has the capability, with an empty list. */
    ASSERT_EQ(MCP_OK, mcp_server_remove_tool(srv, MCP_STR("only")));
    ASSERT_EQ(MCP_OK,
              legacy_send(srv, s, &c, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(strstr(c.msgs[0], "\"tools\":[]") != NULL);
    cap_reset(&c);
    /* A session initialized now is not told about tools. */
    mcp_session *s2 = NULL;
    ASSERT_EQ(MCP_OK, mcp_session_create(srv, &s2));
    ASSERT_EQ(MCP_OK, legacy_send(srv, s2, &c,
                                  "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                                  "\"params\":{\"protocolVersion\":\"2025-11-25\","
                                  "\"capabilities\":{},\"clientInfo\":{\"name\":\"c\","
                                  "\"version\":\"1\"}}}"));
    EXPECT_TRUE(strstr(c.msgs[0], "\"tools\"") == NULL);
    cap_reset(&c);
    ASSERT_EQ(MCP_OK,
              legacy_send(srv, s2, &c, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}"));
    EXPECT_TRUE(strstr(c.msgs[0], "-32601") != NULL);
    cap_reset(&c);
    mcp_session_destroy(s2);
    mcp_session_destroy(s);
    mcp_server_destroy(srv);
}

/* ---- Batches (2025-03-26) --------------------------------------------------- */

#define INIT_AS(version)                                                                           \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":"     \
    "\"" version "\",\"capabilities\":{\"elicitation\":{}},\"clientInfo\":{\"name\":\"c\","        \
    "\"version\":\"1\"}}}"
#define PING(id) "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"ping\"}"
#define PONG(id) "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"result\":{}}"
#define RUN(id, tool)                                                                              \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"tools/call\",\"params\":{\"name\":\"" tool   \
    "\"}}"
#define CANCEL(id)                                                                                 \
    "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{\"requestId\":" #id   \
    "}}"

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

/* A session of the given revision on a server with a few tools; NULL on failure. */
static mcp_session *batch_session(mcp_server *srv, const char *init)
{
    mcp_session *s = NULL;
    if (mcp_session_create(srv, &s) != MCP_OK) {
        return NULL;
    }
    capture c = {0};
    (void)legacy_send(srv, s, &c, init);
    cap_reset(&c);
    return s;
}

static mcp_server *batch_server(void)
{
    static mcp_status progress[6];
    mcp_server *srv = new_server(NULL);
    if (srv == NULL || add_tool(srv, "text", h_text, NULL) != MCP_OK ||
        add_tool(srv, "pending", h_pending, NULL) != MCP_OK ||
        add_tool(srv, "ask", h_ask, NULL) != MCP_OK ||
        add_tool(srv, "progress", h_progress, progress) != MCP_OK ||
        mcp_server_start(srv) != MCP_OK) {
        mcp_server_destroy(srv);
        return NULL;
    }
    return srv;
}

UTEST(server, batch_is_answered_with_one_array)
{
    mcp_server *srv = batch_server();
    ASSERT_TRUE(srv != NULL);
    mcp_session *s = batch_session(srv, INIT_AS("2025-03-26"));
    ASSERT_TRUE(mcp_session_is_active(s));
    capture c = {0};
    ASSERT_EQ(MCP_OK,
              legacy_send(srv, s, &c,
                          "[" PING(2) ",{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
                                      "initialized\"}," RUN(3, "text") ",7," PING("x") "]"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_EQ(MCP_SINK_FINAL, c.flags[0]);
    EXPECT_STREQ("[" PONG(2) ",{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"content\":[{\"type\":"
                             "\"text\",\"text\":\"ok\"}]}},{\"jsonrpc\":\"2.0\",\"error\":{"
                             "\"code\":-32600,\"message\":\"Invalid Request: message must be a "
                             "JSON object\"}}," PONG("x") "]",
                 c.msgs[0]);
    cap_reset(&c);
    /* One request: an array still. */
    ASSERT_EQ(MCP_OK, legacy_send(srv, s, &c, "[" PING(4) "]"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_STREQ("[" PONG(4) "]", c.msgs[0]);
    cap_reset(&c);
    /* An error in it is not an error of the batch: no HTTP error status. */
    ASSERT_EQ(MCP_OK, legacy_send(srv, s, &c, "[[]]"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_EQ(MCP_SINK_FINAL, c.flags[0]);
    EXPECT_TRUE(strncmp(c.msgs[0], "[{", 2) == 0);
    EXPECT_TRUE(strstr(c.msgs[0], "-32600") != NULL);
    cap_reset(&c);
    /* Nothing to answer. */
    ASSERT_EQ(MCP_OK, legacy_send(srv, s, &c,
                                  "[" CANCEL(9) ",{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}]"));
    EXPECT_EQ((size_t)0, c.count);
    EXPECT_EQ((size_t)1, c.done);
    cap_reset(&c);
    mcp_session_destroy(s);
    mcp_server_destroy(srv);
}

UTEST(server, batch_is_refused_where_there_are_none)
{
    mcp_server *srv = batch_server();
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    /* Other revisions, and a session that is not initialized. */
    static const char *const inits[] = {INIT_AS("2025-06-18"), INIT_AS("2025-11-25"), PING(1)};
    for (size_t i = 0; i < sizeof inits / sizeof inits[0]; i++) {
        mcp_session *s = batch_session(srv, inits[i]);
        ASSERT_TRUE(s != NULL);
        ASSERT_EQ(MCP_OK, legacy_send(srv, s, &c, "[" INIT_AS("2025-03-26") "]"));
        EXPECT_EQ(i < 2, mcp_session_is_active(s));
        ASSERT_EQ((size_t)1, c.count);
        EXPECT_TRUE(strstr(c.msgs[0], "batch requests are not supported") != NULL);
        EXPECT_EQ(MCP_SINK_FINAL | MCP_SINK_REJECTED, c.flags[0]);
        cap_reset(&c);
        mcp_session_destroy(s);
    }
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, "[" PING(1) "]"));
    EXPECT_TRUE(strstr(cap_last(&c), "batch requests are not supported") != NULL);
    cap_reset(&c);

    mcp_session *s = batch_session(srv, INIT_AS("2025-03-26"));
    ASSERT_TRUE(s != NULL);
    /* initialize must not be in a batch; the session is initialized already. */
    ASSERT_EQ(MCP_OK, legacy_send(srv, s, &c, "[" INIT_AS("2025-03-26") "]"));
    EXPECT_TRUE(strstr(cap_last(&c), "-32600") != NULL);
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, legacy_send(srv, s, &c, "[]"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(c.msgs[0][0] == '{');
    EXPECT_TRUE(strstr(c.msgs[0], "the batch is empty") != NULL);
    EXPECT_EQ(MCP_SINK_FINAL | MCP_SINK_REJECTED, c.flags[0]);
    cap_reset(&c);
    /* 100 messages are taken, 101 are not. */
    for (size_t n = 100; n <= 101; n++) {
        static char big[8192];
        size_t len = 0;
        for (size_t i = 0; i < n; i++) {
            ASSERT_TRUE(append(big, sizeof big, &len, i == 0 ? "[" : ","));
            ASSERT_TRUE(append(big, sizeof big, &len, PING(5)));
        }
        ASSERT_TRUE(append(big, sizeof big, &len, "]"));
        ASSERT_EQ(MCP_OK, legacy_send(srv, s, &c, big));
        ASSERT_EQ((size_t)1, c.count);
        EXPECT_EQ(n == 101, strstr(c.msgs[0], "too many messages in the batch") != NULL);
        EXPECT_EQ(n == 100, strstr(c.msgs[0], PONG(5)) != NULL);
        cap_reset(&c);
    }
    mcp_session_destroy(s);
    mcp_server_destroy(srv);
}

UTEST(server, batch_waits_for_its_last_request)
{
    mcp_server *srv = batch_server();
    ASSERT_TRUE(srv != NULL);
    mcp_session *s = batch_session(srv, INIT_AS("2025-03-26"));
    ASSERT_TRUE(s != NULL);
    capture c = {0};
    ASSERT_EQ(MCP_PENDING, legacy_send(srv, s, &c, "[" RUN(2, "pending") "," PING(3) "]"));
    EXPECT_EQ((size_t)0, c.count);
    EXPECT_EQ((size_t)0, c.done);
    mcp_call_complete(g_pending, MCP_OK);
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_STREQ("[" PONG(3) ",{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"content\":[]}}]",
                 c.msgs[0]);
    cap_reset(&c);
    /* A request cancelled meanwhile is left out, also when nothing else is left. */
    ASSERT_EQ(MCP_PENDING, legacy_send(srv, s, &c, "[" RUN(4, "pending") "," PING(5) "]"));
    capture other = {0};
    ASSERT_EQ(MCP_OK, legacy_send(srv, s, &other, CANCEL(4)));
    mcp_call_complete(g_pending, MCP_OK);
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_STREQ("[" PONG(5) "]", c.msgs[0]);
    cap_reset(&c);
    ASSERT_EQ(MCP_PENDING, legacy_send(srv, s, &c, "[" RUN(6, "pending") "," CANCEL(6) "]"));
    mcp_call_complete(g_pending, MCP_OK);
    EXPECT_EQ((size_t)0, c.count);
    EXPECT_EQ((size_t)1, c.done);
    cap_reset(&c);

    /* Notifications and input requests go out at once, before the array. */
    ASSERT_EQ(MCP_PENDING,
              legacy_send(srv, s, &c,
                          "[{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{"
                          "\"name\":\"progress\",\"_meta\":{\"progressToken\":\"p\"}}}," RUN(
                              8, "ask") "]"));
    ASSERT_GE(c.count, (size_t)2);
    for (size_t i = 0; i < c.count; i++) {
        EXPECT_EQ(0u, c.flags[i]);
        EXPECT_TRUE(c.msgs[i][0] == '{');
    }
    EXPECT_TRUE(strstr(c.msgs[0], "notifications/progress") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "elicitation/create") != NULL);
    size_t before = c.count;
    /* The answer may come in a batch too. */
    ASSERT_EQ(MCP_OK, legacy_send(srv, s, &other,
                                  "[{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":{\"code\":-1,"
                                  "\"message\":\"refused\"}}]"));
    EXPECT_EQ((size_t)0, other.count);
    ASSERT_EQ(before + 1, c.count);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_EQ(MCP_SINK_FINAL, c.flags[before]);
    EXPECT_TRUE(strncmp(c.msgs[before], "[{\"jsonrpc\":\"2.0\",\"id\":7,\"result\"", 32) == 0);
    EXPECT_TRUE(strstr(c.msgs[before], "{\"jsonrpc\":\"2.0\",\"id\":8,\"error\"") != NULL);
    cap_reset(&c);
    cap_reset(&other);
    mcp_session_destroy(s);
    mcp_server_destroy(srv);
}

UTEST(server, batch_oom_sweep)
{
    long completed = 0;
    for (long fail = 0; fail < 100000; fail++) {
        test_alloc ta;
        test_alloc_init(&ta, fail);
        mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
        o.allocator = &ta.base;
        o.info.name = MCP_STR("t");
        o.info.version = MCP_STR("1");
        mcp_server *srv = NULL;
        if (mcp_server_create(&o, &srv) == MCP_OK) {
            mcp_session *s = NULL;
            if (add_tool(srv, "text", h_text, NULL) == MCP_OK && mcp_server_start(srv) == MCP_OK) {
                s = batch_session(srv, INIT_AS("2025-03-26"));
            }
            if (s != NULL && mcp_session_is_active(s)) {
                capture c = {0};
                mcp_status st =
                    legacy_send(srv, s, &c, "[" PING(2) "," RUN(3, "text") "," PING(4) "]");
                if (st == MCP_ERR_NO_MEMORY) {
                    ASSERT_EQ((size_t)0, c.count + c.done);
                } else {
                    /* Every response gets out, in the array or on its own. */
                    ASSERT_EQ(MCP_OK, st);
                    ASSERT_EQ((size_t)1, c.done);
                    size_t answers = 0;
                    for (size_t i = 0; i < c.count; i++) {
                        for (const char *p = c.msgs[i]; (p = strstr(p, "\"jsonrpc\"")) != NULL;
                             p++) {
                            answers++;
                        }
                    }
                    ASSERT_GE(answers, ta.failures != 0 ? (size_t)1 : (size_t)3);
                    ASSERT_LE(answers, (size_t)3);
                }
                cap_reset(&c);
            }
            mcp_session_destroy(s);
            mcp_server_destroy(srv);
        }
        ASSERT_EQ(0, ta.live);
        if (ta.failures == 0) {
            completed = fail;
            break;
        }
    }
    ASSERT_GT(completed, 10);
}

#if !defined(_WIN32)
UTEST(server, batch_completes_from_threads)
{
    mcp_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(MCP_OK, add_tool(srv, "bg", h_collect, NULL));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    mcp_session *s = batch_session(srv, INIT_AS("2025-03-26"));
    ASSERT_TRUE(s != NULL);
    char body[1024];
    size_t len = 0;
    for (int i = 0; i < THREADS; i++) {
        char run[128];
        (void)snprintf(run, sizeof run,
                       "%c{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"tools/call\","
                       "\"params\":{\"name\":\"bg\"}}",
                       i == 0 ? '[' : ',', i + 2);
        ASSERT_TRUE(append(body, sizeof body, &len, run));
    }
    ASSERT_TRUE(append(body, sizeof body, &len, "]"));
    locked_capture lc;
    memset(&lc, 0, sizeof lc);
    pthread_mutex_init(&lc.lock, NULL);
    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = mcp_str_from_cstr(body);
    in.session = s;
    mcp_sink sink = {locked_send, locked_done, &lc};
    g_call_count = 0;
    ASSERT_EQ(MCP_PENDING, mcp_server_dispatch(srv, &in, &sink));
    ASSERT_EQ((size_t)THREADS, g_call_count);
    pthread_t th[THREADS];
    for (int i = 0; i < THREADS; i++) {
        ASSERT_EQ(0, pthread_create(&th[i], NULL, complete_thread, g_calls[i]));
    }
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
    }
    ASSERT_EQ((size_t)1, lc.c.done);
    ASSERT_EQ((size_t)1, lc.c.count);
    mcp_json_doc *doc = NULL;
    ASSERT_EQ(MCP_OK, mcp_json_parse(lc.c.msgs[0], strlen(lc.c.msgs[0]), NULL, NULL, &doc, NULL));
    EXPECT_EQ((size_t)THREADS, mcp_json_size(mcp_json_doc_root(doc)));
    mcp_json_doc_free(doc);
    cap_reset(&lc.c);
    pthread_mutex_destroy(&lc.lock);
    mcp_session_destroy(s);
    mcp_server_destroy(srv);
}
#endif

/* Records the subscribe_check calls; refuses everything outside "x://pub". */
typedef struct sub_seen {
    int calls;
    char principal[16];
    char scopes[16];
} sub_seen;

static void copy_str(char *dst, size_t cap, mcp_str s)
{
    size_t n = s.len < cap - 1 ? s.len : cap - 1;
    if (n != 0) {
        memcpy(dst, s.ptr, n);
    }
    dst[n] = '\0';
}

static bool sub_check(void *user, mcp_str uri, mcp_str principal, mcp_str scopes)
{
    sub_seen *w = user;
    w->calls++;
    copy_str(w->principal, sizeof w->principal, principal);
    copy_str(w->scopes, sizeof w->scopes, scopes);
    return mcp_str_eq(uri, MCP_STR("x://pub"));
}

static mcp_status send_as(mcp_server *srv, mcp_session *s, mcp_conn *conn, capture *c,
                          const char *json)
{
    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = mcp_str_from_cstr(json);
    in.session = s;
    in.conn = conn;
    in.principal = MCP_STR("alice");
    in.scopes = MCP_STR("read");
    mcp_sink sink = {cap_send, cap_done, c};
    return mcp_server_dispatch(srv, &in, &sink);
}

UTEST(server, subscribe_check_decides_which_uris_are_watched)
{
    sub_seen w;
    memset(&w, 0, sizeof w);
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.resource_updates = true;
    o.list_changed = MCP_LIST_TOOLS;
    o.subscribe_check = sub_check;
    o.subscribe_user = &w;
    mcp_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));

    /* resources/subscribe in a session of 2025-11-25. */
    mcp_session *s = NULL;
    ASSERT_EQ(MCP_OK, mcp_session_create(srv, &s));
    capture notes = {0};
    mcp_sink note_sink = {cap_send, NULL, &notes};
    mcp_session_set_sink(s, &note_sink);
    capture c = {0};
    ASSERT_EQ(MCP_OK, send_as(srv, s, NULL, &c,
                              "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                              "\"params\":{\"protocolVersion\":\"2025-11-25\","
                              "\"capabilities\":{},\"clientInfo\":{\"name\":\"c\","
                              "\"version\":\"1\"}}}"));
    ASSERT_EQ(MCP_OK, send_as(srv, s, NULL, &c,
                              "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, send_as(srv, s, NULL, &c,
                              "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/subscribe\","
                              "\"params\":{\"uri\":\"x://secret\"}}"));
    ASSERT_EQ((size_t)1, c.count);
    /* The same answer as an unknown resource. */
    EXPECT_TRUE(strstr(c.msgs[0], "\"code\":-32602") != NULL);
    EXPECT_TRUE(strstr(c.msgs[0], "\"message\":\"Resource not found\"") != NULL);
    EXPECT_TRUE(strstr(c.msgs[0], "\"data\":{\"uri\":\"x://secret\"}") != NULL);
    EXPECT_EQ(1, w.calls);
    EXPECT_STREQ("alice", w.principal);
    EXPECT_STREQ("read", w.scopes);
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, send_as(srv, s, NULL, &c,
                              "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"resources/subscribe\","
                              "\"params\":{\"uri\":\"x://pub\"}}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\":{}") != NULL);
    EXPECT_EQ(2, w.calls);
    cap_reset(&c);
    /* Unsubscribing is never refused, and does not ask. */
    ASSERT_EQ(MCP_OK, send_as(srv, s, NULL, &c,
                              "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"resources/unsubscribe\","
                              "\"params\":{\"uri\":\"x://secret\"}}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\":{}") != NULL);
    EXPECT_EQ(2, w.calls);
    cap_reset(&c);

    /* subscriptions/listen: a refused URI is left out of the acknowledged filter. */
    mcp_conn *conn = NULL;
    ASSERT_EQ(MCP_OK, mcp_conn_create(srv, &conn));
    capture l = {0};
    ASSERT_EQ(MCP_PENDING,
              send_as(srv, NULL, conn, &l,
                      "{\"jsonrpc\":\"2.0\",\"id\":\"s1\",\"method\":\"subscriptions/listen\","
                      "\"params\":{" META ",\"notifications\":{\"resourceSubscriptions\":"
                      "[\"x://secret\",\"x://pub\"]}}}"));
    ASSERT_EQ((size_t)1, l.count);
    EXPECT_TRUE(strstr(l.msgs[0], "\"resourceSubscriptions\":[\"x://pub\"]") != NULL);
    EXPECT_EQ(4, w.calls);

    /* Only the accepted URI is watched, by the session and by the stream. */
    EXPECT_EQ(MCP_OK, mcp_server_notify_resource_updated(srv, MCP_STR("x://secret")));
    EXPECT_EQ((size_t)0, notes.count);
    EXPECT_EQ((size_t)1, l.count);
    EXPECT_EQ(MCP_OK, mcp_server_notify_resource_updated(srv, MCP_STR("x://pub")));
    EXPECT_EQ((size_t)1, notes.count);
    EXPECT_EQ((size_t)2, l.count);

    mcp_conn_end_subscriptions(conn);
    mcp_conn_destroy(conn);
    cap_reset(&l);
    mcp_session_destroy(s);
    cap_reset(&notes);
    mcp_server_destroy(srv);
}

/* Frees through malloc, and notes a freed block that holds an "Unknown tool: " message. */
static int g_message_freed;
static void *msg_alloc(void *ctx, size_t size)
{
    (void)ctx;
    return calloc(size < 16 ? 16 : size, 1); /* msg_free may compare 14 bytes */
}
static void *msg_realloc(void *ctx, void *ptr, size_t old_size, size_t new_size)
{
    (void)ctx;
    (void)old_size;
    return realloc(ptr, new_size < 16 ? 16 : new_size);
}
static void msg_free(void *ctx, void *ptr)
{
    (void)ctx;
    if (strncmp((const char *)ptr, "Unknown tool: ", 14) == 0) {
        g_message_freed++;
    }
    free(ptr);
}

UTEST(server, error_messages_use_the_server_allocator)
{
    mcp_allocator alloc = {msg_alloc, msg_realloc, msg_free, NULL};
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.allocator = &alloc;
    mcp_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(MCP_OK, add_tool(srv, "text", h_text, NULL));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    g_message_freed = 0;
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL(1, "nope", "")));
    EXPECT_TRUE(strstr(cap_last(&c), "Unknown tool: nope") != NULL);
    EXPECT_EQ(1, g_message_freed);
    cap_reset(&c);
    mcp_server_destroy(srv);
}

/* ---- OpenTelemetry trace context and _meta -------------------------------------- */

typedef struct trace_seen {
    bool found;
    char traceparent[128];
    char tracestate[128];
    char baggage[128];
    bool has_meta;
    bool has_extension;
} trace_seen;

static mcp_status h_trace(mcp_call *call, void *user)
{
    trace_seen *seen = user;
    memset(seen, 0, sizeof *seen);
    mcp_trace_context t;
    seen->found = mcp_call_trace_context(call, &t);
    copy_str(seen->traceparent, sizeof seen->traceparent, t.traceparent);
    copy_str(seen->tracestate, sizeof seen->tracestate, t.tracestate);
    copy_str(seen->baggage, sizeof seen->baggage, t.baggage);
    const mcp_json *meta = mcp_call_meta(call);
    seen->has_meta = meta != NULL;
    seen->has_extension = mcp_json_obj_get(meta, MCP_STR("com.example/flag")) != NULL;
    return mcp_call_add_text(call, MCP_STR("ok"));
}

#define TP "00-0af7651916cd43dd8448eb211c80319c-00f067aa0ba902b7-01"
#define TRACE_CALL(id, extra)                                                                      \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id                                                             \
    ",\"method\":\"tools/call\",\"params\":{\"name\":\"trace\","                                   \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{}" extra "}}}"

UTEST(server, trace_context_and_meta_reach_the_handler)
{
    mcp_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    trace_seen seen;
    ASSERT_EQ(MCP_OK, add_tool(srv, "trace", h_trace, &seen));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};

    /* All three, plus an extension key. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c,
                               TRACE_CALL(1, ",\"traceparent\":\"" TP "\",\"tracestate\":"
                                             "\"rojo=00f067aa0ba902b7,congo=t61rcWkgMzE\","
                                             "\"baggage\":\"userId=alice, isProduction=false\","
                                             "\"com.example/flag\":true")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"ok\"") != NULL);
    EXPECT_TRUE(seen.found);
    EXPECT_STREQ(TP, seen.traceparent);
    EXPECT_STREQ("rojo=00f067aa0ba902b7,congo=t61rcWkgMzE", seen.tracestate);
    EXPECT_STREQ("userId=alice, isProduction=false", seen.baggage);
    EXPECT_TRUE(seen.has_meta);
    EXPECT_TRUE(seen.has_extension);
    cap_reset(&c);

    /* An all-zero trace-id: the traceparent and its tracestate are dropped, the
     * baggage stays, and the request still succeeds. */
    ASSERT_EQ(MCP_OK,
              dispatch(srv, &c,
                       TRACE_CALL(2, ",\"traceparent\":\"00-"
                                     "00000000000000000000000000000000-00f067aa0ba902b7-"
                                     "01\",\"tracestate\":\"rojo=1\",\"baggage\":\"k=v\"")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"ok\"") != NULL);
    EXPECT_FALSE(seen.found);
    EXPECT_STREQ("", seen.traceparent);
    EXPECT_STREQ("", seen.tracestate);
    EXPECT_STREQ("k=v", seen.baggage);
    cap_reset(&c);

    /* A good traceparent keeps going without a bad tracestate or baggage. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c,
                               TRACE_CALL(3, ",\"traceparent\":\"" TP "\",\"tracestate\":"
                                             "\"Bad Key=1\",\"baggage\":\"no-equals\"")));
    EXPECT_TRUE(seen.found);
    EXPECT_STREQ(TP, seen.traceparent);
    EXPECT_STREQ("", seen.tracestate);
    EXPECT_STREQ("", seen.baggage);
    cap_reset(&c);

    /* Not strings; a future version with an extra field is accepted. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, TRACE_CALL(4, ",\"traceparent\":7,\"baggage\":{}")));
    EXPECT_FALSE(seen.found);
    EXPECT_STREQ("", seen.baggage);
    cap_reset(&c);
    ASSERT_EQ(MCP_OK,
              dispatch(srv, &c,
                       TRACE_CALL(5, ",\"traceparent\":\"cc-0af7651916cd43dd8448eb211c80319c-"
                                     "00f067aa0ba902b7-01-what-comes-next\"")));
    EXPECT_TRUE(seen.found);
    cap_reset(&c);

    /* No trace keys. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, TRACE_CALL(6, "")));
    EXPECT_FALSE(seen.found);
    EXPECT_TRUE(seen.has_meta);
    EXPECT_FALSE(seen.has_extension);
    cap_reset(&c);

    mcp_trace_context t;
    EXPECT_FALSE(mcp_call_trace_context(NULL, &t));
    EXPECT_EQ(0u, t.traceparent.len);
    EXPECT_FALSE(mcp_call_trace_context(NULL, NULL));
    EXPECT_TRUE(mcp_call_meta(NULL) == NULL);
    mcp_server_destroy(srv);
}

/* ---- Deprecation hook ------------------------------------------------------------- */

typedef struct dep_log {
    unsigned count[8];
    unsigned total;
    char last[256];
} dep_log;

static void on_dep(void *user, mcp_deprecation feature, mcp_str detail)
{
    dep_log *d = user;
    if ((unsigned)feature < 8) {
        d->count[feature]++;
    }
    d->total++;
    copy_str(d->last, sizeof d->last, detail);
}

static mcp_status h_deprecated_inputs(mcp_call *call, void *user)
{
    (void)user;
    if (mcp_call_round(call) > 0) {
        return mcp_call_add_text(call, MCP_STR("done"));
    }
    mcp_json_builder *b = mcp_call_builder(call);
    TRY(mcp_call_request_input(call, MCP_STR("r"), MCP_STR("roots/list"), NULL));
    mcp_json_mut *params = mcp_json_mut_object(b);
    TRY(mcp_json_mut_obj_put(b, params, MCP_STR("maxTokens"), mcp_json_mut_int64(b, 10)));
    TRY(mcp_json_mut_obj_put(b, params, MCP_STR("messages"), mcp_json_mut_array(b)));
    TRY(mcp_json_mut_obj_put(b, params, MCP_STR("includeContext"),
                             mcp_json_mut_string(b, MCP_STR("thisServer"))));
    TRY(mcp_call_request_input(call, MCP_STR("s"), MCP_STR("sampling/createMessage"), params));
    return MCP_INPUT_REQUIRED;
}

static mcp_status h_sample_none(mcp_call *call, void *user)
{
    (void)user;
    mcp_json_builder *b = mcp_call_builder(call);
    mcp_json_mut *params = mcp_json_mut_object(b);
    TRY(mcp_json_mut_obj_put(b, params, MCP_STR("maxTokens"), mcp_json_mut_int64(b, 10)));
    TRY(mcp_json_mut_obj_put(b, params, MCP_STR("messages"), mcp_json_mut_array(b)));
    TRY(mcp_json_mut_obj_put(b, params, MCP_STR("includeContext"),
                             mcp_json_mut_string(b, MCP_STR("none"))));
    TRY(mcp_call_request_input(call, MCP_STR("s"), MCP_STR("sampling/createMessage"), params));
    return MCP_INPUT_REQUIRED;
}

#define DEP_CALL(id, name)                                                                         \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"tools/call\",\"params\":{\"name\":\"" name   \
    "\",\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                    \
    "\"io.modelcontextprotocol/clientCapabilities\":{\"sampling\":{},\"roots\":{}}}}}"

UTEST(server, deprecation_hook_reports_each_feature_once)
{
    EXPECT_STREQ("roots", mcp_deprecation_name(MCP_DEPRECATION_ROOTS));
    EXPECT_STREQ("dynamic-client-registration",
                 mcp_deprecation_name(MCP_DEPRECATION_DYNAMIC_CLIENT_REGISTRATION));
    EXPECT_TRUE(mcp_deprecation_name((mcp_deprecation)0) == NULL);
    EXPECT_TRUE(mcp_deprecation_name((mcp_deprecation)99) == NULL);

    /* Without logging nothing is reported at create. */
    dep_log d;
    memset(&d, 0, sizeof d);
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.on_deprecation = on_dep;
    o.deprecation_user = &d;
    mcp_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    EXPECT_EQ(0u, d.total);
    mcp_server_destroy(srv);

    o.logging = true;
    srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    EXPECT_EQ(1u, d.count[MCP_DEPRECATION_LOGGING]);
    EXPECT_TRUE(strstr(d.last, "logging") != NULL);
    ASSERT_EQ(MCP_OK, add_tool(srv, "inputs", h_deprecated_inputs, NULL));
    ASSERT_EQ(MCP_OK, add_tool(srv, "none", h_sample_none, NULL));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};

    /* includeContext "none" is not deprecated. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, DEP_CALL(1, "none")));
    EXPECT_EQ(1u, d.count[MCP_DEPRECATION_SAMPLING]);
    EXPECT_EQ(0u, d.count[MCP_DEPRECATION_SAMPLING_INCLUDE_CONTEXT]);
    cap_reset(&c);
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(MCP_OK, dispatch(srv, &c, DEP_CALL(2, "inputs")));
        EXPECT_TRUE(strstr(cap_last(&c), "input_required") != NULL);
        cap_reset(&c);
    }
    EXPECT_EQ(1u, d.count[MCP_DEPRECATION_ROOTS]);
    EXPECT_EQ(1u, d.count[MCP_DEPRECATION_SAMPLING]);
    EXPECT_EQ(1u, d.count[MCP_DEPRECATION_SAMPLING_INCLUDE_CONTEXT]);
    EXPECT_EQ(1u, d.count[MCP_DEPRECATION_LOGGING]);
    EXPECT_EQ(4u, d.total);
    mcp_server_destroy(srv);
}

UTEST(server, malformed_responses_get_no_reply)
{
    mcp_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    static const char *const responses[] = {
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":3}",
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"error\":{\"code\":\"x\",\"message\":\"m\"}}",
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":{},\"error\":{}}",
        "{\"jsonrpc\":\"1.0\",\"id\":5,\"result\":{}}",
        "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,\"message\":\"m\"}}",
    };
    capture c = {0};
    for (size_t i = 0; i < sizeof responses / sizeof responses[0]; i++) {
        cap_reset(&c);
        EXPECT_EQ(MCP_OK, dispatch(srv, &c, responses[i]));
        EXPECT_EQ(0u, c.count);
        EXPECT_EQ(1u, c.done);
    }
    /* A malformed request is still answered. */
    cap_reset(&c);
    EXPECT_EQ(MCP_OK, dispatch(srv, &c, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":3}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"id\":5") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "-32600") != NULL);
    cap_reset(&c);
    mcp_server_destroy(srv);
}
