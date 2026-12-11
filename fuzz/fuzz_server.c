/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Feeds one inbound message to a server with every feature registered.
 * Invariants:
 *   - mcp_server_dispatch returns MCP_OK and calls done() exactly once,
 *   - at most one message is final, and it is the last one,
 *   - every emitted message is valid JSON without a raw newline and is a
 *     JSON-RPC response or notification, or an array of responses.
 * The literal "@STATE@" in the input is replaced with a requestState sealed
 * by the server, so the fuzzer reaches the state-opening paths with genuine
 * ciphertexts (and mutated surroundings).
 *
 * The first byte selects the mode:
 *   'L'  a session of a session-based revision: a fixed `initialize` (with
 *        elicitation, sampling and roots) and `notifications/initialized`,
 *        then the rest of the input as up to 16 newline-separated messages
 *        on that session, as over stdio. The server's own requests are
 *        numbered 1, 2, ... in each session, so later lines can answer them;
 *   'S'  the same without the fixed messages: the input starts the session;
 *   else the whole input is one message of the stateless revision.
 * A session's server also announces list changes and resource updates; both
 * are sent once the lines are in, then the session and its connection end.
 * Every message of a session must still satisfy the invariants above once it
 * has ended (a call can finish on a later line, or when the session ends),
 * and its own channel receives only notifications.
 */
/* Fuzzing covers deprecated features too. */
#define MCP_NO_DEPRECATION_WARNINGS

#include <stdlib.h>
#include <string.h>

#include "mcp/mcp.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static mcp_status h_text(mcp_call *call, void *user)
{
    (void)user;
    mcp_str uri = MCP_STR("");
    if (mcp_call_get_kind(call) == MCP_CALL_RESOURCE) {
        mcp_str name;
        if (mcp_call_uri_var(call, MCP_STR("name"), &name) == MCP_OK) {
            uri = name;
        }
        return mcp_call_add_resource_text(call, MCP_STR("x://fixed"), MCP_STR("text/plain"), uri);
    }
    if (mcp_call_get_kind(call) == MCP_CALL_PROMPT) {
        return mcp_call_add_message_text(call, MCP_ROLE_USER, MCP_STR("hi"));
    }
    if (mcp_call_get_kind(call) == MCP_CALL_COMPLETION) {
        return mcp_call_add_completion(call, MCP_STR("value"));
    }
    mcp_status s = mcp_call_progress(call, 1, 2, MCP_STR("p"));
    if (s == MCP_OK) {
        s = mcp_call_log_text(call, MCP_LOG_INFO, MCP_STR("l"), MCP_STR("m"));
    }
    return s == MCP_OK ? mcp_call_add_text(call, MCP_STR("ok")) : s;
}

static mcp_status h_ask(mcp_call *call, void *user)
{
    (void)user;
    const void *st = NULL;
    size_t len = 0;
    if (mcp_call_state(call, &st, &len) && mcp_call_input_response(call, MCP_STR("q")) != NULL) {
        return mcp_call_add_text(call, MCP_STR("done"));
    }
    mcp_json_builder *b = mcp_call_builder(call);
    mcp_json_mut *schema = mcp_json_mut_object(b);
    mcp_status s =
        mcp_json_mut_obj_put(b, schema, MCP_STR("type"), mcp_json_mut_string(b, MCP_STR("object")));
    if (s == MCP_OK) {
        s = mcp_call_request_elicitation(call, MCP_STR("q"), MCP_STR("?"), schema);
    }
    if (s == MCP_OK) {
        s = mcp_call_set_state(call, "s", 1);
    }
    return s == MCP_OK ? MCP_INPUT_REQUIRED : s;
}

static mcp_status fixed_random(void *user, void *buf, size_t len)
{
    (void)user;
    memset(buf, 0x5a, len);
    return MCP_OK;
}

static uint64_t fixed_now(void *user)
{
    (void)user;
    return 1700000000000u;
}

typedef struct capture {
    bool notify_only; /* a session's channel: notifications without done() */
    size_t sent;
    size_t done;
    size_t finals;
    bool final_last;
    char *last;
} capture;

static bool is_response(const mcp_json *v)
{
    return mcp_json_obj_get(v, MCP_STR("result")) != NULL ||
           mcp_json_obj_get(v, MCP_STR("error")) != NULL;
}

