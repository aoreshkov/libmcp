# Servers

A server offers four kinds of things to clients: **tools** the model can
call, **resources** it can read, **prompts** a user can pick, and
**completions** for the arguments of prompts and resource templates. Each is
registered with a handler, a function that answers one request.

## Lifecycle

1. `mcp_server_create()` with `mcp_server_options`.
2. Register tools, resources, resource templates, prompts and a completion
   handler.
3. `mcp_server_start()`.
4. Hand the server to a transport (`mcp_stdio_serve()`,
   `mcp_http_server_run()`, ...), which dispatches messages to it from one or
   more threads.
5. `mcp_server_destroy()`, once the transport has returned and every request
   has completed.

The options that matter for most servers:

```c
static mcp_status create_server(mcp_server **out)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("weather");  /* required */
    o.info.version = MCP_STR("2.1.0"); /* required */
    o.info.title = MCP_STR("Weather"); /* optional display name */
    o.instructions = MCP_STR("Use `forecast` for anything about the coming days.");
    o.page_size = 50; /* items per tools/list page; default 100 */
    o.list_cache = (mcp_cache_hint){60000, MCP_CACHE_PUBLIC}; /* lists may be cached 1 min */
    return mcp_server_create(&o, out);
}
```

`instructions` reach the model as guidance on how to use the server. The
cache hints tell clients how long a list or a resource stays fresh, and
whether it may be shared between users (`MCP_CACHE_PUBLIC`) or not
(`MCP_CACHE_PRIVATE`, the default).

By default the server speaks 2026-07-28 and the session-based revisions
2025-11-25, 2025-06-18 and 2025-03-26. Set `versions` and `version_count` to
narrow that; an era left out entirely is turned off.

## Handlers

Every handler has the same type:

```c
typedef mcp_status (*guide_handler_fn)(mcp_call *call, void *user); /* = mcp_handler_fn */
```

`call` is the request: the handler reads its arguments through it and builds
the result into it. `user` is the pointer given at registration. What the
handler returns decides what is sent:

| Return | Sent |
|---|---|
| `MCP_OK` | The result built through `call`. |
| `MCP_INPUT_REQUIRED` | A request for user or client input (see [Input requests](input-requests.md)). |
| `MCP_PENDING` | Nothing yet: the handler finishes later with `mcp_call_complete()` (see [Deferred handlers](#deferred-handlers)). |
| anything else | An error: the one recorded with `mcp_call_fail()`, else `-32603` (Internal error). |

Handlers may run on several threads at once (the HTTP server has a pool of
workers), so they must be thread-safe with respect to the application's own
data. The `mcp_call` itself is used by one thread at a time.

## Tools

A tool is a name, a JSON Schema for its arguments, and a handler:

```c
static mcp_status forecast(mcp_call *call, void *user);

static mcp_status add_forecast_tool(mcp_server *srv)
{
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("forecast"); /* 1-128 of A-Z a-z 0-9 _ - . */
    t.title = MCP_STR("Weather forecast");
    t.description = MCP_STR("The forecast for a city, for up to 7 days");
    t.input_schema = MCP_STR("{\"type\":\"object\","
                             "\"properties\":{\"city\":{\"type\":\"string\"},"
                             "\"days\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":7}},"
                             "\"required\":[\"city\"]}");
    t.annotations.read_only = MCP_HINT_TRUE;  /* hints for the client; not enforced */
    t.annotations.open_world = MCP_HINT_TRUE; /* reaches an outside service */
    t.fn = forecast;
    t.user = NULL;
    return mcp_server_add_tool(srv, &t);
}
```

The definition is validated and copied, so it can live on the stack. An empty
`input_schema` means the tool takes no arguments. The schemas are passed to
clients as they are; libmcp does not validate arguments against them, so the
handler checks what it uses.

The handler reads the arguments with the [JSON functions](json.md):

```c
static mcp_status forecast(mcp_call *call, void *user)
{
    (void)user;
    const mcp_json *args = mcp_call_arguments(call); /* NULL if the client sent none */
    mcp_str city = MCP_STR("");
    int64_t days = 1;
    if (mcp_json_get_string(mcp_json_obj_get(args, MCP_STR("city")), &city) != MCP_OK) {
        /* A tool error: the model sees it and can correct the call. */
        mcp_status st = mcp_call_add_text(call, MCP_STR("`city` is required"));
        return st != MCP_OK ? st : mcp_call_set_tool_error(call, true);
    }
    const mcp_json *d = mcp_json_obj_get(args, MCP_STR("days"));
    if (d != NULL && (mcp_json_get_int64(d, &days) != MCP_OK || days < 1 || days > 7)) {
        mcp_status st = mcp_call_add_text(call, MCP_STR("`days` must be 1 to 7"));
        return st != MCP_OK ? st : mcp_call_set_tool_error(call, true);
    }
    char text[160];
    int n = snprintf(text, sizeof text, "%.*s: sunny for %d day(s)", (int)city.len, city.ptr,
                     (int)days);
    if (n < 0 || (size_t)n >= sizeof text) {
        return mcp_call_fail(call, MCP_RPC_INVALID_PARAMS, MCP_STR("city name too long"), NULL);
    }
    return mcp_call_add_text(call, (mcp_str){text, (size_t)n});
}
```

### Results

A tool result is a list of content blocks, optionally with structured
output:

- `mcp_call_add_text()` appends a text block.
- `mcp_call_add_content()` appends any block built with `mcp_call_builder()`:
  an image, audio, an embedded resource or a resource link.
- `mcp_call_set_structured()` sets `structuredContent`, a JSON value that
  matches the tool's `output_schema`. If the result has no content blocks,
  libmcp adds the value's text as one, as the specification recommends for
  older clients.

```c
static mcp_status current_conditions(mcp_call *call, void *user)
{
    (void)user;
    mcp_json_builder *b = mcp_call_builder(call); /* owned by the call */
    mcp_json_mut *out = mcp_json_mut_object(b);
    mcp_status st =
        mcp_json_mut_obj_put(b, out, MCP_STR("temperature"), mcp_json_mut_double(b, 21.5));
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, out, MCP_STR("conditions"),
                                  mcp_json_mut_string(b, MCP_STR("clear")));
    }
    if (st == MCP_OK) {
        st = mcp_call_set_structured(call, out);
    }
    /* A link the client can follow with resources/read. */
    mcp_json_mut *link = mcp_json_mut_parse(
        b, MCP_STR("{\"type\":\"resource_link\",\"uri\":\"weather://stations/42\","
                   "\"name\":\"station-42\",\"mimeType\":\"application/json\"}"));
    if (st == MCP_OK) {
        st = mcp_call_add_content(call, link); /* a NULL from a failed builder is reported here */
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
  `mcp_call_set_tool_error(call, true)`, and return `MCP_OK` (the snippets
  above return the setter's status, which is `MCP_OK`).
- **Protocol errors** are JSON-RPC errors and go to the client application.
  Use them when the request itself is wrong: `return mcp_call_fail(call,
  code, message, data)` with `MCP_RPC_INVALID_PARAMS` and the like. Any other
  status a handler returns becomes `-32603` (Internal error), with no
  details.

A tool that needs a client capability checks it with `mcp_call_require()`,
which records a `-32021` (missing capability) error when it is absent:

```c
static mcp_status needs_elicitation(mcp_call *call, void *user)
{
    (void)user;
    mcp_status st = mcp_call_require(call, MCP_CLIENT_CAP_ELICITATION_FORM);
    if (st != MCP_OK) {
        return st; /* the client gets -32021, naming the capability */
    }
    return mcp_call_add_text(call, MCP_STR("this client can show forms"));
}
```

## Resources

A resource is data the client reads by URI: a file, a database row, a
configuration. A static resource has one URI:

```c
static mcp_status read_readme(mcp_call *call, void *user)
{
    (void)user;
    /* mcp_call_name() is the URI that was read. */
    return mcp_call_add_resource_text(call, mcp_call_name(call), MCP_STR("text/markdown"),
                                      MCP_STR("# Weather server\n\nForecasts for any city.\n"));
}

static mcp_status read_logo(mcp_call *call, void *user)
{
    (void)user;
    static const unsigned char png[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' /* ... */};
    return mcp_call_add_resource_blob(call, mcp_call_name(call), MCP_STR("image/png"), png,
                                      sizeof png); /* sent base64-encoded */
}

static mcp_status add_resources(mcp_server *srv)
{
    mcp_resource_def r = MCP_RESOURCE_DEF_INIT;
    r.uri = MCP_STR("docs://readme");
    r.name = MCP_STR("readme");
    r.description = MCP_STR("What this server does");
    r.mime_type = MCP_STR("text/markdown");
    r.fn = read_readme;
    mcp_status st = mcp_server_add_resource(srv, &r);

    mcp_resource_def logo = MCP_RESOURCE_DEF_INIT;
    logo.uri = MCP_STR("images://logo.png");
    logo.name = MCP_STR("logo");
    logo.mime_type = MCP_STR("image/png");
    logo.cache = (mcp_cache_hint){86400000, MCP_CACHE_PUBLIC}; /* fresh for a day, for anyone */
    logo.has_cache = true;
    logo.fn = read_logo;
    if (st == MCP_OK) {
        st = mcp_server_add_resource(srv, &logo);
    }
    return st;
}
```

A read may return several contents (for example the files of a directory):
call the add functions once for each, each with its own URI.
`mcp_call_set_cache()` overrides the cache hint for one read.

### Resource templates

A template covers a family of URIs with an RFC 6570 URI template. Reads of
any matching URI go to its handler, which gets the variables with
`mcp_call_uri_var()`, percent-decoded:

```c
static mcp_status read_city(mcp_call *call, void *user)
{
    (void)user;
    mcp_str city;
    mcp_status st = mcp_call_uri_var(call, MCP_STR("city"), &city);
    if (st != MCP_OK) {
        return st;
    }
    char json[256];
    int n = snprintf(json, sizeof json, "{\"city\":\"%.*s\",\"forecast\":\"sunny\"}", (int)city.len,
                     city.ptr);
    if (n < 0 || (size_t)n >= sizeof json || memchr(city.ptr, '"', city.len) != NULL) {
        return mcp_call_fail(call, MCP_RPC_INVALID_PARAMS, MCP_STR("unsupported city name"), NULL);
    }
    return mcp_call_add_resource_text(call, mcp_call_name(call), MCP_STR("application/json"),
                                      (mcp_str){json, (size_t)n});
}

static mcp_status add_city_template(mcp_server *srv)
{
    mcp_resource_template_def t = MCP_RESOURCE_TEMPLATE_DEF_INIT;
    t.uri_template = MCP_STR("weather://cities/{city}");
    t.name = MCP_STR("city-forecast");
    t.mime_type = MCP_STR("application/json");
    t.fn = read_city;
    return mcp_server_add_resource_template(srv, &t);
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
static mcp_status prompt_trip(mcp_call *call, void *user)
{
    (void)user;
    mcp_str city = MCP_STR("");
    if (mcp_json_get_string(mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("city")), &city) !=
        MCP_OK) {
        return MCP_ERR_INTERNAL; /* cannot happen: the argument is required */
    }
    char text[256];
    int n = snprintf(text, sizeof text,
                     "I am travelling to %.*s next week. What should I pack, given the forecast?",
                     (int)city.len, city.ptr);
    if (n < 0 || (size_t)n >= sizeof text) {
        return mcp_call_fail(call, MCP_RPC_INVALID_PARAMS, MCP_STR("city name too long"), NULL);
    }
    mcp_status st = mcp_call_set_description(call, MCP_STR("Packing advice"));
    if (st == MCP_OK) {
        st = mcp_call_add_message_text(call, MCP_ROLE_USER, (mcp_str){text, (size_t)n});
    }
    return st;
}

static mcp_status add_trip_prompt(mcp_server *srv)
{
    static const mcp_prompt_arg args[] = {
        {MCP_STR_INIT("city"), MCP_STR_INIT("City"), MCP_STR_INIT("Where you are going"), true},
    };
    mcp_prompt_def p = MCP_PROMPT_DEF_INIT;
    p.name = MCP_STR("plan_trip");
    p.description = MCP_STR("Packing advice for a trip");
    p.args = args;
    p.arg_count = sizeof args / sizeof args[0];
    p.fn = prompt_trip;
    return mcp_server_add_prompt(srv, &p);
}
```

`mcp_call_add_message()` adds a message with any content block (an image, an
embedded resource) instead of text.

## Completions

One completion handler serves the arguments of every prompt and resource
template. It learns which argument is being typed and what has been typed so
far, and suggests values:

```c
static mcp_status complete_city(mcp_call *call, void *user)
{
    (void)user;
    static const char *const cities[] = {"Berlin", "Boston", "Brisbane", "Sofia", "Sydney"};
    mcp_str arg;
    mcp_str typed;
    mcp_call_completion_argument(call, &arg, &typed);
    if (!mcp_str_eq(arg, MCP_STR("city"))) {
        return MCP_OK; /* no suggestions */
    }
    /* mcp_call_name() is the prompt name or the URI template;
       mcp_call_completion_is_prompt() tells which. */
    for (size_t i = 0; i < sizeof cities / sizeof cities[0]; i++) {
        mcp_str c = mcp_str_from_cstr(cities[i]);
        if (typed.len <= c.len && memcmp(c.ptr, typed.ptr, typed.len) == 0) {
            mcp_status st = mcp_call_add_completion(call, c);
            if (st != MCP_OK) {
                return st;
            }
        }
    }
    return MCP_OK;
}

static mcp_status enable_completion(mcp_server *srv)
{
    return mcp_server_set_completion(srv, complete_city, NULL); /* declares `completions` */
}
```

At most 100 values are sent; past that, `hasMore` is set. For a large set,
`mcp_call_set_completion_total()` reports the total. `mcp_call_arguments()`
holds the arguments already chosen, for completions that depend on them.

## Progress and cancellation

A long handler reports progress, and stops when the client cancels:

```c
static mcp_status import_all(mcp_call *call, void *user)
{
    (void)user;
    const int steps = 10;
    for (int i = 1; i <= steps; i++) {
        if (mcp_call_is_cancelled(call)) {
            return MCP_OK; /* the response is dropped anyway */
        }
        /* ... one step of work ... */
        mcp_status st = mcp_call_progress(call, (double)i, (double)steps, MCP_STR("importing"));
        if (st != MCP_OK) {
            return st;
        }
    }
    return mcp_call_add_text(call, MCP_STR("imported 10 batches"));
}
```

Progress is sent only if the client asked for it (its request carried a
progress token); otherwise `mcp_call_progress()` does nothing. The progress
value must increase with every call. Pass a negative total when it is
unknown.

## Deferred handlers

A handler that cannot answer at once (it waits for a database, a remote
service or a worker thread) returns `MCP_PENDING` and keeps the `mcp_call`.
Later, on any thread, it builds the result and calls `mcp_call_complete()`
with the status it would have returned:

```c
/* The application's own work queue (not part of libmcp). */
void app_queue_push(void (*job)(void *arg), void *arg);

static void render_report(void *arg)
{
    mcp_call *call = arg;
    mcp_status st = MCP_OK;
    if (!mcp_call_is_cancelled(call)) {
        /* ... the slow part ... */
        st = mcp_call_add_text(call, MCP_STR("report ready"));
    }
    mcp_call_complete(call, st); /* sends the answer; the call is gone after this */
}

static mcp_status report(mcp_call *call, void *user)
{
    (void)user;
    app_queue_push(render_report, call);
    return MCP_PENDING;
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
| `mcp_call_get_kind()`, `mcp_call_name()` | What is being answered: the tool or prompt name, or the resource URI. |
| `mcp_call_arguments()`, `mcp_call_params()` | The arguments, and the raw `params`. |
| `mcp_call_protocol_version()` | The revision of the request. |
| `mcp_call_client_has()`, `mcp_call_client_capabilities()` | What the client declared it can do. |
| `mcp_call_client_info()` | The client's self-reported name and version: for logs, never for decisions about security. |
| `mcp_call_principal()`, `mcp_call_scopes()`, `mcp_call_has_scope()` | The authenticated caller and its scopes (see [Authorization](authorization.md)). |
| `mcp_call_meta()` | The request's `_meta`, for extension keys. |
| `mcp_call_trace_context()` | The OpenTelemetry trace context, to continue the caller's trace (see [Operating libmcp](operations.md#observability)). |

To add a member to the result that has no setter, such as an extension's
`_meta` key, use `mcp_call_set_result_field()`:

```c
static mcp_status with_meta(mcp_call *call, void *user)
{
    (void)user;
    mcp_json_builder *b = mcp_call_builder(call);
    mcp_json_mut *meta = mcp_json_mut_parse(b, MCP_STR("{\"com.example/region\":\"eu-west\"}"));
    mcp_status st = mcp_call_set_result_field(call, MCP_STR("_meta"), meta);
    return st != MCP_OK ? st : mcp_call_add_text(call, MCP_STR("done"));
}
```

## Changing what the server offers

Tools, resources, templates and prompts may be added and removed at any
time, also after `mcp_server_start()` and from any thread:

```c
static mcp_status toggle_beta_tool(mcp_server *srv, bool on, mcp_handler_fn fn)
{
    if (!on) {
        return mcp_server_remove_tool(srv, MCP_STR("beta_search"));
    }
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("beta_search");
    t.description = MCP_STR("Search (beta)");
    t.fn = fn;
    return mcp_server_add_tool(srv, &t);
}
```

Requests already running keep the entry they started with. To tell clients
about the change, set the list's bit in `mcp_server_options.list_changed`
(`MCP_LIST_TOOLS`, `MCP_LIST_PROMPTS`, `MCP_LIST_RESOURCES`): each change
then notifies the clients that subscribed (see
[Subscriptions](subscriptions.md)).

## Shutting down

A transport returns once it has stopped and its requests have completed
(`mcp_stdio_serve()` at the end of input, `mcp_http_server_run()` after
`mcp_http_server_stop()`). Then:

1. Make sure no deferred call is still open, and no worker still holds a
   call. With tasks, `mcp_server_cancel_tasks()` asks them to stop.
2. `mcp_server_destroy()`.
