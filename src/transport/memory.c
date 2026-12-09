/* SPDX-License-Identifier: Apache-2.0 */
/*
 * In-memory client transport: dispatches each outbound message to an
 * mcp_server in-process and queues what the server sends until the client
 * polls. Server handlers may complete from other threads, so the queue is
 * locked. In stdio mode the connection has a server session, so a legacy
 * client (initialize) works too; its unsolicited messages arrive with
 * exchange 0.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DARWIN_C_SOURCE /* pthread_cond_timedwait_relative_np (sys.h) */
#endif

#include <string.h>

#include "internal.h"
#include "mcp/client.h"
#include "mcp/server.h"
#include "sys.h"

typedef struct mem_event {
    uint64_t exchange;
    bool end;
    int http_status;
    char *data;
    size_t len;
    struct mem_event *next;
} mem_event;

typedef struct mem_tr mem_tr;

typedef struct mem_x {
    mem_tr *t;
    uint64_t exchange;
    mcp_conn *conn; /* HTTP mode: one per exchange */
    int status;     /* HTTP status implied by the final response */
    bool cancelled;
    bool sent;
    struct mem_x *next;
} mem_x;

struct mem_tr {
    const mcp_allocator *alloc;
    mcp_server *srv;
    bool http;
    mcp_client *client;
    mcp__mutex mu;
    mcp__cond cv;
    mem_event *head;
    mem_event *tail;
    mcp_conn *conn;       /* stdio mode */
    mcp_session *session; /* stdio mode */
    mem_x *xs;            /* exchanges the server has not finished */
};

static void push(mem_tr *t, mem_event *e)
{
    if (t->tail != NULL) {
        t->tail->next = e;
    } else {
        t->head = e;
    }
    t->tail = e;
    mcp__cond_broadcast(&t->cv);
}

static mcp_status x_send(void *ctx, mcp_str message, unsigned flags)
{
    mem_x *x = ctx;
    mem_tr *t = x->t;
    mem_event *e = mcp__calloc(t->alloc, 1, sizeof *e);
    char *data = mcp__malloc(t->alloc, message.len + 1);
    if (e == NULL || data == NULL) {
        mcp__free(t->alloc, e);
        mcp__free(t->alloc, data);
        return MCP_ERR_NO_MEMORY;
    }
    memcpy(data, message.ptr, message.len);
    data[message.len] = '\0';
    e->exchange = t->http ? x->exchange : 0;
    e->data = data;
    e->len = message.len;
    mcp__mutex_lock(&t->mu);
    x->sent = true;
    if ((flags & MCP_SINK_FINAL) != 0) {
        x->status = (flags & MCP_SINK_REJECTED) != 0    ? 400
                    : (flags & MCP_SINK_NOT_FOUND) != 0 ? 404
                                                        : 200;
    }
    if (x->cancelled) {
        mcp__mutex_unlock(&t->mu);
        mcp__free(t->alloc, data);
        mcp__free(t->alloc, e);
        return MCP_OK;
    }
    push(t, e);
    mcp__mutex_unlock(&t->mu);
    return MCP_OK;
}

static void x_done(void *ctx)
{
    mem_x *x = ctx;
    mem_tr *t = x->t;
    mem_event *e = NULL;
    if (t->http && x->exchange != 0) {
        e = mcp__calloc(t->alloc, 1, sizeof *e);
    }
    mcp__mutex_lock(&t->mu);
    for (mem_x **pp = &t->xs; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == x) {
            *pp = x->next;
            break;
        }
    }
    if (e != NULL && !x->cancelled) {
        e->exchange = x->exchange;
        e->end = true;
        e->http_status = x->sent ? x->status : 202;
        push(t, e);
        e = NULL;
    }
    mcp__cond_broadcast(&t->cv);
    mcp_conn *conn = x->conn;
    /* Once x is unlinked m_destroy may free t: touch only locals after unlocking. */
    const mcp_allocator *alloc = t->alloc;
    mcp__mutex_unlock(&t->mu);
    mcp__free(alloc, e);
    mcp_conn_destroy(conn);
    mcp__free(alloc, x);
}

/* The session's channel for messages outside any request (stdio mode). */
static mcp_status session_send(void *ctx, mcp_str message, unsigned flags)
{
    (void)flags;
    mem_tr *t = ctx;
    mem_event *e = mcp__calloc(t->alloc, 1, sizeof *e);
    char *data = mcp__malloc(t->alloc, message.len + 1);
    if (e == NULL || data == NULL) {
        mcp__free(t->alloc, e);
        mcp__free(t->alloc, data);
        return MCP_ERR_NO_MEMORY;
    }
    memcpy(data, message.ptr, message.len);
    data[message.len] = '\0';
    e->data = data;
    e->len = message.len;
    mcp__mutex_lock(&t->mu);
    push(t, e);
    mcp__mutex_unlock(&t->mu);
    return MCP_OK;
}

static void m_attach(void *ctx, mcp_client *client)
{
    ((mem_tr *)ctx)->client = client;
}

