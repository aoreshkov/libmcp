/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Client engine: requests, rounds, version retry, multi round-trip requests,
 * the era probe and the legacy (2025-11-25) session.
 */
#include <string.h>

#include "buf.h"
#include "client_internal.h"
#include "jsonrpc.h"
#include "kamak/protocol.h"
#include "platform.h"

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

uint64_t kamak__client_now(const kamak_client *c)
{
    return c->o.now_ms_fn != NULL ? c->o.now_ms_fn(c->o.platform_user) : kamak__os_mono_ms();
}

void kamak__client_warn(const kamak_client *c, const char *what, kamak_str detail,
                        const char *reason)
{
    if (c->o.on_warning == NULL) {
        return;
    }
    kamak__buf b;
    kamak__buf_init(&b, c->alloc, 0);
    kamak_status st = kamak__buf_append(&b, what, strlen(what));
    if (st == KAMAK_OK && detail.len != 0) {
        st = kamak__buf_append(&b, ": ", 2);
        if (st == KAMAK_OK) {
            st = kamak__buf_append(&b, detail.ptr, detail.len);
        }
    }
    if (st == KAMAK_OK && reason != NULL) {
        st = kamak__buf_append(&b, " (", 2);
        if (st == KAMAK_OK) {
            st = kamak__buf_append(&b, reason, strlen(reason));
        }
        if (st == KAMAK_OK) {
            st = kamak__buf_append(&b, ")", 1);
        }
    }
    c->o.on_warning(c->o.user,
                    st == KAMAK_OK ? (kamak_str){b.data, b.len} : kamak_str_from_cstr(what));
    kamak__buf_dispose(&b);
}

kamak_status kamak__client_reparse(const kamak_client *c, kamak_str text, kamak_json_doc **out)
{
    kamak_json_limits lim = c->limits;
    lim.max_input_bytes = SIZE_MAX / 2; /* written again it may be a little longer */
    return kamak_json_parse(text.ptr, text.len, &lim, c->alloc, out, NULL);
}

static kamak_status dup_text(const kamak_allocator *a, kamak_str s, char **out, size_t *len)
{
    char *p = kamak__malloc_str(a, s.len);
    if (p == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (s.len != 0) {
        memcpy(p, s.ptr, s.len);
    }
    p[s.len] = '\0';
    *out = p;
    *len = s.len;
    return KAMAK_OK;
}

static bool str_is(kamak_str s, const char *lit)
{
    return kamak_str_eq(s, kamak_str_from_cstr(lit));
}

static kamak_str json_str(const kamak_json *v)
{
    kamak_str s = {NULL, 0};
    if (kamak_json_get_string(v, &s) != KAMAK_OK) {
        s = (kamak_str){NULL, 0};
    }
    return s;
}

static bool json_int(const kamak_json *v, int64_t *out)
{
    return v != NULL && kamak_json_is_integer(v) && kamak_json_get_int64(v, out) == KAMAK_OK;
}

/* A version of the session-based era. Unknown versions are dated: older is legacy. */
static bool version_is_legacy(kamak_str v)
{
    int era = kamak_protocol_version_era(v);
    if (era >= 0) {
        return era == 0;
    }
    static const char first_modern[] = KAMAK_PROTOCOL_2026_07_28;
    return v.len >= sizeof first_modern - 1 &&
           memcmp(v.ptr, first_modern, sizeof first_modern - 1) < 0;
}

/* ------------------------------------------------------------------------- */
/* Creation                                                                  */
/* ------------------------------------------------------------------------- */

static void client_deprecated(kamak_client *c, kamak_deprecation feature, const char *detail)
{
    kamak__deprecated(c->o.on_deprecation, c->o.deprecation_user, &c->deprecations, feature,
                      detail);
}

void kamak__client_deprecated(kamak_client *c, kamak_deprecation feature, const char *detail)
{
    client_deprecated(c, feature, detail);
}

static kamak_status build_caps(kamak_client *c, kamak_json_builder *b, kamak_json_mut **out)
{
    kamak_json_mut *caps = kamak_json_mut_object(b);
    if (c->o.on_elicit != NULL) {
        kamak_json_mut *el = kamak_json_mut_object(b);
        KAMAK__TRY(kamak_json_mut_obj_put(b, el, KAMAK_STR("form"), kamak_json_mut_object(b)));
        if (c->o.elicit_url) {
            KAMAK__TRY(kamak_json_mut_obj_put(b, el, KAMAK_STR("url"), kamak_json_mut_object(b)));
        }
        KAMAK__TRY(kamak_json_mut_obj_put(b, caps, KAMAK_STR("elicitation"), el));
    }
    if (c->o.on_sample != NULL) {
        KAMAK__TRY(
            kamak_json_mut_obj_put(b, caps, KAMAK_STR("sampling"), kamak_json_mut_object(b)));
    }
    if (c->o.on_roots != NULL) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, caps, KAMAK_STR("roots"), kamak_json_mut_object(b)));
    }
    if (c->o.extra_capabilities.len != 0) {
        kamak_json_doc *doc = NULL;
        kamak_status st = kamak_json_parse(c->o.extra_capabilities.ptr, c->o.extra_capabilities.len,
                                           NULL, c->alloc, &doc, NULL);
        if (st != KAMAK_OK) {
            return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_INVALID_ARGUMENT;
        }
        kamak_json_iter it;
        const kamak_json *v;
        kamak_str k;
        if (!kamak_json_obj_iter_init(kamak_json_doc_root(doc), &it)) {
            kamak_json_doc_free(doc);
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
        while (st == KAMAK_OK && (v = kamak_json_obj_iter_next(&it, &k)) != NULL) {
            st = kamak_json_mut_obj_put(b, caps, k, kamak_json_mut_copy(b, v));
        }
        kamak_json_doc_free(doc);
        KAMAK__TRY(st);
    }
    if (c->o.tasks) {
        /* Next to any extensions of extra_capabilities. */
        kamak_json_mut *ext = kamak_json_mut_obj_get(caps, KAMAK_STR("extensions"));
        if (kamak_json_mut_type_of(ext) != KAMAK_JSON_OBJECT) {
            ext = kamak_json_mut_object(b);
            KAMAK__TRY(kamak_json_mut_obj_put(b, caps, KAMAK_STR("extensions"), ext));
        }
        KAMAK__TRY(kamak_json_mut_obj_put(b, ext, KAMAK_STR(KAMAK_EXTENSION_TASKS),
                                          kamak_json_mut_object(b)));
    }
    c->tasks_declared =
        kamak_json_mut_obj_get(kamak_json_mut_obj_get(caps, KAMAK_STR("extensions")),
                               KAMAK_STR(KAMAK_EXTENSION_TASKS)) != NULL;
    *out = caps;
    return kamak_json_builder_status(b);
}

static kamak_status write_arena(kamak_client *c, kamak_json_builder *b, const kamak_json_mut *v,
                                kamak_str *out)
{
    char *text = NULL;
    size_t len = 0;
    KAMAK__TRY(kamak_json_mut_write(b, v, c->alloc, &text, &len));
    *out = kamak_arena_strdup(c->arena, (kamak_str){text, len});
    kamak__free(c->alloc, text);
    return out->ptr != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
}

/* An `icons` array: JSON array text whose elements are objects with a string `src`. */
static bool icons_ok(const kamak_allocator *alloc, kamak_str text)
{
    kamak_json_doc *doc = NULL;
    if (kamak_json_parse(text.ptr, text.len, NULL, alloc, &doc, NULL) != KAMAK_OK) {
        return false;
    }
    kamak_json_iter it;
    bool ok = kamak_json_arr_iter_init(kamak_json_doc_root(doc), &it);
    const kamak_json *icon;
    while (ok && (icon = kamak_json_arr_iter_next(&it)) != NULL) {
        kamak_str src;
        ok = kamak_json_get_string(kamak_json_obj_get(icon, KAMAK_STR("src")), &src) == KAMAK_OK;
    }
    kamak_json_doc_free(doc);
    return ok;
}

