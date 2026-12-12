/* SPDX-License-Identifier: Apache-2.0 */
/*
 * subscriptions/listen: long-lived exchanges that receive list-changed,
 * resource-updated and (Tasks extension) task status notifications.
 *
 * Sinks may block, so nothing is sent under a lock. A thread that sends counts
 * itself in `busy` first, which it cannot once the subscription has `ended`;
 * whoever brings `busy` to 0 finishes the exchange, so nothing follows the
 * final response or `done`. The server list (srv->subs_lock) is taken while
 * holding the subscription lock during setup, never the reverse.
 */
#include "jsonrpc.h"
#include "server_internal.h"

#define KAMAK__MAX_SUB_URIS 1024
#define KAMAK__MAX_SUB_TASKS 1024

static void sub_unref(kamak__sub *s)
{
    if (kamak__atomic_add(&s->refs, -1) != 0) {
        return;
    }
    const kamak_allocator *alloc = s->srv->alloc;
    kamak_conn *conn = s->conn;
    kamak_json_doc_free(s->doc);
    kamak_arena_destroy(s->arena);
    kamak__free(alloc, s);
    kamak__conn_unref(conn);
}

/* Builds a notification for subscription s; `params` may be NULL. Between sub_begin() and
   sub_end(). */
static void sub_send(kamak__sub *s, kamak_json_builder *b, kamak_str method, kamak_json_mut *params,
                     unsigned flags)
{
    if (params == NULL) {
        params = kamak_json_mut_object(b);
    }
    kamak_json_mut *meta = kamak_json_mut_object(b);
    kamak_json_mut *msg = NULL;
    if (kamak_json_mut_obj_put(b, meta, KAMAK_STR(KAMAK_META_SUBSCRIPTION_ID),
                               kamak_json_mut_copy(b, s->id)) == KAMAK_OK &&
        kamak_json_mut_obj_put(b, params, KAMAK_STR("_meta"), meta) == KAMAK_OK) {
        msg = kamak__rpc_notification(b, method, params);
    }
    if (msg != NULL && kamak_json_builder_status(b) == KAMAK_OK) {
        kamak__send_and_free(&s->sink, b, msg, flags, s->srv->alloc);
    }
}

/* The exchange of an ended subscription is over: final response if graceful, done, and the
   open reference. */
static void sub_finish(kamak__sub *s)
{
    kamak_server *srv = s->srv;
    kamak_json_builder *b = NULL;
    if (s->graceful && kamak_json_builder_create(srv->alloc, &b) == KAMAK_OK) {
        kamak_json_mut *res = kamak_json_mut_object(b);
        kamak_json_mut *meta = kamak_json_mut_object(b);
        if (kamak_json_mut_obj_put(
                b, res, KAMAK_STR("resultType"),
                kamak_json_mut_string(b, KAMAK_STR(KAMAK_RESULT_TYPE_COMPLETE))) == KAMAK_OK &&
            kamak_json_mut_obj_put(b, meta, KAMAK_STR(KAMAK_META_SUBSCRIPTION_ID),
                                   kamak_json_mut_copy(b, s->id)) == KAMAK_OK) {
            meta = kamak__result_meta(srv, b, meta);
            if (meta != NULL &&
                kamak_json_mut_obj_put(b, res, KAMAK_STR("_meta"), meta) == KAMAK_OK) {
                kamak__send_and_free(&s->sink, b, kamak__rpc_result(b, s->id, res),
                                     KAMAK_SINK_FINAL, srv->alloc);
            }
        }
        kamak_json_builder_free(b);
    }
    if (s->listed) {
        kamak__spin_lock(&srv->subs_lock);
        srv->sub_count--;
        kamak__spin_unlock(&srv->subs_lock);
    }
    if (s->conn != NULL) {
        kamak__atomic_add(&s->conn->inflight, -1);
    }
    if (s->sink.done != NULL) {
        s->sink.done(s->sink.ctx);
    }
    sub_unref(s);
}

