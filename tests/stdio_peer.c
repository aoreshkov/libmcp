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

#include "kamak/kamak.h"

static int g_argc;
static char **g_argv;

static kamak_status echo(kamak_call *call, void *user)
{
    (void)user;
    kamak_str text = KAMAK_STR("");
    if (kamak_json_get_string(kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("text")),
                              &text) != KAMAK_OK) {
        text = KAMAK_STR("");
    }
    kamak_status st = kamak_call_progress(call, 1, 1, KAMAK_STR(""));
    return st == KAMAK_OK ? kamak_call_add_text(call, text) : st;
}

static kamak_status confirm(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_input_response(call, KAMAK_STR("ok")) == NULL) {
        kamak_json_builder *b = kamak_call_builder(call);
        kamak_status st = kamak_call_request_elicitation(
            call, KAMAK_STR("ok"), KAMAK_STR("Sure?"),
            kamak_json_mut_parse(b, KAMAK_STR("{\"type\":\"object\",\"properties\":{}}")));
        return st == KAMAK_OK ? KAMAK_INPUT_REQUIRED : st;
    }
    return kamak_call_add_text(call, KAMAK_STR("confirmed"));
}

/* {"count":n}: n progress notifications (1..n), then the text "done". */
static kamak_status burst(kamak_call *call, void *user)
{
    (void)user;
    int64_t n = 0;
    if (kamak_json_get_int64(kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("count")),
                             &n) != KAMAK_OK) {
        n = 0;
    }
    kamak_status st = KAMAK_OK;
    for (int64_t i = 1; st == KAMAK_OK && i <= n; i++) {
        st = kamak_call_progress(call, (double)i, (double)n, KAMAK_STR(""));
    }
    return st == KAMAK_OK ? kamak_call_add_text(call, KAMAK_STR("done")) : st;
}

/* Deferred until "finish" runs: it reports whether the client cancelled it. */
static kamak_call *g_parked;

static kamak_status park(kamak_call *call, void *user)
{
    (void)user;
    g_parked = call;
    return KAMAK_PENDING;
}

static kamak_status finish(kamak_call *call, void *user)
{
    (void)user;
    bool cancelled = g_parked != NULL && kamak_call_is_cancelled(g_parked);
    if (g_parked != NULL) {
        kamak_call_complete(g_parked, KAMAK_OK);
        g_parked = NULL;
    }
    return kamak_call_add_text(call,
                               cancelled ? KAMAK_STR("cancelled") : KAMAK_STR("not cancelled"));
}

/* One text item per argument after "serve", as the C runtime parsed them. */
static kamak_status args(kamak_call *call, void *user)
{
    (void)user;
    kamak_status st = KAMAK_OK;
    for (int i = 2; st == KAMAK_OK && i < g_argc; i++) {
        st = kamak_call_add_text(call, kamak_str_from_cstr(g_argv[i]));
    }
    return st;
}

static kamak_status cwd(kamak_call *call, void *user)
{
    (void)user;
    char buf[4096];
#if defined(_WIN32)
    const char *dir = _getcwd(buf, (int)sizeof buf);
#else
    const char *dir = getcwd(buf, sizeof buf);
#endif
    if (dir == NULL) {
        return KAMAK_ERR_IO;
    }
    return kamak_call_add_text(call, kamak_str_from_cstr(buf));
}

static kamak_status env(kamak_call *call, void *user)
{
    (void)user;
    const char *v = getenv("KAMAK_TEST_VAR"); // NOLINT(concurrency-mt-unsafe): single-threaded here
    return kamak_call_add_text(call, kamak_str_from_cstr(v != NULL ? v : "(unset)"));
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
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-peer");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return 1;
    }
    static const struct {
        const char *name;
        kamak_handler_fn fn;
    } tools[] = {{"echo", echo}, {"confirm", confirm}, {"park", park}, {"finish", finish},
                 {"args", args}, {"cwd", cwd},         {"env", env},   {"burst", burst}};
    kamak_status st = KAMAK_OK;
    for (size_t i = 0; st == KAMAK_OK && i < sizeof tools / sizeof tools[0]; i++) {
        kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
        t.name = kamak_str_from_cstr(tools[i].name);
        t.fn = tools[i].fn;
        st = kamak_server_add_tool(srv, &t);
    }
    if (st == KAMAK_OK) {
        st = kamak_server_start(srv);
    }
    if (st == KAMAK_OK) {
        st = kamak_stdio_serve(srv, NULL);
    }
    kamak_server_destroy(srv);
    return st == KAMAK_OK ? 0 : 1;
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
