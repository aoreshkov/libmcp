# libmcp: Model Context Protocol for C

[![CI](https://github.com/aoreshkov/libmcp/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/aoreshkov/libmcp/actions/workflows/ci.yml)
[![CodeQL](https://github.com/aoreshkov/libmcp/actions/workflows/codeql.yml/badge.svg?branch=main)](https://github.com/aoreshkov/libmcp/actions/workflows/codeql.yml)
[![OpenSSF Scorecard](https://api.scorecard.dev/projects/github.com/aoreshkov/libmcp/badge)](https://scorecard.dev/viewer/?uri=github.com/aoreshkov/libmcp)
[![License: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

> [!IMPORTANT]
> **Status: pre-alpha, no release yet.** Phases P0 to P4 of the [roadmap](docs/PLAN.md#9-phased-roadmap)
> are done. Authorization (P5) is implemented and awaits a third-party review. P6 is done except
> recording the ABI baseline at the first release. Community implementation of the
> [Model Context Protocol](https://modelcontextprotocol.io). Not an official MCP SDK.
> APIs will change until 1.0.

libmcp is a portable C library for building MCP servers and clients. It targets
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
| Status codes, strings, UTF-8 validation, allocators, arenas | `mcp/core.h` | done |
| JSON read/build (strict RFC 8259 + I-JSON, limits) | `mcp/json.h` | done |
| Server engine: discover, tools, resources, templates, prompts, completion, progress, logging, multi round-trip requests, `subscriptions/listen`, runtime list changes | `mcp/server.h` | done |
| stdio transport | `mcp/stdio.h` | done |
| Streamable HTTP: framework-neutral adapter and built-in HTTP/1.1 server | `mcp/http.h` | done |
| Client engine: `_meta`, version retry, multi round-trip input callbacks, cache, `x-mcp-header`, subscriptions, cancellation; in-memory and stdio (process spawn) transports | `mcp/client.h`, `mcp/stdio.h` | done (P3) |
| Streamable HTTP client on libcurl (optional), with a fallback to HTTP+SSE (2024-11-05) servers | `mcp/http_client.h` | done (P3; fallback P6) |
| 2025-11-25 peers: server sessions (stdio, HTTP `Mcp-Session-Id`, GET stream), input requests as server-to-client requests, client era probe and `initialize` fallback, SSE resumption | `mcp/server.h`, `mcp/client.h`, `mcp/http.h` | done (P4) |
| Authorization: resource server (Protected Resource Metadata, Bearer challenges, a verify callback); OAuth 2.1 client (discovery, PKCE, CIMD, Dynamic Client Registration, step-up, refresh, token store callbacks) on libcurl; loopback redirect helper and browser launcher | `mcp/auth.h`, `mcp/oauth.h` | done (P5), review pending |
| OpenTelemetry trace context in `_meta` and extension `_meta` members; deprecated protocol features flagged at compile time (`MCP_DEPRECATED`) and at run time (`on_deprecation` hooks) | `mcp/protocol.h`, `mcp/server.h`, `mcp/client.h` | done (P6) |
| Client driven from an external event loop: `mcp_client_poll_fds` reports the descriptors (or Windows handles) and the next deadline | `mcp/client.h` | done (P6) |
| Server-side SSE stream resumption for sessions: with `sse_replay_bytes`, response streams and the session's GET stream keep their latest events and replay them on `Last-Event-ID` | `mcp/http.h` | done (P6) |
| Tasks extension (`io.modelcontextprotocol/tasks`): tools that run as tasks, `tasks/get`, `tasks/update`, `tasks/cancel`, input requests, TTL expiry, principal binding; the client follows tasks to their result; `notifications/tasks` | `mcp/server.h`, `mcp/client.h` | done (P6) |

Conformance with the [MCP conformance suite](https://github.com/modelcontextprotocol/conformance)
(`tests/conformance/`, CI jobs `conformance` and `conformance-client`):

- Server, `--requirements 2026-07-28`: all 50 scenarios pass, the Tasks extension's included.
- Server, `--requirements 2025-11-25`: all 33 scenarios pass.
- Client: with `examples/everything_client`, all 11 core scenarios of both revisions pass (7 for
  2026-07-28, 4 for 2025-11-25), and so do the 39 authorization scenarios outside the extensions
  (25 for 2026-07-28, 14 for 2025-11-25).

## Documentation

- [User guide](docs/guide/README.md): building servers and clients, one feature at a time.
- [API reference](https://aoreshkov.github.io/libmcp/) for `main`: every public declaration is
  documented in its header. To build it locally into `build/docs/html`:
  `mkdir -p build/docs && doxygen docs/api/Doxyfile`.
- [Deploying a libmcp HTTP server](docs/DEPLOYMENT.md) behind a reverse proxy.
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
find_package(mcp 0.1 REQUIRED)
target_link_libraries(app PRIVATE mcp::mcp)
```

or `pkg-config --cflags --libs mcp`.

```c
#include <mcp/mcp.h>

mcp_json_doc *doc = NULL;
mcp_json_error err;
if (mcp_json_parse(buf, len, NULL /* default limits */, NULL /* malloc */, &doc, &err) != MCP_OK) {
    fprintf(stderr, "bad JSON at %zu: %s\n", err.offset, err.message);
}
```

### A server over HTTP

```c
static mcp_status hello(mcp_call *call, void *user)
{
    (void)user;
    return mcp_call_add_text(call, MCP_STR("Hello from C"));
}

int main(void)
{
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    o.info.name = MCP_STR("hello");
    o.info.version = MCP_STR("1.0.0");
    mcp_server *srv = NULL;
    if (mcp_server_create(&o, &srv) != MCP_OK) {
        return 1;
    }
    mcp_tool_def t = MCP_TOOL_DEF_INIT;
    t.name = MCP_STR("hello");
    t.fn = hello;
    mcp_status st = mcp_server_add_tool(srv, &t);
    if (st == MCP_OK) {
        st = mcp_server_start(srv);
    }
    mcp_http_server_options h = MCP_HTTP_SERVER_OPTIONS_INIT;
    h.port = 3001; /* http://127.0.0.1:3001/mcp */
    if (st == MCP_OK) {
        st = mcp_http_serve(srv, &h);
    }
    mcp_server_destroy(srv);
    return st == MCP_OK ? 0 : 1;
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

- Fallible functions return `mcp_status` and are `MCP_NODISCARD`.
- Strings are `mcp_str {ptr, len}` slices, UTF-8, validated on input.
- Every allocation goes through an injectable `mcp_allocator`.
- Option structs begin with `struct_size` and are initialised with `*_INIT` macros (ABI-stable growth).
- No global state, no hidden threads: the engine never starts threads; the built-in HTTP
  server runs its event loop on the calling thread plus the worker threads you configure.

## Specification

Vendored schemas live in [`spec/`](spec/) and are refreshed with `spec/update.sh`
(the pinned commit is recorded in `spec/VERSIONS`).

## Contributing and security

See [CONTRIBUTING.md](CONTRIBUTING.md), [SECURITY.md](SECURITY.md) and
[CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md). Report vulnerabilities [privately](https://github.com/aoreshkov/libmcp/security/advisories/new), never in public issues.

## Licence

Code: [Apache-2.0](LICENSE). Documentation: [CC-BY-4.0](LICENSES/CC-BY-4.0.txt), except the code of conduct
(CC-BY-SA-4.0, from the Contributor Covenant). Vendored MCP
specification files: [spec/LICENSE](spec/LICENSE). Third-party notices: [NOTICE](NOTICE).
Changes are recorded in [CHANGELOG.md](CHANGELOG.md).
