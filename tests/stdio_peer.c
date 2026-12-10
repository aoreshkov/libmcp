/* SPDX-License-Identifier: Apache-2.0 */
/*
 * A small stdio server for the stdio client tests. The first argument picks a
 * mode:
 *   (none) or "serve"   serve tools; "args" returns the arguments after "serve"
 *   "exit-after-line"   read one line, then exit
 *   "stubborn"          ignore EOF on stdin (and SIGTERM) until killed
 *   "blank-lines"       write 4 MiB of empty lines, then serve
 * The next modes answer initialize (2025-11-25) by hand and read the first
 * request, then:
 *   "deaf"              stop reading stdin; exit when killed
 *   "close-stdin"       close stdin, answer the request and exit
 *   "flood"             write empty lines without end
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif

#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <direct.h>
#  include <windows.h>
#else
#  include <time.h>
#  include <unistd.h>
#endif

#include "mcp/mcp.h"

static int g_argc;
static char **g_argv;

static mcp_status echo(mcp_call *call, void *user)
{
    (void)user;
    mcp_str text = MCP_STR("");
    if (mcp_json_get_string(mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("text")), &text) !=
        MCP_OK) {
        text = MCP_STR("");
    }
    mcp_status st = mcp_call_progress(call, 1, 1, MCP_STR(""));
    return st == MCP_OK ? mcp_call_add_text(call, text) : st;
}

static mcp_status confirm(mcp_call *call, void *user)
{
    (void)user;
    if (mcp_call_input_response(call, MCP_STR("ok")) == NULL) {
        mcp_json_builder *b = mcp_call_builder(call);
        mcp_status st = mcp_call_request_elicitation(
            call, MCP_STR("ok"), MCP_STR("Sure?"),
            mcp_json_mut_parse(b, MCP_STR("{\"type\":\"object\",\"properties\":{}}")));
        return st == MCP_OK ? MCP_INPUT_REQUIRED : st;
    }
    return mcp_call_add_text(call, MCP_STR("confirmed"));
}

/* {"count":n}: n progress notifications (1..n), then the text "done". */
static mcp_status burst(mcp_call *call, void *user)
{
    (void)user;
    int64_t n = 0;
    if (mcp_json_get_int64(mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("count")), &n) !=
        MCP_OK) {
        n = 0;
    }
    mcp_status st = MCP_OK;
    for (int64_t i = 1; st == MCP_OK && i <= n; i++) {
        st = mcp_call_progress(call, (double)i, (double)n, MCP_STR(""));
    }
    return st == MCP_OK ? mcp_call_add_text(call, MCP_STR("done")) : st;
}

/* Deferred until "finish" runs: it reports whether the client cancelled it. */
static mcp_call *g_parked;

static mcp_status park(mcp_call *call, void *user)
{
    (void)user;
    g_parked = call;
    return MCP_PENDING;
}

static mcp_status finish(mcp_call *call, void *user)
{
    (void)user;
    bool cancelled = g_parked != NULL && mcp_call_is_cancelled(g_parked);
    if (g_parked != NULL) {
        mcp_call_complete(g_parked, MCP_OK);
        g_parked = NULL;
    }
    return mcp_call_add_text(call, cancelled ? MCP_STR("cancelled") : MCP_STR("not cancelled"));
}

/* One text item per argument after "serve", as the C runtime parsed them. */
static mcp_status args(mcp_call *call, void *user)
{
    (void)user;
    mcp_status st = MCP_OK;
    for (int i = 2; st == MCP_OK && i < g_argc; i++) {
        st = mcp_call_add_text(call, mcp_str_from_cstr(g_argv[i]));
    }
    return st;
}

static mcp_status cwd(mcp_call *call, void *user)
{
    (void)user;
    char buf[4096];
#if defined(_WIN32)
    const char *dir = _getcwd(buf, (int)sizeof buf);
#else
    const char *dir = getcwd(buf, sizeof buf);
#endif
    if (dir == NULL) {
        return MCP_ERR_IO;
    }
    return mcp_call_add_text(call, mcp_str_from_cstr(buf));
}

static mcp_status env(mcp_call *call, void *user)
{
    (void)user;
    const char *v = getenv("MCP_TEST_VAR"); // NOLINT(concurrency-mt-unsafe): single-threaded here
    return mcp_call_add_text(call, mcp_str_from_cstr(v != NULL ? v : "(unset)"));
}

