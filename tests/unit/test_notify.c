/* SPDX-License-Identifier: Apache-2.0 */
/* Notifications on sinks that block, such as a pipe nobody reads: nothing but the thread that
   sends waits for them. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DARWIN_C_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "atomic.h"
#include "kamak/server.h"
#include "kamak/stdio.h"
#include "sys.h"
#include "utest.h"

#define META                                                                                       \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{\"elicitation\":{},"                          \
    "\"extensions\":{\"io.modelcontextprotocol/tasks\":{}}}}"
#define LISTEN(filter)                                                                             \
    "{\"jsonrpc\":\"2.0\",\"id\":\"s1\",\"method\":\"subscriptions/listen\",\"params\":{" META     \
    ",\"notifications\":" filter "}}"
#define INITIALIZE                                                                                 \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"                         \
    "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"                                      \
    "\"clientInfo\":{\"name\":\"c\",\"version\":\"1\"}}}"
#define INITIALIZED "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"
#define PING "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}"
#define CALL_ECHO                                                                                  \
    "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"echo\"}}"

/* ---- A sink that can be made to block -------------------------------------- */

enum { MAX_MSGS = 16, MSG_SIZE = 512 };

typedef struct gate {
    kamak__mutex mu;
    kamak__cond cv;
    bool hold;    /* the next message blocks until gate_open() */
    bool blocked; /* one is blocked */
    char msgs[MAX_MSGS][MSG_SIZE];
    unsigned flags[MAX_MSGS];
    size_t count;
    size_t done;
    size_t sending;
} gate;

static void gate_init(gate *g)
{
    memset(g, 0, sizeof *g);
    kamak__mutex_init(&g->mu);
    kamak__cond_init(&g->cv);
}

static void gate_dispose(gate *g)
{
    kamak__cond_dispose(&g->cv);
    kamak__mutex_dispose(&g->mu);
}

static kamak_status gate_send(void *ctx, kamak_str message, unsigned flags)
{
    gate *g = ctx;
    kamak__mutex_lock(&g->mu);
    g->sending++;
    if (g->count < MAX_MSGS) {
        size_t n = message.len < MSG_SIZE - 1 ? message.len : MSG_SIZE - 1;
        memcpy(g->msgs[g->count], message.ptr, n);
        g->msgs[g->count][n] = '\0';
        g->flags[g->count++] = flags;
    }
    if (g->hold) {
        g->hold = false;
        g->blocked = true;
        kamak__cond_broadcast(&g->cv);
        while (g->blocked) {
            kamak__cond_wait(&g->cv, &g->mu);
        }
    }
    g->sending--;
    kamak__mutex_unlock(&g->mu);
    return KAMAK_OK;
}

static void gate_done(void *ctx)
{
    gate *g = ctx;
    kamak__mutex_lock(&g->mu);
    g->done++;
    kamak__mutex_unlock(&g->mu);
}

static void gate_hold(gate *g)
{
    kamak__mutex_lock(&g->mu);
    g->hold = true;
    kamak__mutex_unlock(&g->mu);
}

/* Waits until a message is blocked. */
static void gate_wait(gate *g)
{
    kamak__mutex_lock(&g->mu);
    while (!g->blocked) {
        kamak__cond_wait(&g->cv, &g->mu);
    }
    kamak__mutex_unlock(&g->mu);
}

static void gate_open(gate *g)
{
    kamak__mutex_lock(&g->mu);
    g->blocked = false;
    kamak__cond_broadcast(&g->cv);
    kamak__mutex_unlock(&g->mu);
}

static size_t gate_count(gate *g)
{
    kamak__mutex_lock(&g->mu);
    size_t n = g->count;
    kamak__mutex_unlock(&g->mu);
    return n;
}

static size_t gate_done_count(gate *g)
{
    kamak__mutex_lock(&g->mu);
    size_t n = g->done;
    kamak__mutex_unlock(&g->mu);
    return n;
}

/* Gives another thread time to do what it should not. */
static void pause_ms(uint32_t ms)
{
    kamak__mutex mu;
    kamak__cond cv;
    kamak__mutex_init(&mu);
    kamak__cond_init(&cv);
    kamak__mutex_lock(&mu);
    uint64_t end = kamak__mono_ms() + ms;
    for (uint64_t now = kamak__mono_ms(); now < end; now = kamak__mono_ms()) {
        kamak__cond_timedwait(&cv, &mu, (uint32_t)(end - now));
    }
    kamak__mutex_unlock(&mu);
    kamak__cond_dispose(&cv);
    kamak__mutex_dispose(&mu);
}

