/* SPDX-License-Identifier: Apache-2.0 */
/* Client engine internals. */
#ifndef KAMAK_CLIENT_INTERNAL_H
#define KAMAK_CLIENT_INTERNAL_H

#include "deprecation.h"
#include "internal.h"
#include "kamak/client.h"
#include "xheader.h"

/* A tool seen in a `tools/list` result over HTTP, with its header parameters. */
typedef struct kamak__ctool {
    kamak_str name;
    kamak__hdr_param *params;
    size_t count;
    struct kamak__ctool *next;
} kamak__ctool;

/* One cached result. */
typedef struct kamak__centry {
    char *key; /* method '\n' params */
    size_t key_len;
    char *body; /* the result object */
    size_t body_len;
    char *auth; /* private scope: the authorization context; NULL for public */
    size_t auth_len;
    char *uri; /* resources/read: the URI, for notifications/resources/updated */
    size_t uri_len;
    uint64_t expires;
    struct kamak__centry *prev;
    struct kamak__centry *next;
} kamak__centry;

typedef enum kamak__rq_state {
    KAMAK__RQ_QUEUED,     /* waits for the era probe or the initialize handshake */
    KAMAK__RQ_SENT,       /* a round is on the wire */
    KAMAK__RQ_INPUT,      /* waiting for input responses */
    KAMAK__RQ_REFRESHING, /* tools/call after HeaderMismatch: waits for tools/list */
    KAMAK__RQ_TASK,       /* a task: waits for its next poll, or for a tasks/ request (sub) */
    KAMAK__RQ_DONE
} kamak__rq_state;

struct kamak_client_input {
    /*
     * Modern: the request that asked for it; NULL once the request ended
     * while the application still holds the handle (it is on c->orphans).
     * Legacy: the request whose stream carried it, or NULL.
     */
    kamak_client_request *rq;
    kamak_str key;
    kamak_str method;
    const kamak_json *params;
    bool answered;
    /* A request from a legacy-era server (heap-allocated, on c->server_inputs). */
    bool legacy;
    bool in_callback; /* inside the input callback: freed when it returns */
    bool cancelled;   /* the server cancelled it: the answer is dropped */
    bool held;        /* modern: the callback returned KAMAK_PENDING */
    kamak_client *c;
    kamak_json_doc *doc;  /* the server's request */
    const kamak_json *id; /* its JSON-RPC id, in doc */
    kamak_client_input *prev;
    kamak_client_input *next;
};

typedef enum kamak__era {
    KAMAK__ERA_UNKNOWN,      /* not probed yet (or the last attempt failed) */
    KAMAK__ERA_PROBING,      /* server/discover in flight */
    KAMAK__ERA_INITIALIZING, /* initialize in flight */
    KAMAK__ERA_MODERN,
    KAMAK__ERA_LEGACY
} kamak__era;

typedef enum kamak__rq_kind {
    KAMAK__RQ_USER,
    KAMAK__RQ_PROBE,      /* the engine's own server/discover probe */
    KAMAK__RQ_INIT,       /* the engine's initialize */
    KAMAK__RQ_REFRESH,    /* the engine's tools/list for a tools/call after HeaderMismatch */
    KAMAK__RQ_TASK_OP,    /* the engine's tasks/get, tasks/update or tasks/cancel */
    KAMAK__RQ_TASK_LISTEN /* the engine's subscriptions/listen for a task it follows */
} kamak__rq_kind;

