/* SPDX-License-Identifier: Apache-2.0 */
/* stdio client transport: launches tests/stdio_peer.c and talks to it. */
#include <string.h>

#include "mcp/client.h"
#include "mcp/stdio.h"
#include "utest.h"

#if !defined(_WIN32)

static mcp_status accept_all(mcp_client_input *in, void *user)
{
    (void)user;
    return mcp_client_input_respond(in, MCP_STR("{\"action\":\"accept\",\"content\":{}}"));
}

static int g_progress;

static void on_progress(mcp_client_request *rq, double progress, double total, mcp_str message,
                        void *user)
{
    (void)rq;
    (void)progress;
    (void)total;
    (void)message;
    (void)user;
    g_progress++;
}

static mcp_client *launch(const char *const *argv)
{
    mcp_stdio_client_options so = MCP_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    so.shutdown_timeout_ms = 500;
    mcp_client_transport tr;
    if (mcp_stdio_client_transport_create(&so, &tr) != MCP_OK) {
        return NULL;
    }
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("stdio-test");
    o.info.version = MCP_STR("1");
    o.on_elicit = accept_all;
    o.request_timeout_ms = 10000;
    mcp_client *c = NULL;
    return mcp_client_create(&o, &tr, &c) == MCP_OK ? c : NULL;
}

static bool first_text(const mcp_client_request *rq, const char *want)
{
    const mcp_json *content = mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("content"));
    mcp_str t;
    return mcp_json_get_string(mcp_json_obj_get(mcp_json_arr_get(content, 0), MCP_STR("text")),
                               &t) == MCP_OK &&
           mcp_str_eq(t, mcp_str_from_cstr(want));
}

UTEST(stdio_client, calls_rounds_progress_and_cancel)
{
    static const char *const argv[] = {MCP_TEST_STDIO_PEER, NULL};
    mcp_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    mcp_client_request *rq = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_discover(c, NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    mcp_client_request_free(rq);

    /* Several requests in flight, answered out of order by id. */
    mcp_client_request_options o = MCP_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_progress;
    g_progress = 0;
    mcp_client_request *a = NULL;
    mcp_client_request *b = NULL;
    ASSERT_EQ(MCP_OK,
              mcp_client_call_tool(c, MCP_STR("echo"), MCP_STR("{\"text\":\"one\"}"), &o, &a));
    ASSERT_EQ(MCP_OK,
              mcp_client_call_tool(c, MCP_STR("echo"), MCP_STR("{\"text\":\"two\"}"), &o, &b));
    EXPECT_EQ(MCP_OK, mcp_client_wait(b));
    EXPECT_EQ(MCP_OK, mcp_client_wait(a));
    EXPECT_TRUE(first_text(a, "one"));
    EXPECT_TRUE(first_text(b, "two"));
    EXPECT_EQ(2, g_progress);
    mcp_client_request_free(a);
    mcp_client_request_free(b);

    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("confirm"), MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "confirmed"));
    mcp_client_request_free(rq);

    /* notifications/cancelled reaches the server. */
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("park"), MCP_STR(""), NULL, &rq));
    mcp_client_request_cancel(rq);
    mcp_client_request_free(rq);
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("finish"), MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "cancelled"));
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
}

UTEST(stdio_client, server_exit_fails_requests)
{
    static const char *const argv[] = {"sh", "-c", "read line; exit 0", NULL};
    mcp_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    mcp_client_request *rq = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_list_tools(c, MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_ERR_IO, mcp_client_wait(rq));
    mcp_client_request_free(rq);
    /* Later requests fail at once. */
    ASSERT_EQ(MCP_OK, mcp_client_list_tools(c, MCP_STR(""), NULL, &rq));
    EXPECT_EQ(MCP_ERR_IO, mcp_client_wait(rq));
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
}

UTEST(stdio_client, stubborn_server_is_terminated)
{
    /* Ignores EOF on stdin and SIGTERM: destroy escalates to SIGKILL. */
    static const char *const argv[] = {"sh", "-c", "trap '' TERM; while :; do sleep 1; done", NULL};
    mcp_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    mcp_client_destroy(c);
}

UTEST(stdio_client, launch_errors)
{
    static const char *const missing[] = {"/nonexistent/mcp-server", NULL};
    mcp_stdio_client_options so = MCP_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = missing;
    mcp_client_transport tr;
    mcp_status st = mcp_stdio_client_transport_create(&so, &tr);
    if (st == MCP_OK) {
        /* posix_spawn may report a missing program only through the child's exit. */
        mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
        o.info.name = MCP_STR("x");
        o.info.version = MCP_STR("1");
        mcp_client *c = NULL;
        ASSERT_EQ(MCP_OK, mcp_client_create(&o, &tr, &c));
        mcp_client_request *rq = NULL;
        ASSERT_EQ(MCP_OK, mcp_client_list_tools(c, MCP_STR(""), NULL, &rq));
        EXPECT_EQ(MCP_ERR_IO, mcp_client_wait(rq));
        mcp_client_request_free(rq);
        mcp_client_destroy(c);
    } else {
        EXPECT_EQ(MCP_ERR_NOT_FOUND, st);
    }
    mcp_stdio_client_options none = MCP_STDIO_CLIENT_OPTIONS_INIT;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_stdio_client_transport_create(&none, &tr));
}

#endif
