/* SPDX-License-Identifier: Apache-2.0 */
/* The Tasks extension (io.modelcontextprotocol/tasks) through an in-memory sink. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp/client.h"
#include "mcp/server.h"
#include "schema_check.h"
#include "utest.h"

/* ---- In-memory sink ------------------------------------------------------- */

enum { MAX_MSGS = 16 };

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

static bool has(const capture *c, const char *needle)
{
    return strstr(cap_last(c), needle) != NULL;
}

#define META_PLAIN                                                                                 \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{}}"
#define META_TASKS                                                                                 \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{\"elicitation\":{},"                          \
    "\"extensions\":{\"io.modelcontextprotocol/tasks\":{}}}}"

#define CALL_TASKS(name)                                                                           \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{" META_TASKS              \
    ",\"name\":\"" name "\"}}"
#define CALL_PLAIN(name)                                                                           \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{" META_PLAIN              \
    ",\"name\":\"" name "\"}}"

static mcp_status dispatch_full(mcp_server *srv, mcp_conn *conn, capture *c, const char *json,
                                const char *principal, const mcp_header *headers, size_t nheaders)
{
    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = mcp_str_from_cstr(json);
    in.conn = conn;
    if (principal != NULL) {
        in.principal = mcp_str_from_cstr(principal);
    }
    in.http = headers != NULL;
    in.headers = headers;
    in.header_count = nheaders;
    mcp_sink sink = {cap_send, cap_done, c};
    return mcp_server_dispatch(srv, &in, &sink);
}

static mcp_status dispatch(mcp_server *srv, capture *c, const char *json)
{
    return dispatch_full(srv, NULL, c, json, NULL, NULL, 0);
}

/* A tasks/get, tasks/update or tasks/cancel request for task `id` (with the extension unless
 * `plain`). */
static mcp_status task_req(mcp_server *srv, capture *c, const char *method, const char *id,
                           const char *extra, const char *principal, bool plain)
{
    char req[1024];
    (void)snprintf(req, sizeof req,
                   "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"%s\",\"params\":{%s,"
                   "\"taskId\":\"%s\"%s}}",
                   method, plain ? META_PLAIN : META_TASKS, id, extra != NULL ? extra : "");
    return dispatch_full(srv, NULL, c, req, principal, NULL, 0);
}

/* Copies the taskId of the last message into out[33]. */
static bool last_task_id(const capture *c, char out[33])
{
    const char *p = strstr(cap_last(c), "\"taskId\":\"");
    if (p == NULL) {
        return false;
    }
    p += strlen("\"taskId\":\"");
    if (strlen(p) < 33 || p[32] != '"') {
        return false;
    }
    memcpy(out, p, 32);
    out[32] = '\0';
    return true;
}

/* ---- Schema checks against spec/ext-tasks ---------------------------------- */

static schema_check *g_schema;

static void report(void *ctx, const char *where, const char *message)
{
    (void)ctx;
    (void)fprintf(stderr, "  schema: %s: %s\n", where, message);
}

static bool load_schema(void)
{
    if (g_schema == NULL) {
        char err[256];
        g_schema = schema_check_load_file(MCP_SPEC_DIR "/ext-tasks/2026-07-28/schema.json", err,
                                          sizeof err);
        if (g_schema == NULL) {
            (void)fprintf(stderr, "  schema: %s\n", err);
        }
    }
    return g_schema != NULL;
}

/* True if the whole message validates as def. */
static bool message_is(const char *msg, const char *def)
{
    return load_schema() && schema_check_text(g_schema, def, msg, strlen(msg), report, NULL);
}

/* True if the last message is a JSON-RPC result whose `result` validates as def. */
static bool result_is(const capture *c, const char *def)
{
    if (!load_schema()) {
        return false;
    }
    /* The engine writes {"jsonrpc":..,"id":..,"result":{...}}: the result is the last member. */
    const char *msg = cap_last(c);
    const char *p = strstr(msg, "\"result\":{");
    size_t n = strlen(msg);
    if (p == NULL || n < 2 || msg[n - 1] != '}') {
        return false;
    }
    p += strlen("\"result\":");
    return schema_check_text(g_schema, def, p, (size_t)(msg + n - 1 - p), report, NULL);
}

static uint64_t g_now = 1785240000000ull; /* 2026-07-28T12:00:00.000Z */
static uint64_t fake_now(void *user)
{
    (void)user;
    return g_now;
}

/* ---- Handlers ------------------------------------------------------------- */

typedef enum ctl_mode {
    M_PEND,       /* becomes a task and keeps the call */
    M_EITHER,     /* a task if possible, else a synchronous result */
    M_ASK_TWO,    /* a task asking for "a" and "b", then reporting both */
    M_ASK_AGAIN,  /* a task asking for "k" twice in a row */
    M_FAIL,       /* a task failing with a protocol error */
    M_TOOL_ERROR, /* a task ending with a tool error */
    M_STATE_ONLY  /* a task returning input_required with state only, then a result */
} ctl_mode;

typedef struct ctl {
    ctl_mode mode;
    mcp_call *call;
    mcp_status create_st;
    int runs;
    char answers[64];
} ctl;

static mcp_status ask(mcp_call *call, const char *key)
{
    mcp_json_builder *b = mcp_call_builder(call);
    mcp_json_mut *schema = mcp_json_mut_object(b);
    mcp_status st =
        mcp_json_mut_obj_put(b, schema, MCP_STR("type"), mcp_json_mut_string(b, MCP_STR("object")));
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, schema, MCP_STR("properties"), mcp_json_mut_object(b));
    }
    if (st != MCP_OK) {
        return st;
    }
    return mcp_call_request_elicitation(call, mcp_str_from_cstr(key), MCP_STR("?"), schema);
}

static mcp_str answer(mcp_call *call, const char *key)
{
    mcp_str v = {"-", 1};
    const mcp_json *r = mcp_call_input_response(call, mcp_str_from_cstr(key));
    if (mcp_json_get_string(mcp_json_obj_get(r, MCP_STR("v")), &v) != MCP_OK) {
        v = (mcp_str){"-", 1};
    }
    return v;
}

static mcp_status h_ctl(mcp_call *call, void *user)
{
    ctl *t = user;
    t->runs++;
    if (mcp_call_task_id(call).len == 0) {
        t->create_st = mcp_call_create_task(call);
    }
    switch (t->mode) {
    case M_PEND:
        t->call = call;
        return t->create_st == MCP_OK ? MCP_PENDING : mcp_call_add_text(call, MCP_STR("sync"));
    case M_EITHER:
        return mcp_call_add_text(call, t->create_st == MCP_OK ? MCP_STR("task") : MCP_STR("sync"));
    case M_ASK_TWO:
        if (mcp_call_round(call) == 0) {
            mcp_status st = ask(call, "a");
            st = st == MCP_OK ? ask(call, "b") : st;
            return st == MCP_OK ? MCP_INPUT_REQUIRED : st;
        }
        {
            mcp_str a = answer(call, "a");
            mcp_str b = answer(call, "b");
            (void)snprintf(t->answers, sizeof t->answers, "%.*s+%.*s", (int)a.len, a.ptr,
                           (int)b.len, b.ptr);
        }
        return mcp_call_add_text(call, mcp_str_from_cstr(t->answers));
    case M_ASK_AGAIN:
        if (mcp_call_round(call) < 2) {
            mcp_status st = ask(call, "k");
            return st == MCP_OK ? MCP_INPUT_REQUIRED : st;
        }
        return mcp_call_add_text(call, MCP_STR("asked twice"));
    case M_FAIL:
        return mcp_call_fail(call, -32603, MCP_STR("boom"), NULL);
    case M_TOOL_ERROR: {
        mcp_status st = mcp_call_set_tool_error(call, true);
        return st == MCP_OK ? mcp_call_add_text(call, MCP_STR("bad input")) : st;
    }
    default: /* M_STATE_ONLY */
        if (mcp_call_round(call) == 0) {
            mcp_status st = mcp_call_set_state(call, "s", 1);
            return st == MCP_OK ? MCP_INPUT_REQUIRED : st;
        }
        return mcp_call_add_text(call, MCP_STR("after state"));
    }
}

static int g_sync_runs;
static mcp_status h_sync(mcp_call *call, void *user)
{
    (void)user;
    g_sync_runs++;
    return mcp_call_add_text(call, MCP_STR("ran"));
}

static mcp_status add(mcp_server *srv, const char *name, mcp_task_support support,
                      mcp_handler_fn fn, void *user)
{
    mcp_tool_def d = MCP_TOOL_DEF_INIT;
    d.name = mcp_str_from_cstr(name);
    d.task_support = support;
    d.fn = fn;
    d.user = user;
    return mcp_server_add_tool(srv, &d);
}

