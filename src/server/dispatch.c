/* SPDX-License-Identifier: Apache-2.0 */
/* Inbound message routing, per-request _meta validation and the built-in methods. */
#include "base64.h"
#include "jsonrpc.h"
#include "server_internal.h"

/* ------------------------------------------------------------------------- */
/* Connections                                                               */
/* ------------------------------------------------------------------------- */

kamak_status kamak_conn_create(kamak_server *srv, kamak_conn **out)
{
    if (srv == NULL || out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_conn *conn = kamak__calloc(srv->alloc, 1, sizeof *conn);
    if (conn == NULL) {
        *out = NULL;
        return KAMAK_ERR_NO_MEMORY;
    }
    conn->srv = srv;
    kamak__atomic_store(&conn->refs, 1);
    *out = conn;
    return KAMAK_OK;
}

void kamak__conn_unref(kamak_conn *conn)
{
    if (conn != NULL && kamak__atomic_add(&conn->refs, -1) == 0) {
        kamak__free(conn->srv->alloc, conn);
    }
}

/* Under conn->lock: detaches subscriptions matching id (all if id is NULL) into a
   cnext chain, each with a reference, for kamak__sub_end_chain() after unlocking. */
static kamak__sub *detach_subs_locked(kamak_conn *conn, const kamak_json *id)
{
    kamak__sub *chain = NULL;
    kamak__sub *s = conn->subs;
    while (s != NULL) {
        kamak__sub *next = s->cnext;
        if (id == NULL || kamak_json_equal(s->id, id)) {
            if (s->cprev != NULL) {
                s->cprev->cnext = s->cnext;
            } else {
                conn->subs = s->cnext;
            }
            if (s->cnext != NULL) {
                s->cnext->cprev = s->cprev;
            }
            s->in_conn = false;
            kamak__atomic_add(&s->refs, 1);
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
static void mark_cancelled_locked(kamak_call *c, kamak_call **legacy)
{
    kamak__atomic_store(&c->cancelled, 1);
    if (c->session != NULL) {
        kamak__atomic_add(&c->refs, 1);
        c->cchain = *legacy;
        *legacy = c;
    }
}

static void abandon_chain(kamak_call *chain)
{
    while (chain != NULL) {
        kamak_call *next = chain->cchain;
        chain->cchain = NULL;
        kamak__session_abandon(chain);
        kamak__call_release(chain);
        chain = next;
    }
}

static void cancel_all(kamak_conn *conn, bool close)
{
    kamak_call *legacy = NULL;
    kamak__spin_lock(&conn->lock);
    if (close) {
        conn->closed = true;
    }
    for (kamak_call *c = conn->head; c != NULL; c = c->next) {
        mark_cancelled_locked(c, &legacy);
    }
    kamak__sub *chain = detach_subs_locked(conn, NULL);
    kamak__spin_unlock(&conn->lock);
    kamak__sub_end_chain(chain, false);
    abandon_chain(legacy);
}

void kamak_conn_cancel_all(kamak_conn *conn)
{
    if (conn != NULL) {
        cancel_all(conn, false);
    }
}

void kamak_conn_end_subscriptions(kamak_conn *conn)
{
    if (conn == NULL) {
        return;
    }
    kamak__spin_lock(&conn->lock);
    kamak__sub *chain = detach_subs_locked(conn, NULL);
    kamak__spin_unlock(&conn->lock);
    kamak__sub_end_chain(chain, true);
}

void kamak_conn_destroy(kamak_conn *conn)
{
    if (conn == NULL) {
        return;
    }
    cancel_all(conn, true);
    kamak__conn_unref(conn);
}

size_t kamak_conn_inflight(const kamak_conn *conn)
{
    if (conn == NULL) {
        return 0;
    }
    long n = kamak__atomic_load(&conn->inflight);
    return n > 0 ? (size_t)n : 0;
}

static bool conn_add(kamak_conn *conn, kamak_call *call)
{
    kamak__spin_lock(&conn->lock);
    if (conn->closed) {
        kamak__spin_unlock(&conn->lock);
        return false;
    }
    kamak__atomic_add(&conn->refs, 1);
    kamak__atomic_add(&conn->inflight, 1);
    call->conn = conn;
    call->prev = NULL;
    call->next = conn->head;
    if (conn->head != NULL) {
        conn->head->prev = call;
    }
    conn->head = call;
    kamak__spin_unlock(&conn->lock);
    return true;
}

void kamak__conn_remove(kamak_conn *conn, kamak_call *call)
{
    kamak__spin_lock(&conn->lock);
    if (call->prev != NULL) {
        call->prev->next = call->next;
    } else if (conn->head == call) {
        conn->head = call->next;
    }
    if (call->next != NULL) {
        call->next->prev = call->prev;
    }
    call->prev = call->next = NULL;
    kamak__atomic_add(&conn->inflight, -1);
    kamak__spin_unlock(&conn->lock);
}

bool kamak__conn_detach(kamak_call *call)
{
    kamak_conn *conn = call->conn;
    if (conn == NULL) {
        return kamak__atomic_load(&call->cancelled) == 0;
    }
    kamak__spin_lock(&conn->lock);
    /* Cancellation marks calls under this lock: checked and unlinked in one go, a call
       either was cancelled as a request or is out of the connection's reach. */
    bool cancelled = kamak__atomic_load(&call->cancelled) != 0;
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
        kamak__atomic_add(&conn->inflight, -1);
        call->conn = NULL;
    }
    kamak__spin_unlock(&conn->lock);
    if (cancelled) {
        return false;
    }
    kamak__conn_unref(conn);
    return true;
}

static void conn_cancel(kamak_conn *conn, const kamak_json *id)
{
    kamak_call *legacy = NULL;
    kamak__spin_lock(&conn->lock);
    for (kamak_call *c = conn->head; c != NULL; c = c->next) {
        if (kamak_json_equal(c->id, id)) {
            mark_cancelled_locked(c, &legacy);
        }
    }
    kamak__sub *chain = detach_subs_locked(conn, id);
    kamak__spin_unlock(&conn->lock);
    kamak__sub_end_chain(chain, false);
    abandon_chain(legacy);
}

/* ------------------------------------------------------------------------- */
/* Exchange helpers                                                          */
/* ------------------------------------------------------------------------- */

typedef struct exchange {
    kamak_server *srv;
    kamak__catalog *cat; /* held for the dispatch; NULL until the message is a request */
    const kamak_sink *sink;
    kamak_json_builder *b;
    const kamak_json *id;
    bool rejected; /* the next error rejects malformed request metadata */
    bool legacy;   /* a request of an active legacy session */
} exchange;

unsigned kamak__error_flags(int64_t code)
{
    switch (code) {
    case KAMAK_RPC_PARSE_ERROR:
    case KAMAK_RPC_INVALID_REQUEST:
    case KAMAK_RPC_HEADER_MISMATCH:
    case KAMAK_RPC_MISSING_CLIENT_CAPABILITY:
    case KAMAK_RPC_UNSUPPORTED_PROTOCOL_VERSION:
        return KAMAK_SINK_REJECTED;
    case KAMAK_RPC_METHOD_NOT_FOUND:
        return KAMAK_SINK_NOT_FOUND;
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

static void ex_send(const exchange *ex, kamak_json_mut *msg, unsigned flags)
{
    if (msg == NULL || kamak_json_builder_status(ex->b) != KAMAK_OK) {
        /* Retry with a fresh builder and a fixed message. */
        kamak_json_builder *fb = NULL;
        if (kamak_json_builder_create(ex->srv->alloc, &fb) == KAMAK_OK) {
            kamak__send_and_free(ex->sink, fb,
                                 kamak__rpc_error(fb, ex->id, KAMAK_RPC_INTERNAL_ERROR,
                                                  KAMAK_STR("Internal error"), NULL),
                                 KAMAK_SINK_FINAL, ex->srv->alloc);
            kamak_json_builder_free(fb);
        }
        return;
    }
    kamak__send_and_free(ex->sink, ex->b, msg, KAMAK_SINK_FINAL | flags, ex->srv->alloc);
}

static void ex_error(const exchange *ex, int64_t code, kamak_str message, kamak_json_mut *data)
{
    unsigned flags = kamak__error_flags(code);
    if (ex->rejected && code == KAMAK_RPC_INVALID_PARAMS) {
        flags |= KAMAK_SINK_REJECTED;
    }
    if (ex->legacy) {
        /* 2025-11-25: errors travel as HTTP 200; a 404 would mean "no such session". */
        flags = ex->rejected ? KAMAK_SINK_REJECTED : 0;
    }
    ex_send(ex, kamak__rpc_error(ex->b, ex->id, code, message, data), flags);
}

static void ex_error2(const exchange *ex, int64_t code, kamak_str a, kamak_str c)
{
    kamak_json_mut *msg = kamak__mut_concat(ex->b, ex->srv->alloc, a, c);
    kamak_str text = {NULL, 0};
    if (kamak_json_mut_get_string(msg, &text) != KAMAK_OK) {
        text = a;
    }
    ex_error(ex, code, text, NULL);
}

static void ex_result(const exchange *ex, kamak_json_mut *result)
{
    ex_send(ex, kamak__rpc_result(ex->b, ex->id, result), 0);
}

/* ------------------------------------------------------------------------- */
/* Methods                                                                   */
/* ------------------------------------------------------------------------- */

static const struct {
    const char *name;
    kamak__method method;
} method_table[] = {
    {KAMAK_METHOD_SERVER_DISCOVER, KAMAK__M_DISCOVER},
    {KAMAK_METHOD_SUBSCRIPTIONS_LISTEN, KAMAK__M_SUBSCRIPTIONS_LISTEN},
    {KAMAK_METHOD_TOOLS_LIST, KAMAK__M_TOOLS_LIST},
    {KAMAK_METHOD_TOOLS_CALL, KAMAK__M_TOOLS_CALL},
    {KAMAK_METHOD_RESOURCES_LIST, KAMAK__M_RESOURCES_LIST},
    {KAMAK_METHOD_RESOURCES_READ, KAMAK__M_RESOURCES_READ},
    {KAMAK_METHOD_RESOURCES_TEMPLATES_LIST, KAMAK__M_RESOURCES_TEMPLATES_LIST},
    {KAMAK_METHOD_PROMPTS_LIST, KAMAK__M_PROMPTS_LIST},
    {KAMAK_METHOD_PROMPTS_GET, KAMAK__M_PROMPTS_GET},
    {KAMAK_METHOD_COMPLETION_COMPLETE, KAMAK__M_COMPLETE},
    {KAMAK_METHOD_INITIALIZE, KAMAK__M_INITIALIZE},
    {KAMAK_METHOD_PING, KAMAK__M_PING},
    {KAMAK_METHOD_LOGGING_SET_LEVEL, KAMAK__M_LOGGING_SET_LEVEL},
    {KAMAK_METHOD_RESOURCES_SUBSCRIBE, KAMAK__M_RESOURCES_SUBSCRIBE},
    {KAMAK_METHOD_RESOURCES_UNSUBSCRIBE, KAMAK__M_RESOURCES_UNSUBSCRIBE},
    {KAMAK_METHOD_TASKS_GET, KAMAK__M_TASKS_GET},
    {KAMAK_METHOD_TASKS_UPDATE, KAMAK__M_TASKS_UPDATE},
    {KAMAK_METHOD_TASKS_CANCEL, KAMAK__M_TASKS_CANCEL},
};

static kamak__method lookup_method(kamak_str name)
{
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(method_table); i++) {
        if (kamak_str_eq(name, kamak_str_from_cstr(method_table[i].name))) {
            return method_table[i].method;
        }
    }
    return KAMAK__M_UNKNOWN;
}

/* True if the server declares the capability the method belongs to. */
static bool method_available(const kamak_server *srv, const kamak__catalog *cat, kamak__method m)
{
    switch (m) {
    case KAMAK__M_DISCOVER:
        return true;
    case KAMAK__M_SUBSCRIPTIONS_LISTEN:
        return srv->opts.list_changed != 0 || srv->opts.resource_updates || srv->tasks_enabled;
    case KAMAK__M_TOOLS_LIST:
    case KAMAK__M_TOOLS_CALL:
        return kamak__catalog_has_tools(srv, cat);
    case KAMAK__M_RESOURCES_LIST:
    case KAMAK__M_RESOURCES_READ:
    case KAMAK__M_RESOURCES_TEMPLATES_LIST:
        return kamak__catalog_has_resources(srv, cat);
    case KAMAK__M_PROMPTS_LIST:
    case KAMAK__M_PROMPTS_GET:
        return kamak__catalog_has_prompts(srv, cat);
    case KAMAK__M_COMPLETE:
        return srv->completion_fn != NULL;
    case KAMAK__M_TASKS_GET:
    case KAMAK__M_TASKS_UPDATE:
    case KAMAK__M_TASKS_CANCEL:
        return srv->tasks_enabled;
    default:
        return false;
    }
}

static bool is_tasks_method(kamak__method m)
{
    return m == KAMAK__M_TASKS_GET || m == KAMAK__M_TASKS_UPDATE || m == KAMAK__M_TASKS_CANCEL;
}

/* The same for a request of a legacy session. A capability the session was
   told about stays: its list is empty rather than gone. */
static bool legacy_method_available(const kamak_server *srv, const kamak__catalog *cat,
                                    const kamak_session *s, kamak__method m)
{
    switch (m) {
    case KAMAK__M_TOOLS_LIST:
    case KAMAK__M_TOOLS_CALL:
        return (s->server_caps & KAMAK__SCAP_TOOLS) != 0 || kamak__catalog_has_tools(srv, cat);
    case KAMAK__M_RESOURCES_LIST:
    case KAMAK__M_RESOURCES_READ:
    case KAMAK__M_RESOURCES_TEMPLATES_LIST:
        return (s->server_caps & KAMAK__SCAP_RESOURCES) != 0 ||
               kamak__catalog_has_resources(srv, cat);
    case KAMAK__M_PROMPTS_LIST:
    case KAMAK__M_PROMPTS_GET:
        return (s->server_caps & KAMAK__SCAP_PROMPTS) != 0 || kamak__catalog_has_prompts(srv, cat);
    case KAMAK__M_PING:
        return true;
    case KAMAK__M_LOGGING_SET_LEVEL:
        return srv->opts.logging;
    case KAMAK__M_RESOURCES_SUBSCRIBE:
    case KAMAK__M_RESOURCES_UNSUBSCRIBE:
        return srv->opts.resource_updates && kamak__catalog_has_resources(srv, cat);
    case KAMAK__M_DISCOVER:
    case KAMAK__M_SUBSCRIPTIONS_LISTEN:
    case KAMAK__M_TASKS_GET:
    case KAMAK__M_TASKS_UPDATE:
    case KAMAK__M_TASKS_CANCEL:
        return false; /* stateless revisions only */
    default:
        return method_available(srv, cat, m);
    }
}

/* ------------------------------------------------------------------------- */
/* Per-request _meta                                                         */
/* ------------------------------------------------------------------------- */

typedef struct req_meta {
    kamak_str version;
    const kamak_json *caps;
    unsigned caps_bits;
    const kamak_json *client_info;
    int log_threshold;
    const kamak_json *progress_token;
} req_meta;

unsigned kamak__client_caps_bits(const kamak_json *caps)
{
    unsigned bits = 0;
    const kamak_json *e = kamak_json_obj_get(caps, KAMAK_STR("elicitation"));
    if (kamak_json_type_of(e) == KAMAK_JSON_OBJECT) {
        bool form = kamak_json_obj_get(e, KAMAK_STR("form")) != NULL;
        bool url = kamak_json_obj_get(e, KAMAK_STR("url")) != NULL;
        if (form || !url) {
            bits |= KAMAK_CLIENT_CAP_ELICITATION_FORM; /* {} means form only */
        }
        if (url) {
            bits |= KAMAK_CLIENT_CAP_ELICITATION_URL;
        }
    }
    const kamak_json *s = kamak_json_obj_get(caps, KAMAK_STR("sampling"));
    if (kamak_json_type_of(s) == KAMAK_JSON_OBJECT) {
        bits |= KAMAK_CLIENT_CAP_SAMPLING;
        if (kamak_json_obj_get(s, KAMAK_STR("tools")) != NULL) {
            bits |= KAMAK_CLIENT_CAP_SAMPLING_TOOLS;
        }
    }
    if (kamak_json_type_of(kamak_json_obj_get(caps, KAMAK_STR("roots"))) == KAMAK_JSON_OBJECT) {
        bits |= KAMAK_CLIENT_CAP_ROOTS;
    }
    const kamak_json *x = kamak_json_obj_get(caps, KAMAK_STR("extensions"));
    if (kamak_json_type_of(kamak_json_obj_get(x, KAMAK_STR(KAMAK_EXTENSION_TASKS))) ==
        KAMAK_JSON_OBJECT) {
        bits |= KAMAK_CLIENT_CAP_TASKS;
    }
    return bits;
}

/* {"supported": [...], "requested": requested} */
static kamak_json_mut *versions_data(const exchange *ex, kamak_str requested)
{
    kamak_json_builder *b = ex->b;
    kamak_json_mut *data = kamak_json_mut_object(b);
    kamak_json_mut *supported = kamak_json_mut_array(b);
    for (size_t i = 0; i < ex->srv->version_count; i++) {
        if (kamak_json_mut_arr_push(b, supported, kamak_json_mut_string(b, ex->srv->versions[i])) !=
            KAMAK_OK) {
            return NULL;
        }
    }
    if (kamak_json_mut_obj_put(b, data, KAMAK_STR("supported"), supported) != KAMAK_OK ||
        kamak_json_mut_obj_put(b, data, KAMAK_STR("requested"),
                               kamak_json_mut_string(b, requested)) != KAMAK_OK) {
        return NULL;
    }
    return data;
}

static void version_error(const exchange *ex, kamak_str requested)
{
    ex_error(ex, KAMAK_RPC_UNSUPPORTED_PROTOCOL_VERSION, KAMAK_STR("Unsupported protocol version"),
             versions_data(ex, requested));
}

/*
 * A modern-only server does not implement initialize (-32601), and names the
 * versions it supports, since a legacy client may surface nothing else.
 */
static void initialize_error(const exchange *ex, const kamak_json *params)
{
    kamak_str requested;
    if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("protocolVersion")),
                              &requested) != KAMAK_OK) {
        requested = (kamak_str){"", 0};
    }
    static const char modern_only[] = "Method not found: initialize. This server implements "
                                      "stateless protocol versions only:";
    static const char removed[] = "Method not found: initialize. Stateless protocol versions do "
                                  "not have it:";
    bool dual = ex->srv->legacy_version_count != 0;
    kamak__buf msg;
    kamak__buf_init(&msg, ex->srv->alloc, 0);
    kamak_status st = kamak__buf_append(&msg, dual ? removed : modern_only,
                                        (dual ? sizeof removed : sizeof modern_only) - 1);
    for (size_t i = 0; i < ex->srv->version_count && st == KAMAK_OK; i++) {
        st = kamak__buf_append_byte(&msg, ' ');
        if (st == KAMAK_OK) {
            st = kamak__buf_append(&msg, ex->srv->versions[i].ptr, ex->srv->versions[i].len);
        }
    }
    ex_error(ex, KAMAK_RPC_METHOD_NOT_FOUND,
             st == KAMAK_OK ? (kamak_str){msg.data, msg.len}
                            : KAMAK_STR("Method not found: initialize"),
             versions_data(ex, requested));
    kamak__buf_dispose(&msg);
}

/* Validates params._meta. On failure the error is sent and false returned.
   hdr_version: the MCP-Protocol-Version header of an HTTP request, else NULL. */
static bool validate_meta(const exchange *ex, const kamak_json *params,
                          const kamak_str *hdr_version, req_meta *out)
{
    memset(out, 0, sizeof *out);
    out->log_threshold = -1;
    const kamak_json *meta = kamak_json_obj_get(params, KAMAK_STR("_meta"));
    if (kamak_json_type_of(meta) != KAMAK_JSON_OBJECT) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Invalid params: _meta is required"),
                 NULL);
        return false;
    }
    if (kamak_json_get_string(kamak_json_obj_get(meta, KAMAK_STR(KAMAK_META_PROTOCOL_VERSION)),
                              &out->version) != KAMAK_OK) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                 KAMAK_STR("Invalid params: _meta." KAMAK_META_PROTOCOL_VERSION " is required"),
                 NULL);
        return false;
    }
    if (hdr_version != NULL && !kamak_str_eq(*hdr_version, out->version)) {
        ex_error(ex, KAMAK_RPC_HEADER_MISMATCH,
                 KAMAK_STR("Header mismatch: MCP-Protocol-Version header does not match "
                           "_meta." KAMAK_META_PROTOCOL_VERSION),
                 NULL);
        return false;
    }
    bool supported = false;
    for (size_t i = 0; i < ex->srv->version_count; i++) {
        supported = supported || kamak_str_eq(ex->srv->versions[i], out->version);
    }
    if (!supported) {
        version_error(ex, out->version);
        return false;
    }
    out->caps = kamak_json_obj_get(meta, KAMAK_STR(KAMAK_META_CLIENT_CAPABILITIES));
    if (kamak_json_type_of(out->caps) != KAMAK_JSON_OBJECT) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                 KAMAK_STR("Invalid params: _meta." KAMAK_META_CLIENT_CAPABILITIES " is required"),
                 NULL);
        return false;
    }
    out->caps_bits = kamak__client_caps_bits(out->caps);
    out->client_info = kamak_json_obj_get(meta, KAMAK_STR(KAMAK_META_CLIENT_INFO));
    if (out->client_info != NULL) {
        kamak_str s;
        if (kamak_json_get_string(kamak_json_obj_get(out->client_info, KAMAK_STR("name")), &s) !=
                KAMAK_OK ||
            kamak_json_get_string(kamak_json_obj_get(out->client_info, KAMAK_STR("version")), &s) !=
                KAMAK_OK) {
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                     KAMAK_STR("Invalid params: _meta." KAMAK_META_CLIENT_INFO
                               " needs string name and version"),
                     NULL);
            return false;
        }
    }
    const kamak_json *level = kamak_json_obj_get(meta, KAMAK_STR(KAMAK_META_LOG_LEVEL));
    if (level != NULL) {
        kamak_str name;
        kamak_log_level lv;
        if (kamak_json_get_string(level, &name) != KAMAK_OK ||
            kamak_log_level_parse(name, &lv) != KAMAK_OK) {
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Invalid params: unknown log level"),
                     NULL);
            return false;
        }
        out->log_threshold = (int)lv;
    }
    out->progress_token = kamak_json_obj_get(meta, KAMAK_STR(KAMAK_META_PROGRESS_TOKEN));
    if (out->progress_token != NULL && !kamak__rpc_id_valid(out->progress_token)) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                 KAMAK_STR("Invalid params: progressToken must be a string or an integer"), NULL);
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

