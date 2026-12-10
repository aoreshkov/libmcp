/* SPDX-License-Identifier: Apache-2.0 */
/* Request calls: the handler-facing API and response assembly. */
#include "base64.h"
#include "jsonrpc.h"
#include "server_internal.h"

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                 */
/* ------------------------------------------------------------------------- */

mcp_status mcp__call_new(mcp_server *srv, const mcp_sink *sink, mcp_call **out)
{
    mcp_call *call = mcp__calloc(srv->alloc, 1, sizeof *call);
    if (call == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    call->srv = srv;
    call->sink = *sink;
    mcp__atomic_store(&call->refs, 1);
    call->log_threshold = -1;
    call->completion_total = -1;
    call->cache = srv->opts.list_cache;
    mcp__buf_init(&call->new_state, srv->alloc, srv->opts.max_state_bytes);
    mcp__buf_init(&call->state, srv->alloc, 0);
    mcp__buf_init(&call->err_msg, srv->alloc, 0);
    mcp_status st = mcp_json_builder_create(srv->alloc, &call->b);
    if (st != MCP_OK) {
        mcp__free(srv->alloc, call);
        return st;
    }
    *out = call;
    return MCP_OK;
}

void mcp__call_release(mcp_call *call)
{
    if (call == NULL || mcp__atomic_add(&call->refs, -1) != 0) {
        return;
    }
    const mcp_allocator *alloc = call->srv->alloc;
    mcp_conn *conn = call->conn;
    mcp_json_builder_free(call->b);
    mcp_json_doc_free(call->doc);
    mcp__buf_dispose(&call->new_state);
    mcp__buf_dispose(&call->state);
    mcp__buf_dispose(&call->err_msg);
    mcp_arena_destroy(call->arena);
    mcp__free(alloc, call->principal_buf);
    mcp__catalog_release(alloc, call->catalog);
    mcp__free(alloc, call->pending);
    mcp__free(alloc, call->pending_keys);
    mcp_json_builder_free(call->resp_b);
    mcp_json_doc_free(call->resp_doc);
    mcp_session *session = call->session;
    mcp__task *task = call->task;
    mcp__free(alloc, call);
    mcp__conn_unref(conn);
    mcp__session_unref(session);
    mcp__task_unref(task);
}

mcp_status mcp__call_next_round(mcp_call *c, bool with_responses)
{
    mcp_server *srv = c->srv;
    mcp__buf_clear(&c->state);
    if (c->has_new_state) {
        MCP__TRY(mcp__buf_append(&c->state, c->new_state.data, c->new_state.len));
    }
    c->has_state = c->has_new_state;
    c->has_new_state = false;
    mcp__buf_clear(&c->new_state);

    mcp_json_doc_free(c->resp_doc);
    c->resp_doc = NULL;
    c->input_responses = NULL;
    mcp_status st = MCP_OK;
    if (with_responses) {
        st = mcp__json_freeze(c->resp_b, c->resp_obj, srv->alloc, &c->resp_doc);
        c->input_responses = mcp_json_doc_root(c->resp_doc);
    }
    mcp_json_builder_free(c->resp_b);
    c->resp_b = NULL;
    c->resp_obj = NULL;
    MCP__TRY(st);

    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(srv->alloc, &b));
    mcp_json_builder_free(c->b);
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
    return MCP_OK;
}

void mcp__send_and_free(const mcp_sink *sink, mcp_json_builder *b, mcp_json_mut *msg,
                        unsigned flags, const mcp_allocator *alloc)
{
    char *text = NULL;
    size_t len = 0;
    if (msg != NULL && mcp_json_mut_write(b, msg, alloc, &text, &len) == MCP_OK) {
        (void)sink->send(sink->ctx, (mcp_str){text, len}, flags);
        mcp_free(alloc, text);
    }
}

static bool call_live(const mcp_call *call)
{
    return mcp__atomic_load(&call->finished) == 0 && mcp__atomic_load(&call->cancelled) == 0;
}

/* ------------------------------------------------------------------------- */
/* Response assembly                                                         */
/* ------------------------------------------------------------------------- */

mcp_json_mut *mcp__result_meta(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *meta)
{
    if (srv->opts.omit_server_info) {
        return meta;
    }
    if (meta == NULL) {
        meta = mcp_json_mut_object(b);
    }
    if (mcp_json_mut_obj_put(b, meta, MCP_STR(MCP_META_SERVER_INFO),
                             mcp_json_mut_copy(b, mcp_json_doc_root(srv->server_info))) != MCP_OK) {
        return NULL;
    }
    return meta;
}

static mcp_status put_cache(mcp_json_builder *b, mcp_json_mut *obj, mcp_cache_hint h)
{
    MCP__TRY(mcp_json_mut_obj_put(b, obj, MCP_STR("ttlMs"), mcp_json_mut_int64(b, h.ttl_ms)));
    return mcp_json_mut_obj_put(b, obj, MCP_STR("cacheScope"),
                                mcp_json_mut_string(b, h.scope == MCP_CACHE_PUBLIC
                                                           ? MCP_STR("public")
                                                           : MCP_STR("private")));
}

static mcp_json_mut *result_object(mcp_call *call)
{
    if (call->result == NULL) {
        call->result = mcp_json_mut_object(call->b);
    }
    return call->result;
}

