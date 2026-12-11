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

#define MCP__MAX_SUB_URIS 1024
#define MCP__MAX_SUB_TASKS 1024

static void sub_unref(mcp__sub *s)
{
    if (mcp__atomic_add(&s->refs, -1) != 0) {
        return;
    }
    const mcp_allocator *alloc = s->srv->alloc;
    mcp_conn *conn = s->conn;
    mcp_json_doc_free(s->doc);
    mcp_arena_destroy(s->arena);
    mcp__free(alloc, s);
    mcp__conn_unref(conn);
}

/* Builds a notification for subscription s; `params` may be NULL. Between sub_begin() and
   sub_end(). */
static void sub_send(mcp__sub *s, mcp_json_builder *b, mcp_str method, mcp_json_mut *params,
                     unsigned flags)
{
    if (params == NULL) {
        params = mcp_json_mut_object(b);
    }
    mcp_json_mut *meta = mcp_json_mut_object(b);
    mcp_json_mut *msg = NULL;
    if (mcp_json_mut_obj_put(b, meta, MCP_STR(MCP_META_SUBSCRIPTION_ID),
                             mcp_json_mut_copy(b, s->id)) == MCP_OK &&
        mcp_json_mut_obj_put(b, params, MCP_STR("_meta"), meta) == MCP_OK) {
        msg = mcp__rpc_notification(b, method, params);
    }
    if (msg != NULL && mcp_json_builder_status(b) == MCP_OK) {
        mcp__send_and_free(&s->sink, b, msg, flags, s->srv->alloc);
    }
}

/* The exchange of an ended subscription is over: final response if graceful, done, and the
   open reference. */
static void sub_finish(mcp__sub *s)
{
    mcp_server *srv = s->srv;
    mcp_json_builder *b = NULL;
    if (s->graceful && mcp_json_builder_create(srv->alloc, &b) == MCP_OK) {
        mcp_json_mut *res = mcp_json_mut_object(b);
        mcp_json_mut *meta = mcp_json_mut_object(b);
        if (mcp_json_mut_obj_put(b, res, MCP_STR("resultType"),
                                 mcp_json_mut_string(b, MCP_STR(MCP_RESULT_TYPE_COMPLETE))) ==
                MCP_OK &&
            mcp_json_mut_obj_put(b, meta, MCP_STR(MCP_META_SUBSCRIPTION_ID),
                                 mcp_json_mut_copy(b, s->id)) == MCP_OK) {
            meta = mcp__result_meta(srv, b, meta);
            if (meta != NULL && mcp_json_mut_obj_put(b, res, MCP_STR("_meta"), meta) == MCP_OK) {
                mcp__send_and_free(&s->sink, b, mcp__rpc_result(b, s->id, res), MCP_SINK_FINAL,
                                   srv->alloc);
            }
        }
        mcp_json_builder_free(b);
    }
    if (s->listed) {
        mcp__spin_lock(&srv->subs_lock);
        srv->sub_count--;
        mcp__spin_unlock(&srv->subs_lock);
    }
    if (s->conn != NULL) {
        mcp__atomic_add(&s->conn->inflight, -1);
    }
    if (s->sink.done != NULL) {
        s->sink.done(s->sink.ctx);
    }
    sub_unref(s);
}

/* Sending on s starts (false: it has ended, or is about to) and is over. */
static bool sub_begin(mcp__sub *s)
{
    mcp__spin_lock(&s->lock);
    bool open = !s->ended;
    if (open) {
        mcp__atomic_add(&s->busy, 1);
    }
    mcp__spin_unlock(&s->lock);
    return open;
}

static void sub_end(mcp__sub *s)
{
    if (mcp__atomic_add(&s->busy, -1) == 0) {
        sub_finish(s);
    }
}

/* Ends s once: unlinks it everywhere and finishes it, unless another thread is sending on it;
   then that one does. */
static void sub_terminate(mcp__sub *s, bool graceful)
{
    mcp_server *srv = s->srv;
    mcp__spin_lock(&s->lock);
    if (s->ended) {
        mcp__spin_unlock(&s->lock);
        return;
    }
    s->ended = true;
    s->graceful = graceful;
    mcp__spin_unlock(&s->lock);

    mcp__spin_lock(&srv->subs_lock);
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
            mcp__atomic_add(&srv->task_subs, -1);
        }
    }
    mcp__spin_unlock(&srv->subs_lock);

    mcp_conn *conn = s->conn;
    if (conn != NULL) {
        mcp__spin_lock(&conn->lock);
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
        mcp__spin_unlock(&conn->lock);
    }
    sub_end(s);
}

