/* SPDX-License-Identifier: Apache-2.0 */
/*
 * A small MCP server over stdio showing every server feature of libkamak:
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
#define KAMAK_NO_DEPRECATION_WARNINGS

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

#include "kamak/kamak.h"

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
static kamak_status formatted(kamak_call *call, const char *buf, size_t cap, int n, kamak_str *out)
{
    bool cut = n < 0 || (size_t)n >= cap;
    *out = (kamak_str){buf, cut ? 0 : (size_t)n};
    return cut ? kamak_call_fail(call, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Input too long"), NULL)
               : KAMAK_OK;
}

static kamak_status tool_echo(kamak_call *call, void *user)
{
    (void)user;
    kamak_str text = KAMAK_STR("");
    const kamak_json *v = kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("text"));
    if (v == NULL || kamak_json_get_string(v, &text) != KAMAK_OK) {
        /* A tool execution error: reported to the model, which can fix the call. */
        if (kamak_call_add_text(call, KAMAK_STR("missing string argument 'text'")) != KAMAK_OK) {
            return KAMAK_ERR_NO_MEMORY;
        }
        return kamak_call_set_tool_error(call, true);
    }
    return kamak_call_add_text(call, text);
}

static kamak_status tool_add(kamak_call *call, void *user)
{
    (void)user;
    int64_t a = 0;
    int64_t b = 0;
    const kamak_json *args = kamak_call_arguments(call);
    if (kamak_json_get_int64(kamak_json_obj_get(args, KAMAK_STR("a")), &a) != KAMAK_OK ||
        kamak_json_get_int64(kamak_json_obj_get(args, KAMAK_STR("b")), &b) != KAMAK_OK) {
        if (kamak_call_add_text(call, KAMAK_STR("a and b must be integers")) != KAMAK_OK) {
            return KAMAK_ERR_NO_MEMORY;
        }
        return kamak_call_set_tool_error(call, true);
    }
    kamak_json_builder *jb = kamak_call_builder(call);
    kamak_json_mut *out = kamak_json_mut_object(jb);
    if (kamak_json_mut_obj_put(jb, out, KAMAK_STR("sum"), kamak_json_mut_int64(jb, a + b)) !=
        KAMAK_OK) {
        return KAMAK_ERR_NO_MEMORY;
    }
    return kamak_call_set_structured(call, out); /* the engine adds the text fallback */
}

/* Multi round-trip request: asks the user to confirm before "booking". */
static kamak_status tool_book(kamak_call *call, void *user)
{
    (void)user;
    const kamak_json *answer = kamak_call_input_response(call, KAMAK_STR("confirm"));
    if (answer == NULL) {
        kamak_json_builder *jb = kamak_call_builder(call);
        kamak_json_mut *schema = kamak_json_mut_parse(
            jb, KAMAK_STR("{\"type\":\"object\",\"properties\":{\"ok\":{\"type\":\"boolean\"}},"
                          "\"required\":[\"ok\"]}"));
        kamak_status st = kamak_call_request_elicitation(call, KAMAK_STR("confirm"),
                                                         KAMAK_STR("Book the flight?"), schema);
        if (st != KAMAK_OK) {
            return st; /* KAMAK_ERR_UNSUPPORTED becomes a -32021 error */
        }
        static const char quote[] = "quote:EUR 120";
        st = kamak_call_set_state(call, quote, sizeof quote - 1);
        return st != KAMAK_OK ? st : KAMAK_INPUT_REQUIRED;
    }
    const void *state = NULL;
    size_t state_len = 0;
    kamak_str action = KAMAK_STR("");
    if (!kamak_call_state(call, &state, &state_len) ||
        kamak_json_get_string(kamak_json_obj_get(answer, KAMAK_STR("action")), &action) !=
            KAMAK_OK) {
        return kamak_call_fail(call, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("missing confirmation"),
                               NULL);
    }
    if (!kamak_str_eq(action, KAMAK_STR("accept"))) {
        return kamak_call_add_text(call, KAMAK_STR("Booking cancelled."));
    }
    char text[96];
    int n = snprintf(text, sizeof text, "Booked (%.*s).", (int)state_len, (const char *)state);
    kamak_str out;
    kamak_status st = formatted(call, text, sizeof text, n, &out);
    return st != KAMAK_OK ? st : kamak_call_add_text(call, out);
}

static kamak_status tool_slow(kamak_call *call, void *user)
{
    (void)user;
    for (int i = 1; i <= 3; i++) {
        if (kamak_call_is_cancelled(call)) {
            return KAMAK_OK; /* the response is dropped anyway */
        }
        work_ms(20);
        if (kamak_call_progress(call, i, 3, KAMAK_STR("working")) != KAMAK_OK ||
            kamak_call_log_text(call, KAMAK_LOG_INFO, KAMAK_STR("slow"), KAMAK_STR("step done")) !=
                KAMAK_OK) {
            return KAMAK_ERR_INTERNAL;
        }
    }
    work_ms(20); /* finishing up */
    return kamak_call_add_text(call, KAMAK_STR("done"));
}

static kamak_status resource_info(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_resource_text(call, kamak_call_name(call), KAMAK_STR("text/plain"),
                                        KAMAK_STR("libkamak example server"));
}

static kamak_status resource_greeting(kamak_call *call, void *user)
{
    (void)user;
    kamak_str name;
    kamak_status st = kamak_call_uri_var(call, KAMAK_STR("name"), &name);
    if (st != KAMAK_OK) {
        return st;
    }
    char text[256];
    int n = snprintf(text, sizeof text, "Hello, %.*s!", (int)name.len, name.ptr);
    kamak_str out;
    st = formatted(call, text, sizeof text, n, &out);
    return st != KAMAK_OK ? st
                          : kamak_call_add_resource_text(call, kamak_call_name(call),
                                                         KAMAK_STR("text/plain"), out);
}

