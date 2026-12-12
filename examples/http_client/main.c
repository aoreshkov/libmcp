/* SPDX-License-Identifier: Apache-2.0 */
/*
 * An MCP client over Streamable HTTP (libcurl), with OAuth authorization in
 * the browser when the server asks for it.
 *
 *   ./http_client http://127.0.0.1:8080/mcp
 *   ./http_client http://127.0.0.1:8080/mcp time
 *   ./http_client --oauth https://mcp.example.com/mcp search '{"q":"libkamak"}'
 *
 * It prints the server's identity and tools, then calls the named tool with
 * the given JSON arguments. The client probes the server first, and talks to
 * servers of the stateless revision (2026-07-28), of the session-based ones
 * (2025-03-26 to 2025-11-25) and of HTTP+SSE (2024-11-05) alike.
 *
 * With --oauth, a 401 from the server starts the authorization: the client
 * discovers the authorization server, registers if needed, opens the browser
 * on its login page and receives the redirect on a loopback port. Without a
 * token store, the next run authorizes again: save_tokens shows where an
 * application would keep them (encrypted, in the OS keychain).
 */
#include <stdio.h>
#include <string.h>

#include "kamak/kamak.h"

#if KAMAK_HAS_HTTP_CLIENT
static void print_json(const char *label, const kamak_json *v)
{
    char *text = NULL;
    size_t len = 0;
    if (v != NULL && kamak_json_write(v, NULL, &text, &len) == KAMAK_OK) {
        printf("%s: %.*s\n", label, (int)len, text);
        kamak_free(NULL, text);
    }
}

static kamak_status finish(const char *label, kamak_client_request *rq)
{
    kamak_status st = kamak_client_wait(rq);
    if (st == KAMAK_OK) {
        print_json(label, kamak_client_request_result(rq));
    } else if (st == KAMAK_ERR_RPC) {
        print_json(label, kamak_client_request_error(rq));
        st = KAMAK_OK;
    } else if (kamak_client_request_http_status(rq) != 0) {
        printf("%s: %s (HTTP %d)\n", label, kamak_status_str(st),
               kamak_client_request_http_status(rq));
    } else {
        printf("%s: %s\n", label, kamak_status_str(st));
    }
    kamak_client_request_free(rq);
    return st;
}

/* Prints the names of the tools, following pagination. */
static kamak_status list_tools(kamak_client *c)
{
    char cursor[512] = "";
    do {
        kamak_client_request *rq = NULL;
        kamak_status st = kamak_client_list_tools(c, kamak_str_from_cstr(cursor), NULL, &rq);
        if (st != KAMAK_OK) {
            return st;
        }
        st = kamak_client_wait(rq);
        const kamak_json *result = kamak_client_request_result(rq);
        kamak_json_iter it;
        if (st == KAMAK_OK &&
            kamak_json_arr_iter_init(kamak_json_obj_get(result, KAMAK_STR("tools")), &it)) {
            const kamak_json *tool;
            while ((tool = kamak_json_arr_iter_next(&it)) != NULL) {
                kamak_str name = KAMAK_STR("");
                if (kamak_json_get_string(kamak_json_obj_get(tool, KAMAK_STR("name")), &name) ==
                    KAMAK_OK) {
                    printf("tool: %.*s\n", (int)name.len, name.ptr);
                }
            }
        }
        kamak_str next = KAMAK_STR("");
        cursor[0] = '\0';
        if (st == KAMAK_OK &&
            kamak_json_get_string(kamak_json_obj_get(result, KAMAK_STR("nextCursor")), &next) ==
                KAMAK_OK &&
            next.len < sizeof cursor) {
            memcpy(cursor, next.ptr, next.len);
            cursor[next.len] = '\0';
        }
        kamak_client_request_free(rq);
        if (st != KAMAK_OK) {
            return st;
        }
    } while (cursor[0] != '\0');
    return KAMAK_OK;
}

