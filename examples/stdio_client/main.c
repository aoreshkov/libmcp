/* SPDX-License-Identifier: Apache-2.0 */
/*
 * An MCP client that launches a server over stdio and uses each of its
 * features: it lists and calls tools (with progress, and answering an
 * elicitation), reads a resource template, gets a prompt and asks for
 * completions.
 *
 *   ./stdio_client ./hello_stdio_server
 *   ./stdio_client node server.js --flag
 *
 * The client works the same way over Streamable HTTP: only the transport
 * changes (see examples/http_client).
 */
#include <stdio.h>
#include <stdlib.h>

#include "mcp/mcp.h"

/* Prints a JSON value on one line. */
static void print_json(const char *label, const mcp_json *v)
{
    char *text = NULL;
    size_t len = 0;
    if (v != NULL && mcp_json_write(v, NULL, &text, &len) == MCP_OK) {
        printf("%s: %.*s\n", label, (int)len, text);
        mcp_free(NULL, text);
    } else {
        printf("%s: (none)\n", label);
    }
}

/*
 * Waits for a request, prints its result or error, and frees it. Real
 * applications can instead set an `on_done` callback and keep calling
 * mcp_client_poll() from their own loop.
 */
static mcp_status finish(const char *label, mcp_client_request *rq)
{
    mcp_status st = mcp_client_wait(rq);
    if (st == MCP_OK) {
        print_json(label, mcp_client_request_result(rq));
    } else if (st == MCP_ERR_RPC) {
        print_json(label, mcp_client_request_error(rq)); /* a JSON-RPC error from the server */
    } else {
        printf("%s: %s\n", label, mcp_status_str(st));
    }
    mcp_client_request_free(rq);
    return st == MCP_ERR_RPC ? MCP_OK : st;
}

/*
 * Answers `elicitation/create`, here without asking anyone. A real client
 * shows the message and a form built from `requestedSchema` to the user, and
 * may answer later with mcp_client_input_respond() after returning
 * MCP_PENDING.
 */
static mcp_status on_elicit(mcp_client_input *input, void *user)
{
    (void)user;
    mcp_str message = MCP_STR("");
    if (mcp_json_get_string(mcp_json_obj_get(mcp_client_input_params(input), MCP_STR("message")),
                            &message) == MCP_OK) {
        printf("server asks: %.*s -> accepting\n", (int)message.len, message.ptr);
    }
    return mcp_client_input_respond(input,
                                    MCP_STR("{\"action\":\"accept\",\"content\":{\"ok\":true}}"));
}

static void on_progress(mcp_client_request *request, double progress, double total, mcp_str message,
                        void *user)
{
    (void)request;
    (void)user;
    printf("progress: %g/%g %.*s\n", progress, total, (int)message.len, message.ptr);
}

static mcp_status run(mcp_client *c)
{
    mcp_client_request *rq = NULL;
    mcp_status st = mcp_client_list_tools(c, MCP_STR(""), NULL, &rq);
    if (st == MCP_OK) {
        st = finish("tools/list", rq);
    }
    if (st == MCP_OK) {
        st = mcp_client_call_tool(c, MCP_STR("add"), MCP_STR("{\"a\":2,\"b\":3}"), NULL, &rq);
    }
    if (st == MCP_OK) {
        st = finish("add", rq);
    }
    /* The server needs a confirmation: on_elicit answers, then the call is retried. */
    if (st == MCP_OK) {
        st = mcp_client_call_tool(c, MCP_STR("book_flight"), MCP_STR(""), NULL, &rq);
    }
    if (st == MCP_OK) {
        st = finish("book_flight", rq);
    }
    if (st == MCP_OK) {
        mcp_client_request_options o = MCP_CLIENT_REQUEST_OPTIONS_INIT;
        o.on_progress = on_progress; /* asks the server for progress notifications */
        st = mcp_client_call_tool(c, MCP_STR("slow"), MCP_STR(""), &o, &rq);
    }
    if (st == MCP_OK) {
        st = finish("slow", rq);
    }
    if (st == MCP_OK) {
        st = mcp_client_read_resource(c, MCP_STR("greeting://World"), NULL, &rq);
    }
    if (st == MCP_OK) {
        st = finish("resources/read", rq);
    }
    if (st == MCP_OK) {
        st = mcp_client_get_prompt(c, MCP_STR("greet"), MCP_STR("{\"name\":\"Ada\"}"), NULL, &rq);
    }
    if (st == MCP_OK) {
        st = finish("prompts/get", rq);
    }
    if (st == MCP_OK) {
        st = mcp_client_complete(c, true, MCP_STR("greet"), MCP_STR("name"), MCP_STR("A"),
                                 MCP_STR(""), NULL, &rq);
    }
    if (st == MCP_OK) {
        st = finish("completion/complete", rq);
    }
    return st;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <server command> [args...]\n", argv[0]);
        return 2;
    }
    mcp_stdio_client_options so = MCP_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = (const char *const *)(argv + 1); /* NULL-terminated, like argv itself */
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    mcp_status st = mcp_stdio_client_transport_create(&so, &tr);
    if (st != MCP_OK) {
        fprintf(stderr, "cannot launch %s: %s\n", argv[1], mcp_status_str(st));
        return 1;
    }

    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("stdio-client-example");
    o.info.version = MCP_STR("0.1.0");
    o.on_elicit = on_elicit;      /* declares the elicitation capability */
    o.request_timeout_ms = 30000; /* applies to each request */
    mcp_client *c = NULL;
    st = mcp_client_create(&o, &tr, &c); /* owns the transport from here, even on failure */
    if (st == MCP_OK) {
        st = run(c);
        mcp_str v = mcp_client_protocol_version(c);
        printf("protocol version: %.*s\n", (int)v.len, v.ptr);
    }
    mcp_client_destroy(c); /* closes the server's stdin and waits for it to exit */
    if (st != MCP_OK) {
        fprintf(stderr, "stdio_client: %s\n", mcp_status_str(st));
        return 1;
    }
    return 0;
}