static mcp_status cap_send(void *ctx, mcp_str message, unsigned flags)
{
    capture *c = ctx;
    CHECK(c->done == 0);
    CHECK(!c->notify_only || flags == 0);
    CHECK(memchr(message.ptr, '\n', message.len) == NULL);
    mcp_json_doc *doc = NULL;
    CHECK(mcp_json_parse(message.ptr, message.len, NULL, NULL, &doc, NULL) == MCP_OK);
    const mcp_json *root = mcp_json_doc_root(doc);
    if (mcp_json_type_of(root) == MCP_JSON_ARRAY) {
        /* The answer to a batch: final, and responses only. */
        CHECK(flags == MCP_SINK_FINAL);
        CHECK(mcp_json_size(root) != 0);
        for (size_t i = 0; i < mcp_json_size(root); i++) {
            CHECK(is_response(mcp_json_arr_get(root, i)));
        }
    } else {
        CHECK(mcp_json_type_of(root) == MCP_JSON_OBJECT);
        CHECK(is_response(root) || mcp_json_obj_get(root, MCP_STR("method")) != NULL);
        CHECK(!c->notify_only || mcp_json_obj_get(root, MCP_STR("id")) == NULL);
        CHECK(is_response(root) == ((flags & MCP_SINK_FINAL) != 0));
    }
    mcp_json_doc_free(doc);
    c->sent++;
    c->finals += (flags & MCP_SINK_FINAL) != 0;
    c->final_last = (flags & MCP_SINK_FINAL) != 0;
    free(c->last);
    c->last = malloc(message.len + 1);
    CHECK(c->last != NULL);
    memcpy(c->last, message.ptr, message.len);
    c->last[message.len] = '\0';
    return MCP_OK;
}

static void cap_done(void *ctx)
{
    ((capture *)ctx)->done++;
}

static mcp_server *g_srv;  /* stateless mode */
static mcp_server *g_sess; /* session modes */
static char g_state[1024];

static void check_ended(const capture *c)
{
    CHECK(c->done == 1);
    CHECK(c->finals <= 1);
    CHECK(c->sent == 0 || c->finals == 0 || c->final_last);
}

/*
 * Dispatches one message; returns the status (MCP_OK or MCP_PENDING). The server
 * gets a copy that is just the message and is freed on return, so that ASan sees
 * reads past its end and reads after the dispatch.
 */
static mcp_status dispatch_on(mcp_server *srv, mcp_session *s, mcp_conn *conn, const char *msg,
                              size_t len, capture *c)
{
    memset(c, 0, sizeof *c);
    char *copy = malloc(len != 0 ? len : 1);
    CHECK(copy != NULL);
    if (len != 0) {
        memcpy(copy, msg, len);
    }
    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = (mcp_str){copy, len};
    in.principal = MCP_STR("fuzzer");
    in.session = s;
    in.conn = conn;
    mcp_sink sink = {cap_send, cap_done, c};
    mcp_status st = mcp_server_dispatch(srv, &in, &sink);
    free(copy);
    CHECK(st == MCP_OK || st == MCP_PENDING);
    CHECK(c->done == (st == MCP_OK ? 1u : 0u));
    return st;
}

static void dispatch_checked(const char *msg, size_t len, capture *c)
{
    CHECK(dispatch_on(g_srv, NULL, NULL, msg, len, c) == MCP_OK);
    check_ended(c);
}

static mcp_server *make_server(bool sessions)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("fuzz");
    o.info.version = MCP_STR("1");
    o.logging = true;
    o.page_size = 1;
    o.random_fn = fixed_random;
    o.now_ms_fn = fixed_now;
    if (sessions) {
        o.list_changed = MCP_LIST_TOOLS | MCP_LIST_PROMPTS | MCP_LIST_RESOURCES;
        o.resource_updates = true;
    }
    mcp_server *srv = NULL;
    CHECK(mcp_server_create(&o, &srv) == MCP_OK);
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("echo");
    t.input_schema = MCP_STR("{\"type\":\"object\",\"required\":[\"text\"]}");
    t.fn = h_text;
    CHECK(mcp_server_add_tool(srv, &t) == MCP_OK);
    t.name = MCP_STR("ask");
    t.input_schema = MCP_STR("");
    t.fn = h_ask;
    CHECK(mcp_server_add_tool(srv, &t) == MCP_OK);
    mcp_resource_def r = MCP_RESOURCE_DEF_INIT;
    r.uri = MCP_STR("x://fixed");
    r.name = MCP_STR("fixed");
    r.fn = h_text;
    CHECK(mcp_server_add_resource(srv, &r) == MCP_OK);
    mcp_resource_template_def rt = MCP_RESOURCE_TEMPLATE_DEF_INIT;
    rt.uri_template = MCP_STR("x://t/{name}{?q,r}");
    rt.name = MCP_STR("tmpl");
    rt.fn = h_text;
    CHECK(mcp_server_add_resource_template(srv, &rt) == MCP_OK);
    static const mcp_prompt_arg args[] = {{MCP_STR_INIT("a"), {NULL, 0}, {NULL, 0}, true}};
    mcp_prompt_def p = MCP_PROMPT_DEF_INIT;
    p.name = MCP_STR("p");
    p.args = args;
    p.arg_count = 1;
    p.fn = h_text;
    CHECK(mcp_server_add_prompt(srv, &p) == MCP_OK);
    CHECK(mcp_server_set_completion(srv, h_text, NULL) == MCP_OK);
    CHECK(mcp_server_start(srv) == MCP_OK);
    return srv;
}

