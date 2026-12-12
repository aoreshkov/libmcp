/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Built-in HTTP/1.1 server around the Streamable HTTP adapter.
 *
 * One event-loop thread (the caller of kamak_http_server_run()) owns every
 * socket: it accepts, reads, parses request heads, writes responses and
 * enforces timeouts. Complete requests go to a pool of worker threads, which
 * call kamak_http_handle(). Responder callbacks (from workers or from deferred
 * handlers on any thread) only append to the connection's output buffer under
 * its mutex and wake the loop.
 *
 * Lock order: exchange mutex (in http.c) -> connection mutex. The loop never
 * calls into the adapter while holding a connection mutex.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DARWIN_C_SOURCE
#endif

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#endif

#include "kamak/http.h"

#include "atomic.h"
#include "http_parser.h"
#include "internal.h"
#include "server_internal.h"
#include "sock.h"
#include "sys.h"

#include <limits.h>
#include <stdio.h>
#include <time.h>

#define KAMAK__HS_READ_CHUNK 16384u
#define KAMAK__HS_MAX_OUT ((size_t)32 * 1024 * 1024) /* per connection, beyond: drop the client */
#define KAMAK__HS_WRITE_TIMEOUT 5000u /* ms without progress on a complete response */
#define KAMAK__HS_MAX_LISTENERS 8     /* addresses of a host name */
#define KAMAK__HS_LINGER_MS 2000u     /* ms to drain unread input before closing */
#define KAMAK__HS_LINGER_BYTES ((size_t)1024 * 1024) /* input discarded before giving up */

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

enum phase {
    PH_READ,   /* waiting for (more of) a request */
    PH_BUSY,   /* a request is being handled and answered */
    PH_CLOSING /* flush what is buffered, then close */
};

typedef struct hconn hconn;

typedef struct job {
    struct job *next;
    hconn *c;
    char *data; /* request head and body */
    size_t len;
} job;

struct hconn {
    kamak_http_server *hs;
    kamak__sock fd;
    /* Loop thread only. */
    char *in;
    size_t in_len;
    size_t in_cap;
    enum phase phase;
    uint64_t deadline; /* ms; 0: none. PH_BUSY: only once the response is complete */
    bool head_seen;    /* the current request's head was parsed */
    size_t need;       /* head_seen: bytes of head + body */
    bool keep_alive;   /* after the current request */
    int minor;
    bool sent_continue;
    bool read_closed; /* the peer closed or reset */
    bool close_timer; /* PH_CLOSING: deadline set */
    bool linger;      /* PH_CLOSING: input is left unread; drain it before closing */
    bool lingering;   /* flushed and shut down for writing: discarding input */
    size_t drained;   /* lingering: bytes discarded */
    /* Shared, under mu. */
    kamak__mutex mu;
    char *out;
    size_t out_len;
    size_t out_off;
    size_t out_cap;
    bool started;
    bool chunked;
    bool res_ended;
    bool worker_done;
    bool peer_gone;
    bool overflow;
    kamak_http_exchange *x;
};

struct kamak_http_server {
    kamak_server *srv;
    const kamak_allocator *alloc; /* the server's */
    kamak_http_endpoint *ep;
    kamak__sock lfd[KAMAK__HS_MAX_LISTENERS];
    size_t nlfd;
    uint16_t port;
    kamak__sock wake_r;
    kamak__sock wake_w;
    kamak__atomic stop;
    kamak__atomic running;
    char *path;
    unsigned nworkers;
    size_t max_conns;
    size_t max_header;
    size_t max_body;
    size_t max_in; /* max_header + max_body, saturated: the input buffer limit */
    uint32_t header_timeout;
    uint32_t idle_timeout;
    uint32_t sse_keepalive;
    uint32_t drain_timeout;
    bool healthz;
    hconn **conns;
    size_t nconns;
    uint64_t accept_after; /* ms; accepting pauses until then after EMFILE and the like */
    /* Worker queue. */
    kamak__mutex qmu;
    kamak__cond qcond;
    job *qhead;
    job *qtail;
    bool qstop;
    kamak__thread *threads;
    unsigned nthreads;
#if defined(_WIN32)
    bool wsa;
#endif
};

static void wake(kamak_http_server *hs)
{
    kamak__wake_send(hs->wake_w); /* async-signal-safe on POSIX */
}

/* ------------------------------------------------------------------------- */
/* Output (any thread, under c->mu)                                          */
/* ------------------------------------------------------------------------- */

static bool out_reserve(hconn *c, size_t extra)
{
    if (c->out_off != 0 && c->out_off == c->out_len) {
        c->out_off = c->out_len = 0;
    }
    if (extra > KAMAK__HS_MAX_OUT - c->out_len + c->out_off) {
        c->overflow = true; /* the client does not read: drop it */
        return false;
    }
    if (c->out_len + extra <= c->out_cap) {
        return true;
    }
    if (c->out_off != 0) {
        memmove(c->out, c->out + c->out_off, c->out_len - c->out_off);
        c->out_len -= c->out_off;
        c->out_off = 0;
        if (c->out_len + extra <= c->out_cap) {
            return true;
        }
    }
    size_t cap = c->out_cap != 0 ? c->out_cap : 1024;
    while (cap < c->out_len + extra) {
        cap *= 2;
    }
    char *p = kamak__realloc(c->hs->alloc, c->out, c->out_cap, cap);
    if (p == NULL) {
        c->overflow = true;
        return false;
    }
    c->out = p;
    c->out_cap = cap;
    return true;
}