/* Sending on s starts (false: it has ended, or is about to) and is over. */
static bool sub_begin(kamak__sub *s)
{
    kamak__spin_lock(&s->lock);
    bool open = !s->ended;
    if (open) {
        kamak__atomic_add(&s->busy, 1);
    }
    kamak__spin_unlock(&s->lock);
    return open;
}

static void sub_end(kamak__sub *s)
{
    if (kamak__atomic_add(&s->busy, -1) == 0) {
        sub_finish(s);
    }
}

/* Ends s once: unlinks it everywhere and finishes it, unless another thread is sending on it;
   then that one does. */
static void sub_terminate(kamak__sub *s, bool graceful)
{
    kamak_server *srv = s->srv;
    kamak__spin_lock(&s->lock);
    if (s->ended) {
        kamak__spin_unlock(&s->lock);
        return;
    }
    s->ended = true;
    s->graceful = graceful;
    kamak__spin_unlock(&s->lock);

    kamak__spin_lock(&srv->subs_lock);
    if (s->in_server) {
        if (s->prev != NULL) {
            s->prev->next = s->next;
        } else {
            srv->subs = s->next;
        }
        if (s->next != NULL) {
            s->next->prev = s->prev;
        }
        s->in_server = false;
        if (s->task_count != 0) {
            kamak__atomic_add(&srv->task_subs, -1);
        }
    }
    kamak__spin_unlock(&srv->subs_lock);

    kamak_conn *conn = s->conn;
    if (conn != NULL) {
        kamak__spin_lock(&conn->lock);
        if (s->in_conn) {
            if (s->cprev != NULL) {
                s->cprev->cnext = s->cnext;
            } else {
                conn->subs = s->cnext;
            }
            if (s->cnext != NULL) {
                s->cnext->cprev = s->cprev;
            }
            s->in_conn = false;
        }
        kamak__spin_unlock(&conn->lock);
    }
    sub_end(s);
}

void kamak__sub_end_chain(kamak__sub *chain, bool graceful)
{
    while (chain != NULL) {
        kamak__sub *next = chain->cnext;
        sub_terminate(chain, graceful);
        sub_unref(chain); /* the reference taken when it was detached */
        chain = next;
    }
}

/* Reads one optional boolean member of the filter. */
static bool filter_flag(const kamak_json *filter, const char *key, bool *ok)
{
    const kamak_json *v = kamak_json_obj_get(filter, kamak_str_from_cstr(key));
    bool on = false;
    if (v != NULL && kamak_json_get_bool(v, &on) != KAMAK_OK) {
        *ok = false;
    }
    return on;
}

