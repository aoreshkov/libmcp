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

#include "kamak/kamak.h"

/* Prints a JSON value on one line. */
static void print_json(const char *label, const kamak_json *v)
{
    char *text = NULL;
    size_t len = 0;
    if (v != NULL && kamak_json_write(v, NULL, &text, &len) == KAMAK_OK) {
        printf("%s: %.*s\n", label, (int)len, text);
        kamak_free(NULL, text);
    } else {
        printf("%s: (none)\n", label);
    }
}

/*
 * Waits for a request, prints its result or error, and frees it. Real
 * applications can instead set an `on_done` callback and keep calling
 * kamak_client_poll() from their own loop.
 */
static kamak_status finish(const char *label, kamak_client_request *rq)
{
    kamak_status st = kamak_client_wait(rq);
    if (st == KAMAK_OK) {
        print_json(label, kamak_client_request_result(rq));
    } else if (st == KAMAK_ERR_RPC) {
        print_json(label, kamak_client_request_error(rq)); /* a JSON-RPC error from the server */
    } else {
        printf("%s: %s\n", label, kamak_status_str(st));
    }
    kamak_client_request_free(rq);
    return st == KAMAK_ERR_RPC ? KAMAK_OK : st;
}

/*
 * Answers `elicitation/create`, here without asking anyone. A real client
 * shows the message and a form built from `requestedSchema` to the user, and
 * may answer later with kamak_client_input_respond() after returning
 * KAMAK_PENDING.
 */
static kamak_status on_elicit(kamak_client_input *input, void *user)
{
    (void)user;
    kamak_str message = KAMAK_STR("");
    if (kamak_json_get_string(
            kamak_json_obj_get(kamak_client_input_params(input), KAMAK_STR("message")), &message) ==
        KAMAK_OK) {
        printf("server asks: %.*s -> accepting\n", (int)message.len, message.ptr);
    }
    return kamak_client_input_respond(
        input, KAMAK_STR("{\"action\":\"accept\",\"content\":{\"ok\":true}}"));
}

static void on_progress(kamak_client_request *request, double progress, double total,
                        kamak_str message, void *user)
{
    (void)request;
    (void)user;
    printf("progress: %g/%g %.*s\n", progress, total, (int)message.len, message.ptr);
}

static kamak_status run(kamak_client *c)
{
    kamak_client_request *rq = NULL;
    kamak_status st = kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq);
    if (st == KAMAK_OK) {
        st = finish("tools/list", rq);
    }
    if (st == KAMAK_OK) {
        st = kamak_client_call_tool(c, KAMAK_STR("add"), KAMAK_STR("{\"a\":2,\"b\":3}"), NULL, &rq);
    }
    if (st == KAMAK_OK) {
        st = finish("add", rq);
    }
    /* The server needs a confirmation: on_elicit answers, then the call is retried. */
    if (st == KAMAK_OK) {
        st = kamak_client_call_tool(c, KAMAK_STR("book_flight"), KAMAK_STR(""), NULL, &rq);
    }
    if (st == KAMAK_OK) {
        st = finish("book_flight", rq);
    }
    if (st == KAMAK_OK) {
        kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
        o.on_progress = on_progress; /* asks the server for progress notifications */
        st = kamak_client_call_tool(c, KAMAK_STR("slow"), KAMAK_STR(""), &o, &rq);
    }
    if (st == KAMAK_OK) {
        st = finish("slow", rq);
    }
    if (st == KAMAK_OK) {
        st = kamak_client_read_resource(c, KAMAK_STR("greeting://World"), NULL, &rq);
    }
    if (st == KAMAK_OK) {
        st = finish("resources/read", rq);
    }
    if (st == KAMAK_OK) {
        st = kamak_client_get_prompt(c, KAMAK_STR("greet"), KAMAK_STR("{\"name\":\"Ada\"}"), NULL,
                                     &rq);
    }
    if (st == KAMAK_OK) {
        st = finish("prompts/get", rq);
    }
    if (st == KAMAK_OK) {
        st = kamak_client_complete(c, true, KAMAK_STR("greet"), KAMAK_STR("name"), KAMAK_STR("A"),
                                   KAMAK_STR(""), NULL, &rq);
    }
    if (st == KAMAK_OK) {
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
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = (const char *const *)(argv + 1); /* NULL-terminated, like argv itself */
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    kamak_status st = kamak_stdio_client_transport_create(&so, &tr);
    if (st != KAMAK_OK) {
        fprintf(stderr, "cannot launch %s: %s\n", argv[1], kamak_status_str(st));
        return 1;
    }

    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-client-example");
    o.info.version = KAMAK_STR("0.1.0");
    o.on_elicit = on_elicit;      /* declares the elicitation capability */
    o.request_timeout_ms = 30000; /* applies to each request */
    kamak_client *c = NULL;
    st = kamak_client_create(&o, &tr, &c); /* owns the transport from here, even on failure */
    if (st == KAMAK_OK) {
        st = run(c);
        kamak_str v = kamak_client_protocol_version(c);
        printf("protocol version: %.*s\n", (int)v.len, v.ptr);
    }
    kamak_client_destroy(c); /* closes the server's stdin and waits for it to exit */
    if (st != KAMAK_OK) {
        fprintf(stderr, "stdio_client: %s\n", kamak_status_str(st));
        return 1;
    }
    return 0;
}
