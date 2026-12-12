/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Client engine: requests, rounds, version retry, multi round-trip requests,
 * the era probe and the legacy (2025-11-25) session.
 */
#include <string.h>

#include "buf.h"
#include "client_internal.h"
#include "jsonrpc.h"
#include "mcp/protocol.h"
#include "platform.h"

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

uint64_t mcp__client_now(const mcp_client *c)
{
    return c->o.now_ms_fn != NULL ? c->o.now_ms_fn(c->o.platform_user) : mcp__os_mono_ms();
}

void mcp__client_warn(const mcp_client *c, const char *what, mcp_str detail, const char *reason)
{
    if (c->o.on_warning == NULL) {
        return;
    }
    mcp__buf b;
    mcp__buf_init(&b, c->alloc, 0);
    mcp_status st = mcp__buf_append(&b, what, strlen(what));
    if (st == MCP_OK && detail.len != 0) {
        st = mcp__buf_append(&b, ": ", 2);
        if (st == MCP_OK) {
            st = mcp__buf_append(&b, detail.ptr, detail.len);
        }
    }
    if (st == MCP_OK && reason != NULL) {
        st = mcp__buf_append(&b, " (", 2);
        if (st == MCP_OK) {
            st = mcp__buf_append(&b, reason, strlen(reason));
        }
        if (st == MCP_OK) {
            st = mcp__buf_append(&b, ")", 1);
        }
    }
    c->o.on_warning(c->o.user, st == MCP_OK ? (mcp_str){b.data, b.len} : mcp_str_from_cstr(what));
    mcp__buf_dispose(&b);
}

mcp_status mcp__client_reparse(const mcp_client *c, mcp_str text, mcp_json_doc **out)
{
    mcp_json_limits lim = c->limits;
    lim.max_input_bytes = SIZE_MAX / 2; /* written again it may be a little longer */
    return mcp_json_parse(text.ptr, text.len, &lim, c->alloc, out, NULL);
}

