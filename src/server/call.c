/* SPDX-License-Identifier: Apache-2.0 */
/* Request calls: the handler-facing API and response assembly. */
#include "base64.h"
#include "jsonrpc.h"
#include "server_internal.h"

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                 */
/* ------------------------------------------------------------------------- */

kamak_status kamak__call_new(kamak_server *srv, const kamak_sink *sink, kamak_call **out)
{
    kamak_call *call = kamak__calloc(srv->alloc, 1, sizeof *call);
    if (call == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    call->srv = srv;
    call->sink = *sink;
    kamak__atomic_store(&call->refs, 1);
    call->log_threshold = -1;
    call->completion_total = -1;
    call->cache = srv->opts.list_cache;
    kamak__buf_init(&call->new_state, srv->alloc, srv->opts.max_state_bytes);
    kamak__buf_init(&call->state, srv->alloc, 0);
    kamak__buf_init(&call->err_msg, srv->alloc, 0);
    kamak_status st = kamak_json_builder_create(srv->alloc, &call->b);
    if (st != KAMAK_OK) {
        kamak__free(srv->alloc, call);
        return st;
    }
    *out = call;
    return KAMAK_OK;
}

void kamak__call_release(kamak_call *call)
{
    if (call == NULL || kamak__atomic_add(&call->refs, -1) != 0) {
        return;
    }
    const kamak_allocator *alloc = call->srv->alloc;
    kamak_conn *conn = call->conn;
    kamak_json_builder_free(call->b);
    kamak_json_doc_free(call->doc);
    kamak__buf_dispose(&call->new_state);
    kamak__buf_dispose(&call->state);
    kamak__buf_dispose(&call->err_msg);
    kamak_arena_destroy(call->arena);
    kamak__free(alloc, call->principal_buf);
    kamak__catalog_release(alloc, call->catalog);
    kamak__free(alloc, call->pending);
    kamak__free(alloc, call->pending_keys);
    kamak_json_builder_free(call->resp_b);
    kamak_json_doc_free(call->resp_doc);
    kamak_session *session = call->session;
    kamak__task *task = call->task;
    kamak__free(alloc, call);
    kamak__conn_unref(conn);
    kamak__session_unref(session);
    kamak__task_unref(task);
}

kamak_status kamak__call_next_round(kamak_call *c, bool with_responses)
{
    kamak_server *srv = c->srv;
    kamak__buf_clear(&c->state);
    if (c->has_new_state) {
        KAMAK__TRY(kamak__buf_append(&c->state, c->new_state.data, c->new_state.len));
    }
    c->has_state = c->has_new_state;
    c->has_new_state = false;
    kamak__buf_clear(&c->new_state);

    kamak_json_doc_free(c->resp_doc);
    c->resp_doc = NULL;
    c->input_responses = NULL;
    kamak_status st = KAMAK_OK;
    if (with_responses) {
        st = kamak__json_freeze(c->resp_b, c->resp_obj, srv->alloc, &c->resp_doc);
        c->input_responses = kamak_json_doc_root(c->resp_doc);
    }
    kamak_json_builder_free(c->resp_b);
    c->resp_b = NULL;
    c->resp_obj = NULL;
    KAMAK__TRY(st);

    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(srv->alloc, &b));
    kamak_json_builder_free(c->b);
    c->b = b;
    c->content = NULL;
    c->structured = NULL;
    c->contents = NULL;
    c->description = NULL;
    c->messages = NULL;
    c->values = NULL;
    c->value_count = 0;
    c->completion_total = -1;
    c->has_more = false;
    c->is_error = false;
    c->result = NULL;
    c->err_data = NULL;
    c->missing_caps = NULL;
    c->input_requests = NULL;
    c->input_request_count = 0;
    c->cache = c->entry->has_cache ? c->entry->cache : srv->opts.list_cache;
    c->round++;
    return KAMAK_OK;
}

void kamak__send_and_free(const kamak_sink *sink, kamak_json_builder *b, kamak_json_mut *msg,
                          unsigned flags, const kamak_allocator *alloc)
{
    char *text = NULL;
    size_t len = 0;
    if (msg != NULL && kamak_json_mut_write(b, msg, alloc, &text, &len) == KAMAK_OK) {
        (void)sink->send(sink->ctx, (kamak_str){text, len}, flags);
        kamak_free(alloc, text);
    }
}

static bool call_live(const kamak_call *call)
{
    return kamak__atomic_load(&call->finished) == 0 && kamak__atomic_load(&call->cancelled) == 0;
}

/* ------------------------------------------------------------------------- */
/* Response assembly                                                         */
/* ------------------------------------------------------------------------- */

kamak_json_mut *kamak__result_meta(kamak_server *srv, kamak_json_builder *b, kamak_json_mut *meta)
{
    if (srv->opts.omit_server_info) {
        return meta;
    }
    if (meta == NULL) {
        meta = kamak_json_mut_object(b);
    }
    if (kamak_json_mut_obj_put(b, meta, KAMAK_STR(KAMAK_META_SERVER_INFO),
                               kamak_json_mut_copy(b, kamak_json_doc_root(srv->server_info))) !=
        KAMAK_OK) {
        return NULL;
    }
    return meta;
}