static kamak_status client_init(kamak_client *c)
{
    KAMAK__TRY(kamak_arena_create(c->alloc, 1024, 0, &c->arena));
    KAMAK__TRY(kamak_arena_create(c->alloc, 1024, 0, &c->tools_arena));
    const kamak_implementation *in = &c->o.info;
    if (in->name.len == 0 || in->version.len == 0 || !kamak_utf8_valid(in->name) ||
        !kamak_utf8_valid(in->version) || !kamak_utf8_valid(in->title) ||
        !kamak_utf8_valid(in->website_url) || !kamak_utf8_valid(in->description) ||
        (in->icons.len != 0 && !icons_ok(c->alloc, in->icons))) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    c->o.info.name = kamak_arena_strdup(c->arena, in->name);
    c->o.info.version = kamak_arena_strdup(c->arena, in->version);
    c->o.info.title = kamak_arena_strdup(c->arena, in->title);
    c->o.info.website_url = kamak_arena_strdup(c->arena, in->website_url);
    c->o.info.description = kamak_arena_strdup(c->arena, in->description);
    c->o.info.icons = kamak_arena_strdup(c->arena, in->icons);
    if (c->o.info.name.ptr == NULL || c->o.info.version.ptr == NULL ||
        (in->title.len != 0 && c->o.info.title.ptr == NULL) ||
        (in->website_url.len != 0 && c->o.info.website_url.ptr == NULL) ||
        (in->description.len != 0 && c->o.info.description.ptr == NULL) ||
        (in->icons.len != 0 && c->o.info.icons.ptr == NULL)) {
        return KAMAK_ERR_NO_MEMORY;
    }
    static const char *const defaults[] = {KAMAK_PROTOCOL_LATEST, KAMAK_PROTOCOL_2025_11_25,
                                           KAMAK_PROTOCOL_2025_06_18, KAMAK_PROTOCOL_2025_03_26,
                                           KAMAK_PROTOCOL_2024_11_05};
    size_t n = c->o.version_count != 0 ? c->o.version_count : KAMAK__ARRAY_LEN(defaults);
    if (c->o.version_count != 0 && c->o.versions == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    c->versions = kamak__arena_alloc_n(c->arena, n, sizeof *c->versions);
    if (c->versions == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    for (size_t i = 0; i < n; i++) {
        kamak_str v = c->o.version_count != 0 ? c->o.versions[i] : kamak_str_from_cstr(defaults[i]);
        if (v.len == 0 || !kamak_utf8_valid(v)) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
        c->versions[i] = kamak_arena_strdup(c->arena, v);
        if (c->versions[i].ptr == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
    }
    c->version_count = n;
    c->version = (kamak_str){NULL, 0};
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
    c->era = c->legacy_version.len == 0 ? KAMAK__ERA_MODERN : KAMAK__ERA_UNKNOWN;
    c->o.versions = NULL;
    kamak_str extra = c->o.extra_capabilities;
    if (extra.ptr == NULL && extra.len != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    c->o.extra_capabilities = kamak_arena_strdup(c->arena, extra);
    if (c->o.extra_capabilities.ptr == NULL && extra.len != 0) {
        return KAMAK_ERR_NO_MEMORY;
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
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(c->alloc, &b));
    kamak_json_mut *caps = NULL;
    kamak_status st = build_caps(c, b, &caps);
    if (st == KAMAK_OK) {
        st = write_arena(c, b, caps, &c->caps);
    }
    kamak_json_builder_free(b);
    KAMAK__TRY(st);
    return kamak_client_set_auth_context(c, c->o.auth_context);
}

/* Whether the caller's transport has every member up to ctx: all but flags and session. */
static bool transport_complete(const kamak_client_transport *t)
{
    return t != NULL && t->struct_size >= offsetof(kamak_client_transport, ctx) + sizeof t->ctx;
}

kamak_status kamak_client_create(const kamak_client_options *options,
                                 const kamak_client_transport *transport, kamak_client **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    bool tr_ok = KAMAK__OPTS_VALID(transport, kamak_client_transport) &&
                 transport_complete(transport) && transport->send != NULL;
    if (!tr_ok || out == NULL || !KAMAK__OPTS_VALID(options, kamak_client_options)) {
        kamak_status st = KAMAK__OPTS_ERROR(transport, kamak_client_transport);
        if (st == KAMAK_ERR_INVALID_ARGUMENT) {
            st = KAMAK__OPTS_ERROR(options, kamak_client_options);
        }
        if (transport_complete(transport) && transport->destroy != NULL) {
            transport->destroy(transport->ctx);
        }
        return st;
    }
    /* Only the struct_size bytes the caller has are read; later fields keep their defaults. */
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    memcpy(&o, options, options->struct_size);
    o.struct_size = (uint32_t)sizeof o;
    kamak_json_limits limits;
    kamak_status lst = kamak__json_limits_resolve(o.limits, &limits);
    const kamak_allocator *alloc = kamak__alloc_or_default(o.allocator);
    kamak_client *c = lst == KAMAK_OK ? kamak__calloc(alloc, 1, sizeof *c) : NULL;
    if (c == NULL) {
        if (transport->destroy != NULL) {
            transport->destroy(transport->ctx);
        }
        return lst != KAMAK_OK ? lst : KAMAK_ERR_NO_MEMORY;
    }
    c->alloc = alloc;
    c->o = o;
    c->limits = limits;
    c->o.limits = &c->limits;
    memcpy(&c->tr, transport, transport->struct_size);
    c->tr.struct_size = (uint32_t)sizeof c->tr;
    c->http = (c->tr.flags & KAMAK_CLIENT_TRANSPORT_HTTP) != 0;
    kamak_status st = client_init(c);
    if (st != KAMAK_OK) {
        kamak_client_destroy(c);
        return st;
    }
    if (c->tr.attach != NULL) {
        c->tr.attach(c->tr.ctx, c);
    }
    if (c->o.on_sample != NULL) {
        client_deprecated(c, KAMAK_DEPRECATION_SAMPLING,
                          "the client declares sampling (kamak_client_options.on_sample); "
                          "servers should integrate with the LLM provider's API directly");
    }
    if (c->o.on_roots != NULL) {
        client_deprecated(c, KAMAK_DEPRECATION_ROOTS,
                          "the client declares roots (kamak_client_options.on_roots); pass "
                          "directories via tool parameters, resource URIs or configuration");
    }
    *out = c;
    return KAMAK_OK;
}

kamak_status kamak_client_set_auth_context(kamak_client *c, kamak_str context)
{
    if (c == NULL || (context.ptr == NULL && context.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    char *copy = NULL;
    size_t len = 0;
    KAMAK__TRY(dup_text(c->alloc, context, &copy, &len));
    kamak__free(c->alloc, c->auth);
    c->auth = copy;
    c->auth_len = len;
    return KAMAK_OK;
}

kamak_str kamak_client_protocol_version(const kamak_client *c)
{
    return c != NULL ? c->version : (kamak_str){NULL, 0};
}

const kamak_json *kamak_client_server_capabilities(const kamak_client *c)
{
    return c != NULL ? c->server_caps : NULL;
}

const kamak_json *kamak_client_server_info(const kamak_client *c)
{
    return c != NULL ? c->server_info : NULL;
}

kamak_str kamak_client_server_instructions(const kamak_client *c)
{
    return c != NULL && c->server_instructions.ptr != NULL ? c->server_instructions : KAMAK_STR("");
}

/* ------------------------------------------------------------------------- */
/* Request lifetime                                                          */
/* ------------------------------------------------------------------------- */

/* Frees a held input handle whose request ended. */
static void orphan_free(kamak_client_input *in)
{
    kamak_client *c = in->c;
    if (in->prev != NULL) {
        in->prev->next = in->next;
    } else if (c->orphans == in) {
        c->orphans = in->next;
    }
    if (in->next != NULL) {
        in->next->prev = in->prev;
    }
    kamak__free(c->alloc, in);
}

/*
 * Ends the round's input requests. A handle the application still holds
 * (its callback returned KAMAK_PENDING, not yet answered) is detached and kept
 * on c->orphans until the application answers or fails it; the rest are freed.
 */
static void release_inputs(kamak_client_request *rq)
{
    kamak_client *c = rq->c;
    for (size_t i = 0; i < rq->input_count; i++) {
        kamak_client_input *in = rq->inputs[i];
        if (!in->held || in->answered) {
            kamak__free(c->alloc, in);
            continue;
        }
        in->rq = NULL;
        in->key = (kamak_str){NULL, 0};
        in->method = (kamak_str){NULL, 0};
        in->params = NULL; /* in ir_doc, freed below */
        in->prev = NULL;
        in->next = c->orphans;
        if (c->orphans != NULL) {
            c->orphans->prev = in;
        }
        c->orphans = in;
    }
    kamak_json_builder_free(rq->ib);
    rq->ib = NULL;
    rq->answers = NULL;
    kamak__free(c->alloc, (void *)rq->inputs);
    rq->inputs = NULL;
    rq->input_count = 0;
    rq->inputs_pending = 0;
    kamak_json_doc_free(rq->ir_doc);
    rq->ir_doc = NULL;
}

static void rq_destroy(kamak_client_request *rq)
{
    kamak_client *c = rq->c;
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
    for (kamak_client_input *in = c->server_inputs; in != NULL; in = in->next) {
        if (in->rq == rq) {
            in->rq = NULL;
        }
    }
    release_inputs(rq);
    kamak_json_doc_free(rq->doc);
    kamak_json_doc_free(rq->params_doc);
    kamak_json_doc_free(rq->meta_doc);
    kamak__free(c->alloc, rq->input_responses);
    kamak__free(c->alloc, rq->request_state);
    kamak__free(c->alloc, rq->task_message);
    kamak_arena_destroy(rq->arena);
    kamak__free(c->alloc, rq);
}

static void rq_enter(kamak_client_request *rq)
{
    rq->busy++;
}

/* Returns false if the request was freed. */
static bool rq_leave(kamak_client_request *rq)
{
    if (--rq->busy == 0 && rq->free_late) {
        rq_destroy(rq);
        return false;
    }
    return true;
}

/* The application freed the request: none of its callbacks may run any more. */
static void silence(kamak_client_request *rq)
{
    rq->o.on_done = NULL;
    rq->o.on_progress = NULL;
    rq->o.on_notification = NULL;
    rq->o.on_task = NULL;
}

static void client_free(kamak_client *c);

/*
 * Around every public call that may run the application's callbacks: a
 * callback may destroy the client, which is then freed by the outermost
 * client_leave().
 */
static void client_enter(kamak_client *c)
{
    c->busy++;
}

/* Returns false if the client was freed. */
static bool client_leave(kamak_client *c)
{
    if (--c->busy == 0 && c->closing) {
        client_free(c);
        return false;
    }
    return true;
}

static void handshake_done(kamak_client_request *rq);
static bool era_ready(const kamak_client *c);
static void begin_handshake(kamak_client *c, kamak_client_request *first);
static void refresh_done(kamak_client_request *refresh);
static void task_sub_done(kamak_client_request *sub);
static void task_listen_done(kamak_client_request *listen);
static void close_task(kamak_client_request *rq);

/* Ends the engine's subscriptions/listen for the request's task, if any. */
static void drop_listen(kamak_client_request *rq)
{
    kamak_client_request *r = rq->listen;
    if (r == NULL) {
        return;
    }
    rq->listen = NULL;
    rq->task_notified = false;
    r->owner = NULL;
    kamak_client_request_cancel(r); /* the engine's own: freed */
}

/* Stops the tools/list refresh that a tools/call waits for, if any. */
static void drop_sub(kamak_client_request *rq)
{
    kamak_client_request *r = rq->sub;
    if (r == NULL) {
        return;
    }
    rq->sub = NULL;
    r->owner = NULL;
    kamak_client_request_cancel(r); /* the engine's own: freed */
}

/* Completes the request. The request may be freed when this returns. */
static void finish(kamak_client_request *rq, kamak_status st)
{
    if (rq->state == KAMAK__RQ_DONE) {
        return;
    }
    kamak_client *c = rq->c;
    rq->state = KAMAK__RQ_DONE;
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
    if (rq->kind == KAMAK__RQ_REFRESH) {
        rq_enter(rq);
        refresh_done(rq);
        (void)rq_leave(rq);
    } else if (rq->kind == KAMAK__RQ_TASK_OP) {
        rq_enter(rq);
        task_sub_done(rq);
        (void)rq_leave(rq);
    } else if (rq->kind == KAMAK__RQ_TASK_LISTEN) {
        task_listen_done(rq);
    }
    if (rq->kind != KAMAK__RQ_USER) {
        kamak_client_request_free(rq); /* the engine's own */
        return;
    }
    if (rq->o.on_done != NULL) {
        rq_enter(rq);
        rq->o.on_done(rq, rq->o.user);
        (void)rq_leave(rq);
    }
}

/* Sends a notification or a response (no exchange), with the era's HTTP headers. */
static kamak_status send_text(kamak_client *c, kamak_str method, kamak_str text, bool legacy)
{
    if (c->closing) {
        return KAMAK_ERR_CANCELLED;
    }
    kamak_header h = {KAMAK_STR("MCP-Protocol-Version"), c->version};
    bool with = c->http && legacy;
    kamak_client_message m = {0, method, text, with ? &h : NULL, with ? 1 : 0};
    return c->tr.send(c->tr.ctx, &m);
}

/* Drops the exchange on the wire, if any, without completing the request. */
static void abandon_round(kamak_client_request *rq)
{
    kamak_client *c = rq->c;
    if (rq->state != KAMAK__RQ_SENT) {
        return;
    }
    if (c->http && c->tr.cancel != NULL) {
        c->tr.cancel(c->tr.ctx, rq->exchange);
    }
    /* initialize is never cancelled; in the legacy era closing a stream is not cancellation. */
    if ((!c->http || rq->legacy) && rq->kind != KAMAK__RQ_INIT) {
        kamak_json_builder *b = NULL;
        if (kamak_json_builder_create(c->alloc, &b) == KAMAK_OK) {
            kamak_json_mut *params = kamak_json_mut_object(b);
            kamak_status st = kamak_json_mut_obj_put(b, params, KAMAK_STR("requestId"),
                                                     kamak_json_mut_int64(b, rq->id));
            if (st == KAMAK_OK) {
                st = kamak_json_mut_obj_put(
                    b, params, KAMAK_STR("reason"),
                    kamak_json_mut_string(b, KAMAK_STR("cancelled by the client")));
            }
            kamak_json_mut *msg =
                kamak__rpc_notification(b, KAMAK_STR(KAMAK_NOTIFICATION_CANCELLED), params);
            char *text = NULL;
            size_t len = 0;
            if (st == KAMAK_OK && kamak_json_mut_write(b, msg, c->alloc, &text, &len) == KAMAK_OK) {
                (void)send_text(c, KAMAK_STR(KAMAK_NOTIFICATION_CANCELLED), (kamak_str){text, len},
                                rq->legacy);
            }
            kamak__free(c->alloc, text);
            kamak_json_builder_free(b);
        }
    }
    rq->exchange = 0;
}

void kamak_client_request_cancel(kamak_client_request *rq)
{
    if (rq == NULL || rq->state == KAMAK__RQ_DONE) {
        return;
    }
    kamak_client *c = rq->c;
    client_enter(c);
    abandon_round(rq);
    finish(rq, KAMAK_ERR_CANCELLED);
    (void)client_leave(c);
}

void kamak_client_request_free(kamak_client_request *rq)
{
    if (rq == NULL) {
        return;
    }
    silence(rq); /* the caller is done with it */
    if (rq->c->handshake == rq && rq->kind == KAMAK__RQ_USER) {
        rq->kind = KAMAK__RQ_PROBE; /* the application's probe: the engine finishes it */
        return;
    }
    if (rq->state != KAMAK__RQ_DONE) {
        abandon_round(rq);
        drop_sub(rq);
        drop_listen(rq);
        rq->state = KAMAK__RQ_DONE;
        rq->status = KAMAK_ERR_CANCELLED;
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
static void client_close(kamak_client *c)
{
    c->destroying = true;
    c->o.on_notification = NULL;
    c->o.on_warning = NULL;
    c->o.on_deprecation = NULL;
    c->o.on_elicit = NULL;
    c->o.on_sample = NULL;
    c->o.on_roots = NULL;
    for (kamak_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        silence(rq);
        if (rq->state != KAMAK__RQ_DONE) {
            abandon_round(rq);
            rq->state = KAMAK__RQ_DONE;
            rq->status = KAMAK_ERR_CANCELLED;
        }
    }
    c->closing = true;
}

void kamak_client_destroy(kamak_client *c)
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

static void client_free(kamak_client *c)
{
    c->destroying = true;
    c->busy++; /* nothing below may free it again */
    while (c->live != NULL) {
        kamak_client_request *rq = c->live;
        rq->o.on_done = NULL;
        abandon_round(rq);
        rq->busy = 0;
        rq->asking = false;
        rq_destroy(rq);
    }
    while (c->server_inputs != NULL) {
        kamak_client_input *in = c->server_inputs;
        c->server_inputs = in->next;
        kamak_json_doc_free(in->doc);
        kamak__free(c->alloc, in);
    }
    while (c->orphans != NULL) {
        orphan_free(c->orphans);
    }
    if (c->tr.destroy != NULL) {
        c->tr.destroy(c->tr.ctx);
    }
    kamak_json_doc_free(c->server_doc);
    kamak__cache_dispose(c);
    kamak__free(c->alloc, c->auth);
    kamak_arena_destroy(c->tools_arena);
    kamak_arena_destroy(c->arena);
    kamak__free(c->alloc, c);
}

/* ------------------------------------------------------------------------- */
/* Sending a round                                                           */
/* ------------------------------------------------------------------------- */

/* The Implementation object of this client, as obj[key]. */
static kamak_status put_client_info(const kamak_client *c, kamak_json_builder *b,
                                    kamak_json_mut *obj, kamak_str key)
{
    kamak_json_mut *info = kamak_json_mut_object(b);
    KAMAK__TRY(kamak_json_mut_obj_put(b, info, KAMAK_STR("name"),
                                      kamak_json_mut_string(b, c->o.info.name)));
    KAMAK__TRY(kamak_json_mut_obj_put(b, info, KAMAK_STR("version"),
                                      kamak_json_mut_string(b, c->o.info.version)));
    if (c->o.info.title.len != 0) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, info, KAMAK_STR("title"),
                                          kamak_json_mut_string(b, c->o.info.title)));
    }
    if (c->o.info.website_url.len != 0) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, info, KAMAK_STR("websiteUrl"),
                                          kamak_json_mut_string(b, c->o.info.website_url)));
    }
    if (c->o.info.description.len != 0) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, info, KAMAK_STR("description"),
                                          kamak_json_mut_string(b, c->o.info.description)));
    }
    if (c->o.info.icons.len != 0) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, info, KAMAK_STR("icons"),
                                          kamak_json_mut_parse(b, c->o.info.icons)));
    }
    return kamak_json_mut_obj_put(b, obj, key, info);
}

/* params._meta, created if missing. */
static kamak_json_mut *meta_object(kamak_json_builder *b, kamak_json_mut *params)
{
    kamak_json_mut *meta = kamak_json_mut_obj_get(params, KAMAK_STR("_meta"));
    if (kamak_json_mut_type_of(meta) != KAMAK_JSON_OBJECT) {
        meta = kamak_json_mut_object(b);
        if (kamak_json_mut_obj_put(b, params, KAMAK_STR("_meta"), meta) != KAMAK_OK) {
            return NULL;
        }
    }
    return meta;
}

/* The application's extra _meta members and trace context, in both eras. */
static kamak_status put_app_meta(const kamak_client_request *rq, kamak_json_builder *b,
                                 kamak_json_mut *params)
{
    const kamak_trace_context *t = &rq->o.trace;
    if (rq->meta_doc == NULL && t->traceparent.len == 0 && t->baggage.len == 0) {
        return KAMAK_OK;
    }
    kamak_json_mut *meta = meta_object(b, params);
    if (meta == NULL) {
        return kamak_json_builder_status(b);
    }
    kamak_json_iter it;
    const kamak_json *v;
    kamak_str key;
    if (rq->meta_doc != NULL && kamak_json_obj_iter_init(kamak_json_doc_root(rq->meta_doc), &it)) {
        while ((v = kamak_json_obj_iter_next(&it, &key)) != NULL) {
            KAMAK__TRY(kamak_json_mut_obj_put(b, meta, key, kamak_json_mut_copy(b, v)));
        }
    }
    const struct {
        const char *key;
        kamak_str value;
    } trace[] = {{KAMAK_META_TRACEPARENT, t->traceparent},
                 {KAMAK_META_TRACESTATE, t->tracestate},
                 {KAMAK_META_BAGGAGE, t->baggage}};
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(trace); i++) {
        if (trace[i].value.len != 0) {
            KAMAK__TRY(kamak_json_mut_obj_put(b, meta, kamak_str_from_cstr(trace[i].key),
                                              kamak_json_mut_string(b, trace[i].value)));
        }
    }
    return KAMAK_OK;
}

/* Legacy era: only a progress token goes into _meta. */
static kamak_status put_legacy_meta(const kamak_client_request *rq, kamak_json_builder *b,
                                    kamak_json_mut *params)
{
    if (rq->progress_token == 0) {
        return KAMAK_OK;
    }
    kamak_json_mut *meta = kamak_json_mut_obj_get(params, KAMAK_STR("_meta"));
    if (kamak_json_mut_type_of(meta) != KAMAK_JSON_OBJECT) {
        meta = kamak_json_mut_object(b);
        KAMAK__TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("_meta"), meta));
    }
    return kamak_json_mut_obj_put(b, meta, KAMAK_STR(KAMAK_META_PROGRESS_TOKEN),
                                  kamak_json_mut_int64(b, rq->progress_token));
}

static kamak_status put_meta(kamak_client *c, kamak_client_request *rq, kamak_json_builder *b,
                             kamak_json_mut *params)
{
    kamak_json_mut *meta = kamak_json_mut_obj_get(params, KAMAK_STR("_meta"));
    if (kamak_json_mut_type_of(meta) != KAMAK_JSON_OBJECT) {
        meta = kamak_json_mut_object(b);
        KAMAK__TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("_meta"), meta));
    }
    KAMAK__TRY(kamak_json_mut_obj_put(b, meta, KAMAK_STR(KAMAK_META_PROTOCOL_VERSION),
                                      kamak_json_mut_string(b, c->version)));
    KAMAK__TRY(kamak_json_mut_obj_put(b, meta, KAMAK_STR(KAMAK_META_CLIENT_CAPABILITIES),
                                      kamak_json_mut_parse(b, c->caps)));
    if (!c->o.omit_client_info) {
        KAMAK__TRY(put_client_info(c, b, meta, KAMAK_STR(KAMAK_META_CLIENT_INFO)));
    }
    if (rq->o.log) {
        const char *level = kamak_log_level_name(rq->o.log_level);
        KAMAK__TRY(kamak_json_mut_obj_put(b, meta, KAMAK_STR(KAMAK_META_LOG_LEVEL),
                                          kamak_json_mut_string(b, kamak_str_from_cstr(level))));
    }
    if (rq->progress_token != 0) {
        KAMAK__TRY(kamak_json_mut_obj_put(b, meta, KAMAK_STR(KAMAK_META_PROGRESS_TOKEN),
                                          kamak_json_mut_int64(b, rq->progress_token)));
    }
    return KAMAK_OK;
}

