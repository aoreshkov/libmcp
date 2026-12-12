/* SPDX-License-Identifier: Apache-2.0 */
/* Server engine internals. Freestanding-clean: platform services come through
   the option callbacks or platform.h. */
#ifndef KAMAK_SERVER_INTERNAL_H
#define KAMAK_SERVER_INTERNAL_H

#include "atomic.h"
#include "buf.h"
#include "deprecation.h"
#include "internal.h"
#include "kamak/server.h"
#include "uritemplate.h"
#include "xheader.h"

#define KAMAK__MAX_COMPLETION_VALUES 100

typedef enum kamak__method {
    KAMAK__M_UNKNOWN = 0,
    KAMAK__M_DISCOVER,
    KAMAK__M_SUBSCRIPTIONS_LISTEN,
    KAMAK__M_TOOLS_LIST,
    KAMAK__M_TOOLS_CALL,
    KAMAK__M_RESOURCES_LIST,
    KAMAK__M_RESOURCES_READ,
    KAMAK__M_RESOURCES_TEMPLATES_LIST,
    KAMAK__M_PROMPTS_LIST,
    KAMAK__M_PROMPTS_GET,
    KAMAK__M_COMPLETE,
    KAMAK__M_INITIALIZE, /* starts a legacy session; a modern-only server answers -32601 */
    KAMAK__M_PING,       /* legacy sessions only, like the methods below */
    KAMAK__M_LOGGING_SET_LEVEL,
    KAMAK__M_RESOURCES_SUBSCRIBE,
    KAMAK__M_RESOURCES_UNSUBSCRIBE,
    KAMAK__M_TASKS_GET, /* Tasks extension, stateless revisions only */
    KAMAK__M_TASKS_UPDATE,
    KAMAK__M_TASKS_CANCEL
} kamak__method;

/* One registered tool, resource, template or prompt. Immutable once published;
   shared by the catalogs that contain it. */
typedef struct kamak__entry {
    kamak__atomic refs;
    kamak_arena *arena;   /* key, required argument names, header parameter paths */
    kamak_str key;        /* name, URI or URI template */
    kamak_json_doc *desc; /* the descriptor sent in list results */
    kamak_handler_fn fn;
    void *user;
    kamak_cache_hint cache;
    bool has_cache;
    bool has_output_schema;
    kamak__uritemplate *tmpl;
    kamak_str *required_args; /* prompts */
    size_t required_count;
    kamak__hdr_param *hdr_params; /* tools */
    size_t hdr_count;
    kamak_task_support task_support; /* tools */
} kamak__entry;

typedef struct kamak__registry {
    kamak__entry **items; /* registration order = list order */
    size_t count;
    size_t cap;
    const kamak__entry **sorted; /* by key; NULL until the catalog is published */
} kamak__registry;

/* A snapshot of everything a client can list. Readers hold a reference for the
   duration of a request; a change after start publishes a new catalog. */
typedef struct kamak__catalog {
    kamak__atomic refs;
    kamak__registry tools;
    kamak__registry resources;
    kamak__registry templates;
    kamak__registry prompts;
    kamak_json_doc *capabilities;        /* ServerCapabilities object */
    kamak_json_doc *legacy_capabilities; /* the same without `extensions`, for initialize */
} kamak__catalog;

typedef struct kamak__task kamak__task;

typedef struct kamak__sub kamak__sub;

/* A server-to-client request of a legacy call, awaiting the client's response. */
typedef struct kamak__pending_input {
    int64_t id;
    kamak_str key; /* view into the call's pending_keys buffer */
    bool answered;
} kamak__pending_input;

/*
 * A session of a session-based revision (2025-11-25 and earlier): created by
 * the transport, activated by `initialize`. Holds what that era negotiates
 * once per connection instead of per request.
 */
