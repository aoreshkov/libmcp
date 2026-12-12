/* SPDX-License-Identifier: Apache-2.0 */
/*
 * OAuth 2.1 client for MCP (see kamak/oauth.h): discovery (RFC 9728, RFC 8414,
 * OpenID Connect), client identification (pre-registration, Client ID
 * Metadata Documents, RFC 7591), the authorization code grant with PKCE
 * (RFC 7636), resource indicators (RFC 8707), the `iss` check (RFC 9207),
 * step-up and refresh. The HTTP requests are synchronous libcurl easy
 * transfers; the HTTP client transport calls in from its poll.
 *
 * Every block this module allocates goes through an allocator that wipes it
 * when freed, so tokens, secrets and the documents that carried them do not
 * linger in freed memory.
 */
#include "kamak/oauth.h"

#include <string.h>

#include "deprecation.h"
#include "http_parser.h"
#include "internal.h"
#include "oauth_internal.h"

/* ---- Parsing (no I/O) ---------------------------------------------------------- */

static bool ci_eq(kamak_str a, kamak_str b)
{
    if (a.len != b.len) {
        return false;
    }
    for (size_t i = 0; i < a.len; i++) {
        unsigned char x = (unsigned char)a.ptr[i];
        unsigned char y = (unsigned char)b.ptr[i];
        x = x >= 'A' && x <= 'Z' ? (unsigned char)(x | 0x20u) : x;
        y = y >= 'A' && y <= 'Z' ? (unsigned char)(y | 0x20u) : y;
        if (x != y) {
            return false;
        }
    }
    return true;
}

static bool is_tchar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           (c != '\0' && strchr("!#$%&'*+-.^_`|~", c) != NULL);
}

static size_t skip_ows(kamak_str h, size_t i)
{
    while (i < h.len && (h.ptr[i] == ' ' || h.ptr[i] == '\t')) {
        i++;
    }
    return i;
}

void kamak__oauth_parse_challenge(kamak_str h, kamak__bearer_challenge *out)
{
    memset(out, 0, sizeof *out);
    bool in_bearer = false;
    size_t i = 0;
    while (i < h.len) {
        while (i < h.len && (h.ptr[i] == ' ' || h.ptr[i] == '\t' || h.ptr[i] == ',')) {
            i++;
        }
        size_t start = i;
        while (i < h.len && is_tchar(h.ptr[i])) {
            i++;
        }
        if (i == start) {
            if (i < h.len) {
                i++; /* not a token: skip it */
            }
            continue;
        }
        kamak_str name = {h.ptr + start, i - start};
        size_t j = skip_ows(h, i);
        if (j >= h.len || h.ptr[j] != '=') {
            /* A new challenge: its scheme. */
            in_bearer = !out->found && ci_eq(name, KAMAK_STR("Bearer"));
            out->found = out->found || in_bearer;
            i = j;
            continue;
        }
        size_t k = skip_ows(h, j + 1);
        if (k >= h.len || h.ptr[k] == ',' || h.ptr[k] == '=') {
            /* token68 ("abc==") */
            while (k < h.len && h.ptr[k] == '=') {
                k++;
            }
            i = k;
            continue;
        }
        kamak_str value;
        bool plain = true;
        if (h.ptr[k] == '"') {
            size_t v0 = ++k;
            while (k < h.len && h.ptr[k] != '"') {
                if (h.ptr[k] == '\\') {
                    plain = false;
                    k++;
                }
                k++;
            }
            if (k >= h.len) {
                return; /* unterminated */
            }
            value = (kamak_str){h.ptr + v0, k - v0};
            k++;
        } else {
            size_t v0 = k;
            while (k < h.len && is_tchar(h.ptr[k])) {
                k++;
            }
            value = (kamak_str){h.ptr + v0, k - v0};
        }
        i = k;
        if (!in_bearer || !plain) {
            continue;
        }
        if (ci_eq(name, KAMAK_STR("resource_metadata")) && out->resource_metadata.ptr == NULL) {
            out->resource_metadata = value;
        } else if (ci_eq(name, KAMAK_STR("scope")) && out->scope.ptr == NULL) {
            out->scope = value;
        } else if (ci_eq(name, KAMAK_STR("error")) && out->error.ptr == NULL) {
            out->error = value;
        }
    }
}

typedef struct oc_url {
    kamak_str scheme;
    kamak_str origin; /* scheme://authority */
    kamak_str host;
    unsigned port; /* the default port when absent */
    kamak_str path;
    kamak_str query; /* without '?' */
    bool has_query;
    bool fragment;
} oc_url;

/* An absolute http(s) URL of visible ASCII, without userinfo. */
static bool url_parse(kamak_str s, oc_url *u)
{
    memset(u, 0, sizeof *u);
    for (size_t i = 0; i < s.len; i++) {
        if ((unsigned char)s.ptr[i] < 0x21 || (unsigned char)s.ptr[i] > 0x7E) {
            return false;
        }
    }
    size_t i = 0;
    while (i < s.len && s.ptr[i] != ':') {
        i++;
    }
    u->scheme = (kamak_str){s.ptr, i};
    bool https = ci_eq(u->scheme, KAMAK_STR("https"));
    if (!https && !ci_eq(u->scheme, KAMAK_STR("http"))) {
        return false;
    }
    if (s.len - i < 3 || memcmp(s.ptr + i, "://", 3) != 0) {
        return false;
    }
    size_t a0 = i + 3;
    size_t a1 = a0;
    while (a1 < s.len && s.ptr[a1] != '/' && s.ptr[a1] != '?' && s.ptr[a1] != '#') {
        if (s.ptr[a1] == '@') {
            return false;
        }
        a1++;
    }
    size_t h1 = a0;
    if (h1 < a1 && s.ptr[h1] == '[') {
        while (h1 < a1 && s.ptr[h1] != ']') {
            h1++;
        }
        if (h1 == a1) {
            return false;
        }
        h1++;
    } else {
        while (h1 < a1 && s.ptr[h1] != ':') {
            h1++;
        }
    }
    u->host = (kamak_str){s.ptr + a0, h1 - a0};
    if (u->host.len == 0) {
        return false;
    }
    u->port = https ? 443u : 80u;
    if (h1 < a1) {
        if (s.ptr[h1] != ':' || h1 + 1 == a1 || a1 - h1 - 1 > 5) {
            return false;
        }
        unsigned p = 0;
        for (size_t k = h1 + 1; k < a1; k++) {
            if (s.ptr[k] < '0' || s.ptr[k] > '9') {
                return false;
            }
            p = p * 10u + (unsigned)(s.ptr[k] - '0');
        }
        if (p == 0 || p > 65535u) {
            return false;
        }
        u->port = p;
    }
    u->origin = (kamak_str){s.ptr, a1};
    size_t p1 = a1;
    while (p1 < s.len && s.ptr[p1] != '?' && s.ptr[p1] != '#') {
        p1++;
    }
    u->path = (kamak_str){s.ptr + a1, p1 - a1};
    if (p1 < s.len && s.ptr[p1] == '?') {
        size_t q1 = p1 + 1;
        while (q1 < s.len && s.ptr[q1] != '#') {
            q1++;
        }
        u->has_query = true;
        u->query = (kamak_str){s.ptr + p1 + 1, q1 - p1 - 1};
        p1 = q1;
    }
    u->fragment = p1 < s.len;
    return true;
}

static bool same_origin(const oc_url *a, const oc_url *b)
{
    return ci_eq(a->scheme, b->scheme) && ci_eq(a->host, b->host) && a->port == b->port;
}

static kamak_str trim_slash(kamak_str path)
{
    while (path.len != 0 && path.ptr[path.len - 1] == '/') {
        path.len--;
    }
    return path;
}

bool kamak__oauth_resource_covers(kamak_str resource, kamak_str server_url)
{
    oc_url r;
    oc_url s;
    if (!url_parse(resource, &r) || !url_parse(server_url, &s) || r.fragment ||
        !same_origin(&r, &s)) {
        return false;
    }
    if (r.has_query && !(s.has_query && kamak_str_eq(r.query, s.query))) {
        return false;
    }
    kamak_str rp = trim_slash(r.path);
    if (s.path.len < rp.len || memcmp(s.path.ptr, rp.ptr, rp.len) != 0) {
        return false;
    }
    return s.path.len == rp.len || s.path.ptr[rp.len] == '/';
}

#if !KAMAK_HAS_HTTP_CLIENT

kamak_status kamak_oauth_client_create(const kamak_oauth_client_options *options,
                                       kamak_oauth_client **out)
{
    (void)options;
    if (out != NULL) {
        *out = NULL;
    }
    return KAMAK_ERR_UNSUPPORTED;
}

void kamak_oauth_client_destroy(kamak_oauth_client *client)
{
    (void)client;
}

kamak_status kamak_oauth_client_authorize(kamak_oauth_client *client, const char *server_url)
{
    (void)client;
    (void)server_url;
    return KAMAK_ERR_UNSUPPORTED;
}

kamak_status kamak_oauth_client_set_tokens(kamak_oauth_client *client,
                                           const kamak_oauth_tokens *tokens)
{
    (void)client;
    (void)tokens;
    return KAMAK_ERR_UNSUPPORTED;
}

kamak_status kamak_oauth_client_set_registration(kamak_oauth_client *client,
                                                 const kamak_oauth_credentials *registration)
{
    (void)client;
    (void)registration;
    return KAMAK_ERR_UNSUPPORTED;
}

const char *kamak__oauth_token(kamak_oauth_client *oc, const char *server_url, uint64_t *gen)
{
    (void)oc;
    (void)server_url;
    *gen = 0;
    return NULL;
}

kamak_status kamak__oauth_challenge(kamak_oauth_client *oc, const char *server_url, int http_status,
                                    kamak_str challenge, uint64_t gen, unsigned attempt)
{
    (void)oc;
    (void)server_url;
    (void)http_status;
    (void)challenge;
    (void)gen;
    (void)attempt;
    return KAMAK_ERR_UNAUTHORIZED;
}