static kamak_str concat(kamak_arena *arena, kamak_str a, kamak_str b)
{
    size_t size;
    char *p = kamak__add_overflow(a.len, b.len, &size) || kamak__add_overflow(size, 1, &size)
                  ? NULL
                  : kamak_arena_alloc(arena, size, 1);
    if (p == NULL) {
        return (kamak_str){NULL, 0};
    }
    memcpy(p, a.ptr, a.len);
    if (b.len != 0) {
        memcpy(p + a.len, b.ptr, b.len);
    }
    p[a.len + b.len] = '\0';
    return (kamak_str){p, a.len + b.len};
}

/* The request metadata headers of a Streamable HTTP POST. */
static kamak_status build_headers(kamak_client *c, kamak_client_request *rq, kamak_header **out,
                                  size_t *count)
{
    const kamak__ctool *tool = NULL;
    const kamak_json *args = NULL;
    if (str_is(rq->method, KAMAK_METHOD_TOOLS_CALL)) {
        tool = kamak__tools_find(c, rq->name);
        args = kamak_json_obj_get(kamak_json_doc_root(rq->params_doc), KAMAK_STR("arguments"));
    }
    size_t cap = 3;
    if (tool != NULL && kamak__add_overflow(cap, tool->count, &cap)) {
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak_header *h = kamak__arena_alloc_n(rq->arena, cap, sizeof *h);
    if (h == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    size_t n = 0;
    if (rq->legacy) {
        /* Only MCP-Protocol-Version, and not yet on initialize; the transport adds the session. */
        if (rq->kind != KAMAK__RQ_INIT) {
            h[n++] = (kamak_header){KAMAK_STR("MCP-Protocol-Version"), c->version};
        }
        *out = h;
        *count = n;
        return KAMAK_OK;
    }
    h[n++] = (kamak_header){KAMAK_STR("MCP-Protocol-Version"), c->version};
    h[n++] = (kamak_header){KAMAK_STR("Mcp-Method"), rq->method};
    if (rq->name.ptr != NULL) {
        kamak_str v;
        KAMAK__TRY(kamak__xhdr_encode(rq->arena, rq->name, &v));
        h[n++] = (kamak_header){KAMAK_STR("Mcp-Name"), v};
    }
    for (size_t i = 0; tool != NULL && i < tool->count; i++) {
        const kamak_json *v = kamak__xhdr_lookup(args, &tool->params[i]);
        kamak_str text;
        bool present = false;
        KAMAK__TRY(kamak__xhdr_render(rq->arena, v, &text, &present));
        if (!present) {
            continue;
        }
        kamak_str name = concat(rq->arena, KAMAK_STR("Mcp-Param-"), tool->params[i].header);
        if (name.ptr == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        h[n++] = (kamak_header){name, text};
    }
    *out = h;
    *count = n;
    return KAMAK_OK;
}

static kamak_status compose(kamak_client *c, kamak_client_request *rq, char **text, size_t *len)
{
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(c->alloc, &b));
    kamak_json_mut *params = kamak_json_mut_parse(b, rq->params);
    kamak_status st = put_app_meta(rq, b, params);
    if (st == KAMAK_OK) {
        st = rq->legacy ? put_legacy_meta(rq, b, params) : put_meta(c, rq, b, params);
    }
    if (st == KAMAK_OK && !rq->legacy && rq->input_responses != NULL) {
        st = kamak_json_mut_obj_put(
            b, params, KAMAK_STR("inputResponses"),
            kamak_json_mut_parse(b, (kamak_str){rq->input_responses, rq->input_responses_len}));
    }
    if (st == KAMAK_OK && !rq->legacy && rq->request_state != NULL) {
        st = kamak_json_mut_obj_put(
            b, params, KAMAK_STR("requestState"),
            kamak_json_mut_string(b, (kamak_str){rq->request_state, rq->request_state_len}));
    }
    kamak_json_mut *msg = kamak_json_mut_object(b);
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, msg, KAMAK_STR("jsonrpc"),
                                    kamak_json_mut_string(b, KAMAK_STR("2.0")));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, msg, KAMAK_STR("id"), kamak_json_mut_int64(b, rq->id));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, msg, KAMAK_STR("method"),
                                    kamak_json_mut_string(b, rq->method));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, msg, KAMAK_STR("params"), params);
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_write(b, msg, c->alloc, text, len);
    }
    kamak_json_builder_free(b);
    return st;
}

/* Sends the next round. On failure the request completes (and may be freed). */
static void send_round(kamak_client_request *rq)
{
    kamak_client *c = rq->c;
    if (c->closing) {
        finish(rq, KAMAK_ERR_CANCELLED);
        return;
    }
    rq->id = ++c->next_id;
    rq->exchange = ++c->next_exchange;
    rq->legacy = c->era == KAMAK__ERA_LEGACY || rq->kind == KAMAK__RQ_INIT;
    if (rq->cacheable && rq->rounds == 0) {
        /* A private result is cached for the context it was asked under. */
        rq->auth = kamak_arena_strdup(rq->arena, (kamak_str){c->auth, c->auth_len});
        rq->cacheable = rq->auth.ptr != NULL;
    }
    char *text = NULL;
    size_t len = 0;
    kamak_header *headers = NULL;
    size_t header_count = 0;
    kamak_status st = compose(c, rq, &text, &len);
    if (st == KAMAK_OK && c->http) {
        st = build_headers(c, rq, &headers, &header_count);
    }
    if (st == KAMAK_OK) {
        rq->state = KAMAK__RQ_SENT;
        kamak_client_message m = {rq->exchange, rq->method, {text, len}, headers, header_count};
        st = c->tr.send(c->tr.ctx, &m);
    }
    kamak__free(c->alloc, text);
    if (st != KAMAK_OK) {
        rq->exchange = 0;
        rq->state = KAMAK__RQ_INPUT; /* nothing on the wire */
        finish(rq, st);
    }
}

/* ------------------------------------------------------------------------- */
/* Starting requests                                                         */
/* ------------------------------------------------------------------------- */

/* _meta members the engine sets, or that only the trace option may set. */
static bool reserved_meta_key(kamak_str key)
{
    static const char *const keys[] = {KAMAK_META_PROTOCOL_VERSION, KAMAK_META_CLIENT_CAPABILITIES,
                                       KAMAK_META_CLIENT_INFO,      KAMAK_META_LOG_LEVEL,
                                       KAMAK_META_SERVER_INFO,      KAMAK_META_SUBSCRIPTION_ID,
                                       KAMAK_META_PROGRESS_TOKEN,   KAMAK_META_TRACEPARENT,
                                       KAMAK_META_TRACESTATE,       KAMAK_META_BAGGAGE};
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(keys); i++) {
        if (str_is(key, keys[i])) {
            return true;
        }
    }
    return false;
}

/* Checks o.meta and o.trace and copies them out of the caller's memory. */
static kamak_status copy_app_meta(kamak_client_request *rq)
{
    kamak_client *c = rq->c;
    kamak_str meta = rq->o.meta;
    kamak_trace_context t = rq->o.trace;
    rq->o.meta = (kamak_str){NULL, 0};
    rq->o.trace = (kamak_trace_context){{NULL, 0}, {NULL, 0}, {NULL, 0}};
    if ((meta.ptr == NULL && meta.len != 0) || (t.traceparent.ptr == NULL && t.traceparent.len) ||
        (t.tracestate.ptr == NULL && t.tracestate.len) ||
        (t.baggage.ptr == NULL && t.baggage.len) || !kamak_trace_context_valid(&t)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (meta.len != 0) {
        kamak_status st = kamak_json_parse(meta.ptr, meta.len, NULL, c->alloc, &rq->meta_doc, NULL);
        if (st != KAMAK_OK) {
            return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_INVALID_ARGUMENT;
        }
        const kamak_json *root = kamak_json_doc_root(rq->meta_doc);
        kamak_json_iter it;
        kamak_str key;
        if (!kamak_json_obj_iter_init(root, &it)) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
        while (kamak_json_obj_iter_next(&it, &key) != NULL) {
            if (reserved_meta_key(key)) {
                return KAMAK_ERR_INVALID_ARGUMENT;
            }
        }
    }
    rq->o.trace.traceparent = kamak_arena_strdup(rq->arena, t.traceparent);
    rq->o.trace.tracestate = kamak_arena_strdup(rq->arena, t.tracestate);
    rq->o.trace.baggage = kamak_arena_strdup(rq->arena, t.baggage);
    if ((t.traceparent.len != 0 && rq->o.trace.traceparent.ptr == NULL) ||
        (t.tracestate.len != 0 && rq->o.trace.tracestate.ptr == NULL) ||
        (t.baggage.len != 0 && rq->o.trace.baggage.ptr == NULL)) {
        return KAMAK_ERR_NO_MEMORY;
    }
    return KAMAK_OK;
}

static kamak_status rq_create(kamak_client *c, kamak_str method, kamak_str params,
                              const kamak_client_request_options *o, kamak_client_request **out)
{
    if (method.len == 0 || !kamak_utf8_valid(method) || (params.ptr == NULL && params.len != 0) ||
        (o != NULL && !KAMAK__OPTS_VALID(o, kamak_client_request_options))) {
        return KAMAK__OPTS_ERROR(o, kamak_client_request_options);
    }
    kamak_client_request *rq = kamak__calloc(c->alloc, 1, sizeof *rq);
    if (rq == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    rq->c = c;
    rq->status = KAMAK_PENDING;
    rq->state = KAMAK__RQ_INPUT;
    kamak_client_request_options defaults = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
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
    kamak_status st = kamak_arena_create(c->alloc, 512, 0, &rq->arena);
    if (st == KAMAK_OK) {
        kamak_str text = params.len != 0 ? params : KAMAK_STR("{}");
        st = kamak_json_parse(text.ptr, text.len, NULL, c->alloc, &rq->params_doc, NULL);
        if (st != KAMAK_OK && st != KAMAK_ERR_NO_MEMORY) {
            st = KAMAK_ERR_INVALID_ARGUMENT;
        }
    }
    const kamak_json *root = st == KAMAK_OK ? kamak_json_doc_root(rq->params_doc) : NULL;
    if (st == KAMAK_OK && kamak_json_type_of(root) != KAMAK_JSON_OBJECT) {
        st = KAMAK_ERR_INVALID_ARGUMENT;
    }
    char *compact = NULL;
    size_t compact_len = 0;
    if (st == KAMAK_OK) {
        st = kamak_json_write(root, c->alloc, &compact, &compact_len);
    }
    if (st == KAMAK_OK) {
        rq->params = kamak_arena_strdup(rq->arena, (kamak_str){compact, compact_len});
        rq->method = kamak_arena_strdup(rq->arena, method);
        st = rq->params.ptr != NULL && rq->method.ptr != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    }
    kamak__free(c->alloc, compact);
    if (st != KAMAK_OK) {
        rq_destroy(rq);
        return st;
    }
    if (str_is(method, KAMAK_METHOD_TOOLS_CALL) || str_is(method, KAMAK_METHOD_PROMPTS_GET)) {
        rq->name = json_str(kamak_json_obj_get(root, KAMAK_STR("name")));
    } else if (str_is(method, KAMAK_METHOD_RESOURCES_READ)) {
        rq->name = json_str(kamak_json_obj_get(root, KAMAK_STR("uri")));
    } else if (str_is(method, KAMAK_METHOD_TASKS_GET) ||
               str_is(method, KAMAK_METHOD_TASKS_UPDATE) ||
               str_is(method, KAMAK_METHOD_TASKS_CANCEL)) {
        rq->name = json_str(kamak_json_obj_get(root, KAMAK_STR("taskId")));
    }
    st = copy_app_meta(rq);
    if (st != KAMAK_OK) {
        rq_destroy(rq);
        return st;
    }
    if (rq->o.log) {
        client_deprecated(c, KAMAK_DEPRECATION_LOGGING,
                          "a request asked for log messages (kamak_client_request_options.log); "
                          "servers should log to stderr or use OpenTelemetry");
    }
    if (rq->o.on_progress != NULL) {
        rq->progress_token = ++c->next_token;
    }
    uint32_t timeout = rq->o.timeout_ms != 0 ? rq->o.timeout_ms : c->o.request_timeout_ms;
    if (timeout != 0) {
        rq->deadline = kamak__client_now(c) + timeout;
    }
    rq->cacheable = !c->o.cache_disabled && kamak__cache_method(rq->method);
    *out = rq;
    return KAMAK_OK;
}

/* method '\n' params, in the request's arena. */
static kamak_str cache_key(kamak_client_request *rq)
{
    kamak_str k = concat(rq->arena, rq->method, KAMAK_STR("\n"));
    return k.ptr != NULL ? concat(rq->arena, k, rq->params) : k;
}

static bool serve_cached(kamak_client_request *rq)
{
    kamak_client *c = rq->c;
    kamak_str key = cache_key(rq);
    const kamak__centry *e = key.ptr != NULL ? kamak__cache_get(c, key) : NULL;
    if (e == NULL ||
        kamak__client_reparse(c, (kamak_str){e->body, e->body_len}, &rq->doc) != KAMAK_OK) {
        return false;
    }
    rq->result = kamak_json_doc_root(rq->doc);
    rq->cached = true;
    return true;
}

kamak_status kamak_client_request_start(kamak_client *c, kamak_str method, kamak_str params,
                                        const kamak_client_request_options *options,
                                        kamak_client_request **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (c->closing) {
        return KAMAK_ERR_CANCELLED;
    }
    kamak_client_request *rq = NULL;
    client_enter(c);
    kamak_status st = rq_create(c, method, params, options, &rq);
    if (st != KAMAK_OK) {
        return client_leave(c) ? st : KAMAK_ERR_CANCELLED;
    }
    *out = rq;
    rq_enter(rq);
    if (rq->cacheable && !rq->o.bypass_cache && serve_cached(rq)) {
        finish(rq, KAMAK_OK);
    } else if (c->refused) {
        finish(rq, KAMAK_ERR_UNSUPPORTED);
    } else if (era_ready(c)) {
        send_round(rq);
    } else {
        rq->state = KAMAK__RQ_QUEUED;
        begin_handshake(c, rq);
    }
    if (!rq_leave(rq)) {
        *out = NULL; /* freed by its own on_done */
    }
    if (c->closing) {
        *out = NULL; /* a callback destroyed the client, and the request with it */
        st = KAMAK_ERR_CANCELLED;
    }
    (void)client_leave(c);
    return st;
}

/* ------------------------------------------------------------------------- */
/* Era probe and the initialize handshake                                    */
/* ------------------------------------------------------------------------- */

/* A server that does not answer the probe within this time is legacy. */
#define KAMAK__PROBE_TIMEOUT_MS 30000u

static bool era_ready(const kamak_client *c)
{
    return c->era == KAMAK__ERA_MODERN || c->era == KAMAK__ERA_LEGACY;
}

static void bound_deadline(kamak_client_request *rq)
{
    uint64_t d = kamak__client_now(rq->c) + KAMAK__PROBE_TIMEOUT_MS;
    if (rq->deadline == 0 || d < rq->deadline) {
        rq->deadline = d;
    }
}

/* Sends or fails every request that waits for the era. Callbacks may start more. */
static void release_queued(kamak_client *c, kamak_status fail)
{
    for (kamak_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        rq->release = rq->state == KAMAK__RQ_QUEUED;
    }
    for (;;) {
        kamak_client_request *rq = c->live;
        while (rq != NULL && !rq->release) {
            rq = rq->next;
        }
        if (rq == NULL) {
            return;
        }
        rq->release = false;
        if (rq->state != KAMAK__RQ_QUEUED) {
            continue;
        }
        rq_enter(rq);
        if (fail == KAMAK_OK) {
            send_round(rq);
        } else {
            rq->state = KAMAK__RQ_INPUT; /* nothing on the wire */
            finish(rq, fail);
        }
        (void)rq_leave(rq);
    }
}

static void store_server(kamak_client *c, const kamak_json *result, bool modern)
{
    char *text = NULL;
    size_t len = 0;
    kamak_json_doc *doc = NULL;
    if (kamak_json_write(result, c->alloc, &text, &len) != KAMAK_OK ||
        kamak__client_reparse(c, (kamak_str){text, len}, &doc) != KAMAK_OK) {
        kamak__free(c->alloc, text);
        return; /* out of memory: keep what was known */
    }
    kamak__free(c->alloc, text);
    kamak_json_doc_free(c->server_doc);
    c->server_doc = doc;
    const kamak_json *root = kamak_json_doc_root(doc);
    c->server_caps = kamak_json_obj_get(root, KAMAK_STR("capabilities"));
    c->server_info = modern ? kamak_json_obj_get(kamak_json_obj_get(root, KAMAK_STR("_meta")),
                                                 KAMAK_STR(KAMAK_META_SERVER_INFO))
                            : kamak_json_obj_get(root, KAMAK_STR("serverInfo"));
    c->server_instructions = json_str(kamak_json_obj_get(root, KAMAK_STR("instructions")));
}

/* Starts one of the engine's own requests as the handshake. */
static void start_internal(kamak_client *c, kamak__rq_kind kind, kamak_str method, kamak_str params)
{
    kamak_client_request *rq = NULL;
    kamak_status st = rq_create(c, method, params, NULL, &rq);
    if (st != KAMAK_OK) {
        c->era = KAMAK__ERA_UNKNOWN;
        release_queued(c, st);
        return;
    }
    rq->kind = kind;
    rq->probe = kind == KAMAK__RQ_PROBE;
    rq->cacheable = false;
    rq->state = KAMAK__RQ_QUEUED;
    bound_deadline(rq);
    c->handshake = rq;
    rq_enter(rq);
    send_round(rq); /* a failure finishes it, which fails the queued requests */
    (void)rq_leave(rq);
}

static void start_initialize(kamak_client *c)
{
    c->era = KAMAK__ERA_INITIALIZING;
    kamak_json_builder *b = NULL;
    kamak_status st = kamak_json_builder_create(c->alloc, &b);
    char *text = NULL;
    size_t len = 0;
    if (st == KAMAK_OK) {
        kamak_json_mut *params = kamak_json_mut_object(b);
        st = kamak_json_mut_obj_put(b, params, KAMAK_STR("protocolVersion"),
                                    kamak_json_mut_string(b, c->legacy_version));
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, params, KAMAK_STR("capabilities"),
                                        kamak_json_mut_parse(b, c->caps));
        }
        if (st == KAMAK_OK) {
            st = put_client_info(c, b, params, KAMAK_STR("clientInfo"));
        }
        if (st == KAMAK_OK) {
            st = kamak_json_mut_write(b, params, c->alloc, &text, &len);
        }
        kamak_json_builder_free(b);
    }
    if (st != KAMAK_OK) {
        c->era = KAMAK__ERA_UNKNOWN;
        release_queued(c, st);
        return;
    }
    start_internal(c, KAMAK__RQ_INIT, KAMAK_STR(KAMAK_METHOD_INITIALIZE), (kamak_str){text, len});
    kamak__free(c->alloc, text);
}

