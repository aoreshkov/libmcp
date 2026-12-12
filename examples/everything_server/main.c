/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The conformance "everything" server: every fixture the MCP conformance
 * suite's server scenarios exercise, served over Streamable HTTP.
 *
 *   ./everything_server [--port 3001] [--host 127.0.0.1]
 *   npx @modelcontextprotocol/conformance server --url http://localhost:3001/mcp
 *
 * Also a tour of the server API: content blocks, embedded resources, tool
 * errors, progress, logging, multi round-trip requests with sealed state,
 * resource templates, prompts, completions and runtime list changes.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L /* nanosleep, sigaction */
#endif
/* The conformance fixtures include deprecated features (logging, sampling, roots). */
#define KAMAK_NO_DEPRECATION_WARNINGS

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <process.h> /* _beginthreadex */
#  include <windows.h>
#else
#  include <pthread.h>
#  include <time.h>
#endif

#include "kamak/http.h"
#include "kamak/kamak.h"

#define PNG_B64                                                                                    \
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJg" \
    "gg=="
#define WAV_B64 "UklGRiQAAABXQVZFZm10IBAAAAABAAEAQB8AAEAfAAABAAgAZGF0YQAAAAA="

static const unsigned char png_bytes[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48,
    0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00,
    0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41, 0x54, 0x78,
    0xda, 0x63, 0x64, 0xf8, 0xcf, 0x50, 0x0f, 0x00, 0x03, 0x86, 0x01, 0x80, 0x5a, 0x34,
    0x7d, 0x6b, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

#define TRY(expr)                                                                                  \
    do {                                                                                           \
        kamak_status st_ = (expr);                                                                 \
        if (st_ != KAMAK_OK) {                                                                     \
            return st_;                                                                            \
        }                                                                                          \
    } while (0)

static kamak_http_server *g_http;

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

static void sleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

/* A JSON content block or schema from text, through the call's builder. */
static kamak_json_mut *json(kamak_call *call, const char *text)
{
    return kamak_json_mut_parse(kamak_call_builder(call), kamak_str_from_cstr(text));
}

static kamak_status add_block(kamak_call *call, const char *block)
{
    kamak_json_mut *b = json(call, block);
    return b != NULL ? kamak_call_add_content(call, b) : KAMAK_ERR_NO_MEMORY;
}

static kamak_status add_message(kamak_call *call, const char *block)
{
    kamak_json_mut *b = json(call, block);
    return b != NULL ? kamak_call_add_message(call, KAMAK_ROLE_USER, b) : KAMAK_ERR_NO_MEMORY;
}

static kamak_status text(kamak_call *call, const char *s)
{
    return kamak_call_add_text(call, kamak_str_from_cstr(s));
}

/* Text made of up to four pieces: a, x, b, y. */
static kamak_status text4(kamak_call *call, const char *a, kamak_str x, const char *b, kamak_str y)
{
    char buf[512];
    int n = snprintf(buf, sizeof buf, "%s%.*s%s%.*s", a, (int)x.len, x.ptr, b, (int)y.len, y.ptr);
    kamak_str out;
    TRY(formatted(call, buf, sizeof buf, n, &out));
    return kamak_call_add_text(call, out);
}

/* ------------------------------------------------------------------------- */
/* Tools                                                                     */
/* ------------------------------------------------------------------------- */

static kamak_status t_simple_text(kamak_call *call, void *user)
{
    (void)user;
    return text(call, "This is a simple text response for testing.");
}

static kamak_status t_image(kamak_call *call, void *user)
{
    (void)user;
    return add_block(call,
                     "{\"type\":\"image\",\"data\":\"" PNG_B64 "\",\"mimeType\":\"image/png\"}");
}

static kamak_status t_audio(kamak_call *call, void *user)
{
    (void)user;
    return add_block(call,
                     "{\"type\":\"audio\",\"data\":\"" WAV_B64 "\",\"mimeType\":\"audio/wav\"}");
}

static kamak_status t_embedded_resource(kamak_call *call, void *user)
{
    (void)user;
    return add_block(call,
                     "{\"type\":\"resource\",\"resource\":{\"uri\":\"test://embedded-resource\","
                     "\"mimeType\":\"text/plain\",\"text\":\"This is an embedded resource "
                     "content.\"}}");
}

static kamak_status t_mixed(kamak_call *call, void *user)
{
    (void)user;
    TRY(text(call, "Multiple content types test:"));
    TRY(add_block(call,
                  "{\"type\":\"image\",\"data\":\"" PNG_B64 "\",\"mimeType\":\"image/png\"}"));
    return add_block(call, "{\"type\":\"resource\",\"resource\":{\"uri\":\"test://mixed-content-"
                           "resource\",\"mimeType\":\"application/json\",\"text\":"
                           "\"{\\\"test\\\":\\\"data\\\",\\\"value\\\":123}\"}}");
}

static kamak_status t_logging(kamak_call *call, void *user)
{
    (void)user;
    static const char *const steps[] = {"Tool execution started", "Tool processing data",
                                        "Tool execution completed"};
    for (size_t i = 0; i < 3; i++) {
        if (i != 0) {
            sleep_ms(50);
        }
        TRY(kamak_call_log_text(call, KAMAK_LOG_INFO, KAMAK_STR("everything"),
                                kamak_str_from_cstr(steps[i])));
    }
    return text(call, "Tool with logging executed successfully");
}

static kamak_status t_progress(kamak_call *call, void *user)
{
    (void)user;
    for (int i = 0; i <= 2; i++) {
        if (i != 0) {
            sleep_ms(50);
        }
        if (kamak_call_is_cancelled(call)) {
            return KAMAK_OK;
        }
        TRY(kamak_call_progress(call, i * 50.0, 100.0, KAMAK_STR("")));
    }
    return text(call, "Tool with progress executed successfully");
}

static kamak_status t_error(kamak_call *call, void *user)
{
    (void)user;
    TRY(text(call, "This tool intentionally returns an error for testing"));
    return kamak_call_set_tool_error(call, true);
}

static kamak_status t_missing_capability(kamak_call *call, void *user)
{
    (void)user;
    TRY(kamak_call_require(call, KAMAK_CLIENT_CAP_SAMPLING)); /* -32021 if not declared */
    return text(call, "Success");
}

static kamak_status t_streaming_elicitation(kamak_call *call, void *user)
{
    (void)user;
    TRY(kamak_call_progress(call, 50, 100, KAMAK_STR("")));
    return text(call, "Streaming complete");
}

static kamak_status t_logging_tool(kamak_call *call, void *user)
{
    (void)user;
    /* Sent only if the request asked for logs (_meta logLevel). */
    TRY(kamak_call_log_text(call, KAMAK_LOG_INFO, KAMAK_STR("everything"),
                            KAMAK_STR("Diagnostic trace logging activated")));
    return text(call, "Logging evaluated");
}

/* Adding or removing a tool or prompt announces list_changed on listen streams. */
static kamak_status t_dynamic(kamak_call *call, void *user)
{
    (void)user;
    return text(call, "dynamic");
}

static kamak_status t_trigger_tool_change(kamak_call *call, void *user)
{
    kamak_server *srv = user;
    if (kamak_server_remove_tool(srv, KAMAK_STR("test_dynamic_tool")) == KAMAK_ERR_NOT_FOUND) {
        kamak_tool_def d = KAMAK_TOOL_DEF_INIT;
        d.name = KAMAK_STR("test_dynamic_tool");
        d.description = KAMAK_STR("Appears and disappears with test_trigger_tool_change");
        d.fn = t_dynamic;
        TRY(kamak_server_add_tool(srv, &d));
    }
    return text(call, "Mutation triggered");
}

static kamak_status p_dynamic(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_message_text(call, KAMAK_ROLE_USER, KAMAK_STR("dynamic"));
}

static kamak_status t_trigger_prompt_change(kamak_call *call, void *user)
{
    kamak_server *srv = user;
    if (kamak_server_remove_prompt(srv, KAMAK_STR("test_dynamic_prompt")) == KAMAK_ERR_NOT_FOUND) {
        kamak_prompt_def d = KAMAK_PROMPT_DEF_INIT;
        d.name = KAMAK_STR("test_dynamic_prompt");
        d.description = KAMAK_STR("Appears and disappears with test_trigger_prompt_change");
        d.fn = p_dynamic;
        TRY(kamak_server_add_prompt(srv, &d));
    }
    return text(call, "Mutation triggered");
}

/* Its x-mcp-header parameters travel as Mcp-Param-* headers, checked by the engine. */
static kamak_status t_custom_headers(kamak_call *call, void *user)
{
    (void)user;
    kamak_str region = KAMAK_STR("");
    if (kamak_json_get_string(kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("region")),
                              &region) != KAMAK_OK) {
        region = KAMAK_STR("");
    }
    return text4(call, "region=", region, "", KAMAK_STR(""));
}