static kamak_status put_cache(kamak_json_builder *b, kamak_json_mut *obj, kamak_cache_hint h)
{
    KAMAK__TRY(
        kamak_json_mut_obj_put(b, obj, KAMAK_STR("ttlMs"), kamak_json_mut_int64(b, h.ttl_ms)));
    return kamak_json_mut_obj_put(b, obj, KAMAK_STR("cacheScope"),
                                  kamak_json_mut_string(b, h.scope == KAMAK_CACHE_PUBLIC
                                                               ? KAMAK_STR("public")
                                                               : KAMAK_STR("private")));
}

static kamak_json_mut *result_object(kamak_call *call)
{
    if (call->result == NULL) {
        call->result = kamak_json_mut_object(call->b);
    }
    return call->result;
}

static kamak_json_mut *text_block(kamak_json_builder *b, kamak_str text)
{
    kamak_json_mut *block = kamak_json_mut_object(b);
    if (kamak_json_mut_obj_put(b, block, KAMAK_STR("type"),
                               kamak_json_mut_string(b, KAMAK_STR("text"))) != KAMAK_OK ||
        kamak_json_mut_obj_put(b, block, KAMAK_STR("text"), kamak_json_mut_string(b, text)) !=
            KAMAK_OK) {
        return NULL;
    }
    return block;
}

static kamak_json_mut *lazy_array(kamak_json_builder *b, kamak_json_mut **slot)
{
    if (*slot == NULL) {
        *slot = kamak_json_mut_array(b);
    }
    return *slot;
}

static kamak_status finish_meta(kamak_call *call, kamak_json_mut *res)
{
    if (call->legacy || call->task != NULL) {
        /* serverInfo travels in the initialize result, or in the tasks/get answer around it */
        return KAMAK_OK;
    }
    kamak_json_builder *b = call->b;
    kamak_json_mut *meta = kamak_json_mut_obj_get(res, KAMAK_STR("_meta"));
    if (meta != NULL && kamak_json_mut_type_of(meta) != KAMAK_JSON_OBJECT) {
        return KAMAK_ERR_TYPE_MISMATCH;
    }
    meta = kamak__result_meta(call->srv, b, meta);
    if (meta == NULL) {
        return call->srv->opts.omit_server_info ? KAMAK_OK : kamak_json_builder_status(b);
    }
    return kamak_json_mut_obj_put(b, res, KAMAK_STR("_meta"), meta);
}

/* Builds the success result for the call's kind. */
static kamak_status build_complete(kamak_call *call, kamak_json_mut **out)
{
    kamak_json_builder *b = call->b;
    kamak_json_mut *res = result_object(call);
    switch (call->kind) {
    case KAMAK_CALL_TOOL:
        if (call->entry->has_output_schema && !call->is_error && call->structured == NULL) {
            return KAMAK_ERR_PROTOCOL; /* reported as an internal error */
        }
        if (call->structured != NULL && call->content == NULL) {
            char *text = NULL;
            size_t len = 0;
            KAMAK__TRY(kamak_json_mut_write(b, call->structured, call->srv->alloc, &text, &len));
            kamak_status st = kamak_json_mut_arr_push(b, lazy_array(b, &call->content),
                                                      text_block(b, (kamak_str){text, len}));
            kamak_free(call->srv->alloc, text);
            KAMAK__TRY(st);
        }
        KAMAK__TRY(
            kamak_json_mut_obj_put(b, res, KAMAK_STR("content"), lazy_array(b, &call->content)));
        if (call->structured != NULL) {
            KAMAK__TRY(
                kamak_json_mut_obj_put(b, res, KAMAK_STR("structuredContent"), call->structured));
        }
        if (call->is_error) {
            KAMAK__TRY(
                kamak_json_mut_obj_put(b, res, KAMAK_STR("isError"), kamak_json_mut_bool(b, true)));
        }
        break;
    case KAMAK_CALL_RESOURCE:
        KAMAK__TRY(
            kamak_json_mut_obj_put(b, res, KAMAK_STR("contents"), lazy_array(b, &call->contents)));
        if (!call->legacy) {
            KAMAK__TRY(put_cache(b, res, call->cache));
        }
        break;
    case KAMAK_CALL_PROMPT:
        if (call->description != NULL) {
            KAMAK__TRY(kamak_json_mut_obj_put(b, res, KAMAK_STR("description"), call->description));
        }
        KAMAK__TRY(
            kamak_json_mut_obj_put(b, res, KAMAK_STR("messages"), lazy_array(b, &call->messages)));
        break;
    case KAMAK_CALL_COMPLETION: {
        kamak_json_mut *c = kamak_json_mut_object(b);
        KAMAK__TRY(kamak_json_mut_obj_put(b, c, KAMAK_STR("values"), lazy_array(b, &call->values)));
        if (call->completion_total >= 0) {
            KAMAK__TRY(kamak_json_mut_obj_put(b, c, KAMAK_STR("total"),
                                              kamak_json_mut_int64(b, call->completion_total)));
        }
        if (call->has_more) {
            KAMAK__TRY(
                kamak_json_mut_obj_put(b, c, KAMAK_STR("hasMore"), kamak_json_mut_bool(b, true)));
        }
        KAMAK__TRY(kamak_json_mut_obj_put(b, res, KAMAK_STR("completion"), c));
        break;
    }
    default:
        return KAMAK_ERR_INTERNAL;
    }
    if (!call->legacy) {
        KAMAK__TRY(kamak_json_mut_obj_put(
            b, res, KAMAK_STR("resultType"),
            kamak_json_mut_string(b, KAMAK_STR(KAMAK_RESULT_TYPE_COMPLETE))));
    }
    KAMAK__TRY(finish_meta(call, res));
    *out = res;
    return KAMAK_OK;
}