static kamak_status run(kamak_client *c, const char *tool, const char *args)
{
    kamak_client_request *rq = NULL;
    kamak_status st = kamak_client_discover(c, NULL, &rq); /* also settles the era */
    if (st != KAMAK_OK) {
        return st;
    }
    st = kamak_client_wait(rq);
    kamak_client_request_free(rq);
    if (st != KAMAK_OK && st != KAMAK_ERR_RPC) { /* a legacy server answers -32601 */
        printf("connect: %s\n", kamak_status_str(st));
        return st;
    }
    kamak_str v = kamak_client_protocol_version(c);
    printf("protocol version: %.*s\n", (int)v.len, v.ptr);
    print_json("server", kamak_client_server_info(c));
    st = list_tools(c);
    if (st == KAMAK_OK && tool != NULL) {
        st = kamak_client_call_tool(c, kamak_str_from_cstr(tool), kamak_str_from_cstr(args), NULL,
                                    &rq);
        if (st == KAMAK_OK) {
            st = finish(tool, rq);
        }
    }
    return st;
}

static void on_oauth_log(void *user, const char *message)
{
    (void)user;
    fprintf(stderr, "oauth: %s\n", message);
}

/* Where an application would persist the tokens (never print them). */
static void save_tokens(void *user, const kamak_oauth_tokens *t)
{
    (void)user;
    if (t->access_token == NULL && t->refresh_token == NULL) {
        printf("oauth: tokens for %s dropped\n", t->server_url);
    } else {
        printf("oauth: tokens for %s from %s (scope: %s, refresh token: %s)\n", t->server_url,
               t->issuer, t->scope != NULL ? t->scope : "-",
               t->refresh_token != NULL ? "yes" : "no");
    }
}
#endif

int main(int argc, char **argv)
{
    bool oauth = argc > 1 && strcmp(argv[1], "--oauth") == 0;
    int first = oauth ? 2 : 1;
    if (argc <= first || argc > first + 3) {
        fprintf(stderr, "usage: %s [--oauth] <url> [tool [json-arguments]]\n", argv[0]);
        return 2;
    }
    const char *url = argv[first];
    const char *tool = argc > first + 1 ? argv[first + 1] : NULL;
    const char *args = argc > first + 2 ? argv[first + 2] : "";

    kamak_status st = KAMAK_OK;
#if KAMAK_HAS_HTTP_CLIENT
    kamak_oauth_loopback *lb = NULL;
    kamak_oauth_client *oc = NULL;
    if (oauth) {
        /* Listens on a free 127.0.0.1 port until destroyed: the redirect URI stays the same. */
        st = kamak_oauth_loopback_create(NULL, &lb);
        if (st == KAMAK_OK) {
            kamak_oauth_client_options oo = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
            oo.redirect_uri = kamak_oauth_loopback_redirect_uri(lb);
            oo.authorize = kamak_oauth_loopback_authorize; /* opens the browser and waits */
            oo.user = lb;
            oo.client_name = "libkamak http_client example";
            oo.offline_access = true; /* ask for a refresh token */
            oo.log = on_oauth_log;
            oo.save_tokens = save_tokens;
            st = kamak_oauth_client_create(&oo, &oc);
        }
    }
    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.oauth = oc; /* NULL: no authorization */
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    if (st == KAMAK_OK) {
        st = kamak_http_client_transport_create(&ho, &tr);
    }
    kamak_client *c = NULL;
    if (st == KAMAK_OK) {
        kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
        o.info.name = KAMAK_STR("http-client-example");
        o.info.version = KAMAK_STR("0.1.0");
        o.request_timeout_ms = 300000; /* room for a login in the browser */
        st = kamak_client_create(&o, &tr, &c);
    }
    if (st == KAMAK_OK) {
        st = run(c, tool, args);
    }
    kamak_client_destroy(c); /* ends a legacy session with DELETE */
    kamak_oauth_client_destroy(oc);
    kamak_oauth_loopback_destroy(lb);
#else
    (void)url;
    (void)tool;
    (void)args;
    st = KAMAK_ERR_UNSUPPORTED; /* libkamak was built without libcurl (KAMAK_WITH_CURL=OFF) */
#endif
    if (st != KAMAK_OK) {
        fprintf(stderr, "http_client: %s\n", kamak_status_str(st));
        return 1;
    }
    return 0;
}