static bool ascii_ieq_prefix(kamak_str s, size_t at, kamak_str with)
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
static kamak_str trim_ows(kamak_str v)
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
static size_t find_header(const kamak_inbound *in, kamak_str prefix, kamak_str suffix,
                          kamak_str *value)
{
    size_t n = 0;
    for (size_t i = 0; i < in->header_count; i++) {
        kamak_str name = in->headers[i].name;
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
static bool header_chars_ok(kamak_str v)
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
static kamak_status header_decode(const kamak_allocator *alloc, kamak_str v, kamak_str *out,
                                  char **owned)
{
    *owned = NULL;
    if (!header_chars_ok(v)) {
        return KAMAK_ERR_PARSE;
    }
    static const char pre[] = "=?base64?";
    size_t pl = sizeof pre - 1;
    if (v.len < pl + 2 || memcmp(v.ptr, pre, pl) != 0 || v.ptr[v.len - 2] != '?' ||
        v.ptr[v.len - 1] != '=') {
        *out = v;
        return KAMAK_OK;
    }
    const char *b64 = v.ptr + pl;
    size_t n = v.len - pl - 2;
    size_t cap = kamak__base64_decoded_max(n) + 1;
    char *buf = kamak__malloc(alloc, cap);
    if (buf == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    size_t len = 0;
    kamak_status st = kamak__base64_decode(b64, n, KAMAK__B64_STD, buf, cap, &len);
    if (st == KAMAK_OK && !kamak_utf8_valid((kamak_str){buf, len})) {
        st = KAMAK_ERR_PARSE;
    }
    if (st != KAMAK_OK) {
        kamak__free(alloc, buf);
        return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_PARSE;
    }
    *owned = buf;
    *out = (kamak_str){buf, len};
    return KAMAK_OK;
}

static void mismatch(const exchange *ex, const char *what)
{
    ex_error2(ex, KAMAK_RPC_HEADER_MISMATCH, KAMAK_STR("Header mismatch: "),
              kamak_str_from_cstr(what));
}

/*
 * MCP-Protocol-Version and Mcp-Method: present once, Mcp-Method equal to the
 * body's method. On failure the error is sent and false returned.
 */
static bool check_standard_headers(const exchange *ex, const kamak_inbound *in, kamak_str method,
                                   kamak_str *version)
{
    kamak_str m = {NULL, 0};
    size_t nv = find_header(in, KAMAK_STR("MCP-Protocol-Version"), KAMAK_STR(""), version);
    size_t nm = find_header(in, KAMAK_STR("Mcp-Method"), KAMAK_STR(""), &m);
    if (nv == 0) {
        mismatch(ex, "missing MCP-Protocol-Version header");
    } else if (nv > 1 || !header_chars_ok(*version)) {
        mismatch(ex, "invalid MCP-Protocol-Version header");
    } else if (nm == 0) {
        mismatch(ex, "missing Mcp-Method header");
    } else if (nm > 1 || !header_chars_ok(m)) {
        mismatch(ex, "invalid Mcp-Method header");
    } else if (!kamak_str_eq(m, method)) {
        mismatch(ex, "Mcp-Method header does not match the request method");
    } else {
        return true;
    }
    return false;
}

/* Mcp-Name for tools/call, prompts/get, resources/read and tasks/{get,update,cancel}. */
static bool check_name_header(const exchange *ex, const kamak_inbound *in, kamak__method method,
                              const kamak_json *params)
{
    const char *field = method == KAMAK__M_RESOURCES_READ ? "uri"
                        : is_tasks_method(method)         ? "taskId"
                                                          : "name";
    if (method != KAMAK__M_TOOLS_CALL && method != KAMAK__M_PROMPTS_GET &&
        method != KAMAK__M_RESOURCES_READ && !is_tasks_method(method)) {
        return true;
    }
    kamak_str body;
    if (kamak_json_get_string(kamak_json_obj_get(params, kamak_str_from_cstr(field)), &body) !=
        KAMAK_OK) {
        return true; /* the parameter check reports the malformed body */
    }
    kamak_str raw = {NULL, 0};
    size_t n = find_header(in, KAMAK_STR("Mcp-Name"), KAMAK_STR(""), &raw);
    if (n == 0) {
        mismatch(ex, "missing Mcp-Name header");
        return false;
    }
    kamak_str value = {NULL, 0};
    char *owned = NULL;
    kamak_status st = n == 1 ? header_decode(ex->srv->alloc, raw, &value, &owned) : KAMAK_ERR_PARSE;
    bool ok = st == KAMAK_OK && kamak_str_eq(value, body);
    kamak__free(ex->srv->alloc, owned);
    if (st == KAMAK_ERR_NO_MEMORY) {
        ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
    } else if (st != KAMAK_OK) {
        mismatch(ex, "invalid Mcp-Name header");
    } else if (!ok) {
        mismatch(ex, "Mcp-Name header does not match the request body");
    }
    return ok;
}

/* Parses a decimal integer header value, allowing a zero fraction ("42.0"). */
static bool parse_header_int(kamak_str v, int64_t *out)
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
static bool header_matches_value(kamak_str text, const kamak_json *v)
{
    kamak_str s;
    bool b;
    int64_t i;
    double d;
    int64_t h;
    switch (kamak_json_type_of(v)) {
    case KAMAK_JSON_STRING:
        return kamak_json_get_string(v, &s) == KAMAK_OK && kamak_str_eq(s, text);
    case KAMAK_JSON_BOOL:
        return kamak_json_get_bool(v, &b) == KAMAK_OK &&
               kamak_str_eq(text, b ? KAMAK_STR("true") : KAMAK_STR("false"));
    case KAMAK_JSON_NUMBER:
        if (!parse_header_int(text, &h)) {
            return false;
        }
        if (kamak_json_get_int64(v, &i) == KAMAK_OK) {
            return i == h;
        }
        return kamak_json_get_double(v, &d) == KAMAK_OK && d == (double)h &&
               d >= -9007199254740991.0 && d <= 9007199254740991.0;
    default:
        return true; /* not a primitive: nothing a header could carry */
    }
}

/* Mcp-Param-* headers of the tool's x-mcp-header parameters. */
static bool check_param_headers(const exchange *ex, const kamak_inbound *in,
                                const kamak__entry *tool, const kamak_json *arguments)
{
    for (size_t p = 0; p < tool->hdr_count; p++) {
        const kamak__hdr_param *hp = &tool->hdr_params[p];
        const kamak_json *v = arguments;
        for (size_t k = 0; k < hp->depth && v != NULL; k++) {
            v = kamak_json_type_of(v) == KAMAK_JSON_OBJECT ? kamak_json_obj_get(v, hp->path[k])
                                                           : NULL;
        }
        if (v == NULL || kamak_json_type_of(v) == KAMAK_JSON_NULL) {
            continue; /* no value: the client omits the header and none is expected */
        }
        kamak_str raw = {NULL, 0};
        size_t n = find_header(in, KAMAK_STR("Mcp-Param-"), hp->header, &raw);
        if (n == 0) {
            ex_error2(ex, KAMAK_RPC_HEADER_MISMATCH,
                      KAMAK_STR("Header mismatch: missing Mcp-Param-"), hp->header);
            return false;
        }
        kamak_str value = {NULL, 0};
        char *owned = NULL;
        kamak_status st =
            n == 1 ? header_decode(ex->srv->alloc, raw, &value, &owned) : KAMAK_ERR_PARSE;
        bool ok = st == KAMAK_OK && header_matches_value(value, v);
        kamak__free(ex->srv->alloc, owned);
        if (st == KAMAK_ERR_NO_MEMORY) {
            ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
            return false;
        }
        if (!ok) {
            ex_error2(ex, KAMAK_RPC_HEADER_MISMATCH,
                      st == KAMAK_OK
                          ? KAMAK_STR("Header mismatch: value differs from the body: Mcp-Param-")
                          : KAMAK_STR("Header mismatch: invalid Mcp-Param-"),
                      hp->header);
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* server/discover and lists                                                 */
/* ------------------------------------------------------------------------- */

static kamak_status put_cache(kamak_json_builder *b, kamak_json_mut *obj, kamak_cache_hint h)
{
    KAMAK__TRY(
        kamak_json_mut_obj_put(b, obj, KAMAK_STR("ttlMs"), kamak_json_mut_int64(b, h.ttl_ms)));
    return kamak_json_mut_obj_put(b, obj, KAMAK_STR("cacheScope"),
                                  kamak_json_mut_string(b, h.scope == KAMAK_CACHE_PUBLIC
                                                               ? KAMAK_STR("public")
                                                               : KAMAK_STR("private")));
}

static kamak_status finish_result(kamak_server *srv, kamak_json_builder *b, kamak_json_mut *res)
{
    KAMAK__TRY(
        kamak_json_mut_obj_put(b, res, KAMAK_STR("resultType"),
                               kamak_json_mut_string(b, KAMAK_STR(KAMAK_RESULT_TYPE_COMPLETE))));
    kamak_json_mut *meta = kamak__result_meta(srv, b, NULL);
    if (meta != NULL) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, res, KAMAK_STR("_meta"), meta));
    }
    return kamak_json_builder_status(b);
}

static void handle_discover(const exchange *ex)
{
    kamak_server *srv = ex->srv;
    kamak_json_builder *b = ex->b;
    kamak_json_mut *res = kamak_json_mut_object(b);
    kamak_json_mut *versions = kamak_json_mut_array(b);
    kamak_status st = KAMAK_OK;
    for (size_t i = 0; i < srv->version_count && st == KAMAK_OK; i++) {
        st = kamak_json_mut_arr_push(b, versions, kamak_json_mut_string(b, srv->versions[i]));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, res, KAMAK_STR("supportedVersions"), versions);
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(
            b, res, KAMAK_STR("capabilities"),
            kamak_json_mut_copy(b, kamak_json_doc_root(ex->cat->capabilities)));
    }
    if (st == KAMAK_OK && srv->opts.instructions.len != 0) {
        st = kamak_json_mut_obj_put(b, res, KAMAK_STR("instructions"),
                                    kamak_json_mut_string(b, srv->opts.instructions));
    }
    if (st == KAMAK_OK) {
        st = put_cache(b, res, srv->opts.discover_cache);
    }
    if (st == KAMAK_OK) {
        st = finish_result(srv, b, res);
    }
    ex_result(ex, st == KAMAK_OK ? res : NULL);
}

/* Cursor: base64url of "mcp1" + offset (u32, big-endian). Opaque to clients. */
static kamak_json_mut *make_cursor(kamak_json_builder *b, size_t offset)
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
    if (kamak__base64_encode(raw, sizeof raw, KAMAK__B64_URL_NOPAD, text, sizeof text, &len) !=
        KAMAK_OK) {
        return NULL;
    }
    return kamak_json_mut_string(b, (kamak_str){text, len});
}

static bool parse_cursor(kamak_str text, size_t count, size_t *offset)
{
    uint8_t raw[8];
    size_t len = 0;
    if (text.len != 11 ||
        kamak__base64_decode(text.ptr, text.len, KAMAK__B64_URL_NOPAD, raw, sizeof raw, &len) !=
            KAMAK_OK ||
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

static void handle_list(const exchange *ex, const kamak_json *params, const kamak__registry *reg,
                        const char *field)
{
    kamak_server *srv = ex->srv;
    kamak_json_builder *b = ex->b;
    size_t offset = 0;
    const kamak_json *cursor = kamak_json_obj_get(params, KAMAK_STR("cursor"));
    if (cursor != NULL) {
        kamak_str text;
        if (kamak_json_get_string(cursor, &text) != KAMAK_OK ||
            !parse_cursor(text, reg->count, &offset)) {
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Invalid cursor"), NULL);
            return;
        }
    }
    size_t end = offset + srv->opts.page_size;
    if (end > reg->count || end < offset) {
        end = reg->count;
    }
    kamak_json_mut *res = kamak_json_mut_object(b);
    kamak_json_mut *items = kamak_json_mut_array(b);
    kamak_status st = KAMAK_OK;
    for (size_t i = offset; i < end && st == KAMAK_OK; i++) {
        st = kamak_json_mut_arr_push(
            b, items, kamak_json_mut_copy(b, kamak_json_doc_root(reg->items[i]->desc)));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, res, kamak_str_from_cstr(field), items);
    }
    if (st == KAMAK_OK && end < reg->count) {
        st = kamak_json_mut_obj_put(b, res, KAMAK_STR("nextCursor"), make_cursor(b, end));
    }
    if (st == KAMAK_OK && !ex->legacy) {
        st = put_cache(b, res, srv->opts.list_cache);
    }
    if (st == KAMAK_OK && !ex->legacy) {
        st = finish_result(srv, b, res);
    }
    ex_result(ex, st == KAMAK_OK ? res : NULL);
}

/* ------------------------------------------------------------------------- */
/* Handler calls                                                             */
/* ------------------------------------------------------------------------- */

static const kamak__entry *match_template(const kamak__catalog *cat, kamak_str uri,
                                          kamak_call *call)
{
    for (size_t i = 0; i < cat->templates.count; i++) {
        const kamak__entry *e = cat->templates.items[i];
        if (kamak__uritemplate_match(e->tmpl, uri, call->vars)) {
            call->var_count = kamak__uritemplate_var_count(e->tmpl);
            return e;
        }
    }
    return NULL;
}

/* Fills the call from params; on a protocol error sends it and returns false. */
static bool prepare_call(const exchange *ex, kamak_call *call, const kamak_json *params)
{
    const kamak__catalog *cat = ex->cat;
    kamak_str s;
    switch (call->method) {
    case KAMAK__M_TOOLS_CALL: {
        call->kind = KAMAK_CALL_TOOL;
        if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("name")), &call->name) !=
            KAMAK_OK) {
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                     KAMAK_STR("Invalid params for tools/call: 'name' must be a string"), NULL);
            return false;
        }
        call->arguments = kamak_json_obj_get(params, KAMAK_STR("arguments"));
        if (call->arguments != NULL && kamak_json_type_of(call->arguments) != KAMAK_JSON_OBJECT) {
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                     KAMAK_STR("Invalid params for tools/call: 'arguments' must be an object"),
                     NULL);
            return false;
        }
        call->entry = kamak__registry_find(&cat->tools, call->name);
        if (call->entry == NULL) {
            ex_error2(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Unknown tool: "), call->name);
            return false;
        }
        return true;
    }
    case KAMAK__M_RESOURCES_READ: {
        call->kind = KAMAK_CALL_RESOURCE;
        if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("uri")), &call->name) !=
            KAMAK_OK) {
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                     KAMAK_STR("Invalid params for resources/read: 'uri' must be a string"), NULL);
            return false;
        }
        call->entry = kamak__registry_find(&cat->resources, call->name);
        if (call->entry == NULL) {
            call->entry = match_template(cat, call->name, call);
        }
        if (call->entry == NULL) {
            kamak_json_mut *data = kamak_json_mut_object(ex->b);
            if (kamak_json_mut_obj_put(ex->b, data, KAMAK_STR("uri"),
                                       kamak_json_mut_string(ex->b, call->name)) != KAMAK_OK) {
                data = NULL;
            }
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Resource not found"), data);
            return false;
        }
        if (call->entry->has_cache) {
            call->cache = call->entry->cache;
        }
        return true;
    }
    case KAMAK__M_PROMPTS_GET: {
        call->kind = KAMAK_CALL_PROMPT;
        if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("name")), &call->name) !=
            KAMAK_OK) {
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                     KAMAK_STR("Invalid params for prompts/get: 'name' must be a string"), NULL);
            return false;
        }
        call->arguments = kamak_json_obj_get(params, KAMAK_STR("arguments"));
        if (call->arguments != NULL) {
            bool ok = kamak_json_type_of(call->arguments) == KAMAK_JSON_OBJECT;
            kamak_json_iter it;
            if (ok && kamak_json_obj_iter_init(call->arguments, &it)) {
                const kamak_json *v;
                kamak_str k;
                while (ok && (v = kamak_json_obj_iter_next(&it, &k)) != NULL) {
                    ok = kamak_json_type_of(v) == KAMAK_JSON_STRING;
                }
            }
            if (!ok) {
                ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                         KAMAK_STR("Invalid params for prompts/get: 'arguments' must be an object "
                                   "of strings"),
                         NULL);
                return false;
            }
        }
        call->entry = kamak__registry_find(&cat->prompts, call->name);
        if (call->entry == NULL) {
            ex_error2(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Unknown prompt: "), call->name);
            return false;
        }
        for (size_t i = 0; i < call->entry->required_count; i++) {
            if (kamak_json_obj_get(call->arguments, call->entry->required_args[i]) == NULL) {
                ex_error2(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Missing required argument: "),
                          call->entry->required_args[i]);
                return false;
            }
        }
        return true;
    }
    case KAMAK__M_COMPLETE: {
        call->kind = KAMAK_CALL_COMPLETION;
        const kamak_json *ref = kamak_json_obj_get(params, KAMAK_STR("ref"));
        const kamak_json *arg = kamak_json_obj_get(params, KAMAK_STR("argument"));
        bool ok =
            kamak_json_get_string(kamak_json_obj_get(ref, KAMAK_STR("type")), &s) == KAMAK_OK &&
            kamak_json_get_string(kamak_json_obj_get(arg, KAMAK_STR("name")), &call->arg_name) ==
                KAMAK_OK &&
            kamak_json_get_string(kamak_json_obj_get(arg, KAMAK_STR("value")), &call->arg_value) ==
                KAMAK_OK;
        if (ok && kamak_str_eq(s, KAMAK_STR("ref/prompt"))) {
            call->ref_is_prompt = true;
            ok = kamak_json_get_string(kamak_json_obj_get(ref, KAMAK_STR("name")), &call->name) ==
                 KAMAK_OK;
        } else if (ok && kamak_str_eq(s, KAMAK_STR("ref/resource"))) {
            ok = kamak_json_get_string(kamak_json_obj_get(ref, KAMAK_STR("uri")), &call->name) ==
                 KAMAK_OK;
        } else {
            ok = false;
        }
        const kamak_json *context = kamak_json_obj_get(params, KAMAK_STR("context"));
        if (ok && context != NULL) {
            call->arguments = kamak_json_obj_get(context, KAMAK_STR("arguments"));
            ok = kamak_json_type_of(context) == KAMAK_JSON_OBJECT &&
                 (call->arguments == NULL ||
                  kamak_json_type_of(call->arguments) == KAMAK_JSON_OBJECT);
        }
        if (!ok) {
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                     KAMAK_STR("Invalid params for completion/complete"), NULL);
            return false;
        }
        if (call->ref_is_prompt && kamak__registry_find(&cat->prompts, call->name) == NULL) {
            ex_error2(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Unknown prompt: "), call->name);
            return false;
        }
        if (!call->ref_is_prompt && kamak__registry_find(&cat->templates, call->name) == NULL) {
            ex_error2(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Unknown resource template: "),
                      call->name);
            return false;
        }
        return true;
    }
    default:
        ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
        return false;
    }
}

