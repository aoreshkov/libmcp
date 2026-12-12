/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The Tasks extension (io.modelcontextprotocol/tasks), both sides in one
 * process: a server whose long-running tool answers with a task and finishes
 * it on a worker thread, and a client that follows the task to its result.
 *
 *   ./tasks
 *
 * The two are wired with the in-memory transport; over stdio or Streamable
 * HTTP the code is the same apart from the transport.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L /* nanosleep */
#endif

#include <stdio.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <process.h> /* _beginthreadex */
#  include <windows.h>
#else
#  include <pthread.h>
#  include <time.h>
#endif

#include "kamak/kamak.h"

static void sleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

/* ---- Server --------------------------------------------------------------- */

/*
 * The workers that may still use the server. A task's result reaches the
 * client before kamak_call_complete() returns on the worker, so main() waits for
 * this to drop to zero before it destroys the server.
 */
#if defined(_WIN32)
static SRWLOCK g_workers_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_workers_done = CONDITION_VARIABLE_INIT;
#else
static pthread_mutex_t g_workers_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_workers_done = PTHREAD_COND_INITIALIZER;
#endif
static int g_workers; /* guarded by g_workers_lock */

static void workers_add(int n)
{
#if defined(_WIN32)
    AcquireSRWLockExclusive(&g_workers_lock);
    g_workers += n;
    WakeAllConditionVariable(&g_workers_done);
    ReleaseSRWLockExclusive(&g_workers_lock);
#else
    pthread_mutex_lock(&g_workers_lock);
    g_workers += n;
    pthread_cond_broadcast(&g_workers_done);
    pthread_mutex_unlock(&g_workers_lock);
#endif
}

static void wait_for_workers(void)
{
#if defined(_WIN32)
    AcquireSRWLockExclusive(&g_workers_lock);
    while (g_workers != 0) {
        SleepConditionVariableSRW(&g_workers_done, &g_workers_lock, INFINITE, 0);
    }
    ReleaseSRWLockExclusive(&g_workers_lock);
#else
    pthread_mutex_lock(&g_workers_lock);
    while (g_workers != 0) {
        pthread_cond_wait(&g_workers_done, &g_workers_lock);
    }
    pthread_mutex_unlock(&g_workers_lock);
#endif
}

/* The work behind one task: runs on its own thread and completes the call. */
#if defined(_WIN32)
static unsigned __stdcall render_job(void *arg)
#else
static void *render_job(void *arg)
#endif
{
    kamak_call *call = arg;
    kamak_status st = KAMAK_OK;
    for (int step = 1; step <= 3 && st == KAMAK_OK; step++) {
        if (kamak_call_is_cancelled(call)) {
            break; /* tasks/cancel, or the task expired: the result is dropped */
        }
        char msg[32];
        snprintf(msg, sizeof msg, "rendering part %d of 3", step);
        st = kamak_call_set_task_message(call, kamak_str_from_cstr(msg)); /* seen by tasks/get */
        sleep_ms(150);
    }
    if (st == KAMAK_OK) {
        st = kamak_call_add_text(call, KAMAK_STR("render complete: 3 parts"));
    }
    kamak_call_complete(call, st); /* settles the task: completed, or failed on an error */
    workers_add(-1);               /* last: the server may be gone from here on */
    return 0;
}

static bool start_thread(kamak_call *call)
{
    workers_add(1);
#if defined(_WIN32)
    uintptr_t h = _beginthreadex(NULL, 0, render_job, call, 0, NULL);
    bool started = h != 0;
    if (started) {
        CloseHandle((HANDLE)h);
    }
#else
    pthread_t th;
    bool started = pthread_create(&th, NULL, render_job, call) == 0;
    if (started) {
        (void)pthread_detach(th);
    }
#endif
    if (!started) {
        workers_add(-1);
    }
    return started;
}

/*
 * A tool that may run as a task. When the client allows it, the handler
 * answers with a CreateTaskResult at once and hands the call to a worker;
 * otherwise it does the work before returning, like any tool.
 */
