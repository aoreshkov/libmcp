/* SPDX-License-Identifier: Apache-2.0 */
/* Server engine internals. Freestanding-clean: platform services come through
   the option callbacks or platform.h. */
#ifndef MCP_SERVER_INTERNAL_H
#define MCP_SERVER_INTERNAL_H

#include "atomic.h"
#include "buf.h"
#include "deprecation.h"
#include "internal.h"
#include "mcp/server.h"
#include "uritemplate.h"
#include "xheader.h"

#define MCP__MAX_COMPLETION_VALUES 100

typedef enum mcp__method {
    MCP__M_UNKNOWN = 0,
    MCP__M_DISCOVER,
    MCP__M_SUBSCRIPTIONS_LISTEN,
    MCP__M_TOOLS_LIST,
    MCP__M_TOOLS_CALL,
    MCP__M_RESOURCES_LIST,
    MCP__M_RESOURCES_READ,
    MCP__M_RESOURCES_TEMPLATES_LIST,
    MCP__M_PROMPTS_LIST,
    MCP__M_PROMPTS_GET,
    MCP__M_COMPLETE,
    MCP__M_INITIALIZE, /* starts a legacy session; a modern-only server answers -32601 */
    MCP__M_PING,       /* legacy sessions only, like the methods below */
    MCP__M_LOGGING_SET_LEVEL,
    MCP__M_RESOURCES_SUBSCRIBE,
    MCP__M_RESOURCES_UNSUBSCRIBE,
    MCP__M_TASKS_GET, /* Tasks extension, stateless revisions only */
    MCP__M_TASKS_UPDATE,
    MCP__M_TASKS_CANCEL
} mcp__method;

/* One registered tool, resource, template or prompt. Immutable once published;
   shared by the catalogs that contain it. */
typedef struct mcp__entry {
    mcp__atomic refs;
    mcp_arena *arena;   /* key, required argument names, header parameter paths */
    mcp_str key;        /* name, URI or URI template */
    mcp_json_doc *desc; /* the descriptor sent in list results */
    mcp_handler_fn fn;
    void *user;
    mcp_cache_hint cache;
    bool has_cache;
    bool has_output_schema;
    mcp__uritemplate *tmpl;
    mcp_str *required_args; /* prompts */
    size_t required_count;
    mcp__hdr_param *hdr_params; /* tools */
    size_t hdr_count;
    mcp_task_support task_support; /* tools */
} mcp__entry;

typedef struct mcp__registry {
    mcp__entry **items; /* registration order = list order */
    size_t count;
    size_t cap;
    const mcp__entry **sorted; /* by key; NULL until the catalog is published */
} mcp__registry;

/* A snapshot of everything a client can list. Readers hold a reference for the
   duration of a request; a change after start publishes a new catalog. */
typedef struct mcp__catalog {
    mcp__atomic refs;
    mcp__registry tools;
    mcp__registry resources;
    mcp__registry templates;
    mcp__registry prompts;
    mcp_json_doc *capabilities;        /* ServerCapabilities object */
    mcp_json_doc *legacy_capabilities; /* the same without `extensions`, for initialize */
} mcp__catalog;

typedef struct mcp__task mcp__task;

typedef struct mcp__sub mcp__sub;

/* A server-to-client request of a legacy call, awaiting the client's response. */
typedef struct mcp__pending_input {
    int64_t id;
    mcp_str key; /* view into the call's pending_keys buffer */
    bool answered;
} mcp__pending_input;

/*
 * A session of a session-based revision (2025-11-25 and earlier): created by
 * the transport, activated by `initialize`. Holds what that era negotiates
 * once per connection instead of per request.
 */
