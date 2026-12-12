/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Engine features of protocol revision 2026-07-28 used by Streamable HTTP:
 * subscriptions/listen, runtime list changes, request header validation and
 * the sink status flags.
 */
#include <stdlib.h>
#include <string.h>

#include "kamak/server.h"
#include "utest.h"

enum { MAX_MSGS = 32 };

typedef struct cap {
    char *msgs[MAX_MSGS];
    unsigned flags[MAX_MSGS];
    size_t count;
    size_t done;
} cap;

static kamak_status cap_send(void *ctx, kamak_str message, unsigned flags)
{
    cap *c = ctx;
    if (c->count == MAX_MSGS) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    char *copy = malloc(message.len + 1);
    if (copy == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(copy, message.ptr, message.len);
    copy[message.len] = '\0';
    c->flags[c->count] = flags;
    c->msgs[c->count++] = copy;
    return KAMAK_OK;
}

static void cap_done(void *ctx)
{
    ((cap *)ctx)->done++;
}

static void cap_reset(cap *c)
{
    for (size_t i = 0; i < c->count; i++) {
        free(c->msgs[i]);
    }
    memset(c, 0, sizeof *c);
}

static const char *cap_last(const cap *c)
{
    return c->count == 0 ? "" : c->msgs[c->count - 1];
}

static bool has(const char *hay, const char *needle)
{
    return strstr(hay, needle) != NULL;
}

#define META                                                                                       \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{}}"

static kamak_status h_text(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, KAMAK_STR("ok"));
}

