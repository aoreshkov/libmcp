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
#define MCP_NO_DEPRECATION_WARNINGS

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

#include "mcp/http.h"
#include "mcp/mcp.h"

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
        mcp_status st_ = (expr);                                                                   \
        if (st_ != MCP_OK) {                                                                       \
            return st_;                                                                            \
        }                                                                                          \
    } while (0)

static mcp_http_server *g_http;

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
static mcp_json_mut *json(mcp_call *call, const char *text)
{
    return mcp_json_mut_parse(mcp_call_builder(call), mcp_str_from_cstr(text));
}

static mcp_status add_block(mcp_call *call, const char *block)
{
    mcp_json_mut *b = json(call, block);
    return b != NULL ? mcp_call_add_content(call, b) : MCP_ERR_NO_MEMORY;
}

static mcp_status add_message(mcp_call *call, const char *block)
{
    mcp_json_mut *b = json(call, block);
    return b != NULL ? mcp_call_add_message(call, MCP_ROLE_USER, b) : MCP_ERR_NO_MEMORY;
}

static mcp_status text(mcp_call *call, const char *s)
{
    return mcp_call_add_text(call, mcp_str_from_cstr(s));
}

/* Text made of up to four pieces: a, x, b, y. */
static mcp_status text4(mcp_call *call, const char *a, mcp_str x, const char *b, mcp_str y)
{
    char buf[512];
    int n = snprintf(buf, sizeof buf, "%s%.*s%s%.*s", a, (int)x.len, x.ptr, b, (int)y.len, y.ptr);
    mcp_str out;
    TRY(formatted(call, buf, sizeof buf, n, &out));
    return mcp_call_add_text(call, out);
}

/* ------------------------------------------------------------------------- */
/* Tools                                                                     */
/* ------------------------------------------------------------------------- */

static mcp_status t_simple_text(mcp_call *call, void *user)
{
    (void)user;
    return text(call, "This is a simple text response for testing.");
}

static mcp_status t_image(mcp_call *call, void *user)
{
    (void)user;
    return add_block(call,
                     "{\"type\":\"image\",\"data\":\"" PNG_B64 "\",\"mimeType\":\"image/png\"}");
}

static mcp_status t_audio(mcp_call *call, void *user)
{
    (void)user;
    return add_block(call,
                     "{\"type\":\"audio\",\"data\":\"" WAV_B64 "\",\"mimeType\":\"audio/wav\"}");
}

static mcp_status t_embedded_resource(mcp_call *call, void *user)
{
    (void)user;
    return add_block(call,
                     "{\"type\":\"resource\",\"resource\":{\"uri\":\"test://embedded-resource\","
                     "\"mimeType\":\"text/plain\",\"text\":\"This is an embedded resource "
                     "content.\"}}");
}

static mcp_status t_mixed(mcp_call *call, void *user)
{
    (void)user;
    TRY(text(call, "Multiple content types test:"));
    TRY(add_block(call,
                  "{\"type\":\"image\",\"data\":\"" PNG_B64 "\",\"mimeType\":\"image/png\"}"));
    return add_block(call, "{\"type\":\"resource\",\"resource\":{\"uri\":\"test://mixed-content-"
                           "resource\",\"mimeType\":\"application/json\",\"text\":"
                           "\"{\\\"test\\\":\\\"data\\\",\\\"value\\\":123}\"}}");
}

static mcp_status t_logging(mcp_call *call, void *user)
{
    (void)user;
    static const char *const steps[] = {"Tool execution started", "Tool processing data",
                                        "Tool execution completed"};
    for (size_t i = 0; i < 3; i++) {
        if (i != 0) {
            sleep_ms(50);
        }
        TRY(mcp_call_log_text(call, MCP_LOG_INFO, MCP_STR("everything"),
                              mcp_str_from_cstr(steps[i])));
    }
    return text(call, "Tool with logging executed successfully");
}

static mcp_status t_progress(mcp_call *call, void *user)
{
    (void)user;
    for (int i = 0; i <= 2; i++) {
        if (i != 0) {
            sleep_ms(50);
        }
        if (mcp_call_is_cancelled(call)) {
            return MCP_OK;
        }
        TRY(mcp_call_progress(call, i * 50.0, 100.0, MCP_STR("")));
    }
    return text(call, "Tool with progress executed successfully");
}

static mcp_status t_error(mcp_call *call, void *user)
{
    (void)user;
    TRY(text(call, "This tool intentionally returns an error for testing"));
    return mcp_call_set_tool_error(call, true);
}

static mcp_status t_missing_capability(mcp_call *call, void *user)
{
    (void)user;
    TRY(mcp_call_require(call, MCP_CLIENT_CAP_SAMPLING)); /* -32021 if not declared */
    return text(call, "Success");
}

static mcp_status t_streaming_elicitation(mcp_call *call, void *user)
{
    (void)user;
    TRY(mcp_call_progress(call, 50, 100, MCP_STR("")));
    return text(call, "Streaming complete");
}

static mcp_status t_logging_tool(mcp_call *call, void *user)
{
    (void)user;
    /* Sent only if the request asked for logs (_meta logLevel). */
    TRY(mcp_call_log_text(call, MCP_LOG_INFO, MCP_STR("everything"),
                          MCP_STR("Diagnostic trace logging activated")));
    return text(call, "Logging evaluated");
}

/* Adding or removing a tool or prompt announces list_changed on listen streams. */
static mcp_status t_dynamic(mcp_call *call, void *user)
{
    (void)user;
    return text(call, "dynamic");
}

