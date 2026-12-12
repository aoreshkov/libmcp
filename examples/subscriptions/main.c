/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Subscriptions (`subscriptions/listen`), both sides in one process: a
 * client opens a stream for a resource and for tool list changes, and the
 * server announces an update of the resource and a tool added at run time.
 *
 *   ./subscriptions
 *
 * The two are wired with the in-memory transport; over Streamable HTTP the
 * stream is a long-lived POST response, and over stdio it shares the pipe.
 */
#include <stdio.h>
#include <string.h>

#include "kamak/kamak.h"

/* ---- Server --------------------------------------------------------------- */

static char g_config[64] = "theme=light";

static kamak_status read_config(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_resource_text(call, kamak_call_name(call), KAMAK_STR("text/plain"),
                                        kamak_str_from_cstr(g_config));
}

static kamak_status tool_hello(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, KAMAK_STR("hello"));
}

static kamak_server *make_server(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("subscriptions-example-server");
    o.info.version = KAMAK_STR("0.1.0");
    o.list_changed = KAMAK_LIST_TOOLS; /* declares tools.listChanged */
    o.resource_updates = true;         /* declares resources.subscribe */
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return NULL;
    }
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("config://app");
    r.name = KAMAK_STR("app-config");
    r.mime_type = KAMAK_STR("text/plain");
    r.fn = read_config;
    if (kamak_server_add_resource(srv, &r) != KAMAK_OK || kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

/* ---- Client --------------------------------------------------------------- */

static int g_acknowledged;
static int g_updates;
static int g_list_changes;

/* Every message of the stream: the acknowledgement, then the notifications. */
static void on_stream(kamak_client *client, kamak_client_request *request, kamak_str method,
                      const kamak_json *params, void *user)
{
    (void)client;
    (void)request;
    (void)user;
    printf("client: %.*s", (int)method.len, method.ptr);
    if (kamak_str_eq(method, KAMAK_STR(KAMAK_NOTIFICATION_SUBSCRIPTIONS_ACKNOWLEDGED))) {
        g_acknowledged++;
    } else if (kamak_str_eq(method, KAMAK_STR(KAMAK_NOTIFICATION_RESOURCES_UPDATED))) {
        kamak_str uri = KAMAK_STR("");
        if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("uri")), &uri) == KAMAK_OK) {
            printf(" %.*s", (int)uri.len, uri.ptr);
        }
        g_updates++; /* a real client reads the resource again here */
    } else if (kamak_str_eq(method, KAMAK_STR(KAMAK_NOTIFICATION_TOOLS_LIST_CHANGED))) {
        g_list_changes++; /* and lists the tools again here */
    }
    printf("\n");
}

/* Drives the client until @p counter reaches @p want, or about two seconds pass. */
static bool poll_until(kamak_client *c, const int *counter, int want)
{
    for (int i = 0; i < 200 && *counter < want; i++) {
        if (kamak_client_poll(c, 10) != KAMAK_OK) {
            return false;
        }
    }
    return *counter >= want;
}

int main(void)
{
    kamak_server *srv = make_server();
    if (srv == NULL) {
        fprintf(stderr, "subscriptions: cannot create the server\n");
        return 1;
    }
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    kamak_status st = kamak_memory_transport_create(srv, true, &tr);
    kamak_client *c = NULL;
    if (st == KAMAK_OK) {
        kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
        o.info.name = KAMAK_STR("subscriptions-example-client");
        o.info.version = KAMAK_STR("0.1.0");
        st = kamak_client_create(&o, &tr, &c);
    }

    /* One stream for everything the client wants to hear about. */
    kamak_client_request *listen = NULL;
    if (st == KAMAK_OK) {
        static const kamak_str uris[] = {KAMAK_STR_INIT("config://app")};
        kamak_listen_filter f = KAMAK_LISTEN_FILTER_INIT;
        f.tools_list_changed = true;
        f.resource_uris = uris;
        f.resource_uri_count = 1;
        kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
        ro.on_notification = on_stream;
        st = kamak_client_listen(c, &f, &ro, &listen);
    }
    if (st == KAMAK_OK && !poll_until(c, &g_acknowledged, 1)) {
        st = KAMAK_ERR_TIMEOUT;
    }

    /* The server side changes things; any thread may do this. */
    if (st == KAMAK_OK) {
        snprintf(g_config, sizeof g_config, "theme=dark");
        printf("server: config://app changed\n");
        st = kamak_server_notify_resource_updated(srv, KAMAK_STR("config://app"));
    }
    if (st == KAMAK_OK) {
        kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
        t.name = KAMAK_STR("hello");
        t.fn = tool_hello;
        printf("server: adding tool hello\n");
        st = kamak_server_add_tool(srv, &t); /* announces the change by itself */
    }
    if (st == KAMAK_OK && (!poll_until(c, &g_updates, 1) || !poll_until(c, &g_list_changes, 1))) {
        st = KAMAK_ERR_TIMEOUT;
    }

    /* Closing the stream ends the subscription on the server. */
    kamak_client_request_free(listen);
    kamak_client_destroy(c);
    kamak_server_destroy(srv);
    if (st != KAMAK_OK) {
        fprintf(stderr, "subscriptions: %s\n", kamak_status_str(st));
        return 1;
    }
    printf("done: %d update(s), %d list change(s)\n", g_updates, g_list_changes);
    return 0;
}