static mcp_status dup_text(const mcp_allocator *a, mcp_str s, char **out, size_t *len)
{
    char *p = mcp__malloc_str(a, s.len);
    if (p == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    if (s.len != 0) {
        memcpy(p, s.ptr, s.len);
    }
    p[s.len] = '\0';
    *out = p;
    *len = s.len;
    return MCP_OK;
}

static bool str_is(mcp_str s, const char *lit)
{
    return mcp_str_eq(s, mcp_str_from_cstr(lit));
}

static mcp_str json_str(const mcp_json *v)
{
    mcp_str s = {NULL, 0};
    if (mcp_json_get_string(v, &s) != MCP_OK) {
        s = (mcp_str){NULL, 0};
    }
    return s;
}

static bool json_int(const mcp_json *v, int64_t *out)
{
    return v != NULL && mcp_json_is_integer(v) && mcp_json_get_int64(v, out) == MCP_OK;
}

/* A version of the session-based era. Unknown versions are dated: older is legacy. */
static bool version_is_legacy(mcp_str v)
{
    int era = mcp_protocol_version_era(v);
    if (era >= 0) {
        return era == 0;
    }
    static const char first_modern[] = MCP_PROTOCOL_2026_07_28;
    return v.len >= sizeof first_modern - 1 &&
           memcmp(v.ptr, first_modern, sizeof first_modern - 1) < 0;
}

/* ------------------------------------------------------------------------- */
/* Creation                                                                  */
/* ------------------------------------------------------------------------- */

static void client_deprecated(mcp_client *c, mcp_deprecation feature, const char *detail)
{
    mcp__deprecated(c->o.on_deprecation, c->o.deprecation_user, &c->deprecations, feature, detail);
}

void mcp__client_deprecated(mcp_client *c, mcp_deprecation feature, const char *detail)
{
    client_deprecated(c, feature, detail);
}

static mcp_status build_caps(mcp_client *c, mcp_json_builder *b, mcp_json_mut **out)
{
    mcp_json_mut *caps = mcp_json_mut_object(b);
    if (c->o.on_elicit != NULL) {
        mcp_json_mut *el = mcp_json_mut_object(b);
        MCP__TRY(mcp_json_mut_obj_put(b, el, MCP_STR("form"), mcp_json_mut_object(b)));
        if (c->o.elicit_url) {
            MCP__TRY(mcp_json_mut_obj_put(b, el, MCP_STR("url"), mcp_json_mut_object(b)));
        }
        MCP__TRY(mcp_json_mut_obj_put(b, caps, MCP_STR("elicitation"), el));
    }
    if (c->o.on_sample != NULL) {
        MCP__TRY(mcp_json_mut_obj_put(b, caps, MCP_STR("sampling"), mcp_json_mut_object(b)));
    }
    if (c->o.on_roots != NULL) {
        MCP__TRY(mcp_json_mut_obj_put(b, caps, MCP_STR("roots"), mcp_json_mut_object(b)));
    }
    if (c->o.extra_capabilities.len != 0) {
        mcp_json_doc *doc = NULL;
        mcp_status st = mcp_json_parse(c->o.extra_capabilities.ptr, c->o.extra_capabilities.len,
                                       NULL, c->alloc, &doc, NULL);
        if (st != MCP_OK) {
            return st == MCP_ERR_NO_MEMORY ? st : MCP_ERR_INVALID_ARGUMENT;
        }
        mcp_json_iter it;
        const mcp_json *v;
        mcp_str k;
        if (!mcp_json_obj_iter_init(mcp_json_doc_root(doc), &it)) {
            mcp_json_doc_free(doc);
            return MCP_ERR_INVALID_ARGUMENT;
        }
        while (st == MCP_OK && (v = mcp_json_obj_iter_next(&it, &k)) != NULL) {
            st = mcp_json_mut_obj_put(b, caps, k, mcp_json_mut_copy(b, v));
        }
        mcp_json_doc_free(doc);
        MCP__TRY(st);
    }
    if (c->o.tasks) {
        /* Next to any extensions of extra_capabilities. */
        mcp_json_mut *ext = mcp_json_mut_obj_get(caps, MCP_STR("extensions"));
        if (mcp_json_mut_type_of(ext) != MCP_JSON_OBJECT) {
            ext = mcp_json_mut_object(b);
            MCP__TRY(mcp_json_mut_obj_put(b, caps, MCP_STR("extensions"), ext));
        }
        MCP__TRY(
            mcp_json_mut_obj_put(b, ext, MCP_STR(MCP_EXTENSION_TASKS), mcp_json_mut_object(b)));
    }
    c->tasks_declared = mcp_json_mut_obj_get(mcp_json_mut_obj_get(caps, MCP_STR("extensions")),
                                             MCP_STR(MCP_EXTENSION_TASKS)) != NULL;
    *out = caps;
    return mcp_json_builder_status(b);
}

static mcp_status write_arena(mcp_client *c, mcp_json_builder *b, const mcp_json_mut *v,
                              mcp_str *out)
{
    char *text = NULL;
    size_t len = 0;
    MCP__TRY(mcp_json_mut_write(b, v, c->alloc, &text, &len));
    *out = mcp_arena_strdup(c->arena, (mcp_str){text, len});
    mcp__free(c->alloc, text);
    return out->ptr != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
}

/* An `icons` array: JSON array text whose elements are objects with a string `src`. */
static bool icons_ok(const mcp_allocator *alloc, mcp_str text)
{
    mcp_json_doc *doc = NULL;
    if (mcp_json_parse(text.ptr, text.len, NULL, alloc, &doc, NULL) != MCP_OK) {
        return false;
    }
    mcp_json_iter it;
    bool ok = mcp_json_arr_iter_init(mcp_json_doc_root(doc), &it);
    const mcp_json *icon;
    while (ok && (icon = mcp_json_arr_iter_next(&it)) != NULL) {
        mcp_str src;
        ok = mcp_json_get_string(mcp_json_obj_get(icon, MCP_STR("src")), &src) == MCP_OK;
    }
    mcp_json_doc_free(doc);
    return ok;
}

static mcp_status client_init(mcp_client *c)
{
    MCP__TRY(mcp_arena_create(c->alloc, 1024, 0, &c->arena));
    MCP__TRY(mcp_arena_create(c->alloc, 1024, 0, &c->tools_arena));
    const mcp_implementation *in = &c->o.info;
    if (in->name.len == 0 || in->version.len == 0 || !mcp_utf8_valid(in->name) ||
        !mcp_utf8_valid(in->version) || !mcp_utf8_valid(in->title) ||
        !mcp_utf8_valid(in->website_url) || !mcp_utf8_valid(in->description) ||
        (in->icons.len != 0 && !icons_ok(c->alloc, in->icons))) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    c->o.info.name = mcp_arena_strdup(c->arena, in->name);
    c->o.info.version = mcp_arena_strdup(c->arena, in->version);
    c->o.info.title = mcp_arena_strdup(c->arena, in->title);
    c->o.info.website_url = mcp_arena_strdup(c->arena, in->website_url);
    c->o.info.description = mcp_arena_strdup(c->arena, in->description);
    c->o.info.icons = mcp_arena_strdup(c->arena, in->icons);
    if (c->o.info.name.ptr == NULL || c->o.info.version.ptr == NULL ||
        (in->title.len != 0 && c->o.info.title.ptr == NULL) ||
        (in->website_url.len != 0 && c->o.info.website_url.ptr == NULL) ||
        (in->description.len != 0 && c->o.info.description.ptr == NULL) ||
        (in->icons.len != 0 && c->o.info.icons.ptr == NULL)) {
        return MCP_ERR_NO_MEMORY;
    }
    static const char *const defaults[] = {MCP_PROTOCOL_LATEST, MCP_PROTOCOL_2025_11_25,
                                           MCP_PROTOCOL_2025_06_18, MCP_PROTOCOL_2025_03_26,
                                           MCP_PROTOCOL_2024_11_05};
    size_t n = c->o.version_count != 0 ? c->o.version_count : MCP__ARRAY_LEN(defaults);
    if (c->o.version_count != 0 && c->o.versions == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    c->versions = mcp__arena_alloc_n(c->arena, n, sizeof *c->versions);
    if (c->versions == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    for (size_t i = 0; i < n; i++) {
        mcp_str v = c->o.version_count != 0 ? c->o.versions[i] : mcp_str_from_cstr(defaults[i]);
        if (v.len == 0 || !mcp_utf8_valid(v)) {
            return MCP_ERR_INVALID_ARGUMENT;
        }
        c->versions[i] = mcp_arena_strdup(c->arena, v);
        if (c->versions[i].ptr == NULL) {
            return MCP_ERR_NO_MEMORY;
        }
    }
    c->version_count = n;
    c->version = (mcp_str){NULL, 0};
    for (size_t i = 0; i < n; i++) {
        if (!version_is_legacy(c->versions[i])) {
            if (!c->has_modern) {
                c->version = c->versions[i];
            }
            c->has_modern = true;
        } else if (c->legacy_version.len == 0) {
            c->legacy_version = c->versions[i];
        }
    }
    if (!c->has_modern) {
        c->version = c->legacy_version;
    }
    c->era = c->legacy_version.len == 0 ? MCP__ERA_MODERN : MCP__ERA_UNKNOWN;
    c->o.versions = NULL;
    mcp_str extra = c->o.extra_capabilities;
    if (extra.ptr == NULL && extra.len != 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    c->o.extra_capabilities = mcp_arena_strdup(c->arena, extra);
    if (c->o.extra_capabilities.ptr == NULL && extra.len != 0) {
        return MCP_ERR_NO_MEMORY;
    }
    if (c->o.max_input_rounds == 0) {
        c->o.max_input_rounds = 8;
    }
    if (c->o.max_input_requests == 0) {
        c->o.max_input_requests = 16;
    }
    if (c->o.cache_entries == 0) {
        c->o.cache_entries = 64;
    }
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(c->alloc, &b));
    mcp_json_mut *caps = NULL;
    mcp_status st = build_caps(c, b, &caps);
    if (st == MCP_OK) {
        st = write_arena(c, b, caps, &c->caps);
    }
    mcp_json_builder_free(b);
    MCP__TRY(st);
    return mcp_client_set_auth_context(c, c->o.auth_context);
}

/* Whether the caller's transport has every member up to ctx: all but flags and session. */
static bool transport_complete(const mcp_client_transport *t)
{
    return t != NULL && t->struct_size >= offsetof(mcp_client_transport, ctx) + sizeof t->ctx;
}

mcp_status mcp_client_create(const mcp_client_options *options,
                             const mcp_client_transport *transport, mcp_client **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    bool tr_ok = MCP__OPTS_VALID(transport, mcp_client_transport) &&
                 transport_complete(transport) && transport->send != NULL;
    if (!tr_ok || out == NULL || !MCP__OPTS_VALID(options, mcp_client_options)) {
        mcp_status st = MCP__OPTS_ERROR(transport, mcp_client_transport);
        if (st == MCP_ERR_INVALID_ARGUMENT) {
            st = MCP__OPTS_ERROR(options, mcp_client_options);
        }
        if (transport_complete(transport) && transport->destroy != NULL) {
            transport->destroy(transport->ctx);
        }
        return st;
    }
    /* Only the struct_size bytes the caller has are read; later fields keep their defaults. */
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    memcpy(&o, options, options->struct_size);
    o.struct_size = (uint32_t)sizeof o;
    mcp_json_limits limits;
    mcp_status lst = mcp__json_limits_resolve(o.limits, &limits);
    const mcp_allocator *alloc = mcp__alloc_or_default(o.allocator);
    mcp_client *c = lst == MCP_OK ? mcp__calloc(alloc, 1, sizeof *c) : NULL;
    if (c == NULL) {
        if (transport->destroy != NULL) {
            transport->destroy(transport->ctx);
        }
        return lst != MCP_OK ? lst : MCP_ERR_NO_MEMORY;
    }
    c->alloc = alloc;
    c->o = o;
    c->limits = limits;
    c->o.limits = &c->limits;
    memcpy(&c->tr, transport, transport->struct_size);
    c->tr.struct_size = (uint32_t)sizeof c->tr;
    c->http = (c->tr.flags & MCP_CLIENT_TRANSPORT_HTTP) != 0;
    mcp_status st = client_init(c);
    if (st != MCP_OK) {
        mcp_client_destroy(c);
        return st;
    }
    if (c->tr.attach != NULL) {
        c->tr.attach(c->tr.ctx, c);
    }
    if (c->o.on_sample != NULL) {
        client_deprecated(c, MCP_DEPRECATION_SAMPLING,
                          "the client declares sampling (mcp_client_options.on_sample); "
                          "servers should integrate with the LLM provider's API directly");
    }
    if (c->o.on_roots != NULL) {
        client_deprecated(c, MCP_DEPRECATION_ROOTS,
                          "the client declares roots (mcp_client_options.on_roots); pass "
                          "directories via tool parameters, resource URIs or configuration");
    }
    *out = c;
    return MCP_OK;
}

mcp_status mcp_client_set_auth_context(mcp_client *c, mcp_str context)
{
    if (c == NULL || (context.ptr == NULL && context.len != 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    char *copy = NULL;
    size_t len = 0;
    MCP__TRY(dup_text(c->alloc, context, &copy, &len));
    mcp__free(c->alloc, c->auth);
    c->auth = copy;
    c->auth_len = len;
    return MCP_OK;
}

mcp_str mcp_client_protocol_version(const mcp_client *c)
{
    return c != NULL ? c->version : (mcp_str){NULL, 0};
}

const mcp_json *mcp_client_server_capabilities(const mcp_client *c)
{
    return c != NULL ? c->server_caps : NULL;
}

const mcp_json *mcp_client_server_info(const mcp_client *c)
{
    return c != NULL ? c->server_info : NULL;
}

mcp_str mcp_client_server_instructions(const mcp_client *c)
{
    return c != NULL && c->server_instructions.ptr != NULL ? c->server_instructions : MCP_STR("");
}

/* ------------------------------------------------------------------------- */
/* Request lifetime                                                          */
/* ------------------------------------------------------------------------- */

/* Frees a held input handle whose request ended. */
static void orphan_free(mcp_client_input *in)
{
    mcp_client *c = in->c;
    if (in->prev != NULL) {
        in->prev->next = in->next;
    } else if (c->orphans == in) {
        c->orphans = in->next;
    }
    if (in->next != NULL) {
        in->next->prev = in->prev;
    }
    mcp__free(c->alloc, in);
}

/*
 * Ends the round's input requests. A handle the application still holds
 * (its callback returned MCP_PENDING, not yet answered) is detached and kept
 * on c->orphans until the application answers or fails it; the rest are freed.
 */
static void release_inputs(mcp_client_request *rq)
{
    mcp_client *c = rq->c;
    for (size_t i = 0; i < rq->input_count; i++) {
        mcp_client_input *in = rq->inputs[i];
        if (!in->held || in->answered) {
            mcp__free(c->alloc, in);
            continue;
        }
        in->rq = NULL;
        in->key = (mcp_str){NULL, 0};
        in->method = (mcp_str){NULL, 0};
        in->params = NULL; /* in ir_doc, freed below */
        in->prev = NULL;
        in->next = c->orphans;
        if (c->orphans != NULL) {
            c->orphans->prev = in;
        }
        c->orphans = in;
    }
    mcp_json_builder_free(rq->ib);
    rq->ib = NULL;
    rq->answers = NULL;
    mcp__free(c->alloc, (void *)rq->inputs);
    rq->inputs = NULL;
    rq->input_count = 0;
    rq->inputs_pending = 0;
    mcp_json_doc_free(rq->ir_doc);
    rq->ir_doc = NULL;
}

static void rq_destroy(mcp_client_request *rq)
{
    mcp_client *c = rq->c;
    if (rq->prev != NULL) {
        rq->prev->next = rq->next;
    } else if (c->live == rq) {
        c->live = rq->next;
    }
    if (rq->next != NULL) {
        rq->next->prev = rq->prev;
    }
    if (c->handshake == rq) {
        c->handshake = NULL;
    }
    if (rq->sub != NULL) {
        rq->sub->owner = NULL;
    }
    if (rq->listen != NULL) {
        rq->listen->owner = NULL;
    }
    if (rq->owner != NULL) {
        if (rq->owner->sub == rq) {
            rq->owner->sub = NULL;
        }
        if (rq->owner->listen == rq) {
            rq->owner->listen = NULL;
        }
    }
    for (mcp_client_input *in = c->server_inputs; in != NULL; in = in->next) {
        if (in->rq == rq) {
            in->rq = NULL;
        }
    }
    release_inputs(rq);
    mcp_json_doc_free(rq->doc);
    mcp_json_doc_free(rq->params_doc);
    mcp_json_doc_free(rq->meta_doc);
    mcp__free(c->alloc, rq->input_responses);
    mcp__free(c->alloc, rq->request_state);
    mcp__free(c->alloc, rq->task_message);
    mcp_arena_destroy(rq->arena);
    mcp__free(c->alloc, rq);
}

static void rq_enter(mcp_client_request *rq)
{
    rq->busy++;
}

/* Returns false if the request was freed. */
static bool rq_leave(mcp_client_request *rq)
{
    if (--rq->busy == 0 && rq->free_late) {
        rq_destroy(rq);
        return false;
    }
    return true;
}

/* The application freed the request: none of its callbacks may run any more. */
static void silence(mcp_client_request *rq)
{
    rq->o.on_done = NULL;
    rq->o.on_progress = NULL;
    rq->o.on_notification = NULL;
    rq->o.on_task = NULL;
}

static void client_free(mcp_client *c);

/*
 * Around every public call that may run the application's callbacks: a
 * callback may destroy the client, which is then freed by the outermost
 * client_leave().
 */
static void client_enter(mcp_client *c)
{
    c->busy++;
}

/* Returns false if the client was freed. */
static bool client_leave(mcp_client *c)
{
    if (--c->busy == 0 && c->closing) {
        client_free(c);
        return false;
    }
    return true;
}

static void handshake_done(mcp_client_request *rq);
static bool era_ready(const mcp_client *c);
static void begin_handshake(mcp_client *c, mcp_client_request *first);
static void refresh_done(mcp_client_request *refresh);
static void task_sub_done(mcp_client_request *sub);
static void task_listen_done(mcp_client_request *listen);
static void close_task(mcp_client_request *rq);

/* Ends the engine's subscriptions/listen for the request's task, if any. */
static void drop_listen(mcp_client_request *rq)
{
    mcp_client_request *r = rq->listen;
    if (r == NULL) {
        return;
    }
    rq->listen = NULL;
    rq->task_notified = false;
    r->owner = NULL;
    mcp_client_request_cancel(r); /* the engine's own: freed */
}

/* Stops the tools/list refresh that a tools/call waits for, if any. */
static void drop_sub(mcp_client_request *rq)
{
    mcp_client_request *r = rq->sub;
    if (r == NULL) {
        return;
    }
    rq->sub = NULL;
    r->owner = NULL;
    mcp_client_request_cancel(r); /* the engine's own: freed */
}

/* Completes the request. The request may be freed when this returns. */
static void finish(mcp_client_request *rq, mcp_status st)
{
    if (rq->state == MCP__RQ_DONE) {
        return;
    }
    mcp_client *c = rq->c;
    rq->state = MCP__RQ_DONE;
    rq->status = st;
    if (!rq->asking) {
        release_inputs(rq);
    }
    drop_sub(rq);
    drop_listen(rq);
    close_task(rq);
    if (c->handshake == rq) {
        c->handshake = NULL;
        rq_enter(rq);
        handshake_done(rq); /* may change rq->status of the application's probe */
        if (!rq_leave(rq)) {
            return;
        }
    }
    if (rq->kind == MCP__RQ_REFRESH) {
        rq_enter(rq);
        refresh_done(rq);
        (void)rq_leave(rq);
    } else if (rq->kind == MCP__RQ_TASK_OP) {
        rq_enter(rq);
        task_sub_done(rq);
        (void)rq_leave(rq);
    } else if (rq->kind == MCP__RQ_TASK_LISTEN) {
        task_listen_done(rq);
    }
    if (rq->kind != MCP__RQ_USER) {
        mcp_client_request_free(rq); /* the engine's own */
        return;
    }
    if (rq->o.on_done != NULL) {
        rq_enter(rq);
        rq->o.on_done(rq, rq->o.user);
        (void)rq_leave(rq);
    }
}

/* Sends a notification or a response (no exchange), with the era's HTTP headers. */
static mcp_status send_text(mcp_client *c, mcp_str method, mcp_str text, bool legacy)
{
    if (c->closing) {
        return MCP_ERR_CANCELLED;
    }
    mcp_header h = {MCP_STR("MCP-Protocol-Version"), c->version};
    bool with = c->http && legacy;
    mcp_client_message m = {0, method, text, with ? &h : NULL, with ? 1 : 0};
    return c->tr.send(c->tr.ctx, &m);
}

/* Drops the exchange on the wire, if any, without completing the request. */
static void abandon_round(mcp_client_request *rq)
{
    mcp_client *c = rq->c;
    if (rq->state != MCP__RQ_SENT) {
        return;
    }
    if (c->http && c->tr.cancel != NULL) {
        c->tr.cancel(c->tr.ctx, rq->exchange);
    }
    /* initialize is never cancelled; in the legacy era closing a stream is not cancellation. */
    if ((!c->http || rq->legacy) && rq->kind != MCP__RQ_INIT) {
        mcp_json_builder *b = NULL;
        if (mcp_json_builder_create(c->alloc, &b) == MCP_OK) {
            mcp_json_mut *params = mcp_json_mut_object(b);
            mcp_status st = mcp_json_mut_obj_put(b, params, MCP_STR("requestId"),
                                                 mcp_json_mut_int64(b, rq->id));
            if (st == MCP_OK) {
                st = mcp_json_mut_obj_put(
                    b, params, MCP_STR("reason"),
                    mcp_json_mut_string(b, MCP_STR("cancelled by the client")));
            }
            mcp_json_mut *msg =
                mcp__rpc_notification(b, MCP_STR(MCP_NOTIFICATION_CANCELLED), params);
            char *text = NULL;
            size_t len = 0;
            if (st == MCP_OK && mcp_json_mut_write(b, msg, c->alloc, &text, &len) == MCP_OK) {
                (void)send_text(c, MCP_STR(MCP_NOTIFICATION_CANCELLED), (mcp_str){text, len},
                                rq->legacy);
            }
            mcp__free(c->alloc, text);
            mcp_json_builder_free(b);
        }
    }
    rq->exchange = 0;
}

void mcp_client_request_cancel(mcp_client_request *rq)
{
    if (rq == NULL || rq->state == MCP__RQ_DONE) {
        return;
    }
    mcp_client *c = rq->c;
    client_enter(c);
    abandon_round(rq);
    finish(rq, MCP_ERR_CANCELLED);
    (void)client_leave(c);
}

void mcp_client_request_free(mcp_client_request *rq)
{
    if (rq == NULL) {
        return;
    }
    silence(rq); /* the caller is done with it */
    if (rq->c->handshake == rq && rq->kind == MCP__RQ_USER) {
        rq->kind = MCP__RQ_PROBE; /* the application's probe: the engine finishes it */
        return;
    }
    if (rq->state != MCP__RQ_DONE) {
        abandon_round(rq);
        drop_sub(rq);
        drop_listen(rq);
        rq->state = MCP__RQ_DONE;
        rq->status = MCP_ERR_CANCELLED;
        close_task(rq);
    }
    if (rq->busy != 0 || rq->asking) {
        rq->free_late = true;
        return;
    }
    rq_destroy(rq);
}

/*
 * Destroyed by a callback: ends everything now, so that nothing more is sent
 * or reported while the calls in progress return. They still use the client
 * and its requests, so the last one to return frees them.
 */
static void client_close(mcp_client *c)
{
    c->destroying = true;
    c->o.on_notification = NULL;
    c->o.on_warning = NULL;
    c->o.on_deprecation = NULL;
    c->o.on_elicit = NULL;
    c->o.on_sample = NULL;
    c->o.on_roots = NULL;
    for (mcp_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        silence(rq);
        if (rq->state != MCP__RQ_DONE) {
            abandon_round(rq);
            rq->state = MCP__RQ_DONE;
            rq->status = MCP_ERR_CANCELLED;
        }
    }
    c->closing = true;
}

void mcp_client_destroy(mcp_client *c)
{
    if (c == NULL || c->closing) {
        return;
    }
    if (c->busy != 0) {
        client_close(c);
        return;
    }
    client_free(c);
}

static void client_free(mcp_client *c)
{
    c->destroying = true;
    c->busy++; /* nothing below may free it again */
    while (c->live != NULL) {
        mcp_client_request *rq = c->live;
        rq->o.on_done = NULL;
        abandon_round(rq);
        rq->busy = 0;
        rq->asking = false;
        rq_destroy(rq);
    }
    while (c->server_inputs != NULL) {
        mcp_client_input *in = c->server_inputs;
        c->server_inputs = in->next;
        mcp_json_doc_free(in->doc);
        mcp__free(c->alloc, in);
    }
    while (c->orphans != NULL) {
        orphan_free(c->orphans);
    }
    if (c->tr.destroy != NULL) {
        c->tr.destroy(c->tr.ctx);
    }
    mcp_json_doc_free(c->server_doc);
    mcp__cache_dispose(c);
    mcp__free(c->alloc, c->auth);
    mcp_arena_destroy(c->tools_arena);
    mcp_arena_destroy(c->arena);
    mcp__free(c->alloc, c);
}

/* ------------------------------------------------------------------------- */
/* Sending a round                                                           */
/* ------------------------------------------------------------------------- */

/* The Implementation object of this client, as obj[key]. */
static mcp_status put_client_info(const mcp_client *c, mcp_json_builder *b, mcp_json_mut *obj,
                                  mcp_str key)
{
    mcp_json_mut *info = mcp_json_mut_object(b);
    MCP__TRY(
        mcp_json_mut_obj_put(b, info, MCP_STR("name"), mcp_json_mut_string(b, c->o.info.name)));
    MCP__TRY(mcp_json_mut_obj_put(b, info, MCP_STR("version"),
                                  mcp_json_mut_string(b, c->o.info.version)));
    if (c->o.info.title.len != 0) {
        MCP__TRY(mcp_json_mut_obj_put(b, info, MCP_STR("title"),
                                      mcp_json_mut_string(b, c->o.info.title)));
    }
    if (c->o.info.website_url.len != 0) {
        MCP__TRY(mcp_json_mut_obj_put(b, info, MCP_STR("websiteUrl"),
                                      mcp_json_mut_string(b, c->o.info.website_url)));
    }
    if (c->o.info.description.len != 0) {
        MCP__TRY(mcp_json_mut_obj_put(b, info, MCP_STR("description"),
                                      mcp_json_mut_string(b, c->o.info.description)));
    }
    if (c->o.info.icons.len != 0) {
        MCP__TRY(mcp_json_mut_obj_put(b, info, MCP_STR("icons"),
                                      mcp_json_mut_parse(b, c->o.info.icons)));
    }
    return mcp_json_mut_obj_put(b, obj, key, info);
}

/* params._meta, created if missing. */
static mcp_json_mut *meta_object(mcp_json_builder *b, mcp_json_mut *params)
{
    mcp_json_mut *meta = mcp_json_mut_obj_get(params, MCP_STR("_meta"));
    if (mcp_json_mut_type_of(meta) != MCP_JSON_OBJECT) {
        meta = mcp_json_mut_object(b);
        if (mcp_json_mut_obj_put(b, params, MCP_STR("_meta"), meta) != MCP_OK) {
            return NULL;
        }
    }
    return meta;
}

/* The application's extra _meta members and trace context, in both eras. */
static mcp_status put_app_meta(const mcp_client_request *rq, mcp_json_builder *b,
                               mcp_json_mut *params)
{
    const mcp_trace_context *t = &rq->o.trace;
    if (rq->meta_doc == NULL && t->traceparent.len == 0 && t->baggage.len == 0) {
        return MCP_OK;
    }
    mcp_json_mut *meta = meta_object(b, params);
    if (meta == NULL) {
        return mcp_json_builder_status(b);
    }
    mcp_json_iter it;
    const mcp_json *v;
    mcp_str key;
    if (rq->meta_doc != NULL && mcp_json_obj_iter_init(mcp_json_doc_root(rq->meta_doc), &it)) {
        while ((v = mcp_json_obj_iter_next(&it, &key)) != NULL) {
            MCP__TRY(mcp_json_mut_obj_put(b, meta, key, mcp_json_mut_copy(b, v)));
        }
    }
    const struct {
        const char *key;
        mcp_str value;
    } trace[] = {{MCP_META_TRACEPARENT, t->traceparent},
                 {MCP_META_TRACESTATE, t->tracestate},
                 {MCP_META_BAGGAGE, t->baggage}};
    for (size_t i = 0; i < MCP__ARRAY_LEN(trace); i++) {
        if (trace[i].value.len != 0) {
            MCP__TRY(mcp_json_mut_obj_put(b, meta, mcp_str_from_cstr(trace[i].key),
                                          mcp_json_mut_string(b, trace[i].value)));
        }
    }
    return MCP_OK;
}

/* Legacy era: only a progress token goes into _meta. */
static mcp_status put_legacy_meta(const mcp_client_request *rq, mcp_json_builder *b,
                                  mcp_json_mut *params)
{
    if (rq->progress_token == 0) {
        return MCP_OK;
    }
    mcp_json_mut *meta = mcp_json_mut_obj_get(params, MCP_STR("_meta"));
    if (mcp_json_mut_type_of(meta) != MCP_JSON_OBJECT) {
        meta = mcp_json_mut_object(b);
        MCP__TRY(mcp_json_mut_obj_put(b, params, MCP_STR("_meta"), meta));
    }
    return mcp_json_mut_obj_put(b, meta, MCP_STR(MCP_META_PROGRESS_TOKEN),
                                mcp_json_mut_int64(b, rq->progress_token));
}

static mcp_status put_meta(mcp_client *c, mcp_client_request *rq, mcp_json_builder *b,
                           mcp_json_mut *params)
{
    mcp_json_mut *meta = mcp_json_mut_obj_get(params, MCP_STR("_meta"));
    if (mcp_json_mut_type_of(meta) != MCP_JSON_OBJECT) {
        meta = mcp_json_mut_object(b);
        MCP__TRY(mcp_json_mut_obj_put(b, params, MCP_STR("_meta"), meta));
    }
    MCP__TRY(mcp_json_mut_obj_put(b, meta, MCP_STR(MCP_META_PROTOCOL_VERSION),
                                  mcp_json_mut_string(b, c->version)));
    MCP__TRY(mcp_json_mut_obj_put(b, meta, MCP_STR(MCP_META_CLIENT_CAPABILITIES),
                                  mcp_json_mut_parse(b, c->caps)));
    if (!c->o.omit_client_info) {
        MCP__TRY(put_client_info(c, b, meta, MCP_STR(MCP_META_CLIENT_INFO)));
    }
    if (rq->o.log) {
        const char *level = mcp_log_level_name(rq->o.log_level);
        MCP__TRY(mcp_json_mut_obj_put(b, meta, MCP_STR(MCP_META_LOG_LEVEL),
                                      mcp_json_mut_string(b, mcp_str_from_cstr(level))));
    }
    if (rq->progress_token != 0) {
        MCP__TRY(mcp_json_mut_obj_put(b, meta, MCP_STR(MCP_META_PROGRESS_TOKEN),
                                      mcp_json_mut_int64(b, rq->progress_token)));
    }
    return MCP_OK;
}

static mcp_str concat(mcp_arena *arena, mcp_str a, mcp_str b)
{
    size_t size;
    char *p = mcp__add_overflow(a.len, b.len, &size) || mcp__add_overflow(size, 1, &size)
                  ? NULL
                  : mcp_arena_alloc(arena, size, 1);
    if (p == NULL) {
        return (mcp_str){NULL, 0};
    }
    memcpy(p, a.ptr, a.len);
    if (b.len != 0) {
        memcpy(p + a.len, b.ptr, b.len);
    }
    p[a.len + b.len] = '\0';
    return (mcp_str){p, a.len + b.len};
}

/* The request metadata headers of a Streamable HTTP POST. */
static mcp_status build_headers(mcp_client *c, mcp_client_request *rq, mcp_header **out,
                                size_t *count)
{
    const mcp__ctool *tool = NULL;
    const mcp_json *args = NULL;
    if (str_is(rq->method, MCP_METHOD_TOOLS_CALL)) {
        tool = mcp__tools_find(c, rq->name);
        args = mcp_json_obj_get(mcp_json_doc_root(rq->params_doc), MCP_STR("arguments"));
    }
    size_t cap = 3;
    if (tool != NULL && mcp__add_overflow(cap, tool->count, &cap)) {
        return MCP_ERR_NO_MEMORY;
    }
    mcp_header *h = mcp__arena_alloc_n(rq->arena, cap, sizeof *h);
    if (h == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    size_t n = 0;
    if (rq->legacy) {
        /* Only MCP-Protocol-Version, and not yet on initialize; the transport adds the session. */
        if (rq->kind != MCP__RQ_INIT) {
            h[n++] = (mcp_header){MCP_STR("MCP-Protocol-Version"), c->version};
        }
        *out = h;
        *count = n;
        return MCP_OK;
    }
    h[n++] = (mcp_header){MCP_STR("MCP-Protocol-Version"), c->version};
    h[n++] = (mcp_header){MCP_STR("Mcp-Method"), rq->method};
    if (rq->name.ptr != NULL) {
        mcp_str v;
        MCP__TRY(mcp__xhdr_encode(rq->arena, rq->name, &v));
        h[n++] = (mcp_header){MCP_STR("Mcp-Name"), v};
    }
    for (size_t i = 0; tool != NULL && i < tool->count; i++) {
        const mcp_json *v = mcp__xhdr_lookup(args, &tool->params[i]);
        mcp_str text;
        bool present = false;
        MCP__TRY(mcp__xhdr_render(rq->arena, v, &text, &present));
        if (!present) {
            continue;
        }
        mcp_str name = concat(rq->arena, MCP_STR("Mcp-Param-"), tool->params[i].header);
        if (name.ptr == NULL) {
            return MCP_ERR_NO_MEMORY;
        }
        h[n++] = (mcp_header){name, text};
    }
    *out = h;
    *count = n;
    return MCP_OK;
}

static mcp_status compose(mcp_client *c, mcp_client_request *rq, char **text, size_t *len)
{
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(c->alloc, &b));
    mcp_json_mut *params = mcp_json_mut_parse(b, rq->params);
    mcp_status st = put_app_meta(rq, b, params);
    if (st == MCP_OK) {
        st = rq->legacy ? put_legacy_meta(rq, b, params) : put_meta(c, rq, b, params);
    }
    if (st == MCP_OK && !rq->legacy && rq->input_responses != NULL) {
        st = mcp_json_mut_obj_put(
            b, params, MCP_STR("inputResponses"),
            mcp_json_mut_parse(b, (mcp_str){rq->input_responses, rq->input_responses_len}));
    }
    if (st == MCP_OK && !rq->legacy && rq->request_state != NULL) {
        st = mcp_json_mut_obj_put(
            b, params, MCP_STR("requestState"),
            mcp_json_mut_string(b, (mcp_str){rq->request_state, rq->request_state_len}));
    }
    mcp_json_mut *msg = mcp_json_mut_object(b);
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, msg, MCP_STR("jsonrpc"),
                                  mcp_json_mut_string(b, MCP_STR("2.0")));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, msg, MCP_STR("id"), mcp_json_mut_int64(b, rq->id));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, msg, MCP_STR("method"), mcp_json_mut_string(b, rq->method));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, msg, MCP_STR("params"), params);
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_write(b, msg, c->alloc, text, len);
    }
    mcp_json_builder_free(b);
    return st;
}

