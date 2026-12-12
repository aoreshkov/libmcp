/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The Tasks extension (io.modelcontextprotocol/tasks): a tools/call answered
 * with a durable task handle, polled with tasks/get, given input with
 * tasks/update and cancelled with tasks/cancel. Tasks live in the server's
 * memory, in one list guarded by srv->tasks_lock.
 *
 * A task owns the call that created it until the call settles. While the
 * handler runs, the handler holds the call; while the task waits for input
 * the call is "parked" on the task, and whoever clears `parked` under the
 * lock takes over the call's reference (tasks/update to resume it,
 * tasks/cancel, expiry or shutdown to release it).
 *
 * Status and status message changes are pushed as notifications/tasks to the
 * subscriptions/listen streams that asked for the task (subs.c), after the
 * lock is released. Each change bumps the task's version, so a notification
 * rendered before a later one never overtakes it.
 */
#include "jsonrpc.h"
#include "server_internal.h"

typedef enum task_status {
    TS_WORKING = 0,
    TS_INPUT_REQUIRED,
    TS_COMPLETED,
    TS_FAILED,
    TS_CANCELLED
} task_status;

static const char *const status_names[] = {"working", "input_required", "completed", "failed",
                                           "cancelled"};

typedef struct task_input {
    kamak_str key;  /* the handler's key, read back with kamak_call_input_response() */
    kamak_str wire; /* the key the client sees: unique over the task's lifetime */
    bool answered;
} task_input;

struct kamak__task {
    kamak_server *srv;
    kamak__atomic refs; /* 1 while listed, +1 while a call belongs to it */
    /* Everything below that changes is guarded by srv->tasks_lock. */
    kamak__task *prev;
    kamak__task *next; /* the server list; after unlisting, a release chain */
    bool listed;
    bool parked;         /* the call waits for input; clearing it takes over the call */
    bool attaching;      /* listed, but the call is still a request (create_task) */
    bool cancel_pending; /* dropped while attaching: cancel the call once it is ours */
    task_status status;
    char id[33];
    char *principal;
    size_t principal_len;
    uint64_t created_ms;
    uint64_t updated_ms;
    uint64_t version; /* bumped on every change; orders notifications */
    char *message;    /* statusMessage; NULL: none */
    size_t message_len;
    char *payload; /* terminal: the result or error object; immutable once set */
    size_t payload_len;
    kamak_json_doc *inputs; /* input_required: the handler's inputRequests */
    task_input *pending;
    size_t pending_count;
    size_t pending_left;
    char *pending_keys; /* storage of pending[].key and pending[].wire */
    kamak__buf issued;  /* every wire key so far, each followed by a NUL; the call's thread only */
    kamak_call *call;   /* while unsettled */
};

static bool is_terminal(task_status s)
{
    return s == TS_COMPLETED || s == TS_FAILED || s == TS_CANCELLED;
}

/* Under the lock: records a change at @p now. */
static void touch_locked(kamak__task *t, uint64_t now)
{
    t->updated_ms = now > t->updated_ms ? now : t->updated_ms;
    t->version++;
}

/* Pushes the task's new state to the subscriptions that asked for it. */
static void notify(kamak_server *srv, const char *id)
{
    kamak__subs_task_changed(srv, (kamak_str){id, 32});
}

static void free_inputs(kamak__task *t)
{
    const kamak_allocator *alloc = t->srv->alloc;
    kamak_json_doc_free(t->inputs);
    kamak__free(alloc, t->pending);
    kamak__free(alloc, t->pending_keys);
    t->inputs = NULL;
    t->pending = NULL;
    t->pending_keys = NULL;
    t->pending_count = 0;
    t->pending_left = 0;
}

void kamak__task_unref(kamak__task *t)
{
    if (t == NULL || kamak__atomic_add(&t->refs, -1) != 0) {
        return;
    }
    const kamak_allocator *alloc = t->srv->alloc;
    free_inputs(t);
    kamak__buf_dispose(&t->issued);
    kamak__free(alloc, t->principal);
    kamak__free(alloc, t->message);
    kamak__free(alloc, t->payload);
    kamak__free(alloc, t);
}

/* ---- The list ------------------------------------------------------------- */

/* What to do once the lock is released: tasks taken off the list (each still
   holding the list's reference) and parked calls taken over. */
typedef struct release_list {
    kamak__task *tasks;
    kamak_call *calls; /* chained through call->chain (unused by stateless calls) */
} release_list;

static void release_all(release_list *r)
{
    while (r->calls != NULL) {
        kamak_call *c = r->calls;
        r->calls = c->chain;
        c->chain = NULL;
        kamak__call_release(c);
    }
    while (r->tasks != NULL) {
        kamak__task *t = r->tasks;
        r->tasks = t->next;
        t->next = NULL;
        kamak__task_unref(t);
    }
}

/* Under the lock: ends the task's hold on its call. A parked call joins r; a
   running one is told it was cancelled and settles on its own. */
