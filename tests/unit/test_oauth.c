/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The OAuth client: its parsers, and the whole flow over loopback against the
 * library's own resource server and a minimal authorization server.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#endif

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "crypto.h"
#include "kamak/client.h"
#include "kamak/http.h"
#include "kamak/http_client.h"
#include "kamak/oauth.h"
#include "kamak/server.h"
#include "oauth_internal.h"
#include "sys.h"
#include "utest.h"

#if !defined(_WIN32)
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

/* ---- Parsers -------------------------------------------------------------------------- */

static bool view_is(kamak_str v, const char *want)
{
    return kamak_str_eq(v, kamak_str_from_cstr(want));
}

UTEST(oauth, parses_bearer_challenges)
{
    kamak__bearer_challenge ch;
    kamak__oauth_parse_challenge(
        KAMAK_STR("Bearer resource_metadata=\"https://a.example/.well-known/x\", scope=\"a b\""),
        &ch);
    EXPECT_TRUE(ch.found);
    EXPECT_TRUE(view_is(ch.resource_metadata, "https://a.example/.well-known/x"));
    EXPECT_TRUE(view_is(ch.scope, "a b"));
    EXPECT_EQ((size_t)0, ch.error.len);

    /* Another scheme first (with token68), case-insensitive names, a token value. */
    kamak__oauth_parse_challenge(
        KAMAK_STR("Basic YWxhZGRpbjpvcGVuc2VzYW1l==, bearer Error=insufficient_scope ,SCOPE=\"x\""),
        &ch);
    EXPECT_TRUE(ch.found);
    EXPECT_TRUE(view_is(ch.error, "insufficient_scope"));
    EXPECT_TRUE(view_is(ch.scope, "x"));

    /* Parameters of a later challenge are not the Bearer one's. */
    kamak__oauth_parse_challenge(KAMAK_STR("Bearer realm=\"r\", DPoP scope=\"other\""), &ch);
    EXPECT_TRUE(ch.found);
    EXPECT_EQ((size_t)0, ch.scope.len);

    /* An escaped value is ignored; the first occurrence wins. */
    kamak__oauth_parse_challenge(KAMAK_STR("Bearer scope=\"a\\\"b\", scope=\"c\", scope=\"d\""),
                                 &ch);
    EXPECT_TRUE(view_is(ch.scope, "c"));

    kamak__oauth_parse_challenge(KAMAK_STR("Basic realm=\"x\""), &ch);
    EXPECT_FALSE(ch.found);
    kamak__oauth_parse_challenge(KAMAK_STR("Bearer scope=\"unterminated"), &ch);
    EXPECT_TRUE(ch.found);
    EXPECT_EQ((size_t)0, ch.scope.len);
    kamak__oauth_parse_challenge(KAMAK_STR(""), &ch);
    EXPECT_FALSE(ch.found);
}

UTEST(oauth, resource_must_name_the_server)
{
    static const struct {
        const char *resource, *server;
        bool ok;
    } cases[] = {
        {"https://a.example/mcp", "https://a.example/mcp", true},
        {"https://a.example", "https://a.example/mcp", true},
        {"https://a.example/", "https://a.example/mcp", true},
        {"HTTPS://A.EXAMPLE:443/mcp", "https://a.example/mcp", true},
        {"https://a.example/mcp", "https://a.example/mcp/sub", true},
        {"https://a.example/mc", "https://a.example/mcp", false},
        {"https://a.example/mcp/sub", "https://a.example/mcp", false},
        {"https://evil.example/mcp", "https://a.example/mcp", false},
        {"http://a.example/mcp", "https://a.example/mcp", false},
        {"https://a.example:8443/mcp", "https://a.example/mcp", false},
        {"https://a.example/mcp#f", "https://a.example/mcp", false},
        {"https://a.example/mcp?t=1", "https://a.example/mcp", false},
        {"https://a.example/mcp?t=1", "https://a.example/mcp?t=1", true},
        {"https://u@a.example/mcp", "https://a.example/mcp", false},
        {"mcp", "https://a.example/mcp", false},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        EXPECT_EQ(cases[i].ok, kamak__oauth_resource_covers(kamak_str_from_cstr(cases[i].resource),
                                                            kamak_str_from_cstr(cases[i].server)));
    }
}

#if !KAMAK_HAS_HTTP_CLIENT

UTEST(oauth, unavailable_without_libcurl)
{
    kamak_oauth_client_options o = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
    kamak_oauth_client *oc = NULL;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_client_create(&o, &oc));
}

#else

/* ---- A minimal authorization server ----------------------------------------------------- */

#  if defined(_WIN32)
typedef SOCKET tsock;
#    define TBAD INVALID_SOCKET
static void tclose(tsock s)
{
    closesocket(s);
}
#  else
typedef int tsock;
#    define TBAD (-1)
static void tclose(tsock s)
{
    close(s);
}
#  endif

typedef struct as_state {
    tsock listener;
    uint16_t port;
    atomic_int stop;
    atomic_int registrations;
    atomic_int code_grants;
    atomic_int refresh_grants;
    atomic_int bad_requests; /* token requests without PKCE or resource */
} as_state;

static as_state g_as;
static char g_resource[96]; /* the MCP server's resource identifier */

/* The code_challenge of the last authorization request, published by g_challenge_seq. */
static char g_challenge[64];
static atomic_int g_challenge_seq;
static atomic_int g_as_no_rfc9207; /* the authorization server does not advertise iss */

static void save_challenge(const char *challenge)
{
    (void)snprintf(g_challenge, sizeof g_challenge, "%s", challenge);
    atomic_fetch_add(&g_challenge_seq, 1);
}