/*
 * Reads lines until a request (a line with an id) and copies its id into id.
 * Answers initialize along the way. False at end of input.
 */
static bool next_request(char *id, size_t cap)
{
    static char line[1 << 16];
    while (fgets(line, (int)sizeof line, stdin) != NULL) {
        const char *p = strstr(line, "\"id\":");
        if (p == NULL) {
            continue; /* a notification */
        }
        p += 5;
        size_t n = strcspn(p, ",}");
        if (n >= cap) {
            return false;
        }
        memcpy(id, p, n);
        id[n] = '\0';
        if (strstr(line, "\"method\":\"initialize\"") == NULL) {
            return true;
        }
        printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":\"2025-11-25\","
               "\"capabilities\":{},\"serverInfo\":{\"name\":\"peer\",\"version\":\"1\"}}}\n",
               id);
        (void)fflush(stdout);
    }
    return false;
}

static void sleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    (void)nanosleep(&ts, NULL);
#endif
}

/* The first request after initialize has been read when each mode starts. */
static int scripted(const char *mode)
{
    char id[64];
    if (!next_request(id, sizeof id)) {
        return 1;
    }
    if (strcmp(mode, "deaf") == 0) {
        for (;;) {
            sleep_ms(1000); /* the client's writes fill the pipe, then queue */
        }
    }
    if (strcmp(mode, "flood") == 0) {
        static char blank[65536];
        memset(blank, '\n', sizeof blank);
        while (fwrite(blank, 1, sizeof blank, stdout) == sizeof blank) {
        }
        return 0;
    }
    /* close-stdin: the client's next write fails, but this answer must still arrive. */
    (void)fclose(stdin);
    sleep_ms(300); /* the client writes again meanwhile */
    printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n", id);
    (void)fflush(stdout);
    return 0;
}

static int serve(void)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("stdio-peer");
    o.info.version = MCP_STR("1");
    mcp_server *srv = NULL;
    if (mcp_server_create(&o, &srv) != MCP_OK) {
        return 1;
    }
    static const struct {
        const char *name;
        mcp_handler_fn fn;
    } tools[] = {{"echo", echo}, {"confirm", confirm}, {"park", park}, {"finish", finish},
                 {"args", args}, {"cwd", cwd},         {"env", env},   {"burst", burst}};
    mcp_status st = MCP_OK;
    for (size_t i = 0; st == MCP_OK && i < sizeof tools / sizeof tools[0]; i++) {
        mcp_tool_def t = MCP_TOOL_DEF_INIT;
        t.name = mcp_str_from_cstr(tools[i].name);
        t.fn = tools[i].fn;
        st = mcp_server_add_tool(srv, &t);
    }
    if (st == MCP_OK) {
        st = mcp_server_start(srv);
    }
    if (st == MCP_OK) {
        st = mcp_stdio_serve(srv, NULL);
    }
    mcp_server_destroy(srv);
    return st == MCP_OK ? 0 : 1;
}

int main(int argc, char **argv)
{
    g_argc = argc;
    g_argv = argv;
    const char *mode = argc > 1 ? argv[1] : "serve";
    if (strcmp(mode, "exit-after-line") == 0) {
        char line[256];
        return fgets(line, (int)sizeof line, stdin) != NULL ? 0 : 1;
    }
    if (strcmp(mode, "blank-lines") == 0) {
        /* Many lines in each read: the client must not move its buffer per line. */
        static char blank[65536];
        memset(blank, '\n', sizeof blank);
        for (int i = 0; i < 64; i++) {
            if (fwrite(blank, 1, sizeof blank, stdout) != sizeof blank) {
                return 1;
            }
        }
        if (fflush(stdout) != 0) {
            return 1;
        }
        return serve();
    }
    if (strcmp(mode, "deaf") == 0 || strcmp(mode, "flood") == 0 ||
        strcmp(mode, "close-stdin") == 0) {
        return scripted(mode);
    }
    if (strcmp(mode, "stubborn") == 0) {
#if defined(_WIN32)
        for (;;) {
            Sleep(1000);
        }
#else
        (void)signal(SIGTERM, SIG_IGN);
        for (;;) {
            (void)sleep(1);
        }
#endif
    }
    return serve();
}
