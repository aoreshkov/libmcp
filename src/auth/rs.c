/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The MCP server as an OAuth 2.1 resource server: the Protected Resource
 * Metadata document (RFC 9728), Bearer token checks (RFC 6750) and the
 * audience, expiry and scope rules of the MCP authorization specification.
 * See mcp/auth.h.
 */
#include "auth_internal.h"

#include "buf.h"
#include "http_parser.h"
#include "jsonrpc.h"
#include "mcp/json.h"

#define MCP__AUTH_WELL_KNOWN "/.well-known/oauth-protected-resource"
#define MCP__AUTH_MAX_GRANT ((size_t)64 * 1024) /* subject or scopes */

struct mcp__auth_rs {
    const mcp_allocator *alloc;
    mcp_arena *arena;
    mcp_str resource;
    mcp_str *required;
    size_t required_n;
    mcp_str *audiences;
    size_t audience_n;
    mcp_str metadata_url;
    mcp_str metadata_path;
    mcp_str metadata;
    mcp_auth_verify_fn verify;
    mcp_auth_scopes_fn op_scopes;
    void *ctx;
};

struct mcp_auth_grant {
    const mcp__auth_rs *rs;
    mcp__buf subject;
    mcp__buf scopes;
    int64_t exp;
    bool aud_ok;
    bool failed; /* a setter ran out of memory */
};

/* ------------------------------------------------------------------------- */
/* Syntax                                                                    */
/* ------------------------------------------------------------------------- */

/* RFC 6749 section 3.3: scope-token = 1*( %x21 / %x23-5B / %x5D-7E ). */
static bool scope_char(unsigned char c)
{
    return c == 0x21 || (c >= 0x23 && c <= 0x5B) || (c >= 0x5D && c <= 0x7E);
}

static bool valid_scope(mcp_str s)
{
    if (s.len == 0) {
        return false;
    }
    for (size_t i = 0; i < s.len; i++) {
        if (!scope_char((unsigned char)s.ptr[i])) {
            return false;
        }
    }
    return true;
}

/* Next space-separated item of *rest, or false at the end. */
static bool next_item(mcp_str *rest, mcp_str *item)
{
    size_t i = 0;
    while (i < rest->len && rest->ptr[i] == ' ') {
        i++;
    }
    size_t start = i;
    while (i < rest->len && rest->ptr[i] != ' ') {
        i++;
    }
    *item = (mcp_str){rest->ptr + start, i - start};
    *rest = (mcp_str){rest->ptr + i, rest->len - i};
    return item->len != 0;
}

bool mcp__auth_scope_in(mcp_str list, mcp_str scope)
{
    mcp_str item;
    while (next_item(&list, &item)) {
        if (mcp_str_eq(item, scope)) {
            return true;
        }
    }
    return false;
}

/* Visible ASCII that may also stand inside a quoted-string unescaped. */
static bool url_chars(mcp_str s)
{
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        if (c < 0x21 || c > 0x7E || c == '"' || c == '\\') {
            return false;
        }
    }
    return true;
}

typedef struct url_parts {
    mcp_str scheme;
    mcp_str authority; /* host[:port] */
    mcp_str host;
    mcp_str path; /* possibly empty */
} url_parts;