struct mcp_session {
    mcp_server *srv;
    mcp__atomic refs;   /* the owner until mcp_session_destroy, +1 per call and per user */
    mcp__spinlock lock; /* guards everything below except the immutable negotiated fields */
    bool active;        /* initialize succeeded; immutable afterwards */
    bool closed;
    bool ready; /* notifications/initialized received */
    /* negotiated at initialize, immutable once active */
    char version[16];
    size_t version_len;
    char id[33];            /* random, 32 hex digits */
    mcp_json_doc *init_doc; /* {capabilities, clientInfo} as sent */
    const mcp_json *caps;
    const mcp_json *client_info;
    unsigned caps_bits;
    unsigned server_caps;  /* MCP__SCAP_* advertised in the initialize result */
    mcp__atomic log_level; /* logging/setLevel threshold */
    mcp__atomic next_request_id;
    /* Unsolicited messages go to notify[notify_at] (send NULL when unset). Senders are
       counted in its notify_users, under the lock, and send after releasing it; so whoever
       replaces the sink takes the other slot and waits for this one's senders. */
    mcp_sink notify[2];
    mcp__atomic notify_users[2];
    unsigned notify_at;
    mcp_call *calls;   /* in flight, for notifications/cancelled */
    mcp_call *waiting; /* legacy calls awaiting client responses (wnext chain) */
    char **uris;       /* resources/subscribe, owned copies */
    size_t *uri_lens;
    size_t uri_count;
    size_t uri_cap;
    mcp_session *prev; /* server list, guarded by srv->sessions_lock */
    mcp_session *next;
    bool in_server;
};

struct mcp_server {
    const mcp_allocator *alloc;
    mcp_arena *arena;        /* server-lifetime copies */
    mcp_server_options opts; /* opts.limits points at limits */
    mcp_json_limits limits;
    mcp_str *versions; /* stateless revisions, preferred first */
    size_t version_count;
    mcp_str *legacy_versions; /* session-based revisions, preferred first */
    size_t legacy_version_count;
    mcp_handler_fn completion_fn;
    void *completion_user;
    mcp_state_key *keys;
    size_t key_count;
    mcp_json_doc *server_info;  /* Implementation object */
    mcp__spinlock write_lock;   /* serializes registry changes */
    mcp__spinlock catalog_lock; /* guards reading and swapping `catalog` */
    mcp__catalog *catalog;
    mcp__spinlock subs_lock; /* guards the subscription list */
    mcp__sub *subs;
    size_t sub_count;
    mcp__atomic task_subs;       /* listed subscriptions that follow tasks */
    mcp__spinlock sessions_lock; /* guards the active session list */
    mcp_session *sessions;
    mcp__atomic started;
    bool tasks_enabled;         /* opts.tasks was set; task_opts holds its resolved copy */
    mcp_task_options task_opts; /* opts.tasks points here */
    mcp__spinlock tasks_lock;   /* guards the task list and every task's mutable fields */
    mcp__task *tasks;
    size_t task_count;
    mcp__atomic deprecations; /* mcp_deprecation bits already reported */
};

struct mcp_conn {
    mcp_server *srv;
    mcp__spinlock lock;
    mcp__atomic refs; /* 1 for the owner until mcp_conn_destroy, +1 per call or subscription */
    mcp__atomic inflight;
    bool closed;    /* guarded by lock */
    mcp_call *head; /* in-flight calls, guarded by lock */
    mcp__sub *subs; /* open subscriptions, guarded by lock */
};

/* A task a subscription follows. */
typedef struct mcp__sub_task {
    char id[33];
    uint64_t version; /* of the last state sent; only the sender uses it */
    bool sending;     /* a thread is sending its state; guarded by the subscription's lock */
    bool again;       /* it changed meanwhile: that thread sends once more; likewise */
} mcp__sub_task;

/* An open subscriptions/listen exchange. */
struct mcp__sub {
    mcp_server *srv;
    mcp_conn *conn; /* holds a reference; NULL if dispatched without a connection */
    mcp_sink sink;
    mcp_json_doc *doc; /* owns id */
    const mcp_json *id;
    mcp_arena *arena; /* uris */
    mcp_str *uris;    /* honored resourceSubscriptions */
    size_t uri_count;
    mcp__sub_task *tasks; /* honored taskIds, in arena */
    size_t task_count;
    unsigned lists;     /* honored ::mcp_list bits */
    mcp__spinlock lock; /* guards ended; never held while sending */
    mcp__atomic busy;   /* 1 until ended, +1 per thread sending: at 0 the exchange is over */
    mcp__atomic refs;   /* 1 until the exchange is over, +1 per thread holding it */
    mcp__sub *prev;     /* server list, guarded by srv->subs_lock */
    mcp__sub *next;
    mcp__sub *cprev; /* connection list, guarded by conn->lock */
    mcp__sub *cnext;
    bool ended;     /* guarded by lock: nobody starts sending any more */
    bool graceful;  /* set with ended: finish with a response */
    bool in_server; /* guarded by srv->subs_lock */
    bool listed;    /* counted in srv->sub_count */
    bool in_conn;   /* guarded by conn->lock */
};

