# Tasks

Some tool calls take minutes or hours: a build, a report, a batch import. A
request that stays open that long ties up a connection and is lost when the
connection drops. The **Tasks extension** (`io.modelcontextprotocol/tasks`)
turns such a call into a task: the server answers at once with a task id,
works on, and the client polls the task until it has a result.

| Status | Meaning |
|---|---|
| `working` | The handler is still at work. |
| `input_required` | The handler asked for input; the client answers with `tasks/update`. |
| `completed` | Done; the task holds the tool's result (which may be a tool error). |
| `failed` | Done; the task holds a JSON-RPC error. |
| `cancelled` | The client cancelled it with `tasks/cancel`. |

Tasks are an extension: both sides must declare it, and a server must still
answer clients that did not.

## On the server

Enable the extension when creating the server, and allow tasks for the
tools that may run long:

```c
static kamak_status build_handler(kamak_call *call, void *user);

static kamak_status create_task_server(kamak_server **out)
{
    kamak_task_options to = KAMAK_TASK_OPTIONS_INIT;
    to.ttl_ms = 3600000;             /* a task can be fetched for an hour after creation */
    to.poll_interval_ms = 2000;      /* suggested to clients */
    to.max_tasks = 1024;             /* tasks kept at once, finished or not */
    to.max_tasks_per_principal = 16; /* so that no user takes them all */
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("ci");
    o.info.version = KAMAK_STR("1.0.0");
    o.tasks = &to; /* copied */
    kamak_status st = kamak_server_create(&o, out);

    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("build");
    t.description = KAMAK_STR("Builds the project; takes several minutes");
    t.task_support = KAMAK_TASK_OPTIONAL; /* or KAMAK_TASK_REQUIRED: only as a task */
    t.fn = build_handler;
    if (st == KAMAK_OK) {
        st = kamak_server_add_tool(*out, &t);
    }
    return st;
}
```

The handler checks whether this call may become a task, makes it one, and
hands it to a worker. When the client did not declare the extension, it
does the work the ordinary way:

```c
/* The application's own work queue (not part of libkamak). */
void app_queue_push(void (*job)(void *arg), void *arg);

/* The work itself; returns what the handler would return. */
static kamak_status build(kamak_call *call)
{
    static const char *const stages[] = {"fetching", "compiling", "testing"};
    for (size_t i = 0; i < 3; i++) {
        if (kamak_call_is_cancelled(call)) {
            return KAMAK_OK; /* tasks/cancel, or the task expired: the result is dropped */
        }
        if (kamak_call_task_id(call).len != 0) {
            kamak_status st = kamak_call_set_task_message(call, kamak_str_from_cstr(stages[i]));
            if (st != KAMAK_OK) {
                return st;
            }
        }
        /* ... the stage's work ... */
    }
    return kamak_call_add_text(call, KAMAK_STR("build succeeded"));
}

static void build_job(void *arg)
{
    kamak_call *call = arg;
    kamak_call_complete(call, build(call)); /* settles the task: completed, or failed */
}

static kamak_status build_handler(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_tasks_available(call)) {
        kamak_status st = kamak_call_create_task(call); /* the client gets the task id now */
        if (st == KAMAK_OK) {
            app_queue_push(build_job, call);
            return KAMAK_PENDING; /* the worker completes the call */
        }
        if (st != KAMAK_ERR_LIMIT_EXCEEDED) {
            return st;
        }
        /* Too many tasks: run it as an ordinary request. */
    }
    return build(call);
}
```

`kamak_call_create_task()` sends the `CreateTaskResult`; from then on the call
runs as the task, and what it ends with settles the task:

- `KAMAK_OK`: `completed`, with the result built through the call. A tool
  error (`kamak_call_set_tool_error()`) is a completed task too.
- `KAMAK_INPUT_REQUIRED`: `input_required`, with the input requests. The
  client answers them with `tasks/update`, and the handler runs again with
  the answers and its state, as in any
  [multi round-trip request](input-requests.md).
- An error: `failed`, with the error the request would have been answered
  with.

`kamak_call_create_task()` may also be called later, from the worker, while the
handler's `KAMAK_PENDING` call is open: a handler can start the work and become
a task only if it turns out to be slow.

Progress and log notifications of a task are not sent; the status message
(`kamak_call_set_task_message()`, returned by `tasks/get`) is how a task
reports how far it got. Each task belongs to the principal that created it:
other callers cannot see, update or cancel it.

### Notifications

A client that subscribes to a task's id (`taskIds` in its
[subscription](subscriptions.md)) gets `notifications/tasks` with the task's
state whenever its status or status message changes, and needs to poll much
less. The engine sends these by itself.

### Shutting down

Tasks live in the server's memory. On shutdown, `kamak_server_cancel_tasks()`
cancels the unfinished ones: workers see `kamak_call_is_cancelled()`. Wait for
every worker to complete its call before `kamak_server_destroy()`. A task with
a TTL is forgotten when the TTL passes, finished or not.

### Several instances

`tasks/get`, `tasks/update` and `tasks/cancel` must reach the instance that
holds the task. Over HTTP these requests carry the task id in the `Mcp-Name`
header, so a load balancer can route on it; otherwise serve task-capable
tools from a single instance. See
[Deploying a libkamak HTTP server](../DEPLOYMENT.md#scaling-out).

## On the client

With `kamak_client_options.tasks`, the client declares the extension and
follows tasks by itself: a `tools/call` that the server turns into a task
completes like any other request, with the task's result, once the task is
done.

```c
static void on_task(kamak_client_request *rq, kamak_str task_id, kamak_task_status status,
                    kamak_str message, void *user)
{
    (void)rq;
    (void)user;
    printf("task %.*s: status %d %.*s\n", (int)task_id.len, task_id.ptr, (int)status,
           (int)message.len, message.ptr);
}

static kamak_status run_build(kamak_client_transport *tr)
{
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("ci-client");
    o.info.version = KAMAK_STR("1.0.0");
    o.tasks = true; /* declares the extension and follows tasks */
    kamak_client *c = NULL;
    kamak_status st = kamak_client_create(&o, tr, &c);

    kamak_client_request *rq = NULL;
    if (st == KAMAK_OK) {
        kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
        ro.on_task = on_task;        /* status changes, for a progress display */
        ro.timeout_ms = 2 * 3600000; /* covers the whole task */
        st = kamak_client_call_tool(c, KAMAK_STR("build"), KAMAK_STR(""), &ro, &rq);
    }
    if (st == KAMAK_OK) {
        st = kamak_client_wait(rq); /* polls tasks/get, and listens for notifications/tasks */
    }
    kamak_client_request_free(rq); /* an unfinished task is cancelled with tasks/cancel */
    kamak_client_destroy(c);
    return st;
}
```

The client polls `tasks/get` at the interval the server suggests, and also
subscribes to the task's notifications; while the server sends them, the
polls slow down to one every 30 seconds as a fallback. Input requests of the
task go to the same callbacks as those of any request (`on_elicit`), and the
answers go back with `tasks/update`. Cancelling, freeing or timing out the
request sends `tasks/cancel`.

A request in flight when the client is destroyed leaves its task to expire
on the server: cancel requests first if the work should stop.

### Following a task by hand

`kamak_client_get_task()`, `kamak_client_update_task()` and
`kamak_client_cancel_task()` work on a task id directly, for an application
that keeps task ids across restarts. A client that declares the extension
through `extra_capabilities` instead of `tasks` gets the `CreateTaskResult`
itself as the result of its `tools/call`, and drives the task with these
functions.