static mcp_status m_send(void *ctx, const mcp_client_message *msg)
{
    mem_tr *t = ctx;
    mem_x *x = mcp__calloc(t->alloc, 1, sizeof *x);
    if (x == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    x->t = t;
    x->exchange = msg->exchange;
    x->status = 200;
    if (t->http && mcp_conn_create(t->srv, &x->conn) != MCP_OK) {
        mcp__free(t->alloc, x);
        return MCP_ERR_NO_MEMORY;
    }
    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = msg->body;
    in.conn = t->http ? x->conn : t->conn;
    in.http = t->http;
    in.headers = msg->headers;
    in.header_count = msg->header_count;
    in.session = t->session;
    mcp__mutex_lock(&t->mu);
    x->next = t->xs;
    t->xs = x;
    mcp__mutex_unlock(&t->mu);
    mcp_sink sink = {x_send, x_done, x};
    mcp_status st = mcp_server_dispatch(t->srv, &in, &sink);
    if (st != MCP_OK && st != MCP_PENDING) {
        x_done(x); /* the engine did not take the exchange */
        return st;
    }
    return MCP_OK;
}

static void m_cancel(void *ctx, uint64_t exchange)
{
    mem_tr *t = ctx;
    mcp_conn *conn = NULL;
    mcp__mutex_lock(&t->mu);
    for (mem_x *x = t->xs; x != NULL; x = x->next) {
        if (x->exchange == exchange && !x->cancelled) {
            x->cancelled = true;
            conn = x->conn; /* taken over: x_done no longer destroys it */
            x->conn = NULL;
            break;
        }
    }
    mcp__mutex_unlock(&t->mu);
    mcp_conn_destroy(conn); /* cancels the request; freed once it completes */
}

static mcp_status m_poll(void *ctx, int timeout_ms)
{
    mem_tr *t = ctx;
    mcp__mutex_lock(&t->mu);
    if (t->head == NULL && timeout_ms != 0) {
        if (timeout_ms < 0) {
            while (t->head == NULL && t->xs != NULL) {
                mcp__cond_wait(&t->cv, &t->mu);
            }
        } else {
            mcp__cond_timedwait(&t->cv, &t->mu, (uint32_t)timeout_ms);
        }
    }
    mem_event *e = t->head;
    t->head = NULL;
    t->tail = NULL;
    mcp__mutex_unlock(&t->mu);
    mcp_status st = MCP_OK;
    while (e != NULL) {
        mem_event *next = e->next;
        if (e->end) {
            mcp_client_exchange_end(t->client, e->exchange, MCP_OK, e->http_status);
        } else if (st == MCP_OK) {
            st = mcp_client_deliver(t->client, e->exchange, (mcp_str){e->data, e->len});
        }
        mcp__free(t->alloc, e->data);
        mcp__free(t->alloc, e);
        e = next;
    }
    return st;
}

static void m_destroy(void *ctx)
{
    mem_tr *t = ctx;
    /* Cancel what the server still runs and give it a moment to finish. */
    mcp__mutex_lock(&t->mu);
    for (mem_x *x = t->xs; x != NULL; x = x->next) {
        x->cancelled = true;
    }
    mcp__mutex_unlock(&t->mu);
    mcp_session_destroy(t->session); /* ends calls waiting for client responses */
    if (t->conn != NULL) {
        mcp_conn_cancel_all(t->conn);
    }
    for (;;) {
        mcp_conn *conn = NULL;
        mcp__mutex_lock(&t->mu);
        for (mem_x *x = t->xs; x != NULL && conn == NULL; x = x->next) {
            conn = x->conn;
            x->conn = NULL;
        }
        bool more = t->xs != NULL;
        if (more && conn == NULL) {
            mcp__cond_timedwait(&t->cv, &t->mu, 50);
        }
        mcp__mutex_unlock(&t->mu);
        if (conn != NULL) {
            mcp_conn_destroy(conn); /* cancels; x_done no longer touches it */
        } else if (!more) {
            break;
        }
    }
    mcp_conn_destroy(t->conn);
    mem_event *e = t->head;
    while (e != NULL) {
        mem_event *next = e->next;
        mcp__free(t->alloc, e->data);
        mcp__free(t->alloc, e);
        e = next;
    }
    mcp__cond_dispose(&t->cv);
    mcp__mutex_dispose(&t->mu);
    mcp__free(t->alloc, t);
}

mcp_status mcp_memory_transport_create(mcp_server *server, bool http, mcp_client_transport *out)
{
    if (server == NULL || !MCP__OUT_VALID(out)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    const mcp_allocator *alloc = mcp_allocator_default();
    mem_tr *t = mcp__calloc(alloc, 1, sizeof *t);
    if (t == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    t->alloc = alloc;
    t->srv = server;
    t->http = http;
    if (!http && (mcp_conn_create(server, &t->conn) != MCP_OK ||
                  mcp_session_create(server, &t->session) != MCP_OK)) {
        mcp_conn_destroy(t->conn);
        mcp__free(alloc, t);
        return MCP_ERR_NO_MEMORY;
    }
    mcp__mutex_init(&t->mu);
    mcp__cond_init(&t->cv);
    if (t->session != NULL) {
        mcp_sink unsolicited = {session_send, NULL, t};
        mcp_session_set_sink(t->session, &unsolicited);
    }
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    tr.attach = m_attach;
    tr.send = m_send;
    tr.cancel = m_cancel;
    tr.poll = m_poll;
    tr.destroy = m_destroy;
    tr.ctx = t;
    tr.flags = http ? MCP_CLIENT_TRANSPORT_HTTP : 0;
    mcp__out_copy(out, &tr, sizeof tr);
    return MCP_OK;
}
