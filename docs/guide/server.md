# Servers

A server offers four kinds of things to clients: **tools** the model can
call, **resources** it can read, **prompts** a user can pick, and
**completions** for the arguments of prompts and resource templates. Each is
registered with a handler, a function that answers one request.

## Lifecycle

1. `kamak_server_create()` with `kamak_server_options`.
2. Register tools, resources, resource templates, prompts and a completion
   handler.
3. `kamak_server_start()`.
4. Hand the server to a transport (`kamak_stdio_serve()`,
   `kamak_http_server_run()`, ...), which dispatches messages to it from one or
   more threads.
5. `kamak_server_destroy()`, once the transport has returned and every request
   has completed.

The options that matter for most servers:

```c
static kamak_status create_server(kamak_server **out)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("weather");  /* required */
    o.info.version = KAMAK_STR("2.1.0"); /* required */
    o.info.title = KAMAK_STR("Weather"); /* optional display name */
    o.instructions = KAMAK_STR("Use `forecast` for anything about the coming days.");
    o.page_size = 50; /* items per tools/list page; default 100 */
    o.list_cache = (kamak_cache_hint){60000, KAMAK_CACHE_PUBLIC}; /* lists may be cached 1 min */
    return kamak_server_create(&o, out);
}
```

`instructions` reach the model as guidance on how to use the server. The
cache hints tell clients how long a list or a resource stays fresh, and
whether it may be shared between users (`KAMAK_CACHE_PUBLIC`) or not
(`KAMAK_CACHE_PRIVATE`, the default).

By default the server speaks 2026-07-28 and the session-based revisions
2025-11-25, 2025-06-18 and 2025-03-26. Set `versions` and `version_count` to
narrow that; an era left out entirely is turned off.

## Handlers

Every handler has the same type:

```c
typedef kamak_status (*guide_handler_fn)(kamak_call *call, void *user); /* = kamak_handler_fn */
```

`call` is the request: the handler reads its arguments through it and builds
the result into it. `user` is the pointer given at registration. What the
handler returns decides what is sent:

| Return | Sent |
|---|---|
| `KAMAK_OK` | The result built through `call`. |
| `KAMAK_INPUT_REQUIRED` | A request for user or client input (see [Input requests](input-requests.md)). |
| `KAMAK_PENDING` | Nothing yet: the handler finishes later with `kamak_call_complete()` (see [Deferred handlers](#deferred-handlers)). |
| anything else | An error: the one recorded with `kamak_call_fail()`, else `-32603` (Internal error). |

Handlers may run on several threads at once (the HTTP server has a pool of
workers), so they must be thread-safe with respect to the application's own
data. The `kamak_call` itself is used by one thread at a time.

## Tools

A tool is a name, a JSON Schema for its arguments, and a handler:

```c
static kamak_status forecast(kamak_call *call, void *user);

static kamak_status add_forecast_tool(kamak_server *srv)
{
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("forecast"); /* 1-128 of A-Z a-z 0-9 _ - . */
    t.title = KAMAK_STR("Weather forecast");
    t.description = KAMAK_STR("The forecast for a city, for up to 7 days");
    t.input_schema = KAMAK_STR("{\"type\":\"object\","
                             "\"properties\":{\"city\":{\"type\":\"string\"},"
                             "\"days\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":7}},"
                             "\"required\":[\"city\"]}");
    t.annotations.read_only = KAMAK_HINT_TRUE;  /* hints for the client; not enforced */
    t.annotations.open_world = KAMAK_HINT_TRUE; /* reaches an outside service */
    t.fn = forecast;
    t.user = NULL;
    return kamak_server_add_tool(srv, &t);
}
```

The definition is validated and copied, so it can live on the stack. An empty
`input_schema` means the tool takes no arguments. The schemas are passed to
clients as they are; libkamak does not validate arguments against them, so the
handler checks what it uses.

The handler reads the arguments with the [JSON functions](json.md):

```c
static kamak_status forecast(kamak_call *call, void *user)
{
    (void)user;
    const kamak_json *args = kamak_call_arguments(call); /* NULL if the client sent none */
    kamak_str city = KAMAK_STR("");
    int64_t days = 1;
    if (kamak_json_get_string(kamak_json_obj_get(args, KAMAK_STR("city")), &city) != KAMAK_OK) {
        /* A tool error: the model sees it and can correct the call. */
        kamak_status st = kamak_call_add_text(call, KAMAK_STR("`city` is required"));
        return st != KAMAK_OK ? st : kamak_call_set_tool_error(call, true);
    }
    const kamak_json *d = kamak_json_obj_get(args, KAMAK_STR("days"));
    if (d != NULL && (kamak_json_get_int64(d, &days) != KAMAK_OK || days < 1 || days > 7)) {
        kamak_status st = kamak_call_add_text(call, KAMAK_STR("`days` must be 1 to 7"));
        return st != KAMAK_OK ? st : kamak_call_set_tool_error(call, true);
    }
    char text[160];
    int n = snprintf(text, sizeof text, "%.*s: sunny for %d day(s)", (int)city.len, city.ptr,
                     (int)days);
    if (n < 0 || (size_t)n >= sizeof text) {
        return kamak_call_fail(call, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("city name too long"), NULL);
    }
    return kamak_call_add_text(call, (kamak_str){text, (size_t)n});
}
```

### Results

A tool result is a list of content blocks, optionally with structured
output:

- `kamak_call_add_text()` appends a text block.
- `kamak_call_add_content()` appends any block built with `kamak_call_builder()`:
  an image, audio, an embedded resource or a resource link.
- `kamak_call_set_structured()` sets `structuredContent`, a JSON value that
  matches the tool's `output_schema`. If the result has no content blocks,
  libkamak adds the value's text as one, as the specification recommends for
  older clients.

```c
static kamak_status current_conditions(kamak_call *call, void *user)
{
    (void)user;
    kamak_json_builder *b = kamak_call_builder(call); /* owned by the call */
    kamak_json_mut *out = kamak_json_mut_object(b);
    kamak_status st =
        kamak_json_mut_obj_put(b, out, KAMAK_STR("temperature"), kamak_json_mut_double(b, 21.5));
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, out, KAMAK_STR("conditions"),
                                  kamak_json_mut_string(b, KAMAK_STR("clear")));
    }
    if (st == KAMAK_OK) {
        st = kamak_call_set_structured(call, out);
    }
    /* A link the client can follow with resources/read. */
    kamak_json_mut *link = kamak_json_mut_parse(
        b, KAMAK_STR("{\"type\":\"resource_link\",\"uri\":\"weather://stations/42\","
                   "\"name\":\"station-42\",\"mimeType\":\"application/json\"}"));
    if (st == KAMAK_OK) {
        st = kamak_call_add_content(call, link); /* a NULL from a failed builder is reported here */
    }
    return st;
}
```

With an output schema, set both `output_schema` in the definition and
`structuredContent` in every successful result.

### Tool errors and protocol errors

There are two ways to fail, and they reach different readers:

- **Tool errors** are part of the result (`isError: true`) and go to the
  model, which can read the message and try again. Use them for anything the
  model could fix: a bad argument, a city that does not exist, an upstream
  service that is down. Add a text block that explains, then
  `kamak_call_set_tool_error(call, true)`, and return `KAMAK_OK` (the snippets
  above return the setter's status, which is `KAMAK_OK`).
- **Protocol errors** are JSON-RPC errors and go to the client application.
  Use them when the request itself is wrong: `return kamak_call_fail(call,
  code, message, data)` with `KAMAK_RPC_INVALID_PARAMS` and the like. Any other
  status a handler returns becomes `-32603` (Internal error), with no
  details.

A tool that needs a client capability checks it with `kamak_call_require()`,
which records a `-32021` (missing capability) error when it is absent:

```c
static kamak_status needs_elicitation(kamak_call *call, void *user)
{
    (void)user;
    kamak_status st = kamak_call_require(call, KAMAK_CLIENT_CAP_ELICITATION_FORM);
    if (st != KAMAK_OK) {
        return st; /* the client gets -32021, naming the capability */
    }
    return kamak_call_add_text(call, KAMAK_STR("this client can show forms"));
}
```

## Resources

A resource is data the client reads by URI: a file, a database row, a
configuration. A static resource has one URI:

```c
static kamak_status read_readme(kamak_call *call, void *user)
{
    (void)user;
    /* kamak_call_name() is the URI that was read. */
    return kamak_call_add_resource_text(call, kamak_call_name(call), KAMAK_STR("text/markdown"),
                                      KAMAK_STR("# Weather server\n\nForecasts for any city.\n"));
}

static kamak_status read_logo(kamak_call *call, void *user)
{
    (void)user;
    static const unsigned char png[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' /* ... */};
    return kamak_call_add_resource_blob(call, kamak_call_name(call), KAMAK_STR("image/png"), png,
                                      sizeof png); /* sent base64-encoded */
}

static kamak_status add_resources(kamak_server *srv)
{
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("docs://readme");
    r.name = KAMAK_STR("readme");
    r.description = KAMAK_STR("What this server does");
    r.mime_type = KAMAK_STR("text/markdown");
    r.fn = read_readme;
    kamak_status st = kamak_server_add_resource(srv, &r);

    kamak_resource_def logo = KAMAK_RESOURCE_DEF_INIT;
    logo.uri = KAMAK_STR("images://logo.png");
    logo.name = KAMAK_STR("logo");
    logo.mime_type = KAMAK_STR("image/png");
    logo.cache = (kamak_cache_hint){86400000, KAMAK_CACHE_PUBLIC}; /* fresh for a day, for anyone */
    logo.has_cache = true;
    logo.fn = read_logo;
    if (st == KAMAK_OK) {
        st = kamak_server_add_resource(srv, &logo);
    }
    return st;
}
```

A read may return several contents (for example the files of a directory):
call the add functions once for each, each with its own URI.
`kamak_call_set_cache()` overrides the cache hint for one read.

### Resource templates

A template covers a family of URIs with an RFC 6570 URI template. Reads of
any matching URI go to its handler, which gets the variables with
`kamak_call_uri_var()`, percent-decoded:

```c
static kamak_status read_city(kamak_call *call, void *user)
{
    (void)user;
    kamak_str city;
    kamak_status st = kamak_call_uri_var(call, KAMAK_STR("city"), &city);
    if (st != KAMAK_OK) {
        return st;
    }
    char json[256];
    int n = snprintf(json, sizeof json, "{\"city\":\"%.*s\",\"forecast\":\"sunny\"}", (int)city.len,
                     city.ptr);
    if (n < 0 || (size_t)n >= sizeof json || memchr(city.ptr, '"', city.len) != NULL) {
        return kamak_call_fail(call, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("unsupported city name"), NULL);
    }
    return kamak_call_add_resource_text(call, kamak_call_name(call), KAMAK_STR("application/json"),
                                      (kamak_str){json, (size_t)n});
}

static kamak_status add_city_template(kamak_server *srv)
{
    kamak_resource_template_def t = KAMAK_RESOURCE_TEMPLATE_DEF_INIT;
    t.uri_template = KAMAK_STR("weather://cities/{city}");
    t.name = KAMAK_STR("city-forecast");
    t.mime_type = KAMAK_STR("application/json");
    t.fn = read_city;
    return kamak_server_add_resource_template(srv, &t);
}
```

A static resource wins over a template that also matches its URI. A read
that matches nothing is answered with an error by the engine. (Building JSON
text with `snprintf`, as above, needs care with quotes; the
[JSON builder](json.md#building-values) escapes for you.)

## Prompts

A prompt is a template of messages that a user picks, usually from a menu.
Its arguments are strings; the engine refuses a `prompts/get` that leaves out
a required one, so the handler can count on it:

```c
static kamak_status prompt_trip(kamak_call *call, void *user)
{
    (void)user;
    kamak_str city = KAMAK_STR("");
    if (kamak_json_get_string(kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("city")), &city) !=
        KAMAK_OK) {
        return KAMAK_ERR_INTERNAL; /* cannot happen: the argument is required */
    }
    char text[256];
    int n = snprintf(text, sizeof text,
                     "I am travelling to %.*s next week. What should I pack, given the forecast?",
                     (int)city.len, city.ptr);
    if (n < 0 || (size_t)n >= sizeof text) {
        return kamak_call_fail(call, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("city name too long"), NULL);
    }
    kamak_status st = kamak_call_set_description(call, KAMAK_STR("Packing advice"));
    if (st == KAMAK_OK) {
        st = kamak_call_add_message_text(call, KAMAK_ROLE_USER, (kamak_str){text, (size_t)n});
    }
    return st;
}

static kamak_status add_trip_prompt(kamak_server *srv)
{
    static const kamak_prompt_arg args[] = {
        {KAMAK_STR_INIT("city"), KAMAK_STR_INIT("City"), KAMAK_STR_INIT("Where you are going"), true},
    };
    kamak_prompt_def p = KAMAK_PROMPT_DEF_INIT;
    p.name = KAMAK_STR("plan_trip");
    p.description = KAMAK_STR("Packing advice for a trip");
    p.args = args;
    p.arg_count = sizeof args / sizeof args[0];
    p.fn = prompt_trip;
    return kamak_server_add_prompt(srv, &p);
}
```

`kamak_call_add_message()` adds a message with any content block (an image, an
embedded resource) instead of text.

## Completions

One completion handler serves the arguments of every prompt and resource
template. It learns which argument is being typed and what has been typed so
far, and suggests values:

```c
static kamak_status complete_city(kamak_call *call, void *user)
{
    (void)user;
    static const char *const cities[] = {"Berlin", "Boston", "Brisbane", "Sofia", "Sydney"};
    kamak_str arg;
    kamak_str typed;
    kamak_call_completion_argument(call, &arg, &typed);
    if (!kamak_str_eq(arg, KAMAK_STR("city"))) {
        return KAMAK_OK; /* no suggestions */
    }
    /* kamak_call_name() is the prompt name or the URI template;
       kamak_call_completion_is_prompt() tells which. */
    for (size_t i = 0; i < sizeof cities / sizeof cities[0]; i++) {
        kamak_str c = kamak_str_from_cstr(cities[i]);
        if (typed.len <= c.len && memcmp(c.ptr, typed.ptr, typed.len) == 0) {
            kamak_status st = kamak_call_add_completion(call, c);
            if (st != KAMAK_OK) {
                return st;
            }
        }
    }
    return KAMAK_OK;
}

static kamak_status enable_completion(kamak_server *srv)
{
    return kamak_server_set_completion(srv, complete_city, NULL); /* declares `completions` */
}
```

At most 100 values are sent; past that, `hasMore` is set. For a large set,
`kamak_call_set_completion_total()` reports the total. `kamak_call_arguments()`
holds the arguments already chosen, for completions that depend on them.

## Progress and cancellation

A long handler reports progress, and stops when the client cancels:

```c
static kamak_status import_all(kamak_call *call, void *user)
{
    (void)user;
    const int steps = 10;
    for (int i = 1; i <= steps; i++) {
        if (kamak_call_is_cancelled(call)) {
            return KAMAK_OK; /* the response is dropped anyway */
        }
        /* ... one step of work ... */
        kamak_status st = kamak_call_progress(call, (double)i, (double)steps, KAMAK_STR("importing"));
        if (st != KAMAK_OK) {
            return st;
        }
    }
    return kamak_call_add_text(call, KAMAK_STR("imported 10 batches"));
}
```

Progress is sent only if the client asked for it (its request carried a
progress token); otherwise `kamak_call_progress()` does nothing. The progress
value must increase with every call. Pass a negative total when it is
unknown.

## Deferred handlers

A handler that cannot answer at once (it waits for a database, a remote
service or a worker thread) returns `KAMAK_PENDING` and keeps the `kamak_call`.
Later, on any thread, it builds the result and calls `kamak_call_complete()`
with the status it would have returned:

```c
/* The application's own work queue (not part of libkamak). */
void app_queue_push(void (*job)(void *arg), void *arg);

static void render_report(void *arg)
{
    kamak_call *call = arg;
    kamak_status st = KAMAK_OK;
    if (!kamak_call_is_cancelled(call)) {
        /* ... the slow part ... */
        st = kamak_call_add_text(call, KAMAK_STR("report ready"));
    }
    kamak_call_complete(call, st); /* sends the answer; the call is gone after this */
}

static kamak_status report(kamak_call *call, void *user)
{
    (void)user;
    app_queue_push(render_report, call);
    return KAMAK_PENDING;
}
```

Deferring frees the transport's thread for other requests: over stdio the
server reads the next message, including a cancellation of this one. The
server must not be destroyed while a deferred call is still open; wait for
the workers first. A call that must run longer than a request reasonably
should, or that should survive a dropped connection, is a candidate for a
[task](tasks.md).

## What the handler knows about the request

| Function | Returns |
|---|---|
| `kamak_call_get_kind()`, `kamak_call_name()` | What is being answered: the tool or prompt name, or the resource URI. |
| `kamak_call_arguments()`, `kamak_call_params()` | The arguments, and the raw `params`. |
| `kamak_call_protocol_version()` | The revision of the request. |
| `kamak_call_client_has()`, `kamak_call_client_capabilities()` | What the client declared it can do. |
| `kamak_call_client_info()` | The client's self-reported name and version: for logs, never for decisions about security. |
| `kamak_call_principal()`, `kamak_call_scopes()`, `kamak_call_has_scope()` | The authenticated caller and its scopes (see [Authorization](authorization.md)). |
| `kamak_call_meta()` | The request's `_meta`, for extension keys. |
| `kamak_call_trace_context()` | The OpenTelemetry trace context, to continue the caller's trace (see [Operating libkamak](operations.md#observability)). |

To add a member to the result that has no setter, such as an extension's
`_meta` key, use `kamak_call_set_result_field()`:

```c
static kamak_status with_meta(kamak_call *call, void *user)
{
    (void)user;
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *meta = kamak_json_mut_parse(b, KAMAK_STR("{\"com.example/region\":\"eu-west\"}"));
    kamak_status st = kamak_call_set_result_field(call, KAMAK_STR("_meta"), meta);
    return st != KAMAK_OK ? st : kamak_call_add_text(call, KAMAK_STR("done"));
}
```

## Changing what the server offers

Tools, resources, templates and prompts may be added and removed at any
time, also after `kamak_server_start()` and from any thread:

```c
static kamak_status toggle_beta_tool(kamak_server *srv, bool on, kamak_handler_fn fn)
{
    if (!on) {
        return kamak_server_remove_tool(srv, KAMAK_STR("beta_search"));
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("beta_search");
    t.description = KAMAK_STR("Search (beta)");
    t.fn = fn;
    return kamak_server_add_tool(srv, &t);
}
```

Requests already running keep the entry they started with. To tell clients
about the change, set the list's bit in `kamak_server_options.list_changed`
(`KAMAK_LIST_TOOLS`, `KAMAK_LIST_PROMPTS`, `KAMAK_LIST_RESOURCES`): each change
then notifies the clients that subscribed (see
[Subscriptions](subscriptions.md)).

## Shutting down

A transport returns once it has stopped and its requests have completed
(`kamak_stdio_serve()` at the end of input, `kamak_http_server_run()` after
`kamak_http_server_stop()`). Then:

1. Make sure no deferred call is still open, and no worker still holds a
   call. With tasks, `kamak_server_cancel_tasks()` asks them to stop.
2. `kamak_server_destroy()`.