static kamak_status build_input_required(kamak_call *call, kamak_json_mut **out)
{
    if (call->kind == KAMAK_CALL_COMPLETION ||
        (call->input_request_count == 0 && !call->has_new_state)) {
        return KAMAK_ERR_PROTOCOL; /* misuse: reported as an internal error */
    }
    kamak_json_builder *b = call->b;
    kamak_json_mut *res = kamak_json_mut_object(b);
    KAMAK__TRY(kamak_json_mut_obj_put(
        b, res, KAMAK_STR("resultType"),
        kamak_json_mut_string(b, KAMAK_STR(KAMAK_RESULT_TYPE_INPUT_REQUIRED))));
    if (call->input_request_count != 0) {
        KAMAK__TRY(
            kamak_json_mut_obj_put(b, res, KAMAK_STR("inputRequests"), call->input_requests));
    }
    kamak_str sealed;
    char *owned = NULL;
    KAMAK__TRY(kamak__state_seal(call, &sealed, &owned));
    kamak_status st =
        kamak_json_mut_obj_put(b, res, KAMAK_STR("requestState"), kamak_json_mut_string(b, sealed));
    kamak_free(call->srv->alloc, owned);
    KAMAK__TRY(st);
    KAMAK__TRY(finish_meta(call, res));
    *out = res;
    return KAMAK_OK;
}

/* {"requiredCapabilities": missing} */
static kamak_json_mut *missing_data(kamak_call *call)
{
    kamak_json_mut *data = kamak_json_mut_object(call->b);
    if (kamak_json_mut_obj_put(call->b, data, KAMAK_STR("requiredCapabilities"),
                               call->missing_caps) != KAMAK_OK) {
        return NULL;
    }
    return data;
}

static kamak_json_mut *build_response(kamak_call *call, kamak_status status, unsigned *flags)
{
    kamak_json_builder *b = call->b;
    kamak_json_mut *res = NULL;
    kamak_status st = KAMAK_OK;
    if (call->has_error) {
        if (!call->legacy) { /* legacy errors travel as HTTP 200 */
            *flags |= kamak__error_flags(call->err_code);
        }
        return kamak__rpc_error(b, call->id, call->err_code,
                                (kamak_str){call->err_msg.data, call->err_msg.len}, call->err_data);
    }
    if (call->missing_caps != NULL) {
        kamak_json_mut *data = missing_data(call);
        if (data == NULL) {
            return NULL;
        }
        /* -32021 is a 2026-07-28 code; legacy errors are -32602 and travel as HTTP 200. */
        int64_t code = KAMAK_RPC_INVALID_PARAMS;
        if (!call->legacy) {
            *flags |= KAMAK_SINK_REJECTED;
            code = KAMAK_RPC_MISSING_CLIENT_CAPABILITY;
        }
        return kamak__rpc_error(b, call->id, code, KAMAK_STR("Missing required client capability"),
                                data);
    }
    if (status == KAMAK_OK) {
        st = build_complete(call, &res);
    } else if (status == KAMAK_INPUT_REQUIRED && !call->legacy) {
        st = build_input_required(call, &res);
    } else {
        st = KAMAK_ERR_INTERNAL;
    }
    if (st != KAMAK_OK) {
        return NULL;
    }
    return kamak__rpc_result(b, call->id, res);
}

kamak_status kamak__call_outcome(kamak_call *call, kamak_status status, char **text, size_t *len,
                                 bool *failed)
{
    kamak_json_builder *b = call->b;
    kamak_json_mut *obj = NULL;
    *failed = true;
    if (call->has_error || call->missing_caps != NULL) {
        int64_t code = call->err_code;
        kamak_str message = {call->err_msg.data, call->err_msg.len};
        kamak_json_mut *data = call->err_data;
        if (!call->has_error) {
            code = KAMAK_RPC_MISSING_CLIENT_CAPABILITY;
            message = KAMAK_STR("Missing required client capability");
            data = missing_data(call);
        }
        obj = kamak_json_mut_object(b);
        KAMAK__TRY(
            kamak_json_mut_obj_put(b, obj, KAMAK_STR("code"), kamak_json_mut_int64(b, code)));
        KAMAK__TRY(kamak_json_mut_obj_put(b, obj, KAMAK_STR("message"),
                                          kamak_json_mut_string(b, message)));
        if (data != NULL) {
            KAMAK__TRY(kamak_json_mut_obj_put(b, obj, KAMAK_STR("data"), data));
        }
    } else if (status == KAMAK_OK) {
        KAMAK__TRY(build_complete(call, &obj));
        *failed = false;
    } else {
        return KAMAK_ERR_INTERNAL; /* the caller reports an internal error */
    }
    KAMAK__TRY(kamak_json_builder_status(b));
    return kamak_json_mut_write(b, obj, call->srv->alloc, text, len);
}

