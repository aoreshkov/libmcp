/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Sessions of session-based revisions (2025-11-25 and earlier), and the
 * multi round-trip adapter that turns a handler's input requests into real
 * server-to-client requests and calls the handler again with the responses.
 *
 * A legacy call that returned KAMAK_INPUT_REQUIRED sits on its session's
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

kamak_status kamak_session_create(kamak_server *srv, kamak_session **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (srv == NULL || out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    uint8_t raw[16];
    KAMAK__TRY(kamak__server_random(srv, raw, sizeof raw));
    kamak_session *s = kamak__calloc(srv->alloc, 1, sizeof *s);
    if (s == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof raw; i++) {
        s->id[2 * i] = hex[raw[i] >> 4];
        s->id[2 * i + 1] = hex[raw[i] & 15];
    }
    s->id[32] = '\0';
    s->srv = srv;
    kamak__atomic_store(&s->refs, 1);
    kamak__atomic_store(&s->log_level, (long)KAMAK_LOG_DEBUG);
    *out = s;
    return KAMAK_OK;
}

void kamak__session_ref(kamak_session *s)
{
    kamak__atomic_add(&s->refs, 1);
}

void kamak__session_unref(kamak_session *s)
{
    if (s == NULL || kamak__atomic_add(&s->refs, -1) != 0) {
        return;
    }
    const kamak_allocator *alloc = s->srv->alloc;
    for (size_t i = 0; i < s->uri_count; i++) {
        kamak__free(alloc, s->uris[i]);
    }
    kamak__free(alloc, (void *)s->uris);
    kamak__free(alloc, s->uri_lens);
    kamak_json_doc_free(s->init_doc);
    kamak__free(alloc, s);
}

static void resume(kamak_call *c);

/* Under s->lock: unlinks c from the waiting list. */
static void unlink_waiting_locked(kamak_session *s, kamak_call *c)
{
    for (kamak_call **p = &s->waiting; *p != NULL; p = &(*p)->wnext) {
        if (*p == c) {
            *p = c->wnext;
            break;
        }
    }
    c->wnext = NULL;
    c->waiting = false;
}

/* Under s->lock: takes c off the waiting list if it can continue now. */
static bool claim_ready_locked(kamak_session *s, kamak_call *c)
{
    if (!c->waiting || c->sending) {
        return false;
    }
    if (!c->has_error && c->pending_left != 0 && kamak__atomic_load(&c->cancelled) == 0) {
        return false;
    }
    unlink_waiting_locked(s, c);
    return true;
}

/* Under s->lock: cancels calls matching id (all if NULL); returns the waiting
   ones that can be finished now, chained through `chain`. */
static kamak_call *cancel_locked(kamak_session *s, const kamak_json *id)
{
    kamak_call *chain = NULL;
    for (kamak_call *c = s->calls; c != NULL; c = c->snext) {
        if (id != NULL && !kamak_json_equal(c->id, id)) {
            continue;
        }
        kamak__atomic_store(&c->cancelled, 1);
        if (claim_ready_locked(s, c)) {
            c->chain = chain;
            chain = c;
        }
    }
    return chain;
}

static void resume_chain(kamak_call *chain)
{
    while (chain != NULL) {
        kamak_call *next = chain->chain;
        chain->chain = NULL;
        resume(chain);
        chain = next;
    }
}

void kamak_session_destroy(kamak_session *s)
{
    if (s == NULL) {
        return;
    }
    kamak_server *srv = s->srv;
    kamak__spin_lock(&s->lock);
    s->closed = true;
    kamak_call *chain = cancel_locked(s, NULL);
    kamak__spin_unlock(&s->lock);
    resume_chain(chain);
    kamak_session_set_sink(s, NULL);

    bool linked = false;
    kamak__spin_lock(&srv->sessions_lock);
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
    kamak__spin_unlock(&srv->sessions_lock);
    if (linked) {
        kamak__session_unref(s); /* the server list's reference */
    }
    kamak__session_unref(s);
}

void kamak_session_set_sink(kamak_session *s, const kamak_sink *sink)
{
    if (s == NULL) {
        return;
    }
    kamak__spin_lock(&s->lock);
    unsigned old = s->notify_at;
    while (kamak__atomic_load(&s->notify_users[1 - old]) != 0) {
        /* Another thread is replacing the sink too, and waits for its senders. */
        kamak__spin_unlock(&s->lock);
        kamak__cpu_relax();
        kamak__spin_lock(&s->lock);
        old = s->notify_at;
    }
    bool set = sink != NULL && sink->send != NULL && !s->closed;
    s->notify[1 - old] = set ? *sink : (kamak_sink){NULL, NULL, NULL};
    s->notify_at = 1 - old;
    kamak__spin_unlock(&s->lock);
    while (kamak__atomic_load(&s->notify_users[old]) != 0) {
        kamak__cpu_relax(); /* the engine cannot sleep */
    }
}

bool kamak_session_is_active(const kamak_session *s)
{
    if (s == NULL) {
        return false;
    }
    /* The lock is not part of the value. */
    kamak_session *m = (kamak_session *)(uintptr_t)s; // NOLINT(performance-no-int-to-ptr)
    kamak__spin_lock(&m->lock);
    bool active = m->active && !m->closed;
    kamak__spin_unlock(&m->lock);
    return active;
}

kamak_str kamak_session_id(const kamak_session *s)
{
    return kamak_session_is_active(s) ? (kamak_str){s->id, 32} : (kamak_str){"", 0};
}

kamak_str kamak_session_protocol_version(const kamak_session *s)
{
    return kamak_session_is_active(s) ? (kamak_str){s->version, s->version_len}
                                      : (kamak_str){"", 0};
}

/* ------------------------------------------------------------------------- */
/* Activation (initialize)                                                   */
/* ------------------------------------------------------------------------- */

kamak_status kamak__session_activate(kamak_session *s, kamak_str version, const kamak_json *caps,
                                     const kamak_json *client_info, unsigned server_caps)
{
    kamak_server *srv = s->srv;
    if (version.len >= sizeof s->version) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(srv->alloc, &b));
    kamak_json_mut *o = kamak_json_mut_object(b);
    kamak_status st =
        kamak_json_mut_obj_put(b, o, KAMAK_STR("capabilities"), kamak_json_mut_copy(b, caps));
    if (st == KAMAK_OK && client_info != NULL) {
        st = kamak_json_mut_obj_put(b, o, KAMAK_STR("clientInfo"),
                                    kamak_json_mut_copy(b, client_info));
    }
    kamak_json_doc *doc = NULL;
    if (st == KAMAK_OK) {
        st = kamak__json_freeze(b, o, srv->alloc, &doc);
    }
    kamak_json_builder_free(b);
    KAMAK__TRY(st);

    kamak__spin_lock(&s->lock);
    if (s->active || s->closed) {
        kamak__spin_unlock(&s->lock);
        kamak_json_doc_free(doc);
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    memcpy(s->version, version.ptr, version.len);
    s->version[version.len] = '\0';
    s->version_len = version.len;
    s->init_doc = doc;
    s->caps = kamak_json_obj_get(kamak_json_doc_root(doc), KAMAK_STR("capabilities"));
    s->client_info = kamak_json_obj_get(kamak_json_doc_root(doc), KAMAK_STR("clientInfo"));
    s->caps_bits = kamak__client_caps_bits(s->caps);
    s->server_caps = server_caps;
    s->active = true;
    kamak__spin_unlock(&s->lock);

    /* A destroy since s->lock was released saw in_server false and will not unlink, so a
     * closed session is not linked. Lock order: sessions_lock, then s->lock. */
    kamak__spin_lock(&srv->sessions_lock);
    kamak__spin_lock(&s->lock);
    bool closed = s->closed;
    kamak__spin_unlock(&s->lock);
    if (!closed) {
        kamak__session_ref(s); /* the server list's reference */
        s->next = srv->sessions;
        if (srv->sessions != NULL) {
            srv->sessions->prev = s;
        }
        srv->sessions = s;
        s->in_server = true;
    }
    kamak__spin_unlock(&srv->sessions_lock);
    return closed ? KAMAK_ERR_INVALID_ARGUMENT : KAMAK_OK;
}

void kamak__session_set_ready(kamak_session *s)
{
    kamak__spin_lock(&s->lock);
    s->ready = true;
    kamak__spin_unlock(&s->lock);
}

/* ------------------------------------------------------------------------- */
/* Resource subscriptions (resources/subscribe)                               */
/* ------------------------------------------------------------------------- */

static bool watches_locked(const kamak_session *s, kamak_str uri, size_t *index)
{
    for (size_t i = 0; i < s->uri_count; i++) {
        if (kamak_str_eq((kamak_str){s->uris[i], s->uri_lens[i]}, uri)) {
            *index = i;
            return true;
        }
    }
    return false;
}

#define KAMAK__SESSION_MAX_URIS 1024

kamak_status kamak__session_subscribe(kamak_session *s, kamak_str uri, bool on)
{
    const kamak_allocator *alloc = s->srv->alloc;
    char *copy = NULL;
    if (on) {
        copy = kamak__malloc(alloc, uri.len + 1);
        if (copy == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        memcpy(copy, uri.ptr, uri.len);
        copy[uri.len] = '\0';
    }
    kamak_status st = KAMAK_OK;
    char *drop = copy;
    kamak__spin_lock(&s->lock);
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
            if (cap > KAMAK__SESSION_MAX_URIS) {
                cap = KAMAK__SESSION_MAX_URIS;
            }
            char **u = s->uri_count < cap ? (char **)kamak__malloc(alloc, cap * sizeof *u) : NULL;
            size_t *l = u != NULL ? kamak__malloc(alloc, cap * sizeof *l) : NULL;
            if (l == NULL) {
                kamak__free(alloc, (void *)u);
                st = s->uri_count < cap ? KAMAK_ERR_NO_MEMORY : KAMAK_ERR_LIMIT_EXCEEDED;
            } else {
                if (s->uri_count != 0) {
                    memcpy((void *)u, (const void *)s->uris, s->uri_count * sizeof *u);
                    memcpy(l, s->uri_lens, s->uri_count * sizeof *l);
                }
                kamak__free(alloc, (void *)s->uris);
                kamak__free(alloc, s->uri_lens);
                s->uris = u;
                s->uri_lens = l;
                s->uri_cap = cap;
            }
        }
        if (st == KAMAK_OK) {
            s->uris[s->uri_count] = copy;
            s->uri_lens[s->uri_count] = uri.len;
            s->uri_count++;
            drop = NULL;
        }
    }
    kamak__spin_unlock(&s->lock);
    kamak__free(alloc, drop);
    return st;
}

