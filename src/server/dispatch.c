/* SPDX-License-Identifier: Apache-2.0 */
/* Inbound message routing, per-request _meta validation and the built-in methods. */
#include "base64.h"
#include "jsonrpc.h"
#include "server_internal.h"

/* ------------------------------------------------------------------------- */
/* Connections                                                               */
/* ------------------------------------------------------------------------- */

mcp_status mcp_conn_create(mcp_server *srv, mcp_conn **out)
{
    if (srv == NULL || out == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_conn *conn = mcp__calloc(srv->alloc, 1, sizeof *conn);
    if (conn == NULL) {
        *out = NULL;
        return MCP_ERR_NO_MEMORY;
    }
    conn->srv = srv;
    mcp__atomic_store(&conn->refs, 1);
    *out = conn;
    return MCP_OK;
}

void mcp__conn_unref(mcp_conn *conn)
{
    if (conn != NULL && mcp__atomic_add(&conn->refs, -1) == 0) {
        mcp__free(conn->srv->alloc, conn);
    }
}

/* Under conn->lock: detaches subscriptions matching id (all if id is NULL) into a
   cnext chain, each with a reference, for mcp__sub_end_chain() after unlocking. */
static mcp__sub *detach_subs_locked(mcp_conn *conn, const mcp_json *id)
{
    mcp__sub *chain = NULL;
    mcp__sub *s = conn->subs;
    while (s != NULL) {
        mcp__sub *next = s->cnext;
        if (id == NULL || mcp_json_equal(s->id, id)) {
            if (s->cprev != NULL) {
                s->cprev->cnext = s->cnext;
            } else {
                conn->subs = s->cnext;
            }
            if (s->cnext != NULL) {
                s->cnext->cprev = s->cprev;
            }
            s->in_conn = false;
            mcp__atomic_add(&s->refs, 1);
            s->cprev = NULL;
            s->cnext = chain;
            chain = s;
        }
        s = next;
    }
    return chain;
}

/* Under conn->lock: marks a call cancelled; a legacy call joins *legacy (with a
   reference) so that one waiting for client responses can be ended. */
static void mark_cancelled_locked(mcp_call *c, mcp_call **legacy)
{
    mcp__atomic_store(&c->cancelled, 1);
    if (c->session != NULL) {
        mcp__atomic_add(&c->refs, 1);
        c->cchain = *legacy;
        *legacy = c;
    }
}

static void abandon_chain(mcp_call *chain)
{
    while (chain != NULL) {
        mcp_call *next = chain->cchain;
        chain->cchain = NULL;
        mcp__session_abandon(chain);
        mcp__call_release(chain);
        chain = next;
    }
}

static void cancel_all(mcp_conn *conn, bool close)
{
    mcp_call *legacy = NULL;
    mcp__spin_lock(&conn->lock);
    if (close) {
        conn->closed = true;
    }
    for (mcp_call *c = conn->head; c != NULL; c = c->next) {
        mark_cancelled_locked(c, &legacy);
    }
    mcp__sub *chain = detach_subs_locked(conn, NULL);
    mcp__spin_unlock(&conn->lock);
    mcp__sub_end_chain(chain, false);
    abandon_chain(legacy);
}

void mcp_conn_cancel_all(mcp_conn *conn)
{
    if (conn != NULL) {
        cancel_all(conn, false);
    }
}

void mcp_conn_end_subscriptions(mcp_conn *conn)
{
    if (conn == NULL) {
        return;
    }
    mcp__spin_lock(&conn->lock);
    mcp__sub *chain = detach_subs_locked(conn, NULL);
    mcp__spin_unlock(&conn->lock);
    mcp__sub_end_chain(chain, true);
}

void mcp_conn_destroy(mcp_conn *conn)
{
    if (conn == NULL) {
        return;
    }
    cancel_all(conn, true);
    mcp__conn_unref(conn);
}

size_t mcp_conn_inflight(const mcp_conn *conn)
{
    if (conn == NULL) {
        return 0;
    }
    long n = mcp__atomic_load(&conn->inflight);
    return n > 0 ? (size_t)n : 0;
}

static bool conn_add(mcp_conn *conn, mcp_call *call)
{
    mcp__spin_lock(&conn->lock);
    if (conn->closed) {
        mcp__spin_unlock(&conn->lock);
        return false;
    }
    mcp__atomic_add(&conn->refs, 1);
    mcp__atomic_add(&conn->inflight, 1);
    call->conn = conn;
    call->prev = NULL;
    call->next = conn->head;
    if (conn->head != NULL) {
        conn->head->prev = call;
    }
    conn->head = call;
    mcp__spin_unlock(&conn->lock);
    return true;
}

void mcp__conn_remove(mcp_conn *conn, mcp_call *call)
{
    mcp__spin_lock(&conn->lock);
    if (call->prev != NULL) {
        call->prev->next = call->next;
    } else if (conn->head == call) {
        conn->head = call->next;
    }
    if (call->next != NULL) {
        call->next->prev = call->prev;
    }
    call->prev = call->next = NULL;
    mcp__atomic_add(&conn->inflight, -1);
    mcp__spin_unlock(&conn->lock);
}

bool mcp__conn_detach(mcp_call *call)
{
    mcp_conn *conn = call->conn;
    if (conn == NULL) {
        return mcp__atomic_load(&call->cancelled) == 0;
    }
    mcp__spin_lock(&conn->lock);
    /* Cancellation marks calls under this lock: checked and unlinked in one go, a call
       either was cancelled as a request or is out of the connection's reach. */
    bool cancelled = mcp__atomic_load(&call->cancelled) != 0;
    if (!cancelled) {
        if (call->prev != NULL) {
            call->prev->next = call->next;
        } else if (conn->head == call) {
            conn->head = call->next;
        }
        if (call->next != NULL) {
            call->next->prev = call->prev;
        }
        call->prev = call->next = NULL;
        mcp__atomic_add(&conn->inflight, -1);
        call->conn = NULL;
    }
    mcp__spin_unlock(&conn->lock);
    if (cancelled) {
        return false;
    }
    mcp__conn_unref(conn);
    return true;
}

static void conn_cancel(mcp_conn *conn, const mcp_json *id)
{
    mcp_call *legacy = NULL;
    mcp__spin_lock(&conn->lock);
    for (mcp_call *c = conn->head; c != NULL; c = c->next) {
        if (mcp_json_equal(c->id, id)) {
            mark_cancelled_locked(c, &legacy);
        }
    }
    mcp__sub *chain = detach_subs_locked(conn, id);
    mcp__spin_unlock(&conn->lock);
    mcp__sub_end_chain(chain, false);
    abandon_chain(legacy);
}

/* ------------------------------------------------------------------------- */
/* Exchange helpers                                                          */
/* ------------------------------------------------------------------------- */

typedef struct exchange {
    mcp_server *srv;
    mcp__catalog *cat; /* held for the dispatch; NULL until the message is a request */
    const mcp_sink *sink;
    mcp_json_builder *b;
    const mcp_json *id;
    bool rejected; /* the next error rejects malformed request metadata */
    bool legacy;   /* a request of an active legacy session */
} exchange;

unsigned mcp__error_flags(int64_t code)
{
    switch (code) {
    case MCP_RPC_PARSE_ERROR:
    case MCP_RPC_INVALID_REQUEST:
    case MCP_RPC_HEADER_MISMATCH:
    case MCP_RPC_MISSING_CLIENT_CAPABILITY:
    case MCP_RPC_UNSUPPORTED_PROTOCOL_VERSION:
        return MCP_SINK_REJECTED;
    case MCP_RPC_METHOD_NOT_FOUND:
        return MCP_SINK_NOT_FOUND;
    default:
        return 0;
    }
}

static void ex_done(const exchange *ex)
{
    if (ex->sink->done != NULL) {
        ex->sink->done(ex->sink->ctx);
    }
}

static void ex_send(const exchange *ex, mcp_json_mut *msg, unsigned flags)
{
    if (msg == NULL || mcp_json_builder_status(ex->b) != MCP_OK) {
        /* Retry with a fresh builder and a fixed message. */
        mcp_json_builder *fb = NULL;
        if (mcp_json_builder_create(ex->srv->alloc, &fb) == MCP_OK) {
            mcp__send_and_free(
                ex->sink, fb,
                mcp__rpc_error(fb, ex->id, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL),
                MCP_SINK_FINAL, ex->srv->alloc);
            mcp_json_builder_free(fb);
        }
        return;
    }
    mcp__send_and_free(ex->sink, ex->b, msg, MCP_SINK_FINAL | flags, ex->srv->alloc);
}

static void ex_error(const exchange *ex, int64_t code, mcp_str message, mcp_json_mut *data)
{
    unsigned flags = mcp__error_flags(code);
    if (ex->rejected && code == MCP_RPC_INVALID_PARAMS) {
        flags |= MCP_SINK_REJECTED;
    }
    if (ex->legacy) {
        /* 2025-11-25: errors travel as HTTP 200; a 404 would mean "no such session". */
        flags = ex->rejected ? MCP_SINK_REJECTED : 0;
    }
    ex_send(ex, mcp__rpc_error(ex->b, ex->id, code, message, data), flags);
}

static void ex_error2(const exchange *ex, int64_t code, mcp_str a, mcp_str c)
{
    mcp_json_mut *msg = mcp__mut_concat(ex->b, ex->srv->alloc, a, c);
    mcp_str text = {NULL, 0};
    if (mcp_json_mut_get_string(msg, &text) != MCP_OK) {
        text = a;
    }
    ex_error(ex, code, text, NULL);
}

static void ex_result(const exchange *ex, mcp_json_mut *result)
{
    ex_send(ex, mcp__rpc_result(ex->b, ex->id, result), 0);
}

/* ------------------------------------------------------------------------- */
/* Methods                                                                   */
/* ------------------------------------------------------------------------- */

static const struct {
    const char *name;
    mcp__method method;
} method_table[] = {
    {MCP_METHOD_SERVER_DISCOVER, MCP__M_DISCOVER},
    {MCP_METHOD_SUBSCRIPTIONS_LISTEN, MCP__M_SUBSCRIPTIONS_LISTEN},
    {MCP_METHOD_TOOLS_LIST, MCP__M_TOOLS_LIST},
    {MCP_METHOD_TOOLS_CALL, MCP__M_TOOLS_CALL},
    {MCP_METHOD_RESOURCES_LIST, MCP__M_RESOURCES_LIST},
    {MCP_METHOD_RESOURCES_READ, MCP__M_RESOURCES_READ},
    {MCP_METHOD_RESOURCES_TEMPLATES_LIST, MCP__M_RESOURCES_TEMPLATES_LIST},
    {MCP_METHOD_PROMPTS_LIST, MCP__M_PROMPTS_LIST},
    {MCP_METHOD_PROMPTS_GET, MCP__M_PROMPTS_GET},
    {MCP_METHOD_COMPLETION_COMPLETE, MCP__M_COMPLETE},
    {MCP_METHOD_INITIALIZE, MCP__M_INITIALIZE},
    {MCP_METHOD_PING, MCP__M_PING},
    {MCP_METHOD_LOGGING_SET_LEVEL, MCP__M_LOGGING_SET_LEVEL},
    {MCP_METHOD_RESOURCES_SUBSCRIBE, MCP__M_RESOURCES_SUBSCRIBE},
    {MCP_METHOD_RESOURCES_UNSUBSCRIBE, MCP__M_RESOURCES_UNSUBSCRIBE},
    {MCP_METHOD_TASKS_GET, MCP__M_TASKS_GET},
    {MCP_METHOD_TASKS_UPDATE, MCP__M_TASKS_UPDATE},
    {MCP_METHOD_TASKS_CANCEL, MCP__M_TASKS_CANCEL},
};

static mcp__method lookup_method(mcp_str name)
{
    for (size_t i = 0; i < MCP__ARRAY_LEN(method_table); i++) {
        if (mcp_str_eq(name, mcp_str_from_cstr(method_table[i].name))) {
            return method_table[i].method;
        }
    }
    return MCP__M_UNKNOWN;
}

/* True if the server declares the capability the method belongs to. */
static bool method_available(const mcp_server *srv, const mcp__catalog *cat, mcp__method m)
{
    switch (m) {
    case MCP__M_DISCOVER:
        return true;
    case MCP__M_SUBSCRIPTIONS_LISTEN:
        return srv->opts.list_changed != 0 || srv->opts.resource_updates || srv->tasks_enabled;
    case MCP__M_TOOLS_LIST:
    case MCP__M_TOOLS_CALL:
        return mcp__catalog_has_tools(srv, cat);
    case MCP__M_RESOURCES_LIST:
    case MCP__M_RESOURCES_READ:
    case MCP__M_RESOURCES_TEMPLATES_LIST:
        return mcp__catalog_has_resources(srv, cat);
    case MCP__M_PROMPTS_LIST:
    case MCP__M_PROMPTS_GET:
        return mcp__catalog_has_prompts(srv, cat);
    case MCP__M_COMPLETE:
        return srv->completion_fn != NULL;
    case MCP__M_TASKS_GET:
    case MCP__M_TASKS_UPDATE:
    case MCP__M_TASKS_CANCEL:
        return srv->tasks_enabled;
    default:
        return false;
    }
}

static bool is_tasks_method(mcp__method m)
{
    return m == MCP__M_TASKS_GET || m == MCP__M_TASKS_UPDATE || m == MCP__M_TASKS_CANCEL;
}

/* The same for a request of a legacy session. A capability the session was
   told about stays: its list is empty rather than gone. */
static bool legacy_method_available(const mcp_server *srv, const mcp__catalog *cat,
                                    const mcp_session *s, mcp__method m)
{
    switch (m) {
    case MCP__M_TOOLS_LIST:
    case MCP__M_TOOLS_CALL:
        return (s->server_caps & MCP__SCAP_TOOLS) != 0 || mcp__catalog_has_tools(srv, cat);
    case MCP__M_RESOURCES_LIST:
    case MCP__M_RESOURCES_READ:
    case MCP__M_RESOURCES_TEMPLATES_LIST:
        return (s->server_caps & MCP__SCAP_RESOURCES) != 0 || mcp__catalog_has_resources(srv, cat);
    case MCP__M_PROMPTS_LIST:
    case MCP__M_PROMPTS_GET:
        return (s->server_caps & MCP__SCAP_PROMPTS) != 0 || mcp__catalog_has_prompts(srv, cat);
    case MCP__M_PING:
        return true;
    case MCP__M_LOGGING_SET_LEVEL:
        return srv->opts.logging;
    case MCP__M_RESOURCES_SUBSCRIBE:
    case MCP__M_RESOURCES_UNSUBSCRIBE:
        return srv->opts.resource_updates && mcp__catalog_has_resources(srv, cat);
    case MCP__M_DISCOVER:
    case MCP__M_SUBSCRIPTIONS_LISTEN:
    case MCP__M_TASKS_GET:
    case MCP__M_TASKS_UPDATE:
    case MCP__M_TASKS_CANCEL:
        return false; /* stateless revisions only */
    default:
        return method_available(srv, cat, m);
    }
}

/* ------------------------------------------------------------------------- */
/* Per-request _meta                                                         */
/* ------------------------------------------------------------------------- */

typedef struct req_meta {
    mcp_str version;
    const mcp_json *caps;
    unsigned caps_bits;
    const mcp_json *client_info;
    int log_threshold;
    const mcp_json *progress_token;
} req_meta;

unsigned mcp__client_caps_bits(const mcp_json *caps)
{
    unsigned bits = 0;
    const mcp_json *e = mcp_json_obj_get(caps, MCP_STR("elicitation"));
    if (mcp_json_type_of(e) == MCP_JSON_OBJECT) {
        bool form = mcp_json_obj_get(e, MCP_STR("form")) != NULL;
        bool url = mcp_json_obj_get(e, MCP_STR("url")) != NULL;
        if (form || !url) {
            bits |= MCP_CLIENT_CAP_ELICITATION_FORM; /* {} means form only */
        }
        if (url) {
            bits |= MCP_CLIENT_CAP_ELICITATION_URL;
        }
    }
    const mcp_json *s = mcp_json_obj_get(caps, MCP_STR("sampling"));
    if (mcp_json_type_of(s) == MCP_JSON_OBJECT) {
        bits |= MCP_CLIENT_CAP_SAMPLING;
        if (mcp_json_obj_get(s, MCP_STR("tools")) != NULL) {
            bits |= MCP_CLIENT_CAP_SAMPLING_TOOLS;
        }
    }
    if (mcp_json_type_of(mcp_json_obj_get(caps, MCP_STR("roots"))) == MCP_JSON_OBJECT) {
        bits |= MCP_CLIENT_CAP_ROOTS;
    }
    const mcp_json *x = mcp_json_obj_get(caps, MCP_STR("extensions"));
    if (mcp_json_type_of(mcp_json_obj_get(x, MCP_STR(MCP_EXTENSION_TASKS))) == MCP_JSON_OBJECT) {
        bits |= MCP_CLIENT_CAP_TASKS;
    }
    return bits;
}

/* {"supported": [...], "requested": requested} */
static mcp_json_mut *versions_data(const exchange *ex, mcp_str requested)
{
    mcp_json_builder *b = ex->b;
    mcp_json_mut *data = mcp_json_mut_object(b);
    mcp_json_mut *supported = mcp_json_mut_array(b);
    for (size_t i = 0; i < ex->srv->version_count; i++) {
        if (mcp_json_mut_arr_push(b, supported, mcp_json_mut_string(b, ex->srv->versions[i])) !=
            MCP_OK) {
            return NULL;
        }
    }
    if (mcp_json_mut_obj_put(b, data, MCP_STR("supported"), supported) != MCP_OK ||
        mcp_json_mut_obj_put(b, data, MCP_STR("requested"), mcp_json_mut_string(b, requested)) !=
            MCP_OK) {
        return NULL;
    }
    return data;
}

static void version_error(const exchange *ex, mcp_str requested)
{
    ex_error(ex, MCP_RPC_UNSUPPORTED_PROTOCOL_VERSION, MCP_STR("Unsupported protocol version"),
             versions_data(ex, requested));
}

/*
 * A modern-only server does not implement initialize (-32601), and names the
 * versions it supports, since a legacy client may surface nothing else.
 */
static void initialize_error(const exchange *ex, const mcp_json *params)
{
    mcp_str requested;
    if (mcp_json_get_string(mcp_json_obj_get(params, MCP_STR("protocolVersion")), &requested) !=
        MCP_OK) {
        requested = (mcp_str){"", 0};
    }
    static const char modern_only[] = "Method not found: initialize. This server implements "
                                      "stateless protocol versions only:";
    static const char removed[] = "Method not found: initialize. Stateless protocol versions do "
                                  "not have it:";
    bool dual = ex->srv->legacy_version_count != 0;
    mcp__buf msg;
    mcp__buf_init(&msg, ex->srv->alloc, 0);
    mcp_status st = mcp__buf_append(&msg, dual ? removed : modern_only,
                                    (dual ? sizeof removed : sizeof modern_only) - 1);
    for (size_t i = 0; i < ex->srv->version_count && st == MCP_OK; i++) {
        st = mcp__buf_append_byte(&msg, ' ');
        if (st == MCP_OK) {
            st = mcp__buf_append(&msg, ex->srv->versions[i].ptr, ex->srv->versions[i].len);
        }
    }
    ex_error(ex, MCP_RPC_METHOD_NOT_FOUND,
             st == MCP_OK ? (mcp_str){msg.data, msg.len} : MCP_STR("Method not found: initialize"),
             versions_data(ex, requested));
    mcp__buf_dispose(&msg);
}

/* Validates params._meta. On failure the error is sent and false returned.
   hdr_version: the MCP-Protocol-Version header of an HTTP request, else NULL. */
static bool validate_meta(const exchange *ex, const mcp_json *params, const mcp_str *hdr_version,
                          req_meta *out)
{
    memset(out, 0, sizeof *out);
    out->log_threshold = -1;
    const mcp_json *meta = mcp_json_obj_get(params, MCP_STR("_meta"));
    if (mcp_json_type_of(meta) != MCP_JSON_OBJECT) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Invalid params: _meta is required"), NULL);
        return false;
    }
    if (mcp_json_get_string(mcp_json_obj_get(meta, MCP_STR(MCP_META_PROTOCOL_VERSION)),
                            &out->version) != MCP_OK) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS,
                 MCP_STR("Invalid params: _meta." MCP_META_PROTOCOL_VERSION " is required"), NULL);
        return false;
    }
    if (hdr_version != NULL && !mcp_str_eq(*hdr_version, out->version)) {
        ex_error(ex, MCP_RPC_HEADER_MISMATCH,
                 MCP_STR("Header mismatch: MCP-Protocol-Version header does not match "
                         "_meta." MCP_META_PROTOCOL_VERSION),
                 NULL);
        return false;
    }
    bool supported = false;
    for (size_t i = 0; i < ex->srv->version_count; i++) {
        supported = supported || mcp_str_eq(ex->srv->versions[i], out->version);
    }
    if (!supported) {
        version_error(ex, out->version);
        return false;
    }
    out->caps = mcp_json_obj_get(meta, MCP_STR(MCP_META_CLIENT_CAPABILITIES));
    if (mcp_json_type_of(out->caps) != MCP_JSON_OBJECT) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS,
                 MCP_STR("Invalid params: _meta." MCP_META_CLIENT_CAPABILITIES " is required"),
                 NULL);
        return false;
    }
    out->caps_bits = mcp__client_caps_bits(out->caps);
    out->client_info = mcp_json_obj_get(meta, MCP_STR(MCP_META_CLIENT_INFO));
    if (out->client_info != NULL) {
        mcp_str s;
        if (mcp_json_get_string(mcp_json_obj_get(out->client_info, MCP_STR("name")), &s) !=
                MCP_OK ||
            mcp_json_get_string(mcp_json_obj_get(out->client_info, MCP_STR("version")), &s) !=
                MCP_OK) {
            ex_error(ex, MCP_RPC_INVALID_PARAMS,
                     MCP_STR("Invalid params: _meta." MCP_META_CLIENT_INFO
                             " needs string name and version"),
                     NULL);
            return false;
        }
    }
    const mcp_json *level = mcp_json_obj_get(meta, MCP_STR(MCP_META_LOG_LEVEL));
    if (level != NULL) {
        mcp_str name;
        mcp_log_level lv;
        if (mcp_json_get_string(level, &name) != MCP_OK ||
            mcp_log_level_parse(name, &lv) != MCP_OK) {
            ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Invalid params: unknown log level"),
                     NULL);
            return false;
        }
        out->log_threshold = (int)lv;
    }
    out->progress_token = mcp_json_obj_get(meta, MCP_STR(MCP_META_PROGRESS_TOKEN));
    if (out->progress_token != NULL && !mcp__rpc_id_valid(out->progress_token)) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS,
                 MCP_STR("Invalid params: progressToken must be a string or an integer"), NULL);
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Streamable HTTP request metadata                                          */
/* ------------------------------------------------------------------------- */