/* Parses the filter into s and renders the honored subset into `ack`. */
static kamak_status parse_filter(kamak__sub *s, const kamak_json *filter, const kamak_inbound *in,
                                 kamak_json_builder *b, kamak_json_mut *ack)
{
    const kamak_server *srv = s->srv;
    bool ok = kamak_json_type_of(filter) == KAMAK_JSON_OBJECT;
    static const struct {
        const char *key;
        unsigned list;
    } flags[] = {{"toolsListChanged", KAMAK_LIST_TOOLS},
                 {"promptsListChanged", KAMAK_LIST_PROMPTS},
                 {"resourcesListChanged", KAMAK_LIST_RESOURCES}};
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(flags) && ok; i++) {
        if (filter_flag(filter, flags[i].key, &ok) && (srv->opts.list_changed & flags[i].list)) {
            s->lists |= flags[i].list;
            KAMAK__TRY(kamak_json_mut_obj_put(b, ack, kamak_str_from_cstr(flags[i].key),
                                              kamak_json_mut_bool(b, true)));
        }
    }
    const kamak_json *uris =
        ok ? kamak_json_obj_get(filter, KAMAK_STR("resourceSubscriptions")) : NULL;
    if (uris != NULL) {
        size_t n = kamak_json_size(uris);
        ok = kamak_json_type_of(uris) == KAMAK_JSON_ARRAY && n <= KAMAK__MAX_SUB_URIS;
        kamak_json_iter it;
        const kamak_json *u;
        kamak_str text;
        if (ok && kamak_json_arr_iter_init(uris, &it)) {
            while (ok && (u = kamak_json_arr_iter_next(&it)) != NULL) {
                ok = kamak_json_get_string(u, &text) == KAMAK_OK;
            }
        }
        if (ok && srv->opts.resource_updates && n != 0) {
            s->uris = kamak_arena_alloc(s->arena, n * sizeof(kamak_str), 0);
            if (s->uris == NULL) {
                return KAMAK_ERR_NO_MEMORY;
            }
            kamak_json_mut *arr = kamak_json_mut_array(b);
            (void)kamak_json_arr_iter_init(uris, &it);
            while ((u = kamak_json_arr_iter_next(&it)) != NULL) {
                if (kamak_json_get_string(u, &text) != KAMAK_OK) {
                    return KAMAK_ERR_INTERNAL; /* validated above */
                }
                if (!kamak__subscribe_allowed(srv, text, in)) {
                    continue; /* not honored, so not acknowledged */
                }
                s->uris[s->uri_count] = kamak_arena_strdup(s->arena, text);
                if (s->uris[s->uri_count].ptr == NULL) {
                    return KAMAK_ERR_NO_MEMORY;
                }
                s->uri_count++;
                KAMAK__TRY(kamak_json_mut_arr_push(b, arr, kamak_json_mut_string(b, text)));
            }
            KAMAK__TRY(kamak_json_mut_obj_put(b, ack, KAMAK_STR("resourceSubscriptions"), arr));
        }
    }
    /* Tasks extension: the caller's own tasks; without it, taskIds means nothing. */
    const kamak_json *ids =
        ok && srv->tasks_enabled ? kamak_json_obj_get(filter, KAMAK_STR("taskIds")) : NULL;
    if (ids != NULL) {
        size_t n = kamak_json_size(ids);
        ok = kamak_json_type_of(ids) == KAMAK_JSON_ARRAY && n <= KAMAK__MAX_SUB_TASKS;
        kamak_json_iter it;
        const kamak_json *v;
        kamak_str id;
        if (ok && kamak_json_arr_iter_init(ids, &it)) {
            while (ok && (v = kamak_json_arr_iter_next(&it)) != NULL) {
                ok = kamak_json_get_string(v, &id) == KAMAK_OK;
            }
        }
        if (ok) {
            if (n != 0) {
                s->tasks = kamak_arena_alloc(s->arena, n * sizeof *s->tasks, 0);
                if (s->tasks == NULL) {
                    return KAMAK_ERR_NO_MEMORY;
                }
            }
            kamak_json_mut *arr = kamak_json_mut_array(b);
            (void)kamak_json_arr_iter_init(ids, &it);
            while ((v = kamak_json_arr_iter_next(&it)) != NULL) {
                if (kamak_json_get_string(v, &id) != KAMAK_OK) {
                    return KAMAK_ERR_INTERNAL; /* validated above */
                }
                bool dup = false;
                for (size_t i = 0; i < s->task_count && !dup; i++) {
                    dup = id.len == 32 && memcmp(s->tasks[i].id, id.ptr, 32) == 0;
                }
                if (dup || !kamak__task_owned(s->srv, id, in->principal)) {
                    continue; /* not honored, so not acknowledged */
                }
                kamak__sub_task *st = &s->tasks[s->task_count++];
                memcpy(st->id, id.ptr, 32); /* a task id has 32 characters */
                st->id[32] = '\0';
                st->version = 0;
                st->sending = st->again = false;
                KAMAK__TRY(kamak_json_mut_arr_push(b, arr, kamak_json_mut_string(b, id)));
            }
            KAMAK__TRY(kamak_json_mut_obj_put(b, ack, KAMAK_STR("taskIds"), arr));
        }
    }
    return ok ? KAMAK_OK : KAMAK_ERR_PARSE;
}

