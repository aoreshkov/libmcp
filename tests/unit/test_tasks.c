/* SPDX-License-Identifier: Apache-2.0 */
/* The Tasks extension (io.modelcontextprotocol/tasks) through an in-memory sink. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* True if the last message is a JSON-RPC result whose `result` validates as def. */
static bool result_is(const capture *c, const char *def)
{
    if (g_schema == NULL) {
        char err[256];
        g_schema = schema_check_load_file(MCP_SPEC_DIR "/ext-tasks/2026-07-28/schema.json", err,
                                          sizeof err);
        if (g_schema == NULL) {
            (void)fprintf(stderr, "  schema: %s\n", err);
            return false;
        }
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
