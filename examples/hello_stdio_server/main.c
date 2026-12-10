/* SPDX-License-Identifier: Apache-2.0 */
/*
 * A small MCP server over stdio showing every server feature of libmcp:
 * tools (text, structured output, tool errors, multi round-trip elicitation,
 * progress, logging), a resource, a resource template, a prompt and
 * completions.
 *
 *   echo '<json-rpc request>' | ./hello_stdio_server
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L /* nanosleep */
#endif
/*
 * Logging is a deprecated protocol feature (log to stderr or use OpenTelemetry
 * in new servers). This example keeps it because the wire tests check the
 * messages it sends; the define silences the deprecation warnings.
 */
#define MCP_NO_DEPRECATION_WARNINGS

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <time.h>
#endif

#include "mcp/mcp.h"

/* Stands in for real work. */
static void work_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

/* snprintf returns the length the whole text needs, which is past the end of
   the buffer when the text was cut. Never send that many bytes: refuse a cut
   text instead, so neither stack memory nor a split character reaches the
   client. */
static mcp_status formatted(mcp_call *call, const char *buf, size_t cap, int n, mcp_str *out)
{
    bool cut = n < 0 || (size_t)n >= cap;
    *out = (mcp_str){buf, cut ? 0 : (size_t)n};
    return cut ? mcp_call_fail(call, MCP_RPC_INVALID_PARAMS, MCP_STR("Input too long"), NULL)
               : MCP_OK;
}

static mcp_status tool_echo(mcp_call *call, void *user)
{
    (void)user;
    mcp_str text = MCP_STR("");
    const mcp_json *v = mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("text"));
    if (v == NULL || mcp_json_get_string(v, &text) != MCP_OK) {
        /* A tool execution error: reported to the model, which can fix the call. */
        if (mcp_call_add_text(call, MCP_STR("missing string argument 'text'")) != MCP_OK) {
            return MCP_ERR_NO_MEMORY;
        }
        return mcp_call_set_tool_error(call, true);
    }
    return mcp_call_add_text(call, text);
}

static mcp_status tool_add(mcp_call *call, void *user)
{
    (void)user;
    int64_t a = 0;
    int64_t b = 0;
    const mcp_json *args = mcp_call_arguments(call);
    if (mcp_json_get_int64(mcp_json_obj_get(args, MCP_STR("a")), &a) != MCP_OK ||
        mcp_json_get_int64(mcp_json_obj_get(args, MCP_STR("b")), &b) != MCP_OK) {
        if (mcp_call_add_text(call, MCP_STR("a and b must be integers")) != MCP_OK) {
            return MCP_ERR_NO_MEMORY;
        }
        return mcp_call_set_tool_error(call, true);
    }
    mcp_json_builder *jb = mcp_call_builder(call);
    mcp_json_mut *out = mcp_json_mut_object(jb);
    if (mcp_json_mut_obj_put(jb, out, MCP_STR("sum"), mcp_json_mut_int64(jb, a + b)) != MCP_OK) {
        return MCP_ERR_NO_MEMORY;
    }
    return mcp_call_set_structured(call, out); /* the engine adds the text fallback */
}