/* ------------------------------------------------------------------------- */
/* Calls of the session                                                      */
/* ------------------------------------------------------------------------- */

void kamak__session_add_call(kamak_session *s, kamak_call *call)
{
    kamak__session_ref(s);
    call->session = s;
    kamak__spin_lock(&s->lock);
    if (s->closed) {
        kamak__atomic_store(&call->cancelled, 1);
    }
    call->sprev = NULL;
    call->snext = s->calls;
    if (s->calls != NULL) {
        s->calls->sprev = call;
    }
    s->calls = call;
    call->in_session = true;
    kamak__spin_unlock(&s->lock);
}

void kamak__session_remove_call(kamak_call *call)
{
    kamak_session *s = call->session;
    if (s == NULL) {
        return;
    }
    kamak__spin_lock(&s->lock);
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
    kamak__spin_unlock(&s->lock);
}

void kamak__session_cancel(kamak_session *s, const kamak_json *id)
{
    kamak__spin_lock(&s->lock);
    kamak_call *chain = cancel_locked(s, id);
    kamak__spin_unlock(&s->lock);
    resume_chain(chain);
}

void kamak__session_abandon(kamak_call *call)
{
    kamak_session *s = call->session;
    if (s == NULL) {
        return;
    }
    kamak__spin_lock(&s->lock);
    bool claimed = claim_ready_locked(s, call);
    kamak__spin_unlock(&s->lock);
    if (claimed) {
        resume(call);
    }
}