void kamak__call_finish(kamak_call *call, kamak_status status)
{
    if (kamak__atomic_exchange(&call->finished, 1) != 0) {
        KAMAK__ASSERT(0 && "kamak_call finished twice");
        return;
    }
    const kamak_allocator *alloc = call->srv->alloc;
    if (kamak__atomic_load(&call->cancelled) == 0) {
        unsigned flags = KAMAK_SINK_FINAL;
        kamak_json_mut *msg = build_response(call, status, &flags);
        if (msg == NULL || kamak_json_builder_status(call->b) != KAMAK_OK) {
            /* Assembly failed (out of memory, or invalid values from the handler):
               answer with a fresh builder so the client is never left waiting. */
            kamak_json_builder *fb = NULL;
            if (kamak_json_builder_create(alloc, &fb) == KAMAK_OK) {
                kamak__send_and_free(&call->sink, fb,
                                     kamak__rpc_error(fb, call->id, KAMAK_RPC_INTERNAL_ERROR,
                                                      KAMAK_STR("Internal error"), NULL),
                                     KAMAK_SINK_FINAL, alloc);
                kamak_json_builder_free(fb);
            }
        } else {
            kamak__send_and_free(&call->sink, call->b, msg, flags, alloc);
        }
    }
    if (call->conn != NULL) {
        kamak__conn_remove(call->conn, call);
    }
    kamak__session_remove_call(call);
    if (call->sink.done != NULL) {
        call->sink.done(call->sink.ctx);
    }
    kamak__atomic_store(&call->answered, 1);
}

void kamak_call_complete(kamak_call *call, kamak_status status)
{
    if (call == NULL) {
        return;
    }
    kamak__call_settle(call, status == KAMAK_PENDING ? KAMAK_ERR_INTERNAL : status);
}

/* ------------------------------------------------------------------------- */
/* Reading the request                                                       */
/* ------------------------------------------------------------------------- */

kamak_call_kind kamak_call_get_kind(const kamak_call *call)
{
    return call != NULL ? call->kind : KAMAK_CALL_NONE;
}

kamak_str kamak_call_name(const kamak_call *call)
{
    return call != NULL ? call->name : (kamak_str){NULL, 0};
}

const kamak_json *kamak_call_arguments(const kamak_call *call)
{
    return call != NULL ? call->arguments : NULL;
}

const kamak_json *kamak_call_params(const kamak_call *call)
{
    return call != NULL ? call->params : NULL;
}

kamak_str kamak_call_protocol_version(const kamak_call *call)
{
    return call != NULL ? call->version : (kamak_str){NULL, 0};
}

const kamak_json *kamak_call_client_capabilities(const kamak_call *call)
{
    return call != NULL ? call->caps : NULL;
}

const kamak_json *kamak_call_client_info(const kamak_call *call)
{
    return call != NULL ? call->client_info : NULL;
}

const kamak_json *kamak_call_meta(const kamak_call *call)
{
    const kamak_json *meta =
        call != NULL ? kamak_json_obj_get(call->params, KAMAK_STR("_meta")) : NULL;
    return kamak_json_type_of(meta) == KAMAK_JSON_OBJECT ? meta : NULL;
}

/* meta[key] if it is a string, else empty. */
static kamak_str meta_string(const kamak_json *meta, const char *key)
{
    kamak_str v = {NULL, 0};
    if (kamak_json_get_string(kamak_json_obj_get(meta, kamak_str_from_cstr(key)), &v) != KAMAK_OK) {
        return (kamak_str){NULL, 0};
    }
    return v;
}

bool kamak_call_trace_context(const kamak_call *call, kamak_trace_context *out)
{
    if (out == NULL) {
        return false;
    }
    *out = (kamak_trace_context){{NULL, 0}, {NULL, 0}, {NULL, 0}};
    const kamak_json *meta = kamak_call_meta(call);
    if (meta == NULL) {
        return false;
    }
    /* Each part on its own, so a bad baggage does not drop a good traceparent. */
    kamak_trace_context t = {meta_string(meta, KAMAK_META_TRACEPARENT), {NULL, 0}, {NULL, 0}};
    if (t.traceparent.len != 0 && kamak_trace_context_valid(&t)) {
        out->traceparent = t.traceparent;
        t.tracestate = meta_string(meta, KAMAK_META_TRACESTATE);
        if (t.tracestate.len != 0 && kamak_trace_context_valid(&t)) {
            out->tracestate = t.tracestate;
        }
    }
    kamak_trace_context bag = {{NULL, 0}, {NULL, 0}, meta_string(meta, KAMAK_META_BAGGAGE)};
    if (bag.baggage.len != 0 && kamak_trace_context_valid(&bag)) {
        out->baggage = bag.baggage;
    }
    return out->traceparent.len != 0;
}

bool kamak_call_client_has(const kamak_call *call, unsigned caps)
{
    return call != NULL && (call->caps_bits & caps) == caps;
}

kamak_str kamak_call_principal(const kamak_call *call)
{
    return call != NULL ? call->principal : (kamak_str){NULL, 0};
}

kamak_str kamak_call_scopes(const kamak_call *call)
{
    return call != NULL ? call->scopes : (kamak_str){NULL, 0};
}

bool kamak_call_has_scope(const kamak_call *call, kamak_str scope)
{
    if (call == NULL || scope.len == 0) {
        return false;
    }
    kamak_str rest = call->scopes;
    while (rest.len != 0) {
        size_t i = 0;
        while (i < rest.len && rest.ptr[i] != ' ') {
            i++;
        }
        if (kamak_str_eq((kamak_str){rest.ptr, i}, scope)) {
            return true;
        }
        rest = (kamak_str){rest.ptr + (i < rest.len ? i + 1 : i),
                           rest.len - (i < rest.len ? i + 1 : i)};
    }
    return false;
}

