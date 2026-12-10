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
 * Over HTTP it authorizes when the server asks (mcp/oauth.h). The suite's
 * authorization servers approve at once, so "showing" the authorization URL
 * is a GET whose redirect is taken from the Location header. The client
 * offers the suite's Client ID Metadata Document URL, and uses the
 * pre-registered credentials of MCP_CONFORMANCE_CONTEXT ("client_id",
 * "client_secret", "issuer") when present.
 */
/* The conformance scenarios include deprecated features (sampling, roots). */
#define MCP_NO_DEPRECATION_WARNINGS

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp/mcp.h"

#if MCP_HAS_HTTP_CLIENT
#  include <curl/curl.h>
#endif

/* ---- Small JSON helpers ------------------------------------------------------ */

static mcp_str str_of(const mcp_json *v)
{
    mcp_str s = {NULL, 0};
    if (mcp_json_get_string(v, &s) != MCP_OK) {
        s = (mcp_str){NULL, 0};
    }
    return s;
}

static char *write_mut(mcp_json_builder *b, mcp_json_mut *v)
{
    char *text = NULL;
    size_t len = 0;
    if (mcp_json_mut_write(b, v, NULL, &text, &len) != MCP_OK) {
        return NULL;
    }
    return text;
}

/* A value for a property: its default, else something of the right type. */
static mcp_json_mut *sample_value(mcp_json_builder *b, const mcp_json *schema)
{
    const mcp_json *def = mcp_json_obj_get(schema, MCP_STR("default"));
    if (def != NULL) {
        return mcp_json_mut_copy(b, def);
    }
    const mcp_json *en = mcp_json_obj_get(schema, MCP_STR("enum"));
    if (mcp_json_size(en) != 0) {
        return mcp_json_mut_copy(b, mcp_json_arr_get(en, 0));
    }
    mcp_str type = str_of(mcp_json_obj_get(schema, MCP_STR("type")));
    if (mcp_str_eq(type, MCP_STR("boolean"))) {
        return mcp_json_mut_bool(b, true);
    }
    if (mcp_str_eq(type, MCP_STR("integer")) || mcp_str_eq(type, MCP_STR("number"))) {
        return mcp_json_mut_int64(b, 1);
    }
    if (mcp_str_eq(type, MCP_STR("array"))) {
        return mcp_json_mut_array(b);
    }
    if (mcp_str_eq(type, MCP_STR("object"))) {
        return mcp_json_mut_object(b);
    }
    return mcp_json_mut_string(b, MCP_STR("test"));
}

/* An object with a value for each property (all of them, or just the required ones). */
static char *sample_object(const mcp_json *schema, bool all)
{
    mcp_json_builder *b = NULL;
    if (mcp_json_builder_create(NULL, &b) != MCP_OK) {
        return NULL;
    }
    mcp_json_mut *obj = mcp_json_mut_object(b);
    const mcp_json *props = mcp_json_obj_get(schema, MCP_STR("properties"));
    const mcp_json *required = mcp_json_obj_get(schema, MCP_STR("required"));
    mcp_json_iter it;
    const mcp_json *p;
    mcp_str name;
    if (mcp_json_obj_iter_init(props, &it)) {
        while ((p = mcp_json_obj_iter_next(&it, &name)) != NULL) {
            bool want = all;
            mcp_json_iter ri;
            const mcp_json *r;
            if (!want && mcp_json_arr_iter_init(required, &ri)) {
                while ((r = mcp_json_arr_iter_next(&ri)) != NULL) {
                    want = want || mcp_str_eq(str_of(r), name);
                }
            }
            if (want && mcp_json_mut_obj_put(b, obj, name, sample_value(b, p)) != MCP_OK) {
                break;
            }
        }
    }
    char *text = write_mut(b, obj);
    mcp_json_builder_free(b);
    return text;
}

/* ---- Input requests ------------------------------------------------------------ */