static mcp_status t_trigger_tool_change(mcp_call *call, void *user)
{
    mcp_server *srv = user;
    if (mcp_server_remove_tool(srv, MCP_STR("test_dynamic_tool")) == MCP_ERR_NOT_FOUND) {
        mcp_tool_def d = MCP_TOOL_DEF_INIT;
        d.name = MCP_STR("test_dynamic_tool");
        d.description = MCP_STR("Appears and disappears with test_trigger_tool_change");
        d.fn = t_dynamic;
        TRY(mcp_server_add_tool(srv, &d));
    }
    return text(call, "Mutation triggered");
}

static mcp_status p_dynamic(mcp_call *call, void *user)
{
    (void)user;
    return mcp_call_add_message_text(call, MCP_ROLE_USER, MCP_STR("dynamic"));
}

static mcp_status t_trigger_prompt_change(mcp_call *call, void *user)
{
    mcp_server *srv = user;
    if (mcp_server_remove_prompt(srv, MCP_STR("test_dynamic_prompt")) == MCP_ERR_NOT_FOUND) {
        mcp_prompt_def d = MCP_PROMPT_DEF_INIT;
        d.name = MCP_STR("test_dynamic_prompt");
        d.description = MCP_STR("Appears and disappears with test_trigger_prompt_change");
        d.fn = p_dynamic;
        TRY(mcp_server_add_prompt(srv, &d));
    }
    return text(call, "Mutation triggered");
}

/* Its x-mcp-header parameters travel as Mcp-Param-* headers, checked by the engine. */
static mcp_status t_custom_headers(mcp_call *call, void *user)
{
    (void)user;
    mcp_str region = MCP_STR("");
    if (mcp_json_get_string(mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("region")),
                            &region) != MCP_OK) {
        region = MCP_STR("");
    }
    return text4(call, "region=", region, "", MCP_STR(""));
}

static mcp_status t_json_schema(mcp_call *call, void *user)
{
    (void)user;
    return text(call, "JSON Schema 2020-12 tool called");
}

/* ---- Multi round-trip requests ------------------------------------------ */

/* The string `field` of an accepted elicitation response, or false. */
static bool elicited(const mcp_json *resp, const char *field, mcp_str *out)
{
    mcp_str action;
    if (mcp_json_type_of(resp) != MCP_JSON_OBJECT ||
        mcp_json_get_string(mcp_json_obj_get(resp, MCP_STR("action")), &action) != MCP_OK ||
        !mcp_str_eq(action, MCP_STR("accept"))) {
        return false;
    }
    const mcp_json *v =
        mcp_json_obj_get(mcp_json_obj_get(resp, MCP_STR("content")), mcp_str_from_cstr(field));
    return mcp_json_get_string(v, out) == MCP_OK;
}

/* The text of a sampling response, or false. */
static bool sampled(const mcp_json *resp, mcp_str *out)
{
    const mcp_json *c = mcp_json_obj_get(resp, MCP_STR("content"));
    return mcp_json_get_string(mcp_json_obj_get(c, MCP_STR("text")), out) == MCP_OK;
}

/* The number of roots in a roots/list response, or -1. */
static long roots_count(const mcp_json *resp)
{
    const mcp_json *r = mcp_json_obj_get(resp, MCP_STR("roots"));
    return mcp_json_type_of(r) == MCP_JSON_ARRAY ? (long)mcp_json_size(r) : -1;
}

static mcp_status ask_text(mcp_call *call, const char *key, const char *message, const char *field)
{
    char schema[160];
    (void)snprintf(schema, sizeof schema,
                   "{\"type\":\"object\",\"properties\":{\"%s\":{\"type\":\"string\"}},"
                   "\"required\":[\"%s\"]}",
                   field, field);
    return mcp_call_request_elicitation(call, mcp_str_from_cstr(key), mcp_str_from_cstr(message),
                                        json(call, schema));
}

static mcp_status ask_sampling(mcp_call *call, const char *key, const char *prompt, int max_tokens)
{
    char params[256];
    (void)snprintf(params, sizeof params,
                   "{\"messages\":[{\"role\":\"user\",\"content\":{\"type\":\"text\",\"text\":"
                   "\"%s\"}}],\"maxTokens\":%d}",
                   prompt, max_tokens);
    return mcp_call_request_input(call, mcp_str_from_cstr(key), MCP_STR("sampling/createMessage"),
                                  json(call, params));
}

static mcp_status ask_roots(mcp_call *call, const char *key)
{
    return mcp_call_request_input(call, mcp_str_from_cstr(key), MCP_STR("roots/list"),
                                  json(call, "{}"));
}

static bool state_is(const mcp_call *call, const char *expected)
{
    const void *data;
    size_t len;
    return mcp_call_state(call, &data, &len) && len == strlen(expected) &&
           memcmp(data, expected, len) == 0;
}

static mcp_status set_state(mcp_call *call, const char *s)
{
    return mcp_call_set_state(call, s, strlen(s));
}

/* ---- Tools of the 2025-11-25 suite --------------------------------------- */
/*
 * Written in multi round-trip style like the ones below: for a client of the
 * stateless revision the engine sends an InputRequiredResult; in a session it
 * sends real elicitation/create or sampling/createMessage requests instead.
 */

/* Text "<prefix>action=<action>, content=<content as JSON>". */
static mcp_status text_elicit_result(mcp_call *call, const char *prefix, const mcp_json *resp)
{
    mcp_str action = MCP_STR("unknown");
    if (mcp_json_get_string(mcp_json_obj_get(resp, MCP_STR("action")), &action) != MCP_OK) {
        action = MCP_STR("unknown");
    }
    char *content = NULL;
    size_t len = 0;
    const mcp_json *c = mcp_json_obj_get(resp, MCP_STR("content"));
    if (c != NULL && mcp_json_write(c, NULL, &content, &len) != MCP_OK) {
        return MCP_ERR_NO_MEMORY;
    }
    mcp_status st = text4(call, prefix, action,
                          ", content=", content != NULL ? (mcp_str){content, len} : MCP_STR("{}"));
    mcp_free(NULL, content);
    return st;
}