/* Starts the probe (or initialize) unless one is in flight. @p first: a queued request. */
static void begin_handshake(kamak_client *c, kamak_client_request *first)
{
    if (c->handshake != NULL || c->closing) {
        return;
    }
    if (!c->has_modern) {
        start_initialize(c);
        return;
    }
    c->era = KAMAK__ERA_PROBING;
    if (first != NULL && first->kind == KAMAK__RQ_USER &&
        str_is(first->method, KAMAK_METHOD_SERVER_DISCOVER)) {
        first->probe = true; /* the application's own discover is the probe */
        bound_deadline(first);
        c->handshake = first;
        send_round(first);
        return;
    }
    start_internal(c, KAMAK__RQ_PROBE, KAMAK_STR(KAMAK_METHOD_SERVER_DISCOVER), KAMAK_STR(""));
}

static bool pick_version(kamak_client *c, const kamak_json *supported, kamak_str *out);

static void probe_done(kamak_client_request *rq)
{
    kamak_client *c = rq->c;
    kamak_status st = rq->status;
    const kamak_json *supported = NULL;
    if (st == KAMAK_OK) {
        supported = kamak_json_obj_get(rq->result, KAMAK_STR("supportedVersions"));
    } else if (st == KAMAK_ERR_RPC && rq->error_code == KAMAK_RPC_UNSUPPORTED_PROTOCOL_VERSION) {
        supported = kamak_json_obj_get(kamak_json_obj_get(rq->error, KAMAK_STR("data")),
                                       KAMAK_STR("supported"));
    }
    bool discovered = st == KAMAK_OK && kamak_json_type_of(supported) == KAMAK_JSON_ARRAY;
    kamak_str chosen;
    if (kamak_json_type_of(supported) == KAMAK_JSON_ARRAY && pick_version(c, supported, &chosen)) {
        c->version = chosen;
        c->era = KAMAK__ERA_MODERN;
        if (discovered) {
            store_server(c, rq->result, true);
        }
        release_queued(c, KAMAK_OK);
        return;
    }
    /* Not a legacy signal: the connection failed, or the application gave up. */
    bool failed = st == KAMAK_ERR_CANCELLED || st == KAMAK_ERR_NO_MEMORY ||
                  st == KAMAK_ERR_INVALID_ARGUMENT || st == KAMAK_ERR_UNAUTHORIZED ||
                  ((st == KAMAK_ERR_IO || st == KAMAK_ERR_TIMEOUT) && c->http &&
                   (rq->http_status == 0 || rq->http_status >= 500)) ||
                  (st == KAMAK_ERR_IO && !c->http);
    if (!failed) {
        if (rq->kind == KAMAK__RQ_USER && !discovered) {
            rq->status = KAMAK_ERR_UNSUPPORTED; /* server/discover: not in the legacy era */
        }
        start_initialize(c);
        return;
    }
    c->era = KAMAK__ERA_UNKNOWN;
    if (st == KAMAK_ERR_CANCELLED) {
        begin_handshake(c, NULL); /* the application cancelled its discover: probe anew */
        if (c->handshake == NULL) {
            release_queued(c, KAMAK_ERR_CANCELLED);
        }
        return;
    }
    release_queued(c, st == KAMAK_OK ? KAMAK_ERR_PROTOCOL : st);
}

static void init_done(kamak_client_request *rq)
{
    kamak_client *c = rq->c;
    kamak_status st = rq->status;
    kamak_str version = {NULL, 0};
    if (st == KAMAK_OK) {
        kamak_str chosen = json_str(kamak_json_obj_get(rq->result, KAMAK_STR("protocolVersion")));
        for (size_t i = 0; i < c->version_count; i++) {
            if (version_is_legacy(c->versions[i]) && kamak_str_eq(chosen, c->versions[i])) {
                version = c->versions[i];
            }
        }
        if (kamak_json_type_of(kamak_json_obj_get(rq->result, KAMAK_STR("capabilities"))) !=
            KAMAK_JSON_OBJECT) {
            st = KAMAK_ERR_PROTOCOL;
        } else if (version.ptr == NULL) {
            kamak__client_warn(c, "the server chose an unsupported protocol version", chosen, NULL);
            c->refused = true; /* the application should disconnect */
            st = KAMAK_ERR_UNSUPPORTED;
        }
    } else if (st == KAMAK_ERR_RPC) {
        kamak__client_warn(c, "initialize failed",
                           json_str(kamak_json_obj_get(rq->error, KAMAK_STR("message"))), NULL);
        st = KAMAK_ERR_UNSUPPORTED;
    }
    if (st != KAMAK_OK) {
        c->era = KAMAK__ERA_UNKNOWN;
        release_queued(c, st);
        return;
    }
    c->version = version;
    c->era = KAMAK__ERA_LEGACY;
    store_server(c, rq->result, false);
    static const char note[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"" KAMAK_NOTIFICATION_INITIALIZED "\"}";
    st = send_text(c, KAMAK_STR(KAMAK_NOTIFICATION_INITIALIZED), (kamak_str){note, sizeof note - 1},
                   true);
    if (st != KAMAK_OK) {
        c->era = KAMAK__ERA_UNKNOWN;
        release_queued(c, st);
        return;
    }
    if (c->tr.session != NULL) {
        c->tr.session(c->tr.ctx, c->version);
    }
    release_queued(c, KAMAK_OK);
}

static void handshake_done(kamak_client_request *rq)
{
    if (rq->kind == KAMAK__RQ_INIT) {
        init_done(rq);
    } else {
        probe_done(rq);
    }
}

/* ------------------------------------------------------------------------- */
/* Typed starters                                                            */
/* ------------------------------------------------------------------------- */

static kamak_status start_built(kamak_client *c, const char *method, kamak_json_builder *b,
                                kamak_json_mut *params, const kamak_client_request_options *o,
                                kamak_client_request **out)
{
    char *text = NULL;
    size_t len = 0;
    const kamak_allocator *alloc = c->alloc; /* a callback may destroy the client */
    kamak_status st = kamak_json_mut_write(b, params, alloc, &text, &len);
    kamak_json_builder_free(b);
    if (st == KAMAK_OK) {
        st = kamak_client_request_start(c, kamak_str_from_cstr(method), (kamak_str){text, len}, o,
                                        out);
    }
    kamak__free(alloc, text);
    return st;
}

/* {key: value} plus an optional JSON object member. */
static kamak_status start_simple(kamak_client *c, const char *method, const char *key,
                                 kamak_str value, const char *obj_key, kamak_str obj_text,
                                 const kamak_client_request_options *o, kamak_client_request **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || out == NULL || (value.ptr == NULL && value.len != 0) ||
        (obj_text.ptr == NULL && obj_text.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(c->alloc, &b));
    kamak_json_mut *params = kamak_json_mut_object(b);
    kamak_status st = KAMAK_OK;
    if (key != NULL && (value.len != 0 || obj_key != NULL)) {
        st = kamak_json_mut_obj_put(b, params, kamak_str_from_cstr(key),
                                    kamak_json_mut_string(b, value));
    }
    if (st == KAMAK_OK && obj_key != NULL && obj_text.len != 0) {
        kamak_json_mut *v = kamak_json_mut_parse(b, obj_text);
        st = kamak_json_mut_type_of(v) == KAMAK_JSON_OBJECT
                 ? kamak_json_mut_obj_put(b, params, kamak_str_from_cstr(obj_key), v)
                 : KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (st != KAMAK_OK) {
        kamak_json_builder_free(b);
        return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_INVALID_ARGUMENT;
    }
    return start_built(c, method, b, params, o, out);
}

kamak_status kamak_client_discover(kamak_client *c, const kamak_client_request_options *o,
                                   kamak_client_request **out)
{
    return kamak_client_request_start(c, KAMAK_STR(KAMAK_METHOD_SERVER_DISCOVER), KAMAK_STR(""), o,
                                      out);
}

kamak_status kamak_client_list_tools(kamak_client *c, kamak_str cursor,
                                     const kamak_client_request_options *o,
                                     kamak_client_request **out)
{
    return start_simple(c, KAMAK_METHOD_TOOLS_LIST, "cursor", cursor, NULL, KAMAK_STR(""), o, out);
}

kamak_status kamak_client_call_tool(kamak_client *c, kamak_str name, kamak_str arguments,
                                    const kamak_client_request_options *o,
                                    kamak_client_request **out)
{
    if (name.len == 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, KAMAK_METHOD_TOOLS_CALL, "name", name, "arguments",
                        arguments.len != 0 ? arguments : KAMAK_STR("{}"), o, out);
}

kamak_status kamak_client_get_task(kamak_client *c, kamak_str task_id,
                                   const kamak_client_request_options *o,
                                   kamak_client_request **out)
{
    if (task_id.len == 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, KAMAK_METHOD_TASKS_GET, "taskId", task_id, NULL, KAMAK_STR(""), o, out);
}

kamak_status kamak_client_update_task(kamak_client *c, kamak_str task_id, kamak_str input_responses,
                                      const kamak_client_request_options *o,
                                      kamak_client_request **out)
{
    if (task_id.len == 0 || input_responses.len == 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, KAMAK_METHOD_TASKS_UPDATE, "taskId", task_id, "inputResponses",
                        input_responses, o, out);
}

kamak_status kamak_client_cancel_task(kamak_client *c, kamak_str task_id,
                                      const kamak_client_request_options *o,
                                      kamak_client_request **out)
{
    if (task_id.len == 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, KAMAK_METHOD_TASKS_CANCEL, "taskId", task_id, NULL, KAMAK_STR(""), o,
                        out);
}

kamak_status kamak_client_list_resources(kamak_client *c, kamak_str cursor,
                                         const kamak_client_request_options *o,
                                         kamak_client_request **out)
{
    return start_simple(c, KAMAK_METHOD_RESOURCES_LIST, "cursor", cursor, NULL, KAMAK_STR(""), o,
                        out);
}

kamak_status kamak_client_list_resource_templates(kamak_client *c, kamak_str cursor,
                                                  const kamak_client_request_options *o,
                                                  kamak_client_request **out)
{
    return start_simple(c, KAMAK_METHOD_RESOURCES_TEMPLATES_LIST, "cursor", cursor, NULL,
                        KAMAK_STR(""), o, out);
}

kamak_status kamak_client_read_resource(kamak_client *c, kamak_str uri,
                                        const kamak_client_request_options *o,
                                        kamak_client_request **out)
{
    if (uri.len == 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, KAMAK_METHOD_RESOURCES_READ, "uri", uri, NULL, KAMAK_STR(""), o, out);
}

kamak_status kamak_client_list_prompts(kamak_client *c, kamak_str cursor,
                                       const kamak_client_request_options *o,
                                       kamak_client_request **out)
{
    return start_simple(c, KAMAK_METHOD_PROMPTS_LIST, "cursor", cursor, NULL, KAMAK_STR(""), o,
                        out);
}

kamak_status kamak_client_get_prompt(kamak_client *c, kamak_str name, kamak_str arguments,
                                     const kamak_client_request_options *o,
                                     kamak_client_request **out)
{
    if (name.len == 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, KAMAK_METHOD_PROMPTS_GET, "name", name, "arguments", arguments, o, out);
}

kamak_status kamak_client_complete(kamak_client *c, bool prompt, kamak_str ref, kamak_str arg_name,
                                   kamak_str arg_value, kamak_str context_arguments,
                                   const kamak_client_request_options *o,
                                   kamak_client_request **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || out == NULL || ref.len == 0 || arg_name.len == 0 ||
        (arg_value.ptr == NULL && arg_value.len != 0) ||
        (context_arguments.ptr == NULL && context_arguments.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(c->alloc, &b));
    kamak_json_mut *params = kamak_json_mut_object(b);
    kamak_json_mut *r = kamak_json_mut_object(b);
    kamak_json_mut *arg = kamak_json_mut_object(b);
    kamak_status st = kamak_json_mut_obj_put(
        b, r, KAMAK_STR("type"),
        kamak_json_mut_string(b, prompt ? KAMAK_STR("ref/prompt") : KAMAK_STR("ref/resource")));
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, r, prompt ? KAMAK_STR("name") : KAMAK_STR("uri"),
                                    kamak_json_mut_string(b, ref));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, params, KAMAK_STR("ref"), r);
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, arg, KAMAK_STR("name"), kamak_json_mut_string(b, arg_name));
    }
    if (st == KAMAK_OK) {
        st =
            kamak_json_mut_obj_put(b, arg, KAMAK_STR("value"), kamak_json_mut_string(b, arg_value));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, params, KAMAK_STR("argument"), arg);
    }
    if (st == KAMAK_OK && context_arguments.len != 0) {
        kamak_json_mut *args = kamak_json_mut_parse(b, context_arguments);
        kamak_json_mut *ctx = kamak_json_mut_object(b);
        st = kamak_json_mut_type_of(args) == KAMAK_JSON_OBJECT
                 ? kamak_json_mut_obj_put(b, ctx, KAMAK_STR("arguments"), args)
                 : KAMAK_ERR_INVALID_ARGUMENT;
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, params, KAMAK_STR("context"), ctx);
        }
    }
    if (st != KAMAK_OK) {
        kamak_json_builder_free(b);
        return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_INVALID_ARGUMENT;
    }
    return start_built(c, KAMAK_METHOD_COMPLETION_COMPLETE, b, params, o, out);
}