/* Multi round-trip fields of tools/call, resources/read and prompts/get. */
static bool prepare_mrtr(const exchange *ex, kamak_call *call, const kamak_json *params)
{
    if (call->kind == KAMAK_CALL_COMPLETION) {
        return true;
    }
    call->input_responses = kamak_json_obj_get(params, KAMAK_STR("inputResponses"));
    if (call->input_responses != NULL &&
        kamak_json_type_of(call->input_responses) != KAMAK_JSON_OBJECT) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                 KAMAK_STR("Invalid params: inputResponses must be an object"), NULL);
        return false;
    }
    const kamak_json *state = kamak_json_obj_get(params, KAMAK_STR("requestState"));
    if (state == NULL) {
        return true;
    }
    kamak_str sealed;
    kamak_status st = kamak_json_get_string(state, &sealed);
    if (st == KAMAK_OK) {
        st = kamak__state_open(call, sealed);
    }
    if (st == KAMAK_ERR_NO_MEMORY) {
        ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
        return false;
    }
    if (st != KAMAK_OK) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Invalid or expired requestState"), NULL);
        return false;
    }
    if (call->round > ex->srv->opts.max_input_rounds) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Too many input rounds"), NULL);
        return false;
    }
    return true;
}

/* Returns KAMAK_PENDING if the handler deferred, else KAMAK_OK (exchange complete). */
static kamak_status handle_call(const exchange *ex, kamak_json_doc **doc, const kamak__rpc_msg *msg,
                                kamak__method method, const req_meta *meta, const kamak_inbound *in)
{
    kamak_server *srv = ex->srv;
    kamak_call *call = NULL;
    if (kamak__call_new(srv, ex->sink, &call) != KAMAK_OK) {
        ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
        ex_done(ex);
        return KAMAK_OK;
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
        char *p = kamak__malloc(srv->alloc, in->principal.len + in->scopes.len);
        if (p == NULL) {
            kamak__call_release(call);
            ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
            ex_done(ex);
            return KAMAK_OK;
        }
        if (in->principal.len != 0) {
            memcpy(p, in->principal.ptr, in->principal.len);
        }
        if (in->scopes.len != 0) {
            memcpy(p + in->principal.len, in->scopes.ptr, in->scopes.len);
        }
        call->principal_buf = p;
        call->principal = (kamak_str){p, in->principal.len};
        call->scopes = (kamak_str){p + in->principal.len, in->scopes.len};
    }

    kamak__atomic_add(&ex->cat->refs, 1);
    call->catalog = ex->cat;
    if (!prepare_call(ex, call, msg->params) ||
        (in->http && !ex->legacy && call->kind == KAMAK_CALL_TOOL &&
         !check_param_headers(ex, in, call->entry, call->arguments)) ||
        (!ex->legacy && !prepare_mrtr(ex, call, msg->params))) {
        kamak__call_release(call);
        ex_done(ex);
        return KAMAK_OK;
    }
    /* The call now owns the document and answers on its own builder. */
    call->doc = *doc;
    *doc = NULL;
    if (ex->legacy) {
        call->legacy = true;
        kamak__session_add_call(in->session, call);
    }
    if (in->conn != NULL && !conn_add(in->conn, call)) {
        kamak__atomic_store(&call->cancelled, 1);
    }

    kamak_handler_fn fn =
        call->kind == KAMAK_CALL_COMPLETION ? srv->completion_fn : call->entry->fn;
    void *user = call->kind == KAMAK_CALL_COMPLETION ? srv->completion_user : call->entry->user;
    kamak__atomic_add(&call->refs, 1); /* the handler's reference, dropped by finish or complete */
    kamak_status st;
    if (call->kind == KAMAK_CALL_TOOL && call->entry->task_support == KAMAK_TASK_REQUIRED &&
        !kamak_call_tasks_available(call)) {
        /* -32021 naming the extension (-32602 in a legacy session), before the handler runs */
        st = kamak__call_record_missing(call, KAMAK_CLIENT_CAP_TASKS);
        st = st == KAMAK_OK ? KAMAK_ERR_UNSUPPORTED : st;
    } else {
        st = fn(call, user);
    }
    if (st != KAMAK_PENDING) {
        kamak__call_settle(call, st); /* finishes, or sends a legacy call's input requests */
    }
    /* KAMAK_OK promises that done has run. A handler completing on another
       thread sets finished before it sends and runs done, so finished alone
       would report an exchange over while its response is still on the way. */
    bool answered = kamak__atomic_load(&call->answered) != 0;
    kamak__call_release(call); /* dispatch's reference */
    return answered ? KAMAK_OK : KAMAK_PENDING;
}

