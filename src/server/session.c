/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Sessions of session-based revisions (2025-11-25 and earlier), and the
 * multi round-trip adapter that turns a handler's input requests into real
 * server-to-client requests and calls the handler again with the responses.
 *
 * A legacy call that returned MCP_INPUT_REQUIRED sits on its session's
 * `waiting` list while the client answers. Taking it off that list (under the
 * session lock) transfers the handler's reference: exactly one of the last
 * response, a cancellation or the session's end continues or finishes it.
 * While its requests are being sent (`sending`) nobody may take it, so the
 * sender never touches a call that another thread has already finished.
 */
#include "jsonrpc.h"
#include "server_internal.h"

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                 */
/* ------------------------------------------------------------------------- */

mcp_status mcp_session_create(mcp_server *srv, mcp_session **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (srv == NULL || out == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    uint8_t raw[16];
    MCP__TRY(mcp__server_random(srv, raw, sizeof raw));
    mcp_session *s = mcp__calloc(srv->alloc, 1, sizeof *s);
    if (s == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof raw; i++) {
        s->id[2 * i] = hex[raw[i] >> 4];
        s->id[2 * i + 1] = hex[raw[i] & 15];
    }
    s->id[32] = '\0';
    s->srv = srv;
    mcp__atomic_store(&s->refs, 1);
    mcp__atomic_store(&s->log_level, (long)MCP_LOG_DEBUG);
    *out = s;
    return MCP_OK;
}

void mcp__session_ref(mcp_session *s)
{
    mcp__atomic_add(&s->refs, 1);
}

void mcp__session_unref(mcp_session *s)
{
    if (s == NULL || mcp__atomic_add(&s->refs, -1) != 0) {
        return;
    }
    const mcp_allocator *alloc = s->srv->alloc;
    for (size_t i = 0; i < s->uri_count; i++) {
        mcp__free(alloc, s->uris[i]);
    }
    mcp__free(alloc, (void *)s->uris);
    mcp__free(alloc, s->uri_lens);
    mcp_json_doc_free(s->init_doc);
    mcp__free(alloc, s);
}

static void resume(mcp_call *c);

/* Under s->lock: unlinks c from the waiting list. */
static void unlink_waiting_locked(mcp_session *s, mcp_call *c)
{
    for (mcp_call **p = &s->waiting; *p != NULL; p = &(*p)->wnext) {
        if (*p == c) {
            *p = c->wnext;
            break;
        }
    }
    c->wnext = NULL;
    c->waiting = false;
}

/* Under s->lock: takes c off the waiting list if it can continue now. */
static bool claim_ready_locked(mcp_session *s, mcp_call *c)
{
    if (!c->waiting || c->sending) {
        return false;
    }
    if (!c->has_error && c->pending_left != 0 && mcp__atomic_load(&c->cancelled) == 0) {
        return false;
    }
    unlink_waiting_locked(s, c);
    return true;
}

/* Under s->lock: cancels calls matching id (all if NULL); returns the waiting
   ones that can be finished now, chained through `chain`. */
static mcp_call *cancel_locked(mcp_session *s, const mcp_json *id)
{
    mcp_call *chain = NULL;
    for (mcp_call *c = s->calls; c != NULL; c = c->snext) {
        if (id != NULL && !mcp_json_equal(c->id, id)) {
            continue;
        }
        mcp__atomic_store(&c->cancelled, 1);
        if (claim_ready_locked(s, c)) {
            c->chain = chain;
            chain = c;
        }
    }
    return chain;
}

static void resume_chain(mcp_call *chain)
{
    while (chain != NULL) {
        mcp_call *next = chain->chain;
        chain->chain = NULL;
        resume(chain);
        chain = next;
    }
}

void mcp_session_destroy(mcp_session *s)
{
    if (s == NULL) {
        return;
    }
    mcp_server *srv = s->srv;
    mcp__spin_lock(&s->lock);
    s->closed = true;
    s->notify = (mcp_sink){NULL, NULL, NULL};
    mcp_call *chain = cancel_locked(s, NULL);
    mcp__spin_unlock(&s->lock);
    resume_chain(chain);

    bool linked = false;
    mcp__spin_lock(&srv->sessions_lock);
    if (s->in_server) {
        if (s->prev != NULL) {
            s->prev->next = s->next;
        } else {
            srv->sessions = s->next;
        }
        if (s->next != NULL) {
            s->next->prev = s->prev;
        }
        s->prev = s->next = NULL;
        s->in_server = false;
        linked = true;
    }
    mcp__spin_unlock(&srv->sessions_lock);
    if (linked) {
        mcp__session_unref(s); /* the server list's reference */
    }
    mcp__session_unref(s);
}

void mcp_session_set_sink(mcp_session *s, const mcp_sink *sink)
{
    if (s == NULL) {
        return;
    }
    mcp__spin_lock(&s->lock);
    if (sink != NULL && sink->send != NULL && !s->closed) {
        s->notify = *sink;
    } else {
        s->notify = (mcp_sink){NULL, NULL, NULL};
    }
    mcp__spin_unlock(&s->lock);
}

bool mcp_session_is_active(const mcp_session *s)
{
    if (s == NULL) {
        return false;
    }
    /* The lock is not part of the value. */
    mcp_session *m = (mcp_session *)(uintptr_t)s; // NOLINT(performance-no-int-to-ptr)
    mcp__spin_lock(&m->lock);
    bool active = m->active && !m->closed;
    mcp__spin_unlock(&m->lock);
    return active;
}

mcp_str mcp_session_id(const mcp_session *s)
{
    return mcp_session_is_active(s) ? (mcp_str){s->id, 32} : (mcp_str){"", 0};
}

mcp_str mcp_session_protocol_version(const mcp_session *s)
{
    return mcp_session_is_active(s) ? (mcp_str){s->version, s->version_len} : (mcp_str){"", 0};
}

/* ------------------------------------------------------------------------- */
/* Activation (initialize)                                                   */
/* ------------------------------------------------------------------------- */

mcp_status mcp__session_activate(mcp_session *s, mcp_str version, const mcp_json *caps,
                                 const mcp_json *client_info)
{
    mcp_server *srv = s->srv;
    if (version.len >= sizeof s->version) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(srv->alloc, &b));
    mcp_json_mut *o = mcp_json_mut_object(b);
    mcp_status st = mcp_json_mut_obj_put(b, o, MCP_STR("capabilities"), mcp_json_mut_copy(b, caps));
    if (st == MCP_OK && client_info != NULL) {
        st = mcp_json_mut_obj_put(b, o, MCP_STR("clientInfo"), mcp_json_mut_copy(b, client_info));
    }
    mcp_json_doc *doc = NULL;
    if (st == MCP_OK) {
        st = mcp__json_freeze(b, o, srv->alloc, &doc);
    }
    mcp_json_builder_free(b);
    MCP__TRY(st);

    mcp__spin_lock(&s->lock);
    if (s->active || s->closed) {
        mcp__spin_unlock(&s->lock);
        mcp_json_doc_free(doc);
        return MCP_ERR_INVALID_ARGUMENT;
    }
    memcpy(s->version, version.ptr, version.len);
    s->version[version.len] = '\0';
    s->version_len = version.len;
    s->init_doc = doc;
    s->caps = mcp_json_obj_get(mcp_json_doc_root(doc), MCP_STR("capabilities"));
    s->client_info = mcp_json_obj_get(mcp_json_doc_root(doc), MCP_STR("clientInfo"));
    s->caps_bits = mcp__client_caps_bits(s->caps);
    s->active = true;
    mcp__spin_unlock(&s->lock);

    /* A destroy since s->lock was released saw in_server false and will not unlink, so a
     * closed session is not linked. Lock order: sessions_lock, then s->lock. */
    mcp__spin_lock(&srv->sessions_lock);
    mcp__spin_lock(&s->lock);
    bool closed = s->closed;
    mcp__spin_unlock(&s->lock);
    if (!closed) {
        mcp__session_ref(s); /* the server list's reference */
        s->next = srv->sessions;
        if (srv->sessions != NULL) {
            srv->sessions->prev = s;
        }
        srv->sessions = s;
        s->in_server = true;
    }
    mcp__spin_unlock(&srv->sessions_lock);
    return closed ? MCP_ERR_INVALID_ARGUMENT : MCP_OK;
}