static void drop_call_locked(kamak__task *t, release_list *r)
{
    if (t->call == NULL) {
        return;
    }
    if (t->parked) {
        t->parked = false;
        t->call->chain = r->calls;
        r->calls = t->call;
        t->call = NULL;
        free_inputs(t);
    } else if (t->attaching) {
        /* Still a request: cancelling it now would also suppress its answer. */
        t->cancel_pending = true;
    } else {
        kamak__atomic_store(&t->call->cancelled, 1);
    }
}

static void unlist_locked(kamak_server *srv, kamak__task *t, release_list *r)
{
    if (t->prev != NULL) {
        t->prev->next = t->next;
    } else {
        srv->tasks = t->next;
    }
    if (t->next != NULL) {
        t->next->prev = t->prev;
    }
    t->prev = NULL;
    t->listed = false;
    srv->task_count--;
    drop_call_locked(t, r);
    t->next = r->tasks;
    r->tasks = t;
}

/* Under the lock: forgets the tasks whose time to live has passed. */
static void sweep_locked(kamak_server *srv, uint64_t now, release_list *r)
{
    int64_t ttl = srv->task_opts.ttl_ms;
    if (ttl < 0) {
        return;
    }
    kamak__task *t = srv->tasks;
    while (t != NULL) {
        kamak__task *next = t->next;
        if (now >= t->created_ms && now - t->created_ms >= (uint64_t)ttl) {
            unlist_locked(srv, t, r);
        }
        t = next;
    }
}

static bool belongs_to(const kamak__task *t, kamak_str principal)
{
    return t->principal_len == principal.len &&
           (principal.len == 0 || memcmp(t->principal, principal.ptr, principal.len) == 0);
}

/*
 * Under the lock: true if @p principal may have one more task. At a limit, its
 * oldest cancelled task gives way; not one whose handler still runs, or calls
 * that are slow to notice a cancellation could pile up without bound.
 */
static bool make_room_locked(kamak_server *srv, kamak_str principal, release_list *r)
{
    size_t max_own = srv->task_opts.max_tasks_per_principal;
    size_t own = 0;
    kamak__task *spare = NULL;
    for (kamak__task *t = srv->tasks; t != NULL; t = t->next) {
        if (belongs_to(t, principal)) {
            own++;
            if (t->status == TS_CANCELLED && t->call == NULL) {
                spare = t; /* the list is newest first: the last one found is the oldest */
            }
        }
    }
    if (srv->task_count < srv->task_opts.max_tasks && (max_own == 0 || own < max_own)) {
        return true;
    }
    if (spare == NULL) {
        return false;
    }
    unlist_locked(srv, spare, r);
    return true;
}

static kamak__task *find_locked(kamak_server *srv, kamak_str id, kamak_str principal)
{
    if (id.len != 32) {
        return NULL;
    }
    for (kamak__task *t = srv->tasks; t != NULL; t = t->next) {
        if (memcmp(t->id, id.ptr, 32) == 0) {
            /* Another principal's task does not exist for this caller. */
            return belongs_to(t, principal) ? t : NULL;
        }
    }
    return NULL;
}

/* ---- Rendering ------------------------------------------------------------ */

static char *put_digits(char *p, uint64_t v, int width)
{
    for (int i = width - 1; i >= 0; i--) {
        p[i] = (char)('0' + (int)(v % 10));
        v /= 10;
    }
    return p + width;
}

/* ISO 8601 in UTC with milliseconds: "2026-07-28T12:34:56.789Z" (24 characters). */
static void format_time(uint64_t ms, char out[25])
{
    uint64_t secs = ms / 1000;
    uint64_t days = secs / 86400;
    uint64_t rem = secs % 86400;
    /* Days since 1970-01-01 to a civil date (H. Hinnant's algorithm), all unsigned. */
    uint64_t z = days + 719468;
    uint64_t era = z / 146097;
    uint64_t doe = z - era * 146097;
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint64_t mp = (5 * doy + 2) / 153;
    uint64_t d = doy - (153 * mp + 2) / 5 + 1;
    uint64_t m = mp < 10 ? mp + 3 : mp - 9;
    uint64_t y = yoe + era * 400 + (m <= 2 ? 1 : 0);
    if (y > 9999) {
        y = 9999;
    }
    char *p = out;
    p = put_digits(p, y, 4);
    *p++ = '-';
    p = put_digits(p, m, 2);
    *p++ = '-';
    p = put_digits(p, d, 2);
    *p++ = 'T';
    p = put_digits(p, rem / 3600, 2);
    *p++ = ':';
    p = put_digits(p, rem / 60 % 60, 2);
    *p++ = ':';
    p = put_digits(p, rem % 60, 2);
    *p++ = '.';
    p = put_digits(p, ms % 1000, 3);
    *p++ = 'Z';
    *p = '\0';
}