/* An absolute http(s) URL without userinfo, query or fragment. */
static bool parse_url(mcp_str u, url_parts *p)
{
    if (u.len == 0 || !url_chars(u) || !mcp_utf8_valid(u)) {
        return false;
    }
    size_t i = 0;
    while (i < u.len && u.ptr[i] != ':') {
        i++;
    }
    p->scheme = (mcp_str){u.ptr, i};
    if (!mcp__http_ieq(p->scheme, MCP_STR("https")) && !mcp__http_ieq(p->scheme, MCP_STR("http"))) {
        return false;
    }
    if (u.len - i < 3 || u.ptr[i + 1] != '/' || u.ptr[i + 2] != '/') {
        return false;
    }
    size_t a = i + 3;
    size_t e = a;
    while (e < u.len && u.ptr[e] != '/') {
        if (u.ptr[e] == '?' || u.ptr[e] == '#' || u.ptr[e] == '@') {
            return false;
        }
        e++;
    }
    p->authority = (mcp_str){u.ptr + a, e - a};
    p->path = (mcp_str){u.ptr + e, u.len - e};
    for (size_t k = 0; k < p->path.len; k++) {
        if (p->path.ptr[k] == '?' || p->path.ptr[k] == '#') {
            return false;
        }
    }
    if (p->authority.len == 0) {
        return false;
    }
    size_t h = 0;
    if (p->authority.ptr[0] == '[') {
        while (h < p->authority.len && p->authority.ptr[h] != ']') {
            h++;
        }
        if (h == p->authority.len) {
            return false;
        }
        h++;
    } else {
        while (h < p->authority.len && p->authority.ptr[h] != ':') {
            h++;
        }
    }
    p->host = (mcp_str){p->authority.ptr, h};
    return h != 0;
}

/* https, or http on a loopback host. */
static bool server_url(mcp_str u, url_parts *p)
{
    return parse_url(u, p) &&
           (mcp__http_ieq(p->scheme, MCP_STR("https")) || mcp__http_host_is_loopback(p->host));
}

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */

static bool list_ok(const mcp_str *in, size_t n)
{
    return in != NULL || n == 0;
}