void mcp__sub_end_chain(mcp__sub *chain, bool graceful)
{
    while (chain != NULL) {
        mcp__sub *next = chain->cnext;
        sub_terminate(chain, graceful);
        sub_unref(chain); /* the reference taken when it was detached */
        chain = next;
    }
}

/* Reads one optional boolean member of the filter. */
static bool filter_flag(const mcp_json *filter, const char *key, bool *ok)
{
    const mcp_json *v = mcp_json_obj_get(filter, mcp_str_from_cstr(key));
    bool on = false;
    if (v != NULL && mcp_json_get_bool(v, &on) != MCP_OK) {
        *ok = false;
    }
    return on;
}

/* Parses the filter into s and renders the honored subset into `ack`. */
static mcp_status parse_filter(mcp__sub *s, const mcp_json *filter, const mcp_inbound *in,
                               mcp_json_builder *b, mcp_json_mut *ack)
{
    const mcp_server *srv = s->srv;
    bool ok = mcp_json_type_of(filter) == MCP_JSON_OBJECT;
    static const struct {
        const char *key;
        unsigned list;
    } flags[] = {{"toolsListChanged", MCP_LIST_TOOLS},
                 {"promptsListChanged", MCP_LIST_PROMPTS},
                 {"resourcesListChanged", MCP_LIST_RESOURCES}};
    for (size_t i = 0; i < MCP__ARRAY_LEN(flags) && ok; i++) {
        if (filter_flag(filter, flags[i].key, &ok) && (srv->opts.list_changed & flags[i].list)) {
            s->lists |= flags[i].list;
            MCP__TRY(mcp_json_mut_obj_put(b, ack, mcp_str_from_cstr(flags[i].key),
                                          mcp_json_mut_bool(b, true)));
        }
    }
    const mcp_json *uris = ok ? mcp_json_obj_get(filter, MCP_STR("resourceSubscriptions")) : NULL;
    if (uris != NULL) {
        size_t n = mcp_json_size(uris);
        ok = mcp_json_type_of(uris) == MCP_JSON_ARRAY && n <= MCP__MAX_SUB_URIS;
        mcp_json_iter it;
        const mcp_json *u;
        mcp_str text;
        if (ok && mcp_json_arr_iter_init(uris, &it)) {
            while (ok && (u = mcp_json_arr_iter_next(&it)) != NULL) {
                ok = mcp_json_get_string(u, &text) == MCP_OK;
            }
        }
        if (ok && srv->opts.resource_updates && n != 0) {
            s->uris = mcp_arena_alloc(s->arena, n * sizeof(mcp_str), 0);
            if (s->uris == NULL) {
                return MCP_ERR_NO_MEMORY;
            }
            mcp_json_mut *arr = mcp_json_mut_array(b);
            (void)mcp_json_arr_iter_init(uris, &it);
            while ((u = mcp_json_arr_iter_next(&it)) != NULL) {
                if (mcp_json_get_string(u, &text) != MCP_OK) {
                    return MCP_ERR_INTERNAL; /* validated above */
                }
                if (!mcp__subscribe_allowed(srv, text, in)) {
                    continue; /* not honored, so not acknowledged */
                }
                s->uris[s->uri_count] = mcp_arena_strdup(s->arena, text);
                if (s->uris[s->uri_count].ptr == NULL) {
                    return MCP_ERR_NO_MEMORY;
                }
                s->uri_count++;
                MCP__TRY(mcp_json_mut_arr_push(b, arr, mcp_json_mut_string(b, text)));
            }
            MCP__TRY(mcp_json_mut_obj_put(b, ack, MCP_STR("resourceSubscriptions"), arr));
        }
    }
    /* Tasks extension: the caller's own tasks; without it, taskIds means nothing. */
    const mcp_json *ids =
        ok && srv->tasks_enabled ? mcp_json_obj_get(filter, MCP_STR("taskIds")) : NULL;
    if (ids != NULL) {
        size_t n = mcp_json_size(ids);
        ok = mcp_json_type_of(ids) == MCP_JSON_ARRAY && n <= MCP__MAX_SUB_TASKS;
        mcp_json_iter it;
        const mcp_json *v;
        mcp_str id;
        if (ok && mcp_json_arr_iter_init(ids, &it)) {
            while (ok && (v = mcp_json_arr_iter_next(&it)) != NULL) {
                ok = mcp_json_get_string(v, &id) == MCP_OK;
            }
        }
        if (ok) {
            if (n != 0) {
                s->tasks = mcp_arena_alloc(s->arena, n * sizeof *s->tasks, 0);
                if (s->tasks == NULL) {
                    return MCP_ERR_NO_MEMORY;
                }
            }
            mcp_json_mut *arr = mcp_json_mut_array(b);
            (void)mcp_json_arr_iter_init(ids, &it);
            while ((v = mcp_json_arr_iter_next(&it)) != NULL) {
                if (mcp_json_get_string(v, &id) != MCP_OK) {
                    return MCP_ERR_INTERNAL; /* validated above */
                }
                bool dup = false;
                for (size_t i = 0; i < s->task_count && !dup; i++) {
                    dup = id.len == 32 && memcmp(s->tasks[i].id, id.ptr, 32) == 0;
                }
                if (dup || !mcp__task_owned(s->srv, id, in->principal)) {
                    continue; /* not honored, so not acknowledged */
                }
                mcp__sub_task *st = &s->tasks[s->task_count++];
                memcpy(st->id, id.ptr, 32); /* a task id has 32 characters */
                st->id[32] = '\0';
                st->version = 0;
                st->sending = st->again = false;
                MCP__TRY(mcp_json_mut_arr_push(b, arr, mcp_json_mut_string(b, id)));
            }
            MCP__TRY(mcp_json_mut_obj_put(b, ack, MCP_STR("taskIds"), arr));
        }
    }
    return ok ? MCP_OK : MCP_ERR_PARSE;
}