/* ------------------------------------------------------------------------- */
/* The multi round-trip adapter                                              */
/* ------------------------------------------------------------------------- */

static kamak_status run_handler(kamak_call *c)
{
    return c->entry->fn(c, c->entry->user);
}

/* Continues a call taken off the waiting list. */
static void resume(kamak_call *c)
{
    if (kamak__atomic_load(&c->cancelled) != 0 || c->has_error) {
        kamak__call_finish(c, KAMAK_ERR_PROTOCOL);
        kamak__call_release(c);
        return;
    }
    if (kamak__call_next_round(c, true) != KAMAK_OK) {
        (void)kamak_call_fail(c, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
        kamak__call_finish(c, KAMAK_ERR_PROTOCOL);
        kamak__call_release(c);
        return;
    }
    kamak_status st = run_handler(c);
    if (st != KAMAK_PENDING) {
        kamak__call_settle(c, st);
    }
}

/* One serialized JSON-RPC request. */
static kamak_status request_text(kamak_server *srv, int64_t id, kamak_str method,
                                 const kamak_json *params, char **text, size_t *len)
{
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(srv->alloc, &b));
    kamak_json_mut *msg = kamak__rpc_envelope(b, NULL);
    kamak_status st = kamak_json_mut_obj_put(b, msg, KAMAK_STR("id"), kamak_json_mut_int64(b, id));
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, msg, KAMAK_STR("method"), kamak_json_mut_string(b, method));
    }
    if (st == KAMAK_OK && params != NULL) {
        st = kamak_json_mut_obj_put(b, msg, KAMAK_STR("params"), kamak_json_mut_copy(b, params));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_write(b, msg, srv->alloc, text, len);
    }
    kamak_json_builder_free(b);
    return st;
}