static mcp_json_mut *text_block(mcp_json_builder *b, mcp_str text)
{
    mcp_json_mut *block = mcp_json_mut_object(b);
    if (mcp_json_mut_obj_put(b, block, MCP_STR("type"), mcp_json_mut_string(b, MCP_STR("text"))) !=
            MCP_OK ||
        mcp_json_mut_obj_put(b, block, MCP_STR("text"), mcp_json_mut_string(b, text)) != MCP_OK) {
        return NULL;
    }
    return block;
}

static mcp_json_mut *lazy_array(mcp_json_builder *b, mcp_json_mut **slot)
{
    if (*slot == NULL) {
        *slot = mcp_json_mut_array(b);
    }
    return *slot;
}

static mcp_status finish_meta(mcp_call *call, mcp_json_mut *res)
{
    if (call->legacy || call->task != NULL) {
        /* serverInfo travels in the initialize result, or in the tasks/get answer around it */
        return MCP_OK;
    }
    mcp_json_builder *b = call->b;
    mcp_json_mut *meta = mcp_json_mut_obj_get(res, MCP_STR("_meta"));
    if (meta != NULL && mcp_json_mut_type_of(meta) != MCP_JSON_OBJECT) {
        return MCP_ERR_TYPE_MISMATCH;
    }
    meta = mcp__result_meta(call->srv, b, meta);
    if (meta == NULL) {
        return call->srv->opts.omit_server_info ? MCP_OK : mcp_json_builder_status(b);
    }
    return mcp_json_mut_obj_put(b, res, MCP_STR("_meta"), meta);
}

/* Builds the success result for the call's kind. */
static mcp_status build_complete(mcp_call *call, mcp_json_mut **out)
{
    mcp_json_builder *b = call->b;
    mcp_json_mut *res = result_object(call);
    switch (call->kind) {
    case MCP_CALL_TOOL:
        if (call->entry->has_output_schema && !call->is_error && call->structured == NULL) {
            return MCP_ERR_PROTOCOL; /* reported as an internal error */
        }
        if (call->structured != NULL && call->content == NULL) {
            char *text = NULL;
            size_t len = 0;
            MCP__TRY(mcp_json_mut_write(b, call->structured, call->srv->alloc, &text, &len));
            mcp_status st = mcp_json_mut_arr_push(b, lazy_array(b, &call->content),
                                                  text_block(b, (mcp_str){text, len}));
            mcp_free(call->srv->alloc, text);
            MCP__TRY(st);
        }
        MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("content"), lazy_array(b, &call->content)));
        if (call->structured != NULL) {
            MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("structuredContent"), call->structured));
        }
        if (call->is_error) {
            MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("isError"), mcp_json_mut_bool(b, true)));
        }
        break;
    case MCP_CALL_RESOURCE:
        MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("contents"), lazy_array(b, &call->contents)));
        if (!call->legacy) {
            MCP__TRY(put_cache(b, res, call->cache));
        }
        break;
    case MCP_CALL_PROMPT:
        if (call->description != NULL) {
            MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("description"), call->description));
        }
        MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("messages"), lazy_array(b, &call->messages)));
        break;
    case MCP_CALL_COMPLETION: {
        mcp_json_mut *c = mcp_json_mut_object(b);
        MCP__TRY(mcp_json_mut_obj_put(b, c, MCP_STR("values"), lazy_array(b, &call->values)));
        if (call->completion_total >= 0) {
            MCP__TRY(mcp_json_mut_obj_put(b, c, MCP_STR("total"),
                                          mcp_json_mut_int64(b, call->completion_total)));
        }
        if (call->has_more) {
            MCP__TRY(mcp_json_mut_obj_put(b, c, MCP_STR("hasMore"), mcp_json_mut_bool(b, true)));
        }
        MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("completion"), c));
        break;
    }
    default:
        return MCP_ERR_INTERNAL;
    }
    if (!call->legacy) {
        MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("resultType"),
                                      mcp_json_mut_string(b, MCP_STR(MCP_RESULT_TYPE_COMPLETE))));
    }
    MCP__TRY(finish_meta(call, res));
    *out = res;
    return MCP_OK;
}

static mcp_status build_input_required(mcp_call *call, mcp_json_mut **out)
{
    if (call->kind == MCP_CALL_COMPLETION ||
        (call->input_request_count == 0 && !call->has_new_state)) {
        return MCP_ERR_PROTOCOL; /* misuse: reported as an internal error */
    }
    mcp_json_builder *b = call->b;
    mcp_json_mut *res = mcp_json_mut_object(b);
    MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("resultType"),
                                  mcp_json_mut_string(b, MCP_STR(MCP_RESULT_TYPE_INPUT_REQUIRED))));
    if (call->input_request_count != 0) {
        MCP__TRY(mcp_json_mut_obj_put(b, res, MCP_STR("inputRequests"), call->input_requests));
    }
    mcp_str sealed;
    char *owned = NULL;
    MCP__TRY(mcp__state_seal(call, &sealed, &owned));
    mcp_status st =
        mcp_json_mut_obj_put(b, res, MCP_STR("requestState"), mcp_json_mut_string(b, sealed));
    mcp_free(call->srv->alloc, owned);
    MCP__TRY(st);
    MCP__TRY(finish_meta(call, res));
    *out = res;
    return MCP_OK;
}