static kamak_status t_json_schema(kamak_call *call, void *user)
{
    (void)user;
    return text(call, "JSON Schema 2020-12 tool called");
}

/* ---- Multi round-trip requests ------------------------------------------ */

/* The string `field` of an accepted elicitation response, or false. */
static bool elicited(const kamak_json *resp, const char *field, kamak_str *out)
{
    kamak_str action;
    if (kamak_json_type_of(resp) != KAMAK_JSON_OBJECT ||
        kamak_json_get_string(kamak_json_obj_get(resp, KAMAK_STR("action")), &action) != KAMAK_OK ||
        !kamak_str_eq(action, KAMAK_STR("accept"))) {
        return false;
    }
    const kamak_json *v = kamak_json_obj_get(kamak_json_obj_get(resp, KAMAK_STR("content")),
                                             kamak_str_from_cstr(field));
    return kamak_json_get_string(v, out) == KAMAK_OK;
}

/* The text of a sampling response, or false. */
static bool sampled(const kamak_json *resp, kamak_str *out)
{
    const kamak_json *c = kamak_json_obj_get(resp, KAMAK_STR("content"));
    return kamak_json_get_string(kamak_json_obj_get(c, KAMAK_STR("text")), out) == KAMAK_OK;
}

/* The number of roots in a roots/list response, or -1. */
static long roots_count(const kamak_json *resp)
{
    const kamak_json *r = kamak_json_obj_get(resp, KAMAK_STR("roots"));
    return kamak_json_type_of(r) == KAMAK_JSON_ARRAY ? (long)kamak_json_size(r) : -1;
}

static kamak_status ask_text(kamak_call *call, const char *key, const char *message,
                             const char *field)
{
    char schema[160];
    (void)snprintf(schema, sizeof schema,
                   "{\"type\":\"object\",\"properties\":{\"%s\":{\"type\":\"string\"}},"
                   "\"required\":[\"%s\"]}",
                   field, field);
    return kamak_call_request_elicitation(call, kamak_str_from_cstr(key),
                                          kamak_str_from_cstr(message), json(call, schema));
}

static kamak_status ask_sampling(kamak_call *call, const char *key, const char *prompt,
                                 int max_tokens)
{
    char params[256];
    (void)snprintf(params, sizeof params,
                   "{\"messages\":[{\"role\":\"user\",\"content\":{\"type\":\"text\",\"text\":"
                   "\"%s\"}}],\"maxTokens\":%d}",
                   prompt, max_tokens);
    return kamak_call_request_input(call, kamak_str_from_cstr(key),
                                    KAMAK_STR("sampling/createMessage"), json(call, params));
}

static kamak_status ask_roots(kamak_call *call, const char *key)
{
    return kamak_call_request_input(call, kamak_str_from_cstr(key), KAMAK_STR("roots/list"),
                                    json(call, "{}"));
}

static bool state_is(const kamak_call *call, const char *expected)
{
    const void *data;
    size_t len;
    return kamak_call_state(call, &data, &len) && len == strlen(expected) &&
           memcmp(data, expected, len) == 0;
}

static kamak_status set_state(kamak_call *call, const char *s)
{
    return kamak_call_set_state(call, s, strlen(s));
}

/* ---- Tools of the 2025-11-25 suite --------------------------------------- */
/*
 * Written in multi round-trip style like the ones below: for a client of the
 * stateless revision the engine sends an InputRequiredResult; in a session it
 * sends real elicitation/create or sampling/createMessage requests instead.
 */