static mcp_status t_sampling(mcp_call *call, void *user)
{
    (void)user;
    const mcp_json *resp = mcp_call_input_response(call, MCP_STR("sample"));
    mcp_str reply;
    if (resp != NULL) {
        if (!sampled(resp, &reply)) {
            reply = MCP_STR("(no text)");
        }
        return text4(call, "LLM response: ", reply, "", MCP_STR(""));
    }
    mcp_str prompt;
    if (mcp_json_get_string(mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("prompt")),
                            &prompt) != MCP_OK) {
        return mcp_call_fail(call, MCP_RPC_INVALID_PARAMS, MCP_STR("prompt must be a string"),
                             NULL);
    }
    mcp_json_builder *b = mcp_call_builder(call);
    mcp_json_mut *content = mcp_json_mut_object(b);
    mcp_json_mut *message = mcp_json_mut_object(b);
    mcp_json_mut *messages = mcp_json_mut_array(b);
    mcp_json_mut *params = mcp_json_mut_object(b);
    TRY(mcp_json_mut_obj_put(b, content, MCP_STR("type"), mcp_json_mut_string(b, MCP_STR("text"))));
    TRY(mcp_json_mut_obj_put(b, content, MCP_STR("text"), mcp_json_mut_string(b, prompt)));
    TRY(mcp_json_mut_obj_put(b, message, MCP_STR("role"), mcp_json_mut_string(b, MCP_STR("user"))));
    TRY(mcp_json_mut_obj_put(b, message, MCP_STR("content"), content));
    TRY(mcp_json_mut_arr_push(b, messages, message));
    TRY(mcp_json_mut_obj_put(b, params, MCP_STR("messages"), messages));
    TRY(mcp_json_mut_obj_put(b, params, MCP_STR("maxTokens"), mcp_json_mut_int64(b, 100)));
    TRY(mcp_call_request_input(call, MCP_STR("sample"), MCP_STR("sampling/createMessage"), params));
    return MCP_INPUT_REQUIRED;
}

static mcp_status t_elicitation(mcp_call *call, void *user)
{
    (void)user;
    const mcp_json *resp = mcp_call_input_response(call, MCP_STR("info"));
    if (resp != NULL) {
        return text_elicit_result(call, "User response: action=", resp);
    }
    mcp_str message;
    if (mcp_json_get_string(mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("message")),
                            &message) != MCP_OK) {
        return mcp_call_fail(call, MCP_RPC_INVALID_PARAMS, MCP_STR("message must be a string"),
                             NULL);
    }
    TRY(mcp_call_request_elicitation(
        call, MCP_STR("info"), message,
        json(call, "{\"type\":\"object\",\"properties\":{"
                   "\"username\":{\"type\":\"string\",\"description\":\"User's response\"},"
                   "\"email\":{\"type\":\"string\",\"description\":\"User's email address\"}},"
                   "\"required\":[\"username\",\"email\"]}")));
    return MCP_INPUT_REQUIRED;
}