kamak_status kamak_call_uri_var(kamak_call *call, kamak_str name, kamak_str *out)
{
    if (call == NULL || out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < call->var_count; i++) {
        const kamak__uri_var *v = &call->vars[i];
        if (!kamak_str_eq(v->name, name)) {
            continue;
        }
        if (!v->defined) {
            return KAMAK_ERR_NOT_FOUND;
        }
        if (call->arena == NULL) {
            KAMAK__TRY(kamak_arena_create(call->srv->alloc, 512, 0, &call->arena));
        }
        char *buf = kamak_arena_alloc(call->arena, v->value.len + 1, 1);
        if (buf == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        size_t len = 0;
        KAMAK__TRY(kamak__pct_decode(v->value, buf, &len));
        buf[len] = '\0';
        kamak_str decoded = {buf, len};
        if (memchr(buf, '\0', len) != NULL || !kamak_utf8_valid(decoded)) {
            return KAMAK_ERR_INVALID_UTF8;
        }
        *out = decoded;
        return KAMAK_OK;
    }
    return KAMAK_ERR_NOT_FOUND;
}

bool kamak_call_completion_is_prompt(const kamak_call *call)
{
    return call != NULL && call->ref_is_prompt;
}

void kamak_call_completion_argument(const kamak_call *call, kamak_str *name, kamak_str *value)
{
    if (name != NULL) {
        *name = call != NULL ? call->arg_name : (kamak_str){NULL, 0};
    }
    if (value != NULL) {
        *value = call != NULL ? call->arg_value : (kamak_str){NULL, 0};
    }
}

bool kamak_call_is_cancelled(const kamak_call *call)
{
    return call != NULL && kamak__atomic_load(&call->cancelled) != 0;
}

kamak_json_builder *kamak_call_builder(kamak_call *call)
{
    return call != NULL ? call->b : NULL;
}

/* ------------------------------------------------------------------------- */
/* Notifications                                                             */
/* ------------------------------------------------------------------------- */

kamak_status kamak_call_progress(kamak_call *call, double progress, double total, kamak_str message)
{
    if (call == NULL || progress != progress || total != total || !kamak_utf8_valid(message)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (call->any_progress && !(progress > call->last_progress)) {
        return KAMAK_ERR_INVALID_ARGUMENT; /* progress MUST increase */
    }
    if (call->progress_token == NULL || !call_live(call)) {
        return KAMAK_OK;
    }
    call->any_progress = true;
    call->last_progress = progress;
    kamak_json_builder *b = call->b;
    kamak_json_mut *params = kamak_json_mut_object(b);
    KAMAK__TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("progressToken"),
                                      kamak_json_mut_copy(b, call->progress_token)));
    KAMAK__TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("progress"),
                                      kamak_json_mut_double(b, progress)));
    if (total >= 0) {
        KAMAK__TRY(
            kamak_json_mut_obj_put(b, params, KAMAK_STR("total"), kamak_json_mut_double(b, total)));
    }
    if (message.len != 0) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("message"),
                                          kamak_json_mut_string(b, message)));
    }
    kamak_json_mut *msg =
        kamak__rpc_notification(b, KAMAK_STR(KAMAK_NOTIFICATION_PROGRESS), params);
    KAMAK__TRY(kamak_json_builder_status(b));
    kamak__send_and_free(&call->sink, b, msg, 0, call->srv->alloc);
    return KAMAK_OK;
}

bool kamak_call_log_enabled(const kamak_call *call, kamak_log_level level)
{
    return call != NULL && call->srv->opts.logging && call->log_threshold >= 0 &&
           (int)level >= call->log_threshold && (int)level <= KAMAK_LOG_EMERGENCY;
}

kamak_status kamak_call_log(kamak_call *call, kamak_log_level level, kamak_str logger,
                            kamak_json_mut *data)
{
    if (call == NULL || data == NULL || kamak_log_level_name(level) == NULL ||
        !kamak_utf8_valid(logger)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!kamak_call_log_enabled(call, level) || !call_live(call)) {
        return KAMAK_OK;
    }
    kamak_json_builder *b = call->b;
    kamak_json_mut *params = kamak_json_mut_object(b);
    KAMAK__TRY(kamak_json_mut_obj_put(
        b, params, KAMAK_STR("level"),
        kamak_json_mut_string(b, kamak_str_from_cstr(kamak_log_level_name(level)))));
    if (logger.len != 0) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("logger"),
                                          kamak_json_mut_string(b, logger)));
    }
    KAMAK__TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("data"), data));
    kamak_json_mut *msg = kamak__rpc_notification(b, KAMAK_STR(KAMAK_NOTIFICATION_MESSAGE), params);
    KAMAK__TRY(kamak_json_builder_status(b));
    kamak__send_and_free(&call->sink, b, msg, 0, call->srv->alloc);
    return KAMAK_OK;
}

kamak_status kamak_call_log_text(kamak_call *call, kamak_log_level level, kamak_str logger,
                                 kamak_str text)
{
    if (call == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!kamak_call_log_enabled(call, level)) {
        return KAMAK_OK;
    }
    return kamak_call_log(call, level, logger, kamak_json_mut_string(call->b, text));
}

/* ------------------------------------------------------------------------- */
/* Building the result                                                       */
/* ------------------------------------------------------------------------- */

static kamak_status need_kind(const kamak_call *call, kamak_call_kind kind)
{
    return (call != NULL && call->kind == kind) ? KAMAK_OK : KAMAK_ERR_INVALID_ARGUMENT;
}

kamak_status kamak_call_add_content(kamak_call *call, kamak_json_mut *block)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_TOOL));
    if (kamak_json_mut_type_of(block) != KAMAK_JSON_OBJECT) {
        return block == NULL ? kamak_json_builder_status(call->b) : KAMAK_ERR_TYPE_MISMATCH;
    }
    return kamak_json_mut_arr_push(call->b, lazy_array(call->b, &call->content), block);
}