struct mcp_call {
    mcp_server *srv;
    mcp_conn *conn;
    mcp_sink sink;
    mcp__atomic refs;
    mcp__atomic cancelled;
    mcp__atomic finished;
    mcp__atomic answered; /* set once the sink's done has run (or would have) */
    mcp_call *prev;       /* conn list, guarded by conn->lock */
    mcp_call *next;
    mcp_session *session; /* legacy calls: holds a reference */
    mcp_call *sprev;      /* session lists, guarded by session->lock */
    mcp_call *snext;
    mcp_call *wnext;
    mcp_call *chain;  /* temporary list while the session cancels */
    mcp_call *cchain; /* temporary list while the connection cancels */
    bool in_session;  /* guarded by session->lock */
    bool waiting;     /* in session->waiting, guarded by session->lock */
    bool sending;     /* its input requests are being sent; guarded by session->lock */
    /* legacy multi round-trip adapter */
    mcp__pending_input *pending;
    size_t pending_count;
    size_t pending_left;
    char *pending_keys;
    mcp_json_builder *resp_b; /* responses collected this round */
    mcp_json_mut *resp_obj;
    mcp_json_doc *resp_doc; /* responses of the previous round (input_responses) */
    mcp__task *task;        /* set by mcp_call_create_task(); holds a reference */

    mcp_json_doc *doc;
    const mcp_json *id;
    const mcp_json *params;
    const mcp_json *caps;
    const mcp_json *client_info;
    const mcp_json *arguments;
    const mcp_json *input_responses;
    const mcp_json *progress_token;
    mcp_str method_name;
    mcp_str name;
    mcp_str version;
    mcp_str principal;     /* view of principal_buf */
    mcp_str scopes;        /* view of principal_buf, after the principal */
    char *principal_buf;   /* owned copy of both, or NULL */
    mcp__catalog *catalog; /* reference held for the call's lifetime */
    const mcp__entry *entry;

    mcp_json_builder *b;
    /* result under construction */
    mcp_json_mut *content;    /* tools */
    mcp_json_mut *structured; /* tools */
    mcp_json_mut *contents;   /* resources */
    mcp_cache_hint cache;
    mcp_json_mut *description; /* prompts */
    mcp_json_mut *messages;    /* prompts */
    mcp_json_mut *values;      /* completions */
    size_t value_count;
    int64_t completion_total;
    mcp_json_mut *result; /* result object; holds extra members set by the handler */
    /* error */
    int64_t err_code;
    mcp__buf err_msg;
    mcp_json_mut *err_data;
    mcp_json_mut *missing_caps;
    /* multi round-trip */
    mcp_json_mut *input_requests;
    size_t input_request_count;
    mcp__buf new_state;
    mcp__buf state;
    /* resource templates */
    mcp__uri_var vars[MCP__URITEMPLATE_MAX_VARS];
    size_t var_count;
    mcp_arena *arena; /* lazily created: decoded URI variables */
    /* progress */
    double last_progress;
    /* completion */
    mcp_str arg_name;
    mcp_str arg_value;
    /* small scalars, grouped to avoid padding */
    mcp__method method;
    mcp_call_kind kind;
    unsigned caps_bits;
    int log_threshold; /* -1: no logLevel in the request */
    uint32_t round;    /* multi round-trip */
    bool is_error;     /* tools */
    bool has_more;     /* completions */
    bool has_error;
    bool has_new_state;
    bool has_state;
    bool any_progress;
    bool ref_is_prompt; /* completion */
    bool legacy;        /* in a session of a session-based revision */
};

