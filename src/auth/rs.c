/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The MCP server as an OAuth 2.1 resource server: the Protected Resource
 * Metadata document (RFC 9728), Bearer token checks (RFC 6750) and the
 * audience, expiry and scope rules of the MCP authorization specification.
 * See kamak/auth.h.
 */
#include "auth_internal.h"

#include "buf.h"
#include "http_parser.h"
#include "jsonrpc.h"
#include "kamak/json.h"

#define KAMAK__AUTH_WELL_KNOWN "/.well-known/oauth-protected-resource"
#define KAMAK__AUTH_MAX_GRANT ((size_t)64 * 1024) /* subject or scopes */

struct kamak__auth_rs {
    const kamak_allocator *alloc;
    kamak_arena *arena;
    kamak_str resource;
    kamak_str *required;
    size_t required_n;
    kamak_str *audiences;
    size_t audience_n;
    kamak_str metadata_url;
    kamak_str metadata_path;
    kamak_str metadata;
    kamak_auth_verify_fn verify;
    kamak_auth_scopes_fn op_scopes;
    void *ctx;
};

struct kamak_auth_grant {
    const kamak__auth_rs *rs;
    kamak__buf subject;
    kamak__buf scopes;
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

static bool valid_scope(kamak_str s)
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
static bool next_item(kamak_str *rest, kamak_str *item)
{
    size_t i = 0;
    while (i < rest->len && rest->ptr[i] == ' ') {
        i++;
    }
    size_t start = i;
    while (i < rest->len && rest->ptr[i] != ' ') {
        i++;
    }
    *item = (kamak_str){rest->ptr + start, i - start};
    *rest = (kamak_str){rest->ptr + i, rest->len - i};
    return item->len != 0;
}

bool kamak__auth_scope_in(kamak_str list, kamak_str scope)
{
    kamak_str item;
    while (next_item(&list, &item)) {
        if (kamak_str_eq(item, scope)) {
            return true;
        }
    }
    return false;
}

/* Visible ASCII that may also stand inside a quoted-string unescaped. */
static bool url_chars(kamak_str s)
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
    kamak_str scheme;
    kamak_str authority; /* host[:port] */
    kamak_str host;
    kamak_str path; /* possibly empty */
} url_parts;