static unsigned char ascii_lower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c - 'A' + 'a') : c;
}

static bool ascii_ieq_prefix(mcp_str s, size_t at, mcp_str with)
{
    if (s.len < at || s.len - at < with.len) {
        return false;
    }
    for (size_t i = 0; i < with.len; i++) {
        if (ascii_lower((unsigned char)s.ptr[at + i]) != ascii_lower((unsigned char)with.ptr[i])) {
            return false;
        }
    }
    return true;
}

/* RFC 9110 OWS around a field value is not part of it. */
static mcp_str trim_ows(mcp_str v)
{
    while (v.len != 0 && (v.ptr[0] == ' ' || v.ptr[0] == '\t')) {
        v.ptr++;
        v.len--;
    }
    while (v.len != 0 && (v.ptr[v.len - 1] == ' ' || v.ptr[v.len - 1] == '\t')) {
        v.len--;
    }
    return v;
}

/*
 * Finds the header `prefix` + `suffix` (case-insensitive). Returns the number
 * of field lines with that name; *value is the first one, trimmed.
 */
static size_t find_header(const mcp_inbound *in, mcp_str prefix, mcp_str suffix, mcp_str *value)
{
    size_t n = 0;
    for (size_t i = 0; i < in->header_count; i++) {
        mcp_str name = in->headers[i].name;
        if (name.len == prefix.len + suffix.len && ascii_ieq_prefix(name, 0, prefix) &&
            ascii_ieq_prefix(name, prefix.len, suffix)) {
            if (n++ == 0) {
                *value = trim_ows(in->headers[i].value);
            }
        }
    }
    return n;
}

