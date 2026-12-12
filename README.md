# libkamak: Model Context Protocol for C

[![CI](https://github.com/aoreshkov/libkamak/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/aoreshkov/libkamak/actions/workflows/ci.yml)
[![CodeQL](https://github.com/aoreshkov/libkamak/actions/workflows/codeql.yml/badge.svg?branch=main)](https://github.com/aoreshkov/libkamak/actions/workflows/codeql.yml)
[![OpenSSF Scorecard](https://api.scorecard.dev/projects/github.com/aoreshkov/libkamak/badge)](https://scorecard.dev/viewer/?uri=github.com/aoreshkov/libkamak)
[![License: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

> [!IMPORTANT]
> **Status: pre-alpha, no release yet.** Phases P0 to P4 of the [roadmap](docs/PLAN.md#9-phased-roadmap)
> are done. Authorization (P5) is implemented and awaits a third-party review. P6 is done except
> recording the ABI baseline at the first release. Community implementation of the
> [Model Context Protocol](https://modelcontextprotocol.io). Not an official MCP SDK.
> APIs will change until 1.0.

libkamak is a portable C library for building MCP servers and clients. It targets
protocol revision **2026-07-28** (stateless) and also supports **2025-11-25** peers
(dual-era).

Design goals (see [docs/PLAN.md](docs/PLAN.md)):

- **I/O-free protocol engine.** Bytes in, bytes out. Works with any event loop, thread pool or transport.
- **Portable C.** Public headers are C11 and work from C++11 on; the implementation is C17. The core has no OS dependencies.
- **Secure by default.** Strict parsing, resource limits on all untrusted input, fuzzed continuously, hardened builds.
- **Small, permissive dependencies.** Vendored yyjson; optional libcurl for the HTTP client.

## What exists today

| Component | Header | Status |
|---|---|---|
| Status codes, strings, UTF-8 validation, allocators, arenas | `kamak/core.h` | done |
| JSON read/build (strict RFC 8259 + I-JSON, limits) | `kamak/json.h` | done |
| Server engine: discover, tools, resources, templates, prompts, completion, progress, logging, multi round-trip requests, `subscriptions/listen`, runtime list changes | `kamak/server.h` | done |
| stdio transport | `kamak/stdio.h` | done |
| Streamable HTTP: framework-neutral adapter and built-in HTTP/1.1 server | `kamak/http.h` | done |
| Client engine: `_meta`, version retry, multi round-trip input callbacks, cache, `x-mcp-header`, subscriptions, cancellation; in-memory and stdio (process spawn) transports | `kamak/client.h`, `kamak/stdio.h` | done (P3) |
| Streamable HTTP client on libcurl (optional), with a fallback to HTTP+SSE (2024-11-05) servers | `kamak/http_client.h` | done (P3; fallback P6) |
| 2025-11-25 peers: server sessions (stdio, HTTP `Mcp-Session-Id`, GET stream), input requests as server-to-client requests, client era probe and `initialize` fallback, SSE resumption | `kamak/server.h`, `kamak/client.h`, `kamak/http.h` | done (P4) |
| Authorization: resource server (Protected Resource Metadata, Bearer challenges, a verify callback); OAuth 2.1 client (discovery, PKCE, CIMD, Dynamic Client Registration, step-up, refresh, token store callbacks) on libcurl; loopback redirect helper and browser launcher | `kamak/auth.h`, `kamak/oauth.h` | done (P5), review pending |
| OpenTelemetry trace context in `_meta` and extension `_meta` members; deprecated protocol features flagged at compile time (`KAMAK_DEPRECATED`) and at run time (`on_deprecation` hooks) | `kamak/protocol.h`, `kamak/server.h`, `kamak/client.h` | done (P6) |
| Client driven from an external event loop: `kamak_client_poll_fds` reports the descriptors (or Windows handles) and the next deadline | `kamak/client.h` | done (P6) |
| Server-side SSE stream resumption for sessions: with `sse_replay_bytes`, response streams and the session's GET stream keep their latest events and replay them on `Last-Event-ID` | `kamak/http.h` | done (P6) |
| Tasks extension (`io.modelcontextprotocol/tasks`): tools that run as tasks, `tasks/get`, `tasks/update`, `tasks/cancel`, input requests, TTL expiry, principal binding; the client follows tasks to their result; `notifications/tasks` | `kamak/server.h`, `kamak/client.h` | done (P6) |

Conformance with the [MCP conformance suite](https://github.com/modelcontextprotocol/conformance)
(`tests/conformance/`, CI jobs `conformance` and `conformance-client`):

- Server, `--requirements 2026-07-28`: all 50 scenarios pass, the Tasks extension's included.
- Server, `--requirements 2025-11-25`: all 33 scenarios pass.
- Client: with `examples/everything_client`, all 11 core scenarios of both revisions pass (7 for
  2026-07-28, 4 for 2025-11-25), and so do the 39 authorization scenarios outside the extensions
  (25 for 2026-07-28, 14 for 2025-11-25).

## Documentation

- [User guide](docs/guide/README.md): building servers and clients, one feature at a time.
- [API reference](https://aoreshkov.github.io/libkamak/) for `main`: every public declaration is
  documented in its header. To build it locally into `build/docs/html`:
  `mkdir -p build/docs && doxygen docs/api/Doxyfile`.
- [Deploying a libkamak HTTP server](docs/DEPLOYMENT.md) behind a reverse proxy.
- [Versioning and compatibility](docs/VERSIONING.md).

## Building

Requirements: CMake ≥ 3.25, a C17 compiler (GCC ≥ 9, Clang ≥ 10, MSVC 2022), Ninja (recommended).
The tests need nothing else.

```sh
cmake --preset dev          # Debug, tests, fuzz replays, -Werror
cmake --build --preset dev
ctest --preset dev
```

Other presets: `release`, `shared`, `asan` (ASan+UBSan), `tsan`, `msan`, `fuzz` (Clang libFuzzer),
`coverage`, `msvc` (from a Visual Studio Developer Command Prompt).

### Using the library

```cmake
find_package(kamak 0.1 REQUIRED)
target_link_libraries(app PRIVATE kamak::kamak)
```

or `pkg-config --cflags --libs kamak`.

```c
#include <kamak/kamak.h>

kamak_json_doc *doc = NULL;
kamak_json_error err;
if (kamak_json_parse(buf, len, NULL /* default limits */, NULL /* malloc */, &doc, &err) != KAMAK_OK) {
    fprintf(stderr, "bad JSON at %zu: %s\n", err.offset, err.message);
}
```

### A server over HTTP

```c
static kamak_status hello(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, KAMAK_STR("Hello from C"));
}

int main(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("hello");
    o.info.version = KAMAK_STR("1.0.0");
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return 1;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("hello");
    t.fn = hello;
    kamak_status st = kamak_server_add_tool(srv, &t);
    if (st == KAMAK_OK) {
        st = kamak_server_start(srv);
    }
    kamak_http_server_options h = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    h.port = 3001; /* http://127.0.0.1:3001/mcp */
    if (st == KAMAK_OK) {
        st = kamak_http_serve(srv, &h);
    }
    kamak_server_destroy(srv);
    return st == KAMAK_OK ? 0 : 1;
}
```

Run it behind a reverse proxy in production; see [docs/DEPLOYMENT.md](docs/DEPLOYMENT.md).

### Examples

Each example in [`examples/`](examples) is one short, commented program, built with the library.
The self-contained ones also run as tests.

| Example | Shows |
| --- | --- |
| [`hello_stdio_server`](examples/hello_stdio_server/main.c) | A server over stdio: tools (text, structured output, tool errors), elicitation as a multi round-trip request, progress, a resource, a resource template, a prompt, completions |
| [`stdio_client`](examples/stdio_client/main.c) | A client that launches a server: lists and calls tools, answers an elicitation, follows progress, reads a resource, gets a prompt, asks for completions |
| [`http_server`](examples/http_server/main.c) | The built-in Streamable HTTP server, graceful stop on a signal, resource update notifications, and OAuth bearer-token protection with a per-tool scope |
| [`http_client`](examples/http_client/main.c) | A Streamable HTTP client (libcurl), with OAuth authorization in the browser through the loopback redirect helper |
| [`tasks`](examples/tasks/main.c) | The Tasks extension: a tool that answers with a task and finishes it on a worker thread, and a client that follows it |
| [`subscriptions`](examples/subscriptions/main.c) | `subscriptions/listen`: a resource update and a tool list change reaching a client |
| [`everything_server`](examples/everything_server/main.c), [`everything_client`](examples/everything_client/main.c) | The conformance fixtures: every feature, in the shapes the conformance suite asks for |

## Conventions

- Fallible functions return `kamak_status` and are `KAMAK_NODISCARD`.
- Strings are `kamak_str {ptr, len}` slices, UTF-8, validated on input.
- Every allocation goes through an injectable `kamak_allocator`.
- Option structs begin with `struct_size` and are initialised with `*_INIT` macros (ABI-stable growth).
- No global state, no hidden threads: the engine never starts threads; the built-in HTTP
  server runs its event loop on the calling thread plus the worker threads you configure.

## Specification

Vendored schemas live in [`spec/`](spec/) and are refreshed with `spec/update.sh`
(the pinned commit is recorded in `spec/VERSIONS`).

## Contributing and security

See [CONTRIBUTING.md](CONTRIBUTING.md), [SECURITY.md](SECURITY.md) and
[CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md). Report vulnerabilities [privately](https://github.com/aoreshkov/libkamak/security/advisories/new), never in public issues.

## Licence

Code: [Apache-2.0](LICENSE). Documentation: [CC-BY-4.0](LICENSES/CC-BY-4.0.txt), except the code of conduct
(CC-BY-SA-4.0, from the Contributor Covenant). Vendored MCP
specification files: [spec/LICENSE](spec/LICENSE). Third-party notices: [NOTICE](NOTICE).
Changes are recorded in [CHANGELOG.md](CHANGELOG.md).
