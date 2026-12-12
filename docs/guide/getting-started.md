# Getting started

libmcp has two layers:

- **Engines** for servers (`mcp/server.h`) and clients (`mcp/client.h`). They
  implement the protocol and do no I/O: a server engine takes one message at
  a time and hands back what to send; a client engine builds messages and
  matches the answers to requests. They never start threads or sleep.
- **Transports** that move the messages: stdio and Streamable HTTP for
  servers (`mcp/stdio.h`, `mcp/http.h`), and stdio, Streamable HTTP and an
  in-memory pair for clients (`mcp/stdio.h`, `mcp/http_client.h`,
  `mcp/client.h`).

An application picks a transport and hands it the engine; the transport runs
the loop. When no built-in transport fits, the engines can be driven
directly (see [Transports](transports.md)).

## Building libmcp

Requirements: CMake 3.25 or later, a C17 compiler (GCC 9, Clang 10, MSVC 2022
or later) and, for the HTTP client, libcurl 7.68 or later. Ninja is
recommended.

```sh
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /opt/libmcp
```

The presets are listed in `CMakePresets.json`: `dev` (debug, tests,
warnings as errors), `release`, `shared`, the sanitizer presets `asan`,
`tsan` and `msan`, `fuzz`, `coverage`, and `msvc` for a Visual Studio
Developer Command Prompt. The build options are:

| Option | Default | Effect |
|---|---|---|
| `MCP_WITH_CURL` | `AUTO` | The Streamable HTTP client and the OAuth client, on libcurl. `AUTO` builds them if libcurl is found, `ON` requires it, `OFF` leaves them out: their functions then return `MCP_ERR_UNSUPPORTED`, and `MCP_HAS_HTTP_CLIENT` (in `mcp/config.h`) is 0. |
| `BUILD_SHARED_LIBS` | `OFF` | A shared library instead of a static one. |
| `MCP_BUILD_TESTS`, `MCP_BUILD_EXAMPLES`, `MCP_INSTALL` | on at top level | Off when libmcp is a subproject. |
| `MCP_ENABLE_HARDENING` | `ON` | Compiler and linker hardening flags. |
| `MCP_WARNINGS_AS_ERRORS` | `OFF` | `-Werror` or `/WX`. |

The HTTP server, the stdio transports and the OAuth loopback helper need no
dependency and are always built.

## Using it from a project

With CMake, after installing:

```cmake
find_package(mcp 0.1 REQUIRED)
target_link_libraries(app PRIVATE mcp::mcp)
```

Or as a subproject, from a checkout or with `FetchContent`:

```cmake
add_subdirectory(third_party/libmcp)
target_link_libraries(app PRIVATE mcp::mcp)
```

Without CMake: `pkg-config --cflags --libs mcp`.

Include `mcp/mcp.h` for everything, or only the headers you use.

## A first server

A server registers what it offers, then hands itself to a transport. This
one has a single tool and talks over stdio, as an MCP host launches local
servers:

```c
/* Answers a `tools/call` of "greet". */
static mcp_status greet(mcp_call *call, void *user)
{
    (void)user;
    mcp_str name = MCP_STR("world");
    const mcp_json *arg = mcp_json_obj_get(mcp_call_arguments(call), MCP_STR("name"));
    if (arg != NULL && mcp_json_get_string(arg, &name) != MCP_OK) {
        return mcp_call_fail(call, MCP_RPC_INVALID_PARAMS, MCP_STR("name must be a string"), NULL);
    }
    char text[128];
    int n = snprintf(text, sizeof text, "Hello, %.*s!", (int)name.len, name.ptr);
    if (n < 0 || (size_t)n >= sizeof text) {
        return mcp_call_fail(call, MCP_RPC_INVALID_PARAMS, MCP_STR("name too long"), NULL);
    }
    return mcp_call_add_text(call, (mcp_str){text, (size_t)n});
}

int main(void)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("greeter");
    o.info.version = MCP_STR("1.0.0");
    mcp_server *srv = NULL;
    mcp_status st = mcp_server_create(&o, &srv);

    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("greet");
    t.description = MCP_STR("Greets someone by name");
    t.input_schema =
        MCP_STR("{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}}}");
    t.fn = greet;
    if (st == MCP_OK) {
        st = mcp_server_add_tool(srv, &t);
    }
    if (st == MCP_OK) {
        st = mcp_server_start(srv);
    }
    if (st == MCP_OK) {
        st = mcp_stdio_serve(srv, NULL); /* until the client closes stdin */
    }
    mcp_server_destroy(srv);
    if (st != MCP_OK) {
        fprintf(stderr, "greeter: %s\n", mcp_status_str(st)); /* stdout carries the protocol */
        return 1;
    }
    return 0;
}
```