void mcp__session_set_ready(mcp_session *s)
{
    mcp__spin_lock(&s->lock);
    s->ready = true;
    mcp__spin_unlock(&s->lock);
}

/* ------------------------------------------------------------------------- */
/* Resource subscriptions (resources/subscribe)                               */
/* ------------------------------------------------------------------------- */

static bool watches_locked(const mcp_session *s, mcp_str uri, size_t *index)
{
    for (size_t i = 0; i < s->uri_count; i++) {
        if (mcp_str_eq((mcp_str){s->uris[i], s->uri_lens[i]}, uri)) {
            *index = i;
            return true;
        }
    }
    return false;
}

#define MCP__SESSION_MAX_URIS 1024

mcp_status mcp__session_subscribe(mcp_session *s, mcp_str uri, bool on)
{
    const mcp_allocator *alloc = s->srv->alloc;
    char *copy = NULL;
    if (on) {
        copy = mcp__malloc(alloc, uri.len + 1);
        if (copy == NULL) {
            return MCP_ERR_NO_MEMORY;
        }
        memcpy(copy, uri.ptr, uri.len);
        copy[uri.len] = '\0';
    }
    mcp_status st = MCP_OK;
    char *drop = copy;
    mcp__spin_lock(&s->lock);
    size_t at = 0;
    bool present = watches_locked(s, uri, &at);
    if (!on && present) {
        drop = s->uris[at];
        s->uris[at] = s->uris[s->uri_count - 1];
        s->uri_lens[at] = s->uri_lens[s->uri_count - 1];
        s->uri_count--;
    } else if (on && !present) {
        if (s->uri_count == s->uri_cap) {
            size_t cap = s->uri_cap != 0 ? s->uri_cap * 2 : 4;
            if (cap > MCP__SESSION_MAX_URIS) {
                cap = MCP__SESSION_MAX_URIS;
            }
            char **u = s->uri_count < cap ? (char **)mcp__malloc(alloc, cap * sizeof *u) : NULL;
            size_t *l = u != NULL ? mcp__malloc(alloc, cap * sizeof *l) : NULL;
            if (l == NULL) {
                mcp__free(alloc, (void *)u);
                st = s->uri_count < cap ? MCP_ERR_NO_MEMORY : MCP_ERR_LIMIT_EXCEEDED;
            } else {
                if (s->uri_count != 0) {
                    memcpy((void *)u, (const void *)s->uris, s->uri_count * sizeof *u);
                    memcpy(l, s->uri_lens, s->uri_count * sizeof *l);
                }
                mcp__free(alloc, (void *)s->uris);
                mcp__free(alloc, s->uri_lens);
                s->uris = u;
                s->uri_lens = l;
                s->uri_cap = cap;
            }
        }
        if (st == MCP_OK) {
            s->uris[s->uri_count] = copy;
            s->uri_lens[s->uri_count] = uri.len;
            s->uri_count++;
            drop = NULL;
        }
    }
    mcp__spin_unlock(&s->lock);
    mcp__free(alloc, drop);
    return st;
}