/* Visible ASCII, space and tab only (RFC 9110 field values without obs-text). */
static bool header_chars_ok(mcp_str v)
{
    for (size_t i = 0; i < v.len; i++) {
        unsigned char c = (unsigned char)v.ptr[i];
        if (!((c >= 0x20 && c <= 0x7e) || c == '\t')) {
            return false;
        }
    }
    return true;
}

/*
 * Decodes a header value that may use the `=?base64?...?=` sentinel. On
 * success *out is either v itself or the decoded bytes in *owned (free it).
 */
static mcp_status header_decode(const mcp_allocator *alloc, mcp_str v, mcp_str *out, char **owned)
{
    *owned = NULL;
    if (!header_chars_ok(v)) {
        return MCP_ERR_PARSE;
    }
    static const char pre[] = "=?base64?";
    size_t pl = sizeof pre - 1;
    if (v.len < pl + 2 || memcmp(v.ptr, pre, pl) != 0 || v.ptr[v.len - 2] != '?' ||
        v.ptr[v.len - 1] != '=') {
        *out = v;
        return MCP_OK;
    }
    const char *b64 = v.ptr + pl;
    size_t n = v.len - pl - 2;
    size_t cap = mcp__base64_decoded_max(n) + 1;
    char *buf = mcp__malloc(alloc, cap);
    if (buf == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    size_t len = 0;
    mcp_status st = mcp__base64_decode(b64, n, MCP__B64_STD, buf, cap, &len);
    if (st == MCP_OK && !mcp_utf8_valid((mcp_str){buf, len})) {
        st = MCP_ERR_PARSE;
    }
    if (st != MCP_OK) {
        mcp__free(alloc, buf);
        return st == MCP_ERR_NO_MEMORY ? st : MCP_ERR_PARSE;
    }
    *owned = buf;
    *out = (mcp_str){buf, len};
    return MCP_OK;
}

static void mismatch(const exchange *ex, const char *what)
{
    ex_error2(ex, MCP_RPC_HEADER_MISMATCH, MCP_STR("Header mismatch: "), mcp_str_from_cstr(what));
}

/*
 * MCP-Protocol-Version and Mcp-Method: present once, Mcp-Method equal to the
 * body's method. On failure the error is sent and false returned.
 */
static bool check_standard_headers(const exchange *ex, const mcp_inbound *in, mcp_str method,
                                   mcp_str *version)
{
    mcp_str m = {NULL, 0};
    size_t nv = find_header(in, MCP_STR("MCP-Protocol-Version"), MCP_STR(""), version);
    size_t nm = find_header(in, MCP_STR("Mcp-Method"), MCP_STR(""), &m);
    if (nv == 0) {
        mismatch(ex, "missing MCP-Protocol-Version header");
    } else if (nv > 1 || !header_chars_ok(*version)) {
        mismatch(ex, "invalid MCP-Protocol-Version header");
    } else if (nm == 0) {
        mismatch(ex, "missing Mcp-Method header");
    } else if (nm > 1 || !header_chars_ok(m)) {
        mismatch(ex, "invalid Mcp-Method header");
    } else if (!mcp_str_eq(m, method)) {
        mismatch(ex, "Mcp-Method header does not match the request method");
    } else {
        return true;
    }
    return false;
}

/* Mcp-Name for tools/call, prompts/get, resources/read and tasks/{get,update,cancel}. */
static bool check_name_header(const exchange *ex, const mcp_inbound *in, mcp__method method,
                              const mcp_json *params)
{
    const char *field = method == MCP__M_RESOURCES_READ ? "uri"
                        : is_tasks_method(method)       ? "taskId"
                                                        : "name";
    if (method != MCP__M_TOOLS_CALL && method != MCP__M_PROMPTS_GET &&
        method != MCP__M_RESOURCES_READ && !is_tasks_method(method)) {
        return true;
    }
    mcp_str body;
    if (mcp_json_get_string(mcp_json_obj_get(params, mcp_str_from_cstr(field)), &body) != MCP_OK) {
        return true; /* the parameter check reports the malformed body */
    }
    mcp_str raw = {NULL, 0};
    size_t n = find_header(in, MCP_STR("Mcp-Name"), MCP_STR(""), &raw);
    if (n == 0) {
        mismatch(ex, "missing Mcp-Name header");
        return false;
    }
    mcp_str value = {NULL, 0};
    char *owned = NULL;
    mcp_status st = n == 1 ? header_decode(ex->srv->alloc, raw, &value, &owned) : MCP_ERR_PARSE;
    bool ok = st == MCP_OK && mcp_str_eq(value, body);
    mcp__free(ex->srv->alloc, owned);
    if (st == MCP_ERR_NO_MEMORY) {
        ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
    } else if (st != MCP_OK) {
        mismatch(ex, "invalid Mcp-Name header");
    } else if (!ok) {
        mismatch(ex, "Mcp-Name header does not match the request body");
    }
    return ok;
}

/* Parses a decimal integer header value, allowing a zero fraction ("42.0"). */
static bool parse_header_int(mcp_str v, int64_t *out)
{
    size_t i = 0;
    bool neg = false;
    if (i < v.len && v.ptr[i] == '-') {
        neg = true;
        i++;
    }
    size_t start = i;
    uint64_t mag = 0;
    while (i < v.len && v.ptr[i] >= '0' && v.ptr[i] <= '9') {
        unsigned d = (unsigned)(v.ptr[i] - '0');
        if (mag > (UINT64_MAX - d) / 10) {
            return false;
        }
        mag = mag * 10 + d;
        i++;
    }
    if (i == start) {
        return false;
    }
    if (i < v.len && v.ptr[i] == '.') {
        i++;
        size_t fstart = i;
        while (i < v.len && v.ptr[i] == '0') {
            i++;
        }
        if (i == fstart) {
            return false;
        }
    }
    if (i != v.len || mag > (uint64_t)INT64_MAX + (neg ? 1u : 0u)) {
        return false;
    }
    *out = neg ? (int64_t)(0 - mag) : (int64_t)mag;
    return true;
}

/* True if the header text represents the primitive body value. */
static bool header_matches_value(mcp_str text, const mcp_json *v)
{
    mcp_str s;
    bool b;
    int64_t i;
    double d;
    int64_t h;
    switch (mcp_json_type_of(v)) {
    case MCP_JSON_STRING:
        return mcp_json_get_string(v, &s) == MCP_OK && mcp_str_eq(s, text);
    case MCP_JSON_BOOL:
        return mcp_json_get_bool(v, &b) == MCP_OK &&
               mcp_str_eq(text, b ? MCP_STR("true") : MCP_STR("false"));
    case MCP_JSON_NUMBER:
        if (!parse_header_int(text, &h)) {
            return false;
        }
        if (mcp_json_get_int64(v, &i) == MCP_OK) {
            return i == h;
        }
        return mcp_json_get_double(v, &d) == MCP_OK && d == (double)h && d >= -9007199254740991.0 &&
               d <= 9007199254740991.0;
    default:
        return true; /* not a primitive: nothing a header could carry */
    }
}

/* Mcp-Param-* headers of the tool's x-mcp-header parameters. */
static bool check_param_headers(const exchange *ex, const mcp_inbound *in, const mcp__entry *tool,
                                const mcp_json *arguments)
{
    for (size_t p = 0; p < tool->hdr_count; p++) {
        const mcp__hdr_param *hp = &tool->hdr_params[p];
        const mcp_json *v = arguments;
        for (size_t k = 0; k < hp->depth && v != NULL; k++) {
            v = mcp_json_type_of(v) == MCP_JSON_OBJECT ? mcp_json_obj_get(v, hp->path[k]) : NULL;
        }
        if (v == NULL || mcp_json_type_of(v) == MCP_JSON_NULL) {
            continue; /* no value: the client omits the header and none is expected */
        }
        mcp_str raw = {NULL, 0};
        size_t n = find_header(in, MCP_STR("Mcp-Param-"), hp->header, &raw);
        if (n == 0) {
            ex_error2(ex, MCP_RPC_HEADER_MISMATCH, MCP_STR("Header mismatch: missing Mcp-Param-"),
                      hp->header);
            return false;
        }
        mcp_str value = {NULL, 0};
        char *owned = NULL;
        mcp_status st = n == 1 ? header_decode(ex->srv->alloc, raw, &value, &owned) : MCP_ERR_PARSE;
        bool ok = st == MCP_OK && header_matches_value(value, v);
        mcp__free(ex->srv->alloc, owned);
        if (st == MCP_ERR_NO_MEMORY) {
            ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
            return false;
        }
        if (!ok) {
            ex_error2(ex, MCP_RPC_HEADER_MISMATCH,
                      st == MCP_OK
                          ? MCP_STR("Header mismatch: value differs from the body: Mcp-Param-")
                          : MCP_STR("Header mismatch: invalid Mcp-Param-"),
                      hp->header);
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* server/discover and lists                                                 */
/* ------------------------------------------------------------------------- */

static mcp_status put_cache(mcp_json_builder *b, mcp_json_mut *obj, mcp_cache_hint h)
{
    MCP__TRY(mcp_json_mut_obj_put(b, obj, MCP_STR("ttlMs"), mcp_json_mut_int64(b, h.ttl_ms)));
    return mcp_json_mut_obj_put(b, obj, MCP_STR("cacheScope"),
                                mcp_json_mut_string(b, h.scope == MCP_CACHE_PUBLIC
                                                           ? MCP_STR("public")
                                                           : MCP_STR("private")));
}

static mcp_status finish_result(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *res)
{
    MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("resultType"),
                                  mcp_json_mut_string(b, MCP_STR(MCP_RESULT_TYPE_COMPLETE))));
    mcp_json_mut *meta = mcp__result_meta(srv, b, NULL);
    if (meta != NULL) {
        MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("_meta"), meta));
    }
    return mcp_json_builder_status(b);
}

