/* SPDX-License-Identifier: Apache-2.0 */
/*
 * A client that exercises a server the way the MCP conformance suite expects:
 *
 *   everything_client [--protocol-version V] <url>                 Streamable HTTP
 *   everything_client [--protocol-version V] --stdio <cmd> [args]  a stdio server
 *
 * --protocol-version pins one version (no era probe), e.g. 2025-11-25.
 *
 * It probes the server with `server/discover` (falling back to the legacy
 * `initialize` handshake for a 2025-era server), lists the tools and calls
 * each one (with the
 * calls from MCP_CONFORMANCE_CONTEXT's "toolCalls" if present, otherwise with
 * arguments made up from the input schema), then reads every resource and
 * gets every prompt the server offers. Elicitations are accepted with the
 * schema's defaults, sampling gets a canned answer and roots an empty list.
 * Progress goes to stderr; the exit status is 0 unless the server could not
 * be reached.
 *
 * Over HTTP it authorizes when the server asks (kamak/oauth.h). The suite's
 * authorization servers approve at once, so "showing" the authorization URL
 * is a GET whose redirect is taken from the Location header. The client
 * offers the suite's Client ID Metadata Document URL, and uses the
 * pre-registered credentials of MCP_CONFORMANCE_CONTEXT ("client_id",
 * "client_secret", "issuer") when present.
 */
/* The conformance scenarios include deprecated features (sampling, roots). */
#define KAMAK_NO_DEPRECATION_WARNINGS

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kamak/kamak.h"

#if KAMAK_HAS_HTTP_CLIENT
#  include <curl/curl.h>
#endif

/* ---- Small JSON helpers ------------------------------------------------------ */

static kamak_str str_of(const kamak_json *v)
{
    kamak_str s = {NULL, 0};
    if (kamak_json_get_string(v, &s) != KAMAK_OK) {
        s = (kamak_str){NULL, 0};
    }
    return s;
}

static char *write_mut(kamak_json_builder *b, kamak_json_mut *v)
{
    char *text = NULL;
    size_t len = 0;
    if (kamak_json_mut_write(b, v, NULL, &text, &len) != KAMAK_OK) {
        return NULL;
    }
    return text;
}

/* A value for a property: its default, else something of the right type. */
static kamak_json_mut *sample_value(kamak_json_builder *b, const kamak_json *schema)
{
    const kamak_json *def = kamak_json_obj_get(schema, KAMAK_STR("default"));
    if (def != NULL) {
        return kamak_json_mut_copy(b, def);
    }
    const kamak_json *en = kamak_json_obj_get(schema, KAMAK_STR("enum"));
    if (kamak_json_size(en) != 0) {
        return kamak_json_mut_copy(b, kamak_json_arr_get(en, 0));
    }
    kamak_str type = str_of(kamak_json_obj_get(schema, KAMAK_STR("type")));
    if (kamak_str_eq(type, KAMAK_STR("boolean"))) {
        return kamak_json_mut_bool(b, true);
    }
    if (kamak_str_eq(type, KAMAK_STR("integer")) || kamak_str_eq(type, KAMAK_STR("number"))) {
        return kamak_json_mut_int64(b, 1);
    }
    if (kamak_str_eq(type, KAMAK_STR("array"))) {
        return kamak_json_mut_array(b);
    }
    if (kamak_str_eq(type, KAMAK_STR("object"))) {
        return kamak_json_mut_object(b);
    }
    return kamak_json_mut_string(b, KAMAK_STR("test"));
}