/* ------------------------------------------------------------------------- */
/* Calls of the session                                                      */
/* ------------------------------------------------------------------------- */

void mcp__session_add_call(mcp_session *s, mcp_call *call)
{
    mcp__session_ref(s);
    call->session = s;
    mcp__spin_lock(&s->lock);
    if (s->closed) {
        mcp__atomic_store(&call->cancelled, 1);
    }
    call->sprev = NULL;
    call->snext = s->calls;
    if (s->calls != NULL) {
        s->calls->sprev = call;
    }
    s->calls = call;
    call->in_session = true;
    mcp__spin_unlock(&s->lock);
}

void mcp__session_remove_call(mcp_call *call)
{
    mcp_session *s = call->session;
    if (s == NULL) {
        return;
    }
    mcp__spin_lock(&s->lock);
    if (call->in_session) {
        if (call->sprev != NULL) {
            call->sprev->snext = call->snext;
        } else {
            s->calls = call->snext;
        }
        if (call->snext != NULL) {
            call->snext->sprev = call->sprev;
        }
        call->sprev = call->snext = NULL;
        call->in_session = false;
    }
    if (call->waiting) {
        unlink_waiting_locked(s, call);
    }
    mcp__spin_unlock(&s->lock);
}

void mcp__session_cancel(mcp_session *s, const mcp_json *id)
{
    mcp__spin_lock(&s->lock);
    mcp_call *chain = cancel_locked(s, id);
    mcp__spin_unlock(&s->lock);
    resume_chain(chain);
}