static void handle_discover(const exchange *ex)
{
    mcp_server *srv = ex->srv;
    mcp_json_builder *b = ex->b;
    mcp_json_mut *res = mcp_json_mut_object(b);
    mcp_json_mut *versions = mcp_json_mut_array(b);
    mcp_status st = MCP_OK;
    for (size_t i = 0; i < srv->version_count && st == MCP_OK; i++) {
        st = mcp_json_mut_arr_push(b, versions, mcp_json_mut_string(b, srv->versions[i]));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, res, MCP_STR("supportedVersions"), versions);
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, res, MCP_STR("capabilities"),
                                  mcp_json_mut_copy(b, mcp_json_doc_root(ex->cat->capabilities)));
    }
    if (st == MCP_OK && srv->opts.instructions.len != 0) {
        st = mcp_json_mut_obj_put(b, res, MCP_STR("instructions"),
                                  mcp_json_mut_string(b, srv->opts.instructions));
    }
    if (st == MCP_OK) {
        st = put_cache(b, res, srv->opts.discover_cache);
    }
    if (st == MCP_OK) {
        st = finish_result(srv, b, res);
    }
    ex_result(ex, st == MCP_OK ? res : NULL);
}

/* Cursor: base64url of "mcp1" + offset (u32, big-endian). Opaque to clients. */
static mcp_json_mut *make_cursor(mcp_json_builder *b, size_t offset)
{
    uint8_t raw[8] = {'m',
                      'c',
                      'p',
                      '1',
                      (uint8_t)(offset >> 24),
                      (uint8_t)(offset >> 16),
                      (uint8_t)(offset >> 8),
                      (uint8_t)offset};
    char text[16];
    size_t len = 0;
    if (mcp__base64_encode(raw, sizeof raw, MCP__B64_URL_NOPAD, text, sizeof text, &len) !=
        MCP_OK) {
        return NULL;
    }
    return mcp_json_mut_string(b, (mcp_str){text, len});
}

static bool parse_cursor(mcp_str text, size_t count, size_t *offset)
{
    uint8_t raw[8];
    size_t len = 0;
    if (text.len != 11 ||
        mcp__base64_decode(text.ptr, text.len, MCP__B64_URL_NOPAD, raw, sizeof raw, &len) !=
            MCP_OK ||
        len != 8 || memcmp(raw, "mcp1", 4) != 0) {
        return false;
    }
    size_t off = ((size_t)raw[4] << 24) | ((size_t)raw[5] << 16) | ((size_t)raw[6] << 8) | raw[7];
    if (off == 0 || off >= count) {
        return false; /* page 1 has no cursor; past-the-end offsets are never issued */
    }
    *offset = off;
    return true;
}

static void handle_list(const exchange *ex, const mcp_json *params, const mcp__registry *reg,
                        const char *field)
{
    mcp_server *srv = ex->srv;
    mcp_json_builder *b = ex->b;
    size_t offset = 0;
    const mcp_json *cursor = mcp_json_obj_get(params, MCP_STR("cursor"));
    if (cursor != NULL) {
        mcp_str text;
        if (mcp_json_get_string(cursor, &text) != MCP_OK ||
            !parse_cursor(text, reg->count, &offset)) {
            ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Invalid cursor"), NULL);
            return;
        }
    }
    size_t end = offset + srv->opts.page_size;
    if (end > reg->count || end < offset) {
        end = reg->count;
    }
    mcp_json_mut *res = mcp_json_mut_object(b);
    mcp_json_mut *items = mcp_json_mut_array(b);
    mcp_status st = MCP_OK;
    for (size_t i = offset; i < end && st == MCP_OK; i++) {
        st = mcp_json_mut_arr_push(b, items,
                                   mcp_json_mut_copy(b, mcp_json_doc_root(reg->items[i]->desc)));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, res, mcp_str_from_cstr(field), items);
    }
    if (st == MCP_OK && end < reg->count) {
        st = mcp_json_mut_obj_put(b, res, MCP_STR("nextCursor"), make_cursor(b, end));
    }
    if (st == MCP_OK && !ex->legacy) {
        st = put_cache(b, res, srv->opts.list_cache);
    }
    if (st == MCP_OK && !ex->legacy) {
        st = finish_result(srv, b, res);
    }
    ex_result(ex, st == MCP_OK ? res : NULL);
}

