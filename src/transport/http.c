/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Streamable HTTP adapter: one HTTP request in, one MCP exchange out through
 * an kamak_http_responder. Framework-neutral; see kamak/http.h.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DARWIN_C_SOURCE /* pthread_cond_timedwait_relative_np (sys.h) */
#endif

#include "kamak/http.h"

#include "atomic.h"
#include "auth_internal.h"
#include "crypto.h"
#include "http_parser.h"
#include "internal.h"
#include "server_internal.h"
#include "sys.h"

#include <stdio.h>
#include <time.h>

#define KAMAK__HTTP_DEFAULT_MAX_BODY ((size_t)4 * 1024 * 1024)
#define KAMAK__HTTP_DEFAULT_MAX_SESSIONS ((size_t)1024)
#define KAMAK__HTTP_DEFAULT_SESSION_IDLE_MS (30u * 60u * 1000u)
#define KAMAK__HTTP_DEFAULT_REPLAY_MS 60000u

/* A stored event of a resumable response stream: its complete SSE text. */
typedef struct hevent {
    struct hevent *next;
    uint64_t seq;
    size_t len;
    char data[];
} hevent;

/* A session of a session-based revision, known by its Mcp-Session-Id. */
typedef struct hsess {
    kamak_session *s;            /* the owner reference: kamak_session_destroy releases it */
    uint64_t last_used;          /* monotonic ms */
    kamak_http_exchange *stream; /* the open GET stream, or NULL */
    struct hsess *prev;          /* ep->sessions, most recently used first */
    struct hsess *next;
    size_t principal_len; /* the principal that started the session */
    char principal[];
} hsess;

struct kamak_http_endpoint {
    kamak_server *srv;
    const kamak_allocator *alloc;
    kamak_arena *arena; /* copies of the allow-lists */
    kamak_str *origins;
    size_t origin_count;
    bool any_origin;
    kamak_str *hosts;
    size_t host_count;
    bool any_host;
    size_t max_body;
    kamak__mutex mu;           /* guards the open list and the visit marks */
    kamak_http_exchange *open; /* exchanges whose response has not ended */
    size_t open_count;
    size_t live;           /* guarded by mu: exchanges not yet freed */
    kamak__cond idle;      /* signalled when live drops to 0 */
    kamak__mutex sweep_mu; /* one keepalive or end-subscriptions sweep at a time */
    unsigned sweep_gen;    /* guarded by mu */
    bool sessions_enabled;
    size_t max_sessions;
    uint32_t session_idle_ms;
    kamak__mutex smu; /* guards the session table and each hsess */
    hsess *sessions;
    size_t session_count;
    kamak__auth_rs *auth; /* NULL: no authorization */
    /* Stream resumption: off when replay_bytes is 0. */
    size_t replay_bytes;          /* events kept per stream */
    uint32_t replay_ms;           /* how long a disconnected stream waits */
    uint64_t next_stream;         /* guarded by mu: the number of the next resumable stream */
    kamak_http_exchange *streams; /* guarded by mu: resumable streams, each with a reference */
};

struct kamak_http_exchange {
    kamak_http_endpoint *ep;
    kamak_http_responder res;
    kamak_conn *conn;       /* one per exchange: closing it cancels the request */
    kamak_session *session; /* a reference, or NULL */
    bool provisional;       /* session created for this request; initialize may activate it */
    bool get;               /* a session's GET stream (resumable with sse_replay_bytes) */
    kamak__mutex mu;        /* serializes responder calls; guards the flags below */
    kamak__atomic refs;     /* the engine (until done) and the caller (until close) */
    bool started;
    bool sse;
    bool ended;
    bool closed;
    bool in_list;   /* guarded by ep->mu */
    unsigned visit; /* guarded by ep->mu: last sweep that visited it */
    kamak_http_exchange *prev;
    kamak_http_exchange *next;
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
    kamak_http_exchange *target;
    /* In ep->streams, guarded by ep->mu. */
    uint64_t parked_at; /* when the stream lost its connection; 0: carried */
    kamak_http_exchange *snext;
    kamak_http_exchange *sprev;
    /* A GET that resumes a stream: that stream, with a reference. */
    kamak_http_exchange *resumes;
    bool resumable;
    bool delivered; /* the response reached the client, or the stream ended: nothing to resume */
    bool final_stored;
    bool listed; /* guarded by ep->mu */
    bool resume; /* a GET that resumes a stream (see resumes) */
};

static void streams_drop_all(kamak_http_endpoint *ep);

/* ------------------------------------------------------------------------- */
/* Endpoint                                                                  */
/* ------------------------------------------------------------------------- */