/*
 * Sends the call's input requests to the client and puts it on the waiting
 * list. KAMAK_OK: the waiting state (or whoever took it since) owns the
 * handler's reference. Otherwise the call is untouched and still the caller's.
 */
static kamak_status send_inputs(kamak_call *c)
{
    kamak_server *srv = c->srv;
    kamak_session *s = c->session;
    const kamak_allocator *alloc = srv->alloc;
    kamak_json_doc *reqs = NULL;
    KAMAK__TRY(kamak__json_freeze(c->b, c->input_requests, alloc, &reqs));
    const kamak_json *root = kamak_json_doc_root(reqs);
    size_t n = c->input_request_count;
    size_t keys_len = 0;
    kamak_json_iter it;
    const kamak_json *v;
    kamak_str key;
    if (kamak_json_obj_iter_init(root, &it)) {
        while (kamak_json_obj_iter_next(&it, &key) != NULL) {
            keys_len += key.len;
        }
    }
    kamak__free(alloc, c->pending);
    kamak__free(alloc, c->pending_keys);
    c->pending = kamak__calloc(alloc, n, sizeof *c->pending);
    c->pending_keys = kamak__malloc(alloc, keys_len + 1);
    char **texts = (char **)kamak__calloc(alloc, n, sizeof *texts);
    size_t *lens = kamak__calloc(alloc, n, sizeof *lens);
    kamak_status st =
        (c->pending != NULL && c->pending_keys != NULL && texts != NULL && lens != NULL)
            ? KAMAK_OK
            : KAMAK_ERR_NO_MEMORY;
    kamak_json_builder_free(c->resp_b);
    c->resp_b = NULL;
    c->resp_obj = NULL;
    if (st == KAMAK_OK) {
        st = kamak_json_builder_create(alloc, &c->resp_b);
    }
    if (st == KAMAK_OK) {
        c->resp_obj = kamak_json_mut_object(c->resp_b);
        st = kamak_json_builder_status(c->resp_b);
    }
    size_t i = 0;
    size_t off = 0;
    if (st == KAMAK_OK && kamak_json_obj_iter_init(root, &it)) {
        while (st == KAMAK_OK && i < n && (v = kamak_json_obj_iter_next(&it, &key)) != NULL) {
            kamak_str method;
            if (kamak_json_get_string(kamak_json_obj_get(v, KAMAK_STR("method")), &method) !=
                KAMAK_OK) {
                st = KAMAK_ERR_INTERNAL;
                break;
            }
            memcpy(c->pending_keys + off, key.ptr, key.len);
            c->pending[i].key = (kamak_str){c->pending_keys + off, key.len};
            c->pending[i].id = kamak__atomic_add(&s->next_request_id, 1);
            off += key.len;
            st = request_text(srv, c->pending[i].id, method,
                              kamak_json_obj_get(v, KAMAK_STR("params")), &texts[i], &lens[i]);
            i++;
        }
    }
    if (st == KAMAK_OK && i != n) {
        st = KAMAK_ERR_INTERNAL;
    }
    kamak_sink sink = c->sink;
    if (st == KAMAK_OK) {
        c->pending_count = n;
        c->pending_left = n;
        kamak__spin_lock(&s->lock);
        if (s->closed || kamak__atomic_load(&c->cancelled) != 0) {
            st = KAMAK_ERR_CANCELLED;
        } else {
            c->waiting = true;
            c->sending = true;
            c->wnext = s->waiting;
            s->waiting = c;
        }
        kamak__spin_unlock(&s->lock);
    }
    if (st == KAMAK_OK) {
        for (size_t k = 0; k < n; k++) {
            (void)sink.send(sink.ctx, (kamak_str){texts[k], lens[k]}, 0);
        }
        kamak__spin_lock(&s->lock);
        c->sending = false;
        bool claimed = claim_ready_locked(s, c);
        kamak__spin_unlock(&s->lock);
        if (claimed) {
            resume(c); /* answered, cancelled or failed while we were sending */
        }
    }
    for (size_t k = 0; texts != NULL && k < n; k++) {
        kamak_free(alloc, texts[k]);
    }
    kamak__free(alloc, (void *)texts);
    kamak__free(alloc, lens);
    kamak_json_doc_free(reqs);
    return st;
}