/* {"requiredCapabilities": missing} */
static mcp_json_mut *missing_data(mcp_call *call)
{
    mcp_json_mut *data = mcp_json_mut_object(call->b);
    if (mcp_json_mut_obj_put(call->b, data, MCP_STR("requiredCapabilities"), call->missing_caps) !=
        MCP_OK) {
        return NULL;
    }
    return data;
}

static mcp_json_mut *build_response(mcp_call *call, mcp_status status, unsigned *flags)
{
    mcp_json_builder *b = call->b;
    mcp_json_mut *res = NULL;
    mcp_status st = MCP_OK;
    if (call->has_error) {
        if (!call->legacy) { /* legacy errors travel as HTTP 200 */
            *flags |= mcp__error_flags(call->err_code);
        }
        return mcp__rpc_error(b, call->id, call->err_code,
                              (mcp_str){call->err_msg.data, call->err_msg.len}, call->err_data);
    }
    if (call->missing_caps != NULL) {
        mcp_json_mut *data = missing_data(call);
        if (data == NULL) {
            return NULL;
        }
        /* -32021 is a 2026-07-28 code; legacy errors are -32602 and travel as HTTP 200. */
        int64_t code = MCP_RPC_INVALID_PARAMS;
        if (!call->legacy) {
            *flags |= MCP_SINK_REJECTED;
            code = MCP_RPC_MISSING_CLIENT_CAPABILITY;
        }
        return mcp__rpc_error(b, call->id, code, MCP_STR("Missing required client capability"),
                              data);
    }
    if (status == MCP_OK) {
        st = build_complete(call, &res);
    } else if (status == MCP_INPUT_REQUIRED && !call->legacy) {
        st = build_input_required(call, &res);
    } else {
        st = MCP_ERR_INTERNAL;
    }
    if (st != MCP_OK) {
        return NULL;
    }
    return mcp__rpc_result(b, call->id, res);
}

mcp_status mcp__call_outcome(mcp_call *call, mcp_status status, char **text, size_t *len,
                             bool *failed)
{
    mcp_json_builder *b = call->b;
    mcp_json_mut *obj = NULL;
    *failed = true;
    if (call->has_error || call->missing_caps != NULL) {
        int64_t code = call->err_code;
        mcp_str message = {call->err_msg.data, call->err_msg.len};
        mcp_json_mut *data = call->err_data;
        if (!call->has_error) {
            code = MCP_RPC_MISSING_CLIENT_CAPABILITY;
            message = MCP_STR("Missing required client capability");
            data = missing_data(call);
        }
        obj = mcp_json_mut_object(b);
        MCP__TRY(mcp_json_mut_obj_put(b, obj, MCP_STR("code"), mcp_json_mut_int64(b, code)));
        MCP__TRY(mcp_json_mut_obj_put(b, obj, MCP_STR("message"), mcp_json_mut_string(b, message)));
        if (data != NULL) {
            MCP__TRY(mcp_json_mut_obj_put(b, obj, MCP_STR("data"), data));
        }
    } else if (status == MCP_OK) {
        MCP__TRY(build_complete(call, &obj));
        *failed = false;
    } else {
        return MCP_ERR_INTERNAL; /* the caller reports an internal error */
    }
    MCP__TRY(mcp_json_builder_status(b));
    return mcp_json_mut_write(b, obj, call->srv->alloc, text, len);
}

void mcp__call_finish(mcp_call *call, mcp_status status)
{
    if (mcp__atomic_exchange(&call->finished, 1) != 0) {
        MCP__ASSERT(0 && "mcp_call finished twice");
        return;
    }
    const mcp_allocator *alloc = call->srv->alloc;
    if (mcp__atomic_load(&call->cancelled) == 0) {
        unsigned flags = MCP_SINK_FINAL;
        mcp_json_mut *msg = build_response(call, status, &flags);
        if (msg == NULL || mcp_json_builder_status(call->b) != MCP_OK) {
            /* Assembly failed (out of memory, or invalid values from the handler):
               answer with a fresh builder so the client is never left waiting. */
            mcp_json_builder *fb = NULL;
            if (mcp_json_builder_create(alloc, &fb) == MCP_OK) {
                mcp__send_and_free(&call->sink, fb,
                                   mcp__rpc_error(fb, call->id, MCP_RPC_INTERNAL_ERROR,
                                                  MCP_STR("Internal error"), NULL),
                                   MCP_SINK_FINAL, alloc);
                mcp_json_builder_free(fb);
            }
        } else {
            mcp__send_and_free(&call->sink, call->b, msg, flags, alloc);
        }
    }
    if (call->conn != NULL) {
        mcp__conn_remove(call->conn, call);
    }
    mcp__session_remove_call(call);
    if (call->sink.done != NULL) {
        call->sink.done(call->sink.ctx);
    }
    mcp__atomic_store(&call->answered, 1);
}

void mcp_call_complete(mcp_call *call, mcp_status status)
{
    if (call == NULL) {
        return;
    }
    mcp__call_settle(call, status == MCP_PENDING ? MCP_ERR_INTERNAL : status);
}

/* ------------------------------------------------------------------------- */
/* Reading the request                                                       */
/* ------------------------------------------------------------------------- */

mcp_call_kind mcp_call_get_kind(const mcp_call *call)
{
    return call != NULL ? call->kind : MCP_CALL_NONE;
}

