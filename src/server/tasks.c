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
    mcp_str key;  /* the handler's key, read back with mcp_call_input_response() */
    mcp_str wire; /* the key the client sees: unique over the task's lifetime */
    bool answered;
} task_input;

struct mcp__task {
    mcp_server *srv;
    mcp__atomic refs; /* 1 while listed, +1 while a call belongs to it */
    /* Everything below that changes is guarded by srv->tasks_lock. */
    mcp__task *prev;
    mcp__task *next; /* the server list; after unlisting, a release chain */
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
    mcp_json_doc *inputs; /* input_required: the handler's inputRequests */
    task_input *pending;
    size_t pending_count;
    size_t pending_left;
    char *pending_keys; /* storage of pending[].key and pending[].wire */
    mcp__buf issued;    /* every wire key so far, each followed by a NUL; the call's thread only */
    mcp_call *call;     /* while unsettled */
};

static bool is_terminal(task_status s)
{
    return s == TS_COMPLETED || s == TS_FAILED || s == TS_CANCELLED;
}

/* Under the lock: records a change at @p now. */
static void touch_locked(mcp__task *t, uint64_t now)
{
    t->updated_ms = now > t->updated_ms ? now : t->updated_ms;
    t->version++;
}

/* Pushes the task's new state to the subscriptions that asked for it. */
static void notify(mcp_server *srv, const char *id)
{
    mcp__subs_task_changed(srv, (mcp_str){id, 32});
}

static void free_inputs(mcp__task *t)
{
    const mcp_allocator *alloc = t->srv->alloc;
    mcp_json_doc_free(t->inputs);
    mcp__free(alloc, t->pending);
    mcp__free(alloc, t->pending_keys);
    t->inputs = NULL;
    t->pending = NULL;
    t->pending_keys = NULL;
    t->pending_count = 0;
    t->pending_left = 0;
}

void mcp__task_unref(mcp__task *t)
{
    if (t == NULL || mcp__atomic_add(&t->refs, -1) != 0) {
        return;
    }
    const mcp_allocator *alloc = t->srv->alloc;
    free_inputs(t);
    mcp__buf_dispose(&t->issued);
    mcp__free(alloc, t->principal);
    mcp__free(alloc, t->message);
    mcp__free(alloc, t->payload);
    mcp__free(alloc, t);
}

/* ---- The list ------------------------------------------------------------- */

/* What to do once the lock is released: tasks taken off the list (each still
   holding the list's reference) and parked calls taken over. */
typedef struct release_list {
    mcp__task *tasks;
    mcp_call *calls; /* chained through call->chain (unused by stateless calls) */
} release_list;

static void release_all(release_list *r)
{
    while (r->calls != NULL) {
        mcp_call *c = r->calls;
        r->calls = c->chain;
        c->chain = NULL;
        mcp__call_release(c);
    }
    while (r->tasks != NULL) {
        mcp__task *t = r->tasks;
        r->tasks = t->next;
        t->next = NULL;
        mcp__task_unref(t);
    }
}

/* Under the lock: ends the task's hold on its call. A parked call joins r; a
   running one is told it was cancelled and settles on its own. */
static void drop_call_locked(mcp__task *t, release_list *r)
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
        mcp__atomic_store(&t->call->cancelled, 1);
    }
}

static void unlist_locked(mcp_server *srv, mcp__task *t, release_list *r)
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
static void sweep_locked(mcp_server *srv, uint64_t now, release_list *r)
{
    int64_t ttl = srv->task_opts.ttl_ms;
    if (ttl < 0) {
        return;
    }
    mcp__task *t = srv->tasks;
    while (t != NULL) {
        mcp__task *next = t->next;
        if (now >= t->created_ms && now - t->created_ms >= (uint64_t)ttl) {
            unlist_locked(srv, t, r);
        }
        t = next;
    }
}

static bool belongs_to(const mcp__task *t, mcp_str principal)
{
    return t->principal_len == principal.len &&
           (principal.len == 0 || memcmp(t->principal, principal.ptr, principal.len) == 0);
}