static kamak_server *server(unsigned list_changed, bool resource_updates)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    o.list_changed = list_changed;
    o.resource_updates = resource_updates;
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return NULL;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("echo");
    t.fn = h_text;
    t.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{"
                               "\"region\":{\"type\":\"string\",\"x-mcp-header\":\"Region\"},"
                               "\"count\":{\"type\":\"integer\",\"x-mcp-header\":\"Count\"},"
                               "\"flag\":{\"type\":\"boolean\",\"x-mcp-header\":\"Flag\"},"
                               "\"nested\":{\"type\":\"object\",\"properties\":{"
                               "\"deep\":{\"type\":\"string\",\"x-mcp-header\":\"Deep\"}}},"
                               "\"list\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}}");
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("test://a");
    r.name = KAMAK_STR("a");
    r.fn = h_text;
    if (kamak_server_add_tool(srv, &t) != KAMAK_OK ||
        kamak_server_add_resource(srv, &r) != KAMAK_OK || kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

static kamak_status send_msg(kamak_server *srv, kamak_conn *conn, cap *c, const char *json,
                             const kamak_header *headers, size_t n)
{
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = kamak_str_from_cstr(json);
    in.conn = conn;
    in.http = headers != NULL;
    in.headers = headers;
    in.header_count = n;
    kamak_sink sink = {cap_send, cap_done, c};
    return kamak_server_dispatch(srv, &in, &sink);
}

#define LISTEN(filter)                                                                             \
    "{\"jsonrpc\":\"2.0\",\"id\":\"s1\",\"method\":\"subscriptions/listen\",\"params\":{" META     \
    ",\"notifications\":" filter "}}"

/* ---- subscriptions/listen -------------------------------------------------- */

UTEST(subscriptions, ack_notifications_and_graceful_end)
{
    kamak_server *srv = server(KAMAK_LIST_TOOLS | KAMAK_LIST_PROMPTS, true);
    ASSERT_TRUE(srv != NULL);
    kamak_conn *conn = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
    cap c = {0};
    ASSERT_EQ(KAMAK_PENDING,
              send_msg(srv, conn, &c,
                       LISTEN("{\"toolsListChanged\":true,\"resourcesListChanged\":true,"
                              "\"resourceSubscriptions\":[\"test://a\"]}"),
                       NULL, 0));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(has(c.msgs[0], "\"method\":\"notifications/subscriptions/acknowledged\""));
    /* Only what the server supports is honored: no resourcesListChanged. */
    EXPECT_TRUE(has(c.msgs[0], "\"notifications\":{\"toolsListChanged\":true,"
                               "\"resourceSubscriptions\":[\"test://a\"]}"));
    EXPECT_TRUE(has(c.msgs[0], "\"io.modelcontextprotocol/subscriptionId\":\"s1\""));
    EXPECT_EQ(0u, c.flags[0]);
    EXPECT_EQ((size_t)1, kamak_server_subscription_count(srv));
    EXPECT_EQ((size_t)1, kamak_conn_inflight(conn));

    /* Not asked for: nothing. */
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_PROMPTS));
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("test://other")));
    EXPECT_EQ((size_t)1, c.count);
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
    ASSERT_EQ((size_t)2, c.count);
    EXPECT_TRUE(has(c.msgs[1], "\"method\":\"notifications/tools/list_changed\""));
    EXPECT_TRUE(has(c.msgs[1], "\"io.modelcontextprotocol/subscriptionId\":\"s1\""));
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("test://a")));
    ASSERT_EQ((size_t)3, c.count);
    EXPECT_TRUE(has(c.msgs[2], "\"method\":\"notifications/resources/updated\""));
    EXPECT_TRUE(has(c.msgs[2], "\"uri\":\"test://a\""));

    /* A runtime change notifies by itself. */
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("late");
    t.fn = h_text;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    ASSERT_EQ((size_t)4, c.count);
    EXPECT_TRUE(has(c.msgs[3], "notifications/tools/list_changed"));
    ASSERT_EQ(KAMAK_OK, kamak_server_remove_tool(srv, KAMAK_STR("late")));
    EXPECT_EQ((size_t)5, c.count);
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, kamak_server_remove_tool(srv, KAMAK_STR("late")));

    kamak_server_end_subscriptions(srv);
    ASSERT_EQ((size_t)6, c.count);
    EXPECT_TRUE(has(cap_last(&c), "\"id\":\"s1\",\"result\":{\"resultType\":\"complete\""));
    EXPECT_TRUE(has(cap_last(&c), "\"io.modelcontextprotocol/subscriptionId\":\"s1\""));
    EXPECT_EQ((unsigned)KAMAK_SINK_FINAL, c.flags[5]);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_EQ((size_t)0, kamak_server_subscription_count(srv));
    EXPECT_EQ((size_t)0, kamak_conn_inflight(conn));
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
    EXPECT_EQ((size_t)6, c.count);
    kamak_conn_destroy(conn);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(subscriptions, connection_close_ends_without_final_message)
{
    kamak_server *srv = server(KAMAK_LIST_TOOLS, false);
    ASSERT_TRUE(srv != NULL);
    kamak_conn *conn = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
    cap c = {0};
    ASSERT_EQ(KAMAK_PENDING,
              send_msg(srv, conn, &c, LISTEN("{\"toolsListChanged\":true}"), NULL, 0));
    cap c2 = {0};
    ASSERT_EQ(KAMAK_PENDING,
              send_msg(srv, conn, &c2,
                       "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"subscriptions/listen\","
                       "\"params\":{" META ",\"notifications\":{}}}",
                       NULL, 0));
    EXPECT_EQ((size_t)2, kamak_server_subscription_count(srv));
    /* Cancelling one request id ends only that subscription. */
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = KAMAK_STR("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\","
                           "\"params\":{\"requestId\":7}}");
    in.conn = conn;
    kamak_sink sink = {cap_send, cap_done, &c};
    size_t before = c.count;
    EXPECT_EQ(KAMAK_OK, kamak_server_dispatch(srv, &in, &sink));
    EXPECT_EQ((size_t)1, c2.done);
    EXPECT_EQ((size_t)1, c2.count); /* only the ack */
    EXPECT_EQ((size_t)1, kamak_server_subscription_count(srv));
    c.done = 0; /* the cancellation notification's own exchange */
    EXPECT_EQ(before, c.count);
    kamak_conn_destroy(conn);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_EQ((size_t)1, c.count);
    EXPECT_EQ((size_t)0, kamak_server_subscription_count(srv));
    cap_reset(&c);
    cap_reset(&c2);
    kamak_server_destroy(srv);
}