/* Text "<prefix>action=<action>, content=<content as JSON>". */
static kamak_status text_elicit_result(kamak_call *call, const char *prefix, const kamak_json *resp)
{
    kamak_str action = KAMAK_STR("unknown");
    if (kamak_json_get_string(kamak_json_obj_get(resp, KAMAK_STR("action")), &action) != KAMAK_OK) {
        action = KAMAK_STR("unknown");
    }
    char *content = NULL;
    size_t len = 0;
    const kamak_json *c = kamak_json_obj_get(resp, KAMAK_STR("content"));
    if (c != NULL && kamak_json_write(c, NULL, &content, &len) != KAMAK_OK) {
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak_status st =
        text4(call, prefix, action,
              ", content=", content != NULL ? (kamak_str){content, len} : KAMAK_STR("{}"));
    kamak_free(NULL, content);
    return st;
}

static kamak_status t_sampling(kamak_call *call, void *user)
{
    (void)user;
    const kamak_json *resp = kamak_call_input_response(call, KAMAK_STR("sample"));
    kamak_str reply;
    if (resp != NULL) {
        if (!sampled(resp, &reply)) {
            reply = KAMAK_STR("(no text)");
        }
        return text4(call, "LLM response: ", reply, "", KAMAK_STR(""));
    }
    kamak_str prompt;
    if (kamak_json_get_string(kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("prompt")),
                              &prompt) != KAMAK_OK) {
        return kamak_call_fail(call, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("prompt must be a string"),
                               NULL);
    }
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *content = kamak_json_mut_object(b);
    kamak_json_mut *message = kamak_json_mut_object(b);
    kamak_json_mut *messages = kamak_json_mut_array(b);
    kamak_json_mut *params = kamak_json_mut_object(b);
    TRY(kamak_json_mut_obj_put(b, content, KAMAK_STR("type"),
                               kamak_json_mut_string(b, KAMAK_STR("text"))));
    TRY(kamak_json_mut_obj_put(b, content, KAMAK_STR("text"), kamak_json_mut_string(b, prompt)));
    TRY(kamak_json_mut_obj_put(b, message, KAMAK_STR("role"),
                               kamak_json_mut_string(b, KAMAK_STR("user"))));
    TRY(kamak_json_mut_obj_put(b, message, KAMAK_STR("content"), content));
    TRY(kamak_json_mut_arr_push(b, messages, message));
    TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("messages"), messages));
    TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("maxTokens"), kamak_json_mut_int64(b, 100)));
    TRY(kamak_call_request_input(call, KAMAK_STR("sample"), KAMAK_STR("sampling/createMessage"),
                                 params));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status t_elicitation(kamak_call *call, void *user)
{
    (void)user;
    const kamak_json *resp = kamak_call_input_response(call, KAMAK_STR("info"));
    if (resp != NULL) {
        return text_elicit_result(call, "User response: action=", resp);
    }
    kamak_str message;
    if (kamak_json_get_string(kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("message")),
                              &message) != KAMAK_OK) {
        return kamak_call_fail(call, KAMAK_RPC_INVALID_PARAMS,
                               KAMAK_STR("message must be a string"), NULL);
    }
    TRY(kamak_call_request_elicitation(
        call, KAMAK_STR("info"), message,
        json(call, "{\"type\":\"object\",\"properties\":{"
                   "\"username\":{\"type\":\"string\",\"description\":\"User's response\"},"
                   "\"email\":{\"type\":\"string\",\"description\":\"User's email address\"}},"
                   "\"required\":[\"username\",\"email\"]}")));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status t_elicitation_defaults(kamak_call *call, void *user)
{
    (void)user;
    const kamak_json *resp = kamak_call_input_response(call, KAMAK_STR("defaults"));
    if (resp != NULL) {
        return text_elicit_result(call, "Elicitation completed: action=", resp);
    }
    TRY(kamak_call_request_elicitation(
        call, KAMAK_STR("defaults"), KAMAK_STR("Please review and update the form fields"),
        json(
            call,
            "{\"type\":\"object\",\"properties\":{"
            "\"name\":{\"type\":\"string\",\"description\":\"User name\",\"default\":\"John Doe\"},"
            "\"age\":{\"type\":\"integer\",\"description\":\"User age\",\"default\":30},"
            "\"score\":{\"type\":\"number\",\"description\":\"User score\",\"default\":95.5},"
            "\"status\":{\"type\":\"string\",\"description\":\"User status\","
            "\"enum\":[\"active\",\"inactive\",\"pending\"],\"default\":\"active\"},"
            "\"verified\":{\"type\":\"boolean\",\"description\":\"Verification status\","
            "\"default\":true}}}")));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status t_elicitation_enums(kamak_call *call, void *user)
{
    (void)user;
    const kamak_json *resp = kamak_call_input_response(call, KAMAK_STR("enums"));
    if (resp != NULL) {
        return text_elicit_result(call, "Elicitation completed: action=", resp);
    }
    TRY(kamak_call_request_elicitation(
        call, KAMAK_STR("enums"), KAMAK_STR("Please select options from the enum fields"),
        json(call, "{\"type\":\"object\",\"properties\":{"
                   "\"untitledSingle\":{\"type\":\"string\","
                   "\"enum\":[\"option1\",\"option2\",\"option3\"]},"
                   "\"titledSingle\":{\"type\":\"string\",\"oneOf\":["
                   "{\"const\":\"value1\",\"title\":\"First Option\"},"
                   "{\"const\":\"value2\",\"title\":\"Second Option\"},"
                   "{\"const\":\"value3\",\"title\":\"Third Option\"}]},"
                   "\"legacyEnum\":{\"type\":\"string\",\"enum\":[\"opt1\",\"opt2\",\"opt3\"],"
                   "\"enumNames\":[\"Option One\",\"Option Two\",\"Option Three\"]},"
                   "\"untitledMulti\":{\"type\":\"array\",\"items\":{\"type\":\"string\","
                   "\"enum\":[\"option1\",\"option2\",\"option3\"]}},"
                   "\"titledMulti\":{\"type\":\"array\",\"items\":{\"anyOf\":["
                   "{\"const\":\"value1\",\"title\":\"First Choice\"},"
                   "{\"const\":\"value2\",\"title\":\"Second Choice\"},"
                   "{\"const\":\"value3\",\"title\":\"Third Choice\"}]}}}}")));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status t_mrtr_elicitation(kamak_call *call, void *user)
{
    (void)user;
    kamak_str name;
    if (elicited(kamak_call_input_response(call, KAMAK_STR("user_name")), "name", &name)) {
        return text4(call, "Hello, ", name, "!", KAMAK_STR(""));
    }
    TRY(ask_text(call, "user_name", "What is your name?", "name"));
    return KAMAK_INPUT_REQUIRED; /* also when the response was missing or invalid */
}

static kamak_status t_mrtr_sampling(kamak_call *call, void *user)
{
    (void)user;
    kamak_str answer;
    if (sampled(kamak_call_input_response(call, KAMAK_STR("capital_question")), &answer)) {
        return text4(call, "Sampling result: ", answer, "", KAMAK_STR(""));
    }
    TRY(ask_sampling(call, "capital_question", "What is the capital of France?", 100));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status t_mrtr_roots(kamak_call *call, void *user)
{
    (void)user;
    long n = roots_count(kamak_call_input_response(call, KAMAK_STR("client_roots")));
    if (n >= 0) {
        char buf[64];
        int len = snprintf(buf, sizeof buf, "Found %ld root(s)", n);
        kamak_str out;
        TRY(formatted(call, buf, sizeof buf, len, &out));
        return kamak_call_add_text(call, out);
    }
    TRY(ask_roots(call, "client_roots"));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status ask_confirm(kamak_call *call)
{
    return kamak_call_request_elicitation(
        call, KAMAK_STR("confirm"), KAMAK_STR("Please confirm"),
        json(call, "{\"type\":\"object\",\"properties\":{\"ok\":{\"type\":\"boolean\"}},"
                   "\"required\":[\"ok\"]}"));
}

static bool confirmed(const kamak_call *call)
{
    const kamak_json *r = kamak_call_input_response(call, KAMAK_STR("confirm"));
    bool ok = false;
    return kamak_json_get_bool(
               kamak_json_obj_get(kamak_json_obj_get(r, KAMAK_STR("content")), KAMAK_STR("ok")),
               &ok) == KAMAK_OK &&
           ok;
}

static kamak_status t_mrtr_request_state(kamak_call *call, void *user)
{
    (void)user;
    if (state_is(call, "request-state") && confirmed(call)) {
        return text(call, "state-ok: requestState validated");
    }
    TRY(ask_confirm(call));
    TRY(set_state(call, "request-state"));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status t_mrtr_tampered(kamak_call *call, void *user)
{
    (void)user;
    /* The engine rejects altered state with -32602 before this runs. */
    if (state_is(call, "tamper-test") &&
        kamak_call_input_response(call, KAMAK_STR("confirm")) != NULL) {
        return text(call, "integrity-ok: state verified");
    }
    TRY(ask_confirm(call));
    TRY(set_state(call, "tamper-test"));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status t_mrtr_multiple(kamak_call *call, void *user)
{
    (void)user;
    kamak_str name;
    kamak_str greeting;
    long roots = roots_count(kamak_call_input_response(call, KAMAK_STR("client_roots")));
    if (state_is(call, "multiple-inputs") &&
        elicited(kamak_call_input_response(call, KAMAK_STR("user_name")), "name", &name) &&
        sampled(kamak_call_input_response(call, KAMAK_STR("greeting")), &greeting) && roots >= 0) {
        char buf[512];
        int n = snprintf(buf, sizeof buf, "Name: %.*s; Greeting: %.*s; Roots: %ld", (int)name.len,
                         name.ptr, (int)greeting.len, greeting.ptr, roots);
        kamak_str out;
        TRY(formatted(call, buf, sizeof buf, n, &out));
        return kamak_call_add_text(call, out);
    }
    TRY(ask_text(call, "user_name", "What is your name?", "name"));
    TRY(ask_sampling(call, "greeting", "Generate a greeting", 50));
    TRY(ask_roots(call, "client_roots"));
    TRY(set_state(call, "multiple-inputs"));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status t_mrtr_multi_round(kamak_call *call, void *user)
{
    (void)user;
    const void *data;
    size_t len;
    kamak_str value;
    if (kamak_call_state(call, &data, &len)) {
        kamak_str st = {data, len};
        if (kamak_str_eq(st, KAMAK_STR("round:1")) &&
            elicited(kamak_call_input_response(call, KAMAK_STR("step1")), "name", &value)) {
            char next[300];
            int n = snprintf(next, sizeof next, "round:2:%.*s", (int)value.len, value.ptr);
            kamak_str st_next;
            TRY(formatted(call, next, sizeof next, n, &st_next));
            TRY(ask_text(call, "step2", "Step 2: What is your favorite color?", "color"));
            TRY(kamak_call_set_state(call, st_next.ptr, st_next.len));
            return KAMAK_INPUT_REQUIRED;
        }
        if (st.len > 8 && memcmp(st.ptr, "round:2:", 8) == 0 &&
            elicited(kamak_call_input_response(call, KAMAK_STR("step2")), "color", &value)) {
            kamak_str name = {st.ptr + 8, st.len - 8};
            return text4(call, "Multi-round complete for ", name, " who likes ", value);
        }
    }
    TRY(ask_text(call, "step1", "Step 1: What is your name?", "name"));
    TRY(set_state(call, "round:1"));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status t_mrtr_capabilities(kamak_call *call, void *user)
{
    (void)user;
    /* Through the API, not params.inputResponses: in a legacy session the
       answers arrive as responses to real requests, not in the params. */
    bool elicited_ok = kamak_call_input_response(call, KAMAK_STR("elicit_input")) != NULL;
    bool sampled_ok = kamak_call_input_response(call, KAMAK_STR("sample_input")) != NULL;
    if (elicited_ok && sampled_ok) {
        return text(call, "capabilities-ok: received elicit_input,sample_input");
    }
    if (elicited_ok) {
        return text(call, "capabilities-ok: received elicit_input");
    }
    if (sampled_ok) {
        return text(call, "capabilities-ok: received sample_input");
    }
    bool any = false;
    /* Only ask for what the client declared. */
    if (kamak_call_client_has(call, KAMAK_CLIENT_CAP_ELICITATION_FORM)) {
        TRY(ask_text(call, "elicit_input", "Elicitation input", "value"));
        any = true;
    }
    if (kamak_call_client_has(call, KAMAK_CLIENT_CAP_SAMPLING)) {
        TRY(ask_sampling(call, "sample_input", "Sample request", 50));
        any = true;
    }
    if (!any) {
        return text(call, "No supported capabilities declared");
    }
    TRY(set_state(call, "capabilities-test"));
    return KAMAK_INPUT_REQUIRED;
}

/* ------------------------------------------------------------------------- */
/* Resources                                                                 */
/* ------------------------------------------------------------------------- */

static kamak_status r_static_text(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_resource_text(
        call, kamak_call_name(call), KAMAK_STR("text/plain"),
        KAMAK_STR("This is the content of the static text resource."));
}

static kamak_status r_static_binary(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_resource_blob(call, kamak_call_name(call), KAMAK_STR("image/png"),
                                        png_bytes, sizeof png_bytes);
}

static kamak_status r_template(kamak_call *call, void *user)
{
    (void)user;
    kamak_str id;
    TRY(kamak_call_uri_var(call, KAMAK_STR("id"), &id));
    kamak_json_builder *jb = kamak_call_builder(call);
    kamak_json_mut *o = kamak_json_mut_object(jb);
    char data[160];
    int n = snprintf(data, sizeof data, "Data for ID: %.*s", (int)id.len, id.ptr);
    kamak_str text_data;
    TRY(formatted(call, data, sizeof data, n, &text_data));
    TRY(kamak_json_mut_obj_put(jb, o, KAMAK_STR("id"), kamak_json_mut_string(jb, id)));
    TRY(kamak_json_mut_obj_put(jb, o, KAMAK_STR("templateTest"), kamak_json_mut_bool(jb, true)));
    TRY(kamak_json_mut_obj_put(jb, o, KAMAK_STR("data"), kamak_json_mut_string(jb, text_data)));
    char *out = NULL;
    size_t out_len = 0;
    TRY(kamak_json_mut_write(jb, o, NULL, &out, &out_len));
    kamak_status st = kamak_call_add_resource_text(
        call, kamak_call_name(call), KAMAK_STR("application/json"), (kamak_str){out, out_len});
    kamak_free(NULL, out);
    return st;
}

/* ------------------------------------------------------------------------- */
/* Prompts and completion                                                    */
/* ------------------------------------------------------------------------- */

static kamak_str arg(kamak_call *call, const char *name)
{
    kamak_str v = KAMAK_STR("");
    if (kamak_json_get_string(
            kamak_json_obj_get(kamak_call_arguments(call), kamak_str_from_cstr(name)), &v) !=
        KAMAK_OK) {
        v = KAMAK_STR("");
    }
    return v;
}

static kamak_status p_simple(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_message_text(call, KAMAK_ROLE_USER,
                                       KAMAK_STR("This is a simple prompt for testing."));
}

static kamak_status p_with_args(kamak_call *call, void *user)
{
    (void)user;
    kamak_str a = arg(call, "arg1");
    kamak_str b = arg(call, "arg2");
    char buf[512];
    int n = snprintf(buf, sizeof buf, "Prompt with arguments: arg1='%.*s', arg2='%.*s'", (int)a.len,
                     a.ptr, (int)b.len, b.ptr);
    kamak_str out;
    TRY(formatted(call, buf, sizeof buf, n, &out));
    return kamak_call_add_message_text(call, KAMAK_ROLE_USER, out);
}

static kamak_status p_embedded_resource(kamak_call *call, void *user)
{
    (void)user;
    kamak_json_builder *jb = kamak_call_builder(call);
    kamak_json_mut *res = kamak_json_mut_object(jb);
    TRY(kamak_json_mut_obj_put(jb, res, KAMAK_STR("uri"),
                               kamak_json_mut_string(jb, arg(call, "resourceUri"))));
    TRY(kamak_json_mut_obj_put(jb, res, KAMAK_STR("mimeType"),
                               kamak_json_mut_string(jb, KAMAK_STR("text/plain"))));
    TRY(kamak_json_mut_obj_put(jb, res, KAMAK_STR("text"),
                               kamak_json_mut_string(jb, KAMAK_STR("Embedded resource content for "
                                                                   "testing."))));
    kamak_json_mut *block = kamak_json_mut_object(jb);
    TRY(kamak_json_mut_obj_put(jb, block, KAMAK_STR("type"),
                               kamak_json_mut_string(jb, KAMAK_STR("resource"))));
    TRY(kamak_json_mut_obj_put(jb, block, KAMAK_STR("resource"), res));
    TRY(kamak_call_add_message(call, KAMAK_ROLE_USER, block));
    return kamak_call_add_message_text(call, KAMAK_ROLE_USER,
                                       KAMAK_STR("Please process the embedded resource above."));
}

static kamak_status p_with_image(kamak_call *call, void *user)
{
    (void)user;
    TRY(add_message(call,
                    "{\"type\":\"image\",\"data\":\"" PNG_B64 "\",\"mimeType\":\"image/png\"}"));
    return kamak_call_add_message_text(call, KAMAK_ROLE_USER,
                                       KAMAK_STR("Please analyze the image above."));
}

static kamak_status p_mrtr(kamak_call *call, void *user)
{
    (void)user;
    kamak_str context;
    if (elicited(kamak_call_input_response(call, KAMAK_STR("user_context")), "context", &context)) {
        char buf[512];
        int n =
            snprintf(buf, sizeof buf, "Prompt with context: %.*s", (int)context.len, context.ptr);
        kamak_str out;
        TRY(formatted(call, buf, sizeof buf, n, &out));
        return kamak_call_add_message_text(call, KAMAK_ROLE_USER, out);
    }
    TRY(ask_text(call, "user_context", "What context should the prompt use?", "context"));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status complete(kamak_call *call, void *user)
{
    (void)user;
    static const char *const values[] = {"paris", "park", "party", "hello", "world"};
    kamak_str name;
    kamak_str prefix;
    kamak_call_completion_argument(call, &name, &prefix);
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        kamak_str v = kamak_str_from_cstr(values[i]);
        if (prefix.len <= v.len && memcmp(v.ptr, prefix.ptr, prefix.len) == 0) {
            TRY(kamak_call_add_completion(call, v));
        }
    }
    return KAMAK_OK;
}

/* ------------------------------------------------------------------------- */
/* Tasks extension fixtures                                                  */
/* ------------------------------------------------------------------------- */

/*
 * The tools the conformance suite's tasks-* scenarios call. A tool that runs
 * as a task hands its call to a worker thread and returns KAMAK_PENDING; the
 * worker finishes the call with kamak_call_complete(), which settles the task.
 */

#if defined(_WIN32)
static volatile LONG g_workers;
static void workers_add(long n)
{
    (void)InterlockedExchangeAdd(&g_workers, (LONG)n);
}
static long workers_now(void)
{
    return (long)InterlockedCompareExchange(&g_workers, 0, 0);
}
#else
static long g_workers;
static void workers_add(long n)
{
    (void)__atomic_fetch_add(&g_workers, n, __ATOMIC_SEQ_CST);
}
static long workers_now(void)
{
    return __atomic_load_n(&g_workers, __ATOMIC_SEQ_CST);
}
#endif

typedef enum job_kind { JOB_COMPUTE, JOB_TOOL_ERROR, JOB_PROTOCOL_ERROR, JOB_GREET } job_kind;

typedef struct job {
    kamak_call *call;
    job_kind kind;
    unsigned delay_ms;
} job;

static unsigned arg_seconds(kamak_call *call)
{
    double s = 0;
    if (kamak_json_get_double(kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("seconds")),
                              &s) != KAMAK_OK ||
        !(s > 0)) {
        return 0;
    }
    return s > 120 ? 120u : (unsigned)s;
}

static kamak_str arg_text(kamak_call *call, const char *name, const char *fallback)
{
    kamak_str v;
    if (kamak_json_get_string(
            kamak_json_obj_get(kamak_call_arguments(call), kamak_str_from_cstr(name)), &v) !=
        KAMAK_OK) {
        v = kamak_str_from_cstr(fallback);
    }
    return v;
}

static kamak_status compute_result(kamak_call *call)
{
    char secs[16];
    int n = snprintf(secs, sizeof secs, "%us", arg_seconds(call));
    return text4(call, "Computed ", arg_text(call, "label", "result"), " after ",
                 (kamak_str){secs, n > 0 ? (size_t)n : 0});
}

static kamak_status finish_job(const job *j)
{
    switch (j->kind) {
    case JOB_COMPUTE:
        return compute_result(j->call);
    case JOB_TOOL_ERROR:
        TRY(kamak_call_set_tool_error(j->call, true));
        return text(j->call, "The job failed");
    case JOB_PROTOCOL_ERROR:
        return kamak_call_fail(j->call, KAMAK_RPC_INTERNAL_ERROR,
                               KAMAK_STR("Simulated internal failure"), NULL);
    default: {
        kamak_str name = KAMAK_STR("stranger");
        (void)elicited(kamak_call_input_response(j->call, KAMAK_STR("user_name")), "name", &name);
        return text4(j->call, "Hello, ", name, "!", KAMAK_STR(""));
    }
    }
}

static void run_job(job *j)
{
    for (unsigned waited = 0; waited < j->delay_ms && !kamak_call_is_cancelled(j->call);
         waited += 50) {
        sleep_ms(50);
    }
    /* A cancelled task's outcome is dropped; say so anyway. */
    kamak_status st = kamak_call_is_cancelled(j->call) ? KAMAK_ERR_CANCELLED : finish_job(j);
    kamak_call_complete(j->call, st);
    free(j);
    workers_add(-1);
}

#if defined(_WIN32)
static unsigned __stdcall job_thread(void *arg)
{
    run_job(arg);
    return 0;
}
#else
static void *job_thread(void *arg)
{
    run_job(arg);
    return NULL;
}
#endif

/* Runs the rest of a task on a worker thread: KAMAK_PENDING, or an error. */
static kamak_status start_job(kamak_call *call, job_kind kind, unsigned delay_ms)
{
    job *j = malloc(sizeof *j);
    if (j == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    *j = (job){call, kind, delay_ms};
    workers_add(1);
#if defined(_WIN32)
    uintptr_t h = _beginthreadex(NULL, 0, job_thread, j, 0, NULL);
    bool started = h != 0;
    if (started) {
        CloseHandle((HANDLE)h);
    }
#else
    pthread_t th;
    bool started = pthread_create(&th, NULL, job_thread, j) == 0;
    if (started) {
        (void)pthread_detach(th);
    }
#endif
    if (!started) {
        workers_add(-1);
        free(j);
        return KAMAK_ERR_INTERNAL;
    }
    return KAMAK_PENDING;
}

/* Becomes a task unless it is one already or the request cannot have one. */
static bool as_task(kamak_call *call)
{
    return kamak_call_task_id(call).len != 0 || kamak_call_create_task(call) == KAMAK_OK;
}

static kamak_status t_greet(kamak_call *call, void *user)
{
    (void)user;
    return text4(call, "Hello, ", arg_text(call, "name", "World"), "!", KAMAK_STR(""));
}

static kamak_status t_slow_compute(kamak_call *call, void *user)
{
    (void)user;
    unsigned secs = arg_seconds(call);
    if (as_task(call)) {
        return start_job(call, JOB_COMPUTE, secs * 1000u);
    }
    sleep_ms((secs < 5 ? secs : 5) * 1000u); /* without tasks: a short wait at most */
    return compute_result(call);
}

static kamak_status t_failing_job(kamak_call *call, void *user)
{
    (void)user;
    if (as_task(call)) {
        return start_job(call, JOB_TOOL_ERROR, 1000);
    }
    TRY(kamak_call_set_tool_error(call, true));
    return text(call, "The job failed");
}

static kamak_status t_protocol_error_job(kamak_call *call, void *user)
{
    (void)user;
    if (as_task(call)) {
        return start_job(call, JOB_PROTOCOL_ERROR, 500);
    }
    return kamak_call_fail(call, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Simulated internal failure"),
                           NULL);
}

static kamak_status ask_delete(kamak_call *call, const char *key, kamak_str filename)
{
    char message[200];
    int n = snprintf(message, sizeof message, "Delete %.*s?", (int)filename.len, filename.ptr);
    kamak_str m;
    TRY(formatted(call, message, sizeof message, n, &m));
    return kamak_call_request_elicitation(
        call, kamak_str_from_cstr(key), m,
        json(call, "{\"type\":\"object\",\"properties\":{\"confirm\":{\"type\":\"boolean\"}},"
                   "\"required\":[\"confirm\"]}"));
}

/* Asks for a confirmation (as a task when it can), then reports the answer. */
static kamak_status t_confirm_delete(kamak_call *call, void *user)
{
    (void)user;
    kamak_str filename = arg_text(call, "filename", "file.txt");
    const kamak_json *resp = kamak_call_input_response(call, KAMAK_STR("confirm"));
    if (resp != NULL) {
        kamak_str action = {NULL, 0};
        bool yes = false;
        bool deleted =
            kamak_json_get_string(kamak_json_obj_get(resp, KAMAK_STR("action")), &action) ==
                KAMAK_OK &&
            kamak_str_eq(action, KAMAK_STR("accept")) &&
            kamak_json_get_bool(kamak_json_obj_get(kamak_json_obj_get(resp, KAMAK_STR("content")),
                                                   KAMAK_STR("confirm")),
                                &yes) == KAMAK_OK &&
            yes;
        return text4(call, deleted ? "Deleted " : "Kept ", filename, "", KAMAK_STR(""));
    }
    (void)as_task(call);
    TRY(ask_delete(call, "confirm", filename));
    return KAMAK_INPUT_REQUIRED;
}

/* Two input requests at once; done when both are answered. */
static kamak_status t_multi_input(kamak_call *call, void *user)
{
    (void)user;
    kamak_str first;
    kamak_str second;
    bool have_first = elicited(kamak_call_input_response(call, KAMAK_STR("first")), "name", &first);
    bool have_second =
        elicited(kamak_call_input_response(call, KAMAK_STR("second")), "name", &second);
    if (have_first && have_second) {
        return text4(call, "Received ", first, " and ", second);
    }
    (void)as_task(call);
    if (!have_first) {
        TRY(ask_text(call, "first", "First name?", "name"));
    }
    if (!have_second) {
        TRY(ask_text(call, "second", "Second name?", "name"));
    }
    return KAMAK_INPUT_REQUIRED;
}

/* Asks for a name in a multi round-trip request, then continues as a task. */
static kamak_status t_tool_with_task(kamak_call *call, void *user)
{
    (void)user;
    kamak_str name;
    if (!elicited(kamak_call_input_response(call, KAMAK_STR("user_name")), "name", &name)) {
        TRY(ask_text(call, "user_name", "What is your name?", "name"));
        return KAMAK_INPUT_REQUIRED;
    }
    if (as_task(call)) {
        return start_job(call, JOB_GREET, 200);
    }
    return text4(call, "Hello, ", name, "!", KAMAK_STR(""));
}

/* ------------------------------------------------------------------------- */
/* Registration                                                              */
/* ------------------------------------------------------------------------- */

static kamak_status tool(kamak_server *srv, const char *name, const char *description,
                         kamak_handler_fn fn, void *user)
{
    kamak_tool_def d = KAMAK_TOOL_DEF_INIT;
    d.name = kamak_str_from_cstr(name);
    d.description = kamak_str_from_cstr(description);
    d.fn = fn;
    d.user = user;
    return kamak_server_add_tool(srv, &d);
}

static kamak_status task_tool(kamak_server *srv, const char *name, const char *description,
                              const char *schema, kamak_task_support support, kamak_handler_fn fn)
{
    kamak_tool_def d = KAMAK_TOOL_DEF_INIT;
    d.name = kamak_str_from_cstr(name);
    d.description = kamak_str_from_cstr(description);
    d.input_schema = kamak_str_from_cstr(schema);
    d.task_support = support;
    d.fn = fn;
    return kamak_server_add_tool(srv, &d);
}

static kamak_status setup_tasks(kamak_server *srv)
{
    TRY(task_tool(srv, "greet", "Greets synchronously (never a task)",
                  "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}}}",
                  KAMAK_TASK_FORBIDDEN, t_greet));
    TRY(task_tool(srv, "slow_compute", "Sleeps for `seconds`, as a task when possible",
                  "{\"type\":\"object\",\"properties\":{\"seconds\":{\"type\":\"number\"},"
                  "\"label\":{\"type\":\"string\"}}}",
                  KAMAK_TASK_OPTIONAL, t_slow_compute));
    TRY(task_tool(srv, "failing_job", "A task that ends with a tool error", "", KAMAK_TASK_REQUIRED,
                  t_failing_job));
    TRY(task_tool(srv, "protocol_error_job", "A task that fails with a protocol error", "",
                  KAMAK_TASK_OPTIONAL, t_protocol_error_job));
    TRY(task_tool(srv, "confirm_delete", "Asks for a confirmation, as a task when possible",
                  "{\"type\":\"object\",\"properties\":{\"filename\":{\"type\":\"string\"}}}",
                  KAMAK_TASK_OPTIONAL, t_confirm_delete));
    TRY(task_tool(srv, "multi_input", "Asks two questions at once, as a task when possible", "",
                  KAMAK_TASK_OPTIONAL, t_multi_input));
    return task_tool(srv, "test_tool_with_task",
                     "Asks for a name in a multi round-trip request, then becomes a task", "",
                     KAMAK_TASK_REQUIRED, t_tool_with_task);
}

static kamak_status setup(kamak_server *srv)
{
    TRY(tool(srv, "test_simple_text", "Returns simple text content", t_simple_text, NULL));
    TRY(tool(srv, "test_image_content", "Returns image content", t_image, NULL));
    TRY(tool(srv, "test_audio_content", "Returns audio content", t_audio, NULL));
    TRY(tool(srv, "test_embedded_resource", "Returns an embedded resource", t_embedded_resource,
             NULL));
    TRY(tool(srv, "test_multiple_content_types", "Returns several content types", t_mixed, NULL));
    TRY(tool(srv, "test_tool_with_logging", "Sends log messages while running", t_logging, NULL));
    TRY(tool(srv, "test_tool_with_progress", "Reports progress while running", t_progress, NULL));
    TRY(tool(srv, "test_error_handling", "Always returns a tool error", t_error, NULL));
    TRY(tool(srv, "test_missing_capability", "Test tool requiring sampling", t_missing_capability,
             NULL));
    TRY(tool(srv, "test_streaming_elicitation",
             "Diagnostic tool validating response progress "
             "streams",
             t_streaming_elicitation, NULL));
    TRY(tool(srv, "test_logging_tool", "Diagnostic logging validator tool", t_logging_tool, NULL));
    TRY(tool(srv, "test_trigger_tool_change", "Adds or removes a tool", t_trigger_tool_change,
             srv));
    TRY(tool(srv, "test_trigger_prompt_change", "Adds or removes a prompt", t_trigger_prompt_change,
             srv));
    TRY(tool(srv, "test_input_required_result_elicitation",
             "MRTR: returns InputRequiredResult with elicitation request", t_mrtr_elicitation,
             NULL));
    TRY(tool(srv, "test_input_required_result_sampling",
             "MRTR: returns InputRequiredResult with sampling request", t_mrtr_sampling, NULL));
    TRY(tool(srv, "test_input_required_result_list_roots",
             "MRTR: returns InputRequiredResult with roots/list request", t_mrtr_roots, NULL));
    TRY(tool(srv, "test_input_required_result_request_state",
             "MRTR: returns InputRequiredResult with requestState", t_mrtr_request_state, NULL));
    TRY(tool(srv, "test_input_required_result_multiple_inputs",
             "MRTR: returns InputRequiredResult with multiple input requests", t_mrtr_multiple,
             NULL));
    TRY(tool(srv, "test_input_required_result_multi_round",
             "MRTR: multi-round InputRequiredResult workflow", t_mrtr_multi_round, NULL));
    TRY(tool(srv, "test_input_required_result_tampered_state",
             "MRTR: sealed requestState integrity test", t_mrtr_tampered, NULL));
    TRY(tool(srv, "test_input_required_result_capabilities",
             "MRTR: respects client capabilities in inputRequests", t_mrtr_capabilities, NULL));

    kamak_tool_def lt = KAMAK_TOOL_DEF_INIT;
    lt.name = KAMAK_STR("test_sampling");
    lt.description = KAMAK_STR("Asks the client's LLM for a completion");
    lt.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"prompt\":{\"type\":"
                                "\"string\",\"description\":\"The prompt to send to the LLM\"}},"
                                "\"required\":[\"prompt\"]}");
    lt.fn = t_sampling;
    TRY(kamak_server_add_tool(srv, &lt));
    lt.name = KAMAK_STR("test_elicitation");
    lt.description = KAMAK_STR("Asks the user for input");
    lt.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"message\":{\"type\":"
                                "\"string\",\"description\":\"The message to show the user\"}},"
                                "\"required\":[\"message\"]}");
    lt.fn = t_elicitation;
    TRY(kamak_server_add_tool(srv, &lt));
    TRY(tool(srv, "test_elicitation_sep1034_defaults",
             "Asks for input with defaults for every primitive type (SEP-1034)",
             t_elicitation_defaults, NULL));
    TRY(tool(srv, "test_elicitation_sep1330_enums",
             "Asks for input with every enum schema variant (SEP-1330)", t_elicitation_enums,
             NULL));

    kamak_tool_def ch = KAMAK_TOOL_DEF_INIT;
    ch.name = KAMAK_STR("test_custom_headers");
    ch.description = KAMAK_STR("Parameters mirrored into Mcp-Param-* headers (x-mcp-header)");
    ch.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{"
                                "\"region\":{\"type\":\"string\",\"x-mcp-header\":\"Region\"},"
                                "\"priority\":{\"type\":\"integer\",\"x-mcp-header\":\"Priority\"},"
                                "\"dryRun\":{\"type\":\"boolean\",\"x-mcp-header\":\"Dry-Run\"}},"
                                "\"required\":[\"region\"]}");
    ch.fn = t_custom_headers;
    TRY(kamak_server_add_tool(srv, &ch));

    kamak_tool_def js = KAMAK_TOOL_DEF_INIT;
    js.name = KAMAK_STR("json_schema_2020_12_tool");
    js.description = KAMAK_STR("Tool with JSON Schema 2020-12 features");
    js.input_schema = KAMAK_STR(
        "{\"$schema\":\"https://json-schema.org/draft/2020-12/schema\",\"type\":\"object\","
        "\"$defs\":{\"address\":{\"$anchor\":\"addressDef\",\"type\":\"object\",\"properties\":{"
        "\"street\":{\"type\":\"string\"},\"city\":{\"type\":\"string\"}}}},"
        "\"properties\":{\"name\":{\"type\":\"string\"},\"address\":{\"$ref\":\"#/$defs/address\"},"
        "\"contactMethod\":{\"type\":\"string\",\"enum\":[\"phone\",\"email\"]},"
        "\"phone\":{\"type\":\"string\"},\"email\":{\"type\":\"string\"}},"
        "\"allOf\":[{\"anyOf\":[{\"required\":[\"phone\"]},{\"required\":[\"email\"]}]}],"
        "\"if\":{\"properties\":{\"contactMethod\":{\"const\":\"phone\"}},"
        "\"required\":[\"contactMethod\"]},\"then\":{\"required\":[\"phone\"]},"
        "\"else\":{\"required\":[\"email\"]},\"additionalProperties\":false}");
    js.fn = t_json_schema;
    TRY(kamak_server_add_tool(srv, &js));

    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("test://static-text");
    r.name = KAMAK_STR("Static Text Resource");
    r.description = KAMAK_STR("A static text resource for testing");
    r.mime_type = KAMAK_STR("text/plain");
    r.fn = r_static_text;
    TRY(kamak_server_add_resource(srv, &r));
    r.uri = KAMAK_STR("test://watched-resource");
    r.name = KAMAK_STR("Watched Resource");
    r.description = KAMAK_STR("A resource clients may subscribe to");
    TRY(kamak_server_add_resource(srv, &r));
    r.uri = KAMAK_STR("test://static-binary");
    r.name = KAMAK_STR("Static Binary Resource");
    r.description = KAMAK_STR("A static binary resource (image) for testing");
    r.mime_type = KAMAK_STR("image/png");
    r.fn = r_static_binary;
    TRY(kamak_server_add_resource(srv, &r));

    kamak_resource_template_def rt = KAMAK_RESOURCE_TEMPLATE_DEF_INIT;
    rt.uri_template = KAMAK_STR("test://template/{id}/data");
    rt.name = KAMAK_STR("Resource Template");
    rt.description = KAMAK_STR("A resource template with a parameter");
    rt.mime_type = KAMAK_STR("application/json");
    rt.fn = r_template;
    TRY(kamak_server_add_resource_template(srv, &rt));

    kamak_prompt_def p = KAMAK_PROMPT_DEF_INIT;
    p.name = KAMAK_STR("test_simple_prompt");
    p.description = KAMAK_STR("A simple prompt without arguments");
    p.fn = p_simple;
    TRY(kamak_server_add_prompt(srv, &p));

    static const kamak_prompt_arg two_args[] = {
        {KAMAK_STR_INIT("arg1"), {NULL, 0}, KAMAK_STR_INIT("First test argument"), true},
        {KAMAK_STR_INIT("arg2"), {NULL, 0}, KAMAK_STR_INIT("Second test argument"), true}};
    p.name = KAMAK_STR("test_prompt_with_arguments");
    p.description = KAMAK_STR("A prompt with required arguments");
    p.args = two_args;
    p.arg_count = 2;
    p.fn = p_with_args;
    TRY(kamak_server_add_prompt(srv, &p));

    static const kamak_prompt_arg uri_arg[] = {{KAMAK_STR_INIT("resourceUri"),
                                                {NULL, 0},
                                                KAMAK_STR_INIT("URI of the resource to embed"),
                                                true}};
    p.name = KAMAK_STR("test_prompt_with_embedded_resource");
    p.description = KAMAK_STR("A prompt that includes an embedded resource");
    p.args = uri_arg;
    p.arg_count = 1;
    p.fn = p_embedded_resource;
    TRY(kamak_server_add_prompt(srv, &p));

    p.name = KAMAK_STR("test_prompt_with_image");
    p.description = KAMAK_STR("A prompt that includes image content");
    p.args = NULL;
    p.arg_count = 0;
    p.fn = p_with_image;
    TRY(kamak_server_add_prompt(srv, &p));

    p.name = KAMAK_STR("test_input_required_result_prompt");
    p.description = KAMAK_STR("MRTR: prompt that requires elicitation input");
    p.fn = p_mrtr;
    TRY(kamak_server_add_prompt(srv, &p));

    TRY(setup_tasks(srv));
    return kamak_server_set_completion(srv, complete, NULL);
}

static void on_signal(int sig)
{
    (void)sig;
    kamak_http_server_stop(g_http); /* async-signal-safe */
}

int main(int argc, char **argv)
{
    kamak_http_server_options ho = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    ho.port = 3001;
    ho.healthz = true;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--port") == 0) {
            ho.port = (uint16_t)strtoul(argv[i + 1], NULL, 10);
        } else if (strcmp(argv[i], "--host") == 0) {
            ho.host = argv[i + 1];
        } else {
            fprintf(stderr, "usage: %s [--port N] [--host ADDR]\n", argv[0]);
            return 2;
        }
    }

    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("libkamak-everything-server");
    o.info.version = KAMAK_STR("0.1.0");
    o.instructions = KAMAK_STR("Conformance test server for libkamak.");
    o.logging = true;
    o.list_changed = KAMAK_LIST_TOOLS | KAMAK_LIST_PROMPTS | KAMAK_LIST_RESOURCES;
    o.resource_updates = true;
    o.list_cache = (kamak_cache_hint){300000, KAMAK_CACHE_PUBLIC};
    o.discover_cache = (kamak_cache_hint){300000, KAMAK_CACHE_PUBLIC};
    kamak_task_options to = KAMAK_TASK_OPTIONS_INIT;
    to.poll_interval_ms = 200;
    o.tasks = &to;

    kamak_server *srv = NULL;
    kamak_status st = kamak_server_create(&o, &srv);
    if (st == KAMAK_OK) {
        st = setup(srv);
    }
    if (st == KAMAK_OK) {
        st = kamak_server_start(srv);
    }
    if (st == KAMAK_OK) {
        st = kamak_http_server_create(srv, &ho, &g_http);
    }
    if (st == KAMAK_OK) {
        (void)signal(SIGINT, on_signal);
        (void)signal(SIGTERM, on_signal);
        fprintf(stderr, "everything_server: listening on http://%s:%u/mcp\n",
                ho.host != NULL ? ho.host : "127.0.0.1", (unsigned)kamak_http_server_port(g_http));
        st = kamak_http_server_run(g_http);
        /* The handlers must not reach the server once it is freed. */
        (void)signal(SIGINT, SIG_DFL);
        (void)signal(SIGTERM, SIG_DFL);
        kamak_http_server *hs = g_http;
        g_http = NULL;
        kamak_http_server_destroy(hs);
    }
    if (srv != NULL) {
        kamak_server_end_subscriptions(srv);
        /* Workers stop early on cancellation; the server outlives them. */
        kamak_server_cancel_tasks(srv);
        while (workers_now() != 0) {
            sleep_ms(10);
        }
    }
    kamak_server_destroy(srv);
    if (st != KAMAK_OK) {
        fprintf(stderr, "everything_server: %s\n", kamak_status_str(st));
        return 1;
    }
    return 0;
}
