/* SPDX-License-Identifier: Apache-2.0 */
/* stdio client transport: launches tests/stdio_peer.c and talks to it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp/client.h"
#include "mcp/stdio.h"
#include "utest.h"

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

static mcp_client *client_for(mcp_client_transport *tr)
{
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("stdio-test");
    o.info.version = MCP_STR("1");
    o.on_elicit = accept_all;
    o.request_timeout_ms = 10000;
    mcp_client *c = NULL;
    return mcp_client_create(&o, tr, &c) == MCP_OK ? c : NULL;
}

static mcp_client *launch(const char *const *argv)
{
    mcp_stdio_client_options so = MCP_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    so.shutdown_timeout_ms = 500;
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    if (mcp_stdio_client_transport_create(&so, &tr) != MCP_OK) {
        return NULL;
    }
    return client_for(&tr);
}

/* The text of content item i of a tools/call result, or "" if absent. */
static mcp_str nth_text(const mcp_client_request *rq, size_t i)
{
    const mcp_json *content = mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("content"));
    mcp_str t = MCP_STR("");
    if (mcp_json_get_string(mcp_json_obj_get(mcp_json_arr_get(content, i), MCP_STR("text")), &t) !=
        MCP_OK) {
        t = MCP_STR("");
    }
    return t;
}

static bool first_text(const mcp_client_request *rq, const char *want)
{
    return mcp_str_eq(nth_text(rq, 0), mcp_str_from_cstr(want));
}

static size_t content_count(const mcp_client_request *rq)
{
    return mcp_json_size(mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("content")));
}

/* Calls a tool without arguments and waits; NULL if it failed. */
static mcp_client_request *call(mcp_client *c, const char *tool)
{
    mcp_client_request *rq = NULL;
    if (mcp_client_call_tool(c, mcp_str_from_cstr(tool), MCP_STR(""), NULL, &rq) != MCP_OK) {
        return NULL;
    }
    if (mcp_client_wait(rq) != MCP_OK) {
        mcp_client_request_free(rq);
        return NULL;
    }
    return rq;
}

/* The last component of a path, either separator. */
static mcp_str last_component(const char *path)
{
    size_t n = strlen(path);
    while (n > 1 && (path[n - 1] == '/' || path[n - 1] == '\\')) {
        n--;
    }
    size_t start = n;
    while (start > 0 && path[start - 1] != '/' && path[start - 1] != '\\') {
        start--;
    }
    return (mcp_str){path + start, n - start};
}

UTEST(stdio_client, newer_options_are_unsupported)
{
    static const char *const argv[] = {"server", NULL};
    mcp_stdio_client_options so = MCP_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    so.struct_size = (uint32_t)(sizeof so + 8);
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_stdio_client_transport_create(&so, &tr));
    /* An output transport not set to MCP_CLIENT_TRANSPORT_INIT is refused before any launch. */
    so.struct_size = (uint32_t)sizeof so;
    tr.struct_size = 0;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_stdio_client_transport_create(&so, &tr));
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_stdio_client_transport_create(&so, NULL));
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