static mcp_server *task_server(const mcp_task_options *to)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("t");
    o.info.version = MCP_STR("1");
    o.now_ms_fn = fake_now;
    o.list_changed = MCP_LIST_TOOLS; /* so that subscriptions/listen exists */
    mcp_task_options d = MCP_TASK_OPTIONS_INIT;
    o.tasks = to != NULL ? to : &d;
    mcp_server *srv = NULL;
    return mcp_server_create(&o, &srv) == MCP_OK ? srv : NULL;
}

/* ---- Tests ---------------------------------------------------------------- */

UTEST(tasks, disabled_server_has_no_task_surface)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("t");
    o.info.version = MCP_STR("1");
    mcp_server *srv = NULL;
    ASSERT_EQ(MCP_OK, mcp_server_create(&o, &srv));
    ctl t = {M_EITHER, NULL, MCP_OK, 0, {0}};
    /* A tool cannot ask for tasks on a server without them. */
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, add(srv, "x", MCP_TASK_OPTIONAL, h_ctl, &t));
    ASSERT_EQ(MCP_OK, add(srv, "x", MCP_TASK_FORBIDDEN, h_ctl, &t));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("x")));
    EXPECT_TRUE(has(&c, "\"text\":\"sync\""));
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, t.create_st);
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", "0123456789abcdef0123456789abcdef", NULL, NULL,
                               false));
    EXPECT_TRUE(has(&c, "-32601"));
    cap_reset(&c);
    ASSERT_EQ(
        MCP_OK,
        dispatch(
            srv, &c,
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\",\"params\":{" META_PLAIN
            "}}"));
    EXPECT_FALSE(has(&c, "io.modelcontextprotocol/tasks"));
    cap_reset(&c);
    mcp_server_destroy(srv);
}

UTEST(tasks, discover_and_capability_gate)
{
    mcp_server *srv = task_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    ASSERT_EQ(
        MCP_OK,
        dispatch(
            srv, &c,
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\",\"params\":{" META_PLAIN
            "}}"));
    EXPECT_TRUE(has(&c, "\"extensions\":{\"io.modelcontextprotocol/tasks\":{}}"));
    cap_reset(&c);
    static const char *const methods[] = {"tasks/get", "tasks/update", "tasks/cancel"};
    for (size_t i = 0; i < 3; i++) {
        ASSERT_EQ(MCP_OK, task_req(srv, &c, methods[i], "x",
                                   i == 1 ? ",\"inputResponses\":{}" : NULL, NULL, true));
        EXPECT_TRUE(has(&c, "\"code\":-32021"));
        EXPECT_TRUE(has(
            &c,
            "\"requiredCapabilities\":{\"extensions\":{\"io.modelcontextprotocol/tasks\":{}}}"));
        EXPECT_EQ(MCP_SINK_FINAL | MCP_SINK_REJECTED, c.flags[0]);
        cap_reset(&c);
    }
    /* Malformed and unknown ids. */
    ASSERT_EQ(
        MCP_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tasks/get\",\"params\":{" META_TASKS
                 ",\"taskId\":5}}"));
    EXPECT_TRUE(has(&c, "-32602"));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/cancel", "nope", NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"code\":-32602"));
    EXPECT_TRUE(has(&c, "Task not found"));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK,
              task_req(srv, &c, "tasks/update", "nope", ",\"inputResponses\":[]", NULL, false));
    EXPECT_TRUE(has(&c, "inputResponses must be an object"));
    cap_reset(&c);
    /* Asking subscriptions/listen for task notifications needs the extension. */
    ASSERT_EQ(MCP_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"subscriptions/listen\","
                       "\"params\":{" META_PLAIN ",\"notifications\":{\"taskIds\":[\"x\"]}}}"));
    EXPECT_TRUE(has(&c, "\"code\":-32021"));
    cap_reset(&c);
    mcp_server_destroy(srv);
}

UTEST(tasks, lifecycle_completed_failed_and_tool_error)
{
    g_now = 1785240000000ull;
    mcp_server *srv = task_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ctl pend = {M_PEND, NULL, MCP_OK, 0, {0}};
    ctl fail = {M_FAIL, NULL, MCP_OK, 0, {0}};
    ctl toolerr = {M_TOOL_ERROR, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "pend", MCP_TASK_OPTIONAL, h_ctl, &pend));
    ASSERT_EQ(MCP_OK, add(srv, "fail", MCP_TASK_OPTIONAL, h_ctl, &fail));
    ASSERT_EQ(MCP_OK, add(srv, "toolerr", MCP_TASK_OPTIONAL, h_ctl, &toolerr));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    char id[33];

    /* CreateTaskResult: flat, answered at once, before the handler finishes. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("pend")));
    ASSERT_EQ(MCP_OK, pend.create_st);
    EXPECT_EQ(1u, c.count);
    EXPECT_EQ(1u, c.done);
    EXPECT_EQ(MCP_SINK_FINAL, c.flags[0]);
    EXPECT_TRUE(has(&c, "\"resultType\":\"task\""));
    EXPECT_TRUE(has(&c, "\"status\":\"working\""));
    EXPECT_TRUE(has(&c, "\"createdAt\":\"2026-07-28T12:00:00.000Z\""));
    EXPECT_TRUE(has(&c, "\"ttlMs\":3600000"));
    EXPECT_TRUE(has(&c, "\"pollIntervalMs\":1000"));
    EXPECT_FALSE(has(&c, "requestState"));
    EXPECT_TRUE(result_is(&c, "CreateTaskResult"));
    ASSERT_TRUE(last_task_id(&c, id));
    EXPECT_EQ(32u, mcp_call_task_id(pend.call).len);
    EXPECT_EQ(1u, mcp_server_task_count(srv));
    cap_reset(&c);

    /* Progress is not sent for a task; the call works on. */
    EXPECT_EQ(MCP_OK, mcp_call_progress(pend.call, 1, 2, MCP_STR("")));
    EXPECT_EQ(MCP_OK, mcp_call_set_task_message(pend.call, MCP_STR("halfway")));
    g_now += 1500;
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"resultType\":\"complete\""));
    EXPECT_TRUE(has(&c, "\"status\":\"working\""));
    EXPECT_TRUE(has(&c, "\"statusMessage\":\"halfway\""));
    EXPECT_TRUE(has(&c, "\"lastUpdatedAt\":\"2026-07-28T12:00:00.000Z\""));
    EXPECT_FALSE(has(&c, "\"result\":{\"content\""));
    EXPECT_TRUE(result_is(&c, "GetTaskResult"));
    cap_reset(&c);
    /* Bound to its principal. */
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, "mallory", false));
    EXPECT_TRUE(has(&c, "Task not found"));
    cap_reset(&c);

    ASSERT_EQ(MCP_OK, mcp_call_add_text(pend.call, MCP_STR("done")));
    mcp_call_complete(pend.call, MCP_OK);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"completed\""));
    EXPECT_TRUE(has(&c, "\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"done\"}]"));
    EXPECT_TRUE(has(&c, "\"lastUpdatedAt\":\"2026-07-28T12:00:01.500Z\""));
    EXPECT_TRUE(result_is(&c, "GetTaskResult"));
    cap_reset(&c);
    /* Cancelling a finished task is acknowledged and changes nothing. */
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/cancel", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"result\":{\"resultType\":\"complete\""));
    EXPECT_FALSE(has(&c, "taskId"));
    EXPECT_TRUE(result_is(&c, "CancelTaskResult"));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"completed\""));
    cap_reset(&c);

    /* A protocol error fails the task; a tool error completes it. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("fail")));
    ASSERT_TRUE(last_task_id(&c, id));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"failed\""));
    EXPECT_TRUE(has(&c, "\"statusMessage\":\"boom\""));
    EXPECT_TRUE(has(&c, "\"error\":{\"code\":-32603,\"message\":\"boom\"}"));
    EXPECT_FALSE(has(&c, "\"result\":{\"content"));
    EXPECT_TRUE(result_is(&c, "GetTaskResult"));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("toolerr")));
    ASSERT_TRUE(last_task_id(&c, id));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"completed\""));
    EXPECT_TRUE(has(&c, "\"isError\":true"));
    cap_reset(&c);
    EXPECT_EQ(3u, mcp_server_task_count(srv));
    mcp_server_destroy(srv);
}

UTEST(tasks, without_the_extension_tools_run_synchronously)
{
    mcp_server *srv = task_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ctl either = {M_EITHER, NULL, MCP_OK, 0, {0}};
    ctl forbidden = {M_EITHER, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "either", MCP_TASK_OPTIONAL, h_ctl, &either));
    ASSERT_EQ(MCP_OK, add(srv, "never", MCP_TASK_FORBIDDEN, h_ctl, &forbidden));
    ASSERT_EQ(MCP_OK, add(srv, "only", MCP_TASK_REQUIRED, h_sync, NULL));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_PLAIN("either")));
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, either.create_st);
    EXPECT_TRUE(has(&c, "\"text\":\"sync\""));
    EXPECT_TRUE(has(&c, "\"resultType\":\"complete\""));
    EXPECT_FALSE(has(&c, "-32021")); /* a refused create records nothing */
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("never")));
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, forbidden.create_st);
    cap_reset(&c);
    /* Required: refused before the handler runs. */
    g_sync_runs = 0;
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_PLAIN("only")));
    EXPECT_EQ(0, g_sync_runs);
    EXPECT_TRUE(has(&c, "\"code\":-32021"));
    EXPECT_TRUE(has(&c, "\"extensions\":{\"io.modelcontextprotocol/tasks\":{}}"));
    cap_reset(&c);
    /* A legacy task param does not make a task. */
    ASSERT_EQ(
        MCP_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{" META_PLAIN
                 ",\"name\":\"either\",\"task\":{\"ttl\":60000}}}"));
    EXPECT_TRUE(has(&c, "\"text\":\"sync\""));
    cap_reset(&c);
    EXPECT_EQ(0u, mcp_server_task_count(srv));
    mcp_server_destroy(srv);
}