/* -32021 naming the Tasks extension. */
static void tasks_capability_error(const exchange *ex)
{
    kamak_json_builder *b = ex->b;
    kamak_json_mut *data = kamak_json_mut_object(b);
    kamak_json_mut *req = kamak_json_mut_object(b);
    kamak_json_mut *x = kamak_json_mut_object(b);
    if (kamak_json_mut_obj_put(b, x, KAMAK_STR(KAMAK_EXTENSION_TASKS), kamak_json_mut_object(b)) !=
            KAMAK_OK ||
        kamak_json_mut_obj_put(b, req, KAMAK_STR("extensions"), x) != KAMAK_OK ||
        kamak_json_mut_obj_put(b, data, KAMAK_STR("requiredCapabilities"), req) != KAMAK_OK) {
        data = NULL;
    }
    ex_error(ex, KAMAK_RPC_MISSING_CLIENT_CAPABILITY,
             KAMAK_STR("Missing required client capability"), data);
}

/* tasks/get, tasks/update and tasks/cancel. */
static void handle_tasks(const exchange *ex, kamak__method method, const kamak_json *params,
                         const req_meta *meta, const kamak_inbound *in)
{
    if ((meta->caps_bits & KAMAK_CLIENT_CAP_TASKS) == 0) {
        tasks_capability_error(ex);
        ex_done(ex);
        return;
    }
    kamak__task_reply reply;
    kamak__tasks_request(ex->srv, method, params, in->principal, ex->b, &reply);
    if (reply.result != NULL && finish_result(ex->srv, ex->b, reply.result) == KAMAK_OK) {
        ex_result(ex, reply.result);
    } else if (reply.result != NULL) {
        ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
    } else {
        ex_error(ex, reply.code, kamak_str_from_cstr(reply.message), NULL);
    }
    ex_done(ex);
    if (reply.resume != NULL) {
        kamak__task_resume(reply.resume); /* after the acknowledgement: it may run long */
    }
}

