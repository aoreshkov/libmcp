/* SPDX-License-Identifier: Apache-2.0 */
/* A small stdio server for the stdio client tests. */
#include <string.h>

#include "mcp/mcp.h"

static mcp_status echo(mcp_call *call, void *user)
{
    (void)user;
    mcp_str text = MCP_STR("");
    if (mcp_json_get_string(mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("text")), &text) !=
        MCP_OK) {
        text = MCP_STR("");
    }
    mcp_status st = mcp_call_progress(call, 1, 1, MCP_STR(""));
    return st == MCP_OK ? mcp_call_add_text(call, text) : st;
}

static mcp_status confirm(mcp_call *call, void *user)
{
    (void)user;
    if (mcp_call_input_response(call, MCP_STR("ok")) == NULL) {
        mcp_json_builder *b = mcp_call_builder(call);
        mcp_status st = mcp_call_request_elicitation(
            call, MCP_STR("ok"), MCP_STR("Sure?"),
            mcp_json_mut_parse(b, MCP_STR("{\"type\":\"object\",\"properties\":{}}")));
        return st == MCP_OK ? MCP_INPUT_REQUIRED : st;
    }
    return mcp_call_add_text(call, MCP_STR("confirmed"));
}

/* Deferred until "finish" runs: it reports whether the client cancelled it. */
static mcp_call *g_parked;

static mcp_status park(mcp_call *call, void *user)
{
    (void)user;
    g_parked = call;
    return MCP_PENDING;
}

static mcp_status finish(mcp_call *call, void *user)
{
    (void)user;
    bool cancelled = g_parked != NULL && mcp_call_is_cancelled(g_parked);
    if (g_parked != NULL) {
        mcp_call_complete(g_parked, MCP_OK);
        g_parked = NULL;
    }
    return mcp_call_add_text(call, cancelled ? MCP_STR("cancelled") : MCP_STR("not cancelled"));
}

int main(void)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("stdio-peer");
    o.info.version = MCP_STR("1");
    mcp_server *srv = NULL;
    if (mcp_server_create(&o, &srv) != MCP_OK) {
        return 1;
    }
    static const struct {
        const char *name;
        mcp_handler_fn fn;
    } tools[] = {{"echo", echo}, {"confirm", confirm}, {"park", park}, {"finish", finish}};
    mcp_status st = MCP_OK;
    for (size_t i = 0; st == MCP_OK && i < sizeof tools / sizeof tools[0]; i++) {
        mcp_tool_def t = MCP_TOOL_DEF_INIT;
        t.name = mcp_str_from_cstr(tools[i].name);
        t.fn = tools[i].fn;
        st = mcp_server_add_tool(srv, &t);
    }
    if (st == MCP_OK) {
        st = mcp_server_start(srv);
    }
    if (st == MCP_OK) {
        st = mcp_stdio_serve(srv, NULL);
    }
    mcp_server_destroy(srv);
    return st == MCP_OK ? 0 : 1;
}