/* registry.c */
MCP__HIDDEN const mcp__entry *mcp__registry_find(const mcp__registry *r, mcp_str key);
MCP__HIDDEN mcp__catalog *mcp__catalog_acquire(mcp_server *srv);
/* The server's allocator (never NULL), for transports. */
MCP__HIDDEN const mcp_allocator *mcp__server_alloc(const mcp_server *srv);
MCP__HIDDEN void mcp__catalog_release(const mcp_allocator *alloc, mcp__catalog *c);
/* True if the server offers tools, resources or prompts with catalog c. */
MCP__HIDDEN bool mcp__catalog_has_tools(const mcp_server *srv, const mcp__catalog *c);
MCP__HIDDEN bool mcp__catalog_has_resources(const mcp_server *srv, const mcp__catalog *c);
MCP__HIDDEN bool mcp__catalog_has_prompts(const mcp_server *srv, const mcp__catalog *c);
MCP__HIDDEN mcp_status mcp__json_freeze(const mcp_json_builder *b, const mcp_json_mut *v,
                                        const mcp_allocator *alloc, mcp_json_doc **out);

/* call.c */
MCP__HIDDEN mcp_status mcp__call_new(mcp_server *srv, const mcp_sink *sink, mcp_call **out);
/* Prepares a call for its handler's next multi round-trip round: the state set
   last round becomes the state read, and with_responses takes the responses
   collected in resp_b/resp_obj as the round's input responses. */
MCP__HIDDEN mcp_status mcp__call_next_round(mcp_call *c, bool with_responses);
/* Records capabilities the client lacks, for a -32021 error. */
MCP__HIDDEN mcp_status mcp__call_record_missing(mcp_call *call, unsigned caps);
/* Tasks: the call's outcome as a serialized JSON object. *failed false: the
   result of the call's kind; true: the JSON-RPC error object it would have
   been answered with. */
MCP__HIDDEN mcp_status mcp__call_outcome(mcp_call *call, mcp_status status, char **text,
                                         size_t *len, bool *failed);
MCP__HIDDEN void mcp__call_release(mcp_call *call);
MCP__HIDDEN void mcp__call_finish(mcp_call *call, mcp_status status);
/* Reports a deprecated feature through opts.on_deprecation, once. */
static inline void mcp__server_deprecated(mcp_server *srv, mcp_deprecation feature,
                                          const char *detail)
{
    mcp__deprecated(srv->opts.on_deprecation, srv->opts.deprecation_user, &srv->deprecations,
                    feature, detail);
}

MCP__HIDDEN mcp_json_mut *mcp__result_meta(mcp_server *srv, mcp_json_builder *b,
                                           mcp_json_mut *meta);
MCP__HIDDEN void mcp__send_and_free(const mcp_sink *sink, mcp_json_builder *b, mcp_json_mut *msg,
                                    unsigned flags, const mcp_allocator *alloc);

/* conn (dispatch.c) */
MCP__HIDDEN void mcp__conn_remove(mcp_conn *conn, mcp_call *call);
/* Takes a call off its connection for good (it became a task): false if the
   call was cancelled first. Drops the call's reference to the connection. */
MCP__HIDDEN bool mcp__conn_detach(mcp_call *call);
MCP__HIDDEN void mcp__conn_unref(mcp_conn *conn);

/* Whether the caller may watch @p uri (mcp_server_options.subscribe_check; none: yes). */
static inline bool mcp__subscribe_allowed(const mcp_server *srv, mcp_str uri, const mcp_inbound *in)
{
    return srv->opts.subscribe_check == NULL ||
           srv->opts.subscribe_check(srv->opts.subscribe_user, uri, in->principal, in->scopes);
}

/* subs.c: subscriptions/listen. URIs the caller may not watch are left out of the filter. */
MCP__HIDDEN mcp_status mcp__sub_open(mcp_server *srv, const mcp_sink *sink, mcp_json_doc **doc,
                                     const mcp_json *id, const mcp_json *params,
                                     const mcp_inbound *in);
/* Ends subscriptions detached from a connection (a NULL-terminated cnext chain),
   with their final response if graceful. */
MCP__HIDDEN void mcp__sub_end_chain(mcp__sub *chain, bool graceful);
/* Sends a task's new state (notifications/tasks) to the subscriptions following it. */
MCP__HIDDEN void mcp__subs_task_changed(mcp_server *srv, mcp_str task_id);

/* session.c: legacy sessions */
/* Server capabilities a legacy session was told about: they stay for its lifetime. */
#define MCP__SCAP_TOOLS 1u
#define MCP__SCAP_RESOURCES 2u
#define MCP__SCAP_PROMPTS 4u
MCP__HIDDEN mcp_status mcp__session_activate(mcp_session *s, mcp_str version, const mcp_json *caps,
                                             const mcp_json *client_info, unsigned server_caps);