/* ---- Server ---------------------------------------------------------------- */

static kamak_status h_echo(kamak_call *call, void *user)
{
    kamak__atomic *calls = user;
    kamak__atomic_add(calls, 1);
    return kamak_call_add_text(call, KAMAK_STR("ok"));
}

static kamak_call *g_task_call;

static kamak_status h_task(kamak_call *call, void *user)
{
    (void)user;
    g_task_call = call;
    return kamak_call_create_task(call) == KAMAK_OK ? KAMAK_PENDING : KAMAK_ERR_INTERNAL;
}

static kamak__atomic g_echo_calls;

static kamak_server *server(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    o.list_changed = KAMAK_LIST_TOOLS;
    o.resource_updates = true;
    kamak_task_options to = KAMAK_TASK_OPTIONS_INIT;
    o.tasks = &to;
    kamak__atomic_store(&g_echo_calls, 0);
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return NULL;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("echo");
    t.fn = h_echo;
    t.user = &g_echo_calls;
    kamak_tool_def bg = KAMAK_TOOL_DEF_INIT;
    bg.name = KAMAK_STR("bg");
    bg.fn = h_task;
    bg.task_support = KAMAK_TASK_OPTIONAL;
    if (kamak_server_add_tool(srv, &t) != KAMAK_OK || kamak_server_add_tool(srv, &bg) != KAMAK_OK ||
        kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

static kamak_status send_msg(kamak_server *srv, kamak_session *s, kamak_conn *conn, gate *g,
                             const char *json)
{
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = kamak_str_from_cstr(json);
    in.session = s;
    in.conn = conn;
    kamak_sink sink = {gate_send, gate_done, g};
    return kamak_server_dispatch(srv, &in, &sink);
}

/* ---- What the other threads do --------------------------------------------- */

static void notify_tools(void *arg)
{
    (void)kamak_server_notify_list_changed(arg, KAMAK_LIST_TOOLS);
}

typedef struct end_ctx {
    kamak_session *s;
    gate *g;
    bool destroy; /* the session; else clear its sink */
    kamak__atomic over;
    size_t sending; /* calls of the sink still running when it was over */
} end_ctx;

static void end_sink(void *arg)
{
    end_ctx *e = arg;
    if (e->destroy) {
        kamak_session_destroy(e->s);
    } else {
        kamak_session_set_sink(e->s, NULL);
    }
    kamak__mutex_lock(&e->g->mu);
    e->sending = e->g->sending;
    kamak__mutex_unlock(&e->g->mu);
    kamak__atomic_store(&e->over, 1);
}

/* ---- Sessions -------------------------------------------------------------- */

UTEST(notify, blocked_session_sink)
{
    static const bool destroy[] = {false, true};
    for (size_t i = 0; i < 2; i++) {
        kamak_server *srv = server();
        ASSERT_TRUE(srv != NULL);
        kamak_session *s = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s));
        gate notes;
        gate replies;
        gate_init(&notes);
        gate_init(&replies);
        kamak_sink sink = {gate_send, NULL, &notes};
        kamak_session_set_sink(s, &sink);
        ASSERT_EQ(KAMAK_OK, send_msg(srv, s, NULL, &replies, INITIALIZE));
        ASSERT_EQ(KAMAK_OK, send_msg(srv, s, NULL, &replies, INITIALIZED));

        kamak__thread sender;
        gate_hold(&notes);
        ASSERT_EQ(KAMAK_OK, kamak__thread_create(&sender, notify_tools, srv));
        gate_wait(&notes);
        /* The session goes on. */
        EXPECT_TRUE(kamak_session_is_active(s));
        EXPECT_EQ(KAMAK_OK, send_msg(srv, s, NULL, &replies, PING));
        EXPECT_EQ((size_t)2, gate_count(&replies));
        EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
        EXPECT_EQ((size_t)2, gate_count(&notes));

        /* Only who ends the sink waits for it. */
        end_ctx e = {s, &notes, destroy[i], KAMAK__ATOMIC_INIT(0), 0};
        kamak__thread ender;
        ASSERT_EQ(KAMAK_OK, kamak__thread_create(&ender, end_sink, &e));
        pause_ms(30);
        EXPECT_EQ(0, kamak__atomic_load(&e.over));
        gate_open(&notes);
        kamak__thread_join(&ender);
        kamak__thread_join(&sender);
        EXPECT_EQ((size_t)0, e.sending);
        EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
        EXPECT_EQ((size_t)2, gate_count(&notes));
        if (!destroy[i]) {
            kamak_session_set_sink(s, &sink);
            kamak_session_set_sink(s, &sink);
            EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
            EXPECT_EQ((size_t)3, gate_count(&notes));
            kamak_session_destroy(s);
        }
        kamak_server_destroy(srv);
        gate_dispose(&notes);
        gate_dispose(&replies);
    }
}