/* ------------------------------------------------------------------------- */
/* Handler calls                                                             */
/* ------------------------------------------------------------------------- */

static const mcp__entry *match_template(const mcp__catalog *cat, mcp_str uri, mcp_call *call)
{
    for (size_t i = 0; i < cat->templates.count; i++) {
        const mcp__entry *e = cat->templates.items[i];
        if (mcp__uritemplate_match(e->tmpl, uri, call->vars)) {
            call->var_count = mcp__uritemplate_var_count(e->tmpl);
            return e;
        }
    }
    return NULL;
}

/* Fills the call from params; on a protocol error sends it and returns false. */
static bool prepare_call(const exchange *ex, mcp_call *call, const mcp_json *params)
{
    const mcp__catalog *cat = ex->cat;
    mcp_str s;
    switch (call->method) {
    case MCP__M_TOOLS_CALL: {
        call->kind = MCP_CALL_TOOL;
        if (mcp_json_get_string(mcp_json_obj_get(params, MCP_STR("name")), &call->name) != MCP_OK) {
            ex_error(ex, MCP_RPC_INVALID_PARAMS,
                     MCP_STR("Invalid params for tools/call: 'name' must be a string"), NULL);
            return false;
        }
        call->arguments = mcp_json_obj_get(params, MCP_STR("arguments"));
        if (call->arguments != NULL && mcp_json_type_of(call->arguments) != MCP_JSON_OBJECT) {
            ex_error(ex, MCP_RPC_INVALID_PARAMS,
                     MCP_STR("Invalid params for tools/call: 'arguments' must be an object"), NULL);
            return false;
        }
        call->entry = mcp__registry_find(&cat->tools, call->name);
        if (call->entry == NULL) {
            ex_error2(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Unknown tool: "), call->name);
            return false;
        }
        return true;
    }
    case MCP__M_RESOURCES_READ: {
        call->kind = MCP_CALL_RESOURCE;
        if (mcp_json_get_string(mcp_json_obj_get(params, MCP_STR("uri")), &call->name) != MCP_OK) {
            ex_error(ex, MCP_RPC_INVALID_PARAMS,
                     MCP_STR("Invalid params for resources/read: 'uri' must be a string"), NULL);
            return false;
        }
        call->entry = mcp__registry_find(&cat->resources, call->name);
        if (call->entry == NULL) {
            call->entry = match_template(cat, call->name, call);
        }
        if (call->entry == NULL) {
            mcp_json_mut *data = mcp_json_mut_object(ex->b);
            if (mcp_json_mut_obj_put(ex->b, data, MCP_STR("uri"),
                                     mcp_json_mut_string(ex->b, call->name)) != MCP_OK) {
                data = NULL;
            }
            ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Resource not found"), data);
            return false;
        }
        if (call->entry->has_cache) {
            call->cache = call->entry->cache;
        }
        return true;
    }
    case MCP__M_PROMPTS_GET: {
        call->kind = MCP_CALL_PROMPT;
        if (mcp_json_get_string(mcp_json_obj_get(params, MCP_STR("name")), &call->name) != MCP_OK) {
            ex_error(ex, MCP_RPC_INVALID_PARAMS,
                     MCP_STR("Invalid params for prompts/get: 'name' must be a string"), NULL);
            return false;
        }
        call->arguments = mcp_json_obj_get(params, MCP_STR("arguments"));
        if (call->arguments != NULL) {
            bool ok = mcp_json_type_of(call->arguments) == MCP_JSON_OBJECT;
            mcp_json_iter it;
            if (ok && mcp_json_obj_iter_init(call->arguments, &it)) {
                const mcp_json *v;
                mcp_str k;
                while (ok && (v = mcp_json_obj_iter_next(&it, &k)) != NULL) {
                    ok = mcp_json_type_of(v) == MCP_JSON_STRING;
                }
            }
            if (!ok) {
                ex_error(ex, MCP_RPC_INVALID_PARAMS,
                         MCP_STR("Invalid params for prompts/get: 'arguments' must be an object "
                                 "of strings"),
                         NULL);
                return false;
            }
        }
        call->entry = mcp__registry_find(&cat->prompts, call->name);
        if (call->entry == NULL) {
            ex_error2(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Unknown prompt: "), call->name);
            return false;
        }
        for (size_t i = 0; i < call->entry->required_count; i++) {
            if (mcp_json_obj_get(call->arguments, call->entry->required_args[i]) == NULL) {
                ex_error2(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Missing required argument: "),
                          call->entry->required_args[i]);
                return false;
            }
        }
        return true;
    }
    case MCP__M_COMPLETE: {
        call->kind = MCP_CALL_COMPLETION;
        const mcp_json *ref = mcp_json_obj_get(params, MCP_STR("ref"));
        const mcp_json *arg = mcp_json_obj_get(params, MCP_STR("argument"));
        bool ok = mcp_json_get_string(mcp_json_obj_get(ref, MCP_STR("type")), &s) == MCP_OK &&
                  mcp_json_get_string(mcp_json_obj_get(arg, MCP_STR("name")), &call->arg_name) ==
                      MCP_OK &&
                  mcp_json_get_string(mcp_json_obj_get(arg, MCP_STR("value")), &call->arg_value) ==
                      MCP_OK;
        if (ok && mcp_str_eq(s, MCP_STR("ref/prompt"))) {
            call->ref_is_prompt = true;
            ok = mcp_json_get_string(mcp_json_obj_get(ref, MCP_STR("name")), &call->name) == MCP_OK;
        } else if (ok && mcp_str_eq(s, MCP_STR("ref/resource"))) {
            ok = mcp_json_get_string(mcp_json_obj_get(ref, MCP_STR("uri")), &call->name) == MCP_OK;
        } else {
            ok = false;
        }
        const mcp_json *context = mcp_json_obj_get(params, MCP_STR("context"));
        if (ok && context != NULL) {
            call->arguments = mcp_json_obj_get(context, MCP_STR("arguments"));
            ok = mcp_json_type_of(context) == MCP_JSON_OBJECT &&
                 (call->arguments == NULL || mcp_json_type_of(call->arguments) == MCP_JSON_OBJECT);
        }
        if (!ok) {
            ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Invalid params for completion/complete"),
                     NULL);
            return false;
        }
        if (call->ref_is_prompt && mcp__registry_find(&cat->prompts, call->name) == NULL) {
            ex_error2(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Unknown prompt: "), call->name);
            return false;
        }
        if (!call->ref_is_prompt && mcp__registry_find(&cat->templates, call->name) == NULL) {
            ex_error2(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Unknown resource template: "),
                      call->name);
            return false;
        }
        return true;
    }
    default:
        ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
        return false;
    }
}

/* Multi round-trip fields of tools/call, resources/read and prompts/get. */
static bool prepare_mrtr(const exchange *ex, mcp_call *call, const mcp_json *params)
{
    if (call->kind == MCP_CALL_COMPLETION) {
        return true;
    }
    call->input_responses = mcp_json_obj_get(params, MCP_STR("inputResponses"));
    if (call->input_responses != NULL &&
        mcp_json_type_of(call->input_responses) != MCP_JSON_OBJECT) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS,
                 MCP_STR("Invalid params: inputResponses must be an object"), NULL);
        return false;
    }
    const mcp_json *state = mcp_json_obj_get(params, MCP_STR("requestState"));
    if (state == NULL) {
        return true;
    }
    mcp_str sealed;
    mcp_status st = mcp_json_get_string(state, &sealed);
    if (st == MCP_OK) {
        st = mcp__state_open(call, sealed);
    }
    if (st == MCP_ERR_NO_MEMORY) {
        ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
        return false;
    }
    if (st != MCP_OK) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Invalid or expired requestState"), NULL);
        return false;
    }
    if (call->round > ex->srv->opts.max_input_rounds) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Too many input rounds"), NULL);
        return false;
    }
    return true;
}

