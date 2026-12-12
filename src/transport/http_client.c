/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Streamable HTTP client transport on libcurl's multi interface. Responses
 * are collected in libcurl callbacks and delivered to the engine from poll,
 * outside any libcurl callback, so the engine and the application may start
 * and cancel requests freely while handling them.
 *
 * Legacy-era sessions (2025-11-25 and earlier), once the engine reports one:
 * the `Mcp-Session-Id` of the initialize response goes on every later request
 * and a DELETE ends the session on destroy; a GET stream carries the server's
 * own messages and is reopened when it ends, with `Last-Event-ID` once it had
 * an event with an id (waiting longer after each failure; never after a 405,
 * and after a 404 only for a new session; after another 4xx, which refuses the
 * resumption, without the id); a response stream that breaks before its
 * response is resumed with a GET and `Last-Event-ID`, after the server's
 * `retry` delay.
 *
 * HTTP+SSE (2024-11-05) servers: when the initialize POST is refused with a
 * 4xx, a GET of the URL is tried. If it opens an event stream whose first event
 * is `endpoint`, the server speaks the old transport: every POST goes to the
 * endpoint it names (same origin only) and the answers arrive on that stream,
 * matched to their requests by JSON-RPC id. The stream is the session: when it
 * ends, the requests awaiting an answer fail, and later ones report a 404 so
 * that the engine initializes a new session over a new stream.
 */
#include "kamak/http_client.h"

#if !KAMAK_HAS_HTTP_CLIENT

kamak_status kamak_http_client_transport_create(const kamak_http_client_options *options,
                                                kamak_client_transport *out)
{
    (void)options;
    (void)out;
    return KAMAK_ERR_UNSUPPORTED;
}

#else

#  include <curl/curl.h>
#  include <limits.h>
#  include <string.h>

#  include "buf.h"
#  include "crypto.h"
#  include "deprecation.h"
#  include "internal.h"
#  include "oauth_internal.h"
#  include "platform.h"
#  include "sse.h"

#  define HC_DEFAULT_RETRY_MS 1000       /* reconnection delay without a `retry` field */
#  define HC_MAX_RESUMES 16              /* resumptions of one exchange */
#  define HC_MAX_LISTEN_BACKOFF_MS 30000 /* longest wait before reopening a failed GET stream */
#  define HC_DELETE_TIMEOUT_MS 2000L     /* ending the session on destroy */
#  define HC_MAX_AUTH 3                  /* authorizations for one request */
#  define HC_MAX_CHALLENGE 8192          /* WWW-Authenticate values kept */
#  define HC_MAX_ENDPOINT 4096           /* the URL of an HTTP+SSE `endpoint` event */

typedef struct hc_event {
    uint64_t exchange;
    bool end;
    bool resume;      /* end of a resumable stream: data is the last event ID */
    bool from_resume; /* a message of a resumed stream */
    int64_t retry_ms;
    unsigned resumes;
    kamak_status status;
    int http_status;
    char *data;
    size_t len;
    struct hc_event *next;
} hc_event;

typedef struct hc hc;

typedef enum hx_kind {
    HX_POST,   /* a message */
    HX_RESUME, /* GET resuming the response stream of an exchange */
    HX_LISTEN, /* GET stream for the server's own messages (legacy session) */
    HX_SSE     /* GET stream of the HTTP+SSE transport: the session and every answer */
} hx_kind;

typedef struct hx {
    hc *t;
    hx_kind kind;
    uint64_t exchange; /* 0: a notification, a response or the GET stream */
    bool initialize;   /* adopts the Mcp-Session-Id of its response */
    bool sent_session; /* carried Mcp-Session-Id */
    char sid[256];     /* Mcp-Session-Id of the response */
    size_t sid_len;
    uint64_t start_at; /* not started yet: start then (monotonic ms) */
    unsigned resumes;
    bool delivered;    /* a message arrived on it */
    bool sent_last_id; /* a GET with Last-Event-ID */
    CURL *easy;
    struct curl_slist *headers;
    struct curl_slist *sent; /* headers plus Authorization, as sent; NULL: headers */
    char *body;
    bool head_done;
    bool sse;
    bool json;
    kamak__buf buf; /* JSON body */
    kamak__sse parser;
    kamak_status err; /* why the transfer was aborted */
    /* Authorization (t->o.oauth). */
    kamak__buf challenge; /* WWW-Authenticate values of the response */
    uint64_t auth_gen;    /* the token generation sent (0: none) */
    unsigned auth_attempts;
    int auth_http;   /* the refusal awaiting authorization: 401 or 403 */
    bool await_auth; /* refused: authorize, then start again */
    /* HTTP+SSE. */
    bool await_endpoint; /* a POST held until the stream names its endpoint */
    uint64_t sse_gen;    /* the stream it was sent on */
    struct hx *next;
} hx;

struct hc {
    const kamak_allocator *alloc;
    kamak_client *client;
    CURLM *multi;
    char *url;
    char *ca_file;            /* copy of the option; NULL: libcurl's default */
    struct curl_slist *extra; /* "Name: value" lines from the options */
    kamak_http_client_options o;
    size_t max;
    hx *xs;
    hc_event *head;
    hc_event *tail;
    kamak_status failed; /* a queued event could not be allocated */
    /* Legacy session. */
    char *session_id;      /* NULL: none */
    char *version;         /* protocol version of the session; NULL: modern era */
    bool listen_off;       /* the server does not offer the GET stream (405) */
    unsigned listen_fails; /* GET streams that failed since the last one that opened */
    /* HTTP+SSE (2024-11-05). */
    bool sse;           /* the server spoke HTTP+SSE: POSTs go to the endpoint */
    bool sse_reported;  /* the deprecation was reported */
    char *endpoint;     /* the POST URL the current stream named; NULL: none (yet) */
    uint64_t sse_gen;   /* the current stream (counts streams) */
    int fallback_http;  /* the status that refused the initialize POST */
    uint64_t *awaiting; /* exchanges POSTed on the current stream, answered on it */
    size_t awaiting_len;
    size_t awaiting_cap;
};

/* ---- Events --------------------------------------------------------------- */

static hc_event *queue(hc *t, uint64_t exchange, bool end, kamak_status st, int http,
                       kamak_str data)
{
    hc_event *e = kamak__calloc(t->alloc, 1, sizeof *e);
    char *copy = data.len != 0 ? kamak__malloc(t->alloc, data.len) : NULL;
    if (e == NULL || (data.len != 0 && copy == NULL)) {
        kamak__free(t->alloc, e);
        kamak__free(t->alloc, copy);
        t->failed = KAMAK_ERR_NO_MEMORY;
        return NULL;
    }
    if (copy != NULL) {
        memcpy(copy, data.ptr, data.len);
    }
    e->exchange = exchange;
    e->end = end;
    e->status = st;
    e->http_status = http;
    e->data = copy;
    e->len = data.len;
    if (t->tail != NULL) {
        t->tail->next = e;
    } else {
        t->head = e;
    }
    t->tail = e;
    return e;
}

/* ---- libcurl callbacks ------------------------------------------------------ */