void mcp__session_abandon(mcp_call *call)
{
    mcp_session *s = call->session;
    if (s == NULL) {
        return;
    }
    mcp__spin_lock(&s->lock);
    bool claimed = claim_ready_locked(s, call);
    mcp__spin_unlock(&s->lock);
    if (claimed) {
        resume(call);
    }
}

/* ------------------------------------------------------------------------- */
/* The multi round-trip adapter                                              */
/* ------------------------------------------------------------------------- */

/* Prepares the call for the handler's next round. */
static mcp_status next_round(mcp_call *c, bool with_responses)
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

static mcp_status run_handler(mcp_call *c)
{
    return c->entry->fn(c, c->entry->user);
}

/* Continues a call taken off the waiting list. */
static void resume(mcp_call *c)
{
    if (mcp__atomic_load(&c->cancelled) != 0 || c->has_error) {
        mcp__call_finish(c, MCP_ERR_PROTOCOL);
        mcp__call_release(c);
        return;
    }
    if (next_round(c, true) != MCP_OK) {
        (void)mcp_call_fail(c, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
        mcp__call_finish(c, MCP_ERR_PROTOCOL);
        mcp__call_release(c);
        return;
    }
    mcp_status st = run_handler(c);
    if (st != MCP_PENDING) {
        mcp__call_settle(c, st);
    }
}

/* One serialized JSON-RPC request. */
static mcp_status request_text(mcp_server *srv, int64_t id, mcp_str method, const mcp_json *params,
                               char **text, size_t *len)
{
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(srv->alloc, &b));
    mcp_json_mut *msg = mcp__rpc_envelope(b, NULL);
    mcp_status st = mcp_json_mut_obj_put(b, msg, MCP_STR("id"), mcp_json_mut_int64(b, id));
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, msg, MCP_STR("method"), mcp_json_mut_string(b, method));
    }
    if (st == MCP_OK && params != NULL) {
        st = mcp_json_mut_obj_put(b, msg, MCP_STR("params"), mcp_json_mut_copy(b, params));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_write(b, msg, srv->alloc, text, len);
    }
    mcp_json_builder_free(b);
    return st;
}

/*
 * Sends the call's input requests to the client and puts it on the waiting
 * list. MCP_OK: the waiting state (or whoever took it since) owns the
 * handler's reference. Otherwise the call is untouched and still the caller's.
 */