The same server answers over HTTP if `mcp_stdio_serve()` is replaced by the
built-in HTTP server (see [Transports](transports.md#the-built-in-http-server)).

To try it, run it under the example client, which launches a server and
exercises it:

```sh
./build/release/examples/stdio_client ./greeter
```

or register it with any MCP host as a stdio server.

## A first client

A client needs a transport, then sends requests and waits for them. This one
launches the server above and calls its tool:

```c
static int run_client(const char *server_path)
{
    const char *argv[] = {server_path, NULL};
    mcp_stdio_client_options so = MCP_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    mcp_status st = mcp_stdio_client_transport_create(&so, &tr);
    if (st != MCP_OK) {
        return 1;
    }

    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("greeter-client");
    o.info.version = MCP_STR("1.0.0");
    mcp_client *c = NULL;
    st = mcp_client_create(&o, &tr, &c); /* owns the transport from here, even on failure */

    mcp_client_request *rq = NULL;
    if (st == MCP_OK) {
        st = mcp_client_call_tool(c, MCP_STR("greet"), MCP_STR("{\"name\":\"Ada\"}"), NULL, &rq);
    }
    if (st == MCP_OK) {
        st = mcp_client_wait(rq); /* drives the transport until the answer is in */
    }
    if (st == MCP_OK) {
        /* {"content":[{"type":"text","text":"Hello, Ada!"}], ...} */
        const mcp_json *content =
            mcp_json_obj_get(mcp_client_request_result(rq), MCP_STR("content"));
        mcp_str text = MCP_STR("");
        if (mcp_json_get_string(mcp_json_obj_get(mcp_json_arr_get(content, 0), MCP_STR("text")),
                                &text) == MCP_OK) {
            printf("%.*s\n", (int)text.len, text.ptr);
        }
    }
    mcp_client_request_free(rq);
    mcp_client_destroy(c); /* closes the server's stdin and waits for it to exit */
    return st == MCP_OK ? 0 : 1;
}
```

## Conventions

Every header follows the same rules; knowing them makes the rest of the API
predictable.

- **Status codes.** A function that can fail returns `mcp_status` (`MCP_OK`
  on success) and is marked `MCP_NODISCARD`. `mcp_status_str()` names a code.
- **Strings** are UTF-8 slices, `mcp_str {ptr, len}`, not necessarily
  NUL-terminated. `MCP_STR("literal")` makes one from a literal,
  `mcp_str_from_cstr()` from a C string, and `MCP_STR_INIT("literal")` is the
  form for static initializers. Strings that go to the operating system or to
  libcurl (paths, URLs, command lines) are plain `const char *`.
- **Options structs** start with `struct_size` and are initialized with
  their `*_INIT` macro; then set the fields you need. This lets later
  versions add fields without breaking programs built against older headers.
  A struct that points to another one (such as `mcp_server_options.tasks`)
  is copied at create, so it can live on the stack.
- **Ownership.** Objects that act (servers, clients, transports, endpoints)
  are released with `*_destroy`; values (JSON documents, builders, requests)
  with `*_free`. Both accept NULL. Everything a handler reads through its
  call is borrowed for the call, and everything it builds belongs to the
  call: handlers never free anything.
- **Callbacks** get a `void *` that the application chose: `user` in options,
  `ctx` in structs that a transport implements.
- **Allocators.** Every allocation goes through an `mcp_allocator`; NULL
  means `malloc`, `realloc` and `free` (see
  [Operating libmcp](operations.md#memory)).
- **Threads.** A server engine may be used from many threads once started;
  a client is used from one thread at a time (see
  [Operating libmcp](operations.md#threads)).