/* ------------------------------------------------------------------------- */
/* Entry point                                                               */
/* ------------------------------------------------------------------------- */

static void handle_notification(const kamak__rpc_msg *msg, const kamak_inbound *in)
{
    kamak_session *s = kamak_session_is_active(in->session) ? in->session : NULL;
    if (kamak_str_eq(msg->method, KAMAK_STR(KAMAK_NOTIFICATION_CANCELLED))) {
        const kamak_json *id = kamak_json_obj_get(msg->params, KAMAK_STR("requestId"));
        if (!kamak__rpc_id_valid(id)) {
            return;
        }
        if (in->conn != NULL) {
            conn_cancel(in->conn, id);
        }
        if (s != NULL) {
            kamak__session_cancel(s, id); /* over HTTP the request came on another stream */
        }
    } else if (s != NULL && kamak_str_eq(msg->method, KAMAK_STR(KAMAK_NOTIFICATION_INITIALIZED))) {
        kamak__session_set_ready(s);
    }
    /* Other notifications carry nothing the server must act on. */
}

/* ------------------------------------------------------------------------- */
/* Legacy sessions                                                           */
/* ------------------------------------------------------------------------- */

/* initialize: activates the transport's session. */
static void handle_initialize(exchange *ex, const kamak__rpc_msg *msg, const kamak_inbound *in)
{
    kamak_server *srv = ex->srv;
    kamak_session *s = in->session;
    kamak_str requested;
    /* Without protocolVersion it is a stateless request for a method that
       revision removed: -32601 (HTTP 404), as for a modern-only server. */
    if (s == NULL || srv->legacy_version_count == 0 ||
        kamak_json_get_string(kamak_json_obj_get(msg->params, KAMAK_STR("protocolVersion")),
                              &requested) != KAMAK_OK) {
        initialize_error(ex, msg->params);
        return;
    }
    if (kamak_session_is_active(s)) {
        ex_error(ex, KAMAK_RPC_INVALID_REQUEST,
                 KAMAK_STR("Invalid Request: the session is already initialized"), NULL);
        return;
    }
    const kamak_json *caps = kamak_json_obj_get(msg->params, KAMAK_STR("capabilities"));
    const kamak_json *info = kamak_json_obj_get(msg->params, KAMAK_STR("clientInfo"));
    kamak_str name;
    kamak_str version;
    if (kamak_json_type_of(caps) != KAMAK_JSON_OBJECT ||
        (info != NULL &&
         (kamak_json_get_string(kamak_json_obj_get(info, KAMAK_STR("name")), &name) != KAMAK_OK ||
          kamak_json_get_string(kamak_json_obj_get(info, KAMAK_STR("version")), &version) !=
              KAMAK_OK))) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                 KAMAK_STR("Invalid params for initialize: capabilities and clientInfo are "
                           "required"),
                 NULL);
        return;
    }
    /* The requested version if supported, else the newest one supported. */
    kamak_str chosen = srv->legacy_versions[0];
    for (size_t i = 0; i < srv->legacy_version_count; i++) {
        if (kamak_str_eq(srv->legacy_versions[i], requested)) {
            chosen = requested;
        }
    }
    kamak_json_builder *b = ex->b;
    ex->cat = kamak__catalog_acquire(srv);
    kamak_json_mut *res = kamak_json_mut_object(b);
    kamak_status st = kamak_json_mut_obj_put(b, res, KAMAK_STR("protocolVersion"),
                                             kamak_json_mut_string(b, chosen));
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(
            b, res, KAMAK_STR("capabilities"),
            kamak_json_mut_copy(b, kamak_json_doc_root(ex->cat->legacy_capabilities)));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, res, KAMAK_STR("serverInfo"),
                                    kamak_json_mut_copy(b, kamak_json_doc_root(srv->server_info)));
    }
    if (st == KAMAK_OK && srv->opts.instructions.len != 0) {
        st = kamak_json_mut_obj_put(b, res, KAMAK_STR("instructions"),
                                    kamak_json_mut_string(b, srv->opts.instructions));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_builder_status(b);
    }
    /* Activate last: the transport may publish the session as soon as it is active. */
    if (st == KAMAK_OK) {
        unsigned server_caps =
            (kamak__catalog_has_tools(srv, ex->cat) ? KAMAK__SCAP_TOOLS : 0u) |
            (kamak__catalog_has_resources(srv, ex->cat) ? KAMAK__SCAP_RESOURCES : 0u) |
            (kamak__catalog_has_prompts(srv, ex->cat) ? KAMAK__SCAP_PROMPTS : 0u);
        st = kamak__session_activate(s, chosen, caps, info, server_caps);
    }
    if (st != KAMAK_OK) {
        ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
        return;
    }
    ex_result(ex, res);
}