/* An object with a value for each property (all of them, or just the required ones). */
static char *sample_object(const kamak_json *schema, bool all)
{
    kamak_json_builder *b = NULL;
    if (kamak_json_builder_create(NULL, &b) != KAMAK_OK) {
        return NULL;
    }
    kamak_json_mut *obj = kamak_json_mut_object(b);
    const kamak_json *props = kamak_json_obj_get(schema, KAMAK_STR("properties"));
    const kamak_json *required = kamak_json_obj_get(schema, KAMAK_STR("required"));
    kamak_json_iter it;
    const kamak_json *p;
    kamak_str name;
    if (kamak_json_obj_iter_init(props, &it)) {
        while ((p = kamak_json_obj_iter_next(&it, &name)) != NULL) {
            bool want = all;
            kamak_json_iter ri;
            const kamak_json *r;
            if (!want && kamak_json_arr_iter_init(required, &ri)) {
                while ((r = kamak_json_arr_iter_next(&ri)) != NULL) {
                    want = want || kamak_str_eq(str_of(r), name);
                }
            }
            if (want && kamak_json_mut_obj_put(b, obj, name, sample_value(b, p)) != KAMAK_OK) {
                break;
            }
        }
    }
    char *text = write_mut(b, obj);
    kamak_json_builder_free(b);
    return text;
}

/* ---- Input requests ------------------------------------------------------------ */

static kamak_status on_elicit(kamak_client_input *in, void *user)
{
    (void)user;
    const kamak_json *schema =
        kamak_json_obj_get(kamak_client_input_params(in), KAMAK_STR("requestedSchema"));
    char *content = sample_object(schema, true);
    if (content == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    size_t n = strlen(content) + 64;
    char *result = malloc(n);
    kamak_status st = KAMAK_ERR_NO_MEMORY;
    if (result != NULL) {
        snprintf(result, n, "{\"action\":\"accept\",\"content\":%s}", content);
        st = kamak_client_input_respond(in, kamak_str_from_cstr(result));
    }
    fprintf(stderr, "elicitation answered: %s\n", content);
    free(result);
    kamak_free(NULL, content);
    return st;
}

static kamak_status on_sample(kamak_client_input *in, void *user)
{
    (void)user;
    return kamak_client_input_respond(
        in, KAMAK_STR("{\"role\":\"assistant\",\"content\":{\"type\":\"text\",\"text\":"
                      "\"This is a canned answer.\"},\"model\":\"libkamak-everything-client\","
                      "\"stopReason\":\"endTurn\"}"));
}

static kamak_status on_roots(kamak_client_input *in, void *user)
{
    (void)user;
    return kamak_client_input_respond(in, KAMAK_STR("{\"roots\":[]}"));
}

static void on_warning(void *user, kamak_str message)
{
    (void)user;
    fprintf(stderr, "warning: %.*s\n", (int)message.len, message.ptr);
}

static void on_progress(kamak_client_request *rq, double progress, double total, kamak_str message,
                        void *user)
{
    (void)rq;
    (void)user;
    fprintf(stderr, "progress %g/%g %.*s\n", progress, total, (int)message.len, message.ptr);
}

/* ---- Requests -------------------------------------------------------------------- */

static kamak_status report(kamak_client_request *rq, const char *what)
{
    kamak_status st = kamak_client_wait(rq);
    if (st == KAMAK_ERR_RPC) {
        kamak_str msg =
            str_of(kamak_json_obj_get(kamak_client_request_error(rq), KAMAK_STR("message")));
        fprintf(stderr, "%s: error %lld: %.*s\n", what,
                (long long)kamak_client_request_error_code(rq), (int)msg.len, msg.ptr);
    } else {
        fprintf(stderr, "%s: %s\n", what, kamak_status_str(st));
    }
    return st;
}

static void call_tool(kamak_client *c, kamak_str name, kamak_str args)
{
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_progress;
    kamak_client_request *rq = NULL;
    char what[256];
    snprintf(what, sizeof what, "tools/call %.*s", (int)name.len, name.ptr);
    if (kamak_client_call_tool(c, name, args, &o, &rq) == KAMAK_OK) {
        (void)report(rq, what);
    }
    kamak_client_request_free(rq);
}

/* Lists every page of tools, then calls each tool (or the scripted calls). */
static void exercise_tools(kamak_client *c, const kamak_json *scripted)
{
    kamak_json_iter it;
    char cursor[512] = "";
    for (int page = 0; page < 100; page++) {
        kamak_client_request *rq = NULL;
        if (kamak_client_list_tools(c, kamak_str_from_cstr(cursor), NULL, &rq) != KAMAK_OK ||
            report(rq, "tools/list") != KAMAK_OK) {
            kamak_client_request_free(rq);
            break;
        }
        const kamak_json *res = kamak_client_request_result(rq);
        const kamak_json *tool;
        if (scripted == NULL &&
            kamak_json_arr_iter_init(kamak_json_obj_get(res, KAMAK_STR("tools")), &it)) {
            while ((tool = kamak_json_arr_iter_next(&it)) != NULL) {
                char *args =
                    sample_object(kamak_json_obj_get(tool, KAMAK_STR("inputSchema")), false);
                call_tool(c, str_of(kamak_json_obj_get(tool, KAMAK_STR("name"))),
                          kamak_str_from_cstr(args != NULL ? args : "{}"));
                kamak_free(NULL, args);
            }
        }
        kamak_str next = str_of(kamak_json_obj_get(res, KAMAK_STR("nextCursor")));
        bool more = next.len != 0 && next.len < sizeof cursor;
        if (more) {
            memcpy(cursor, next.ptr, next.len);
            cursor[next.len] = '\0';
        }
        kamak_client_request_free(rq);
        if (!more) {
            break;
        }
    }
    /* Scripted calls come after the listing: their Mcp-Param-* headers need the schemas. */
    const kamak_json *call;
    if (kamak_json_arr_iter_init(scripted, &it)) {
        while ((call = kamak_json_arr_iter_next(&it)) != NULL) {
            char *args = NULL;
            size_t len = 0;
            const kamak_json *a = kamak_json_obj_get(call, KAMAK_STR("arguments"));
            if (a != NULL && kamak_json_write(a, NULL, &args, &len) != KAMAK_OK) {
                continue;
            }
            call_tool(c, str_of(kamak_json_obj_get(call, KAMAK_STR("name"))),
                      (kamak_str){args, len});
            kamak_free(NULL, args);
        }
    }
}

static void exercise_resources(kamak_client *c)
{
    kamak_client_request *rq = NULL;
    if (kamak_client_list_resources(c, KAMAK_STR(""), NULL, &rq) == KAMAK_OK &&
        report(rq, "resources/list") == KAMAK_OK) {
        kamak_json_iter it;
        const kamak_json *r;
        if (kamak_json_arr_iter_init(
                kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("resources")), &it)) {
            while ((r = kamak_json_arr_iter_next(&it)) != NULL) {
                kamak_client_request *read = NULL;
                if (kamak_client_read_resource(c, str_of(kamak_json_obj_get(r, KAMAK_STR("uri"))),
                                               NULL, &read) == KAMAK_OK) {
                    (void)report(read, "resources/read");
                }
                kamak_client_request_free(read);
            }
        }
    }
    kamak_client_request_free(rq);
}