static bool out_put(hconn *c, const void *data, size_t len)
{
    if (len == 0) {
        return true;
    }
    if (!out_reserve(c, len)) {
        return false;
    }
    memcpy(c->out + c->out_len, data, len);
    c->out_len += len;
    return true;
}

static bool out_str(hconn *c, const char *s)
{
    return out_put(c, s, strlen(s));
}

static void http_date(char out[40])
{
    static const char days[7][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char mons[12][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    time_t now = time(NULL);
    struct tm tm;
#if defined(_WIN32)
    if (gmtime_s(&tm, &now) != 0) {
#else
    if (gmtime_r(&now, &tm) == NULL) {
#endif
        out[0] = '\0';
        return;
    }
    (void)snprintf(out, 40, "%s, %02d %s %04d %02d:%02d:%02d GMT", days[tm.tm_wday % 7], tm.tm_mday,
                   mons[tm.tm_mon % 12], tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

/* Writes a status line and headers; body_len SIZE_MAX streams. */
static bool out_head(hconn *c, int status, const kamak_header *headers, size_t n, size_t body_len,
                     bool keep_alive)
{
    char line[128];
    (void)snprintf(line, sizeof line, "HTTP/1.1 %d %s\r\n", status, kamak__http_reason(status));
    bool ok = out_str(c, line);
    char date[40];
    http_date(date);
    if (date[0] != '\0') {
        ok = ok && out_str(c, "Date: ") && out_str(c, date) && out_str(c, "\r\n");
    }
    for (size_t i = 0; i < n && ok; i++) {
        ok = out_put(c, headers[i].name.ptr, headers[i].name.len) && out_str(c, ": ") &&
             out_put(c, headers[i].value.ptr, headers[i].value.len) && out_str(c, "\r\n");
    }
    if (body_len == KAMAK_HTTP_STREAM) {
        if (c->minor == 1) {
            c->chunked = true;
            ok = ok && out_str(c, "Transfer-Encoding: chunked\r\n");
        } else {
            c->keep_alive = false; /* HTTP/1.0: the end of the stream is the close */
            keep_alive = false;
        }
    } else {
        (void)snprintf(line, sizeof line, "Content-Length: %zu\r\n", body_len);
        ok = ok && out_str(c, line);
    }
    if (!keep_alive) {
        ok = ok && out_str(c, "Connection: close\r\n");
    }
    return ok && out_str(c, "\r\n");
}

static kamak_status res_start(void *ctx, int status, const kamak_header *headers, size_t n,
                              size_t body_len)
{
    hconn *c = ctx;
    kamak__mutex_lock(&c->mu);
    bool ok = !c->peer_gone && !c->started;
    if (ok) {
        c->started = true;
        ok = out_head(c, status, headers, n, body_len, c->keep_alive);
    }
    kamak__mutex_unlock(&c->mu);
    wake(c->hs);
    return ok ? KAMAK_OK : KAMAK_ERR_IO;
}

static kamak_status res_write(void *ctx, const void *data, size_t len)
{
    hconn *c = ctx;
    if (len == 0) {
        return KAMAK_OK;
    }
    kamak__mutex_lock(&c->mu);
    bool ok = !c->peer_gone && c->started && !c->res_ended;
    if (ok && c->chunked) {
        char hex[24];
        (void)snprintf(hex, sizeof hex, "%zx\r\n", len);
        ok = out_str(c, hex) && out_put(c, data, len) && out_str(c, "\r\n");
    } else if (ok) {
        ok = out_put(c, data, len);
    }
    kamak__mutex_unlock(&c->mu);
    wake(c->hs);
    return ok ? KAMAK_OK : KAMAK_ERR_IO;
}

static void res_end(void *ctx)
{
    hconn *c = ctx;
    kamak__mutex_lock(&c->mu);
    if (!c->res_ended && c->chunked && !c->peer_gone) {
        (void)out_str(c, "0\r\n\r\n");
    }
    c->res_ended = true;
    kamak__mutex_unlock(&c->mu);
    wake(c->hs);
}

/* A complete small response from the loop thread. */
static void respond_now(hconn *c, int status, const char *ctype, const char *body, bool keep_alive)
{
    size_t len = body != NULL ? strlen(body) : 0;
    kamak_header h = {KAMAK_STR_INIT("Content-Type"), {ctype, ctype != NULL ? strlen(ctype) : 0}};
    kamak__mutex_lock(&c->mu);
    c->started = true;
    c->keep_alive = keep_alive;
    (void)out_head(c, status, &h, ctype != NULL ? 1u : 0u, len, keep_alive);
    (void)out_put(c, body, len);
    c->res_ended = true;
    c->worker_done = true;
    kamak__mutex_unlock(&c->mu);
}

/* ------------------------------------------------------------------------- */
/* Workers                                                                   */
/* ------------------------------------------------------------------------- */

static void run_job(kamak_http_server *hs, job *j)
{
    hconn *c = j->c;
    kamak__http_limits lim = {j->len, KAMAK__HTTP_MAX_HEADERS, j->len};
    kamak__http_request_head *head = kamak__malloc(hs->alloc, sizeof *head);
    kamak_http_exchange *x = NULL;
    kamak_status st = KAMAK_ERR_NO_MEMORY;
    if (head != NULL && kamak__http_parse_head(j->data, j->len, &lim, head) == KAMAK__HTTP_DONE) {
        kamak_http_request req = KAMAK_HTTP_REQUEST_INIT;
        req.method = head->method;
        req.headers = head->headers;
        req.header_count = head->header_count;
        req.body = (kamak_str){j->data + head->head_len, j->len - head->head_len};
        kamak_http_responder res = {res_start, res_write, res_end, c};
        kamak_str meta = kamak_http_endpoint_metadata_path(hs->ep);
        if (meta.len != 0 && kamak_str_eq(head->path, meta) &&
            !kamak_str_eq(head->path, kamak_str_from_cstr(hs->path))) {
            st = kamak_http_endpoint_metadata(hs->ep, &req, &res);
        } else {
            st = kamak_http_handle(hs->ep, &req, &res, &x);
        }
    }
    kamak__free(hs->alloc, head);
    if (st != KAMAK_OK && st != KAMAK_PENDING) {
        /* Not handled at all: answer here. */
        kamak__mutex_lock(&c->mu);
        if (!c->started) {
            c->started = true;
            c->keep_alive = false;
            (void)out_head(c, 500, NULL, 0, 0, false);
        }
        c->res_ended = true;
        kamak__mutex_unlock(&c->mu);
    }
    kamak__mutex_lock(&c->mu);
    bool gone = c->peer_gone;
    if (!gone) {
        c->x = x;
    }
    kamak__mutex_unlock(&c->mu);
    if (gone && x != NULL) {
        kamak_http_exchange_close(x); /* cancels; the responder is not called again */
    }
    kamak__mutex_lock(&c->mu);
    c->worker_done = true;
    kamak__mutex_unlock(&c->mu);
    wake(hs);
    kamak__free(hs->alloc, j->data);
    kamak__free(hs->alloc, j);
}

static void worker_main(void *arg)
{
    kamak_http_server *hs = arg;
    for (;;) {
        kamak__mutex_lock(&hs->qmu);
        while (hs->qhead == NULL && !hs->qstop) {
            kamak__cond_wait(&hs->qcond, &hs->qmu);
        }
        job *j = hs->qhead;
        if (j == NULL) {
            kamak__mutex_unlock(&hs->qmu);
            return;
        }
        hs->qhead = j->next;
        if (hs->qhead == NULL) {
            hs->qtail = NULL;
        }
        kamak__mutex_unlock(&hs->qmu);
        run_job(hs, j);
    }
}

static bool enqueue(kamak_http_server *hs, hconn *c, size_t len)
{
    job *j = kamak__calloc(hs->alloc, 1, sizeof *j);
    char *data = kamak__malloc(hs->alloc, len);
    if (j == NULL || data == NULL) {
        kamak__free(hs->alloc, j);
        kamak__free(hs->alloc, data);
        return false;
    }
    memcpy(data, c->in, len);
    j->c = c;
    j->data = data;
    j->len = len;
    kamak__mutex_lock(&hs->qmu);
    if (hs->qtail != NULL) {
        hs->qtail->next = j;
    } else {
        hs->qhead = j;
    }
    hs->qtail = j;
    kamak__cond_signal(&hs->qcond);
    kamak__mutex_unlock(&hs->qmu);
    return true;
}

/* ------------------------------------------------------------------------- */
/* Connections (loop thread)                                                 */
/* ------------------------------------------------------------------------- */

static void conn_reset_request(hconn *c)
{
    c->head_seen = false;
    c->need = 0;
    c->sent_continue = false;
    c->started = false;
    c->chunked = false;
    c->res_ended = false;
    c->worker_done = false;
    c->x = NULL;
}

static hconn *conn_new(kamak_http_server *hs, kamak__sock fd, uint64_t now)
{
    hconn *c = kamak__calloc(hs->alloc, 1, sizeof *c);
    if (c == NULL) {
        return NULL;
    }
    c->hs = hs;
    c->fd = fd;
    c->phase = PH_READ;
    c->deadline = now + hs->header_timeout; /* idle_timeout is for after a response */
    kamak__mutex_init(&c->mu);
    return c;
}

static void conn_free(hconn *c)
{
#if defined(_WIN32)
    (void)shutdown(c->fd, SD_SEND);
#else
    (void)shutdown(c->fd, SHUT_WR);
#endif
    kamak__sock_close(c->fd);
    kamak__mutex_dispose(&c->mu);
    kamak__free(c->hs->alloc, c->in);
    kamak__free(c->hs->alloc, c->out);
    kamak__free(c->hs->alloc, c);
}

/* Consumes `n` bytes from the front of the input buffer. */
static void in_consume(hconn *c, size_t n)
{
    memmove(c->in, c->in + n, c->in_len - n);
    c->in_len -= n;
}

/* Tries to start the next request from buffered input. */
static void conn_parse(kamak_http_server *hs, hconn *c, uint64_t now)
{
    if (c->phase != PH_READ || c->in_len == 0) {
        return;
    }
    if (!c->head_seen) {
        kamak__http_limits lim = {hs->max_header, KAMAK__HTTP_MAX_HEADERS, hs->max_header};
        kamak__http_request_head *head = kamak__malloc(hs->alloc, sizeof *head);
        if (head == NULL) {
            respond_now(c, 503, NULL, NULL, false);
            c->phase = PH_CLOSING;
            return;
        }
        kamak__http_parse r = kamak__http_parse_head(c->in, c->in_len, &lim, head);
        if (r == KAMAK__HTTP_NEED_MORE) {
            kamak__free(hs->alloc, head);
            if (c->deadline == 0 || c->deadline > now + hs->header_timeout) {
                c->deadline = now + hs->header_timeout; /* a request has begun */
            }
            return;
        }
        if (r == KAMAK__HTTP_ERROR) {
            respond_now(c, head->status, "text/plain", head->reason, false);
            kamak__free(hs->alloc, head);
            c->phase = PH_CLOSING;
            return;
        }
        c->keep_alive = head->keep_alive && !kamak__atomic_load(&hs->stop);
        c->minor = head->minor;
        kamak_str meta = kamak_http_endpoint_metadata_path(hs->ep);
        bool is_mcp = kamak_str_eq(head->path, kamak_str_from_cstr(hs->path)) ||
                      (meta.len != 0 && kamak_str_eq(head->path, meta));
        bool is_health = hs->healthz && kamak_str_eq(head->path, KAMAK_STR("/healthz"));
        uint64_t body = head->has_content_length ? head->content_length : 0;
        bool get = kamak_str_eq(head->method, KAMAK_STR("GET"));
        bool expect = head->expect_continue;
        size_t head_len = head->head_len;
        kamak__free(hs->alloc, head);

        if (!is_mcp) {
            if (is_health && get && body == 0) {
                respond_now(c, 200, "text/plain", "ok\n", c->keep_alive);
            } else {
                respond_now(c, 404, "text/plain", "not found\n", c->keep_alive && body == 0);
            }
            c->phase = PH_BUSY;
            c->deadline = 0; /* conn_progress() sets the write deadline */
            in_consume(c, head_len);
            if (body != 0) {
                c->phase = PH_CLOSING; /* do not read an unwanted body */
                c->linger = true;
            }
            return;
        }
        if (body > hs->max_body || kamak__add_overflow(head_len, (size_t)body, &c->need)) {
            respond_now(c, 413, "text/plain", "request body too large\n", false);
            c->phase = PH_CLOSING;
            c->linger = true;
            return;
        }
        c->head_seen = true;
        if (expect && c->in_len < c->need) {
            kamak__mutex_lock(&c->mu);
            (void)out_str(c, "HTTP/1.1 100 Continue\r\n\r\n");
            kamak__mutex_unlock(&c->mu);
            c->sent_continue = true;
        }
    }
    if (c->in_len < c->need) {
        if (c->deadline == 0 || c->deadline > now + hs->header_timeout) {
            c->deadline = now + hs->header_timeout;
        }
        return;
    }
    size_t need = c->need;
    if (!enqueue(hs, c, need)) {
        respond_now(c, 503, NULL, NULL, false);
        c->phase = PH_CLOSING;
        return;
    }
    in_consume(c, need);
    c->phase = PH_BUSY;
    c->deadline = 0;
}

/* Reads what is available. Returns false on EOF or error. */
/* Lingering: discards input. False once the peer is done or sent too much. */
static bool conn_discard(hconn *c)
{
    char buf[4096];
    for (;;) {
        long n = kamak__sock_recv(c->fd, buf, sizeof buf);
        if (n > 0) {
            c->drained += (size_t)n;
            if (c->drained > KAMAK__HS_LINGER_BYTES) {
                return false;
            }
            continue;
        }
        return n < 0 && kamak__sock_would_block();
    }
}

static bool conn_read(kamak_http_server *hs, hconn *c)
{
    size_t limit = hs->max_in;
    for (;;) {
        if (c->in_len == c->in_cap) {
            if (c->in_cap >= limit) {
                return true; /* full: stop reading until consumed */
            }
            size_t cap = c->in_cap != 0 ? c->in_cap * 2 : KAMAK__HS_READ_CHUNK;
            if (cap > limit) {
                cap = limit;
            }
            char *p = kamak__realloc(c->hs->alloc, c->in, c->in_cap, cap);
            if (p == NULL) {
                return false;
            }
            c->in = p;
            c->in_cap = cap;
        }
        long n = kamak__sock_recv(c->fd, c->in + c->in_len, c->in_cap - c->in_len);
        if (n > 0) {
            c->in_len += (size_t)n;
            continue;
        }
        if (n == 0) {
            return false;
        }
        return kamak__sock_would_block();
    }
}

/* Sends buffered output. Returns false on error. */
static bool conn_flush(hconn *c, uint64_t now)
{
    kamak__mutex_lock(&c->mu);
    bool ok = true;
    bool sent = false;
    while (c->out_off < c->out_len) {
        long n = kamak__sock_send(c->fd, c->out + c->out_off, c->out_len - c->out_off);
        if (n > 0) {
            c->out_off += (size_t)n;
            sent = true;
            continue;
        }
        ok = n < 0 && kamak__sock_would_block();
        break;
    }
    if (c->out_off == c->out_len) {
        c->out_off = c->out_len = 0;
    }
    kamak__mutex_unlock(&c->mu);
    if (sent && c->phase == PH_BUSY && c->deadline != 0) {
        c->deadline = now + KAMAK__HS_WRITE_TIMEOUT; /* the client reads: give it more time */
    }
    return ok;
}

static bool conn_has_output(hconn *c)
{
    kamak__mutex_lock(&c->mu);
    bool has = c->out_off < c->out_len;
    kamak__mutex_unlock(&c->mu);
    return has;
}

/*
 * The peer is gone (or must be dropped). Returns true if the connection can be
 * freed now; otherwise the worker still runs and the loop retries later.
 */
static bool conn_abort(hconn *c)
{
    kamak__mutex_lock(&c->mu);
    c->peer_gone = true;
    bool busy = c->phase == PH_BUSY && !c->worker_done;
    kamak_http_exchange *x = busy ? NULL : c->x;
    c->x = busy ? c->x : NULL;
    kamak__mutex_unlock(&c->mu);
    if (x != NULL) {
        kamak_http_exchange_close(x);
    }
    return !busy;
}

/*
 * Advances a connection after I/O or a wake-up. Returns false if it must be
 * removed (conn_abort() first).
 */
static bool conn_progress(kamak_http_server *hs, hconn *c, uint64_t now)
{
    kamak__mutex_lock(&c->mu);
    bool gone = c->peer_gone;
    kamak__mutex_unlock(&c->mu);
    if (gone) {
        return false; /* reclaimed once its worker is done */
    }
    if (c->phase == PH_BUSY) {
        kamak__mutex_lock(&c->mu);
        bool complete = c->res_ended && c->worker_done;
        bool finished = complete && c->out_off == c->out_len;
        bool overflow = c->overflow;
        kamak_http_exchange *x = finished ? c->x : NULL;
        if (finished) {
            c->x = NULL;
        }
        kamak__mutex_unlock(&c->mu);
        if (overflow) {
            return false;
        }
        if (!finished) {
            if (complete && c->deadline == 0) {
                c->deadline = now + KAMAK__HS_WRITE_TIMEOUT; /* a client that does not read */
            }
            return true;
        }
        if (x != NULL) {
            kamak_http_exchange_close(x); /* ended: just releases */
        }
        if (!c->keep_alive || kamak__atomic_load(&hs->stop)) {
            c->phase = PH_CLOSING;
        } else {
            kamak__mutex_lock(&c->mu);
            conn_reset_request(c);
            kamak__mutex_unlock(&c->mu);
            c->phase = PH_READ;
            c->deadline = now + hs->idle_timeout;
            conn_parse(hs, c, now);
            if (c->phase == PH_BUSY) {
                return conn_progress(hs, c, now); /* answered at once (404, healthz) */
            }
        }
    }
    if (c->phase == PH_CLOSING) {
        if (!c->close_timer) {
            c->close_timer = true;
            c->deadline = now + 5000; /* a client that does not read is dropped */
        }
        if (conn_has_output(c)) {
            return true;
        }
        if (!c->linger || c->read_closed) {
            return false; /* flushed: close */
        }
        if (!c->lingering) {
            /* Closing with input unread makes the stack send a reset, which can
               discard the response before the client reads it. Signal the end
               and discard what still arrives, for a bounded time. */
            c->lingering = true;
#if defined(_WIN32)
            (void)shutdown(c->fd, SD_SEND);
#else
            (void)shutdown(c->fd, SHUT_WR);
#endif
            c->deadline = now + KAMAK__HS_LINGER_MS;
        }
        return true;
    }
    if (c->phase == PH_READ && c->read_closed) {
        return false;
    }
    if (c->phase == PH_READ && kamak__atomic_load(&hs->stop) && c->in_len == 0) {
        return false; /* idle keep-alive connection during shutdown */
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Server                                                                    */
/* ------------------------------------------------------------------------- */

static uint16_t sock_port(kamak__sock s)
{
    struct sockaddr_storage ss;
    socklen_t sl = (socklen_t)sizeof ss;
    if (getsockname(s, (struct sockaddr *)&ss, &sl) == 0) {
        if (ss.ss_family == AF_INET) {
            return ntohs(((struct sockaddr_in *)&ss)->sin_port);
        }
        if (ss.ss_family == AF_INET6) {
            return ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
        }
    }
    return 0;
}

/* Listens on @p ai's address and @p port. KAMAK__BAD_SOCK: it cannot; *in_use: the port is taken.
 */
static kamak__sock listen_on(const struct addrinfo *ai, uint16_t port, bool *in_use)
{
    struct sockaddr_storage ss;
    *in_use = false;
    if ((size_t)ai->ai_addrlen > sizeof ss) {
        return KAMAK__BAD_SOCK;
    }
    memset(&ss, 0, sizeof ss);
    memcpy(&ss, ai->ai_addr, (size_t)ai->ai_addrlen);
    kamak__sock s = kamak__sock_open(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (s == KAMAK__BAD_SOCK) {
        return KAMAK__BAD_SOCK;
    }
    int one = 1;
    if (ai->ai_family == AF_INET6) {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&ss;
        in6->sin6_port = htons(port);
        /* The default differs by OS: "::" takes IPv4 too wherever the OS can. */
        int only = IN6_IS_ADDR_UNSPECIFIED(&in6->sin6_addr) ? 0 : 1;
        (void)setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&only, sizeof only);
    } else {
        ((struct sockaddr_in *)&ss)->sin_port = htons(port);
    }
#if defined(_WIN32)
    (void)setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof one);
#else
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
    if (bind(s, (struct sockaddr *)&ss, (kamak__socklen)ai->ai_addrlen) != 0 ||
        listen(s, 128) != 0) {
        *in_use = kamak__sock_addr_in_use();
        kamak__sock_close(s);
        return KAMAK__BAD_SOCK;
    }
    if (!kamak__sock_nonblocking(s)) {
        kamak__sock_close(s);
        return KAMAK__BAD_SOCK;
    }
    return s;
}

static void close_listeners(kamak_http_server *hs)
{
    while (hs->nlfd != 0) {
        kamak__sock_close(hs->lfd[--hs->nlfd]);
    }
}

static bool listed_before(const struct addrinfo *res, const struct addrinfo *ai)
{
    for (const struct addrinfo *p = res; p != ai; p = p->ai_next) {
        if (p->ai_family == ai->ai_family && p->ai_addrlen == ai->ai_addrlen &&
            memcmp(p->ai_addr, ai->ai_addr, (size_t)ai->ai_addrlen) == 0) {
            return true;
        }
    }
    return false;
}

/*
 * Listens on every address of @p res that this machine has, all on one port:
 * @p port or, if that is 0, the one the OS picks for the first address. A
 * port that is taken on another address is an error, or with port 0 a reason
 * to try with a new one.
 */
static kamak_status open_listeners(kamak_http_server *hs, const struct addrinfo *res, uint16_t port)
{
    for (int tries = 0; tries < 16; tries++) {
        bool in_use = false;
        hs->port = port;
        for (const struct addrinfo *ai = res;
             ai != NULL && !in_use && hs->nlfd < KAMAK__HS_MAX_LISTENERS; ai = ai->ai_next) {
            if ((ai->ai_family != AF_INET && ai->ai_family != AF_INET6) || listed_before(res, ai)) {
                continue;
            }
            kamak__sock s = listen_on(ai, hs->port, &in_use);
            if (s != KAMAK__BAD_SOCK) {
                hs->lfd[hs->nlfd++] = s;
                if (hs->port == 0) {
                    hs->port = sock_port(s);
                }
            }
        }
        if (!in_use && hs->nlfd != 0) {
            return KAMAK_OK;
        }
        close_listeners(hs);
        if (!in_use || port != 0) {
            break;
        }
    }
    return KAMAK_ERR_IO;
}

kamak_status kamak_http_server_create(kamak_server *srv, const kamak_http_server_options *options,
                                      kamak_http_server **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (srv == NULL ||
        (options != NULL && !KAMAK__OPTS_VALID(options, kamak_http_server_options))) {
        return KAMAK__OPTS_ERROR(options, kamak_http_server_options);
    }
    kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    if (options != NULL) {
        memcpy(&o, options, options->struct_size < sizeof o ? options->struct_size : sizeof o);
    }
    kamak_http_options http = KAMAK_HTTP_OPTIONS_INIT;
    if (o.http != NULL) {
        if (!KAMAK__OPTS_VALID(o.http, kamak_http_options)) {
            return KAMAK__OPTS_ERROR(o.http, kamak_http_options);
        }
        memcpy(&http, o.http, o.http->struct_size);
        http.struct_size = (uint32_t)sizeof http;
    }
    const char *path = o.path != NULL ? o.path : "/mcp";
    if (path[0] != '/') {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    const kamak_allocator *alloc = kamak__server_alloc(srv);
    kamak_http_server *hs = kamak__calloc(alloc, 1, sizeof *hs);
    if (hs == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    hs->srv = srv;
    hs->alloc = alloc;
    hs->wake_r = hs->wake_w = KAMAK__BAD_SOCK;
    hs->nworkers = o.workers != 0 ? o.workers : 4;
    hs->max_conns = o.max_connections != 0 ? o.max_connections : 256;
    hs->max_header = o.max_header_bytes != 0 ? o.max_header_bytes : (size_t)16 * 1024;
    hs->max_body = http.max_body_bytes != 0 ? http.max_body_bytes : (size_t)4 * 1024 * 1024;
    if (kamak__add_overflow(hs->max_header, hs->max_body, &hs->max_in)) {
        hs->max_in = SIZE_MAX;
    }
    hs->header_timeout = o.header_timeout_ms != 0 ? o.header_timeout_ms : 10000;
    hs->idle_timeout = o.idle_timeout_ms != 0 ? o.idle_timeout_ms : 60000;
    hs->sse_keepalive = o.sse_keepalive_ms != 0 ? o.sse_keepalive_ms : 15000;
    hs->drain_timeout = o.drain_timeout_ms != 0 ? o.drain_timeout_ms : 10000;
    hs->healthz = o.healthz;
    kamak__mutex_init(&hs->qmu);
    kamak__cond_init(&hs->qcond);

    kamak_status st = KAMAK_OK;
    size_t plen = strlen(path);
    hs->path = kamak__malloc(hs->alloc, plen + 1);
    if (hs->path == NULL) {
        st = KAMAK_ERR_NO_MEMORY;
    } else {
        memcpy(hs->path, path, plen + 1);
    }
    hs->conns = st == KAMAK_OK
                    ? (hconn **)kamak__calloc(hs->alloc, hs->max_conns, sizeof *hs->conns)
                    : NULL;
    if (st == KAMAK_OK && hs->conns == NULL) {
        st = KAMAK_ERR_NO_MEMORY;
    }
    if (st == KAMAK_OK) {
        st = kamak_http_endpoint_create(srv, &http, &hs->ep);
    }
#if defined(_WIN32)
    if (st == KAMAK_OK) {
        WSADATA wsa;
        hs->wsa = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
        st = hs->wsa ? KAMAK_OK : KAMAK_ERR_IO;
    }
#endif
    if (st == KAMAK_OK && !kamak__wake_pair(&hs->wake_r, &hs->wake_w)) {
        st = KAMAK_ERR_IO;
    }
    if (st == KAMAK_OK) {
        char port[8];
        (void)snprintf(port, sizeof port, "%u", (unsigned)o.port);
        struct addrinfo hints;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
        struct addrinfo *res = NULL;
        const char *host = o.host != NULL ? o.host : "127.0.0.1";
        int gai = getaddrinfo(host, port, &hints, &res);
        if (gai != 0) {
            st = KAMAK_ERR_IO;
        } else {
            st = open_listeners(hs, res, o.port);
            freeaddrinfo(res);
        }
    }
    if (st != KAMAK_OK) {
        kamak_http_server_destroy(hs);
        return st;
    }
    *out = hs;
    return KAMAK_OK;
}

uint16_t kamak_http_server_port(const kamak_http_server *hs)
{
    return hs != NULL ? hs->port : 0;
}

void kamak_http_server_stop(kamak_http_server *hs)
{
    if (hs != NULL) {
        kamak__atomic_store(&hs->stop, 1);
        wake(hs);
    }
}

void kamak_http_server_destroy(kamak_http_server *hs)
{
    if (hs == NULL) {
        return;
    }
    KAMAK__ASSERT(kamak__atomic_load(&hs->running) == 0 &&
                  "kamak_http_server_destroy while running");
    close_listeners(hs);
    kamak__sock_close(hs->wake_r);
    kamak__sock_close(hs->wake_w);
    kamak_http_endpoint_destroy(hs->ep);
#if defined(_WIN32)
    if (hs->wsa) {
        WSACleanup();
    }
#endif
    kamak__cond_dispose(&hs->qcond);
    kamak__mutex_dispose(&hs->qmu);
    const kamak_allocator *alloc = hs->alloc;
    kamak__free(alloc, (void *)hs->conns);
    kamak__free(alloc, hs->path);
    kamak__free(alloc, hs);
}

static void accept_all(kamak_http_server *hs, kamak__sock lfd, uint64_t now)
{
    while (hs->nconns < hs->max_conns) {
        kamak__sock s = kamak__sock_accept(lfd);
        if (s == KAMAK__BAD_SOCK) {
            if (kamak__sock_would_block()) {
                return;
            }
            if (kamak__sock_accept_retry()) {
                continue; /* that connection failed; the next may not */
            }
            /* Out of descriptors or memory: the listener stays readable, so
               polling it again at once would spin. Back off instead. */
            hs->accept_after = now + 100;
            return;
        }
        int one = 1;
        (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
        hconn *c = kamak__sock_nonblocking(s) ? conn_new(hs, s, now) : NULL;
        if (c == NULL) {
            kamak__sock_close(s);
            continue;
        }
        hs->conns[hs->nconns++] = c;
    }
}

static void drain_wake(kamak_http_server *hs)
{
    kamak__wake_drain(hs->wake_r);
}

static void remove_conn(kamak_http_server *hs, size_t i)
{
    conn_free(hs->conns[i]);
    hs->conns[i] = hs->conns[--hs->nconns];
}

static bool start_workers(kamak_http_server *hs)
{
    hs->threads = kamak__calloc(hs->alloc, hs->nworkers, sizeof *hs->threads);
    if (hs->threads == NULL) {
        return false;
    }
    hs->qstop = false;
    for (hs->nthreads = 0; hs->nthreads < hs->nworkers; hs->nthreads++) {
        if (kamak__thread_create(&hs->threads[hs->nthreads], worker_main, hs) != KAMAK_OK) {
            break;
        }
    }
    return hs->nthreads != 0;
}

static void stop_workers(kamak_http_server *hs)
{
    kamak__mutex_lock(&hs->qmu);
    hs->qstop = true;
    kamak__cond_broadcast(&hs->qcond);
    kamak__mutex_unlock(&hs->qmu);
    for (unsigned i = 0; i < hs->nthreads; i++) {
        kamak__thread_join(&hs->threads[i]);
    }
    kamak__free(hs->alloc, hs->threads);
    hs->threads = NULL;
    hs->nthreads = 0;
}

kamak_status kamak_http_server_run(kamak_http_server *hs)
{
    if (hs == NULL || !kamak__atomic_cas(&hs->running, 0, 1)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (hs->nlfd == 0) {
        /* Stopped before: the listeners are closed. */
        kamak__atomic_store(&hs->running, 0);
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak__pollfd *pfds = kamak__calloc(hs->alloc, hs->max_conns + 1 + hs->nlfd, sizeof *pfds);
    if (pfds == NULL || !start_workers(hs)) {
        kamak__free(hs->alloc, pfds);
        stop_workers(hs);
        kamak__atomic_store(&hs->running, 0);
        return KAMAK_ERR_NO_MEMORY;
    }
    uint64_t now = kamak__mono_ms();
    uint64_t next_keepalive = now + hs->sse_keepalive;
    uint64_t drain_deadline = 0;
    bool stopping = false;
    kamak_status st = KAMAK_OK;

    for (;;) {
        now = kamak__mono_ms();
        if (!stopping && kamak__atomic_load(&hs->stop)) {
            stopping = true;
            drain_deadline = now + hs->drain_timeout;
            close_listeners(hs);
        }
        if (stopping) {
            kamak_http_endpoint_end_subscriptions(hs->ep); /* also those opened since */
        }
        if (now >= next_keepalive) {
            kamak_http_endpoint_keepalive(hs->ep);
            next_keepalive = now + hs->sse_keepalive;
        }

        /* Advance connections; drop finished, expired or dead ones. */
        for (size_t i = 0; i < hs->nconns;) {
            hconn *c = hs->conns[i];
            bool keep = conn_progress(hs, c, now);
            if (keep && c->deadline != 0 && now >= c->deadline && c->phase == PH_READ) {
                if (c->in_len != 0) {
                    respond_now(c, 408, "text/plain", "request timeout\n", false);
                    c->phase = PH_CLOSING;
                    c->linger = true;
                    c->deadline = now + 1000; /* to flush */
                } else {
                    keep = false;
                }
            } else if (keep && c->phase != PH_READ && c->deadline != 0 && now >= c->deadline) {
                keep = false; /* not flushed in time, or a complete response left unread */
            }
            if (keep && stopping && now >= drain_deadline) {
                keep = false; /* drain timed out: cancel */
            }
            if (!keep && conn_abort(c)) {
                remove_conn(hs, i);
                continue;
            }
            i++;
        }
        if (stopping && hs->nconns == 0) {
            break;
        }

        /* Poll set. */
        size_t n = 0;
        pfds[n].fd = hs->wake_r;
        pfds[n].events = POLLIN;
        pfds[n++].revents = 0;
        uint64_t wait_until = next_keepalive;
        size_t listeners = 0; /* pfds[1] up to pfds[listeners] */
        if (hs->nlfd != 0 && hs->nconns < hs->max_conns) {
            if (now >= hs->accept_after) {
                for (; listeners < hs->nlfd; listeners++) {
                    pfds[n].fd = hs->lfd[listeners];
                    pfds[n].events = POLLIN;
                    pfds[n++].revents = 0;
                }
            } else if (hs->accept_after < wait_until) {
                wait_until = hs->accept_after;
            }
        }
        size_t first = n;
        if (stopping && drain_deadline > now && drain_deadline < wait_until) {
            wait_until = drain_deadline; /* once past, cancelled handlers are only awaited */
        }
        for (size_t i = 0; i < hs->nconns; i++) {
            hconn *c = hs->conns[i];
            short ev = 0;
            if (!c->read_closed && !c->peer_gone &&
                (c->lingering || (c->phase != PH_CLOSING && c->in_len < hs->max_in))) {
                ev |= POLLIN;
            }
            if (conn_has_output(c)) {
                ev |= POLLOUT;
            }
            /* A dead socket still reports POLLHUP/POLLERR: leave it out until its worker is
             * done (a negative fd is ignored). */
            pfds[n].fd = c->peer_gone ? KAMAK__BAD_SOCK : c->fd;
            pfds[n].events = ev;
            pfds[n++].revents = 0;
            if (!c->peer_gone && c->deadline != 0 && c->deadline < wait_until) {
                wait_until = c->deadline;
            }
        }
        int timeout =
            wait_until > now ? (int)(wait_until - now < 60000 ? wait_until - now : 60000) : 0;
#if defined(_WIN32)
        int r = kamak__poll(pfds, (ULONG)n, timeout);
#else
        int r = kamak__poll(pfds, (nfds_t)n, timeout);
#endif
        if (r < 0 && !kamak__sock_would_block()) {
            st = KAMAK_ERR_IO;
            break;
        }
        now = kamak__mono_ms();
        if (r <= 0) {
            continue;
        }
        if (pfds[0].revents != 0) {
            drain_wake(hs);
        }
        for (size_t k = first; k < n; k++) {
            hconn *c = hs->conns[k - first];
            short rev = pfds[k].revents;
            if (rev == 0) {
                continue;
            }
            if (rev & (POLLERR | POLLNVAL)) {
                c->read_closed = true;
                c->phase = c->phase == PH_BUSY ? PH_BUSY : PH_CLOSING;
                kamak__mutex_lock(&c->mu);
                c->out_off = c->out_len = 0; /* nothing more can be sent */
                kamak__mutex_unlock(&c->mu);
                (void)conn_abort(c);
                continue;
            }
            if (rev & POLLOUT) {
                if (!conn_flush(c, now)) {
                    c->read_closed = true;
                    (void)conn_abort(c);
                    kamak__mutex_lock(&c->mu);
                    c->out_off = c->out_len = 0;
                    kamak__mutex_unlock(&c->mu);
                    c->phase = c->phase == PH_BUSY ? PH_BUSY : PH_CLOSING;
                    continue;
                }
            }
            if ((rev & (POLLIN | POLLHUP)) && c->lingering) {
                if (!conn_discard(c)) {
                    c->read_closed = true;
                }
                continue;
            }
            if (rev & (POLLIN | POLLHUP)) {
                if (!conn_read(hs, c)) {
                    c->read_closed = true;
                    if (c->phase == PH_BUSY) {
                        (void)conn_abort(c); /* closing the stream cancels the request */
                    }
                }
                conn_parse(hs, c, now);
            }
        }
        for (size_t k = 0; k < listeners; k++) {
            if (pfds[k + 1].revents != 0) {
                accept_all(hs, hs->lfd[k], now);
            }
        }
        /* Flush eagerly what is ready. */
        for (size_t i = 0; i < hs->nconns; i++) {
            if (!hs->conns[i]->peer_gone && conn_has_output(hs->conns[i])) {
                if (!conn_flush(hs->conns[i], now)) {
                    hs->conns[i]->read_closed = true;
                    (void)conn_abort(hs->conns[i]);
                }
            }
        }
    }

    /* Drained (or failed): cancel what is left and stop the workers. */
    for (size_t i = 0; i < hs->nconns; i++) {
        (void)conn_abort(hs->conns[i]);
    }
    stop_workers(hs);
    for (size_t i = 0; i < hs->nconns; i++) {
        (void)conn_abort(hs->conns[i]); /* workers done: close their exchanges */
    }
    while (hs->nconns != 0) {
        remove_conn(hs, hs->nconns - 1);
    }
    kamak__free(hs->alloc, pfds);
    kamak__atomic_store(&hs->running, 0);
    kamak__atomic_store(&hs->stop, 0);
    return st;
}

kamak_status kamak_http_serve(kamak_server *srv, const kamak_http_server_options *options)
{
    kamak_http_server *hs = NULL;
    kamak_status st = kamak_http_server_create(srv, options, &hs);
    if (st != KAMAK_OK) {
        return st;
    }
    st = kamak_http_server_run(hs);
    kamak_http_server_destroy(hs);
    return st;
}