static void handle_set_level(const exchange *ex, kamak_session *s, const kamak_json *params)
{
    kamak_str name;
    kamak_log_level level;
    if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("level")), &name) != KAMAK_OK ||
        kamak_log_level_parse(name, &level) != KAMAK_OK) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Invalid params: unknown log level"),
                 NULL);
        return;
    }
    kamak__atomic_store(&s->log_level, (long)level);
    ex_result(ex, kamak_json_mut_object(ex->b));
}

static void handle_subscribe(const exchange *ex, const kamak_inbound *in, const kamak_json *params,
                             bool on)
{
    kamak_str uri;
    if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("uri")), &uri) != KAMAK_OK ||
        uri.len == 0) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Invalid params: 'uri' must be a string"),
                 NULL);
        return;
    }
    if (on && !kamak__subscribe_allowed(ex->srv, uri, in)) {
        /* Answered like an unknown resource, so a refusal does not reveal that it exists. */
        kamak_json_mut *data = kamak_json_mut_object(ex->b);
        if (kamak_json_mut_obj_put(ex->b, data, KAMAK_STR("uri"),
                                   kamak_json_mut_string(ex->b, uri)) != KAMAK_OK) {
            data = NULL;
        }
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Resource not found"), data);
        return;
    }
    kamak_session *s = in->session;
    kamak_status st = kamak__session_subscribe(s, uri, on);
    if (st == KAMAK_ERR_LIMIT_EXCEEDED) {
        ex_error(ex, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("Too many resource subscriptions"), NULL);
    } else if (st != KAMAK_OK) {
        ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
    } else {
        ex_result(ex, kamak_json_mut_object(ex->b));
    }
}