static kamak_status put_time(kamak_json_builder *b, kamak_json_mut *obj, const char *key,
                             uint64_t ms)
{
    char text[25];
    format_time(ms, text);
    return kamak_json_mut_obj_put(b, obj, kamak_str_from_cstr(key),
                                  kamak_json_mut_string(b, (kamak_str){text, 24}));
}

/* The fields of `Task`: id, status, message, timestamps, ttlMs, pollIntervalMs. */
static kamak_status put_task_fields(kamak_server *srv, kamak_json_builder *b, kamak_json_mut *obj,
                                    const kamak__task *t)
{
    KAMAK__TRY(kamak_json_mut_obj_put(b, obj, KAMAK_STR("taskId"),
                                      kamak_json_mut_string(b, (kamak_str){t->id, 32})));
    KAMAK__TRY(kamak_json_mut_obj_put(
        b, obj, KAMAK_STR("status"),
        kamak_json_mut_string(b, kamak_str_from_cstr(status_names[t->status]))));
    if (t->message != NULL) {
        KAMAK__TRY(kamak_json_mut_obj_put(
            b, obj, KAMAK_STR("statusMessage"),
            kamak_json_mut_string(b, (kamak_str){t->message, t->message_len})));
    }
    KAMAK__TRY(put_time(b, obj, "createdAt", t->created_ms));
    KAMAK__TRY(put_time(b, obj, "lastUpdatedAt", t->updated_ms));
    int64_t ttl = srv->task_opts.ttl_ms;
    KAMAK__TRY(
        kamak_json_mut_obj_put(b, obj, KAMAK_STR("ttlMs"),
                               ttl < 0 ? kamak_json_mut_null(b) : kamak_json_mut_int64(b, ttl)));
    return kamak_json_mut_obj_put(b, obj, KAMAK_STR("pollIntervalMs"),
                                  kamak_json_mut_int64(b, srv->task_opts.poll_interval_ms));
}

/* Under the lock: the outstanding input requests, under their wire keys. */
static kamak_status put_inputs_locked(kamak_json_builder *b, kamak_json_mut *obj,
                                      const kamak__task *t)
{
    kamak_json_mut *reqs = kamak_json_mut_object(b);
    const kamak_json *root = kamak_json_doc_root(t->inputs);
    for (size_t i = 0; i < t->pending_count; i++) {
        if (!t->pending[i].answered) {
            KAMAK__TRY(kamak_json_mut_obj_put(
                b, reqs, t->pending[i].wire,
                kamak_json_mut_copy(b, kamak_json_obj_get(root, t->pending[i].key))));
        }
    }
    return kamak_json_mut_obj_put(b, obj, KAMAK_STR("inputRequests"), reqs);
}

static const char internal_error_json[] = "{\"code\":-32603,\"message\":\"Internal error\"}";

/*
 * Under the lock: a DetailedTask, as tasks/get returns it, but for the result
 * or error of a terminal task. For that *held takes a reference, and
 * render_payload() adds it once the lock is released.
 */
static kamak_status render_locked(kamak_server *srv, kamak_json_builder *b, kamak_json_mut *obj,
                                  kamak__task *t, kamak__task **held)
{
    *held = NULL;
    kamak_status st = put_task_fields(srv, b, obj, t);
    if (st == KAMAK_OK && t->status == TS_INPUT_REQUIRED) {
        st = put_inputs_locked(b, obj, t);
    }
    if (t->status == TS_COMPLETED || t->status == TS_FAILED) {
        kamak__atomic_add(&t->refs, 1); /* the payload no longer changes */
        *held = t;
    }
    return st;
}

/* Adds the result or error of a task held by render_locked() and drops it. */
static kamak_status render_payload(kamak_json_builder *b, kamak_json_mut *obj, kamak__task *held,
                                   kamak_status st)
{
    if (held == NULL) {
        return st;
    }
    const char *field = held->status == TS_COMPLETED ? "result" : "error";
    kamak_json_mut *v = held->payload != NULL
                            ? kamak_json_mut_parse(b, (kamak_str){held->payload, held->payload_len})
                            : kamak_json_mut_parse(b, (kamak_str){internal_error_json,
                                                                  sizeof internal_error_json - 1});
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, obj, kamak_str_from_cstr(field), v);
    }
    kamak__task_unref(held);
    return st;
}

/* Under the lock: the listed task with this id, whoever it belongs to, unless expired. */
static kamak__task *find_live_locked(kamak_server *srv, kamak_str id, uint64_t now)
{
    if (id.len != 32) {
        return NULL;
    }
    int64_t ttl = srv->task_opts.ttl_ms;
    for (kamak__task *t = srv->tasks; t != NULL; t = t->next) {
        if (memcmp(t->id, id.ptr, 32) == 0) {
            bool expired = ttl >= 0 && now >= t->created_ms && now - t->created_ms >= (uint64_t)ttl;
            return expired ? NULL : t;
        }
    }
    return NULL;
}