UTEST(tasks, input_required_partial_updates_and_unique_keys)
{
    mcp_server *srv = task_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ctl two = {M_ASK_TWO, NULL, MCP_OK, 0, {0}};
    ctl again = {M_ASK_AGAIN, NULL, MCP_OK, 0, {0}};
    ctl state = {M_STATE_ONLY, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "two", MCP_TASK_OPTIONAL, h_ctl, &two));
    ASSERT_EQ(MCP_OK, add(srv, "again", MCP_TASK_OPTIONAL, h_ctl, &again));
    ASSERT_EQ(MCP_OK, add(srv, "state", MCP_TASK_OPTIONAL, h_ctl, &state));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    char id[33];

    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("two")));
    ASSERT_TRUE(last_task_id(&c, id));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"input_required\""));
    EXPECT_TRUE(has(&c, "\"inputRequests\":{\"a\":{\"method\":\"elicitation/create\""));
    EXPECT_TRUE(has(&c, "\"b\":{\"method\":\"elicitation/create\""));
    EXPECT_TRUE(result_is(&c, "GetTaskResult"));
    cap_reset(&c);
    /* One answer and one unknown key: acknowledged, still waiting for "b". */
    ASSERT_EQ(MCP_OK,
              task_req(srv, &c, "tasks/update", id,
                       ",\"inputResponses\":{\"a\":{\"v\":\"A\"},\"zzz\":{}}", NULL, false));
    EXPECT_TRUE(has(&c, "\"result\":{\"resultType\":\"complete\""));
    EXPECT_TRUE(result_is(&c, "UpdateTaskResult"));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"input_required\""));
    EXPECT_FALSE(has(&c, "\"a\":{"));
    EXPECT_TRUE(has(&c, "\"b\":{"));
    cap_reset(&c);
    /* "a" again is ignored: answered already. */
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/update", id,
                               ",\"inputResponses\":{\"a\":{\"v\":\"X\"},\"b\":{\"v\":\"B\"}}",
                               NULL, false));
    cap_reset(&c);
    EXPECT_STREQ("A+B", two.answers);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"completed\""));
    EXPECT_TRUE(has(&c, "\"text\":\"A+B\""));
    cap_reset(&c);
    /* An update to a task that waits for nothing changes nothing. */
    ASSERT_EQ(MCP_OK,
              task_req(srv, &c, "tasks/update", id, ",\"inputResponses\":{\"b\":{}}", NULL, false));
    EXPECT_TRUE(has(&c, "\"result\":{\"resultType\":\"complete\""));
    cap_reset(&c);

    /* The same handler key in a later round gets a new wire key. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("again")));
    ASSERT_TRUE(last_task_id(&c, id));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK,
              task_req(srv, &c, "tasks/update", id, ",\"inputResponses\":{\"k\":{}}", NULL, false));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"inputRequests\":{\"k-2\":{"));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK,
              task_req(srv, &c, "tasks/update", id, ",\"inputResponses\":{\"k\":{}}", NULL, false));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"input_required\"")); /* "k" is spent */
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/update", id, ",\"inputResponses\":{\"k-2\":{}}",
                               NULL, false));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"text\":\"asked twice\""));
    cap_reset(&c);

    /* State without input requests: the next round runs at once. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("state")));
    ASSERT_TRUE(last_task_id(&c, id));
    cap_reset(&c);
    EXPECT_EQ(2, state.runs);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"text\":\"after state\""));
    cap_reset(&c);
    mcp_server_destroy(srv);
}

UTEST(tasks, cancellation)
{
    mcp_server *srv = task_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ctl pend = {M_PEND, NULL, MCP_OK, 0, {0}};
    ctl two = {M_ASK_TWO, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "pend", MCP_TASK_OPTIONAL, h_ctl, &pend));
    ASSERT_EQ(MCP_OK, add(srv, "two", MCP_TASK_OPTIONAL, h_ctl, &two));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    char id[33];

    /* Running: cancelled at once, the handler is told, its result dropped. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("pend")));
    ASSERT_TRUE(last_task_id(&c, id));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/cancel", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"result\":{\"resultType\":\"complete\""));
    cap_reset(&c);
    EXPECT_TRUE(mcp_call_is_cancelled(pend.call));
    ASSERT_EQ(MCP_OK, mcp_call_add_text(pend.call, MCP_STR("late")));
    mcp_call_complete(pend.call, MCP_OK);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"cancelled\""));
    EXPECT_FALSE(has(&c, "late"));
    EXPECT_TRUE(result_is(&c, "GetTaskResult"));
    cap_reset(&c);

    /* Waiting for input: the parked call is released (leak-checked under ASan). */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("two")));
    ASSERT_TRUE(last_task_id(&c, id));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/cancel", id, NULL, NULL, false));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/update", id,
                               ",\"inputResponses\":{\"a\":{},\"b\":{}}", NULL, false));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"cancelled\""));
    EXPECT_FALSE(has(&c, "inputRequests"));
    cap_reset(&c);
    EXPECT_EQ(1, two.runs);

    /* Shutdown: every unfinished task. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("two")));
    cap_reset(&c);
    pend.call = NULL;
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("pend")));
    ASSERT_TRUE(last_task_id(&c, id));
    cap_reset(&c);
    mcp_server_cancel_tasks(srv);
    EXPECT_TRUE(mcp_call_is_cancelled(pend.call));
    mcp_call_complete(pend.call, MCP_ERR_CANCELLED);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"cancelled\""));
    cap_reset(&c);
    mcp_server_destroy(srv);
}

/* Opens subscriptions/listen for `ids` (a JSON array) as `principal`. */
static mcp_status listen_tasks(mcp_server *srv, capture *c, const char *ids, const char *principal)
{
    char req[1024];
    (void)snprintf(req, sizeof req,
                   "{\"jsonrpc\":\"2.0\",\"id\":\"L\",\"method\":\"subscriptions/listen\","
                   "\"params\":{" META_TASKS ",\"notifications\":{\"taskIds\":%s}}}",
                   ids);
    return dispatch_full(srv, NULL, c, req, principal, NULL, 0);
}

/* True if message i of c is notifications/tasks for task `id` with `status`. */
static bool task_note(const capture *c, size_t i, const char *id, const char *status)
{
    if (i >= c->count) {
        return false;
    }
    const char *m = c->msgs[i];
    char want[96];
    (void)snprintf(want, sizeof want, "\"taskId\":\"%s\"", id);
    char st[64];
    (void)snprintf(st, sizeof st, "\"status\":\"%s\"", status);
    return strstr(m, "\"method\":\"notifications/tasks\"") != NULL && strstr(m, want) != NULL &&
           strstr(m, st) != NULL &&
           strstr(m, "\"io.modelcontextprotocol/subscriptionId\":\"L\"") != NULL &&
           message_is(m, "TaskStatusNotification");
}