static void exercise_prompts(kamak_client *c)
{
    kamak_client_request *rq = NULL;
    if (kamak_client_list_prompts(c, KAMAK_STR(""), NULL, &rq) == KAMAK_OK &&
        report(rq, "prompts/list") == KAMAK_OK) {
        kamak_json_iter it;
        const kamak_json *p;
        if (kamak_json_arr_iter_init(
                kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("prompts")), &it)) {
            while ((p = kamak_json_arr_iter_next(&it)) != NULL) {
                /* Arguments: every declared argument gets a value. */
                kamak_json_builder *b = NULL;
                char *args = NULL;
                if (kamak_json_builder_create(NULL, &b) == KAMAK_OK) {
                    kamak_json_mut *obj = kamak_json_mut_object(b);
                    kamak_json_iter ai;
                    const kamak_json *a;
                    if (kamak_json_arr_iter_init(kamak_json_obj_get(p, KAMAK_STR("arguments")),
                                                 &ai)) {
                        while ((a = kamak_json_arr_iter_next(&ai)) != NULL) {
                            if (kamak_json_mut_obj_put(
                                    b, obj, str_of(kamak_json_obj_get(a, KAMAK_STR("name"))),
                                    kamak_json_mut_string(b, KAMAK_STR("test"))) != KAMAK_OK) {
                                break;
                            }
                        }
                    }
                    args = write_mut(b, obj);
                    kamak_json_builder_free(b);
                }
                kamak_client_request *get = NULL;
                if (kamak_client_get_prompt(c, str_of(kamak_json_obj_get(p, KAMAK_STR("name"))),
                                            kamak_str_from_cstr(args != NULL ? args : ""), NULL,
                                            &get) == KAMAK_OK) {
                    (void)report(get, "prompts/get");
                }
                kamak_client_request_free(get);
                kamak_free(NULL, args);
            }
        }
    }
    kamak_client_request_free(rq);
}