/* Sinks come and go while other threads notify (exercised by the tsan preset). */
typedef struct race_ctx {
    kamak_server *srv;
    kamak__atomic stop;
} race_ctx;

static void race_notify(void *arg)
{
    race_ctx *r = arg;
    while (kamak__atomic_load(&r->stop) == 0) {
        (void)kamak_server_notify_list_changed(r->srv, KAMAK_LIST_TOOLS);
    }
}

typedef struct race_sink {
    kamak__atomic live; /* 0: must not be called */
    kamak__atomic bad;
    kamak__atomic calls;
} race_sink;

static kamak_status race_send(void *ctx, kamak_str message, unsigned flags)
{
    (void)message;
    (void)flags;
    race_sink *r = ctx;
    kamak__atomic_add(&r->calls, 1);
    if (kamak__atomic_load(&r->live) == 0) {
        kamak__atomic_add(&r->bad, 1);
    }
    return KAMAK_OK;
}

UTEST(notify, session_sinks_replaced_during_sends)
{
    kamak_server *srv = server();
    ASSERT_TRUE(srv != NULL);
    kamak_session *s = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s));
    gate replies;
    gate_init(&replies);
    ASSERT_EQ(KAMAK_OK, send_msg(srv, s, NULL, &replies, INITIALIZE));
    race_ctx r = {srv, KAMAK__ATOMIC_INIT(0)};
    kamak__thread th[2];
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th[0], race_notify, &r));
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th[1], race_notify, &r));
    race_sink sinks[2];
    memset(sinks, 0, sizeof sinks);
    for (int i = 0; i < 2000 || kamak__atomic_load(&sinks[0].calls) < 1000; i++) {
        race_sink *cur = &sinks[i % 2];
        kamak__atomic_store(&cur->live, 1);
        kamak_sink sink = {race_send, NULL, cur};
        kamak_session_set_sink(s, &sink);
        kamak__atomic_store(&sinks[1 - i % 2].live, 0); /* replaced: not called again */
    }
    kamak_session_destroy(s);
    kamak__atomic_store(&sinks[0].live, 0);
    kamak__atomic_store(&sinks[1].live, 0);
    kamak__atomic_store(&r.stop, 1);
    kamak__thread_join(&th[0]);
    kamak__thread_join(&th[1]);
    EXPECT_EQ(0, kamak__atomic_load(&sinks[0].bad));
    EXPECT_EQ(0, kamak__atomic_load(&sinks[1].bad));
    gate_dispose(&replies);
    kamak_server_destroy(srv);
}

/* ---- Subscriptions --------------------------------------------------------- */

UTEST(notify, blocked_subscription_sink)
{
    static const bool graceful[] = {true, false};
    for (size_t i = 0; i < 2; i++) {
        kamak_server *srv = server();
        ASSERT_TRUE(srv != NULL);
        kamak_conn *conn = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
        gate g;
        gate_init(&g);
        ASSERT_EQ(KAMAK_PENDING, send_msg(srv, NULL, conn, &g,
                                          LISTEN("{\"toolsListChanged\":true,"
                                                 "\"resourceSubscriptions\":[\"test://a\"]}")));
        ASSERT_EQ((size_t)1, gate_count(&g));

        kamak__thread sender;
        gate_hold(&g);
        ASSERT_EQ(KAMAK_OK, kamak__thread_create(&sender, notify_tools, srv));
        gate_wait(&g);
        EXPECT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("test://a")));
        EXPECT_EQ((size_t)3, gate_count(&g));

        /* Ending it does not wait, but the exchange is over only after the send. */
        if (graceful[i]) {
            kamak_server_end_subscriptions(srv);
        } else {
            kamak_conn_cancel_all(conn);
        }
        EXPECT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("test://a")));
        EXPECT_EQ((size_t)3, gate_count(&g));
        EXPECT_EQ((size_t)0, gate_done_count(&g));
        EXPECT_EQ((size_t)1, kamak_server_subscription_count(srv));
        EXPECT_EQ((size_t)1, kamak_conn_inflight(conn));
        gate_open(&g);
        kamak__thread_join(&sender);
        EXPECT_EQ((size_t)1, g.done);
        EXPECT_EQ((size_t)0, kamak_server_subscription_count(srv));
        EXPECT_EQ((size_t)0, kamak_conn_inflight(conn));
        ASSERT_EQ(graceful[i] ? (size_t)4 : (size_t)3, g.count);
        if (graceful[i]) {
            EXPECT_EQ((unsigned)KAMAK_SINK_FINAL, g.flags[3]);
            EXPECT_TRUE(strstr(g.msgs[3], "\"id\":\"s1\",\"result\":") != NULL);
        }
        kamak_conn_destroy(conn);
        kamak_server_destroy(srv);
        gate_dispose(&g);
    }
}

