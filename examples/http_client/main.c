/* SPDX-License-Identifier: Apache-2.0 */
/*
 * An MCP client over Streamable HTTP (libcurl), with OAuth authorization in
 * the browser when the server asks for it.
 *
 *   ./http_client http://127.0.0.1:8080/mcp
 *   ./http_client http://127.0.0.1:8080/mcp time
 *   ./http_client --oauth https://mcp.example.com/mcp search '{"q":"libmcp"}'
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

#include "mcp/mcp.h"

#if MCP_HAS_HTTP_CLIENT
static void print_json(const char *label, const mcp_json *v)
{
    char *text = NULL;
    size_t len = 0;
    if (v != NULL && mcp_json_write(v, NULL, &text, &len) == MCP_OK) {
        printf("%s: %.*s\n", label, (int)len, text);
        mcp_free(NULL, text);
    }
}

static mcp_status finish(const char *label, mcp_client_request *rq)
{
    mcp_status st = mcp_client_wait(rq);
    if (st == MCP_OK) {
        print_json(label, mcp_client_request_result(rq));
    } else if (st == MCP_ERR_RPC) {
        print_json(label, mcp_client_request_error(rq));
        st = MCP_OK;
    } else if (mcp_client_request_http_status(rq) != 0) {
        printf("%s: %s (HTTP %d)\n", label, mcp_status_str(st), mcp_client_request_http_status(rq));
    } else {
        printf("%s: %s\n", label, mcp_status_str(st));
    }
    mcp_client_request_free(rq);
    return st;
}

/* Prints the names of the tools, following pagination. */
static mcp_status list_tools(mcp_client *c)
{
    char cursor[512] = "";
    do {
        mcp_client_request *rq = NULL;
        mcp_status st = mcp_client_list_tools(c, mcp_str_from_cstr(cursor), NULL, &rq);
        if (st != MCP_OK) {
            return st;
        }
        st = mcp_client_wait(rq);
        const mcp_json *result = mcp_client_request_result(rq);
        mcp_json_iter it;
        if (st == MCP_OK &&
            mcp_json_arr_iter_init(mcp_json_obj_get(result, MCP_STR("tools")), &it)) {
            const mcp_json *tool;
            while ((tool = mcp_json_arr_iter_next(&it)) != NULL) {
                mcp_str name = MCP_STR("");
                if (mcp_json_get_string(mcp_json_obj_get(tool, MCP_STR("name")), &name) == MCP_OK) {
                    printf("tool: %.*s\n", (int)name.len, name.ptr);
                }
            }
        }
        mcp_str next = MCP_STR("");
        cursor[0] = '\0';
        if (st == MCP_OK &&
            mcp_json_get_string(mcp_json_obj_get(result, MCP_STR("nextCursor")), &next) == MCP_OK &&
            next.len < sizeof cursor) {
            memcpy(cursor, next.ptr, next.len);
            cursor[next.len] = '\0';
        }
        mcp_client_request_free(rq);
        if (st != MCP_OK) {
            return st;
        }
    } while (cursor[0] != '\0');
    return MCP_OK;
}

static mcp_status run(mcp_client *c, const char *tool, const char *args)
{
    mcp_client_request *rq = NULL;
    mcp_status st = mcp_client_discover(c, NULL, &rq); /* also settles the era */
    if (st != MCP_OK) {
        return st;
    }
    st = mcp_client_wait(rq);
    mcp_client_request_free(rq);
    if (st != MCP_OK && st != MCP_ERR_RPC) { /* a legacy server answers -32601 */
        printf("connect: %s\n", mcp_status_str(st));
        return st;
    }
    mcp_str v = mcp_client_protocol_version(c);
    printf("protocol version: %.*s\n", (int)v.len, v.ptr);
    print_json("server", mcp_client_server_info(c));
    st = list_tools(c);
    if (st == MCP_OK && tool != NULL) {
        st = mcp_client_call_tool(c, mcp_str_from_cstr(tool), mcp_str_from_cstr(args), NULL, &rq);
        if (st == MCP_OK) {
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
static void save_tokens(void *user, const mcp_oauth_tokens *t)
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

    mcp_status st = MCP_OK;
#if MCP_HAS_HTTP_CLIENT
    mcp_oauth_loopback *lb = NULL;
    mcp_oauth_client *oc = NULL;
    if (oauth) {
        /* Listens on a free 127.0.0.1 port until destroyed: the redirect URI stays the same. */
        st = mcp_oauth_loopback_create(NULL, &lb);
        if (st == MCP_OK) {
            mcp_oauth_client_options oo = MCP_OAUTH_CLIENT_OPTIONS_INIT;
            oo.redirect_uri = mcp_oauth_loopback_redirect_uri(lb);
            oo.authorize = mcp_oauth_loopback_authorize; /* opens the browser and waits */
            oo.user = lb;
            oo.client_name = "libmcp http_client example";
            oo.offline_access = true; /* ask for a refresh token */
            oo.log = on_oauth_log;
            oo.save_tokens = save_tokens;
            st = mcp_oauth_client_create(&oo, &oc);
        }
    }
    mcp_http_client_options ho = MCP_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.oauth = oc; /* NULL: no authorization */
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    if (st == MCP_OK) {
        st = mcp_http_client_transport_create(&ho, &tr);
    }
    mcp_client *c = NULL;
    if (st == MCP_OK) {
        mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
        o.info.name = MCP_STR("http-client-example");
        o.info.version = MCP_STR("0.1.0");
        o.request_timeout_ms = 300000; /* room for a login in the browser */
        st = mcp_client_create(&o, &tr, &c);
    }
    if (st == MCP_OK) {
        st = run(c, tool, args);
    }
    mcp_client_destroy(c); /* ends a legacy session with DELETE */
    mcp_oauth_client_destroy(oc);
    mcp_oauth_loopback_destroy(lb);
#else
    (void)url;
    (void)tool;
    (void)args;
    st = MCP_ERR_UNSUPPORTED; /* libmcp was built without libcurl (MCP_WITH_CURL=OFF) */
#endif
    if (st != MCP_OK) {
        fprintf(stderr, "http_client: %s\n", mcp_status_str(st));
        return 1;
    }
    return 0;
}