bool kamak__task_owned(kamak_server *srv, kamak_str id, kamak_str principal)
{
    uint64_t now = kamak__server_now(srv);
    kamak__spin_lock(&srv->tasks_lock);
    kamak__task *t = find_live_locked(srv, id, now);
    bool owned = t != NULL && find_locked(srv, id, principal) == t;
    kamak__spin_unlock(&srv->tasks_lock);
    return owned;
}

kamak_status kamak__task_render(kamak_server *srv, kamak_str id, kamak_json_builder *b,
                                kamak_json_mut **out, uint64_t *version)
{
    kamak_json_mut *obj = kamak_json_mut_object(b);
    uint64_t now = kamak__server_now(srv);
    kamak__task *held = NULL;
    kamak_status st = KAMAK_ERR_NOT_FOUND;
    kamak__spin_lock(&srv->tasks_lock);
    kamak__task *t = find_live_locked(srv, id, now);
    if (t != NULL) {
        st = render_locked(srv, b, obj, t, &held);
        *version = t->version;
    }
    kamak__spin_unlock(&srv->tasks_lock);
    st = render_payload(b, obj, held, st);
    if (st == KAMAK_OK) {
        st = kamak_json_builder_status(b);
    }
    *out = st == KAMAK_OK ? obj : NULL;
    return st;
}

/* ---- Handler API ---------------------------------------------------------- */

bool kamak_call_tasks_available(const kamak_call *call)
{
    return call != NULL && call->kind == KAMAK_CALL_TOOL && !call->legacy &&
           call->srv->tasks_enabled && call->entry != NULL &&
           call->entry->task_support != KAMAK_TASK_FORBIDDEN &&
           (call->caps_bits & KAMAK_CLIENT_CAP_TASKS) != 0 && call->task == NULL;
}

static kamak_status null_send(void *ctx, kamak_str message, unsigned flags)
{
    (void)ctx;
    (void)message;
    (void)flags;
    return KAMAK_OK;
}

static kamak_status random_id(kamak_server *srv, char out[33])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t raw[16];
    KAMAK__TRY(kamak__server_random(srv, raw, sizeof raw));
    for (size_t i = 0; i < sizeof raw; i++) {
        out[2 * i] = hex[raw[i] >> 4];
        out[2 * i + 1] = hex[raw[i] & 15];
    }
    out[32] = '\0';
    return KAMAK_OK;
}

/* The CreateTaskResult response, serialized. */
static kamak_status create_response(kamak_call *call, const kamak__task *t, char **text,
                                    size_t *len)
{
    kamak_server *srv = call->srv;
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(srv->alloc, &b));
    kamak_json_mut *res = kamak_json_mut_object(b);
    kamak_status st =
        kamak_json_mut_obj_put(b, res, KAMAK_STR("resultType"),
                               kamak_json_mut_string(b, KAMAK_STR(KAMAK_RESULT_TYPE_TASK)));
    if (st == KAMAK_OK) {
        st = put_task_fields(srv, b, res, t);
    }
    if (st == KAMAK_OK) {
        kamak_json_mut *meta = kamak__result_meta(srv, b, NULL);
        if (meta != NULL) {
            st = kamak_json_mut_obj_put(b, res, KAMAK_STR("_meta"), meta);
        }
    }
    if (st == KAMAK_OK) {
        st = kamak_json_builder_status(b);
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_write(b, kamak__rpc_result(b, call->id, res), srv->alloc, text, len);
    }
    kamak_json_builder_free(b);
    return st;
}

