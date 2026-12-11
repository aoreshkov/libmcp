/* SPDX-License-Identifier: Apache-2.0 */
/* Client engine internals. */
#ifndef MCP_CLIENT_INTERNAL_H
#define MCP_CLIENT_INTERNAL_H

#include "deprecation.h"
#include "internal.h"
#include "mcp/client.h"
#include "xheader.h"

/* A tool seen in a `tools/list` result over HTTP, with its header parameters. */
typedef struct mcp__ctool {
    mcp_str name;
    mcp__hdr_param *params;
    size_t count;
    struct mcp__ctool *next;
} mcp__ctool;

/* One cached result. */
typedef struct mcp__centry {
    char *key; /* method '\n' params */
    size_t key_len;
    char *body; /* the result object */
    size_t body_len;
    char *auth; /* private scope: the authorization context; NULL for public */
    size_t auth_len;
    char *uri; /* resources/read: the URI, for notifications/resources/updated */
    size_t uri_len;
    uint64_t expires;
    struct mcp__centry *prev;
    struct mcp__centry *next;
} mcp__centry;

typedef enum mcp__rq_state {
    MCP__RQ_QUEUED,     /* waits for the era probe or the initialize handshake */
    MCP__RQ_SENT,       /* a round is on the wire */
    MCP__RQ_INPUT,      /* waiting for input responses */
    MCP__RQ_REFRESHING, /* tools/call after HeaderMismatch: waits for tools/list */
    MCP__RQ_TASK,       /* a task: waits for its next poll, or for a tasks/ request (sub) */
    MCP__RQ_DONE
} mcp__rq_state;

struct mcp_client_input {
    /*
     * Modern: the request that asked for it; NULL once the request ended
     * while the application still holds the handle (it is on c->orphans).
     * Legacy: the request whose stream carried it, or NULL.
     */
    mcp_client_request *rq;
    mcp_str key;
    mcp_str method;
    const mcp_json *params;
    bool answered;
    /* A request from a legacy-era server (heap-allocated, on c->server_inputs). */
    bool legacy;
    bool in_callback; /* inside the input callback: freed when it returns */
    bool cancelled;   /* the server cancelled it: the answer is dropped */
    bool held;        /* modern: the callback returned MCP_PENDING */
    mcp_client *c;
    mcp_json_doc *doc;  /* the server's request */
    const mcp_json *id; /* its JSON-RPC id, in doc */
    mcp_client_input *prev;
    mcp_client_input *next;
};

typedef enum mcp__era {
    MCP__ERA_UNKNOWN,      /* not probed yet (or the last attempt failed) */
    MCP__ERA_PROBING,      /* server/discover in flight */
    MCP__ERA_INITIALIZING, /* initialize in flight */
    MCP__ERA_MODERN,
    MCP__ERA_LEGACY
} mcp__era;

typedef enum mcp__rq_kind {
    MCP__RQ_USER,
    MCP__RQ_PROBE,      /* the engine's own server/discover probe */
    MCP__RQ_INIT,       /* the engine's initialize */
    MCP__RQ_REFRESH,    /* the engine's tools/list for a tools/call after HeaderMismatch */
    MCP__RQ_TASK_OP,    /* the engine's tasks/get, tasks/update or tasks/cancel */
    MCP__RQ_TASK_LISTEN /* the engine's subscriptions/listen for a task it follows */
} mcp__rq_kind;