/* Whether the form in @p req has a code_verifier whose S256 is the saved challenge (RFC 7636). */
static bool pkce_ok(const char *req)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char *body = strstr(req, "\r\n\r\n");
    const char *v = body != NULL ? strstr(body, "code_verifier=") : NULL;
    if (v == NULL || atomic_load(&g_challenge_seq) == 0) {
        return false;
    }
    v += 14;
    uint8_t h[KAMAK__SHA256_BYTES];
    kamak__sha256(v, strcspn(v, "&"), h);
    char want[48];
    size_t n = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < sizeof h; i++) {
        acc = (acc << 8) | h[i];
        for (bits += 8; bits >= 6; bits -= 6) {
            want[n++] = b64[(acc >> (bits - 6)) & 63];
        }
    }
    if (bits > 0) {
        want[n++] = b64[(acc << (6 - bits)) & 63];
    }
    want[n] = '\0';
    return strcmp(want, g_challenge) == 0;
}

static tsock listen_loopback(uint16_t *port)
{
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == TBAD) {
        return TBAD;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 8) != 0 ||
        getsockname(s, (struct sockaddr *)&a, &len) != 0) {
        tclose(s);
        return TBAD;
    }
    *port = ntohs(a.sin_port);
    return s;
}

/* Wakes the accept() of serve_as() so that it sees the stop flag. */
static void wake(uint16_t port)
{
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == TBAD) {
        return;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    (void)connect(s, (struct sockaddr *)&a, sizeof a);
    tclose(s);
}

static void reply(tsock s, int status, const char *json)
{
    char head[256];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d X\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                     status, strlen(json));
    (void)send(s, head, n, 0);
    (void)send(s, json, (int)strlen(json), 0);
}

/* Reads one request (head and Content-Length body) into buf. */
static bool read_request(tsock s, char *buf, size_t cap)
{
    size_t len = 0;
    buf[0] = '\0';
    char *body = NULL;
    size_t want = 0;
    for (;;) {
        if (body == NULL && (body = strstr(buf, "\r\n\r\n")) != NULL) {
            body += 4;
            const char *cl = strstr(buf, "Content-Length: ");
            want = cl != NULL ? (size_t)strtoul(cl + 16, NULL, 10) : 0;
        }
        if (body != NULL && len - (size_t)(body - buf) >= want) {
            return true;
        }
        if (len + 1 >= cap) {
            return false;
        }
        long n = (long)recv(s, buf + len, (int)(cap - 1 - len), 0);
        if (n <= 0) {
            return false;
        }
        len += (size_t)n;
        buf[len] = '\0';
    }
}

static void serve_as(void *arg)
{
    (void)arg;
    static char req[8192];
    char json[1024];
    char issuer[64];
    (void)snprintf(issuer, sizeof issuer, "http://127.0.0.1:%u", (unsigned)g_as.port);
    while (!atomic_load(&g_as.stop)) {
        tsock s = accept(g_as.listener, NULL, NULL);
        if (s == TBAD) {
            break;
        }
        if (atomic_load(&g_as.stop) || !read_request(s, req, sizeof req)) {
            tclose(s);
            continue;
        }
        if (strncmp(req, "GET /.well-known/oauth-authorization-server ", 44) == 0) {
            (void)snprintf(json, sizeof json,
                           "{\"issuer\":\"%s\",\"authorization_endpoint\":\"%s/authorize\","
                           "\"token_endpoint\":\"%s/token\",\"registration_endpoint\":\"%s/"
                           "register\",\"code_challenge_methods_supported\":[\"S256\"],"
                           "\"token_endpoint_auth_methods_supported\":[\"none\"]%s}",
                           issuer, issuer, issuer, issuer,
                           atomic_load(&g_as_no_rfc9207) != 0
                               ? ""
                               : ",\"authorization_response_iss_parameter_supported\":true");
            reply(s, 200, json);
        } else if (strncmp(req, "POST /register ", 15) == 0) {
            atomic_fetch_add(&g_as.registrations, 1);
            reply(s, 201, "{\"client_id\":\"dyn-1\",\"token_endpoint_auth_method\":\"none\"}");
        } else if (strncmp(req, "POST /token ", 12) == 0 &&
                   strstr(req, "grant_type=authorization_code") != NULL) {
            if (strstr(req, "code=the-code") == NULL || !pkce_ok(req) ||
                strstr(req, "client_id=dyn-1") == NULL || strstr(req, "resource=") == NULL) {
                atomic_fetch_add(&g_as.bad_requests, 1);
                reply(s, 400, "{\"error\":\"invalid_grant\"}");
            } else if (atomic_fetch_add(&g_as.code_grants, 1) == 0) {
                reply(s, 200,
                      "{\"access_token\":\"tok-1\",\"token_type\":\"Bearer\","
                      "\"refresh_token\":\"ref-1\",\"expires_in\":3600}");
            } else {
                reply(s, 200, "{\"access_token\":\"tok-3\",\"token_type\":\"Bearer\"}");
            }
        } else if (strncmp(req, "POST /token ", 12) == 0 &&
                   strstr(req, "grant_type=refresh_token&refresh_token=ref-1") != NULL) {
            atomic_fetch_add(&g_as.refresh_grants, 1);
            reply(s, 200, "{\"access_token\":\"tok-2\",\"token_type\":\"bearer\"}");
        } else if (strncmp(req, "POST /token ", 12) == 0 &&
                   strstr(req, "refresh_token=ref-busy") != NULL) {
            reply(s, 503, "{}"); /* a transient failure */
        } else if (strncmp(req, "POST /token ", 12) == 0 &&
                   strstr(req, "grant_type=refresh_token") != NULL) {
            reply(s, 400, "{\"error\":\"invalid_grant\"}");
        } else {
            reply(s, 404, "{\"error\":\"not_found\"}");
        }
        tclose(s);
    }
}