struct kamak_session {
    kamak_server *srv;
    kamak__atomic refs;   /* the owner until kamak_session_destroy, +1 per call and per user */
    kamak__spinlock lock; /* guards everything below except the immutable negotiated fields */
    bool active;          /* initialize succeeded; immutable afterwards */
    bool closed;
    bool ready; /* notifications/initialized received */
    /* negotiated at initialize, immutable once active */
    char version[16];
    size_t version_len;
    char id[33];              /* random, 32 hex digits */
    kamak_json_doc *init_doc; /* {capabilities, clientInfo} as sent */
    const kamak_json *caps;
    const kamak_json *client_info;
    unsigned caps_bits;
    unsigned server_caps;    /* KAMAK__SCAP_* advertised in the initialize result */
    kamak__atomic log_level; /* logging/setLevel threshold */
    kamak__atomic next_request_id;
    /* Unsolicited messages go to notify[notify_at] (send NULL when unset). Senders are
       counted in its notify_users, under the lock, and send after releasing it; so whoever
       replaces the sink takes the other slot and waits for this one's senders. */
    kamak_sink notify[2];
    kamak__atomic notify_users[2];
    unsigned notify_at;
    kamak_call *calls;   /* in flight, for notifications/cancelled */
    kamak_call *waiting; /* legacy calls awaiting client responses (wnext chain) */
    char **uris;         /* resources/subscribe, owned copies */
    size_t *uri_lens;
    size_t uri_count;
    size_t uri_cap;
    kamak_session *prev; /* server list, guarded by srv->sessions_lock */
    kamak_session *next;
    bool in_server;
};

struct kamak_server {
    const kamak_allocator *alloc;
    kamak_arena *arena;        /* server-lifetime copies */
    kamak_server_options opts; /* opts.limits points at limits */
    kamak_json_limits limits;
    kamak_str *versions; /* stateless revisions, preferred first */
    size_t version_count;
    kamak_str *legacy_versions; /* session-based revisions, preferred first */
    size_t legacy_version_count;
    kamak_handler_fn completion_fn;
    void *completion_user;
    kamak_state_key *keys;
    size_t key_count;
    kamak_json_doc *server_info;  /* Implementation object */
    kamak__spinlock write_lock;   /* serializes registry changes */
    kamak__spinlock catalog_lock; /* guards reading and swapping `catalog` */
    kamak__catalog *catalog;
    kamak__spinlock subs_lock; /* guards the subscription list */
    kamak__sub *subs;
    size_t sub_count;
    kamak__atomic task_subs;       /* listed subscriptions that follow tasks */
    kamak__spinlock sessions_lock; /* guards the active session list */
    kamak_session *sessions;
    kamak__atomic started;
    bool tasks_enabled;           /* opts.tasks was set; task_opts holds its resolved copy */
    kamak_task_options task_opts; /* opts.tasks points here */
    kamak__spinlock tasks_lock;   /* guards the task list and every task's mutable fields */
    kamak__task *tasks;
    size_t task_count;
    kamak__atomic deprecations; /* kamak_deprecation bits already reported */
};

struct kamak_conn {
    kamak_server *srv;
    kamak__spinlock lock;
    kamak__atomic refs; /* 1 for the owner until kamak_conn_destroy, +1 per call or subscription */
    kamak__atomic inflight;
    bool closed;      /* guarded by lock */
    kamak_call *head; /* in-flight calls, guarded by lock */
    kamak__sub *subs; /* open subscriptions, guarded by lock */
};

/* A task a subscription follows. */
typedef struct kamak__sub_task {
    char id[33];
    uint64_t version; /* of the last state sent; only the sender uses it */
    bool sending;     /* a thread is sending its state; guarded by the subscription's lock */
    bool again;       /* it changed meanwhile: that thread sends once more; likewise */
} kamak__sub_task;

/* An open subscriptions/listen exchange. */
struct kamak__sub {
    kamak_server *srv;
    kamak_conn *conn; /* holds a reference; NULL if dispatched without a connection */
    kamak_sink sink;
    kamak_json_doc *doc; /* owns id */
    const kamak_json *id;
    kamak_arena *arena; /* uris */
    kamak_str *uris;    /* honored resourceSubscriptions */
    size_t uri_count;
    kamak__sub_task *tasks; /* honored taskIds, in arena */
    size_t task_count;
    unsigned lists;       /* honored ::kamak_list bits */
    kamak__spinlock lock; /* guards ended; never held while sending */
    kamak__atomic busy;   /* 1 until ended, +1 per thread sending: at 0 the exchange is over */
    kamak__atomic refs;   /* 1 until the exchange is over, +1 per thread holding it */
    kamak__sub *prev;     /* server list, guarded by srv->subs_lock */
    kamak__sub *next;
    kamak__sub *cprev; /* connection list, guarded by conn->lock */
    kamak__sub *cnext;
    bool ended;     /* guarded by lock: nobody starts sending any more */
    bool graceful;  /* set with ended: finish with a response */
    bool in_server; /* guarded by srv->subs_lock */
    bool listed;    /* counted in srv->sub_count */
    bool in_conn;   /* guarded by conn->lock */
};