/* Returns MCP_PENDING if the handler deferred, else MCP_OK (exchange complete). */
static mcp_status handle_call(const exchange *ex, mcp_json_doc **doc, const mcp__rpc_msg *msg,
                              mcp__method method, const req_meta *meta, const mcp_inbound *in)
{
    mcp_server *srv = ex->srv;
    mcp_call *call = NULL;
    if (mcp__call_new(srv, ex->sink, &call) != MCP_OK) {
        ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
        ex_done(ex);
        return MCP_OK;
    }
    call->method = method;
    call->method_name = msg->method;
    call->id = msg->id;
    call->params = msg->params;
    call->version = meta->version;
    call->caps = meta->caps;
    call->caps_bits = meta->caps_bits;
    call->client_info = meta->client_info;
    call->log_threshold = meta->log_threshold;
    call->progress_token = meta->progress_token;
    if (in->principal.len != 0 || in->scopes.len != 0) {
        char *p = mcp__malloc(srv->alloc, in->principal.len + in->scopes.len);
        if (p == NULL) {
            mcp__call_release(call);
            ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
            ex_done(ex);
            return MCP_OK;
        }
        if (in->principal.len != 0) {
            memcpy(p, in->principal.ptr, in->principal.len);
        }
        if (in->scopes.len != 0) {
            memcpy(p + in->principal.len, in->scopes.ptr, in->scopes.len);
        }
        call->principal_buf = p;
        call->principal = (mcp_str){p, in->principal.len};
        call->scopes = (mcp_str){p + in->principal.len, in->scopes.len};
    }

    mcp__atomic_add(&ex->cat->refs, 1);
    call->catalog = ex->cat;
    if (!prepare_call(ex, call, msg->params) ||
        (in->http && !ex->legacy && call->kind == MCP_CALL_TOOL &&
         !check_param_headers(ex, in, call->entry, call->arguments)) ||
        (!ex->legacy && !prepare_mrtr(ex, call, msg->params))) {
        mcp__call_release(call);
        ex_done(ex);
        return MCP_OK;
    }
    /* The call now owns the document and answers on its own builder. */
    call->doc = *doc;
    *doc = NULL;
    if (ex->legacy) {
        call->legacy = true;
        mcp__session_add_call(in->session, call);
    }
    if (in->conn != NULL && !conn_add(in->conn, call)) {
        mcp__atomic_store(&call->cancelled, 1);
    }

    mcp_handler_fn fn = call->kind == MCP_CALL_COMPLETION ? srv->completion_fn : call->entry->fn;
    void *user = call->kind == MCP_CALL_COMPLETION ? srv->completion_user : call->entry->user;
    mcp__atomic_add(&call->refs, 1); /* the handler's reference, dropped by finish or complete */
    mcp_status st;
    if (call->kind == MCP_CALL_TOOL && call->entry->task_support == MCP_TASK_REQUIRED &&
        !mcp_call_tasks_available(call)) {
        /* -32021 naming the extension (-32602 in a legacy session), before the handler runs */
        st = mcp__call_record_missing(call, MCP_CLIENT_CAP_TASKS);
        st = st == MCP_OK ? MCP_ERR_UNSUPPORTED : st;
    } else {
        st = fn(call, user);
    }
    if (st != MCP_PENDING) {
        mcp__call_settle(call, st); /* finishes, or sends a legacy call's input requests */
    }
    /* MCP_OK promises that done has run. A handler completing on another
       thread sets finished before it sends and runs done, so finished alone
       would report an exchange over while its response is still on the way. */
    bool answered = mcp__atomic_load(&call->answered) != 0;
    mcp__call_release(call); /* dispatch's reference */
    return answered ? MCP_OK : MCP_PENDING;
}

/* -32021 naming the Tasks extension. */
static void tasks_capability_error(const exchange *ex)
{
    mcp_json_builder *b = ex->b;
    mcp_json_mut *data = mcp_json_mut_object(b);
    mcp_json_mut *req = mcp_json_mut_object(b);
    mcp_json_mut *x = mcp_json_mut_object(b);
    if (mcp_json_mut_obj_put(b, x, MCP_STR(MCP_EXTENSION_TASKS), mcp_json_mut_object(b)) !=
            MCP_OK ||
        mcp_json_mut_obj_put(b, req, MCP_STR("extensions"), x) != MCP_OK ||
        mcp_json_mut_obj_put(b, data, MCP_STR("requiredCapabilities"), req) != MCP_OK) {
        data = NULL;
    }
    ex_error(ex, MCP_RPC_MISSING_CLIENT_CAPABILITY, MCP_STR("Missing required client capability"),
             data);
}

/* tasks/get, tasks/update and tasks/cancel. */
static void handle_tasks(const exchange *ex, mcp__method method, const mcp_json *params,
                         const req_meta *meta, const mcp_inbound *in)
{
    if ((meta->caps_bits & MCP_CLIENT_CAP_TASKS) == 0) {
        tasks_capability_error(ex);
        ex_done(ex);
        return;
    }
    mcp__task_reply reply;
    mcp__tasks_request(ex->srv, method, params, in->principal, ex->b, &reply);
    if (reply.result != NULL && finish_result(ex->srv, ex->b, reply.result) == MCP_OK) {
        ex_result(ex, reply.result);
    } else if (reply.result != NULL) {
        ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
    } else {
        ex_error(ex, reply.code, mcp_str_from_cstr(reply.message), NULL);
    }
    ex_done(ex);
    if (reply.resume != NULL) {
        mcp__task_resume(reply.resume); /* after the acknowledgement: it may run long */
    }
}

/* ------------------------------------------------------------------------- */
/* Entry point                                                               */
/* ------------------------------------------------------------------------- */

static void handle_notification(const mcp__rpc_msg *msg, const mcp_inbound *in)
{
    mcp_session *s = mcp_session_is_active(in->session) ? in->session : NULL;
    if (mcp_str_eq(msg->method, MCP_STR(MCP_NOTIFICATION_CANCELLED))) {
        const mcp_json *id = mcp_json_obj_get(msg->params, MCP_STR("requestId"));
        if (!mcp__rpc_id_valid(id)) {
            return;
        }
        if (in->conn != NULL) {
            conn_cancel(in->conn, id);
        }
        if (s != NULL) {
            mcp__session_cancel(s, id); /* over HTTP the request came on another stream */
        }
    } else if (s != NULL && mcp_str_eq(msg->method, MCP_STR(MCP_NOTIFICATION_INITIALIZED))) {
        mcp__session_set_ready(s);
    }
    /* Other notifications carry nothing the server must act on. */
}

/* ------------------------------------------------------------------------- */
/* Legacy sessions                                                           */
/* ------------------------------------------------------------------------- */

/* initialize: activates the transport's session. */
static void handle_initialize(exchange *ex, const mcp__rpc_msg *msg, const mcp_inbound *in)
{
    mcp_server *srv = ex->srv;
    mcp_session *s = in->session;
    mcp_str requested;
    /* Without protocolVersion it is a stateless request for a method that
       revision removed: -32601 (HTTP 404), as for a modern-only server. */
    if (s == NULL || srv->legacy_version_count == 0 ||
        mcp_json_get_string(mcp_json_obj_get(msg->params, MCP_STR("protocolVersion")),
                            &requested) != MCP_OK) {
        initialize_error(ex, msg->params);
        return;
    }
    if (mcp_session_is_active(s)) {
        ex_error(ex, MCP_RPC_INVALID_REQUEST,
                 MCP_STR("Invalid Request: the session is already initialized"), NULL);
        return;
    }
    const mcp_json *caps = mcp_json_obj_get(msg->params, MCP_STR("capabilities"));
    const mcp_json *info = mcp_json_obj_get(msg->params, MCP_STR("clientInfo"));
    mcp_str name;
    mcp_str version;
    if (mcp_json_type_of(caps) != MCP_JSON_OBJECT ||
        (info != NULL &&
         (mcp_json_get_string(mcp_json_obj_get(info, MCP_STR("name")), &name) != MCP_OK ||
          mcp_json_get_string(mcp_json_obj_get(info, MCP_STR("version")), &version) != MCP_OK))) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS,
                 MCP_STR("Invalid params for initialize: capabilities and clientInfo are "
                         "required"),
                 NULL);
        return;
    }
    /* The requested version if supported, else the newest one supported. */
    mcp_str chosen = srv->legacy_versions[0];
    for (size_t i = 0; i < srv->legacy_version_count; i++) {
        if (mcp_str_eq(srv->legacy_versions[i], requested)) {
            chosen = requested;
        }
    }
    mcp_json_builder *b = ex->b;
    ex->cat = mcp__catalog_acquire(srv);
    mcp_json_mut *res = mcp_json_mut_object(b);
    mcp_status st =
        mcp_json_mut_obj_put(b, res, MCP_STR("protocolVersion"), mcp_json_mut_string(b, chosen));
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(
            b, res, MCP_STR("capabilities"),
            mcp_json_mut_copy(b, mcp_json_doc_root(ex->cat->legacy_capabilities)));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, res, MCP_STR("serverInfo"),
                                  mcp_json_mut_copy(b, mcp_json_doc_root(srv->server_info)));
    }
    if (st == MCP_OK && srv->opts.instructions.len != 0) {
        st = mcp_json_mut_obj_put(b, res, MCP_STR("instructions"),
                                  mcp_json_mut_string(b, srv->opts.instructions));
    }
    if (st == MCP_OK) {
        st = mcp_json_builder_status(b);
    }
    /* Activate last: the transport may publish the session as soon as it is active. */
    if (st == MCP_OK) {
        unsigned server_caps =
            (mcp__catalog_has_tools(srv, ex->cat) ? MCP__SCAP_TOOLS : 0u) |
            (mcp__catalog_has_resources(srv, ex->cat) ? MCP__SCAP_RESOURCES : 0u) |
            (mcp__catalog_has_prompts(srv, ex->cat) ? MCP__SCAP_PROMPTS : 0u);
        st = mcp__session_activate(s, chosen, caps, info, server_caps);
    }
    if (st != MCP_OK) {
        ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
        return;
    }
    ex_result(ex, res);
}

static void handle_set_level(const exchange *ex, mcp_session *s, const mcp_json *params)
{
    mcp_str name;
    mcp_log_level level;
    if (mcp_json_get_string(mcp_json_obj_get(params, MCP_STR("level")), &name) != MCP_OK ||
        mcp_log_level_parse(name, &level) != MCP_OK) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Invalid params: unknown log level"), NULL);
        return;
    }
    mcp__atomic_store(&s->log_level, (long)level);
    ex_result(ex, mcp_json_mut_object(ex->b));
}