typedef struct listen_ctx {
    kamak_server *srv;
    kamak_conn *conn;
    gate *g;
    kamak_status st;
} listen_ctx;

static void listen_thread(void *arg)
{
    listen_ctx *l = arg;
    l->st = send_msg(l->srv, NULL, l->conn, l->g, LISTEN("{\"toolsListChanged\":true}"));
}

UTEST(notify, subscription_cancelled_while_it_is_acknowledged)
{
    kamak_server *srv = server();
    ASSERT_TRUE(srv != NULL);
    kamak_conn *conn = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
    gate g;
    gate_init(&g);
    gate_hold(&g);
    listen_ctx l = {srv, conn, &g, KAMAK_OK};
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, listen_thread, &l));
    gate_wait(&g);
    kamak_conn_destroy(conn);
    EXPECT_EQ((size_t)0, gate_done_count(&g));
    gate_open(&g);
    kamak__thread_join(&th);
    EXPECT_EQ(KAMAK_PENDING, l.st);
    EXPECT_EQ((size_t)1, g.done);
    EXPECT_EQ((size_t)0, kamak_server_subscription_count(srv));
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
    EXPECT_EQ((size_t)1, g.count); /* the acknowledgement */
    kamak_server_destroy(srv);
    gate_dispose(&g);
}

static void set_message(void *arg)
{
    if (kamak_call_set_task_message(arg, KAMAK_STR("halfway")) != KAMAK_OK) {
        g_task_call = NULL;
    }
}

UTEST(notify, task_states_stay_in_order)
{
    kamak_server *srv = server();
    ASSERT_TRUE(srv != NULL);
    gate replies;
    gate g;
    gate_init(&replies);
    gate_init(&g);
    ASSERT_EQ(KAMAK_OK, send_msg(srv, NULL, NULL, &replies,
                                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                                 "\"params\":{" META ",\"name\":\"bg\"}}"));
    ASSERT_EQ((size_t)1, replies.count);
    const char *id = strstr(replies.msgs[0], "\"taskId\":\"");
    ASSERT_TRUE(id != NULL);
    id += strlen("\"taskId\":\"");
    char msg[1024];
    (void)snprintf(msg, sizeof msg, LISTEN("{\"taskIds\":[\"%.32s\"]}"), id);
    ASSERT_EQ(KAMAK_PENDING, send_msg(srv, NULL, NULL, &g, msg));
    ASSERT_EQ((size_t)2, gate_count(&g)); /* acknowledged, working */

    kamak__thread th;
    gate_hold(&g);
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, set_message, g_task_call));
    gate_wait(&g);
    (void)snprintf(msg, sizeof msg,
                   "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tasks/cancel\",\"params\":{" META
                   ",\"taskId\":\"%.32s\"}}",
                   id);
    EXPECT_EQ(KAMAK_OK, send_msg(srv, NULL, NULL, &replies, msg));
    EXPECT_EQ((size_t)3, gate_count(&g)); /* left to the thread that is sending */
    gate_open(&g);
    kamak__thread_join(&th);
    ASSERT_TRUE(g_task_call != NULL);
    ASSERT_EQ((size_t)4, g.count);
    EXPECT_TRUE(strstr(g.msgs[2], "\"status\":\"working\"") != NULL);
    EXPECT_TRUE(strstr(g.msgs[2], "\"statusMessage\":\"halfway\"") != NULL);
    EXPECT_TRUE(strstr(g.msgs[3], "\"status\":\"cancelled\"") != NULL);
    kamak_call_complete(g_task_call, KAMAK_ERR_CANCELLED);
    kamak_server_end_subscriptions(srv);
    EXPECT_EQ((size_t)1, g.done);
    kamak_server_destroy(srv);
    gate_dispose(&g);
    gate_dispose(&replies);
}