UTEST(tasks, status_notifications)
{
    mcp_server *srv = task_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ctl pend = {M_PEND, NULL, MCP_OK, 0, {0}};
    ctl two = {M_ASK_TWO, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "pend", MCP_TASK_OPTIONAL, h_ctl, &pend));
    ASSERT_EQ(MCP_OK, add(srv, "two", MCP_TASK_OPTIONAL, h_ctl, &two));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    capture l = {0};
    capture other = {0};
    char id1[33];
    char id2[33];
    char ids[160];

    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("pend")));
    ASSERT_TRUE(last_task_id(&c, id1));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("two")));
    ASSERT_TRUE(last_task_id(&c, id2));
    cap_reset(&c);

    /* Only known tasks of the caller are acknowledged, once each; their
       current states follow the acknowledgement. */
    (void)snprintf(ids, sizeof ids, "[\"%s\",\"%s\",\"nope\",\"%s\"]", id1, id2, id1);
    ASSERT_EQ(MCP_PENDING, listen_tasks(srv, &l, ids, NULL));
    ASSERT_EQ(3u, l.count);
    EXPECT_EQ(0u, l.done);
    char ack[160];
    (void)snprintf(ack, sizeof ack, "\"notifications\":{\"taskIds\":[\"%s\",\"%s\"]}", id1, id2);
    EXPECT_TRUE(strstr(l.msgs[0], "notifications/subscriptions/acknowledged") != NULL);
    EXPECT_TRUE(strstr(l.msgs[0], ack) != NULL);
    EXPECT_TRUE(task_note(&l, 1, id1, "working"));
    EXPECT_TRUE(task_note(&l, 2, id2, "input_required"));
    EXPECT_TRUE(strstr(l.msgs[2], "\"inputRequests\":{\"a\":") != NULL);
    cap_reset(&l);

    /* Another principal's subscription gets nothing. */
    ASSERT_EQ(MCP_PENDING, listen_tasks(srv, &other, ids, "mallory"));
    ASSERT_EQ(1u, other.count);
    EXPECT_TRUE(strstr(other.msgs[0], "\"notifications\":{\"taskIds\":[]}") != NULL);
    cap_reset(&other);

    /* A poll is not a change; a new status message is. */
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id1, NULL, NULL, false));
    cap_reset(&c);
    EXPECT_EQ(0u, l.count);
    ASSERT_EQ(MCP_OK, mcp_call_set_task_message(pend.call, MCP_STR("halfway")));
    ASSERT_EQ(MCP_OK, mcp_call_set_task_message(pend.call, MCP_STR("halfway")));
    ASSERT_EQ(1u, l.count);
    EXPECT_TRUE(task_note(&l, 0, id1, "working"));
    EXPECT_TRUE(strstr(l.msgs[0], "\"statusMessage\":\"halfway\"") != NULL);
    cap_reset(&l);

    /* Completion carries the result. */
    ASSERT_EQ(MCP_OK, mcp_call_add_text(pend.call, MCP_STR("done")));
    mcp_call_complete(pend.call, MCP_OK);
    ASSERT_EQ(1u, l.count);
    EXPECT_TRUE(task_note(&l, 0, id1, "completed"));
    EXPECT_TRUE(strstr(l.msgs[0],
                       "\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"done\"}]") != NULL);
    cap_reset(&l);

    /* A partial update changes no status; the last answer resumes the task,
       which then completes. */
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/update", id2, ",\"inputResponses\":{\"a\":{}}", NULL,
                               false));
    cap_reset(&c);
    EXPECT_EQ(0u, l.count);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/update", id2, ",\"inputResponses\":{\"b\":{}}", NULL,
                               false));
    cap_reset(&c);
    ASSERT_EQ(2u, l.count);
    EXPECT_TRUE(task_note(&l, 0, id2, "working"));
    EXPECT_TRUE(task_note(&l, 1, id2, "completed"));
    cap_reset(&l);
    EXPECT_EQ(0u, other.count);

    /* tasks/cancel and server-wide cancellation. */
    pend.call = NULL;
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("pend")));
    ASSERT_TRUE(last_task_id(&c, id1));
    cap_reset(&c);
    mcp_call *first = pend.call;
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("two")));
    ASSERT_TRUE(last_task_id(&c, id2));
    cap_reset(&c);
    capture l2 = {0};
    (void)snprintf(ids, sizeof ids, "[\"%s\",\"%s\"]", id1, id2);
    ASSERT_EQ(MCP_PENDING, listen_tasks(srv, &l2, ids, NULL));
    ASSERT_EQ(3u, l2.count);
    cap_reset(&l2);
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/cancel", id1, NULL, NULL, false));
    cap_reset(&c);
    ASSERT_EQ(1u, l2.count);
    EXPECT_TRUE(task_note(&l2, 0, id1, "cancelled"));
    cap_reset(&l2);
    mcp_call_complete(first, MCP_ERR_CANCELLED); /* settles nothing more */
    EXPECT_EQ(0u, l2.count);
    mcp_server_cancel_tasks(srv);
    ASSERT_EQ(1u, l2.count);
    EXPECT_TRUE(task_note(&l2, 0, id2, "cancelled"));
    cap_reset(&l2);
    EXPECT_EQ(0u, l.count);

    /* A filter that is not an array of strings is invalid. */
    ASSERT_EQ(MCP_OK, listen_tasks(srv, &c, "\"x\"", NULL));
    EXPECT_TRUE(has(&c, "\"code\":-32602"));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, listen_tasks(srv, &c, "[1]", NULL));
    EXPECT_TRUE(has(&c, "\"code\":-32602"));
    cap_reset(&c);

    mcp_server_end_subscriptions(srv);
    EXPECT_EQ(1u, l.done);
    EXPECT_EQ(1u, l2.done);
    cap_reset(&l);
    cap_reset(&l2);
    cap_reset(&other);
    mcp_server_destroy(srv);
}

UTEST(tasks, notifications_need_tasks_enabled)
{
    /* Without the extension enabled, taskIds is an unknown filter member. */
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("t");
    o.info.version = MCP_STR("1");
    o.list_changed = MCP_LIST_TOOLS;
    mcp_server *srv = NULL;
    ASSERT_EQ(MCP_OK, mcp_server_create(&o, &srv));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture l = {0};
    ASSERT_EQ(MCP_PENDING, listen_tasks(srv, &l, "[\"x\"]", NULL));
    ASSERT_EQ(1u, l.count);
    EXPECT_TRUE(strstr(l.msgs[0], "\"notifications\":{}") != NULL);
    mcp_server_end_subscriptions(srv);
    cap_reset(&l);
    mcp_server_destroy(srv);
}

UTEST(tasks, ttl_limits_and_connections)
{
    g_now = 1785240000000ull;
    mcp_task_options to = MCP_TASK_OPTIONS_INIT;
    to.ttl_ms = 1000;
    to.max_tasks = 2;
    to.poll_interval_ms = 250;
    mcp_server *srv = task_server(&to);
    ASSERT_TRUE(srv != NULL);
    ctl pend = {M_PEND, NULL, MCP_OK, 0, {0}};
    ctl two = {M_ASK_TWO, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "pend", MCP_TASK_OPTIONAL, h_ctl, &pend));
    ASSERT_EQ(MCP_OK, add(srv, "two", MCP_TASK_OPTIONAL, h_ctl, &two));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    char id[33];
    mcp_conn *conn = NULL;
    ASSERT_EQ(MCP_OK, mcp_conn_create(srv, &conn));

    /* A task outlives the connection of its request. */
    ASSERT_EQ(MCP_OK, dispatch_full(srv, conn, &c, CALL_TASKS("pend"), NULL, NULL, 0));
    EXPECT_TRUE(has(&c, "\"ttlMs\":1000"));
    EXPECT_TRUE(has(&c, "\"pollIntervalMs\":250"));
    ASSERT_TRUE(last_task_id(&c, id));
    cap_reset(&c);
    EXPECT_EQ(0u, mcp_conn_inflight(conn));
    mcp_conn_destroy(conn);
    EXPECT_FALSE(mcp_call_is_cancelled(pend.call));
    mcp_call *first = pend.call;

    /* Full: a task-capable tool runs as a request. */
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("two")));
    cap_reset(&c);
    pend.call = NULL;
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("pend")));
    EXPECT_EQ(MCP_ERR_LIMIT_EXCEEDED, pend.create_st);
    EXPECT_TRUE(has(&c, "\"text\":\"sync\""));
    cap_reset(&c);

    /* Past the TTL: forgotten; the running handler is told, the parked call released. */
    g_now += 999;
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "\"status\":\"working\""));
    cap_reset(&c);
    g_now += 1;
    ASSERT_EQ(MCP_OK, task_req(srv, &c, "tasks/get", id, NULL, NULL, false));
    EXPECT_TRUE(has(&c, "Task not found"));
    cap_reset(&c);
    EXPECT_TRUE(mcp_call_is_cancelled(first));
    EXPECT_EQ(0u, mcp_server_task_count(srv));
    mcp_call_complete(first, MCP_OK);
    mcp_server_destroy(srv);
}

/* A task-capable call of @p t as @p principal: MCP_OK if it became a task (its id in out). */
static mcp_status new_task(mcp_server *srv, ctl *t, const char *principal, char out[33])
{
    capture c = {0};
    mcp_status st = dispatch_full(srv, NULL, &c, CALL_TASKS("pend"), principal, NULL, 0);
    if (st == MCP_OK) {
        st = t->create_st;
    }
    if (st == MCP_OK && !last_task_id(&c, out)) {
        st = MCP_ERR_INTERNAL;
    }
    cap_reset(&c);
    return st;
}

static bool task_is(mcp_server *srv, const char *id, const char *principal, const char *needle)
{
    capture c = {0};
    bool ok = task_req(srv, &c, "tasks/get", id, NULL, principal, false) == MCP_OK;
    ok = ok && has(&c, needle);
    cap_reset(&c);
    return ok;
}

static bool cancel_task(mcp_server *srv, const char *id, const char *principal)
{
    capture c = {0};
    bool ok = task_req(srv, &c, "tasks/cancel", id, NULL, principal, false) == MCP_OK;
    ok = ok && has(&c, "\"result\"");
    cap_reset(&c);
    return ok;
}