struct mcp_client_request {
    mcp_client *c;
    mcp_client_request *prev; /* every request not yet freed */
    mcp_client_request *next;
    mcp_arena *arena; /* method, params and the current round's headers */
    mcp_str method;
    mcp_str params;           /* compact JSON object text */
    mcp_json_doc *params_doc; /* parsed params (tool arguments for headers) */
    mcp_json_doc *meta_doc;   /* o.meta, parsed; NULL: none. o.meta and o.trace live in arena */
    mcp_str name;             /* Mcp-Name source, or empty */
    mcp_client_request_options o;
    mcp__rq_kind kind;
    bool probe;             /* decides the era (the engine's probe or the application's discover) */
    bool legacy;            /* the round on the wire was sent in the legacy era */
    bool release;           /* queued and about to be sent or failed */
    unsigned reinits;       /* new sessions after a 404 */
    int64_t progress_token; /* 0: none */
    mcp__rq_state state;
    uint64_t exchange;
    int64_t id;
    unsigned rounds;
    unsigned version_retries;
    /* HeaderMismatch (-32020) on tools/call: refresh the tool list, then retry once. */
    bool header_retried;
    unsigned refresh_pages;
    /* The engine's request this one waits for: a tools/list page or a tasks/ request. */
    mcp_client_request *sub;
    mcp_client_request *owner; /* the sub-request or listen: the request it serves, or NULL */
    uint64_t deadline;         /* 0: none */
    /* Multi round-trip state. */
    char *input_responses; /* JSON object text, or NULL */
    size_t input_responses_len;
    char *request_state; /* NULL: absent */
    size_t request_state_len;
    mcp_json_doc *ir_doc;      /* the input_required result being answered */
    mcp_client_input **inputs; /* each allocated on its own */
    size_t input_count;
    size_t inputs_pending;
    mcp_json_builder *ib; /* collects the answers */
    mcp_json_mut *answers;
    bool asking;    /* inside the input callbacks */
    bool task_open; /* a task not known to be terminal: cancel it when giving up */
    mcp_str auth;   /* cacheable: the authorization context the round was sent under */
    /* Tasks extension: the server turned the request into a task. */
    mcp_str task_id; /* in arena; empty: not a task */
    mcp_task_status task_status;
    uint32_t poll_ms;   /* the server's suggested polling interval */
    char *task_message; /* statusMessage, or NULL */
    size_t task_message_len;
    uint64_t poll_at;           /* the next tasks/get; 0: none scheduled */
    mcp_client_request *listen; /* the engine's subscriptions/listen for the task, or NULL */
    bool task_notified;         /* the server agreed to notify: polls are only a fallback */
    /* Outcome. */
    mcp_status status;
    mcp_json_doc *doc;
    const mcp_json *result;
    const mcp_json *error;
    int64_t error_code;
    int http_status;
    bool cached;
    bool cacheable;
    unsigned busy;  /* nesting of callbacks and waits: frees are deferred */
    bool free_late; /* freed while busy */
};

struct mcp_client {
    const mcp_allocator *alloc;
    mcp_arena *arena;     /* options that live as long as the client */
    mcp_client_options o; /* o.limits points at limits */
    mcp_json_limits limits;
    mcp_client_transport tr;
    bool http;
    mcp_str *versions;
    size_t version_count;
    mcp_str version;
    mcp_str caps;        /* clientCapabilities, JSON text */
    bool tasks_declared; /* caps declare the Tasks extension (o.tasks or extra_capabilities) */
    /* Eras. */
    mcp__era era;
    bool has_modern;
    bool refused;                  /* the server's answer to initialize had no usable version */
    mcp_str legacy_version;        /* the preferred legacy version; empty: none */
    mcp_client_request *handshake; /* the probe or initialize in flight */
    mcp_json_doc *server_doc;      /* capabilities, serverInfo and instructions */
    const mcp_json *server_caps;
    const mcp_json *server_info;
    mcp_str server_instructions;
    mcp_client_input *server_inputs; /* requests from the server not yet answered */
    mcp_client_input *orphans;       /* held input handles whose request ended */
    int64_t next_id;
    uint64_t next_exchange;
    int64_t next_token;
    mcp_client_request *live;
    /* Tools known from tools/list (HTTP). */
    mcp_arena *tools_arena;
    mcp__ctool *tools;
    /* Cache, most recent first. */
    mcp__centry *cache;
    size_t cache_count;
    char *auth;
    size_t auth_len;
    mcp__atomic deprecations; /* mcp_deprecation bits already reported */
    bool destroying;          /* sends nothing more, not even tasks/cancel */
    unsigned busy; /* public calls in progress that may run callbacks: destroy is deferred */
    bool closing;  /* destroyed by a callback: freed when the outermost call returns */
};

MCP__HIDDEN uint64_t mcp__client_now(const mcp_client *c);

/* Parses JSON the client wrote itself from a message that passed c->limits. */
MCP__HIDDEN mcp_status mcp__client_reparse(const mcp_client *c, mcp_str text, mcp_json_doc **out);

/* Cache (cache.c). */
MCP__HIDDEN bool mcp__cache_method(mcp_str method);
MCP__HIDDEN const mcp__centry *mcp__cache_get(mcp_client *c, mcp_str key);
MCP__HIDDEN void mcp__cache_put(mcp_client *c, mcp_str key, mcp_str uri, mcp_str auth,
                                const mcp_json *result);
/* Drops matching entries, and keeps the responses of requests in flight out of the cache. */
MCP__HIDDEN void mcp__cache_invalidate(mcp_client *c, mcp_str method, mcp_str uri);
MCP__HIDDEN void mcp__cache_dispose(mcp_client *c);

/* Tools (tools.c). */
MCP__HIDDEN mcp_status mcp__tools_filter(mcp_client *c, mcp_client_request *rq);
MCP__HIDDEN const mcp__ctool *mcp__tools_find(const mcp_client *c, mcp_str name);

MCP__HIDDEN void mcp__client_warn(const mcp_client *c, const char *what, mcp_str detail,
                                  const char *reason);

#endif /* MCP_CLIENT_INTERNAL_H */