/*
 * Under the lock: true if @p principal may have one more task. At a limit, its
 * oldest cancelled task gives way; not one whose handler still runs, or calls
 * that are slow to notice a cancellation could pile up without bound.
 */
static bool make_room_locked(mcp_server *srv, mcp_str principal, release_list *r)
{
    size_t max_own = srv->task_opts.max_tasks_per_principal;
    size_t own = 0;
    mcp__task *spare = NULL;
    for (mcp__task *t = srv->tasks; t != NULL; t = t->next) {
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

static mcp__task *find_locked(mcp_server *srv, mcp_str id, mcp_str principal)
{
    if (id.len != 32) {
        return NULL;
    }
    for (mcp__task *t = srv->tasks; t != NULL; t = t->next) {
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

static mcp_status put_time(mcp_json_builder *b, mcp_json_mut *obj, const char *key, uint64_t ms)
{
    char text[25];
    format_time(ms, text);
    return mcp_json_mut_obj_put(b, obj, mcp_str_from_cstr(key),
                                mcp_json_mut_string(b, (mcp_str){text, 24}));
}

/* The fields of `Task`: id, status, message, timestamps, ttlMs, pollIntervalMs. */
static mcp_status put_task_fields(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *obj,
                                  const mcp__task *t)
{
    MCP__TRY(mcp_json_mut_obj_put(b, obj, MCP_STR("taskId"),
                                  mcp_json_mut_string(b, (mcp_str){t->id, 32})));
    MCP__TRY(
        mcp_json_mut_obj_put(b, obj, MCP_STR("status"),
                             mcp_json_mut_string(b, mcp_str_from_cstr(status_names[t->status]))));
    if (t->message != NULL) {
        MCP__TRY(
            mcp_json_mut_obj_put(b, obj, MCP_STR("statusMessage"),
                                 mcp_json_mut_string(b, (mcp_str){t->message, t->message_len})));
    }
    MCP__TRY(put_time(b, obj, "createdAt", t->created_ms));
    MCP__TRY(put_time(b, obj, "lastUpdatedAt", t->updated_ms));
    int64_t ttl = srv->task_opts.ttl_ms;
    MCP__TRY(mcp_json_mut_obj_put(b, obj, MCP_STR("ttlMs"),
                                  ttl < 0 ? mcp_json_mut_null(b) : mcp_json_mut_int64(b, ttl)));
    return mcp_json_mut_obj_put(b, obj, MCP_STR("pollIntervalMs"),
                                mcp_json_mut_int64(b, srv->task_opts.poll_interval_ms));
}

/* Under the lock: the outstanding input requests, under their wire keys. */
static mcp_status put_inputs_locked(mcp_json_builder *b, mcp_json_mut *obj, const mcp__task *t)
{
    mcp_json_mut *reqs = mcp_json_mut_object(b);
    const mcp_json *root = mcp_json_doc_root(t->inputs);
    for (size_t i = 0; i < t->pending_count; i++) {
        if (!t->pending[i].answered) {
            MCP__TRY(mcp_json_mut_obj_put(
                b, reqs, t->pending[i].wire,
                mcp_json_mut_copy(b, mcp_json_obj_get(root, t->pending[i].key))));
        }
    }
    return mcp_json_mut_obj_put(b, obj, MCP_STR("inputRequests"), reqs);
}

static const char internal_error_json[] = "{\"code\":-32603,\"message\":\"Internal error\"}";

/*
 * Under the lock: a DetailedTask, as tasks/get returns it, but for the result
 * or error of a terminal task. For that *held takes a reference, and
 * render_payload() adds it once the lock is released.
 */
static mcp_status render_locked(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *obj,
                                mcp__task *t, mcp__task **held)
{
    *held = NULL;
    mcp_status st = put_task_fields(srv, b, obj, t);
    if (st == MCP_OK && t->status == TS_INPUT_REQUIRED) {
        st = put_inputs_locked(b, obj, t);
    }
    if (t->status == TS_COMPLETED || t->status == TS_FAILED) {
        mcp__atomic_add(&t->refs, 1); /* the payload no longer changes */
        *held = t;
    }
    return st;
}

/* Adds the result or error of a task held by render_locked() and drops it. */
static mcp_status render_payload(mcp_json_builder *b, mcp_json_mut *obj, mcp__task *held,
                                 mcp_status st)
{
    if (held == NULL) {
        return st;
    }
    const char *field = held->status == TS_COMPLETED ? "result" : "error";
    mcp_json_mut *v =
        held->payload != NULL
            ? mcp_json_mut_parse(b, (mcp_str){held->payload, held->payload_len})
            : mcp_json_mut_parse(b, (mcp_str){internal_error_json, sizeof internal_error_json - 1});
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, obj, mcp_str_from_cstr(field), v);
    }
    mcp__task_unref(held);
    return st;
}

/* Under the lock: the listed task with this id, whoever it belongs to, unless expired. */
static mcp__task *find_live_locked(mcp_server *srv, mcp_str id, uint64_t now)
{
    if (id.len != 32) {
        return NULL;
    }
    int64_t ttl = srv->task_opts.ttl_ms;
    for (mcp__task *t = srv->tasks; t != NULL; t = t->next) {
        if (memcmp(t->id, id.ptr, 32) == 0) {
            bool expired = ttl >= 0 && now >= t->created_ms && now - t->created_ms >= (uint64_t)ttl;
            return expired ? NULL : t;
        }
    }
    return NULL;
}

bool mcp__task_owned(mcp_server *srv, mcp_str id, mcp_str principal)
{
    uint64_t now = mcp__server_now(srv);
    mcp__spin_lock(&srv->tasks_lock);
    mcp__task *t = find_live_locked(srv, id, now);
    bool owned = t != NULL && find_locked(srv, id, principal) == t;
    mcp__spin_unlock(&srv->tasks_lock);
    return owned;
}

mcp_status mcp__task_render(mcp_server *srv, mcp_str id, mcp_json_builder *b, mcp_json_mut **out,
                            uint64_t *version)
{
    mcp_json_mut *obj = mcp_json_mut_object(b);
    uint64_t now = mcp__server_now(srv);
    mcp__task *held = NULL;
    mcp_status st = MCP_ERR_NOT_FOUND;
    mcp__spin_lock(&srv->tasks_lock);
    mcp__task *t = find_live_locked(srv, id, now);
    if (t != NULL) {
        st = render_locked(srv, b, obj, t, &held);
        *version = t->version;
    }
    mcp__spin_unlock(&srv->tasks_lock);
    st = render_payload(b, obj, held, st);
    if (st == MCP_OK) {
        st = mcp_json_builder_status(b);
    }
    *out = st == MCP_OK ? obj : NULL;
    return st;
}

/* ---- Handler API ---------------------------------------------------------- */

bool mcp_call_tasks_available(const mcp_call *call)
{
    return call != NULL && call->kind == MCP_CALL_TOOL && !call->legacy &&
           call->srv->tasks_enabled && call->entry != NULL &&
           call->entry->task_support != MCP_TASK_FORBIDDEN &&
           (call->caps_bits & MCP_CLIENT_CAP_TASKS) != 0 && call->task == NULL;
}

static mcp_status null_send(void *ctx, mcp_str message, unsigned flags)
{
    (void)ctx;
    (void)message;
    (void)flags;
    return MCP_OK;
}

static mcp_status random_id(mcp_server *srv, char out[33])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t raw[16];
    MCP__TRY(mcp__server_random(srv, raw, sizeof raw));
    for (size_t i = 0; i < sizeof raw; i++) {
        out[2 * i] = hex[raw[i] >> 4];
        out[2 * i + 1] = hex[raw[i] & 15];
    }
    out[32] = '\0';
    return MCP_OK;
}

/* The CreateTaskResult response, serialized. */
static mcp_status create_response(mcp_call *call, const mcp__task *t, char **text, size_t *len)
{
    mcp_server *srv = call->srv;
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(srv->alloc, &b));
    mcp_json_mut *res = mcp_json_mut_object(b);
    mcp_status st = mcp_json_mut_obj_put(b, res, MCP_STR("resultType"),
                                         mcp_json_mut_string(b, MCP_STR(MCP_RESULT_TYPE_TASK)));
    if (st == MCP_OK) {
        st = put_task_fields(srv, b, res, t);
    }
    if (st == MCP_OK) {
        mcp_json_mut *meta = mcp__result_meta(srv, b, NULL);
        if (meta != NULL) {
            st = mcp_json_mut_obj_put(b, res, MCP_STR("_meta"), meta);
        }
    }
    if (st == MCP_OK) {
        st = mcp_json_builder_status(b);
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_write(b, mcp__rpc_result(b, call->id, res), srv->alloc, text, len);
    }
    mcp_json_builder_free(b);
    return st;
}