mcp_str mcp_call_name(const mcp_call *call)
{
    return call != NULL ? call->name : (mcp_str){NULL, 0};
}

const mcp_json *mcp_call_arguments(const mcp_call *call)
{
    return call != NULL ? call->arguments : NULL;
}

const mcp_json *mcp_call_params(const mcp_call *call)
{
    return call != NULL ? call->params : NULL;
}

mcp_str mcp_call_protocol_version(const mcp_call *call)
{
    return call != NULL ? call->version : (mcp_str){NULL, 0};
}

const mcp_json *mcp_call_client_capabilities(const mcp_call *call)
{
    return call != NULL ? call->caps : NULL;
}

const mcp_json *mcp_call_client_info(const mcp_call *call)
{
    return call != NULL ? call->client_info : NULL;
}

const mcp_json *mcp_call_meta(const mcp_call *call)
{
    const mcp_json *meta = call != NULL ? mcp_json_obj_get(call->params, MCP_STR("_meta")) : NULL;
    return mcp_json_type_of(meta) == MCP_JSON_OBJECT ? meta : NULL;
}

/* meta[key] if it is a string, else empty. */
static mcp_str meta_string(const mcp_json *meta, const char *key)
{
    mcp_str v = {NULL, 0};
    if (mcp_json_get_string(mcp_json_obj_get(meta, mcp_str_from_cstr(key)), &v) != MCP_OK) {
        return (mcp_str){NULL, 0};
    }
    return v;
}

bool mcp_call_trace_context(const mcp_call *call, mcp_trace_context *out)
{
    if (out == NULL) {
        return false;
    }
    *out = (mcp_trace_context){{NULL, 0}, {NULL, 0}, {NULL, 0}};
    const mcp_json *meta = mcp_call_meta(call);
    if (meta == NULL) {
        return false;
    }
    /* Each part on its own, so a bad baggage does not drop a good traceparent. */
    mcp_trace_context t = {meta_string(meta, MCP_META_TRACEPARENT), {NULL, 0}, {NULL, 0}};
    if (t.traceparent.len != 0 && mcp_trace_context_valid(&t)) {
        out->traceparent = t.traceparent;
        t.tracestate = meta_string(meta, MCP_META_TRACESTATE);
        if (t.tracestate.len != 0 && mcp_trace_context_valid(&t)) {
            out->tracestate = t.tracestate;
        }
    }
    mcp_trace_context bag = {{NULL, 0}, {NULL, 0}, meta_string(meta, MCP_META_BAGGAGE)};
    if (bag.baggage.len != 0 && mcp_trace_context_valid(&bag)) {
        out->baggage = bag.baggage;
    }
    return out->traceparent.len != 0;
}

bool mcp_call_client_has(const mcp_call *call, unsigned caps)
{
    return call != NULL && (call->caps_bits & caps) == caps;
}

mcp_str mcp_call_principal(const mcp_call *call)
{
    return call != NULL ? call->principal : (mcp_str){NULL, 0};
}

mcp_str mcp_call_scopes(const mcp_call *call)
{
    return call != NULL ? call->scopes : (mcp_str){NULL, 0};
}

bool mcp_call_has_scope(const mcp_call *call, mcp_str scope)
{
    if (call == NULL || scope.len == 0) {
        return false;
    }
    mcp_str rest = call->scopes;
    while (rest.len != 0) {
        size_t i = 0;
        while (i < rest.len && rest.ptr[i] != ' ') {
            i++;
        }
        if (mcp_str_eq((mcp_str){rest.ptr, i}, scope)) {
            return true;
        }
        rest =
            (mcp_str){rest.ptr + (i < rest.len ? i + 1 : i), rest.len - (i < rest.len ? i + 1 : i)};
    }
    return false;
}

mcp_status mcp_call_uri_var(mcp_call *call, mcp_str name, mcp_str *out)
{
    if (call == NULL || out == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < call->var_count; i++) {
        const mcp__uri_var *v = &call->vars[i];
        if (!mcp_str_eq(v->name, name)) {
            continue;
        }
        if (!v->defined) {
            return MCP_ERR_NOT_FOUND;
        }
        if (call->arena == NULL) {
            MCP__TRY(mcp_arena_create(call->srv->alloc, 512, 0, &call->arena));
        }
        char *buf = mcp_arena_alloc(call->arena, v->value.len + 1, 1);
        if (buf == NULL) {
            return MCP_ERR_NO_MEMORY;
        }
        size_t len = 0;
        MCP__TRY(mcp__pct_decode(v->value, buf, &len));
        buf[len] = '\0';
        mcp_str decoded = {buf, len};
        if (memchr(buf, '\0', len) != NULL || !mcp_utf8_valid(decoded)) {
            return MCP_ERR_INVALID_UTF8;
        }
        *out = decoded;
        return MCP_OK;
    }
    return MCP_ERR_NOT_FOUND;
}

bool mcp_call_completion_is_prompt(const mcp_call *call)
{
    return call != NULL && call->ref_is_prompt;
}

void mcp_call_completion_argument(const mcp_call *call, mcp_str *name, mcp_str *value)
{
    if (name != NULL) {
        *name = call != NULL ? call->arg_name : (mcp_str){NULL, 0};
    }
    if (value != NULL) {
        *value = call != NULL ? call->arg_value : (mcp_str){NULL, 0};
    }
}