kamak_status kamak__oauth_take_metadata(kamak_oauth_client *oc, const char *server_url,
                                        kamak_str prm, kamak_str as)
{
    (void)oc;
    (void)server_url;
    (void)prm;
    (void)as;
    return KAMAK_ERR_UNSUPPORTED;
}

#else

#  include <curl/curl.h>
#  include <stdarg.h>
#  include <stdio.h>
#  include <time.h>

#  include "base64.h"
#  include "buf.h"
#  include "crypto.h"
#  include "kamak/json.h"
#  include "platform.h"

#  define OC_MAX_BODY ((size_t)1 << 20) /* a metadata, registration or token response */
#  define OC_MAX_CALLBACK 8192          /* the redirect URL */
#  define OC_MAX_LIST 1024              /* entries read from a metadata array */
#  define OC_DEFAULT_TIMEOUT_MS 30000u

/* ---- A wiping allocator ------------------------------------------------------------ */

typedef union oc_hdr {
    size_t size;
    long double ld;
    void *p;
    long long ll;
} oc_hdr;

/* ctx: the default allocator's ctx field is unused here; see w_base(). */
static const kamak_allocator *w_base(void *ctx)
{
    (void)ctx;
    return kamak_allocator_default();
}

static void *w_alloc(void *ctx, size_t n)
{
    const kamak_allocator *a = w_base(ctx);
    if (n > SIZE_MAX - sizeof(oc_hdr)) {
        return NULL;
    }
    oc_hdr *h = a->alloc_fn(a->ctx, n + sizeof *h);
    if (h == NULL) {
        return NULL;
    }
    h->size = n;
    return h + 1;
}

static void w_free(void *ctx, void *p)
{
    const kamak_allocator *a = w_base(ctx);
    oc_hdr *h = (oc_hdr *)p - 1;
    kamak__wipe(p, h->size);
    a->free_fn(a->ctx, h);
}

static void *w_realloc(void *ctx, void *p, size_t old_size, size_t n)
{
    void *q = w_alloc(ctx, n);
    if (q == NULL) {
        return NULL;
    }
    memcpy(q, p, old_size < n ? old_size : n);
    w_free(ctx, p);
    return q;
}

/* ---- State ------------------------------------------------------------------------- */

typedef struct oc_reg { /* this client's identity at one issuer */
    struct oc_reg *next;
    char *issuer;
    char *client_id;
    char *client_secret; /* NULL: a public client */
    char *method;        /* token_endpoint_auth_method registered; NULL: choose */
} oc_reg;

typedef struct oc_as { /* authorization server metadata */
    char *issuer;      /* NULL: not discovered */
    char *authorize;   /* authorization_endpoint */
    char *token;       /* token_endpoint */
    char *register_ep; /* registration_endpoint; NULL: none */
    char *scopes;      /* scopes_supported, space-separated; NULL: absent */
    char *methods;     /* token_endpoint_auth_methods_supported; NULL: absent */
    bool iss_supported;
    bool cimd_supported;
} oc_as;

typedef struct oc_bind { /* the authorization state for one server URL */
    struct oc_bind *next;
    char *server;
    char *resource;   /* from the protected resource metadata; NULL: not discovered */
    char *issuer;     /* its first authorization server */
    char *prm_scopes; /* its scopes_supported; NULL: absent */
    oc_as as;
    char *scope; /* requested for the token held; NULL: none */
    char *token;
    char *refresh;
    int64_t expires; /* the access token's, in Unix seconds; 0: not known */
    uint64_t gen;
    uint64_t asked; /* the generation of the last token from an interactive flow */
    bool secure;    /* the server URL is https, or http on loopback: tokens may go there */
    bool local;     /* the server is on loopback: so may the URLs it names over http */
} oc_bind;

struct kamak_oauth_client {
    const kamak_allocator *base;
    kamak_allocator wipe;
    const kamak_allocator *alloc; /* &wipe */
    kamak_oauth_client_options o; /* its strings point at the copies below */
    kamak__atomic deprecations;   /* kamak_deprecation bits already reported */
    char *redirect_uri;
    char *client_metadata_url;
    char *client_name;
    char *ca_file;
    oc_reg *regs;
    oc_bind *binds;
    uint64_t gen;
    unsigned busy; /* nesting of flows that call the application back */
    bool doomed;   /* destroyed from a callback: freed when the flow returns */
};

typedef kamak_oauth_client oc;

#  if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#  endif
static void say(oc *c, const char *fmt, ...)
{
    if (c->o.log == NULL) {
        return;
    }
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    c->o.log(c->o.user, msg);
}

static char *dup_str(oc *c, kamak_str s)
{
    char *p = kamak__malloc(c->alloc, s.len + 1);
    if (p != NULL) {
        if (s.len != 0) {
            memcpy(p, s.ptr, s.len);
        }
        p[s.len] = '\0';
    }
    return p;
}

static char *dup_c(oc *c, const char *s)
{
    return s != NULL ? dup_str(c, kamak_str_from_cstr(s)) : NULL;
}

static void drop(oc *c, char **p)
{
    kamak__free(c->alloc, *p);
    *p = NULL;
}

static void as_clear(oc *c, oc_as *as)
{
    drop(c, &as->issuer);
    drop(c, &as->authorize);
    drop(c, &as->token);
    drop(c, &as->register_ep);
    drop(c, &as->scopes);
    drop(c, &as->methods);
    as->iss_supported = false;
    as->cimd_supported = false;
}

static void reg_free(oc *c, oc_reg *r)
{
    drop(c, &r->issuer);
    drop(c, &r->client_id);
    drop(c, &r->client_secret);
    drop(c, &r->method);
    kamak__free(c->alloc, r);
}

static void bind_free(oc *c, oc_bind *b)
{
    drop(c, &b->server);
    drop(c, &b->resource);
    drop(c, &b->issuer);
    drop(c, &b->prm_scopes);
    as_clear(c, &b->as);
    drop(c, &b->scope);
    drop(c, &b->token);
    drop(c, &b->refresh);
    kamak__free(c->alloc, b);
}

static bool url_secure(kamak_str s, oc_url *u, bool loopback_http);
static bool url_local(const char *s);

static oc_bind *find_bind(oc *c, const char *server)
{
    for (oc_bind *b = c->binds; b != NULL; b = b->next) {
        if (strcmp(b->server, server) == 0) {
            return b;
        }
    }
    return NULL;
}

static oc_bind *bind_for(oc *c, const char *server)
{
    oc_bind *b = find_bind(c, server);
    if (b != NULL) {
        return b;
    }
    b = kamak__calloc(c->alloc, 1, sizeof *b);
    if (b == NULL || (b->server = dup_c(c, server)) == NULL) {
        kamak__free(c->alloc, b);
        return NULL;
    }
    b->secure = url_secure(kamak_str_from_cstr(server), NULL, true);
    b->local = url_local(server);
    b->next = c->binds;
    c->binds = b;
    return b;
}

static oc_reg *find_reg(oc *c, const char *issuer)
{
    for (oc_reg *r = c->regs; r != NULL; r = r->next) {
        if (strcmp(r->issuer, issuer) == 0) {
            return r;
        }
    }
    return NULL;
}

/* Reports the tokens held for @p b to the application's store, if it has one. */
static void persist(oc *c, const oc_bind *b)
{
    if (c->o.save_tokens == NULL) {
        return;
    }
    kamak_oauth_tokens t = {
        .struct_size = (uint32_t)sizeof t,
        .server_url = b->server,
        .resource = b->resource,
        .issuer = b->issuer,
        .scope = b->scope,
        .access_token = b->token,
        .refresh_token = b->refresh,
        .expires_at = b->token != NULL ? b->expires : 0,
    };
    c->o.save_tokens(c->o.user, &t);
}

/*
 * Drops the tokens held for @p b, and tells the store if there were any. The
 * scope stays: a new authorization asks for it again.
 */
static void forget(oc *c, oc_bind *b)
{
    bool held = b->token != NULL || b->refresh != NULL;
    drop(c, &b->token);
    drop(c, &b->refresh);
    b->expires = 0;
    if (held) {
        persist(c, b);
    }
}

/*
 * Copies the caller's credentials into @p out (only the struct_size bytes it has), then checks
 * that they are complete: a client_id, and a method this client supports for its secret.
 */
static kamak_status credentials_read(const kamak_oauth_credentials *in,
                                     kamak_oauth_credentials *out)
{
    if (!KAMAK__OPTS_VALID(in, kamak_oauth_credentials)) {
        return KAMAK__OPTS_ERROR(in, kamak_oauth_credentials);
    }
    *out = (kamak_oauth_credentials)KAMAK_OAUTH_CREDENTIALS_INIT;
    memcpy(out, in, in->struct_size);
    const kamak_oauth_credentials *k = out;
    const char *m = k->token_endpoint_auth_method;
    if (k->issuer == NULL || k->issuer[0] == '\0' || k->client_id == NULL ||
        k->client_id[0] == '\0') {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (m == NULL || strcmp(m, "none") == 0) {
        return KAMAK_OK;
    }
    return k->client_secret != NULL &&
                   (strcmp(m, "client_secret_basic") == 0 || strcmp(m, "client_secret_post") == 0)
               ? KAMAK_OK
               : KAMAK_ERR_INVALID_ARGUMENT;
}

/* ---- Strings ------------------------------------------------------------------------ */

static bool cat(kamak__buf *b, kamak_str s)
{
    return s.len == 0 || kamak__buf_append(b, s.ptr, s.len) == KAMAK_OK;
}

static bool catc(kamak__buf *b, const char *s)
{
    return cat(b, kamak_str_from_cstr(s));
}

/* Percent-encodes all but the unreserved characters (RFC 3986 §2.3). */
static bool pct(kamak__buf *b, kamak_str s)
{
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < s.len; i++) {
        unsigned char ch = (unsigned char)s.ptr[i];
        bool keep = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' || ch == '_' || ch == '~';
        char esc[3] = {'%', hex[ch >> 4], hex[ch & 15]};
        if (kamak__buf_append(b, keep ? &s.ptr[i] : esc, keep ? 1 : 3) != KAMAK_OK) {
            return false;
        }
    }
    return true;
}