UTEST(tasks, limit_per_principal)
{
    mcp_task_options to = MCP_TASK_OPTIONS_INIT;
    to.max_tasks = 5;
    to.max_tasks_per_principal = 2;
    mcp_server *srv = task_server(&to);
    ASSERT_TRUE(srv != NULL);
    ctl pend = {M_PEND, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "pend", MCP_TASK_OPTIONAL, h_ctl, &pend));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    char id[33];
    char a1[33];
    char a2[33];
    char b1[33];
    mcp_call *call_a1;
    mcp_call *call_a2;
    mcp_call *calls[4];
    ASSERT_EQ(MCP_OK, new_task(srv, &pend, "alice", a1));
    call_a1 = pend.call;
    ASSERT_EQ(MCP_OK, new_task(srv, &pend, "alice", a2));
    call_a2 = pend.call;
    EXPECT_EQ(MCP_ERR_LIMIT_EXCEEDED, new_task(srv, &pend, "alice", id));

    /* Others have their own share; a name that only starts alike is another one. */
    ASSERT_EQ(MCP_OK, new_task(srv, &pend, "bob", b1));
    calls[0] = pend.call;
    ASSERT_EQ(MCP_OK, new_task(srv, &pend, "ali", id));
    calls[1] = pend.call;
    ASSERT_EQ(MCP_OK, new_task(srv, &pend, NULL, id));
    calls[2] = pend.call;

    /* A cancelled task keeps its place while its handler runs. */
    ASSERT_TRUE(cancel_task(srv, a1, "alice"));
    EXPECT_TRUE(task_is(srv, a1, "alice", "\"status\":\"cancelled\""));
    EXPECT_EQ(MCP_ERR_LIMIT_EXCEEDED, new_task(srv, &pend, "alice", id));
    mcp_call_complete(call_a1, MCP_OK);
    EXPECT_TRUE(task_is(srv, a1, "alice", "\"status\":\"cancelled\"")); /* still there */

    /* Then it gives way to the caller's own next task, also when the server is full, and
       never to anyone else's. */
    EXPECT_EQ(5u, mcp_server_task_count(srv));
    EXPECT_EQ(MCP_ERR_LIMIT_EXCEEDED, new_task(srv, &pend, "carol", id));
    ASSERT_EQ(MCP_OK, new_task(srv, &pend, "alice", id));
    calls[3] = pend.call;
    EXPECT_EQ(5u, mcp_server_task_count(srv));
    EXPECT_TRUE(task_is(srv, a1, "alice", "Task not found"));
    EXPECT_TRUE(task_is(srv, a2, "alice", "\"status\":\"working\""));
    EXPECT_TRUE(task_is(srv, b1, "bob", "\"status\":\"working\""));

    /* A finished task keeps its result, and its place. */
    mcp_call_complete(call_a2, MCP_OK);
    EXPECT_TRUE(task_is(srv, a2, "alice", "\"status\":\"completed\""));
    EXPECT_EQ(MCP_ERR_LIMIT_EXCEEDED, new_task(srv, &pend, "alice", id));
    for (size_t i = 0; i < 4; i++) {
        mcp_call_complete(calls[i], MCP_OK);
    }
    mcp_server_destroy(srv);
}

UTEST(tasks, oldest_cancelled_task_gives_way)
{
    mcp_task_options to = MCP_TASK_OPTIONS_INIT;
    to.max_tasks = 2; /* no limit per principal */
    mcp_server *srv = task_server(&to);
    ASSERT_TRUE(srv != NULL);
    ctl pend = {M_PEND, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "pend", MCP_TASK_OPTIONAL, h_ctl, &pend));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    char id[2][33];
    char next[33];
    for (size_t i = 0; i < 2; i++) {
        ASSERT_EQ(MCP_OK, new_task(srv, &pend, "alice", id[i]));
        ASSERT_TRUE(cancel_task(srv, id[i], "alice"));
        mcp_call_complete(pend.call, MCP_OK);
    }
    ASSERT_EQ(MCP_OK, new_task(srv, &pend, "alice", next));
    EXPECT_TRUE(task_is(srv, id[0], "alice", "Task not found"));
    EXPECT_TRUE(task_is(srv, id[1], "alice", "\"status\":\"cancelled\""));
    EXPECT_EQ(2u, mcp_server_task_count(srv));
    mcp_call_complete(pend.call, MCP_OK);
    mcp_server_destroy(srv);
}

UTEST(tasks, unlimited_ttl_is_null)
{
    mcp_task_options to = MCP_TASK_OPTIONS_INIT;
    to.ttl_ms = -1;
    mcp_server *srv = task_server(&to);
    ASSERT_TRUE(srv != NULL);
    ctl either = {M_EITHER, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "either", MCP_TASK_OPTIONAL, h_ctl, &either));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    ASSERT_EQ(MCP_OK, dispatch(srv, &c, CALL_TASKS("either")));
    EXPECT_TRUE(has(&c, "\"ttlMs\":null"));
    EXPECT_TRUE(result_is(&c, "CreateTaskResult"));
    cap_reset(&c);
    g_now += 100ull * 24 * 3600 * 1000;
    EXPECT_EQ(1u, mcp_server_task_count(srv));
    mcp_server_destroy(srv);
}

UTEST(tasks, http_routing_header_carries_the_task_id)
{
    mcp_server *srv = task_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ctl either = {M_EITHER, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "either", MCP_TASK_OPTIONAL, h_ctl, &either));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    capture c = {0};
    char id[33];
    mcp_header call_h[] = {{MCP_STR("MCP-Protocol-Version"), MCP_STR("2026-07-28")},
                           {MCP_STR("Mcp-Method"), MCP_STR("tools/call")},
                           {MCP_STR("Mcp-Name"), MCP_STR("either")}};
    ASSERT_EQ(MCP_OK, dispatch_full(srv, NULL, &c, CALL_TASKS("either"), NULL, call_h, 3));
    ASSERT_TRUE(last_task_id(&c, id));
    cap_reset(&c);
    char req[512];
    (void)snprintf(req, sizeof req,
                   "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tasks/get\",\"params\":{" META_TASKS
                   ",\"taskId\":\"%s\"}}",
                   id);
    mcp_header good[] = {{MCP_STR("MCP-Protocol-Version"), MCP_STR("2026-07-28")},
                         {MCP_STR("Mcp-Method"), MCP_STR("tasks/get")},
                         {MCP_STR("Mcp-Name"), (mcp_str){id, 32}}};
    ASSERT_EQ(MCP_OK, dispatch_full(srv, NULL, &c, req, NULL, good, 3));
    EXPECT_TRUE(has(&c, "\"status\":\"completed\""));
    cap_reset(&c);
    mcp_header wrong[] = {{MCP_STR("MCP-Protocol-Version"), MCP_STR("2026-07-28")},
                          {MCP_STR("Mcp-Method"), MCP_STR("tasks/get")},
                          {MCP_STR("Mcp-Name"), MCP_STR("another")}};
    ASSERT_EQ(MCP_OK, dispatch_full(srv, NULL, &c, req, NULL, wrong, 3));
    EXPECT_TRUE(has(&c, "-32020"));
    cap_reset(&c);
    ASSERT_EQ(MCP_OK, dispatch_full(srv, NULL, &c, req, NULL, good, 2));
    EXPECT_TRUE(has(&c, "missing Mcp-Name"));
    cap_reset(&c);
    mcp_server_destroy(srv);
}

/* ---- Client: following tasks ---------------------------------------------- */

typedef enum elicit_mode { E_ANSWER, E_FAIL, E_HOLD } elicit_mode;
static elicit_mode g_elicit_mode;
static int g_elicits;
static mcp_client_input *g_held;

/* Answers {"v": KEY} with the key in upper case, fails, or keeps the handle. */
static mcp_status c_elicit(mcp_client_input *in, void *user)
{
    (void)user;
    g_elicits++;
    if (g_elicit_mode == E_FAIL) {
        return MCP_ERR_CANCELLED;
    }
    if (g_elicit_mode == E_HOLD) {
        g_held = in;
        return MCP_PENDING;
    }
    mcp_str key = mcp_client_input_key(in);
    char buf[64];
    int n =
        snprintf(buf, sizeof buf, "{\"v\":\"%c\"}",
                 key.len != 0 && key.ptr[0] >= 'a' && key.ptr[0] <= 'z' ? key.ptr[0] - 32 : '?');
    return mcp_client_input_respond(in, (mcp_str){buf, (size_t)n});
}

typedef struct task_log {
    int calls;
    mcp_task_status last;
    char message[32];
    char id[40];
    bool id_mismatch;
} task_log;