void kamak__call_settle(kamak_call *call, kamak_status st)
{
    if (call->task != NULL) {
        kamak__task_settle(call, st);
        return;
    }
    for (;;) {
        bool adapt = call->legacy && st == KAMAK_INPUT_REQUIRED && !call->has_error &&
                     call->missing_caps == NULL && kamak__atomic_load(&call->cancelled) == 0 &&
                     call->kind != KAMAK_CALL_COMPLETION &&
                     (call->input_request_count != 0 || call->has_new_state);
        if (!adapt) {
            kamak__call_finish(call, st);
            kamak__call_release(call);
            return;
        }
        if (call->round + 1 > call->srv->opts.max_input_rounds) {
            st = kamak_call_fail(call, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Too many input rounds"),
                                 NULL);
            continue;
        }
        if (call->input_request_count == 0) {
            /* Only state: run the next round at once. */
            if (kamak__call_next_round(call, false) != KAMAK_OK) {
                st = kamak_call_fail(call, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"),
                                     NULL);
                continue;
            }
            st = run_handler(call);
            if (st == KAMAK_PENDING) {
                return;
            }
            continue;
        }
        kamak_status sent = send_inputs(call);
        if (sent == KAMAK_OK) {
            return;
        }
        st = sent == KAMAK_ERR_CANCELLED ? KAMAK_ERR_CANCELLED
                                         : kamak_call_fail(call, KAMAK_RPC_INTERNAL_ERROR,
                                                           KAMAK_STR("Internal error"), NULL);
    }
}

void kamak__session_deliver(kamak_session *s, const kamak_json *id, const kamak_json *result,
                            const kamak_json *error)
{
    int64_t rid;
    if (kamak_json_get_int64(id, &rid) != KAMAK_OK) {
        return;
    }
    bool claimed = false;
    kamak_call *c = NULL;
    kamak__spin_lock(&s->lock);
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
            int64_t code = KAMAK_RPC_INTERNAL_ERROR;
            kamak_str message = KAMAK_STR("The client failed an input request");
            if (kamak_json_get_int64(kamak_json_obj_get(error, KAMAK_STR("code")), &code) !=
                KAMAK_OK) {
                code = KAMAK_RPC_INTERNAL_ERROR;
            }
            if (kamak_json_get_string(kamak_json_obj_get(error, KAMAK_STR("message")), &message) !=
                KAMAK_OK) {
                message = KAMAK_STR("The client failed an input request");
            }
            (void)kamak_call_fail(c, code, message, NULL);
        } else if (kamak_json_mut_obj_put(c->resp_b, c->resp_obj, c->pending[k].key,
                                          kamak_json_mut_copy(c->resp_b, result)) != KAMAK_OK) {
            (void)kamak_call_fail(c, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
        }
        claimed = claim_ready_locked(s, c);
        break;
    }
    kamak__spin_unlock(&s->lock);
    if (claimed) {
        resume(c);
    }
}

/* ------------------------------------------------------------------------- */
/* Unsolicited notifications                                                 */
/* ------------------------------------------------------------------------- */

static kamak_status notification_text(kamak_server *srv, kamak_str method, const kamak_json *params,
                                      char **text, size_t *len)
{
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(srv->alloc, &b));
    kamak_json_mut *msg =
        kamak__rpc_notification(b, method, params != NULL ? kamak_json_mut_copy(b, params) : NULL);
    kamak_status st = msg != NULL ? kamak_json_mut_write(b, msg, srv->alloc, text, len)
                                  : kamak_json_builder_status(b);
    kamak_json_builder_free(b);
    return st;
}

/* Sends on the session's unsolicited channel, if it has one; with a uri, only if the session
   subscribed to it. Not under the lock: the sink may block. */