/* Appends "name=value" to a query or form, after '&' unless it is the first. */
static bool param(kamak__buf *b, const char *name, kamak_str value)
{
    bool first = b->len == 0 || b->data[b->len - 1] == '?' || b->data[b->len - 1] == '&';
    return (first || kamak__buf_append_byte(b, '&') == KAMAK_OK) && catc(b, name) &&
           kamak__buf_append_byte(b, '=') == KAMAK_OK && pct(b, value);
}

/* Decodes a query component ('+' is a space). False on a malformed escape. */
static bool unpct(kamak__buf *b, kamak_str s)
{
    for (size_t i = 0; i < s.len; i++) {
        unsigned char ch = (unsigned char)s.ptr[i];
        if (ch == '%') {
            unsigned v = 0;
            for (size_t k = 1; k <= 2; k++) {
                unsigned char h = i + k < s.len ? (unsigned char)s.ptr[i + k] : 0u;
                unsigned d = 16u;
                if (h >= '0' && h <= '9') {
                    d = (unsigned)h - '0';
                } else if (h >= 'a' && h <= 'f') {
                    d = (unsigned)h - 'a' + 10u;
                } else if (h >= 'A' && h <= 'F') {
                    d = (unsigned)h - 'A' + 10u;
                }
                if (d > 15u) {
                    return false;
                }
                v = v * 16u + d;
            }
            ch = (unsigned char)v;
            i += 2;
        } else if (ch == '+') {
            ch = ' ';
        }
        if (kamak__buf_append(b, &ch, 1) != KAMAK_OK) {
            return false;
        }
    }
    return true;
}

static kamak_str buf_str(const kamak__buf *b)
{
    return b->data != NULL ? (kamak_str){b->data, b->len} : (kamak_str){"", 0};
}

/* A scope-token per RFC 6749 §3.3, between spaces. */
static bool scopes_valid(kamak_str s)
{
    for (size_t i = 0; i < s.len; i++) {
        unsigned char ch = (unsigned char)s.ptr[i];
        if (ch != ' ' && (ch < 0x21 || ch > 0x7E || ch == '"' || ch == '\\')) {
            return false;
        }
    }
    return true;
}

static bool next_scope(kamak_str *list, kamak_str *item)
{
    *item = (kamak_str){list->ptr, 0};
    if (list->len == 0) {
        return false;
    }
    const char *p = list->ptr;
    const char *end = list->ptr + list->len;
    while (p != end && *p == ' ') {
        p++;
    }
    const char *q = p;
    while (q != end && *q != ' ') {
        q++;
    }
    *item = (kamak_str){p, (size_t)(q - p)};
    *list = (kamak_str){q, (size_t)(end - q)};
    return item->len != 0;
}

static bool has_scope(kamak_str list, kamak_str scope)
{
    kamak_str item;
    while (next_scope(&list, &item)) {
        if (kamak_str_eq(item, scope)) {
            return true;
        }
    }
    return false;
}

/* Appends the scopes of @p add not in @p b already; returns how many. */
static size_t add_scopes(kamak__buf *b, kamak_str add, bool *ok)
{
    size_t n = 0;
    kamak_str item;
    while (next_scope(&add, &item)) {
        if (has_scope(buf_str(b), item)) {
            continue;
        }
        if ((b->len != 0 && kamak__buf_append_byte(b, ' ') != KAMAK_OK) || !cat(b, item)) {
            *ok = false;
        }
        n++;
    }
    return n;
}

/*
 * An https URL, or with @p loopback_http http to a loopback host (RFC 8252
 * §8.3); no fragment. URLs that a server's challenge or metadata names get
 * the loopback exception only when that server is itself on loopback, so a
 * remote server cannot aim the client at plain-http services on this machine.
 */
static bool url_secure(kamak_str s, oc_url *u, bool loopback_http)
{
    oc_url tmp;
    u = u != NULL ? u : &tmp;
    if (!url_parse(s, u) || u->fragment) {
        return false;
    }
    return ci_eq(u->scheme, KAMAK_STR("https")) ||
           (loopback_http && kamak__http_host_is_loopback(u->host));
}

bool kamak__oauth_url_secure(const char *url)
{
    return url != NULL && url_secure(kamak_str_from_cstr(url), NULL, true);
}

/*
 * A redirect URI the code may be sent to: https, http to a loopback host
 * (RFC 8252 §7.3), or a private-use scheme (§7.1). Plain http to any other
 * host would carry the code and state in the clear. No fragment.
 */
static bool redirect_uri_valid(const char *s)
{
    size_t n = strcspn(s, ":#");
    if (n == 0 || s[n] != ':' || strchr(s, '#') != NULL) {
        return false;
    }
    oc_url u;
    return !ci_eq((kamak_str){s, n}, KAMAK_STR("http")) ||
           (url_parse(kamak_str_from_cstr(s), &u) && kamak__http_host_is_loopback(u.host));
}

/* A URL on a loopback host, whatever its scheme. */
static bool url_local(const char *s)
{
    oc_url u;
    return s != NULL && url_parse(kamak_str_from_cstr(s), &u) &&
           kamak__http_host_is_loopback(u.host);
}

/* ---- HTTP ----------------------------------------------------------------------------- */

typedef struct oc_resp {
    long status;
    kamak__buf body;
} oc_resp;

static size_t on_body(char *data, size_t size, size_t n, void *user)
{
    oc_resp *r = user;
    return kamak__buf_append(&r->body, data, size * n) == KAMAK_OK ? size * n : 0;
}

static bool header(struct curl_slist **list, const char *line)
{
    struct curl_slist *l = curl_slist_append(*list, line);
    if (l == NULL) {
        return false;
    }
    *list = l;
    return true;
}

static void free_headers(struct curl_slist *list)
{
    for (struct curl_slist *l = list; l != NULL; l = l->next) {
        kamak__wipe(l->data, strlen(l->data)); /* may carry client credentials */
    }
    curl_slist_free_all(list);
}

/*
 * A GET (@p body NULL) or a POST of @p body as @p type, with the
 * `Authorization` header @p auth if not NULL. Redirects are not followed.
 */