/* ---- The protected MCP server ------------------------------------------------------------ */

static atomic_int g_revoked;    /* tok-1 no longer accepted */
static atomic_int g_refuse_all; /* no token accepted */

static kamak_status verify(void *ctx, kamak_str token, kamak_auth_grant *g)
{
    (void)ctx;
    const char *scopes = NULL;
    if (atomic_load(&g_refuse_all)) {
        scopes = NULL;
    } else if (kamak_str_eq(token, KAMAK_STR("tok-1")) && !atomic_load(&g_revoked)) {
        scopes = "mcp:tools";
    } else if (kamak_str_eq(token, KAMAK_STR("tok-2"))) {
        scopes = "mcp:tools";
    } else if (kamak_str_eq(token, KAMAK_STR("tok-3"))) {
        scopes = "mcp:tools mcp:admin";
    }
    if (scopes == NULL) {
        return KAMAK_ERR_NOT_FOUND;
    }
    if (kamak_auth_grant_set_subject(g, KAMAK_STR("alice")) != KAMAK_OK ||
        kamak_auth_grant_add_audience(g, kamak_str_from_cstr(g_resource)) != KAMAK_OK ||
        kamak_auth_grant_add_scopes(g, kamak_str_from_cstr(scopes)) != KAMAK_OK) {
        return KAMAK_ERR_INTERNAL;
    }
    return KAMAK_OK;
}

static kamak_status op_scopes(void *ctx, kamak_str method, kamak_str name, const kamak_str **scopes,
                              size_t *count)
{
    (void)ctx;
    static const kamak_str admin[] = {KAMAK_STR_INIT("mcp:admin")};
    if (kamak_str_eq(method, KAMAK_STR("tools/call")) && kamak_str_eq(name, KAMAK_STR("admin"))) {
        *scopes = admin;
        *count = 1;
    }
    return KAMAK_OK;
}

static kamak_status h_whoami(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, kamak_call_principal(call));
}

static kamak_status h_admin(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, kamak_call_has_scope(call, KAMAK_STR("mcp:admin"))
                                         ? KAMAK_STR("admin")
                                         : KAMAK_STR("not admin"));
}