kamak_status kamak_call_create_task(kamak_call *call)
{
    if (call == NULL || call->task != NULL || kamak__atomic_load(&call->finished) != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!kamak_call_tasks_available(call)) {
        return KAMAK_ERR_UNSUPPORTED;
    }
    if (kamak__atomic_load(&call->cancelled) != 0) {
        return KAMAK_ERR_CANCELLED;
    }
    kamak_server *srv = call->srv;
    const kamak_allocator *alloc = srv->alloc;
    kamak__task *t = kamak__calloc(alloc, 1, sizeof *t);
    if (t == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->srv = srv;
    kamak__atomic_store(&t->refs, 1);
    kamak__buf_init(&t->issued, alloc, 0);
    t->status = TS_WORKING;
    t->created_ms = t->updated_ms = kamak__server_now(srv);
    t->version = 1;
    kamak_status st = random_id(srv, t->id);
    if (st == KAMAK_OK && call->principal.len != 0) {
        t->principal = kamak__malloc(alloc, call->principal.len);
        if (t->principal == NULL) {
            st = KAMAK_ERR_NO_MEMORY;
        } else {
            memcpy(t->principal, call->principal.ptr, call->principal.len);
            t->principal_len = call->principal.len;
        }
    }
    char *text = NULL;
    size_t len = 0;
    if (st == KAMAK_OK) {
        st = create_response(call, t, &text, &len); /* before listing: nothing to undo */
    }
    if (st != KAMAK_OK) {
        kamak__task_unref(t);
        return st;
    }

    /* Listed before the response goes out: a tasks/get that follows it finds the task. */
    release_list r = {NULL, NULL};
    kamak__spin_lock(&srv->tasks_lock);
    sweep_locked(srv, t->created_ms, &r);
    if (!make_room_locked(srv, call->principal, &r)) {
        st = KAMAK_ERR_LIMIT_EXCEEDED;
    } else {
        kamak__atomic_add(&t->refs, 1); /* the call's */
        t->listed = true;
        t->attaching = true;
        t->call = call;
        t->next = srv->tasks;
        if (srv->tasks != NULL) {
            srv->tasks->prev = t;
        }
        srv->tasks = t;
        srv->task_count++;
    }
    kamak__spin_unlock(&srv->tasks_lock);
    release_all(&r);
    if (st != KAMAK_OK) {
        kamak_free(alloc, text);
        kamak__task_unref(t);
        return st;
    }
    bool detached = kamak__conn_detach(call);
    kamak__spin_lock(&srv->tasks_lock);
    t->attaching = false;
    if (detached && t->cancel_pending) {
        /* Cancelled or forgotten as a task meanwhile: it is answered as one
           below, and the handler sees the cancellation. */
        kamak__atomic_store(&call->cancelled, 1);
    }
    kamak__spin_unlock(&srv->tasks_lock);
    if (!detached) {
        /* Cancelled as a request first: it stays one. */
        kamak__spin_lock(&srv->tasks_lock);
        t->call = NULL;
        if (t->listed) {
            unlist_locked(srv, t, &r);
        }
        kamak__spin_unlock(&srv->tasks_lock);
        release_all(&r);
        kamak__task_unref(t); /* the call's */
        kamak_free(alloc, text);
        return KAMAK_ERR_CANCELLED;
    }
    call->task = t;
    /* The request is answered: progress and log notifications stop, and the
       sink is not used again. */
    kamak__atomic_store(&call->finished, 1);
    kamak_sink sink = call->sink;
    call->sink = (kamak_sink){null_send, NULL, NULL};
    (void)sink.send(sink.ctx, (kamak_str){text, len}, KAMAK_SINK_FINAL);
    kamak_free(alloc, text);
    if (sink.done != NULL) {
        sink.done(sink.ctx);
    }
    kamak__atomic_store(&call->answered, 1);
    return KAMAK_OK;
}

kamak_str kamak_call_task_id(const kamak_call *call)
{
    if (call == NULL || call->task == NULL) {
        return (kamak_str){NULL, 0};
    }
    return (kamak_str){call->task->id, 32};
}

kamak_status kamak_call_set_task_message(kamak_call *call, kamak_str message)
{
    if (call == NULL || call->task == NULL || (message.ptr == NULL && message.len != 0) ||
        !kamak_utf8_valid(message)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak__task *t = call->task;
    kamak_server *srv = call->srv;
    char *copy = NULL;
    if (message.len != 0) {
        copy = kamak__malloc(srv->alloc, message.len);
        if (copy == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        memcpy(copy, message.ptr, message.len);
    }
    uint64_t now = kamak__server_now(srv);
    kamak__spin_lock(&srv->tasks_lock);
    char *old = NULL;
    bool changed = false;
    if (!is_terminal(t->status)) {
        changed = !kamak_str_eq((kamak_str){t->message, t->message_len}, message);
        old = t->message;
        t->message = copy;
        t->message_len = message.len;
        touch_locked(t, now);
        copy = NULL;
    }
    kamak__spin_unlock(&srv->tasks_lock);
    kamak__free(srv->alloc, old);
    kamak__free(srv->alloc, copy);
    if (changed) {
        notify(srv, t->id); /* the only progress a task reports */
    }
    return KAMAK_OK;
}

/* ---- Settling ------------------------------------------------------------- */

static bool issued_has(const kamak__buf *issued, kamak_str key)
{
    size_t i = 0;
    while (i < issued->len) {
        const char *s = issued->data + i;
        size_t n = strlen(s);
        if (n == key.len && memcmp(s, key.ptr, n) == 0) {
            return true;
        }
        i += n + 1;
    }
    return false;
}

/* Appends a wire key for @p key to t->issued: the key itself the first time,
   then key-2, key-3, ... so a key never names two requests of one task. */
static kamak_status issue_key(kamak__task *t, kamak_str key, size_t *off, size_t *len)
{
    *off = t->issued.len;
    if (!issued_has(&t->issued, key)) {
        KAMAK__TRY(kamak__buf_append(&t->issued, key.ptr, key.len));
        *len = key.len;
        return kamak__buf_append_byte(&t->issued, '\0');
    }
    for (uint64_t n = 2;; n++) {
        char suffix[24];
        size_t sl = 0;
        suffix[sl++] = '-';
        char digits[21];
        size_t dl = 0;
        for (uint64_t v = n; v != 0; v /= 10) {
            digits[dl++] = (char)('0' + (int)(v % 10));
        }
        while (dl != 0) {
            suffix[sl++] = digits[--dl];
        }
        t->issued.len = *off;
        KAMAK__TRY(kamak__buf_append(&t->issued, key.ptr, key.len));
        KAMAK__TRY(kamak__buf_append(&t->issued, suffix, sl));
        kamak_str cand = {t->issued.data + *off, key.len + sl};
        t->issued.len = *off; /* not yet recorded: look it up among the earlier keys */
        if (!issued_has(&t->issued, cand)) {
            t->issued.len = *off + cand.len;
            *len = cand.len;
            return kamak__buf_append_byte(&t->issued, '\0');
        }
    }
}

/*
 * Parks the call on its task with the input requests of this round. KAMAK_OK:
 * the task (or whoever took the call since, or the release of a call whose
 * task ended meanwhile) owns the handler's reference. Otherwise nothing
 * changed and the caller still owns it.
 */
static kamak_status park(kamak_call *call)
{
    kamak__task *t = call->task;
    kamak_server *srv = call->srv;
    const kamak_allocator *alloc = srv->alloc;
    kamak_json_doc *doc = NULL;
    KAMAK__TRY(kamak__json_freeze(call->b, call->input_requests, alloc, &doc));
    const kamak_json *root = kamak_json_doc_root(doc);
    size_t n = kamak_json_size(root);
    size_t *offs = kamak__calloc(alloc, n != 0 ? n : 1, 2 * sizeof *offs);
    task_input *pending = kamak__calloc(alloc, n != 0 ? n : 1, sizeof *pending);
    kamak_status st = offs != NULL && pending != NULL && n != 0 ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    size_t issued_mark = t->issued.len;
    size_t keys_len = 0;
    kamak_json_iter it;
    kamak_str key;
    size_t i = 0;
    if (st == KAMAK_OK && kamak_json_obj_iter_init(root, &it)) {
        while (st == KAMAK_OK && i < n && kamak_json_obj_iter_next(&it, &key) != NULL) {
            st = issue_key(t, key, &offs[2 * i], &offs[2 * i + 1]);
            keys_len += key.len + offs[2 * i + 1];
            i++;
        }
    }
    char *keys = st == KAMAK_OK && i == n ? kamak__malloc(alloc, keys_len + 1) : NULL;
    if (st == KAMAK_OK && keys == NULL) {
        st = KAMAK_ERR_NO_MEMORY;
    }
    if (st == KAMAK_OK) {
        size_t at = 0;
        i = 0;
        (void)kamak_json_obj_iter_init(root, &it);
        while (i < n && kamak_json_obj_iter_next(&it, &key) != NULL) {
            memcpy(keys + at, key.ptr, key.len);
            pending[i].key = (kamak_str){keys + at, key.len};
            at += key.len;
            memcpy(keys + at, t->issued.data + offs[2 * i], offs[2 * i + 1]);
            pending[i].wire = (kamak_str){keys + at, offs[2 * i + 1]};
            at += offs[2 * i + 1];
            i++;
        }
    }
    kamak__free(alloc, offs);
    /* The responses of this round collect here (see kamak__call_next_round). */
    kamak_json_builder_free(call->resp_b);
    call->resp_b = NULL;
    call->resp_obj = NULL;
    if (st == KAMAK_OK) {
        st = kamak_json_builder_create(alloc, &call->resp_b);
    }
    if (st == KAMAK_OK) {
        call->resp_obj = kamak_json_mut_object(call->resp_b);
        st = kamak_json_builder_status(call->resp_b);
    }
    if (st != KAMAK_OK) {
        t->issued.len = issued_mark;
        kamak__free(alloc, keys);
        kamak__free(alloc, pending);
        kamak_json_doc_free(doc);
        return st;
    }
    uint64_t now = kamak__server_now(srv);
    bool ended = false;
    char id[33]; /* once parked, the task may go at any time */
    memcpy(id, t->id, sizeof id);
    kamak__spin_lock(&srv->tasks_lock);
    if (!t->listed || is_terminal(t->status) || kamak__atomic_load(&call->cancelled) != 0) {
        ended = true;
        t->call = NULL;
    } else {
        free_inputs(t);
        t->inputs = doc;
        t->pending = pending;
        t->pending_keys = keys;
        t->pending_count = n;
        t->pending_left = n;
        t->status = TS_INPUT_REQUIRED;
        touch_locked(t, now);
        t->parked = true;
        doc = NULL;
        pending = NULL;
        keys = NULL;
    }
    kamak__spin_unlock(&srv->tasks_lock);
    kamak__free(alloc, keys);
    kamak__free(alloc, pending);
    kamak_json_doc_free(doc);
    if (ended) {
        kamak__call_release(call); /* cancelled or forgotten meanwhile */
    } else {
        notify(srv, id);
    }
    return KAMAK_OK;
}

/* The text of a failed call's error, for statusMessage. */
static kamak_str failure_text(const kamak_call *call)
{
    if (call->has_error) {
        return (kamak_str){call->err_msg.data, call->err_msg.len};
    }
    return call->missing_caps != NULL ? KAMAK_STR("Missing required client capability")
                                      : KAMAK_STR("Internal error");
}

void kamak__task_settle(kamak_call *call, kamak_status st)
{
    kamak__task *t = call->task;
    kamak_server *srv = call->srv;
    const kamak_allocator *alloc = srv->alloc;
    for (;;) {
        if (st != KAMAK_INPUT_REQUIRED || call->has_error || call->missing_caps != NULL ||
            kamak__atomic_load(&call->cancelled) != 0) {
            break;
        }
        if (call->round + 1 > srv->opts.max_input_rounds) {
            st = kamak_call_fail(call, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Too many input rounds"),
                                 NULL);
            continue;
        }
        if (call->input_request_count == 0) {
            if (!call->has_new_state) {
                st = KAMAK_ERR_INTERNAL; /* nothing to ask and nothing to keep: misuse */
                break;
            }
            /* Only state: run the next round at once. */
            if (kamak__call_next_round(call, false) != KAMAK_OK) {
                st = kamak_call_fail(call, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"),
                                     NULL);
                continue;
            }
            st = call->entry->fn(call, call->entry->user);
            if (st == KAMAK_PENDING) {
                return;
            }
            continue;
        }
        if (park(call) == KAMAK_OK) {
            return;
        }
        st = kamak_call_fail(call, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
    }

    char *payload = NULL;
    size_t payload_len = 0;
    bool failed = true;
    char *message = NULL;
    kamak_str note = {NULL, 0};
    if (kamak__atomic_load(&call->cancelled) == 0) {
        if (kamak__call_outcome(call, st, &payload, &payload_len, &failed) != KAMAK_OK) {
            kamak_free(alloc, payload);
            payload = NULL;
            failed = true;
            note = KAMAK_STR("Internal error");
        } else if (failed) {
            note = failure_text(call);
        }
        if (payload == NULL) {
            payload = kamak__malloc(alloc, sizeof internal_error_json - 1);
            if (payload != NULL) {
                memcpy(payload, internal_error_json, sizeof internal_error_json - 1);
                payload_len = sizeof internal_error_json - 1;
            }
        }
        if (note.len != 0) {
            message = kamak__malloc(alloc, note.len);
            if (message != NULL) {
                memcpy(message, note.ptr, note.len);
            }
        }
    }
    uint64_t now = kamak__server_now(srv);
    bool settled = false;
    kamak__spin_lock(&srv->tasks_lock);
    if (t->listed && !is_terminal(t->status) && kamak__atomic_load(&call->cancelled) == 0) {
        settled = true;
        t->status = failed ? TS_FAILED : TS_COMPLETED;
        t->payload = payload;
        t->payload_len = payload_len;
        payload = NULL;
        if (message != NULL && t->message == NULL) {
            /* A failure SHOULD say what went wrong (statusMessage). */
            t->message = message;
            t->message_len = note.len;
            message = NULL;
        }
        touch_locked(t, now);
    }
    t->call = NULL;
    kamak__spin_unlock(&srv->tasks_lock);
    kamak_free(alloc, payload);
    kamak__free(alloc, message);
    if (settled) {
        notify(srv, t->id); /* the call still holds the task */
    }
    kamak__call_release(call);
}

void kamak__task_resume(kamak_call *call)
{
    kamak_status st;
    if (call->has_error || kamak__atomic_load(&call->cancelled) != 0) {
        st = KAMAK_ERR_PROTOCOL;
    } else if (kamak__call_next_round(call, true) != KAMAK_OK) {
        st = kamak_call_fail(call, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"), NULL);
    } else {
        st = call->entry->fn(call, call->entry->user);
        if (st == KAMAK_PENDING) {
            return;
        }
    }
    kamak__task_settle(call, st);
}

/* ---- Requests ------------------------------------------------------------- */

/* Under the lock: records the responses to outstanding input requests; keys
   that are not outstanding are ignored. Returns the call to resume when the
   last one is answered. */
static kamak_call *update_locked(kamak__task *t, const kamak_json *responses, uint64_t now)
{
    if (t->status != TS_INPUT_REQUIRED || !t->parked) {
        return NULL;
    }
    kamak_call *c = t->call;
    kamak_json_iter it;
    kamak_str key;
    const kamak_json *v;
    if (kamak_json_obj_iter_init(responses, &it)) {
        while ((v = kamak_json_obj_iter_next(&it, &key)) != NULL) {
            for (size_t i = 0; i < t->pending_count; i++) {
                task_input *p = &t->pending[i];
                if (p->answered || !kamak_str_eq(p->wire, key)) {
                    continue;
                }
                p->answered = true;
                t->pending_left--;
                if (kamak_json_mut_obj_put(c->resp_b, c->resp_obj, p->key,
                                           kamak_json_mut_copy(c->resp_b, v)) != KAMAK_OK) {
                    /* The task fails when it resumes. */
                    (void)kamak_call_fail(c, KAMAK_RPC_INTERNAL_ERROR, KAMAK_STR("Internal error"),
                                          NULL);
                }
                break;
            }
        }
    }
    touch_locked(t, now);
    if (t->pending_left != 0) {
        return NULL;
    }
    t->parked = false;
    t->status = TS_WORKING;
    free_inputs(t);
    return c; /* the task's hold on the call passes to the resumer */
}

void kamak__tasks_request(kamak_server *srv, kamak__method method, const kamak_json *params,
                          kamak_str principal, kamak_json_builder *b, kamak__task_reply *out)
{
    out->result = NULL;
    out->code = KAMAK_RPC_INVALID_PARAMS;
    out->message = "Invalid params";
    out->resume = NULL;
    kamak_str id;
    if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("taskId")), &id) != KAMAK_OK) {
        out->message = "Invalid params: taskId must be a string";
        return;
    }
    const kamak_json *responses = NULL;
    if (method == KAMAK__M_TASKS_UPDATE) {
        responses = kamak_json_obj_get(params, KAMAK_STR("inputResponses"));
        if (kamak_json_type_of(responses) != KAMAK_JSON_OBJECT) {
            out->message = "Invalid params: inputResponses must be an object";
            return;
        }
    }
    kamak_json_mut *res = kamak_json_mut_object(b);
    uint64_t now = kamak__server_now(srv);
    release_list r = {NULL, NULL};
    kamak__task *held = NULL; /* a terminal task whose payload is read after unlocking */
    bool found = false;
    bool changed = false; /* the status changed: notify */
    char id_copy[33];
    kamak_status st = KAMAK_OK;
    kamak__spin_lock(&srv->tasks_lock);
    sweep_locked(srv, now, &r);
    kamak__task *t = find_locked(srv, id, principal);
    if (t != NULL) {
        found = true;
        switch (method) {
        case KAMAK__M_TASKS_GET:
            st = render_locked(srv, b, res, t, &held);
            break;
        case KAMAK__M_TASKS_UPDATE:
            out->resume = update_locked(t, responses, now);
            changed = out->resume != NULL; /* working again */
            break;
        default: /* KAMAK__M_TASKS_CANCEL */
            if (!is_terminal(t->status)) {
                t->status = TS_CANCELLED;
                touch_locked(t, now);
                drop_call_locked(t, &r);
                changed = true;
            }
            break;
        }
        memcpy(id_copy, t->id, sizeof id_copy);
    }
    kamak__spin_unlock(&srv->tasks_lock);
    release_all(&r);
    if (!found) {
        out->message = "Failed to retrieve task: Task not found";
        return;
    }
    if (changed) {
        notify(srv, id_copy);
    }
    st = render_payload(b, res, held, st);
    if (st == KAMAK_OK) {
        st = kamak_json_builder_status(b);
    }
    if (st != KAMAK_OK) {
        /* An update already taken still resumes the task (out->resume). */
        out->code = KAMAK_RPC_INTERNAL_ERROR;
        out->message = "Internal error";
        return;
    }
    out->result = res;
}

/* ---- Server-wide ---------------------------------------------------------- */

void kamak_server_cancel_tasks(kamak_server *srv)
{
    if (srv == NULL) {
        return;
    }
    uint64_t now = kamak__server_now(srv);
    /* One task at a time, each notified with the lock released. */
    for (;;) {
        release_list r = {NULL, NULL};
        char id[33];
        bool found = false;
        kamak__spin_lock(&srv->tasks_lock);
        for (kamak__task *t = srv->tasks; t != NULL; t = t->next) {
            if (!is_terminal(t->status)) {
                t->status = TS_CANCELLED;
                touch_locked(t, now);
                drop_call_locked(t, &r);
                memcpy(id, t->id, sizeof id);
                found = true;
                break;
            }
        }
        kamak__spin_unlock(&srv->tasks_lock);
        release_all(&r);
        if (!found) {
            return;
        }
        notify(srv, id);
    }
}

size_t kamak_server_task_count(kamak_server *srv)
{
    if (srv == NULL) {
        return 0;
    }
    release_list r = {NULL, NULL};
    kamak__spin_lock(&srv->tasks_lock);
    sweep_locked(srv, kamak__server_now(srv), &r);
    size_t n = srv->task_count;
    kamak__spin_unlock(&srv->tasks_lock);
    release_all(&r);
    return n;
}

void kamak__tasks_destroy(kamak_server *srv)
{
    release_list r = {NULL, NULL};
    kamak__spin_lock(&srv->tasks_lock);
    while (srv->tasks != NULL) {
        unlist_locked(srv, srv->tasks, &r);
    }
    kamak__spin_unlock(&srv->tasks_lock);
    release_all(&r);
}