static mcp_status send_inputs(mcp_call *c)
{
    mcp_server *srv = c->srv;
    mcp_session *s = c->session;
    const mcp_allocator *alloc = srv->alloc;
    mcp_json_doc *reqs = NULL;
    MCP__TRY(mcp__json_freeze(c->b, c->input_requests, alloc, &reqs));
    const mcp_json *root = mcp_json_doc_root(reqs);
    size_t n = c->input_request_count;
    size_t keys_len = 0;
    mcp_json_iter it;
    const mcp_json *v;
    mcp_str key;
    if (mcp_json_obj_iter_init(root, &it)) {
        while (mcp_json_obj_iter_next(&it, &key) != NULL) {
            keys_len += key.len;
        }
    }
    mcp__free(alloc, c->pending);
    mcp__free(alloc, c->pending_keys);
    c->pending = mcp__calloc(alloc, n, sizeof *c->pending);
    c->pending_keys = mcp__malloc(alloc, keys_len + 1);
    char **texts = (char **)mcp__calloc(alloc, n, sizeof *texts);
    size_t *lens = mcp__calloc(alloc, n, sizeof *lens);
    mcp_status st = (c->pending != NULL && c->pending_keys != NULL && texts != NULL && lens != NULL)
                        ? MCP_OK
                        : MCP_ERR_NO_MEMORY;
    mcp_json_builder_free(c->resp_b);
    c->resp_b = NULL;
    c->resp_obj = NULL;
    if (st == MCP_OK) {
        st = mcp_json_builder_create(alloc, &c->resp_b);
    }
    if (st == MCP_OK) {
        c->resp_obj = mcp_json_mut_object(c->resp_b);
        st = mcp_json_builder_status(c->resp_b);
    }
    size_t i = 0;
    size_t off = 0;
    if (st == MCP_OK && mcp_json_obj_iter_init(root, &it)) {
        while (st == MCP_OK && i < n && (v = mcp_json_obj_iter_next(&it, &key)) != NULL) {
            mcp_str method;
            if (mcp_json_get_string(mcp_json_obj_get(v, MCP_STR("method")), &method) != MCP_OK) {
                st = MCP_ERR_INTERNAL;
                break;
            }
            memcpy(c->pending_keys + off, key.ptr, key.len);
            c->pending[i].key = (mcp_str){c->pending_keys + off, key.len};
            c->pending[i].id = mcp__atomic_add(&s->next_request_id, 1);
            off += key.len;
            st = request_text(srv, c->pending[i].id, method, mcp_json_obj_get(v, MCP_STR("params")),
                              &texts[i], &lens[i]);
            i++;
        }
    }
    if (st == MCP_OK && i != n) {
        st = MCP_ERR_INTERNAL;
    }
    mcp_sink sink = c->sink;
    if (st == MCP_OK) {
        c->pending_count = n;
        c->pending_left = n;
        mcp__spin_lock(&s->lock);
        if (s->closed || mcp__atomic_load(&c->cancelled) != 0) {
            st = MCP_ERR_CANCELLED;
        } else {
            c->waiting = true;
            c->sending = true;
            c->wnext = s->waiting;
            s->waiting = c;
        }
        mcp__spin_unlock(&s->lock);
    }
    if (st == MCP_OK) {
        for (size_t k = 0; k < n; k++) {
            (void)sink.send(sink.ctx, (mcp_str){texts[k], lens[k]}, 0);
        }
        mcp__spin_lock(&s->lock);
        c->sending = false;
        bool claimed = claim_ready_locked(s, c);
        mcp__spin_unlock(&s->lock);
        if (claimed) {
            resume(c); /* answered, cancelled or failed while we were sending */
        }
    }
    for (size_t k = 0; texts != NULL && k < n; k++) {
        mcp_free(alloc, texts[k]);
    }
    mcp__free(alloc, (void *)texts);
    mcp__free(alloc, lens);
    mcp_json_doc_free(reqs);
    return st;
}