static void c_on_task(mcp_client_request *rq, mcp_str id, mcp_task_status status, mcp_str message,
                      void *user)
{
    task_log *l = user;
    l->id_mismatch |= !mcp_str_eq(id, mcp_client_request_task_id(rq));
    l->calls++;
    l->last = status;
    (void)snprintf(l->message, sizeof l->message, "%.*s", (int)message.len,
                   message.ptr != NULL ? message.ptr : "");
    (void)snprintf(l->id, sizeof l->id, "%.*s", (int)id.len, id.ptr != NULL ? id.ptr : "");
}

/* Set: the transport refuses subscriptions/listen, so tasks are only polled. */
static bool g_refuse_listen;
static mcp_status (*g_inner_send)(void *ctx, const mcp_client_message *msg);

static mcp_status filter_send(void *ctx, const mcp_client_message *msg)
{
    if (g_refuse_listen && mcp_str_eq(msg->method, MCP_STR("subscriptions/listen"))) {
        return MCP_ERR_IO;
    }
    return g_inner_send(ctx, msg);
}

static mcp_client *task_client(mcp_server *srv, bool tasks, bool http, const char *extra)
{
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    if (mcp_memory_transport_create(srv, http, &tr) != MCP_OK) {
        return NULL;
    }
    g_inner_send = tr.send;
    tr.send = filter_send;
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("c");
    o.info.version = MCP_STR("1");
    o.on_elicit = c_elicit;
    o.tasks = tasks;
    o.now_ms_fn = fake_now;
    if (extra != NULL) {
        o.extra_capabilities = mcp_str_from_cstr(extra);
    }
    mcp_client *c = NULL;
    return mcp_client_create(&o, &tr, &c) == MCP_OK ? c : NULL;
}

/* Delivers what arrived and sends what is due, without waiting. */
static void pump(mcp_client *c)
{
    for (int i = 0; i < 4; i++) {
        mcp_status st = mcp_client_poll(c, 0);
        (void)st;
    }
}

static mcp_client_request *call(mcp_client *c, const char *tool, task_log *log, uint32_t timeout)
{
    mcp_client_request_options o = MCP_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_task = log != NULL ? c_on_task : NULL;
    o.user = log;
    o.timeout_ms = timeout;
    mcp_client_request *rq = NULL;
    if (mcp_client_call_tool(c, mcp_str_from_cstr(tool), MCP_STR(""), &o, &rq) != MCP_OK) {
        return NULL;
    }
    pump(c);
    return rq;
}

/* The text of the first content block of the result, or "". */
static mcp_str text_of(const mcp_client_request *rq)
{
    const mcp_json *content = mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("content"));
    mcp_str t = {"", 0};
    if (mcp_json_get_string(mcp_json_obj_get(mcp_json_arr_get(content, 0), MCP_STR("text")), &t) !=
        MCP_OK) {
        t = (mcp_str){"", 0};
    }
    return t;
}

#define EXPECT_TEXT(rq, lit) EXPECT_TRUE(mcp_str_eq(text_of(rq), MCP_STR(lit)))

/* Lets the clock run in polling steps until the request is done or @p until holds. */
static bool settle(mcp_client *c, const mcp_client_request *rq, const bool *until)
{
    for (int i = 0; i < 16; i++) {
        if (mcp_client_request_done(rq) || (until != NULL && *until)) {
            return true;
        }
        g_now += 1000;
        pump(c);
    }
    return mcp_client_request_done(rq) || (until != NULL && *until);
}

/* The `status` of a Task object result. */
static mcp_str status_of(const mcp_client_request *rq)
{
    mcp_str st = {"", 0};
    if (mcp_json_get_string(mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("status")),
                            &st) != MCP_OK) {
        st = (mcp_str){"", 0};
    }
    return st;
}