static kamak_server *make_server(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("protected");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return NULL;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("whoami");
    t.fn = h_whoami;
    kamak_status st = kamak_server_add_tool(srv, &t);
    t.name = KAMAK_STR("admin");
    t.fn = h_admin;
    if (st == KAMAK_OK) {
        st = kamak_server_add_tool(srv, &t);
    }
    if (st == KAMAK_OK) {
        st = kamak_server_start(srv);
    }
    if (st != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

static void run_server(void *arg)
{
    if (kamak_http_server_run(arg) != KAMAK_OK) {
        return;
    }
}

/* ---- The client side ----------------------------------------------------------------------- */

static int g_authorizations;
static char g_last_scope[128];
static kamak_status g_authorize_result;
static kamak_oauth_client *g_reenter; /* set: approve() calls back into this client */
static kamak_status g_reenter_status;

/* How approve() spoils its redirect or the PKCE exchange that follows, to test the checks. */
typedef enum {
    SPOIL_NONE,
    SPOIL_STATE,       /* a state from another flow */
    SPOIL_STATE_TWICE, /* the right state, and a second one */
    SPOIL_ISS,         /* an iss naming another issuer */
    SPOIL_NO_ISS,      /* no iss */
    SPOIL_CHALLENGE,   /* the authorization server keeps a different challenge */
} spoil_mode;
static spoil_mode g_spoil;

/* The value of query parameter @p name in @p url (still percent-encoded). */
static bool query_param(const char *url, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name);
    for (const char *p = strchr(url, '?'); p != NULL; p = strchr(p + 1, '&')) {
        if (strncmp(p + 1, name, nl) == 0 && p[1 + nl] == '=') {
            size_t vl = strcspn(p + 2 + nl, "&#");
            if (vl >= cap) {
                return false;
            }
            memcpy(out, p + 2 + nl, vl);
            out[vl] = '\0';
            return true;
        }
    }
    return false;
}

/* The user approves at once: the authorization server's redirect, built here. */
static kamak_status approve(void *user, const char *url, const char *redirect_uri, char *out,
                            size_t cap)
{
    (void)user;
    g_authorizations++;
    char state[64], method[16], resource[128];
    if (!query_param(url, "state", state, sizeof state) ||
        !query_param(url, "code_challenge_method", method, sizeof method) ||
        strcmp(method, "S256") != 0 || !query_param(url, "code_challenge", out, cap) ||
        !query_param(url, "resource", resource, sizeof resource)) {
        return KAMAK_ERR_PROTOCOL;
    }
    if (g_spoil == SPOIL_CHALLENGE) {
        out[0] = out[0] == 'A' ? 'B' : 'A';
    }
    save_challenge(out);
    if (!query_param(url, "scope", g_last_scope, sizeof g_last_scope)) {
        g_last_scope[0] = '\0';
    }
    if (g_authorize_result != KAMAK_OK) {
        return g_authorize_result;
    }
    if (g_reenter != NULL) {
        kamak_oauth_credentials r = {(uint32_t)sizeof(kamak_oauth_credentials),
                                     "https://as.example", "id", NULL, NULL};
        g_reenter_status = kamak_oauth_client_set_registration(g_reenter, &r);
        kamak_oauth_client_destroy(g_reenter); /* deferred until the flow returns */
        g_reenter = NULL;
    }
    const char *extra = g_spoil == SPOIL_STATE_TWICE ? "&state=other" : "";
    if (g_spoil == SPOIL_STATE) {
        state[0] = state[0] == 'A' ? 'B' : 'A';
    }
    unsigned iss_port = g_spoil == SPOIL_ISS ? (unsigned)g_as.port + 1u : (unsigned)g_as.port;
    int n =
        g_spoil == SPOIL_NO_ISS
            ? snprintf(out, cap, "%s?code=the-code&state=%s", redirect_uri, state)
            : snprintf(out, cap, "%s?code=the-code&state=%s&iss=http%%3A%%2F%%2F127.0.0.1%%3A%u%s",
                       redirect_uri, state, iss_port, extra);
    return n > 0 && (size_t)n < cap ? KAMAK_OK : KAMAK_ERR_BUFFER_TOO_SMALL;
}

/* The loopback helper's open_url: a browser in which the user approves at once. */
static kamak__thread g_browser;
static bool g_browser_running;
static uint16_t g_redirect_port;
static char g_redirect_target[256];
static int g_browser_status;

static void follow_redirect(void *arg)
{
    (void)arg;
    g_browser_status = -1;
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == TBAD) {
        return;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(g_redirect_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    char buf[2048];
    int n = snprintf(buf, sizeof buf, "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n",
                     g_redirect_target, (unsigned)g_redirect_port);
    if (connect(s, (struct sockaddr *)&a, sizeof a) == 0 && send(s, buf, n, 0) == n) {
        long got = (long)recv(s, buf, (int)sizeof buf - 1, 0);
        buf[got > 0 ? got : 0] = '\0';
        if (sscanf(buf, "HTTP/1.1 %d", &g_browser_status) != 1) {
            g_browser_status = -1;
        }
    }
    tclose(s);
}

static kamak_status open_in_browser(void *user, const char *url)
{
    (void)user;
    g_authorizations++;
    char state[64], challenge[64];
    if (!query_param(url, "state", state, sizeof state) ||
        !query_param(url, "code_challenge", challenge, sizeof challenge)) {
        return KAMAK_ERR_PROTOCOL;
    }
    save_challenge(challenge);
    (void)snprintf(g_redirect_target, sizeof g_redirect_target,
                   "/callback?code=the-code&state=%s&iss=http%%3A%%2F%%2F127.0.0.1%%3A%u", state,
                   (unsigned)g_as.port);
    g_browser_running = kamak__thread_create(&g_browser, follow_redirect, NULL) == KAMAK_OK;
    return g_browser_running ? KAMAK_OK : KAMAK_ERR_IO;
}

static char g_log[512];

static void on_log(void *user, const char *message)
{
    (void)user;
    (void)snprintf(g_log, sizeof g_log, "%s", message);
}

/* What the save callbacks were last given: the application's token store. */
typedef struct saved_state {
    int token_saves;
    int forgets;
    int registration_saves;
    char server_url[96], resource[96], issuer[64], scope[64], access[32], refresh[32];
    int64_t expires_at;
    char reg_issuer[64], client_id[32], method[32];
    bool reg_has_secret;
    int deprecations;
    kamak_deprecation deprecated;
} saved_state;

static saved_state g_saved;

static void copy_opt(char *dst, size_t cap, const char *src)
{
    (void)snprintf(dst, cap, "%s", src != NULL ? src : "");
}

static void save_tokens(void *user, const kamak_oauth_tokens *t)
{
    (void)user;
    g_saved.token_saves++;
    if (t->access_token == NULL && t->refresh_token == NULL) {
        g_saved.forgets++;
    }
    copy_opt(g_saved.server_url, sizeof g_saved.server_url, t->server_url);
    copy_opt(g_saved.resource, sizeof g_saved.resource, t->resource);
    copy_opt(g_saved.issuer, sizeof g_saved.issuer, t->issuer);
    copy_opt(g_saved.scope, sizeof g_saved.scope, t->scope);
    copy_opt(g_saved.access, sizeof g_saved.access, t->access_token);
    copy_opt(g_saved.refresh, sizeof g_saved.refresh, t->refresh_token);
    g_saved.expires_at = t->expires_at;
}

static void save_registration(void *user, const kamak_oauth_credentials *r)
{
    (void)user;
    g_saved.registration_saves++;
    copy_opt(g_saved.reg_issuer, sizeof g_saved.reg_issuer, r->issuer);
    copy_opt(g_saved.client_id, sizeof g_saved.client_id, r->client_id);
    copy_opt(g_saved.method, sizeof g_saved.method, r->token_endpoint_auth_method);
    g_saved.reg_has_secret = r->client_secret != NULL;
}

static void on_deprecation(void *user, kamak_deprecation feature, kamak_str detail)
{
    (void)user;
    (void)detail;
    g_saved.deprecations++;
    g_saved.deprecated = feature;
}

/* The saved tokens, with the access and refresh token replaced when given. */
static kamak_oauth_tokens saved_tokens(const char *access, const char *refresh)
{
    kamak_oauth_tokens t = {
        .struct_size = (uint32_t)sizeof t,
        .server_url = g_saved.server_url,
        .resource = g_saved.resource,
        .issuer = g_saved.issuer,
        .scope = g_saved.scope[0] != '\0' ? g_saved.scope : NULL,
        .access_token =
            access != NULL ? access : (g_saved.access[0] != '\0' ? g_saved.access : NULL),
        .refresh_token =
            refresh != NULL ? refresh : (g_saved.refresh[0] != '\0' ? g_saved.refresh : NULL),
        .expires_at = g_saved.expires_at,
    };
    return t;
}

static kamak_oauth_credentials saved_registration(void)
{
    kamak_oauth_credentials r = {(uint32_t)sizeof r, g_saved.reg_issuer, g_saved.client_id, NULL,
                                 g_saved.method[0] != '\0' ? g_saved.method : NULL};
    return r;
}

static kamak_client *connect_with(const char *url, kamak_oauth_client *oc)
{
    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.connect_timeout_ms = 2000;
    ho.oauth = oc;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    if (kamak_http_client_transport_create(&ho, &tr) != KAMAK_OK) {
        return NULL;
    }
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("oauth-test");
    o.info.version = KAMAK_STR("1");
    o.request_timeout_ms = 10000;
    kamak_client *c = NULL;
    return kamak_client_create(&o, &tr, &c) == KAMAK_OK ? c : NULL;
}

static kamak_status call(kamak_client *c, const char *tool, const char *want_text, int *http)
{
    kamak_client_request *rq = NULL;
    kamak_status st =
        kamak_client_call_tool(c, kamak_str_from_cstr(tool), KAMAK_STR(""), NULL, &rq);
    if (st != KAMAK_OK) {
        return st;
    }
    st = kamak_client_wait(rq);
    if (http != NULL) {
        *http = kamak_client_request_http_status(rq);
    }
    if (st == KAMAK_OK && want_text != NULL) {
        const kamak_json *content =
            kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("content"));
        kamak_str t = {NULL, 0};
        if (kamak_json_get_string(
                kamak_json_obj_get(kamak_json_arr_get(content, 0), KAMAK_STR("text")), &t) !=
                KAMAK_OK ||
            !kamak_str_eq(t, kamak_str_from_cstr(want_text))) {
            st = KAMAK_ERR_PROTOCOL;
        }
    }
    kamak_client_request_free(rq);
    return st;
}

UTEST(oauth, options_are_validated)
{
    kamak_oauth_client *oc = NULL;
    kamak_oauth_client_options o = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(NULL, &oc));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc)); /* no redirect */
    o.struct_size = (uint32_t)(sizeof o + 8); /* from a newer libkamak: refused as such */
    o.redirect_uri = NULL;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_client_create(&o, &oc));
    EXPECT_TRUE(oc == NULL);
    o.struct_size = (uint32_t)sizeof o;
    o.redirect_uri = "http://127.0.0.1:8765/callback";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc)); /* no authorize */
    o.authorize = approve;
    o.client_metadata_url = "http://client.example/metadata.json"; /* not https */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    o.client_metadata_url = NULL;
    o.redirect_uri = "http://127.0.0.1/callback#frag";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    o.redirect_uri = "http://app.example/callback"; /* plain http off loopback */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    o.redirect_uri = "HTTP://app.example/callback";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    o.redirect_uri = "/callback"; /* no scheme */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    {
        /* https, loopback http and private-use schemes are accepted. */
        static const char *const ok[] = {"https://app.example/callback",
                                         "http://localhost:8765/callback",
                                         "http://[::1]:8765/callback", "com.example.app:/callback"};
        for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++) {
            o.redirect_uri = ok[i];
            kamak_oauth_client *tmp = NULL;
            EXPECT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &tmp));
            kamak_oauth_client_destroy(tmp);
        }
    }
    o.redirect_uri = "http://127.0.0.1:8765/callback";
    kamak_oauth_credentials bad = {(uint32_t)sizeof(kamak_oauth_credentials), "https://as.example",
                                   NULL, NULL, NULL};
    const kamak_oauth_credentials *bad_list[] = {&bad};
    o.credentials = bad_list;
    o.credential_count = 1;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    kamak_oauth_credentials no_secret = {(uint32_t)sizeof(kamak_oauth_credentials),
                                         "https://as.example", "id", NULL, "client_secret_post"};
    const kamak_oauth_credentials *no_secret_list[] = {&no_secret};
    o.credentials = no_secret_list;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    kamak_oauth_credentials unknown = {(uint32_t)sizeof(kamak_oauth_credentials),
                                       "https://as.example", "id", "secret", "private_key_jwt"};
    const kamak_oauth_credentials *unknown_list[] = {&unknown};
    o.credentials = unknown_list;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_create(&o, &oc));
    kamak_oauth_credentials good = {(uint32_t)sizeof(kamak_oauth_credentials), "https://as.example",
                                    "id", "secret", NULL};
    const kamak_oauth_credentials *good_list[] = {&good};
    o.credentials = good_list;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&o, &oc));

    /* Restored state is checked the same way. */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_registration(oc, &bad));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_registration(oc, &no_secret));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_registration(NULL, &good));
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &good));
    /* Both structs are extensible: too small is invalid, larger than this build unsupported. */
    {
        struct {
            kamak_oauth_credentials k;
            char newer[8];
        } big = {good, {0}};
        big.k.struct_size = (uint32_t)sizeof big;
        EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_client_set_registration(oc, &big.k));
        kamak_oauth_credentials zero = good;
        zero.struct_size = 0;
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_registration(oc, &zero));
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_registration(oc, NULL));
        /* An older caller's struct ends before token_endpoint_auth_method: read as NULL. */
        kamak_oauth_credentials older = good;
        older.struct_size = (uint32_t)offsetof(kamak_oauth_credentials, token_endpoint_auth_method);
        older.token_endpoint_auth_method = "private_key_jwt"; /* past its end: not read */
        EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &older));
        kamak_oauth_tokens tz = KAMAK_OAUTH_TOKENS_INIT;
        tz.server_url = "https://mcp.example/api/mcp";
        tz.struct_size = 0;
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &tz));
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, NULL));
        struct {
            kamak_oauth_tokens t;
            char newer[8];
        } bigt = {KAMAK_OAUTH_TOKENS_INIT, {0}};
        bigt.t.server_url = "https://mcp.example/api/mcp";
        bigt.t.struct_size = (uint32_t)sizeof bigt;
        EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_client_set_tokens(oc, &bigt.t));
    }
    kamak_oauth_tokens t = {
        .struct_size = (uint32_t)sizeof t,
        .server_url = "https://mcp.example/api/mcp",
        .resource = "https://mcp.example/api",
        .issuer = "https://as.example",
        .scope = "mcp:tools",
        .access_token = "at",
        .refresh_token = "rt",
    };
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &t));
    t.resource = "https://mcp.example/other"; /* not a prefix of the server's path */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.resource = "https://mcp.example.evil/api"; /* another origin */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.resource = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.resource = "https://mcp.example/api";
    t.issuer = "http://as.example"; /* http off loopback */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.issuer = "http://127.0.0.1:9000"; /* loopback http, but the server is not on loopback */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.server_url = "http://mcp.example/api/mcp"; /* tokens never go over cleartext */
    t.resource = "http://mcp.example/api";
    t.issuer = "https://as.example";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.server_url = "http://127.0.0.1:9001/api/mcp"; /* loopback: both may be http */
    t.resource = "http://127.0.0.1:9001/api";
    t.issuer = "http://127.0.0.1:9000";
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &t));
    t.server_url = "https://mcp.example/api/mcp";
    t.resource = "https://mcp.example/api";
    t.issuer = "https://as.example";
    t.access_token = "a b";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.access_token = NULL; /* a refresh token alone is kept */
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &t));
    t.scope = "bad\"scope";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    t.server_url = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_set_tokens(oc, &t));
    kamak_oauth_tokens none = KAMAK_OAUTH_TOKENS_INIT;
    none.server_url = "https://mcp.example/api/mcp";
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &none)); /* forgets */
    none.server_url = "https://unknown.example/mcp";
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &none));
    /* Nothing listens on port 1: no metadata, no token. */
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, "http://127.0.0.1:1/mcp"));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_client_authorize(oc, NULL));
    /* A cleartext server off loopback: refused before any request. */
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, "http://mcp.example/mcp"));

    /* A transport with OAuth: https, or http on loopback only. */
    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.oauth = oc;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    ho.url = "http://mcp.example/mcp";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_client_transport_create(&ho, &tr));
    ho.url = "http://localhost:9/mcp";
    ASSERT_EQ(KAMAK_OK, kamak_http_client_transport_create(&ho, &tr));
    tr.destroy(tr.ctx);
    ho.oauth = NULL; /* without OAuth, cleartext is the application's choice */
    ho.url = "http://mcp.example/mcp";
    ASSERT_EQ(KAMAK_OK, kamak_http_client_transport_create(&ho, &tr));
    tr.destroy(tr.ctx);
    kamak_oauth_client_destroy(oc);
    kamak_oauth_client_destroy(NULL);
}