/* Sends the next round. On failure the request completes (and may be freed). */
static void send_round(mcp_client_request *rq)
{
    mcp_client *c = rq->c;
    if (c->closing) {
        finish(rq, MCP_ERR_CANCELLED);
        return;
    }
    rq->id = ++c->next_id;
    rq->exchange = ++c->next_exchange;
    rq->legacy = c->era == MCP__ERA_LEGACY || rq->kind == MCP__RQ_INIT;
    if (rq->cacheable && rq->rounds == 0) {
        /* A private result is cached for the context it was asked under. */
        rq->auth = mcp_arena_strdup(rq->arena, (mcp_str){c->auth, c->auth_len});
        rq->cacheable = rq->auth.ptr != NULL;
    }
    char *text = NULL;
    size_t len = 0;
    mcp_header *headers = NULL;
    size_t header_count = 0;
    mcp_status st = compose(c, rq, &text, &len);
    if (st == MCP_OK && c->http) {
        st = build_headers(c, rq, &headers, &header_count);
    }
    if (st == MCP_OK) {
        rq->state = MCP__RQ_SENT;
        mcp_client_message m = {rq->exchange, rq->method, {text, len}, headers, header_count};
        st = c->tr.send(c->tr.ctx, &m);
    }
    mcp__free(c->alloc, text);
    if (st != MCP_OK) {
        rq->exchange = 0;
        rq->state = MCP__RQ_INPUT; /* nothing on the wire */
        finish(rq, st);
    }
}

/* ------------------------------------------------------------------------- */
/* Starting requests                                                         */
/* ------------------------------------------------------------------------- */

/* _meta members the engine sets, or that only the trace option may set. */
static bool reserved_meta_key(mcp_str key)
{
    static const char *const keys[] = {MCP_META_PROTOCOL_VERSION, MCP_META_CLIENT_CAPABILITIES,
                                       MCP_META_CLIENT_INFO,      MCP_META_LOG_LEVEL,
                                       MCP_META_SERVER_INFO,      MCP_META_SUBSCRIPTION_ID,
                                       MCP_META_PROGRESS_TOKEN,   MCP_META_TRACEPARENT,
                                       MCP_META_TRACESTATE,       MCP_META_BAGGAGE};
    for (size_t i = 0; i < MCP__ARRAY_LEN(keys); i++) {
        if (str_is(key, keys[i])) {
            return true;
        }
    }
    return false;
}

/* Checks o.meta and o.trace and copies them out of the caller's memory. */
static mcp_status copy_app_meta(mcp_client_request *rq)
{
    mcp_client *c = rq->c;
    mcp_str meta = rq->o.meta;
    mcp_trace_context t = rq->o.trace;
    rq->o.meta = (mcp_str){NULL, 0};
    rq->o.trace = (mcp_trace_context){{NULL, 0}, {NULL, 0}, {NULL, 0}};
    if ((meta.ptr == NULL && meta.len != 0) || (t.traceparent.ptr == NULL && t.traceparent.len) ||
        (t.tracestate.ptr == NULL && t.tracestate.len) ||
        (t.baggage.ptr == NULL && t.baggage.len) || !mcp_trace_context_valid(&t)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (meta.len != 0) {
        mcp_status st = mcp_json_parse(meta.ptr, meta.len, NULL, c->alloc, &rq->meta_doc, NULL);
        if (st != MCP_OK) {
            return st == MCP_ERR_NO_MEMORY ? st : MCP_ERR_INVALID_ARGUMENT;
        }
        const mcp_json *root = mcp_json_doc_root(rq->meta_doc);
        mcp_json_iter it;
        mcp_str key;
        if (!mcp_json_obj_iter_init(root, &it)) {
            return MCP_ERR_INVALID_ARGUMENT;
        }
        while (mcp_json_obj_iter_next(&it, &key) != NULL) {
            if (reserved_meta_key(key)) {
                return MCP_ERR_INVALID_ARGUMENT;
            }
        }
    }
    rq->o.trace.traceparent = mcp_arena_strdup(rq->arena, t.traceparent);
    rq->o.trace.tracestate = mcp_arena_strdup(rq->arena, t.tracestate);
    rq->o.trace.baggage = mcp_arena_strdup(rq->arena, t.baggage);
    if ((t.traceparent.len != 0 && rq->o.trace.traceparent.ptr == NULL) ||
        (t.tracestate.len != 0 && rq->o.trace.tracestate.ptr == NULL) ||
        (t.baggage.len != 0 && rq->o.trace.baggage.ptr == NULL)) {
        return MCP_ERR_NO_MEMORY;
    }
    return MCP_OK;
}

static mcp_status rq_create(mcp_client *c, mcp_str method, mcp_str params,
                            const mcp_client_request_options *o, mcp_client_request **out)
{
    if (method.len == 0 || !mcp_utf8_valid(method) || (params.ptr == NULL && params.len != 0) ||
        (o != NULL && !MCP__OPTS_VALID(o, mcp_client_request_options))) {
        return MCP__OPTS_ERROR(o, mcp_client_request_options);
    }
    mcp_client_request *rq = mcp__calloc(c->alloc, 1, sizeof *rq);
    if (rq == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    rq->c = c;
    rq->status = MCP_PENDING;
    rq->state = MCP__RQ_INPUT;
    mcp_client_request_options defaults = MCP_CLIENT_REQUEST_OPTIONS_INIT;
    rq->o = defaults;
    if (o != NULL) {
        memcpy(&rq->o, o, o->struct_size);
        rq->o.struct_size = (uint32_t)sizeof rq->o;
    }
    rq->next = c->live;
    if (c->live != NULL) {
        c->live->prev = rq;
    }
    c->live = rq;
    mcp_status st = mcp_arena_create(c->alloc, 512, 0, &rq->arena);
    if (st == MCP_OK) {
        mcp_str text = params.len != 0 ? params : MCP_STR("{}");
        st = mcp_json_parse(text.ptr, text.len, NULL, c->alloc, &rq->params_doc, NULL);
        if (st != MCP_OK && st != MCP_ERR_NO_MEMORY) {
            st = MCP_ERR_INVALID_ARGUMENT;
        }
    }
    const mcp_json *root = st == MCP_OK ? mcp_json_doc_root(rq->params_doc) : NULL;
    if (st == MCP_OK && mcp_json_type_of(root) != MCP_JSON_OBJECT) {
        st = MCP_ERR_INVALID_ARGUMENT;
    }
    char *compact = NULL;
    size_t compact_len = 0;
    if (st == MCP_OK) {
        st = mcp_json_write(root, c->alloc, &compact, &compact_len);
    }
    if (st == MCP_OK) {
        rq->params = mcp_arena_strdup(rq->arena, (mcp_str){compact, compact_len});
        rq->method = mcp_arena_strdup(rq->arena, method);
        st = rq->params.ptr != NULL && rq->method.ptr != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
    }
    mcp__free(c->alloc, compact);
    if (st != MCP_OK) {
        rq_destroy(rq);
        return st;
    }
    if (str_is(method, MCP_METHOD_TOOLS_CALL) || str_is(method, MCP_METHOD_PROMPTS_GET)) {
        rq->name = json_str(mcp_json_obj_get(root, MCP_STR("name")));
    } else if (str_is(method, MCP_METHOD_RESOURCES_READ)) {
        rq->name = json_str(mcp_json_obj_get(root, MCP_STR("uri")));
    } else if (str_is(method, MCP_METHOD_TASKS_GET) || str_is(method, MCP_METHOD_TASKS_UPDATE) ||
               str_is(method, MCP_METHOD_TASKS_CANCEL)) {
        rq->name = json_str(mcp_json_obj_get(root, MCP_STR("taskId")));
    }
    st = copy_app_meta(rq);
    if (st != MCP_OK) {
        rq_destroy(rq);
        return st;
    }
    if (rq->o.log) {
        client_deprecated(c, MCP_DEPRECATION_LOGGING,
                          "a request asked for log messages (mcp_client_request_options.log); "
                          "servers should log to stderr or use OpenTelemetry");
    }
    if (rq->o.on_progress != NULL) {
        rq->progress_token = ++c->next_token;
    }
    uint32_t timeout = rq->o.timeout_ms != 0 ? rq->o.timeout_ms : c->o.request_timeout_ms;
    if (timeout != 0) {
        rq->deadline = mcp__client_now(c) + timeout;
    }
    rq->cacheable = !c->o.cache_disabled && mcp__cache_method(rq->method);
    *out = rq;
    return MCP_OK;
}

/* method '\n' params, in the request's arena. */
static mcp_str cache_key(mcp_client_request *rq)
{
    mcp_str k = concat(rq->arena, rq->method, MCP_STR("\n"));
    return k.ptr != NULL ? concat(rq->arena, k, rq->params) : k;
}

static bool serve_cached(mcp_client_request *rq)
{
    mcp_client *c = rq->c;
    mcp_str key = cache_key(rq);
    const mcp__centry *e = key.ptr != NULL ? mcp__cache_get(c, key) : NULL;
    if (e == NULL || mcp__client_reparse(c, (mcp_str){e->body, e->body_len}, &rq->doc) != MCP_OK) {
        return false;
    }
    rq->result = mcp_json_doc_root(rq->doc);
    rq->cached = true;
    return true;
}

mcp_status mcp_client_request_start(mcp_client *c, mcp_str method, mcp_str params,
                                    const mcp_client_request_options *options,
                                    mcp_client_request **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || out == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (c->closing) {
        return MCP_ERR_CANCELLED;
    }
    mcp_client_request *rq = NULL;
    client_enter(c);
    mcp_status st = rq_create(c, method, params, options, &rq);
    if (st != MCP_OK) {
        return client_leave(c) ? st : MCP_ERR_CANCELLED;
    }
    *out = rq;
    rq_enter(rq);
    if (rq->cacheable && !rq->o.bypass_cache && serve_cached(rq)) {
        finish(rq, MCP_OK);
    } else if (c->refused) {
        finish(rq, MCP_ERR_UNSUPPORTED);
    } else if (era_ready(c)) {
        send_round(rq);
    } else {
        rq->state = MCP__RQ_QUEUED;
        begin_handshake(c, rq);
    }
    if (!rq_leave(rq)) {
        *out = NULL; /* freed by its own on_done */
    }
    if (c->closing) {
        *out = NULL; /* a callback destroyed the client, and the request with it */
        st = MCP_ERR_CANCELLED;
    }
    (void)client_leave(c);
    return st;
}

/* ------------------------------------------------------------------------- */
/* Era probe and the initialize handshake                                    */
/* ------------------------------------------------------------------------- */

/* A server that does not answer the probe within this time is legacy. */
#define MCP__PROBE_TIMEOUT_MS 30000u

static bool era_ready(const mcp_client *c)
{
    return c->era == MCP__ERA_MODERN || c->era == MCP__ERA_LEGACY;
}

static void bound_deadline(mcp_client_request *rq)
{
    uint64_t d = mcp__client_now(rq->c) + MCP__PROBE_TIMEOUT_MS;
    if (rq->deadline == 0 || d < rq->deadline) {
        rq->deadline = d;
    }
}

/* Sends or fails every request that waits for the era. Callbacks may start more. */
static void release_queued(mcp_client *c, mcp_status fail)
{
    for (mcp_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        rq->release = rq->state == MCP__RQ_QUEUED;
    }
    for (;;) {
        mcp_client_request *rq = c->live;
        while (rq != NULL && !rq->release) {
            rq = rq->next;
        }
        if (rq == NULL) {
            return;
        }
        rq->release = false;
        if (rq->state != MCP__RQ_QUEUED) {
            continue;
        }
        rq_enter(rq);
        if (fail == MCP_OK) {
            send_round(rq);
        } else {
            rq->state = MCP__RQ_INPUT; /* nothing on the wire */
            finish(rq, fail);
        }
        (void)rq_leave(rq);
    }
}

static void store_server(mcp_client *c, const mcp_json *result, bool modern)
{
    char *text = NULL;
    size_t len = 0;
    mcp_json_doc *doc = NULL;
    if (mcp_json_write(result, c->alloc, &text, &len) != MCP_OK ||
        mcp__client_reparse(c, (mcp_str){text, len}, &doc) != MCP_OK) {
        mcp__free(c->alloc, text);
        return; /* out of memory: keep what was known */
    }
    mcp__free(c->alloc, text);
    mcp_json_doc_free(c->server_doc);
    c->server_doc = doc;
    const mcp_json *root = mcp_json_doc_root(doc);
    c->server_caps = mcp_json_obj_get(root, MCP_STR("capabilities"));
    c->server_info = modern ? mcp_json_obj_get(mcp_json_obj_get(root, MCP_STR("_meta")),
                                               MCP_STR(MCP_META_SERVER_INFO))
                            : mcp_json_obj_get(root, MCP_STR("serverInfo"));
    c->server_instructions = json_str(mcp_json_obj_get(root, MCP_STR("instructions")));
}

/* Starts one of the engine's own requests as the handshake. */
static void start_internal(mcp_client *c, mcp__rq_kind kind, mcp_str method, mcp_str params)
{
    mcp_client_request *rq = NULL;
    mcp_status st = rq_create(c, method, params, NULL, &rq);
    if (st != MCP_OK) {
        c->era = MCP__ERA_UNKNOWN;
        release_queued(c, st);
        return;
    }
    rq->kind = kind;
    rq->probe = kind == MCP__RQ_PROBE;
    rq->cacheable = false;
    rq->state = MCP__RQ_QUEUED;
    bound_deadline(rq);
    c->handshake = rq;
    rq_enter(rq);
    send_round(rq); /* a failure finishes it, which fails the queued requests */
    (void)rq_leave(rq);
}

static void start_initialize(mcp_client *c)
{
    c->era = MCP__ERA_INITIALIZING;
    mcp_json_builder *b = NULL;
    mcp_status st = mcp_json_builder_create(c->alloc, &b);
    char *text = NULL;
    size_t len = 0;
    if (st == MCP_OK) {
        mcp_json_mut *params = mcp_json_mut_object(b);
        st = mcp_json_mut_obj_put(b, params, MCP_STR("protocolVersion"),
                                  mcp_json_mut_string(b, c->legacy_version));
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, params, MCP_STR("capabilities"),
                                      mcp_json_mut_parse(b, c->caps));
        }
        if (st == MCP_OK) {
            st = put_client_info(c, b, params, MCP_STR("clientInfo"));
        }
        if (st == MCP_OK) {
            st = mcp_json_mut_write(b, params, c->alloc, &text, &len);
        }
        mcp_json_builder_free(b);
    }
    if (st != MCP_OK) {
        c->era = MCP__ERA_UNKNOWN;
        release_queued(c, st);
        return;
    }
    start_internal(c, MCP__RQ_INIT, MCP_STR(MCP_METHOD_INITIALIZE), (mcp_str){text, len});
    mcp__free(c->alloc, text);
}