static mcp_status on_elicit(mcp_client_input *in, void *user)
{
    (void)user;
    const mcp_json *schema =
        mcp_json_obj_get(mcp_client_input_params(in), MCP_STR("requestedSchema"));
    char *content = sample_object(schema, true);
    if (content == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    size_t n = strlen(content) + 64;
    char *result = malloc(n);
    mcp_status st = MCP_ERR_NO_MEMORY;
    if (result != NULL) {
        snprintf(result, n, "{\"action\":\"accept\",\"content\":%s}", content);
        st = mcp_client_input_respond(in, mcp_str_from_cstr(result));
    }
    fprintf(stderr, "elicitation answered: %s\n", content);
    free(result);
    mcp_free(NULL, content);
    return st;
}

static mcp_status on_sample(mcp_client_input *in, void *user)
{
    (void)user;
    return mcp_client_input_respond(
        in, MCP_STR("{\"role\":\"assistant\",\"content\":{\"type\":\"text\",\"text\":"
                    "\"This is a canned answer.\"},\"model\":\"libmcp-everything-client\","
                    "\"stopReason\":\"endTurn\"}"));
}

static mcp_status on_roots(mcp_client_input *in, void *user)
{
    (void)user;
    return mcp_client_input_respond(in, MCP_STR("{\"roots\":[]}"));
}

static void on_warning(void *user, mcp_str message)
{
    (void)user;
    fprintf(stderr, "warning: %.*s\n", (int)message.len, message.ptr);
}

static void on_progress(mcp_client_request *rq, double progress, double total, mcp_str message,
                        void *user)
{
    (void)rq;
    (void)user;
    fprintf(stderr, "progress %g/%g %.*s\n", progress, total, (int)message.len, message.ptr);
}

/* ---- Requests -------------------------------------------------------------------- */

static mcp_status report(mcp_client_request *rq, const char *what)
{
    mcp_status st = mcp_client_wait(rq);
    if (st == MCP_ERR_RPC) {
        mcp_str msg = str_of(mcp_json_obj_get(mcp_client_request_error(rq), MCP_STR("message")));
        fprintf(stderr, "%s: error %lld: %.*s\n", what,
                (long long)mcp_client_request_error_code(rq), (int)msg.len, msg.ptr);
    } else {
        fprintf(stderr, "%s: %s\n", what, mcp_status_str(st));
    }
    return st;
}

static void call_tool(mcp_client *c, mcp_str name, mcp_str args)
{
    mcp_client_request_options o = MCP_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_progress;
    mcp_client_request *rq = NULL;
    char what[256];
    snprintf(what, sizeof what, "tools/call %.*s", (int)name.len, name.ptr);
    if (mcp_client_call_tool(c, name, args, &o, &rq) == MCP_OK) {
        (void)report(rq, what);
    }
    mcp_client_request_free(rq);
}

/* Lists every page of tools, then calls each tool (or the scripted calls). */
static void exercise_tools(mcp_client *c, const mcp_json *scripted)
{
    mcp_json_iter it;
    char cursor[512] = "";
    for (int page = 0; page < 100; page++) {
        mcp_client_request *rq = NULL;
        if (mcp_client_list_tools(c, mcp_str_from_cstr(cursor), NULL, &rq) != MCP_OK ||
            report(rq, "tools/list") != MCP_OK) {
            mcp_client_request_free(rq);
            break;
        }
        const mcp_json *res = mcp_client_request_result(rq);
        const mcp_json *tool;
        if (scripted == NULL &&
            mcp_json_arr_iter_init(mcp_json_obj_get(res, MCP_STR("tools")), &it)) {
            while ((tool = mcp_json_arr_iter_next(&it)) != NULL) {
                char *args = sample_object(mcp_json_obj_get(tool, MCP_STR("inputSchema")), false);
                call_tool(c, str_of(mcp_json_obj_get(tool, MCP_STR("name"))),
                          mcp_str_from_cstr(args != NULL ? args : "{}"));
                mcp_free(NULL, args);
            }
        }
        mcp_str next = str_of(mcp_json_obj_get(res, MCP_STR("nextCursor")));
        bool more = next.len != 0 && next.len < sizeof cursor;
        if (more) {
            memcpy(cursor, next.ptr, next.len);
            cursor[next.len] = '\0';
        }
        mcp_client_request_free(rq);
        if (!more) {
            break;
        }
    }
    /* Scripted calls come after the listing: their Mcp-Param-* headers need the schemas. */
    const mcp_json *call;
    if (mcp_json_arr_iter_init(scripted, &it)) {
        while ((call = mcp_json_arr_iter_next(&it)) != NULL) {
            char *args = NULL;
            size_t len = 0;
            const mcp_json *a = mcp_json_obj_get(call, MCP_STR("arguments"));
            if (a != NULL && mcp_json_write(a, NULL, &args, &len) != MCP_OK) {
                continue;
            }
            call_tool(c, str_of(mcp_json_obj_get(call, MCP_STR("name"))), (mcp_str){args, len});
            mcp_free(NULL, args);
        }
    }
}

static void exercise_resources(mcp_client *c)
{
    mcp_client_request *rq = NULL;
    if (mcp_client_list_resources(c, MCP_STR(""), NULL, &rq) == MCP_OK &&
        report(rq, "resources/list") == MCP_OK) {
        mcp_json_iter it;
        const mcp_json *r;
        if (mcp_json_arr_iter_init(
                mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("resources")), &it)) {
            while ((r = mcp_json_arr_iter_next(&it)) != NULL) {
                mcp_client_request *read = NULL;
                if (mcp_client_read_resource(c, str_of(mcp_json_obj_get(r, MCP_STR("uri"))), NULL,
                                             &read) == MCP_OK) {
                    (void)report(read, "resources/read");
                }
                mcp_client_request_free(read);
            }
        }
    }
    mcp_client_request_free(rq);
}