static kamak_status tool_render(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_tasks_available(call) && kamak_call_create_task(call) == KAMAK_OK) {
        kamak_str id = kamak_call_task_id(call);
        printf("server: created task %.*s\n", (int)id.len, id.ptr);
        if (!start_thread(call)) {
            return KAMAK_ERR_INTERNAL; /* the task fails with an internal error */
        }
        return KAMAK_PENDING; /* the worker completes the call */
    }
    sleep_ms(450);
    return kamak_call_add_text(call, KAMAK_STR("render complete: 3 parts (no task)"));
}

static kamak_server *make_server(void)
{
    kamak_task_options to = KAMAK_TASK_OPTIONS_INIT;
    to.ttl_ms = 60000;         /* a finished task stays retrievable this long */
    to.poll_interval_ms = 100; /* suggested to clients that poll */
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("tasks-example-server");
    o.info.version = KAMAK_STR("0.1.0");
    o.tasks = &to; /* enables the extension */
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return NULL;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("render");
    t.description = KAMAK_STR("Renders a scene; long-running, so it runs as a task");
    t.task_support = KAMAK_TASK_OPTIONAL;
    t.fn = tool_render;
    if (kamak_server_add_tool(srv, &t) != KAMAK_OK || kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

/* ---- Client --------------------------------------------------------------- */

static const char *status_name(kamak_task_status s)
{
    switch (s) {
    case KAMAK_TASK_WORKING:
        return "working";
    case KAMAK_TASK_INPUT_REQUIRED:
        return "input_required";
    case KAMAK_TASK_COMPLETED:
        return "completed";
    case KAMAK_TASK_FAILED:
        return "failed";
    case KAMAK_TASK_CANCELLED:
        return "cancelled";
    }
    return "?";
}

/* Called when the request becomes a task and whenever its status or message changes. */
static void on_task(kamak_client_request *request, kamak_str task_id, kamak_task_status status,
                    kamak_str message, void *user)
{
    (void)request;
    (void)user;
    printf("client: task %.*s is %s%s%.*s\n", (int)task_id.len, task_id.ptr, status_name(status),
           message.len != 0 ? ": " : "", (int)message.len, message.ptr);
}

int main(void)
{
    kamak_server *srv = make_server();
    if (srv == NULL) {
        fprintf(stderr, "tasks: cannot create the server\n");
        return 1;
    }
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    kamak_status st = kamak_memory_transport_create(srv, false, &tr);
    kamak_client *c = NULL;
    if (st == KAMAK_OK) {
        kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
        o.info.name = KAMAK_STR("tasks-example-client");
        o.info.version = KAMAK_STR("0.1.0");
        o.tasks = true; /* declares the extension and follows tasks to their end */
        st = kamak_client_create(&o, &tr, &c);
    }

    kamak_client_request *rq = NULL;
    if (st == KAMAK_OK) {
        kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
        ro.on_task = on_task;
        st = kamak_client_call_tool(c, KAMAK_STR("render"), KAMAK_STR(""), &ro, &rq);
    }
    if (st == KAMAK_OK) {
        /*
         * Waits for the task's result. Meanwhile the client polls tasks/get
         * and listens for notifications/tasks, so each status change wakes
         * it. A request's timeout, cancellation or free sends tasks/cancel.
         */
        st = kamak_client_wait(rq);
    }
    if (st == KAMAK_OK) {
        kamak_str text = KAMAK_STR("");
        const kamak_json *content = kamak_json_arr_get(
            kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("content")), 0);
        if (kamak_json_get_string(kamak_json_obj_get(content, KAMAK_STR("text")), &text) ==
            KAMAK_OK) {
            printf("client: result: %.*s\n", (int)text.len, text.ptr);
        }
    }
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    kamak_server_cancel_tasks(srv); /* a worker still rendering stops early */
    wait_for_workers();             /* every call must be complete before the server goes */
    kamak_server_destroy(srv);
    if (st != KAMAK_OK) {
        fprintf(stderr, "tasks: %s\n", kamak_status_str(st));
        return 1;
    }
    return 0;
}