kamak_status kamak_call_add_text(kamak_call *call, kamak_str text)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_TOOL));
    return kamak_call_add_content(call, text_block(call->b, text));
}

kamak_status kamak_call_set_structured(kamak_call *call, kamak_json_mut *value)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_TOOL));
    if (value == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    call->structured = value;
    return kamak_json_builder_status(call->b);
}

kamak_status kamak_call_set_tool_error(kamak_call *call, bool is_error)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_TOOL));
    call->is_error = is_error;
    return KAMAK_OK;
}

static kamak_status resource_contents(kamak_call *call, kamak_str uri, kamak_str mime_type,
                                      const char *field, kamak_json_mut *value)
{
    kamak_json_builder *b = call->b;
    if (uri.len == 0 || !kamak_utf8_valid(uri) || !kamak_utf8_valid(mime_type)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_json_mut *c = kamak_json_mut_object(b);
    KAMAK__TRY(kamak_json_mut_obj_put(b, c, KAMAK_STR("uri"), kamak_json_mut_string(b, uri)));
    if (mime_type.len != 0) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, c, KAMAK_STR("mimeType"),
                                          kamak_json_mut_string(b, mime_type)));
    }
    KAMAK__TRY(kamak_json_mut_obj_put(b, c, kamak_str_from_cstr(field), value));
    return kamak_json_mut_arr_push(b, lazy_array(b, &call->contents), c);
}

kamak_status kamak_call_add_resource_text(kamak_call *call, kamak_str uri, kamak_str mime_type,
                                          kamak_str text)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_RESOURCE));
    return resource_contents(call, uri, mime_type, "text", kamak_json_mut_string(call->b, text));
}

kamak_status kamak_call_add_resource_blob(kamak_call *call, kamak_str uri, kamak_str mime_type,
                                          const void *data, size_t len)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_RESOURCE));
    if (data == NULL && len != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    size_t cap = kamak__base64_encoded_len(len, KAMAK__B64_STD);
    if (cap == SIZE_MAX) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    char *text = kamak__malloc(call->srv->alloc, cap + 1);
    if (text == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    size_t n = 0;
    kamak_status st = kamak__base64_encode(data, len, KAMAK__B64_STD, text, cap + 1, &n);
    if (st == KAMAK_OK) {
        st = resource_contents(call, uri, mime_type, "blob",
                               kamak_json_mut_string(call->b, (kamak_str){text, n}));
    }
    kamak__free(call->srv->alloc, text);
    return st;
}

kamak_status kamak_call_set_cache(kamak_call *call, kamak_cache_hint hint)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_RESOURCE));
    if (hint.ttl_ms < 0 ||
        (hint.scope != KAMAK_CACHE_PRIVATE && hint.scope != KAMAK_CACHE_PUBLIC)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    call->cache = hint;
    return KAMAK_OK;
}

kamak_status kamak_call_set_description(kamak_call *call, kamak_str description)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_PROMPT));
    call->description = kamak_json_mut_string(call->b, description);
    return kamak_json_builder_status(call->b);
}

kamak_status kamak_call_add_message(kamak_call *call, kamak_role role,
                                    kamak_json_mut *content_block)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_PROMPT));
    if ((role != KAMAK_ROLE_USER && role != KAMAK_ROLE_ASSISTANT) ||
        (content_block != NULL && kamak_json_mut_type_of(content_block) != KAMAK_JSON_OBJECT)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_json_builder *b = call->b;
    kamak_json_mut *m = kamak_json_mut_object(b);
    KAMAK__TRY(kamak_json_mut_obj_put(b, m, KAMAK_STR("role"),
                                      kamak_json_mut_string(b, role == KAMAK_ROLE_USER
                                                                   ? KAMAK_STR("user")
                                                                   : KAMAK_STR("assistant"))));
    KAMAK__TRY(kamak_json_mut_obj_put(b, m, KAMAK_STR("content"), content_block));
    return kamak_json_mut_arr_push(b, lazy_array(b, &call->messages), m);
}

kamak_status kamak_call_add_message_text(kamak_call *call, kamak_role role, kamak_str text)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_PROMPT));
    return kamak_call_add_message(call, role, text_block(call->b, text));
}

kamak_status kamak_call_add_completion(kamak_call *call, kamak_str value)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_COMPLETION));
    if (call->value_count >= KAMAK__MAX_COMPLETION_VALUES) {
        call->has_more = true;
        return KAMAK_OK;
    }
    KAMAK__TRY(kamak_json_mut_arr_push(call->b, lazy_array(call->b, &call->values),
                                       kamak_json_mut_string(call->b, value)));
    call->value_count++;
    return KAMAK_OK;
}

kamak_status kamak_call_set_completion_total(kamak_call *call, int64_t total, bool has_more)
{
    KAMAK__TRY(need_kind(call, KAMAK_CALL_COMPLETION));
    call->completion_total = total < 0 ? -1 : total;
    call->has_more = call->has_more || has_more;
    return KAMAK_OK;
}