kamak_status kamak_client_ping(kamak_client *c, const kamak_client_request_options *o,
                               kamak_client_request **out)
{
    return kamak_client_request_start(c, KAMAK_STR(KAMAK_METHOD_PING), KAMAK_STR(""), o, out);
}

kamak_status kamak_client_set_log_level(kamak_client *c, kamak_log_level level,
                                        const kamak_client_request_options *o,
                                        kamak_client_request **out)
{
    const char *name = kamak_log_level_name(level);
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || out == NULL || name == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    client_enter(c); /* on_deprecation may destroy the client */
    client_deprecated(c, KAMAK_DEPRECATION_LOGGING,
                      "the client sent logging/setLevel; servers should log to stderr or use "
                      "OpenTelemetry");
    kamak_status st = start_simple(c, KAMAK_METHOD_LOGGING_SET_LEVEL, "level",
                                   kamak_str_from_cstr(name), NULL, KAMAK_STR(""), o, out);
    (void)client_leave(c);
    return st;
}

kamak_status kamak_client_subscribe_resource(kamak_client *c, kamak_str uri,
                                             const kamak_client_request_options *o,
                                             kamak_client_request **out)
{
    if (uri.len == 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, KAMAK_METHOD_RESOURCES_SUBSCRIBE, "uri", uri, NULL, KAMAK_STR(""), o,
                        out);
}

kamak_status kamak_client_unsubscribe_resource(kamak_client *c, kamak_str uri,
                                               const kamak_client_request_options *o,
                                               kamak_client_request **out)
{
    if (uri.len == 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return start_simple(c, KAMAK_METHOD_RESOURCES_UNSUBSCRIBE, "uri", uri, NULL, KAMAK_STR(""), o,
                        out);
}

kamak_status kamak_client_listen(kamak_client *c, const kamak_listen_filter *f,
                                 const kamak_client_request_options *o, kamak_client_request **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (c == NULL || out == NULL || !KAMAK__OPTS_VALID(f, kamak_listen_filter)) {
        return c == NULL || out == NULL ? KAMAK_ERR_INVALID_ARGUMENT
                                        : KAMAK__OPTS_ERROR(f, kamak_listen_filter);
    }
    /* Only the struct_size bytes the caller has are read; later fields read as zero. */
    kamak_listen_filter full = KAMAK_LISTEN_FILTER_INIT;
    memcpy(&full, f, f->struct_size);
    f = &full;
    if ((f->resource_uri_count != 0 && f->resource_uris == NULL) ||
        (f->task_id_count != 0 && f->task_ids == NULL)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(c->alloc, &b));
    kamak_json_mut *params = kamak_json_mut_object(b);
    kamak_json_mut *n = kamak_json_mut_object(b);
    kamak_status st = KAMAK_OK;
    if (f->tools_list_changed) {
        st = kamak_json_mut_obj_put(b, n, KAMAK_STR("toolsListChanged"),
                                    kamak_json_mut_bool(b, true));
    }
    if (st == KAMAK_OK && f->prompts_list_changed) {
        st = kamak_json_mut_obj_put(b, n, KAMAK_STR("promptsListChanged"),
                                    kamak_json_mut_bool(b, true));
    }
    if (st == KAMAK_OK && f->resources_list_changed) {
        st = kamak_json_mut_obj_put(b, n, KAMAK_STR("resourcesListChanged"),
                                    kamak_json_mut_bool(b, true));
    }
    if (st == KAMAK_OK && f->resource_uri_count != 0) {
        kamak_json_mut *arr = kamak_json_mut_array(b);
        for (size_t i = 0; st == KAMAK_OK && i < f->resource_uri_count; i++) {
            st = kamak_json_mut_arr_push(b, arr, kamak_json_mut_string(b, f->resource_uris[i]));
        }
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, n, KAMAK_STR("resourceSubscriptions"), arr);
        }
    }
    if (st == KAMAK_OK && f->task_id_count != 0) {
        kamak_json_mut *arr = kamak_json_mut_array(b);
        for (size_t i = 0; st == KAMAK_OK && i < f->task_id_count; i++) {
            st = kamak_json_mut_arr_push(b, arr, kamak_json_mut_string(b, f->task_ids[i]));
        }
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, n, KAMAK_STR("taskIds"), arr);
        }
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, params, KAMAK_STR("notifications"), n);
    }
    if (st != KAMAK_OK) {
        kamak_json_builder_free(b);
        return st;
    }
    return start_built(c, KAMAK_METHOD_SUBSCRIPTIONS_LISTEN, b, params, o, out);
}

/* ------------------------------------------------------------------------- */
/* Inbound messages                                                          */
/* ------------------------------------------------------------------------- */