static void send_text(kamak_session *s, kamak_str text, const kamak_str *uri)
{
    size_t at = 0;
    kamak__spin_lock(&s->lock);
    unsigned slot = s->notify_at;
    kamak_sink sink = s->notify[slot];
    bool send = sink.send != NULL && s->active && !s->closed &&
                (uri == NULL || watches_locked(s, *uri, &at));
    if (send) {
        kamak__atomic_add(&s->notify_users[slot], 1);
    }
    kamak__spin_unlock(&s->lock);
    if (send) {
        (void)sink.send(sink.ctx, text, 0);
        kamak__atomic_add(&s->notify_users[slot], -1);
    }
}

/* References to every active session, for sending outside the server lock. */
static kamak_status snapshot(kamak_server *srv, kamak_session ***out, size_t *count)
{
    *out = NULL;
    *count = 0;
    kamak__spin_lock(&srv->sessions_lock);
    size_t n = 0;
    for (kamak_session *s = srv->sessions; s != NULL; s = s->next) {
        n++;
    }
    kamak_session **v = n != 0 ? (kamak_session **)kamak__malloc(srv->alloc, n * sizeof *v) : NULL;
    if (n != 0 && v == NULL) {
        kamak__spin_unlock(&srv->sessions_lock);
        return KAMAK_ERR_NO_MEMORY;
    }
    size_t i = 0;
    for (kamak_session *s = srv->sessions; s != NULL; s = s->next) {
        kamak__session_ref(s);
        v[i++] = s;
    }
    kamak__spin_unlock(&srv->sessions_lock);
    *out = v;
    *count = n;
    return KAMAK_OK;
}

kamak_status kamak__sessions_list_changed(kamak_server *srv, unsigned lists)
{
    static const struct {
        unsigned list;
        const char *method;
    } kinds[] = {{KAMAK_LIST_TOOLS, KAMAK_NOTIFICATION_TOOLS_LIST_CHANGED},
                 {KAMAK_LIST_PROMPTS, KAMAK_NOTIFICATION_PROMPTS_LIST_CHANGED},
                 {KAMAK_LIST_RESOURCES, KAMAK_NOTIFICATION_RESOURCES_LIST_CHANGED}};
    lists &= srv->opts.list_changed;
    if (lists == 0) {
        return KAMAK_OK;
    }
    kamak_session **v = NULL;
    size_t n = 0;
    KAMAK__TRY(snapshot(srv, &v, &n));
    kamak_status result = KAMAK_OK;
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(kinds); i++) {
        if ((lists & kinds[i].list) == 0 || n == 0) {
            continue;
        }
        char *text = NULL;
        size_t len = 0;
        kamak_status st =
            notification_text(srv, kamak_str_from_cstr(kinds[i].method), NULL, &text, &len);
        for (size_t k = 0; st == KAMAK_OK && k < n; k++) {
            send_text(v[k], (kamak_str){text, len}, NULL);
        }
        kamak_free(srv->alloc, text);
        if (st != KAMAK_OK) {
            result = st;
        }
    }
    for (size_t k = 0; k < n; k++) {
        kamak__session_unref(v[k]);
    }
    kamak__free(srv->alloc, (void *)v);
    return result;
}

kamak_status kamak__sessions_resource_updated(kamak_server *srv, kamak_str uri)
{
    kamak_session **v = NULL;
    size_t n = 0;
    KAMAK__TRY(snapshot(srv, &v, &n));
    char *text = NULL;
    size_t len = 0;
    kamak_status st = KAMAK_OK;
    if (n != 0) {
        kamak_json_builder *b = NULL;
        st = kamak_json_builder_create(srv->alloc, &b);
        if (st == KAMAK_OK) {
            kamak_json_mut *params = kamak_json_mut_object(b);
            st = kamak_json_mut_obj_put(b, params, KAMAK_STR("uri"), kamak_json_mut_string(b, uri));
            kamak_json_mut *msg =
                st == KAMAK_OK ? kamak__rpc_notification(
                                     b, KAMAK_STR(KAMAK_NOTIFICATION_RESOURCES_UPDATED), params)
                               : NULL;
            st = msg != NULL ? kamak_json_mut_write(b, msg, srv->alloc, &text, &len)
                             : kamak_json_builder_status(b);
            kamak_json_builder_free(b);
        }
    }
    for (size_t k = 0; k < n; k++) {
        if (st == KAMAK_OK) {
            send_text(v[k], (kamak_str){text, len}, &uri);
        }
        kamak__session_unref(v[k]);
    }
    kamak_free(srv->alloc, text);
    kamak__free(srv->alloc, (void *)v);
    return st;
}