static void init(void)
{
    g_srv = make_server(false);
    g_sess = make_server(true);

    static const char ask[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"ask\","
        "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
        "\"io.modelcontextprotocol/clientCapabilities\":{\"elicitation\":{}}}}}";
    capture c;
    dispatch_checked(ask, sizeof ask - 1, &c);
    const char *s = strstr(c.last, "\"requestState\":\"");
    CHECK(s != NULL);
    s += strlen("\"requestState\":\"");
    size_t n = (size_t)(strchr(s, '"') - s);
    CHECK(n < sizeof g_state);
    memcpy(g_state, s, n);
    g_state[n] = '\0';
    free(c.last);
}

#define MAX_LINES 16

/* Runs the lines of msg on a fresh session and connection of g_sess. */
static void run_session(char *msg, size_t len, bool fixed_init)
{
    static const char init_msg[] =
        "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{\"elicitation\":{},"
        "\"sampling\":{},\"roots\":{}},\"clientInfo\":{\"name\":\"fuzz\",\"version\":\"1\"}}}";
    static const char initialized[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}";
    mcp_conn *conn = NULL;
    mcp_session *s = NULL;
    CHECK(mcp_conn_create(g_sess, &conn) == MCP_OK);
    CHECK(mcp_session_create(g_sess, &s) == MCP_OK);
    capture notes = {0};
    notes.notify_only = true;
    mcp_sink note_sink = {cap_send, NULL, &notes};
    mcp_session_set_sink(s, &note_sink);
    capture c[MAX_LINES + 2];
    size_t n = 0;
    if (fixed_init) {
        CHECK(dispatch_on(g_sess, s, conn, init_msg, sizeof init_msg - 1, &c[n++]) == MCP_OK);
        CHECK(mcp_session_is_active(s));
        CHECK(dispatch_on(g_sess, s, conn, initialized, sizeof initialized - 1, &c[n++]) == MCP_OK);
    }
    for (size_t off = 0; off <= len && n < MAX_LINES + 2;) {
        char *nl = memchr(msg + off, '\n', len - off);
        size_t end = nl != NULL ? (size_t)(nl - msg) : len;
        (void)dispatch_on(g_sess, s, conn, msg + off, end - off, &c[n++]);
        off = end + 1;
    }
    CHECK(mcp_server_notify_list_changed(g_sess, MCP_LIST_TOOLS | MCP_LIST_PROMPTS |
                                                     MCP_LIST_RESOURCES) == MCP_OK);
    CHECK(mcp_server_notify_resource_updated(g_sess, MCP_STR("x://fixed")) == MCP_OK);
    mcp_conn_end_subscriptions(conn);
    mcp_session_destroy(s);
    mcp_conn_destroy(conn);
    for (size_t i = 0; i < n; i++) {
        check_ended(&c[i]);
        free(c[i].last);
    }
    CHECK(notes.finals == 0);
    free(notes.last);
    CHECK(mcp_server_subscription_count(g_sess) == 0);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (g_srv == NULL) {
        init();
    }
    if (size > (1u << 20)) {
        return 0;
    }
    char mode = size != 0 ? (char)data[0] : '\0';
    if (mode == 'L' || mode == 'S') {
        data++;
        size--;
    }
    /* Expand "@STATE@" tokens. */
    static const char token[] = "@STATE@";
    const size_t tlen = sizeof token - 1;
    const size_t slen = strlen(g_state);
    size_t cap = size + 1;
    for (size_t i = 0; i + tlen <= size; i++) {
        if (memcmp(data + i, token, tlen) == 0) {
            cap += slen;
        }
    }
    char *msg = malloc(cap);
    CHECK(msg != NULL);
    size_t len = 0;
    for (size_t i = 0; i < size;) {
        if (i + tlen <= size && memcmp(data + i, token, tlen) == 0) {
            memcpy(msg + len, g_state, slen);
            len += slen;
            i += tlen;
        } else {
            msg[len++] = (char)data[i++];
        }
    }
    if (mode == 'L' || mode == 'S') {
        run_session(msg, len, mode == 'L');
    } else {
        capture c;
        dispatch_checked(msg, len, &c);
        free(c.last);
    }
    free(msg);
    return 0;
}