void mcp__call_settle(mcp_call *call, mcp_status st)
{
    for (;;) {
        bool adapt = call->legacy && st == MCP_INPUT_REQUIRED && !call->has_error &&
                     call->missing_caps == NULL && mcp__atomic_load(&call->cancelled) == 0 &&
                     call->kind != MCP_CALL_COMPLETION &&
                     (call->input_request_count != 0 || call->has_new_state);
        if (!adapt) {
            mcp__call_finish(call, st);
            mcp__call_release(call);
            return;
        }
        if (call->round + 1 > call->srv->opts.max_input_rounds) {
            st =
                mcp_call_fail(call, MCP_RPC_INTERNAL_ERROR, MCP_STR("Too many input rounds"), NULL);
            continue;
        }
        if (call->input_request_count == 0) {
            /* Only state: run the next round at once. */
            if (next_round(call, false) != MCP_OK) {
                st = mcp_call_fail(call, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
                continue;
            }
            st = run_handler(call);
            if (st == MCP_PENDING) {
                return;
            }
            continue;
        }
        mcp_status sent = send_inputs(call);
        if (sent == MCP_OK) {
            return;
        }
        st = sent == MCP_ERR_CANCELLED
                 ? MCP_ERR_CANCELLED
                 : mcp_call_fail(call, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
    }
}

void mcp__session_deliver(mcp_session *s, const mcp_json *id, const mcp_json *result,
                          const mcp_json *error)
{
    int64_t rid;
    if (mcp_json_get_int64(id, &rid) != MCP_OK) {
        return;
    }
    bool claimed = false;
    mcp_call *c = NULL;
    mcp__spin_lock(&s->lock);
    for (c = s->waiting; c != NULL; c = c->wnext) {
        size_t k = 0;
        while (k < c->pending_count && (c->pending[k].id != rid || c->pending[k].answered)) {
            k++;
        }
        if (k == c->pending_count) {
            continue;
        }
        c->pending[k].answered = true;
        c->pending_left--;
        if (c->has_error) {
            /* an earlier response failed the call */
        } else if (error != NULL) {
            int64_t code = MCP_RPC_INTERNAL_ERROR;
            mcp_str message = MCP_STR("The client failed an input request");
            if (mcp_json_get_int64(mcp_json_obj_get(error, MCP_STR("code")), &code) != MCP_OK) {
                code = MCP_RPC_INTERNAL_ERROR;
            }
            if (mcp_json_get_string(mcp_json_obj_get(error, MCP_STR("message")), &message) !=
                MCP_OK) {
                message = MCP_STR("The client failed an input request");
            }
            (void)mcp_call_fail(c, code, message, NULL);
        } else if (mcp_json_mut_obj_put(c->resp_b, c->resp_obj, c->pending[k].key,
                                        mcp_json_mut_copy(c->resp_b, result)) != MCP_OK) {
            (void)mcp_call_fail(c, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
        }
        claimed = claim_ready_locked(s, c);
        break;
    }
    mcp__spin_unlock(&s->lock);
    if (claimed) {
        resume(c);
    }
}

/* ------------------------------------------------------------------------- */
/* Unsolicited notifications                                                 */
/* ------------------------------------------------------------------------- */

static mcp_status notification_text(mcp_server *srv, mcp_str method, const mcp_json *params,
                                    char **text, size_t *len)
{
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(srv->alloc, &b));
    mcp_json_mut *msg =
        mcp__rpc_notification(b, method, params != NULL ? mcp_json_mut_copy(b, params) : NULL);
    mcp_status st = msg != NULL ? mcp_json_mut_write(b, msg, srv->alloc, text, len)
                                : mcp_json_builder_status(b);
    mcp_json_builder_free(b);
    return st;
}

static void send_text_locked(mcp_session *s, mcp_str text)
{
    if (s->notify.send != NULL && s->active && !s->closed) {
        (void)s->notify.send(s->notify.ctx, text, 0);
    }
}

void mcp__session_notify(mcp_session *s, mcp_str method, const mcp_json *params)
{
    char *text = NULL;
    size_t len = 0;
    if (notification_text(s->srv, method, params, &text, &len) != MCP_OK) {
        return;
    }
    mcp__spin_lock(&s->lock);
    send_text_locked(s, (mcp_str){text, len});
    mcp__spin_unlock(&s->lock);
    mcp_free(s->srv->alloc, text);
}

/* References to every active session, for sending outside the server lock. */
static mcp_status snapshot(mcp_server *srv, mcp_session ***out, size_t *count)
{
    *out = NULL;
    *count = 0;
    mcp__spin_lock(&srv->sessions_lock);
    size_t n = 0;
    for (mcp_session *s = srv->sessions; s != NULL; s = s->next) {
        n++;
    }
    mcp_session **v = n != 0 ? (mcp_session **)mcp__malloc(srv->alloc, n * sizeof *v) : NULL;
    if (n != 0 && v == NULL) {
        mcp__spin_unlock(&srv->sessions_lock);
        return MCP_ERR_NO_MEMORY;
    }
    size_t i = 0;
    for (mcp_session *s = srv->sessions; s != NULL; s = s->next) {
        mcp__session_ref(s);
        v[i++] = s;
    }
    mcp__spin_unlock(&srv->sessions_lock);
    *out = v;
    *count = n;
    return MCP_OK;
}

mcp_status mcp__sessions_list_changed(mcp_server *srv, unsigned lists)
{
    static const struct {
        unsigned list;
        const char *method;
    } kinds[] = {{MCP_LIST_TOOLS, MCP_NOTIFICATION_TOOLS_LIST_CHANGED},
                 {MCP_LIST_PROMPTS, MCP_NOTIFICATION_PROMPTS_LIST_CHANGED},
                 {MCP_LIST_RESOURCES, MCP_NOTIFICATION_RESOURCES_LIST_CHANGED}};
    lists &= srv->opts.list_changed;
    if (lists == 0) {
        return MCP_OK;
    }
    mcp_session **v = NULL;
    size_t n = 0;
    MCP__TRY(snapshot(srv, &v, &n));
    mcp_status result = MCP_OK;
    for (size_t i = 0; i < MCP__ARRAY_LEN(kinds); i++) {
        if ((lists & kinds[i].list) == 0 || n == 0) {
            continue;
        }
        char *text = NULL;
        size_t len = 0;
        mcp_status st =
            notification_text(srv, mcp_str_from_cstr(kinds[i].method), NULL, &text, &len);
        for (size_t k = 0; st == MCP_OK && k < n; k++) {
            mcp__spin_lock(&v[k]->lock);
            send_text_locked(v[k], (mcp_str){text, len});
            mcp__spin_unlock(&v[k]->lock);
        }
        mcp_free(srv->alloc, text);
        if (st != MCP_OK) {
            result = st;
        }
    }
    for (size_t k = 0; k < n; k++) {
        mcp__session_unref(v[k]);
    }
    mcp__free(srv->alloc, (void *)v);
    return result;
}

mcp_status mcp__sessions_resource_updated(mcp_server *srv, mcp_str uri)
{
    mcp_session **v = NULL;
    size_t n = 0;
    MCP__TRY(snapshot(srv, &v, &n));
    char *text = NULL;
    size_t len = 0;
    mcp_status st = MCP_OK;
    if (n != 0) {
        mcp_json_builder *b = NULL;
        st = mcp_json_builder_create(srv->alloc, &b);
        if (st == MCP_OK) {
            mcp_json_mut *params = mcp_json_mut_object(b);
            st = mcp_json_mut_obj_put(b, params, MCP_STR("uri"), mcp_json_mut_string(b, uri));
            mcp_json_mut *msg =
                st == MCP_OK
                    ? mcp__rpc_notification(b, MCP_STR(MCP_NOTIFICATION_RESOURCES_UPDATED), params)
                    : NULL;
            st = msg != NULL ? mcp_json_mut_write(b, msg, srv->alloc, &text, &len)
                             : mcp_json_builder_status(b);
            mcp_json_builder_free(b);
        }
    }
    for (size_t k = 0; k < n; k++) {
        if (st == MCP_OK) {
            size_t at = 0;
            mcp__spin_lock(&v[k]->lock);
            if (watches_locked(v[k], uri, &at)) {
                send_text_locked(v[k], (mcp_str){text, len});
            }
            mcp__spin_unlock(&v[k]->lock);
        }
        mcp__session_unref(v[k]);
    }
    mcp_free(srv->alloc, text);
    mcp__free(srv->alloc, (void *)v);
    return st;
}