static bool engine_owned_key(kamak_call_kind kind, kamak_str key)
{
    static const char *const common[] = {"resultType", "inputRequests", "requestState"};
    static const char *const tool[] = {"content", "structuredContent", "isError"};
    static const char *const resource[] = {"contents", "ttlMs", "cacheScope"};
    static const char *const prompt[] = {"messages", "description"};
    static const char *const completion[] = {"completion"};
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(common); i++) {
        if (kamak_str_eq(key, kamak_str_from_cstr(common[i]))) {
            return true;
        }
    }
    const char *const *set = NULL;
    size_t n = 0;
    switch (kind) {
    case KAMAK_CALL_TOOL:
        set = tool;
        n = KAMAK__ARRAY_LEN(tool);
        break;
    case KAMAK_CALL_RESOURCE:
        set = resource;
        n = KAMAK__ARRAY_LEN(resource);
        break;
    case KAMAK_CALL_PROMPT:
        set = prompt;
        n = KAMAK__ARRAY_LEN(prompt);
        break;
    case KAMAK_CALL_COMPLETION:
        set = completion;
        n = KAMAK__ARRAY_LEN(completion);
        break;
    default:
        break;
    }
    for (size_t i = 0; i < n; i++) {
        if (kamak_str_eq(key, kamak_str_from_cstr(set[i]))) {
            return true;
        }
    }
    return false;
}