/* Starts the probe (or initialize) unless one is in flight. @p first: a queued request. */
static void begin_handshake(mcp_client *c, mcp_client_request *first)
{
    if (c->handshake != NULL || c->closing) {
        return;
    }
    if (!c->has_modern) {
        start_initialize(c);
        return;
    }
    c->era = MCP__ERA_PROBING;
    if (first != NULL && first->kind == MCP__RQ_USER &&
        str_is(first->method, MCP_METHOD_SERVER_DISCOVER)) {
        first->probe = true; /* the application's own discover is the probe */
        bound_deadline(first);
        c->handshake = first;
        send_round(first);
        return;
    }
    start_internal(c, MCP__RQ_PROBE, MCP_STR(MCP_METHOD_SERVER_DISCOVER), MCP_STR(""));
}

static bool pick_version(mcp_client *c, const mcp_json *supported, mcp_str *out);

static void probe_done(mcp_client_request *rq)
{
    mcp_client *c = rq->c;
    mcp_status st = rq->status;
    const mcp_json *supported = NULL;
    if (st == MCP_OK) {
        supported = mcp_json_obj_get(rq->result, MCP_STR("supportedVersions"));
    } else if (st == MCP_ERR_RPC && rq->error_code == MCP_RPC_UNSUPPORTED_PROTOCOL_VERSION) {
        supported =
            mcp_json_obj_get(mcp_json_obj_get(rq->error, MCP_STR("data")), MCP_STR("supported"));
    }
    bool discovered = st == MCP_OK && mcp_json_type_of(supported) == MCP_JSON_ARRAY;
    mcp_str chosen;
    if (mcp_json_type_of(supported) == MCP_JSON_ARRAY && pick_version(c, supported, &chosen)) {
        c->version = chosen;
        c->era = MCP__ERA_MODERN;
        if (discovered) {
            store_server(c, rq->result, true);
        }
        release_queued(c, MCP_OK);
        return;
    }
    /* Not a legacy signal: the connection failed, or the application gave up. */
    bool failed = st == MCP_ERR_CANCELLED || st == MCP_ERR_NO_MEMORY ||
                  st == MCP_ERR_INVALID_ARGUMENT || st == MCP_ERR_UNAUTHORIZED ||
                  ((st == MCP_ERR_IO || st == MCP_ERR_TIMEOUT) && c->http &&
                   (rq->http_status == 0 || rq->http_status >= 500)) ||
                  (st == MCP_ERR_IO && !c->http);
    if (!failed) {
        if (rq->kind == MCP__RQ_USER && !discovered) {
            rq->status = MCP_ERR_UNSUPPORTED; /* server/discover: not in the legacy era */
        }
        start_initialize(c);
        return;
    }
    c->era = MCP__ERA_UNKNOWN;
    if (st == MCP_ERR_CANCELLED) {
        begin_handshake(c, NULL); /* the application cancelled its discover: probe anew */
        if (c->handshake == NULL) {
            release_queued(c, MCP_ERR_CANCELLED);
        }
        return;
    }
    release_queued(c, st == MCP_OK ? MCP_ERR_PROTOCOL : st);
}

static void init_done(mcp_client_request *rq)
{
    mcp_client *c = rq->c;
    mcp_status st = rq->status;
    mcp_str version = {NULL, 0};
    if (st == MCP_OK) {
        mcp_str chosen = json_str(mcp_json_obj_get(rq->result, MCP_STR("protocolVersion")));
        for (size_t i = 0; i < c->version_count; i++) {
            if (version_is_legacy(c->versions[i]) && mcp_str_eq(chosen, c->versions[i])) {
                version = c->versions[i];
            }
        }
        if (mcp_json_type_of(mcp_json_obj_get(rq->result, MCP_STR("capabilities"))) !=
            MCP_JSON_OBJECT) {
            st = MCP_ERR_PROTOCOL;
        } else if (version.ptr == NULL) {
            mcp__client_warn(c, "the server chose an unsupported protocol version", chosen, NULL);
            c->refused = true; /* the application should disconnect */
            st = MCP_ERR_UNSUPPORTED;
        }
    } else if (st == MCP_ERR_RPC) {
        mcp__client_warn(c, "initialize failed",
                         json_str(mcp_json_obj_get(rq->error, MCP_STR("message"))), NULL);
        st = MCP_ERR_UNSUPPORTED;
    }
    if (st != MCP_OK) {
        c->era = MCP__ERA_UNKNOWN;
        release_queued(c, st);
        return;
    }
    c->version = version;
    c->era = MCP__ERA_LEGACY;
    store_server(c, rq->result, false);
    static const char note[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"" MCP_NOTIFICATION_INITIALIZED "\"}";
    st =
        send_text(c, MCP_STR(MCP_NOTIFICATION_INITIALIZED), (mcp_str){note, sizeof note - 1}, true);
    if (st != MCP_OK) {
        c->era = MCP__ERA_UNKNOWN;
        release_queued(c, st);
        return;
    }
    if (c->tr.session != NULL) {
        c->tr.session(c->tr.ctx, c->version);
    }
    release_queued(c, MCP_OK);
}

static void handshake_done(mcp_client_request *rq)
{
    if (rq->kind == MCP__RQ_INIT) {
        init_done(rq);
    } else {
        probe_done(rq);
    }
}

/* ------------------------------------------------------------------------- */
/* Typed starters                                                            */
/* ------------------------------------------------------------------------- */

static mcp_status start_built(mcp_client *c, const char *method, mcp_json_builder *b,
                              mcp_json_mut *params, const mcp_client_request_options *o,
                              mcp_client_request **out)
{
    char *text = NULL;
    size_t len = 0;
    const mcp_allocator *alloc = c->alloc; /* a callback may destroy the client */
    mcp_status st = mcp_json_mut_write(b, params, alloc, &text, &len);
    mcp_json_builder_free(b);
    if (st == MCP_OK) {
        st = mcp_client_request_start(c, mcp_str_from_cstr(method), (mcp_str){text, len}, o, out);
    }
    mcp__free(alloc, text);
    return st;
}

/* {key: value} plus an optional JSON object member. */
static mcp_status start_simple(mcp_client *c, const char *method, const char *key, mcp_str value,
                               const char *obj_key, mcp_str obj_text,
                               const mcp_client_request_options *o, mcp_client_request **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || out == NULL || (value.ptr == NULL && value.len != 0) ||
        (obj_text.ptr == NULL && obj_text.len != 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(c->alloc, &b));
    mcp_json_mut *params = mcp_json_mut_object(b);
    mcp_status st = MCP_OK;
    if (key != NULL && (value.len != 0 || obj_key != NULL)) {
        st = mcp_json_mut_obj_put(b, params, mcp_str_from_cstr(key), mcp_json_mut_string(b, value));
    }
    if (st == MCP_OK && obj_key != NULL && obj_text.len != 0) {
        mcp_json_mut *v = mcp_json_mut_parse(b, obj_text);
        st = mcp_json_mut_type_of(v) == MCP_JSON_OBJECT
                 ? mcp_json_mut_obj_put(b, params, mcp_str_from_cstr(obj_key), v)
                 : MCP_ERR_INVALID_ARGUMENT;
    }
    if (st != MCP_OK) {
        mcp_json_builder_free(b);
        return st == MCP_ERR_NO_MEMORY ? st : MCP_ERR_INVALID_ARGUMENT;
    }
    return start_built(c, method, b, params, o, out);
}

mcp_status mcp_client_discover(mcp_client *c, const mcp_client_request_options *o,
                               mcp_client_request **out)
{
    return mcp_client_request_start(c, MCP_STR(MCP_METHOD_SERVER_DISCOVER), MCP_STR(""), o, out);
}

mcp_status mcp_client_list_tools(mcp_client *c, mcp_str cursor, const mcp_client_request_options *o,
                                 mcp_client_request **out)
{
    return start_simple(c, MCP_METHOD_TOOLS_LIST, "cursor", cursor, NULL, MCP_STR(""), o, out);
}

mcp_status mcp_client_call_tool(mcp_client *c, mcp_str name, mcp_str arguments,
                                const mcp_client_request_options *o, mcp_client_request **out)
{
    if (name.len == 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, MCP_METHOD_TOOLS_CALL, "name", name, "arguments",
                        arguments.len != 0 ? arguments : MCP_STR("{}"), o, out);
}

mcp_status mcp_client_get_task(mcp_client *c, mcp_str task_id, const mcp_client_request_options *o,
                               mcp_client_request **out)
{
    if (task_id.len == 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, MCP_METHOD_TASKS_GET, "taskId", task_id, NULL, MCP_STR(""), o, out);
}

mcp_status mcp_client_update_task(mcp_client *c, mcp_str task_id, mcp_str input_responses,
                                  const mcp_client_request_options *o, mcp_client_request **out)
{
    if (task_id.len == 0 || input_responses.len == 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, MCP_METHOD_TASKS_UPDATE, "taskId", task_id, "inputResponses",
                        input_responses, o, out);
}

mcp_status mcp_client_cancel_task(mcp_client *c, mcp_str task_id,
                                  const mcp_client_request_options *o, mcp_client_request **out)
{
    if (task_id.len == 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, MCP_METHOD_TASKS_CANCEL, "taskId", task_id, NULL, MCP_STR(""), o, out);
}

mcp_status mcp_client_list_resources(mcp_client *c, mcp_str cursor,
                                     const mcp_client_request_options *o, mcp_client_request **out)
{
    return start_simple(c, MCP_METHOD_RESOURCES_LIST, "cursor", cursor, NULL, MCP_STR(""), o, out);
}

mcp_status mcp_client_list_resource_templates(mcp_client *c, mcp_str cursor,
                                              const mcp_client_request_options *o,
                                              mcp_client_request **out)
{
    return start_simple(c, MCP_METHOD_RESOURCES_TEMPLATES_LIST, "cursor", cursor, NULL, MCP_STR(""),
                        o, out);
}

mcp_status mcp_client_read_resource(mcp_client *c, mcp_str uri, const mcp_client_request_options *o,
                                    mcp_client_request **out)
{
    if (uri.len == 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, MCP_METHOD_RESOURCES_READ, "uri", uri, NULL, MCP_STR(""), o, out);
}

mcp_status mcp_client_list_prompts(mcp_client *c, mcp_str cursor,
                                   const mcp_client_request_options *o, mcp_client_request **out)
{
    return start_simple(c, MCP_METHOD_PROMPTS_LIST, "cursor", cursor, NULL, MCP_STR(""), o, out);
}

mcp_status mcp_client_get_prompt(mcp_client *c, mcp_str name, mcp_str arguments,
                                 const mcp_client_request_options *o, mcp_client_request **out)
{
    if (name.len == 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, MCP_METHOD_PROMPTS_GET, "name", name, "arguments", arguments, o, out);
}

mcp_status mcp_client_complete(mcp_client *c, bool prompt, mcp_str ref, mcp_str arg_name,
                               mcp_str arg_value, mcp_str context_arguments,
                               const mcp_client_request_options *o, mcp_client_request **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || out == NULL || ref.len == 0 || arg_name.len == 0 ||
        (arg_value.ptr == NULL && arg_value.len != 0) ||
        (context_arguments.ptr == NULL && context_arguments.len != 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(c->alloc, &b));
    mcp_json_mut *params = mcp_json_mut_object(b);
    mcp_json_mut *r = mcp_json_mut_object(b);
    mcp_json_mut *arg = mcp_json_mut_object(b);
    mcp_status st = mcp_json_mut_obj_put(
        b, r, MCP_STR("type"),
        mcp_json_mut_string(b, prompt ? MCP_STR("ref/prompt") : MCP_STR("ref/resource")));
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, r, prompt ? MCP_STR("name") : MCP_STR("uri"),
                                  mcp_json_mut_string(b, ref));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, params, MCP_STR("ref"), r);
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, arg, MCP_STR("name"), mcp_json_mut_string(b, arg_name));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, arg, MCP_STR("value"), mcp_json_mut_string(b, arg_value));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, params, MCP_STR("argument"), arg);
    }
    if (st == MCP_OK && context_arguments.len != 0) {
        mcp_json_mut *args = mcp_json_mut_parse(b, context_arguments);
        mcp_json_mut *ctx = mcp_json_mut_object(b);
        st = mcp_json_mut_type_of(args) == MCP_JSON_OBJECT
                 ? mcp_json_mut_obj_put(b, ctx, MCP_STR("arguments"), args)
                 : MCP_ERR_INVALID_ARGUMENT;
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, params, MCP_STR("context"), ctx);
        }
    }
    if (st != MCP_OK) {
        mcp_json_builder_free(b);
        return st == MCP_ERR_NO_MEMORY ? st : MCP_ERR_INVALID_ARGUMENT;
    }
    return start_built(c, MCP_METHOD_COMPLETION_COMPLETE, b, params, o, out);
}