/* An absolute http(s) URL without userinfo, query or fragment. */
static bool parse_url(kamak_str u, url_parts *p)
{
    if (u.len == 0 || !url_chars(u) || !kamak_utf8_valid(u)) {
        return false;
    }
    size_t i = 0;
    while (i < u.len && u.ptr[i] != ':') {
        i++;
    }
    p->scheme = (kamak_str){u.ptr, i};
    if (!kamak__http_ieq(p->scheme, KAMAK_STR("https")) &&
        !kamak__http_ieq(p->scheme, KAMAK_STR("http"))) {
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
    p->authority = (kamak_str){u.ptr + a, e - a};
    p->path = (kamak_str){u.ptr + e, u.len - e};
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
    p->host = (kamak_str){p->authority.ptr, h};
    return h != 0;
}

/* https, or http on a loopback host. */
static bool server_url(kamak_str u, url_parts *p)
{
    return parse_url(u, p) && (kamak__http_ieq(p->scheme, KAMAK_STR("https")) ||
                               kamak__http_host_is_loopback(p->host));
}

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */

static bool list_ok(const kamak_str *in, size_t n)
{
    return in != NULL || n == 0;
}

static kamak_status copy_strs(kamak_arena *a, const kamak_str *in, size_t n, bool scopes,
                              kamak_str **out)
{
    *out = NULL;
    if (n == 0) {
        return KAMAK_OK;
    }
    *out = kamak__arena_alloc_n(a, n, sizeof(kamak_str));
    if (*out == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    for (size_t i = 0; i < n; i++) {
        url_parts p;
        if (scopes ? !valid_scope(in[i]) : !server_url(in[i], &p)) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
        (*out)[i] = kamak_arena_strdup(a, in[i]);
        if ((*out)[i].ptr == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
    }
    return KAMAK_OK;
}

static kamak_status put_str(kamak_json_builder *b, kamak_json_mut *obj, const char *key,
                            kamak_str v)
{
    if (v.len == 0) {
        return KAMAK_OK;
    }
    return kamak_json_mut_obj_put(b, obj, kamak_str_from_cstr(key), kamak_json_mut_string(b, v));
}

static kamak_status put_list(kamak_json_builder *b, kamak_json_mut *obj, const char *key,
                             const kamak_str *v, size_t n)
{
    if (n == 0) {
        return KAMAK_OK;
    }
    kamak_json_mut *arr = kamak_json_mut_array(b);
    for (size_t i = 0; i < n; i++) {
        kamak_status st = kamak_json_mut_arr_push(b, arr, kamak_json_mut_string(b, v[i]));
        if (st != KAMAK_OK) {
            return st; /* the builder keeps the error */
        }
    }
    return kamak_json_mut_obj_put(b, obj, kamak_str_from_cstr(key), arr);
}

/* RFC 9728 section 2. */
static kamak_status build_metadata(kamak__auth_rs *rs, const kamak_auth_resource_options *o,
                                   const kamak_str *scopes_supported)
{
    kamak_json_builder *b = NULL;
    kamak_status st = kamak_json_builder_create(rs->alloc, &b);
    if (st != KAMAK_OK) {
        return st;
    }
    static const kamak_str header = KAMAK_STR_INIT("header");
    kamak_json_mut *obj = kamak_json_mut_object(b);
    (void)put_str(b, obj, "resource", rs->resource);
    (void)put_list(b, obj, "authorization_servers", o->authorization_servers,
                   o->authorization_server_count);
    (void)put_list(b, obj, "scopes_supported", scopes_supported, o->scopes_supported_count);
    (void)put_list(b, obj, "bearer_methods_supported", &header, 1);
    (void)put_str(b, obj, "resource_name", o->resource_name);
    (void)put_str(b, obj, "resource_documentation", o->resource_documentation);
    char *text = NULL;
    size_t len = 0;
    st = kamak_json_mut_write(b, obj, rs->alloc, &text, &len);
    kamak_json_builder_free(b);
    if (st != KAMAK_OK) {
        return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_INVALID_ARGUMENT;
    }
    rs->metadata = kamak_arena_strdup(rs->arena, (kamak_str){text, len});
    kamak_free(rs->alloc, text);
    return rs->metadata.ptr != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
}

/*
 * The path-inserted well-known URI (RFC 9728 section 3.1), and its path.
 * Trailing slashes are dropped from the resource path, as the client does
 * when it derives the same URI.
 */
static kamak_status derive_metadata_url(kamak__auth_rs *rs, const url_parts *res)
{
    kamak_str path = res->path;
    while (path.len != 0 && path.ptr[path.len - 1] == '/') {
        path.len--;
    }
    size_t wk = sizeof KAMAK__AUTH_WELL_KNOWN - 1;
    size_t head = res->scheme.len + 3 + res->authority.len;
    char *p = kamak_arena_alloc(rs->arena, head + wk + path.len + 1, 1);
    if (p == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(p, rs->resource.ptr, head);
    memcpy(p + head, KAMAK__AUTH_WELL_KNOWN, wk);
    memcpy(p + head + wk, path.ptr, path.len);
    p[head + wk + path.len] = '\0';
    rs->metadata_url = (kamak_str){p, head + wk + path.len};
    rs->metadata_path = (kamak_str){p + head, wk + path.len};
    return KAMAK_OK;
}

kamak_status kamak__auth_rs_create(const kamak_allocator *alloc,
                                   const kamak_auth_resource_options *opts, kamak__auth_rs **out)
{
    *out = NULL;
    if (!KAMAK__OPTS_VALID(opts, kamak_auth_resource_options)) {
        return KAMAK__OPTS_ERROR(opts, kamak_auth_resource_options);
    }
    kamak_auth_resource_options o = KAMAK_AUTH_RESOURCE_OPTIONS_INIT;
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
        !kamak_utf8_valid(o.resource_name)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak__auth_rs *rs = kamak__calloc(alloc, 1, sizeof *rs);
    if (rs == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    rs->alloc = alloc;
    rs->verify = o.verify;
    rs->op_scopes = o.operation_scopes;
    rs->ctx = o.user;
    kamak_str *servers = NULL;
    kamak_str *supported = NULL;
    kamak_status st = kamak_arena_create(alloc, 0, 0, &rs->arena);
    if (st == KAMAK_OK) {
        rs->resource = kamak_arena_strdup(rs->arena, o.resource);
        st = rs->resource.ptr != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    }
    if (st == KAMAK_OK) {
        st = copy_strs(rs->arena, o.authorization_servers, o.authorization_server_count, false,
                       &servers);
    }
    if (st == KAMAK_OK) {
        st = copy_strs(rs->arena, o.scopes_supported, o.scopes_supported_count, true, &supported);
    }
    if (st == KAMAK_OK) {
        st = copy_strs(rs->arena, o.required_scopes, o.required_scope_count, true, &rs->required);
        rs->required_n = o.required_scope_count;
    }
    if (st == KAMAK_OK && o.audience_count != 0) {
        rs->audiences = kamak__arena_alloc_n(rs->arena, o.audience_count, sizeof(kamak_str));
        st = rs->audiences != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
        for (size_t i = 0; st == KAMAK_OK && i < o.audience_count; i++) {
            if (o.audiences[i].len == 0 || !kamak_utf8_valid(o.audiences[i])) {
                st = KAMAK_ERR_INVALID_ARGUMENT;
                break;
            }
            rs->audiences[i] = kamak_arena_strdup(rs->arena, o.audiences[i]);
            st = rs->audiences[i].ptr != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
        }
        rs->audience_n = o.audience_count;
    } else if (st == KAMAK_OK) {
        rs->audiences = &rs->resource;
        rs->audience_n = 1;
    }
    if (st == KAMAK_OK) {
        if (o.metadata_url.len == 0) {
            st = derive_metadata_url(rs, &res);
        } else {
            rs->metadata_url = kamak_arena_strdup(rs->arena, o.metadata_url);
            st = rs->metadata_url.ptr != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
            if (st == KAMAK_OK && parse_url(rs->metadata_url, &meta)) {
                rs->metadata_path = meta.path.len != 0 ? meta.path : KAMAK_STR("/");
            }
        }
    }
    if (st == KAMAK_OK) {
        kamak_auth_resource_options copy = o;
        copy.authorization_servers = servers;
        st = build_metadata(rs, &copy, supported);
    }
    if (st != KAMAK_OK) {
        kamak__auth_rs_destroy(rs);
        return st;
    }
    *out = rs;
    return KAMAK_OK;
}

void kamak__auth_rs_destroy(kamak__auth_rs *rs)
{
    if (rs == NULL) {
        return;
    }
    kamak_arena_destroy(rs->arena);
    kamak__free(rs->alloc, rs);
}

kamak_str kamak__auth_rs_metadata(const kamak__auth_rs *rs)
{
    return rs->metadata;
}

kamak_str kamak__auth_rs_metadata_path(const kamak__auth_rs *rs)
{
    return rs->metadata_path;
}

/* ------------------------------------------------------------------------- */
/* Grants                                                                    */
/* ------------------------------------------------------------------------- */

kamak_status kamak_auth_grant_set_subject(kamak_auth_grant *grant, kamak_str subject)
{
    if (grant == NULL || (subject.ptr == NULL && subject.len != 0) || !kamak_utf8_valid(subject)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (subject.len > KAMAK__AUTH_MAX_GRANT) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    /* Copied aside first: a failed call leaves the old subject in place. */
    kamak__buf copy;
    kamak__buf_init(&copy, grant->subject.alloc, KAMAK__AUTH_MAX_GRANT);
    kamak_status st = kamak__buf_append(&copy, subject.ptr, subject.len);
    if (st != KAMAK_OK) {
        kamak__buf_dispose(&copy);
        grant->failed = grant->failed || st == KAMAK_ERR_NO_MEMORY; /* answered 503 */
        return st;
    }
    kamak__buf_dispose(&grant->subject);
    grant->subject = copy;
    return KAMAK_OK;
}

kamak_status kamak_auth_grant_add_audience(kamak_auth_grant *grant, kamak_str audience)
{
    if (grant == NULL || (audience.ptr == NULL && audience.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < grant->rs->audience_n; i++) {
        if (kamak_str_eq(audience, grant->rs->audiences[i])) {
            grant->aud_ok = true;
        }
    }
    return KAMAK_OK;
}

kamak_status kamak_auth_grant_add_scopes(kamak_auth_grant *grant, kamak_str scopes)
{
    if (grant == NULL || (scopes.ptr == NULL && scopes.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_str rest = scopes;
    kamak_str item;
    while (next_item(&rest, &item)) {
        if (!valid_scope(item)) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
    }
    size_t mark = grant->scopes.len; /* a failed call adds none */
    rest = scopes;
    while (next_item(&rest, &item)) {
        kamak_status st = KAMAK_OK;
        if (grant->scopes.len != 0) {
            st = kamak__buf_append_byte(&grant->scopes, ' ');
        }
        if (st == KAMAK_OK) {
            st = kamak__buf_append(&grant->scopes, item.ptr, item.len);
        }
        if (st != KAMAK_OK) {
            grant->failed = grant->failed || st == KAMAK_ERR_NO_MEMORY;
            grant->scopes.len = mark;
            if (grant->scopes.data != NULL) {
                grant->scopes.data[mark] = '\0';
            }
            return st;
        }
    }
    return KAMAK_OK;
}

void kamak_auth_grant_set_expiry(kamak_auth_grant *grant, int64_t unix_seconds)
{
    if (grant != NULL) {
        grant->exp = unix_seconds;
    }
}

/* ------------------------------------------------------------------------- */
/* Checks                                                                    */
/* ------------------------------------------------------------------------- */

/* RFC 6750 section 2.1: "Bearer" 1*SP b64token. */
static bool parse_bearer(kamak_str v, kamak_str *token)
{
    static const char scheme[] = "Bearer";
    size_t n = sizeof scheme - 1;
    if (v.len <= n || !kamak__http_ieq((kamak_str){v.ptr, n}, KAMAK_STR("Bearer")) ||
        v.ptr[n] != ' ') {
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
    *token = (kamak_str){v.ptr + start, end - start};
    return true;
}

typedef struct challenge {
    kamak__buf b;
    bool any;
    bool failed;
} challenge;

static void param(challenge *c, const char *name, kamak_str value)
{
    if (kamak__buf_append(&c->b, c->any ? ", " : "Bearer ", c->any ? 2 : 7) != KAMAK_OK ||
        kamak__buf_append(&c->b, name, strlen(name)) != KAMAK_OK ||
        kamak__buf_append(&c->b, "=\"", 2) != KAMAK_OK ||
        kamak__buf_append(&c->b, value.ptr, value.len) != KAMAK_OK ||
        kamak__buf_append_byte(&c->b, '"') != KAMAK_OK) {
        c->failed = true;
    }
    c->any = true;
}

/* Space-separated union of the two lists, in order, without repeats. */
static bool scope_union(kamak__buf *b, const kamak_str *a, size_t an, const kamak_str *c, size_t cn)
{
    for (size_t k = 0; k < an + cn; k++) {
        kamak_str s = k < an ? a[k] : c[k - an];
        if (kamak__auth_scope_in((kamak_str){b->data, b->len}, s)) {
            continue;
        }
        if ((b->len != 0 && kamak__buf_append_byte(b, ' ') != KAMAK_OK) ||
            kamak__buf_append(b, s.ptr, s.len) != KAMAK_OK) {
            return false;
        }
    }
    return true;
}

/*
 * Fills out with a refusal: the status and a Bearer challenge naming the
 * metadata document and the scopes needed (required ones and `ops`).
 */
static void refuse(const kamak__auth_rs *rs, kamak__auth_outcome *out, int status,
                   const char *error, const char *description, const kamak_str *ops, size_t opn)
{
    out->status = status;
    challenge c = {{0}, false, false};
    kamak__buf_init(&c.b, rs->alloc, 0);
    kamak__buf scopes;
    kamak__buf_init(&scopes, rs->alloc, 0);
    c.failed = !scope_union(&scopes, rs->required, rs->required_n, ops, opn);
    if (error != NULL) {
        param(&c, "error", kamak_str_from_cstr(error));
    }
    if (scopes.len != 0) {
        param(&c, "scope", (kamak_str){scopes.data, scopes.len});
    }
    param(&c, "resource_metadata", rs->metadata_url);
    if (description != NULL) {
        param(&c, "error_description", kamak_str_from_cstr(description));
    }
    kamak__buf_dispose(&scopes);
    if (c.failed) {
        kamak__buf_dispose(&c.b); /* out of memory: the status alone is sent */
    }
    out->challenge = c.b.data;
}

/* The JSON-RPC method and Mcp-Name subject of a message; empty if absent. */
static void operation(const kamak_json *message, kamak_str *method, kamak_str *name)
{
    *name = KAMAK_STR("");
    if (kamak_json_get_string(kamak_json_obj_get(message, KAMAK_STR("method")), method) !=
        KAMAK_OK) {
        *method = KAMAK_STR("");
        return;
    }
    const char *field =
        kamak_str_eq(*method, KAMAK_STR(KAMAK_METHOD_RESOURCES_READ)) ? "uri" : "name";
    const kamak_json *params = kamak_json_obj_get(message, KAMAK_STR("params"));
    if (kamak_json_get_string(kamak_json_obj_get(params, kamak_str_from_cstr(field)), name) !=
        KAMAK_OK) {
        *name = KAMAK_STR("");
    }
}

/* Appends the scopes (kamak_str) one message needs to ops; fills out on failure. */
static void add_operation(const kamak__auth_rs *rs, const kamak_json *message, kamak__buf *ops,
                          kamak__auth_outcome *out)
{
    kamak_str method;
    kamak_str name;
    const kamak_str *scopes = NULL;
    size_t n = 0;
    operation(message, &method, &name);
    if (rs->op_scopes(rs->ctx, method, name, &scopes, &n) != KAMAK_OK ||
        (scopes == NULL && n != 0)) {
        out->status = 500;
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (!valid_scope(scopes[i])) {
            out->status = 500;
            return;
        }
        if (kamak__buf_append(ops, &scopes[i], sizeof scopes[i]) != KAMAK_OK) {
            out->status = 503;
            return;
        }
    }
}

/* The scopes the body needs, as kamak_str in ops: those of its message, or of everything in
   a batch. Fills out on failure. */
static void body_scopes(const kamak__auth_rs *rs, kamak_str body, const kamak_json_limits *limits,
                        kamak__buf *ops, kamak__auth_outcome *out)
{
    kamak_json_doc *doc = NULL;
    if (kamak_json_parse(body.ptr, body.len, limits, rs->alloc, &doc, NULL) ==
        KAMAK_ERR_NO_MEMORY) {
        out->status = 503;
        return;
    }
    /* Unparsed, empty or too long a batch: the engine answers with an error and runs nothing. */
    const kamak_json *root = kamak_json_doc_root(doc);
    size_t n = kamak_json_type_of(root) == KAMAK_JSON_ARRAY ? kamak_json_size(root) : 0;
    if (n == 0 || n > KAMAK__BATCH_MAX) {
        add_operation(rs, root, ops, out);
    } else {
        for (size_t i = 0; i < n && out->status == 0; i++) {
            add_operation(rs, kamak_json_arr_get(root, i), ops, out);
        }
    }
    kamak_json_doc_free(doc);
}

static void check_scopes(const kamak__auth_rs *rs, const kamak_auth_grant *g, kamak_str body,
                         const kamak_json_limits *limits, kamak__auth_outcome *out)
{
    kamak__buf buf;
    kamak__buf_init(&buf, rs->alloc, 0);
    if (rs->op_scopes != NULL) {
        body_scopes(rs, body, limits, &buf, out);
    }
    const void *data = buf.data;
    const kamak_str *ops = data;
    size_t opn = buf.len / sizeof *ops;
    kamak_str granted = {g->scopes.data, g->scopes.len};
    for (size_t k = 0; out->status == 0 && k < rs->required_n + opn; k++) {
        kamak_str s = k < rs->required_n ? rs->required[k] : ops[k - rs->required_n];
        if (!kamak__auth_scope_in(granted, s)) {
            refuse(rs, out, 403, "insufficient_scope",
                   "The access token lacks a scope this operation needs", ops, opn);
        }
    }
    kamak__buf_dispose(&buf);
}

void kamak__auth_rs_check(const kamak__auth_rs *rs, const kamak_header *h, size_t hn,
                          kamak_str body, const kamak_json_limits *limits, int64_t now,
                          kamak__auth_outcome *out)
{
    memset(out, 0, sizeof *out);
    const kamak_header *auth = NULL;
    size_t count = 0;
    for (size_t i = 0; i < hn; i++) {
        if (kamak__http_ieq(h[i].name, KAMAK_STR("Authorization"))) {
            auth = &h[i];
            count++;
        }
    }
    if (count == 0) {
        refuse(rs, out, 401, NULL, NULL, NULL, 0);
        return;
    }
    kamak_str token;
    if (count != 1 || !parse_bearer(auth->value, &token)) {
        refuse(rs, out, 400, "invalid_request", "Send one Authorization header with a Bearer token",
               NULL, 0);
        return;
    }
    kamak_auth_grant g = {rs, {0}, {0}, 0, false, false};
    kamak__buf_init(&g.subject, rs->alloc, KAMAK__AUTH_MAX_GRANT);
    kamak__buf_init(&g.scopes, rs->alloc, KAMAK__AUTH_MAX_GRANT);
    kamak_status st = rs->verify(rs->ctx, token, &g);
    if (st == KAMAK_ERR_IO || st == KAMAK_ERR_TIMEOUT || st == KAMAK_ERR_NO_MEMORY ||
        (st == KAMAK_OK && g.failed)) {
        out->status = 503;
    } else if (st != KAMAK_OK) {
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
        out->buf = kamak__malloc(rs->alloc, n + 1);
        if (out->buf == NULL) {
            out->status = 503;
        } else {
            if (g.subject.len != 0) {
                memcpy(out->buf, g.subject.data, g.subject.len);
            }
            if (g.scopes.len != 0) {
                memcpy(out->buf + g.subject.len, g.scopes.data, g.scopes.len);
            }
            out->principal = (kamak_str){out->buf, g.subject.len};
            out->scopes = (kamak_str){out->buf + g.subject.len, g.scopes.len};
        }
    }
    kamak__buf_dispose(&g.subject);
    kamak__buf_dispose(&g.scopes);
}

void kamak__auth_outcome_dispose(const kamak__auth_rs *rs, kamak__auth_outcome *o)
{
    kamak__free(rs->alloc, o->challenge);
    kamak__free(rs->alloc, o->buf);
    memset(o, 0, sizeof *o);
}