bool mcp_call_is_cancelled(const mcp_call *call)
{
    return call != NULL && mcp__atomic_load(&call->cancelled) != 0;
}

mcp_json_builder *mcp_call_builder(mcp_call *call)
{
    return call != NULL ? call->b : NULL;
}

/* ------------------------------------------------------------------------- */
/* Notifications                                                             */
/* ------------------------------------------------------------------------- */

mcp_status mcp_call_progress(mcp_call *call, double progress, double total, mcp_str message)
{
    if (call == NULL || progress != progress || total != total || !mcp_utf8_valid(message)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (call->any_progress && !(progress > call->last_progress)) {
        return MCP_ERR_INVALID_ARGUMENT; /* progress MUST increase */
    }
    if (call->progress_token == NULL || !call_live(call)) {
        return MCP_OK;
    }
    call->any_progress = true;
    call->last_progress = progress;
    mcp_json_builder *b = call->b;
    mcp_json_mut *params = mcp_json_mut_object(b);
    MCP__TRY(mcp_json_mut_obj_put(b, params, MCP_STR("progressToken"),
                                  mcp_json_mut_copy(b, call->progress_token)));
    MCP__TRY(
        mcp_json_mut_obj_put(b, params, MCP_STR("progress"), mcp_json_mut_double(b, progress)));
    if (total >= 0) {
        MCP__TRY(mcp_json_mut_obj_put(b, params, MCP_STR("total"), mcp_json_mut_double(b, total)));
    }
    if (message.len != 0) {
        MCP__TRY(
            mcp_json_mut_obj_put(b, params, MCP_STR("message"), mcp_json_mut_string(b, message)));
    }
    mcp_json_mut *msg = mcp__rpc_notification(b, MCP_STR(MCP_NOTIFICATION_PROGRESS), params);
    MCP__TRY(mcp_json_builder_status(b));
    mcp__send_and_free(&call->sink, b, msg, 0, call->srv->alloc);
    return MCP_OK;
}

bool mcp_call_log_enabled(const mcp_call *call, mcp_log_level level)
{
    return call != NULL && call->srv->opts.logging && call->log_threshold >= 0 &&
           (int)level >= call->log_threshold && (int)level <= MCP_LOG_EMERGENCY;
}

mcp_status mcp_call_log(mcp_call *call, mcp_log_level level, mcp_str logger, mcp_json_mut *data)
{
    if (call == NULL || data == NULL || mcp_log_level_name(level) == NULL ||
        !mcp_utf8_valid(logger)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (!mcp_call_log_enabled(call, level) || !call_live(call)) {
        return MCP_OK;
    }
    mcp_json_builder *b = call->b;
    mcp_json_mut *params = mcp_json_mut_object(b);
    MCP__TRY(
        mcp_json_mut_obj_put(b, params, MCP_STR("level"),
                             mcp_json_mut_string(b, mcp_str_from_cstr(mcp_log_level_name(level)))));
    if (logger.len != 0) {
        MCP__TRY(
            mcp_json_mut_obj_put(b, params, MCP_STR("logger"), mcp_json_mut_string(b, logger)));
    }
    MCP__TRY(mcp_json_mut_obj_put(b, params, MCP_STR("data"), data));
    mcp_json_mut *msg = mcp__rpc_notification(b, MCP_STR(MCP_NOTIFICATION_MESSAGE), params);
    MCP__TRY(mcp_json_builder_status(b));
    mcp__send_and_free(&call->sink, b, msg, 0, call->srv->alloc);
    return MCP_OK;
}

mcp_status mcp_call_log_text(mcp_call *call, mcp_log_level level, mcp_str logger, mcp_str text)
{
    if (call == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (!mcp_call_log_enabled(call, level)) {
        return MCP_OK;
    }
    return mcp_call_log(call, level, logger, mcp_json_mut_string(call->b, text));
}

/* ------------------------------------------------------------------------- */
/* Building the result                                                       */
/* ------------------------------------------------------------------------- */

static mcp_status need_kind(const mcp_call *call, mcp_call_kind kind)
{
    return (call != NULL && call->kind == kind) ? MCP_OK : MCP_ERR_INVALID_ARGUMENT;
}

mcp_status mcp_call_add_content(mcp_call *call, mcp_json_mut *block)
{
    MCP__TRY(need_kind(call, MCP_CALL_TOOL));
    if (mcp_json_mut_type_of(block) != MCP_JSON_OBJECT) {
        return block == NULL ? mcp_json_builder_status(call->b) : MCP_ERR_TYPE_MISMATCH;
    }
    return mcp_json_mut_arr_push(call->b, lazy_array(call->b, &call->content), block);
}

mcp_status mcp_call_add_text(mcp_call *call, mcp_str text)
{
    MCP__TRY(need_kind(call, MCP_CALL_TOOL));
    return mcp_call_add_content(call, text_block(call->b, text));
}

mcp_status mcp_call_set_structured(mcp_call *call, mcp_json_mut *value)
{
    MCP__TRY(need_kind(call, MCP_CALL_TOOL));
    if (value == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    call->structured = value;
    return mcp_json_builder_status(call->b);
}

mcp_status mcp_call_set_tool_error(mcp_call *call, bool is_error)
{
    MCP__TRY(need_kind(call, MCP_CALL_TOOL));
    call->is_error = is_error;
    return MCP_OK;
}

static mcp_status resource_contents(mcp_call *call, mcp_str uri, mcp_str mime_type,
                                    const char *field, mcp_json_mut *value)
{
    mcp_json_builder *b = call->b;
    if (uri.len == 0 || !mcp_utf8_valid(uri) || !mcp_utf8_valid(mime_type)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_json_mut *c = mcp_json_mut_object(b);
    MCP__TRY(mcp_json_mut_obj_put(b, c, MCP_STR("uri"), mcp_json_mut_string(b, uri)));
    if (mime_type.len != 0) {
        MCP__TRY(
            mcp_json_mut_obj_put(b, c, MCP_STR("mimeType"), mcp_json_mut_string(b, mime_type)));
    }
    MCP__TRY(mcp_json_mut_obj_put(b, c, mcp_str_from_cstr(field), value));
    return mcp_json_mut_arr_push(b, lazy_array(b, &call->contents), c);
}

mcp_status mcp_call_add_resource_text(mcp_call *call, mcp_str uri, mcp_str mime_type, mcp_str text)
{
    MCP__TRY(need_kind(call, MCP_CALL_RESOURCE));
    return resource_contents(call, uri, mime_type, "text", mcp_json_mut_string(call->b, text));
}

mcp_status mcp_call_add_resource_blob(mcp_call *call, mcp_str uri, mcp_str mime_type,
                                      const void *data, size_t len)
{
    MCP__TRY(need_kind(call, MCP_CALL_RESOURCE));
    if (data == NULL && len != 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    size_t cap = mcp__base64_encoded_len(len, MCP__B64_STD);
    if (cap == SIZE_MAX) {
        return MCP_ERR_LIMIT_EXCEEDED;
    }
    char *text = mcp__malloc(call->srv->alloc, cap + 1);
    if (text == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    size_t n = 0;
    mcp_status st = mcp__base64_encode(data, len, MCP__B64_STD, text, cap + 1, &n);
    if (st == MCP_OK) {
        st = resource_contents(call, uri, mime_type, "blob",
                               mcp_json_mut_string(call->b, (mcp_str){text, n}));
    }
    mcp__free(call->srv->alloc, text);
    return st;
}

mcp_status mcp_call_set_cache(mcp_call *call, mcp_cache_hint hint)
{
    MCP__TRY(need_kind(call, MCP_CALL_RESOURCE));
    if (hint.ttl_ms < 0 || (hint.scope != MCP_CACHE_PRIVATE && hint.scope != MCP_CACHE_PUBLIC)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    call->cache = hint;
    return MCP_OK;
}

mcp_status mcp_call_set_description(mcp_call *call, mcp_str description)
{
    MCP__TRY(need_kind(call, MCP_CALL_PROMPT));
    call->description = mcp_json_mut_string(call->b, description);
    return mcp_json_builder_status(call->b);
}

mcp_status mcp_call_add_message(mcp_call *call, mcp_role role, mcp_json_mut *content_block)
{
    MCP__TRY(need_kind(call, MCP_CALL_PROMPT));
    if ((role != MCP_ROLE_USER && role != MCP_ROLE_ASSISTANT) ||
        (content_block != NULL && mcp_json_mut_type_of(content_block) != MCP_JSON_OBJECT)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_json_builder *b = call->b;
    mcp_json_mut *m = mcp_json_mut_object(b);
    MCP__TRY(mcp_json_mut_obj_put(
        b, m, MCP_STR("role"),
        mcp_json_mut_string(b, role == MCP_ROLE_USER ? MCP_STR("user") : MCP_STR("assistant"))));
    MCP__TRY(mcp_json_mut_obj_put(b, m, MCP_STR("content"), content_block));
    return mcp_json_mut_arr_push(b, lazy_array(b, &call->messages), m);
}

mcp_status mcp_call_add_message_text(mcp_call *call, mcp_role role, mcp_str text)
{
    MCP__TRY(need_kind(call, MCP_CALL_PROMPT));
    return mcp_call_add_message(call, role, text_block(call->b, text));
}

mcp_status mcp_call_add_completion(mcp_call *call, mcp_str value)
{
    MCP__TRY(need_kind(call, MCP_CALL_COMPLETION));
    if (call->value_count >= MCP__MAX_COMPLETION_VALUES) {
        call->has_more = true;
        return MCP_OK;
    }
    MCP__TRY(mcp_json_mut_arr_push(call->b, lazy_array(call->b, &call->values),
                                   mcp_json_mut_string(call->b, value)));
    call->value_count++;
    return MCP_OK;
}

mcp_status mcp_call_set_completion_total(mcp_call *call, int64_t total, bool has_more)
{
    MCP__TRY(need_kind(call, MCP_CALL_COMPLETION));
    call->completion_total = total < 0 ? -1 : total;
    call->has_more = call->has_more || has_more;
    return MCP_OK;
}

static bool engine_owned_key(mcp_call_kind kind, mcp_str key)
{
    static const char *const common[] = {"resultType", "inputRequests", "requestState"};
    static const char *const tool[] = {"content", "structuredContent", "isError"};
    static const char *const resource[] = {"contents", "ttlMs", "cacheScope"};
    static const char *const prompt[] = {"messages", "description"};
    static const char *const completion[] = {"completion"};
    for (size_t i = 0; i < MCP__ARRAY_LEN(common); i++) {
        if (mcp_str_eq(key, mcp_str_from_cstr(common[i]))) {
            return true;
        }
    }
    const char *const *set = NULL;
    size_t n = 0;
    switch (kind) {
    case MCP_CALL_TOOL:
        set = tool;
        n = MCP__ARRAY_LEN(tool);
        break;
    case MCP_CALL_RESOURCE:
        set = resource;
        n = MCP__ARRAY_LEN(resource);
        break;
    case MCP_CALL_PROMPT:
        set = prompt;
        n = MCP__ARRAY_LEN(prompt);
        break;
    case MCP_CALL_COMPLETION:
        set = completion;
        n = MCP__ARRAY_LEN(completion);
        break;
    default:
        break;
    }
    for (size_t i = 0; i < n; i++) {
        if (mcp_str_eq(key, mcp_str_from_cstr(set[i]))) {
            return true;
        }
    }
    return false;
}

mcp_status mcp_call_set_result_field(mcp_call *call, mcp_str key, mcp_json_mut *value)
{
    if (call == NULL || value == NULL || key.len == 0 || !mcp_utf8_valid(key) ||
        engine_owned_key(call->kind, key)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (mcp_str_eq(key, MCP_STR("_meta")) && mcp_json_mut_type_of(value) != MCP_JSON_OBJECT) {
        return MCP_ERR_TYPE_MISMATCH;
    }
    return mcp_json_mut_obj_put(call->b, result_object(call), key, value);
}

mcp_status mcp_call_fail(mcp_call *call, int64_t code, mcp_str message, mcp_json_mut *data)
{
    if (call == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (!mcp_utf8_valid(message)) {
        message = MCP_STR("Error");
    }
    mcp__buf_clear(&call->err_msg);
    if (mcp__buf_append(&call->err_msg, message.ptr, message.len) != MCP_OK) {
        mcp__buf_clear(&call->err_msg);
        code = MCP_RPC_INTERNAL_ERROR;
        (void)mcp__buf_append(&call->err_msg, "Internal error", 14);
    }
    call->has_error = true;
    call->err_code = code;
    call->err_data = data;
    return MCP_ERR_PROTOCOL;
}

/* ------------------------------------------------------------------------- */
/* Capabilities and multi round-trip requests                                */
/* ------------------------------------------------------------------------- */

static mcp_json_mut *child_object(mcp_json_builder *b, mcp_json_mut *parent, mcp_str key)
{
    mcp_json_mut *child = mcp_json_mut_obj_get(parent, key);
    if (child == NULL) {
        child = mcp_json_mut_object(b);
        if (mcp_json_mut_obj_put(b, parent, key, child) != MCP_OK) {
            return NULL;
        }
    }
    return child;
}

mcp_status mcp__call_record_missing(mcp_call *call, unsigned caps)
{
    mcp_json_builder *b = call->b;
    if (call->missing_caps == NULL) {
        call->missing_caps = mcp_json_mut_object(b);
    }
    mcp_json_mut *m = call->missing_caps;
    if (caps & (MCP_CLIENT_CAP_ELICITATION_FORM | MCP_CLIENT_CAP_ELICITATION_URL)) {
        mcp_json_mut *e = child_object(b, m, MCP_STR("elicitation"));
        if (caps & MCP_CLIENT_CAP_ELICITATION_FORM) {
            (void)child_object(b, e, MCP_STR("form"));
        }
        if (caps & MCP_CLIENT_CAP_ELICITATION_URL) {
            (void)child_object(b, e, MCP_STR("url"));
        }
    }
    if (caps & (MCP_CLIENT_CAP_SAMPLING | MCP_CLIENT_CAP_SAMPLING_TOOLS)) {
        mcp_json_mut *s = child_object(b, m, MCP_STR("sampling"));
        if (caps & MCP_CLIENT_CAP_SAMPLING_TOOLS) {
            (void)child_object(b, s, MCP_STR("tools"));
        }
    }
    if (caps & MCP_CLIENT_CAP_ROOTS) {
        (void)child_object(b, m, MCP_STR("roots"));
    }
    if (caps & MCP_CLIENT_CAP_TASKS) {
        mcp_json_mut *x = child_object(b, m, MCP_STR("extensions"));
        (void)child_object(b, x, MCP_STR(MCP_EXTENSION_TASKS));
    }
    return mcp_json_builder_status(b);
}

mcp_status mcp_call_require(mcp_call *call, unsigned caps)
{
    if (call == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    unsigned missing = caps & ~call->caps_bits;
    if (missing == 0) {
        return MCP_OK;
    }
    MCP__TRY(mcp__call_record_missing(call, missing));
    return MCP_ERR_UNSUPPORTED;
}

const mcp_json *mcp_call_input_response(const mcp_call *call, mcp_str key)
{
    return call != NULL ? mcp_json_obj_get(call->input_responses, key) : NULL;
}

/* Sampling (and its includeContext values other than "none") and roots are deprecated. */
static void report_input_deprecations(mcp_server *srv, unsigned need, mcp_json_mut *params)
{
    if (need == MCP_CLIENT_CAP_ROOTS) {
        mcp__server_deprecated(srv, MCP_DEPRECATION_ROOTS,
                               "a handler asked the client for roots/list; pass directories "
                               "via tool parameters, resource URIs or configuration");
        return;
    }
    if ((need & MCP_CLIENT_CAP_SAMPLING) == 0) {
        return;
    }
    mcp__server_deprecated(srv, MCP_DEPRECATION_SAMPLING,
                           "a handler asked the client for sampling/createMessage; integrate "
                           "with the LLM provider's API directly");
    mcp_str ctx = {NULL, 0};
    if (mcp_json_mut_get_string(mcp_json_mut_obj_get(params, MCP_STR("includeContext")), &ctx) ==
            MCP_OK &&
        !mcp_str_eq(ctx, MCP_STR("none"))) {
        mcp__server_deprecated(srv, MCP_DEPRECATION_SAMPLING_INCLUDE_CONTEXT,
                               "a sampling request asked for includeContext \"thisServer\" or "
                               "\"allServers\"; omit it or use \"none\"");
    }
}

mcp_status mcp_call_request_input(mcp_call *call, mcp_str key, mcp_str method, mcp_json_mut *params)
{
    if (call == NULL || call->kind == MCP_CALL_COMPLETION || key.len == 0 || !mcp_utf8_valid(key)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    unsigned need;
    if (mcp_str_eq(method, MCP_STR(MCP_METHOD_ELICITATION_CREATE))) {
        mcp_str mode = MCP_STR("form");
        const mcp_json_mut *m = mcp_json_mut_obj_get(params, MCP_STR("mode"));
        if (m != NULL && mcp_json_mut_get_string(m, &mode) != MCP_OK) {
            return MCP_ERR_INVALID_ARGUMENT;
        }
        if (mcp_str_eq(mode, MCP_STR("url"))) {
            need = MCP_CLIENT_CAP_ELICITATION_URL;
        } else if (mcp_str_eq(mode, MCP_STR("form"))) {
            need = MCP_CLIENT_CAP_ELICITATION_FORM;
        } else {
            return MCP_ERR_INVALID_ARGUMENT;
        }
    } else if (mcp_str_eq(method, MCP_STR(MCP_METHOD_SAMPLING_CREATE_MESSAGE))) {
        need = MCP_CLIENT_CAP_SAMPLING;
        if (mcp_json_mut_obj_get(params, MCP_STR("tools")) != NULL) {
            need |= MCP_CLIENT_CAP_SAMPLING_TOOLS;
        }
    } else if (mcp_str_eq(method, MCP_STR(MCP_METHOD_ROOTS_LIST))) {
        need = MCP_CLIENT_CAP_ROOTS;
    } else {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    bool params_required = need != MCP_CLIENT_CAP_ROOTS;
    if ((params == NULL && params_required) ||
        (params != NULL && mcp_json_mut_type_of(params) != MCP_JSON_OBJECT)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    report_input_deprecations(call->srv, need, params);
    MCP__TRY(mcp_call_require(call, need));
    mcp_json_builder *b = call->b;
    if (call->input_requests == NULL) {
        call->input_requests = mcp_json_mut_object(b);
    }
    if (mcp_json_mut_obj_get(call->input_requests, key) != NULL) {
        return MCP_ERR_DUPLICATE_KEY;
    }
    if (call->input_request_count >= call->srv->opts.max_input_requests) {
        return MCP_ERR_LIMIT_EXCEEDED;
    }
    mcp_json_mut *req = mcp_json_mut_object(b);
    MCP__TRY(mcp_json_mut_obj_put(b, req, MCP_STR("method"), mcp_json_mut_string(b, method)));
    if (params != NULL) {
        MCP__TRY(mcp_json_mut_obj_put(b, req, MCP_STR("params"), params));
    }
    MCP__TRY(mcp_json_mut_obj_put(b, call->input_requests, key, req));
    call->input_request_count++;
    return MCP_OK;
}

mcp_status mcp_call_request_elicitation(mcp_call *call, mcp_str key, mcp_str message,
                                        mcp_json_mut *requested_schema)
{
    if (call == NULL || mcp_json_mut_type_of(requested_schema) != MCP_JSON_OBJECT) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_json_builder *b = call->b;
    mcp_json_mut *params = mcp_json_mut_object(b);
    MCP__TRY(
        mcp_json_mut_obj_put(b, params, MCP_STR("mode"), mcp_json_mut_string(b, MCP_STR("form"))));
    MCP__TRY(mcp_json_mut_obj_put(b, params, MCP_STR("message"), mcp_json_mut_string(b, message)));
    MCP__TRY(mcp_json_mut_obj_put(b, params, MCP_STR("requestedSchema"), requested_schema));
    return mcp_call_request_input(call, key, MCP_STR(MCP_METHOD_ELICITATION_CREATE), params);
}

mcp_status mcp_call_set_state(mcp_call *call, const void *data, size_t len)
{
    if (call == NULL || (data == NULL && len != 0) || call->kind == MCP_CALL_COMPLETION) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (call->new_state.max != 0 && len > call->new_state.max) {
        return MCP_ERR_LIMIT_EXCEEDED; /* the previous state stays */
    }
    mcp__buf_clear(&call->new_state);
    mcp_status st = mcp__buf_append(&call->new_state, data, len);
    call->has_new_state = st == MCP_OK; /* out of memory: the previous state is gone too */
    return st;
}

bool mcp_call_state(const mcp_call *call, const void **data, size_t *len)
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

uint32_t mcp_call_round(const mcp_call *call)
{
    return call != NULL ? call->round : 0;
}
