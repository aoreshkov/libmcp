/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Streamable HTTP adapter: one HTTP request in, one MCP exchange out through
 * an mcp_http_responder. Framework-neutral; see mcp/http.h.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DARWIN_C_SOURCE /* pthread_cond_timedwait_relative_np (sys.h) */
#endif

#include "mcp/http.h"

#include "atomic.h"
#include "auth_internal.h"
#include "crypto.h"
#include "http_parser.h"
#include "internal.h"
#include "server_internal.h"
#include "sys.h"

#include <stdio.h>
#include <time.h>

#define MCP__HTTP_DEFAULT_MAX_BODY ((size_t)4 * 1024 * 1024)
#define MCP__HTTP_DEFAULT_MAX_SESSIONS ((size_t)1024)
#define MCP__HTTP_DEFAULT_SESSION_IDLE_MS (30u * 60u * 1000u)
#define MCP__HTTP_DEFAULT_REPLAY_MS 60000u

/* A stored event of a resumable response stream: its complete SSE text. */
typedef struct hevent {
    struct hevent *next;
    uint64_t seq;
    size_t len;
    char data[];
} hevent;

/* A session of a session-based revision, known by its Mcp-Session-Id. */
typedef struct hsess {
    mcp_session *s;            /* the owner reference: mcp_session_destroy releases it */
    uint64_t last_used;        /* monotonic ms */
    mcp_http_exchange *stream; /* the open GET stream, or NULL */
    struct hsess *prev;        /* ep->sessions, most recently used first */
    struct hsess *next;
    size_t principal_len; /* the principal that started the session */
    char principal[];
} hsess;

struct mcp_http_endpoint {
    mcp_server *srv;
    const mcp_allocator *alloc;
    mcp_arena *arena; /* copies of the allow-lists */
    mcp_str *origins;
    size_t origin_count;
    bool any_origin;
    mcp_str *hosts;
    size_t host_count;
    bool any_host;
    size_t max_body;
    mcp__mutex mu;           /* guards the open list and the visit marks */
    mcp_http_exchange *open; /* exchanges whose response has not ended */
    size_t open_count;
    size_t live;         /* guarded by mu: exchanges not yet freed */
    mcp__cond idle;      /* signalled when live drops to 0 */
    mcp__mutex sweep_mu; /* one keepalive or end-subscriptions sweep at a time */
    unsigned sweep_gen;  /* guarded by mu */
    bool sessions_enabled;
    size_t max_sessions;
    uint32_t session_idle_ms;
    mcp__mutex smu; /* guards the session table and each hsess */
    hsess *sessions;
    size_t session_count;
    mcp__auth_rs *auth; /* NULL: no authorization */
    /* Stream resumption: off when replay_bytes is 0. */
    size_t replay_bytes;        /* events kept per stream */
    uint32_t replay_ms;         /* how long a disconnected stream waits */
    uint64_t next_stream;       /* guarded by mu: the number of the next resumable stream */
    mcp_http_exchange *streams; /* guarded by mu: resumable streams, each with a reference */
};

struct mcp_http_exchange {
    mcp_http_endpoint *ep;
    mcp_http_responder res;
    mcp_conn *conn;       /* one per exchange: closing it cancels the request */
    mcp_session *session; /* a reference, or NULL */
    bool provisional;     /* session created for this request; initialize may activate it */
    bool get;             /* a session's GET stream (resumable with sse_replay_bytes) */
    mcp__mutex mu;        /* serializes responder calls; guards the flags below */
    mcp__atomic refs;     /* the engine (until done) and the caller (until close) */
    bool started;
    bool sse;
    bool ended;
    bool closed;
    bool in_list;   /* guarded by ep->mu */
    unsigned visit; /* guarded by ep->mu: last sweep that visited it */
    mcp_http_exchange *prev;
    mcp_http_exchange *next;
    /*
     * A resumable stream (sse_replay_bytes): a response stream or a session's
     * GET stream, guarded by mu. Its events are kept, and `target` is the
     * exchange whose responder carries it: this one, a GET that resumed it, or
     * NULL while the client is away. Writes to another exchange's responder
     * take that exchange's mu after this one's.
     */
    uint64_t stream_no;
    uint64_t seq;  /* the last event's number */
    uint64_t lost; /* events up to this number were dropped */
    hevent *ev_head;
    hevent *ev_tail;
    size_t ev_bytes;
    mcp_http_exchange *target;
    /* In ep->streams, guarded by ep->mu. */
    uint64_t parked_at; /* when the stream lost its connection; 0: carried */
    mcp_http_exchange *snext;
    mcp_http_exchange *sprev;
    /* A GET that resumes a stream: that stream, with a reference. */
    mcp_http_exchange *resumes;
    bool resumable;
    bool delivered; /* the response reached the client, or the stream ended: nothing to resume */
    bool final_stored;
    bool listed; /* guarded by ep->mu */
    bool resume; /* a GET that resumes a stream (see resumes) */
};

static void streams_drop_all(mcp_http_endpoint *ep);

/* ------------------------------------------------------------------------- */
/* Endpoint                                                                  */
/* ------------------------------------------------------------------------- */