mcp_status mcp_call_create_task(mcp_call *call)
{
    if (call == NULL || call->task != NULL || mcp__atomic_load(&call->finished) != 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    if (!mcp_call_tasks_available(call)) {
        return MCP_ERR_UNSUPPORTED;
    }
    if (mcp__atomic_load(&call->cancelled) != 0) {
        return MCP_ERR_CANCELLED;
    }
    mcp_server *srv = call->srv;
    const mcp_allocator *alloc = srv->alloc;
    mcp__task *t = mcp__calloc(alloc, 1, sizeof *t);
    if (t == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    t->srv = srv;
    mcp__atomic_store(&t->refs, 1);
    mcp__buf_init(&t->issued, alloc, 0);
    t->status = TS_WORKING;
    t->created_ms = t->updated_ms = mcp__server_now(srv);
    t->version = 1;
    mcp_status st = random_id(srv, t->id);
    if (st == MCP_OK && call->principal.len != 0) {
        t->principal = mcp__malloc(alloc, call->principal.len);
        if (t->principal == NULL) {
            st = MCP_ERR_NO_MEMORY;
        } else {
            memcpy(t->principal, call->principal.ptr, call->principal.len);
            t->principal_len = call->principal.len;
        }
    }
    char *text = NULL;
    size_t len = 0;
    if (st == MCP_OK) {
        st = create_response(call, t, &text, &len); /* before listing: nothing to undo */
    }
    if (st != MCP_OK) {
        mcp__task_unref(t);
        return st;
    }

    /* Listed before the response goes out: a tasks/get that follows it finds the task. */
    release_list r = {NULL, NULL};
    mcp__spin_lock(&srv->tasks_lock);
    sweep_locked(srv, t->created_ms, &r);
    if (!make_room_locked(srv, call->principal, &r)) {
        st = MCP_ERR_LIMIT_EXCEEDED;
    } else {
        mcp__atomic_add(&t->refs, 1); /* the call's */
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
    mcp__spin_unlock(&srv->tasks_lock);
    release_all(&r);
    if (st != MCP_OK) {
        mcp_free(alloc, text);
        mcp__task_unref(t);
        return st;
    }
    bool detached = mcp__conn_detach(call);
    mcp__spin_lock(&srv->tasks_lock);
    t->attaching = false;
    if (detached && t->cancel_pending) {
        /* Cancelled or forgotten as a task meanwhile: it is answered as one
           below, and the handler sees the cancellation. */
        mcp__atomic_store(&call->cancelled, 1);
    }
    mcp__spin_unlock(&srv->tasks_lock);
    if (!detached) {
        /* Cancelled as a request first: it stays one. */
        mcp__spin_lock(&srv->tasks_lock);
        t->call = NULL;
        if (t->listed) {
            unlist_locked(srv, t, &r);
        }
        mcp__spin_unlock(&srv->tasks_lock);
        release_all(&r);
        mcp__task_unref(t); /* the call's */
        mcp_free(alloc, text);
        return MCP_ERR_CANCELLED;
    }
    call->task = t;
    /* The request is answered: progress and log notifications stop, and the
       sink is not used again. */
    mcp__atomic_store(&call->finished, 1);
    mcp_sink sink = call->sink;
    call->sink = (mcp_sink){null_send, NULL, NULL};
    (void)sink.send(sink.ctx, (mcp_str){text, len}, MCP_SINK_FINAL);
    mcp_free(alloc, text);
    if (sink.done != NULL) {
        sink.done(sink.ctx);
    }
    mcp__atomic_store(&call->answered, 1);
    return MCP_OK;
}

mcp_str mcp_call_task_id(const mcp_call *call)
{
    if (call == NULL || call->task == NULL) {
        return (mcp_str){NULL, 0};
    }
    return (mcp_str){call->task->id, 32};
}

mcp_status mcp_call_set_task_message(mcp_call *call, mcp_str message)
{
    if (call == NULL || call->task == NULL || (message.ptr == NULL && message.len != 0) ||
        !mcp_utf8_valid(message)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp__task *t = call->task;
    mcp_server *srv = call->srv;
    char *copy = NULL;
    if (message.len != 0) {
        copy = mcp__malloc(srv->alloc, message.len);
        if (copy == NULL) {
            return MCP_ERR_NO_MEMORY;
        }
        memcpy(copy, message.ptr, message.len);
    }
    uint64_t now = mcp__server_now(srv);
    mcp__spin_lock(&srv->tasks_lock);
    char *old = NULL;
    bool changed = false;
    if (!is_terminal(t->status)) {
        changed = !mcp_str_eq((mcp_str){t->message, t->message_len}, message);
        old = t->message;
        t->message = copy;
        t->message_len = message.len;
        touch_locked(t, now);
        copy = NULL;
    }
    mcp__spin_unlock(&srv->tasks_lock);
    mcp__free(srv->alloc, old);
    mcp__free(srv->alloc, copy);
    if (changed) {
        notify(srv, t->id); /* the only progress a task reports */
    }
    return MCP_OK;
}

/* ---- Settling ------------------------------------------------------------- */

static bool issued_has(const mcp__buf *issued, mcp_str key)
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
static mcp_status issue_key(mcp__task *t, mcp_str key, size_t *off, size_t *len)
{
    *off = t->issued.len;
    if (!issued_has(&t->issued, key)) {
        MCP__TRY(mcp__buf_append(&t->issued, key.ptr, key.len));
        *len = key.len;
        return mcp__buf_append_byte(&t->issued, '\0');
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
        MCP__TRY(mcp__buf_append(&t->issued, key.ptr, key.len));
        MCP__TRY(mcp__buf_append(&t->issued, suffix, sl));
        mcp_str cand = {t->issued.data + *off, key.len + sl};
        t->issued.len = *off; /* not yet recorded: look it up among the earlier keys */
        if (!issued_has(&t->issued, cand)) {
            t->issued.len = *off + cand.len;
            *len = cand.len;
            return mcp__buf_append_byte(&t->issued, '\0');
        }
    }
}

/*
 * Parks the call on its task with the input requests of this round. MCP_OK:
 * the task (or whoever took the call since, or the release of a call whose
 * task ended meanwhile) owns the handler's reference. Otherwise nothing
 * changed and the caller still owns it.
 */
static mcp_status park(mcp_call *call)
{
    mcp__task *t = call->task;
    mcp_server *srv = call->srv;
    const mcp_allocator *alloc = srv->alloc;
    mcp_json_doc *doc = NULL;
    MCP__TRY(mcp__json_freeze(call->b, call->input_requests, alloc, &doc));
    const mcp_json *root = mcp_json_doc_root(doc);
    size_t n = mcp_json_size(root);
    size_t *offs = mcp__calloc(alloc, n != 0 ? n : 1, 2 * sizeof *offs);
    task_input *pending = mcp__calloc(alloc, n != 0 ? n : 1, sizeof *pending);
    mcp_status st = offs != NULL && pending != NULL && n != 0 ? MCP_OK : MCP_ERR_NO_MEMORY;
    size_t issued_mark = t->issued.len;
    size_t keys_len = 0;
    mcp_json_iter it;
    mcp_str key;
    size_t i = 0;
    if (st == MCP_OK && mcp_json_obj_iter_init(root, &it)) {
        while (st == MCP_OK && i < n && mcp_json_obj_iter_next(&it, &key) != NULL) {
            st = issue_key(t, key, &offs[2 * i], &offs[2 * i + 1]);
            keys_len += key.len + offs[2 * i + 1];
            i++;
        }
    }
    char *keys = st == MCP_OK && i == n ? mcp__malloc(alloc, keys_len + 1) : NULL;
    if (st == MCP_OK && keys == NULL) {
        st = MCP_ERR_NO_MEMORY;
    }
    if (st == MCP_OK) {
        size_t at = 0;
        i = 0;
        (void)mcp_json_obj_iter_init(root, &it);
        while (i < n && mcp_json_obj_iter_next(&it, &key) != NULL) {
            memcpy(keys + at, key.ptr, key.len);
            pending[i].key = (mcp_str){keys + at, key.len};
            at += key.len;
            memcpy(keys + at, t->issued.data + offs[2 * i], offs[2 * i + 1]);
            pending[i].wire = (mcp_str){keys + at, offs[2 * i + 1]};
            at += offs[2 * i + 1];
            i++;
        }
    }
    mcp__free(alloc, offs);
    /* The responses of this round collect here (see mcp__call_next_round). */
    mcp_json_builder_free(call->resp_b);
    call->resp_b = NULL;
    call->resp_obj = NULL;
    if (st == MCP_OK) {
        st = mcp_json_builder_create(alloc, &call->resp_b);
    }
    if (st == MCP_OK) {
        call->resp_obj = mcp_json_mut_object(call->resp_b);
        st = mcp_json_builder_status(call->resp_b);
    }
    if (st != MCP_OK) {
        t->issued.len = issued_mark;
        mcp__free(alloc, keys);
        mcp__free(alloc, pending);
        mcp_json_doc_free(doc);
        return st;
    }
    uint64_t now = mcp__server_now(srv);
    bool ended = false;
    char id[33]; /* once parked, the task may go at any time */
    memcpy(id, t->id, sizeof id);
    mcp__spin_lock(&srv->tasks_lock);
    if (!t->listed || is_terminal(t->status) || mcp__atomic_load(&call->cancelled) != 0) {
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
    mcp__spin_unlock(&srv->tasks_lock);
    mcp__free(alloc, keys);
    mcp__free(alloc, pending);
    mcp_json_doc_free(doc);
    if (ended) {
        mcp__call_release(call); /* cancelled or forgotten meanwhile */
    } else {
        notify(srv, id);
    }
    return MCP_OK;
}

/* The text of a failed call's error, for statusMessage. */
static mcp_str failure_text(const mcp_call *call)
{
    if (call->has_error) {
        return (mcp_str){call->err_msg.data, call->err_msg.len};
    }
    return call->missing_caps != NULL ? MCP_STR("Missing required client capability")
                                      : MCP_STR("Internal error");
}

void mcp__task_settle(mcp_call *call, mcp_status st)
{
    mcp__task *t = call->task;
    mcp_server *srv = call->srv;
    const mcp_allocator *alloc = srv->alloc;
    for (;;) {
        if (st != MCP_INPUT_REQUIRED || call->has_error || call->missing_caps != NULL ||
            mcp__atomic_load(&call->cancelled) != 0) {
            break;
        }
        if (call->round + 1 > srv->opts.max_input_rounds) {
            st =
                mcp_call_fail(call, MCP_RPC_INTERNAL_ERROR, MCP_STR("Too many input rounds"), NULL);
            continue;
        }
        if (call->input_request_count == 0) {
            if (!call->has_new_state) {
                st = MCP_ERR_INTERNAL; /* nothing to ask and nothing to keep: misuse */
                break;
            }
            /* Only state: run the next round at once. */
            if (mcp__call_next_round(call, false) != MCP_OK) {
                st = mcp_call_fail(call, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
                continue;
            }
            st = call->entry->fn(call, call->entry->user);
            if (st == MCP_PENDING) {
                return;
            }
            continue;
        }
        if (park(call) == MCP_OK) {
            return;
        }
        st = mcp_call_fail(call, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
    }

    char *payload = NULL;
    size_t payload_len = 0;
    bool failed = true;
    char *message = NULL;
    mcp_str note = {NULL, 0};
    if (mcp__atomic_load(&call->cancelled) == 0) {
        if (mcp__call_outcome(call, st, &payload, &payload_len, &failed) != MCP_OK) {
            mcp_free(alloc, payload);
            payload = NULL;
            failed = true;
            note = MCP_STR("Internal error");
        } else if (failed) {
            note = failure_text(call);
        }
        if (payload == NULL) {
            payload = mcp__malloc(alloc, sizeof internal_error_json - 1);
            if (payload != NULL) {
                memcpy(payload, internal_error_json, sizeof internal_error_json - 1);
                payload_len = sizeof internal_error_json - 1;
            }
        }
        if (note.len != 0) {
            message = mcp__malloc(alloc, note.len);
            if (message != NULL) {
                memcpy(message, note.ptr, note.len);
            }
        }
    }
    uint64_t now = mcp__server_now(srv);
    bool settled = false;
    mcp__spin_lock(&srv->tasks_lock);
    if (t->listed && !is_terminal(t->status) && mcp__atomic_load(&call->cancelled) == 0) {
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
    mcp__spin_unlock(&srv->tasks_lock);
    mcp_free(alloc, payload);
    mcp__free(alloc, message);
    if (settled) {
        notify(srv, t->id); /* the call still holds the task */
    }
    mcp__call_release(call);
}

void mcp__task_resume(mcp_call *call)
{
    mcp_status st;
    if (call->has_error || mcp__atomic_load(&call->cancelled) != 0) {
        st = MCP_ERR_PROTOCOL;
    } else if (mcp__call_next_round(call, true) != MCP_OK) {
        st = mcp_call_fail(call, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
    } else {
        st = call->entry->fn(call, call->entry->user);
        if (st == MCP_PENDING) {
            return;
        }
    }
    mcp__task_settle(call, st);
}

/* ---- Requests ------------------------------------------------------------- */

/* Under the lock: records the responses to outstanding input requests; keys
   that are not outstanding are ignored. Returns the call to resume when the
   last one is answered. */
static mcp_call *update_locked(mcp__task *t, const mcp_json *responses, uint64_t now)
{
    if (t->status != TS_INPUT_REQUIRED || !t->parked) {
        return NULL;
    }
    mcp_call *c = t->call;
    mcp_json_iter it;
    mcp_str key;
    const mcp_json *v;
    if (mcp_json_obj_iter_init(responses, &it)) {
        while ((v = mcp_json_obj_iter_next(&it, &key)) != NULL) {
            for (size_t i = 0; i < t->pending_count; i++) {
                task_input *p = &t->pending[i];
                if (p->answered || !mcp_str_eq(p->wire, key)) {
                    continue;
                }
                p->answered = true;
                t->pending_left--;
                if (mcp_json_mut_obj_put(c->resp_b, c->resp_obj, p->key,
                                         mcp_json_mut_copy(c->resp_b, v)) != MCP_OK) {
                    /* The task fails when it resumes. */
                    (void)mcp_call_fail(c, MCP_RPC_INTERNAL_ERROR, MCP_STR("Internal error"), NULL);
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

void mcp__tasks_request(mcp_server *srv, mcp__method method, const mcp_json *params,
                        mcp_str principal, mcp_json_builder *b, mcp__task_reply *out)
{
    out->result = NULL;
    out->code = MCP_RPC_INVALID_PARAMS;
    out->message = "Invalid params";
    out->resume = NULL;
    mcp_str id;
    if (mcp_json_get_string(mcp_json_obj_get(params, MCP_STR("taskId")), &id) != MCP_OK) {
        out->message = "Invalid params: taskId must be a string";
        return;
    }
    const mcp_json *responses = NULL;
    if (method == MCP__M_TASKS_UPDATE) {
        responses = mcp_json_obj_get(params, MCP_STR("inputResponses"));
        if (mcp_json_type_of(responses) != MCP_JSON_OBJECT) {
            out->message = "Invalid params: inputResponses must be an object";
            return;
        }
    }
    mcp_json_mut *res = mcp_json_mut_object(b);
    uint64_t now = mcp__server_now(srv);
    release_list r = {NULL, NULL};
    mcp__task *held = NULL; /* a terminal task whose payload is read after unlocking */
    bool found = false;
    bool changed = false; /* the status changed: notify */
    char id_copy[33];
    mcp_status st = MCP_OK;
    mcp__spin_lock(&srv->tasks_lock);
    sweep_locked(srv, now, &r);
    mcp__task *t = find_locked(srv, id, principal);
    if (t != NULL) {
        found = true;
        switch (method) {
        case MCP__M_TASKS_GET:
            st = render_locked(srv, b, res, t, &held);
            break;
        case MCP__M_TASKS_UPDATE:
            out->resume = update_locked(t, responses, now);
            changed = out->resume != NULL; /* working again */
            break;
        default: /* MCP__M_TASKS_CANCEL */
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
    mcp__spin_unlock(&srv->tasks_lock);
    release_all(&r);
    if (!found) {
        out->message = "Failed to retrieve task: Task not found";
        return;
    }
    if (changed) {
        notify(srv, id_copy);
    }
    st = render_payload(b, res, held, st);
    if (st == MCP_OK) {
        st = mcp_json_builder_status(b);
    }
    if (st != MCP_OK) {
        /* An update already taken still resumes the task (out->resume). */
        out->code = MCP_RPC_INTERNAL_ERROR;
        out->message = "Internal error";
        return;
    }
    out->result = res;
}

/* ---- Server-wide ---------------------------------------------------------- */

void mcp_server_cancel_tasks(mcp_server *srv)
{
    if (srv == NULL) {
        return;
    }
    uint64_t now = mcp__server_now(srv);
    /* One task at a time, each notified with the lock released. */
    for (;;) {
        release_list r = {NULL, NULL};
        char id[33];
        bool found = false;
        mcp__spin_lock(&srv->tasks_lock);
        for (mcp__task *t = srv->tasks; t != NULL; t = t->next) {
            if (!is_terminal(t->status)) {
                t->status = TS_CANCELLED;
                touch_locked(t, now);
                drop_call_locked(t, &r);
                memcpy(id, t->id, sizeof id);
                found = true;
                break;
            }
        }
        mcp__spin_unlock(&srv->tasks_lock);
        release_all(&r);
        if (!found) {
            return;
        }
        notify(srv, id);
    }
}

size_t mcp_server_task_count(mcp_server *srv)
{
    if (srv == NULL) {
        return 0;
    }
    release_list r = {NULL, NULL};
    mcp__spin_lock(&srv->tasks_lock);
    sweep_locked(srv, mcp__server_now(srv), &r);
    size_t n = srv->task_count;
    mcp__spin_unlock(&srv->tasks_lock);
    release_all(&r);
    return n;
}

void mcp__tasks_destroy(mcp_server *srv)
{
    release_list r = {NULL, NULL};
    mcp__spin_lock(&srv->tasks_lock);
    while (srv->tasks != NULL) {
        unlist_locked(srv, srv->tasks, &r);
    }
    mcp__spin_unlock(&srv->tasks_lock);
    release_all(&r);
}