/* Sends the current state of the subscription's i-th task, unless a newer one went out. */
static void send_task(kamak__sub *s, size_t i)
{
    kamak__sub_task *st = &s->tasks[i];
    if (!sub_begin(s)) {
        return;
    }
    kamak__spin_lock(&s->lock);
    bool more = !st->sending; /* one thread at a time, or states could pass each other */
    st->again = !more;
    st->sending = true;
    kamak__spin_unlock(&s->lock);
    while (more) {
        kamak_json_builder *b = NULL;
        if (kamak_json_builder_create(s->srv->alloc, &b) == KAMAK_OK) {
            kamak_json_mut *params = NULL;
            uint64_t version = 0;
            if (kamak__task_render(s->srv, (kamak_str){st->id, 32}, b, &params, &version) ==
                    KAMAK_OK &&
                version > st->version) {
                st->version = version;
                sub_send(s, b, KAMAK_STR(KAMAK_NOTIFICATION_TASKS), params, 0);
            }
            kamak_json_builder_free(b);
        }
        kamak__spin_lock(&s->lock);
        more = st->again && !s->ended;
        st->again = false;
        st->sending = more;
        kamak__spin_unlock(&s->lock);
    }
    sub_end(s);
}

kamak_status kamak__sub_open(kamak_server *srv, const kamak_sink *sink, kamak_json_doc **doc,
                             const kamak_json *id, const kamak_json *params,
                             const kamak_inbound *in)
{
    kamak_conn *conn = in->conn;
    kamak__sub *s = kamak__calloc(srv->alloc, 1, sizeof *s);
    if (s == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    s->srv = srv;
    s->sink = *sink;
    s->id = id;
    kamak__atomic_store(&s->refs, 1);
    kamak__atomic_store(&s->busy, 2); /* open, and sending the acknowledgement */
    kamak_json_builder *b = NULL;
    kamak_status st = kamak_arena_create(srv->alloc, 512, 0, &s->arena);
    if (st == KAMAK_OK) {
        st = kamak_json_builder_create(srv->alloc, &b);
    }
    kamak_json_mut *ack = NULL;
    if (st == KAMAK_OK) {
        ack = kamak_json_mut_object(b);
        st = parse_filter(s, kamak_json_obj_get(params, KAMAK_STR("notifications")), in, b, ack);
    }
    if (st != KAMAK_OK) {
        kamak_json_builder_free(b);
        kamak_arena_destroy(s->arena);
        kamak__free(srv->alloc, s);
        return st; /* KAMAK_ERR_PARSE: invalid filter, answered by the caller */
    }
    s->doc = *doc; /* owns id from here on */
    *doc = NULL;

    if (conn != NULL) {
        kamak__spin_lock(&conn->lock);
        bool open = !conn->closed;
        if (open) {
            kamak__atomic_add(&conn->refs, 1);
            kamak__atomic_add(&conn->inflight, 1);
            s->conn = conn;
            s->cnext = conn->subs;
            if (conn->subs != NULL) {
                conn->subs->cprev = s;
            }
            conn->subs = s;
            s->in_conn = true;
        }
        kamak__spin_unlock(&conn->lock);
        if (!open) {
            /* The connection is going away: the request counts as cancelled. */
            kamak_json_builder_free(b);
            if (sink->done != NULL) {
                sink->done(sink->ctx);
            }
            sub_unref(s);
            return KAMAK_OK;
        }
    }
    /* The acknowledgement goes out before the subscription becomes visible to
       notifiers, so nothing can precede it. */
    kamak_json_mut *ack_params = kamak_json_mut_object(b);
    if (kamak_json_mut_obj_put(b, ack_params, KAMAK_STR("notifications"), ack) == KAMAK_OK) {
        sub_send(s, b, KAMAK_STR(KAMAK_NOTIFICATION_SUBSCRIPTIONS_ACKNOWLEDGED), ack_params, 0);
    }
    kamak_json_builder_free(b);
    kamak__spin_lock(&s->lock);
    if (!s->ended) { /* not cancelled meanwhile */
        kamak__spin_lock(&srv->subs_lock);
        s->next = srv->subs;
        if (srv->subs != NULL) {
            srv->subs->prev = s;
        }
        srv->subs = s;
        s->in_server = true;
        s->listed = true;
        srv->sub_count++;
        if (s->task_count != 0) {
            kamak__atomic_add(&srv->task_subs, 1);
        }
        kamak__spin_unlock(&srv->subs_lock);
    }
    kamak__spin_unlock(&s->lock);
    /* Each task's current state, rendered after the subscription became
       visible: a change from now on is sent too, and the versions keep the
       older of two states from following the newer. */
    for (size_t i = 0; i < s->task_count; i++) {
        send_task(s, i);
    }
    sub_end(s); /* may free it */
    return KAMAK_PENDING;
}

/* ------------------------------------------------------------------------- */
/* Notifying                                                                 */
/* ------------------------------------------------------------------------- */

typedef bool (*sub_pred)(const kamak__sub *s, const void *arg);

/* Snapshot of the subscriptions matching pred, each with a reference. */
static kamak_status snapshot(kamak_server *srv, sub_pred pred, const void *arg, kamak__sub ***out,
                             size_t *count)
{
    *out = NULL;
    *count = 0;
    for (;;) {
        kamak__spin_lock(&srv->subs_lock);
        size_t n = srv->sub_count;
        kamak__spin_unlock(&srv->subs_lock);
        if (n == 0) {
            return KAMAK_OK;
        }
        kamak__sub **v = (kamak__sub **)kamak__calloc(srv->alloc, n, sizeof *v);
        if (v == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        kamak__spin_lock(&srv->subs_lock);
        if (srv->sub_count > n) {
            kamak__spin_unlock(&srv->subs_lock);
            kamak__free(srv->alloc, (void *)v);
            continue; /* grew meanwhile */
        }
        size_t k = 0;
        for (kamak__sub *s = srv->subs; s != NULL; s = s->next) {
            if (pred(s, arg)) {
                kamak__atomic_add(&s->refs, 1);
                v[k++] = s;
            }
        }
        kamak__spin_unlock(&srv->subs_lock);
        *out = v;
        *count = k;
        return KAMAK_OK;
    }
}

static bool wants_lists(const kamak__sub *s, const void *arg)
{
    return (s->lists & *(const unsigned *)arg) != 0;
}

kamak_status kamak_server_notify_list_changed(kamak_server *srv, unsigned lists)
{
    if (srv == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    static const struct {
        unsigned list;
        const char *method;
    } kinds[] = {{KAMAK_LIST_TOOLS, KAMAK_NOTIFICATION_TOOLS_LIST_CHANGED},
                 {KAMAK_LIST_PROMPTS, KAMAK_NOTIFICATION_PROMPTS_LIST_CHANGED},
                 {KAMAK_LIST_RESOURCES, KAMAK_NOTIFICATION_RESOURCES_LIST_CHANGED}};
    kamak_status result = KAMAK_OK;
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(kinds); i++) {
        if ((lists & kinds[i].list) == 0) {
            continue;
        }
        kamak__sub **v = NULL;
        size_t n = 0;
        kamak_status st = snapshot(srv, wants_lists, &kinds[i].list, &v, &n);
        for (size_t k = 0; k < n; k++) {
            kamak_json_builder *b = NULL;
            if (kamak_json_builder_create(srv->alloc, &b) == KAMAK_OK) {
                if (sub_begin(v[k])) {
                    sub_send(v[k], b, kamak_str_from_cstr(kinds[i].method), NULL, 0);
                    sub_end(v[k]);
                }
                kamak_json_builder_free(b);
            } else {
                st = KAMAK_ERR_NO_MEMORY;
            }
            sub_unref(v[k]);
        }
        kamak__free(srv->alloc, (void *)v);
        if (st != KAMAK_OK) {
            result = st;
        }
    }
    kamak_status st = kamak__sessions_list_changed(srv, lists);
    return result != KAMAK_OK ? result : st;
}

static bool watches_uri(const kamak__sub *s, const void *arg)
{
    for (size_t i = 0; i < s->uri_count; i++) {
        if (kamak_str_eq(s->uris[i], *(const kamak_str *)arg)) {
            return true;
        }
    }
    return false;
}

kamak_status kamak_server_notify_resource_updated(kamak_server *srv, kamak_str uri)
{
    if (srv == NULL || uri.len == 0 || uri.ptr == NULL || !kamak_utf8_valid(uri)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak__sub **v = NULL;
    size_t n = 0;
    kamak_status st = snapshot(srv, watches_uri, &uri, &v, &n);
    for (size_t k = 0; k < n; k++) {
        kamak_json_builder *b = NULL;
        if (kamak_json_builder_create(srv->alloc, &b) == KAMAK_OK) {
            kamak_json_mut *params = kamak_json_mut_object(b);
            if (kamak_json_mut_obj_put(b, params, KAMAK_STR("uri"),
                                       kamak_json_mut_string(b, uri)) == KAMAK_OK) {
                if (sub_begin(v[k])) {
                    sub_send(v[k], b, KAMAK_STR(KAMAK_NOTIFICATION_RESOURCES_UPDATED), params, 0);
                    sub_end(v[k]);
                }
            }
            kamak_json_builder_free(b);
        } else {
            st = KAMAK_ERR_NO_MEMORY;
        }
        sub_unref(v[k]);
    }
    kamak__free(srv->alloc, (void *)v);
    kamak_status st2 = kamak__sessions_resource_updated(srv, uri);
    return st != KAMAK_OK ? st : st2;
}

static bool follows_task(const kamak__sub *s, const void *arg)
{
    const kamak_str *id = arg;
    for (size_t i = 0; i < s->task_count; i++) {
        if (memcmp(s->tasks[i].id, id->ptr, 32) == 0) {
            return true;
        }
    }
    return false;
}

void kamak__subs_task_changed(kamak_server *srv, kamak_str task_id)
{
    if (task_id.len != 32 || kamak__atomic_load(&srv->task_subs) == 0) {
        return;
    }
    kamak__sub **v = NULL;
    size_t n = 0;
    (void)snapshot(srv, follows_task, &task_id, &v, &n); /* out of memory: polls still work */
    for (size_t k = 0; k < n; k++) {
        for (size_t i = 0; i < v[k]->task_count; i++) {
            if (memcmp(v[k]->tasks[i].id, task_id.ptr, 32) == 0) {
                send_task(v[k], i);
                break;
            }
        }
        sub_unref(v[k]);
    }
    kamak__free(srv->alloc, (void *)v);
}

void kamak_server_end_subscriptions(kamak_server *srv)
{
    if (srv == NULL) {
        return;
    }
    for (;;) {
        kamak__spin_lock(&srv->subs_lock);
        kamak__sub *s = srv->subs;
        if (s != NULL) {
            kamak__atomic_add(&s->refs, 1);
        }
        kamak__spin_unlock(&srv->subs_lock);
        if (s == NULL) {
            return;
        }
        sub_terminate(s, true); /* unlinks it, or another thread is about to */
        sub_unref(s);
    }
}

size_t kamak_server_subscription_count(kamak_server *srv)
{
    if (srv == NULL) {
        return 0;
    }
    kamak__spin_lock(&srv->subs_lock);
    size_t n = srv->sub_count;
    kamak__spin_unlock(&srv->subs_lock);
    return n;
}