/* False if the MCP-Protocol-Version header names another revision than the session's. */
static bool session_header_ok(const kamak_inbound *in)
{
    if (!in->http) {
        return true;
    }
    kamak_str v = {NULL, 0};
    size_t n = find_header(in, KAMAK_STR("MCP-Protocol-Version"), KAMAK_STR(""), &v);
    return n == 0 || (n == 1 && kamak_str_eq(v, kamak_session_protocol_version(in->session)));
}

/* 400 Bad Request, for session_header_ok(). */
static void session_header_error(exchange *ex)
{
    ex->legacy = true;
    ex->rejected = true;
    ex_error(ex, KAMAK_RPC_INVALID_REQUEST,
             KAMAK_STR("Invalid Request: MCP-Protocol-Version does not match the session"), NULL);
}

/* A request of an active legacy session. */
static kamak_status handle_legacy_request(exchange *ex, kamak_json_doc **doc,
                                          const kamak__rpc_msg *msg, kamak__method method,
                                          const kamak_inbound *in)
{
    kamak_server *srv = ex->srv;
    kamak_session *s = in->session;
    ex->legacy = true;
    kamak_str session_version = {s->version, s->version_len};
    if (!session_header_ok(in)) {
        session_header_error(ex);
        ex_done(ex);
        return KAMAK_OK;
    }
    ex->cat = kamak__catalog_acquire(srv);
    if (method == KAMAK__M_UNKNOWN || !legacy_method_available(srv, ex->cat, s, method)) {
        ex_error2(ex, KAMAK_RPC_METHOD_NOT_FOUND, KAMAK_STR("Method not found: "), msg->method);
        ex_done(ex);
        return KAMAK_OK;
    }
    switch (method) {
    case KAMAK__M_PING:
        ex_result(ex, kamak_json_mut_object(ex->b));
        break;
    case KAMAK__M_LOGGING_SET_LEVEL:
        handle_set_level(ex, s, msg->params);
        break;
    case KAMAK__M_RESOURCES_SUBSCRIBE:
    case KAMAK__M_RESOURCES_UNSUBSCRIBE:
        handle_subscribe(ex, in, msg->params, method == KAMAK__M_RESOURCES_SUBSCRIBE);
        break;
    case KAMAK__M_TOOLS_LIST:
        handle_list(ex, msg->params, &ex->cat->tools, "tools");
        break;
    case KAMAK__M_RESOURCES_LIST:
        handle_list(ex, msg->params, &ex->cat->resources, "resources");
        break;
    case KAMAK__M_RESOURCES_TEMPLATES_LIST:
        handle_list(ex, msg->params, &ex->cat->templates, "resourceTemplates");
        break;
    case KAMAK__M_PROMPTS_LIST:
        handle_list(ex, msg->params, &ex->cat->prompts, "prompts");
        break;
    default: {
        req_meta meta;
        memset(&meta, 0, sizeof meta);
        meta.version = session_version;
        meta.caps = s->caps;
        meta.caps_bits = s->caps_bits;
        meta.client_info = s->client_info;
        meta.log_threshold = (int)kamak__atomic_load(&s->log_level);
        const kamak_json *m = kamak_json_obj_get(msg->params, KAMAK_STR("_meta"));
        meta.progress_token = kamak_json_obj_get(m, KAMAK_STR(KAMAK_META_PROGRESS_TOKEN));
        if ((m != NULL && kamak_json_type_of(m) != KAMAK_JSON_OBJECT) ||
            (meta.progress_token != NULL && !kamak__rpc_id_valid(meta.progress_token))) {
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                     KAMAK_STR("Invalid params: progressToken must be a string or an integer"),
                     NULL);
            break;
        }
        return handle_call(ex, doc, msg, method, &meta, in);
    }
    }
    ex_done(ex);
    return KAMAK_OK;
}

/* Routes a request. Returns KAMAK_PENDING if the exchange stays open. */
static kamak_status handle_request(exchange *ex, kamak_json_doc **doc, const kamak__rpc_msg *msg,
                                   const kamak_inbound *in)
{
    kamak_server *srv = ex->srv;
    kamak__method method = lookup_method(msg->method);
    if (method == KAMAK__M_INITIALIZE) {
        handle_initialize(ex, msg, in);
        ex_done(ex);
        return KAMAK_OK;
    }
    if (kamak_session_is_active(in->session)) {
        return handle_legacy_request(ex, doc, msg, method, in);
    }
    if (method == KAMAK__M_PING && !in->http && in->session != NULL &&
        srv->legacy_version_count != 0) {
        /* The session-based lifecycle allows pings before initialize. Over HTTP
           a message without a session is a stateless one. */
        ex_result(ex, kamak_json_mut_object(ex->b));
        ex_done(ex);
        return KAMAK_OK;
    }
    kamak_str hdr_version = {NULL, 0};
    if (in->http && !check_standard_headers(ex, in, msg->method, &hdr_version)) {
        ex_done(ex);
        return KAMAK_OK;
    }
    ex->cat = kamak__catalog_acquire(srv);
    req_meta meta;
    if (method == KAMAK__M_UNKNOWN || !method_available(srv, ex->cat, method)) {
        ex_error2(ex, KAMAK_RPC_METHOD_NOT_FOUND, KAMAK_STR("Method not found: "), msg->method);
        ex_done(ex);
        return KAMAK_OK;
    }
    ex->rejected = true;
    bool meta_ok = validate_meta(ex, msg->params, in->http ? &hdr_version : NULL, &meta);
    ex->rejected = false;
    if (!meta_ok || (in->http && !check_name_header(ex, in, method, msg->params))) {
        ex_done(ex);
        return KAMAK_OK;
    }
    switch (method) {
    case KAMAK__M_DISCOVER:
        handle_discover(ex);
        break;
    case KAMAK__M_TOOLS_LIST:
        handle_list(ex, msg->params, &ex->cat->tools, "tools");
        break;
    case KAMAK__M_RESOURCES_LIST:
        handle_list(ex, msg->params, &ex->cat->resources, "resources");
        break;
    case KAMAK__M_RESOURCES_TEMPLATES_LIST:
        handle_list(ex, msg->params, &ex->cat->templates, "resourceTemplates");
        break;
    case KAMAK__M_PROMPTS_LIST:
        handle_list(ex, msg->params, &ex->cat->prompts, "prompts");
        break;
    case KAMAK__M_TASKS_GET:
    case KAMAK__M_TASKS_UPDATE:
    case KAMAK__M_TASKS_CANCEL:
        handle_tasks(ex, method, msg->params, &meta, in);
        return KAMAK_OK;
    case KAMAK__M_SUBSCRIPTIONS_LISTEN: {
        /* Task status notifications are not offered; asking for them needs the extension. */
        if (srv->tasks_enabled && (meta.caps_bits & KAMAK_CLIENT_CAP_TASKS) == 0 &&
            kamak_json_obj_get(kamak_json_obj_get(msg->params, KAMAK_STR("notifications")),
                               KAMAK_STR("taskIds")) != NULL) {
            tasks_capability_error(ex);
            break;
        }
        kamak_status st = kamak__sub_open(srv, ex->sink, doc, msg->id, msg->params, in);
        if (st == KAMAK_PENDING || st == KAMAK_OK) {
            return st; /* open, or already ended (its connection was closing) */
        }
        if (st == KAMAK_ERR_PARSE) {
            ex_error(ex, KAMAK_RPC_INVALID_PARAMS,
                     KAMAK_STR("Invalid params for subscriptions/listen: 'notifications' must be a "
                               "SubscriptionFilter"),
                     NULL);
        } else {
            ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
        }
        break;
    }
    default:
        return handle_call(ex, doc, msg, method, &meta, in);
    }
    ex_done(ex);
    return KAMAK_OK;
}

