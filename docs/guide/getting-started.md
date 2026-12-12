# Getting started

libkamak has two layers:

- **Engines** for servers (`kamak/server.h`) and clients (`kamak/client.h`). They
  implement the protocol and do no I/O: a server engine takes one message at
  a time and hands back what to send; a client engine builds messages and
  matches the answers to requests. They never start threads or sleep.
- **Transports** that move the messages: stdio and Streamable HTTP for
  servers (`kamak/stdio.h`, `kamak/http.h`), and stdio, Streamable HTTP and an
  in-memory pair for clients (`kamak/stdio.h`, `kamak/http_client.h`,
  `kamak/client.h`).

An application picks a transport and hands it the engine; the transport runs
the loop. When no built-in transport fits, the engines can be driven
directly (see [Transports](transports.md)).

## Building libkamak

Requirements: CMake 3.25 or later, a C17 compiler (GCC 9, Clang 10, MSVC 2022
or later) and, for the HTTP client, libcurl 7.68 or later. Ninja is
recommended.

```sh
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /opt/libkamak
```

The presets are listed in `CMakePresets.json`: `dev` (debug, tests,
warnings as errors), `release`, `shared`, the sanitizer presets `asan`,
`tsan` and `msan`, `fuzz`, `coverage`, and `msvc` for a Visual Studio
Developer Command Prompt. The build options are:

| Option | Default | Effect |
|---|---|---|
| `KAMAK_WITH_CURL` | `AUTO` | The Streamable HTTP client and the OAuth client, on libcurl. `AUTO` builds them if libcurl is found, `ON` requires it, `OFF` leaves them out: their functions then return `KAMAK_ERR_UNSUPPORTED`, and `KAMAK_HAS_HTTP_CLIENT` (in `kamak/config.h`) is 0. |
| `BUILD_SHARED_LIBS` | `OFF` | A shared library instead of a static one. |
| `KAMAK_USE_SYSTEM_YYJSON` | `OFF` | Build against an installed yyjson (0.10.0 or later, through its CMake package or pkg-config) instead of the bundled copy. For distributions; the bundled copy is compiled with internal linkage, so it never clashes with an application's own yyjson. |
| `KAMAK_BUILD_TESTS`, `KAMAK_BUILD_EXAMPLES`, `KAMAK_INSTALL` | on at top level | Off when libkamak is a subproject. |
| `KAMAK_ENABLE_HARDENING` | `ON` | Compiler and linker hardening flags. |
| `KAMAK_WARNINGS_AS_ERRORS` | `OFF` | `-Werror` or `/WX`. |

The HTTP server, the stdio transports and the OAuth loopback helper need no
dependency and are always built.

## Using it from a project

With CMake, after installing:

```cmake
find_package(kamak 0.1 REQUIRED)
target_link_libraries(app PRIVATE kamak::kamak)
```

Or as a subproject, from a checkout or with `FetchContent`:

```cmake
add_subdirectory(third_party/libkamak)
target_link_libraries(app PRIVATE kamak::kamak)
```

Without CMake: `pkg-config --cflags --libs kamak`.

Include `kamak/kamak.h` for everything, or only the headers you use.

## A first server

A server registers what it offers, then hands itself to a transport. This
one has a single tool and talks over stdio, as an MCP host launches local
servers:

```c
/* Answers a `tools/call` of "greet". */
static kamak_status greet(kamak_call *call, void *user)
{
    (void)user;
    kamak_str name = KAMAK_STR("world");
    const kamak_json *arg = kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("name"));
    if (arg != NULL && kamak_json_get_string(arg, &name) != KAMAK_OK) {
        return kamak_call_fail(call, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("name must be a string"), NULL);
    }
    char text[128];
    int n = snprintf(text, sizeof text, "Hello, %.*s!", (int)name.len, name.ptr);
    if (n < 0 || (size_t)n >= sizeof text) {
        return kamak_call_fail(call, KAMAK_RPC_INVALID_PARAMS, KAMAK_STR("name too long"), NULL);
    }
    return kamak_call_add_text(call, (kamak_str){text, (size_t)n});
}

int main(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("greeter");
    o.info.version = KAMAK_STR("1.0.0");
    kamak_server *srv = NULL;
    kamak_status st = kamak_server_create(&o, &srv);

    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("greet");
    t.description = KAMAK_STR("Greets someone by name");
    t.input_schema =
        KAMAK_STR("{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}}}");
    t.fn = greet;
    if (st == KAMAK_OK) {
        st = kamak_server_add_tool(srv, &t);
    }
    if (st == KAMAK_OK) {
        st = kamak_server_start(srv);
    }
    if (st == KAMAK_OK) {
        st = kamak_stdio_serve(srv, NULL); /* until the client closes stdin */
    }
    kamak_server_destroy(srv);
    if (st != KAMAK_OK) {
        fprintf(stderr, "greeter: %s\n", kamak_status_str(st)); /* stdout carries the protocol */
        return 1;
    }
    return 0;
}
```

The same server answers over HTTP if `kamak_stdio_serve()` is replaced by the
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
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    kamak_status st = kamak_stdio_client_transport_create(&so, &tr);
    if (st != KAMAK_OK) {
        return 1;
    }

    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("greeter-client");
    o.info.version = KAMAK_STR("1.0.0");
    kamak_client *c = NULL;
    st = kamak_client_create(&o, &tr, &c); /* owns the transport from here, even on failure */

    kamak_client_request *rq = NULL;
    if (st == KAMAK_OK) {
        st = kamak_client_call_tool(c, KAMAK_STR("greet"), KAMAK_STR("{\"name\":\"Ada\"}"), NULL, &rq);
    }
    if (st == KAMAK_OK) {
        st = kamak_client_wait(rq); /* drives the transport until the answer is in */
    }
    if (st == KAMAK_OK) {
        /* {"content":[{"type":"text","text":"Hello, Ada!"}], ...} */
        const kamak_json *content =
            kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("content"));
        kamak_str text = KAMAK_STR("");
        if (kamak_json_get_string(kamak_json_obj_get(kamak_json_arr_get(content, 0), KAMAK_STR("text")),
                                &text) == KAMAK_OK) {
            printf("%.*s\n", (int)text.len, text.ptr);
        }
    }
    kamak_client_request_free(rq);
    kamak_client_destroy(c); /* closes the server's stdin and waits for it to exit */
    return st == KAMAK_OK ? 0 : 1;
}
```

## Conventions

Every header follows the same rules; knowing them makes the rest of the API
predictable.

- **Status codes.** A function that can fail returns `kamak_status` (`KAMAK_OK`
  on success) and is marked `KAMAK_NODISCARD`. `kamak_status_str()` names a code.
- **Strings** are UTF-8 slices, `kamak_str {ptr, len}`, not necessarily
  NUL-terminated. `KAMAK_STR("literal")` makes one from a literal,
  `kamak_str_from_cstr()` from a C string, and `KAMAK_STR_INIT("literal")` is the
  form for static initializers. Strings that go to the operating system or to
  libcurl (paths, URLs, command lines) are plain `const char *`.
- **Options structs** start with `struct_size` and are initialized with
  their `*_INIT` macro; then set the fields you need. This lets later
  versions add fields without breaking programs built against older headers.
  A struct that points to another one (such as `kamak_server_options.tasks`)
  is copied at create, so it can live on the stack.
- **Ownership.** Objects that act (servers, clients, transports, endpoints)
  are released with `*_destroy`; values (JSON documents, builders, requests)
  with `*_free`. Both accept NULL. Everything a handler reads through its
  call is borrowed for the call, and everything it builds belongs to the
  call: handlers never free anything.
- **Callbacks** get a `void *` that the application chose: `user` in options,
  `ctx` in structs that a transport implements.
- **Allocators.** Every allocation goes through an `kamak_allocator`; NULL
  means `malloc`, `realloc` and `free` (see
  [Operating libkamak](operations.md#memory)).
- **Threads.** A server engine may be used from many threads once started;
  a client is used from one thread at a time (see
  [Operating libkamak](operations.md#threads)).