static bool starts_with_ci(const char *s, size_t n, const char *prefix)
{
    size_t pl = strlen(prefix);
    if (n < pl) {
        return false;
    }
    for (size_t i = 0; i < pl; i++) {
        char a = s[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (a != prefix[i]) {
            return false;
        }
    }
    return true;
}

static void adopt_session(hc *t, kamak_str id)
{
    char *copy = kamak__malloc(t->alloc, id.len + 1);
    if (copy == NULL) {
        t->failed = KAMAK_ERR_NO_MEMORY;
        return;
    }
    memcpy(copy, id.ptr, id.len);
    copy[id.len] = '\0';
    kamak__free(t->alloc, t->session_id);
    t->session_id = copy;
}

static size_t on_header(char *data, size_t size, size_t n, void *user)
{
    hx *x = user;
    size_t len = size * n;
    if (len == 2 && data[0] == '\r' && data[1] == '\n') {
        long code = 0;
        curl_easy_getinfo(x->easy, CURLINFO_RESPONSE_CODE, &code);
        if (code >= 200) {
            x->head_done = true; /* the final header block (not 1xx) */
        }
        if (code >= 200 && code < 300 && x->initialize && x->sid_len != 0 && !x->t->sse) {
            adopt_session(x->t, (kamak_str){x->sid, x->sid_len});
        }
        return len;
    }
    if (starts_with_ci(data, len, "mcp-session-id:")) {
        const char *v = data + 15;
        size_t vl = len - 15;
        while (vl != 0 && (*v == ' ' || *v == '\t')) {
            v++;
            vl--;
        }
        while (vl != 0 && (v[vl - 1] == '\r' || v[vl - 1] == '\n' || v[vl - 1] == ' ')) {
            vl--;
        }
        x->sid_len = 0;
        bool visible = vl != 0 && vl < sizeof x->sid;
        for (size_t i = 0; visible && i < vl; i++) {
            visible = v[i] >= 0x21 && v[i] <= 0x7e; /* visible ASCII only */
        }
        if (visible) {
            memcpy(x->sid, v, vl);
            x->sid_len = vl;
        }
        return len;
    }
    if (starts_with_ci(data, len, "www-authenticate:")) {
        const char *v = data + 17;
        size_t vl = len - 17;
        while (vl != 0 && (*v == ' ' || *v == '\t')) {
            v++;
            vl--;
        }
        while (vl != 0 && (v[vl - 1] == '\r' || v[vl - 1] == '\n' || v[vl - 1] == ' ')) {
            vl--;
        }
        if (vl != 0 && x->challenge.len + vl + 2 <= HC_MAX_CHALLENGE) {
            if (x->challenge.len != 0) {
                (void)kamak__buf_append(&x->challenge, ", ", 2); /* best effort */
            }
            (void)kamak__buf_append(&x->challenge, v, vl);
        }
        return len;
    }
    if (starts_with_ci(data, len, "content-type:")) {
        const char *v = data + 13;
        size_t vl = len - 13;
        while (vl != 0 && (*v == ' ' || *v == '\t')) {
            v++;
            vl--;
        }
        x->sse = starts_with_ci(v, vl, "text/event-stream");
        x->json = starts_with_ci(v, vl, "application/json");
    } else if (len > 5 && memcmp(data, "HTTP/", 5) == 0) {
        x->sse = false; /* a new header block starts */
        x->json = false;
        kamak__buf_clear(&x->challenge);
    }
    return len;
}

static char lower_ascii(char c)
{
    if (c >= 'A' && c <= 'Z') {
        c = (char)(c - 'A' + 'a');
    }
    return c;
}

static bool eq_ci(const char *a, const char *b)
{
    for (;; a++, b++) {
        char ca = lower_ascii(*a);
        char cb = lower_ascii(*b);
        if (ca != cb) {
            return false;
        }
        if (ca == '\0') {
            return true;
        }
    }
}

/* Both URLs have the part, equal, or neither has it. */
static bool same_part(CURLU *a, CURLU *b, CURLUPart part, unsigned flags, bool nocase)
{
    char *pa = NULL;
    char *pb = NULL;
    bool ha = curl_url_get(a, part, &pa, flags) == CURLUE_OK;
    bool hb = curl_url_get(b, part, &pb, flags) == CURLUE_OK;
    bool same = ha == hb && (!ha || (nocase ? eq_ci(pa, pb) : strcmp(pa, pb) == 0));
    curl_free(pa);
    curl_free(pb);
    return same;
}

/*
 * The POST URL of an `endpoint` event: @p ref resolved against the stream's
 * URL. NULL unless it has the same scheme, host, port and credentials, so that
 * a server cannot send the client's messages, or its token, elsewhere.
 */
static char *resolve_endpoint(hc *t, kamak_str ref)
{
    if (ref.len == 0 || ref.len > HC_MAX_ENDPOINT) {
        return NULL;
    }
    for (size_t i = 0; i < ref.len; i++) {
        unsigned char ch = (unsigned char)ref.ptr[i];
        if (ch <= 0x20 || ch >= 0x7f) {
            return NULL; /* a URI reference is printable ASCII */
        }
    }
    char *in = kamak__malloc(t->alloc, ref.len + 1);
    CURLU *base = curl_url();
    CURLU *u = curl_url();
    char *out = NULL;
    bool ok = in != NULL && base != NULL && u != NULL;
    if (ok) {
        memcpy(in, ref.ptr, ref.len);
        in[ref.len] = '\0';
        ok = curl_url_set(base, CURLUPART_URL, t->url, 0) == CURLUE_OK &&
             curl_url_set(u, CURLUPART_URL, t->url, 0) == CURLUE_OK &&
             curl_url_set(u, CURLUPART_URL, in, 0) == CURLUE_OK; /* relative to the base */
    }
    ok = ok && same_part(base, u, CURLUPART_SCHEME, 0, true) &&
         same_part(base, u, CURLUPART_HOST, 0, true) &&
         same_part(base, u, CURLUPART_PORT, CURLU_DEFAULT_PORT, false) &&
         same_part(base, u, CURLUPART_USER, 0, false) &&
         same_part(base, u, CURLUPART_PASSWORD, 0, false) &&
         curl_url_set(u, CURLUPART_FRAGMENT, NULL, 0) == CURLUE_OK &&
         curl_url_get(u, CURLUPART_URL, &out, 0) == CURLUE_OK;
    char *copy = NULL;
    if (ok) {
        size_t n = strlen(out);
        copy = kamak__malloc(t->alloc, n + 1);
        if (copy != NULL) {
            memcpy(copy, out, n + 1);
        }
    }
    curl_free(out);
    curl_url_cleanup(u);
    curl_url_cleanup(base);
    kamak__free(t->alloc, in);
    return copy;
}

/* An event of the HTTP+SSE stream: first `endpoint`, then the server's messages. */
static kamak_status on_sse_event(hx *x, kamak_str event, kamak_str data)
{
    hc *t = x->t;
    if (t->endpoint == NULL) {
        if (!kamak_str_eq(event, KAMAK_STR("endpoint"))) {
            return KAMAK_ERR_PROTOCOL; /* not an HTTP+SSE server */
        }
        t->endpoint = resolve_endpoint(t, data);
        if (t->endpoint == NULL) {
            return KAMAK_ERR_PROTOCOL;
        }
        t->sse = true; /* poll starts the held POSTs: no libcurl calls in a callback */
        return KAMAK_OK;
    }
    if (kamak_str_eq(event, KAMAK_STR("message")) && data.len != 0) {
        queue(t, 0, false, KAMAK_OK, 0, data); /* matched to its request by id */
        x->delivered = true;
    }
    return t->failed;
}

static kamak_status on_event(void *user, kamak_str event, kamak_str data)
{
    hx *x = user;
    if (x->kind == HX_SSE) {
        return on_sse_event(x, event, data);
    }
    if (kamak_str_eq(event, KAMAK_STR("message")) && data.len != 0 &&
        (x->exchange != 0 || x->kind == HX_LISTEN)) {
        hc_event *e = queue(x->t, x->exchange, false, KAMAK_OK, 0, data);
        if (e != NULL) {
            e->from_resume = x->kind == HX_RESUME;
        }
        x->delivered = true;
    }
    return x->t->failed;
}

static size_t on_write(char *data, size_t size, size_t n, void *user)
{
    hx *x = user;
    size_t len = size * n;
    kamak_status st;
    if (x->sse) {
        st = kamak__sse_feed(&x->parser, data, len, on_event, x);
    } else {
        st = kamak__buf_append(&x->buf, data, len); /* JSON or an error body */
    }
    if (st != KAMAK_OK) {
        x->err = st;
        return 0; /* aborts the transfer: CURLE_WRITE_ERROR */
    }
    return len;
}

/* ---- Exchanges ---------------------------------------------------------------- */

/* Frees a header list that may carry a token. */
static void free_wiped(struct curl_slist *list)
{
    for (struct curl_slist *l = list; l != NULL; l = l->next) {
        kamak__wipe(l->data, strlen(l->data));
    }
    curl_slist_free_all(list);
}

static void hx_free(hc *t, hx *x)
{
    if (x->easy != NULL) {
        curl_multi_remove_handle(t->multi, x->easy);
        curl_easy_cleanup(x->easy);
    }
    curl_slist_free_all(x->headers);
    free_wiped(x->sent);
    kamak__free(t->alloc, x->body);
    kamak__buf_dispose(&x->buf);
    kamak__buf_dispose(&x->challenge);
    kamak__sse_dispose(&x->parser);
    kamak__free(t->alloc, x);
}

static void unlink_hx(hc *t, hx *x)
{
    for (hx **pp = &t->xs; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == x) {
            *pp = x->next;
            return;
        }
    }
}