/* Routes one message, the root of *doc. Returns KAMAK_PENDING if the exchange stays open. */
static kamak_status handle_message(exchange *ex, kamak_json_doc **doc, const kamak_inbound *in)
{
    kamak__rpc_msg msg;
    kamak__rpc_classify(kamak_json_doc_root(*doc), &msg);
    ex->id = msg.id;
    switch (msg.kind) {
    case KAMAK__RPC_REQUEST:
        return handle_request(ex, doc, &msg, in);
    case KAMAK__RPC_NOTIFICATION:
        handle_notification(&msg, in);
        break;
    case KAMAK__RPC_RESULT:
    case KAMAK__RPC_ERROR:
        /* Only legacy sessions send server-to-client requests. */
        if (in->session != NULL && msg.id != NULL) {
            kamak__session_deliver(in->session, msg.id, msg.result, msg.error);
        }
        break;
    case KAMAK__RPC_INVALID:
    default:
        /* A malformed response is dropped: replying could fail a request of the peer's
           with the same id. */
        if (!msg.response) {
            ex_error2(ex, KAMAK_RPC_INVALID_REQUEST, KAMAK_STR("Invalid Request: "),
                      kamak_str_from_cstr(msg.reason));
        }
        break;
    }
    ex_done(ex);
    return KAMAK_OK;
}

/* Answers a message that kamak_json_parse() refused with st. */
static void parse_error(const exchange *ex, kamak_status st, const kamak_json_error *err)
{
    if (st == KAMAK_ERR_NO_MEMORY) {
        ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
    } else if (st == KAMAK_ERR_LIMIT_EXCEEDED) {
        ex_error2(ex, KAMAK_RPC_INVALID_REQUEST, KAMAK_STR("Invalid Request: "),
                  kamak_str_from_cstr(err->message));
    } else {
        ex_error2(ex, KAMAK_RPC_PARSE_ERROR, KAMAK_STR("Parse error: "),
                  kamak_str_from_cstr(err->message));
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
    const kamak_allocator *alloc;
    kamak_sink sink;
    kamak__atomic open;        /* exchanges not done, +1 while the messages are dispatched */
    kamak__spinlock lock;      /* guards responses */
    batch_response *responses; /* newest first */
} batch;

static kamak_status batch_send(void *ctx, kamak_str message, unsigned flags)
{
    batch *b = ctx;
    if ((flags & KAMAK_SINK_FINAL) == 0) {
        return b->sink.send(b->sink.ctx, message, flags);
    }
    size_t size;
    batch_response *r =
        kamak__add_overflow(sizeof *r, message.len, &size) ? NULL : kamak__malloc(b->alloc, size);
    if (r == NULL) {
        return b->sink.send(b->sink.ctx, message, 0); /* on its own, rather than not at all */
    }
    r->len = message.len;
    memcpy(r->text, message.ptr, message.len);
    kamak__spin_lock(&b->lock);
    r->next = b->responses;
    b->responses = r;
    kamak__spin_unlock(&b->lock);
    return KAMAK_OK;
}

/* The responses as a JSON array, *len bytes; NULL if memory is short. */
static char *batch_join(const batch *b, size_t *len)
{
    size_t size = 1; /* '[', then each response with the ',' or ']' after it */
    for (const batch_response *r = b->responses; r != NULL; r = r->next) {
        if (kamak__add_overflow(size, r->len, &size) || kamak__add_overflow(size, 1, &size)) {
            return NULL;
        }
    }
    char *text = kamak__malloc(b->alloc, size);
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
    if (kamak__atomic_add(&b->open, -1) != 0) {
        return false;
    }
    if (b->responses != NULL) {
        size_t len = 0;
        char *text = batch_join(b, &len);
        if (text != NULL) {
            (void)b->sink.send(b->sink.ctx, (kamak_str){text, len}, KAMAK_SINK_FINAL);
            kamak__free(b->alloc, text);
        }
        while (b->responses != NULL) {
            batch_response *r = b->responses;
            b->responses = r->next;
            if (text == NULL) {
                (void)b->sink.send(b->sink.ctx, (kamak_str){r->text, r->len}, 0);
            }
            kamak__free(b->alloc, r);
        }
    }
    if (b->sink.done != NULL) {
        b->sink.done(b->sink.ctx);
    }
    kamak__free(b->alloc, b);
    return true;
}

static void batch_done(void *ctx)
{
    (void)batch_leave(ctx);
}

/* Dispatches one message of a batch, whose sink's done will run. */
static void batch_message(kamak_server *srv, batch *b, const kamak_json *message,
                          const kamak_inbound *in)
{
    kamak_sink sink = {batch_send, batch_done, b};
    exchange ex = {srv, NULL, &sink, NULL, NULL, false, false};
    if (kamak_json_builder_create(srv->alloc, &ex.b) != KAMAK_OK) {
        static const char oom[] = "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32603,"
                                  "\"message\":\"Internal error\"}}";
        (void)batch_send(b, (kamak_str){oom, sizeof oom - 1}, KAMAK_SINK_FINAL);
        ex_done(&ex);
        return;
    }
    /* A document of its own, which the call it starts can keep. */
    char *text = NULL;
    size_t len = 0;
    kamak_json_doc *doc = NULL;
    kamak_json_error jerr = {KAMAK_OK, 0, ""};
    kamak_status st = kamak_json_write(message, srv->alloc, &text, &len);
    if (st == KAMAK_OK) {
        kamak_json_limits limits = srv->limits;
        limits.max_input_bytes = SIZE_MAX / 2; /* written again it may be a little longer */
        st = kamak_json_parse(text, len, &limits, srv->alloc, &doc, &jerr);
        kamak_free(srv->alloc, text);
    }
    if (st != KAMAK_OK) {
        parse_error(&ex, st, &jerr);
        ex_done(&ex);
    } else {
        (void)handle_message(&ex, &doc, in);
    }
    kamak__catalog_release(srv->alloc, ex.cat);
    kamak_json_builder_free(ex.b);
    kamak_json_doc_free(doc);
}

/* Dispatches a batch, an array. Returns KAMAK_PENDING if one of its exchanges stays open. */
static kamak_status handle_batch(exchange *ex, const kamak_json *messages, const kamak_inbound *in)
{
    size_t n = kamak_json_size(messages);
    if (!session_header_ok(in)) {
        session_header_error(ex);
        ex_done(ex);
        return KAMAK_OK;
    }
    if (n == 0 || n > KAMAK__BATCH_MAX) {
        ex_error(ex, KAMAK_RPC_INVALID_REQUEST,
                 n == 0 ? KAMAK_STR("Invalid Request: the batch is empty")
                        : KAMAK_STR("Invalid Request: too many messages in the batch"),
                 NULL);
        ex_done(ex);
        return KAMAK_OK;
    }
    const kamak_allocator *alloc = ex->srv->alloc;
    batch *b = kamak__calloc(alloc, 1, sizeof *b);
    if (b == NULL) {
        ex_error(ex, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
        ex_done(ex);
        return KAMAK_OK;
    }
    b->alloc = alloc;
    b->sink = *ex->sink;
    kamak__atomic_store(&b->open, (long)n + 1);
    kamak_json_iter it;
    const kamak_json *m;
    if (kamak_json_arr_iter_init(messages, &it)) {
        while ((m = kamak_json_arr_iter_next(&it)) != NULL) {
            batch_message(ex->srv, b, m, in);
        }
    }
    return batch_leave(b) ? KAMAK_OK : KAMAK_PENDING;
}

/* Only revision 2025-03-26 has batches, and `initialize` must not be in one. */
static bool takes_batches(const kamak_session *s)
{
    return kamak_session_is_active(s) &&
           kamak_str_eq(kamak_session_protocol_version(s), KAMAK_STR(KAMAK_PROTOCOL_2025_03_26));
}

kamak_status kamak_server_dispatch(kamak_server *srv, const kamak_inbound *in,
                                   const kamak_sink *sink)
{
    if (srv == NULL || kamak__atomic_load(&srv->started) == 0 ||
        !KAMAK__OPTS_VALID(in, kamak_inbound) || sink == NULL || sink->send == NULL) {
        return KAMAK__OPTS_ERROR(in, kamak_inbound);
    }
    /* Only the struct_size bytes the caller has are read; later fields read as zero. */
    kamak_inbound full = KAMAK_INBOUND_INIT;
    memcpy(&full, in, in->struct_size);
    in = &full;
    if ((in->message.ptr == NULL && in->message.len != 0) ||
        (in->principal.ptr == NULL && in->principal.len != 0) ||
        (in->headers == NULL && in->header_count != 0) ||
        (in->scopes.ptr == NULL && in->scopes.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    exchange ex = {srv, NULL, sink, NULL, NULL, false, false};
    if (kamak_json_builder_create(srv->alloc, &ex.b) != KAMAK_OK) {
        return KAMAK_ERR_NO_MEMORY;
    }

    kamak_json_doc *doc = NULL;
    kamak_json_error jerr;
    kamak_status st =
        kamak_json_parse(in->message.ptr, in->message.len, &srv->limits, srv->alloc, &doc, &jerr);
    kamak_status result = KAMAK_OK;
    if (st != KAMAK_OK) {
        parse_error(&ex, st, &jerr);
        ex_done(&ex);
    } else if (kamak_json_type_of(kamak_json_doc_root(doc)) == KAMAK_JSON_ARRAY &&
               takes_batches(in->session)) {
        result = handle_batch(&ex, kamak_json_doc_root(doc), in);
    } else {
        result = handle_message(&ex, &doc, in);
    }
    kamak__catalog_release(srv->alloc, ex.cat);
    kamak_json_builder_free(ex.b);
    kamak_json_doc_free(doc);
    return result;
}