struct kamak_client_request {
    kamak_client *c;
    kamak_client_request *prev; /* every request not yet freed */
    kamak_client_request *next;
    kamak_arena *arena; /* method, params and the current round's headers */
    kamak_str method;
    kamak_str params;           /* compact JSON object text */
    kamak_json_doc *params_doc; /* parsed params (tool arguments for headers) */
    kamak_json_doc *meta_doc;   /* o.meta, parsed; NULL: none. o.meta and o.trace live in arena */
    kamak_str name;             /* Mcp-Name source, or empty */
    kamak_client_request_options o;
    kamak__rq_kind kind;
    bool probe;             /* decides the era (the engine's probe or the application's discover) */
    bool legacy;            /* the round on the wire was sent in the legacy era */
    bool release;           /* queued and about to be sent or failed */
    unsigned reinits;       /* new sessions after a 404 */
    int64_t progress_token; /* 0: none */
    kamak__rq_state state;
    uint64_t exchange;
    int64_t id;
    unsigned rounds;
    unsigned version_retries;
    /* HeaderMismatch (-32020) on tools/call: refresh the tool list, then retry once. */
    bool header_retried;
    unsigned refresh_pages;
    /* The engine's request this one waits for: a tools/list page or a tasks/ request. */
    kamak_client_request *sub;
    kamak_client_request *owner; /* the sub-request or listen: the request it serves, or NULL */
    uint64_t deadline;           /* 0: none */
    /* Multi round-trip state. */
    char *input_responses; /* JSON object text, or NULL */
    size_t input_responses_len;
    char *request_state; /* NULL: absent */
    size_t request_state_len;
    kamak_json_doc *ir_doc;      /* the input_required result being answered */
    kamak_client_input **inputs; /* each allocated on its own */
    size_t input_count;
    size_t inputs_pending;
    kamak_json_builder *ib; /* collects the answers */
    kamak_json_mut *answers;
    bool asking;    /* inside the input callbacks */
    bool task_open; /* a task not known to be terminal: cancel it when giving up */
    kamak_str auth; /* cacheable: the authorization context the round was sent under */
    /* Tasks extension: the server turned the request into a task. */
    kamak_str task_id; /* in arena; empty: not a task */
    kamak_task_status task_status;
    uint32_t poll_ms;   /* the server's suggested polling interval */
    char *task_message; /* statusMessage, or NULL */
    size_t task_message_len;
    uint64_t poll_at;             /* the next tasks/get; 0: none scheduled */
    kamak_client_request *listen; /* the engine's subscriptions/listen for the task, or NULL */
    bool task_notified;           /* the server agreed to notify: polls are only a fallback */
    /* Outcome. */
    kamak_status status;
    kamak_json_doc *doc;
    const kamak_json *result;
    const kamak_json *error;
    int64_t error_code;
    int http_status;
    bool cached;
    bool cacheable;
    unsigned busy;  /* nesting of callbacks and waits: frees are deferred */
    bool free_late; /* freed while busy */
};

struct kamak_client {
    const kamak_allocator *alloc;
    kamak_arena *arena;     /* options that live as long as the client */
    kamak_client_options o; /* o.limits points at limits */
    kamak_json_limits limits;
    kamak_client_transport tr;
    bool http;
    kamak_str *versions;
    size_t version_count;
    kamak_str version;
    kamak_str caps;      /* clientCapabilities, JSON text */
    bool tasks_declared; /* caps declare the Tasks extension (o.tasks or extra_capabilities) */
    /* Eras. */
    kamak__era era;
    bool has_modern;
    bool refused;                    /* the server's answer to initialize had no usable version */
    kamak_str legacy_version;        /* the preferred legacy version; empty: none */
    kamak_client_request *handshake; /* the probe or initialize in flight */
    kamak_json_doc *server_doc;      /* capabilities, serverInfo and instructions */
    const kamak_json *server_caps;
    const kamak_json *server_info;
    kamak_str server_instructions;
    kamak_client_input *server_inputs; /* requests from the server not yet answered */
    kamak_client_input *orphans;       /* held input handles whose request ended */
    int64_t next_id;
    uint64_t next_exchange;
    int64_t next_token;
    kamak_client_request *live;
    /* Tools known from tools/list (HTTP). */
    kamak_arena *tools_arena;
    kamak__ctool *tools;
    /* Cache, most recent first. */
    kamak__centry *cache;
    size_t cache_count;
    char *auth;
    size_t auth_len;
    kamak__atomic deprecations; /* kamak_deprecation bits already reported */
    bool destroying;            /* sends nothing more, not even tasks/cancel */
    unsigned busy; /* public calls in progress that may run callbacks: destroy is deferred */
    bool closing;  /* destroyed by a callback: freed when the outermost call returns */
};

KAMAK__HIDDEN uint64_t kamak__client_now(const kamak_client *c);

/* Parses JSON the client wrote itself from a message that passed c->limits. */
KAMAK__HIDDEN kamak_status kamak__client_reparse(const kamak_client *c, kamak_str text,
                                                 kamak_json_doc **out);

/* Cache (cache.c). */
KAMAK__HIDDEN bool kamak__cache_method(kamak_str method);
KAMAK__HIDDEN const kamak__centry *kamak__cache_get(kamak_client *c, kamak_str key);
KAMAK__HIDDEN void kamak__cache_put(kamak_client *c, kamak_str key, kamak_str uri, kamak_str auth,
                                    const kamak_json *result);
/* Drops matching entries, and keeps the responses of requests in flight out of the cache. */
KAMAK__HIDDEN void kamak__cache_invalidate(kamak_client *c, kamak_str method, kamak_str uri);
KAMAK__HIDDEN void kamak__cache_dispose(kamak_client *c);

/* Tools (tools.c). */
KAMAK__HIDDEN kamak_status kamak__tools_filter(kamak_client *c, kamak_client_request *rq);
KAMAK__HIDDEN const kamak__ctool *kamak__tools_find(const kamak_client *c, kamak_str name);

KAMAK__HIDDEN void kamak__client_warn(const kamak_client *c, const char *what, kamak_str detail,
                                      const char *reason);

#endif /* KAMAK_CLIENT_INTERNAL_H */