static mcp_status copy_list(mcp_arena *a, const mcp_str *in, size_t n, mcp_str **out, bool *any)
{
    *out = NULL;
    *any = false;
    if (in == NULL) {
        return n == 0 ? MCP_OK : MCP_ERR_INVALID_ARGUMENT;
    }
    if (n == 0) {
        return MCP_OK;
    }
    *out = mcp__arena_alloc_n(a, n, sizeof(mcp_str));
    if (*out == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    for (size_t i = 0; i < n; i++) {
        if ((in[i].ptr == NULL && in[i].len != 0) || !mcp_utf8_valid(in[i])) {
            return MCP_ERR_INVALID_ARGUMENT;
        }
        if (mcp_str_eq(in[i], MCP_STR("*"))) {
            *any = true;
        }
        (*out)[i] = mcp_arena_strdup(a, in[i]);
        if ((*out)[i].ptr == NULL) {
            return MCP_ERR_NO_MEMORY;
        }
    }
    return MCP_OK;
}

mcp_status mcp_http_endpoint_create(mcp_server *srv, const mcp_http_options *options,
                                    mcp_http_endpoint **out)
{
    if (out == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (srv == NULL || (options != NULL && !MCP__OPTS_VALID(options, mcp_http_options))) {
        return MCP__OPTS_ERROR(options, mcp_http_options);
    }
    mcp_http_options o = MCP_HTTP_OPTIONS_INIT;
    if (options != NULL) {
        memcpy(&o, options, options->struct_size < sizeof o ? options->struct_size : sizeof o);
    }
    const mcp_allocator *alloc = mcp__server_alloc(srv);
    mcp_http_endpoint *ep = mcp__calloc(alloc, 1, sizeof *ep);
    if (ep == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    ep->srv = srv;
    ep->alloc = alloc;
    ep->max_body = o.max_body_bytes != 0 ? o.max_body_bytes : MCP__HTTP_DEFAULT_MAX_BODY;
    ep->sessions_enabled = srv->legacy_version_count != 0;
    ep->max_sessions = o.max_sessions != 0 ? o.max_sessions : MCP__HTTP_DEFAULT_MAX_SESSIONS;
    ep->session_idle_ms = o.session_idle_timeout_ms != 0 ? o.session_idle_timeout_ms
                                                         : MCP__HTTP_DEFAULT_SESSION_IDLE_MS;
    ep->replay_bytes = ep->sessions_enabled ? o.sse_replay_bytes : 0;
    ep->replay_ms =
        o.sse_replay_timeout_ms != 0 ? o.sse_replay_timeout_ms : MCP__HTTP_DEFAULT_REPLAY_MS;
    mcp_status st = mcp_arena_create(alloc, 0, 0, &ep->arena);
    if (st == MCP_OK) {
        st = copy_list(ep->arena, o.allowed_origins, o.allowed_origin_count, &ep->origins,
                       &ep->any_origin);
        ep->origin_count = o.allowed_origin_count;
    }
    if (st == MCP_OK) {
        st = copy_list(ep->arena, o.allowed_hosts, o.allowed_host_count, &ep->hosts, &ep->any_host);
        ep->host_count = o.allowed_host_count;
    }
    if (st == MCP_OK && o.auth != NULL) {
        st = mcp__auth_rs_create(alloc, o.auth, &ep->auth);
    }
    if (st != MCP_OK) {
        mcp_arena_destroy(ep->arena);
        mcp__free(alloc, ep);
        return st;
    }
    mcp__mutex_init(&ep->mu);
    mcp__cond_init(&ep->idle);
    mcp__mutex_init(&ep->sweep_mu);
    mcp__mutex_init(&ep->smu);
    *out = ep;
    return MCP_OK;
}

void mcp_http_endpoint_destroy(mcp_http_endpoint *ep)
{
    if (ep == NULL) {
        return;
    }
    streams_drop_all(ep);
    /* A deferred handler may still hold a closed exchange: wait until it completes. */
    mcp__mutex_lock(&ep->mu);
    while (ep->live != 0) {
        mcp__cond_wait(&ep->idle, &ep->mu);
    }
    mcp__mutex_unlock(&ep->mu);
    MCP__ASSERT(ep->open == NULL && "mcp_http_endpoint_destroy with open exchanges");
    while (ep->sessions != NULL) {
        hsess *r = ep->sessions;
        ep->sessions = r->next;
        mcp_session_destroy(r->s);
        mcp__free(ep->alloc, r);
    }
    mcp__mutex_dispose(&ep->smu);
    mcp__mutex_dispose(&ep->sweep_mu);
    mcp__cond_dispose(&ep->idle);
    mcp__mutex_dispose(&ep->mu);
    mcp__auth_rs_destroy(ep->auth);
    mcp_arena_destroy(ep->arena);
    mcp__free(ep->alloc, ep);
}

size_t mcp_http_endpoint_open_count(mcp_http_endpoint *ep)
{
    if (ep == NULL) {
        return 0;
    }
    mcp__mutex_lock(&ep->mu);
    size_t n = ep->open_count;
    mcp__mutex_unlock(&ep->mu);
    return n;
}

/* ------------------------------------------------------------------------- */
/* Host and Origin validation                                                */
/* ------------------------------------------------------------------------- */

/* Splits "host[:port]" (host may be a bracketed IPv6 literal). */
static bool split_host_port(mcp_str v, mcp_str *host, mcp_str *port)
{
    *port = (mcp_str){NULL, 0};
    if (v.len == 0) {
        return false;
    }
    size_t end = 0;
    if (v.ptr[0] == '[') {
        while (end < v.len && v.ptr[end] != ']') {
            end++;
        }
        if (end == v.len) {
            return false;
        }
        end++;
    } else {
        while (end < v.len && v.ptr[end] != ':') {
            end++;
        }
    }
    *host = (mcp_str){v.ptr, end};
    if (end < v.len) {
        if (v.ptr[end] != ':' || end + 1 == v.len) {
            return false;
        }
        *port = (mcp_str){v.ptr + end + 1, v.len - end - 1};
        for (size_t i = 0; i < port->len; i++) {
            if (port->ptr[i] < '0' || port->ptr[i] > '9') {
                return false;
            }
        }
    }
    return host->len != 0;
}

static bool is_loopback_host(mcp_str host)
{
    return mcp__http_ieq(host, MCP_STR("localhost")) || mcp_str_eq(host, MCP_STR("127.0.0.1")) ||
           mcp_str_eq(host, MCP_STR("[::1]"));
}

static bool host_allowed(const mcp_http_endpoint *ep, mcp_str value)
{
    if (ep->any_host) {
        return true;
    }
    mcp_str host;
    mcp_str port;
    if (!split_host_port(value, &host, &port)) {
        return false;
    }
    if (ep->hosts == NULL) {
        return is_loopback_host(host);
    }
    for (size_t i = 0; i < ep->host_count; i++) {
        mcp_str ah;
        mcp_str ap;
        if (split_host_port(ep->hosts[i], &ah, &ap) && mcp__http_ieq(ah, host) &&
            (ap.len == 0 || mcp_str_eq(ap, port))) {
            return true;
        }
    }
    return false;
}

static bool origin_allowed(const mcp_http_endpoint *ep, mcp_str origin)
{
    if (ep->any_origin) {
        return true;
    }
    if (ep->origins != NULL) {
        for (size_t i = 0; i < ep->origin_count; i++) {
            if (mcp__http_ieq(ep->origins[i], origin)) {
                return true;
            }
        }
        return false;
    }
    mcp_str rest;
    if (origin.len > 7 && mcp__http_ieq((mcp_str){origin.ptr, 7}, MCP_STR("http://"))) {
        rest = (mcp_str){origin.ptr + 7, origin.len - 7};
    } else if (origin.len > 8 && mcp__http_ieq((mcp_str){origin.ptr, 8}, MCP_STR("https://"))) {
        rest = (mcp_str){origin.ptr + 8, origin.len - 8};
    } else {
        return false; /* includes "null" */
    }
    mcp_str host;
    mcp_str port;
    return split_host_port(rest, &host, &port) && is_loopback_host(host);
}

/* ------------------------------------------------------------------------- */
/* Content negotiation                                                       */
/* ------------------------------------------------------------------------- */

static mcp_str media_type(mcp_str v)
{
    size_t n = 0;
    while (n < v.len && v.ptr[n] != ';') {
        n++;
    }
    mcp_str t = {v.ptr, n};
    while (t.len != 0 && (t.ptr[t.len - 1] == ' ' || t.ptr[t.len - 1] == '\t')) {
        t.len--;
    }
    while (t.len != 0 && (t.ptr[0] == ' ' || t.ptr[0] == '\t')) {
        t.ptr++;
        t.len--;
    }
    return t;
}

/* Both application/json and text/event-stream acceptable (wildcards count). */
static bool accept_ok(mcp_str accept)
{
    bool json = false;
    bool sse = false;
    size_t i = 0;
    while (i <= accept.len) {
        size_t start = i;
        while (i < accept.len && accept.ptr[i] != ',') {
            i++;
        }
        mcp_str t = media_type((mcp_str){accept.ptr + start, i - start});
        bool all = mcp_str_eq(t, MCP_STR("*/*"));
        json = json || all || mcp__http_ieq(t, MCP_STR("application/json")) ||
               mcp__http_ieq(t, MCP_STR("application/*"));
        sse = sse || all || mcp__http_ieq(t, MCP_STR("text/event-stream")) ||
              mcp__http_ieq(t, MCP_STR("text/*"));
        i++;
    }
    return json && sse;
}

/* ------------------------------------------------------------------------- */
/* Responses                                                                 */
/* ------------------------------------------------------------------------- */

static const mcp_header json_headers[] = {
    {MCP_STR_INIT("Content-Type"), MCP_STR_INIT("application/json")},
};
static const mcp_header sse_headers[] = {
    {MCP_STR_INIT("Content-Type"), MCP_STR_INIT("text/event-stream")},
    {MCP_STR_INIT("Cache-Control"), MCP_STR_INIT("no-cache")},
    {MCP_STR_INIT("X-Accel-Buffering"), MCP_STR_INIT("no")},
};

/*
 * A complete response with an optional JSON-RPC error body. It has no "id": it
 * answers the HTTP request, not a JSON-RPC one (the schema allows no null id),
 * and a client must not take it for the answer to a request it sent.
 */
static void respond_simple(const mcp_http_responder *res, int status, const char *message,
                           const mcp_header *extra, size_t extra_count)
{
    char body[256];
    size_t len = 0;
    mcp_header headers[3];
    size_t n = 0;
    for (size_t i = 0; i < extra_count && n < 2; i++) {
        headers[n++] = extra[i];
    }
    if (message != NULL) {
        /* `message` is a static string without characters that need escaping. */
        int k = snprintf(body, sizeof body,
                         "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,"
                         "\"message\":\"%s\"}}",
                         message);
        if (k > 0 && (size_t)k < sizeof body) {
            len = (size_t)k;
            headers[n++] = json_headers[0];
        }
    }
    if (res->start(res->ctx, status, headers, n, len) == MCP_OK && len != 0) {
        (void)res->write(res->ctx, body, len);
    }
    res->end(res->ctx);
}

static void events_free(mcp_http_exchange *x)
{
    while (x->ev_head != NULL) {
        hevent *e = x->ev_head;
        x->ev_head = e->next;
        mcp__free(x->ep->alloc, e);
    }
    x->ev_tail = NULL;
    x->ev_bytes = 0;
}

static void exchange_free(mcp_http_exchange *x)
{
    mcp_http_endpoint *ep = x->ep;
    events_free(x);
    mcp__mutex_dispose(&x->mu);
    mcp__free(ep->alloc, x);
    /* Last: once live is 0, mcp_http_endpoint_destroy() may free ep. */
    mcp__mutex_lock(&ep->mu);
    if (--ep->live == 0) {
        mcp__cond_broadcast(&ep->idle);
    }
    mcp__mutex_unlock(&ep->mu);
}

static void exchange_unref(mcp_http_exchange *x)
{
    if (mcp__atomic_add(&x->refs, -1) != 0) {
        return;
    }
    mcp_conn_destroy(x->conn);
    mcp__session_unref(x->session);
    exchange_free(x);
}

static void list_remove(mcp_http_exchange *x)
{
    mcp_http_endpoint *ep = x->ep;
    mcp__mutex_lock(&ep->mu);
    if (x->in_list) {
        if (x->prev != NULL) {
            x->prev->next = x->next;
        } else {
            ep->open = x->next;
        }
        if (x->next != NULL) {
            x->next->prev = x->prev;
        }
        x->in_list = false;
        ep->open_count--;
    }
    mcp__mutex_unlock(&ep->mu);
}

/* ---- Resumable response streams -------------------------------------------------- */

static uint64_t now_nonzero(void)
{
    uint64_t now = mcp__mono_ms();
    return now != 0 ? now : 1;
}

/*
 * Under x->mu: lists x in ep->streams (taking a reference) if it is not
 * there, and records since when it waits for a resume (0: it is carried).
 */
static void stream_list_locked(mcp_http_exchange *x, uint64_t parked_at)
{
    mcp_http_endpoint *ep = x->ep;
    mcp__mutex_lock(&ep->mu);
    if (!x->listed) {
        x->listed = true;
        x->sprev = NULL;
        x->snext = ep->streams;
        if (ep->streams != NULL) {
            ep->streams->sprev = x;
        }
        ep->streams = x;
        mcp__atomic_add(&x->refs, 1);
    }
    x->parked_at = parked_at;
    mcp__mutex_unlock(&ep->mu);
}

/* Under ep->mu. The list's reference passes to the caller. */
static void streams_unlink_locked(mcp_http_endpoint *ep, mcp_http_exchange *x)
{
    if (x->sprev != NULL) {
        x->sprev->snext = x->snext;
    } else {
        ep->streams = x->snext;
    }
    if (x->snext != NULL) {
        x->snext->sprev = x->sprev;
    }
    x->snext = x->sprev = NULL;
    x->listed = false;
    x->parked_at = 0;
}

/* Takes x out of ep->streams. True if it was there: the caller drops that reference. */
static bool streams_remove(mcp_http_exchange *x)
{
    mcp_http_endpoint *ep = x->ep;
    mcp__mutex_lock(&ep->mu);
    bool was = x->listed;
    if (was) {
        streams_unlink_locked(ep, x);
    }
    mcp__mutex_unlock(&ep->mu);
    return was;
}

static void get_detach(mcp_http_exchange *x);
static void stream_finish(mcp_http_exchange *x, bool end_response);

/*
 * x, taken out of ep->streams with the list's reference: unless a GET carries
 * it again, its events are dropped and its request is cancelled (a session's
 * GET stream ends instead).
 */
static void stream_abandon(mcp_http_exchange *x)
{
    mcp__mutex_lock(&x->mu);
    bool away = x->target == NULL;
    bool cancel = away && !x->ended && !x->get;
    if (away) {
        x->delivered = true; /* nothing to resume any more */
        events_free(x);
    }
    mcp__mutex_unlock(&x->mu);
    if (away && x->get) {
        get_detach(x);
        stream_finish(x, false);
    }
    if (cancel) {
        mcp_conn_cancel_all(x->conn);
    }
    exchange_unref(x);
}

/* Streams that waited too long for a resume. */
static void streams_expire(mcp_http_endpoint *ep)
{
    if (ep->replay_bytes == 0) {
        return;
    }
    for (;;) {
        uint64_t now = mcp__mono_ms();
        mcp_http_exchange *x = NULL;
        mcp__mutex_lock(&ep->mu);
        for (mcp_http_exchange *t = ep->streams; t != NULL; t = t->snext) {
            if (t->parked_at != 0 && now - t->parked_at >= ep->replay_ms) {
                x = t;
                streams_unlink_locked(ep, t);
                break;
            }
        }
        mcp__mutex_unlock(&ep->mu);
        if (x == NULL) {
            return;
        }
        stream_abandon(x);
    }
}

static void streams_drop_all(mcp_http_endpoint *ep)
{
    for (;;) {
        mcp__mutex_lock(&ep->mu);
        mcp_http_exchange *x = ep->streams;
        if (x != NULL) {
            streams_unlink_locked(ep, x);
        }
        mcp__mutex_unlock(&ep->mu);
        if (x == NULL) {
            return;
        }
        stream_abandon(x);
    }
}

static mcp_status write_event(const mcp_http_responder *res, mcp_str id_line, mcp_str message)
{
    static const char pre[] = "event: message\ndata: ";
    mcp_status st = id_line.len != 0 ? res->write(res->ctx, id_line.ptr, id_line.len) : MCP_OK;
    if (st == MCP_OK) {
        st = res->write(res->ctx, pre, sizeof pre - 1);
    }
    if (st == MCP_OK) {
        st = res->write(res->ctx, message.ptr, message.len);
    }
    if (st == MCP_OK) {
        st = res->write(res->ctx, "\n\n", 2);
    }
    return st;
}

/*
 * Under x->mu: numbers one event of a resumable stream, keeps it (dropping
 * the oldest beyond the limit, but never the newest) and sends it to the
 * stream's carrier, if any. A failed write leaves the stream waiting for a
 * resume.
 */
static void stream_send_locked(mcp_http_exchange *x, mcp_str message, unsigned flags)
{
    if (x->delivered) {
        return; /* abandoned: the request is being cancelled */
    }
    mcp_http_endpoint *ep = x->ep;
    char idb[64];
    uint64_t seq = ++x->seq;
    int k = snprintf(idb, sizeof idb, "id: %llu-%llu\n", (unsigned long long)x->stream_no,
                     (unsigned long long)seq);
    mcp_str id_line = {idb, k > 0 ? (size_t)k : 0};
    static const char pre[] = "event: message\ndata: ";
    size_t len = 0;
    size_t size = 0;
    hevent *e = NULL;
    if (!mcp__add_overflow(id_line.len + sizeof pre - 1 + 2, message.len, &len) &&
        !mcp__add_overflow(sizeof *e, len, &size)) {
        e = mcp__malloc(ep->alloc, size);
    }
    if (e != NULL) {
        e->next = NULL;
        e->seq = seq;
        e->len = len;
        char *w = e->data;
        memcpy(w, id_line.ptr, id_line.len);
        w += id_line.len;
        memcpy(w, pre, sizeof pre - 1);
        w += sizeof pre - 1;
        if (message.len != 0) {
            memcpy(w, message.ptr, message.len);
        }
        w += message.len;
        memcpy(w, "\n\n", 2);
        if (x->ev_tail != NULL) {
            x->ev_tail->next = e;
        } else {
            x->ev_head = e;
        }
        x->ev_tail = e;
        x->ev_bytes += len;
        while (x->ev_bytes > ep->replay_bytes && x->ev_head != x->ev_tail) {
            hevent *old = x->ev_head;
            x->ev_head = old->next;
            x->ev_bytes -= old->len;
            x->lost = old->seq;
            mcp__free(ep->alloc, old);
        }
    } else {
        x->lost = seq; /* not kept: a resume from before it would miss it */
    }
    if ((flags & MCP_SINK_FINAL) != 0) {
        x->final_stored = true;
    }
    mcp_http_exchange *t = x->target;
    if (t == NULL) {
        return;
    }
    mcp_status st = MCP_ERR_IO;
    if (t != x) {
        mcp__mutex_lock(&t->mu);
    }
    if (!t->closed && !t->ended) {
        st = e != NULL ? t->res.write(t->res.ctx, e->data, e->len)
                       : write_event(&t->res, id_line, message);
    }
    if (t != x) {
        mcp__mutex_unlock(&t->mu);
    }
    if (st != MCP_OK) {
        x->target = NULL; /* the connection is gone: wait for the client to resume */
        stream_list_locked(x, now_nonzero());
    }
}

static int status_for(unsigned flags)
{
    if (flags & MCP_SINK_REJECTED) {
        return 400;
    }
    if (flags & MCP_SINK_NOT_FOUND) {
        return 404;
    }
    return 200;
}

/* The response headers: base, plus Mcp-Session-Id for a session initialize started. */
static size_t response_headers(const mcp_http_exchange *x, bool with_session,
                               const mcp_header *base, size_t n, mcp_header *out)
{
    for (size_t i = 0; i < n; i++) {
        out[i] = base[i];
    }
    if (with_session) {
        out[n].name = MCP_STR("Mcp-Session-Id");
        out[n].value = mcp_session_id(x->session);
        n++;
    }
    return n;
}

static mcp_status sink_send(void *ctx, mcp_str message, unsigned flags)
{
    mcp_http_exchange *x = ctx;
    mcp_status st = MCP_OK;
    mcp_header hv[MCP__ARRAY_LEN(sse_headers) + 1];
    bool with_session = x->provisional && mcp_session_is_active(x->session);
    mcp__mutex_lock(&x->mu);
    bool kept = x->resumable && x->sse; /* a resumable stream outlives its connection */
    if (x->ended || (x->closed && !kept)) {
        st = MCP_ERR_IO;
    } else if (!x->started && (flags & MCP_SINK_FINAL)) {
        /* A response with nothing before it: a plain JSON body. */
        x->started = true;
        size_t hn =
            response_headers(x, with_session, json_headers, MCP__ARRAY_LEN(json_headers), hv);
        st = x->res.start(x->res.ctx, status_for(flags), hv, hn, message.len);
        if (st == MCP_OK) {
            st = x->res.write(x->res.ctx, message.ptr, message.len);
        }
    } else {
        if (!x->started) {
            x->started = true;
            x->sse = true;
            size_t hn =
                response_headers(x, with_session, sse_headers, MCP__ARRAY_LEN(sse_headers), hv);
            st = x->res.start(x->res.ctx, 200, hv, hn, MCP_HTTP_STREAM);
            if (st == MCP_OK && x->resumable) {
                x->target = x;
                mcp__mutex_lock(&x->ep->mu);
                x->stream_no = ++x->ep->next_stream;
                mcp__mutex_unlock(&x->ep->mu);
                stream_list_locked(x, 0);
            }
        }
        if (st == MCP_OK && x->resumable) {
            stream_send_locked(x, message, flags); /* kept even if the client is away */
        } else if (st == MCP_OK) {
            st = write_event(&x->res, (mcp_str){NULL, 0}, message);
        }
    }
    mcp__mutex_unlock(&x->mu);
    return st;
}

static void sink_done(void *ctx)
{
    mcp_http_exchange *x = ctx;
    mcp_http_exchange *carrier = NULL; /* a resuming GET whose response ended here */
    bool unlist = false;
    mcp__mutex_lock(&x->mu);
    if (x->resumable && x->sse) {
        /* End the carrier's response; without one, the stored response waits for a resume. */
        mcp_http_exchange *t = x->target;
        if (t == x && !x->ended) {
            x->res.end(x->res.ctx);
            x->delivered = true;
        } else if (t != NULL && t != x) {
            mcp__mutex_lock(&t->mu);
            if (!t->closed && !t->ended) {
                t->res.end(t->res.ctx);
            }
            if (!t->ended) {
                t->ended = true;
                carrier = t;
            }
            mcp__mutex_unlock(&t->mu);
            x->delivered = true;
        }
        unlist = x->delivered;
    } else if (!x->closed && !x->ended) {
        if (!x->started) {
            /* A notification or response from the client: accepted, no body. */
            x->started = true;
            (void)x->res.start(x->res.ctx, 202, NULL, 0, 0);
        }
        x->res.end(x->res.ctx);
    }
    x->ended = true;
    mcp__mutex_unlock(&x->mu);
    list_remove(x);
    if (carrier != NULL) {
        list_remove(carrier);
        exchange_unref(carrier); /* its stream reference */
    }
    if (unlist && streams_remove(x)) {
        exchange_unref(x);
    }
    exchange_unref(x);
}

/* ------------------------------------------------------------------------- */
/* Sessions of session-based revisions                                       */
/* ------------------------------------------------------------------------- */

size_t mcp_http_endpoint_session_count(mcp_http_endpoint *ep)
{
    if (ep == NULL) {
        return 0;
    }
    mcp__mutex_lock(&ep->smu);
    size_t n = ep->session_count;
    mcp__mutex_unlock(&ep->smu);
    return n;
}

/* Under smu. */
static void session_unlink_locked(mcp_http_endpoint *ep, hsess *r)
{
    if (r->prev != NULL) {
        r->prev->next = r->next;
    } else {
        ep->sessions = r->next;
    }
    if (r->next != NULL) {
        r->next->prev = r->prev;
    }
    r->prev = r->next = NULL;
    ep->session_count--;
}

/* Under smu. */
static void session_push_locked(mcp_http_endpoint *ep, hsess *r)
{
    r->prev = NULL;
    r->next = ep->sessions;
    if (ep->sessions != NULL) {
        ep->sessions->prev = r;
    }
    ep->sessions = r;
    ep->session_count++;
}

/* Under smu: the active session with this id, if `principal` started it. */
static hsess *session_find_locked(mcp_http_endpoint *ep, mcp_str id, mcp_str principal)
{
    if (id.len != 32) {
        return NULL;
    }
    for (hsess *r = ep->sessions; r != NULL; r = r->next) {
        if (mcp__ct_equal(r->s->id, id.ptr, 32)) {
            bool same = mcp_str_eq((mcp_str){r->principal, r->principal_len}, principal);
            return mcp_session_is_active(r->s) && same ? r : NULL;
        }
    }
    return NULL;
}

/* A session with nothing in flight and no stream: may be ended. */
static bool session_idle(const hsess *r)
{
    mcp_session *s = r->s;
    mcp__spin_lock(&s->lock);
    bool idle = s->calls == NULL && s->active;
    mcp__spin_unlock(&s->lock);
    return idle && r->stream == NULL;
}

/* The session named by a request, with a reference for the exchange; NULL if unknown. */
static mcp_session *session_use(mcp_http_endpoint *ep, mcp_str id, mcp_str principal)
{
    mcp_session *s = NULL;
    mcp__mutex_lock(&ep->smu);
    hsess *r = session_find_locked(ep, id, principal);
    if (r != NULL) {
        r->last_used = mcp__mono_ms();
        session_unlink_locked(ep, r); /* most recently used first */
        session_push_locked(ep, r);
        s = r->s;
        mcp__session_ref(s);
    }
    mcp__mutex_unlock(&ep->smu);
    return s;
}

/*
 * A new session for a request that may be `initialize`, entered in the table
 * at once (lookups ignore it until it is active) so that the client can use
 * its id as soon as the response is out. Returns it with a reference for the
 * exchange, or NULL if the table is full of busy sessions or memory is short.
 */
static mcp_session *session_provisional(mcp_http_endpoint *ep, mcp_str principal)
{
    mcp_session *s = NULL;
    if (mcp_session_create(ep->srv, &s) != MCP_OK) {
        return NULL;
    }
    size_t size;
    hsess *r =
        mcp__add_overflow(sizeof *r, principal.len, &size) ? NULL : mcp__calloc(ep->alloc, 1, size);
    if (r == NULL) {
        mcp_session_destroy(s);
        return NULL;
    }
    if (principal.len != 0) {
        memcpy(r->principal, principal.ptr, principal.len);
    }
    r->principal_len = principal.len;
    r->s = s;
    r->last_used = mcp__mono_ms();
    hsess *victim = NULL;
    mcp__mutex_lock(&ep->smu);
    if (ep->session_count >= ep->max_sessions) {
        hsess *t = ep->sessions;
        while (t != NULL && t->next != NULL) {
            t = t->next;
        }
        /* Its own first, so that no principal can end the others' sessions by opening many. */
        for (; t != NULL; t = t->prev) {
            bool own = mcp_str_eq((mcp_str){t->principal, t->principal_len}, principal);
            if ((own || victim == NULL) && session_idle(t)) {
                victim = t;
                if (own) {
                    break;
                }
            }
        }
        if (victim != NULL) {
            session_unlink_locked(ep, victim);
        }
    }
    bool room = ep->session_count < ep->max_sessions;
    if (room) {
        session_push_locked(ep, r);
        mcp__session_ref(s);
    }
    mcp__mutex_unlock(&ep->smu);
    if (victim != NULL) {
        mcp_session_destroy(victim->s);
        mcp__free(ep->alloc, victim);
    }
    if (!room) {
        mcp_session_destroy(s);
        mcp__free(ep->alloc, r);
        return NULL;
    }
    return s;
}

/* Removes the table entry of s (if still there) and ends the session. */
static void session_drop(mcp_http_endpoint *ep, mcp_session *s)
{
    hsess *found = NULL;
    mcp__mutex_lock(&ep->smu);
    for (hsess *r = ep->sessions; r != NULL; r = r->next) {
        if (r->s == s) {
            found = r;
            session_unlink_locked(ep, r);
            break;
        }
    }
    mcp__mutex_unlock(&ep->smu);
    if (found != NULL) {
        mcp_session_destroy(found->s);
        mcp__free(ep->alloc, found);
    }
}

/* ---- GET streams --------------------------------------------------------------- */

/*
 * The session's sink. A resumable stream keeps its events even while the
 * client is away, for a GET with Last-Event-ID to replay.
 */
static mcp_status stream_send(void *ctx, mcp_str message, unsigned flags)
{
    (void)flags;
    mcp_http_exchange *x = ctx;
    mcp_status st = MCP_ERR_IO;
    mcp__mutex_lock(&x->mu);
    if (x->resumable) {
        stream_send_locked(x, message, 0);
        st = x->delivered ? MCP_ERR_IO : MCP_OK;
    } else if (!x->closed && !x->ended) {
        st = write_event(&x->res, (mcp_str){NULL, 0}, message);
    }
    mcp__mutex_unlock(&x->mu);
    return st;
}

/*
 * Ends a GET stream; whoever ends it first drops the stream's own reference.
 * A resumable one drops its events, leaves ep->streams, and ends the response
 * of a GET that resumed it.
 */
static void stream_finish(mcp_http_exchange *x, bool end_response)
{
    mcp_http_exchange *carrier = NULL;
    mcp__mutex_lock(&x->mu);
    bool drop = !x->ended;
    x->ended = true;
    mcp_http_exchange *t = x->resumable ? x->target : x;
    if (x->resumable) {
        x->target = NULL;
        x->delivered = true;
        events_free(x);
    }
    if (drop && end_response && t == x && !x->closed) {
        x->res.end(x->res.ctx);
    } else if (drop && t != NULL && t != x) {
        mcp__mutex_lock(&t->mu);
        if (!t->closed && !t->ended) {
            t->res.end(t->res.ctx);
        }
        if (!t->ended) {
            t->ended = true;
            carrier = t;
        }
        mcp__mutex_unlock(&t->mu);
    }
    mcp__mutex_unlock(&x->mu);
    if (carrier != NULL) {
        list_remove(carrier);
        exchange_unref(carrier); /* its stream reference */
    }
    if (drop) {
        list_remove(x);
        if (streams_remove(x)) {
            exchange_unref(x);
        }
        exchange_unref(x);
    }
}

/* Detaches x from its session, if it is still the session's stream. */
static void get_detach(mcp_http_exchange *x)
{
    mcp_http_endpoint *ep = x->ep;
    mcp__mutex_lock(&ep->smu);
    for (hsess *r = ep->sessions; r != NULL; r = r->next) {
        if (r->stream == x) {
            r->stream = NULL;
            r->last_used = mcp__mono_ms();
            mcp_session_set_sink(r->s, NULL);
            break;
        }
    }
    mcp__mutex_unlock(&ep->smu);
}

/*
 * Under smu: true if x, a session's stream, waits for a resume (its client
 * has left it); it then no longer can be resumed, for a new GET to replace it.
 */
static bool stream_claim_locked(mcp_http_exchange *x)
{
    mcp__mutex_lock(&x->mu);
    bool away = x->resumable && x->target == NULL;
    if (away) {
        x->delivered = true;
    }
    mcp__mutex_unlock(&x->mu);
    return away;
}

/* Under smu: detaches r's stream, returning it with a reference (or NULL). */
static mcp_http_exchange *stream_take_locked(hsess *r)
{
    mcp_http_exchange *x = r->stream;
    if (x != NULL) {
        r->stream = NULL;
        mcp_session_set_sink(r->s, NULL);
        mcp__atomic_add(&x->refs, 1);
    }
    return x;
}

static void stream_end(mcp_http_exchange *x)
{
    if (x != NULL) {
        stream_finish(x, true);
        exchange_unref(x);
    }
}

static bool sse_acceptable(mcp_str accept)
{
    size_t i = 0;
    while (i <= accept.len) {
        size_t start = i;
        while (i < accept.len && accept.ptr[i] != ',') {
            i++;
        }
        mcp_str t = media_type((mcp_str){accept.ptr + start, i - start});
        if (mcp_str_eq(t, MCP_STR("*/*")) || mcp__http_ieq(t, MCP_STR("text/event-stream")) ||
            mcp__http_ieq(t, MCP_STR("text/*"))) {
            return true;
        }
        i++;
    }
    return false;
}

static mcp_http_exchange *exchange_new(mcp_http_endpoint *ep, const mcp_http_responder *res)
{
    mcp_http_exchange *x = mcp__calloc(ep->alloc, 1, sizeof *x);
    if (x == NULL) {
        return NULL;
    }
    x->ep = ep;
    x->res = *res;
    mcp__mutex_init(&x->mu);
    mcp__atomic_store(&x->refs, 2);
    mcp__mutex_lock(&ep->mu);
    ep->live++;
    mcp__mutex_unlock(&ep->mu);
    return x;
}

static void list_add(mcp_http_exchange *x)
{
    mcp_http_endpoint *ep = x->ep;
    mcp__mutex_lock(&ep->mu);
    x->next = ep->open;
    if (ep->open != NULL) {
        ep->open->prev = x;
    }
    ep->open = x;
    x->in_list = true;
    ep->open_count++;
    mcp__mutex_unlock(&ep->mu);
}

static const char version_mismatch[] =
    "Bad Request: MCP-Protocol-Version does not match the session";

/* False if MCP-Protocol-Version is repeated or names another revision than r's. */
static bool version_matches(const mcp_header *h, size_t hn, const hsess *r)
{
    const mcp_header *v = NULL;
    for (size_t i = 0; i < hn; i++) {
        if (mcp__http_ieq(h[i].name, MCP_STR("MCP-Protocol-Version"))) {
            if (v != NULL) {
                return false;
            }
            v = &h[i];
        }
    }
    if (v == NULL) {
        return true;
    }
    mcp_str t = v->value;
    while (t.len != 0 && (t.ptr[0] == ' ' || t.ptr[0] == '\t')) {
        t.ptr++;
        t.len--;
    }
    while (t.len != 0 && (t.ptr[t.len - 1] == ' ' || t.ptr[t.len - 1] == '\t')) {
        t.len--;
    }
    return mcp_str_eq(t, mcp_session_protocol_version(r->s));
}

/* "<stream>-<seq>", both decimal without sign or leading zeros beyond one digit. */
static bool parse_event_id(mcp_str v, uint64_t *stream, uint64_t *seq)
{
    uint64_t part[2] = {0, 0};
    size_t i = 0;
    for (int p = 0; p < 2; p++) {
        size_t start = i;
        while (i < v.len && v.ptr[i] >= '0' && v.ptr[i] <= '9') {
            unsigned d = (unsigned)(v.ptr[i] - '0');
            if (part[p] > (UINT64_MAX - d) / 10) {
                return false;
            }
            part[p] = part[p] * 10 + d;
            i++;
        }
        if (i == start || (i - start > 1 && v.ptr[start] == '0')) {
            return false;
        }
        if (p == 0) {
            if (i == v.len || v.ptr[i] != '-') {
                return false;
            }
            i++;
        }
    }
    if (i != v.len) {
        return false;
    }
    *stream = part[0];
    *seq = part[1];
    return true;
}

/*
 * GET with Last-Event-ID: replays the stream's events after that id, then
 * carries the stream until its response (or ends at once if it is stored).
 * A connection still carrying the stream is ended: the client has left it.
 */
static mcp_status handle_resume(mcp_http_endpoint *ep, const mcp_header *h, size_t hn, mcp_str sid,
                                mcp_str last, mcp_str principal, const mcp_http_responder *res,
                                mcp_http_exchange **out)
{
    uint64_t no = 0;
    uint64_t seq = 0;
    if (!parse_event_id(last, &no, &seq)) {
        respond_simple(res, 400, "Bad Request: malformed Last-Event-ID", NULL, 0);
        return MCP_OK;
    }
    mcp_session *s = NULL;
    int status = 200;
    mcp__mutex_lock(&ep->smu);
    hsess *r = session_find_locked(ep, sid, principal);
    if (r == NULL) {
        status = 404;
    } else if (!version_matches(h, hn, r)) {
        status = 400;
    } else {
        s = r->s;
        r->last_used = mcp__mono_ms();
    }
    mcp__mutex_unlock(&ep->smu);
    if (status != 200) {
        respond_simple(res, status, status == 404 ? "Session not found" : version_mismatch, NULL,
                       0);
        return MCP_OK;
    }
    /* A listed stream holds a reference to its session, so s cannot name another one. */
    mcp_http_exchange *x = NULL;
    mcp__mutex_lock(&ep->mu);
    for (mcp_http_exchange *t = ep->streams; t != NULL; t = t->snext) {
        if (t->session == s && t->stream_no == no) {
            x = t;
            mcp__atomic_add(&x->refs, 1);
            break;
        }
    }
    mcp__mutex_unlock(&ep->mu);
    mcp_http_exchange *y = x != NULL ? exchange_new(ep, res) : NULL;
    if (y == NULL) {
        if (x != NULL) {
            exchange_unref(x);
            respond_simple(res, 503, NULL, NULL, 0);
        } else {
            respond_simple(res, 400, "Bad Request: the stream cannot be resumed", NULL, 0);
        }
        return MCP_OK;
    }
    y->resume = true;
    y->started = true;
    y->sse = true;
    mcp_http_exchange *prev = NULL; /* a resuming GET replaced by this one */
    bool ok = false;
    bool attached = false;
    bool delivered = false;
    mcp__mutex_lock(&x->mu);
    if (!x->delivered && seq <= x->seq && seq >= x->lost) {
        ok = true;
        mcp_http_exchange *old = x->target;
        if (old == x) {
            x->res.end(x->res.ctx); /* the client has left that connection */
        } else if (old != NULL) {
            mcp__mutex_lock(&old->mu);
            if (!old->closed && !old->ended) {
                old->res.end(old->res.ctx);
            }
            if (!old->ended) {
                old->ended = true;
                prev = old;
            }
            mcp__mutex_unlock(&old->mu);
        }
        x->target = NULL;
        mcp_status st =
            res->start(res->ctx, 200, sse_headers, MCP__ARRAY_LEN(sse_headers), MCP_HTTP_STREAM);
        bool started = st == MCP_OK;
        for (hevent *e = x->ev_head; st == MCP_OK && e != NULL; e = e->next) {
            if (e->seq > seq) {
                st = res->write(res->ctx, e->data, e->len);
            }
        }
        if (st == MCP_OK && !x->final_stored) {
            x->target = y;
            y->resumes = x; /* the lookup reference passes to y */
            stream_list_locked(x, 0);
            list_add(y);
            attached = true;
        } else {
            if (started) {
                res->end(res->ctx);
            }
            if (st == MCP_OK) {
                x->delivered = true; /* the stored response has been replayed */
                delivered = true;
            } else {
                stream_list_locked(x, now_nonzero()); /* this connection failed too */
            }
        }
    }
    mcp__mutex_unlock(&x->mu);
    if (prev != NULL) {
        list_remove(prev);
        exchange_unref(prev); /* its stream reference */
    }
    if (attached) {
        *out = y;
        return MCP_PENDING;
    }
    exchange_free(y);
    if (delivered && streams_remove(x)) {
        exchange_unref(x);
    }
    exchange_unref(x);
    if (!ok) {
        respond_simple(res, 400, "Bad Request: the stream cannot be resumed", NULL, 0);
    }
    return MCP_OK;
}

/*
 * GET with Mcp-Session-Id: the session's stream for unsolicited messages, or
 * with Last-Event-ID (and stream resumption on) a stream resumed: a response
 * stream or the session's own.
 */
static mcp_status handle_get(mcp_http_endpoint *ep, const mcp_header *h, size_t hn,
                             mcp_str principal, const mcp_http_responder *res,
                             mcp_http_exchange **out)
{
    const mcp_header *sid = mcp__http_find(h, hn, MCP_STR("Mcp-Session-Id"));
    if (sid == NULL) {
        static const mcp_header allow[] = {
            {MCP_STR_INIT("Allow"), MCP_STR_INIT("GET, POST, DELETE")}};
        respond_simple(res, 405, "Method not allowed: GET needs an Mcp-Session-Id", allow, 1);
        return MCP_OK;
    }
    const mcp_header *accept = mcp__http_find(h, hn, MCP_STR("Accept"));
    if (accept == NULL || !sse_acceptable(accept->value)) {
        respond_simple(res, 406, "Not Acceptable: accept text/event-stream", NULL, 0);
        return MCP_OK;
    }
    const mcp_header *last = mcp__http_find(h, hn, MCP_STR("Last-Event-ID"));
    if (last != NULL && ep->replay_bytes != 0) {
        return handle_resume(ep, h, hn, sid->value, last->value, principal, res, out);
    }
    mcp_http_exchange *x = exchange_new(ep, res);
    if (x == NULL) {
        respond_simple(res, 503, NULL, NULL, 0);
        return MCP_OK;
    }
    x->get = true;
    int status = 200;
    mcp_http_exchange *old = NULL; /* a stream its client left, replaced by this one */
    mcp__mutex_lock(&ep->smu);
    hsess *r = session_find_locked(ep, sid->value, principal);
    if (r == NULL) {
        status = 404;
    } else if (!version_matches(h, hn, r)) {
        status = 400;
    } else if (r->stream != NULL && !stream_claim_locked(r->stream)) {
        status = 409;
    } else {
        old = stream_take_locked(r);
        /* Listed before it is published: a DELETE may end it as soon as smu is released. */
        list_add(x);
        r->stream = x;
        r->last_used = mcp__mono_ms();
        x->session = r->s;
        mcp__session_ref(r->s);
        /* Start before the sink is set, so that nothing is written ahead of the headers. */
        mcp__mutex_lock(&x->mu);
        x->started = true;
        x->sse = true;
        mcp_status st =
            res->start(res->ctx, 200, sse_headers, MCP__ARRAY_LEN(sse_headers), MCP_HTTP_STREAM);
        if (st == MCP_OK && ep->replay_bytes != 0) {
            x->resumable = true;
            x->target = x;
            mcp__mutex_lock(&ep->mu);
            x->stream_no = ++ep->next_stream;
            mcp__mutex_unlock(&ep->mu);
            stream_list_locked(x, 0);
        }
        mcp__mutex_unlock(&x->mu);
        if (st == MCP_OK) {
            mcp_sink sink = {stream_send, NULL, x};
            mcp_session_set_sink(r->s, &sink);
        }
    }
    mcp__mutex_unlock(&ep->smu);
    stream_end(old);
    if (status != 200) {
        exchange_free(x);
        respond_simple(res, status,
                       status == 404   ? "Session not found"
                       : status == 400 ? version_mismatch
                                       : "Conflict: the session already has an open stream",
                       NULL, 0);
        return MCP_OK;
    }
    *out = x;
    return MCP_PENDING;
}

/* DELETE with Mcp-Session-Id: ends the session. */
static mcp_status handle_delete(mcp_http_endpoint *ep, const mcp_header *h, size_t hn,
                                mcp_str principal, const mcp_http_responder *res)
{
    const mcp_header *sid = mcp__http_find(h, hn, MCP_STR("Mcp-Session-Id"));
    if (sid == NULL) {
        respond_simple(res, 400, "Bad Request: DELETE needs an Mcp-Session-Id", NULL, 0);
        return MCP_OK;
    }
    mcp__mutex_lock(&ep->smu);
    hsess *r = session_find_locked(ep, sid->value, principal);
    bool version_ok = r == NULL || version_matches(h, hn, r);
    mcp_http_exchange *stream = NULL;
    if (r != NULL && version_ok) {
        session_unlink_locked(ep, r);
        stream = stream_take_locked(r);
    }
    mcp__mutex_unlock(&ep->smu);
    if (r == NULL) {
        respond_simple(res, 404, "Session not found", NULL, 0);
        return MCP_OK;
    }
    if (!version_ok) {
        respond_simple(res, 400, version_mismatch, NULL, 0);
        return MCP_OK;
    }
    stream_end(stream);
    mcp_session_destroy(r->s);
    mcp__free(ep->alloc, r);
    respond_simple(res, 200, NULL, NULL, 0);
    return MCP_OK;
}

/* Ends sessions idle for longer than the timeout. */
static void expire_sessions(mcp_http_endpoint *ep)
{
    if (!ep->sessions_enabled) {
        return;
    }
    uint64_t now = mcp__mono_ms();
    hsess *chain = NULL;
    mcp__mutex_lock(&ep->smu);
    hsess *r = ep->sessions;
    while (r != NULL) {
        hsess *next = r->next;
        if (now - r->last_used >= ep->session_idle_ms && session_idle(r)) {
            session_unlink_locked(ep, r);
            r->next = chain;
            chain = r;
        }
        r = next;
    }
    mcp__mutex_unlock(&ep->smu);
    while (chain != NULL) {
        hsess *next = chain->next;
        mcp_session_destroy(chain->s);
        mcp__free(ep->alloc, chain);
        chain = next;
    }
}

/* A request without a session that may be a legacy initialize: stateless
   requests always carry Mcp-Method, and never with that method. */
static bool maybe_initialize(const mcp_header *h, size_t hn)
{
    const mcp_header *m = mcp__http_find(h, hn, MCP_STR("Mcp-Method"));
    return m == NULL || mcp_str_eq(m->value, MCP_STR(MCP_METHOD_INITIALIZE));
}

/* ------------------------------------------------------------------------- */
/* Handling                                                                  */
/* ------------------------------------------------------------------------- */

/* Answers a request that failed the authorization checks. */
static void respond_auth(const mcp_http_responder *res, const mcp__auth_outcome *ao)
{
    mcp_header www = {MCP_STR_INIT("WWW-Authenticate"), mcp_str_from_cstr(ao->challenge)};
    size_t n = ao->challenge != NULL ? 1u : 0u;
    switch (ao->status) {
    case 401:
        respond_simple(res, 401, "Unauthorized: send a valid Bearer access token", &www, n);
        break;
    case 403:
        respond_simple(res, 403, "Forbidden: the access token lacks a required scope", &www, n);
        break;
    case 400:
        respond_simple(res, 400, "Bad Request: malformed Authorization header", &www, n);
        break;
    default:
        respond_simple(res, ao->status, NULL, NULL, 0);
        break;
    }
}

static mcp_status handle(mcp_http_endpoint *ep, const mcp_http_request *req, mcp_str principal,
                         mcp_str scopes, const mcp_http_responder *res, mcp_http_exchange **out);

mcp_status mcp_http_handle(mcp_http_endpoint *ep, const mcp_http_request *req,
                           const mcp_http_responder *res, mcp_http_exchange **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (ep == NULL || out == NULL || !MCP__OPTS_VALID(req, mcp_http_request) || res == NULL ||
        res->start == NULL || res->write == NULL || res->end == NULL) {
        return MCP__OPTS_ERROR(req, mcp_http_request);
    }
    /* Only the struct_size bytes the caller has are read; later fields read as empty. */
    mcp_http_request full = MCP_HTTP_REQUEST_INIT;
    memcpy(&full, req, req->struct_size);
    req = &full;
    if ((req->headers == NULL && req->header_count != 0) ||
        (req->body.ptr == NULL && req->body.len != 0) ||
        (req->principal.ptr == NULL && req->principal.len != 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (ep->auth == NULL) {
        return handle(ep, req, req->principal, MCP_STR(""), res, out);
    }
    /* Host and Origin first: a refused origin learns nothing about authorization. */
    const mcp_header *h = req->headers;
    size_t hn = req->header_count;
    const mcp_header *host = mcp__http_find(h, hn, MCP_STR("Host"));
    const mcp_header *origin = mcp__http_find(h, hn, MCP_STR("Origin"));
    if ((!ep->any_host && (host == NULL || !host_allowed(ep, host->value))) ||
        (origin != NULL && !origin_allowed(ep, origin->value))) {
        return handle(ep, req, MCP_STR(""), MCP_STR(""), res, out); /* answers 403 */
    }
    bool post = mcp_str_eq(req->method, MCP_STR("POST"));
    mcp_str body = post && req->body.len <= ep->max_body ? req->body : MCP_STR("");
    mcp__auth_outcome ao;
    mcp__auth_rs_check(ep->auth, h, hn, body, &ep->srv->limits, (int64_t)time(NULL), &ao);
    mcp_status st = MCP_OK;
    if (ao.status != 0) {
        respond_auth(res, &ao);
    } else {
        st = handle(ep, req, ao.principal, ao.scopes, res, out);
    }
    mcp__auth_outcome_dispose(ep->auth, &ao);
    return st;
}

static mcp_status handle(mcp_http_endpoint *ep, const mcp_http_request *req, mcp_str principal,
                         mcp_str scopes, const mcp_http_responder *res, mcp_http_exchange **out)
{
    const mcp_header *h = req->headers;
    size_t hn = req->header_count;

    const mcp_header *host = mcp__http_find(h, hn, MCP_STR("Host"));
    if (!ep->any_host && (host == NULL || !host_allowed(ep, host->value))) {
        respond_simple(res, 403, "Forbidden: Host not allowed", NULL, 0);
        return MCP_OK;
    }
    const mcp_header *origin = mcp__http_find(h, hn, MCP_STR("Origin"));
    if (origin != NULL && !origin_allowed(ep, origin->value)) {
        respond_simple(res, 403, "Forbidden: Origin not allowed", NULL, 0);
        return MCP_OK;
    }
    bool post = mcp_str_eq(req->method, MCP_STR("POST"));
    if (ep->sessions_enabled && mcp_str_eq(req->method, MCP_STR("GET"))) {
        return handle_get(ep, h, hn, principal, res, out);
    }
    if (ep->sessions_enabled && mcp_str_eq(req->method, MCP_STR("DELETE"))) {
        return handle_delete(ep, h, hn, principal, res);
    }
    if (!post) {
        static const mcp_header allow[] = {{MCP_STR_INIT("Allow"), MCP_STR_INIT("POST")}};
        static const mcp_header allow_all[] = {
            {MCP_STR_INIT("Allow"), MCP_STR_INIT("GET, POST, DELETE")}};
        respond_simple(res, 405,
                       ep->sessions_enabled
                           ? "Method not allowed: the MCP endpoint accepts GET, POST and DELETE"
                           : "Method not allowed: the MCP endpoint accepts POST only",
                       ep->sessions_enabled ? allow_all : allow, 1);
        return MCP_OK;
    }
    const mcp_header *ct = mcp__http_find(h, hn, MCP_STR("Content-Type"));
    if (ct == NULL || !mcp__http_ieq(media_type(ct->value), MCP_STR("application/json"))) {
        respond_simple(res, 415, "Unsupported Media Type: send application/json", NULL, 0);
        return MCP_OK;
    }
    const mcp_header *accept = mcp__http_find(h, hn, MCP_STR("Accept"));
    if (accept != NULL && !accept_ok(accept->value)) {
        respond_simple(res, 406,
                       "Not Acceptable: accept both application/json and text/event-stream", NULL,
                       0);
        return MCP_OK;
    }
    if (req->body.len > ep->max_body) {
        respond_simple(res, 413, "Content Too Large", NULL, 0);
        return MCP_OK;
    }

    /* Sessions: a request naming one, or one that may be a legacy initialize. */
    mcp_session *session = NULL;
    bool provisional = false;
    if (ep->sessions_enabled) {
        const mcp_header *sid = mcp__http_find(h, hn, MCP_STR("Mcp-Session-Id"));
        if (sid != NULL) {
            session = session_use(ep, sid->value, principal);
            if (session == NULL) {
                respond_simple(res, 404, "Session not found", NULL, 0);
                return MCP_OK;
            }
        } else if (maybe_initialize(h, hn)) {
            session = session_provisional(ep, principal);
            if (session == NULL) {
                respond_simple(res, 503, "Service Unavailable: too many sessions", NULL, 0);
                return MCP_OK;
            }
            provisional = true;
        }
    }

    mcp_http_exchange *x = exchange_new(ep, res);
    if (x == NULL || mcp_conn_create(ep->srv, &x->conn) != MCP_OK) {
        if (x != NULL) {
            exchange_free(x);
        }
        if (provisional) {
            session_drop(ep, session);
        }
        mcp__session_unref(session);
        respond_simple(res, 503, NULL, NULL, 0);
        return MCP_OK;
    }
    x->session = session;
    x->provisional = provisional;
    x->resumable = ep->replay_bytes != 0 && session != NULL && !provisional;
    list_add(x);

    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = req->body;
    in.principal = principal;
    in.scopes = scopes;
    in.conn = x->conn;
    in.http = true;
    in.headers = h;
    in.header_count = hn;
    in.session = session;
    mcp_sink sink = {sink_send, sink_done, x};
    mcp_status st = mcp_server_dispatch(ep->srv, &in, &sink);
    if (provisional && !mcp_session_is_active(session)) {
        session_drop(ep, session); /* not an initialize after all */
    }
    if (st == MCP_PENDING) {
        *out = x;
        return MCP_PENDING;
    }
    if (st != MCP_OK) {
        /* Nothing was sent and done will not run. */
        mcp__mutex_lock(&x->mu);
        x->ended = true;
        mcp__mutex_unlock(&x->mu);
        list_remove(x);
        exchange_unref(x);
        respond_simple(res, st == MCP_ERR_NO_MEMORY ? 503 : 500, NULL, NULL, 0);
    }
    mcp_http_exchange_close(x);
    return MCP_OK;
}

/* The client left a GET that resumed a stream: the stream waits for the next resume. */
static void resume_close(mcp_http_exchange *y)
{
    mcp__mutex_lock(&y->mu);
    y->closed = true;
    bool drop = !y->ended;
    y->ended = true;
    mcp__mutex_unlock(&y->mu);
    mcp_http_exchange *x = y->resumes;
    y->resumes = NULL;
    if (x != NULL) {
        mcp__mutex_lock(&x->mu);
        if (x->target == y) {
            x->target = NULL;
            if (!x->delivered) {
                stream_list_locked(x, now_nonzero());
            }
        }
        mcp__mutex_unlock(&x->mu);
        exchange_unref(x);
    }
    if (drop) {
        list_remove(y);
        exchange_unref(y); /* its stream reference */
    }
    exchange_unref(y);
}

void mcp_http_exchange_close(mcp_http_exchange *x)
{
    if (x == NULL) {
        return;
    }
    if (x->resume) {
        resume_close(x);
        return;
    }
    mcp__mutex_lock(&x->mu);
    x->closed = true;
    bool ended = x->ended;
    /* A resumable stream keeps its request going: the client may come back for it. */
    bool kept = x->resumable && x->sse;
    if (kept && x->target == x) {
        x->target = NULL;
        if (!x->delivered) {
            stream_list_locked(x, now_nonzero());
        }
    }
    /* A session's resumable stream stays until it is resumed, replaced or expires. */
    bool detach = x->get && !(kept && !x->delivered);
    mcp__mutex_unlock(&x->mu);
    if (detach) {
        /* The client left the session's stream: detach it, if still attached. */
        get_detach(x);
        stream_finish(x, false);
    } else if (!x->get && !ended && !kept) {
        mcp_conn_cancel_all(x->conn); /* the client is gone */
    }
    exchange_unref(x);
}

/*
 * Sweeps visit every open exchange once without allocating (they must work
 * when memory is short, e.g. during shutdown). An exchange is taken with a
 * reference under ep->mu and processed outside it, because processing can
 * end the exchange, which takes ep->mu again.
 */
static mcp_http_exchange *sweep_next(mcp_http_endpoint *ep, unsigned gen)
{
    mcp__mutex_lock(&ep->mu);
    mcp_http_exchange *x = ep->open;
    while (x != NULL && x->visit == gen) {
        x = x->next;
    }
    if (x != NULL) {
        x->visit = gen;
        mcp__atomic_add(&x->refs, 1);
    }
    mcp__mutex_unlock(&ep->mu);
    return x;
}

static unsigned sweep_begin(mcp_http_endpoint *ep)
{
    mcp__mutex_lock(&ep->sweep_mu);
    mcp__mutex_lock(&ep->mu);
    unsigned gen = ++ep->sweep_gen;
    mcp__mutex_unlock(&ep->mu);
    return gen;
}

void mcp_http_endpoint_keepalive(mcp_http_endpoint *ep)
{
    if (ep == NULL) {
        return;
    }
    unsigned gen = sweep_begin(ep);
    mcp_http_exchange *x;
    while ((x = sweep_next(ep, gen)) != NULL) {
        mcp__mutex_lock(&x->mu);
        if (x->sse && !x->ended && !x->closed && (!x->resumable || x->target == x)) {
            (void)x->res.write(x->res.ctx, ": keepalive\n\n", 13);
        }
        mcp__mutex_unlock(&x->mu);
        exchange_unref(x);
    }
    mcp__mutex_unlock(&ep->sweep_mu);
    streams_expire(ep);
    expire_sessions(ep);
}

void mcp_http_endpoint_end_subscriptions(mcp_http_endpoint *ep)
{
    if (ep == NULL) {
        return;
    }
    unsigned gen = sweep_begin(ep);
    mcp_http_exchange *x;
    while ((x = sweep_next(ep, gen)) != NULL) {
        mcp_conn_end_subscriptions(x->conn);
        exchange_unref(x);
    }
    mcp__mutex_unlock(&ep->sweep_mu);
    /* Session streams, one at a time (no allocation). */
    for (;;) {
        mcp_http_exchange *stream = NULL;
        mcp__mutex_lock(&ep->smu);
        for (hsess *r = ep->sessions; r != NULL && stream == NULL; r = r->next) {
            stream = stream_take_locked(r);
        }
        mcp__mutex_unlock(&ep->smu);
        if (stream == NULL) {
            break;
        }
        stream_end(stream);
    }
}

/* ------------------------------------------------------------------------- */
/* Protected Resource Metadata                                               */
/* ------------------------------------------------------------------------- */

mcp_str mcp_http_endpoint_metadata_path(const mcp_http_endpoint *ep)
{
    return ep != NULL && ep->auth != NULL ? mcp__auth_rs_metadata_path(ep->auth) : MCP_STR("");
}

mcp_status mcp_http_endpoint_metadata(mcp_http_endpoint *ep, const mcp_http_request *req,
                                      const mcp_http_responder *res)
{
    if (ep == NULL || !MCP__OPTS_VALID(req, mcp_http_request) || res == NULL ||
        res->start == NULL || res->write == NULL || res->end == NULL) {
        return MCP__OPTS_ERROR(req, mcp_http_request);
    }
    mcp_http_request full = MCP_HTTP_REQUEST_INIT; /* read only struct_size bytes */
    memcpy(&full, req, req->struct_size);
    req = &full;
    if (ep->auth == NULL) {
        respond_simple(res, 404, NULL, NULL, 0);
        return MCP_OK;
    }
    static const mcp_header doc_headers[] = {
        {MCP_STR_INIT("Content-Type"), MCP_STR_INIT("application/json")},
        {MCP_STR_INIT("Access-Control-Allow-Origin"), MCP_STR_INIT("*")},
        {MCP_STR_INIT("Cache-Control"), MCP_STR_INIT("max-age=3600")},
    };
    static const mcp_header preflight_headers[] = {
        {MCP_STR_INIT("Access-Control-Allow-Origin"), MCP_STR_INIT("*")},
        {MCP_STR_INIT("Access-Control-Allow-Methods"), MCP_STR_INIT("GET, OPTIONS")},
        {MCP_STR_INIT("Access-Control-Max-Age"), MCP_STR_INIT("86400")},
    };
    if (mcp_str_eq(req->method, MCP_STR("GET"))) {
        mcp_str doc = mcp__auth_rs_metadata(ep->auth);
        if (res->start(res->ctx, 200, doc_headers, MCP__ARRAY_LEN(doc_headers), doc.len) ==
            MCP_OK) {
            (void)res->write(res->ctx, doc.ptr, doc.len);
        }
        res->end(res->ctx);
    } else if (mcp_str_eq(req->method, MCP_STR("OPTIONS"))) {
        (void)res->start(res->ctx, 204, preflight_headers, MCP__ARRAY_LEN(preflight_headers), 0);
        res->end(res->ctx);
    } else {
        static const mcp_header allow[] = {{MCP_STR_INIT("Allow"), MCP_STR_INIT("GET, OPTIONS")}};
        respond_simple(res, 405, NULL, allow, 1);
    }
    return MCP_OK;
}
