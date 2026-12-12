# Subscriptions

A client may want to know when something on the server changes: the list of
tools (so the model sees a new one), the list of resources or prompts, or the
content of a resource it has read. In the 2026-07-28 revision it opens a
**subscription** with a `subscriptions/listen` request, a request that stays
open: the server acknowledges it, then sends a notification for each change
the subscription asked for, until one side ends it.

| Notification | Sent when |
|---|---|
| `notifications/tools/list_changed` | Tools were added or removed. |
| `notifications/prompts/list_changed` | Prompts were added or removed. |
| `notifications/resources/list_changed` | Resources or resource templates were added or removed. |
| `notifications/resources/updated` | A resource the subscription names has changed. |

Over Streamable HTTP a subscription is a long-lived POST whose response is an
event stream. Over stdio its messages share the pipe with everything else.

## On the server

Declare what the server will announce when creating it:

```c
static kamak_status create_announcing_server(kamak_server **out)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("config-server");
    o.info.version = KAMAK_STR("1.0.0");
    o.list_changed = KAMAK_LIST_TOOLS | KAMAK_LIST_RESOURCES; /* declares listChanged */
    o.resource_updates = true;                            /* declares resources.subscribe */
    return kamak_server_create(&o, out);
}
```

Either setting enables `subscriptions/listen`, and a subscription gets only
what was declared. List changes are announced by themselves: adding or removing a tool, resource, template or
prompt after `kamak_server_start()` notifies the subscriptions that asked for
that list. `kamak_server_notify_list_changed()` announces a change the engine
cannot see, such as a tool whose description now reads differently.

A resource update is the application's to announce, since only it knows when
the data changed:

```c
static kamak_status config_saved(kamak_server *srv)
{
    /* Any thread may call this. Subscribers will read the resource again. */
    return kamak_server_notify_resource_updated(srv, KAMAK_STR("config://app"));
}
```

The notifications are sent from the thread that calls these functions,
straight to every subscription that asked for them.

### Who may watch what

By default any client may watch any URI, including URIs of resources that
do not exist yet. A server whose resources differ between users decides with
`subscribe_check`:

```c
static bool may_watch(void *user, kamak_str uri, kamak_str principal, kamak_str scopes)
{
    (void)user;
    (void)scopes;
    /* Users may watch their own documents only: docs://<principal>/... */
    static const char prefix[] = "docs://";
    size_t p = sizeof prefix - 1;
    return principal.len > 0 && uri.len > p + principal.len && memcmp(uri.ptr, prefix, p) == 0 &&
           memcmp(uri.ptr + p, principal.ptr, principal.len) == 0 &&
           uri.ptr[p + principal.len] == '/';
}

static void restrict_subscriptions(kamak_server_options *o)
{
    o->subscribe_check = may_watch;
    o->subscribe_user = NULL;
}
```

A refused URI is simply left out of what the subscription acknowledges. The
check gets the same answer for an unknown URI and a forbidden one, so a
client cannot probe which resources exist.

### Ending subscriptions

A subscription ends when the client closes it (over HTTP by closing the
stream, which cancels the request), when its connection goes away, or when
the server ends it. `kamak_server_end_subscriptions()` ends all of them with
their final response; the HTTP server does this when it stops.
`kamak_server_subscription_count()` tells how many are open.

### Several instances

A subscription lives on the instance that received it. A server that runs as
several instances calls the notify functions on every instance, for example
from a shared message bus, so that every subscriber hears about every
change.

## On the client

```c
static void on_stream(kamak_client *c, kamak_client_request *rq, kamak_str method, const kamak_json *params,
                      void *user)
{
    (void)c;
    (void)rq;
    (void)user;
    if (kamak_str_eq(method, KAMAK_STR(KAMAK_NOTIFICATION_SUBSCRIPTIONS_ACKNOWLEDGED))) {
        printf("subscribed\n"); /* params say what the server agreed to */
    } else if (kamak_str_eq(method, KAMAK_STR(KAMAK_NOTIFICATION_RESOURCES_UPDATED))) {
        kamak_str uri;
        if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("uri")), &uri) == KAMAK_OK) {
            printf("changed: %.*s\n", (int)uri.len, uri.ptr); /* read it again */
        }
    } else if (kamak_str_eq(method, KAMAK_STR(KAMAK_NOTIFICATION_TOOLS_LIST_CHANGED))) {
        printf("tools changed\n"); /* list them again */
    }
}

static kamak_status watch(kamak_client *c, kamak_client_request **out)
{
    static const kamak_str uris[] = {KAMAK_STR_INIT("config://app")};
    kamak_listen_filter f = KAMAK_LISTEN_FILTER_INIT;
    f.tools_list_changed = true;
    f.resource_uris = uris;
    f.resource_uri_count = 1;
    kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    ro.on_notification = on_stream; /* the acknowledgement and every notification */
    return kamak_client_listen(c, &f, &ro, out);
}
```

The notifications arrive while the client is driven (`kamak_client_poll()`,
or `kamak_client_wait()` on another request). The subscription is a request
like any other: `kamak_client_request_cancel()` or
`kamak_client_request_free()` ends it. When the server ends it, it completes
with the server's final result, or with `KAMAK_ERR_CANCELLED`.

The client's result cache listens too: a list change or an update drops
the cached results it concerns, so the next list or read goes to the
server.

## Servers of earlier revisions

Revisions before 2026-07-28 have no `subscriptions/listen`. Their sessions
receive list changes on the session's own stream, and a client watches a
resource with `resources/subscribe`. libkamak covers both sides:

- The server sends list changes and resource updates to every session that
  asked for them, from the same notify calls; nothing changes for the
  application.
- The client subscribes with `kamak_client_subscribe_resource()`, and the
  notifications go to the client's `on_notification`.