static kamak_status prompt_greet(kamak_call *call, void *user)
{
    (void)user;
    kamak_str name = KAMAK_STR("");
    if (kamak_json_get_string(kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("name")),
                              &name) != KAMAK_OK) {
        return KAMAK_ERR_INTERNAL; /* the engine already checked that it is present */
    }
    char text[256];
    int n = snprintf(text, sizeof text, "Write a warm greeting for %.*s.", (int)name.len, name.ptr);
    kamak_str out;
    kamak_status st = formatted(call, text, sizeof text, n, &out);
    if (st == KAMAK_OK) {
        st = kamak_call_set_description(call, KAMAK_STR("A greeting prompt"));
    }
    return st != KAMAK_OK ? st : kamak_call_add_message_text(call, KAMAK_ROLE_USER, out);
}

static kamak_status complete(kamak_call *call, void *user)
{
    (void)user;
    static const char *const names[] = {"Ada", "Alan", "Grace", "Linus"};
    kamak_str arg;
    kamak_str prefix;
    kamak_call_completion_argument(call, &arg, &prefix);
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        kamak_str n = kamak_str_from_cstr(names[i]);
        if (prefix.len <= n.len && memcmp(n.ptr, prefix.ptr, prefix.len) == 0) {
            kamak_status st = kamak_call_add_completion(call, n);
            if (st != KAMAK_OK) {
                return st;
            }
        }
    }
    return KAMAK_OK;
}

static kamak_status setup(kamak_server *srv)
{
    kamak_tool_def echo = KAMAK_TOOL_DEF_INIT;
    echo.name = KAMAK_STR("echo");
    echo.description = KAMAK_STR("Echoes the given text");
    echo.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"text\":{\"type\":"
                                  "\"string\"}},\"required\":[\"text\"]}");
    echo.annotations.read_only = KAMAK_HINT_TRUE;
    echo.fn = tool_echo;
    kamak_status st = kamak_server_add_tool(srv, &echo);

    kamak_tool_def add = KAMAK_TOOL_DEF_INIT;
    add.name = KAMAK_STR("add");
    add.title = KAMAK_STR("Add two integers");
    add.input_schema =
        KAMAK_STR("{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"integer\"},"
                  "\"b\":{\"type\":\"integer\"}},\"required\":[\"a\",\"b\"]}");
    add.output_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"sum\":{\"type\":"
                                  "\"integer\"}},\"required\":[\"sum\"]}");
    add.fn = tool_add;
    if (st == KAMAK_OK) {
        st = kamak_server_add_tool(srv, &add);
    }

    kamak_tool_def book = KAMAK_TOOL_DEF_INIT;
    book.name = KAMAK_STR("book_flight");
    book.description = KAMAK_STR("Books a flight after asking the user to confirm");
    book.fn = tool_book;
    if (st == KAMAK_OK) {
        st = kamak_server_add_tool(srv, &book);
    }

    kamak_tool_def slow = KAMAK_TOOL_DEF_INIT;
    slow.name = KAMAK_STR("slow");
    slow.description = KAMAK_STR("Reports progress and log messages");
    slow.fn = tool_slow;
    if (st == KAMAK_OK) {
        st = kamak_server_add_tool(srv, &slow);
    }

    kamak_resource_def info = KAMAK_RESOURCE_DEF_INIT;
    info.uri = KAMAK_STR("info://server");
    info.name = KAMAK_STR("server-info");
    info.mime_type = KAMAK_STR("text/plain");
    info.fn = resource_info;
    if (st == KAMAK_OK) {
        st = kamak_server_add_resource(srv, &info);
    }

    kamak_resource_template_def greeting = KAMAK_RESOURCE_TEMPLATE_DEF_INIT;
    greeting.uri_template = KAMAK_STR("greeting://{name}");
    greeting.name = KAMAK_STR("greeting");
    greeting.mime_type = KAMAK_STR("text/plain");
    greeting.fn = resource_greeting;
    if (st == KAMAK_OK) {
        st = kamak_server_add_resource_template(srv, &greeting);
    }

    static const kamak_prompt_arg greet_args[] = {
        {KAMAK_STR_INIT("name"), KAMAK_STR_INIT("Name"), KAMAK_STR_INIT("Who to greet"), true}};
    kamak_prompt_def greet = KAMAK_PROMPT_DEF_INIT;
    greet.name = KAMAK_STR("greet");
    greet.description = KAMAK_STR("Greets someone");
    greet.args = greet_args;
    greet.arg_count = 1;
    greet.fn = prompt_greet;
    if (st == KAMAK_OK) {
        st = kamak_server_add_prompt(srv, &greet);
    }
    if (st == KAMAK_OK) {
        st = kamak_server_set_completion(srv, complete, NULL);
    }
    return st;
}

int main(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("hello-stdio-server");
    o.info.version = KAMAK_STR("0.1.0");
    o.instructions = KAMAK_STR("Example server for libkamak.");
    o.logging = true;

    kamak_server *srv = NULL;
    kamak_status st = kamak_server_create(&o, &srv);
    if (st == KAMAK_OK) {
        st = setup(srv);
    }
    if (st == KAMAK_OK) {
        st = kamak_server_start(srv);
    }
    if (st == KAMAK_OK) {
        st = kamak_stdio_serve(srv, NULL);
    }
    kamak_server_destroy(srv);
    if (st != KAMAK_OK) {
        fprintf(stderr, "hello_stdio_server: %s\n", kamak_status_str(st));
        return 1;
    }
    return 0;
}