static kamak_client_request *find_sent(kamak_client *c, const kamak_json *id, uint64_t exchange)
{
    int64_t want = 0;
    bool by_id = json_int(id, &want);
    if (!by_id && exchange == 0) {
        return NULL;
    }
    for (kamak_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        if (rq->state != KAMAK__RQ_SENT) {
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
static bool pick_version(kamak_client *c, const kamak_json *supported, kamak_str *out)
{
    for (size_t i = 0; i < c->version_count; i++) {
        if (version_is_legacy(c->versions[i])) {
            continue;
        }
        kamak_json_iter it;
        const kamak_json *v;
        if (!kamak_json_arr_iter_init(supported, &it)) {
            return false;
        }
        while ((v = kamak_json_arr_iter_next(&it)) != NULL) {
            if (kamak_str_eq(json_str(v), c->versions[i])) {
                *out = c->versions[i];
                return true;
            }
        }
    }
    return false;
}

static kamak_status start_task_rq(kamak_client_request *owner, const char *method,
                                  kamak_str responses, bool wait);
static void ask_inputs(kamak_client_request *rq, kamak_json_doc *doc, const kamak_json *reqs);

static void complete_round(kamak_client_request *rq)
{
    kamak_client *c = rq->c;
    char *text = NULL;
    size_t len = 0;
    kamak_status st = kamak_json_mut_write(rq->ib, rq->answers, c->alloc, &text, &len);
    release_inputs(rq);
    if (st == KAMAK_OK && rq->task_id.len != 0) {
        st = start_task_rq(rq, KAMAK_METHOD_TASKS_UPDATE, (kamak_str){text, len}, true);
        kamak__free(c->alloc, text);
        text = NULL;
        if (st == KAMAK_OK) {
            return;
        }
    }
    if (st != KAMAK_OK) {
        kamak__free(c->alloc, text);
        finish(rq, st);
        return;
    }
    kamak__free(c->alloc, rq->input_responses);
    rq->input_responses = text;
    rq->input_responses_len = len;
    send_round(rq);
}

static kamak_client_input_fn input_handler(const kamak_client *c, kamak_str method)
{
    if (str_is(method, KAMAK_METHOD_ELICITATION_CREATE)) {
        return c->o.on_elicit;
    }
    if (str_is(method, KAMAK_METHOD_SAMPLING_CREATE_MESSAGE)) {
        return c->o.on_sample;
    }
    if (str_is(method, KAMAK_METHOD_ROOTS_LIST)) {
        return c->o.on_roots;
    }
    return NULL;
}

/* An input_required result: ask the application, then retry. Takes doc. */
static void handle_input(kamak_client_request *rq, kamak_json_doc *doc, const kamak_json *result)
{
    kamak_client *c = rq->c;
    rq->state = KAMAK__RQ_INPUT;
    rq->exchange = 0;
    const kamak_json *reqs = kamak_json_obj_get(result, KAMAK_STR("inputRequests"));
    const kamak_json *state = kamak_json_obj_get(result, KAMAK_STR("requestState"));
    bool reqs_ok = reqs == NULL || kamak_json_type_of(reqs) == KAMAK_JSON_OBJECT;
    bool state_ok = state == NULL || kamak_json_type_of(state) == KAMAK_JSON_STRING;
    if (!reqs_ok || !state_ok || (reqs == NULL && state == NULL)) {
        kamak_json_doc_free(doc);
        finish(rq, KAMAK_ERR_PROTOCOL);
        return;
    }
    if (rq->rounds >= c->o.max_input_rounds) {
        kamak_json_doc_free(doc);
        finish(rq, KAMAK_ERR_LIMIT_EXCEEDED);
        return;
    }
    rq->rounds++;
    /* requestState and inputResponses belong to this round only. */
    kamak__free(c->alloc, rq->request_state);
    rq->request_state = NULL;
    kamak__free(c->alloc, rq->input_responses);
    rq->input_responses = NULL;
    kamak_status st = KAMAK_OK;
    if (state != NULL) {
        st = dup_text(c->alloc, json_str(state), &rq->request_state, &rq->request_state_len);
    }
    size_t count = reqs != NULL ? kamak_json_size(reqs) : 0;
    if (st != KAMAK_OK || count == 0) {
        kamak_json_doc_free(doc);
        if (st != KAMAK_OK) {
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
static void ask_inputs(kamak_client_request *rq, kamak_json_doc *doc, const kamak_json *reqs)
{
    kamak_client *c = rq->c;
    kamak_status st = KAMAK_OK;
    size_t count = kamak_json_size(reqs);
    rq->state = KAMAK__RQ_INPUT;
    if (count > c->o.max_input_requests) {
        kamak_json_doc_free(doc);
        finish(rq, KAMAK_ERR_LIMIT_EXCEEDED);
        return;
    }
    rq->ir_doc = doc;
    rq->inputs = (kamak_client_input **)kamak__calloc(c->alloc, count, sizeof *rq->inputs);
    if (rq->inputs == NULL || kamak_json_builder_create(c->alloc, &rq->ib) != KAMAK_OK ||
        (rq->answers = kamak_json_mut_object(rq->ib)) == NULL) {
        finish(rq, KAMAK_ERR_NO_MEMORY);
        return;
    }
    kamak_json_iter it;
    const kamak_json *v;
    kamak_str key;
    (void)kamak_json_obj_iter_init(reqs, &it);
    for (size_t i = 0; i < count && (v = kamak_json_obj_iter_next(&it, &key)) != NULL; i++) {
        /* Each on its own: a held handle outlives the round (see release_inputs). */
        kamak_client_input *in = kamak__calloc(c->alloc, 1, sizeof *in);
        if (in == NULL) {
            finish(rq, KAMAK_ERR_NO_MEMORY);
            return;
        }
        rq->inputs[i] = in;
        in->c = c;
        in->rq = rq;
        in->key = key;
        in->method = json_str(kamak_json_obj_get(v, KAMAK_STR("method")));
        in->params = kamak_json_obj_get(v, KAMAK_STR("params"));
        rq->input_count++;
    }
    rq->inputs_pending = rq->input_count;
    rq_enter(rq);
    rq->asking = true;
    for (size_t i = 0; st == KAMAK_OK && i < rq->input_count && rq->state == KAMAK__RQ_INPUT; i++) {
        kamak_client_input *in = rq->inputs[i];
        kamak_client_input_fn fn = input_handler(c, in->method);
        if (fn == NULL) {
            kamak__client_warn(c, "cannot answer the input request", in->method, NULL);
            st = KAMAK_ERR_UNSUPPORTED;
            break;
        }
        st = fn(in, c->o.user);
        if (st == KAMAK_PENDING && !in->answered) {
            in->held = true; /* the application answers it later */
        }
        if (st == KAMAK_PENDING || (st == KAMAK_OK && in->answered)) {
            st = KAMAK_OK;
        } else if (st == KAMAK_OK) {
            st = KAMAK_ERR_INVALID_ARGUMENT; /* returned KAMAK_OK without answering */
        }
    }
    rq->asking = false;
    if (rq->state == KAMAK__RQ_INPUT && !rq->free_late) {
        if (st != KAMAK_OK) {
            finish(rq, st);
        } else if (rq->inputs_pending == 0) {
            complete_round(rq);
        }
    } else if (rq->state == KAMAK__RQ_DONE) {
        release_inputs(rq);
    }
    (void)rq_leave(rq);
}

/* ------------------------------------------------------------------------- */
/* Tasks extension: following a task to its end                              */
/* ------------------------------------------------------------------------- */

#define KAMAK__POLL_DEFAULT_MS 1000u
#define KAMAK__POLL_MAX_MS 3600000u
/* While the server notifies, polls only guard against a lost notification. */
#define KAMAK__POLL_NOTIFIED_MS 30000u

/*
 * Starts the engine's tasks/get, tasks/update (with @p responses) or
 * tasks/cancel for the task of @p owner. With @p wait the owner waits for it;
 * a send failure finishes it, which finishes the owner. Fails only if the
 * request cannot be built.
 */
static kamak_status start_task_rq(kamak_client_request *owner, const char *method,
                                  kamak_str responses, bool wait)
{
    kamak_client *c = owner->c;
    kamak_json_builder *b = NULL;
    char *text = NULL;
    size_t len = 0;
    kamak_status st = kamak_json_builder_create(c->alloc, &b);
    if (st == KAMAK_OK) {
        kamak_json_mut *params = kamak_json_mut_object(b);
        st = kamak_json_mut_obj_put(b, params, KAMAK_STR("taskId"),
                                    kamak_json_mut_string(b, owner->task_id));
        if (st == KAMAK_OK && responses.len != 0) {
            st = kamak_json_mut_obj_put(b, params, KAMAK_STR("inputResponses"),
                                        kamak_json_mut_parse(b, responses));
        }
        if (st == KAMAK_OK) {
            st = kamak_json_mut_write(b, params, c->alloc, &text, &len);
        }
        kamak_json_builder_free(b);
    }
    kamak_client_request *r = NULL;
    if (st == KAMAK_OK) {
        st = rq_create(c, kamak_str_from_cstr(method), (kamak_str){text, len}, NULL, &r);
    }
    kamak__free(c->alloc, text);
    if (st != KAMAK_OK) {
        return st;
    }
    r->kind = KAMAK__RQ_TASK_OP;
    r->cacheable = false;
    if (wait) {
        r->owner = owner;
        owner->sub = r;
        owner->state = KAMAK__RQ_TASK;
        owner->poll_at = 0;
    }
    rq_enter(r);
    send_round(r);
    (void)rq_leave(r);
    return KAMAK_OK;
}

/* The request ends before its task did: cancel the task on the server. */
static void close_task(kamak_client_request *rq)
{
    if (!rq->task_open) {
        return;
    }
    rq->task_open = false;
    rq->poll_at = 0;
    if (!rq->c->destroying) {
        (void)start_task_rq(rq, KAMAK_METHOD_TASKS_CANCEL, KAMAK_STR(""), false);
    }
}

static void poll_now(kamak_client_request *rq)
{
    kamak_status st = start_task_rq(rq, KAMAK_METHOD_TASKS_GET, KAMAK_STR(""), true);
    if (st != KAMAK_OK) {
        finish(rq, st);
    }
}

static void schedule_poll(kamak_client_request *rq)
{
    uint32_t ms = rq->poll_ms;
    if (rq->task_notified && ms < KAMAK__POLL_NOTIFIED_MS) {
        ms = KAMAK__POLL_NOTIFIED_MS;
    }
    rq->state = KAMAK__RQ_TASK;
    rq->poll_at = kamak__client_now(rq->c) + ms;
    if (rq->poll_at == 0) {
        rq->poll_at = 1;
    }
}

static bool task_status_of(kamak_str s, kamak_task_status *out);

/* Waiting for the next poll (no tasks/ request in flight, no input being asked). */
static bool awaits_poll(const kamak_client_request *rq)
{
    return rq->state == KAMAK__RQ_TASK && rq->sub == NULL && rq->poll_at != 0;
}

/*
 * Subscribes to the task's notifications/tasks. They only prompt an early
 * tasks/get: a poll result is the one source of truth, so a late or
 * repeated notification can never answer an input request twice. Without
 * the subscription (refused, failed, or ended) the polls go on as before.
 */
static void start_task_listen(kamak_client_request *rq)
{
    kamak_client *c = rq->c;
    kamak_json_builder *b = NULL;
    char *text = NULL;
    size_t len = 0;
    kamak_status st = kamak_json_builder_create(c->alloc, &b);
    if (st == KAMAK_OK) {
        kamak_json_mut *params = kamak_json_mut_object(b);
        kamak_json_mut *n = kamak_json_mut_object(b);
        kamak_json_mut *ids = kamak_json_mut_array(b);
        st = kamak_json_mut_arr_push(b, ids, kamak_json_mut_string(b, rq->task_id));
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, n, KAMAK_STR("taskIds"), ids);
        }
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, params, KAMAK_STR("notifications"), n);
        }
        if (st == KAMAK_OK) {
            st = kamak_json_mut_write(b, params, c->alloc, &text, &len);
        }
        kamak_json_builder_free(b);
    }
    kamak_client_request *r = NULL;
    if (st == KAMAK_OK) {
        st = rq_create(c, KAMAK_STR(KAMAK_METHOD_SUBSCRIPTIONS_LISTEN), (kamak_str){text, len},
                       NULL, &r);
    }
    kamak__free(c->alloc, text);
    if (st != KAMAK_OK) {
        return; /* polls only */
    }
    r->kind = KAMAK__RQ_TASK_LISTEN;
    r->cacheable = false;
    r->deadline = 0; /* the task's request has the deadline */
    r->owner = rq;
    rq->listen = r;
    rq_enter(r);
    send_round(r); /* a failure finishes it: polls only */
    (void)rq_leave(r);
}

/* The engine's subscriptions/listen for a task ended: back to regular polls. */
static void task_listen_done(kamak_client_request *listen)
{
    kamak_client_request *rq = listen->owner;
    if (rq == NULL) {
        return;
    }
    listen->owner = NULL;
    rq->listen = NULL;
    if (rq->task_notified) {
        rq->task_notified = false;
        uint64_t at = kamak__client_now(rq->c) + rq->poll_ms;
        if (awaits_poll(rq) && at < rq->poll_at) {
            rq->poll_at = at != 0 ? at : 1;
        }
    }
}

/* Whether the JSON array @p arr holds the string @p s. */
static bool array_has(const kamak_json *arr, kamak_str s)
{
    kamak_json_iter it;
    const kamak_json *v;
    if (!kamak_json_arr_iter_init(arr, &it)) {
        return false;
    }
    while ((v = kamak_json_arr_iter_next(&it)) != NULL) {
        if (kamak_str_eq(json_str(v), s)) {
            return true;
        }
    }
    return false;
}

/* A notification on the engine's subscriptions/listen for a task. */
static void task_listen_note(kamak_client_request *listen, const kamak__rpc_msg *m)
{
    kamak_client_request *rq = listen->owner;
    if (rq == NULL || rq->state == KAMAK__RQ_DONE) {
        return;
    }
    if (str_is(m->method, KAMAK_NOTIFICATION_SUBSCRIPTIONS_ACKNOWLEDGED)) {
        const kamak_json *n = kamak_json_obj_get(m->params, KAMAK_STR("notifications"));
        if (!array_has(kamak_json_obj_get(n, KAMAK_STR("taskIds")), rq->task_id)) {
            drop_listen(rq); /* not offered: polls only */
            return;
        }
        rq->task_notified = true;
        if (awaits_poll(rq)) {
            schedule_poll(rq); /* at the slower pace */
        }
        return;
    }
    if (!str_is(m->method, KAMAK_NOTIFICATION_TASKS) ||
        !kamak_str_eq(json_str(kamak_json_obj_get(m->params, KAMAK_STR("taskId"))), rq->task_id) ||
        !awaits_poll(rq)) {
        return; /* a tasks/ request in flight shows the state anyway */
    }
    kamak_task_status status;
    if (task_status_of(json_str(kamak_json_obj_get(m->params, KAMAK_STR("status"))), &status) &&
        status == KAMAK_TASK_WORKING && rq->task_status == KAMAK_TASK_WORKING &&
        kamak_str_eq(json_str(kamak_json_obj_get(m->params, KAMAK_STR("statusMessage"))),
                     (kamak_str){rq->task_message, rq->task_message_len})) {
        return; /* nothing new */
    }
    rq_enter(rq);
    poll_now(rq);
    (void)rq_leave(rq);
}

static bool task_status_of(kamak_str s, kamak_task_status *out)
{
    static const char *const names[] = {"working", "input_required", "completed", "failed",
                                        "cancelled"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (str_is(s, names[i])) {
            *out = (kamak_task_status)(i + 1);
            return true;
        }
    }
    return false;
}

/* Reports a new status or message to on_task. Returns false if the request ended. */
static bool report_task(kamak_client_request *rq, kamak_task_status status, kamak_str message)
{
    if (status == rq->task_status &&
        kamak_str_eq(message, (kamak_str){rq->task_message, rq->task_message_len})) {
        return true;
    }
    rq->task_status = status;
    kamak__free(rq->c->alloc, rq->task_message);
    rq->task_message = NULL;
    rq->task_message_len = 0;
    if (message.len != 0 &&
        dup_text(rq->c->alloc, message, &rq->task_message, &rq->task_message_len) != KAMAK_OK) {
        finish(rq, KAMAK_ERR_NO_MEMORY);
        return false;
    }
    if (rq->o.on_task != NULL) {
        rq_enter(rq);
        rq->o.on_task(rq, rq->task_id, status, message, rq->o.user);
        if (!rq_leave(rq)) {
            return false;
        }
    }
    return rq->state != KAMAK__RQ_DONE;
}

/*
 * A Task object: from the CreateTaskResult, or (@p detailed) a tasks/get
 * result, which carries the input requests, the result or the error. Reports
 * it, then acts on its status. Takes doc.
 */
static void apply_task(kamak_client_request *rq, kamak_json_doc *doc, const kamak_json *task,
                       bool detailed)
{
    kamak_client *c = rq->c;
    rq->state = KAMAK__RQ_TASK;
    rq->exchange = 0;
    kamak_task_status status;
    const kamak_json *msg = kamak_json_obj_get(task, KAMAK_STR("statusMessage"));
    if (!task_status_of(json_str(kamak_json_obj_get(task, KAMAK_STR("status"))), &status) ||
        !kamak_str_eq(json_str(kamak_json_obj_get(task, KAMAK_STR("taskId"))), rq->task_id) ||
        (msg != NULL && kamak_json_type_of(msg) != KAMAK_JSON_STRING)) {
        kamak_json_doc_free(doc);
        finish(rq, KAMAK_ERR_PROTOCOL);
        return;
    }
    int64_t interval = 0;
    if (json_int(kamak_json_obj_get(task, KAMAK_STR("pollIntervalMs")), &interval) &&
        interval > 0) {
        rq->poll_ms = interval > KAMAK__POLL_MAX_MS ? KAMAK__POLL_MAX_MS : (uint32_t)interval;
    }
    if (status != KAMAK_TASK_WORKING && status != KAMAK_TASK_INPUT_REQUIRED) {
        rq->task_open = false; /* terminal: nothing to cancel */
    }
    if (!report_task(rq, status, json_str(msg))) {
        kamak_json_doc_free(doc);
        return;
    }
    if (status == KAMAK_TASK_CANCELLED) {
        kamak_json_doc_free(doc);
        finish(rq, KAMAK_ERR_CANCELLED);
        return;
    }
    if (status == KAMAK_TASK_WORKING) {
        kamak_json_doc_free(doc);
        schedule_poll(rq);
        return;
    }
    if (!detailed) {
        /* The CreateTaskResult has no input requests, result or error: fetch them. */
        kamak_json_doc_free(doc);
        poll_now(rq);
        return;
    }
    if (status == KAMAK_TASK_INPUT_REQUIRED) {
        const kamak_json *reqs = kamak_json_obj_get(task, KAMAK_STR("inputRequests"));
        if (kamak_json_type_of(reqs) != KAMAK_JSON_OBJECT) {
            kamak_json_doc_free(doc);
            finish(rq, KAMAK_ERR_PROTOCOL);
        } else if (kamak_json_size(reqs) == 0) {
            kamak_json_doc_free(doc); /* answered meanwhile: look again later */
            schedule_poll(rq);
        } else if (rq->rounds >= c->o.max_input_rounds) {
            kamak_json_doc_free(doc);
            finish(rq, KAMAK_ERR_LIMIT_EXCEEDED);
        } else {
            rq->rounds++;
            ask_inputs(rq, doc, reqs);
        }
        return;
    }
    const char *field = status == KAMAK_TASK_COMPLETED ? "result" : "error";
    const kamak_json *v = kamak_json_obj_get(task, kamak_str_from_cstr(field));
    int64_t code = 0;
    if (kamak_json_type_of(v) != KAMAK_JSON_OBJECT ||
        (status == KAMAK_TASK_FAILED &&
         !json_int(kamak_json_obj_get(v, KAMAK_STR("code")), &code))) {
        kamak_json_doc_free(doc);
        finish(rq, KAMAK_ERR_PROTOCOL);
        return;
    }
    kamak_json_doc_free(rq->doc);
    rq->doc = doc;
    if (status == KAMAK_TASK_COMPLETED) {
        rq->result = v;
        finish(rq, KAMAK_OK);
    } else {
        rq->error = v;
        rq->error_code = code;
        finish(rq, KAMAK_ERR_RPC);
    }
}

/* A CreateTaskResult for a tools/call. Takes doc. */
static void task_created(kamak_client_request *rq, kamak_json_doc *doc, const kamak_json *result)
{
    kamak_str id = json_str(kamak_json_obj_get(result, KAMAK_STR("taskId")));
    if (id.len == 0) {
        kamak_json_doc_free(doc);
        finish(rq, KAMAK_ERR_PROTOCOL);
        return;
    }
    rq->task_id = kamak_arena_strdup(rq->arena, id);
    if (rq->task_id.ptr == NULL) {
        kamak_json_doc_free(doc);
        finish(rq, KAMAK_ERR_NO_MEMORY);
        return;
    }
    rq->task_open = true;
    rq->poll_ms = KAMAK__POLL_DEFAULT_MS;
    kamak_task_status status;
    if (task_status_of(json_str(kamak_json_obj_get(result, KAMAK_STR("status"))), &status) &&
        (status == KAMAK_TASK_WORKING || status == KAMAK_TASK_INPUT_REQUIRED)) {
        start_task_listen(rq);
    }
    apply_task(rq, doc, result, false);
}

/* The engine's tasks/get or tasks/update for a task ended. */
static void task_sub_done(kamak_client_request *sub)
{
    kamak_client_request *rq = sub->owner;
    if (rq == NULL) {
        return; /* tasks/cancel, or the owner gave up */
    }
    sub->owner = NULL;
    rq->sub = NULL;
    rq_enter(rq);
    if (sub->status == KAMAK_ERR_RPC) {
        /* For example the task expired: the request fails with the server's error. */
        kamak_json_doc_free(rq->doc);
        rq->doc = sub->doc;
        sub->doc = NULL;
        rq->error = sub->error;
        rq->error_code = sub->error_code;
        finish(rq, KAMAK_ERR_RPC);
    } else if (sub->status != KAMAK_OK) {
        rq->http_status = sub->http_status;
        finish(rq, sub->status);
    } else if (str_is(sub->method, KAMAK_METHOD_TASKS_GET)) {
        kamak_json_doc *doc = sub->doc;
        sub->doc = NULL;
        apply_task(rq, doc, sub->result, true);
    } else {
        poll_now(rq); /* tasks/update accepted: look at the task again */
    }
    (void)rq_leave(rq);
}

/* Sends the first tasks/get that is due; returns false if none is. */
static bool poll_one(kamak_client *c, uint64_t now)
{
    for (kamak_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        if (rq->state == KAMAK__RQ_TASK && rq->sub == NULL && rq->poll_at != 0 &&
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
#define KAMAK__REFRESH_PAGES 32u

/* Fetches a tools/list page for @p owner. On failure the HeaderMismatch error stands. */
static void start_refresh(kamak_client_request *owner, kamak_str cursor)
{
    kamak_client *c = owner->c;
    kamak_json_builder *b = NULL;
    char *text = NULL;
    size_t len = 0;
    kamak_status st = kamak_json_builder_create(c->alloc, &b);
    if (st == KAMAK_OK) {
        kamak_json_mut *params = kamak_json_mut_object(b);
        if (cursor.len != 0) {
            st = kamak_json_mut_obj_put(b, params, KAMAK_STR("cursor"),
                                        kamak_json_mut_string(b, cursor));
        }
        if (st == KAMAK_OK) {
            st = kamak_json_mut_write(b, params, c->alloc, &text, &len);
        }
        kamak_json_builder_free(b);
    }
    kamak_client_request *r = NULL;
    if (st == KAMAK_OK) {
        st = rq_create(c, KAMAK_STR(KAMAK_METHOD_TOOLS_LIST), (kamak_str){text, len}, NULL, &r);
    }
    kamak__free(c->alloc, text);
    if (st != KAMAK_OK) {
        finish(owner, KAMAK_ERR_RPC);
        return;
    }
    r->kind = KAMAK__RQ_REFRESH;
    r->cacheable = false;
    r->owner = owner;
    owner->sub = r;
    owner->refresh_pages++;
    rq_enter(r);
    send_round(r); /* a failure finishes it, which finishes the owner */
    (void)rq_leave(r);
}

/* A refresh page completed: fetch the next one, or retry the tools/call. */
static void refresh_done(kamak_client_request *refresh)
{
    kamak_client_request *owner = refresh->owner;
    if (owner == NULL) {
        return;
    }
    kamak_client *c = owner->c;
    refresh->owner = NULL;
    owner->sub = NULL;
    rq_enter(owner);
    if (refresh->status != KAMAK_OK) {
        finish(owner, KAMAK_ERR_RPC);
    } else {
        kamak_str cursor = json_str(kamak_json_obj_get(refresh->result, KAMAK_STR("nextCursor")));
        if (cursor.len != 0 && kamak__tools_find(c, owner->name) == NULL &&
            owner->refresh_pages < KAMAK__REFRESH_PAGES) {
            start_refresh(owner, cursor);
        } else {
            kamak_json_doc_free(owner->doc);
            owner->doc = NULL;
            owner->error = NULL;
            owner->error_code = 0;
            send_round(owner);
        }
    }
    (void)rq_leave(owner);
}

/* A response to the request's current round. Takes doc. */
static void handle_response(kamak_client_request *rq, kamak_json_doc *doc, const kamak__rpc_msg *m)
{
    kamak_client *c = rq->c;
    if (m->kind == KAMAK__RPC_ERROR) {
        int64_t code = 0;
        (void)json_int(kamak_json_obj_get(m->error, KAMAK_STR("code")), &code);
        kamak_str chosen;
        const kamak_json *data = kamak_json_obj_get(m->error, KAMAK_STR("data"));
        if (code == KAMAK_RPC_UNSUPPORTED_PROTOCOL_VERSION && !rq->legacy &&
            rq->version_retries == 0 &&
            pick_version(c, kamak_json_obj_get(data, KAMAK_STR("supported")), &chosen)) {
            kamak_json_doc_free(doc);
            c->version = chosen;
            rq->version_retries++;
            rq->exchange = 0;
            send_round(rq);
            return;
        }
        kamak_json_doc_free(rq->doc);
        rq->doc = doc;
        rq->error = m->error;
        rq->error_code = code;
        if (code == KAMAK_RPC_HEADER_MISMATCH && c->http && !rq->legacy &&
            rq->kind == KAMAK__RQ_USER && !rq->header_retried &&
            str_is(rq->method, KAMAK_METHOD_TOOLS_CALL)) {
            /* The tool's x-mcp-header parameters may have changed (spec SHOULD). */
            rq->header_retried = true;
            rq->exchange = 0;
            rq->state = KAMAK__RQ_REFRESHING;
            kamak__cache_invalidate(c, KAMAK_STR(KAMAK_METHOD_TOOLS_LIST), KAMAK_STR(""));
            start_refresh(rq, KAMAK_STR(""));
            return;
        }
        finish(rq, KAMAK_ERR_RPC);
        return;
    }
    if (kamak_json_type_of(m->result) != KAMAK_JSON_OBJECT) {
        kamak_json_doc_free(doc);
        finish(rq, KAMAK_ERR_PROTOCOL);
        return;
    }
    const kamak_json *rt = kamak_json_obj_get(m->result, KAMAK_STR("resultType"));
    kamak_str type = rt != NULL ? json_str(rt) : KAMAK_STR(KAMAK_RESULT_TYPE_COMPLETE);
    if (str_is(type, KAMAK_RESULT_TYPE_INPUT_REQUIRED)) {
        if (rq->legacy) {
            /* Not in this era: the answers could not be sent. */
            kamak_json_doc_free(doc);
            finish(rq, KAMAK_ERR_PROTOCOL);
            return;
        }
        handle_input(rq, doc, m->result);
        return;
    }
    if (str_is(type, KAMAK_RESULT_TYPE_TASK) && c->o.tasks && rq->kind == KAMAK__RQ_USER &&
        !rq->legacy && rq->task_id.len == 0 && str_is(rq->method, KAMAK_METHOD_TOOLS_CALL)) {
        task_created(rq, doc, m->result);
        return;
    }
    rq->doc = doc;
    rq->result = m->result;
    if (str_is(type, KAMAK_RESULT_TYPE_TASK) && c->tasks_declared && !c->o.tasks) {
        finish(rq, KAMAK_OK); /* the application drives its tasks itself */
        return;
    }
    if (!str_is(type, KAMAK_RESULT_TYPE_COMPLETE)) {
        finish(rq, KAMAK_ERR_UNSUPPORTED);
        return;
    }
    kamak_status st = KAMAK_OK;
    if (c->http && !rq->legacy && str_is(rq->method, KAMAK_METHOD_TOOLS_LIST)) {
        st = kamak__tools_filter(c, rq);
    }
    if (!rq->legacy && !rq->probe && str_is(rq->method, KAMAK_METHOD_SERVER_DISCOVER)) {
        store_server(c, rq->result, true);
    }
    if (st == KAMAK_OK && rq->cacheable && rq->rounds == 0) {
        kamak_str key = cache_key(rq);
        if (key.ptr != NULL) {
            kamak__cache_put(
                c, key, str_is(rq->method, KAMAK_METHOD_RESOURCES_READ) ? rq->name : KAMAK_STR(""),
                rq->auth, rq->result);
        }
    }
    finish(rq, st);
}

static void invalidate_for(kamak_client *c, kamak_str method, const kamak_json *params)
{
    if (str_is(method, KAMAK_NOTIFICATION_TOOLS_LIST_CHANGED)) {
        kamak__cache_invalidate(c, KAMAK_STR(KAMAK_METHOD_TOOLS_LIST), KAMAK_STR(""));
    } else if (str_is(method, KAMAK_NOTIFICATION_PROMPTS_LIST_CHANGED)) {
        kamak__cache_invalidate(c, KAMAK_STR(KAMAK_METHOD_PROMPTS_LIST), KAMAK_STR(""));
    } else if (str_is(method, KAMAK_NOTIFICATION_RESOURCES_LIST_CHANGED)) {
        kamak__cache_invalidate(c, KAMAK_STR(KAMAK_METHOD_RESOURCES_LIST), KAMAK_STR(""));
        kamak__cache_invalidate(c, KAMAK_STR(KAMAK_METHOD_RESOURCES_TEMPLATES_LIST), KAMAK_STR(""));
    } else if (str_is(method, KAMAK_NOTIFICATION_RESOURCES_UPDATED)) {
        kamak_str uri = json_str(kamak_json_obj_get(params, KAMAK_STR("uri")));
        if (uri.ptr != NULL) {
            kamak__cache_invalidate(c, KAMAK_STR(KAMAK_METHOD_RESOURCES_READ), uri);
        }
    }
}

static bool same_id(const kamak_json *a, const kamak_json *b)
{
    int64_t x = 0;
    int64_t y = 0;
    if (json_int(a, &x) && json_int(b, &y)) {
        return x == y;
    }
    kamak_str sa = json_str(a);
    kamak_str sb = json_str(b);
    return sa.ptr != NULL && sb.ptr != NULL && kamak_str_eq(sa, sb);
}

/*
 * The server ended one of the client's subscriptions/listen. A modern server
 * may cancel nothing else, and a legacy one only its own requests.
 */
static void listen_cancelled(kamak_client *c, uint64_t exchange, const kamak_json *params)
{
    const kamak_json *id = kamak_json_obj_get(params, KAMAK_STR("requestId"));
    int64_t n = 0;
    kamak_client_request *rq = json_int(id, &n) ? find_sent(c, id, exchange) : NULL;
    if (rq == NULL || rq->legacy || !str_is(rq->method, KAMAK_METHOD_SUBSCRIPTIONS_LISTEN)) {
        return;
    }
    if (c->http && c->tr.cancel != NULL) {
        c->tr.cancel(c->tr.ctx, rq->exchange);
    }
    rq->exchange = 0;
    finish(rq, KAMAK_ERR_CANCELLED);
}

static void handle_notification(kamak_client *c, uint64_t exchange, const kamak__rpc_msg *m)
{
    invalidate_for(c, m->method, m->params);
    if (str_is(m->method, KAMAK_NOTIFICATION_CANCELLED)) {
        const kamak_json *id = kamak_json_obj_get(m->params, KAMAK_STR("requestId"));
        for (kamak_client_input *in = c->server_inputs; in != NULL; in = in->next) {
            if (same_id(in->id, id)) {
                in->cancelled = true; /* its answer is no longer wanted */
            }
        }
    }
    kamak_client_request *rq = NULL;
    if (str_is(m->method, KAMAK_NOTIFICATION_PROGRESS)) {
        int64_t token = 0;
        if (!json_int(kamak_json_obj_get(m->params, KAMAK_STR("progressToken")), &token) ||
            token == 0) {
            return;
        }
        for (rq = c->live; rq != NULL; rq = rq->next) {
            if (rq->progress_token == token && rq->state != KAMAK__RQ_DONE) {
                break;
            }
        }
        if (rq != NULL && rq->o.on_progress != NULL) {
            double progress = 0;
            double total = -1;
            if (kamak_json_get_double(kamak_json_obj_get(m->params, KAMAK_STR("progress")),
                                      &progress) != KAMAK_OK) {
                progress = 0;
            }
            const kamak_json *t = kamak_json_obj_get(m->params, KAMAK_STR("total"));
            if (t != NULL && kamak_json_get_double(t, &total) != KAMAK_OK) {
                total = -1;
            }
            kamak_str message = json_str(kamak_json_obj_get(m->params, KAMAK_STR("message")));
            rq_enter(rq);
            rq->o.on_progress(rq, progress, total, message, rq->o.user);
            (void)rq_leave(rq);
        }
        return;
    }
    if (exchange != 0) {
        for (rq = c->live; rq != NULL; rq = rq->next) {
            if (rq->exchange == exchange && rq->state == KAMAK__RQ_SENT) {
                break;
            }
        }
    }
    if (rq == NULL) {
        const kamak_json *meta = kamak_json_obj_get(m->params, KAMAK_STR("_meta"));
        int64_t sid = 0;
        if (json_int(kamak_json_obj_get(meta, KAMAK_STR(KAMAK_META_SUBSCRIPTION_ID)), &sid)) {
            for (rq = c->live; rq != NULL; rq = rq->next) {
                if (rq->id == sid && rq->state == KAMAK__RQ_SENT &&
                    str_is(rq->method, KAMAK_METHOD_SUBSCRIPTIONS_LISTEN)) {
                    break;
                }
            }
        }
    }
    if (rq != NULL && rq->kind == KAMAK__RQ_TASK_LISTEN) {
        rq_enter(rq);
        task_listen_note(rq, m);
        (void)rq_leave(rq);
    } else if (rq != NULL && rq->o.on_notification != NULL) {
        rq_enter(rq);
        rq->o.on_notification(c, rq, m->method, m->params, rq->o.user);
        (void)rq_leave(rq);
    } else if (c->o.on_notification != NULL) {
        /* Not the engine's own requests, nor one the application freed. */
        bool user = rq != NULL && rq->kind == KAMAK__RQ_USER;
        c->o.on_notification(c, user ? rq : NULL, m->method, m->params, c->o.user);
    }
    if (str_is(m->method, KAMAK_NOTIFICATION_CANCELLED)) {
        listen_cancelled(c, exchange, m->params);
    }
}

/* ---- Requests from a legacy-era server ---------------------------------- */

static void server_input_free(kamak_client_input *in)
{
    kamak_client *c = in->c;
    if (in->prev != NULL) {
        in->prev->next = in->next;
    } else if (c->server_inputs == in) {
        c->server_inputs = in->next;
    }
    if (in->next != NULL) {
        in->next->prev = in->prev;
    }
    kamak_json_doc_free(in->doc);
    kamak__free(c->alloc, in);
}

/* Sends the response to a request from the server: result (JSON text) or an error. */
static kamak_status reply_to_server(kamak_client *c, const kamak_json *id, kamak_str result,
                                    int64_t code, kamak_str message)
{
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(c->alloc, &b));
    kamak_json_mut *msg;
    if (result.ptr != NULL) {
        kamak_json_mut *r = kamak_json_mut_parse(b, result);
        msg = kamak_json_mut_type_of(r) == KAMAK_JSON_OBJECT ? kamak__rpc_result(b, id, r) : NULL;
    } else {
        msg = kamak__rpc_error(b, id, code, message, NULL);
    }
    char *text = NULL;
    size_t len = 0;
    kamak_status st = msg != NULL ? kamak_json_mut_write(b, msg, c->alloc, &text, &len)
                      : kamak_json_builder_status(b) == KAMAK_ERR_NO_MEMORY
                          ? KAMAK_ERR_NO_MEMORY
                          : KAMAK_ERR_INVALID_ARGUMENT;
    kamak_json_builder_free(b);
    if (st == KAMAK_OK) {
        /* Like initialize, a reply before initialized carries no protocol version. */
        st = send_text(c, KAMAK_STR(""), (kamak_str){text, len}, c->era != KAMAK__ERA_INITIALIZING);
    }
    kamak__free(c->alloc, text);
    return st;
}

static kamak_status fail_server_input(kamak_client_input *in, kamak_status status)
{
    in->answered = true;
    if (in->cancelled) {
        return KAMAK_OK;
    }
    bool unsupported = status == KAMAK_ERR_UNSUPPORTED;
    return reply_to_server(in->c, in->id, (kamak_str){NULL, 0},
                           unsupported ? KAMAK_RPC_METHOD_NOT_FOUND : KAMAK_RPC_INTERNAL_ERROR,
                           unsupported ? KAMAK_STR("Method not found")
                                       : kamak_str_from_cstr(kamak_status_str(status)));
}

/* Takes doc. Before initialized a server may only ping (2025-11-25 lifecycle). */
static kamak_status answer_before_init(kamak_client *c, kamak_json_doc *doc,
                                       const kamak__rpc_msg *m)
{
    kamak_status st = KAMAK_OK;
    if (m->id != NULL && str_is(m->method, KAMAK_METHOD_PING)) {
        st = reply_to_server(c, m->id, KAMAK_STR("{}"), 0, KAMAK_STR(""));
    } else if (m->id != NULL) {
        kamak__client_warn(c, "refused a request from the server before initialized", m->method,
                           NULL);
        st = reply_to_server(c, m->id, (kamak_str){NULL, 0}, KAMAK_RPC_METHOD_NOT_FOUND,
                             KAMAK_STR("Method not found"));
    }
    kamak_json_doc_free(doc);
    return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_OK;
}

/* Takes doc. */
static kamak_status handle_server_request(kamak_client *c, uint64_t exchange, kamak_json_doc *doc,
                                          const kamak__rpc_msg *m)
{
    if (m->id == NULL) {
        kamak_json_doc_free(doc);
        return KAMAK_OK;
    }
    if (str_is(m->method, KAMAK_METHOD_PING)) {
        kamak_status st = reply_to_server(c, m->id, KAMAK_STR("{}"), 0, KAMAK_STR(""));
        kamak_json_doc_free(doc);
        return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_OK;
    }
    kamak_client_input_fn fn = input_handler(c, m->method);
    if (fn == NULL) {
        kamak__client_warn(c, "cannot answer the request from the server", m->method, NULL);
        kamak_status st =
            reply_to_server(c, m->id, (kamak_str){NULL, 0}, KAMAK_RPC_METHOD_NOT_FOUND,
                            KAMAK_STR("Method not found"));
        kamak_json_doc_free(doc);
        return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_OK;
    }
    kamak_client_input *in = kamak__calloc(c->alloc, 1, sizeof *in);
    if (in == NULL) {
        kamak_json_doc_free(doc);
        return KAMAK_ERR_NO_MEMORY;
    }
    in->c = c;
    in->legacy = true;
    in->doc = doc;
    in->id = m->id;
    in->key = KAMAK_STR("");
    in->method = m->method;
    in->params = m->params;
    if (exchange != 0) {
        for (kamak_client_request *rq = c->live; rq != NULL; rq = rq->next) {
            if (rq->state == KAMAK__RQ_SENT && rq->exchange == exchange) {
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
    kamak_status st = fn(in, c->o.user);
    in->in_callback = false;
    if (st == KAMAK_PENDING && !in->answered) {
        return KAMAK_OK; /* answered later */
    }
    if (!in->answered) {
        (void)fail_server_input(
            in, st == KAMAK_OK || st == KAMAK_PENDING ? KAMAK_ERR_INVALID_ARGUMENT : st);
    }
    server_input_free(in);
    return KAMAK_OK;
}

/* Takes doc, which holds one message. */
static kamak_status deliver_one(kamak_client *c, uint64_t exchange, kamak_json_doc *doc)
{
    kamak__rpc_msg m;
    kamak__rpc_classify(kamak_json_doc_root(doc), &m);
    switch (m.kind) {
    case KAMAK__RPC_RESULT:
    case KAMAK__RPC_ERROR: {
        /* An error with a null id answers the exchange's request, if it has one. */
        kamak_client_request *rq = find_sent(c, m.id, exchange);
        if (rq == NULL) {
            kamak_str why = {NULL, 0};
            if (m.kind == KAMAK__RPC_ERROR && m.id == NULL) {
                if (kamak_json_get_string(kamak_json_obj_get(m.error, KAMAK_STR("message")),
                                          &why) != KAMAK_OK) {
                    why = (kamak_str){NULL, 0};
                }
                kamak__client_warn(c, "the server reported an error without an id", why, NULL);
            }
            kamak_json_doc_free(doc);
            return KAMAK_OK; /* late or unknown: the request is gone */
        }
        handle_response(rq, doc, &m);
        return KAMAK_OK;
    }
    case KAMAK__RPC_NOTIFICATION:
        handle_notification(c, exchange, &m);
        break;
    case KAMAK__RPC_REQUEST:
        if (c->era == KAMAK__ERA_LEGACY) {
            return handle_server_request(c, exchange, doc, &m);
        }
        if (c->era == KAMAK__ERA_INITIALIZING) {
            return answer_before_init(c, doc, &m);
        }
        kamak__client_warn(c, "ignored a request from the server", m.method, NULL);
        break;
    case KAMAK__RPC_INVALID:
    default:
        kamak__client_warn(c, "dropped an invalid message", (kamak_str){NULL, 0}, m.reason);
        break;
    }
    kamak_json_doc_free(doc);
    return KAMAK_OK;
}

/* Delivers the messages of a batch in order. Each gets a document of its own to keep. */
static kamak_status deliver_batch(kamak_client *c, uint64_t exchange, const kamak_json *messages)
{
    kamak_json_iter it;
    const kamak_json *m;
    if (!kamak_json_arr_iter_init(messages, &it)) {
        return KAMAK_OK;
    }
    while (!c->closing && (m = kamak_json_arr_iter_next(&it)) != NULL) {
        char *text = NULL;
        size_t len = 0;
        kamak_json_doc *doc = NULL;
        kamak_status st = kamak_json_write(m, c->alloc, &text, &len);
        if (st == KAMAK_OK) {
            st = kamak__client_reparse(c, (kamak_str){text, len}, &doc);
            kamak_free(c->alloc, text);
        }
        if (st == KAMAK_OK) {
            st = deliver_one(c, exchange, doc);
        }
        if (st == KAMAK_ERR_NO_MEMORY) {
            return st;
        }
    }
    return KAMAK_OK;
}

static kamak_status deliver(kamak_client *c, uint64_t exchange, kamak_str message)
{
    kamak_json_doc *doc = NULL;
    kamak_status st = kamak_json_parse(message.ptr, message.len, &c->limits, c->alloc, &doc, NULL);
    if (st == KAMAK_ERR_NO_MEMORY) {
        return st;
    }
    if (st != KAMAK_OK) {
        kamak__client_warn(c, "dropped a malformed message", (kamak_str){NULL, 0},
                           kamak_status_str(st));
        return KAMAK_OK;
    }
    /* Only revision 2025-03-26 has batches; anywhere else an array is an invalid message. */
    if (kamak_json_size(kamak_json_doc_root(doc)) != 0 &&
        kamak_json_type_of(kamak_json_doc_root(doc)) == KAMAK_JSON_ARRAY &&
        c->era == KAMAK__ERA_LEGACY && str_is(c->version, KAMAK_PROTOCOL_2025_03_26)) {
        st = deliver_batch(c, exchange, kamak_json_doc_root(doc));
        kamak_json_doc_free(doc);
        return st;
    }
    return deliver_one(c, exchange, doc);
}

kamak_status kamak_client_deliver(kamak_client *c, uint64_t exchange, kamak_str message)
{
    if (c == NULL || (message.ptr == NULL && message.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (c->closing) {
        return KAMAK_OK; /* destroyed by a callback: nobody wants it */
    }
    client_enter(c);
    kamak_status st = deliver(c, exchange, message);
    (void)client_leave(c);
    return st;
}

static void exchange_end(kamak_client *c, uint64_t exchange, kamak_status status, int http_status)
{
    kamak_client_request *rq = find_sent(c, NULL, exchange);
    if (rq == NULL) {
        return;
    }
    rq->http_status = http_status;
    rq->exchange = 0;
    /* The session expired: start a new one and send the request again, once. */
    if (http_status == 404 && rq->legacy && rq->kind == KAMAK__RQ_USER && rq->reinits == 0 &&
        c->era == KAMAK__ERA_LEGACY) {
        rq->reinits++;
        rq->state = KAMAK__RQ_QUEUED;
        if (c->tr.session != NULL) {
            c->tr.session(c->tr.ctx, KAMAK_STR(""));
        }
        rq_enter(rq);
        start_initialize(c);
        (void)rq_leave(rq);
        return;
    }
    /* Another request saw the same expiry first: wait for its new session. */
    if (http_status == 404 && rq->legacy && rq->kind == KAMAK__RQ_USER && rq->reinits == 0 &&
        c->era == KAMAK__ERA_INITIALIZING) {
        rq->reinits++;
        rq->state = KAMAK__RQ_QUEUED;
        return;
    }
    finish(rq, status != KAMAK_OK ? status : KAMAK_ERR_IO);
}

void kamak_client_exchange_end(kamak_client *c, uint64_t exchange, kamak_status status,
                               int http_status)
{
    if (c == NULL || exchange == 0) {
        return;
    }
    client_enter(c);
    exchange_end(c, exchange, status, http_status);
    (void)client_leave(c);
}

bool kamak_client_exchange_pending(const kamak_client *c, uint64_t exchange)
{
    if (c == NULL || exchange == 0) {
        return false;
    }
    for (const kamak_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        if (rq->state == KAMAK__RQ_SENT && rq->exchange == exchange) {
            return true;
        }
    }
    return false;
}

/* Completes the first request in flight that matches; returns false if none. */
static bool fail_one(kamak_client *c, kamak_status st, uint64_t now)
{
    for (kamak_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        if (rq->state == KAMAK__RQ_DONE || rq->asking) {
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

void kamak_client_transport_closed(kamak_client *c, kamak_status status)
{
    if (c == NULL) {
        return;
    }
    client_enter(c);
    while (fail_one(c, status != KAMAK_OK ? status : KAMAK_ERR_IO, 0)) {
    }
    (void)client_leave(c);
}

static void expire(kamak_client *c)
{
    uint64_t now = kamak__client_now(c);
    if (now == 0) {
        now = 1;
    }
    while (fail_one(c, KAMAK_ERR_TIMEOUT, now)) {
    }
    while (poll_one(c, now)) {
    }
}

/* Milliseconds until the nearest deadline, capped by want (-1: none). */
static int next_timeout(kamak_client *c, int want)
{
    uint64_t now = kamak__client_now(c);
    int t = want;
    for (kamak_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        uint64_t at = rq->deadline;
        if (rq->state == KAMAK__RQ_TASK && rq->sub == NULL && rq->poll_at != 0 &&
            (at == 0 || rq->poll_at < at)) {
            at = rq->poll_at;
        }
        if (rq->state == KAMAK__RQ_DONE || at == 0) {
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

kamak_status kamak_client_poll(kamak_client *c, int timeout_ms)
{
    if (c == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (c->tr.poll == NULL) {
        return KAMAK_ERR_UNSUPPORTED;
    }
    client_enter(c);
    kamak_status st = c->tr.poll(c->tr.ctx, next_timeout(c, timeout_ms));
    if (st != KAMAK_OK) {
        kamak_client_transport_closed(c, st);
    }
    expire(c);
    (void)client_leave(c);
    return st;
}

kamak_status kamak_client_poll_fds(kamak_client *c, kamak_poll_fd *fds, size_t cap, size_t *count,
                                   int *timeout_ms)
{
    if (count != NULL) {
        *count = 0;
    }
    if (timeout_ms != NULL) {
        *timeout_ms = 0;
    }
    if (c == NULL || count == NULL || timeout_ms == NULL || (cap != 0 && fds == NULL)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (c->tr.fds == NULL) {
        return KAMAK_ERR_UNSUPPORTED;
    }
    size_t n = 0;
    int wait = -1;
    kamak_status st = c->tr.fds(c->tr.ctx, fds, cap, &n, &wait);
    if (st != KAMAK_OK) {
        return st;
    }
    *count = n;
    if (n > cap) {
        return KAMAK_ERR_BUFFER_TOO_SMALL;
    }
    *timeout_ms = next_timeout(c, wait < -1 ? -1 : wait);
    return KAMAK_OK;
}

/* Only the application can move the request on: it holds an input handle of the round, or
   is in one of the round's callbacks. */
static bool needs_input(const kamak_client_request *rq)
{
    return rq->state == KAMAK__RQ_INPUT && (rq->asking || rq->inputs_pending != 0);
}

kamak_status kamak_client_wait(kamak_client_request *rq)
{
    if (rq == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_client *c = rq->c;
    client_enter(c);
    rq_enter(rq);
    bool held = false;
    while (rq->state != KAMAK__RQ_DONE && !c->closing) {
        if (needs_input(rq)) {
            expire(c); /* a timeout that has passed still counts */
            held = needs_input(rq);
            if (held) {
                break;
            }
            continue;
        }
        if (c->tr.poll == NULL) {
            kamak_client_request_cancel(rq);
            break;
        }
        kamak_status st = kamak_client_poll(c, -1);
        if (st != KAMAK_OK && rq->state != KAMAK__RQ_DONE) {
            finish(rq, st);
        }
    }
    kamak_status st = held || rq->status != KAMAK_PENDING ? rq->status : KAMAK_ERR_CANCELLED;
    (void)rq_leave(rq);
    (void)client_leave(c);
    return st;
}

/* ------------------------------------------------------------------------- */
/* Accessors                                                                 */
/* ------------------------------------------------------------------------- */

bool kamak_client_request_done(const kamak_client_request *rq)
{
    return rq == NULL || rq->state == KAMAK__RQ_DONE;
}

kamak_status kamak_client_request_status(const kamak_client_request *rq)
{
    return rq != NULL ? rq->status : KAMAK_ERR_INVALID_ARGUMENT;
}

const kamak_json *kamak_client_request_result(const kamak_client_request *rq)
{
    return rq != NULL && rq->status == KAMAK_OK ? rq->result : NULL;
}

const kamak_json *kamak_client_request_error(const kamak_client_request *rq)
{
    return rq != NULL && rq->status == KAMAK_ERR_RPC ? rq->error : NULL;
}

int64_t kamak_client_request_error_code(const kamak_client_request *rq)
{
    return rq != NULL && rq->status == KAMAK_ERR_RPC ? rq->error_code : 0;
}

int kamak_client_request_http_status(const kamak_client_request *rq)
{
    return rq != NULL ? rq->http_status : 0;
}

bool kamak_client_request_cached(const kamak_client_request *rq)
{
    return rq != NULL && rq->cached;
}

kamak_str kamak_client_request_method(const kamak_client_request *rq)
{
    return rq != NULL ? rq->method : (kamak_str){NULL, 0};
}

kamak_str kamak_client_request_task_id(const kamak_client_request *rq)
{
    return rq != NULL ? rq->task_id : (kamak_str){NULL, 0};
}

/* ------------------------------------------------------------------------- */
/* Input requests                                                            */
/* ------------------------------------------------------------------------- */

kamak_str kamak_client_input_method(const kamak_client_input *in)
{
    return in != NULL ? in->method : (kamak_str){NULL, 0};
}

kamak_str kamak_client_input_key(const kamak_client_input *in)
{
    return in != NULL ? in->key : (kamak_str){NULL, 0};
}

const kamak_json *kamak_client_input_params(const kamak_client_input *in)
{
    return in != NULL ? in->params : NULL;
}

kamak_client_request *kamak_client_input_request(const kamak_client_input *in)
{
    /* Not one the engine took over when the application freed it. */
    return in != NULL && in->rq != NULL && in->rq->kind == KAMAK__RQ_USER ? in->rq : NULL;
}

static kamak_status respond(kamak_client_input *in, kamak_str result)
{
    if (in->legacy) {
        kamak_status st = KAMAK_OK;
        if (!in->cancelled) {
            st = reply_to_server(in->c, in->id, result.len != 0 ? result : KAMAK_STR("{}"), 0,
                                 KAMAK_STR(""));
            if (st == KAMAK_ERR_INVALID_ARGUMENT) {
                return st; /* not an object: the caller may try again */
            }
        }
        in->answered = true;
        if (!in->in_callback) {
            server_input_free(in);
        }
        return st;
    }
    kamak_client_request *rq = in->rq;
    if (rq == NULL) {
        orphan_free(in); /* the request ended first */
        return KAMAK_ERR_CANCELLED;
    }
    if (rq->state != KAMAK__RQ_INPUT || rq->ib == NULL) {
        in->answered = true; /* ended inside a callback: freed when the callbacks return */
        return KAMAK_ERR_CANCELLED;
    }
    /* Parsed on its own: a parse error in rq->ib would stick and fail every later answer. */
    kamak_json_doc *doc = NULL;
    kamak_status st = kamak_json_parse(result.ptr, result.len, NULL, in->c->alloc, &doc, NULL);
    if (st == KAMAK_OK && kamak_json_type_of(kamak_json_doc_root(doc)) != KAMAK_JSON_OBJECT) {
        st = KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (st != KAMAK_OK && st != KAMAK_ERR_NO_MEMORY) {
        kamak_json_doc_free(doc);
        return KAMAK_ERR_INVALID_ARGUMENT; /* not an object: the caller may try again */
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(rq->ib, rq->answers, in->key,
                                    kamak_json_mut_copy(rq->ib, kamak_json_doc_root(doc)));
    }
    kamak_json_doc_free(doc);
    in->answered = true;
    if (st != KAMAK_OK) {
        finish(rq, st); /* may free in and rq */
        return st;
    }
    rq->inputs_pending--;
    if (rq->inputs_pending == 0 && !rq->asking) {
        rq_enter(rq);
        complete_round(rq);
        (void)rq_leave(rq);
    }
    return KAMAK_OK;
}

kamak_status kamak_client_input_respond(kamak_client_input *in, kamak_str result)
{
    if (in == NULL || in->answered || (result.ptr == NULL && result.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_client *c = in->c;
    client_enter(c);
    kamak_status st = respond(in, result);
    (void)client_leave(c);
    return st;
}

void kamak_client_input_fail(kamak_client_input *in, kamak_status status)
{
    if (in != NULL && in->legacy) {
        if (!in->answered) {
            (void)fail_server_input(in, status != KAMAK_OK ? status : KAMAK_ERR_CANCELLED);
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
    if (in->rq->state == KAMAK__RQ_INPUT) {
        kamak_client *c = in->c;
        client_enter(c);
        finish(in->rq, status != KAMAK_OK ? status : KAMAK_ERR_CANCELLED);
        (void)client_leave(c);
    }
}