static kamak_status copy_list(kamak_arena *a, const kamak_str *in, size_t n, kamak_str **out,
                              bool *any)
{
    *out = NULL;
    *any = false;
    if (in == NULL) {
        return n == 0 ? KAMAK_OK : KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (n == 0) {
        return KAMAK_OK;
    }
    *out = kamak__arena_alloc_n(a, n, sizeof(kamak_str));
    if (*out == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    for (size_t i = 0; i < n; i++) {
        if ((in[i].ptr == NULL && in[i].len != 0) || !kamak_utf8_valid(in[i])) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
        if (kamak_str_eq(in[i], KAMAK_STR("*"))) {
            *any = true;
        }
        (*out)[i] = kamak_arena_strdup(a, in[i]);
        if ((*out)[i].ptr == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
    }
    return KAMAK_OK;
}

kamak_status kamak_http_endpoint_create(kamak_server *srv, const kamak_http_options *options,
                                        kamak_http_endpoint **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (srv == NULL || (options != NULL && !KAMAK__OPTS_VALID(options, kamak_http_options))) {
        return KAMAK__OPTS_ERROR(options, kamak_http_options);
    }
    kamak_http_options o = KAMAK_HTTP_OPTIONS_INIT;
    if (options != NULL) {
        memcpy(&o, options, options->struct_size < sizeof o ? options->struct_size : sizeof o);
    }
    const kamak_allocator *alloc = kamak__server_alloc(srv);
    kamak_http_endpoint *ep = kamak__calloc(alloc, 1, sizeof *ep);
    if (ep == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    ep->srv = srv;
    ep->alloc = alloc;
    ep->max_body = o.max_body_bytes != 0 ? o.max_body_bytes : KAMAK__HTTP_DEFAULT_MAX_BODY;
    ep->sessions_enabled = srv->legacy_version_count != 0;
    ep->max_sessions = o.max_sessions != 0 ? o.max_sessions : KAMAK__HTTP_DEFAULT_MAX_SESSIONS;
    ep->session_idle_ms = o.session_idle_timeout_ms != 0 ? o.session_idle_timeout_ms
                                                         : KAMAK__HTTP_DEFAULT_SESSION_IDLE_MS;
    ep->replay_bytes = ep->sessions_enabled ? o.sse_replay_bytes : 0;
    ep->replay_ms =
        o.sse_replay_timeout_ms != 0 ? o.sse_replay_timeout_ms : KAMAK__HTTP_DEFAULT_REPLAY_MS;
    kamak_status st = kamak_arena_create(alloc, 0, 0, &ep->arena);
    if (st == KAMAK_OK) {
        st = copy_list(ep->arena, o.allowed_origins, o.allowed_origin_count, &ep->origins,
                       &ep->any_origin);
        ep->origin_count = o.allowed_origin_count;
    }
    if (st == KAMAK_OK) {
        st = copy_list(ep->arena, o.allowed_hosts, o.allowed_host_count, &ep->hosts, &ep->any_host);
        ep->host_count = o.allowed_host_count;
    }
    if (st == KAMAK_OK && o.auth != NULL) {
        st = kamak__auth_rs_create(alloc, o.auth, &ep->auth);
    }
    if (st != KAMAK_OK) {
        kamak_arena_destroy(ep->arena);
        kamak__free(alloc, ep);
        return st;
    }
    kamak__mutex_init(&ep->mu);
    kamak__cond_init(&ep->idle);
    kamak__mutex_init(&ep->sweep_mu);
    kamak__mutex_init(&ep->smu);
    *out = ep;
    return KAMAK_OK;
}

void kamak_http_endpoint_destroy(kamak_http_endpoint *ep)
{
    if (ep == NULL) {
        return;
    }
    streams_drop_all(ep);
    /* A deferred handler may still hold a closed exchange: wait until it completes. */
    kamak__mutex_lock(&ep->mu);
    while (ep->live != 0) {
        kamak__cond_wait(&ep->idle, &ep->mu);
    }
    kamak__mutex_unlock(&ep->mu);
    KAMAK__ASSERT(ep->open == NULL && "kamak_http_endpoint_destroy with open exchanges");
    while (ep->sessions != NULL) {
        hsess *r = ep->sessions;
        ep->sessions = r->next;
        kamak_session_destroy(r->s);
        kamak__free(ep->alloc, r);
    }
    kamak__mutex_dispose(&ep->smu);
    kamak__mutex_dispose(&ep->sweep_mu);
    kamak__cond_dispose(&ep->idle);
    kamak__mutex_dispose(&ep->mu);
    kamak__auth_rs_destroy(ep->auth);
    kamak_arena_destroy(ep->arena);
    kamak__free(ep->alloc, ep);
}

size_t kamak_http_endpoint_open_count(kamak_http_endpoint *ep)
{
    if (ep == NULL) {
        return 0;
    }
    kamak__mutex_lock(&ep->mu);
    size_t n = ep->open_count;
    kamak__mutex_unlock(&ep->mu);
    return n;
}

/* ------------------------------------------------------------------------- */
/* Host and Origin validation                                                */
/* ------------------------------------------------------------------------- */

/* Splits "host[:port]" (host may be a bracketed IPv6 literal). */
static bool split_host_port(kamak_str v, kamak_str *host, kamak_str *port)
{
    *port = (kamak_str){NULL, 0};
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
    *host = (kamak_str){v.ptr, end};
    if (end < v.len) {
        if (v.ptr[end] != ':' || end + 1 == v.len) {
            return false;
        }
        *port = (kamak_str){v.ptr + end + 1, v.len - end - 1};
        for (size_t i = 0; i < port->len; i++) {
            if (port->ptr[i] < '0' || port->ptr[i] > '9') {
                return false;
            }
        }
    }
    return host->len != 0;
}

static bool is_loopback_host(kamak_str host)
{
    return kamak__http_ieq(host, KAMAK_STR("localhost")) ||
           kamak_str_eq(host, KAMAK_STR("127.0.0.1")) || kamak_str_eq(host, KAMAK_STR("[::1]"));
}

static bool host_allowed(const kamak_http_endpoint *ep, kamak_str value)
{
    if (ep->any_host) {
        return true;
    }
    kamak_str host;
    kamak_str port;
    if (!split_host_port(value, &host, &port)) {
        return false;
    }
    if (ep->hosts == NULL) {
        return is_loopback_host(host);
    }
    for (size_t i = 0; i < ep->host_count; i++) {
        kamak_str ah;
        kamak_str ap;
        if (split_host_port(ep->hosts[i], &ah, &ap) && kamak__http_ieq(ah, host) &&
            (ap.len == 0 || kamak_str_eq(ap, port))) {
            return true;
        }
    }
    return false;
}

static bool origin_allowed(const kamak_http_endpoint *ep, kamak_str origin)
{
    if (ep->any_origin) {
        return true;
    }
    if (ep->origins != NULL) {
        for (size_t i = 0; i < ep->origin_count; i++) {
            if (kamak__http_ieq(ep->origins[i], origin)) {
                return true;
            }
        }
        return false;
    }
    kamak_str rest;
    if (origin.len > 7 && kamak__http_ieq((kamak_str){origin.ptr, 7}, KAMAK_STR("http://"))) {
        rest = (kamak_str){origin.ptr + 7, origin.len - 7};
    } else if (origin.len > 8 &&
               kamak__http_ieq((kamak_str){origin.ptr, 8}, KAMAK_STR("https://"))) {
        rest = (kamak_str){origin.ptr + 8, origin.len - 8};
    } else {
        return false; /* includes "null" */
    }
    kamak_str host;
    kamak_str port;
    return split_host_port(rest, &host, &port) && is_loopback_host(host);
}

/* ------------------------------------------------------------------------- */
/* Content negotiation                                                       */
/* ------------------------------------------------------------------------- */

static kamak_str media_type(kamak_str v)
{
    size_t n = 0;
    while (n < v.len && v.ptr[n] != ';') {
        n++;
    }
    kamak_str t = {v.ptr, n};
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
static bool accept_ok(kamak_str accept)
{
    bool json = false;
    bool sse = false;
    size_t i = 0;
    while (i <= accept.len) {
        size_t start = i;
        while (i < accept.len && accept.ptr[i] != ',') {
            i++;
        }
        kamak_str t = media_type((kamak_str){accept.ptr + start, i - start});
        bool all = kamak_str_eq(t, KAMAK_STR("*/*"));
        json = json || all || kamak__http_ieq(t, KAMAK_STR("application/json")) ||
               kamak__http_ieq(t, KAMAK_STR("application/*"));
        sse = sse || all || kamak__http_ieq(t, KAMAK_STR("text/event-stream")) ||
              kamak__http_ieq(t, KAMAK_STR("text/*"));
        i++;
    }
    return json && sse;
}

/* ------------------------------------------------------------------------- */
/* Responses                                                                 */
/* ------------------------------------------------------------------------- */

static const kamak_header json_headers[] = {
    {KAMAK_STR_INIT("Content-Type"), KAMAK_STR_INIT("application/json")},
};
static const kamak_header sse_headers[] = {
    {KAMAK_STR_INIT("Content-Type"), KAMAK_STR_INIT("text/event-stream")},
    {KAMAK_STR_INIT("Cache-Control"), KAMAK_STR_INIT("no-cache")},
    {KAMAK_STR_INIT("X-Accel-Buffering"), KAMAK_STR_INIT("no")},
};

/*
 * A complete response with an optional JSON-RPC error body. It has no "id": it
 * answers the HTTP request, not a JSON-RPC one (the schema allows no null id),
 * and a client must not take it for the answer to a request it sent.
 */
static void respond_simple(const kamak_http_responder *res, int status, const char *message,
                           const kamak_header *extra, size_t extra_count)
{
    char body[256];
    size_t len = 0;
    kamak_header headers[3];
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
    if (res->start(res->ctx, status, headers, n, len) == KAMAK_OK && len != 0) {
        (void)res->write(res->ctx, body, len);
    }
    res->end(res->ctx);
}

static void events_free(kamak_http_exchange *x)
{
    while (x->ev_head != NULL) {
        hevent *e = x->ev_head;
        x->ev_head = e->next;
        kamak__free(x->ep->alloc, e);
    }
    x->ev_tail = NULL;
    x->ev_bytes = 0;
}

static void exchange_free(kamak_http_exchange *x)
{
    kamak_http_endpoint *ep = x->ep;
    events_free(x);
    kamak__mutex_dispose(&x->mu);
    kamak__free(ep->alloc, x);
    /* Last: once live is 0, kamak_http_endpoint_destroy() may free ep. */
    kamak__mutex_lock(&ep->mu);
    if (--ep->live == 0) {
        kamak__cond_broadcast(&ep->idle);
    }
    kamak__mutex_unlock(&ep->mu);
}

static void exchange_unref(kamak_http_exchange *x)
{
    if (kamak__atomic_add(&x->refs, -1) != 0) {
        return;
    }
    kamak_conn_destroy(x->conn);
    kamak__session_unref(x->session);
    exchange_free(x);
}

static void list_remove(kamak_http_exchange *x)
{
    kamak_http_endpoint *ep = x->ep;
    kamak__mutex_lock(&ep->mu);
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
    kamak__mutex_unlock(&ep->mu);
}

/* ---- Resumable response streams -------------------------------------------------- */

static uint64_t now_nonzero(void)
{
    uint64_t now = kamak__mono_ms();
    return now != 0 ? now : 1;
}

/*
 * Under x->mu: lists x in ep->streams (taking a reference) if it is not
 * there, and records since when it waits for a resume (0: it is carried).
 */
static void stream_list_locked(kamak_http_exchange *x, uint64_t parked_at)
{
    kamak_http_endpoint *ep = x->ep;
    kamak__mutex_lock(&ep->mu);
    if (!x->listed) {
        x->listed = true;
        x->sprev = NULL;
        x->snext = ep->streams;
        if (ep->streams != NULL) {
            ep->streams->sprev = x;
        }
        ep->streams = x;
        kamak__atomic_add(&x->refs, 1);
    }
    x->parked_at = parked_at;
    kamak__mutex_unlock(&ep->mu);
}

/* Under ep->mu. The list's reference passes to the caller. */
static void streams_unlink_locked(kamak_http_endpoint *ep, kamak_http_exchange *x)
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
static bool streams_remove(kamak_http_exchange *x)
{
    kamak_http_endpoint *ep = x->ep;
    kamak__mutex_lock(&ep->mu);
    bool was = x->listed;
    if (was) {
        streams_unlink_locked(ep, x);
    }
    kamak__mutex_unlock(&ep->mu);
    return was;
}

static void get_detach(kamak_http_exchange *x);
static void stream_finish(kamak_http_exchange *x, bool end_response);

/*
 * x, taken out of ep->streams with the list's reference: unless a GET carries
 * it again, its events are dropped and its request is cancelled (a session's
 * GET stream ends instead).
 */
static void stream_abandon(kamak_http_exchange *x)
{
    kamak__mutex_lock(&x->mu);
    bool away = x->target == NULL;
    bool cancel = away && !x->ended && !x->get;
    if (away) {
        x->delivered = true; /* nothing to resume any more */
        events_free(x);
    }
    kamak__mutex_unlock(&x->mu);
    if (away && x->get) {
        get_detach(x);
        stream_finish(x, false);
    }
    if (cancel) {
        kamak_conn_cancel_all(x->conn);
    }
    exchange_unref(x);
}

/* Streams that waited too long for a resume. */
static void streams_expire(kamak_http_endpoint *ep)
{
    if (ep->replay_bytes == 0) {
        return;
    }
    for (;;) {
        uint64_t now = kamak__mono_ms();
        kamak_http_exchange *x = NULL;
        kamak__mutex_lock(&ep->mu);
        for (kamak_http_exchange *t = ep->streams; t != NULL; t = t->snext) {
            if (t->parked_at != 0 && now - t->parked_at >= ep->replay_ms) {
                x = t;
                streams_unlink_locked(ep, t);
                break;
            }
        }
        kamak__mutex_unlock(&ep->mu);
        if (x == NULL) {
            return;
        }
        stream_abandon(x);
    }
}

static void streams_drop_all(kamak_http_endpoint *ep)
{
    for (;;) {
        kamak__mutex_lock(&ep->mu);
        kamak_http_exchange *x = ep->streams;
        if (x != NULL) {
            streams_unlink_locked(ep, x);
        }
        kamak__mutex_unlock(&ep->mu);
        if (x == NULL) {
            return;
        }
        stream_abandon(x);
    }
}

static kamak_status write_event(const kamak_http_responder *res, kamak_str id_line,
                                kamak_str message)
{
    static const char pre[] = "event: message\ndata: ";
    kamak_status st = id_line.len != 0 ? res->write(res->ctx, id_line.ptr, id_line.len) : KAMAK_OK;
    if (st == KAMAK_OK) {
        st = res->write(res->ctx, pre, sizeof pre - 1);
    }
    if (st == KAMAK_OK) {
        st = res->write(res->ctx, message.ptr, message.len);
    }
    if (st == KAMAK_OK) {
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
static void stream_send_locked(kamak_http_exchange *x, kamak_str message, unsigned flags)
{
    if (x->delivered) {
        return; /* abandoned: the request is being cancelled */
    }
    kamak_http_endpoint *ep = x->ep;
    char idb[64];
    uint64_t seq = ++x->seq;
    int k = snprintf(idb, sizeof idb, "id: %llu-%llu\n", (unsigned long long)x->stream_no,
                     (unsigned long long)seq);
    kamak_str id_line = {idb, k > 0 ? (size_t)k : 0};
    static const char pre[] = "event: message\ndata: ";
    size_t len = 0;
    size_t size = 0;
    hevent *e = NULL;
    if (!kamak__add_overflow(id_line.len + sizeof pre - 1 + 2, message.len, &len) &&
        !kamak__add_overflow(sizeof *e, len, &size)) {
        e = kamak__malloc(ep->alloc, size);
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
            kamak__free(ep->alloc, old);
        }
    } else {
        x->lost = seq; /* not kept: a resume from before it would miss it */
    }
    if ((flags & KAMAK_SINK_FINAL) != 0) {
        x->final_stored = true;
    }
    kamak_http_exchange *t = x->target;
    if (t == NULL) {
        return;
    }
    kamak_status st = KAMAK_ERR_IO;
    if (t != x) {
        kamak__mutex_lock(&t->mu);
    }
    if (!t->closed && !t->ended) {
        st = e != NULL ? t->res.write(t->res.ctx, e->data, e->len)
                       : write_event(&t->res, id_line, message);
    }
    if (t != x) {
        kamak__mutex_unlock(&t->mu);
    }
    if (st != KAMAK_OK) {
        x->target = NULL; /* the connection is gone: wait for the client to resume */
        stream_list_locked(x, now_nonzero());
    }
}

static int status_for(unsigned flags)
{
    if (flags & KAMAK_SINK_REJECTED) {
        return 400;
    }
    if (flags & KAMAK_SINK_NOT_FOUND) {
        return 404;
    }
    return 200;
}

/* The response headers: base, plus Mcp-Session-Id for a session initialize started. */
static size_t response_headers(const kamak_http_exchange *x, bool with_session,
                               const kamak_header *base, size_t n, kamak_header *out)
{
    for (size_t i = 0; i < n; i++) {
        out[i] = base[i];
    }
    if (with_session) {
        out[n].name = KAMAK_STR("Mcp-Session-Id");
        out[n].value = kamak_session_id(x->session);
        n++;
    }
    return n;
}

static kamak_status sink_send(void *ctx, kamak_str message, unsigned flags)
{
    kamak_http_exchange *x = ctx;
    kamak_status st = KAMAK_OK;
    kamak_header hv[KAMAK__ARRAY_LEN(sse_headers) + 1];
    bool with_session = x->provisional && kamak_session_is_active(x->session);
    kamak__mutex_lock(&x->mu);
    bool kept = x->resumable && x->sse; /* a resumable stream outlives its connection */
    if (x->ended || (x->closed && !kept)) {
        st = KAMAK_ERR_IO;
    } else if (!x->started && (flags & KAMAK_SINK_FINAL)) {
        /* A response with nothing before it: a plain JSON body. */
        x->started = true;
        size_t hn =
            response_headers(x, with_session, json_headers, KAMAK__ARRAY_LEN(json_headers), hv);
        st = x->res.start(x->res.ctx, status_for(flags), hv, hn, message.len);
        if (st == KAMAK_OK) {
            st = x->res.write(x->res.ctx, message.ptr, message.len);
        }
    } else {
        if (!x->started) {
            x->started = true;
            x->sse = true;
            size_t hn =
                response_headers(x, with_session, sse_headers, KAMAK__ARRAY_LEN(sse_headers), hv);
            st = x->res.start(x->res.ctx, 200, hv, hn, KAMAK_HTTP_STREAM);
            if (st == KAMAK_OK && x->resumable) {
                x->target = x;
                kamak__mutex_lock(&x->ep->mu);
                x->stream_no = ++x->ep->next_stream;
                kamak__mutex_unlock(&x->ep->mu);
                stream_list_locked(x, 0);
            }
        }
        if (st == KAMAK_OK && x->resumable) {
            stream_send_locked(x, message, flags); /* kept even if the client is away */
        } else if (st == KAMAK_OK) {
            st = write_event(&x->res, (kamak_str){NULL, 0}, message);
        }
    }
    kamak__mutex_unlock(&x->mu);
    return st;
}

static void sink_done(void *ctx)
{
    kamak_http_exchange *x = ctx;
    kamak_http_exchange *carrier = NULL; /* a resuming GET whose response ended here */
    bool unlist = false;
    kamak__mutex_lock(&x->mu);
    if (x->resumable && x->sse) {
        /* End the carrier's response; without one, the stored response waits for a resume. */
        kamak_http_exchange *t = x->target;
        if (t == x && !x->ended) {
            x->res.end(x->res.ctx);
            x->delivered = true;
        } else if (t != NULL && t != x) {
            kamak__mutex_lock(&t->mu);
            if (!t->closed && !t->ended) {
                t->res.end(t->res.ctx);
            }
            if (!t->ended) {
                t->ended = true;
                carrier = t;
            }
            kamak__mutex_unlock(&t->mu);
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
    kamak__mutex_unlock(&x->mu);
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

size_t kamak_http_endpoint_session_count(kamak_http_endpoint *ep)
{
    if (ep == NULL) {
        return 0;
    }
    kamak__mutex_lock(&ep->smu);
    size_t n = ep->session_count;
    kamak__mutex_unlock(&ep->smu);
    return n;
}

/* Under smu. */
static void session_unlink_locked(kamak_http_endpoint *ep, hsess *r)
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
static void session_push_locked(kamak_http_endpoint *ep, hsess *r)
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
static hsess *session_find_locked(kamak_http_endpoint *ep, kamak_str id, kamak_str principal)
{
    if (id.len != 32) {
        return NULL;
    }
    for (hsess *r = ep->sessions; r != NULL; r = r->next) {
        if (kamak__ct_equal(r->s->id, id.ptr, 32)) {
            bool same = kamak_str_eq((kamak_str){r->principal, r->principal_len}, principal);
            return kamak_session_is_active(r->s) && same ? r : NULL;
        }
    }
    return NULL;
}

/* A session with nothing in flight and no stream: may be ended. */
static bool session_idle(const hsess *r)
{
    kamak_session *s = r->s;
    kamak__spin_lock(&s->lock);
    bool idle = s->calls == NULL && s->active;
    kamak__spin_unlock(&s->lock);
    return idle && r->stream == NULL;
}

/* The session named by a request, with a reference for the exchange; NULL if unknown. */
static kamak_session *session_use(kamak_http_endpoint *ep, kamak_str id, kamak_str principal)
{
    kamak_session *s = NULL;
    kamak__mutex_lock(&ep->smu);
    hsess *r = session_find_locked(ep, id, principal);
    if (r != NULL) {
        r->last_used = kamak__mono_ms();
        session_unlink_locked(ep, r); /* most recently used first */
        session_push_locked(ep, r);
        s = r->s;
        kamak__session_ref(s);
    }
    kamak__mutex_unlock(&ep->smu);
    return s;
}

/*
 * A new session for a request that may be `initialize`, entered in the table
 * at once (lookups ignore it until it is active) so that the client can use
 * its id as soon as the response is out. Returns it with a reference for the
 * exchange, or NULL if the table is full of busy sessions or memory is short.
 */
static kamak_session *session_provisional(kamak_http_endpoint *ep, kamak_str principal)
{
    kamak_session *s = NULL;
    if (kamak_session_create(ep->srv, &s) != KAMAK_OK) {
        return NULL;
    }
    size_t size;
    hsess *r = kamak__add_overflow(sizeof *r, principal.len, &size)
                   ? NULL
                   : kamak__calloc(ep->alloc, 1, size);
    if (r == NULL) {
        kamak_session_destroy(s);
        return NULL;
    }
    if (principal.len != 0) {
        memcpy(r->principal, principal.ptr, principal.len);
    }
    r->principal_len = principal.len;
    r->s = s;
    r->last_used = kamak__mono_ms();
    hsess *victim = NULL;
    kamak__mutex_lock(&ep->smu);
    if (ep->session_count >= ep->max_sessions) {
        hsess *t = ep->sessions;
        while (t != NULL && t->next != NULL) {
            t = t->next;
        }
        /* Its own first, so that no principal can end the others' sessions by opening many. */
        for (; t != NULL; t = t->prev) {
            bool own = kamak_str_eq((kamak_str){t->principal, t->principal_len}, principal);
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
        kamak__session_ref(s);
    }
    kamak__mutex_unlock(&ep->smu);
    if (victim != NULL) {
        kamak_session_destroy(victim->s);
        kamak__free(ep->alloc, victim);
    }
    if (!room) {
        kamak_session_destroy(s);
        kamak__free(ep->alloc, r);
        return NULL;
    }
    return s;
}

/* Removes the table entry of s (if still there) and ends the session. */
static void session_drop(kamak_http_endpoint *ep, kamak_session *s)
{
    hsess *found = NULL;
    kamak__mutex_lock(&ep->smu);
    for (hsess *r = ep->sessions; r != NULL; r = r->next) {
        if (r->s == s) {
            found = r;
            session_unlink_locked(ep, r);
            break;
        }
    }
    kamak__mutex_unlock(&ep->smu);
    if (found != NULL) {
        kamak_session_destroy(found->s);
        kamak__free(ep->alloc, found);
    }
}

/* ---- GET streams --------------------------------------------------------------- */

/*
 * The session's sink. A resumable stream keeps its events even while the
 * client is away, for a GET with Last-Event-ID to replay.
 */
static kamak_status stream_send(void *ctx, kamak_str message, unsigned flags)
{
    (void)flags;
    kamak_http_exchange *x = ctx;
    kamak_status st = KAMAK_ERR_IO;
    kamak__mutex_lock(&x->mu);
    if (x->resumable) {
        stream_send_locked(x, message, 0);
        st = x->delivered ? KAMAK_ERR_IO : KAMAK_OK;
    } else if (!x->closed && !x->ended) {
        st = write_event(&x->res, (kamak_str){NULL, 0}, message);
    }
    kamak__mutex_unlock(&x->mu);
    return st;
}

/*
 * Ends a GET stream; whoever ends it first drops the stream's own reference.
 * A resumable one drops its events, leaves ep->streams, and ends the response
 * of a GET that resumed it.
 */
static void stream_finish(kamak_http_exchange *x, bool end_response)
{
    kamak_http_exchange *carrier = NULL;
    kamak__mutex_lock(&x->mu);
    bool drop = !x->ended;
    x->ended = true;
    kamak_http_exchange *t = x->resumable ? x->target : x;
    if (x->resumable) {
        x->target = NULL;
        x->delivered = true;
        events_free(x);
    }
    if (drop && end_response && t == x && !x->closed) {
        x->res.end(x->res.ctx);
    } else if (drop && t != NULL && t != x) {
        kamak__mutex_lock(&t->mu);
        if (!t->closed && !t->ended) {
            t->res.end(t->res.ctx);
        }
        if (!t->ended) {
            t->ended = true;
            carrier = t;
        }
        kamak__mutex_unlock(&t->mu);
    }
    kamak__mutex_unlock(&x->mu);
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
static void get_detach(kamak_http_exchange *x)
{
    kamak_http_endpoint *ep = x->ep;
    kamak__mutex_lock(&ep->smu);
    for (hsess *r = ep->sessions; r != NULL; r = r->next) {
        if (r->stream == x) {
            r->stream = NULL;
            r->last_used = kamak__mono_ms();
            kamak_session_set_sink(r->s, NULL);
            break;
        }
    }
    kamak__mutex_unlock(&ep->smu);
}

/*
 * Under smu: true if x, a session's stream, waits for a resume (its client
 * has left it); it then no longer can be resumed, for a new GET to replace it.
 */
static bool stream_claim_locked(kamak_http_exchange *x)
{
    kamak__mutex_lock(&x->mu);
    bool away = x->resumable && x->target == NULL;
    if (away) {
        x->delivered = true;
    }
    kamak__mutex_unlock(&x->mu);
    return away;
}

/* Under smu: detaches r's stream, returning it with a reference (or NULL). */
static kamak_http_exchange *stream_take_locked(hsess *r)
{
    kamak_http_exchange *x = r->stream;
    if (x != NULL) {
        r->stream = NULL;
        kamak_session_set_sink(r->s, NULL);
        kamak__atomic_add(&x->refs, 1);
    }
    return x;
}

static void stream_end(kamak_http_exchange *x)
{
    if (x != NULL) {
        stream_finish(x, true);
        exchange_unref(x);
    }
}

static bool sse_acceptable(kamak_str accept)
{
    size_t i = 0;
    while (i <= accept.len) {
        size_t start = i;
        while (i < accept.len && accept.ptr[i] != ',') {
            i++;
        }
        kamak_str t = media_type((kamak_str){accept.ptr + start, i - start});
        if (kamak_str_eq(t, KAMAK_STR("*/*")) ||
            kamak__http_ieq(t, KAMAK_STR("text/event-stream")) ||
            kamak__http_ieq(t, KAMAK_STR("text/*"))) {
            return true;
        }
        i++;
    }
    return false;
}

static kamak_http_exchange *exchange_new(kamak_http_endpoint *ep, const kamak_http_responder *res)
{
    kamak_http_exchange *x = kamak__calloc(ep->alloc, 1, sizeof *x);
    if (x == NULL) {
        return NULL;
    }
    x->ep = ep;
    x->res = *res;
    kamak__mutex_init(&x->mu);
    kamak__atomic_store(&x->refs, 2);
    kamak__mutex_lock(&ep->mu);
    ep->live++;
    kamak__mutex_unlock(&ep->mu);
    return x;
}

static void list_add(kamak_http_exchange *x)
{
    kamak_http_endpoint *ep = x->ep;
    kamak__mutex_lock(&ep->mu);
    x->next = ep->open;
    if (ep->open != NULL) {
        ep->open->prev = x;
    }
    ep->open = x;
    x->in_list = true;
    ep->open_count++;
    kamak__mutex_unlock(&ep->mu);
}

static const char version_mismatch[] =
    "Bad Request: MCP-Protocol-Version does not match the session";

/* False if MCP-Protocol-Version is repeated or names another revision than r's. */
static bool version_matches(const kamak_header *h, size_t hn, const hsess *r)
{
    const kamak_header *v = NULL;
    for (size_t i = 0; i < hn; i++) {
        if (kamak__http_ieq(h[i].name, KAMAK_STR("MCP-Protocol-Version"))) {
            if (v != NULL) {
                return false;
            }
            v = &h[i];
        }
    }
    if (v == NULL) {
        return true;
    }
    kamak_str t = v->value;
    while (t.len != 0 && (t.ptr[0] == ' ' || t.ptr[0] == '\t')) {
        t.ptr++;
        t.len--;
    }
    while (t.len != 0 && (t.ptr[t.len - 1] == ' ' || t.ptr[t.len - 1] == '\t')) {
        t.len--;
    }
    return kamak_str_eq(t, kamak_session_protocol_version(r->s));
}

/* "<stream>-<seq>", both decimal without sign or leading zeros beyond one digit. */
static bool parse_event_id(kamak_str v, uint64_t *stream, uint64_t *seq)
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
static kamak_status handle_resume(kamak_http_endpoint *ep, const kamak_header *h, size_t hn,
                                  kamak_str sid, kamak_str last, kamak_str principal,
                                  const kamak_http_responder *res, kamak_http_exchange **out)
{
    uint64_t no = 0;
    uint64_t seq = 0;
    if (!parse_event_id(last, &no, &seq)) {
        respond_simple(res, 400, "Bad Request: malformed Last-Event-ID", NULL, 0);
        return KAMAK_OK;
    }
    kamak_session *s = NULL;
    int status = 200;
    kamak__mutex_lock(&ep->smu);
    hsess *r = session_find_locked(ep, sid, principal);
    if (r == NULL) {
        status = 404;
    } else if (!version_matches(h, hn, r)) {
        status = 400;
    } else {
        s = r->s;
        r->last_used = kamak__mono_ms();
    }
    kamak__mutex_unlock(&ep->smu);
    if (status != 200) {
        respond_simple(res, status, status == 404 ? "Session not found" : version_mismatch, NULL,
                       0);
        return KAMAK_OK;
    }
    /* A listed stream holds a reference to its session, so s cannot name another one. */
    kamak_http_exchange *x = NULL;
    kamak__mutex_lock(&ep->mu);
    for (kamak_http_exchange *t = ep->streams; t != NULL; t = t->snext) {
        if (t->session == s && t->stream_no == no) {
            x = t;
            kamak__atomic_add(&x->refs, 1);
            break;
        }
    }
    kamak__mutex_unlock(&ep->mu);
    kamak_http_exchange *y = x != NULL ? exchange_new(ep, res) : NULL;
    if (y == NULL) {
        if (x != NULL) {
            exchange_unref(x);
            respond_simple(res, 503, NULL, NULL, 0);
        } else {
            respond_simple(res, 400, "Bad Request: the stream cannot be resumed", NULL, 0);
        }
        return KAMAK_OK;
    }
    y->resume = true;
    y->started = true;
    y->sse = true;
    kamak_http_exchange *prev = NULL; /* a resuming GET replaced by this one */
    bool ok = false;
    bool attached = false;
    bool delivered = false;
    kamak__mutex_lock(&x->mu);
    if (!x->delivered && seq <= x->seq && seq >= x->lost) {
        ok = true;
        kamak_http_exchange *old = x->target;
        if (old == x) {
            x->res.end(x->res.ctx); /* the client has left that connection */
        } else if (old != NULL) {
            kamak__mutex_lock(&old->mu);
            if (!old->closed && !old->ended) {
                old->res.end(old->res.ctx);
            }
            if (!old->ended) {
                old->ended = true;
                prev = old;
            }
            kamak__mutex_unlock(&old->mu);
        }
        x->target = NULL;
        kamak_status st = res->start(res->ctx, 200, sse_headers, KAMAK__ARRAY_LEN(sse_headers),
                                     KAMAK_HTTP_STREAM);
        bool started = st == KAMAK_OK;
        for (hevent *e = x->ev_head; st == KAMAK_OK && e != NULL; e = e->next) {
            if (e->seq > seq) {
                st = res->write(res->ctx, e->data, e->len);
            }
        }
        if (st == KAMAK_OK && !x->final_stored) {
            x->target = y;
            y->resumes = x; /* the lookup reference passes to y */
            stream_list_locked(x, 0);
            list_add(y);
            attached = true;
        } else {
            if (started) {
                res->end(res->ctx);
            }
            if (st == KAMAK_OK) {
                x->delivered = true; /* the stored response has been replayed */
                delivered = true;
            } else {
                stream_list_locked(x, now_nonzero()); /* this connection failed too */
            }
        }
    }
    kamak__mutex_unlock(&x->mu);
    if (prev != NULL) {
        list_remove(prev);
        exchange_unref(prev); /* its stream reference */
    }
    if (attached) {
        *out = y;
        return KAMAK_PENDING;
    }
    exchange_free(y);
    if (delivered && streams_remove(x)) {
        exchange_unref(x);
    }
    exchange_unref(x);
    if (!ok) {
        respond_simple(res, 400, "Bad Request: the stream cannot be resumed", NULL, 0);
    }
    return KAMAK_OK;
}

/*
 * GET with Mcp-Session-Id: the session's stream for unsolicited messages, or
 * with Last-Event-ID (and stream resumption on) a stream resumed: a response
 * stream or the session's own.
 */
static kamak_status handle_get(kamak_http_endpoint *ep, const kamak_header *h, size_t hn,
                               kamak_str principal, const kamak_http_responder *res,
                               kamak_http_exchange **out)
{
    const kamak_header *sid = kamak__http_find(h, hn, KAMAK_STR("Mcp-Session-Id"));
    if (sid == NULL) {
        static const kamak_header allow[] = {
            {KAMAK_STR_INIT("Allow"), KAMAK_STR_INIT("GET, POST, DELETE")}};
        respond_simple(res, 405, "Method not allowed: GET needs an Mcp-Session-Id", allow, 1);
        return KAMAK_OK;
    }
    const kamak_header *accept = kamak__http_find(h, hn, KAMAK_STR("Accept"));
    if (accept == NULL || !sse_acceptable(accept->value)) {
        respond_simple(res, 406, "Not Acceptable: accept text/event-stream", NULL, 0);
        return KAMAK_OK;
    }
    const kamak_header *last = kamak__http_find(h, hn, KAMAK_STR("Last-Event-ID"));
    if (last != NULL && ep->replay_bytes != 0) {
        return handle_resume(ep, h, hn, sid->value, last->value, principal, res, out);
    }
    kamak_http_exchange *x = exchange_new(ep, res);
    if (x == NULL) {
        respond_simple(res, 503, NULL, NULL, 0);
        return KAMAK_OK;
    }
    x->get = true;
    int status = 200;
    kamak_http_exchange *old = NULL; /* a stream its client left, replaced by this one */
    kamak__mutex_lock(&ep->smu);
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
        r->last_used = kamak__mono_ms();
        x->session = r->s;
        kamak__session_ref(r->s);
        /* Start before the sink is set, so that nothing is written ahead of the headers. */
        kamak__mutex_lock(&x->mu);
        x->started = true;
        x->sse = true;
        kamak_status st = res->start(res->ctx, 200, sse_headers, KAMAK__ARRAY_LEN(sse_headers),
                                     KAMAK_HTTP_STREAM);
        if (st == KAMAK_OK && ep->replay_bytes != 0) {
            x->resumable = true;
            x->target = x;
            kamak__mutex_lock(&ep->mu);
            x->stream_no = ++ep->next_stream;
            kamak__mutex_unlock(&ep->mu);
            stream_list_locked(x, 0);
        }
        kamak__mutex_unlock(&x->mu);
        if (st == KAMAK_OK) {
            kamak_sink sink = {stream_send, NULL, x};
            kamak_session_set_sink(r->s, &sink);
        }
    }
    kamak__mutex_unlock(&ep->smu);
    stream_end(old);
    if (status != 200) {
        exchange_free(x);
        respond_simple(res, status,
                       status == 404   ? "Session not found"
                       : status == 400 ? version_mismatch
                                       : "Conflict: the session already has an open stream",
                       NULL, 0);
        return KAMAK_OK;
    }
    *out = x;
    return KAMAK_PENDING;
}

/* DELETE with Mcp-Session-Id: ends the session. */
static kamak_status handle_delete(kamak_http_endpoint *ep, const kamak_header *h, size_t hn,
                                  kamak_str principal, const kamak_http_responder *res)
{
    const kamak_header *sid = kamak__http_find(h, hn, KAMAK_STR("Mcp-Session-Id"));
    if (sid == NULL) {
        respond_simple(res, 400, "Bad Request: DELETE needs an Mcp-Session-Id", NULL, 0);
        return KAMAK_OK;
    }
    kamak__mutex_lock(&ep->smu);
    hsess *r = session_find_locked(ep, sid->value, principal);
    bool version_ok = r == NULL || version_matches(h, hn, r);
    kamak_http_exchange *stream = NULL;
    if (r != NULL && version_ok) {
        session_unlink_locked(ep, r);
        stream = stream_take_locked(r);
    }
    kamak__mutex_unlock(&ep->smu);
    if (r == NULL) {
        respond_simple(res, 404, "Session not found", NULL, 0);
        return KAMAK_OK;
    }
    if (!version_ok) {
        respond_simple(res, 400, version_mismatch, NULL, 0);
        return KAMAK_OK;
    }
    stream_end(stream);
    kamak_session_destroy(r->s);
    kamak__free(ep->alloc, r);
    respond_simple(res, 200, NULL, NULL, 0);
    return KAMAK_OK;
}

/* Ends sessions idle for longer than the timeout. */
static void expire_sessions(kamak_http_endpoint *ep)
{
    if (!ep->sessions_enabled) {
        return;
    }
    uint64_t now = kamak__mono_ms();
    hsess *chain = NULL;
    kamak__mutex_lock(&ep->smu);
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
    kamak__mutex_unlock(&ep->smu);
    while (chain != NULL) {
        hsess *next = chain->next;
        kamak_session_destroy(chain->s);
        kamak__free(ep->alloc, chain);
        chain = next;
    }
}

/* A request without a session that may be a legacy initialize: stateless
   requests always carry Mcp-Method, and never with that method. */
static bool maybe_initialize(const kamak_header *h, size_t hn)
{
    const kamak_header *m = kamak__http_find(h, hn, KAMAK_STR("Mcp-Method"));
    return m == NULL || kamak_str_eq(m->value, KAMAK_STR(KAMAK_METHOD_INITIALIZE));
}

/* ------------------------------------------------------------------------- */
/* Handling                                                                  */
/* ------------------------------------------------------------------------- */

/* Answers a request that failed the authorization checks. */
static void respond_auth(const kamak_http_responder *res, const kamak__auth_outcome *ao)
{
    kamak_header www = {KAMAK_STR_INIT("WWW-Authenticate"), kamak_str_from_cstr(ao->challenge)};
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

static kamak_status handle(kamak_http_endpoint *ep, const kamak_http_request *req,
                           kamak_str principal, kamak_str scopes, const kamak_http_responder *res,
                           kamak_http_exchange **out);

kamak_status kamak_http_handle(kamak_http_endpoint *ep, const kamak_http_request *req,
                               const kamak_http_responder *res, kamak_http_exchange **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (ep == NULL || out == NULL || !KAMAK__OPTS_VALID(req, kamak_http_request) || res == NULL ||
        res->start == NULL || res->write == NULL || res->end == NULL) {
        return KAMAK__OPTS_ERROR(req, kamak_http_request);
    }
    /* Only the struct_size bytes the caller has are read; later fields read as empty. */
    kamak_http_request full = KAMAK_HTTP_REQUEST_INIT;
    memcpy(&full, req, req->struct_size);
    req = &full;
    if ((req->headers == NULL && req->header_count != 0) ||
        (req->body.ptr == NULL && req->body.len != 0) ||
        (req->principal.ptr == NULL && req->principal.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (ep->auth == NULL) {
        return handle(ep, req, req->principal, KAMAK_STR(""), res, out);
    }
    /* Host and Origin first: a refused origin learns nothing about authorization. */
    const kamak_header *h = req->headers;
    size_t hn = req->header_count;
    const kamak_header *host = kamak__http_find(h, hn, KAMAK_STR("Host"));
    const kamak_header *origin = kamak__http_find(h, hn, KAMAK_STR("Origin"));
    if ((!ep->any_host && (host == NULL || !host_allowed(ep, host->value))) ||
        (origin != NULL && !origin_allowed(ep, origin->value))) {
        return handle(ep, req, KAMAK_STR(""), KAMAK_STR(""), res, out); /* answers 403 */
    }
    bool post = kamak_str_eq(req->method, KAMAK_STR("POST"));
    kamak_str body = post && req->body.len <= ep->max_body ? req->body : KAMAK_STR("");
    kamak__auth_outcome ao;
    kamak__auth_rs_check(ep->auth, h, hn, body, &ep->srv->limits, (int64_t)time(NULL), &ao);
    kamak_status st = KAMAK_OK;
    if (ao.status != 0) {
        respond_auth(res, &ao);
    } else {
        st = handle(ep, req, ao.principal, ao.scopes, res, out);
    }
    kamak__auth_outcome_dispose(ep->auth, &ao);
    return st;
}

static kamak_status handle(kamak_http_endpoint *ep, const kamak_http_request *req,
                           kamak_str principal, kamak_str scopes, const kamak_http_responder *res,
                           kamak_http_exchange **out)
{
    const kamak_header *h = req->headers;
    size_t hn = req->header_count;

    const kamak_header *host = kamak__http_find(h, hn, KAMAK_STR("Host"));
    if (!ep->any_host && (host == NULL || !host_allowed(ep, host->value))) {
        respond_simple(res, 403, "Forbidden: Host not allowed", NULL, 0);
        return KAMAK_OK;
    }
    const kamak_header *origin = kamak__http_find(h, hn, KAMAK_STR("Origin"));
    if (origin != NULL && !origin_allowed(ep, origin->value)) {
        respond_simple(res, 403, "Forbidden: Origin not allowed", NULL, 0);
        return KAMAK_OK;
    }
    bool post = kamak_str_eq(req->method, KAMAK_STR("POST"));
    if (ep->sessions_enabled && kamak_str_eq(req->method, KAMAK_STR("GET"))) {
        return handle_get(ep, h, hn, principal, res, out);
    }
    if (ep->sessions_enabled && kamak_str_eq(req->method, KAMAK_STR("DELETE"))) {
        return handle_delete(ep, h, hn, principal, res);
    }
    if (!post) {
        static const kamak_header allow[] = {{KAMAK_STR_INIT("Allow"), KAMAK_STR_INIT("POST")}};
        static const kamak_header allow_all[] = {
            {KAMAK_STR_INIT("Allow"), KAMAK_STR_INIT("GET, POST, DELETE")}};
        respond_simple(res, 405,
                       ep->sessions_enabled
                           ? "Method not allowed: the MCP endpoint accepts GET, POST and DELETE"
                           : "Method not allowed: the MCP endpoint accepts POST only",
                       ep->sessions_enabled ? allow_all : allow, 1);
        return KAMAK_OK;
    }
    const kamak_header *ct = kamak__http_find(h, hn, KAMAK_STR("Content-Type"));
    if (ct == NULL || !kamak__http_ieq(media_type(ct->value), KAMAK_STR("application/json"))) {
        respond_simple(res, 415, "Unsupported Media Type: send application/json", NULL, 0);
        return KAMAK_OK;
    }
    const kamak_header *accept = kamak__http_find(h, hn, KAMAK_STR("Accept"));
    if (accept != NULL && !accept_ok(accept->value)) {
        respond_simple(res, 406,
                       "Not Acceptable: accept both application/json and text/event-stream", NULL,
                       0);
        return KAMAK_OK;
    }
    if (req->body.len > ep->max_body) {
        respond_simple(res, 413, "Content Too Large", NULL, 0);
        return KAMAK_OK;
    }

    /* Sessions: a request naming one, or one that may be a legacy initialize. */
    kamak_session *session = NULL;
    bool provisional = false;
    if (ep->sessions_enabled) {
        const kamak_header *sid = kamak__http_find(h, hn, KAMAK_STR("Mcp-Session-Id"));
        if (sid != NULL) {
            session = session_use(ep, sid->value, principal);
            if (session == NULL) {
                respond_simple(res, 404, "Session not found", NULL, 0);
                return KAMAK_OK;
            }
        } else if (maybe_initialize(h, hn)) {
            session = session_provisional(ep, principal);
            if (session == NULL) {
                respond_simple(res, 503, "Service Unavailable: too many sessions", NULL, 0);
                return KAMAK_OK;
            }
            provisional = true;
        }
    }

    kamak_http_exchange *x = exchange_new(ep, res);
    if (x == NULL || kamak_conn_create(ep->srv, &x->conn) != KAMAK_OK) {
        if (x != NULL) {
            exchange_free(x);
        }
        if (provisional) {
            session_drop(ep, session);
        }
        kamak__session_unref(session);
        respond_simple(res, 503, NULL, NULL, 0);
        return KAMAK_OK;
    }
    x->session = session;
    x->provisional = provisional;
    x->resumable = ep->replay_bytes != 0 && session != NULL && !provisional;
    list_add(x);

    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = req->body;
    in.principal = principal;
    in.scopes = scopes;
    in.conn = x->conn;
    in.http = true;
    in.headers = h;
    in.header_count = hn;
    in.session = session;
    kamak_sink sink = {sink_send, sink_done, x};
    kamak_status st = kamak_server_dispatch(ep->srv, &in, &sink);
    if (provisional && !kamak_session_is_active(session)) {
        session_drop(ep, session); /* not an initialize after all */
    }
    if (st == KAMAK_PENDING) {
        *out = x;
        return KAMAK_PENDING;
    }
    if (st != KAMAK_OK) {
        /* Nothing was sent and done will not run. */
        kamak__mutex_lock(&x->mu);
        x->ended = true;
        kamak__mutex_unlock(&x->mu);
        list_remove(x);
        exchange_unref(x);
        respond_simple(res, st == KAMAK_ERR_NO_MEMORY ? 503 : 500, NULL, NULL, 0);
    }
    kamak_http_exchange_close(x);
    return KAMAK_OK;
}

/* The client left a GET that resumed a stream: the stream waits for the next resume. */
static void resume_close(kamak_http_exchange *y)
{
    kamak__mutex_lock(&y->mu);
    y->closed = true;
    bool drop = !y->ended;
    y->ended = true;
    kamak__mutex_unlock(&y->mu);
    kamak_http_exchange *x = y->resumes;
    y->resumes = NULL;
    if (x != NULL) {
        kamak__mutex_lock(&x->mu);
        if (x->target == y) {
            x->target = NULL;
            if (!x->delivered) {
                stream_list_locked(x, now_nonzero());
            }
        }
        kamak__mutex_unlock(&x->mu);
        exchange_unref(x);
    }
    if (drop) {
        list_remove(y);
        exchange_unref(y); /* its stream reference */
    }
    exchange_unref(y);
}

void kamak_http_exchange_close(kamak_http_exchange *x)
{
    if (x == NULL) {
        return;
    }
    if (x->resume) {
        resume_close(x);
        return;
    }
    kamak__mutex_lock(&x->mu);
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
    kamak__mutex_unlock(&x->mu);
    if (detach) {
        /* The client left the session's stream: detach it, if still attached. */
        get_detach(x);
        stream_finish(x, false);
    } else if (!x->get && !ended && !kept) {
        kamak_conn_cancel_all(x->conn); /* the client is gone */
    }
    exchange_unref(x);
}

/*
 * Sweeps visit every open exchange once without allocating (they must work
 * when memory is short, e.g. during shutdown). An exchange is taken with a
 * reference under ep->mu and processed outside it, because processing can
 * end the exchange, which takes ep->mu again.
 */
static kamak_http_exchange *sweep_next(kamak_http_endpoint *ep, unsigned gen)
{
    kamak__mutex_lock(&ep->mu);
    kamak_http_exchange *x = ep->open;
    while (x != NULL && x->visit == gen) {
        x = x->next;
    }
    if (x != NULL) {
        x->visit = gen;
        kamak__atomic_add(&x->refs, 1);
    }
    kamak__mutex_unlock(&ep->mu);
    return x;
}

static unsigned sweep_begin(kamak_http_endpoint *ep)
{
    kamak__mutex_lock(&ep->sweep_mu);
    kamak__mutex_lock(&ep->mu);
    unsigned gen = ++ep->sweep_gen;
    kamak__mutex_unlock(&ep->mu);
    return gen;
}

void kamak_http_endpoint_keepalive(kamak_http_endpoint *ep)
{
    if (ep == NULL) {
        return;
    }
    unsigned gen = sweep_begin(ep);
    kamak_http_exchange *x;
    while ((x = sweep_next(ep, gen)) != NULL) {
        kamak__mutex_lock(&x->mu);
        if (x->sse && !x->ended && !x->closed && (!x->resumable || x->target == x)) {
            (void)x->res.write(x->res.ctx, ": keepalive\n\n", 13);
        }
        kamak__mutex_unlock(&x->mu);
        exchange_unref(x);
    }
    kamak__mutex_unlock(&ep->sweep_mu);
    streams_expire(ep);
    expire_sessions(ep);
}

void kamak_http_endpoint_end_subscriptions(kamak_http_endpoint *ep)
{
    if (ep == NULL) {
        return;
    }
    unsigned gen = sweep_begin(ep);
    kamak_http_exchange *x;
    while ((x = sweep_next(ep, gen)) != NULL) {
        kamak_conn_end_subscriptions(x->conn);
        exchange_unref(x);
    }
    kamak__mutex_unlock(&ep->sweep_mu);
    /* Session streams, one at a time (no allocation). */
    for (;;) {
        kamak_http_exchange *stream = NULL;
        kamak__mutex_lock(&ep->smu);
        for (hsess *r = ep->sessions; r != NULL && stream == NULL; r = r->next) {
            stream = stream_take_locked(r);
        }
        kamak__mutex_unlock(&ep->smu);
        if (stream == NULL) {
            break;
        }
        stream_end(stream);
    }
}

/* ------------------------------------------------------------------------- */
/* Protected Resource Metadata                                               */
/* ------------------------------------------------------------------------- */

kamak_str kamak_http_endpoint_metadata_path(const kamak_http_endpoint *ep)
{
    return ep != NULL && ep->auth != NULL ? kamak__auth_rs_metadata_path(ep->auth) : KAMAK_STR("");
}

kamak_status kamak_http_endpoint_metadata(kamak_http_endpoint *ep, const kamak_http_request *req,
                                          const kamak_http_responder *res)
{
    if (ep == NULL || !KAMAK__OPTS_VALID(req, kamak_http_request) || res == NULL ||
        res->start == NULL || res->write == NULL || res->end == NULL) {
        return KAMAK__OPTS_ERROR(req, kamak_http_request);
    }
    kamak_http_request full = KAMAK_HTTP_REQUEST_INIT; /* read only struct_size bytes */
    memcpy(&full, req, req->struct_size);
    req = &full;
    if (ep->auth == NULL) {
        respond_simple(res, 404, NULL, NULL, 0);
        return KAMAK_OK;
    }
    static const kamak_header doc_headers[] = {
        {KAMAK_STR_INIT("Content-Type"), KAMAK_STR_INIT("application/json")},
        {KAMAK_STR_INIT("Access-Control-Allow-Origin"), KAMAK_STR_INIT("*")},
        {KAMAK_STR_INIT("Cache-Control"), KAMAK_STR_INIT("max-age=3600")},
    };
    static const kamak_header preflight_headers[] = {
        {KAMAK_STR_INIT("Access-Control-Allow-Origin"), KAMAK_STR_INIT("*")},
        {KAMAK_STR_INIT("Access-Control-Allow-Methods"), KAMAK_STR_INIT("GET, OPTIONS")},
        {KAMAK_STR_INIT("Access-Control-Max-Age"), KAMAK_STR_INIT("86400")},
    };
    if (kamak_str_eq(req->method, KAMAK_STR("GET"))) {
        kamak_str doc = kamak__auth_rs_metadata(ep->auth);
        if (res->start(res->ctx, 200, doc_headers, KAMAK__ARRAY_LEN(doc_headers), doc.len) ==
            KAMAK_OK) {
            (void)res->write(res->ctx, doc.ptr, doc.len);
        }
        res->end(res->ctx);
    } else if (kamak_str_eq(req->method, KAMAK_STR("OPTIONS"))) {
        (void)res->start(res->ctx, 204, preflight_headers, KAMAK__ARRAY_LEN(preflight_headers), 0);
        res->end(res->ctx);
    } else {
        static const kamak_header allow[] = {
            {KAMAK_STR_INIT("Allow"), KAMAK_STR_INIT("GET, OPTIONS")}};
        respond_simple(res, 405, NULL, allow, 1);
    }
    return KAMAK_OK;
}