struct kamak_call {
    kamak_server *srv;
    kamak_conn *conn;
    kamak_sink sink;
    kamak__atomic refs;
    kamak__atomic cancelled;
    kamak__atomic finished;
    kamak__atomic answered; /* set once the sink's done has run (or would have) */
    kamak_call *prev;       /* conn list, guarded by conn->lock */
    kamak_call *next;
    kamak_session *session; /* legacy calls: holds a reference */
    kamak_call *sprev;      /* session lists, guarded by session->lock */
    kamak_call *snext;
    kamak_call *wnext;
    kamak_call *chain;  /* temporary list while the session cancels */
    kamak_call *cchain; /* temporary list while the connection cancels */
    bool in_session;    /* guarded by session->lock */
    bool waiting;       /* in session->waiting, guarded by session->lock */
    bool sending;       /* its input requests are being sent; guarded by session->lock */
    /* legacy multi round-trip adapter */
    kamak__pending_input *pending;
    size_t pending_count;
    size_t pending_left;
    char *pending_keys;
    kamak_json_builder *resp_b; /* responses collected this round */
    kamak_json_mut *resp_obj;
    kamak_json_doc *resp_doc; /* responses of the previous round (input_responses) */
    kamak__task *task;        /* set by kamak_call_create_task(); holds a reference */

    kamak_json_doc *doc;
    const kamak_json *id;
    const kamak_json *params;
    const kamak_json *caps;
    const kamak_json *client_info;
    const kamak_json *arguments;
    const kamak_json *input_responses;
    const kamak_json *progress_token;
    kamak_str method_name;
    kamak_str name;
    kamak_str version;
    kamak_str principal;     /* view of principal_buf */
    kamak_str scopes;        /* view of principal_buf, after the principal */
    char *principal_buf;     /* owned copy of both, or NULL */
    kamak__catalog *catalog; /* reference held for the call's lifetime */
    const kamak__entry *entry;