UTEST(subscriptions, rejected_filters_and_availability)
{
    kamak_server *srv = server(KAMAK_LIST_TOOLS, false);
    ASSERT_TRUE(srv != NULL);
    cap c = {0};
    static const char *const bad[] = {
        LISTEN("{\"toolsListChanged\":1}"),
        LISTEN("{\"resourceSubscriptions\":\"test://a\"}"),
        LISTEN("{\"resourceSubscriptions\":[1]}"),
        LISTEN("[]"),
        "{\"jsonrpc\":\"2.0\",\"id\":\"s1\",\"method\":\"subscriptions/listen\",\"params\":{" META
        "}}",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        EXPECT_EQ(KAMAK_OK, send_msg(srv, NULL, &c, bad[i], NULL, 0));
        EXPECT_TRUE(has(cap_last(&c), "-32602"));
        /* Plain invalid params: no 400 required (only header, version and capability errors). */
        EXPECT_EQ((unsigned)KAMAK_SINK_FINAL, c.flags[c.count - 1]);
    }
    EXPECT_EQ((size_t)0, kamak_server_subscription_count(srv));
    cap_reset(&c);
    /* With nothing to announce, subscriptions/listen is an unknown method. */
    kamak_server *plain = server(0, false);
    ASSERT_TRUE(plain != NULL);
    EXPECT_EQ(KAMAK_OK, send_msg(plain, NULL, &c, LISTEN("{}"), NULL, 0));
    EXPECT_TRUE(has(cap_last(&c), "-32601"));
    EXPECT_EQ((unsigned)(KAMAK_SINK_FINAL | KAMAK_SINK_NOT_FOUND), c.flags[0]);
    cap_reset(&c);
    /* Capabilities stay declared while a list_changed list is empty. */
    EXPECT_EQ(KAMAK_OK, send_msg(srv, NULL, &c,
                                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\","
                                 "\"params\":{" META "}}",
                                 NULL, 0));
    EXPECT_TRUE(has(cap_last(&c), "\"tools\":{\"listChanged\":true}"));
    cap_reset(&c);
    kamak_server_destroy(plain);
    kamak_server_destroy(srv);
}

/* ---- HTTP request headers -------------------------------------------------- */

#define CALL(args)                                                                                 \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"echo\","       \
    "\"arguments\":" args "," META "}}"

typedef struct hdrs {
    kamak_header h[8];
    size_t n;
} hdrs;

static void hdr(hdrs *hs, const char *name, const char *value)
{
    hs->h[hs->n].name = kamak_str_from_cstr(name);
    hs->h[hs->n].value = kamak_str_from_cstr(value);
    hs->n++;
}

static hdrs std_headers(const char *method, const char *name)
{
    hdrs hs = {0};
    hdr(&hs, "mcp-protocol-version", "2026-07-28");
    hdr(&hs, "Mcp-Method", method);
    if (name != NULL) {
        hdr(&hs, "Mcp-Name", name);
    }
    return hs;
}

/* Dispatches a tools/call with headers; returns the last message and its flags. */
static const char *http_call(kamak_server *srv, cap *c, const char *json, const hdrs *hs)
{
    cap_reset(c);
    if (send_msg(srv, NULL, c, json, hs->h, hs->n) != KAMAK_OK) {
        return "";
    }
    return cap_last(c);
}