static mcp_status t_elicitation_defaults(mcp_call *call, void *user)
{
    (void)user;
    const mcp_json *resp = mcp_call_input_response(call, MCP_STR("defaults"));
    if (resp != NULL) {
        return text_elicit_result(call, "Elicitation completed: action=", resp);
    }
    TRY(mcp_call_request_elicitation(
        call, MCP_STR("defaults"), MCP_STR("Please review and update the form fields"),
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
    return MCP_INPUT_REQUIRED;
}

static mcp_status t_elicitation_enums(mcp_call *call, void *user)
{
    (void)user;
    const mcp_json *resp = mcp_call_input_response(call, MCP_STR("enums"));
    if (resp != NULL) {
        return text_elicit_result(call, "Elicitation completed: action=", resp);
    }
    TRY(mcp_call_request_elicitation(
        call, MCP_STR("enums"), MCP_STR("Please select options from the enum fields"),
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
    return MCP_INPUT_REQUIRED;
}

static mcp_status t_mrtr_elicitation(mcp_call *call, void *user)
{
    (void)user;
    mcp_str name;
    if (elicited(mcp_call_input_response(call, MCP_STR("user_name")), "name", &name)) {
        return text4(call, "Hello, ", name, "!", MCP_STR(""));
    }
    TRY(ask_text(call, "user_name", "What is your name?", "name"));
    return MCP_INPUT_REQUIRED; /* also when the response was missing or invalid */
}

static mcp_status t_mrtr_sampling(mcp_call *call, void *user)
{
    (void)user;
    mcp_str answer;
    if (sampled(mcp_call_input_response(call, MCP_STR("capital_question")), &answer)) {
        return text4(call, "Sampling result: ", answer, "", MCP_STR(""));
    }
    TRY(ask_sampling(call, "capital_question", "What is the capital of France?", 100));
    return MCP_INPUT_REQUIRED;
}

static mcp_status t_mrtr_roots(mcp_call *call, void *user)
{
    (void)user;
    long n = roots_count(mcp_call_input_response(call, MCP_STR("client_roots")));
    if (n >= 0) {
        char buf[64];
        int len = snprintf(buf, sizeof buf, "Found %ld root(s)", n);
        mcp_str out;
        TRY(formatted(call, buf, sizeof buf, len, &out));
        return mcp_call_add_text(call, out);
    }
    TRY(ask_roots(call, "client_roots"));
    return MCP_INPUT_REQUIRED;
}

static mcp_status ask_confirm(mcp_call *call)
{
    return mcp_call_request_elicitation(
        call, MCP_STR("confirm"), MCP_STR("Please confirm"),
        json(call, "{\"type\":\"object\",\"properties\":{\"ok\":{\"type\":\"boolean\"}},"
                   "\"required\":[\"ok\"]}"));
}

static bool confirmed(const mcp_call *call)
{
    const mcp_json *r = mcp_call_input_response(call, MCP_STR("confirm"));
    bool ok = false;
    return mcp_json_get_bool(
               mcp_json_obj_get(mcp_json_obj_get(r, MCP_STR("content")), MCP_STR("ok")), &ok) ==
               MCP_OK &&
           ok;
}

static mcp_status t_mrtr_request_state(mcp_call *call, void *user)
{
    (void)user;
    if (state_is(call, "request-state") && confirmed(call)) {
        return text(call, "state-ok: requestState validated");
    }
    TRY(ask_confirm(call));
    TRY(set_state(call, "request-state"));
    return MCP_INPUT_REQUIRED;
}

static mcp_status t_mrtr_tampered(mcp_call *call, void *user)
{
    (void)user;
    /* The engine rejects altered state with -32602 before this runs. */
    if (state_is(call, "tamper-test") &&
        mcp_call_input_response(call, MCP_STR("confirm")) != NULL) {
        return text(call, "integrity-ok: state verified");
    }
    TRY(ask_confirm(call));
    TRY(set_state(call, "tamper-test"));
    return MCP_INPUT_REQUIRED;
}

static mcp_status t_mrtr_multiple(mcp_call *call, void *user)
{
    (void)user;
    mcp_str name;
    mcp_str greeting;
    long roots = roots_count(mcp_call_input_response(call, MCP_STR("client_roots")));
    if (state_is(call, "multiple-inputs") &&
        elicited(mcp_call_input_response(call, MCP_STR("user_name")), "name", &name) &&
        sampled(mcp_call_input_response(call, MCP_STR("greeting")), &greeting) && roots >= 0) {
        char buf[512];
        int n = snprintf(buf, sizeof buf, "Name: %.*s; Greeting: %.*s; Roots: %ld", (int)name.len,
                         name.ptr, (int)greeting.len, greeting.ptr, roots);
        mcp_str out;
        TRY(formatted(call, buf, sizeof buf, n, &out));
        return mcp_call_add_text(call, out);
    }
    TRY(ask_text(call, "user_name", "What is your name?", "name"));
    TRY(ask_sampling(call, "greeting", "Generate a greeting", 50));
    TRY(ask_roots(call, "client_roots"));
    TRY(set_state(call, "multiple-inputs"));
    return MCP_INPUT_REQUIRED;
}

static mcp_status t_mrtr_multi_round(mcp_call *call, void *user)
{
    (void)user;
    const void *data;
    size_t len;
    mcp_str value;
    if (mcp_call_state(call, &data, &len)) {
        mcp_str st = {data, len};
        if (mcp_str_eq(st, MCP_STR("round:1")) &&
            elicited(mcp_call_input_response(call, MCP_STR("step1")), "name", &value)) {
            char next[300];
            int n = snprintf(next, sizeof next, "round:2:%.*s", (int)value.len, value.ptr);
            mcp_str st_next;
            TRY(formatted(call, next, sizeof next, n, &st_next));
            TRY(ask_text(call, "step2", "Step 2: What is your favorite color?", "color"));
            TRY(mcp_call_set_state(call, st_next.ptr, st_next.len));
            return MCP_INPUT_REQUIRED;
        }
        if (st.len > 8 && memcmp(st.ptr, "round:2:", 8) == 0 &&
            elicited(mcp_call_input_response(call, MCP_STR("step2")), "color", &value)) {
            mcp_str name = {st.ptr + 8, st.len - 8};
            return text4(call, "Multi-round complete for ", name, " who likes ", value);
        }
    }
    TRY(ask_text(call, "step1", "Step 1: What is your name?", "name"));
    TRY(set_state(call, "round:1"));
    return MCP_INPUT_REQUIRED;
}

static mcp_status t_mrtr_capabilities(mcp_call *call, void *user)
{
    (void)user;
    /* Through the API, not params.inputResponses: in a legacy session the
       answers arrive as responses to real requests, not in the params. */
    static const char *const keys[] = {"elicit_input", "sample_input"};
    char buf[128];
    size_t n = 0;
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        if (mcp_call_input_response(call, mcp_str_from_cstr(keys[i])) != NULL) {
            n += (size_t)snprintf(buf + n, sizeof buf - n, "%s%s",
                                  n == 0 ? "capabilities-ok: received " : ",", keys[i]);
        }
    }
    if (n != 0) {
        return mcp_call_add_text(call, (mcp_str){buf, n});
    }
    bool any = false;
    /* Only ask for what the client declared. */
    if (mcp_call_client_has(call, MCP_CLIENT_CAP_ELICITATION_FORM)) {
        TRY(ask_text(call, "elicit_input", "Elicitation input", "value"));
        any = true;
    }
    if (mcp_call_client_has(call, MCP_CLIENT_CAP_SAMPLING)) {
        TRY(ask_sampling(call, "sample_input", "Sample request", 50));
        any = true;
    }
    if (!any) {
        return text(call, "No supported capabilities declared");
    }
    TRY(set_state(call, "capabilities-test"));
    return MCP_INPUT_REQUIRED;
}

/* ------------------------------------------------------------------------- */
/* Resources                                                                 */
/* ------------------------------------------------------------------------- */

static mcp_status r_static_text(mcp_call *call, void *user)
{
    (void)user;
    return mcp_call_add_resource_text(call, mcp_call_name(call), MCP_STR("text/plain"),
                                      MCP_STR("This is the content of the static text resource."));
}

static mcp_status r_static_binary(mcp_call *call, void *user)
{
    (void)user;
    return mcp_call_add_resource_blob(call, mcp_call_name(call), MCP_STR("image/png"), png_bytes,
                                      sizeof png_bytes);
}

static mcp_status r_template(mcp_call *call, void *user)
{
    (void)user;
    mcp_str id;
    TRY(mcp_call_uri_var(call, MCP_STR("id"), &id));
    mcp_json_builder *jb = mcp_call_builder(call);
    mcp_json_mut *o = mcp_json_mut_object(jb);
    char data[160];
    int n = snprintf(data, sizeof data, "Data for ID: %.*s", (int)id.len, id.ptr);
    mcp_str text_data;
    TRY(formatted(call, data, sizeof data, n, &text_data));
    TRY(mcp_json_mut_obj_put(jb, o, MCP_STR("id"), mcp_json_mut_string(jb, id)));
    TRY(mcp_json_mut_obj_put(jb, o, MCP_STR("templateTest"), mcp_json_mut_bool(jb, true)));
    TRY(mcp_json_mut_obj_put(jb, o, MCP_STR("data"), mcp_json_mut_string(jb, text_data)));
    char *out = NULL;
    size_t out_len = 0;
    TRY(mcp_json_mut_write(jb, o, NULL, &out, &out_len));
    mcp_status st = mcp_call_add_resource_text(
        call, mcp_call_name(call), MCP_STR("application/json"), (mcp_str){out, out_len});
    mcp_free(NULL, out);
    return st;
}

/* ------------------------------------------------------------------------- */
/* Prompts and completion                                                    */
/* ------------------------------------------------------------------------- */

static mcp_str arg(mcp_call *call, const char *name)
{
    mcp_str v = MCP_STR("");
    if (mcp_json_get_string(mcp_json_obj_get(mcp_call_arguments(call), mcp_str_from_cstr(name)),
                            &v) != MCP_OK) {
        v = MCP_STR("");
    }
    return v;
}

static mcp_status p_simple(mcp_call *call, void *user)
{
    (void)user;
    return mcp_call_add_message_text(call, MCP_ROLE_USER,
                                     MCP_STR("This is a simple prompt for testing."));
}

static mcp_status p_with_args(mcp_call *call, void *user)
{
    (void)user;
    mcp_str a = arg(call, "arg1");
    mcp_str b = arg(call, "arg2");
    char buf[512];
    int n = snprintf(buf, sizeof buf, "Prompt with arguments: arg1='%.*s', arg2='%.*s'", (int)a.len,
                     a.ptr, (int)b.len, b.ptr);
    mcp_str out;
    TRY(formatted(call, buf, sizeof buf, n, &out));
    return mcp_call_add_message_text(call, MCP_ROLE_USER, out);
}

static mcp_status p_embedded_resource(mcp_call *call, void *user)
{
    (void)user;
    mcp_json_builder *jb = mcp_call_builder(call);
    mcp_json_mut *res = mcp_json_mut_object(jb);
    TRY(mcp_json_mut_obj_put(jb, res, MCP_STR("uri"),
                             mcp_json_mut_string(jb, arg(call, "resourceUri"))));
    TRY(mcp_json_mut_obj_put(jb, res, MCP_STR("mimeType"),
                             mcp_json_mut_string(jb, MCP_STR("text/plain"))));
    TRY(mcp_json_mut_obj_put(jb, res, MCP_STR("text"),
                             mcp_json_mut_string(jb, MCP_STR("Embedded resource content for "
                                                             "testing."))));
    mcp_json_mut *block = mcp_json_mut_object(jb);
    TRY(mcp_json_mut_obj_put(jb, block, MCP_STR("type"),
                             mcp_json_mut_string(jb, MCP_STR("resource"))));
    TRY(mcp_json_mut_obj_put(jb, block, MCP_STR("resource"), res));
    TRY(mcp_call_add_message(call, MCP_ROLE_USER, block));
    return mcp_call_add_message_text(call, MCP_ROLE_USER,
                                     MCP_STR("Please process the embedded resource above."));
}

static mcp_status p_with_image(mcp_call *call, void *user)
{
    (void)user;
    TRY(add_message(call,
                    "{\"type\":\"image\",\"data\":\"" PNG_B64 "\",\"mimeType\":\"image/png\"}"));
    return mcp_call_add_message_text(call, MCP_ROLE_USER,
                                     MCP_STR("Please analyze the image above."));
}

static mcp_status p_mrtr(mcp_call *call, void *user)
{
    (void)user;
    mcp_str context;
    if (elicited(mcp_call_input_response(call, MCP_STR("user_context")), "context", &context)) {
        char buf[512];
        int n =
            snprintf(buf, sizeof buf, "Prompt with context: %.*s", (int)context.len, context.ptr);
        mcp_str out;
        TRY(formatted(call, buf, sizeof buf, n, &out));
        return mcp_call_add_message_text(call, MCP_ROLE_USER, out);
    }
    TRY(ask_text(call, "user_context", "What context should the prompt use?", "context"));
    return MCP_INPUT_REQUIRED;
}

static mcp_status complete(mcp_call *call, void *user)
{
    (void)user;
    static const char *const values[] = {"paris", "park", "party", "hello", "world"};
    mcp_str name;
    mcp_str prefix;
    mcp_call_completion_argument(call, &name, &prefix);
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        mcp_str v = mcp_str_from_cstr(values[i]);
        if (prefix.len <= v.len && memcmp(v.ptr, prefix.ptr, prefix.len) == 0) {
            TRY(mcp_call_add_completion(call, v));
        }
    }
    return MCP_OK;
}

/* ------------------------------------------------------------------------- */
/* Tasks extension fixtures                                                  */
/* ------------------------------------------------------------------------- */

/*
 * The tools the conformance suite's tasks-* scenarios call. A tool that runs
 * as a task hands its call to a worker thread and returns MCP_PENDING; the
 * worker finishes the call with mcp_call_complete(), which settles the task.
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
    mcp_call *call;
    job_kind kind;
    unsigned delay_ms;
} job;

static unsigned arg_seconds(mcp_call *call)
{
    double s = 0;
    if (mcp_json_get_double(mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("seconds")), &s) !=
            MCP_OK ||
        !(s > 0)) {
        return 0;
    }
    return s > 120 ? 120u : (unsigned)s;
}

static mcp_str arg_text(mcp_call *call, const char *name, const char *fallback)
{
    mcp_str v;
    if (mcp_json_get_string(mcp_json_obj_get(mcp_call_arguments(call), mcp_str_from_cstr(name)),
                            &v) != MCP_OK) {
        v = mcp_str_from_cstr(fallback);
    }
    return v;
}

static mcp_status compute_result(mcp_call *call)
{
    char secs[16];
    int n = snprintf(secs, sizeof secs, "%us", arg_seconds(call));
    return text4(call, "Computed ", arg_text(call, "label", "result"), " after ",
                 (mcp_str){secs, n > 0 ? (size_t)n : 0});
}

static mcp_status finish_job(const job *j)
{
    switch (j->kind) {
    case JOB_COMPUTE:
        return compute_result(j->call);
    case JOB_TOOL_ERROR:
        TRY(mcp_call_set_tool_error(j->call, true));
        return text(j->call, "The job failed");
    case JOB_PROTOCOL_ERROR:
        return mcp_call_fail(j->call, MCP_RPC_INTERNAL_ERROR, MCP_STR("Simulated internal failure"),
                             NULL);
    default: {
        mcp_str name = MCP_STR("stranger");
        (void)elicited(mcp_call_input_response(j->call, MCP_STR("user_name")), "name", &name);
        return text4(j->call, "Hello, ", name, "!", MCP_STR(""));
    }
    }
}

static void run_job(job *j)
{
    for (unsigned waited = 0; waited < j->delay_ms && !mcp_call_is_cancelled(j->call);
         waited += 50) {
        sleep_ms(50);
    }
    /* A cancelled task's outcome is dropped; say so anyway. */
    mcp_status st = mcp_call_is_cancelled(j->call) ? MCP_ERR_CANCELLED : finish_job(j);
    mcp_call_complete(j->call, st);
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

/* Runs the rest of a task on a worker thread: MCP_PENDING, or an error. */
static mcp_status start_job(mcp_call *call, job_kind kind, unsigned delay_ms)
{
    job *j = malloc(sizeof *j);
    if (j == NULL) {
        return MCP_ERR_NO_MEMORY;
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
        return MCP_ERR_INTERNAL;
    }
    return MCP_PENDING;
}

/* Becomes a task unless it is one already or the request cannot have one. */
static bool as_task(mcp_call *call)
{
    return mcp_call_task_id(call).len != 0 || mcp_call_create_task(call) == MCP_OK;
}

static mcp_status t_greet(mcp_call *call, void *user)
{
    (void)user;
    return text4(call, "Hello, ", arg_text(call, "name", "World"), "!", MCP_STR(""));
}

static mcp_status t_slow_compute(mcp_call *call, void *user)
{
    (void)user;
    unsigned secs = arg_seconds(call);
    if (as_task(call)) {
        return start_job(call, JOB_COMPUTE, secs * 1000u);
    }
    sleep_ms((secs < 5 ? secs : 5) * 1000u); /* without tasks: a short wait at most */
    return compute_result(call);
}

static mcp_status t_failing_job(mcp_call *call, void *user)
{
    (void)user;
    if (as_task(call)) {
        return start_job(call, JOB_TOOL_ERROR, 1000);
    }
    TRY(mcp_call_set_tool_error(call, true));
    return text(call, "The job failed");
}

static mcp_status t_protocol_error_job(mcp_call *call, void *user)
{
    (void)user;
    if (as_task(call)) {
        return start_job(call, JOB_PROTOCOL_ERROR, 500);
    }
    return mcp_call_fail(call, MCP_RPC_INTERNAL_ERROR, MCP_STR("Simulated internal failure"), NULL);
}

static mcp_status ask_delete(mcp_call *call, const char *key, mcp_str filename)
{
    char message[200];
    int n = snprintf(message, sizeof message, "Delete %.*s?", (int)filename.len, filename.ptr);
    mcp_str m;
    TRY(formatted(call, message, sizeof message, n, &m));
    return mcp_call_request_elicitation(
        call, mcp_str_from_cstr(key), m,
        json(call, "{\"type\":\"object\",\"properties\":{\"confirm\":{\"type\":\"boolean\"}},"
                   "\"required\":[\"confirm\"]}"));
}

/* Asks for a confirmation (as a task when it can), then reports the answer. */
static mcp_status t_confirm_delete(mcp_call *call, void *user)
{
    (void)user;
    mcp_str filename = arg_text(call, "filename", "file.txt");
    const mcp_json *resp = mcp_call_input_response(call, MCP_STR("confirm"));
    if (resp != NULL) {
        mcp_str action = {NULL, 0};
        bool yes = false;
        bool deleted =
            mcp_json_get_string(mcp_json_obj_get(resp, MCP_STR("action")), &action) == MCP_OK &&
            mcp_str_eq(action, MCP_STR("accept")) &&
            mcp_json_get_bool(
                mcp_json_obj_get(mcp_json_obj_get(resp, MCP_STR("content")), MCP_STR("confirm")),
                &yes) == MCP_OK &&
            yes;
        return text4(call, deleted ? "Deleted " : "Kept ", filename, "", MCP_STR(""));
    }
    (void)as_task(call);
    TRY(ask_delete(call, "confirm", filename));
    return MCP_INPUT_REQUIRED;
}

/* Two input requests at once; done when both are answered. */
static mcp_status t_multi_input(mcp_call *call, void *user)
{
    (void)user;
    mcp_str first;
    mcp_str second;
    bool have_first = elicited(mcp_call_input_response(call, MCP_STR("first")), "name", &first);
    bool have_second = elicited(mcp_call_input_response(call, MCP_STR("second")), "name", &second);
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
    return MCP_INPUT_REQUIRED;
}

/* Asks for a name in a multi round-trip request, then continues as a task. */
static mcp_status t_tool_with_task(mcp_call *call, void *user)
{
    (void)user;
    mcp_str name;
    if (!elicited(mcp_call_input_response(call, MCP_STR("user_name")), "name", &name)) {
        TRY(ask_text(call, "user_name", "What is your name?", "name"));
        return MCP_INPUT_REQUIRED;
    }
    if (as_task(call)) {
        return start_job(call, JOB_GREET, 200);
    }
    return text4(call, "Hello, ", name, "!", MCP_STR(""));
}

/* ------------------------------------------------------------------------- */
/* Registration                                                              */
/* ------------------------------------------------------------------------- */

static mcp_status tool(mcp_server *srv, const char *name, const char *description,
                       mcp_handler_fn fn, void *user)
{
    mcp_tool_def d = MCP_TOOL_DEF_INIT;
    d.name = mcp_str_from_cstr(name);
    d.description = mcp_str_from_cstr(description);
    d.fn = fn;
    d.user = user;
    return mcp_server_add_tool(srv, &d);
}

static mcp_status task_tool(mcp_server *srv, const char *name, const char *description,
                            const char *schema, mcp_task_support support, mcp_handler_fn fn)
{
    mcp_tool_def d = MCP_TOOL_DEF_INIT;
    d.name = mcp_str_from_cstr(name);
    d.description = mcp_str_from_cstr(description);
    d.input_schema = mcp_str_from_cstr(schema);
    d.task_support = support;
    d.fn = fn;
    return mcp_server_add_tool(srv, &d);
}

static mcp_status setup_tasks(mcp_server *srv)
{
    TRY(task_tool(srv, "greet", "Greets synchronously (never a task)",
                  "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}}}",
                  MCP_TASK_FORBIDDEN, t_greet));
    TRY(task_tool(srv, "slow_compute", "Sleeps for `seconds`, as a task when possible",
                  "{\"type\":\"object\",\"properties\":{\"seconds\":{\"type\":\"number\"},"
                  "\"label\":{\"type\":\"string\"}}}",
                  MCP_TASK_OPTIONAL, t_slow_compute));
    TRY(task_tool(srv, "failing_job", "A task that ends with a tool error", "", MCP_TASK_REQUIRED,
                  t_failing_job));
    TRY(task_tool(srv, "protocol_error_job", "A task that fails with a protocol error", "",
                  MCP_TASK_OPTIONAL, t_protocol_error_job));
    TRY(task_tool(srv, "confirm_delete", "Asks for a confirmation, as a task when possible",
                  "{\"type\":\"object\",\"properties\":{\"filename\":{\"type\":\"string\"}}}",
                  MCP_TASK_OPTIONAL, t_confirm_delete));
    TRY(task_tool(srv, "multi_input", "Asks two questions at once, as a task when possible", "",
                  MCP_TASK_OPTIONAL, t_multi_input));
    return task_tool(srv, "test_tool_with_task",
                     "Asks for a name in a multi round-trip request, then becomes a task", "",
                     MCP_TASK_REQUIRED, t_tool_with_task);
}

static mcp_status setup(mcp_server *srv)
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

    mcp_tool_def lt = MCP_TOOL_DEF_INIT;
    lt.name = MCP_STR("test_sampling");
    lt.description = MCP_STR("Asks the client's LLM for a completion");
    lt.input_schema = MCP_STR("{\"type\":\"object\",\"properties\":{\"prompt\":{\"type\":"
                              "\"string\",\"description\":\"The prompt to send to the LLM\"}},"
                              "\"required\":[\"prompt\"]}");
    lt.fn = t_sampling;
    TRY(mcp_server_add_tool(srv, &lt));
    lt.name = MCP_STR("test_elicitation");
    lt.description = MCP_STR("Asks the user for input");
    lt.input_schema = MCP_STR("{\"type\":\"object\",\"properties\":{\"message\":{\"type\":"
                              "\"string\",\"description\":\"The message to show the user\"}},"
                              "\"required\":[\"message\"]}");
    lt.fn = t_elicitation;
    TRY(mcp_server_add_tool(srv, &lt));
    TRY(tool(srv, "test_elicitation_sep1034_defaults",
             "Asks for input with defaults for every primitive type (SEP-1034)",
             t_elicitation_defaults, NULL));
    TRY(tool(srv, "test_elicitation_sep1330_enums",
             "Asks for input with every enum schema variant (SEP-1330)", t_elicitation_enums,
             NULL));

    mcp_tool_def ch = MCP_TOOL_DEF_INIT;
    ch.name = MCP_STR("test_custom_headers");
    ch.description = MCP_STR("Parameters mirrored into Mcp-Param-* headers (x-mcp-header)");
    ch.input_schema = MCP_STR("{\"type\":\"object\",\"properties\":{"
                              "\"region\":{\"type\":\"string\",\"x-mcp-header\":\"Region\"},"
                              "\"priority\":{\"type\":\"integer\",\"x-mcp-header\":\"Priority\"},"
                              "\"dryRun\":{\"type\":\"boolean\",\"x-mcp-header\":\"Dry-Run\"}},"
                              "\"required\":[\"region\"]}");
    ch.fn = t_custom_headers;
    TRY(mcp_server_add_tool(srv, &ch));

    mcp_tool_def js = MCP_TOOL_DEF_INIT;
    js.name = MCP_STR("json_schema_2020_12_tool");
    js.description = MCP_STR("Tool with JSON Schema 2020-12 features");
    js.input_schema = MCP_STR(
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
    TRY(mcp_server_add_tool(srv, &js));

    mcp_resource_def r = MCP_RESOURCE_DEF_INIT;
    r.uri = MCP_STR("test://static-text");
    r.name = MCP_STR("Static Text Resource");
    r.description = MCP_STR("A static text resource for testing");
    r.mime_type = MCP_STR("text/plain");
    r.fn = r_static_text;
    TRY(mcp_server_add_resource(srv, &r));
    r.uri = MCP_STR("test://watched-resource");
    r.name = MCP_STR("Watched Resource");
    r.description = MCP_STR("A resource clients may subscribe to");
    TRY(mcp_server_add_resource(srv, &r));
    r.uri = MCP_STR("test://static-binary");
    r.name = MCP_STR("Static Binary Resource");
    r.description = MCP_STR("A static binary resource (image) for testing");
    r.mime_type = MCP_STR("image/png");
    r.fn = r_static_binary;
    TRY(mcp_server_add_resource(srv, &r));

    mcp_resource_template_def rt = MCP_RESOURCE_TEMPLATE_DEF_INIT;
    rt.uri_template = MCP_STR("test://template/{id}/data");
    rt.name = MCP_STR("Resource Template");
    rt.description = MCP_STR("A resource template with a parameter");
    rt.mime_type = MCP_STR("application/json");
    rt.fn = r_template;
    TRY(mcp_server_add_resource_template(srv, &rt));

    mcp_prompt_def p = MCP_PROMPT_DEF_INIT;
    p.name = MCP_STR("test_simple_prompt");
    p.description = MCP_STR("A simple prompt without arguments");
    p.fn = p_simple;
    TRY(mcp_server_add_prompt(srv, &p));

    static const mcp_prompt_arg two_args[] = {
        {MCP_STR_INIT("arg1"), {NULL, 0}, MCP_STR_INIT("First test argument"), true},
        {MCP_STR_INIT("arg2"), {NULL, 0}, MCP_STR_INIT("Second test argument"), true}};
    p.name = MCP_STR("test_prompt_with_arguments");
    p.description = MCP_STR("A prompt with required arguments");
    p.args = two_args;
    p.arg_count = 2;
    p.fn = p_with_args;
    TRY(mcp_server_add_prompt(srv, &p));

    static const mcp_prompt_arg uri_arg[] = {{MCP_STR_INIT("resourceUri"),
                                              {NULL, 0},
                                              MCP_STR_INIT("URI of the resource to embed"),
                                              true}};
    p.name = MCP_STR("test_prompt_with_embedded_resource");
    p.description = MCP_STR("A prompt that includes an embedded resource");
    p.args = uri_arg;
    p.arg_count = 1;
    p.fn = p_embedded_resource;
    TRY(mcp_server_add_prompt(srv, &p));

    p.name = MCP_STR("test_prompt_with_image");
    p.description = MCP_STR("A prompt that includes image content");
    p.args = NULL;
    p.arg_count = 0;
    p.fn = p_with_image;
    TRY(mcp_server_add_prompt(srv, &p));

    p.name = MCP_STR("test_input_required_result_prompt");
    p.description = MCP_STR("MRTR: prompt that requires elicitation input");
    p.fn = p_mrtr;
    TRY(mcp_server_add_prompt(srv, &p));

    TRY(setup_tasks(srv));
    return mcp_server_set_completion(srv, complete, NULL);
}

static void on_signal(int sig)
{
    (void)sig;
    mcp_http_server_stop(g_http); /* async-signal-safe */
}

int main(int argc, char **argv)
{
    mcp_http_server_options ho = MCP_HTTP_SERVER_OPTIONS_INIT;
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

    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("libmcp-everything-server");
    o.info.version = MCP_STR("0.1.0");
    o.instructions = MCP_STR("Conformance test server for libmcp.");
    o.logging = true;
    o.list_changed = MCP_LIST_TOOLS | MCP_LIST_PROMPTS | MCP_LIST_RESOURCES;
    o.resource_updates = true;
    o.list_cache = (mcp_cache_hint){300000, MCP_CACHE_PUBLIC};
    o.discover_cache = (mcp_cache_hint){300000, MCP_CACHE_PUBLIC};
    mcp_task_options to = MCP_TASK_OPTIONS_INIT;
    to.poll_interval_ms = 200;
    o.tasks = &to;

    mcp_server *srv = NULL;
    mcp_status st = mcp_server_create(&o, &srv);
    if (st == MCP_OK) {
        st = setup(srv);
    }
    if (st == MCP_OK) {
        st = mcp_server_start(srv);
    }
    if (st == MCP_OK) {
        st = mcp_http_server_create(srv, &ho, &g_http);
    }
    if (st == MCP_OK) {
        (void)signal(SIGINT, on_signal);
        (void)signal(SIGTERM, on_signal);
        fprintf(stderr, "everything_server: listening on http://%s:%u/mcp\n",
                ho.host != NULL ? ho.host : "127.0.0.1", (unsigned)mcp_http_server_port(g_http));
        st = mcp_http_server_run(g_http);
        /* The handlers must not reach the server once it is freed. */
        (void)signal(SIGINT, SIG_DFL);
        (void)signal(SIGTERM, SIG_DFL);
        mcp_http_server *hs = g_http;
        g_http = NULL;
        mcp_http_server_destroy(hs);
    }
    if (srv != NULL) {
        mcp_server_end_subscriptions(srv);
        /* Workers stop early on cancellation; the server outlives them. */
        mcp_server_cancel_tasks(srv);
        while (workers_now() != 0) {
            sleep_ms(10);
        }
    }
    mcp_server_destroy(srv);
    if (st != MCP_OK) {
        fprintf(stderr, "everything_server: %s\n", mcp_status_str(st));
        return 1;
    }
    return 0;
}