UTEST(stdio_client, large_messages_both_ways)
{
    /* Larger than any pipe buffer, so writes and reads take several rounds. */
    static const char *const argv[] = {MCP_TEST_STDIO_PEER, NULL};
    mcp_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    enum { BIG = 300000 };
    static char args[BIG + 16];
    static const char head[] = "{\"text\":\"";
    size_t k = sizeof head - 1;
    memcpy(args, head, sizeof head);
    memset(args + k, 'x', BIG);
    k += BIG;
    args[k++] = '"';
    args[k++] = '}';
    mcp_client_request *rq = NULL;
    ASSERT_EQ(MCP_OK, mcp_client_call_tool(c, MCP_STR("echo"), (mcp_str){args, k}, NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    mcp_str t = nth_text(rq, 0);
    EXPECT_EQ((size_t)BIG, t.len);
    EXPECT_TRUE(t.len == BIG && t.ptr[0] == 'x' && t.ptr[BIG - 1] == 'x');
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
}

/* Progress values seen, in order; a nested wait may run from the callback. */
static struct {
    double last;
    int count;
    int out_of_order;
    int nest_at;
    mcp_client_request *nested;
    mcp_status nested_status;
} g_burst;

static void on_burst(mcp_client_request *rq, double progress, double total, mcp_str message,
                     void *user)
{
    (void)rq;
    (void)total;
    (void)message;
    (void)user;
    if (!(progress > g_burst.last)) {
        g_burst.out_of_order++;
    }
    g_burst.last = progress;
    g_burst.count++;
    if (g_burst.nested != NULL && g_burst.count == g_burst.nest_at) {
        /* Polls again from inside a delivered line: the rest must follow in order, once. */
        mcp_client_request *n = g_burst.nested;
        g_burst.nested = NULL;
        g_burst.nested_status = mcp_client_wait(n);
    }
}

UTEST(stdio_client, many_lines_per_read_arrive_once_in_order)
{
    static const char *const argv[] = {MCP_TEST_STDIO_PEER, NULL};
    mcp_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    mcp_client_request_options o = MCP_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_burst;
    memset(&g_burst, 0, sizeof g_burst);
    mcp_client_request *rq = NULL;
    ASSERT_EQ(MCP_OK,
              mcp_client_call_tool(c, MCP_STR("burst"), MCP_STR("{\"count\":20000}"), &o, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "done"));
    EXPECT_EQ(20000, g_burst.count);
    EXPECT_EQ(0, g_burst.out_of_order);
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
}

UTEST(stdio_client, a_nested_poll_keeps_line_order)
{
    static const char *const argv[] = {MCP_TEST_STDIO_PEER, NULL};
    mcp_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    mcp_client_request_options o = MCP_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_burst;
    memset(&g_burst, 0, sizeof g_burst);
    mcp_client_request *a = NULL;
    mcp_client_request *b = NULL;
    ASSERT_EQ(MCP_OK,
              mcp_client_call_tool(c, MCP_STR("burst"), MCP_STR("{\"count\":5000}"), &o, &a));
    ASSERT_EQ(MCP_OK,
              mcp_client_call_tool(c, MCP_STR("echo"), MCP_STR("{\"text\":\"b\"}"), NULL, &b));
    /* The server answers b after a's burst, so waiting for b from a's 100th
     * progress line delivers the other 4900 inside the callback. */
    g_burst.nest_at = 100;
    g_burst.nested = b;
    g_burst.nested_status = MCP_ERR_INTERNAL;
    EXPECT_EQ(MCP_OK, mcp_client_wait(a));
    EXPECT_EQ(MCP_OK, g_burst.nested_status);
    EXPECT_TRUE(first_text(a, "done"));
    EXPECT_TRUE(first_text(b, "b"));
    EXPECT_EQ(5000, g_burst.count);
    EXPECT_EQ(0, g_burst.out_of_order);
    mcp_client_request_free(a);
    mcp_client_request_free(b);
    mcp_client_destroy(c);
}

UTEST(stdio_client, a_flood_of_empty_lines_is_skipped)
{
    static const char *const argv[] = {MCP_TEST_STDIO_PEER, "blank-lines", NULL};
    mcp_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    mcp_client_request *rq = NULL;
    ASSERT_EQ(MCP_OK,
              mcp_client_call_tool(c, MCP_STR("echo"), MCP_STR("{\"text\":\"after\"}"), NULL, &rq));
    EXPECT_EQ(MCP_OK, mcp_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "after"));
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
}

UTEST(stdio_client, arguments_reach_the_server_unchanged)
{
    /* Each needs quoting or escaping on Windows. */
    static const char *const argv[] = {MCP_TEST_STDIO_PEER,
                                       "serve",
                                       "plain",
                                       "two words",
                                       "",
                                       "quote\"inside",
                                       "trailing\\",
                                       "slashes\\\\\"quote",
                                       "back\\slash",
                                       "tab\there",
                                       "\"",
                                       NULL};
    mcp_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    mcp_client_request *rq = call(c, "args");
    ASSERT_TRUE(rq != NULL);
    size_t want = sizeof argv / sizeof argv[0] - 3; /* without the program, "serve" and NULL */
    EXPECT_EQ(want, content_count(rq));
    for (size_t i = 0; i < want; i++) {
        mcp_str got = nth_text(rq, i);
        EXPECT_TRUE(mcp_str_eq(got, mcp_str_from_cstr(argv[i + 2])));
        if (!mcp_str_eq(got, mcp_str_from_cstr(argv[i + 2]))) {
            printf("argument %zu: got [%.*s], want [%s]\n", i, (int)got.len, got.ptr, argv[i + 2]);
        }
    }
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
}

UTEST(stdio_client, working_directory_and_environment)
{
    /* The peer's own directory as the working directory. */
    static const char peer[] = MCP_TEST_STDIO_PEER;
    char dir[sizeof peer];
    memcpy(dir, peer, sizeof peer);
    char *sep = strrchr(dir, '/');
    char *bsep = strrchr(dir, '\\');
    if (bsep != NULL && (sep == NULL || bsep > sep)) {
        sep = bsep;
    }
    ASSERT_TRUE(sep != NULL);
    *sep = '\0';

    static const char *const argv[] = {MCP_TEST_STDIO_PEER, NULL};
#if defined(_WIN32)
    /*
     * Windows programs expect SystemRoot, and the peer finds the DLLs it
     * links (MinGW's runtime, libcurl) through its own PATH.
     */
    static char sysroot[512];
    static char path[32768];
    const char *sr = getenv("SystemRoot"); // NOLINT(concurrency-mt-unsafe)
    const char *pa = getenv("PATH");       // NOLINT(concurrency-mt-unsafe)
    (void)snprintf(sysroot, sizeof sysroot, "SystemRoot=%s", sr != NULL ? sr : "C:\\Windows");
    (void)snprintf(path, sizeof path, "PATH=%s", pa != NULL ? pa : "");
    const char *envp[] = {"MCP_TEST_VAR=from the test", sysroot, path, NULL};
#else
    const char *envp[] = {"MCP_TEST_VAR=from the test", NULL};
#endif
    mcp_stdio_client_options so = MCP_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    so.envp = envp;
    so.cwd = dir;
    so.shutdown_timeout_ms = 500;
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    mcp_status st = mcp_stdio_client_transport_create(&so, &tr);
    if (st == MCP_ERR_UNSUPPORTED) {
        return; /* no posix_spawn_file_actions_addchdir_np in this C library */
    }
    ASSERT_EQ(MCP_OK, st);
    mcp_client *c = client_for(&tr);
    ASSERT_TRUE(c != NULL);

    mcp_client_request *rq = call(c, "cwd");
    ASSERT_TRUE(rq != NULL);
    mcp_str got = nth_text(rq, 0);
    char cwd[4096];
    ASSERT_LT(got.len, sizeof cwd);
    memcpy(cwd, got.ptr, got.len);
    cwd[got.len] = '\0';
    /* Compare the last component: symbolic links and drive spellings may differ. */
    EXPECT_TRUE(mcp_str_eq(last_component(cwd), last_component(dir)));
    mcp_client_request_free(rq);

    rq = call(c, "env");
    ASSERT_TRUE(rq != NULL);
    EXPECT_TRUE(first_text(rq, "from the test"));
    mcp_client_request_free(rq);
    mcp_client_destroy(c);
}

UTEST(stdio_client, server_exit_fails_requests)
{
    static const char *const argv[] = {MCP_TEST_STDIO_PEER, "exit-after-line", NULL};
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
    /* Ignores EOF on stdin (and SIGTERM): destroy escalates to SIGKILL or TerminateJobObject. */
    static const char *const argv[] = {MCP_TEST_STDIO_PEER, "stubborn", NULL};
    mcp_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    mcp_client_destroy(c);
}

/* Creating the transport fails with want, or a request on it fails with MCP_ERR_IO. */
static void expect_launch_failure(int *utest_result, const char *const *argv, mcp_status want)
{
    mcp_stdio_client_options so = MCP_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    mcp_status st = mcp_stdio_client_transport_create(&so, &tr);
    if (st == MCP_OK) {
        /* posix_spawn may report a missing program only through the child's exit. */
        mcp_client *c = client_for(&tr);
        ASSERT_TRUE(c != NULL);
        mcp_client_request *rq = NULL;
        ASSERT_EQ(MCP_OK, mcp_client_list_tools(c, MCP_STR(""), NULL, &rq));
        EXPECT_EQ(MCP_ERR_IO, mcp_client_wait(rq));
        mcp_client_request_free(rq);
        mcp_client_destroy(c);
    } else {
        EXPECT_EQ(want, st);
    }
}

UTEST(stdio_client, launch_errors)
{
    static const char *const missing[] = {"/nonexistent/mcp-server", NULL};
    expect_launch_failure(utest_result, missing, MCP_ERR_NOT_FOUND);
    static const char *const not_on_path[] = {"libmcp-no-such-server-7f3a", NULL};
    expect_launch_failure(utest_result, not_on_path, MCP_ERR_NOT_FOUND);

    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    mcp_stdio_client_options none = MCP_STDIO_CLIENT_OPTIONS_INIT;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_stdio_client_transport_create(&none, &tr));
    static const char *const empty[] = {NULL};
    none.argv = empty;
    EXPECT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_stdio_client_transport_create(&none, &tr));
}

#if defined(_WIN32)
UTEST(stdio_client, windows_refuses_batch_files_and_descriptors)
{
    /* cmd.exe would reparse the arguments of a batch file. */
    static const char script[] = "mcp_stdio_client_test.cmd";
    FILE *f = fopen(script, "w");
    ASSERT_TRUE(f != NULL);
    (void)fputs("@echo off\r\n", f);
    (void)fclose(f);
    static const char *const argv[] = {".\\mcp_stdio_client_test.cmd", "a&b", NULL};
    mcp_stdio_client_options so = MCP_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_stdio_client_transport_create(&so, &tr));
    (void)remove(script);

    mcp_stdio_client_options fds = MCP_STDIO_CLIENT_OPTIONS_INIT;
    fds.read_fd = 0;
    fds.write_fd = 1;
    EXPECT_EQ(MCP_ERR_UNSUPPORTED, mcp_stdio_client_transport_create(&fds, &tr));
}
#endif