/* ---- stdio ----------------------------------------------------------------- */

typedef struct pipe_io {
    gate out; /* one message for each write, newlines too */
    const char *in;
    bool eof;
    kamak_server *srv;
    kamak_status st;
    kamak__atomic over;
} pipe_io;

static kamak_status pipe_read(void *user, void *buf, size_t cap, size_t *got)
{
    pipe_io *p = user;
    kamak__mutex_lock(&p->out.mu);
    while (p->in == NULL && !p->eof) {
        kamak__cond_wait(&p->out.cv, &p->out.mu);
    }
    *got = 0;
    if (p->in != NULL) {
        *got = strlen(p->in) < cap ? strlen(p->in) : cap;
        memcpy(buf, p->in, *got);
        p->in = NULL;
    }
    kamak__mutex_unlock(&p->out.mu);
    return KAMAK_OK;
}

static kamak_status pipe_write(void *user, const void *buf, size_t len)
{
    pipe_io *p = user;
    return gate_send(&p->out, (kamak_str){buf, len}, 0);
}

static void pipe_feed(pipe_io *p, const char *in)
{
    kamak__mutex_lock(&p->out.mu);
    p->in = in;
    p->eof = in == NULL;
    kamak__cond_broadcast(&p->out.cv);
    kamak__mutex_unlock(&p->out.mu);
}

static void serve(void *arg)
{
    pipe_io *p = arg;
    kamak_stdio_options o = KAMAK_STDIO_OPTIONS_INIT;
    o.read_fn = pipe_read;
    o.write_fn = pipe_write;
    o.io_user = p;
    p->st = kamak_stdio_serve(p->srv, &o);
    kamak__atomic_store(&p->over, 1);
}

/* Waits up to 10 s for n writes. */
static bool pipe_written(pipe_io *p, size_t n)
{
    for (int i = 0; i < 2000 && gate_count(&p->out) < n; i++) {
        pause_ms(5);
    }
    return gate_count(&p->out) >= n;
}

UTEST(notify, blocked_stdout)
{
    pipe_io p;
    memset(&p, 0, sizeof p);
    gate_init(&p.out);
    p.srv = server();
    ASSERT_TRUE(p.srv != NULL);
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, serve, &p));
    pipe_feed(&p, INITIALIZE "\n" INITIALIZED "\n");
    ASSERT_TRUE(pipe_written(&p, 2));

    /* Requests are still read while a notification is being written. */
    kamak__thread sender;
    gate_hold(&p.out);
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&sender, notify_tools, p.srv));
    gate_wait(&p.out);
    pipe_feed(&p, CALL_ECHO "\n");
    for (int i = 0; i < 2000 && kamak__atomic_load(&g_echo_calls) == 0; i++) {
        pause_ms(5);
    }
    EXPECT_EQ(1, kamak__atomic_load(&g_echo_calls));
    EXPECT_EQ((size_t)3, gate_count(&p.out)); /* its response waits */
    gate_open(&p.out);
    kamak__thread_join(&sender);
    ASSERT_TRUE(pipe_written(&p, 6));

    /* The input ends while a notification is being written. */
    gate_hold(&p.out);
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&sender, notify_tools, p.srv));
    gate_wait(&p.out);
    pipe_feed(&p, NULL);
    pause_ms(30);
    EXPECT_EQ(0, kamak__atomic_load(&p.over));
    gate_open(&p.out);
    kamak__thread_join(&sender);
    kamak__thread_join(&th);
    EXPECT_EQ(KAMAK_OK, p.st);
    ASSERT_EQ((size_t)8, p.out.count);
    EXPECT_TRUE(strstr(p.out.msgs[2], "notifications/tools/list_changed") != NULL);
    EXPECT_TRUE(strstr(p.out.msgs[4], "\"id\":3,") != NULL);
    EXPECT_TRUE(strstr(p.out.msgs[6], "notifications/tools/list_changed") != NULL);
    for (size_t i = 1; i < p.out.count; i += 2) {
        EXPECT_STREQ("\n", p.out.msgs[i]);
    }
    kamak_server_destroy(p.srv);
    gate_dispose(&p.out);
}
