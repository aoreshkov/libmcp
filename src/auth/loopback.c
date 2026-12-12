/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The loopback redirect helper of native OAuth clients (RFC 8252 §7.3), and
 * a launcher for the system browser.
 *
 * The helper listens at 127.0.0.1 from creation to destruction. A wait polls
 * the listener, a wake-up pair (for cancellation) and up to LB_MAX_CONNS
 * connections at once, so that a browser's idle speculative connections
 * cannot hold it up. The listener stays polled when every slot is taken: a
 * new connection then replaces the oldest one that has sent nothing (else the
 * oldest), so another local process that floods it cannot keep the browser's
 * connection out. Each connection carries one request and is closed after the
 * answer.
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

#include "kamak/oauth.h"

#include "atomic.h"
#include "crypto.h"
#include "http_parser.h"
#include "internal.h"
#include "sock.h"
#include "sys.h"

#include <stdio.h>
#include <stdlib.h>

#if defined(_WIN32)
#  include <objbase.h>
#  include <shellapi.h>
#else
#  include <signal.h>
#  include <spawn.h>
#  include <sys/wait.h>
#  if defined(__APPLE__)
#    include <crt_externs.h>
#    define LB_ENVIRON (*_NSGetEnviron())
#  else
extern char **environ;
#    define LB_ENVIRON environ
#  endif
#endif

#define LB_MAX_CONNS 8
#define LB_HEAD_MAX 8192u             /* one request head */
#define LB_CONN_TIMEOUT_MS 10000u     /* a connection that sends no complete request */
#define LB_SEND_TIMEOUT_MS 2000u      /* writing the answer */
#define LB_DEFAULT_TIMEOUT_MS 300000u /* the whole wait: 5 minutes */
#define LB_MAX_PATH 256u
#define LB_MAX_URL ((size_t)64 * 1024) /* kamak_oauth_open_browser() */

typedef struct lb_conn {
    kamak__sock s;
    uint64_t deadline;
    size_t len;
    char buf[LB_HEAD_MAX];
} lb_conn;

struct kamak_oauth_loopback {
    const kamak_allocator *alloc;
    kamak__sock lfd;
    kamak__sock wake_r;
    kamak__sock wake_w;
    bool wsa;
    kamak__atomic cancelled;
    uint32_t timeout_ms;
    kamak_status (*open_url)(void *user, const char *url);
    void *user;
    char host[24]; /* "127.0.0.1:<port>", the expected Host */
    char *path;    /* "/callback" */
    char *redirect_uri;
    lb_conn conns[LB_MAX_CONNS];
};

/* ---- Queries --------------------------------------------------------------------------- */

/* The query of a URL or request target: after the first '?', up to a '#'. */
static kamak_str query_of(kamak_str s)
{
    size_t q = 0;
    while (q < s.len && s.ptr[q] != '?' && s.ptr[q] != '#') {
        q++;
    }
    if (q == s.len || s.ptr[q] != '?') {
        return (kamak_str){s.ptr + s.len, 0};
    }
    size_t end = q + 1;
    while (end < s.len && s.ptr[end] != '#') {
        end++;
    }
    return (kamak_str){s.ptr + q + 1, end - q - 1};
}

/* The first value of parameter @p name in @p query, still encoded. */
static bool query_value(kamak_str query, const char *name, kamak_str *value)
{
    kamak_str want = kamak_str_from_cstr(name);
    size_t i = 0;
    while (i < query.len) {
        size_t amp = i;
        while (amp < query.len && query.ptr[amp] != '&') {
            amp++;
        }
        size_t eq = i;
        while (eq < amp && query.ptr[eq] != '=') {
            eq++;
        }
        if (kamak_str_eq((kamak_str){query.ptr + i, eq - i}, want)) {
            *value = eq < amp ? (kamak_str){query.ptr + eq + 1, amp - eq - 1}
                              : (kamak_str){query.ptr + amp, 0};
            return true;
        }
        i = amp + 1;
    }
    return false;
}