UTEST(client_tasks, follows_a_task_to_its_result)
{
    g_now = 1785240000000ull;
    mcp_task_options to = MCP_TASK_OPTIONS_INIT;
    to.poll_interval_ms = 50;
    mcp_server *srv = task_server(&to);
    ASSERT_TRUE(srv != NULL);
    ctl pend = {M_PEND, NULL, MCP_OK, 0, {0}};
    ctl either = {M_EITHER, NULL, MCP_OK, 0, {0}};
    ctl toolerr = {M_TOOL_ERROR, NULL, MCP_OK, 0, {0}};
    ctl fail = {M_FAIL, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "pend", MCP_TASK_OPTIONAL, h_ctl, &pend));
    ASSERT_EQ(MCP_OK, add(srv, "either", MCP_TASK_OPTIONAL, h_ctl, &either));
    ASSERT_EQ(MCP_OK, add(srv, "toolerr", MCP_TASK_OPTIONAL, h_ctl, &toolerr));
    ASSERT_EQ(MCP_OK, add(srv, "fail", MCP_TASK_OPTIONAL, h_ctl, &fail));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    /* Over HTTP: tasks/get carries the task id in Mcp-Name, which the server checks.
       Without notifications, the polls follow the suggested interval. */
    g_refuse_listen = true;
    mcp_client *c = task_client(srv, true, true, NULL);
    ASSERT_TRUE(c != NULL);

    task_log log = {0};
    mcp_client_request *rq = call(c, "pend", &log, 0);
    ASSERT_TRUE(rq != NULL);
    EXPECT_FALSE(mcp_client_request_done(rq));
    EXPECT_EQ(32u, mcp_client_request_task_id(rq).len);
    EXPECT_TRUE(mcp_str_eq(mcp_client_request_task_id(rq), mcp_call_task_id(pend.call)));
    EXPECT_EQ(1, log.calls);
    EXPECT_EQ(MCP_TASK_WORKING, log.last);

    /* Polled at the suggested interval; a new status message is reported. */
    ASSERT_EQ(MCP_OK, mcp_call_set_task_message(pend.call, MCP_STR("halfway")));
    g_now += 49;
    pump(c);
    EXPECT_EQ(1, log.calls);
    g_now += 1;
    pump(c);
    EXPECT_EQ(2, log.calls);
    EXPECT_STREQ("halfway", log.message);
    g_now += 50;
    pump(c);
    EXPECT_EQ(2, log.calls); /* unchanged: not reported again */
    EXPECT_FALSE(mcp_client_request_done(rq));

    ASSERT_EQ(MCP_OK, mcp_call_add_text(pend.call, MCP_STR("done")));
    mcp_call_complete(pend.call, MCP_OK);
    g_now += 50;
    pump(c);
    ASSERT_TRUE(mcp_client_request_done(rq));
    EXPECT_EQ(MCP_OK, mcp_client_request_status(rq));
    EXPECT_TEXT(rq, "done");
    EXPECT_EQ(MCP_TASK_COMPLETED, log.last);
    EXPECT_EQ(3, log.calls);
    EXPECT_FALSE(log.id_mismatch);
    mcp_client_request_free(rq);

    /* A tool error is a completed task; a failed task is the JSON-RPC error. */
    rq = call(c, "toolerr", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    ASSERT_TRUE(settle(c, rq, NULL));
    EXPECT_EQ(MCP_OK, mcp_client_request_status(rq));
    EXPECT_TEXT(rq, "bad input");
    bool is_error = false;
    EXPECT_EQ(MCP_OK,
              mcp_json_get_bool(mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("isError")),
                                &is_error));
    EXPECT_TRUE(is_error);
    mcp_client_request_free(rq);
    rq = call(c, "fail", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    ASSERT_TRUE(settle(c, rq, NULL));
    EXPECT_EQ(MCP_ERR_RPC, mcp_client_request_status(rq));
    EXPECT_EQ(-32603, mcp_client_request_error_code(rq));
    mcp_client_request_free(rq);
    rq = call(c, "either", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    ASSERT_TRUE(settle(c, rq, NULL));
    EXPECT_TEXT(rq, "task");
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
    g_refuse_listen = false;

    /* Without the option the extension is not declared: the tool runs as a request. */
    c = task_client(srv, false, false, NULL);
    ASSERT_TRUE(c != NULL);
    rq = call(c, "either", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    EXPECT_TEXT(rq, "sync");
    EXPECT_EQ(0u, mcp_client_request_task_id(rq).len);
    mcp_client_request_free(rq);
    mcp_client_destroy(c);

    /* Declared next to the extensions of extra_capabilities. */
    c = task_client(srv, true, false, "{\"extensions\":{\"x.example/y\":{}}}");
    ASSERT_TRUE(c != NULL);
    rq = call(c, "either", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    ASSERT_TRUE(settle(c, rq, NULL));
    EXPECT_TEXT(rq, "task");
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
    mcp_server_destroy(srv);
}

UTEST(client_tasks, follows_notifications)
{
    for (int http = 0; http < 2; http++) {
        g_now = 1785240000000ull;
        mcp_task_options to = MCP_TASK_OPTIONS_INIT;
        to.poll_interval_ms = 50;
        mcp_server *srv = task_server(&to);
        ASSERT_TRUE(srv != NULL);
        ctl pend = {M_PEND, NULL, MCP_OK, 0, {0}};
        ctl two = {M_ASK_TWO, NULL, MCP_OK, 0, {0}};
        ASSERT_EQ(MCP_OK, add(srv, "pend", MCP_TASK_OPTIONAL, h_ctl, &pend));
        ASSERT_EQ(MCP_OK, add(srv, "two", MCP_TASK_OPTIONAL, h_ctl, &two));
        ASSERT_EQ(MCP_OK, mcp_server_start(srv));
        mcp_client *c = task_client(srv, true, http != 0, NULL);
        ASSERT_TRUE(c != NULL);

        /* The client subscribes to the task; the server agrees. */
        task_log log = {0};
        mcp_client_request *rq = call(c, "pend", &log, 0);
        ASSERT_TRUE(rq != NULL);
        pump(c);
        EXPECT_EQ(1u, mcp_server_subscription_count(srv));
        EXPECT_EQ(1, log.calls);

        /* A new status message arrives without waiting for a poll. */
        ASSERT_EQ(MCP_OK, mcp_call_set_task_message(pend.call, MCP_STR("halfway")));
        pump(c);
        EXPECT_EQ(2, log.calls);
        EXPECT_STREQ("halfway", log.message);
        /* Nothing changed, so nothing is reported. */
        g_now += 50;
        pump(c);
        EXPECT_EQ(2, log.calls);
        /* The server ends the subscription: polls at the suggested interval again. */
        mcp_server_end_subscriptions(srv);
        pump(c);
        ASSERT_EQ(MCP_OK, mcp_call_set_task_message(pend.call, MCP_STR("later")));
        pump(c);
        EXPECT_EQ(2, log.calls);
        g_now += 50;
        pump(c);
        EXPECT_EQ(3, log.calls);
        EXPECT_STREQ("later", log.message);

        /* Completion: found by the next poll. */
        ASSERT_EQ(MCP_OK, mcp_call_add_text(pend.call, MCP_STR("done")));
        mcp_call_complete(pend.call, MCP_OK);
        g_now += 50;
        pump(c);
        ASSERT_TRUE(mcp_client_request_done(rq));
        EXPECT_EQ(MCP_OK, mcp_client_request_status(rq));
        EXPECT_TEXT(rq, "done");
        EXPECT_EQ(MCP_TASK_COMPLETED, log.last);
        mcp_client_request_free(rq);
        pump(c);
        EXPECT_EQ(0u, mcp_server_subscription_count(srv));

        /* A notified completion arrives at once, and the subscription ends
           with the request. */
        pend.call = NULL;
        rq = call(c, "pend", NULL, 0);
        ASSERT_TRUE(rq != NULL);
        pump(c);
        EXPECT_EQ(1u, mcp_server_subscription_count(srv));
        ASSERT_EQ(MCP_OK, mcp_call_add_text(pend.call, MCP_STR("quick")));
        mcp_call_complete(pend.call, MCP_OK);
        pump(c);
        ASSERT_TRUE(mcp_client_request_done(rq));
        EXPECT_TEXT(rq, "quick");
        mcp_client_request_free(rq);
        pump(c);
        EXPECT_EQ(0u, mcp_server_subscription_count(srv));

        /* Input requests are answered once each, though both a notification
           and a poll show them. */
        g_elicits = 0;
        rq = call(c, "two", NULL, 0);
        ASSERT_TRUE(rq != NULL);
        pump(c);
        ASSERT_TRUE(mcp_client_request_done(rq));
        EXPECT_EQ(MCP_OK, mcp_client_request_status(rq));
        EXPECT_TEXT(rq, "A+B");
        EXPECT_EQ(2, g_elicits);
        mcp_client_request_free(rq);
        pump(c);
        EXPECT_EQ(0u, mcp_server_subscription_count(srv));

        /* Freeing an unfinished request ends its subscription too. */
        pend.call = NULL;
        rq = call(c, "pend", NULL, 0);
        ASSERT_TRUE(rq != NULL);
        pump(c);
        EXPECT_EQ(1u, mcp_server_subscription_count(srv));
        mcp_client_request_free(rq);
        pump(c);
        EXPECT_EQ(0u, mcp_server_subscription_count(srv));
        EXPECT_TRUE(mcp_call_is_cancelled(pend.call)); /* tasks/cancel */
        mcp_call_complete(pend.call, MCP_ERR_CANCELLED);
        mcp_client_destroy(c);
        mcp_server_destroy(srv);
    }
}

UTEST(client_tasks, answers_input_requests_with_tasks_update)
{
    g_now = 1785240000000ull;
    mcp_server *srv = task_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ctl two = {M_ASK_TWO, NULL, MCP_OK, 0, {0}};
    ctl again = {M_ASK_AGAIN, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "two", MCP_TASK_REQUIRED, h_ctl, &two));
    ASSERT_EQ(MCP_OK, add(srv, "again", MCP_TASK_REQUIRED, h_ctl, &again));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    mcp_client *c = task_client(srv, true, true, NULL);
    ASSERT_TRUE(c != NULL);

    g_elicit_mode = E_ANSWER;
    g_elicits = 0;
    task_log log = {0};
    mcp_client_request *rq = call(c, "two", &log, 0);
    ASSERT_TRUE(rq != NULL);
    ASSERT_TRUE(settle(c, rq, NULL));
    EXPECT_EQ(MCP_OK, mcp_client_request_status(rq));
    EXPECT_EQ(2, g_elicits);
    EXPECT_TEXT(rq, "A+B");
    EXPECT_STREQ("A+B", two.answers);
    EXPECT_EQ(MCP_TASK_COMPLETED, log.last);
    EXPECT_EQ(3, log.calls); /* working, input_required, completed */
    mcp_client_request_free(rq);

    /* Answered later, from the application's own code. */
    g_elicit_mode = E_HOLD;
    g_elicits = 0;
    rq = call(c, "again", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    for (int i = 0; i < 2; i++) {
        bool held = false;
        for (int j = 0; j < 4 && g_held == NULL; j++) {
            g_now += 1000;
            pump(c);
        }
        held = g_held != NULL;
        ASSERT_TRUE(held);
        ASSERT_EQ(i + 1, g_elicits);
        EXPECT_TRUE(mcp_client_input_request(g_held) == rq);
        mcp_client_input *in = g_held;
        g_held = NULL;
        EXPECT_EQ(MCP_OK, mcp_client_input_respond(in, MCP_STR("{\"v\":\"K\"}")));
        pump(c);
    }
    ASSERT_TRUE(settle(c, rq, NULL));
    EXPECT_TEXT(rq, "asked twice");
    mcp_client_request_free(rq);
    mcp_client_destroy(c);

    /* The client's round limit counts the task's input rounds; the task is cancelled. */
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    ASSERT_EQ(MCP_OK, mcp_memory_transport_create(srv, false, &tr));
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("c");
    o.info.version = MCP_STR("1");
    o.on_elicit = c_elicit;
    o.tasks = true;
    o.now_ms_fn = fake_now;
    o.max_input_rounds = 1;
    ASSERT_EQ(MCP_OK, mcp_client_create(&o, &tr, &c));
    g_elicit_mode = E_ANSWER;
    rq = call(c, "again", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    ASSERT_TRUE(settle(c, rq, NULL));
    EXPECT_EQ(MCP_ERR_LIMIT_EXCEEDED, mcp_client_request_status(rq));
    char kept[33];
    (void)snprintf(kept, sizeof kept, "%.*s", (int)mcp_client_request_task_id(rq).len,
                   mcp_client_request_task_id(rq).ptr);
    mcp_client_request_free(rq);
    pump(c);
    mcp_client_request *get = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_get_task(c, mcp_str_from_cstr(kept), NULL, &get));
    pump(c);
    EXPECT_TRUE(mcp_str_eq(status_of(get), MCP_STR("cancelled")));
    mcp_client_request_free(get);
    mcp_client_destroy(c);
    mcp_server_destroy(srv);
}

/* Each way of giving up on a request cancels its task on the server. */
UTEST(client_tasks, giving_up_cancels_the_task)
{
    g_now = 1785240000000ull;
    mcp_task_options to = MCP_TASK_OPTIONS_INIT;
    to.poll_interval_ms = 50;
    mcp_server *srv = task_server(&to);
    ASSERT_TRUE(srv != NULL);
    ctl pend = {M_PEND, NULL, MCP_OK, 0, {0}};
    ctl two = {M_ASK_TWO, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "pend", MCP_TASK_OPTIONAL, h_ctl, &pend));
    ASSERT_EQ(MCP_OK, add(srv, "two", MCP_TASK_REQUIRED, h_ctl, &two));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    mcp_client *c = task_client(srv, true, false, NULL);
    ASSERT_TRUE(c != NULL);

    for (int way = 0; way < 4; way++) {
        mcp_client_request *rq = call(c, "pend", NULL, way == 2 ? 120 : 0);
        ASSERT_TRUE(rq != NULL);
        mcp_call *running = pend.call;
        ASSERT_TRUE(running != NULL);
        EXPECT_FALSE(mcp_call_is_cancelled(running));
        if (way == 0) {
            mcp_client_request_cancel(rq);
            EXPECT_EQ(MCP_ERR_CANCELLED, mcp_client_request_status(rq));
            mcp_client_request_free(rq);
        } else if (way == 1) {
            mcp_client_request_free(rq);
        } else if (way == 2) {
            g_now += 100;
            pump(c); /* one poll */
            EXPECT_FALSE(mcp_client_request_done(rq));
            g_now += 20;
            pump(c);
            EXPECT_EQ(MCP_ERR_TIMEOUT, mcp_client_request_status(rq));
            mcp_client_request_free(rq);
        } else {
            /* Cancelled on the server: the request ends cancelled. */
            mcp_server_cancel_tasks(srv);
            g_now += 50;
            pump(c);
            EXPECT_EQ(MCP_ERR_CANCELLED, mcp_client_request_status(rq));
            mcp_client_request_free(rq);
        }
        pump(c);
        EXPECT_TRUE(mcp_call_is_cancelled(running));
        mcp_call_complete(running, MCP_ERR_CANCELLED);
        pend.call = NULL;
    }

    /* A failing input callback. */
    g_elicit_mode = E_FAIL;
    mcp_client_request *rq = call(c, "two", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    ASSERT_TRUE(settle(c, rq, NULL));
    EXPECT_EQ(MCP_ERR_CANCELLED, mcp_client_request_status(rq));
    EXPECT_EQ(32u, mcp_client_request_task_id(rq).len);
    mcp_str id = mcp_client_request_task_id(rq);
    char kept[33];
    (void)snprintf(kept, sizeof kept, "%.*s", (int)id.len, id.ptr);
    mcp_client_request_free(rq);
    pump(c);
    mcp_client_request *get = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_get_task(c, mcp_str_from_cstr(kept), NULL, &get));
    pump(c);
    ASSERT_EQ(MCP_OK, mcp_client_request_status(get));
    EXPECT_TRUE(mcp_str_eq(status_of(get), MCP_STR("cancelled")));
    mcp_client_request_free(get);
    g_elicit_mode = E_ANSWER;

    /* An expired task: tasks/get fails, and so does the request. */
    to.ttl_ms = 30;
    mcp_server *short_srv = task_server(&to);
    ASSERT_TRUE(short_srv != NULL);
    ASSERT_EQ(MCP_OK, add(short_srv, "pend", MCP_TASK_OPTIONAL, h_ctl, &pend));
    ASSERT_EQ(MCP_OK, mcp_server_start(short_srv));
    mcp_client *c2 = task_client(short_srv, true, false, NULL);
    ASSERT_TRUE(c2 != NULL);
    rq = call(c2, "pend", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    mcp_call *running = pend.call;
    g_now += 30000; /* notified: polled only as a fallback, which finds it gone */
    pump(c2);
    EXPECT_EQ(MCP_ERR_RPC, mcp_client_request_status(rq));
    EXPECT_EQ(-32602, mcp_client_request_error_code(rq));
    mcp_client_request_free(rq);
    mcp_call_complete(running, MCP_OK);
    mcp_client_destroy(c2);
    mcp_server_destroy(short_srv);

    /* Destroying the client leaves a task to expire: nothing is sent. */
    rq = call(c, "pend", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    running = pend.call;
    mcp_client_destroy(c);
    EXPECT_FALSE(mcp_call_is_cancelled(running));
    mcp_server_cancel_tasks(srv);
    mcp_call_complete(running, MCP_ERR_CANCELLED);
    mcp_server_destroy(srv);
}

UTEST(client_tasks, by_hand)
{
    g_now = 1785240000000ull;
    mcp_server *srv = task_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ctl two = {M_ASK_TWO, NULL, MCP_OK, 0, {0}};
    ASSERT_EQ(MCP_OK, add(srv, "two", MCP_TASK_REQUIRED, h_ctl, &two));
    ASSERT_EQ(MCP_OK, mcp_server_start(srv));
    /* Declared through extra_capabilities only: the CreateTaskResult is the result. */
    mcp_client *c =
        task_client(srv, false, true, "{\"extensions\":{\"" MCP_EXTENSION_TASKS "\":{}}}");
    ASSERT_TRUE(c != NULL);
    g_elicits = 0;
    mcp_client_request *rq = call(c, "two", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    ASSERT_EQ(MCP_OK, mcp_client_request_status(rq));
    EXPECT_EQ(0u, mcp_client_request_task_id(rq).len);
    mcp_str id = {NULL, 0};
    ASSERT_EQ(MCP_OK, mcp_json_get_string(
                          mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("taskId")), &id));
    char kept[33];
    (void)snprintf(kept, sizeof kept, "%.*s", (int)id.len, id.ptr);
    mcp_client_request_free(rq);
    mcp_str task = mcp_str_from_cstr(kept);

    mcp_client_request *out = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_get_task(c, task, NULL, &out));
    pump(c);
    EXPECT_TRUE(mcp_str_eq(status_of(out), MCP_STR("input_required")));
    mcp_client_request_free(out);
    ASSERT_EQ(MCP_OK,
              mcp_client_update_task(c, task, MCP_STR("{\"a\":{\"v\":\"1\"}}"), NULL, &out));
    pump(c);
    EXPECT_EQ(MCP_OK, mcp_client_request_status(out));
    mcp_client_request_free(out);
    ASSERT_EQ(MCP_OK,
              mcp_client_update_task(c, task, MCP_STR("{\"b\":{\"v\":\"2\"}}"), NULL, &out));
    pump(c);
    mcp_client_request_free(out);
    ASSERT_EQ(MCP_OK, mcp_client_get_task(c, task, NULL, &out));
    pump(c);
    EXPECT_TRUE(mcp_str_eq(status_of(out), MCP_STR("completed")));
    mcp_client_request_free(out);
    EXPECT_STREQ("1+2", two.answers);
    EXPECT_EQ(0, g_elicits); /* nothing went to the callbacks */

    /* tasks/cancel. */
    rq = call(c, "two", NULL, 0);
    ASSERT_TRUE(rq != NULL);
    ASSERT_EQ(MCP_OK, mcp_json_get_string(
                          mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("taskId")), &id));
    ASSERT_EQ(MCP_OK, mcp_client_cancel_task(c, id, NULL, &out));
    pump(c);
    EXPECT_EQ(MCP_OK, mcp_client_request_status(out));
    mcp_client_request_free(out);
    ASSERT_EQ(MCP_OK, mcp_client_get_task(c, id, NULL, &out));
    pump(c);
    EXPECT_TRUE(mcp_str_eq(status_of(out), MCP_STR("cancelled")));
    mcp_client_request_free(out);
    mcp_client_request_free(rq);

    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_client_get_task(c, MCP_STR(""), NULL, &out));
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_client_cancel_task(c, MCP_STR(""), NULL, &out));
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT,
              mcp_client_update_task(c, MCP_STR("x"), MCP_STR(""), NULL, &out));
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT,
              mcp_client_update_task(c, MCP_STR("x"), MCP_STR("[]"), NULL, &out));
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_client_get_task(NULL, MCP_STR("x"), NULL, &out));
    EXPECT_EQ(0u, mcp_client_request_task_id(NULL).len);
    ASSERT_EQ(MCP_OK, mcp_client_get_task(c, MCP_STR("nope"), NULL, &out));
    pump(c);
    EXPECT_EQ(MCP_ERR_RPC, mcp_client_request_status(out));
    EXPECT_EQ(-32602, mcp_client_request_error_code(out));
    mcp_client_request_free(out);
    mcp_client_destroy(c);
    mcp_server_destroy(srv);
}