/* Multi round-trip request: asks the user to confirm before "booking". */
static mcp_status tool_book(mcp_call *call, void *user)
{
    (void)user;
    const mcp_json *answer = mcp_call_input_response(call, MCP_STR("confirm"));
    if (answer == NULL) {
        mcp_json_builder *jb = mcp_call_builder(call);
        mcp_json_mut *schema = mcp_json_mut_parse(
            jb, MCP_STR("{\"type\":\"object\",\"properties\":{\"ok\":{\"type\":\"boolean\"}},"
                        "\"required\":[\"ok\"]}"));
        mcp_status st = mcp_call_request_elicitation(call, MCP_STR("confirm"),
                                                     MCP_STR("Book the flight?"), schema);
        if (st != MCP_OK) {
            return st; /* MCP_ERR_UNSUPPORTED becomes a -32021 error */
        }
        static const char quote[] = "quote:EUR 120";
        st = mcp_call_set_state(call, quote, sizeof quote - 1);
        return st != MCP_OK ? st : MCP_INPUT_REQUIRED;
    }
    const void *state = NULL;
    size_t state_len = 0;
    mcp_str action = MCP_STR("");
    if (!mcp_call_state(call, &state, &state_len) ||
        mcp_json_get_string(mcp_json_obj_get(answer, MCP_STR("action")), &action) != MCP_OK) {
        return mcp_call_fail(call, MCP_RPC_INVALID_PARAMS, MCP_STR("missing confirmation"), NULL);
    }
    if (!mcp_str_eq(action, MCP_STR("accept"))) {
        return mcp_call_add_text(call, MCP_STR("Booking cancelled."));
    }
    char text[96];
    int n = snprintf(text, sizeof text, "Booked (%.*s).", (int)state_len, (const char *)state);
    mcp_str out;
    mcp_status st = formatted(call, text, sizeof text, n, &out);
    return st != MCP_OK ? st : mcp_call_add_text(call, out);
}

static mcp_status tool_slow(mcp_call *call, void *user)
{
    (void)user;
    for (int i = 1; i <= 3; i++) {
        if (mcp_call_is_cancelled(call)) {
            return MCP_OK; /* the response is dropped anyway */
        }
        work_ms(20);
        if (mcp_call_progress(call, i, 3, MCP_STR("working")) != MCP_OK ||
            mcp_call_log_text(call, MCP_LOG_INFO, MCP_STR("slow"), MCP_STR("step done")) !=
                MCP_OK) {
            return MCP_ERR_INTERNAL;
        }
    }
    work_ms(20); /* finishing up */
    return mcp_call_add_text(call, MCP_STR("done"));
}

static mcp_status resource_info(mcp_call *call, void *user)
{
    (void)user;
    return mcp_call_add_resource_text(call, mcp_call_name(call), MCP_STR("text/plain"),
                                      MCP_STR("libmcp example server"));
}

static mcp_status resource_greeting(mcp_call *call, void *user)
{
    (void)user;
    mcp_str name;
    mcp_status st = mcp_call_uri_var(call, MCP_STR("name"), &name);
    if (st != MCP_OK) {
        return st;
    }
    char text[256];
    int n = snprintf(text, sizeof text, "Hello, %.*s!", (int)name.len, name.ptr);
    mcp_str out;
    st = formatted(call, text, sizeof text, n, &out);
    return st != MCP_OK
               ? st
               : mcp_call_add_resource_text(call, mcp_call_name(call), MCP_STR("text/plain"), out);
}

static mcp_status prompt_greet(mcp_call *call, void *user)
{
    (void)user;
    mcp_str name = MCP_STR("");
    if (mcp_json_get_string(mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("name")), &name) !=
        MCP_OK) {
        return MCP_ERR_INTERNAL; /* the engine already checked that it is present */
    }
    char text[256];
    int n = snprintf(text, sizeof text, "Write a warm greeting for %.*s.", (int)name.len, name.ptr);
    mcp_str out;
    mcp_status st = formatted(call, text, sizeof text, n, &out);
    if (st == MCP_OK) {
        st = mcp_call_set_description(call, MCP_STR("A greeting prompt"));
    }
    return st != MCP_OK ? st : mcp_call_add_message_text(call, MCP_ROLE_USER, out);
}

static mcp_status complete(mcp_call *call, void *user)
{
    (void)user;
    static const char *const names[] = {"Ada", "Alan", "Grace", "Linus"};
    mcp_str arg;
    mcp_str prefix;
    mcp_call_completion_argument(call, &arg, &prefix);
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        mcp_str n = mcp_str_from_cstr(names[i]);
        if (prefix.len <= n.len && memcmp(n.ptr, prefix.ptr, prefix.len) == 0) {
            mcp_status st = mcp_call_add_completion(call, n);
            if (st != MCP_OK) {
                return st;
            }
        }
    }
    return MCP_OK;
}

