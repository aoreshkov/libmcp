/* SPDX-License-Identifier: Apache-2.0 */
/*
 * In-memory client transport: dispatches each outbound message to an
 * kamak_server in-process and queues what the server sends until the client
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
#include "kamak/client.h"
#include "kamak/server.h"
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
    kamak_conn *conn; /* HTTP mode: one per exchange */
    int status;       /* HTTP status implied by the final response */
    bool cancelled;
    bool sent;
    struct mem_x *next;
} mem_x;

struct mem_tr {
    const kamak_allocator *alloc;
    kamak_server *srv;
    bool http;
    kamak_client *client;
    kamak__mutex mu;
    kamak__cond cv;
    mem_event *head;
    mem_event *tail;
    kamak_conn *conn;       /* stdio mode */
    kamak_session *session; /* stdio mode */
    mem_x *xs;              /* exchanges the server has not finished */
};

static void push(mem_tr *t, mem_event *e)
{
    if (t->tail != NULL) {
        t->tail->next = e;
    } else {
        t->head = e;
    }
    t->tail = e;
    kamak__cond_broadcast(&t->cv);
}

static kamak_status x_send(void *ctx, kamak_str message, unsigned flags)
{
    mem_x *x = ctx;
    mem_tr *t = x->t;
    mem_event *e = kamak__calloc(t->alloc, 1, sizeof *e);
    char *data = kamak__malloc_str(t->alloc, message.len);
    if (e == NULL || data == NULL) {
        kamak__free(t->alloc, e);
        kamak__free(t->alloc, data);
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(data, message.ptr, message.len);
    data[message.len] = '\0';
    e->exchange = t->http ? x->exchange : 0;
    e->data = data;
    e->len = message.len;
    kamak__mutex_lock(&t->mu);
    x->sent = true;
    if ((flags & KAMAK_SINK_FINAL) != 0) {
        x->status = (flags & KAMAK_SINK_REJECTED) != 0    ? 400
                    : (flags & KAMAK_SINK_NOT_FOUND) != 0 ? 404
                                                          : 200;
    }
    if (x->cancelled) {
        kamak__mutex_unlock(&t->mu);
        kamak__free(t->alloc, data);
        kamak__free(t->alloc, e);
        return KAMAK_OK;
    }
    push(t, e);
    kamak__mutex_unlock(&t->mu);
    return KAMAK_OK;
}

static void x_done(void *ctx)
{
    mem_x *x = ctx;
    mem_tr *t = x->t;
    mem_event *e = NULL;
    if (t->http && x->exchange != 0) {
        e = kamak__calloc(t->alloc, 1, sizeof *e);
    }
    kamak__mutex_lock(&t->mu);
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
    kamak__cond_broadcast(&t->cv);
    kamak_conn *conn = x->conn;
    /* Once x is unlinked m_destroy may free t: touch only locals after unlocking. */
    const kamak_allocator *alloc = t->alloc;
    kamak__mutex_unlock(&t->mu);
    kamak__free(alloc, e);
    kamak_conn_destroy(conn);
    kamak__free(alloc, x);
}

/* The session's channel for messages outside any request (stdio mode). */
static kamak_status session_send(void *ctx, kamak_str message, unsigned flags)
{
    (void)flags;
    mem_tr *t = ctx;
    mem_event *e = kamak__calloc(t->alloc, 1, sizeof *e);
    char *data = kamak__malloc_str(t->alloc, message.len);
    if (e == NULL || data == NULL) {
        kamak__free(t->alloc, e);
        kamak__free(t->alloc, data);
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(data, message.ptr, message.len);
    data[message.len] = '\0';
    e->data = data;
    e->len = message.len;
    kamak__mutex_lock(&t->mu);
    push(t, e);
    kamak__mutex_unlock(&t->mu);
    return KAMAK_OK;
}

static void m_attach(void *ctx, kamak_client *client)
{
    ((mem_tr *)ctx)->client = client;
}

static kamak_status m_send(void *ctx, const kamak_client_message *msg)
{
    mem_tr *t = ctx;
    mem_x *x = kamak__calloc(t->alloc, 1, sizeof *x);
    if (x == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    x->t = t;
    x->exchange = msg->exchange;
    x->status = 200;
    if (t->http && kamak_conn_create(t->srv, &x->conn) != KAMAK_OK) {
        kamak__free(t->alloc, x);
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = msg->body;
    in.conn = t->http ? x->conn : t->conn;
    in.http = t->http;
    in.headers = msg->headers;
    in.header_count = msg->header_count;
    in.session = t->session;
    kamak__mutex_lock(&t->mu);
    x->next = t->xs;
    t->xs = x;
    kamak__mutex_unlock(&t->mu);
    kamak_sink sink = {x_send, x_done, x};
    kamak_status st = kamak_server_dispatch(t->srv, &in, &sink);
    if (st != KAMAK_OK && st != KAMAK_PENDING) {
        x_done(x); /* the engine did not take the exchange */
        return st;
    }
    return KAMAK_OK;
}

static void m_cancel(void *ctx, uint64_t exchange)
{
    mem_tr *t = ctx;
    kamak_conn *conn = NULL;
    kamak__mutex_lock(&t->mu);
    for (mem_x *x = t->xs; x != NULL; x = x->next) {
        if (x->exchange == exchange && !x->cancelled) {
            x->cancelled = true;
            conn = x->conn; /* taken over: x_done no longer destroys it */
            x->conn = NULL;
            break;
        }
    }
    kamak__mutex_unlock(&t->mu);
    kamak_conn_destroy(conn); /* cancels the request; freed once it completes */
}

static kamak_status m_poll(void *ctx, int timeout_ms)
{
    mem_tr *t = ctx;
    kamak__mutex_lock(&t->mu);
    if (t->head == NULL && timeout_ms != 0) {
        if (timeout_ms < 0) {
            while (t->head == NULL && t->xs != NULL) {
                kamak__cond_wait(&t->cv, &t->mu);
            }
        } else {
            kamak__cond_timedwait(&t->cv, &t->mu, (uint32_t)timeout_ms);
        }
    }
    mem_event *e = t->head;
    t->head = NULL;
    t->tail = NULL;
    kamak__mutex_unlock(&t->mu);
    kamak_status st = KAMAK_OK;
    while (e != NULL) {
        mem_event *next = e->next;
        if (e->end) {
            kamak_client_exchange_end(t->client, e->exchange, KAMAK_OK, e->http_status);
        } else if (st == KAMAK_OK) {
            st = kamak_client_deliver(t->client, e->exchange, (kamak_str){e->data, e->len});
        }
        kamak__free(t->alloc, e->data);
        kamak__free(t->alloc, e);
        e = next;
    }
    return st;
}

static void m_destroy(void *ctx)
{
    mem_tr *t = ctx;
    /* Cancel what the server still runs and give it a moment to finish. */
    kamak__mutex_lock(&t->mu);
    for (mem_x *x = t->xs; x != NULL; x = x->next) {
        x->cancelled = true;
    }
    kamak__mutex_unlock(&t->mu);
    kamak_session_destroy(t->session); /* ends calls waiting for client responses */
    if (t->conn != NULL) {
        kamak_conn_cancel_all(t->conn);
    }
    for (;;) {
        kamak_conn *conn = NULL;
        kamak__mutex_lock(&t->mu);
        for (mem_x *x = t->xs; x != NULL && conn == NULL; x = x->next) {
            conn = x->conn;
            x->conn = NULL;
        }
        bool more = t->xs != NULL;
        if (more && conn == NULL) {
            kamak__cond_timedwait(&t->cv, &t->mu, 50);
        }
        kamak__mutex_unlock(&t->mu);
        if (conn != NULL) {
            kamak_conn_destroy(conn); /* cancels; x_done no longer touches it */
        } else if (!more) {
            break;
        }
    }
    kamak_conn_destroy(t->conn);
    mem_event *e = t->head;
    while (e != NULL) {
        mem_event *next = e->next;
        kamak__free(t->alloc, e->data);
        kamak__free(t->alloc, e);
        e = next;
    }
    kamak__cond_dispose(&t->cv);
    kamak__mutex_dispose(&t->mu);
    kamak__free(t->alloc, t);
}

kamak_status kamak_memory_transport_create(kamak_server *server, bool http,
                                           kamak_client_transport *out)
{
    if (server == NULL || !KAMAK__OUT_VALID(out)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    const kamak_allocator *alloc = kamak_allocator_default();
    mem_tr *t = kamak__calloc(alloc, 1, sizeof *t);
    if (t == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->alloc = alloc;
    t->srv = server;
    t->http = http;
    if (!http && (kamak_conn_create(server, &t->conn) != KAMAK_OK ||
                  kamak_session_create(server, &t->session) != KAMAK_OK)) {
        kamak_conn_destroy(t->conn);
        kamak__free(alloc, t);
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak__mutex_init(&t->mu);
    kamak__cond_init(&t->cv);
    if (t->session != NULL) {
        kamak_sink unsolicited = {session_send, NULL, t};
        kamak_session_set_sink(t->session, &unsolicited);
    }
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.attach = m_attach;
    tr.send = m_send;
    tr.cancel = m_cancel;
    tr.poll = m_poll;
    tr.destroy = m_destroy;
    tr.ctx = t;
    tr.flags = http ? KAMAK_CLIENT_TRANSPORT_HTTP : 0;
    kamak__out_copy(out, &tr, sizeof tr);
    return KAMAK_OK;
}