static mcp_status copy_strs(mcp_arena *a, const mcp_str *in, size_t n, bool scopes, mcp_str **out)
{
    *out = NULL;
    if (n == 0) {
        return MCP_OK;
    }
    *out = mcp__arena_alloc_n(a, n, sizeof(mcp_str));
    if (*out == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    for (size_t i = 0; i < n; i++) {
        url_parts p;
        if (scopes ? !valid_scope(in[i]) : !server_url(in[i], &p)) {
            return MCP_ERR_INVALID_ARGUMENT;
        }
        (*out)[i] = mcp_arena_strdup(a, in[i]);
        if ((*out)[i].ptr == NULL) {
            return MCP_ERR_NO_MEMORY;
        }
    }
    return MCP_OK;
}

static mcp_status put_str(mcp_json_builder *b, mcp_json_mut *obj, const char *key, mcp_str v)
{
    if (v.len == 0) {
        return MCP_OK;
    }
    return mcp_json_mut_obj_put(b, obj, mcp_str_from_cstr(key), mcp_json_mut_string(b, v));
}

static mcp_status put_list(mcp_json_builder *b, mcp_json_mut *obj, const char *key,
                           const mcp_str *v, size_t n)
{
    if (n == 0) {
        return MCP_OK;
    }
    mcp_json_mut *arr = mcp_json_mut_array(b);
    for (size_t i = 0; i < n; i++) {
        mcp_status st = mcp_json_mut_arr_push(b, arr, mcp_json_mut_string(b, v[i]));
        if (st != MCP_OK) {
            return st; /* the builder keeps the error */
        }
    }
    return mcp_json_mut_obj_put(b, obj, mcp_str_from_cstr(key), arr);
}

/* RFC 9728 section 2. */
static mcp_status build_metadata(mcp__auth_rs *rs, const mcp_auth_resource_options *o,
                                 const mcp_str *scopes_supported)
{
    mcp_json_builder *b = NULL;
    mcp_status st = mcp_json_builder_create(rs->alloc, &b);
    if (st != MCP_OK) {
        return st;
    }
    static const mcp_str header = MCP_STR_INIT("header");
    mcp_json_mut *obj = mcp_json_mut_object(b);
    (void)put_str(b, obj, "resource", rs->resource);
    (void)put_list(b, obj, "authorization_servers", o->authorization_servers,
                   o->authorization_server_count);
    (void)put_list(b, obj, "scopes_supported", scopes_supported, o->scopes_supported_count);
    (void)put_list(b, obj, "bearer_methods_supported", &header, 1);
    (void)put_str(b, obj, "resource_name", o->resource_name);
    (void)put_str(b, obj, "resource_documentation", o->resource_documentation);
    char *text = NULL;
    size_t len = 0;
    st = mcp_json_mut_write(b, obj, rs->alloc, &text, &len);
    mcp_json_builder_free(b);
    if (st != MCP_OK) {
        return st == MCP_ERR_NO_MEMORY ? st : MCP_ERR_INVALID_ARGUMENT;
    }
    rs->metadata = mcp_arena_strdup(rs->arena, (mcp_str){text, len});
    mcp_free(rs->alloc, text);
    return rs->metadata.ptr != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
}

/*
 * The path-inserted well-known URI (RFC 9728 section 3.1), and its path.
 * Trailing slashes are dropped from the resource path, as the client does
 * when it derives the same URI.
 */
static mcp_status derive_metadata_url(mcp__auth_rs *rs, const url_parts *res)
{
    mcp_str path = res->path;
    while (path.len != 0 && path.ptr[path.len - 1] == '/') {
        path.len--;
    }
    size_t wk = sizeof MCP__AUTH_WELL_KNOWN - 1;
    size_t head = res->scheme.len + 3 + res->authority.len;
    char *p = mcp_arena_alloc(rs->arena, head + wk + path.len + 1, 1);
    if (p == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    memcpy(p, rs->resource.ptr, head);
    memcpy(p + head, MCP__AUTH_WELL_KNOWN, wk);
    memcpy(p + head + wk, path.ptr, path.len);
    p[head + wk + path.len] = '\0';
    rs->metadata_url = (mcp_str){p, head + wk + path.len};
    rs->metadata_path = (mcp_str){p + head, wk + path.len};
    return MCP_OK;
}

mcp_status mcp__auth_rs_create(const mcp_allocator *alloc, const mcp_auth_resource_options *opts,
                               mcp__auth_rs **out)
{
    *out = NULL;
    if (!MCP__OPTS_VALID(opts, mcp_auth_resource_options)) {
        return MCP__OPTS_ERROR(opts, mcp_auth_resource_options);
    }
    mcp_auth_resource_options o = MCP_AUTH_RESOURCE_OPTIONS_INIT;
    memcpy(&o, opts, opts->struct_size);
    url_parts res;
    url_parts meta;
    if (o.verify == NULL || !server_url(o.resource, &res) || o.authorization_server_count == 0 ||
        !list_ok(o.authorization_servers, o.authorization_server_count) ||
        !list_ok(o.scopes_supported, o.scopes_supported_count) ||
        !list_ok(o.required_scopes, o.required_scope_count) ||
        !list_ok(o.audiences, o.audience_count) ||
        (o.metadata_url.len != 0 && !server_url(o.metadata_url, &meta)) ||
        (o.resource_documentation.len != 0 && !parse_url(o.resource_documentation, &meta)) ||
        (o.resource_name.ptr == NULL && o.resource_name.len != 0) ||
        !mcp_utf8_valid(o.resource_name)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp__auth_rs *rs = mcp__calloc(alloc, 1, sizeof *rs);
    if (rs == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    rs->alloc = alloc;
    rs->verify = o.verify;
    rs->op_scopes = o.operation_scopes;
    rs->ctx = o.user;
    mcp_str *servers = NULL;
    mcp_str *supported = NULL;
    mcp_status st = mcp_arena_create(alloc, 0, 0, &rs->arena);
    if (st == MCP_OK) {
        rs->resource = mcp_arena_strdup(rs->arena, o.resource);
        st = rs->resource.ptr != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
    }
    if (st == MCP_OK) {
        st = copy_strs(rs->arena, o.authorization_servers, o.authorization_server_count, false,
                       &servers);
    }
    if (st == MCP_OK) {
        st = copy_strs(rs->arena, o.scopes_supported, o.scopes_supported_count, true, &supported);
    }
    if (st == MCP_OK) {
        st = copy_strs(rs->arena, o.required_scopes, o.required_scope_count, true, &rs->required);
        rs->required_n = o.required_scope_count;
    }
    if (st == MCP_OK && o.audience_count != 0) {
        rs->audiences = mcp__arena_alloc_n(rs->arena, o.audience_count, sizeof(mcp_str));
        st = rs->audiences != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
        for (size_t i = 0; st == MCP_OK && i < o.audience_count; i++) {
            if (o.audiences[i].len == 0 || !mcp_utf8_valid(o.audiences[i])) {
                st = MCP_ERR_INVALID_ARGUMENT;
                break;
            }
            rs->audiences[i] = mcp_arena_strdup(rs->arena, o.audiences[i]);
            st = rs->audiences[i].ptr != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
        }
        rs->audience_n = o.audience_count;
    } else if (st == MCP_OK) {
        rs->audiences = &rs->resource;
        rs->audience_n = 1;
    }
    if (st == MCP_OK) {
        if (o.metadata_url.len == 0) {
            st = derive_metadata_url(rs, &res);
        } else {
            rs->metadata_url = mcp_arena_strdup(rs->arena, o.metadata_url);
            st = rs->metadata_url.ptr != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
            if (st == MCP_OK && parse_url(rs->metadata_url, &meta)) {
                rs->metadata_path = meta.path.len != 0 ? meta.path : MCP_STR("/");
            }
        }
    }
    if (st == MCP_OK) {
        mcp_auth_resource_options copy = o;
        copy.authorization_servers = servers;
        st = build_metadata(rs, &copy, supported);
    }
    if (st != MCP_OK) {
        mcp__auth_rs_destroy(rs);
        return st;
    }
    *out = rs;
    return MCP_OK;
}

void mcp__auth_rs_destroy(mcp__auth_rs *rs)
{
    if (rs == NULL) {
        return;
    }
    mcp_arena_destroy(rs->arena);
    mcp__free(rs->alloc, rs);
}

mcp_str mcp__auth_rs_metadata(const mcp__auth_rs *rs)
{
    return rs->metadata;
}

mcp_str mcp__auth_rs_metadata_path(const mcp__auth_rs *rs)
{
    return rs->metadata_path;
}

/* ------------------------------------------------------------------------- */
/* Grants                                                                    */
/* ------------------------------------------------------------------------- */

mcp_status mcp_auth_grant_set_subject(mcp_auth_grant *grant, mcp_str subject)
{
    if (grant == NULL || (subject.ptr == NULL && subject.len != 0) || !mcp_utf8_valid(subject)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (subject.len > MCP__AUTH_MAX_GRANT) {
        return MCP_ERR_LIMIT_EXCEEDED;
    }
    /* Copied aside first: a failed call leaves the old subject in place. */
    mcp__buf copy;
    mcp__buf_init(&copy, grant->subject.alloc, MCP__AUTH_MAX_GRANT);
    mcp_status st = mcp__buf_append(&copy, subject.ptr, subject.len);
    if (st != MCP_OK) {
        mcp__buf_dispose(&copy);
        grant->failed = grant->failed || st == MCP_ERR_NO_MEMORY; /* answered 503 */
        return st;
    }
    mcp__buf_dispose(&grant->subject);
    grant->subject = copy;
    return MCP_OK;
}

mcp_status mcp_auth_grant_add_audience(mcp_auth_grant *grant, mcp_str audience)
{
    if (grant == NULL || (audience.ptr == NULL && audience.len != 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < grant->rs->audience_n; i++) {
        if (mcp_str_eq(audience, grant->rs->audiences[i])) {
            grant->aud_ok = true;
        }
    }
    return MCP_OK;
}

mcp_status mcp_auth_grant_add_scopes(mcp_auth_grant *grant, mcp_str scopes)
{
    if (grant == NULL || (scopes.ptr == NULL && scopes.len != 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_str rest = scopes;
    mcp_str item;
    while (next_item(&rest, &item)) {
        if (!valid_scope(item)) {
            return MCP_ERR_INVALID_ARGUMENT;
        }
    }
    size_t mark = grant->scopes.len; /* a failed call adds none */
    rest = scopes;
    while (next_item(&rest, &item)) {
        mcp_status st = MCP_OK;
        if (grant->scopes.len != 0) {
            st = mcp__buf_append_byte(&grant->scopes, ' ');
        }
        if (st == MCP_OK) {
            st = mcp__buf_append(&grant->scopes, item.ptr, item.len);
        }
        if (st != MCP_OK) {
            grant->failed = grant->failed || st == MCP_ERR_NO_MEMORY;
            grant->scopes.len = mark;
            if (grant->scopes.data != NULL) {
                grant->scopes.data[mark] = '\0';
            }
            return st;
        }
    }
    return MCP_OK;
}

void mcp_auth_grant_set_expiry(mcp_auth_grant *grant, int64_t unix_seconds)
{
    if (grant != NULL) {
        grant->exp = unix_seconds;
    }
}

/* ------------------------------------------------------------------------- */
/* Checks                                                                    */
/* ------------------------------------------------------------------------- */

/* RFC 6750 section 2.1: "Bearer" 1*SP b64token. */
static bool parse_bearer(mcp_str v, mcp_str *token)
{
    static const char scheme[] = "Bearer";
    size_t n = sizeof scheme - 1;
    if (v.len <= n || !mcp__http_ieq((mcp_str){v.ptr, n}, MCP_STR("Bearer")) || v.ptr[n] != ' ') {
        return false;
    }
    size_t i = n;
    while (i < v.len && v.ptr[i] == ' ') {
        i++;
    }
    size_t start = i;
    while (i < v.len) {
        unsigned char c = (unsigned char)v.ptr[i];
        bool alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!alnum && c != '-' && c != '.' && c != '_' && c != '~' && c != '+' && c != '/') {
            break;
        }
        i++;
    }
    if (i == start) {
        return false;
    }
    while (i < v.len && v.ptr[i] == '=') {
        i++;
    }
    size_t end = i;
    while (i < v.len && (v.ptr[i] == ' ' || v.ptr[i] == '\t')) {
        i++;
    }
    if (i != v.len) {
        return false;
    }
    *token = (mcp_str){v.ptr + start, end - start};
    return true;
}

typedef struct challenge {
    mcp__buf b;
    bool any;
    bool failed;
} challenge;

static void param(challenge *c, const char *name, mcp_str value)
{
    if (mcp__buf_append(&c->b, c->any ? ", " : "Bearer ", c->any ? 2 : 7) != MCP_OK ||
        mcp__buf_append(&c->b, name, strlen(name)) != MCP_OK ||
        mcp__buf_append(&c->b, "=\"", 2) != MCP_OK ||
        mcp__buf_append(&c->b, value.ptr, value.len) != MCP_OK ||
        mcp__buf_append_byte(&c->b, '"') != MCP_OK) {
        c->failed = true;
    }
    c->any = true;
}

/* Space-separated union of the two lists, in order, without repeats. */
static bool scope_union(mcp__buf *b, const mcp_str *a, size_t an, const mcp_str *c, size_t cn)
{
    for (size_t k = 0; k < an + cn; k++) {
        mcp_str s = k < an ? a[k] : c[k - an];
        if (mcp__auth_scope_in((mcp_str){b->data, b->len}, s)) {
            continue;
        }
        if ((b->len != 0 && mcp__buf_append_byte(b, ' ') != MCP_OK) ||
            mcp__buf_append(b, s.ptr, s.len) != MCP_OK) {
            return false;
        }
    }
    return true;
}

/*
 * Fills out with a refusal: the status and a Bearer challenge naming the
 * metadata document and the scopes needed (required ones and `ops`).
 */
static void refuse(const mcp__auth_rs *rs, mcp__auth_outcome *out, int status, const char *error,
                   const char *description, const mcp_str *ops, size_t opn)
{
    out->status = status;
    challenge c = {{0}, false, false};
    mcp__buf_init(&c.b, rs->alloc, 0);
    mcp__buf scopes;
    mcp__buf_init(&scopes, rs->alloc, 0);
    c.failed = !scope_union(&scopes, rs->required, rs->required_n, ops, opn);
    if (error != NULL) {
        param(&c, "error", mcp_str_from_cstr(error));
    }
    if (scopes.len != 0) {
        param(&c, "scope", (mcp_str){scopes.data, scopes.len});
    }
    param(&c, "resource_metadata", rs->metadata_url);
    if (description != NULL) {
        param(&c, "error_description", mcp_str_from_cstr(description));
    }
    mcp__buf_dispose(&scopes);
    if (c.failed) {
        mcp__buf_dispose(&c.b); /* out of memory: the status alone is sent */
    }
    out->challenge = c.b.data;
}

/* The JSON-RPC method and Mcp-Name subject of a message; empty if absent. */
static void operation(const mcp_json *message, mcp_str *method, mcp_str *name)
{
    *name = MCP_STR("");
    if (mcp_json_get_string(mcp_json_obj_get(message, MCP_STR("method")), method) != MCP_OK) {
        *method = MCP_STR("");
        return;
    }
    const char *field = mcp_str_eq(*method, MCP_STR(MCP_METHOD_RESOURCES_READ)) ? "uri" : "name";
    const mcp_json *params = mcp_json_obj_get(message, MCP_STR("params"));
    if (mcp_json_get_string(mcp_json_obj_get(params, mcp_str_from_cstr(field)), name) != MCP_OK) {
        *name = MCP_STR("");
    }
}

/* Appends the scopes (mcp_str) one message needs to ops; fills out on failure. */
static void add_operation(const mcp__auth_rs *rs, const mcp_json *message, mcp__buf *ops,
                          mcp__auth_outcome *out)
{
    mcp_str method;
    mcp_str name;
    const mcp_str *scopes = NULL;
    size_t n = 0;
    operation(message, &method, &name);
    if (rs->op_scopes(rs->ctx, method, name, &scopes, &n) != MCP_OK || (scopes == NULL && n != 0)) {
        out->status = 500;
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (!valid_scope(scopes[i])) {
            out->status = 500;
            return;
        }
        if (mcp__buf_append(ops, &scopes[i], sizeof scopes[i]) != MCP_OK) {
            out->status = 503;
            return;
        }
    }
}

/* The scopes the body needs, as mcp_str in ops: those of its message, or of everything in
   a batch. Fills out on failure. */
static void body_scopes(const mcp__auth_rs *rs, mcp_str body, const mcp_json_limits *limits,
                        mcp__buf *ops, mcp__auth_outcome *out)
{
    mcp_json_doc *doc = NULL;
    if (mcp_json_parse(body.ptr, body.len, limits, rs->alloc, &doc, NULL) == MCP_ERR_NO_MEMORY) {
        out->status = 503;
        return;
    }
    /* Unparsed, empty or too long a batch: the engine answers with an error and runs nothing. */
    const mcp_json *root = mcp_json_doc_root(doc);
    size_t n = mcp_json_type_of(root) == MCP_JSON_ARRAY ? mcp_json_size(root) : 0;
    if (n == 0 || n > MCP__BATCH_MAX) {
        add_operation(rs, root, ops, out);
    } else {
        for (size_t i = 0; i < n && out->status == 0; i++) {
            add_operation(rs, mcp_json_arr_get(root, i), ops, out);
        }
    }
    mcp_json_doc_free(doc);
}

static void check_scopes(const mcp__auth_rs *rs, const mcp_auth_grant *g, mcp_str body,
                         const mcp_json_limits *limits, mcp__auth_outcome *out)
{
    mcp__buf buf;
    mcp__buf_init(&buf, rs->alloc, 0);
    if (rs->op_scopes != NULL) {
        body_scopes(rs, body, limits, &buf, out);
    }
    const void *data = buf.data;
    const mcp_str *ops = data;
    size_t opn = buf.len / sizeof *ops;
    mcp_str granted = {g->scopes.data, g->scopes.len};
    for (size_t k = 0; out->status == 0 && k < rs->required_n + opn; k++) {
        mcp_str s = k < rs->required_n ? rs->required[k] : ops[k - rs->required_n];
        if (!mcp__auth_scope_in(granted, s)) {
            refuse(rs, out, 403, "insufficient_scope",
                   "The access token lacks a scope this operation needs", ops, opn);
        }
    }
    mcp__buf_dispose(&buf);
}

void mcp__auth_rs_check(const mcp__auth_rs *rs, const mcp_header *h, size_t hn, mcp_str body,
                        const mcp_json_limits *limits, int64_t now, mcp__auth_outcome *out)
{
    memset(out, 0, sizeof *out);
    const mcp_header *auth = NULL;
    size_t count = 0;
    for (size_t i = 0; i < hn; i++) {
        if (mcp__http_ieq(h[i].name, MCP_STR("Authorization"))) {
            auth = &h[i];
            count++;
        }
    }
    if (count == 0) {
        refuse(rs, out, 401, NULL, NULL, NULL, 0);
        return;
    }
    mcp_str token;
    if (count != 1 || !parse_bearer(auth->value, &token)) {
        refuse(rs, out, 400, "invalid_request", "Send one Authorization header with a Bearer token",
               NULL, 0);
        return;
    }
    mcp_auth_grant g = {rs, {0}, {0}, 0, false, false};
    mcp__buf_init(&g.subject, rs->alloc, MCP__AUTH_MAX_GRANT);
    mcp__buf_init(&g.scopes, rs->alloc, MCP__AUTH_MAX_GRANT);
    mcp_status st = rs->verify(rs->ctx, token, &g);
    if (st == MCP_ERR_IO || st == MCP_ERR_TIMEOUT || st == MCP_ERR_NO_MEMORY ||
        (st == MCP_OK && g.failed)) {
        out->status = 503;
    } else if (st != MCP_OK) {
        refuse(rs, out, 401, "invalid_token", "The access token is invalid", NULL, 0);
    } else if (!g.aud_ok) {
        refuse(rs, out, 401, "invalid_token", "The access token was not issued for this resource",
               NULL, 0);
    } else if (g.exp != 0 && now >= g.exp) {
        refuse(rs, out, 401, "invalid_token", "The access token has expired", NULL, 0);
    } else {
        check_scopes(rs, &g, body, limits, out);
    }
    if (out->status == 0) {
        size_t n = g.subject.len + g.scopes.len;
        out->buf = mcp__malloc(rs->alloc, n + 1);
        if (out->buf == NULL) {
            out->status = 503;
        } else {
            if (g.subject.len != 0) {
                memcpy(out->buf, g.subject.data, g.subject.len);
            }
            if (g.scopes.len != 0) {
                memcpy(out->buf + g.subject.len, g.scopes.data, g.scopes.len);
            }
            out->principal = (mcp_str){out->buf, g.subject.len};
            out->scopes = (mcp_str){out->buf + g.subject.len, g.scopes.len};
        }
    }
    mcp__buf_dispose(&g.subject);
    mcp__buf_dispose(&g.scopes);
}

void mcp__auth_outcome_dispose(const mcp__auth_rs *rs, mcp__auth_outcome *o)
{
    mcp__free(rs->alloc, o->challenge);
    mcp__free(rs->alloc, o->buf);
    memset(o, 0, sizeof *o);
}