UTEST(oauth, authorizes_refreshes_and_steps_up_over_loopback)
{
    /* The MCP server's port is part of its resource identifier: find a free one first. */
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options so = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    so.workers = 2;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &so, &hs));
    uint16_t port = kamak_http_server_port(hs);
    kamak_http_server_destroy(hs);

    memset(&g_as, 0, sizeof g_as);
    g_as.listener = listen_loopback(&g_as.port);
    ASSERT_TRUE(g_as.listener != TBAD);
    char issuer[64];
    (void)snprintf(issuer, sizeof issuer, "http://127.0.0.1:%u", (unsigned)g_as.port);
    (void)snprintf(g_resource, sizeof g_resource, "http://127.0.0.1:%u/mcp", (unsigned)port);
    kamak_str servers[] = {kamak_str_from_cstr(issuer)};
    static const kamak_str supported[] = {KAMAK_STR_INIT("mcp:tools")};
    kamak_auth_resource_options a = KAMAK_AUTH_RESOURCE_OPTIONS_INIT;
    a.resource = kamak_str_from_cstr(g_resource);
    a.authorization_servers = servers;
    a.authorization_server_count = 1;
    a.scopes_supported = supported;
    a.scopes_supported_count = 1;
    a.verify = verify;
    a.operation_scopes = op_scopes;
    so.port = port;
    kamak_http_options ho = KAMAK_HTTP_OPTIONS_INIT;
    ho.auth = &a;
    so.http = &ho;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &so, &hs));
    kamak__thread th, as_th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&as_th, serve_as, NULL));

    /* Without authorization: refused, and no fallback to the legacy handshake. */
    kamak_client *plain = connect_with(g_resource, NULL);
    ASSERT_TRUE(plain != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(plain, NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_client_wait(rq));
    EXPECT_EQ(401, kamak_client_request_http_status(rq));
    kamak_client_request_free(rq);
    int http = 0;
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, call(plain, "whoami", NULL, &http)); /* never sent */
    kamak_client_destroy(plain);

    kamak_oauth_client_options oo = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
    oo.redirect_uri = "http://127.0.0.1:8765/callback";
    oo.authorize = approve;
    oo.log = on_log;
    oo.save_tokens = save_tokens;
    oo.save_registration = save_registration;
    oo.on_deprecation = on_deprecation;
    memset(&g_saved, 0, sizeof g_saved);
    kamak_oauth_client *oc = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    kamak_client *c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);

    /* 401: discovery, registration, the code flow; the request is sent again. */
    g_authorizations = 0;
    g_authorize_result = KAMAK_OK;
    EXPECT_EQ(KAMAK_OK, call(c, "whoami", "alice", NULL));
    EXPECT_EQ(1, g_authorizations);
    EXPECT_STREQ("mcp%3Atools", g_last_scope); /* scopes_supported: no scope in the challenge */
    EXPECT_EQ(1, atomic_load(&g_as.registrations));
    EXPECT_EQ(1, atomic_load(&g_as.code_grants));
    EXPECT_EQ(0, atomic_load(&g_as.bad_requests));
    /* The store was given the registration and the tokens. */
    EXPECT_EQ(1, g_saved.registration_saves);
    EXPECT_STREQ(issuer, g_saved.reg_issuer);
    EXPECT_STREQ("dyn-1", g_saved.client_id);
    EXPECT_STREQ("none", g_saved.method);
    EXPECT_FALSE(g_saved.reg_has_secret);
    /* Dynamic Client Registration is reported as deprecated. */
    EXPECT_EQ(1, g_saved.deprecations);
    EXPECT_EQ(KAMAK_DEPRECATION_DYNAMIC_CLIENT_REGISTRATION, g_saved.deprecated);
    EXPECT_EQ(1, g_saved.token_saves);
    EXPECT_STREQ(g_resource, g_saved.server_url);
    EXPECT_STREQ(g_resource, g_saved.resource);
    EXPECT_STREQ(issuer, g_saved.issuer);
    EXPECT_STREQ("mcp:tools", g_saved.scope);
    EXPECT_STREQ("tok-1", g_saved.access);
    EXPECT_STREQ("ref-1", g_saved.refresh);
    EXPECT_TRUE(g_saved.expires_at > (int64_t)time(NULL) + 3000);

    /* The token is revoked: the refresh token gets another, without the user. */
    atomic_store(&g_revoked, 1);
    EXPECT_EQ(KAMAK_OK, call(c, "whoami", "alice", NULL));
    EXPECT_EQ(1, g_authorizations);
    EXPECT_EQ(1, atomic_load(&g_as.refresh_grants));
    EXPECT_STREQ("tok-2", g_saved.access);
    EXPECT_STREQ("ref-1", g_saved.refresh); /* no new one issued: the old one is kept */
    EXPECT_EQ(0, g_saved.expires_at);

    /* 403 insufficient_scope: authorized again for the union of scopes. */
    EXPECT_EQ(KAMAK_OK, call(c, "admin", "admin", NULL));
    EXPECT_EQ(2, g_authorizations);
    EXPECT_STREQ("mcp%3Atools%20mcp%3Aadmin", g_last_scope);
    EXPECT_EQ(1, atomic_load(&g_as.registrations)); /* the registration is kept per issuer */
    EXPECT_STREQ("tok-3", g_saved.access);
    EXPECT_STREQ("", g_saved.refresh); /* a new grant without one drops the old grant's */
    EXPECT_STREQ("mcp:tools mcp:admin", g_saved.scope);
    EXPECT_EQ(0, g_saved.forgets);
    kamak_client_destroy(c);

    /* Another client, same OAuth client: the token is reused. */
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, call(c, "admin", "admin", NULL));
    EXPECT_EQ(2, g_authorizations);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /* A new OAuth client, as in the next run: the saved state is restored and used as is. */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    kamak_oauth_credentials reg = saved_registration();
    kamak_oauth_tokens restored = saved_tokens(NULL, NULL);
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &reg));
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &restored));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, call(c, "admin", "admin", NULL));
    EXPECT_EQ(2, g_authorizations);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /*
     * A restored access token that was revoked: the restored refresh token,
     * after fetching only the issuer's metadata, and with the restored
     * registration (no new registration, no user).
     */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    restored = saved_tokens("tok-1", "ref-1");
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &reg));
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &restored));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, call(c, "whoami", "alice", NULL));
    EXPECT_EQ(2, g_authorizations);
    EXPECT_EQ(2, atomic_load(&g_as.refresh_grants));
    EXPECT_EQ(1, atomic_load(&g_as.registrations));
    EXPECT_STREQ("tok-2", g_saved.access);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /* Both restored tokens refused: the store is told to forget them, then the user is asked. */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    restored = saved_tokens("tok-x", "ref-x");
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &reg));
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &restored));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, call(c, "admin", "admin", NULL));
    EXPECT_EQ(1, g_saved.forgets);
    EXPECT_EQ(3, g_authorizations);
    EXPECT_EQ(1, atomic_load(&g_as.registrations));
    EXPECT_STREQ("tok-3", g_saved.access);
    EXPECT_STREQ("mcp:tools mcp:admin", g_saved.scope); /* the restored scope was asked again */
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /*
     * The token endpoint fails (503): the refresh token is kept, not forgotten,
     * and the user is not asked, since the endpoint may come back.
     */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    restored = saved_tokens("tok-x", "ref-busy");
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_registration(oc, &reg));
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_set_tokens(oc, &restored));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, call(c, "admin", "admin", NULL));
    EXPECT_EQ(1, g_saved.forgets);
    EXPECT_EQ(3, g_authorizations);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);

    /* The loopback helper as the redirect URI and the authorize callback. */
    kamak_oauth_loopback_options lo = KAMAK_OAUTH_LOOPBACK_OPTIONS_INIT;
    lo.open_url = open_in_browser;
    lo.timeout_ms = 10000;
    kamak_oauth_loopback *lb = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_loopback_create(&lo, &lb));
    g_redirect_port = (uint16_t)strtoul(kamak_oauth_loopback_redirect_uri(lb) + 17, NULL, 10);
    kamak_oauth_client_options lbo = oo;
    lbo.redirect_uri = kamak_oauth_loopback_redirect_uri(lb);
    lbo.authorize = kamak_oauth_loopback_authorize;
    lbo.user = lb;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&lbo, &oc));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    EXPECT_EQ(KAMAK_OK, call(c, "whoami", "alice", NULL));
    if (g_browser_running) {
        kamak__thread_join(&g_browser);
        g_browser_running = false;
    }
    EXPECT_EQ(4, g_authorizations);
    EXPECT_EQ(200, g_browser_status);
    EXPECT_EQ(2, atomic_load(&g_as.registrations)); /* a new client, with the new redirect URI */
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);
    kamak_oauth_loopback_destroy(lb);

    /* A server that refuses every token: the user is asked once for the request, not three times.
     */
    atomic_store(&g_refuse_all, 1);
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    g_log[0] = '\0';
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, call(c, "whoami", NULL, &http));
    EXPECT_EQ(5, g_authorizations);
    EXPECT_TRUE(strstr(g_log, "not asking again") != NULL);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);
    atomic_store(&g_refuse_all, 0);

    /*
     * The authorize callback calls back into the client: changing its state is
     * refused, and destroying it takes effect when the flow returns.
     */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    g_reenter = oc;
    g_reenter_status = KAMAK_OK;
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, g_resource)); /* frees oc */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, g_reenter_status);
    EXPECT_EQ(6, g_authorizations);

    /* The user declines: the request fails, and the reason is logged. */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    c = connect_with(g_resource, oc);
    ASSERT_TRUE(c != NULL);
    g_authorize_result = KAMAK_ERR_CANCELLED;
    g_log[0] = '\0';
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, call(c, "whoami", NULL, &http));
    EXPECT_TRUE(strstr(g_log, "abandoned") != NULL);
    kamak_client_destroy(c);
    kamak_oauth_client_destroy(oc);
    g_authorize_result = KAMAK_OK;

    /*
     * A redirect that does not answer this flow's request is refused before
     * its code is exchanged, and so is a code exchanged with the wrong PKCE
     * verifier.
     */
    static const struct {
        spoil_mode mode;
        const char *log;
    } spoiled[] = {
        {SPOIL_STATE, "state does not match"},
        {SPOIL_STATE_TWICE, "repeats a parameter"},
        {SPOIL_ISS, "is not the issuer"},
        {SPOIL_NO_ISS, "has no iss"}, /* although the metadata promised one */
    };
    for (size_t i = 0; i < sizeof spoiled / sizeof spoiled[0]; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
        int grants = atomic_load(&g_as.code_grants);
        g_spoil = spoiled[i].mode;
        g_log[0] = '\0';
        EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, g_resource));
        EXPECT_TRUE(strstr(g_log, spoiled[i].log) != NULL);
        EXPECT_EQ(grants, atomic_load(&g_as.code_grants));
        kamak_oauth_client_destroy(oc);
    }
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    int grants = atomic_load(&g_as.code_grants);
    int bad = atomic_load(&g_as.bad_requests);
    g_spoil = SPOIL_CHALLENGE;
    EXPECT_NE(KAMAK_OK, kamak_oauth_client_authorize(oc, g_resource));
    EXPECT_EQ(grants, atomic_load(&g_as.code_grants));
    EXPECT_EQ(bad + 1, atomic_load(&g_as.bad_requests));
    /* The same client, unspoiled: the exchange succeeds, so the check is the verifier's. */
    g_spoil = SPOIL_NONE;
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, g_resource));
    EXPECT_EQ(grants + 1, atomic_load(&g_as.code_grants));
    kamak_oauth_client_destroy(oc);

    /*
     * An authorization server without RFC 9207: a redirect without iss is
     * accepted, unless require_iss refuses such servers before the user is
     * asked.
     */
    atomic_store(&g_as_no_rfc9207, 1);
    g_spoil = SPOIL_NO_ISS;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, g_resource));
    EXPECT_EQ(grants + 2, atomic_load(&g_as.code_grants));
    kamak_oauth_client_destroy(oc);
    oo.require_iss = true;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    int asked = g_authorizations;
    g_log[0] = '\0';
    EXPECT_EQ(KAMAK_ERR_UNAUTHORIZED, kamak_oauth_client_authorize(oc, g_resource));
    EXPECT_EQ(asked, g_authorizations);
    EXPECT_TRUE(strstr(g_log, "RFC 9207") != NULL);
    kamak_oauth_client_destroy(oc);
    /* With the server advertising it, the same client goes ahead. */
    atomic_store(&g_as_no_rfc9207, 0);
    g_spoil = SPOIL_NONE;
    ASSERT_EQ(KAMAK_OK, kamak_oauth_client_create(&oo, &oc));
    EXPECT_EQ(KAMAK_OK, kamak_oauth_client_authorize(oc, g_resource));
    kamak_oauth_client_destroy(oc);
    oo.require_iss = false;

    atomic_store(&g_as.stop, 1);
    wake(g_as.port);
    kamak__thread_join(&as_th);
    tclose(g_as.listener);
    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

#endif /* KAMAK_HAS_HTTP_CLIENT */