static mcp_status setup(mcp_server *srv)
{
    mcp_tool_def echo = MCP_TOOL_DEF_INIT;
    echo.name = MCP_STR("echo");
    echo.description = MCP_STR("Echoes the given text");
    echo.input_schema = MCP_STR("{\"type\":\"object\",\"properties\":{\"text\":{\"type\":"
                                "\"string\"}},\"required\":[\"text\"]}");
    echo.annotations.read_only = MCP_HINT_TRUE;
    echo.fn = tool_echo;
    mcp_status st = mcp_server_add_tool(srv, &echo);

    mcp_tool_def add = MCP_TOOL_DEF_INIT;
    add.name = MCP_STR("add");
    add.title = MCP_STR("Add two integers");
    add.input_schema = MCP_STR("{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"integer\"},"
                               "\"b\":{\"type\":\"integer\"}},\"required\":[\"a\",\"b\"]}");
    add.output_schema = MCP_STR("{\"type\":\"object\",\"properties\":{\"sum\":{\"type\":"
                                "\"integer\"}},\"required\":[\"sum\"]}");
    add.fn = tool_add;
    if (st == MCP_OK) {
        st = mcp_server_add_tool(srv, &add);
    }

    mcp_tool_def book = MCP_TOOL_DEF_INIT;
    book.name = MCP_STR("book_flight");
    book.description = MCP_STR("Books a flight after asking the user to confirm");
    book.fn = tool_book;
    if (st == MCP_OK) {
        st = mcp_server_add_tool(srv, &book);
    }

    mcp_tool_def slow = MCP_TOOL_DEF_INIT;
    slow.name = MCP_STR("slow");
    slow.description = MCP_STR("Reports progress and log messages");
    slow.fn = tool_slow;
    if (st == MCP_OK) {
        st = mcp_server_add_tool(srv, &slow);
    }

    mcp_resource_def info = MCP_RESOURCE_DEF_INIT;
    info.uri = MCP_STR("info://server");
    info.name = MCP_STR("server-info");
    info.mime_type = MCP_STR("text/plain");
    info.fn = resource_info;
    if (st == MCP_OK) {
        st = mcp_server_add_resource(srv, &info);
    }

    mcp_resource_template_def greeting = MCP_RESOURCE_TEMPLATE_DEF_INIT;
    greeting.uri_template = MCP_STR("greeting://{name}");
    greeting.name = MCP_STR("greeting");
    greeting.mime_type = MCP_STR("text/plain");
    greeting.fn = resource_greeting;
    if (st == MCP_OK) {
        st = mcp_server_add_resource_template(srv, &greeting);
    }

    static const mcp_prompt_arg greet_args[] = {
        {MCP_STR_INIT("name"), MCP_STR_INIT("Name"), MCP_STR_INIT("Who to greet"), true}};
    mcp_prompt_def greet = MCP_PROMPT_DEF_INIT;
    greet.name = MCP_STR("greet");
    greet.description = MCP_STR("Greets someone");
    greet.args = greet_args;
    greet.arg_count = 1;
    greet.fn = prompt_greet;
    if (st == MCP_OK) {
        st = mcp_server_add_prompt(srv, &greet);
    }
    if (st == MCP_OK) {
        st = mcp_server_set_completion(srv, complete, NULL);
    }
    return st;
}

int main(void)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("hello-stdio-server");
    o.info.version = MCP_STR("0.1.0");
    o.instructions = MCP_STR("Example server for libmcp.");
    o.logging = true;

    mcp_server *srv = NULL;
    mcp_status st = mcp_server_create(&o, &srv);
    if (st == MCP_OK) {
        st = setup(srv);
    }
    if (st == MCP_OK) {
        st = mcp_server_start(srv);
    }
    if (st == MCP_OK) {
        st = mcp_stdio_serve(srv, NULL);
    }
    mcp_server_destroy(srv);
    if (st != MCP_OK) {
        fprintf(stderr, "hello_stdio_server: %s\n", mcp_status_str(st));
        return 1;
    }
    return 0;
}