static int hex(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* The next decoded byte of a form-encoded value; -1 for a malformed escape. */
static int next_byte(kamak_str s, size_t *i)
{
    char c = s.ptr[(*i)++];
    if (c == '+') {
        return ' ';
    }
    if (c != '%') {
        return (unsigned char)c;
    }
    if (*i + 2 > s.len) {
        return -1;
    }
    int hi = hex(s.ptr[*i]);
    int lo = hex(s.ptr[*i + 1]);
    *i += 2;
    return hi < 0 || lo < 0 ? -1 : hi * 16 + lo;
}

/* Whether two form-encoded values decode to the same bytes. */
static bool decoded_eq(kamak_str a, kamak_str b)
{
    size_t i = 0;
    size_t j = 0;
    while (i < a.len && j < b.len) {
        int x = next_byte(a, &i);
        int y = next_byte(b, &j);
        if (x < 0 || x != y) {
            return false;
        }
    }
    return i == a.len && j == b.len;
}

/* ---- Answers --------------------------------------------------------------------------- */

static void send_all(kamak__sock s, const char *data, size_t len)
{
    uint64_t deadline = kamak__mono_ms() + LB_SEND_TIMEOUT_MS;
    while (len != 0) {
        long n = kamak__sock_send(s, data, len);
        if (n > 0) {
            data += n;
            len -= (size_t)n;
            continue;
        }
        uint64_t now = kamak__mono_ms();
        if (n == 0 || !kamak__sock_would_block() || now >= deadline) {
            return;
        }
        kamak__pollfd p = {.fd = s, .events = POLLOUT};
        (void)kamak__poll(&p, 1, (int)(deadline - now));
    }
}

/* Answers with a small HTML page; the connection is closed afterwards. */
static void answer(kamak__sock s, int status, const char *extra, const char *title,
                   const char *text)
{
    char body[512];
    int bl = snprintf(body, sizeof body,
                      "<!DOCTYPE html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">"
                      "<title>%s</title></head>\n<body><h1>%s</h1><p>%s</p></body></html>\n",
                      title, title, text);
    char head[640];
    int hl = snprintf(head, sizeof head,
                      "HTTP/1.1 %d %s\r\nContent-Type: text/html; charset=utf-8\r\n"
                      "Content-Length: %d\r\nCache-Control: no-store\r\n"
                      "Referrer-Policy: no-referrer\r\nX-Content-Type-Options: nosniff\r\n"
                      "Content-Security-Policy: default-src 'none'; frame-ancestors 'none'\r\n"
                      "%sConnection: close\r\n\r\n",
                      status, kamak__http_reason(status), bl, extra);
    if (bl < 0 || (size_t)bl >= sizeof body || hl < 0 || (size_t)hl >= sizeof head) {
        return;
    }
    send_all(s, head, (size_t)hl);
    send_all(s, body, (size_t)bl);
}

static void conn_close(lb_conn *c)
{
    if (c->s == KAMAK__BAD_SOCK) {
        return;
    }
#if defined(_WIN32)
    (void)shutdown(c->s, SD_SEND);
#else
    (void)shutdown(c->s, SHUT_WR);
#endif
    kamak__sock_close(c->s);
    c->s = KAMAK__BAD_SOCK;
    kamak__wipe(c->buf, c->len); /* the request may carry the authorization code */
    c->len = 0;
}

/*
 * Answers one complete request. Returns true when it ends the wait, with the
 * result in *result: the authorization response (or one too long for @p out).
 */
static bool serve(const kamak_oauth_loopback *lb, const lb_conn *c,
                  const kamak__http_request_head *h, kamak_str state, char *out, size_t cap,
                  kamak_status *result)
{
    if (!kamak_str_eq(h->method, KAMAK_STR("GET"))) {
        answer(c->s, 405, "Allow: GET\r\n", "Method not allowed", "Use GET.");
        return false;
    }
    if (!kamak_str_eq(h->path, kamak_str_from_cstr(lb->path))) {
        answer(c->s, 404, "", "Not found", "Nothing here.");
        return false;
    }
    const kamak_header *host = kamak__http_find(h->headers, h->header_count, KAMAK_STR("Host"));
    if (host == NULL || !kamak__http_ieq(host->value, kamak_str_from_cstr(lb->host))) {
        answer(c->s, 400, "", "Bad request", "This request was not sent to this redirect URI.");
        return false;
    }
    kamak_str q = query_of(h->target);
    kamak_str got;
    if (!query_value(q, "state", &got) || !decoded_eq(got, state)) {
        answer(c->s, 400, "", "Unexpected request",
               "This is not the authorization response the application is waiting for.");
        return false;
    }
    /* "http://" + host + target: the redirect URI's base, then the query. */
    size_t hl = strlen(lb->host);
    if (7 + hl + h->target.len >= cap) {
        answer(c->s, 500, "", "Authorization failed",
               "The authorization response is too long for the application.");
        *result = KAMAK_ERR_BUFFER_TOO_SMALL;
        return true;
    }
    memcpy(out, "http://", 7);
    memcpy(out + 7, lb->host, hl);
    memcpy(out + 7 + hl, h->target.ptr, h->target.len);
    out[7 + hl + h->target.len] = '\0';
    kamak_str ignored;
    if (query_value(q, "error", &ignored)) {
        answer(c->s, 200, "", "Authorization not granted",
               "Access was not granted. You can close this window and return to the "
               "application.");
    } else {
        answer(c->s, 200, "", "Authorization complete",
               "You can close this window and return to the application.");
    }
    *result = KAMAK_OK;
    return true;
}

/* Reads what a connection has sent; true when it ends the wait. */
static bool on_readable(const kamak_oauth_loopback *lb, lb_conn *c, kamak_str state, char *out,
                        size_t cap, kamak_status *result)
{
    bool eof = false;
    for (;;) {
        if (c->len == sizeof c->buf) {
            answer(c->s, 431, "", "Request too large", "The request is too large.");
            conn_close(c);
            return false;
        }
        long n = kamak__sock_recv(c->s, c->buf + c->len, sizeof c->buf - c->len);
        if (n < 0 && kamak__sock_would_block()) {
            break;
        }
        if (n < 0 || (n == 0 && c->len == 0)) {
            conn_close(c);
            return false;
        }
        if (n == 0) {
            eof = true; /* a client that half-closes after its request: parse what came */
            break;
        }
        c->len += (size_t)n;
    }
    static const kamak__http_limits limits = {
        .max_head_bytes = LB_HEAD_MAX, .max_headers = 64, .max_target_bytes = LB_HEAD_MAX};
    kamak__http_request_head h;
    kamak__http_parse r = kamak__http_parse_head(c->buf, c->len, &limits, &h);
    if (r == KAMAK__HTTP_NEED_MORE) {
        if (eof) {
            conn_close(c); /* nothing more can come */
        }
        return false;
    }
    bool done = false;
    if (r == KAMAK__HTTP_ERROR) {
        answer(c->s, h.status, "", "Bad request", h.reason != NULL ? h.reason : "Malformed.");
    } else {
        done = serve(lb, c, &h, state, out, cap, result);
    }
    conn_close(c);
    return done;
}

/*
 * The slot a new connection takes when every slot is busy: the oldest that has
 * sent nothing, else the oldest. Deadlines are set at accept, so the earliest
 * is the oldest.
 */
static lb_conn *victim(kamak_oauth_loopback *lb)
{
    lb_conn *v = NULL;
    for (size_t i = 0; i < LB_MAX_CONNS; i++) {
        lb_conn *c = &lb->conns[i];
        if (v == NULL || (c->len == 0 && v->len != 0) ||
            ((c->len == 0) == (v->len == 0) && c->deadline < v->deadline)) {
            v = c;
        }
    }
    return v;
}

static lb_conn *free_slot(kamak_oauth_loopback *lb)
{
    for (size_t i = 0; i < LB_MAX_CONNS; i++) {
        if (lb->conns[i].s == KAMAK__BAD_SOCK) {
            return &lb->conns[i];
        }
    }
    return NULL;
}

/*
 * Accepts into the free slots. When every slot was busy, replaces one
 * connection instead, and only one per pass, so that a new connection's
 * request is read before more arrivals can push it out. Returns false when
 * accept fails in a way that leaves the connection queued (out of
 * descriptors, say): polling the listener again would only spin.
 */
static bool accept_pending(kamak_oauth_loopback *lb)
{
    bool may_replace = free_slot(lb) == NULL;
    for (;;) {
        lb_conn *c = free_slot(lb);
        if (c == NULL && !may_replace) {
            return true;
        }
        kamak__sock s = kamak__sock_accept(lb->lfd);
        if (s == KAMAK__BAD_SOCK) {
            return kamak__sock_accept_retry();
        }
        if (!kamak__sock_nonblocking(s)) {
            kamak__sock_close(s);
            continue;
        }
        if (c == NULL) {
            c = victim(lb);
            conn_close(c);
            may_replace = false;
        }
        c->s = s;
        c->len = 0;
        c->deadline = kamak__mono_ms() + LB_CONN_TIMEOUT_MS;
    }
}

static bool take_cancel(kamak_oauth_loopback *lb)
{
    if (kamak__atomic_exchange(&lb->cancelled, 0) == 0) {
        return false;
    }
    kamak__wake_drain(lb->wake_r);
    return true;
}

/* ---- Public API ------------------------------------------------------------------------- */

static bool path_valid(const char *p)
{
    size_t n = strlen(p);
    if (n == 0 || n > LB_MAX_PATH || p[0] != '/') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static char *dup_cstr(const kamak_allocator *a, const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = kamak__malloc(a, n);
    if (d != NULL) {
        memcpy(d, s, n);
    }
    return d;
}

static kamak__sock listen_at(uint16_t port, uint16_t *bound)
{
    kamak__sock s = kamak__sock_open(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == KAMAK__BAD_SOCK) {
        return KAMAK__BAD_SOCK;
    }
    int one = 1;
#if defined(_WIN32)
    (void)setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof one);
#else
    if (port != 0) { /* a fixed port may still have connections in TIME_WAIT from the last run */
        (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    }
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    kamak__socklen len = (kamak__socklen)sizeof a;
    if (bind(s, (struct sockaddr *)&a, len) != 0 || listen(s, 16) != 0 ||
        !kamak__sock_nonblocking(s) || getsockname(s, (struct sockaddr *)&a, &len) != 0) {
        kamak__sock_close(s);
        return KAMAK__BAD_SOCK;
    }
    *bound = ntohs(a.sin_port);
    return s;
}

kamak_status kamak_oauth_loopback_create(const kamak_oauth_loopback_options *options,
                                         kamak_oauth_loopback **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    kamak_oauth_loopback_options o = KAMAK_OAUTH_LOOPBACK_OPTIONS_INIT;
    if (options != NULL) {
        if (!KAMAK__OPTS_VALID(options, kamak_oauth_loopback_options)) {
            return KAMAK__OPTS_ERROR(options, kamak_oauth_loopback_options);
        }
        memcpy(&o, options, options->struct_size);
    }
    const char *path = o.path != NULL ? o.path : "/callback";
    if (!path_valid(path)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    const kamak_allocator *a = kamak_allocator_default();
    kamak_oauth_loopback *lb = kamak__calloc(a, 1, sizeof *lb);
    if (lb == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    lb->alloc = a;
    lb->lfd = lb->wake_r = lb->wake_w = KAMAK__BAD_SOCK;
    for (size_t i = 0; i < LB_MAX_CONNS; i++) {
        lb->conns[i].s = KAMAK__BAD_SOCK;
    }
    kamak__atomic_store(&lb->cancelled, 0);
    lb->timeout_ms = o.timeout_ms != 0 ? o.timeout_ms : LB_DEFAULT_TIMEOUT_MS;
    lb->open_url = o.open_url;
    lb->user = o.user;
    kamak_status st = KAMAK_OK;
#if defined(_WIN32)
    WSADATA wsa;
    lb->wsa = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    st = lb->wsa ? KAMAK_OK : KAMAK_ERR_IO;
#endif
    uint16_t port = 0;
    if (st == KAMAK_OK && !kamak__wake_pair(&lb->wake_r, &lb->wake_w)) {
        st = KAMAK_ERR_IO;
    }
    if (st == KAMAK_OK) {
        lb->lfd = listen_at(o.port, &port);
        st = lb->lfd != KAMAK__BAD_SOCK ? KAMAK_OK : KAMAK_ERR_IO;
    }
    if (st == KAMAK_OK) {
        (void)snprintf(lb->host, sizeof lb->host, "127.0.0.1:%u", (unsigned)port);
        lb->path = dup_cstr(a, path);
        size_t n = 7 + strlen(lb->host) + strlen(path) + 1;
        lb->redirect_uri = kamak__malloc(a, n);
        if (lb->path == NULL || lb->redirect_uri == NULL) {
            st = KAMAK_ERR_NO_MEMORY;
        } else {
            (void)snprintf(lb->redirect_uri, n, "http://%s%s", lb->host, path);
        }
    }
    if (st != KAMAK_OK) {
        kamak_oauth_loopback_destroy(lb);
        return st;
    }
    *out = lb;
    return KAMAK_OK;
}

void kamak_oauth_loopback_destroy(kamak_oauth_loopback *lb)
{
    if (lb == NULL) {
        return;
    }
    for (size_t i = 0; i < LB_MAX_CONNS; i++) {
        conn_close(&lb->conns[i]);
    }
    kamak__sock_close(lb->lfd);
    kamak__sock_close(lb->wake_r);
    kamak__sock_close(lb->wake_w);
#if defined(_WIN32)
    if (lb->wsa) {
        WSACleanup();
    }
#endif
    kamak__free(lb->alloc, lb->path);
    kamak__free(lb->alloc, lb->redirect_uri);
    kamak__free(lb->alloc, lb);
}

const char *kamak_oauth_loopback_redirect_uri(const kamak_oauth_loopback *lb)
{
    return lb != NULL ? lb->redirect_uri : NULL;
}

void kamak_oauth_loopback_cancel(kamak_oauth_loopback *lb)
{
    if (lb == NULL) {
        return;
    }
    kamak__atomic_store(&lb->cancelled, 1); /* before the wake-up, which the wait drains */
    kamak__wake_send(lb->wake_w);
}

kamak_status kamak_oauth_loopback_authorize(void *loopback, const char *url,
                                            const char *redirect_uri, char *out, size_t cap)
{
    kamak_oauth_loopback *lb = loopback;
    if (lb == NULL || url == NULL || redirect_uri == NULL || out == NULL || cap == 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    out[0] = '\0';
    kamak_str state;
    if (strcmp(redirect_uri, lb->redirect_uri) != 0 ||
        !query_value(query_of(kamak_str_from_cstr(url)), "state", &state) || state.len == 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (take_cancel(lb)) {
        return KAMAK_ERR_CANCELLED;
    }
    kamak_status st =
        lb->open_url != NULL ? lb->open_url(lb->user, url) : kamak_oauth_open_browser(url);
    if (st != KAMAK_OK) {
        return st;
    }
    uint64_t deadline = kamak__mono_ms() + lb->timeout_ms;
    st = KAMAK_ERR_TIMEOUT;
    bool done = false;
    while (!done) {
        if (take_cancel(lb)) {
            st = KAMAK_ERR_CANCELLED;
            break;
        }
        uint64_t now = kamak__mono_ms();
        if (now >= deadline) {
            break;
        }
        uint64_t wake_at = deadline;
        kamak__pollfd p[2 + LB_MAX_CONNS];
        size_t which[2 + LB_MAX_CONNS];
        size_t n = 0;
        p[n++] = (kamak__pollfd){.fd = lb->wake_r, .events = POLLIN};
        for (size_t i = 0; i < LB_MAX_CONNS; i++) {
            lb_conn *c = &lb->conns[i];
            if (c->s != KAMAK__BAD_SOCK && now >= c->deadline) {
                conn_close(c); /* idle, or a request that never completes */
            }
            if (c->s == KAMAK__BAD_SOCK) {
                continue;
            }
            wake_at = c->deadline < wake_at ? c->deadline : wake_at;
            which[n] = i;
            p[n++] = (kamak__pollfd){.fd = c->s, .events = POLLIN};
        }
        size_t lidx = n;
        p[n++] = (kamak__pollfd){.fd = lb->lfd, .events = POLLIN};
        uint64_t wait = wake_at - now;
        int r = kamak__poll(p, (unsigned)n, wait > INT_MAX ? INT_MAX : (int)wait);
        if (r < 0) {
            if (kamak__sock_would_block()) { /* EINTR */
                continue;
            }
            st = KAMAK_ERR_IO;
            break;
        }
        if ((p[0].revents & POLLIN) != 0) {
            kamak__wake_drain(lb->wake_r); /* a cancellation: seen at the top */
        }
        for (size_t k = 1; k < n && !done; k++) {
            if (k == lidx || p[k].revents == 0) {
                continue;
            }
            done = on_readable(lb, &lb->conns[which[k]], state, out, cap, &st);
        }
        if (!done && (p[lidx].revents & POLLIN) != 0 && !accept_pending(lb)) {
            st = KAMAK_ERR_IO;
            break;
        }
    }
    for (size_t i = 0; i < LB_MAX_CONNS; i++) {
        conn_close(&lb->conns[i]);
    }
    if (st != KAMAK_OK) {
        out[0] = '\0';
    }
    return st;
}

/* ---- The system browser ---------------------------------------------------------------- */

static bool browser_url_valid(const char *url)
{
    size_t n = strnlen(url, LB_MAX_URL + 1);
    if (n > LB_MAX_URL) {
        return false;
    }
    size_t scheme = 0;
    if (n > 8 && kamak__http_ieq((kamak_str){url, 8}, KAMAK_STR("https://"))) {
        scheme = 8;
    } else if (n > 7 && kamak__http_ieq((kamak_str){url, 7}, KAMAK_STR("http://"))) {
        scheme = 7;
    } else {
        return false;
    }
    /*
     * Only the characters RFC 3986 allows in a URI: no space, control, quote,
     * backslash or non-ASCII byte that a launcher or a browser's command line
     * (`"browser" "%1"` on Windows) could split or reinterpret.
     */
    static const char other[] = "-._~:/?#[]@!$&'()*+,;=%";
    for (size_t i = scheme; i < n; i++) {
        char c = url[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  (c != '\0' && strchr(other, c) != NULL);
        if (!ok) {
            return false;
        }
    }
    return true;
}

#if !defined(_WIN32)
/* Whether @p name is an executable file, looked up in PATH as `command -v` does. */
static bool launcher_found(const char *name)
{
    if (strchr(name, '/') != NULL) {
        return access(name, X_OK) == 0;
    }
    const char *path = getenv("PATH");
    path = path != NULL ? path : "/usr/bin:/bin";
    char file[4096];
    size_t nl = strlen(name);
    for (const char *p = path;;) {
        const char *end = strchr(p, ':');
        size_t dl = end != NULL ? (size_t)(end - p) : strlen(p);
        if (dl != 0 && dl + 1 + nl < sizeof file) { /* an empty entry (the current directory)
                                                        is not searched */
            memcpy(file, p, dl);
            file[dl] = '/';
            memcpy(file + dl + 1, name, nl + 1);
            if (access(file, X_OK) == 0) {
                return true;
            }
        }
        if (end == NULL) {
            return false;
        }
        p = end + 1;
    }
}
#endif

kamak_status kamak_oauth_open_browser(const char *url)
{
    if (url == NULL || !browser_url_valid(url)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
#if defined(_WIN32)
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, url, -1, NULL, 0);
    if (wn <= 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    const kamak_allocator *a = kamak_allocator_default();
    wchar_t *w = kamak__malloc(a, (size_t)wn * sizeof *w);
    if (w == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    (void)MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, url, -1, w, wn);
    /* Some protocol handlers use COM; ShellExecute should run with it initialized. */
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    HINSTANCE h = ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
    if (SUCCEEDED(co)) {
        CoUninitialize();
    }
    kamak__free(a, w);
    return (INT_PTR)h > 32 ? KAMAK_OK : KAMAK_ERR_IO;
#else
    /*
     * A shell starts the launcher in the background and exits at once, so the
     * browser, which xdg-open may wait for, is never this process's child to
     * reap. The URL is a positional parameter: the shell does not parse it.
     */
#  if defined(__APPLE__)
    static const char launcher[] = "/usr/bin/open";
#  else
    static const char launcher[] = "xdg-open";
#  endif
    if (!launcher_found(launcher)) {
        return KAMAK_ERR_UNSUPPORTED; /* known before spawning: exit codes are lost when the
                                       application ignores SIGCHLD */
    }
    static const char script[] = "command -v \"$0\" >/dev/null 2>&1 || exit 127; "
                                 "\"$0\" \"$1\" </dev/null >/dev/null 2>&1 &";
    const char *args[] = {"sh", "-c", script, launcher, url, NULL};
    const char *const *ap = args;
    char *const *argv = NULL;
    memcpy((void *)&argv, (const void *)&ap, sizeof argv); /* posix_spawn does not write it */
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        return KAMAK_ERR_NO_MEMORY;
    }
    sigset_t def;
    sigset_t none;
    sigemptyset(&def);
    sigaddset(&def, SIGPIPE);
    sigemptyset(&none);
    int e = posix_spawnattr_setsigdefault(&attr, &def);
    e = e != 0 ? e : posix_spawnattr_setsigmask(&attr, &none);
    e = e != 0 ? e
               : posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    pid_t pid = 0;
    e = e != 0 ? e : posix_spawn(&pid, "/bin/sh", NULL, &attr, argv, LB_ENVIRON);
    posix_spawnattr_destroy(&attr);
    if (e != 0) {
        return KAMAK_ERR_IO;
    }
    int status = 0;
    pid_t w;
    do {
        w = waitpid(pid, &status, 0);
    } while (w < 0 && errno == EINTR);
    if (w < 0) {
        return errno == ECHILD ? KAMAK_OK : KAMAK_ERR_IO; /* SIGCHLD ignored: reaped already */
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return KAMAK_OK;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 127 ? KAMAK_ERR_UNSUPPORTED : KAMAK_ERR_IO;
#endif
}