MCP__HIDDEN void mcp__session_set_ready(mcp_session *s);
MCP__HIDDEN mcp_status mcp__session_subscribe(mcp_session *s, mcp_str uri, bool on);
MCP__HIDDEN void mcp__session_ref(mcp_session *s);
MCP__HIDDEN void mcp__session_unref(mcp_session *s);
/* Adds or removes a call from the session's in-flight list. */
MCP__HIDDEN void mcp__session_add_call(mcp_session *s, mcp_call *call);
MCP__HIDDEN void mcp__session_remove_call(mcp_call *call);
/* Cancels the session's calls whose id equals id (all if id is NULL). */
MCP__HIDDEN void mcp__session_cancel(mcp_session *s, const mcp_json *id);
/* Ends a cancelled call that is waiting for client responses, if it is. */
MCP__HIDDEN void mcp__session_abandon(mcp_call *call);
/* A response from the client to a server-to-client request. */
MCP__HIDDEN void mcp__session_deliver(mcp_session *s, const mcp_json *id, const mcp_json *result,
                                      const mcp_json *error);
/* Legacy calls: the handler's status after a round; takes over the handler's reference. */
MCP__HIDDEN void mcp__call_settle(mcp_call *call, mcp_status status);
/* Legacy: send list_changed / resources/updated to subscribed sessions. */
MCP__HIDDEN mcp_status mcp__sessions_list_changed(mcp_server *srv, unsigned lists);
MCP__HIDDEN mcp_status mcp__sessions_resource_updated(mcp_server *srv, mcp_str uri);

/* ::mcp_client_cap bits of a ClientCapabilities object (dispatch.c). */
MCP__HIDDEN unsigned mcp__client_caps_bits(const mcp_json *caps);

/* Error code to MCP_SINK_* flags for a final error response. */
MCP__HIDDEN unsigned mcp__error_flags(int64_t code);

/* state.c: requestState sealing */
MCP__HIDDEN mcp_status mcp__state_seal(mcp_call *call, mcp_str *out_b64, char **out_owned);
MCP__HIDDEN mcp_status mcp__state_open(mcp_call *call, mcp_str sealed);
MCP__HIDDEN mcp_status mcp__server_random(const mcp_server *srv, void *buf, size_t len);
MCP__HIDDEN uint64_t mcp__server_now(const mcp_server *srv);

/* tasks.c: the Tasks extension */
typedef struct mcp__task_reply {
    mcp_json_mut *result; /* the result's fields; NULL: error below */
    int64_t code;
    const char *message;
    mcp_call *resume; /* tasks/update answered the last input: run it after replying */
} mcp__task_reply;
/* Serves tasks/get, tasks/update and tasks/cancel. */
MCP__HIDDEN void mcp__tasks_request(mcp_server *srv, mcp__method method, const mcp_json *params,
                                    mcp_str principal, mcp_json_builder *b, mcp__task_reply *out);
/* Runs the next round of a task whose inputs were all answered. */
MCP__HIDDEN void mcp__task_resume(mcp_call *call);
/* A task's call settled with the handler's status; takes over the handler's reference. */
MCP__HIDDEN void mcp__task_settle(mcp_call *call, mcp_status status);
MCP__HIDDEN void mcp__task_unref(mcp__task *t);
/* Whether the task exists, has not expired and belongs to @p principal. */
MCP__HIDDEN bool mcp__task_owned(mcp_server *srv, mcp_str id, mcp_str principal);
/* Renders the task's DetailedTask into a new object of @p b, with its version.
   MCP_ERR_NOT_FOUND: it is gone. */
MCP__HIDDEN mcp_status mcp__task_render(mcp_server *srv, mcp_str id, mcp_json_builder *b,
                                        mcp_json_mut **out, uint64_t *version);
/* Drops every task (server destruction). */
MCP__HIDDEN void mcp__tasks_destroy(mcp_server *srv);

/* small helpers */
MCP__HIDDEN mcp_json_mut *mcp__mut_concat(mcp_json_builder *b, const mcp_allocator *alloc,
                                          mcp_str a, mcp_str c);

#endif /* MCP_SERVER_INTERNAL_H */