mcp_status mcp_client_ping(mcp_client *c, const mcp_client_request_options *o,
                           mcp_client_request **out)
{
    return mcp_client_request_start(c, MCP_STR(MCP_METHOD_PING), MCP_STR(""), o, out);
}

mcp_status mcp_client_set_log_level(mcp_client *c, mcp_log_level level,
                                    const mcp_client_request_options *o, mcp_client_request **out)
{
    const char *name = mcp_log_level_name(level);
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || out == NULL || name == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    client_enter(c); /* on_deprecation may destroy the client */
    client_deprecated(c, MCP_DEPRECATION_LOGGING,
                      "the client sent logging/setLevel; servers should log to stderr or use "
                      "OpenTelemetry");
    mcp_status st = start_simple(c, MCP_METHOD_LOGGING_SET_LEVEL, "level", mcp_str_from_cstr(name),
                                 NULL, MCP_STR(""), o, out);
    (void)client_leave(c);
    return st;
}

mcp_status mcp_client_subscribe_resource(mcp_client *c, mcp_str uri,
                                         const mcp_client_request_options *o,
                                         mcp_client_request **out)
{
    if (uri.len == 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, MCP_METHOD_RESOURCES_SUBSCRIBE, "uri", uri, NULL, MCP_STR(""), o, out);
}

mcp_status mcp_client_unsubscribe_resource(mcp_client *c, mcp_str uri,
                                           const mcp_client_request_options *o,
                                           mcp_client_request **out)
{
    if (uri.len == 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, MCP_METHOD_RESOURCES_UNSUBSCRIBE, "uri", uri, NULL, MCP_STR(""), o, out);
}

mcp_status mcp_client_listen(mcp_client *c, const mcp_listen_filter *f,
                             const mcp_client_request_options *o, mcp_client_request **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || out == NULL || !MCP__OPTS_VALID(f, mcp_listen_filter)) {
        return c == NULL || out == NULL ? MCP_ERR_INVALID_ARGUMENT
                                        : MCP__OPTS_ERROR(f, mcp_listen_filter);
    }
    /* Only the struct_size bytes the caller has are read; later fields read as zero. */
    mcp_listen_filter full = MCP_LISTEN_FILTER_INIT;
    memcpy(&full, f, f->struct_size);
    f = &full;
    if ((f->resource_uri_count != 0 && f->resource_uris == NULL) ||
        (f->task_id_count != 0 && f->task_ids == NULL)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(c->alloc, &b));
    mcp_json_mut *params = mcp_json_mut_object(b);
    mcp_json_mut *n = mcp_json_mut_object(b);
    mcp_status st = MCP_OK;
    if (f->tools_list_changed) {
        st = mcp_json_mut_obj_put(b, n, MCP_STR("toolsListChanged"), mcp_json_mut_bool(b, true));
    }
    if (st == MCP_OK && f->prompts_list_changed) {
        st = mcp_json_mut_obj_put(b, n, MCP_STR("promptsListChanged"), mcp_json_mut_bool(b, true));
    }
    if (st == MCP_OK && f->resources_list_changed) {
        st =
            mcp_json_mut_obj_put(b, n, MCP_STR("resourcesListChanged"), mcp_json_mut_bool(b, true));
    }
    if (st == MCP_OK && f->resource_uri_count != 0) {
        mcp_json_mut *arr = mcp_json_mut_array(b);
        for (size_t i = 0; st == MCP_OK && i < f->resource_uri_count; i++) {
            st = mcp_json_mut_arr_push(b, arr, mcp_json_mut_string(b, f->resource_uris[i]));
        }
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, n, MCP_STR("resourceSubscriptions"), arr);
        }
    }
    if (st == MCP_OK && f->task_id_count != 0) {
        mcp_json_mut *arr = mcp_json_mut_array(b);
        for (size_t i = 0; st == MCP_OK && i < f->task_id_count; i++) {
            st = mcp_json_mut_arr_push(b, arr, mcp_json_mut_string(b, f->task_ids[i]));
        }
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, n, MCP_STR("taskIds"), arr);
        }
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, params, MCP_STR("notifications"), n);
    }
    if (st != MCP_OK) {
        mcp_json_builder_free(b);
        return st;
    }
    return start_built(c, MCP_METHOD_SUBSCRIPTIONS_LISTEN, b, params, o, out);
}

/* ------------------------------------------------------------------------- */
/* Inbound messages                                                          */
/* ------------------------------------------------------------------------- */

static mcp_client_request *find_sent(mcp_client *c, const mcp_json *id, uint64_t exchange)
{
    int64_t want = 0;
    bool by_id = json_int(id, &want);
    if (!by_id && exchange == 0) {
        return NULL;
    }
    for (mcp_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        if (rq->state != MCP__RQ_SENT) {
            continue;
        }
        if (by_id ? rq->id == want && (exchange == 0 || rq->exchange == exchange)
                  : rq->exchange == exchange) {
            return rq;
        }
    }
    return NULL;
}

/* Picks the most preferred of our modern versions that the server supports. */
static bool pick_version(mcp_client *c, const mcp_json *supported, mcp_str *out)
{
    for (size_t i = 0; i < c->version_count; i++) {
        if (version_is_legacy(c->versions[i])) {
            continue;
        }
        mcp_json_iter it;
        const mcp_json *v;
        if (!mcp_json_arr_iter_init(supported, &it)) {
            return false;
        }
        while ((v = mcp_json_arr_iter_next(&it)) != NULL) {
            if (mcp_str_eq(json_str(v), c->versions[i])) {
                *out = c->versions[i];
                return true;
            }
        }
    }
    return false;
}

static mcp_status start_task_rq(mcp_client_request *owner, const char *method, mcp_str responses,
                                bool wait);
static void ask_inputs(mcp_client_request *rq, mcp_json_doc *doc, const mcp_json *reqs);

static void complete_round(mcp_client_request *rq)
{
    mcp_client *c = rq->c;
    char *text = NULL;
    size_t len = 0;
    mcp_status st = mcp_json_mut_write(rq->ib, rq->answers, c->alloc, &text, &len);
    release_inputs(rq);
    if (st == MCP_OK && rq->task_id.len != 0) {
        st = start_task_rq(rq, MCP_METHOD_TASKS_UPDATE, (mcp_str){text, len}, true);
        mcp__free(c->alloc, text);
        text = NULL;
        if (st == MCP_OK) {
            return;
        }
    }
    if (st != MCP_OK) {
        mcp__free(c->alloc, text);
        finish(rq, st);
        return;
    }
    mcp__free(c->alloc, rq->input_responses);
    rq->input_responses = text;
    rq->input_responses_len = len;
    send_round(rq);
}

static mcp_client_input_fn input_handler(const mcp_client *c, mcp_str method)
{
    if (str_is(method, MCP_METHOD_ELICITATION_CREATE)) {
        return c->o.on_elicit;
    }
    if (str_is(method, MCP_METHOD_SAMPLING_CREATE_MESSAGE)) {
        return c->o.on_sample;
    }
    if (str_is(method, MCP_METHOD_ROOTS_LIST)) {
        return c->o.on_roots;
    }
    return NULL;
}

/* An input_required result: ask the application, then retry. Takes doc. */
static void handle_input(mcp_client_request *rq, mcp_json_doc *doc, const mcp_json *result)
{
    mcp_client *c = rq->c;
    rq->state = MCP__RQ_INPUT;
    rq->exchange = 0;
    const mcp_json *reqs = mcp_json_obj_get(result, MCP_STR("inputRequests"));
    const mcp_json *state = mcp_json_obj_get(result, MCP_STR("requestState"));
    bool reqs_ok = reqs == NULL || mcp_json_type_of(reqs) == MCP_JSON_OBJECT;
    bool state_ok = state == NULL || mcp_json_type_of(state) == MCP_JSON_STRING;
    if (!reqs_ok || !state_ok || (reqs == NULL && state == NULL)) {
        mcp_json_doc_free(doc);
        finish(rq, MCP_ERR_PROTOCOL);
        return;
    }
    if (rq->rounds >= c->o.max_input_rounds) {
        mcp_json_doc_free(doc);
        finish(rq, MCP_ERR_LIMIT_EXCEEDED);
        return;
    }
    rq->rounds++;
    /* requestState and inputResponses belong to this round only. */
    mcp__free(c->alloc, rq->request_state);
    rq->request_state = NULL;
    mcp__free(c->alloc, rq->input_responses);
    rq->input_responses = NULL;
    mcp_status st = MCP_OK;
    if (state != NULL) {
        st = dup_text(c->alloc, json_str(state), &rq->request_state, &rq->request_state_len);
    }
    size_t count = reqs != NULL ? mcp_json_size(reqs) : 0;
    if (st != MCP_OK || count == 0) {
        mcp_json_doc_free(doc);
        if (st != MCP_OK) {
            finish(rq, st);
        } else {
            send_round(rq);
        }
        return;
    }
    ask_inputs(rq, doc, reqs);
}

/*
 * Asks the application for each of @p reqs (an object of input requests in
 * doc, not empty) and completes the round once all are answered. Takes doc.
 */
static void ask_inputs(mcp_client_request *rq, mcp_json_doc *doc, const mcp_json *reqs)
{
    mcp_client *c = rq->c;
    mcp_status st = MCP_OK;
    size_t count = mcp_json_size(reqs);
    rq->state = MCP__RQ_INPUT;
    if (count > c->o.max_input_requests) {
        mcp_json_doc_free(doc);
        finish(rq, MCP_ERR_LIMIT_EXCEEDED);
        return;
    }
    rq->ir_doc = doc;
    rq->inputs = (mcp_client_input **)mcp__calloc(c->alloc, count, sizeof *rq->inputs);
    if (rq->inputs == NULL || mcp_json_builder_create(c->alloc, &rq->ib) != MCP_OK ||
        (rq->answers = mcp_json_mut_object(rq->ib)) == NULL) {
        finish(rq, MCP_ERR_NO_MEMORY);
        return;
    }
    mcp_json_iter it;
    const mcp_json *v;
    mcp_str key;
    (void)mcp_json_obj_iter_init(reqs, &it);
    for (size_t i = 0; i < count && (v = mcp_json_obj_iter_next(&it, &key)) != NULL; i++) {
        /* Each on its own: a held handle outlives the round (see release_inputs). */
        mcp_client_input *in = mcp__calloc(c->alloc, 1, sizeof *in);
        if (in == NULL) {
            finish(rq, MCP_ERR_NO_MEMORY);
            return;
        }
        rq->inputs[i] = in;
        in->c = c;
        in->rq = rq;
        in->key = key;
        in->method = json_str(mcp_json_obj_get(v, MCP_STR("method")));
        in->params = mcp_json_obj_get(v, MCP_STR("params"));
        rq->input_count++;
    }
    rq->inputs_pending = rq->input_count;
    rq_enter(rq);
    rq->asking = true;
    for (size_t i = 0; st == MCP_OK && i < rq->input_count && rq->state == MCP__RQ_INPUT; i++) {
        mcp_client_input *in = rq->inputs[i];
        mcp_client_input_fn fn = input_handler(c, in->method);
        if (fn == NULL) {
            mcp__client_warn(c, "cannot answer the input request", in->method, NULL);
            st = MCP_ERR_UNSUPPORTED;
            break;
        }
        st = fn(in, c->o.user);
        if (st == MCP_PENDING && !in->answered) {
            in->held = true; /* the application answers it later */
        }
        if (st == MCP_PENDING || (st == MCP_OK && in->answered)) {
            st = MCP_OK;
        } else if (st == MCP_OK) {
            st = MCP_ERR_INVALID_ARGUMENT; /* returned MCP_OK without answering */
        }
    }
    rq->asking = false;
    if (rq->state == MCP__RQ_INPUT && !rq->free_late) {
        if (st != MCP_OK) {
            finish(rq, st);
        } else if (rq->inputs_pending == 0) {
            complete_round(rq);
        }
    } else if (rq->state == MCP__RQ_DONE) {
        release_inputs(rq);
    }
    (void)rq_leave(rq);
}

/* ------------------------------------------------------------------------- */
/* Tasks extension: following a task to its end                              */
/* ------------------------------------------------------------------------- */

#define MCP__POLL_DEFAULT_MS 1000u
#define MCP__POLL_MAX_MS 3600000u
/* While the server notifies, polls only guard against a lost notification. */
#define MCP__POLL_NOTIFIED_MS 30000u

/*
 * Starts the engine's tasks/get, tasks/update (with @p responses) or
 * tasks/cancel for the task of @p owner. With @p wait the owner waits for it;
 * a send failure finishes it, which finishes the owner. Fails only if the
 * request cannot be built.
 */
static mcp_status start_task_rq(mcp_client_request *owner, const char *method, mcp_str responses,
                                bool wait)
{
    mcp_client *c = owner->c;
    mcp_json_builder *b = NULL;
    char *text = NULL;
    size_t len = 0;
    mcp_status st = mcp_json_builder_create(c->alloc, &b);
    if (st == MCP_OK) {
        mcp_json_mut *params = mcp_json_mut_object(b);
        st = mcp_json_mut_obj_put(b, params, MCP_STR("taskId"),
                                  mcp_json_mut_string(b, owner->task_id));
        if (st == MCP_OK && responses.len != 0) {
            st = mcp_json_mut_obj_put(b, params, MCP_STR("inputResponses"),
                                      mcp_json_mut_parse(b, responses));
        }
        if (st == MCP_OK) {
            st = mcp_json_mut_write(b, params, c->alloc, &text, &len);
        }
        mcp_json_builder_free(b);
    }
    mcp_client_request *r = NULL;
    if (st == MCP_OK) {
        st = rq_create(c, mcp_str_from_cstr(method), (mcp_str){text, len}, NULL, &r);
    }
    mcp__free(c->alloc, text);
    if (st != MCP_OK) {
        return st;
    }
    r->kind = MCP__RQ_TASK_OP;
    r->cacheable = false;
    if (wait) {
        r->owner = owner;
        owner->sub = r;
        owner->state = MCP__RQ_TASK;
        owner->poll_at = 0;
    }
    rq_enter(r);
    send_round(r);
    (void)rq_leave(r);
    return MCP_OK;
}