static hx *hx_new(hc *t, hx_kind kind, uint64_t exchange)
{
    hx *x = kamak__calloc(t->alloc, 1, sizeof *x);
    if (x == NULL) {
        return NULL;
    }
    x->t = t;
    x->kind = kind;
    x->exchange = exchange;
    kamak__buf_init(&x->buf, t->alloc, t->max);
    kamak__buf_init(&x->challenge, t->alloc, HC_MAX_CHALLENGE);
    kamak__sse_init(&x->parser, t->alloc, t->max);
    return x;
}

static kamak_status add_header(hc *t, struct curl_slist **list, kamak_str name, kamak_str value)
{
    for (size_t i = 0; i < name.len; i++) {
        if (name.ptr[i] == ':' || (unsigned char)name.ptr[i] <= 0x20) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
    }
    for (size_t i = 0; i < value.len; i++) {
        unsigned char c = (unsigned char)value.ptr[i];
        if (c == '\r' || c == '\n' || c == '\0') {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
    }
    if (name.len == 0 || name.len > SIZE_MAX / 2 || value.len > SIZE_MAX / 2) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    /* libcurl drops "Name:" (an empty value); "Name;" sends the header with no value. */
    size_t n = value.len != 0 ? name.len + 2 + value.len : name.len + 1;
    char *line = kamak__malloc(t->alloc, n + 1);
    if (line == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(line, name.ptr, name.len);
    if (value.len != 0) {
        memcpy(line + name.len, ": ", 2);
        memcpy(line + name.len + 2, value.ptr, value.len);
    } else {
        line[name.len] = ';';
    }
    line[n] = '\0';
    struct curl_slist *l = curl_slist_append(*list, line); /* copies */
    kamak__free(t->alloc, line);
    if (l == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    *list = l;
    return KAMAK_OK;
}

static kamak_status add_raw(struct curl_slist **list, const char *line)
{
    struct curl_slist *l = curl_slist_append(*list, line);
    if (l == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    *list = l;
    return KAMAK_OK;
}

/* The option headers, then Mcp-Session-Id (unless @p fresh). */
static kamak_status add_common(hc *t, hx *x, bool fresh)
{
    kamak_status st = KAMAK_OK;
    for (struct curl_slist *l = t->extra; st == KAMAK_OK && l != NULL; l = l->next) {
        st = add_raw(&x->headers, l->data);
    }
    if (st == KAMAK_OK && !fresh && t->session_id != NULL) {
        st = add_header(t, &x->headers, KAMAK_STR("Mcp-Session-Id"),
                        kamak_str_from_cstr(t->session_id));
        x->sent_session = true;
    }
    return st;
}

static kamak_status setup_easy(hc *t, hx *x, const char *custom)
{
    CURL *e = x->easy;
    CURLcode r = CURLE_OK;
#  define SET(opt, val)                                                                            \
      do {                                                                                         \
          if (r == CURLE_OK) {                                                                     \
              r = curl_easy_setopt(e, opt, val);                                                   \
          }                                                                                        \
      } while (0)
    /* HTTP+SSE: messages go to the endpoint of the stream. */
    bool to_endpoint = x->kind == HX_POST && x->body != NULL && t->endpoint != NULL;
    SET(CURLOPT_URL, to_endpoint ? t->endpoint : t->url);
    SET(CURLOPT_NOSIGNAL, 1L);
    if (x->body != NULL) {
        SET(CURLOPT_POST, 1L);
        SET(CURLOPT_POSTFIELDS, x->body);
        SET(CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(x->body));
    } else {
        SET(CURLOPT_HTTPGET, 1L);
    }
    if (custom != NULL) {
        SET(CURLOPT_CUSTOMREQUEST, custom);
    }
    SET(CURLOPT_HTTPHEADER, x->sent != NULL ? x->sent : x->headers);
    SET(CURLOPT_HEADERFUNCTION, on_header);
    SET(CURLOPT_HEADERDATA, x);
    SET(CURLOPT_WRITEFUNCTION, on_write);
    SET(CURLOPT_WRITEDATA, x);
    SET(CURLOPT_FOLLOWLOCATION, 0L);
    SET(CURLOPT_TCP_KEEPALIVE, 1L);
    /* long is 32 bits on Windows: clamp rather than pass a negative value. */
    uint32_t connect_ms = t->o.connect_timeout_ms != 0 ? t->o.connect_timeout_ms : 10000u;
    SET(CURLOPT_CONNECTTIMEOUT_MS, connect_ms > INT32_MAX ? (long)INT32_MAX : (long)connect_ms);
    SET(CURLOPT_USERAGENT, "libkamak/" KAMAK_VERSION_STRING);
#  if LIBCURL_VERSION_NUM >= 0x075500 /* 7.85.0 */
    SET(CURLOPT_PROTOCOLS_STR, "http,https");
#  else
    SET(CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#  endif
    if (t->ca_file != NULL) {
        SET(CURLOPT_CAINFO, t->ca_file);
    }
#  undef SET
    if (r != CURLE_OK) {
        return r == CURLE_OUT_OF_MEMORY ? KAMAK_ERR_NO_MEMORY : KAMAK_ERR_UNSUPPORTED;
    }
    if (t->o.configure != NULL) {
        t->o.configure(t->o.user, e);
    }
    return KAMAK_OK;
}

/* x->sent: x->headers plus the access token held, if any. */
static kamak_status auth_headers(hc *t, hx *x)
{
    free_wiped(x->sent);
    x->sent = NULL;
    x->auth_gen = 0;
    if (t->o.oauth == NULL) {
        return KAMAK_OK;
    }
    const char *token = kamak__oauth_token(t->o.oauth, t->url, &x->auth_gen);
    if (token == NULL) {
        return KAMAK_OK;
    }
    kamak_status st = KAMAK_OK;
    for (struct curl_slist *l = x->headers; st == KAMAK_OK && l != NULL; l = l->next) {
        st = add_raw(&x->sent, l->data);
    }
    size_t tl = strlen(token);
    size_t ll = 0;
    if (st == KAMAK_OK && kamak__add_overflow(tl, 22, &ll)) {
        st = KAMAK_ERR_NO_MEMORY;
    }
    char *line = st == KAMAK_OK ? kamak__malloc_str(t->alloc, ll) : NULL;
    if (line != NULL) {
        memcpy(line, "Authorization: Bearer ", 22);
        memcpy(line + 22, token, tl);
        line[22 + tl] = '\0';
        st = add_raw(&x->sent, line);
        kamak__wipe(line, tl + 22);
        kamak__free(t->alloc, line);
    } else if (st == KAMAK_OK) {
        st = KAMAK_ERR_NO_MEMORY;
    }
    return st;
}

/* Starts the transfer: x is on t->xs either way; on failure it is freed. */
static kamak_status hx_start(hc *t, hx *x)
{
    x->start_at = 0;
    x->easy = curl_easy_init();
    kamak_status st = x->easy != NULL ? auth_headers(t, x) : KAMAK_ERR_NO_MEMORY;
    if (st == KAMAK_OK) {
        st = setup_easy(t, x, NULL);
    }
    if (st == KAMAK_OK && curl_multi_add_handle(t->multi, x->easy) != CURLM_OK) {
        st = KAMAK_ERR_IO;
    }
    if (st != KAMAK_OK) {
        if (x->easy != NULL) {
            curl_easy_cleanup(x->easy);
            x->easy = NULL;
        }
        unlink_hx(t, x);
        hx_free(t, x);
    }
    return st;
}

/*
 * A GET stream: the session's (exchange 0, HX_LISTEN) or the resumption of an
 * exchange's response stream after its event @p last_id. Starts after @p delay_ms.
 */
static kamak_status open_get(hc *t, hx_kind kind, uint64_t exchange, kamak_str last_id,
                             uint64_t delay_ms, unsigned resumes)
{
    hx *x = hx_new(t, kind, exchange);
    if (x == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    x->resumes = resumes;
    if (last_id.len != 0 && last_id.len < sizeof x->parser.id_buf) {
        /* A stream without ids keeps the position it resumed from. */
        memcpy(x->parser.id_buf, last_id.ptr, last_id.len);
        x->parser.id_buf_len = last_id.len;
        memcpy(x->parser.last_id, last_id.ptr, last_id.len);
        x->parser.last_id_len = last_id.len;
    }
    kamak_status st =
        add_header(t, &x->headers, KAMAK_STR("Accept"), KAMAK_STR("text/event-stream"));
    if (st == KAMAK_OK && t->version != NULL) {
        st = add_header(t, &x->headers, KAMAK_STR("MCP-Protocol-Version"),
                        kamak_str_from_cstr(t->version));
    }
    if (st == KAMAK_OK && last_id.len != 0) {
        st = add_header(t, &x->headers, KAMAK_STR("Last-Event-ID"), last_id);
        x->sent_last_id = true;
    }
    if (st == KAMAK_OK) {
        st = add_common(t, x, false);
    }
    if (st != KAMAK_OK) {
        hx_free(t, x);
        return st;
    }
    x->next = t->xs;
    t->xs = x;
    if (delay_ms != 0) {
        x->start_at = kamak__os_mono_ms() + delay_ms;
        if (x->start_at == 0) {
            x->start_at = 1;
        }
        return KAMAK_OK;
    }
    return hx_start(t, x);
}

static hx *find_kind(hc *t, hx_kind kind)
{
    for (hx *x = t->xs; x != NULL; x = x->next) {
        if (x->kind == kind) {
            return x;
        }
    }
    return NULL;
}

static hx *find_listen(hc *t)
{
    return find_kind(t, HX_LISTEN);
}

static uint64_t retry_of(const hx *x)
{
    return x->parser.retry_ms >= 0 ? (uint64_t)x->parser.retry_ms : HC_DEFAULT_RETRY_MS;
}

/* A JSON-RPC response with a request id (not null): an answer, not a transport error. */
static bool answers_request(kamak_str body)
{
    kamak_json_doc *doc = NULL;
    if (body.len == 0 || kamak_json_parse(body.ptr, body.len, NULL, NULL, &doc, NULL) != KAMAK_OK) {
        return false;
    }
    const kamak_json *root = kamak_json_doc_root(doc);
    kamak_json_type id = kamak_json_type_of(kamak_json_obj_get(root, KAMAK_STR("id")));
    bool yes = (id == KAMAK_JSON_STRING || id == KAMAK_JSON_NUMBER) &&
               (kamak_json_obj_get(root, KAMAK_STR("result")) != NULL ||
                kamak_json_obj_get(root, KAMAK_STR("error")) != NULL);
    kamak_json_doc_free(doc);
    return yes;
}

/* Drops the transfer of a POST, which is kept to be started again. */
static void reset_transfer(hc *t, hx *x)
{
    curl_multi_remove_handle(t->multi, x->easy);
    curl_easy_cleanup(x->easy);
    x->easy = NULL;
    kamak__buf_clear(&x->buf);
    kamak__sse_dispose(&x->parser);
    kamak__sse_init(&x->parser, t->alloc, t->max);
    x->head_done = false;
    x->sse = false;
    x->json = false;
    x->err = KAMAK_OK;
    x->sid_len = 0;
    x->delivered = false;
}

/* A POST the server refused: kept, without its transfer, until poll authorizes. */
static void park(hc *t, hx *x, int http)
{
    reset_transfer(t, x);
    x->auth_http = http;
    x->await_auth = true;
}

/* ---- HTTP+SSE ----------------------------------------------------------------- */

/* A refusal of the initialize POST that may come from an HTTP+SSE server. */
static bool fallback_status(int http)
{
    return http >= 400 && http < 500 && http != 401 && http != 403 && http != 407 && http != 429;
}

/* Opens a new HTTP+SSE stream; the POSTs held until it names its endpoint wait for it. */
static kamak_status open_sse(hc *t)
{
    kamak__free(t->alloc, t->endpoint);
    t->endpoint = NULL;
    t->sse_gen++;
    return open_get(t, HX_SSE, 0, (kamak_str){NULL, 0}, 0, 0);
}

/* The exchange waits for its answer on the current stream. */
static void await_answer(hc *t, uint64_t exchange)
{
    if (t->awaiting_len == t->awaiting_cap) {
        size_t keep = 0; /* drop the answered ones first */
        for (size_t i = 0; i < t->awaiting_len; i++) {
            if (kamak_client_exchange_pending(t->client, t->awaiting[i])) {
                t->awaiting[keep++] = t->awaiting[i];
            }
        }
        t->awaiting_len = keep;
    }
    if (t->awaiting_len == t->awaiting_cap) {
        size_t cap = t->awaiting_cap != 0 ? t->awaiting_cap * 2 : 8;
        uint64_t *a = cap <= SIZE_MAX / sizeof *a ? kamak__malloc(t->alloc, cap * sizeof *a) : NULL;
        if (a == NULL) {
            queue(t, exchange, true, KAMAK_ERR_NO_MEMORY, 0, (kamak_str){NULL, 0});
            return;
        }
        if (t->awaiting_len != 0) {
            memcpy(a, t->awaiting, t->awaiting_len * sizeof *a);
        }
        kamak__free(t->alloc, t->awaiting);
        t->awaiting = a;
        t->awaiting_cap = cap;
    }
    t->awaiting[t->awaiting_len++] = exchange;
}

/*
 * The HTTP+SSE stream is gone (or replaced): the exchanges awaiting an answer
 * on it, and the POSTs held for its endpoint, end with @p st and @p http.
 */
static void sse_lost(hc *t, kamak_status st, int http)
{
    kamak__free(t->alloc, t->endpoint);
    t->endpoint = NULL;
    for (size_t i = 0; i < t->awaiting_len; i++) {
        queue(t, t->awaiting[i], true, KAMAK_ERR_IO, 0, (kamak_str){NULL, 0});
    }
    t->awaiting_len = 0;
    hx **pp = &t->xs;
    while (*pp != NULL) {
        hx *x = *pp;
        if (x->kind == HX_SSE || x->await_endpoint) {
            *pp = x->next;
            if (x->await_endpoint && x->exchange != 0) {
                queue(t, x->exchange, true, st, http, (kamak_str){NULL, 0});
            }
            hx_free(t, x);
        } else {
            pp = &x->next;
        }
    }
}

/* Starts the POSTs held for the endpoint, once the stream has named it. */
static void start_held(hc *t)
{
    if (t->endpoint == NULL) {
        return;
    }
    if (!t->sse_reported && t->client != NULL) {
        t->sse_reported = true;
        kamak__client_deprecated(t->client, KAMAK_DEPRECATION_HTTP_SSE,
                                 "the server uses the HTTP+SSE transport of 2024-11-05: "
                                 "it should move to Streamable HTTP");
    }
    for (hx *x = t->xs; x != NULL;) {
        if (!x->await_endpoint) {
            x = x->next;
            continue;
        }
        x->await_endpoint = false;
        x->sse_gen = t->sse_gen;
        uint64_t exchange = x->exchange;
        if (hx_start(t, x) != KAMAK_OK && exchange != 0) { /* on failure x is freed */
            queue(t, exchange, true, KAMAK_ERR_IO, 0, (kamak_str){NULL, 0});
        }
        x = t->xs; /* the list may have changed */
    }
}

/* The transfer finished: queue its message (JSON body) and its end. */
static void finalize(hc *t, hx *x, CURLcode res)
{
    long code = 0;
    curl_easy_getinfo(x->easy, CURLINFO_RESPONSE_CODE, &code);
    int http = code > 0 && code < 1000 ? (int)code : 0;
    kamak_status st = KAMAK_OK;
    /* 401, or 403 with a Bearer challenge: authorize and send it again. */
    if (res == CURLE_OK && x->kind == HX_POST && t->o.oauth != NULL &&
        x->auth_attempts < HC_MAX_AUTH && (http == 401 || (http == 403 && x->challenge.len != 0))) {
        park(t, x, http);
        return;
    }
    bool answers = x->json && answers_request((kamak_str){x->buf.data, x->buf.len});
    if (x->kind == HX_SSE) {
        /* The stream ended. Before naming an endpoint: no HTTP+SSE server, and the
           initialize POST fails with the status that refused it. */
        bool refused_get = http == 401 || http == 403;
        kamak_status why = x->err == KAMAK_ERR_NO_MEMORY ? KAMAK_ERR_NO_MEMORY
                           : refused_get                 ? KAMAK_ERR_UNAUTHORIZED
                                                         : KAMAK_ERR_IO;
        sse_lost(t, why, t->sse || refused_get ? http : t->fallback_http); /* frees x */
        return;
    }
    if (x->sse_gen != 0 && res == CURLE_OK && http >= 200 && http < 300) {
        /* Accepted by the HTTP+SSE endpoint: the answer comes on the stream, if it still runs. */
        if (x->exchange != 0 && x->sse_gen == t->sse_gen && t->endpoint != NULL) {
            await_answer(t, x->exchange);
        } else if (x->exchange != 0) {
            queue(t, x->exchange, true, KAMAK_ERR_IO, 0, (kamak_str){NULL, 0});
        }
        unlink_hx(t, x);
        hx_free(t, x);
        return;
    }
    if (res == CURLE_OK && x->kind == HX_POST && x->initialize && !t->sse &&
        fallback_status(http) && !answers && find_kind(t, HX_SSE) == NULL) {
        /* Perhaps an HTTP+SSE server: hold the initialize until a GET names its endpoint. */
        t->fallback_http = http;
        if (open_sse(t) == KAMAK_OK) {
            reset_transfer(t, x);
            x->await_endpoint = true;
            return;
        }
    }
    bool refused = (http == 401 || http == 403) && !answers;
    /* 404 for the session: expired, unless the body answers this request (a JSON-RPC error).
       The session's GET stream keeps the id: the next request then gets the 404 too, and
       the engine starts a new session for it. */
    bool expired = http == 404 && x->sent_session && t->session_id != NULL && !answers;
    if (expired && x->kind != HX_LISTEN) {
        kamak__free(t->alloc, t->session_id);
        t->session_id = NULL;
    }
    bool ok_stream = x->sse && x->head_done && http >= 200 && http < 300;
    if (res != CURLE_OK) {
        st = x->err != KAMAK_OK                  ? x->err
             : res == CURLE_OPERATION_TIMEDOUT   ? KAMAK_ERR_TIMEOUT
             : res == CURLE_UNSUPPORTED_PROTOCOL ? KAMAK_ERR_UNSUPPORTED
             : res == CURLE_OUT_OF_MEMORY        ? KAMAK_ERR_NO_MEMORY
                                                 : KAMAK_ERR_IO;
    } else if (refused) {
        st = KAMAK_ERR_UNAUTHORIZED; /* the body is no JSON-RPC message */
    } else if (!expired && x->json && x->buf.len != 0 && x->exchange != 0) {
        queue(t, x->exchange, false, KAMAK_OK, 0, (kamak_str){x->buf.data, x->buf.len});
    } else if (expired || (!x->sse && http != 202)) {
        /* Expired: the engine starts a new session and sends the request again.
           Otherwise neither JSON-RPC nor a stream: e.g. a proxy error page. */
        st = KAMAK_ERR_IO;
    }
    if (x->kind == HX_LISTEN) {
        /* The session's stream: reconnect once it ends. The server does not offer one
           (405), or the session or endpoint is gone (404): stop; a new session opens it
           again. Any other failure: try again, waiting longer each time. */
        bool gone = res == CURLE_OK && (http == 404 || http == 405);
        if (res == CURLE_OK && http == 405) {
            t->listen_off = true;
        }
        uint64_t delay = retry_of(x);
        if (ok_stream && x->err == KAMAK_OK) {
            t->listen_fails = 0;
        } else {
            unsigned n = t->listen_fails < 5 ? t->listen_fails : 5;
            uint64_t backoff = (uint64_t)HC_DEFAULT_RETRY_MS << n;
            t->listen_fails += t->listen_fails < UINT_MAX;
            if (backoff > HC_MAX_LISTEN_BACKOFF_MS) {
                backoff = HC_MAX_LISTEN_BACKOFF_MS;
            }
            delay = delay > backoff ? delay : backoff;
        }
        bool again = !gone && t->version != NULL;
        char last[sizeof x->parser.last_id]; /* x is freed before the GET is opened */
        size_t last_len = x->parser.last_id_len;
        if (res == CURLE_OK && x->sent_last_id && http >= 400 && http < 500 && http != 429) {
            last_len = 0; /* the server cannot resume from there: open a new stream */
        }
        memcpy(last, x->parser.last_id, last_len);
        unlink_hx(t, x);
        hx_free(t, x);
        if (again && find_listen(t) == NULL) {
            kamak_status r = open_get(t, HX_LISTEN, 0, (kamak_str){last, last_len}, delay, 0);
            if (r != KAMAK_OK) {
                t->failed = r; /* the next poll reports it */
            }
        }
        return;
    }
    if (x->exchange != 0) {
        /* A legacy response stream that broke after an event id may be resumed. */
        bool resumable = t->version != NULL && ok_stream && x->parser.last_id_len != 0 &&
                         x->err == KAMAK_OK && st != KAMAK_ERR_NO_MEMORY &&
                         x->resumes < HC_MAX_RESUMES;
        hc_event *e = queue(t, x->exchange, true, st, http,
                            resumable ? (kamak_str){x->parser.last_id, x->parser.last_id_len}
                                      : (kamak_str){NULL, 0});
        if (e != NULL && resumable) {
            e->resume = true;
            e->retry_ms = (int64_t)retry_of(x);
            e->resumes = x->delivered ? 0 : x->resumes + 1;
        }
    }
    unlink_hx(t, x);
    hx_free(t, x);
}

/* ---- Transport --------------------------------------------------------------- */

static void h_attach(void *ctx, kamak_client *client)
{
    ((hc *)ctx)->client = client;
}

static kamak_status h_send(void *ctx, const kamak_client_message *msg)
{
    hc *t = ctx;
    hx *x = hx_new(t, HX_POST, msg->exchange);
    if (x == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    x->initialize = kamak_str_eq(msg->method, KAMAK_STR("initialize"));
    kamak_status st = KAMAK_OK;
    x->body = kamak__malloc_str(t->alloc, msg->body.len);
    if (x->body == NULL || memchr(msg->body.ptr, '\0', msg->body.len) != NULL) {
        st = x->body == NULL ? KAMAK_ERR_NO_MEMORY : KAMAK_ERR_INVALID_ARGUMENT;
    } else {
        memcpy(x->body, msg->body.ptr, msg->body.len);
        x->body[msg->body.len] = '\0';
    }
    if (st == KAMAK_OK) {
        st = add_header(t, &x->headers, KAMAK_STR("Content-Type"), KAMAK_STR("application/json"));
    }
    if (st == KAMAK_OK) {
        st = add_header(t, &x->headers, KAMAK_STR("Accept"),
                        KAMAK_STR("application/json, text/event-stream"));
    }
    if (st == KAMAK_OK) {
        st = add_raw(&x->headers, "Expect:"); /* no 100-continue round trip */
    }
    if (st == KAMAK_OK) {
        st = add_common(t, x, x->initialize);
    }
    for (size_t i = 0; st == KAMAK_OK && i < msg->header_count; i++) {
        st = add_header(t, &x->headers, msg->headers[i].name, msg->headers[i].value);
    }
    if (st != KAMAK_OK) {
        hx_free(t, x);
        return st;
    }
    x->next = t->xs;
    t->xs = x;
    if (t->sse) {
        if (x->initialize) {
            sse_lost(t, KAMAK_ERR_IO, 0); /* a new session needs a new stream */
            st = open_sse(t);
            if (st != KAMAK_OK) {
                unlink_hx(t, x);
                hx_free(t, x);
                return st;
            }
        }
        if (t->endpoint == NULL && find_kind(t, HX_SSE) == NULL) {
            /* The session ended with its stream: report it like an expired session, so
               that the engine initializes a new one. */
            unlink_hx(t, x);
            hx_free(t, x);
            if (msg->exchange == 0) {
                return KAMAK_ERR_IO;
            }
            return queue(t, msg->exchange, true, KAMAK_ERR_IO, 404, (kamak_str){NULL, 0}) != NULL
                       ? KAMAK_OK
                       : KAMAK_ERR_NO_MEMORY;
        }
        if (t->endpoint == NULL) {
            x->await_endpoint = true; /* poll starts it once the stream names its endpoint */
            return KAMAK_OK;
        }
        x->sse_gen = t->sse_gen;
    }
    return hx_start(t, x);
}

/* Drops what was queued for the exchange. */
static void drop_events(hc *t, uint64_t exchange)
{
    hc_event **pp = &t->head;
    t->tail = NULL;
    while (*pp != NULL) {
        hc_event *e = *pp;
        if (e->exchange == exchange) {
            *pp = e->next;
            kamak__free(t->alloc, e->data);
            kamak__free(t->alloc, e);
        } else {
            t->tail = e;
            pp = &e->next;
        }
    }
}

/* Closes every transfer of the exchange (its POST, a resumption). */
static void close_exchange(hc *t, uint64_t exchange)
{
    hx **pp = &t->xs;
    while (*pp != NULL) {
        hx *x = *pp;
        if (x->exchange == exchange) {
            *pp = x->next;
            hx_free(t, x); /* closes the connection: the server sees the cancellation */
        } else {
            pp = &x->next;
        }
    }
}

static void h_cancel(void *ctx, uint64_t exchange)
{
    hc *t = ctx;
    if (exchange == 0) {
        return;
    }
    close_exchange(t, exchange);
    drop_events(t, exchange);
}

static void h_session(void *ctx, kamak_str version)
{
    hc *t = ctx;
    kamak__free(t->alloc, t->version);
    t->version = NULL;
    t->listen_fails = 0;
    hx *listen = find_listen(t);
    if (listen != NULL) {
        unlink_hx(t, listen);
        hx_free(t, listen);
    }
    if (version.len == 0) {
        if (t->sse) {
            sse_lost(t, KAMAK_ERR_IO, 0);
        }
        return; /* the session ended (expired) */
    }
    t->version = kamak__malloc_str(t->alloc, version.len);
    if (t->version == NULL) {
        t->failed = KAMAK_ERR_NO_MEMORY;
        return;
    }
    memcpy(t->version, version.ptr, version.len);
    t->version[version.len] = '\0';
    if (!t->listen_off && !t->sse) { /* HTTP+SSE: the stream already carries everything */
        (void)open_get(t, HX_LISTEN, 0, (kamak_str){NULL, 0}, 0, 0); /* best effort */
    }
}

static void drive(hc *t)
{
    int running = 0;
    (void)curl_multi_perform(t->multi, &running);
    CURLMsg *m;
    int left = 0;
    while ((m = curl_multi_info_read(t->multi, &left)) != NULL) {
        if (m->msg != CURLMSG_DONE) {
            continue;
        }
        for (hx *x = t->xs; x != NULL; x = x->next) {
            if (x->easy == m->easy_handle) {
                finalize(t, x, m->data.result);
                break;
            }
        }
    }
}

/* Starts the GETs that are due; returns the milliseconds until the next one (-1: none). */
static int start_due(hc *t)
{
    uint64_t now = kamak__os_mono_ms();
    int next = -1;
    for (bool again = true; again;) {
        again = false;
        for (hx *x = t->xs; x != NULL; x = x->next) {
            if (x->start_at == 0) {
                continue;
            }
            if (x->start_at <= now) {
                uint64_t exchange = x->exchange; /* hx_start frees x on failure */
                if (hx_start(t, x) != KAMAK_OK && exchange != 0) {
                    queue(t, exchange, true, KAMAK_ERR_IO, 0, (kamak_str){NULL, 0});
                }
                again = true; /* the list may have changed */
                break;
            }
            uint64_t d = x->start_at - now;
            int di = d > INT_MAX ? INT_MAX : (int)d;
            next = next < 0 || di < next ? di : next;
        }
    }
    return next;
}

/* Authorizes for each refused request, then starts it again (or ends its exchange). */
static void run_auth(hc *t)
{
    hx *x = t->xs;
    while (x != NULL) {
        if (!x->await_auth) {
            x = x->next;
            continue;
        }
        x->await_auth = false;
        unsigned attempt = x->auth_attempts++;
        uint64_t exchange = x->exchange;
        int http = x->auth_http;
        kamak_status st = kamak__oauth_challenge(t->o.oauth, t->url, http,
                                                 (kamak_str){x->challenge.data, x->challenge.len},
                                                 x->auth_gen, attempt);
        kamak__buf_clear(&x->challenge);
        if (st == KAMAK_OK) {
            st = hx_start(t, x); /* on failure x is freed */
        } else {
            unlink_hx(t, x);
            hx_free(t, x);
        }
        if (st != KAMAK_OK && exchange != 0) {
            queue(t, exchange, true, st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_UNAUTHORIZED, http,
                  (kamak_str){NULL, 0});
        }
        x = t->xs; /* the list may have changed */
    }
}

static kamak_status h_poll(void *ctx, int timeout_ms)
{
    hc *t = ctx;
    int timer = start_due(t);
    drive(t);
    run_auth(t);
    start_held(t);
    if (t->head == NULL && timeout_ms != 0 && t->xs != NULL) {
        int wait = timeout_ms < 0 ? INT_MAX : timeout_ms;
        if (timer >= 0 && timer < wait) {
            wait = timer;
        }
        (void)curl_multi_poll(t->multi, NULL, 0, wait, NULL);
        (void)start_due(t);
        drive(t);
        run_auth(t);
        start_held(t);
    }
    kamak_status st = t->failed;
    t->failed = KAMAK_OK;
    /* Deliver one event at a time: a callback may cancel exchanges and edit the queue. */
    while (t->head != NULL) {
        hc_event *e = t->head;
        t->head = e->next;
        if (t->head == NULL) {
            t->tail = NULL;
        }
        if (e->end && e->resume && kamak_client_exchange_pending(t->client, e->exchange)) {
            /* Resume after the server's retry delay (at least 1 ms: never at once). */
            kamak_status r = open_get(t, HX_RESUME, e->exchange, (kamak_str){e->data, e->len},
                                      e->retry_ms > 0 ? (uint64_t)e->retry_ms : 1, e->resumes);
            if (r != KAMAK_OK) {
                kamak_client_exchange_end(t->client, e->exchange, r, e->http_status);
            }
        } else if (e->end) {
            kamak_client_exchange_end(t->client, e->exchange, e->status, e->http_status);
        } else {
            kamak_status d =
                kamak_client_deliver(t->client, e->exchange, (kamak_str){e->data, e->len});
            st = st != KAMAK_OK ? st : d;
            if (e->from_resume && !kamak_client_exchange_pending(t->client, e->exchange)) {
                close_exchange(t, e->exchange); /* the resumed stream has served its purpose */
            }
        }
        kamak__free(t->alloc, e->data);
        kamak__free(t->alloc, e);
    }
    return st;
}

/* Milliseconds until the min of a and b, where -1 is no limit. */
static int min_wait(int a, int b)
{
    return a < 0 ? b : b < 0 ? a : a < b ? a : b;
}

static void put_fd(kamak_poll_fd *fds, size_t cap, size_t *n, curl_socket_t s, unsigned events)
{
    if (*n < cap) {
        fds[*n] = (kamak_poll_fd){(intptr_t)s, events};
    }
    (*n)++;
}

static kamak_status h_fds(void *ctx, kamak_poll_fd *fds, size_t cap, size_t *count, int *timeout_ms)
{
    hc *t = ctx;
    *count = 0;
    *timeout_ms = -1;
    /* Work poll does before waiting: queued events, authorizations, held POSTs. */
    bool now = t->head != NULL || t->failed != KAMAK_OK;
    uint64_t at = kamak__os_mono_ms();
    int timer = -1;
    for (hx *x = t->xs; x != NULL && !now; x = x->next) {
        now = x->await_auth || (x->await_endpoint && t->endpoint != NULL);
        if (x->start_at != 0) {
            uint64_t d = x->start_at > at ? x->start_at - at : 0;
            timer = min_wait(timer, d > INT_MAX ? INT_MAX : (int)d);
        }
    }
    if (now) {
        *timeout_ms = 0;
        return KAMAK_OK;
    }
    long ct = -1;
    if (curl_multi_timeout(t->multi, &ct) != CURLM_OK) {
        ct = 0;
    }
    timer = min_wait(timer, ct > INT_MAX ? INT_MAX : (int)ct);
    size_t n = 0;
#  if LIBCURL_VERSION_NUM >= 0x080800 && !defined(KAMAK__CURL_NO_WAITFDS) /* curl_multi_waitfds */
    unsigned int need = 0;
    if (curl_multi_waitfds(t->multi, NULL, 0, &need) != CURLM_OK) {
        return KAMAK_ERR_IO;
    }
    if (need != 0) {
        struct curl_waitfd *w = kamak__calloc(t->alloc, need, sizeof *w);
        if (w == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        unsigned int got = 0;
        CURLMcode rc = curl_multi_waitfds(t->multi, w, need, &got);
        for (unsigned int i = 0; rc == CURLM_OK && i < got; i++) {
            unsigned ev = ((w[i].events & CURL_WAIT_POLLIN) != 0 ? KAMAK_POLL_IN : 0u) |
                          ((w[i].events & CURL_WAIT_POLLOUT) != 0 ? KAMAK_POLL_OUT : 0u);
            put_fd(fds, cap, &n, w[i].fd, ev != 0 ? ev : KAMAK_POLL_IN);
        }
        kamak__free(t->alloc, w);
        if (rc != CURLM_OK) {
            timer = 0; /* the sockets changed meanwhile: poll, then ask again */
        }
    }
#  else
    fd_set r;
    fd_set w;
    fd_set e;
    FD_ZERO(&r);
    FD_ZERO(&w);
    FD_ZERO(&e);
    int maxfd = -1;
    if (curl_multi_fdset(t->multi, &r, &w, &e, &maxfd) != CURLM_OK) {
        return KAMAK_ERR_IO;
    }
#    if defined(_WIN32)
    (void)maxfd;
    for (u_int i = 0; i < r.fd_count; i++) {
        put_fd(fds, cap, &n, r.fd_array[i],
               FD_ISSET(r.fd_array[i], &w) ? KAMAK_POLL_IN | KAMAK_POLL_OUT : KAMAK_POLL_IN);
    }
    for (u_int i = 0; i < w.fd_count; i++) {
        if (!FD_ISSET(w.fd_array[i], &r)) {
            put_fd(fds, cap, &n, w.fd_array[i], KAMAK_POLL_OUT);
        }
    }
#    else
    for (int fd = 0; fd <= maxfd; fd++) {
        unsigned ev =
            (FD_ISSET(fd, &r) ? KAMAK_POLL_IN : 0u) | (FD_ISSET(fd, &w) ? KAMAK_POLL_OUT : 0u);
        if (ev != 0) {
            put_fd(fds, cap, &n, fd, ev);
        }
    }
#    endif
    if (n == 0 && t->xs != NULL) {
        /* No socket yet (or one above FD_SETSIZE): libcurl advises polling again soon. */
        timer = min_wait(timer, 100);
    }
#  endif
    *count = n;
    *timeout_ms = timer;
    return KAMAK_OK;
}

/* Ends the legacy session: a DELETE, waited for briefly. */
static void end_session(hc *t)
{
    hx *x = hx_new(t, HX_POST, 0);
    if (x == NULL) {
        return;
    }
    kamak_status st = KAMAK_OK;
    if (t->version != NULL) {
        st = add_header(t, &x->headers, KAMAK_STR("MCP-Protocol-Version"),
                        kamak_str_from_cstr(t->version));
    }
    if (st == KAMAK_OK) {
        st = add_common(t, x, false);
    }
    x->easy = st == KAMAK_OK ? curl_easy_init() : NULL;
    if (x->easy != NULL && auth_headers(t, x) == KAMAK_OK &&
        setup_easy(t, x, "DELETE") == KAMAK_OK &&
        curl_easy_setopt(x->easy, CURLOPT_TIMEOUT_MS, HC_DELETE_TIMEOUT_MS) == CURLE_OK) {
        (void)curl_easy_perform(x->easy); /* the server may refuse (405): nothing to do */
    }
    if (x->easy != NULL) {
        curl_easy_cleanup(x->easy);
        x->easy = NULL;
    }
    hx_free(t, x);
}

static void h_destroy(void *ctx)
{
    hc *t = ctx;
    while (t->xs != NULL) {
        hx *x = t->xs;
        t->xs = x->next;
        hx_free(t, x);
    }
    if (t->session_id != NULL) {
        end_session(t);
    }
    while (t->head != NULL) {
        hc_event *e = t->head;
        t->head = e->next;
        kamak__free(t->alloc, e->data);
        kamak__free(t->alloc, e);
    }
    curl_multi_cleanup(t->multi);
    curl_slist_free_all(t->extra);
    kamak__free(t->alloc, t->session_id);
    kamak__free(t->alloc, t->version);
    kamak__free(t->alloc, t->endpoint);
    kamak__free(t->alloc, t->awaiting);
    kamak__free(t->alloc, t->url);
    kamak__free(t->alloc, t->ca_file);
    kamak__free(t->alloc, t);
}

kamak_status kamak_http_client_transport_create(const kamak_http_client_options *options,
                                                kamak_client_transport *out)
{
    if (!KAMAK__OUT_VALID(out)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!KAMAK__OPTS_VALID(options, kamak_http_client_options)) {
        return KAMAK__OPTS_ERROR(options, kamak_http_client_options);
    }
    /* Only the struct_size bytes the caller has are read; later fields keep their defaults. */
    kamak_http_client_options o = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    memcpy(&o, options, options->struct_size);
    if (o.url == NULL || (o.header_count != 0 && o.headers == NULL)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    size_t ul = strlen(o.url);
    bool http = starts_with_ci(o.url, ul, "http://") || starts_with_ci(o.url, ul, "https://");
    if (!http) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (o.oauth != NULL && !kamak__oauth_url_secure(o.url)) {
        return KAMAK_ERR_INVALID_ARGUMENT; /* a bearer token never goes over cleartext */
    }
    const kamak_allocator *alloc = kamak_allocator_default();
    hc *t = kamak__calloc(alloc, 1, sizeof *t);
    if (t == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->alloc = alloc;
    t->o = o;
    t->o.headers = NULL;
    t->o.header_count = 0;
    t->o.ca_file = NULL; /* copied below */
    t->max = t->o.max_message_bytes != 0 ? t->o.max_message_bytes : (size_t)16 << 20;
    t->url = kamak__malloc(alloc, ul + 1);
    kamak_status st = t->url != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    if (st == KAMAK_OK) {
        memcpy(t->url, o.url, ul + 1);
    }
    if (st == KAMAK_OK && o.ca_file != NULL) {
        size_t cl = strlen(o.ca_file);
        t->ca_file = kamak__malloc(alloc, cl + 1);
        st = t->ca_file != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
        if (st == KAMAK_OK) {
            memcpy(t->ca_file, o.ca_file, cl + 1);
        }
    }
    for (size_t i = 0; st == KAMAK_OK && i < o.header_count; i++) {
        st = add_header(t, &t->extra, o.headers[i].name, o.headers[i].value);
    }
    if (st == KAMAK_OK) {
        t->multi = curl_multi_init();
        st = t->multi != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    }
    if (st != KAMAK_OK) {
        h_destroy(t);
        return st;
    }
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.attach = h_attach;
    tr.send = h_send;
    tr.cancel = h_cancel;
    tr.poll = h_poll;
    tr.fds = h_fds;
    tr.destroy = h_destroy;
    tr.session = h_session;
    tr.ctx = t;
    tr.flags = KAMAK_CLIENT_TRANSPORT_HTTP;
    kamak__out_copy(out, &tr, sizeof tr);
    return KAMAK_OK;
}

#endif /* KAMAK_HAS_HTTP_CLIENT */