    kamak_json_builder *b;
    /* result under construction */
    kamak_json_mut *content;    /* tools */
    kamak_json_mut *structured; /* tools */
    kamak_json_mut *contents;   /* resources */
    kamak_cache_hint cache;
    kamak_json_mut *description; /* prompts */
    kamak_json_mut *messages;    /* prompts */
    kamak_json_mut *values;      /* completions */
    size_t value_count;
    int64_t completion_total;
    kamak_json_mut *result; /* result object; holds extra members set by the handler */
    /* error */
    int64_t err_code;
    kamak__buf err_msg;
    kamak_json_mut *err_data;
    kamak_json_mut *missing_caps;
    /* multi round-trip */
    kamak_json_mut *input_requests;
    size_t input_request_count;
    kamak__buf new_state;
    kamak__buf state;
    /* resource templates */
    kamak__uri_var vars[KAMAK__URITEMPLATE_MAX_VARS];
    size_t var_count;
    kamak_arena *arena; /* lazily created: decoded URI variables */
    /* progress */
    double last_progress;
    /* completion */
    kamak_str arg_name;
    kamak_str arg_value;
    /* small scalars, grouped to avoid padding */
    kamak__method method;
    kamak_call_kind kind;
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
KAMAK__HIDDEN const kamak__entry *kamak__registry_find(const kamak__registry *r, kamak_str key);
KAMAK__HIDDEN kamak__catalog *kamak__catalog_acquire(kamak_server *srv);
/* The server's allocator (never NULL), for transports. */
KAMAK__HIDDEN const kamak_allocator *kamak__server_alloc(const kamak_server *srv);
KAMAK__HIDDEN void kamak__catalog_release(const kamak_allocator *alloc, kamak__catalog *c);
/* True if the server offers tools, resources or prompts with catalog c. */
KAMAK__HIDDEN bool kamak__catalog_has_tools(const kamak_server *srv, const kamak__catalog *c);
KAMAK__HIDDEN bool kamak__catalog_has_resources(const kamak_server *srv, const kamak__catalog *c);
KAMAK__HIDDEN bool kamak__catalog_has_prompts(const kamak_server *srv, const kamak__catalog *c);
KAMAK__HIDDEN kamak_status kamak__json_freeze(const kamak_json_builder *b, const kamak_json_mut *v,
                                              const kamak_allocator *alloc, kamak_json_doc **out);

/* call.c */
KAMAK__HIDDEN kamak_status kamak__call_new(kamak_server *srv, const kamak_sink *sink,
                                           kamak_call **out);
/* Prepares a call for its handler's next multi round-trip round: the state set
   last round becomes the state read, and with_responses takes the responses
   collected in resp_b/resp_obj as the round's input responses. */
KAMAK__HIDDEN kamak_status kamak__call_next_round(kamak_call *c, bool with_responses);
/* Records capabilities the client lacks, for a -32021 error. */
KAMAK__HIDDEN kamak_status kamak__call_record_missing(kamak_call *call, unsigned caps);
/* Tasks: the call's outcome as a serialized JSON object. *failed false: the
   result of the call's kind; true: the JSON-RPC error object it would have
   been answered with. */
KAMAK__HIDDEN kamak_status kamak__call_outcome(kamak_call *call, kamak_status status, char **text,
                                               size_t *len, bool *failed);
KAMAK__HIDDEN void kamak__call_release(kamak_call *call);
KAMAK__HIDDEN void kamak__call_finish(kamak_call *call, kamak_status status);
/* Reports a deprecated feature through opts.on_deprecation, once. */
static inline void kamak__server_deprecated(kamak_server *srv, kamak_deprecation feature,
                                            const char *detail)
{
    kamak__deprecated(srv->opts.on_deprecation, srv->opts.deprecation_user, &srv->deprecations,
                      feature, detail);
}

KAMAK__HIDDEN kamak_json_mut *kamak__result_meta(kamak_server *srv, kamak_json_builder *b,
                                                 kamak_json_mut *meta);
KAMAK__HIDDEN void kamak__send_and_free(const kamak_sink *sink, kamak_json_builder *b,
                                        kamak_json_mut *msg, unsigned flags,
                                        const kamak_allocator *alloc);

/* conn (dispatch.c) */
KAMAK__HIDDEN void kamak__conn_remove(kamak_conn *conn, kamak_call *call);
/* Takes a call off its connection for good (it became a task): false if the
   call was cancelled first. Drops the call's reference to the connection. */
KAMAK__HIDDEN bool kamak__conn_detach(kamak_call *call);
KAMAK__HIDDEN void kamak__conn_unref(kamak_conn *conn);

/* Whether the caller may watch @p uri (kamak_server_options.subscribe_check; none: yes). */
static inline bool kamak__subscribe_allowed(const kamak_server *srv, kamak_str uri,
                                            const kamak_inbound *in)
{
    return srv->opts.subscribe_check == NULL ||
           srv->opts.subscribe_check(srv->opts.subscribe_user, uri, in->principal, in->scopes);
}

/* subs.c: subscriptions/listen. URIs the caller may not watch are left out of the filter. */
KAMAK__HIDDEN kamak_status kamak__sub_open(kamak_server *srv, const kamak_sink *sink,
                                           kamak_json_doc **doc, const kamak_json *id,
                                           const kamak_json *params, const kamak_inbound *in);
/* Ends subscriptions detached from a connection (a NULL-terminated cnext chain),
   with their final response if graceful. */
KAMAK__HIDDEN void kamak__sub_end_chain(kamak__sub *chain, bool graceful);
/* Sends a task's new state (notifications/tasks) to the subscriptions following it. */
KAMAK__HIDDEN void kamak__subs_task_changed(kamak_server *srv, kamak_str task_id);

/* session.c: legacy sessions */
/* Server capabilities a legacy session was told about: they stay for its lifetime. */
#define KAMAK__SCAP_TOOLS 1u
#define KAMAK__SCAP_RESOURCES 2u
#define KAMAK__SCAP_PROMPTS 4u
KAMAK__HIDDEN kamak_status kamak__session_activate(kamak_session *s, kamak_str version,
                                                   const kamak_json *caps,
                                                   const kamak_json *client_info,
                                                   unsigned server_caps);
KAMAK__HIDDEN void kamak__session_set_ready(kamak_session *s);
KAMAK__HIDDEN kamak_status kamak__session_subscribe(kamak_session *s, kamak_str uri, bool on);
KAMAK__HIDDEN void kamak__session_ref(kamak_session *s);
KAMAK__HIDDEN void kamak__session_unref(kamak_session *s);
/* Adds or removes a call from the session's in-flight list. */
KAMAK__HIDDEN void kamak__session_add_call(kamak_session *s, kamak_call *call);
KAMAK__HIDDEN void kamak__session_remove_call(kamak_call *call);
/* Cancels the session's calls whose id equals id (all if id is NULL). */
KAMAK__HIDDEN void kamak__session_cancel(kamak_session *s, const kamak_json *id);
/* Ends a cancelled call that is waiting for client responses, if it is. */
KAMAK__HIDDEN void kamak__session_abandon(kamak_call *call);
/* A response from the client to a server-to-client request. */
KAMAK__HIDDEN void kamak__session_deliver(kamak_session *s, const kamak_json *id,
                                          const kamak_json *result, const kamak_json *error);
/* Legacy calls: the handler's status after a round; takes over the handler's reference. */
KAMAK__HIDDEN void kamak__call_settle(kamak_call *call, kamak_status status);
/* Legacy: send list_changed / resources/updated to subscribed sessions. */
KAMAK__HIDDEN kamak_status kamak__sessions_list_changed(kamak_server *srv, unsigned lists);
KAMAK__HIDDEN kamak_status kamak__sessions_resource_updated(kamak_server *srv, kamak_str uri);

/* ::kamak_client_cap bits of a ClientCapabilities object (dispatch.c). */
KAMAK__HIDDEN unsigned kamak__client_caps_bits(const kamak_json *caps);

/* Error code to KAMAK_SINK_* flags for a final error response. */
KAMAK__HIDDEN unsigned kamak__error_flags(int64_t code);

/* state.c: requestState sealing */
KAMAK__HIDDEN kamak_status kamak__state_seal(kamak_call *call, kamak_str *out_b64,
                                             char **out_owned);
KAMAK__HIDDEN kamak_status kamak__state_open(kamak_call *call, kamak_str sealed);
KAMAK__HIDDEN kamak_status kamak__server_random(const kamak_server *srv, void *buf, size_t len);
KAMAK__HIDDEN uint64_t kamak__server_now(const kamak_server *srv);

/* tasks.c: the Tasks extension */
typedef struct kamak__task_reply {
    kamak_json_mut *result; /* the result's fields; NULL: error below */
    int64_t code;
    const char *message;
    kamak_call *resume; /* tasks/update answered the last input: run it after replying */
} kamak__task_reply;
/* Serves tasks/get, tasks/update and tasks/cancel. */
KAMAK__HIDDEN void kamak__tasks_request(kamak_server *srv, kamak__method method,
                                        const kamak_json *params, kamak_str principal,
                                        kamak_json_builder *b, kamak__task_reply *out);
/* Runs the next round of a task whose inputs were all answered. */
KAMAK__HIDDEN void kamak__task_resume(kamak_call *call);
/* A task's call settled with the handler's status; takes over the handler's reference. */
KAMAK__HIDDEN void kamak__task_settle(kamak_call *call, kamak_status status);
KAMAK__HIDDEN void kamak__task_unref(kamak__task *t);
/* Whether the task exists, has not expired and belongs to @p principal. */
KAMAK__HIDDEN bool kamak__task_owned(kamak_server *srv, kamak_str id, kamak_str principal);
/* Renders the task's DetailedTask into a new object of @p b, with its version.
   KAMAK_ERR_NOT_FOUND: it is gone. */
KAMAK__HIDDEN kamak_status kamak__task_render(kamak_server *srv, kamak_str id,
                                              kamak_json_builder *b, kamak_json_mut **out,
                                              uint64_t *version);
/* Drops every task (server destruction). */
KAMAK__HIDDEN void kamak__tasks_destroy(kamak_server *srv);

/* small helpers */
KAMAK__HIDDEN kamak_json_mut *kamak__mut_concat(kamak_json_builder *b, const kamak_allocator *alloc,
                                                kamak_str a, kamak_str c);

#endif /* KAMAK_SERVER_INTERNAL_H */