/* ---- Authorization ---------------------------------------------------------------- */

#if KAMAK_HAS_HTTP_CLIENT
static size_t discard(char *data, size_t size, size_t n, void *user)
{
    (void)data;
    (void)user;
    return size * n;
}

static kamak_status headless_authorize(void *user, const char *url, const char *redirect_uri,
                                       char *out, size_t cap)
{
    (void)user;
    (void)redirect_uri;
    fprintf(stderr, "authorize: %s\n", url);
    CURL *e = curl_easy_init();
    if (e == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak_status st = KAMAK_ERR_IO;
    char *location = NULL;
    if (curl_easy_setopt(e, CURLOPT_URL, url) == CURLE_OK &&
        curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 0L) == CURLE_OK &&
        curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, discard) == CURLE_OK &&
        curl_easy_setopt(e, CURLOPT_TIMEOUT_MS, 10000L) == CURLE_OK &&
        curl_easy_perform(e) == CURLE_OK &&
        curl_easy_getinfo(e, CURLINFO_REDIRECT_URL, &location) == CURLE_OK && location != NULL) {
        size_t n = strlen(location);
        st = n < cap ? KAMAK_OK : KAMAK_ERR_BUFFER_TOO_SMALL;
        if (st == KAMAK_OK) {
            memcpy(out, location, n + 1);
        }
    }
    curl_easy_cleanup(e);
    return st;
}

static void on_oauth_log(void *user, const char *message)
{
    (void)user;
    fprintf(stderr, "oauth: %s\n", message);
}

/* NUL-terminated copies of a context member (string), or NULL. */
static char *context_string(const kamak_json_doc *ctx, const char *key)
{
    kamak_str s = str_of(kamak_json_obj_get(kamak_json_doc_root(ctx), kamak_str_from_cstr(key)));
    if (s.ptr == NULL) {
        return NULL;
    }
    char *p = malloc(s.len + 1);
    if (p != NULL) {
        memcpy(p, s.ptr, s.len + 1);
    }
    return p;
}
#endif

