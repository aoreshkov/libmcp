/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Authorization parsers. The input is split at NUL bytes into fields:
 *
 *   0  a WWW-Authenticate value       mcp__oauth_parse_challenge
 *   1  a protected resource URI       mcp__oauth_resource_covers(1, 2)
 *   2  an MCP server URL
 *   3  Protected Resource Metadata    mcp__oauth_take_metadata(2, 3, 4): the
 *   4  authorization server metadata  OAuth client's discovery documents
 *   5  request headers, one per line  mcp__auth_rs_check(5, 6): the resource
 *   6  a JSON-RPC request body        server's bearer and scope checks
 *
 * Missing fields are empty. Invariants: the challenge's views lie inside the
 * value and hold no `"` or `\`, and are all empty when no Bearer challenge is
 * found; resource_covers is deterministic; the resource server answers with a
 * documented status, a refusal of 401 or 403 carries a challenge free of CR,
 * LF and NUL, and an accepted request's principal and scopes lie in its
 * buffer. The OAuth client part runs only with the HTTP client (libcurl).
 */
#include <stdlib.h>
#include <string.h>

#include "auth_internal.h"
#include "mcp/mcp.h"
#include "oauth_internal.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

enum { FIELDS = 7, MAX_HEADERS = 16 };

static bool inside(mcp_str s, mcp_str whole)
{
    return s.len == 0 || (s.ptr >= whole.ptr && s.ptr + s.len <= whole.ptr + whole.len);
}

static bool plain(mcp_str s)
{
    return memchr(s.ptr == NULL ? "" : s.ptr, '"', s.len) == NULL &&
           memchr(s.ptr == NULL ? "" : s.ptr, '\\', s.len) == NULL;
}

static void challenge(mcp_str v)
{
    mcp__bearer_challenge ch;
    mcp__oauth_parse_challenge(v, &ch);
    if (!ch.found) {
        CHECK(ch.resource_metadata.len == 0 && ch.scope.len == 0 && ch.error.len == 0);
        return;
    }
    CHECK(inside(ch.resource_metadata, v) && inside(ch.scope, v) && inside(ch.error, v));
    CHECK(plain(ch.resource_metadata) && plain(ch.scope) && plain(ch.error));
}

/* A NUL-terminated copy, or NULL. */
static char *cstr(mcp_str s)
{
    char *p = malloc(s.len + 1);
    if (p != NULL) {
        if (s.len != 0) {
            memcpy(p, s.ptr, s.len);
        }
        p[s.len] = '\0';
    }
    return p;
}

static mcp_status never(void *user, const char *url, const char *redirect_uri, char *out,
                        size_t cap)
{
    (void)user;
    (void)url;
    (void)redirect_uri;
    if (cap != 0) {
        out[0] = '\0';
    }
    return MCP_ERR_UNAUTHORIZED;
}

static void metadata(mcp_str server, mcp_str prm, mcp_str as)
{
    mcp_oauth_client_options o = MCP_OAUTH_CLIENT_OPTIONS_INIT;
    o.redirect_uri = "http://127.0.0.1:8765/callback";
    o.authorize = never;
    mcp_oauth_client *oc = NULL;
    if (mcp_oauth_client_create(&o, &oc) != MCP_OK) {
        return; /* no HTTP client in this build */
    }
    char *url = cstr(server.len != 0 ? server : MCP_STR("https://mcp.example/mcp"));
    if (url != NULL) {
        mcp_status st = mcp__oauth_take_metadata(oc, url, prm, as);
        CHECK(st == MCP_OK || st == MCP_ERR_UNAUTHORIZED || st == MCP_ERR_NO_MEMORY);
    }
    free(url);
    mcp_oauth_client_destroy(oc);
}

/*
 * Accepts a token unless it starts with 'x' (invalid) or 'y' (cannot be
 * checked). The token is also its subject and its scopes; one starting with
 * 'a' names another audience, one starting with 'e' has expired.
 */
static mcp_status verify(void *user, mcp_str token, mcp_auth_grant *g)
{
    (void)user;
    char first = 0;
    if (token.len != 0) {
        first = token.ptr[0];
    }
    if (first == 'x') {
        return MCP_ERR_UNAUTHORIZED;
    }
    if (first == 'y') {
        return MCP_ERR_IO;
    }
    mcp_status st = mcp_auth_grant_set_subject(g, token);
    if (st == MCP_OK || st == MCP_ERR_INVALID_ARGUMENT) {
        st = mcp_auth_grant_add_audience(g, first == 'a' ? MCP_STR("https://other.example")
                                                         : MCP_STR("https://mcp.example/mcp"));
    }
    if (st == MCP_OK) {
        st = mcp_auth_grant_add_scopes(g, token);
        st = st == MCP_ERR_INVALID_ARGUMENT ? MCP_OK : st;
    }
    mcp_auth_grant_set_expiry(g, first == 'e' ? 1 : 0);
    return st;
}

static mcp_status op_scopes(void *user, mcp_str method, mcp_str name, const mcp_str **scopes,
                            size_t *count)
{
    (void)user;
    static const mcp_str tools[] = {MCP_STR_INIT("tools"), MCP_STR_INIT("tools:write")};
    *scopes = NULL;
    *count = 0;
    if (mcp_str_eq(method, MCP_STR("tools/call"))) {
        *scopes = tools;
        *count = mcp_str_eq(name, MCP_STR("write")) ? 2 : 1;
    }
    return MCP_OK;
}

static void resource_server(mcp_str head, mcp_str body)
{
    static const mcp_str servers[] = {MCP_STR_INIT("https://as.example")};
    static const mcp_str required[] = {MCP_STR_INIT("mcp")};
    mcp_auth_resource_options o = MCP_AUTH_RESOURCE_OPTIONS_INIT;
    o.resource = MCP_STR("https://mcp.example/mcp");
    o.authorization_servers = servers;
    o.authorization_server_count = 1;
    o.required_scopes = required;
    o.required_scope_count = 1;
    o.verify = verify;
    o.operation_scopes = op_scopes;
    mcp__auth_rs *rs = NULL;
    CHECK(mcp__auth_rs_create(NULL, &o, &rs) == MCP_OK);

    /* "Name: value" lines; a line without a colon is a header with an empty name. */
    mcp_header h[MAX_HEADERS];
    size_t hn = 0;
    while (head.len != 0 && hn < MAX_HEADERS) {
        size_t eol = 0;
        while (eol < head.len && head.ptr[eol] != '\n') {
            eol++;
        }
        size_t colon = 0;
        while (colon < eol && head.ptr[colon] != ':') {
            colon++;
        }
        size_t v = colon < eol ? colon + 1 : eol;
        while (v < eol && head.ptr[v] == ' ') {
            v++;
        }
        h[hn].name = (mcp_str){head.ptr, colon};
        h[hn].value = (mcp_str){head.ptr + v, eol - v};
        hn++;
        head = eol < head.len ? (mcp_str){head.ptr + eol + 1, head.len - eol - 1}
                              : (mcp_str){head.ptr + eol, 0};
    }

    mcp__auth_outcome out;
    mcp__auth_rs_check(rs, h, hn, body, NULL, 1000000000, &out);
    int s = out.status;
    CHECK(s == 0 || s == 400 || s == 401 || s == 403 || s == 500 || s == 503);
    if (s == 401 || s == 403) {
        CHECK(out.challenge != NULL);
    }
    if (out.challenge != NULL) {
        CHECK(strpbrk(out.challenge, "\r\n") == NULL);
    }
    if (s == 0) {
        mcp_str whole = {out.buf, out.principal.len + out.scopes.len};
        CHECK(out.buf != NULL && inside(out.principal, whole) && inside(out.scopes, whole));
    }
    mcp__auth_outcome_dispose(rs, &out);
    mcp__auth_rs_destroy(rs);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    mcp_str f[FIELDS];
    const char *p = (const char *)data;
    size_t at = 0;
    for (size_t i = 0; i < FIELDS; i++) {
        size_t end = at;
        while (end < size && p[end] != '\0') {
            end++;
        }
        f[i] = (mcp_str){size != 0 ? p + at : "", end - at};
        at = end < size ? end + 1 : end;
    }

    challenge(f[0]);
    bool covers = mcp__oauth_resource_covers(f[1], f[2]);
    CHECK(covers == mcp__oauth_resource_covers(f[1], f[2]));
    metadata(f[2], f[3], f[4]);
    resource_server(f[5], f[6]);
    return 0;
}
