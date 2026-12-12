/* SPDX-License-Identifier: Apache-2.0 */
/*
 * An MCP server over Streamable HTTP, on libkamak's built-in HTTP/1.1 server,
 * optionally protected with OAuth bearer tokens.
 *
 *   ./http_server [--port 8080]
 *   ./http_server --port 8080 --token s3cret --issuer https://auth.example.com
 *
 * It serves clients of every supported revision: stateless requests of
 * 2026-07-28, and sessions (`Mcp-Session-Id`) of 2025-03-26 to 2025-11-25.
 * Ctrl-C stops it gracefully: open subscription streams get their final
 * response, and requests in flight may finish.
 *
 * With --token, every request needs `Authorization: Bearer <token>`, and the
 * server publishes its Protected Resource Metadata at
 * /.well-known/oauth-protected-resource/mcp, naming --issuer as its
 * authorization server. The fixed token stands in for real validation: a
 * production server checks a JWT's signature, issuer and claims, or asks the
 * authorization server (token introspection), in its verify callback.
 *
 * The metadata names this server's URI, so --token needs a fixed port.
 *
 * Try it with examples/http_client, or any MCP client, at
 * http://127.0.0.1:8080/mcp. Behind a reverse proxy, see docs/DEPLOYMENT.md.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L /* gmtime_r */
#endif

#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "kamak/kamak.h"

/* ---- Tools and resources -------------------------------------------------- */

static kamak_server *g_srv;
static atomic_int g_hits; /* the handlers run on several worker threads */

static kamak_status tool_time(kamak_call *call, void *user)
{
    (void)user;
    char text[64];
    time_t now = time(NULL);
    struct tm tmv;
#if defined(_WIN32)
    gmtime_s(&tmv, &now);
#else
    gmtime_r(&now, &tmv);
#endif
    size_t n = strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &tmv);
    atomic_fetch_add(&g_hits, 1);
    /* Tell subscribers that hits://count changed; any thread may do this. */
    kamak_status st = kamak_server_notify_resource_updated(g_srv, KAMAK_STR("hits://count"));
    return st != KAMAK_OK ? st : kamak_call_add_text(call, (kamak_str){text, n});
}

/* Only callers granted the `mcp:admin` scope reach this (see operation_scopes). */
static kamak_status tool_reset(kamak_call *call, void *user)
{
    (void)user;
    atomic_store(&g_hits, 0);
    kamak_status st = kamak_server_notify_resource_updated(g_srv, KAMAK_STR("hits://count"));
    return st != KAMAK_OK ? st : kamak_call_add_text(call, KAMAK_STR("counter reset"));
}

static kamak_status read_hits(kamak_call *call, void *user)
{
    (void)user;
    char text[32];
    int n = snprintf(text, sizeof text, "%d", atomic_load(&g_hits));
    return kamak_call_add_resource_text(call, kamak_call_name(call), KAMAK_STR("text/plain"),
                                        (kamak_str){text, n > 0 ? (size_t)n : 0});
}

static kamak_status setup(kamak_server *srv)
{
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("time");
    t.description = KAMAK_STR("The current UTC time");
    t.annotations.read_only = KAMAK_HINT_TRUE;
    t.fn = tool_time;
    kamak_status st = kamak_server_add_tool(srv, &t);

    kamak_tool_def r = KAMAK_TOOL_DEF_INIT;
    r.name = KAMAK_STR("reset_counter");
    r.description = KAMAK_STR("Resets the request counter (needs the mcp:admin scope)");
    r.annotations.destructive = KAMAK_HINT_TRUE;
    r.fn = tool_reset;
    if (st == KAMAK_OK) {
        st = kamak_server_add_tool(srv, &r);
    }

    kamak_resource_def hits = KAMAK_RESOURCE_DEF_INIT;
    hits.uri = KAMAK_STR("hits://count");
    hits.name = KAMAK_STR("hits");
    hits.description = KAMAK_STR("How often the time tool was called");
    hits.mime_type = KAMAK_STR("text/plain");
    hits.fn = read_hits;
    if (st == KAMAK_OK) {
        st = kamak_server_add_resource(srv, &hits);
    }
    return st;
}

/* ---- Authorization ----------------------------------------------------------- */

static const char *g_token;
static char g_resource[96];

/* Compares without stopping at the first difference, so timing reveals nothing. */
static bool same_secret(kamak_str a, const char *b)
{
    size_t n = strlen(b);
    unsigned char diff = a.len != n;
    for (size_t i = 0; i < a.len && i < n; i++) {
        diff |= (unsigned char)(a.ptr[i] ^ b[i]);
    }
    return diff == 0;
}

/*
 * Validates a bearer token and says what it grants. The library then checks
 * the audience and expiry reported here itself, and answers 401 or 403.
 */