UTEST(tasks, options_are_checked)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("t");
    o.info.version = MCP_STR("1");
    mcp_task_options to = MCP_TASK_OPTIONS_INIT;
    to.struct_size = 2;
    o.tasks = &to;
    mcp_server *srv = NULL;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_create(&o, &srv));
    to.struct_size = (uint32_t)sizeof to + 8;
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_server_create(&o, &srv));
    to.struct_size = (uint32_t)sizeof to;
    ASSERT_EQ(MCP_OK, mcp_server_create(&o, &srv));
    mcp_tool_def d = MCP_TOOL_DEF_INIT;
    d.name = MCP_STR("x");
    d.fn = h_sync;
    d.task_support = (mcp_task_support)7;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_server_add_tool(srv, &d));
    /* NULL calls are harmless. */
    EXPECT_FALSE(mcp_call_tasks_available(NULL));
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_call_create_task(NULL));
    EXPECT_EQ(0u, mcp_call_task_id(NULL).len);
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_call_set_task_message(NULL, MCP_STR("x")));
    mcp_server_cancel_tasks(NULL);
    EXPECT_EQ(0u, mcp_server_task_count(NULL));
    mcp_server_destroy(srv);
    schema_check_free(g_schema); /* the last test of the file */
    g_schema = NULL;
}