/* The request ends before its task did: cancel the task on the server. */
static void close_task(mcp_client_request *rq)
{
    if (!rq->task_open) {
        return;
    }
    rq->task_open = false;
    rq->poll_at = 0;
    if (!rq->c->destroying) {
        (void)start_task_rq(rq, MCP_METHOD_TASKS_CANCEL, MCP_STR(""), false);
    }
}

static void poll_now(mcp_client_request *rq)
{
    mcp_status st = start_task_rq(rq, MCP_METHOD_TASKS_GET, MCP_STR(""), true);
    if (st != MCP_OK) {
        finish(rq, st);
    }
}

static void schedule_poll(mcp_client_request *rq)
{
    uint32_t ms = rq->poll_ms;
    if (rq->task_notified && ms < MCP__POLL_NOTIFIED_MS) {
        ms = MCP__POLL_NOTIFIED_MS;
    }
    rq->state = MCP__RQ_TASK;
    rq->poll_at = mcp__client_now(rq->c) + ms;
    if (rq->poll_at == 0) {
        rq->poll_at = 1;
    }
}

static bool task_status_of(mcp_str s, mcp_task_status *out);

/* Waiting for the next poll (no tasks/ request in flight, no input being asked). */
static bool awaits_poll(const mcp_client_request *rq)
{
    return rq->state == MCP__RQ_TASK && rq->sub == NULL && rq->poll_at != 0;
}

/*
 * Subscribes to the task's notifications/tasks. They only prompt an early
 * tasks/get: a poll result is the one source of truth, so a late or
 * repeated notification can never answer an input request twice. Without
 * the subscription (refused, failed, or ended) the polls go on as before.
 */
static void start_task_listen(mcp_client_request *rq)
{
    mcp_client *c = rq->c;
    mcp_json_builder *b = NULL;
    char *text = NULL;
    size_t len = 0;
    mcp_status st = mcp_json_builder_create(c->alloc, &b);
    if (st == MCP_OK) {
        mcp_json_mut *params = mcp_json_mut_object(b);
        mcp_json_mut *n = mcp_json_mut_object(b);
        mcp_json_mut *ids = mcp_json_mut_array(b);
        st = mcp_json_mut_arr_push(b, ids, mcp_json_mut_string(b, rq->task_id));
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, n, MCP_STR("taskIds"), ids);
        }
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, params, MCP_STR("notifications"), n);
        }
        if (st == MCP_OK) {
            st = mcp_json_mut_write(b, params, c->alloc, &text, &len);
        }
        mcp_json_builder_free(b);
    }
    mcp_client_request *r = NULL;
    if (st == MCP_OK) {
        st = rq_create(c, MCP_STR(MCP_METHOD_SUBSCRIPTIONS_LISTEN), (mcp_str){text, len}, NULL, &r);
    }
    mcp__free(c->alloc, text);
    if (st != MCP_OK) {
        return; /* polls only */
    }
    r->kind = MCP__RQ_TASK_LISTEN;
    r->cacheable = false;
    r->deadline = 0; /* the task's request has the deadline */
    r->owner = rq;
    rq->listen = r;
    rq_enter(r);
    send_round(r); /* a failure finishes it: polls only */
    (void)rq_leave(r);
}

/* The engine's subscriptions/listen for a task ended: back to regular polls. */
static void task_listen_done(mcp_client_request *listen)
{
    mcp_client_request *rq = listen->owner;
    if (rq == NULL) {
        return;
    }
    listen->owner = NULL;
    rq->listen = NULL;
    if (rq->task_notified) {
        rq->task_notified = false;
        uint64_t at = mcp__client_now(rq->c) + rq->poll_ms;
        if (awaits_poll(rq) && at < rq->poll_at) {
            rq->poll_at = at != 0 ? at : 1;
        }
    }
}

/* Whether the JSON array @p arr holds the string @p s. */
static bool array_has(const mcp_json *arr, mcp_str s)
{
    mcp_json_iter it;
    const mcp_json *v;
    if (!mcp_json_arr_iter_init(arr, &it)) {
        return false;
    }
    while ((v = mcp_json_arr_iter_next(&it)) != NULL) {
        if (mcp_str_eq(json_str(v), s)) {
            return true;
        }
    }
    return false;
}

/* A notification on the engine's subscriptions/listen for a task. */
static void task_listen_note(mcp_client_request *listen, const mcp__rpc_msg *m)
{
    mcp_client_request *rq = listen->owner;
    if (rq == NULL || rq->state == MCP__RQ_DONE) {
        return;
    }
    if (str_is(m->method, MCP_NOTIFICATION_SUBSCRIPTIONS_ACKNOWLEDGED)) {
        const mcp_json *n = mcp_json_obj_get(m->params, MCP_STR("notifications"));
        if (!array_has(mcp_json_obj_get(n, MCP_STR("taskIds")), rq->task_id)) {
            drop_listen(rq); /* not offered: polls only */
            return;
        }
        rq->task_notified = true;
        if (awaits_poll(rq)) {
            schedule_poll(rq); /* at the slower pace */
        }
        return;
    }
    if (!str_is(m->method, MCP_NOTIFICATION_TASKS) ||
        !mcp_str_eq(json_str(mcp_json_obj_get(m->params, MCP_STR("taskId"))), rq->task_id) ||
        !awaits_poll(rq)) {
        return; /* a tasks/ request in flight shows the state anyway */
    }
    mcp_task_status status;
    if (task_status_of(json_str(mcp_json_obj_get(m->params, MCP_STR("status"))), &status) &&
        status == MCP_TASK_WORKING && rq->task_status == MCP_TASK_WORKING &&
        mcp_str_eq(json_str(mcp_json_obj_get(m->params, MCP_STR("statusMessage"))),
                   (mcp_str){rq->task_message, rq->task_message_len})) {
        return; /* nothing new */
    }
    rq_enter(rq);
    poll_now(rq);
    (void)rq_leave(rq);
}

static bool task_status_of(mcp_str s, mcp_task_status *out)
{
    static const char *const names[] = {"working", "input_required", "completed", "failed",
                                        "cancelled"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (str_is(s, names[i])) {
            *out = (mcp_task_status)(i + 1);
            return true;
        }
    }
    return false;
}

/* Reports a new status or message to on_task. Returns false if the request ended. */
static bool report_task(mcp_client_request *rq, mcp_task_status status, mcp_str message)
{
    if (status == rq->task_status &&
        mcp_str_eq(message, (mcp_str){rq->task_message, rq->task_message_len})) {
        return true;
    }
    rq->task_status = status;
    mcp__free(rq->c->alloc, rq->task_message);
    rq->task_message = NULL;
    rq->task_message_len = 0;
    if (message.len != 0 &&
        dup_text(rq->c->alloc, message, &rq->task_message, &rq->task_message_len) != MCP_OK) {
        finish(rq, MCP_ERR_NO_MEMORY);
        return false;
    }
    if (rq->o.on_task != NULL) {
        rq_enter(rq);
        rq->o.on_task(rq, rq->task_id, status, message, rq->o.user);
        if (!rq_leave(rq)) {
            return false;
        }
    }
    return rq->state != MCP__RQ_DONE;
}

/*
 * A Task object: from the CreateTaskResult, or (@p detailed) a tasks/get
 * result, which carries the input requests, the result or the error. Reports
 * it, then acts on its status. Takes doc.
 */
static void apply_task(mcp_client_request *rq, mcp_json_doc *doc, const mcp_json *task,
                       bool detailed)
{
    mcp_client *c = rq->c;
    rq->state = MCP__RQ_TASK;
    rq->exchange = 0;
    mcp_task_status status;
    const mcp_json *msg = mcp_json_obj_get(task, MCP_STR("statusMessage"));
    if (!task_status_of(json_str(mcp_json_obj_get(task, MCP_STR("status"))), &status) ||
        !mcp_str_eq(json_str(mcp_json_obj_get(task, MCP_STR("taskId"))), rq->task_id) ||
        (msg != NULL && mcp_json_type_of(msg) != MCP_JSON_STRING)) {
        mcp_json_doc_free(doc);
        finish(rq, MCP_ERR_PROTOCOL);
        return;
    }
    int64_t interval = 0;
    if (json_int(mcp_json_obj_get(task, MCP_STR("pollIntervalMs")), &interval) && interval > 0) {
        rq->poll_ms = interval > MCP__POLL_MAX_MS ? MCP__POLL_MAX_MS : (uint32_t)interval;
    }
    if (status != MCP_TASK_WORKING && status != MCP_TASK_INPUT_REQUIRED) {
        rq->task_open = false; /* terminal: nothing to cancel */
    }
    if (!report_task(rq, status, json_str(msg))) {
        mcp_json_doc_free(doc);
        return;
    }
    if (status == MCP_TASK_CANCELLED) {
        mcp_json_doc_free(doc);
        finish(rq, MCP_ERR_CANCELLED);
        return;
    }
    if (status == MCP_TASK_WORKING) {
        mcp_json_doc_free(doc);
        schedule_poll(rq);
        return;
    }
    if (!detailed) {
        /* The CreateTaskResult has no input requests, result or error: fetch them. */
        mcp_json_doc_free(doc);
        poll_now(rq);
        return;
    }
    if (status == MCP_TASK_INPUT_REQUIRED) {
        const mcp_json *reqs = mcp_json_obj_get(task, MCP_STR("inputRequests"));
        if (mcp_json_type_of(reqs) != MCP_JSON_OBJECT) {
            mcp_json_doc_free(doc);
            finish(rq, MCP_ERR_PROTOCOL);
        } else if (mcp_json_size(reqs) == 0) {
            mcp_json_doc_free(doc); /* answered meanwhile: look again later */
            schedule_poll(rq);
        } else if (rq->rounds >= c->o.max_input_rounds) {
            mcp_json_doc_free(doc);
            finish(rq, MCP_ERR_LIMIT_EXCEEDED);
        } else {
            rq->rounds++;
            ask_inputs(rq, doc, reqs);
        }
        return;
    }
    const char *field = status == MCP_TASK_COMPLETED ? "result" : "error";
    const mcp_json *v = mcp_json_obj_get(task, mcp_str_from_cstr(field));
    int64_t code = 0;
    if (mcp_json_type_of(v) != MCP_JSON_OBJECT ||
        (status == MCP_TASK_FAILED && !json_int(mcp_json_obj_get(v, MCP_STR("code")), &code))) {
        mcp_json_doc_free(doc);
        finish(rq, MCP_ERR_PROTOCOL);
        return;
    }
    mcp_json_doc_free(rq->doc);
    rq->doc = doc;
    if (status == MCP_TASK_COMPLETED) {
        rq->result = v;
        finish(rq, MCP_OK);
    } else {
        rq->error = v;
        rq->error_code = code;
        finish(rq, MCP_ERR_RPC);
    }
}

/* A CreateTaskResult for a tools/call. Takes doc. */
static void task_created(mcp_client_request *rq, mcp_json_doc *doc, const mcp_json *result)
{
    mcp_str id = json_str(mcp_json_obj_get(result, MCP_STR("taskId")));
    if (id.len == 0) {
        mcp_json_doc_free(doc);
        finish(rq, MCP_ERR_PROTOCOL);
        return;
    }
    rq->task_id = mcp_arena_strdup(rq->arena, id);
    if (rq->task_id.ptr == NULL) {
        mcp_json_doc_free(doc);
        finish(rq, MCP_ERR_NO_MEMORY);
        return;
    }
    rq->task_open = true;
    rq->poll_ms = MCP__POLL_DEFAULT_MS;
    mcp_task_status status;
    if (task_status_of(json_str(mcp_json_obj_get(result, MCP_STR("status"))), &status) &&
        (status == MCP_TASK_WORKING || status == MCP_TASK_INPUT_REQUIRED)) {
        start_task_listen(rq);
    }
    apply_task(rq, doc, result, false);
}

/* The engine's tasks/get or tasks/update for a task ended. */
static void task_sub_done(mcp_client_request *sub)
{
    mcp_client_request *rq = sub->owner;
    if (rq == NULL) {
        return; /* tasks/cancel, or the owner gave up */
    }
    sub->owner = NULL;
    rq->sub = NULL;
    rq_enter(rq);
    if (sub->status == MCP_ERR_RPC) {
        /* For example the task expired: the request fails with the server's error. */
        mcp_json_doc_free(rq->doc);
        rq->doc = sub->doc;
        sub->doc = NULL;
        rq->error = sub->error;
        rq->error_code = sub->error_code;
        finish(rq, MCP_ERR_RPC);
    } else if (sub->status != MCP_OK) {
        rq->http_status = sub->http_status;
        finish(rq, sub->status);
    } else if (str_is(sub->method, MCP_METHOD_TASKS_GET)) {
        mcp_json_doc *doc = sub->doc;
        sub->doc = NULL;
        apply_task(rq, doc, sub->result, true);
    } else {
        poll_now(rq); /* tasks/update accepted: look at the task again */
    }
    (void)rq_leave(rq);
}