static kamak_status verify(void *user, kamak_str token, kamak_auth_grant *grant)
{
    (void)user;
    if (!same_secret(token, g_token)) {
        return KAMAK_ERR_UNAUTHORIZED; /* 401 invalid_token */
    }
    kamak_status st = kamak_auth_grant_set_subject(grant, KAMAK_STR("demo-user"));
    if (st == KAMAK_OK) {
        st = kamak_auth_grant_add_audience(grant, kamak_str_from_cstr(g_resource));
    }
    if (st == KAMAK_OK) {
        st = kamak_auth_grant_add_scopes(grant, KAMAK_STR("mcp:tools mcp:admin"));
    }
    kamak_auth_grant_set_expiry(grant, (int64_t)time(NULL) + 3600);
    return st;
}

/* Scopes an operation needs beyond the required ones: here, one tool is for admins only. */
static kamak_status operation_scopes(void *user, kamak_str method, kamak_str name,
                                     const kamak_str **scopes, size_t *count)
{
    (void)user;
    static const kamak_str admin[] = {KAMAK_STR_INIT("mcp:admin")};
    if (kamak_str_eq(method, KAMAK_STR(KAMAK_METHOD_TOOLS_CALL)) &&
        kamak_str_eq(name, KAMAK_STR("reset_counter"))) {
        *scopes = admin;
        *count = 1;
    } else {
        *scopes = NULL;
        *count = 0;
    }
    return KAMAK_OK;
}

/* ---- Main ------------------------------------------------------------------------ */

static kamak_http_server *g_http;

static void on_signal(int sig)
{
    (void)sig;
    kamak_http_server_stop(g_http); /* async-signal-safe */
}

int main(int argc, char **argv)
{
    unsigned port = 8080;
    const char *issuer = NULL;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--port") == 0) {
            port = (unsigned)strtoul(argv[i + 1], NULL, 10);
        } else if (strcmp(argv[i], "--token") == 0) {
            g_token = argv[i + 1];
        } else if (strcmp(argv[i], "--issuer") == 0) {
            issuer = argv[i + 1];
        }
    }
    /* The resource URI below is set before the port is bound, so --port 0 would make it wrong. */
    if (port > 65535 || (g_token != NULL && (issuer == NULL || port == 0))) {
        fprintf(stderr,
                "usage: %s [--port N] [--token T --issuer URL] (--token: not with port 0)\n",
                argv[0]);
        return 2;
    }

    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("http-example-server");
    o.info.version = KAMAK_STR("0.1.0");
    o.instructions = KAMAK_STR("Call `time`, and watch hits://count change.");
    o.resource_updates = true; /* clients may subscribe to hits://count */
    kamak_status st = kamak_server_create(&o, &g_srv);
    if (st == KAMAK_OK) {
        st = setup(g_srv);
    }
    if (st == KAMAK_OK) {
        st = kamak_server_start(g_srv);
    }

    /*
     * The defaults accept loopback Host and Origin headers only, which guards
     * a local server against DNS rebinding. A public server lists its own
     * host names in allowed_hosts and allowed_origins.
     */
    kamak_http_options http = KAMAK_HTTP_OPTIONS_INIT;
    kamak_auth_resource_options auth = KAMAK_AUTH_RESOURCE_OPTIONS_INIT;
    kamak_str servers[1];
    static const kamak_str required[] = {KAMAK_STR_INIT("mcp:tools")};
    static const kamak_str supported[] = {KAMAK_STR_INIT("mcp:tools"), KAMAK_STR_INIT("mcp:admin")};
    if (g_token != NULL) {
        /* The canonical URI of the endpoint, as clients reach it. */
        snprintf(g_resource, sizeof g_resource, "http://127.0.0.1:%u/mcp", port);
        servers[0] = kamak_str_from_cstr(issuer);
        auth.resource = kamak_str_from_cstr(g_resource);
        auth.authorization_servers = servers;
        auth.authorization_server_count = 1;
        auth.scopes_supported = supported;
        auth.scopes_supported_count = 2;
        auth.required_scopes = required;
        auth.required_scope_count = 1;
        auth.resource_name = KAMAK_STR("libkamak HTTP example");
        auth.verify = verify;
        auth.operation_scopes = operation_scopes;
        http.auth = &auth;
    }

    kamak_http_server_options ho = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    ho.host = "127.0.0.1";
    ho.port = (uint16_t)port;
    ho.http = &http;
    ho.healthz = true; /* GET /healthz for load balancers */
    if (st == KAMAK_OK) {
        st = kamak_http_server_create(g_srv, &ho, &g_http);
    }
    if (st == KAMAK_OK) {
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        printf("listening on http://127.0.0.1:%u/mcp%s\n", (unsigned)kamak_http_server_port(g_http),
               g_token != NULL ? " (bearer token required)" : "");
        fflush(stdout);
        st = kamak_http_server_run(g_http); /* returns after a signal, once drained */
        /* A second Ctrl-C must not reach the server once it is freed. */
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
    }
    kamak_http_server_destroy(g_http);
    kamak_server_destroy(g_srv);
    if (st != KAMAK_OK) {
        fprintf(stderr, "http_server: %s\n", kamak_status_str(st));
        return 1;
    }
    return 0;
}