static void handle_subscribe(const exchange *ex, const mcp_inbound *in, const mcp_json *params,
                             bool on)
{
    mcp_str uri;
    if (mcp_json_get_string(mcp_json_obj_get(params, MCP_STR("uri")), &uri) != MCP_OK ||
        uri.len == 0) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Invalid params: 'uri' must be a string"),
                 NULL);
        return;
    }
    if (on && !mcp__subscribe_allowed(ex->srv, uri, in)) {
        /* Answered like an unknown resource, so a refusal does not reveal that it exists. */
        mcp_json_mut *data = mcp_json_mut_object(ex->b);
        if (mcp_json_mut_obj_put(ex->b, data, MCP_STR("uri"), mcp_json_mut_string(ex->b, uri)) !=
            MCP_OK) {
            data = NULL;
        }
        ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Resource not found"), data);
        return;
    }
    mcp_session *s = in->session;
    mcp_status st = mcp__session_subscribe(s, uri, on);
    if (st == MCP_ERR_LIMIT_EXCEEDED) {
        ex_error(ex, MCP_RPC_INVALID_PARAMS, MCP_STR("Too many resource subscriptions"), NULL);
    } else if (st != MCP_OK) {
        ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
    } else {
        ex_result(ex, mcp_json_mut_object(ex->b));
    }
}

/* False if the MCP-Protocol-Version header names another revision than the session's. */
static bool session_header_ok(const mcp_inbound *in)
{
    if (!in->http) {
        return true;
    }
    mcp_str v = {NULL, 0};
    size_t n = find_header(in, MCP_STR("MCP-Protocol-Version"), MCP_STR(""), &v);
    return n == 0 || (n == 1 && mcp_str_eq(v, mcp_session_protocol_version(in->session)));
}

/* 400 Bad Request, for session_header_ok(). */
static void session_header_error(exchange *ex)
{
    ex->legacy = true;
    ex->rejected = true;
    ex_error(ex, MCP_RPC_INVALID_REQUEST,
             MCP_STR("Invalid Request: MCP-Protocol-Version does not match the session"), NULL);
}

/* A request of an active legacy session. */
static mcp_status handle_legacy_request(exchange *ex, mcp_json_doc **doc, const mcp__rpc_msg *msg,
                                        mcp__method method, const mcp_inbound *in)
{
    mcp_server *srv = ex->srv;
    mcp_session *s = in->session;
    ex->legacy = true;
    mcp_str session_version = {s->version, s->version_len};
    if (!session_header_ok(in)) {
        session_header_error(ex);
        ex_done(ex);
        return MCP_OK;
    }
    ex->cat = mcp__catalog_acquire(srv);
    if (method == MCP__M_UNKNOWN || !legacy_method_available(srv, ex->cat, s, method)) {
        ex_error2(ex, MCP_RPC_METHOD_NOT_FOUND, MCP_STR("Method not found: "), msg->method);
        ex_done(ex);
        return MCP_OK;
    }
    switch (method) {
    case MCP__M_PING:
        ex_result(ex, mcp_json_mut_object(ex->b));
        break;
    case MCP__M_LOGGING_SET_LEVEL:
        handle_set_level(ex, s, msg->params);
        break;
    case MCP__M_RESOURCES_SUBSCRIBE:
    case MCP__M_RESOURCES_UNSUBSCRIBE:
        handle_subscribe(ex, in, msg->params, method == MCP__M_RESOURCES_SUBSCRIBE);
        break;
    case MCP__M_TOOLS_LIST:
        handle_list(ex, msg->params, &ex->cat->tools, "tools");
        break;
    case MCP__M_RESOURCES_LIST:
        handle_list(ex, msg->params, &ex->cat->resources, "resources");
        break;
    case MCP__M_RESOURCES_TEMPLATES_LIST:
        handle_list(ex, msg->params, &ex->cat->templates, "resourceTemplates");
        break;
    case MCP__M_PROMPTS_LIST:
        handle_list(ex, msg->params, &ex->cat->prompts, "prompts");
        break;
    default: {
        req_meta meta;
        memset(&meta, 0, sizeof meta);
        meta.version = session_version;
        meta.caps = s->caps;
        meta.caps_bits = s->caps_bits;
        meta.client_info = s->client_info;
        meta.log_threshold = (int)mcp__atomic_load(&s->log_level);
        const mcp_json *m = mcp_json_obj_get(msg->params, MCP_STR("_meta"));
        meta.progress_token = mcp_json_obj_get(m, MCP_STR(MCP_META_PROGRESS_TOKEN));
        if ((m != NULL && mcp_json_type_of(m) != MCP_JSON_OBJECT) ||
            (meta.progress_token != NULL && !mcp__rpc_id_valid(meta.progress_token))) {
            ex_error(ex, MCP_RPC_INVALID_PARAMS,
                     MCP_STR("Invalid params: progressToken must be a string or an integer"), NULL);
            break;
        }
        return handle_call(ex, doc, msg, method, &meta, in);
    }
    }
    ex_done(ex);
    return MCP_OK;
}

/* Routes a request. Returns MCP_PENDING if the exchange stays open. */
static mcp_status handle_request(exchange *ex, mcp_json_doc **doc, const mcp__rpc_msg *msg,
                                 const mcp_inbound *in)
{
    mcp_server *srv = ex->srv;
    mcp__method method = lookup_method(msg->method);
    if (method == MCP__M_INITIALIZE) {
        handle_initialize(ex, msg, in);
        ex_done(ex);
        return MCP_OK;
    }
    if (mcp_session_is_active(in->session)) {
        return handle_legacy_request(ex, doc, msg, method, in);
    }
    if (method == MCP__M_PING && !in->http && in->session != NULL &&
        srv->legacy_version_count != 0) {
        /* The session-based lifecycle allows pings before initialize. Over HTTP
           a message without a session is a stateless one. */
        ex_result(ex, mcp_json_mut_object(ex->b));
        ex_done(ex);
        return MCP_OK;
    }
    mcp_str hdr_version = {NULL, 0};
    if (in->http && !check_standard_headers(ex, in, msg->method, &hdr_version)) {
        ex_done(ex);
        return MCP_OK;
    }
    ex->cat = mcp__catalog_acquire(srv);
    req_meta meta;
    if (method == MCP__M_UNKNOWN || !method_available(srv, ex->cat, method)) {
        ex_error2(ex, MCP_RPC_METHOD_NOT_FOUND, MCP_STR("Method not found: "), msg->method);
        ex_done(ex);
        return MCP_OK;
    }
    ex->rejected = true;
    bool meta_ok = validate_meta(ex, msg->params, in->http ? &hdr_version : NULL, &meta);
    ex->rejected = false;
    if (!meta_ok || (in->http && !check_name_header(ex, in, method, msg->params))) {
        ex_done(ex);
        return MCP_OK;
    }
    switch (method) {
    case MCP__M_DISCOVER:
        handle_discover(ex);
        break;
    case MCP__M_TOOLS_LIST:
        handle_list(ex, msg->params, &ex->cat->tools, "tools");
        break;
    case MCP__M_RESOURCES_LIST:
        handle_list(ex, msg->params, &ex->cat->resources, "resources");
        break;
    case MCP__M_RESOURCES_TEMPLATES_LIST:
        handle_list(ex, msg->params, &ex->cat->templates, "resourceTemplates");
        break;
    case MCP__M_PROMPTS_LIST:
        handle_list(ex, msg->params, &ex->cat->prompts, "prompts");
        break;
    case MCP__M_TASKS_GET:
    case MCP__M_TASKS_UPDATE:
    case MCP__M_TASKS_CANCEL:
        handle_tasks(ex, method, msg->params, &meta, in);
        return MCP_OK;
    case MCP__M_SUBSCRIPTIONS_LISTEN: {
        /* Task status notifications are not offered; asking for them needs the extension. */
        if (srv->tasks_enabled && (meta.caps_bits & MCP_CLIENT_CAP_TASKS) == 0 &&
            mcp_json_obj_get(mcp_json_obj_get(msg->params, MCP_STR("notifications")),
                             MCP_STR("taskIds")) != NULL) {
            tasks_capability_error(ex);
            break;
        }
        mcp_status st = mcp__sub_open(srv, ex->sink, doc, msg->id, msg->params, in);
        if (st == MCP_PENDING || st == MCP_OK) {
            return st; /* open, or already ended (its connection was closing) */
        }
        if (st == MCP_ERR_PARSE) {
            ex_error(ex, MCP_RPC_INVALID_PARAMS,
                     MCP_STR("Invalid params for subscriptions/listen: 'notifications' must be a "
                             "SubscriptionFilter"),
                     NULL);
        } else {
            ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
        }
        break;
    }
    default:
        return handle_call(ex, doc, msg, method, &meta, in);
    }
    ex_done(ex);
    return MCP_OK;
}

/* Routes one message, the root of *doc. Returns MCP_PENDING if the exchange stays open. */
static mcp_status handle_message(exchange *ex, mcp_json_doc **doc, const mcp_inbound *in)
{
    mcp__rpc_msg msg;
    mcp__rpc_classify(mcp_json_doc_root(*doc), &msg);
    ex->id = msg.id;
    switch (msg.kind) {
    case MCP__RPC_REQUEST:
        return handle_request(ex, doc, &msg, in);
    case MCP__RPC_NOTIFICATION:
        handle_notification(&msg, in);
        break;
    case MCP__RPC_RESULT:
    case MCP__RPC_ERROR:
        /* Only legacy sessions send server-to-client requests. */
        if (in->session != NULL && msg.id != NULL) {
            mcp__session_deliver(in->session, msg.id, msg.result, msg.error);
        }
        break;
    case MCP__RPC_INVALID:
    default:
        /* A malformed response is dropped: replying could fail a request of the peer's
           with the same id. */
        if (!msg.response) {
            ex_error2(ex, MCP_RPC_INVALID_REQUEST, MCP_STR("Invalid Request: "),
                      mcp_str_from_cstr(msg.reason));
        }
        break;
    }
    ex_done(ex);
    return MCP_OK;
}