/* Sends the first tasks/get that is due; returns false if none is. */
static bool poll_one(mcp_client *c, uint64_t now)
{
    for (mcp_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        if (rq->state == MCP__RQ_TASK && rq->sub == NULL && rq->poll_at != 0 &&
            now >= rq->poll_at) {
            rq_enter(rq);
            poll_now(rq);
            (void)rq_leave(rq);
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------------- */
/* HeaderMismatch: refresh the tool list, then retry tools/call once         */
/* ------------------------------------------------------------------------- */

/* Pages of tools/list fetched while looking for the tool. */
#define MCP__REFRESH_PAGES 32u

/* Fetches a tools/list page for @p owner. On failure the HeaderMismatch error stands. */
static void start_refresh(mcp_client_request *owner, mcp_str cursor)
{
    mcp_client *c = owner->c;
    mcp_json_builder *b = NULL;
    char *text = NULL;
    size_t len = 0;
    mcp_status st = mcp_json_builder_create(c->alloc, &b);
    if (st == MCP_OK) {
        mcp_json_mut *params = mcp_json_mut_object(b);
        if (cursor.len != 0) {
            st = mcp_json_mut_obj_put(b, params, MCP_STR("cursor"), mcp_json_mut_string(b, cursor));
        }
        if (st == MCP_OK) {
            st = mcp_json_mut_write(b, params, c->alloc, &text, &len);
        }
        mcp_json_builder_free(b);
    }
    mcp_client_request *r = NULL;
    if (st == MCP_OK) {
        st = rq_create(c, MCP_STR(MCP_METHOD_TOOLS_LIST), (mcp_str){text, len}, NULL, &r);
    }
    mcp__free(c->alloc, text);
    if (st != MCP_OK) {
        finish(owner, MCP_ERR_RPC);
        return;
    }
    r->kind = MCP__RQ_REFRESH;
    r->cacheable = false;
    r->owner = owner;
    owner->sub = r;
    owner->refresh_pages++;
    rq_enter(r);
    send_round(r); /* a failure finishes it, which finishes the owner */
    (void)rq_leave(r);
}

/* A refresh page completed: fetch the next one, or retry the tools/call. */
static void refresh_done(mcp_client_request *refresh)
{
    mcp_client_request *owner = refresh->owner;
    if (owner == NULL) {
        return;
    }
    mcp_client *c = owner->c;
    refresh->owner = NULL;
    owner->sub = NULL;
    rq_enter(owner);
    if (refresh->status != MCP_OK) {
        finish(owner, MCP_ERR_RPC);
    } else {
        mcp_str cursor = json_str(mcp_json_obj_get(refresh->result, MCP_STR("nextCursor")));
        if (cursor.len != 0 && mcp__tools_find(c, owner->name) == NULL &&
            owner->refresh_pages < MCP__REFRESH_PAGES) {
            start_refresh(owner, cursor);
        } else {
            mcp_json_doc_free(owner->doc);
            owner->doc = NULL;
            owner->error = NULL;
            owner->error_code = 0;
            send_round(owner);
        }
    }
    (void)rq_leave(owner);
}

/* A response to the request's current round. Takes doc. */
static void handle_response(mcp_client_request *rq, mcp_json_doc *doc, const mcp__rpc_msg *m)
{
    mcp_client *c = rq->c;
    if (m->kind == MCP__RPC_ERROR) {
        int64_t code = 0;
        (void)json_int(mcp_json_obj_get(m->error, MCP_STR("code")), &code);
        mcp_str chosen;
        const mcp_json *data = mcp_json_obj_get(m->error, MCP_STR("data"));
        if (code == MCP_RPC_UNSUPPORTED_PROTOCOL_VERSION && !rq->legacy &&
            rq->version_retries == 0 &&
            pick_version(c, mcp_json_obj_get(data, MCP_STR("supported")), &chosen)) {
            mcp_json_doc_free(doc);
            c->version = chosen;
            rq->version_retries++;
            rq->exchange = 0;
            send_round(rq);
            return;
        }
        mcp_json_doc_free(rq->doc);
        rq->doc = doc;
        rq->error = m->error;
        rq->error_code = code;
        if (code == MCP_RPC_HEADER_MISMATCH && c->http && !rq->legacy && rq->kind == MCP__RQ_USER &&
            !rq->header_retried && str_is(rq->method, MCP_METHOD_TOOLS_CALL)) {
            /* The tool's x-mcp-header parameters may have changed (spec SHOULD). */
            rq->header_retried = true;
            rq->exchange = 0;
            rq->state = MCP__RQ_REFRESHING;
            mcp__cache_invalidate(c, MCP_STR(MCP_METHOD_TOOLS_LIST), MCP_STR(""));
            start_refresh(rq, MCP_STR(""));
            return;
        }
        finish(rq, MCP_ERR_RPC);
        return;
    }
    if (mcp_json_type_of(m->result) != MCP_JSON_OBJECT) {
        mcp_json_doc_free(doc);
        finish(rq, MCP_ERR_PROTOCOL);
        return;
    }
    const mcp_json *rt = mcp_json_obj_get(m->result, MCP_STR("resultType"));
    mcp_str type = rt != NULL ? json_str(rt) : MCP_STR(MCP_RESULT_TYPE_COMPLETE);
    if (str_is(type, MCP_RESULT_TYPE_INPUT_REQUIRED)) {
        if (rq->legacy) {
            /* Not in this era: the answers could not be sent. */
            mcp_json_doc_free(doc);
            finish(rq, MCP_ERR_PROTOCOL);
            return;
        }
        handle_input(rq, doc, m->result);
        return;
    }
    if (str_is(type, MCP_RESULT_TYPE_TASK) && c->o.tasks && rq->kind == MCP__RQ_USER &&
        !rq->legacy && rq->task_id.len == 0 && str_is(rq->method, MCP_METHOD_TOOLS_CALL)) {
        task_created(rq, doc, m->result);
        return;
    }
    rq->doc = doc;
    rq->result = m->result;
    if (str_is(type, MCP_RESULT_TYPE_TASK) && c->tasks_declared && !c->o.tasks) {
        finish(rq, MCP_OK); /* the application drives its tasks itself */
        return;
    }
    if (!str_is(type, MCP_RESULT_TYPE_COMPLETE)) {
        finish(rq, MCP_ERR_UNSUPPORTED);
        return;
    }
    mcp_status st = MCP_OK;
    if (c->http && !rq->legacy && str_is(rq->method, MCP_METHOD_TOOLS_LIST)) {
        st = mcp__tools_filter(c, rq);
    }
    if (!rq->legacy && !rq->probe && str_is(rq->method, MCP_METHOD_SERVER_DISCOVER)) {
        store_server(c, rq->result, true);
    }
    if (st == MCP_OK && rq->cacheable && rq->rounds == 0) {
        mcp_str key = cache_key(rq);
        if (key.ptr != NULL) {
            mcp__cache_put(c, key,
                           str_is(rq->method, MCP_METHOD_RESOURCES_READ) ? rq->name : MCP_STR(""),
                           rq->auth, rq->result);
        }
    }
    finish(rq, st);
}

static void invalidate_for(mcp_client *c, mcp_str method, const mcp_json *params)
{
    if (str_is(method, MCP_NOTIFICATION_TOOLS_LIST_CHANGED)) {
        mcp__cache_invalidate(c, MCP_STR(MCP_METHOD_TOOLS_LIST), MCP_STR(""));
    } else if (str_is(method, MCP_NOTIFICATION_PROMPTS_LIST_CHANGED)) {
        mcp__cache_invalidate(c, MCP_STR(MCP_METHOD_PROMPTS_LIST), MCP_STR(""));
    } else if (str_is(method, MCP_NOTIFICATION_RESOURCES_LIST_CHANGED)) {
        mcp__cache_invalidate(c, MCP_STR(MCP_METHOD_RESOURCES_LIST), MCP_STR(""));
        mcp__cache_invalidate(c, MCP_STR(MCP_METHOD_RESOURCES_TEMPLATES_LIST), MCP_STR(""));
    } else if (str_is(method, MCP_NOTIFICATION_RESOURCES_UPDATED)) {
        mcp_str uri = json_str(mcp_json_obj_get(params, MCP_STR("uri")));
        if (uri.ptr != NULL) {
            mcp__cache_invalidate(c, MCP_STR(MCP_METHOD_RESOURCES_READ), uri);
        }
    }
}

static bool same_id(const mcp_json *a, const mcp_json *b)
{
    int64_t x = 0;
    int64_t y = 0;
    if (json_int(a, &x) && json_int(b, &y)) {
        return x == y;
    }
    mcp_str sa = json_str(a);
    mcp_str sb = json_str(b);
    return sa.ptr != NULL && sb.ptr != NULL && mcp_str_eq(sa, sb);
}

/*
 * The server ended one of the client's subscriptions/listen. A modern server
 * may cancel nothing else, and a legacy one only its own requests.
 */
static void listen_cancelled(mcp_client *c, uint64_t exchange, const mcp_json *params)
{
    const mcp_json *id = mcp_json_obj_get(params, MCP_STR("requestId"));
    int64_t n = 0;
    mcp_client_request *rq = json_int(id, &n) ? find_sent(c, id, exchange) : NULL;
    if (rq == NULL || rq->legacy || !str_is(rq->method, MCP_METHOD_SUBSCRIPTIONS_LISTEN)) {
        return;
    }
    if (c->http && c->tr.cancel != NULL) {
        c->tr.cancel(c->tr.ctx, rq->exchange);
    }
    rq->exchange = 0;
    finish(rq, MCP_ERR_CANCELLED);
}

static void handle_notification(mcp_client *c, uint64_t exchange, const mcp__rpc_msg *m)
{
    invalidate_for(c, m->method, m->params);
    if (str_is(m->method, MCP_NOTIFICATION_CANCELLED)) {
        const mcp_json *id = mcp_json_obj_get(m->params, MCP_STR("requestId"));
        for (mcp_client_input *in = c->server_inputs; in != NULL; in = in->next) {
            if (same_id(in->id, id)) {
                in->cancelled = true; /* its answer is no longer wanted */
            }
        }
    }
    mcp_client_request *rq = NULL;
    if (str_is(m->method, MCP_NOTIFICATION_PROGRESS)) {
        int64_t token = 0;
        if (!json_int(mcp_json_obj_get(m->params, MCP_STR("progressToken")), &token) ||
            token == 0) {
            return;
        }
        for (rq = c->live; rq != NULL; rq = rq->next) {
            if (rq->progress_token == token && rq->state != MCP__RQ_DONE) {
                break;
            }
        }
        if (rq != NULL && rq->o.on_progress != NULL) {
            double progress = 0;
            double total = -1;
            if (mcp_json_get_double(mcp_json_obj_get(m->params, MCP_STR("progress")), &progress) !=
                MCP_OK) {
                progress = 0;
            }
            const mcp_json *t = mcp_json_obj_get(m->params, MCP_STR("total"));
            if (t != NULL && mcp_json_get_double(t, &total) != MCP_OK) {
                total = -1;
            }
            mcp_str message = json_str(mcp_json_obj_get(m->params, MCP_STR("message")));
            rq_enter(rq);
            rq->o.on_progress(rq, progress, total, message, rq->o.user);
            (void)rq_leave(rq);
        }
        return;
    }
    if (exchange != 0) {
        for (rq = c->live; rq != NULL; rq = rq->next) {
            if (rq->exchange == exchange && rq->state == MCP__RQ_SENT) {
                break;
            }
        }
    }
    if (rq == NULL) {
        const mcp_json *meta = mcp_json_obj_get(m->params, MCP_STR("_meta"));
        int64_t sid = 0;
        if (json_int(mcp_json_obj_get(meta, MCP_STR(MCP_META_SUBSCRIPTION_ID)), &sid)) {
            for (rq = c->live; rq != NULL; rq = rq->next) {
                if (rq->id == sid && rq->state == MCP__RQ_SENT &&
                    str_is(rq->method, MCP_METHOD_SUBSCRIPTIONS_LISTEN)) {
                    break;
                }
            }
        }
    }
    if (rq != NULL && rq->kind == MCP__RQ_TASK_LISTEN) {
        rq_enter(rq);
        task_listen_note(rq, m);
        (void)rq_leave(rq);
    } else if (rq != NULL && rq->o.on_notification != NULL) {
        rq_enter(rq);
        rq->o.on_notification(c, rq, m->method, m->params, rq->o.user);
        (void)rq_leave(rq);
    } else if (c->o.on_notification != NULL) {
        /* Not the engine's own requests, nor one the application freed. */
        bool user = rq != NULL && rq->kind == MCP__RQ_USER;
        c->o.on_notification(c, user ? rq : NULL, m->method, m->params, c->o.user);
    }
    if (str_is(m->method, MCP_NOTIFICATION_CANCELLED)) {
        listen_cancelled(c, exchange, m->params);
    }
}

/* ---- Requests from a legacy-era server ---------------------------------- */

static void server_input_free(mcp_client_input *in)
{
    mcp_client *c = in->c;
    if (in->prev != NULL) {
        in->prev->next = in->next;
    } else if (c->server_inputs == in) {
        c->server_inputs = in->next;
    }
    if (in->next != NULL) {
        in->next->prev = in->prev;
    }
    mcp_json_doc_free(in->doc);
    mcp__free(c->alloc, in);
}

/* Sends the response to a request from the server: result (JSON text) or an error. */
static mcp_status reply_to_server(mcp_client *c, const mcp_json *id, mcp_str result, int64_t code,
                                  mcp_str message)
{
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(c->alloc, &b));
    mcp_json_mut *msg;
    if (result.ptr != NULL) {
        mcp_json_mut *r = mcp_json_mut_parse(b, result);
        msg = mcp_json_mut_type_of(r) == MCP_JSON_OBJECT ? mcp__rpc_result(b, id, r) : NULL;
    } else {
        msg = mcp__rpc_error(b, id, code, message, NULL);
    }
    char *text = NULL;
    size_t len = 0;
    mcp_status st = msg != NULL ? mcp_json_mut_write(b, msg, c->alloc, &text, &len)
                    : mcp_json_builder_status(b) == MCP_ERR_NO_MEMORY ? MCP_ERR_NO_MEMORY
                                                                      : MCP_ERR_INVALID_ARGUMENT;
    mcp_json_builder_free(b);
    if (st == MCP_OK) {
        /* Like initialize, a reply before initialized carries no protocol version. */
        st = send_text(c, MCP_STR(""), (mcp_str){text, len}, c->era != MCP__ERA_INITIALIZING);
    }
    mcp__free(c->alloc, text);
    return st;
}

static mcp_status fail_server_input(mcp_client_input *in, mcp_status status)
{
    in->answered = true;
    if (in->cancelled) {
        return MCP_OK;
    }
    bool unsupported = status == MCP_ERR_UNSUPPORTED;
    return reply_to_server(in->c, in->id, (mcp_str){NULL, 0},
                           unsupported ? MCP_RPC_METHOD_NOT_FOUND : MCP_RPC_INTERNAL_ERROR,
                           unsupported ? MCP_STR("Method not found")
                                       : mcp_str_from_cstr(mcp_status_str(status)));
}

/* Takes doc. Before initialized a server may only ping (2025-11-25 lifecycle). */
static mcp_status answer_before_init(mcp_client *c, mcp_json_doc *doc, const mcp__rpc_msg *m)
{
    mcp_status st = MCP_OK;
    if (m->id != NULL && str_is(m->method, MCP_METHOD_PING)) {
        st = reply_to_server(c, m->id, MCP_STR("{}"), 0, MCP_STR(""));
    } else if (m->id != NULL) {
        mcp__client_warn(c, "refused a request from the server before initialized", m->method,
                         NULL);
        st = reply_to_server(c, m->id, (mcp_str){NULL, 0}, MCP_RPC_METHOD_NOT_FOUND,
                             MCP_STR("Method not found"));
    }
    mcp_json_doc_free(doc);
    return st == MCP_ERR_NO_MEMORY ? st : MCP_OK;
}

/* Takes doc. */
static mcp_status handle_server_request(mcp_client *c, uint64_t exchange, mcp_json_doc *doc,
                                        const mcp__rpc_msg *m)
{
    if (m->id == NULL) {
        mcp_json_doc_free(doc);
        return MCP_OK;
    }
    if (str_is(m->method, MCP_METHOD_PING)) {
        mcp_status st = reply_to_server(c, m->id, MCP_STR("{}"), 0, MCP_STR(""));
        mcp_json_doc_free(doc);
        return st == MCP_ERR_NO_MEMORY ? st : MCP_OK;
    }
    mcp_client_input_fn fn = input_handler(c, m->method);
    if (fn == NULL) {
        mcp__client_warn(c, "cannot answer the request from the server", m->method, NULL);
        mcp_status st = reply_to_server(c, m->id, (mcp_str){NULL, 0}, MCP_RPC_METHOD_NOT_FOUND,
                                        MCP_STR("Method not found"));
        mcp_json_doc_free(doc);
        return st == MCP_ERR_NO_MEMORY ? st : MCP_OK;
    }
    mcp_client_input *in = mcp__calloc(c->alloc, 1, sizeof *in);
    if (in == NULL) {
        mcp_json_doc_free(doc);
        return MCP_ERR_NO_MEMORY;
    }
    in->c = c;
    in->legacy = true;
    in->doc = doc;
    in->id = m->id;
    in->key = MCP_STR("");
    in->method = m->method;
    in->params = m->params;
    if (exchange != 0) {
        for (mcp_client_request *rq = c->live; rq != NULL; rq = rq->next) {
            if (rq->state == MCP__RQ_SENT && rq->exchange == exchange) {
                in->rq = rq;
            }
        }
    }
    in->next = c->server_inputs;
    if (c->server_inputs != NULL) {
        c->server_inputs->prev = in;
    }
    c->server_inputs = in;
    in->in_callback = true;
    mcp_status st = fn(in, c->o.user);
    in->in_callback = false;
    if (st == MCP_PENDING && !in->answered) {
        return MCP_OK; /* answered later */
    }
    if (!in->answered) {
        (void)fail_server_input(in,
                                st == MCP_OK || st == MCP_PENDING ? MCP_ERR_INVALID_ARGUMENT : st);
    }
    server_input_free(in);
    return MCP_OK;
}

/* Takes doc, which holds one message. */
static mcp_status deliver_one(mcp_client *c, uint64_t exchange, mcp_json_doc *doc)
{
    mcp__rpc_msg m;
    mcp__rpc_classify(mcp_json_doc_root(doc), &m);
    switch (m.kind) {
    case MCP__RPC_RESULT:
    case MCP__RPC_ERROR: {
        /* An error with a null id answers the exchange's request, if it has one. */
        mcp_client_request *rq = find_sent(c, m.id, exchange);
        if (rq == NULL) {
            mcp_str why = {NULL, 0};
            if (m.kind == MCP__RPC_ERROR && m.id == NULL) {
                if (mcp_json_get_string(mcp_json_obj_get(m.error, MCP_STR("message")), &why) !=
                    MCP_OK) {
                    why = (mcp_str){NULL, 0};
                }
                mcp__client_warn(c, "the server reported an error without an id", why, NULL);
            }
            mcp_json_doc_free(doc);
            return MCP_OK; /* late or unknown: the request is gone */
        }
        handle_response(rq, doc, &m);
        return MCP_OK;
    }
    case MCP__RPC_NOTIFICATION:
        handle_notification(c, exchange, &m);
        break;
    case MCP__RPC_REQUEST:
        if (c->era == MCP__ERA_LEGACY) {
            return handle_server_request(c, exchange, doc, &m);
        }
        if (c->era == MCP__ERA_INITIALIZING) {
            return answer_before_init(c, doc, &m);
        }
        mcp__client_warn(c, "ignored a request from the server", m.method, NULL);
        break;
    case MCP__RPC_INVALID:
    default:
        mcp__client_warn(c, "dropped an invalid message", (mcp_str){NULL, 0}, m.reason);
        break;
    }
    mcp_json_doc_free(doc);
    return MCP_OK;
}

/* Delivers the messages of a batch in order. Each gets a document of its own to keep. */
static mcp_status deliver_batch(mcp_client *c, uint64_t exchange, const mcp_json *messages)
{
    mcp_json_iter it;
    const mcp_json *m;
    if (!mcp_json_arr_iter_init(messages, &it)) {
        return MCP_OK;
    }
    while (!c->closing && (m = mcp_json_arr_iter_next(&it)) != NULL) {
        char *text = NULL;
        size_t len = 0;
        mcp_json_doc *doc = NULL;
        mcp_status st = mcp_json_write(m, c->alloc, &text, &len);
        if (st == MCP_OK) {
            st = mcp__client_reparse(c, (mcp_str){text, len}, &doc);
            mcp_free(c->alloc, text);
        }
        if (st == MCP_OK) {
            st = deliver_one(c, exchange, doc);
        }
        if (st == MCP_ERR_NO_MEMORY) {
            return st;
        }
    }
    return MCP_OK;
}

static mcp_status deliver(mcp_client *c, uint64_t exchange, mcp_str message)
{
    mcp_json_doc *doc = NULL;
    mcp_status st = mcp_json_parse(message.ptr, message.len, &c->limits, c->alloc, &doc, NULL);
    if (st == MCP_ERR_NO_MEMORY) {
        return st;
    }
    if (st != MCP_OK) {
        mcp__client_warn(c, "dropped a malformed message", (mcp_str){NULL, 0}, mcp_status_str(st));
        return MCP_OK;
    }
    /* Only revision 2025-03-26 has batches; anywhere else an array is an invalid message. */
    if (mcp_json_size(mcp_json_doc_root(doc)) != 0 &&
        mcp_json_type_of(mcp_json_doc_root(doc)) == MCP_JSON_ARRAY && c->era == MCP__ERA_LEGACY &&
        str_is(c->version, MCP_PROTOCOL_2025_03_26)) {
        st = deliver_batch(c, exchange, mcp_json_doc_root(doc));
        mcp_json_doc_free(doc);
        return st;
    }
    return deliver_one(c, exchange, doc);
}

mcp_status mcp_client_deliver(mcp_client *c, uint64_t exchange, mcp_str message)
{
    if (c == NULL || (message.ptr == NULL && message.len != 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (c->closing) {
        return MCP_OK; /* destroyed by a callback: nobody wants it */
    }
    client_enter(c);
    mcp_status st = deliver(c, exchange, message);
    (void)client_leave(c);
    return st;
}

static void exchange_end(mcp_client *c, uint64_t exchange, mcp_status status, int http_status)
{
    mcp_client_request *rq = find_sent(c, NULL, exchange);
    if (rq == NULL) {
        return;
    }
    rq->http_status = http_status;
    rq->exchange = 0;
    /* The session expired: start a new one and send the request again, once. */
    if (http_status == 404 && rq->legacy && rq->kind == MCP__RQ_USER && rq->reinits == 0 &&
        c->era == MCP__ERA_LEGACY) {
        rq->reinits++;
        rq->state = MCP__RQ_QUEUED;
        if (c->tr.session != NULL) {
            c->tr.session(c->tr.ctx, MCP_STR(""));
        }
        rq_enter(rq);
        start_initialize(c);
        (void)rq_leave(rq);
        return;
    }
    /* Another request saw the same expiry first: wait for its new session. */
    if (http_status == 404 && rq->legacy && rq->kind == MCP__RQ_USER && rq->reinits == 0 &&
        c->era == MCP__ERA_INITIALIZING) {
        rq->reinits++;
        rq->state = MCP__RQ_QUEUED;
        return;
    }
    finish(rq, status != MCP_OK ? status : MCP_ERR_IO);
}

void mcp_client_exchange_end(mcp_client *c, uint64_t exchange, mcp_status status, int http_status)
{
    if (c == NULL || exchange == 0) {
        return;
    }
    client_enter(c);
    exchange_end(c, exchange, status, http_status);
    (void)client_leave(c);
}

bool mcp_client_exchange_pending(const mcp_client *c, uint64_t exchange)
{
    if (c == NULL || exchange == 0) {
        return false;
    }
    for (const mcp_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        if (rq->state == MCP__RQ_SENT && rq->exchange == exchange) {
            return true;
        }
    }
    return false;
}

/* Completes the first request in flight that matches; returns false if none. */
static bool fail_one(mcp_client *c, mcp_status st, uint64_t now)
{
    for (mcp_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        if (rq->state == MCP__RQ_DONE || rq->asking) {
            continue;
        }
        if (now != 0 && (rq->deadline == 0 || now < rq->deadline)) {
            continue;
        }
        if (now != 0) {
            abandon_round(rq);
        }
        rq->exchange = 0;
        finish(rq, st);
        return true;
    }
    return false;
}

void mcp_client_transport_closed(mcp_client *c, mcp_status status)
{
    if (c == NULL) {
        return;
    }
    client_enter(c);
    while (fail_one(c, status != MCP_OK ? status : MCP_ERR_IO, 0)) {
    }
    (void)client_leave(c);
}

static void expire(mcp_client *c)
{
    uint64_t now = mcp__client_now(c);
    if (now == 0) {
        now = 1;
    }
    while (fail_one(c, MCP_ERR_TIMEOUT, now)) {
    }
    while (poll_one(c, now)) {
    }
}

/* Milliseconds until the nearest deadline, capped by want (-1: none). */
static int next_timeout(mcp_client *c, int want)
{
    uint64_t now = mcp__client_now(c);
    int t = want;
    for (mcp_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        uint64_t at = rq->deadline;
        if (rq->state == MCP__RQ_TASK && rq->sub == NULL && rq->poll_at != 0 &&
            (at == 0 || rq->poll_at < at)) {
            at = rq->poll_at;
        }
        if (rq->state == MCP__RQ_DONE || at == 0) {
            continue;
        }
        uint64_t left = at > now ? at - now : 0;
        int l = left > 0x7fffffff ? 0x7fffffff : (int)left;
        if (t < 0 || l < t) {
            t = l;
        }
    }
    return t;
}

mcp_status mcp_client_poll(mcp_client *c, int timeout_ms)
{
    if (c == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (c->tr.poll == NULL) {
        return MCP_ERR_UNSUPPORTED;
    }
    client_enter(c);
    mcp_status st = c->tr.poll(c->tr.ctx, next_timeout(c, timeout_ms));
    if (st != MCP_OK) {
        mcp_client_transport_closed(c, st);
    }
    expire(c);
    (void)client_leave(c);
    return st;
}

mcp_status mcp_client_poll_fds(mcp_client *c, mcp_poll_fd *fds, size_t cap, size_t *count,
                               int *timeout_ms)
{
    if (count != NULL) {
        *count = 0;
    }
    if (timeout_ms != NULL) {
        *timeout_ms = 0;
    }
    if (c == NULL || count == NULL || timeout_ms == NULL || (cap != 0 && fds == NULL)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (c->tr.fds == NULL) {
        return MCP_ERR_UNSUPPORTED;
    }
    size_t n = 0;
    int wait = -1;
    mcp_status st = c->tr.fds(c->tr.ctx, fds, cap, &n, &wait);
    if (st != MCP_OK) {
        return st;
    }
    *count = n;
    if (n > cap) {
        return MCP_ERR_BUFFER_TOO_SMALL;
    }
    *timeout_ms = next_timeout(c, wait < -1 ? -1 : wait);
    return MCP_OK;
}

/* Only the application can move the request on: it holds an input handle of the round, or
   is in one of the round's callbacks. */
static bool needs_input(const mcp_client_request *rq)
{
    return rq->state == MCP__RQ_INPUT && (rq->asking || rq->inputs_pending != 0);
}

mcp_status mcp_client_wait(mcp_client_request *rq)
{
    if (rq == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_client *c = rq->c;
    client_enter(c);
    rq_enter(rq);
    bool held = false;
    while (rq->state != MCP__RQ_DONE && !c->closing) {
        if (needs_input(rq)) {
            expire(c); /* a timeout that has passed still counts */
            held = needs_input(rq);
            if (held) {
                break;
            }
            continue;
        }
        if (c->tr.poll == NULL) {
            mcp_client_request_cancel(rq);
            break;
        }
        mcp_status st = mcp_client_poll(c, -1);
        if (st != MCP_OK && rq->state != MCP__RQ_DONE) {
            finish(rq, st);
        }
    }
    mcp_status st = held || rq->status != MCP_PENDING ? rq->status : MCP_ERR_CANCELLED;
    (void)rq_leave(rq);
    (void)client_leave(c);
    return st;
}

/* ------------------------------------------------------------------------- */
/* Accessors                                                                 */
/* ------------------------------------------------------------------------- */

bool mcp_client_request_done(const mcp_client_request *rq)
{
    return rq == NULL || rq->state == MCP__RQ_DONE;
}

mcp_status mcp_client_request_status(const mcp_client_request *rq)
{
    return rq != NULL ? rq->status : MCP_ERR_INVALID_ARGUMENT;
}

const mcp_json *mcp_client_request_result(const mcp_client_request *rq)
{
    return rq != NULL && rq->status == MCP_OK ? rq->result : NULL;
}

const mcp_json *mcp_client_request_error(const mcp_client_request *rq)
{
    return rq != NULL && rq->status == MCP_ERR_RPC ? rq->error : NULL;
}

int64_t mcp_client_request_error_code(const mcp_client_request *rq)
{
    return rq != NULL && rq->status == MCP_ERR_RPC ? rq->error_code : 0;
}

int mcp_client_request_http_status(const mcp_client_request *rq)
{
    return rq != NULL ? rq->http_status : 0;
}

bool mcp_client_request_cached(const mcp_client_request *rq)
{
    return rq != NULL && rq->cached;
}

mcp_str mcp_client_request_method(const mcp_client_request *rq)
{
    return rq != NULL ? rq->method : (mcp_str){NULL, 0};
}

mcp_str mcp_client_request_task_id(const mcp_client_request *rq)
{
    return rq != NULL ? rq->task_id : (mcp_str){NULL, 0};
}

/* ------------------------------------------------------------------------- */
/* Input requests                                                            */
/* ------------------------------------------------------------------------- */

mcp_str mcp_client_input_method(const mcp_client_input *in)
{
    return in != NULL ? in->method : (mcp_str){NULL, 0};
}

mcp_str mcp_client_input_key(const mcp_client_input *in)
{
    return in != NULL ? in->key : (mcp_str){NULL, 0};
}

const mcp_json *mcp_client_input_params(const mcp_client_input *in)
{
    return in != NULL ? in->params : NULL;
}

mcp_client_request *mcp_client_input_request(const mcp_client_input *in)
{
    /* Not one the engine took over when the application freed it. */
    return in != NULL && in->rq != NULL && in->rq->kind == MCP__RQ_USER ? in->rq : NULL;
}

static mcp_status respond(mcp_client_input *in, mcp_str result)
{
    if (in->legacy) {
        mcp_status st = MCP_OK;
        if (!in->cancelled) {
            st = reply_to_server(in->c, in->id, result.len != 0 ? result : MCP_STR("{}"), 0,
                                 MCP_STR(""));
            if (st == MCP_ERR_INVALID_ARGUMENT) {
                return st; /* not an object: the caller may try again */
            }
        }
        in->answered = true;
        if (!in->in_callback) {
            server_input_free(in);
        }
        return st;
    }
    mcp_client_request *rq = in->rq;
    if (rq == NULL) {
        orphan_free(in); /* the request ended first */
        return MCP_ERR_CANCELLED;
    }
    if (rq->state != MCP__RQ_INPUT || rq->ib == NULL) {
        in->answered = true; /* ended inside a callback: freed when the callbacks return */
        return MCP_ERR_CANCELLED;
    }
    /* Parsed on its own: a parse error in rq->ib would stick and fail every later answer. */
    mcp_json_doc *doc = NULL;
    mcp_status st = mcp_json_parse(result.ptr, result.len, NULL, in->c->alloc, &doc, NULL);
    if (st == MCP_OK && mcp_json_type_of(mcp_json_doc_root(doc)) != MCP_JSON_OBJECT) {
        st = MCP_ERR_INVALID_ARGUMENT;
    }
    if (st != MCP_OK && st != MCP_ERR_NO_MEMORY) {
        mcp_json_doc_free(doc);
        return MCP_ERR_INVALID_ARGUMENT; /* not an object: the caller may try again */
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(rq->ib, rq->answers, in->key,
                                  mcp_json_mut_copy(rq->ib, mcp_json_doc_root(doc)));
    }
    mcp_json_doc_free(doc);
    in->answered = true;
    if (st != MCP_OK) {
        finish(rq, st); /* may free in and rq */
        return st;
    }
    rq->inputs_pending--;
    if (rq->inputs_pending == 0 && !rq->asking) {
        rq_enter(rq);
        complete_round(rq);
        (void)rq_leave(rq);
    }
    return MCP_OK;
}

mcp_status mcp_client_input_respond(mcp_client_input *in, mcp_str result)
{
    if (in == NULL || in->answered || (result.ptr == NULL && result.len != 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_client *c = in->c;
    client_enter(c);
    mcp_status st = respond(in, result);
    (void)client_leave(c);
    return st;
}

void mcp_client_input_fail(mcp_client_input *in, mcp_status status)
{
    if (in != NULL && in->legacy) {
        if (!in->answered) {
            (void)fail_server_input(in, status != MCP_OK ? status : MCP_ERR_CANCELLED);
        }
        if (!in->in_callback) {
            server_input_free(in);
        }
        return;
    }
    if (in == NULL) {
        return;
    }
    if (in->rq == NULL) {
        orphan_free(in); /* the request ended first */
        return;
    }
    in->answered = true; /* the application is done with it */
    if (in->rq->state == MCP__RQ_INPUT) {
        mcp_client *c = in->c;
        client_enter(c);
        finish(in->rq, status != MCP_OK ? status : MCP_ERR_CANCELLED);
        (void)client_leave(c);
    }
}