/* ---- main ----------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    kamak_str pinned = {NULL, 0};
    if (argc >= 3 && strcmp(argv[1], "--protocol-version") == 0) {
        pinned = kamak_str_from_cstr(argv[2]);
        argv += 2;
        argc -= 2;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: %s [--protocol-version V] <url> | --stdio <command> [args...]\n",
                argv[0]);
        return 2;
    }
    const char *scenario = getenv("MCP_CONFORMANCE_SCENARIO");
    const char *context = getenv("MCP_CONFORMANCE_CONTEXT");
    fprintf(stderr, "scenario: %s\n", scenario != NULL ? scenario : "(none)");
    kamak_json_doc *ctx = NULL;
    if (context != NULL &&
        kamak_json_parse(context, strlen(context), NULL, NULL, &ctx, NULL) != KAMAK_OK) {
        ctx = NULL;
    }
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    kamak_status st;
    kamak_oauth_client *oauth = NULL;
    if (strcmp(argv[1], "--stdio") == 0) {
        if (argc < 3) {
            fprintf(stderr, "--stdio needs a command\n");
            return 2;
        }
        kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
        so.argv = (const char *const *)(argv + 2);
        st = kamak_stdio_client_transport_create(&so, &tr);
    } else {
        kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
        ho.url = argv[argc - 1];
#if KAMAK_HAS_HTTP_CLIENT
        char *id = context_string(ctx, "client_id");
        char *secret = context_string(ctx, "client_secret");
        char *issuer = context_string(ctx, "issuer");
        kamak_oauth_credentials pre = KAMAK_OAUTH_CREDENTIALS_INIT;
        pre.issuer = issuer;
        pre.client_id = id;
        pre.client_secret = secret;
        const kamak_oauth_credentials *pre_list[] = {&pre};
        kamak_oauth_client_options oo = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
        oo.redirect_uri = "http://localhost:3000/callback";
        oo.authorize = headless_authorize;
        oo.client_name = "libkamak-everything-client";
        oo.client_metadata_url = "https://conformance-test.local/client-metadata.json";
        oo.offline_access = true;
        oo.log = on_oauth_log;
        if (id != NULL && issuer != NULL) {
            oo.credentials = pre_list;
            oo.credential_count = 1;
        }
        st = kamak_oauth_client_create(&oo, &oauth);
        free(id);
        free(secret);
        free(issuer);
        if (st != KAMAK_OK) {
            fprintf(stderr, "cannot create the OAuth client: %s\n", kamak_status_str(st));
            return 1;
        }
        ho.oauth = oauth;
#endif
        st = kamak_http_client_transport_create(&ho, &tr);
    }
    if (st != KAMAK_OK) {
        fprintf(stderr, "cannot create the transport: %s\n", kamak_status_str(st));
        return 1;
    }
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("libkamak-everything-client");
    o.info.version = kamak_str_from_cstr(kamak_version_string());
    o.on_elicit = on_elicit;
    o.on_sample = on_sample;
    o.on_roots = on_roots;
    o.on_warning = on_warning;
    o.request_timeout_ms = 20000;
    if (pinned.len != 0) {
        o.versions = &pinned;
        o.version_count = 1;
    }
    kamak_client *c = NULL;
    if ((st = kamak_client_create(&o, &tr, &c)) != KAMAK_OK) {
        fprintf(stderr, "cannot create the client: %s\n", kamak_status_str(st));
        return 1;
    }
    /*
     * Probe the server: modern servers MUST implement server/discover. For a
     * legacy server it fails with KAMAK_ERR_UNSUPPORTED and the engine has run
     * the initialize handshake instead; either way it knows the capabilities.
     */
    kamak_client_request *rq = NULL;
    st = kamak_client_discover(c, NULL, &rq);
    if (st == KAMAK_OK) {
        st = report(rq, "server/discover");
    }
    if (st == KAMAK_ERR_UNSUPPORTED) {
        kamak_client_request *ping = NULL;
        st = kamak_client_ping(c, NULL, &ping); /* waits for the handshake */
        if (st == KAMAK_OK) {
            st = report(ping, "ping");
        }
        kamak_client_request_free(ping);
    }
    kamak_str version = kamak_client_protocol_version(c);
    fprintf(stderr, "protocol version: %.*s\n", (int)version.len, version.ptr);
    const kamak_json *caps = kamak_client_server_capabilities(c);
    int code =
        st == KAMAK_ERR_IO || st == KAMAK_ERR_TIMEOUT || st == KAMAK_ERR_UNAUTHORIZED ? 1 : 0;
    if (code == 0) {
        if (caps == NULL || kamak_json_obj_get(caps, KAMAK_STR("tools")) != NULL) {
            exercise_tools(c, kamak_json_obj_get(kamak_json_doc_root(ctx), KAMAK_STR("toolCalls")));
        }
        if (caps == NULL || kamak_json_obj_get(caps, KAMAK_STR("resources")) != NULL) {
            exercise_resources(c);
        }
        if (caps == NULL || kamak_json_obj_get(caps, KAMAK_STR("prompts")) != NULL) {
            exercise_prompts(c);
        }
    }
    kamak_client_request_free(rq);
    kamak_json_doc_free(ctx);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oauth);
    return code;
}