static kamak_status fetch(oc *c, const char *url, const char *body, const char *type,
                          const char *auth, oc_resp *r)
{
    r->status = 0;
    kamak__buf_init(&r->body, c->alloc, OC_MAX_BODY);
    CURL *e = curl_easy_init();
    if (e == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    struct curl_slist *h = NULL;
    kamak__buf line;
    kamak__buf_init(&line, c->alloc, 0);
    bool ok = header(&h, "Accept: application/json") && header(&h, "Expect:");
    if (ok && body != NULL) {
        ok = catc(&line, "Content-Type: ") && catc(&line, type) && header(&h, line.data);
        kamak__buf_clear(&line);
    }
    if (ok && auth != NULL) {
        ok = catc(&line, "Authorization: ") && catc(&line, auth) && header(&h, line.data);
    }
    kamak__buf_dispose(&line);
    if (!ok) {
        free_headers(h);
        curl_easy_cleanup(e);
        return KAMAK_ERR_NO_MEMORY;
    }
    uint32_t timeout = c->o.timeout_ms != 0 ? c->o.timeout_ms : OC_DEFAULT_TIMEOUT_MS;
    CURLcode res = CURLE_OK;
#  define SET(opt, val)                                                                            \
      do {                                                                                         \
          if (res == CURLE_OK) {                                                                   \
              res = curl_easy_setopt(e, opt, val);                                                 \
          }                                                                                        \
      } while (0)
    SET(CURLOPT_URL, url);
    SET(CURLOPT_NOSIGNAL, 1L);
    SET(CURLOPT_FOLLOWLOCATION, 0L);
    SET(CURLOPT_TIMEOUT_MS, (long)timeout);
    SET(CURLOPT_CONNECTTIMEOUT_MS, (long)(timeout < 10000u ? timeout : 10000u));
    SET(CURLOPT_USERAGENT, "libkamak/" KAMAK_VERSION_STRING);
    SET(CURLOPT_HTTPHEADER, h);
    SET(CURLOPT_WRITEFUNCTION, on_body);
    SET(CURLOPT_WRITEDATA, r);
#  if LIBCURL_VERSION_NUM >= 0x075500 /* 7.85.0 */
    SET(CURLOPT_PROTOCOLS_STR, "http,https");
#  else
    SET(CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#  endif
    if (body != NULL) {
        SET(CURLOPT_POST, 1L);
        SET(CURLOPT_POSTFIELDS, body);
        SET(CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(body));
    }
    if (c->ca_file != NULL) {
        SET(CURLOPT_CAINFO, c->ca_file);
    }
#  undef SET
    if (res == CURLE_OK && c->o.configure != NULL) {
        c->o.configure(c->o.user, e);
    }
    if (res == CURLE_OK) {
        res = curl_easy_perform(e);
    }
    if (res == CURLE_OK) {
        curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &r->status);
    }
    curl_easy_cleanup(e);
    free_headers(h);
    if (res != CURLE_OK) {
        say(c, "%s %s: %s", body != NULL ? "POST" : "GET", url, curl_easy_strerror(res));
        return res == CURLE_OUT_OF_MEMORY ? KAMAK_ERR_NO_MEMORY : KAMAK_ERR_IO;
    }
    return KAMAK_OK;
}

/* fetch() and parse a 2xx JSON object; *doc is NULL for any other answer. */
static kamak_status fetch_json(oc *c, const char *url, const char *body, const char *type,
                               const char *auth, long *status, kamak_json_doc **doc)
{
    *doc = NULL;
    oc_resp r;
    kamak_status st = fetch(c, url, body, type, auth, &r);
    *status = r.status;
    if (st == KAMAK_OK && r.status >= 200 && r.status < 300) {
        kamak_json_doc *d = NULL;
        if (kamak_json_parse(buf_str(&r.body).ptr, r.body.len, NULL, c->alloc, &d, NULL) ==
                KAMAK_OK &&
            kamak_json_type_of(kamak_json_doc_root(d)) == KAMAK_JSON_OBJECT) {
            *doc = d;
        } else {
            kamak_json_doc_free(d);
            say(c, "%s: the response is not a JSON object", url);
        }
    }
    kamak__buf_dispose(&r.body);
    return st;
}

/* ---- JSON members ----------------------------------------------------------------------- */

static kamak_str jstr(const kamak_json *obj, const char *key)
{
    kamak_str s = {NULL, 0};
    if (kamak_json_get_string(kamak_json_obj_get(obj, kamak_str_from_cstr(key)), &s) != KAMAK_OK) {
        s = (kamak_str){NULL, 0};
    }
    return s;
}

static bool jtrue(const kamak_json *obj, const char *key)
{
    bool v = false;
    return kamak_json_get_bool(kamak_json_obj_get(obj, kamak_str_from_cstr(key)), &v) == KAMAK_OK &&
           v;
}

/*
 * An array of scope-like strings, joined by spaces; NULL when absent. Only the
 * first OC_MAX_LIST entries are read: each is checked against those taken
 * before it, so an unbounded array would cost quadratic time.
 */
static char *jlist(oc *c, const kamak_json *obj, const char *key, bool *ok)
{
    kamak_json_iter it;
    if (!kamak_json_arr_iter_init(kamak_json_obj_get(obj, kamak_str_from_cstr(key)), &it)) {
        return NULL;
    }
    kamak__buf b;
    kamak__buf_init(&b, c->alloc, 0);
    bool good = true;
    size_t n = 0;
    for (const kamak_json *v; (v = kamak_json_arr_iter_next(&it)) != NULL;) {
        if (n++ == OC_MAX_LIST) {
            say(c, "%s: only the first %u entries are used", key, (unsigned)OC_MAX_LIST);
            break;
        }
        kamak_str s;
        if (kamak_json_get_string(v, &s) == KAMAK_OK && s.len != 0 && scopes_valid(s) &&
            memchr(s.ptr, ' ', s.len) == NULL) {
            (void)add_scopes(&b, s, &good);
        }
    }
    char *p = good ? dup_str(c, buf_str(&b)) : NULL;
    kamak__buf_dispose(&b);
    *ok = *ok && p != NULL;
    return p;
}

/* ---- Discovery ---------------------------------------------------------------------------- */

/* Takes a protected resource metadata document. */
static kamak_status take_prm(oc *c, oc_bind *b, const char *url, const kamak_json *root)
{
    kamak_str resource = jstr(root, "resource");
    if (resource.len == 0) {
        say(c, "%s: no resource", url);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    if (!kamak__oauth_resource_covers(resource, kamak_str_from_cstr(b->server))) {
        say(c, "%s: the resource %.*s does not name the server %s", url, (int)resource.len,
            resource.ptr, b->server);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    const kamak_json *servers = kamak_json_obj_get(root, KAMAK_STR("authorization_servers"));
    kamak_str issuer = {NULL, 0};
    if (kamak_json_get_string(kamak_json_arr_get(servers, 0), &issuer) != KAMAK_OK) {
        issuer = (kamak_str){NULL, 0};
    }
    oc_url iu;
    if (issuer.len == 0 || !url_secure(issuer, &iu, b->local) || iu.has_query) {
        say(c, "%s: no usable authorization server", url);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    bool ok = true;
    char *res = dup_str(c, resource);
    char *iss = dup_str(c, issuer);
    char *scopes = jlist(c, root, "scopes_supported", &ok);
    if (!ok || res == NULL || iss == NULL) {
        kamak__free(c->alloc, res);
        kamak__free(c->alloc, iss);
        kamak__free(c->alloc, scopes);
        return KAMAK_ERR_NO_MEMORY;
    }
    bool moved_as = b->issuer != NULL && strcmp(b->issuer, iss) != 0;
    if (moved_as || (b->resource != NULL && strcmp(b->resource, res) != 0)) {
        /* Tokens are bound to the issuer and resource they were obtained for. */
        if (moved_as) {
            as_clear(c, &b->as); /* forget the old authorization server's metadata */
            drop(c, &b->scope);  /* and the scopes it granted */
        }
        forget(c, b);
    }
    drop(c, &b->resource);
    drop(c, &b->prm_scopes);
    drop(c, &b->issuer);
    b->resource = res;
    b->issuer = iss;
    b->prm_scopes = scopes;
    return KAMAK_OK;
}

/* Parses @p json and passes it to @p take, as fetch_json() and discovery do. */
static kamak_status take_json(oc *c, oc_bind *b, kamak_str json,
                              kamak_status (*take)(oc *, oc_bind *, const char *,
                                                   const kamak_json *))
{
    kamak_json_doc *d = NULL;
    kamak_status st = KAMAK_ERR_UNAUTHORIZED;
    if (kamak_json_parse(json.ptr, json.len, NULL, c->alloc, &d, NULL) == KAMAK_OK &&
        kamak_json_type_of(kamak_json_doc_root(d)) == KAMAK_JSON_OBJECT) {
        st = take(c, b, "metadata", kamak_json_doc_root(d));
    }
    kamak_json_doc_free(d);
    return st;
}

static kamak_status take_as(oc *c, oc_bind *b, const char *url, const kamak_json *root);

kamak_status kamak__oauth_take_metadata(kamak_oauth_client *client, const char *server_url,
                                        kamak_str prm, kamak_str as)
{
    oc_bind *b = bind_for(client, server_url);
    if (b == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak_status st = take_json(client, b, prm, take_prm);
    return st == KAMAK_OK ? take_json(client, b, as, take_as) : st;
}

/* Protected resource metadata (RFC 9728 §3): the challenge's URL, then the well-known ones. */
static kamak_status discover_prm(oc *c, oc_bind *b, kamak_str hint)
{
    oc_url s;
    if (!url_secure(kamak_str_from_cstr(b->server), &s, true)) {
        say(c, "%s: not an https URL (http only on loopback): no token is sent there", b->server);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    kamak__buf urls[3];
    size_t n = 0;
    bool ok = true;
    for (size_t i = 0; i < 3; i++) {
        kamak__buf_init(&urls[i], c->alloc, 0);
    }
    if (hint.len != 0) {
        if (url_secure(hint, NULL, b->local)) {
            ok = cat(&urls[n++], hint);
        } else {
            say(c, "ignoring resource_metadata %.*s: not an https URL", (int)hint.len, hint.ptr);
        }
    }
    kamak_str path = trim_slash(s.path);
    if (path.len != 0) {
        ok = ok && cat(&urls[n], s.origin) &&
             catc(&urls[n], "/.well-known/oauth-protected-resource") && cat(&urls[n], path);
        n++;
    }
    ok = ok && cat(&urls[n], s.origin) && catc(&urls[n], "/.well-known/oauth-protected-resource");
    n++;
    kamak_status st = ok ? KAMAK_ERR_UNAUTHORIZED : KAMAK_ERR_NO_MEMORY;
    bool found = false;
    for (size_t i = 0; ok && !found && i < n; i++) {
        long status = 0;
        kamak_json_doc *doc = NULL;
        kamak_status f = fetch_json(c, urls[i].data, NULL, NULL, NULL, &status, &doc);
        if (f == KAMAK_ERR_NO_MEMORY) {
            st = f;
            break;
        }
        if (doc != NULL) {
            found = true; /* a document that fails validation is not skipped */
            st = take_prm(c, b, urls[i].data, kamak_json_doc_root(doc));
            kamak_json_doc_free(doc);
        }
    }
    if (ok && !found && st != KAMAK_ERR_NO_MEMORY) {
        say(c, "%s: no protected resource metadata", b->server);
    }
    for (size_t i = 0; i < 3; i++) {
        kamak__buf_dispose(&urls[i]);
    }
    return st;
}

static kamak_status take_as(oc *c, oc_bind *b, const char *url, const kamak_json *root)
{
    kamak_str issuer = jstr(root, "issuer");
    if (!kamak_str_eq(issuer, kamak_str_from_cstr(b->issuer))) {
        say(c, "%s: issuer %.*s is not %s", url, (int)issuer.len,
            issuer.ptr != NULL ? issuer.ptr : "", b->issuer);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    kamak_str az = jstr(root, "authorization_endpoint");
    kamak_str tk = jstr(root, "token_endpoint");
    kamak_str rg = jstr(root, "registration_endpoint");
    if (!url_secure(az, NULL, b->local) || !url_secure(tk, NULL, b->local)) {
        say(c, "%s: no usable authorization or token endpoint", url);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    bool s256 = false;
    kamak_json_iter it;
    if (kamak_json_arr_iter_init(
            kamak_json_obj_get(root, KAMAK_STR("code_challenge_methods_supported")), &it)) {
        for (const kamak_json *v; (v = kamak_json_arr_iter_next(&it)) != NULL;) {
            kamak_str m;
            s256 = s256 ||
                   (kamak_json_get_string(v, &m) == KAMAK_OK && kamak_str_eq(m, KAMAK_STR("S256")));
        }
    }
    if (!s256) {
        say(c, "%s: PKCE S256 is not supported", url);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    bool iss_supported = jtrue(root, "authorization_response_iss_parameter_supported");
    if (c->o.require_iss && !iss_supported) {
        say(c, "%s: the authorization response's iss (RFC 9207) is not supported", url);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    oc_as as = {0};
    bool ok = true;
    as.issuer = dup_str(c, issuer);
    as.authorize = dup_str(c, az);
    as.token = dup_str(c, tk);
    as.register_ep = url_secure(rg, NULL, b->local) ? dup_str(c, rg) : NULL;
    as.scopes = jlist(c, root, "scopes_supported", &ok);
    as.methods = jlist(c, root, "token_endpoint_auth_methods_supported", &ok);
    as.iss_supported = iss_supported;
    as.cimd_supported = jtrue(root, "client_id_metadata_document_supported");
    if (!ok || as.issuer == NULL || as.authorize == NULL || as.token == NULL ||
        (rg.len != 0 && url_secure(rg, NULL, b->local) && as.register_ep == NULL)) {
        as_clear(c, &as);
        return KAMAK_ERR_NO_MEMORY;
    }
    as_clear(c, &b->as);
    b->as = as;
    return KAMAK_OK;
}

/*
 * Authorization server metadata (RFC 8414 §3, OpenID Connect Discovery §4):
 * with a path, RFC 8414 and OIDC path insertion, then OIDC appending; without,
 * the two root documents.
 */
static kamak_status discover_as(oc *c, oc_bind *b)
{
    if (b->as.issuer != NULL && strcmp(b->as.issuer, b->issuer) == 0) {
        return KAMAK_OK;
    }
    oc_url u;
    if (!url_parse(kamak_str_from_cstr(b->issuer), &u)) {
        return KAMAK_ERR_UNAUTHORIZED;
    }
    kamak_str path = trim_slash(u.path);
    kamak__buf urls[3];
    for (size_t i = 0; i < 3; i++) {
        kamak__buf_init(&urls[i], c->alloc, 0);
    }
    bool ok = cat(&urls[0], u.origin) &&
              catc(&urls[0], "/.well-known/oauth-authorization-server") && cat(&urls[0], path) &&
              cat(&urls[1], u.origin) && catc(&urls[1], "/.well-known/openid-configuration") &&
              cat(&urls[1], path);
    size_t n = 2;
    if (path.len != 0) {
        ok = ok && cat(&urls[2], u.origin) && cat(&urls[2], path) &&
             catc(&urls[2], "/.well-known/openid-configuration");
        n = 3;
    }
    kamak_status st = ok ? KAMAK_ERR_UNAUTHORIZED : KAMAK_ERR_NO_MEMORY;
    bool found = false;
    for (size_t i = 0; ok && !found && i < n; i++) {
        long status = 0;
        kamak_json_doc *doc = NULL;
        kamak_status f = fetch_json(c, urls[i].data, NULL, NULL, NULL, &status, &doc);
        if (f == KAMAK_ERR_NO_MEMORY) {
            st = f;
            break;
        }
        if (doc != NULL) {
            found = true; /* a mismatched issuer is fatal, not a reason to look further */
            st = take_as(c, b, urls[i].data, kamak_json_doc_root(doc));
            kamak_json_doc_free(doc);
        }
    }
    if (ok && !found && st != KAMAK_ERR_NO_MEMORY) {
        say(c, "%s: no authorization server metadata", b->issuer);
    }
    for (size_t i = 0; i < 3; i++) {
        kamak__buf_dispose(&urls[i]);
    }
    return st;
}

static kamak_status discover(oc *c, oc_bind *b, kamak_str hint)
{
    kamak_status st = discover_prm(c, b, hint);
    return st == KAMAK_OK ? discover_as(c, b) : st;
}

/* ---- Client identity --------------------------------------------------------------------- */

static bool listed(const char *list, const char *item)
{
    return list != NULL && has_scope(kamak_str_from_cstr(list), kamak_str_from_cstr(item));
}

/* The token endpoint authentication for a registration; NULL: none usable. */
static const char *token_auth(const oc_reg *r, const oc_as *as)
{
    if (r->method != NULL) {
        if (strcmp(r->method, "none") == 0 || r->client_secret == NULL) {
            return strcmp(r->method, "none") == 0 ? "none" : NULL;
        }
        if (strcmp(r->method, "client_secret_basic") == 0 ||
            strcmp(r->method, "client_secret_post") == 0) {
            return r->method;
        }
        return NULL;
    }
    if (r->client_secret == NULL) {
        return "none";
    }
    if (as->methods == NULL || listed(as->methods, "client_secret_basic")) {
        return "client_secret_basic"; /* the default when the metadata is silent (RFC 8414) */
    }
    if (listed(as->methods, "client_secret_post")) {
        return "client_secret_post";
    }
    return listed(as->methods, "none") ? "none" : NULL;
}

static kamak_status add_reg(oc *c, const char *issuer, kamak_str id, kamak_str secret,
                            const char *method, oc_reg **out)
{
    oc_reg *r = kamak__calloc(c->alloc, 1, sizeof *r);
    if (r == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    r->issuer = dup_c(c, issuer);
    r->client_id = dup_str(c, id);
    r->client_secret = secret.ptr != NULL ? dup_str(c, secret) : NULL;
    r->method = dup_c(c, method);
    if (r->issuer == NULL || r->client_id == NULL ||
        (secret.ptr != NULL && r->client_secret == NULL) || (method != NULL && r->method == NULL)) {
        reg_free(c, r);
        return KAMAK_ERR_NO_MEMORY;
    }
    r->next = c->regs;
    c->regs = r;
    *out = r;
    return KAMAK_OK;
}

/* Dynamic Client Registration (RFC 7591) as a native application (SEP-837). */
static kamak_status register_client(oc *c, oc_bind *b, oc_reg **out)
{
    const char *method = b->as.methods == NULL || listed(b->as.methods, "none") ? "none"
                         : listed(b->as.methods, "client_secret_basic") ? "client_secret_basic"
                         : listed(b->as.methods, "client_secret_post")  ? "client_secret_post"
                                                                        : "none";
    oc_url ru;
    bool native = !url_parse(kamak_str_from_cstr(c->redirect_uri), &ru) ||
                  ci_eq(ru.scheme, KAMAK_STR("http")); /* loopback or a private scheme */
    kamak_json_builder *jb = NULL;
    if (kamak_json_builder_create(c->alloc, &jb) != KAMAK_OK) {
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak_json_mut *o = kamak_json_mut_object(jb);
    kamak_json_mut *uris = kamak_json_mut_array(jb);
    kamak_json_mut *grants = kamak_json_mut_array(jb);
    kamak_json_mut *types = kamak_json_mut_array(jb);
    kamak_status st = KAMAK_OK;
#  define PUT(call)                                                                                \
      do {                                                                                         \
          if (st == KAMAK_OK) {                                                                    \
              st = (call);                                                                         \
          }                                                                                        \
      } while (0)
    PUT(kamak_json_mut_arr_push(jb, uris,
                                kamak_json_mut_string(jb, kamak_str_from_cstr(c->redirect_uri))));
    PUT(kamak_json_mut_arr_push(jb, grants,
                                kamak_json_mut_string(jb, KAMAK_STR("authorization_code"))));
    PUT(kamak_json_mut_arr_push(jb, grants, kamak_json_mut_string(jb, KAMAK_STR("refresh_token"))));
    PUT(kamak_json_mut_arr_push(jb, types, kamak_json_mut_string(jb, KAMAK_STR("code"))));
    PUT(kamak_json_mut_obj_put(jb, o, KAMAK_STR("client_name"),
                               kamak_json_mut_string(jb, kamak_str_from_cstr(c->client_name))));
    PUT(kamak_json_mut_obj_put(jb, o, KAMAK_STR("redirect_uris"), uris));
    PUT(kamak_json_mut_obj_put(jb, o, KAMAK_STR("grant_types"), grants));
    PUT(kamak_json_mut_obj_put(jb, o, KAMAK_STR("response_types"), types));
    PUT(kamak_json_mut_obj_put(jb, o, KAMAK_STR("token_endpoint_auth_method"),
                               kamak_json_mut_string(jb, kamak_str_from_cstr(method))));
    PUT(kamak_json_mut_obj_put(
        jb, o, KAMAK_STR("application_type"),
        kamak_json_mut_string(jb, native ? KAMAK_STR("native") : KAMAK_STR("web"))));
#  undef PUT
    char *body = NULL;
    size_t len = 0;
    if (st == KAMAK_OK) {
        st = kamak_json_mut_write(jb, o, c->alloc, &body, &len);
    }
    kamak_json_builder_free(jb);
    if (st != KAMAK_OK) {
        return KAMAK_ERR_NO_MEMORY;
    }
    long status = 0;
    kamak_json_doc *doc = NULL;
    st = fetch_json(c, b->as.register_ep, body, "application/json", NULL, &status, &doc);
    kamak__free(c->alloc, body);
    if (st == KAMAK_OK && doc == NULL) {
        say(c, "%s: registration failed (HTTP %ld)", b->as.register_ep, status);
        st = KAMAK_ERR_UNAUTHORIZED;
    }
    if (st == KAMAK_OK) {
        const kamak_json *root = kamak_json_doc_root(doc);
        kamak_str id = jstr(root, "client_id");
        kamak_str secret = jstr(root, "client_secret");
        kamak_str m = jstr(root, "token_endpoint_auth_method");
        char mbuf[32];
        if (m.len != 0 && m.len < sizeof mbuf) {
            memcpy(mbuf, m.ptr, m.len);
            mbuf[m.len] = '\0';
        } else {
            memcpy(mbuf, method, strlen(method) + 1);
        }
        if (id.len == 0) {
            say(c, "%s: the registration has no client_id", b->as.register_ep);
            st = KAMAK_ERR_UNAUTHORIZED;
        } else {
            st = add_reg(c, b->as.issuer, id, secret.len != 0 ? secret : (kamak_str){NULL, 0}, mbuf,
                         out);
        }
        if (st == KAMAK_OK && c->o.save_registration != NULL) {
            const oc_reg *r = *out;
            kamak_oauth_credentials saved = KAMAK_OAUTH_CREDENTIALS_INIT;
            saved.issuer = r->issuer;
            saved.client_id = r->client_id;
            saved.client_secret = r->client_secret;
            saved.token_endpoint_auth_method = r->method;
            c->o.save_registration(c->o.user, &saved);
        }
    }
    kamak_json_doc_free(doc);
    return st;
}

/* Pre-registration, then a Client ID Metadata Document, then registration. */
static kamak_status client_for(oc *c, oc_bind *b, oc_reg **out)
{
    *out = find_reg(c, b->as.issuer);
    if (*out != NULL) {
        return KAMAK_OK;
    }
    if (b->as.cimd_supported && c->client_metadata_url != NULL) {
        return add_reg(c, b->as.issuer, kamak_str_from_cstr(c->client_metadata_url),
                       (kamak_str){NULL, 0}, "none", out);
    }
    if (!c->o.no_dynamic_registration && b->as.register_ep != NULL) {
        kamak__deprecated(c->o.on_deprecation, c->o.user, &c->deprecations,
                          KAMAK_DEPRECATION_DYNAMIC_CLIENT_REGISTRATION,
                          "registering dynamically: no Client ID Metadata Document to use with "
                          "this authorization server (client_metadata_url)");
        return register_client(c, b, out);
    }
    say(c,
        "%s: no client credentials for this authorization server, and it offers no way to "
        "register",
        b->as.issuer);
    return KAMAK_ERR_UNAUTHORIZED;
}

/* ---- Tokens -------------------------------------------------------------------------------- */

/* An access or refresh token: visible ASCII (RFC 6750 §2.1 is stricter for b64token). */
static bool token_valid(kamak_str t)
{
    bool ok = t.len != 0;
    for (size_t i = 0; ok && i < t.len; i++) {
        ok = (unsigned char)t.ptr[i] >= 0x21 && (unsigned char)t.ptr[i] <= 0x7E;
    }
    return ok;
}

/* The expiry for `expires_in` in @p root, in Unix seconds; 0: absent or unusable. */
static int64_t expiry(const kamak_json *root)
{
    int64_t in = 0;
    if (kamak_json_get_int64(kamak_json_obj_get(root, KAMAK_STR("expires_in")), &in) != KAMAK_OK ||
        in <= 0 || in > (int64_t)1 << 40) {
        return 0;
    }
    return (int64_t)time(NULL) + in;
}

/*
 * Sends the token request in @p form, with the client's authentication, and
 * keeps the token. KAMAK_ERR_UNAUTHORIZED: refused (an RFC 6749 §5.2 error
 * response, or no usable token); KAMAK_ERR_IO: no answer, or an unusable one.
 */
static kamak_status token_request(oc *c, oc_bind *b, const oc_reg *r, kamak__buf *form,
                                  bool new_grant)
{
    const char *method = token_auth(r, &b->as);
    if (method == NULL) {
        say(c, "%s: no supported token endpoint authentication", b->as.issuer);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    kamak__buf basic;
    kamak__buf_init(&basic, c->alloc, 0);
    bool ok = true;
    if (strcmp(method, "client_secret_basic") == 0) {
        /* RFC 6749 §2.3.1: the form-encoded id and secret, base64. */
        kamak__buf pair;
        kamak__buf_init(&pair, c->alloc, 0);
        ok = pct(&pair, kamak_str_from_cstr(r->client_id)) &&
             kamak__buf_append_byte(&pair, ':') == KAMAK_OK &&
             pct(&pair, kamak_str_from_cstr(r->client_secret));
        size_t n = ok ? kamak__base64_encoded_len(pair.len, KAMAK__B64_STD) : 0;
        ok = ok && n != SIZE_MAX && catc(&basic, "Basic ") &&
             kamak__buf_reserve(&basic, n + 1) == KAMAK_OK;
        size_t wrote = 0;
        ok = ok && kamak__base64_encode(buf_str(&pair).ptr, pair.len, KAMAK__B64_STD,
                                        basic.data + basic.len, n + 1, &wrote) == KAMAK_OK;
        if (ok) {
            basic.len += wrote;
        }
        kamak__buf_dispose(&pair);
    } else {
        ok = param(form, "client_id", kamak_str_from_cstr(r->client_id));
        if (ok && strcmp(method, "client_secret_post") == 0) {
            ok = param(form, "client_secret", kamak_str_from_cstr(r->client_secret));
        }
    }
    if (!ok) {
        kamak__buf_dispose(&basic);
        return KAMAK_ERR_NO_MEMORY;
    }
    long status = 0;
    kamak_json_doc *doc = NULL;
    kamak_status st =
        fetch_json(c, b->as.token, buf_str(form).ptr, "application/x-www-form-urlencoded",
                   basic.len != 0 ? basic.data : NULL, &status, &doc);
    kamak__buf_dispose(&basic);
    if (st != KAMAK_OK) {
        return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_IO; /* fetch() said why */
    }
    if (doc == NULL) {
        say(c, "%s: token request refused (HTTP %ld)", b->as.token, status);
        return status == 400 || status == 401 ? KAMAK_ERR_UNAUTHORIZED : KAMAK_ERR_IO;
    }
    const kamak_json *root = kamak_json_doc_root(doc);
    kamak_str token = jstr(root, "access_token");
    kamak_str type = jstr(root, "token_type");
    kamak_str refresh = jstr(root, "refresh_token");
    if (!token_valid(token) || !ci_eq(type, KAMAK_STR("Bearer"))) {
        say(c, "%s: no Bearer access token in the response", b->as.token);
        kamak_json_doc_free(doc);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    if (refresh.len != 0 && !token_valid(refresh)) {
        refresh = (kamak_str){NULL, 0}; /* unusable: keep the access token, not this */
    }
    int64_t expires = expiry(root);
    char *t = dup_str(c, token);
    char *rt = refresh.len != 0 ? dup_str(c, refresh) : NULL;
    kamak_json_doc_free(doc);
    if (t == NULL || (refresh.len != 0 && rt == NULL)) {
        kamak__free(c->alloc, t);
        kamak__free(c->alloc, rt);
        return KAMAK_ERR_NO_MEMORY;
    }
    drop(c, &b->token);
    b->token = t;
    b->expires = expires;
    if (rt != NULL || new_grant) {
        /* A refresh response without one keeps the old (not rotated, RFC 6749 §6); a new
         * grant without one must not leave the previous grant's behind. */
        drop(c, &b->refresh);
        b->refresh = rt;
    }
    b->gen = ++c->gen;
    return KAMAK_OK;
}

/*
 * After a 401: the refresh token, at the issuer it came from (whose metadata a
 * restored token may still need). When the token endpoint refuses it, both
 * tokens are dropped: the access token was just refused too. Other failures,
 * such as an unreachable server, keep them for a later try.
 */
static kamak_status refresh(oc *c, oc_bind *b)
{
    kamak_status st = discover_as(c, b);
    if (st != KAMAK_OK) {
        return st;
    }
    oc_reg *r = find_reg(c, b->issuer);
    if (r == NULL) {
        say(c, "%s: no registration to refresh the token with", b->issuer);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    kamak__buf form;
    kamak__buf_init(&form, c->alloc, 0);
    st = param(&form, "grant_type", KAMAK_STR("refresh_token")) &&
                 param(&form, "refresh_token", kamak_str_from_cstr(b->refresh)) &&
                 param(&form, "resource", kamak_str_from_cstr(b->resource))
             ? token_request(c, b, r, &form, false)
             : KAMAK_ERR_NO_MEMORY;
    kamak__buf_dispose(&form);
    if (st == KAMAK_OK) {
        persist(c, b);
    } else if (st == KAMAK_ERR_UNAUTHORIZED) {
        forget(c, b);
    }
    return st;
}

/* Checks the redirect (RFC 6749 §4.1.2, RFC 9207 §2.4) and extracts the code. */
static kamak_status check_redirect(oc *c, const oc_bind *b, const char *url, const char *state,
                                   kamak__buf *code)
{
    size_t base = strcspn(url, "?#");
    size_t want = strcspn(c->redirect_uri, "?#");
    if (base != want || memcmp(url, c->redirect_uri, base) != 0 || url[base] != '?') {
        say(c, "the redirect does not go to %s", c->redirect_uri);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    kamak_str q = {url + base + 1, strcspn(url + base + 1, "#")};
    kamak__buf got_state, iss, error, desc;
    kamak__buf_init(&got_state, c->alloc, 0);
    kamak__buf_init(&iss, c->alloc, 0);
    kamak__buf_init(&error, c->alloc, 0);
    kamak__buf_init(&desc, c->alloc, 0);
    unsigned n_code = 0, n_state = 0, n_iss = 0, n_error = 0;
    bool ok = true;
    while (ok && q.len != 0) {
        size_t amp = 0;
        while (amp < q.len && q.ptr[amp] != '&') {
            amp++;
        }
        kamak_str pair = {q.ptr, amp};
        q = amp < q.len ? (kamak_str){q.ptr + amp + 1, q.len - amp - 1}
                        : (kamak_str){q.ptr + amp, 0};
        size_t eq = 0;
        while (eq < pair.len && pair.ptr[eq] != '=') {
            eq++;
        }
        kamak_str name = {pair.ptr, eq};
        kamak_str value = eq < pair.len ? (kamak_str){pair.ptr + eq + 1, pair.len - eq - 1}
                                        : (kamak_str){pair.ptr + eq, 0};
        kamak__buf ignored;
        kamak__buf_init(&ignored, c->alloc, 0);
        kamak__buf *dst = &ignored; /* another parameter */
        if (kamak_str_eq(name, KAMAK_STR("code"))) {
            dst = code;
            n_code++;
        } else if (kamak_str_eq(name, KAMAK_STR("state"))) {
            dst = &got_state;
            n_state++;
        } else if (kamak_str_eq(name, KAMAK_STR("iss"))) {
            dst = &iss;
            n_iss++;
        } else if (kamak_str_eq(name, KAMAK_STR("error"))) {
            dst = &error;
            n_error++;
        } else if (kamak_str_eq(name, KAMAK_STR("error_description"))) {
            dst = &desc;
        }
        if (dst != &ignored) {
            kamak__buf_clear(dst);
            ok = unpct(dst, value);
        }
    }
    kamak_status st = KAMAK_ERR_UNAUTHORIZED;
    if (!ok) {
        say(c, "the redirect's query is malformed");
    } else if (n_error != 0) {
        say(c, "authorization denied: %s%s%s", buf_str(&error).ptr, desc.len != 0 ? ": " : "",
            buf_str(&desc).ptr);
    } else if (n_code > 1 || n_state > 1 || n_iss > 1) {
        say(c, "the redirect repeats a parameter");
    } else if (n_state != 1 || strcmp(buf_str(&got_state).ptr, state) != 0) {
        say(c, "the redirect's state does not match");
    } else if (n_iss == 1 && !kamak_str_eq(buf_str(&iss), kamak_str_from_cstr(b->as.issuer))) {
        say(c, "the redirect's iss %s is not the issuer %s", buf_str(&iss).ptr, b->as.issuer);
    } else if (n_iss == 0 && b->as.iss_supported) {
        say(c, "the redirect has no iss, which %s promised", b->as.issuer);
    } else if (n_code != 1 || code->len == 0) {
        say(c, "the redirect has no code");
    } else {
        st = KAMAK_OK;
    }
    kamak__buf_dispose(&got_state);
    kamak__buf_dispose(&iss);
    kamak__buf_dispose(&error);
    kamak__buf_dispose(&desc);
    return st;
}

/* 32 random bytes, base64url: a PKCE verifier (RFC 7636 §4.1) or a state. */
static kamak_status random_b64(char out[48])
{
    uint8_t raw[32];
    size_t n = 0;
    kamak_status st = kamak__os_random(raw, sizeof raw);
    if (st == KAMAK_OK) {
        st = kamak__base64_encode(raw, sizeof raw, KAMAK__B64_URL_NOPAD, out, 48, &n);
    }
    kamak__wipe(raw, sizeof raw);
    return st;
}

/* The authorization code grant with PKCE, requesting @p scope (empty: none). */
static kamak_status code_flow(oc *c, oc_bind *b, kamak_str scope)
{
    oc_reg *r = NULL;
    kamak_status st = client_for(c, b, &r);
    if (st != KAMAK_OK) {
        return st;
    }
    char verifier[48], state[48], challenge[48];
    uint8_t digest[KAMAK__SHA256_BYTES];
    size_t n = 0;
    st = random_b64(verifier);
    if (st == KAMAK_OK) {
        st = random_b64(state);
    }
    if (st == KAMAK_OK) {
        kamak__sha256(verifier, strlen(verifier), digest);
        st = kamak__base64_encode(digest, sizeof digest, KAMAK__B64_URL_NOPAD, challenge,
                                  sizeof challenge, &n);
    }
    if (st != KAMAK_OK) {
        return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_UNAUTHORIZED;
    }
    kamak__buf url, code, form;
    kamak__buf_init(&url, c->alloc, 0);
    kamak__buf_init(&code, c->alloc, 0);
    kamak__buf_init(&form, c->alloc, 0);
    char *redirect = kamak__malloc(c->alloc, OC_MAX_CALLBACK);
    bool ok = redirect != NULL && catc(&url, b->as.authorize) &&
              kamak__buf_append_byte(&url, strchr(b->as.authorize, '?') != NULL ? '&' : '?') ==
                  KAMAK_OK &&
              param(&url, "response_type", KAMAK_STR("code")) &&
              param(&url, "client_id", kamak_str_from_cstr(r->client_id)) &&
              param(&url, "redirect_uri", kamak_str_from_cstr(c->redirect_uri)) &&
              param(&url, "code_challenge", kamak_str_from_cstr(challenge)) &&
              param(&url, "code_challenge_method", KAMAK_STR("S256")) &&
              param(&url, "state", kamak_str_from_cstr(state)) &&
              param(&url, "resource", kamak_str_from_cstr(b->resource)) &&
              (scope.len == 0 || param(&url, "scope", scope));
    if (!ok) {
        st = KAMAK_ERR_NO_MEMORY;
    } else {
        redirect[0] = '\0';
        st = c->o.authorize(c->o.user, url.data, c->redirect_uri, redirect, OC_MAX_CALLBACK);
        if (st != KAMAK_OK) {
            say(c, "authorization abandoned: %s", kamak_status_str(st));
            st = KAMAK_ERR_UNAUTHORIZED;
        } else if (memchr(redirect, '\0', OC_MAX_CALLBACK) == NULL) {
            say(c, "the redirect URL is too long");
            st = KAMAK_ERR_UNAUTHORIZED;
        } else {
            st = check_redirect(c, b, redirect, state, &code);
        }
    }
    if (st == KAMAK_OK) {
        st = param(&form, "grant_type", KAMAK_STR("authorization_code")) &&
                     param(&form, "code", buf_str(&code)) &&
                     param(&form, "redirect_uri", kamak_str_from_cstr(c->redirect_uri)) &&
                     param(&form, "code_verifier", kamak_str_from_cstr(verifier)) &&
                     param(&form, "resource", kamak_str_from_cstr(b->resource))
                 ? token_request(c, b, r, &form, true)
                 : KAMAK_ERR_NO_MEMORY;
    }
    if (st == KAMAK_OK) {
        b->asked = b->gen;
        char *s = scope.len != 0 ? dup_str(c, scope) : NULL;
        drop(c, &b->scope);
        b->scope = s; /* best effort: without it, a step-up asks for less */
        persist(c, b);
    }
    kamak__wipe(verifier, sizeof verifier);
    kamak__wipe(state, sizeof state);
    kamak__free(c->alloc, redirect);
    kamak__buf_dispose(&url);
    kamak__buf_dispose(&code);
    kamak__buf_dispose(&form);
    return st;
}

/* Adds offline_access when wanted and offered (SEP-2207). */
static bool want_offline(oc *c, const oc_bind *b, kamak__buf *scope)
{
    bool ok = true;
    if (c->o.offline_access && listed(b->as.scopes, "offline_access")) {
        (void)add_scopes(scope, KAMAK_STR("offline_access"), &ok);
    }
    return ok;
}

/* Discovery, then the code flow for the challenge's scope (or the metadata's). */
static kamak_status full_flow(oc *c, oc_bind *b, const kamak__bearer_challenge *ch)
{
    kamak_status st = discover(c, b, ch->resource_metadata);
    if (st != KAMAK_OK) {
        return st;
    }
    kamak__buf scope;
    kamak__buf_init(&scope, c->alloc, 0);
    bool ok = true;
    if (ch->scope.len != 0 && scopes_valid(ch->scope)) {
        (void)add_scopes(&scope, ch->scope, &ok);
    } else if (b->prm_scopes != NULL) {
        (void)add_scopes(&scope, kamak_str_from_cstr(b->prm_scopes), &ok);
    }
    if (b->scope != NULL) {
        /* Keep what was granted (dropped when the authorization server changed). */
        (void)add_scopes(&scope, kamak_str_from_cstr(b->scope), &ok);
    }
    ok = ok && want_offline(c, b, &scope);
    st = ok ? code_flow(c, b, buf_str(&scope)) : KAMAK_ERR_NO_MEMORY;
    kamak__buf_dispose(&scope);
    return st;
}

/* 403 insufficient_scope: authorize again for the union of scopes, if it grows (SEP-2350). */
static kamak_status step_up(oc *c, oc_bind *b, const kamak__bearer_challenge *ch)
{
    if (!ci_eq(ch->error, KAMAK_STR("insufficient_scope")) || ch->scope.len == 0 ||
        !scopes_valid(ch->scope)) {
        say(c, "%s refused the request (403)", b->server);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    if (b->as.issuer == NULL || b->resource == NULL) {
        kamak_status st = discover(c, b, ch->resource_metadata);
        if (st != KAMAK_OK) {
            return st;
        }
    }
    kamak__buf scope;
    kamak__buf_init(&scope, c->alloc, 0);
    bool ok = true;
    if (b->scope != NULL) {
        (void)add_scopes(&scope, kamak_str_from_cstr(b->scope), &ok);
    }
    size_t added = add_scopes(&scope, ch->scope, &ok);
    kamak_status st;
    if (!ok) {
        st = KAMAK_ERR_NO_MEMORY;
    } else if (added == 0) {
        say(c, "%s still requires scope \"%.*s\", which was granted: not asking again", b->server,
            (int)ch->scope.len, ch->scope.ptr);
        st = KAMAK_ERR_UNAUTHORIZED;
    } else {
        st = want_offline(c, b, &scope) ? code_flow(c, b, buf_str(&scope)) : KAMAK_ERR_NO_MEMORY;
    }
    kamak__buf_dispose(&scope);
    return st;
}

static kamak_status outcome(kamak_status st)
{
    return st == KAMAK_OK || st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_UNAUTHORIZED;
}

const char *kamak__oauth_token(kamak_oauth_client *c, const char *server_url, uint64_t *gen)
{
    oc_bind *b = c != NULL && server_url != NULL ? find_bind(c, server_url) : NULL;
    if (b != NULL && !b->secure) {
        b = NULL; /* never over cleartext (RFC 6750 §5.3) */
    }
    *gen = b != NULL && b->token != NULL ? b->gen : 0;
    return b != NULL ? b->token : NULL;
}

static void free_client(oc *c);

/* Ends a flow; a client destroyed from one of its callbacks is freed here. */
static kamak_status leave(oc *c, kamak_status st)
{
    if (--c->busy == 0 && c->doomed) {
        free_client(c);
    }
    return st;
}

static kamak_status challenge(oc *c, const char *server_url, int http_status, kamak_str header,
                              uint64_t gen, unsigned attempt)
{
    oc_bind *b = bind_for(c, server_url);
    if (b == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (b->token != NULL && b->gen != gen) {
        return KAMAK_OK; /* a newer token arrived meanwhile: try it first */
    }
    if (attempt > 0 && b->asked != 0 && b->asked == gen) {
        /* The user just authorized this request, and the server refused the token. */
        say(c, "%s refused the token just authorized (HTTP %d): not asking again", b->server,
            http_status);
        return KAMAK_ERR_UNAUTHORIZED;
    }
    kamak__bearer_challenge ch;
    kamak__oauth_parse_challenge(header, &ch);
    if (http_status == 403) {
        return outcome(step_up(c, b, &ch));
    }
    if (attempt == 0 && b->refresh != NULL && b->issuer != NULL && b->resource != NULL) {
        kamak_status st = refresh(c, b);
        if (st != KAMAK_ERR_UNAUTHORIZED) {
            return outcome(st); /* refused tokens only: an unreachable server is no reason to ask */
        }
    }
    return outcome(full_flow(c, b, &ch));
}

kamak_status kamak__oauth_challenge(kamak_oauth_client *c, const char *server_url, int http_status,
                                    kamak_str header, uint64_t gen, unsigned attempt)
{
    if (c->busy != 0) {
        return KAMAK_ERR_UNAUTHORIZED; /* a transport polled from one of this client's callbacks */
    }
    c->busy++;
    return leave(c, challenge(c, server_url, http_status, header, gen, attempt));
}

kamak_status kamak_oauth_client_authorize(kamak_oauth_client *c, const char *server_url)
{
    if (c == NULL || server_url == NULL || c->busy != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    oc_bind *b = bind_for(c, server_url);
    if (b == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak__bearer_challenge none = {0};
    c->busy++;
    return leave(c, outcome(full_flow(c, b, &none)));
}

/* ---- Restoring saved state ---------------------------------------------------------------- */

static bool opt_token_valid(const char *t)
{
    return t == NULL || token_valid(kamak_str_from_cstr(t));
}

kamak_status kamak_oauth_client_set_tokens(kamak_oauth_client *c, const kamak_oauth_tokens *tokens)
{
    if (c == NULL || c->busy != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!KAMAK__OPTS_VALID(tokens, kamak_oauth_tokens)) {
        return KAMAK__OPTS_ERROR(tokens, kamak_oauth_tokens);
    }
    /* Only the struct_size bytes the caller has are read; later fields keep their defaults. */
    kamak_oauth_tokens copy = KAMAK_OAUTH_TOKENS_INIT;
    memcpy(&copy, tokens, tokens->struct_size);
    const kamak_oauth_tokens *t = &copy;
    if (t->server_url == NULL || t->server_url[0] == '\0') {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (t->access_token == NULL && t->refresh_token == NULL) {
        oc_bind *b = find_bind(c, t->server_url);
        if (b != NULL) {
            drop(c, &b->token);
            drop(c, &b->refresh);
            drop(c, &b->scope);
            b->expires = 0;
        }
        return KAMAK_OK;
    }
    oc_url iu;
    if (t->resource == NULL || t->issuer == NULL ||
        !kamak__oauth_resource_covers(kamak_str_from_cstr(t->resource),
                                      kamak_str_from_cstr(t->server_url)) ||
        !url_secure(kamak_str_from_cstr(t->server_url), NULL, true) ||
        !url_secure(kamak_str_from_cstr(t->issuer), &iu, url_local(t->server_url)) ||
        iu.has_query || (t->scope != NULL && !scopes_valid(kamak_str_from_cstr(t->scope))) ||
        !opt_token_valid(t->access_token) || !opt_token_valid(t->refresh_token)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    char *res = dup_c(c, t->resource);
    char *iss = dup_c(c, t->issuer);
    char *scope = t->scope != NULL && t->scope[0] != '\0' ? dup_c(c, t->scope) : NULL;
    char *tok = dup_c(c, t->access_token);
    char *ref = dup_c(c, t->refresh_token);
    oc_bind *b = res != NULL && iss != NULL ? bind_for(c, t->server_url) : NULL;
    if (b == NULL || (t->scope != NULL && t->scope[0] != '\0' && scope == NULL) ||
        (t->access_token != NULL && tok == NULL) || (t->refresh_token != NULL && ref == NULL)) {
        kamak__free(c->alloc, res);
        kamak__free(c->alloc, iss);
        kamak__free(c->alloc, scope);
        kamak__free(c->alloc, tok);
        kamak__free(c->alloc, ref);
        return KAMAK_ERR_NO_MEMORY;
    }
    if (b->as.issuer != NULL && strcmp(b->as.issuer, iss) != 0) {
        as_clear(c, &b->as);
    }
    drop(c, &b->resource);
    drop(c, &b->issuer);
    drop(c, &b->scope);
    drop(c, &b->token);
    drop(c, &b->refresh);
    b->resource = res;
    b->issuer = iss;
    b->scope = scope;
    b->token = tok;
    b->refresh = ref;
    b->expires = tok != NULL ? t->expires_at : 0;
    b->gen = ++c->gen;
    return KAMAK_OK;
}

kamak_status kamak_oauth_client_set_registration(kamak_oauth_client *c,
                                                 const kamak_oauth_credentials *registration)
{
    if (c == NULL || c->busy != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_oauth_credentials k;
    KAMAK__TRY(credentials_read(registration, &k));
    const kamak_oauth_credentials *r = &k;
    oc_reg *added = NULL;
    kamak_status st = add_reg(c, r->issuer, kamak_str_from_cstr(r->client_id),
                              r->client_secret != NULL ? kamak_str_from_cstr(r->client_secret)
                                                       : (kamak_str){NULL, 0},
                              r->token_endpoint_auth_method, &added);
    if (st != KAMAK_OK) {
        return st;
    }
    /* The new one is first in the list: unlink and free any older one for the issuer. */
    for (oc_reg **pp = &added->next; *pp != NULL;) {
        oc_reg *old = *pp;
        if (strcmp(old->issuer, r->issuer) == 0) {
            *pp = old->next;
            reg_free(c, old);
        } else {
            pp = &old->next;
        }
    }
    return KAMAK_OK;
}

/* ---- Lifecycle ------------------------------------------------------------------------------ */

static void free_client(oc *c)
{
    while (c->regs != NULL) {
        oc_reg *r = c->regs;
        c->regs = r->next;
        reg_free(c, r);
    }
    while (c->binds != NULL) {
        oc_bind *b = c->binds;
        c->binds = b->next;
        bind_free(c, b);
    }
    drop(c, &c->redirect_uri);
    drop(c, &c->client_metadata_url);
    drop(c, &c->client_name);
    drop(c, &c->ca_file);
    const kamak_allocator *base = c->base;
    kamak__free(base, c);
}

void kamak_oauth_client_destroy(kamak_oauth_client *c)
{
    if (c == NULL) {
        return;
    }
    if (c->busy != 0) {
        c->doomed = true; /* from a callback: the flow frees it on its way out */
        return;
    }
    free_client(c);
}

kamak_status kamak_oauth_client_create(const kamak_oauth_client_options *options,
                                       kamak_oauth_client **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (!KAMAK__OPTS_VALID(options, kamak_oauth_client_options)) {
        return KAMAK__OPTS_ERROR(options, kamak_oauth_client_options);
    }
    /* Only the struct_size bytes the caller has are read; later fields keep their defaults. */
    kamak_oauth_client_options o = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
    memcpy(&o, options, options->struct_size);
    if (o.redirect_uri == NULL || o.authorize == NULL ||
        (o.credential_count != 0 && o.credentials == NULL)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!redirect_uri_valid(o.redirect_uri) ||
        (o.client_metadata_url != NULL &&
         !url_secure(kamak_str_from_cstr(o.client_metadata_url), NULL, true))) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < o.credential_count; i++) {
        kamak_oauth_credentials k;
        KAMAK__TRY(credentials_read(o.credentials[i], &k));
    }
    const kamak_allocator *base = kamak_allocator_default();
    oc *c = kamak__calloc(base, 1, sizeof *c);
    if (c == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    c->base = base;
    c->wipe = (kamak_allocator){w_alloc, w_realloc, w_free, NULL};
    c->alloc = &c->wipe;
    c->o = o;
    c->o.credentials = NULL;
    c->o.credential_count = 0;
    c->redirect_uri = dup_c(c, o.redirect_uri);
    c->client_metadata_url = dup_c(c, o.client_metadata_url);
    c->client_name = dup_c(c, o.client_name != NULL ? o.client_name : "libkamak");
    c->ca_file = dup_c(c, o.ca_file);
    kamak_status st = c->redirect_uri != NULL && c->client_name != NULL &&
                              (o.client_metadata_url == NULL || c->client_metadata_url != NULL) &&
                              (o.ca_file == NULL || c->ca_file != NULL)
                          ? KAMAK_OK
                          : KAMAK_ERR_NO_MEMORY;
    for (size_t i = o.credential_count; st == KAMAK_OK && i-- > 0;) {
        kamak_oauth_credentials copy;
        (void)credentials_read(o.credentials[i], &copy); /* checked above */
        const kamak_oauth_credentials *k = &copy;
        oc_reg *r = NULL;
        st = add_reg(c, k->issuer, kamak_str_from_cstr(k->client_id),
                     k->client_secret != NULL ? kamak_str_from_cstr(k->client_secret)
                                              : (kamak_str){NULL, 0},
                     k->token_endpoint_auth_method, &r);
    }
    if (st != KAMAK_OK) {
        kamak_oauth_client_destroy(c);
        return st;
    }
    *out = c;
    return KAMAK_OK;
}

#endif /* KAMAK_HAS_HTTP_CLIENT */
