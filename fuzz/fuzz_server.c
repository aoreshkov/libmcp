/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Feeds one inbound message to a server with every feature registered.
 * Invariants:
 *   - mcp_server_dispatch returns MCP_OK and calls done() exactly once,
 *   - at most one message is final, and it is the last one,
 *   - every emitted message is valid JSON without a raw newline and is a
 *     JSON-RPC response or notification.
 * The literal "@STATE@" in the input is replaced with a requestState sealed
 * by the server, so the fuzzer reaches the state-opening paths with genuine
 * ciphertexts (and mutated surroundings).
 */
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
    size_t sent;
    size_t done;
    size_t finals;
    bool final_last;
    char *last;
} capture;

static mcp_status cap_send(void *ctx, mcp_str message, unsigned flags)
{
    capture *c = ctx;
    CHECK(c->done == 0);
    CHECK(memchr(message.ptr, '\n', message.len) == NULL);
    mcp_json_doc *doc = NULL;
    CHECK(mcp_json_parse(message.ptr, message.len, NULL, NULL, &doc, NULL) == MCP_OK);
    const mcp_json *root = mcp_json_doc_root(doc);
    CHECK(mcp_json_type_of(root) == MCP_JSON_OBJECT);
    bool is_response = mcp_json_obj_get(root, MCP_STR("result")) != NULL ||
                       mcp_json_obj_get(root, MCP_STR("error")) != NULL;
    CHECK(is_response || mcp_json_obj_get(root, MCP_STR("method")) != NULL);
    CHECK(is_response == ((flags & MCP_SINK_FINAL) != 0));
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

static mcp_server *g_srv;
static char g_state[1024];

static void dispatch_checked(const char *msg, size_t len, capture *c)
{
    memset(c, 0, sizeof *c);
    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = (mcp_str){msg, len};
    in.principal = MCP_STR("fuzzer");
    mcp_sink sink = {cap_send, cap_done, c};
    CHECK(mcp_server_dispatch(g_srv, &in, &sink) == MCP_OK);
    CHECK(c->done == 1);
    CHECK(c->finals <= 1);
    CHECK(c->sent == 0 || c->finals == 0 || c->final_last);
}

static void init(void)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("fuzz");
    o.info.version = MCP_STR("1");
    o.logging = true;
    o.page_size = 1;
    o.random_fn = fixed_random;
    o.now_ms_fn = fixed_now;
    CHECK(mcp_server_create(&o, &g_srv) == MCP_OK);
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("echo");
    t.input_schema = MCP_STR("{\"type\":\"object\",\"required\":[\"text\"]}");
    t.fn = h_text;
    CHECK(mcp_server_add_tool(g_srv, &t) == MCP_OK);
    t.name = MCP_STR("ask");
    t.input_schema = MCP_STR("");
    t.fn = h_ask;
    CHECK(mcp_server_add_tool(g_srv, &t) == MCP_OK);
    mcp_resource_def r = MCP_RESOURCE_DEF_INIT;
    r.uri = MCP_STR("x://fixed");
    r.name = MCP_STR("fixed");
    r.fn = h_text;
    CHECK(mcp_server_add_resource(g_srv, &r) == MCP_OK);
    mcp_resource_template_def rt = MCP_RESOURCE_TEMPLATE_DEF_INIT;
    rt.uri_template = MCP_STR("x://t/{name}{?q,r}");
    rt.name = MCP_STR("tmpl");
    rt.fn = h_text;
    CHECK(mcp_server_add_resource_template(g_srv, &rt) == MCP_OK);
    static const mcp_prompt_arg args[] = {{MCP_STR_INIT("a"), {NULL, 0}, {NULL, 0}, true}};
    mcp_prompt_def p = MCP_PROMPT_DEF_INIT;
    p.name = MCP_STR("p");
    p.args = args;
    p.arg_count = 1;
    p.fn = h_text;
    CHECK(mcp_server_add_prompt(g_srv, &p) == MCP_OK);
    CHECK(mcp_server_set_completion(g_srv, h_text, NULL) == MCP_OK);
    CHECK(mcp_server_start(g_srv) == MCP_OK);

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

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (g_srv == NULL) {
        init();
    }
    if (size > (1u << 20)) {
        return 0;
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
    capture c;
    dispatch_checked(msg, len, &c);
    free(c.last);
    free(msg);
    return 0;
}