static void exercise_prompts(mcp_client *c)
{
    mcp_client_request *rq = NULL;
    if (mcp_client_list_prompts(c, MCP_STR(""), NULL, &rq) == MCP_OK &&
        report(rq, "prompts/list") == MCP_OK) {
        mcp_json_iter it;
        const mcp_json *p;
        if (mcp_json_arr_iter_init(
                mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("prompts")), &it)) {
            while ((p = mcp_json_arr_iter_next(&it)) != NULL) {
                /* Arguments: every declared argument gets a value. */
                mcp_json_builder *b = NULL;
                char *args = NULL;
                if (mcp_json_builder_create(NULL, &b) == MCP_OK) {
                    mcp_json_mut *obj = mcp_json_mut_object(b);
                    mcp_json_iter ai;
                    const mcp_json *a;
                    if (mcp_json_arr_iter_init(mcp_json_obj_get(p, MCP_STR("arguments")), &ai)) {
                        while ((a = mcp_json_arr_iter_next(&ai)) != NULL) {
                            if (mcp_json_mut_obj_put(
                                    b, obj, str_of(mcp_json_obj_get(a, MCP_STR("name"))),
                                    mcp_json_mut_string(b, MCP_STR("test"))) != MCP_OK) {
                                break;
                            }
                        }
                    }
                    args = write_mut(b, obj);
                    mcp_json_builder_free(b);
                }
                mcp_client_request *get = NULL;
                if (mcp_client_get_prompt(c, str_of(mcp_json_obj_get(p, MCP_STR("name"))),
                                          mcp_str_from_cstr(args != NULL ? args : ""), NULL,
                                          &get) == MCP_OK) {
                    (void)report(get, "prompts/get");
                }
                mcp_client_request_free(get);
                mcp_free(NULL, args);
            }
        }
    }
    mcp_client_request_free(rq);
}

/* ---- Authorization ---------------------------------------------------------------- */

#if MCP_HAS_HTTP_CLIENT
static size_t discard(char *data, size_t size, size_t n, void *user)
{
    (void)data;
    (void)user;
    return size * n;
}