/* Answers a message that mcp_json_parse() refused with st. */
static void parse_error(const exchange *ex, mcp_status st, const mcp_json_error *err)
{
    if (st == MCP_ERR_NO_MEMORY) {
        ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
    } else if (st == MCP_ERR_LIMIT_EXCEEDED) {
        ex_error2(ex, MCP_RPC_INVALID_REQUEST, MCP_STR("Invalid Request: "),
                  mcp_str_from_cstr(err->message));
    } else {
        ex_error2(ex, MCP_RPC_PARSE_ERROR, MCP_STR("Parse error: "),
                  mcp_str_from_cstr(err->message));
    }
}

/* ------------------------------------------------------------------------- */
/* Batches (revision 2025-03-26 only)                                        */
/* ------------------------------------------------------------------------- */

typedef struct batch_response {
    struct batch_response *next;
    size_t len;
    char text[];
} batch_response;

/*
 * A batch being answered. Its messages are exchanges of their own, whose sink
 * keeps the responses; when the last one is done, they go to the batch's sink
 * as one array. Notifications and input requests are passed on at once.
 */
typedef struct batch {
    const mcp_allocator *alloc;
    mcp_sink sink;
    mcp__atomic open;          /* exchanges not done, +1 while the messages are dispatched */
    mcp__spinlock lock;        /* guards responses */
    batch_response *responses; /* newest first */
} batch;

static mcp_status batch_send(void *ctx, mcp_str message, unsigned flags)
{
    batch *b = ctx;
    if ((flags & MCP_SINK_FINAL) == 0) {
        return b->sink.send(b->sink.ctx, message, flags);
    }
    size_t size;
    batch_response *r =
        mcp__add_overflow(sizeof *r, message.len, &size) ? NULL : mcp__malloc(b->alloc, size);
    if (r == NULL) {
        return b->sink.send(b->sink.ctx, message, 0); /* on its own, rather than not at all */
    }
    r->len = message.len;
    memcpy(r->text, message.ptr, message.len);
    mcp__spin_lock(&b->lock);
    r->next = b->responses;
    b->responses = r;
    mcp__spin_unlock(&b->lock);
    return MCP_OK;
}

/* The responses as a JSON array, *len bytes; NULL if memory is short. */
static char *batch_join(const batch *b, size_t *len)
{
    size_t size = 1; /* '[', then each response with the ',' or ']' after it */
    for (const batch_response *r = b->responses; r != NULL; r = r->next) {
        if (mcp__add_overflow(size, r->len, &size) || mcp__add_overflow(size, 1, &size)) {
            return NULL;
        }
    }
    char *text = mcp__malloc(b->alloc, size);
    if (text == NULL) {
        return NULL;
    }
    size_t at = size;
    char after = ']';
    for (const batch_response *r = b->responses; r != NULL; r = r->next) {
        text[--at] = after;
        at -= r->len;
        memcpy(text + at, r->text, r->len);
        after = ',';
    }
    text[0] = '[';
    *len = size;
    return text;
}

/* An exchange of the batch is done. True if it was the last one: the batch is answered
   and gone. */
static bool batch_leave(batch *b)
{
    if (mcp__atomic_add(&b->open, -1) != 0) {
        return false;
    }
    if (b->responses != NULL) {
        size_t len = 0;
        char *text = batch_join(b, &len);
        if (text != NULL) {
            (void)b->sink.send(b->sink.ctx, (mcp_str){text, len}, MCP_SINK_FINAL);
            mcp__free(b->alloc, text);
        }
        while (b->responses != NULL) {
            batch_response *r = b->responses;
            b->responses = r->next;
            if (text == NULL) {
                (void)b->sink.send(b->sink.ctx, (mcp_str){r->text, r->len}, 0);
            }
            mcp__free(b->alloc, r);
        }
    }
    if (b->sink.done != NULL) {
        b->sink.done(b->sink.ctx);
    }
    mcp__free(b->alloc, b);
    return true;
}

static void batch_done(void *ctx)
{
    (void)batch_leave(ctx);
}

/* Dispatches one message of a batch, whose sink's done will run. */
static void batch_message(mcp_server *srv, batch *b, const mcp_json *message, const mcp_inbound *in)
{
    mcp_sink sink = {batch_send, batch_done, b};
    exchange ex = {srv, NULL, &sink, NULL, NULL, false, false};
    if (mcp_json_builder_create(srv->alloc, &ex.b) != MCP_OK) {
        static const char oom[] = "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32603,"
                                  "\"message\":\"Internal error\"}}";
        (void)batch_send(b, (mcp_str){oom, sizeof oom - 1}, MCP_SINK_FINAL);
        ex_done(&ex);
        return;
    }
    /* A document of its own, which the call it starts can keep. */
    char *text = NULL;
    size_t len = 0;
    mcp_json_doc *doc = NULL;
    mcp_json_error jerr = {MCP_OK, 0, ""};
    mcp_status st = mcp_json_write(message, srv->alloc, &text, &len);
    if (st == MCP_OK) {
        mcp_json_limits limits = srv->limits;
        limits.max_input_bytes = SIZE_MAX / 2; /* written again it may be a little longer */
        st = mcp_json_parse(text, len, &limits, srv->alloc, &doc, &jerr);
        mcp_free(srv->alloc, text);
    }
    if (st != MCP_OK) {
        parse_error(&ex, st, &jerr);
        ex_done(&ex);
    } else {
        (void)handle_message(&ex, &doc, in);
    }
    mcp__catalog_release(srv->alloc, ex.cat);
    mcp_json_builder_free(ex.b);
    mcp_json_doc_free(doc);
}

/* Dispatches a batch, an array. Returns MCP_PENDING if one of its exchanges stays open. */
static mcp_status handle_batch(exchange *ex, const mcp_json *messages, const mcp_inbound *in)
{
    size_t n = mcp_json_size(messages);
    if (!session_header_ok(in)) {
        session_header_error(ex);
        ex_done(ex);
        return MCP_OK;
    }
    if (n == 0 || n > MCP__BATCH_MAX) {
        ex_error(ex, MCP_RPC_INVALID_REQUEST,
                 n == 0 ? MCP_STR("Invalid Request: the batch is empty")
                        : MCP_STR("Invalid Request: too many messages in the batch"),
                 NULL);
        ex_done(ex);
        return MCP_OK;
    }
    const mcp_allocator *alloc = ex->srv->alloc;
    batch *b = mcp__calloc(alloc, 1, sizeof *b);
    if (b == NULL) {
        ex_error(ex, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
        ex_done(ex);
        return MCP_OK;
    }
    b->alloc = alloc;
    b->sink = *ex->sink;
    mcp__atomic_store(&b->open, (long)n + 1);
    mcp_json_iter it;
    const mcp_json *m;
    if (mcp_json_arr_iter_init(messages, &it)) {
        while ((m = mcp_json_arr_iter_next(&it)) != NULL) {
            batch_message(ex->srv, b, m, in);
        }
    }
    return batch_leave(b) ? MCP_OK : MCP_PENDING;
}

/* Only revision 2025-03-26 has batches, and `initialize` must not be in one. */
static bool takes_batches(const mcp_session *s)
{
    return mcp_session_is_active(s) &&
           mcp_str_eq(mcp_session_protocol_version(s), MCP_STR(MCP_PROTOCOL_2025_03_26));
}

mcp_status mcp_server_dispatch(mcp_server *srv, const mcp_inbound *in, const mcp_sink *sink)
{
    if (srv == NULL || mcp__atomic_load(&srv->started) == 0 || !MCP__OPTS_VALID(in, mcp_inbound) ||
        sink == NULL || sink->send == NULL) {
        return MCP__OPTS_ERROR(in, mcp_inbound);
    }
    /* Only the struct_size bytes the caller has are read; later fields read as zero. */
    mcp_inbound full = MCP_INBOUND_INIT;
    memcpy(&full, in, in->struct_size);
    in = &full;
    if ((in->message.ptr == NULL && in->message.len != 0) ||
        (in->principal.ptr == NULL && in->principal.len != 0) ||
        (in->headers == NULL && in->header_count != 0) ||
        (in->scopes.ptr == NULL && in->scopes.len != 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    exchange ex = {srv, NULL, sink, NULL, NULL, false, false};
    if (mcp_json_builder_create(srv->alloc, &ex.b) != MCP_OK) {
        return MCP_ERR_NO_MEMORY;
    }

    mcp_json_doc *doc = NULL;
    mcp_json_error jerr;
    mcp_status st =
        mcp_json_parse(in->message.ptr, in->message.len, &srv->limits, srv->alloc, &doc, &jerr);
    mcp_status result = MCP_OK;
    if (st != MCP_OK) {
        parse_error(&ex, st, &jerr);
        ex_done(&ex);
    } else if (mcp_json_type_of(mcp_json_doc_root(doc)) == MCP_JSON_ARRAY &&
               takes_batches(in->session)) {
        result = handle_batch(&ex, mcp_json_doc_root(doc), in);
    } else {
        result = handle_message(&ex, &doc, in);
    }
    mcp__catalog_release(srv->alloc, ex.cat);
    mcp_json_builder_free(ex.b);
    mcp_json_doc_free(doc);
    return result;
}