/* Sends the current state of the subscription's i-th task, unless a newer one went out. */
static void send_task(mcp__sub *s, size_t i)
{
    mcp__sub_task *st = &s->tasks[i];
    if (!sub_begin(s)) {
        return;
    }
    mcp__spin_lock(&s->lock);
    bool more = !st->sending; /* one thread at a time, or states could pass each other */
    st->again = !more;
    st->sending = true;
    mcp__spin_unlock(&s->lock);
    while (more) {
        mcp_json_builder *b = NULL;
        if (mcp_json_builder_create(s->srv->alloc, &b) == MCP_OK) {
            mcp_json_mut *params = NULL;
            uint64_t version = 0;
            if (mcp__task_render(s->srv, (mcp_str){st->id, 32}, b, &params, &version) == MCP_OK &&
                version > st->version) {
                st->version = version;
                sub_send(s, b, MCP_STR(MCP_NOTIFICATION_TASKS), params, 0);
            }
            mcp_json_builder_free(b);
        }
        mcp__spin_lock(&s->lock);
        more = st->again && !s->ended;
        st->again = false;
        st->sending = more;
        mcp__spin_unlock(&s->lock);
    }
    sub_end(s);
}

mcp_status mcp__sub_open(mcp_server *srv, const mcp_sink *sink, mcp_json_doc **doc,
                         const mcp_json *id, const mcp_json *params, const mcp_inbound *in)
{
    mcp_conn *conn = in->conn;
    mcp__sub *s = mcp__calloc(srv->alloc, 1, sizeof *s);
    if (s == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    s->srv = srv;
    s->sink = *sink;
    s->id = id;
    mcp__atomic_store(&s->refs, 1);
    mcp__atomic_store(&s->busy, 2); /* open, and sending the acknowledgement */
    mcp_json_builder *b = NULL;
    mcp_status st = mcp_arena_create(srv->alloc, 512, 0, &s->arena);
    if (st == MCP_OK) {
        st = mcp_json_builder_create(srv->alloc, &b);
    }
    mcp_json_mut *ack = NULL;
    if (st == MCP_OK) {
        ack = mcp_json_mut_object(b);
        st = parse_filter(s, mcp_json_obj_get(params, MCP_STR("notifications")), in, b, ack);
    }
    if (st != MCP_OK) {
        mcp_json_builder_free(b);
        mcp_arena_destroy(s->arena);
        mcp__free(srv->alloc, s);
        return st; /* MCP_ERR_PARSE: invalid filter, answered by the caller */
    }
    s->doc = *doc; /* owns id from here on */
    *doc = NULL;

    if (conn != NULL) {
        mcp__spin_lock(&conn->lock);
        bool open = !conn->closed;
        if (open) {
            mcp__atomic_add(&conn->refs, 1);
            mcp__atomic_add(&conn->inflight, 1);
            s->conn = conn;
            s->cnext = conn->subs;
            if (conn->subs != NULL) {
                conn->subs->cprev = s;
            }
            conn->subs = s;
            s->in_conn = true;
        }
        mcp__spin_unlock(&conn->lock);
        if (!open) {
            /* The connection is going away: the request counts as cancelled. */
            mcp_json_builder_free(b);
            if (sink->done != NULL) {
                sink->done(sink->ctx);
            }
            sub_unref(s);
            return MCP_OK;
        }
    }
    /* The acknowledgement goes out before the subscription becomes visible to
       notifiers, so nothing can precede it. */
    mcp_json_mut *ack_params = mcp_json_mut_object(b);
    if (mcp_json_mut_obj_put(b, ack_params, MCP_STR("notifications"), ack) == MCP_OK) {
        sub_send(s, b, MCP_STR(MCP_NOTIFICATION_SUBSCRIPTIONS_ACKNOWLEDGED), ack_params, 0);
    }
    mcp_json_builder_free(b);
    mcp__spin_lock(&s->lock);
    if (!s->ended) { /* not cancelled meanwhile */
        mcp__spin_lock(&srv->subs_lock);
        s->next = srv->subs;
        if (srv->subs != NULL) {
            srv->subs->prev = s;
        }
        srv->subs = s;
        s->in_server = true;
        s->listed = true;
        srv->sub_count++;
        if (s->task_count != 0) {
            mcp__atomic_add(&srv->task_subs, 1);
        }
        mcp__spin_unlock(&srv->subs_lock);
    }
    mcp__spin_unlock(&s->lock);
    /* Each task's current state, rendered after the subscription became
       visible: a change from now on is sent too, and the versions keep the
       older of two states from following the newer. */
    for (size_t i = 0; i < s->task_count; i++) {
        send_task(s, i);
    }
    sub_end(s); /* may free it */
    return MCP_PENDING;
}

/* ------------------------------------------------------------------------- */
/* Notifying                                                                 */
/* ------------------------------------------------------------------------- */

typedef bool (*sub_pred)(const mcp__sub *s, const void *arg);

/* Snapshot of the subscriptions matching pred, each with a reference. */
static mcp_status snapshot(mcp_server *srv, sub_pred pred, const void *arg, mcp__sub ***out,
                           size_t *count)
{
    *out = NULL;
    *count = 0;
    for (;;) {
        mcp__spin_lock(&srv->subs_lock);
        size_t n = srv->sub_count;
        mcp__spin_unlock(&srv->subs_lock);
        if (n == 0) {
            return MCP_OK;
        }
        mcp__sub **v = (mcp__sub **)mcp__calloc(srv->alloc, n, sizeof *v);
        if (v == NULL) {
            return MCP_ERR_NO_MEMORY;
        }
        mcp__spin_lock(&srv->subs_lock);
        if (srv->sub_count > n) {
            mcp__spin_unlock(&srv->subs_lock);
            mcp__free(srv->alloc, (void *)v);
            continue; /* grew meanwhile */
        }
        size_t k = 0;
        for (mcp__sub *s = srv->subs; s != NULL; s = s->next) {
            if (pred(s, arg)) {
                mcp__atomic_add(&s->refs, 1);
                v[k++] = s;
            }
        }
        mcp__spin_unlock(&srv->subs_lock);
        *out = v;
        *count = k;
        return MCP_OK;
    }
}

static bool wants_lists(const mcp__sub *s, const void *arg)
{
    return (s->lists & *(const unsigned *)arg) != 0;
}

mcp_status mcp_server_notify_list_changed(mcp_server *srv, unsigned lists)
{
    if (srv == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    static const struct {
        unsigned list;
        const char *method;
    } kinds[] = {{MCP_LIST_TOOLS, MCP_NOTIFICATION_TOOLS_LIST_CHANGED},
                 {MCP_LIST_PROMPTS, MCP_NOTIFICATION_PROMPTS_LIST_CHANGED},
                 {MCP_LIST_RESOURCES, MCP_NOTIFICATION_RESOURCES_LIST_CHANGED}};
    mcp_status result = MCP_OK;
    for (size_t i = 0; i < MCP__ARRAY_LEN(kinds); i++) {
        if ((lists & kinds[i].list) == 0) {
            continue;
        }
        mcp__sub **v = NULL;
        size_t n = 0;
        mcp_status st = snapshot(srv, wants_lists, &kinds[i].list, &v, &n);
        for (size_t k = 0; k < n; k++) {
            mcp_json_builder *b = NULL;
            if (mcp_json_builder_create(srv->alloc, &b) == MCP_OK) {
                if (sub_begin(v[k])) {
                    sub_send(v[k], b, mcp_str_from_cstr(kinds[i].method), NULL, 0);
                    sub_end(v[k]);
                }
                mcp_json_builder_free(b);
            } else {
                st = MCP_ERR_NO_MEMORY;
            }
            sub_unref(v[k]);
        }
        mcp__free(srv->alloc, (void *)v);
        if (st != MCP_OK) {
            result = st;
        }
    }
    mcp_status st = mcp__sessions_list_changed(srv, lists);
    return result != MCP_OK ? result : st;
}

static bool watches_uri(const mcp__sub *s, const void *arg)
{
    for (size_t i = 0; i < s->uri_count; i++) {
        if (mcp_str_eq(s->uris[i], *(const mcp_str *)arg)) {
            return true;
        }
    }
    return false;
}

mcp_status mcp_server_notify_resource_updated(mcp_server *srv, mcp_str uri)
{
    if (srv == NULL || uri.len == 0 || uri.ptr == NULL || !mcp_utf8_valid(uri)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp__sub **v = NULL;
    size_t n = 0;
    mcp_status st = snapshot(srv, watches_uri, &uri, &v, &n);
    for (size_t k = 0; k < n; k++) {
        mcp_json_builder *b = NULL;
        if (mcp_json_builder_create(srv->alloc, &b) == MCP_OK) {
            mcp_json_mut *params = mcp_json_mut_object(b);
            if (mcp_json_mut_obj_put(b, params, MCP_STR("uri"), mcp_json_mut_string(b, uri)) ==
                MCP_OK) {
                if (sub_begin(v[k])) {
                    sub_send(v[k], b, MCP_STR(MCP_NOTIFICATION_RESOURCES_UPDATED), params, 0);
                    sub_end(v[k]);
                }
            }
            mcp_json_builder_free(b);
        } else {
            st = MCP_ERR_NO_MEMORY;
        }
        sub_unref(v[k]);
    }
    mcp__free(srv->alloc, (void *)v);
    mcp_status st2 = mcp__sessions_resource_updated(srv, uri);
    return st != MCP_OK ? st : st2;
}

static bool follows_task(const mcp__sub *s, const void *arg)
{
    const mcp_str *id = arg;
    for (size_t i = 0; i < s->task_count; i++) {
        if (memcmp(s->tasks[i].id, id->ptr, 32) == 0) {
            return true;
        }
    }
    return false;
}

void mcp__subs_task_changed(mcp_server *srv, mcp_str task_id)
{
    if (task_id.len != 32 || mcp__atomic_load(&srv->task_subs) == 0) {
        return;
    }
    mcp__sub **v = NULL;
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
    mcp__free(srv->alloc, (void *)v);
}

void mcp_server_end_subscriptions(mcp_server *srv)
{
    if (srv == NULL) {
        return;
    }
    for (;;) {
        mcp__spin_lock(&srv->subs_lock);
        mcp__sub *s = srv->subs;
        if (s != NULL) {
            mcp__atomic_add(&s->refs, 1);
        }
        mcp__spin_unlock(&srv->subs_lock);
        if (s == NULL) {
            return;
        }
        sub_terminate(s, true); /* unlinks it, or another thread is about to */
        sub_unref(s);
    }
}

size_t mcp_server_subscription_count(mcp_server *srv)
{
    if (srv == NULL) {
        return 0;
    }
    mcp__spin_lock(&srv->subs_lock);
    size_t n = srv->sub_count;
    mcp__spin_unlock(&srv->subs_lock);
    return n;
}