static mcp_status headless_authorize(void *user, const char *url, const char *redirect_uri,
                                     char *out, size_t cap)
{
    (void)user;
    (void)redirect_uri;
    fprintf(stderr, "authorize: %s\n", url);
    CURL *e = curl_easy_init();
    if (e == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    mcp_status st = MCP_ERR_IO;
    char *location = NULL;
    if (curl_easy_setopt(e, CURLOPT_URL, url) == CURLE_OK &&
        curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 0L) == CURLE_OK &&
        curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, discard) == CURLE_OK &&
        curl_easy_setopt(e, CURLOPT_TIMEOUT_MS, 10000L) == CURLE_OK &&
        curl_easy_perform(e) == CURLE_OK &&
        curl_easy_getinfo(e, CURLINFO_REDIRECT_URL, &location) == CURLE_OK && location != NULL) {
        size_t n = strlen(location);
        st = n < cap ? MCP_OK : MCP_ERR_BUFFER_TOO_SMALL;
        if (st == MCP_OK) {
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
static char *context_string(const mcp_json_doc *ctx, const char *key)
{
    mcp_str s = str_of(mcp_json_obj_get(mcp_json_doc_root(ctx), mcp_str_from_cstr(key)));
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
    mcp_str pinned = {NULL, 0};
    if (argc >= 3 && strcmp(argv[1], "--protocol-version") == 0) {
        pinned = mcp_str_from_cstr(argv[2]);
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
    mcp_json_doc *ctx = NULL;
    if (context != NULL &&
        mcp_json_parse(context, strlen(context), NULL, NULL, &ctx, NULL) != MCP_OK) {
        ctx = NULL;
    }
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    mcp_status st;
    mcp_oauth_client *oauth = NULL;
    if (strcmp(argv[1], "--stdio") == 0) {
        if (argc < 3) {
            fprintf(stderr, "--stdio needs a command\n");
            return 2;
        }
        mcp_stdio_client_options so = MCP_STDIO_CLIENT_OPTIONS_INIT;
        so.argv = (const char *const *)(argv + 2);
        st = mcp_stdio_client_transport_create(&so, &tr);
    } else {
        mcp_http_client_options ho = MCP_HTTP_CLIENT_OPTIONS_INIT;
        ho.url = argv[argc - 1];
#if MCP_HAS_HTTP_CLIENT
        char *id = context_string(ctx, "client_id");
        char *secret = context_string(ctx, "client_secret");
        char *issuer = context_string(ctx, "issuer");
        mcp_oauth_credentials pre = MCP_OAUTH_CREDENTIALS_INIT;
        pre.issuer = issuer;
        pre.client_id = id;
        pre.client_secret = secret;
        const mcp_oauth_credentials *pre_list[] = {&pre};
        mcp_oauth_client_options oo = MCP_OAUTH_CLIENT_OPTIONS_INIT;
        oo.redirect_uri = "http://localhost:3000/callback";
        oo.authorize = headless_authorize;
        oo.client_name = "libmcp-everything-client";
        oo.client_metadata_url = "https://conformance-test.local/client-metadata.json";
        oo.offline_access = true;
        oo.log = on_oauth_log;
        if (id != NULL && issuer != NULL) {
            oo.credentials = pre_list;
            oo.credential_count = 1;
        }
        st = mcp_oauth_client_create(&oo, &oauth);
        free(id);
        free(secret);
        free(issuer);
        if (st != MCP_OK) {
            fprintf(stderr, "cannot create the OAuth client: %s\n", mcp_status_str(st));
            return 1;
        }
        ho.oauth = oauth;
#endif
        st = mcp_http_client_transport_create(&ho, &tr);
    }
    if (st != MCP_OK) {
        fprintf(stderr, "cannot create the transport: %s\n", mcp_status_str(st));
        return 1;
    }
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("libmcp-everything-client");
    o.info.version = mcp_str_from_cstr(mcp_version_string());
    o.on_elicit = on_elicit;
    o.on_sample = on_sample;
    o.on_roots = on_roots;
    o.on_warning = on_warning;
    o.request_timeout_ms = 20000;
    if (pinned.len != 0) {
        o.versions = &pinned;
        o.version_count = 1;
    }
    mcp_client *c = NULL;
    if ((st = mcp_client_create(&o, &tr, &c)) != MCP_OK) {
        fprintf(stderr, "cannot create the client: %s\n", mcp_status_str(st));
        return 1;
    }
    /*
     * Probe the server: modern servers MUST implement server/discover. For a
     * legacy server it fails with MCP_ERR_UNSUPPORTED and the engine has run
     * the initialize handshake instead; either way it knows the capabilities.
     */
    mcp_client_request *rq = NULL;
    st = mcp_client_discover(c, NULL, &rq);
    if (st == MCP_OK) {
        st = report(rq, "server/discover");
    }
    if (st == MCP_ERR_UNSUPPORTED) {
        mcp_client_request *ping = NULL;
        st = mcp_client_ping(c, NULL, &ping); /* waits for the handshake */
        if (st == MCP_OK) {
            st = report(ping, "ping");
        }
        mcp_client_request_free(ping);
    }
    mcp_str version = mcp_client_protocol_version(c);
    fprintf(stderr, "protocol version: %.*s\n", (int)version.len, version.ptr);
    const mcp_json *caps = mcp_client_server_capabilities(c);
    int code = st == MCP_ERR_IO || st == MCP_ERR_TIMEOUT || st == MCP_ERR_UNAUTHORIZED ? 1 : 0;
    if (code == 0) {
        if (caps == NULL || mcp_json_obj_get(caps, MCP_STR("tools")) != NULL) {
            exercise_tools(c, mcp_json_obj_get(mcp_json_doc_root(ctx), MCP_STR("toolCalls")));
        }
        if (caps == NULL || mcp_json_obj_get(caps, MCP_STR("resources")) != NULL) {
            exercise_resources(c);
        }
        if (caps == NULL || mcp_json_obj_get(caps, MCP_STR("prompts")) != NULL) {
            exercise_prompts(c);
        }
    }
    mcp_client_request_free(rq);
    mcp_json_doc_free(ctx);
    mcp_client_destroy(c);
    mcp_oauth_client_destroy(oauth);
    return code;
}