kamak_status kamak_call_set_result_field(kamak_call *call, kamak_str key, kamak_json_mut *value)
{
    if (call == NULL || value == NULL || key.len == 0 || !kamak_utf8_valid(key) ||
        engine_owned_key(call->kind, key)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (kamak_str_eq(key, KAMAK_STR("_meta")) &&
        kamak_json_mut_type_of(value) != KAMAK_JSON_OBJECT) {
        return KAMAK_ERR_TYPE_MISMATCH;
    }
    return kamak_json_mut_obj_put(call->b, result_object(call), key, value);
}

kamak_status kamak_call_fail(kamak_call *call, int64_t code, kamak_str message,
                             kamak_json_mut *data)
{
    if (call == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!kamak_utf8_valid(message)) {
        message = KAMAK_STR("Error");
    }
    kamak__buf_clear(&call->err_msg);
    if (kamak__buf_append(&call->err_msg, message.ptr, message.len) != KAMAK_OK) {
        kamak__buf_clear(&call->err_msg);
        code = KAMAK_RPC_INTERNAL_ERROR;
        (void)kamak__buf_append(&call->err_msg, "Internal error", 14);
    }
    call->has_error = true;
    call->err_code = code;
    call->err_data = data;
    return KAMAK_ERR_PROTOCOL;
}

/* ------------------------------------------------------------------------- */
/* Capabilities and multi round-trip requests                                */
/* ------------------------------------------------------------------------- */

static kamak_json_mut *child_object(kamak_json_builder *b, kamak_json_mut *parent, kamak_str key)
{
    kamak_json_mut *child = kamak_json_mut_obj_get(parent, key);
    if (child == NULL) {
        child = kamak_json_mut_object(b);
        if (kamak_json_mut_obj_put(b, parent, key, child) != KAMAK_OK) {
            return NULL;
        }
    }
    return child;
}

kamak_status kamak__call_record_missing(kamak_call *call, unsigned caps)
{
    kamak_json_builder *b = call->b;
    if (call->missing_caps == NULL) {
        call->missing_caps = kamak_json_mut_object(b);
    }
    kamak_json_mut *m = call->missing_caps;
    if (caps & (KAMAK_CLIENT_CAP_ELICITATION_FORM | KAMAK_CLIENT_CAP_ELICITATION_URL)) {
        kamak_json_mut *e = child_object(b, m, KAMAK_STR("elicitation"));
        if (caps & KAMAK_CLIENT_CAP_ELICITATION_FORM) {
            (void)child_object(b, e, KAMAK_STR("form"));
        }
        if (caps & KAMAK_CLIENT_CAP_ELICITATION_URL) {
            (void)child_object(b, e, KAMAK_STR("url"));
        }
    }
    if (caps & (KAMAK_CLIENT_CAP_SAMPLING | KAMAK_CLIENT_CAP_SAMPLING_TOOLS)) {
        kamak_json_mut *s = child_object(b, m, KAMAK_STR("sampling"));
        if (caps & KAMAK_CLIENT_CAP_SAMPLING_TOOLS) {
            (void)child_object(b, s, KAMAK_STR("tools"));
        }
    }
    if (caps & KAMAK_CLIENT_CAP_ROOTS) {
        (void)child_object(b, m, KAMAK_STR("roots"));
    }
    if (caps & KAMAK_CLIENT_CAP_TASKS) {
        kamak_json_mut *x = child_object(b, m, KAMAK_STR("extensions"));
        (void)child_object(b, x, KAMAK_STR(KAMAK_EXTENSION_TASKS));
    }
    return kamak_json_builder_status(b);
}

kamak_status kamak_call_require(kamak_call *call, unsigned caps)
{
    if (call == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    unsigned missing = caps & ~call->caps_bits;
    if (missing == 0) {
        return KAMAK_OK;
    }
    KAMAK__TRY(kamak__call_record_missing(call, missing));
    return KAMAK_ERR_UNSUPPORTED;
}

const kamak_json *kamak_call_input_response(const kamak_call *call, kamak_str key)
{
    return call != NULL ? kamak_json_obj_get(call->input_responses, key) : NULL;
}

/* Sampling (and its includeContext values other than "none") and roots are deprecated. */
static void report_input_deprecations(kamak_server *srv, unsigned need, kamak_json_mut *params)
{
    if (need == KAMAK_CLIENT_CAP_ROOTS) {
        kamak__server_deprecated(srv, KAMAK_DEPRECATION_ROOTS,
                                 "a handler asked the client for roots/list; pass directories "
                                 "via tool parameters, resource URIs or configuration");
        return;
    }
    if ((need & KAMAK_CLIENT_CAP_SAMPLING) == 0) {
        return;
    }
    kamak__server_deprecated(srv, KAMAK_DEPRECATION_SAMPLING,
                             "a handler asked the client for sampling/createMessage; integrate "
                             "with the LLM provider's API directly");
    kamak_str ctx = {NULL, 0};
    if (kamak_json_mut_get_string(kamak_json_mut_obj_get(params, KAMAK_STR("includeContext")),
                                  &ctx) == KAMAK_OK &&
        !kamak_str_eq(ctx, KAMAK_STR("none"))) {
        kamak__server_deprecated(srv, KAMAK_DEPRECATION_SAMPLING_INCLUDE_CONTEXT,
                                 "a sampling request asked for includeContext \"thisServer\" or "
                                 "\"allServers\"; omit it or use \"none\"");
    }
}

kamak_status kamak_call_request_input(kamak_call *call, kamak_str key, kamak_str method,
                                      kamak_json_mut *params)
{
    if (call == NULL || call->kind == KAMAK_CALL_COMPLETION || key.len == 0 ||
        !kamak_utf8_valid(key)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    unsigned need;
    if (kamak_str_eq(method, KAMAK_STR(KAMAK_METHOD_ELICITATION_CREATE))) {
        kamak_str mode = KAMAK_STR("form");
        const kamak_json_mut *m = kamak_json_mut_obj_get(params, KAMAK_STR("mode"));
        if (m != NULL && kamak_json_mut_get_string(m, &mode) != KAMAK_OK) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
        if (kamak_str_eq(mode, KAMAK_STR("url"))) {
            need = KAMAK_CLIENT_CAP_ELICITATION_URL;
        } else if (kamak_str_eq(mode, KAMAK_STR("form"))) {
            need = KAMAK_CLIENT_CAP_ELICITATION_FORM;
        } else {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
    } else if (kamak_str_eq(method, KAMAK_STR(KAMAK_METHOD_SAMPLING_CREATE_MESSAGE))) {
        need = KAMAK_CLIENT_CAP_SAMPLING;
        if (kamak_json_mut_obj_get(params, KAMAK_STR("tools")) != NULL) {
            need |= KAMAK_CLIENT_CAP_SAMPLING_TOOLS;
        }
    } else if (kamak_str_eq(method, KAMAK_STR(KAMAK_METHOD_ROOTS_LIST))) {
        need = KAMAK_CLIENT_CAP_ROOTS;
    } else {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    bool params_required = need != KAMAK_CLIENT_CAP_ROOTS;
    if ((params == NULL && params_required) ||
        (params != NULL && kamak_json_mut_type_of(params) != KAMAK_JSON_OBJECT)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    report_input_deprecations(call->srv, need, params);
    KAMAK__TRY(kamak_call_require(call, need));
    kamak_json_builder *b = call->b;
    if (call->input_requests == NULL) {
        call->input_requests = kamak_json_mut_object(b);
    }
    if (kamak_json_mut_obj_get(call->input_requests, key) != NULL) {
        return KAMAK_ERR_DUPLICATE_KEY;
    }
    if (call->input_request_count >= call->srv->opts.max_input_requests) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    kamak_json_mut *req = kamak_json_mut_object(b);
    KAMAK__TRY(
        kamak_json_mut_obj_put(b, req, KAMAK_STR("method"), kamak_json_mut_string(b, method)));
    if (params != NULL) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, req, KAMAK_STR("params"), params));
    }
    KAMAK__TRY(kamak_json_mut_obj_put(b, call->input_requests, key, req));
    call->input_request_count++;
    return KAMAK_OK;
}

kamak_status kamak_call_request_elicitation(kamak_call *call, kamak_str key, kamak_str message,
                                            kamak_json_mut *requested_schema)
{
    if (call == NULL || kamak_json_mut_type_of(requested_schema) != KAMAK_JSON_OBJECT) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_json_builder *b = call->b;
    kamak_json_mut *params = kamak_json_mut_object(b);
    KAMAK__TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("mode"),
                                      kamak_json_mut_string(b, KAMAK_STR("form"))));
    KAMAK__TRY(
        kamak_json_mut_obj_put(b, params, KAMAK_STR("message"), kamak_json_mut_string(b, message)));
    KAMAK__TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("requestedSchema"), requested_schema));
    return kamak_call_request_input(call, key, KAMAK_STR(KAMAK_METHOD_ELICITATION_CREATE), params);
}

kamak_status kamak_call_set_state(kamak_call *call, const void *data, size_t len)
{
    if (call == NULL || (data == NULL && len != 0) || call->kind == KAMAK_CALL_COMPLETION) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (call->new_state.max != 0 && len > call->new_state.max) {
        return KAMAK_ERR_LIMIT_EXCEEDED; /* the previous state stays */
    }
    kamak__buf_clear(&call->new_state);
    kamak_status st = kamak__buf_append(&call->new_state, data, len);
    call->has_new_state = st == KAMAK_OK; /* out of memory: the previous state is gone too */
    return st;
}

bool kamak_call_state(const kamak_call *call, const void **data, size_t *len)
{
    if (call == NULL || !call->has_state) {
        return false;
    }
    if (data != NULL) {
        *data = call->state.data;
    }
    if (len != NULL) {
        *len = call->state.len;
    }
    return true;
}

uint32_t kamak_call_round(const kamak_call *call)
{
    return call != NULL ? call->round : 0;
}