UTEST(http_headers, standard_headers)
{
    kamak_server *srv = server(0, false);
    ASSERT_TRUE(srv != NULL);
    cap c = {0};
    const char *list =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{" META "}}";
    hdrs ok = std_headers("tools/list", NULL);
    EXPECT_TRUE(has(http_call(srv, &c, list, &ok), "\"tools\":["));
    EXPECT_EQ((unsigned)KAMAK_SINK_FINAL, c.flags[0]);

    hdrs none = {0};
    hdr(&none, "Content-Type", "application/json");
    EXPECT_TRUE(has(http_call(srv, &c, list, &none), "-32020"));
    EXPECT_EQ((unsigned)(KAMAK_SINK_FINAL | KAMAK_SINK_REJECTED), c.flags[0]);

    hdrs other_version = {0};
    hdr(&other_version, "MCP-Protocol-Version", "2025-11-25");
    hdr(&other_version, "Mcp-Method", "tools/list");
    EXPECT_TRUE(has(http_call(srv, &c, list, &other_version), "-32020"));

    hdrs wrong_method = std_headers("prompts/list", NULL);
    EXPECT_TRUE(has(http_call(srv, &c, list, &wrong_method), "-32020"));

    hdrs dup = std_headers("tools/list", NULL);
    hdr(&dup, "MCP-Method", "tools/list");
    EXPECT_TRUE(has(http_call(srv, &c, list, &dup), "-32020"));

    /* Header and body agree on an unsupported version: -32022, still 400. */
    hdrs old = {0};
    hdr(&old, "MCP-Protocol-Version", "2099-01-01");
    hdr(&old, "Mcp-Method", "tools/list");
    const char *old_body = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{"
                           "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2099-01-01\","
                           "\"io.modelcontextprotocol/clientCapabilities\":{}}}}";
    EXPECT_TRUE(has(http_call(srv, &c, old_body, &old), "-32022"));
    EXPECT_EQ((unsigned)(KAMAK_SINK_FINAL | KAMAK_SINK_REJECTED), c.flags[0]);

    /* Unknown method: 404. */
    hdrs ping = std_headers("ping", NULL);
    EXPECT_TRUE(
        has(http_call(srv, &c,
                      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\",\"params\":{" META "}}",
                      &ping),
            "-32601"));
    EXPECT_EQ((unsigned)(KAMAK_SINK_FINAL | KAMAK_SINK_NOT_FOUND), c.flags[0]);

    /* Invalid params after the headers passed: -32602 and 400. */
    const char *no_caps = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{"
                          "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\"}}"
                          "}";
    EXPECT_TRUE(has(http_call(srv, &c, no_caps, &ok), "-32602"));
    EXPECT_EQ((unsigned)(KAMAK_SINK_FINAL | KAMAK_SINK_REJECTED), c.flags[0]);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(http_headers, name_and_param_headers)
{
    kamak_server *srv = server(0, false);
    ASSERT_TRUE(srv != NULL);
    cap c = {0};
    hdrs ok = std_headers("tools/call", "echo");
    EXPECT_TRUE(has(http_call(srv, &c, CALL("{}"), &ok), "\"text\":\"ok\""));

    hdrs b64 = std_headers("tools/call", "=?base64?ZWNobw==?=");
    EXPECT_TRUE(has(http_call(srv, &c, CALL("{}"), &b64), "\"text\":\"ok\""));
    hdrs bad_b64 = std_headers("tools/call", "=?base64?ZWNobw?=");
    EXPECT_TRUE(has(http_call(srv, &c, CALL("{}"), &bad_b64), "-32020"));
    hdrs no_name = std_headers("tools/call", NULL);
    EXPECT_TRUE(has(http_call(srv, &c, CALL("{}"), &no_name), "-32020"));
    hdrs wrong_name = std_headers("tools/call", "other");
    EXPECT_TRUE(has(http_call(srv, &c, CALL("{}"), &wrong_name), "-32020"));

    /* x-mcp-header parameters. */
    const char *args = CALL("{\"region\":\"eu-west\",\"count\":42,\"flag\":true,"
                            "\"nested\":{\"deep\":\"d\"},\"list\":[\"x\"]}");
    hdrs all = std_headers("tools/call", "echo");
    hdr(&all, "Mcp-Param-Region", " eu-west\t");
    hdr(&all, "mcp-param-count", "42.0");
    hdr(&all, "Mcp-Param-Flag", "true");
    hdr(&all, "Mcp-Param-Deep", "=?base64?ZA==?=");
    EXPECT_TRUE(has(http_call(srv, &c, args, &all), "\"text\":\"ok\""));

    hdrs missing = std_headers("tools/call", "echo");
    hdr(&missing, "Mcp-Param-Region", "eu-west");
    hdr(&missing, "Mcp-Param-Count", "42");
    hdr(&missing, "Mcp-Param-Flag", "true");
    EXPECT_TRUE(has(http_call(srv, &c, args, &missing), "-32020"));

    hdrs wrong = all;
    wrong.h[4].value = KAMAK_STR("43");
    EXPECT_TRUE(has(http_call(srv, &c, args, &wrong), "-32020"));
    EXPECT_EQ((unsigned)(KAMAK_SINK_FINAL | KAMAK_SINK_REJECTED), c.flags[0]);
    wrong = all;
    wrong.h[3].value = KAMAK_STR("EU-WEST"); /* values are case-sensitive */
    EXPECT_TRUE(has(http_call(srv, &c, args, &wrong), "-32020"));
    wrong = all;
    wrong.h[5].value = KAMAK_STR("TRUE");
    EXPECT_TRUE(has(http_call(srv, &c, args, &wrong), "-32020"));

    /* Absent or null body values: no header expected. */
    EXPECT_TRUE(has(http_call(srv, &c, CALL("{\"region\":null}"), &ok), "\"text\":\"ok\""));
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(http_headers, header_annotations_must_be_reachable_and_scalar)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&o, &srv));
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("t");
    t.fn = h_text;
    /* Non-scalar annotated properties are refused wherever they are reachable. */
    t.input_schema =
        KAMAK_STR("{\"type\":\"object\",\"properties\":{\"n\":{\"type\":\"object\","
                  "\"properties\":{\"a\":{\"type\":\"array\",\"x-mcp-header\":\"A\"}}}}}");
    EXPECT_NE(KAMAK_OK, kamak_server_add_tool(srv, &t));
    t.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"number\","
                               "\"x-mcp-header\":\"A\"}}}");
    EXPECT_NE(KAMAK_OK, kamak_server_add_tool(srv, &t));
    /* Not reachable through "properties" alone: refused. */
    static const char *const unreachable[] = {
        "{\"type\":\"object\",\"$defs\":{\"x\":{\"type\":\"object\",\"properties\":{"
        "\"a\":{\"type\":\"string\",\"x-mcp-header\":\"A\"}}}}}",
        "{\"type\":\"object\",\"properties\":{\"l\":{\"type\":\"array\",\"items\":{"
        "\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\",\"x-mcp-header\":\"A\"}}}}}"
        "}",
        "{\"type\":\"object\",\"anyOf\":[{\"properties\":{\"a\":{\"type\":\"string\","
        "\"x-mcp-header\":\"A\"}}}]}",
        "{\"type\":\"object\",\"x-mcp-header\":\"A\"}",
    };
    for (size_t i = 0; i < sizeof unreachable / sizeof unreachable[0]; i++) {
        t.input_schema = kamak_str_from_cstr(unreachable[i]);
        EXPECT_NE(KAMAK_OK, kamak_server_add_tool(srv, &t));
    }
    /* Reachable scalar annotations are accepted. */
    t.input_schema =
        KAMAK_STR("{\"type\":\"object\",\"properties\":{\"o\":{\"type\":\"object\","
                  "\"properties\":{\"a\":{\"type\":\"boolean\",\"x-mcp-header\":\"A\"}}}}}");
    EXPECT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    kamak_server_destroy(srv);
}
