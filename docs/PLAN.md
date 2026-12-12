# MCP C SDK: Implementation Plan

Status: draft v2, 2026-12-05 (owner decisions recorded in §11, last 2026-12-12). Progress (§12) updated 2026-12-12: P0–P4 verified in CI (P2's 24 CPU-hours of HTTP fuzzing reached 2026-12-12, with no findings); P5 implemented (the independent auth review remains); two whole-project reviews done and fixed; P6 done except recording the ABI baseline at the first release (Tasks extension, OpenTelemetry trace context, deprecation reporting, API review, per-feature examples, API reference and ABI check, external event loops, SSE stream replay, a user guide, the API reference on GitHub Pages); P7 not started.
Project: repo `libkamak` (github.com/aoreshkov/libkamak), library `libkamak`, CMake package `kamak`, licence Apache-2.0. Community implementation and candidate official SDK
Target spec: **MCP 2026-07-28** (current), with dual-era support for **2025-11-25** (legacy)
Target quality bar: **SEP-1730 Tier 2 at 1.0, then Tier 1**

---

## 1. Where the protocol is today, and what that means for a C SDK

The 2026-07-28 revision is the largest change since MCP launched. The SDK should be designed around it, with legacy support added as an adapter. It should not be a 2025-era SDK with stateless support patched on.

| 2026-07-28 change | Effect on the design |
|---|---|
| `initialize`/`initialized` handshake and `Mcp-Session-Id` removed. Every request carries `_meta["io.modelcontextprotocol/protocolVersion"]`, `.../clientCapabilities` and (SHOULD) `.../clientInfo` | The server core can be a **pure, stateless request→response function**. That suits C well: a sans-I/O engine with no per-connection state, which is easy to fuzz and to scale horizontally. |
| `server/discover` (servers MUST implement) | Replaces `initialize` as the way to discover capabilities and versions. The client uses it to probe which era a server speaks. |
| **Multi Round-Trip Requests (MRTR)**: `tools/call`, `prompts/get` and `resources/read` may return `resultType: "input_required"` with `inputRequests` + opaque `requestState`. The client retries with a new id and sends `inputResponses` | Servers never issue JSON-RPC requests to clients, so the engine needs no bidirectional request matching. Handlers are written **once, in MRTR style**. The legacy adapter converts MRTR into real server→client requests for 2025-11-25 peers. |
| `requestState` is attacker-controlled | Ship a built-in **AEAD sealer**: bind the state to the principal, a TTL, the method and a digest of the params. Make it pluggable. |
| Every result has `resultType` (absent ⇒ `"complete"`) | Handled centrally in the result encoder. |
| `subscriptions/listen` replaces the GET stream and `resources/subscribe`/`unsubscribe` | Long-lived SSE stream; notifications tagged with `io.modelcontextprotocol/subscriptionId`. |
| `ping`, `logging/setLevel`, `notifications/roots/list_changed`, SSE resumability (`Last-Event-ID`) removed. Log level travels per request in `_meta["io.modelcontextprotocol/logLevel"]` | Less transport machinery: no event store and no replay buffer. |
| Streamable HTTP requires `MCP-Protocol-Version`, `Mcp-Method`, `Mcp-Name` (for tools/call, resources/read, prompts/get) and `Mcp-Param-*` (from the `x-mcp-header` schema annotation). Header values must match the body (`-32020 HeaderMismatch`). Non-ASCII values use `=?base64?…?=` | A dedicated header codec and validator, and a fuzz target. |
| `CacheableResult`: `ttlMs` and `cacheScope` required on discover/list/read results | Set when an item is registered on the server. The client cache follows them. |
| Error-code partition: `-32020..-32099` reserved for MCP (`-32020` HeaderMismatch, `-32021` MissingRequiredClientCapability, `-32022` UnsupportedProtocolVersion). Resource-not-found is now `-32602`. Never emit `-32002` or `-32042` | One `kamak_errc` enum that is version-aware. |
| Tasks moved to the `io.modelcontextprotocol/tasks` extension. Extensions are negotiated through `capabilities.extensions` | Extension modules are optional, behind a registry of extension hooks. |
| Roots, Sampling, Logging and HTTP+SSE are **deprecated** (12-month minimum window). DCR is deprecated in favour of CIMD | Still implement them (sampling and elicitation are required on the Tier 1 roadmap) and mark them `KAMAK_DEPRECATED` in headers. The SDK must surface deprecations to users, which is a Tier 1 obligation. |
| Tool `inputSchema`/`outputSchema` may use any JSON Schema 2020-12 keywords. `structuredContent` may be any JSON value | The SDK passes schemas through as opaque JSON. Optional validation goes through a hook. |
| OTel `_meta` keys: `traceparent`, `tracestate`, `baggage` | Exposed on the request context. The SDK does not depend on OpenTelemetry. |

**Era detection (client):**
- stdio: send `server/discover` first. On a non-modern error, fall back to `initialize`.
- HTTP: send a modern request first. On a `400` with an unrecognised body, fall back.
- Cache the result per server process or origin.

**Dual-era server:** a request with modern `_meta` is handled statelessly. A request that starts with `initialize` creates a legacy session scoped to the stdio process or HTTP session.

---

## 2. Goals and non-goals

**Goals**
1. A complete, spec-conformant MCP **server and client** library in portable C.
2. **100% of the conformance suite** for the `2025-11-25,2026-07-28` requirement sets (Tier 1 bar). Required for 1.0: at least 80%.
3. Embeddable anywhere C runs:
   - Linux (glibc, musl), macOS, Windows (MSVC, clang-cl, MinGW), FreeBSD;
   - 1.0 targets hosted platforms only. `src/core`, `src/jsonrpc`, `src/protocol` and the engines must make no OS calls (enforced by a CI job that compiles them with `-ffreestanding`), so a freestanding or RTOS port stays possible later.
4. Integrates with the host's I/O. The SDK owns no threads and no event loop unless asked to.
5. Secure by default. Fuzzed continuously.

**Non-goals for 1.0**
- TLS, HTTP/2 or direct internet exposure in the built-in server. The built-in HTTP/1.1 server is production-grade for plain HTTP behind a reverse proxy (nginx, Caddy, Envoy) that terminates TLS. Users who need more can use the adapter API with their own server.
- A freestanding or RTOS build (the door stays open; see Goal 3).
- JWT and JWKS validation. Token verification is a callback; an optional helper module can follow later.
- JSON Schema validation of tool arguments. This is a hook, not built in.
- The deprecated legacy HTTP+SSE (2024-11-05) transport on the server side. The client side gets fallback support only.
- MCP Apps (`io.modelcontextprotocol/ui`) and other non-required extensions, apart from Tasks.

---

## 3. Language, toolchain and engineering baseline

| Area | Decision | Rationale |
|---|---|---|
| Language (implementation) | **C17**, with C23 features behind macros (`[[nodiscard]]`, `ckd_add`, `memset_explicit`, `nullptr`) | C23 (ISO/IEC 9899:2024) is the default in GCC 15 and Clang 18+, but MSVC and embedded compilers lag. Feature macros give C23 safety where available. |
| Language (public headers) | **C11-compatible**, consumable from C++ (`extern "C"`), with no VLAs, no `_Generic` in the API and no compiler-specific types | Widest consumer base. Makes FFI bindings (Zig, Rust, Swift) easy. |
| Build | **CMake ≥ 3.25** with `CMakePresets.json`. Exports `kamak::kamak` targets, `find_package(mcp)` and a `pkg-config` file. vcpkg/Conan ports after 1.0 | De-facto standard for C libraries. Presets give the same CI and local commands. |
| Dependencies | Vendored and pinned: **yyjson** (MIT) for JSON and **Monocypher** (CC0/BSD-2) for AEAD, BLAKE2 and SHA-512. Optional system library: **libcurl** (HTTP client: TLS, proxies, HTTP/2; also used for OAuth). The HTTP/1.1 server is **written in-house** (`KAMAK_WITH_HTTP_SERVER`), with no dependency | Small, auditable, permissive licences, compatible with Apache-2.0. Each optional dependency is behind a `KAMAK_WITH_*` option. A published dependency-update policy is required for Tiers 1 and 2. |
| Warnings | `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wcast-qual -Wvla -Wformat=2 -Wimplicit-fallthrough`. `/W4 /permissive-` on MSVC. `-Werror` in CI | |
| Hardening | `_FORTIFY_SOURCE=3`, `-fstack-protector-strong`, `-fstack-clash-protection`, `-fcf-protection` / `-mbranch-protection=standard`, PIE, `-Wl,-z,relro,-z,now`, `-fvisibility=hidden` | Follows the OpenSSF *Compiler Options Hardening Guide for C and C++*. |
| Analysis | clang-tidy (bugprone, cert, security, performance, readability subsets), cppcheck, CodeQL, scan-build, clang-format (checked in CI) | |
| Dynamic checks | ASan+UBSan, TSan, MSan (Clang presets). Valgrind once a week | |
| Fuzzing | libFuzzer targets in CI (short runs), then **OSS-Fuzz** integration | Every parser of untrusted bytes gets a fuzz target (§8). |
| Tests | `utest.h` (header-only, MSVC-friendly) for unit tests. Golden JSON wire tests. Schema validation of every emitted message against the vendored `schema.json` (test-only C validator for the draft 2020-12 subset the schemas use, `tests/support/schema_check.c`; fails closed on any other keyword). The official conformance suite | |
| Coverage | Clang source-based coverage read with llvm-cov (`scripts/coverage.sh`, CI job `coverage`, lcov artifact). Gate: ≥ 85% of lines in `src/` | llvm-cov counts more lines than gcov: on 2026-12-06 it gave 86.7% where gcovr gave 89.2%. Coverage figures in §9 before that date are from gcovr. |
| Supply chain | OpenSSF Scorecard, pinned Action SHAs, Dependabot, Sigstore-signed release tarballs, SPDX SBOM, reproducible builds (`SOURCE_DATE_EPOCH`), SECURITY.md with a private advisory process | |
| Versioning | SemVer. ABI tracked with `abi-compliance-checker`/`libabigail` in CI. SONAME bumps only on a major version. Symbol versioning on ELF | Tier 1 and 2 require clear versioning and a documented breaking-change policy. |

---

## 4. Architecture

```
            ┌────────────────────────── application ───────────────────────────┐
            │ tool/resource/prompt handlers         client callbacks (elicit,  │
            │ (MRTR-style, era-agnostic)            sample, roots, auth UI)     │
            └──────────────┬──────────────────────────────────┬────────────────┘
                     kamak_server API                      kamak_client API
            ┌──────────────┴──────────────┐    ┌──────────────┴──────────────┐
            │ server engine (sans-I/O)    │    │ client engine (sans-I/O)    │
            │  • _meta validation         │    │  • _meta injection          │
            │  • registry + dispatch      │    │  • era probe + cache        │
            │  • MRTR + state sealer      │    │  • MRTR retry loop          │
            │  • legacy-era adapter       │    │  • result cache (ttlMs)     │
            │  • extension hooks          │    │  • x-mcp-header validation  │
            └──────────────┬──────────────┘    └──────────────┬──────────────┘
            ┌──────────────┴─────────────────────────────────┴───────────────┐
            │ protocol layer: typed builders/accessors, method + _meta names,  │
            │ error codes, resultType, CacheableResult, version table          │
            ├──────────────────────────────────────────────────────────────────┤
            │ JSON-RPC 2.0 layer: parse/classify/encode, id handling, limits   │
            ├──────────────────────────────────────────────────────────────────┤
            │ core: allocator, arena, kamak_str/buf, errors, utf8, base64,       │
            │ uri-template (RFC 6570), json facade over yyjson, crypto facade  │
            └──────────────────────────────────────────────────────────────────┘
   transports (thin drivers, all optional):
     stdio (server+client) │ Streamable HTTP server adapter (+built-in HTTP/1.1 server)
     Streamable HTTP client (libcurl multi) │ in-memory (tests) │ legacy SSE client fallback
   auth (optional): resource-server helpers (RFC 9728 PRM, WWW-Authenticate)
                    OAuth 2.1 client (PKCE S256, RFC 8414/OIDC discovery, CIMD, RFC 8707, RFC 9207)
   extensions (optional): io.modelcontextprotocol/tasks
```

### 4.1 Key design principle: a sans-I/O engine

The engines never read sockets, spawn threads or sleep. Transports feed them bytes and metadata, and drain their output:

```c
/* Server: one inbound message in, a stream of outbound messages through a sink.
   Request-scoped notifications (progress, log) come first; exactly one final
   response comes last. Stateless for modern-era requests. */
kamak_status kamak_server_dispatch(kamak_server *srv,
                               const kamak_inbound *in,   /* bytes + transport facts: headers, principal, session */
                               const kamak_sink *sink);   /* vtable: send(), done() */
```

Results:
- stdio, HTTP and in-memory transports are each about 300–800 lines and test independently;
- users can plug the server into nginx, h2o, libuv, their own epoll loop or an RTOS UART;
- fuzzing the engine is trivial: bytes in, assertions on bytes out.

The client engine mirrors this: `kamak_client_*` calls produce outbound messages through a transport vtable, and the transport pushes inbound bytes back. There is no event-loop integration yet (§12): a program drives its client with `kamak_client_poll()`, or blocks in `kamak_client_wait()` until one request has finished.

### 4.2 Concurrency model

- After `kamak_server_start()`, the `kamak_server` registry changes only through an RCU-style swap that emits list_changed. `kamak_server_dispatch` is therefore **reentrant and safe to call from any number of threads at once**. That fits the stateless spec.
- **Asynchronous handlers:**
  - a handler may return `KAMAK_PENDING` and keep its `kamak_call`;
  - it later calls `kamak_call_complete(call, status)` from any thread;
  - this enables thread pools and async I/O without the SDK owning threads.
- Cancellation: `kamak_call_is_cancelled()`. It is fed by `notifications/cancelled` on stdio and by stream closure on HTTP.
- `kamak_client` objects are **not** internally synchronised. Document "one thread at a time per client", as libcurl does with easy handles.
- Atomics come from compiler intrinsics (`src/core/atomic.h`), because MSVC's C11 atomics are still experimental. There are no global mutable variables, so there is no global init function.

### 4.3 MRTR and the legacy adapter (the subtle part)

A handler asks for input by returning `KAMAK_INPUT_REQUIRED` after filling input requests and optional state:

```c
static kamak_status book_flight(kamak_call *call, void *user)
{
    const kamak_json *confirmed = kamak_call_input_response(call, KAMAK_STR("confirm"));
    if (confirmed == NULL) {
        if (!kamak_call_client_has(call, KAMAK_CLIENT_CAP_ELICITATION_FORM)) {
            kamak_status st = kamak_call_set_tool_error(call, true);
            return st != KAMAK_OK ? st
                                : kamak_call_add_text(call, KAMAK_STR("this client cannot ask its user"));
        }
        kamak_json_mut *schema = kamak_json_mut_parse(kamak_call_builder(call), KAMAK_STR(CONFIRM_SCHEMA));
        kamak_status st = kamak_call_request_elicitation(call, KAMAK_STR("confirm"),
                                                     KAMAK_STR("Book this flight?"), schema);
        if (st == KAMAK_OK) {
            st = kamak_call_set_state(call, &quote, sizeof quote); /* sealed by the engine */
        }
        return st == KAMAK_OK ? KAMAK_INPUT_REQUIRED : st;
    }
    /* confirmed is the client's ElicitResult; kamak_call_state() gives the verified, unsealed quote */
    ...
}
```

- **Modern era:** the engine emits `resultType:"input_required"` with `inputRequests` and the **sealed** `requestState`. On the client's retry it:
  - verifies and unseals the state (AEAD, bound to principal, method, params digest and expiry);
  - exposes `inputResponses`;
  - re-invokes the handler.
- **Legacy era (2025-11-25 session):**
  - the engine sends real `elicitation/create`, `sampling/createMessage` and `roots/list` requests to the client and waits for the responses (the session is stateful in this era);
  - it then re-invokes the same handler with those responses as `inputResponses`;
  - the application code does not change.
- The engine refuses to emit an input request the client did not declare (spec MUST). It returns `-32021` when the *server* needs a capability the client lacks and the handler asks the engine to enforce it.

### 4.4 Public API conventions

- **Naming:** prefix `kamak_`. Types are `kamak_thing`, macros `KAMAK_THING`. Internal symbols use `kamak__`, are hidden and are never exported.
- **Handles and option structs:**
  - opaque handles with `create`/`destroy` pairs (or `free`); `destroy(NULL)` is a no-op;
  - option structs are initialised with macros (`KAMAK_SERVER_OPTIONS_INIT`) and carry a leading `uint32_t struct_size`, so fields can be added without an ABI break.
- **Errors and strings:**
  - functions return `kamak_status` (an enum, mostly `KAMAK_NODISCARD`); there is no "last error" to query;
  - JSON-RPC errors have their own calls: a handler sets one (code, message, optional JSON data) with `kamak_call_fail()`, and a client reads the one it got with `kamak_client_request_error()`;
  - strings are `kamak_str {const char *ptr; size_t len;}`, always UTF-8 and validated on input, and not NUL-terminated; `kamak_str_from_cstr()` and `KAMAK_STR()` make one from a C string.
- **Memory and ownership:**
  - an `kamak_allocator {alloc_fn, realloc_fn, free_fn, ctx}` is injected at create time, defaulting to libc;
  - per-request arenas: everything a handler receives is borrowed for the duration of the call, and everything it builds goes into a request arena, so handlers do no manual frees;
  - every pointer parameter's ownership (borrowed or transferred) is documented in the header.
- **JSON:** an opaque `kamak_json` facade (read: get/iterate; write: builder in an arena). Users never see yyjson types, so the backend can be replaced.
- **Callbacks:** every callback takes a `void *user`.
- **Deprecation:** `KAMAK_DEPRECATED("msg")` on deprecated spec features (roots, sampling, logging), plus a run-time `on_deprecation` hook. This helps meet the Tier 1 "surface deprecations" obligation.
- **Version and features:** `KAMAK_VERSION_{MAJOR,MINOR,PATCH}` and `KAMAK_VERSION_STRING` for the headers, `kamak_version_string()` and `kamak_version_number()` for the library at run time, and `KAMAK_PROTOCOL_LATEST` (`"2026-07-28"`) for the spec. The version and feature macros (`KAMAK_HAS_HTTP_CLIENT`, `KAMAK_SHARED`) are generated into `kamak/config.h`.

Server sketch:

```c
/* Error checks left out: each call returns an kamak_status. */
kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
o.info.name = KAMAK_STR("weather");
o.info.version = KAMAK_STR("1.2.0");
o.state_keys = keys;                         /* kamak_state_key ring for requestState; NULL: a random key */
o.state_key_count = 1;
o.list_cache = (kamak_cache_hint){.ttl_ms = 60000, .scope = KAMAK_CACHE_PUBLIC};

kamak_server *srv;
kamak_server_create(&o, &srv);                 /* serves every supported revision unless o.versions says otherwise */

kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
t.name = KAMAK_STR("get_forecast");
t.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\",\"x-mcp-header\":\"City\"}},\"required\":[\"city\"]}");
t.fn = get_forecast;
t.user = app;
kamak_server_add_tool(srv, &t);

kamak_server_start(srv);
kamak_stdio_serve(srv, NULL);                  /* or kamak_http_serve(srv, &http_options) (built-in HTTP/1.1) */
kamak_server_destroy(srv);
```

---

## 5. Feature matrix (what "complete" means)

**Server**
- **Base protocol:**
  - `server/discover`;
  - per-request `_meta` validation (`-32602` / HTTP 400);
  - version negotiation (`-32022` with `data.supported` and `data.requested`);
  - `-32021` with `data.requiredCapabilities`;
  - `resultType`;
  - `serverInfo` in result `_meta`;
  - `progressToken` and `notifications/progress`;
  - `notifications/cancelled` (stdio);
  - per-request `logLevel` and `notifications/message`.
- **Tools:**
  - list (deterministic order, cursor pagination, `ttlMs`/`cacheScope`) and call;
  - `structuredContent` and `outputSchema`;
  - annotations, including `x-mcp-header`;
  - tool errors (`isError`) as distinct from protocol errors;
  - MRTR.
- **Resources:**
  - list, read (MRTR, `-32602` for not found) and templates/list;
  - RFC 6570 URI-template matching;
  - text and blob content;
  - list_changed and updated notifications through `subscriptions/listen`.
- **Prompts:** list and get (MRTR), list_changed.
- **Other:** completion (`completion/complete`), icons and metadata fields, pagination helpers.
- **Legacy era (2025-11-25):**
  - `initialize` and `notifications/initialized`, `ping`, `logging/setLevel`;
  - `Mcp-Session-Id` and the GET stream over HTTP;
  - `resources/subscribe` and `unsubscribe`;
  - server→client `roots/list`, `sampling/createMessage` and `elicitation/create`, through the MRTR adapter;
  - `-32002` accepted on input only.

**Client**
- Automatic `_meta` injection, era probe and cache, and version-retry on `-32022`.
- MRTR loop driven by callbacks: `on_elicit` (form and URL modes), `on_sample` (deprecated), `on_roots` (deprecated). Configurable maximum number of rounds.
- Typed calls for every server method, and `subscriptions/listen` with per-type opt-in.
- `ttlMs`/`cacheScope`-aware result cache (pluggable; private scope keyed by principal).
- `x-mcp-header` validation (invalid tools are excluded from `tools/list` results) and `Mcp-Param-*` mirroring.
- Legacy HTTP+SSE fallback (deprecated).

**Transports**
- **stdio** (newline-delimited JSON):
  - the server writes only protocol messages to stdout and logs to stderr;
  - the client spawns the server process with `posix_spawn` or `CreateProcessW` and handles shutdown (close stdin, wait, then SIGTERM/terminate after a timeout).
- **Streamable HTTP server:**
  - a framework-neutral adapter `kamak_http_handle(srv, const kamak_http_request*, kamak_http_responder*)` that implements every header rule, `202` for notifications, JSON or SSE response selection, `405` on GET and DELETE, `404`+`-32601`, Origin validation (`403`), `X-Accel-Buffering: no` and SSE keep-alives;
  - plus the **built-in HTTP/1.1 server** (`kamak_http_serve`). Scope: production use behind a reverse proxy.
    - Supports persistent connections, `Content-Length` request bodies, chunked and SSE responses, a graceful drain on shutdown, and an optional `/healthz`.
    - Runs on its own small event loop (epoll, kqueue, poll; WSAPoll on Windows), or exposes its fd and timers for integration with an external loop.
    - Binds to `127.0.0.1` by default. Has configurable trusted-proxy handling for `X-Forwarded-*` and `Forwarded`, off by default.
    - Hardened parser (see §8). No TLS, no HTTP/2 and no request pipelining in 1.0.
- **Streamable HTTP client:**
  - libcurl multi (non-blocking, integrates with an external loop through socket and timer callbacks);
  - incremental SSE parser;
  - re-issues an in-flight request with a new id if the stream breaks.

**Authorization**
- **Resource server:**
  - a `/.well-known/oauth-protected-resource` (RFC 9728) document builder;
  - `WWW-Authenticate: Bearer resource_metadata=…, scope=…` on 401;
  - `insufficient_scope` on 403;
  - a `verify_token` callback that returns a principal and scopes; the SDK enforces audience checks through the callback contract;
  - the principal flows into `kamak_call_ctx` and into the `requestState` binding.
- **Client:**
  - OAuth 2.1 authorization code with PKCE S256;
  - AS discovery through PRM, then RFC 8414 *and* OIDC discovery;
  - client identification by CIMD, pre-registration or DCR (deprecated; sets `application_type`);
  - `resource` parameter (RFC 8707) on authorization and token requests;
  - RFC 9207 `iss` validation (exact string compare);
  - scope step-up as a union of scopes, with a retry limit;
  - credentials keyed by issuer;
  - refresh token handling;
  - tokens zeroised after use (`memset_explicit` / `explicit_bzero` / `SecureZeroMemory`);
  - pluggable hooks for the token store, browser launch and redirect capture (a loopback listener helper is provided).

**Extensions**
- `io.modelcontextprotocol/tasks`: unsolicited task handles, `tasks/get`, `tasks/update`, `tasks/cancel`. A generic extension registry lets users add their own.

---

## 6. Repository layout

```
libkamak/                    (renamed to modelcontextprotocol/c-sdk if adopted; GitHub redirects the old URLs)
├─ CMakeLists.txt  CMakePresets.json  cmake/ (warnings, hardening, sanitizers, packaging)
├─ include/kamak/
│   ├─ kamak.h          umbrella header
│   ├─ core.h           status, error, str, allocator, json facade
│   ├─ protocol.h       versions, method/_meta name constants, capability bits, error codes
│   ├─ server.h  client.h  ctx.h (request context + MRTR)
│   ├─ transport.h      sink/transport vtables
│   ├─ stdio.h  http_server.h  http_client.h  auth.h  ext_tasks.h
│   └─ config.h.in
├─ src/
│   ├─ core/ (alloc, arena, str, utf8, base64, uritemplate, json_yyjson, crypto_monocypher, rand_os)
│   ├─ jsonrpc/  protocol/  server/ (engine, registry, mrtr, legacy, discover, subs)
│   ├─ client/ (engine, probe, mrtr, cache, xheader)
│   ├─ transport/ (stdio, http_adapter, http1_server, http1_parser, http_curl, sse, memory, loop)
│   ├─ auth/ (rs, oauth_client, pkce, cimd, discovery)
│   └─ ext/tasks/
├─ third_party/ (yyjson, monocypher; pinned, with LICENSE files and a VERSIONS file)
├─ spec/ (vendored schema.json for 2025-11-25 and 2026-07-28, plus an update script)
├─ examples/
│   ├─ everything_server/   conformance server (Streamable HTTP; --port, --host)
│   ├─ everything_client/   conformance client (reads MCP_CONFORMANCE_* env, URL = last argv)
│   ├─ hello_stdio_server/  weather_http_server/  mrtr_elicitation/  oauth_client/
├─ tests/ (unit/, wire/ golden JSON, schema/ validator harness, interop/ vs the TypeScript SDK)
├─ fuzz/ (jsonrpc, meta, http1_request, http_headers, sse, base64_sentinel, uritemplate, oauth_metadata, state_unseal)
├─ docs/ (PLAN.md, guide/ (Markdown → site), api/ (Doxygen), ROADMAP.md, DEPENDENCIES.md, VERSIONING.md)
├─ conformance-baseline.yml
└─ .github/workflows/ (ci, sanitizers, fuzz, conformance, codeql, scorecard, release)
```

---

## 7. Conformance integration (built in from day one)

- **`everything_server`:**
  - registers every tool, resource and prompt scenario the suite expects (modelled on the TS SDK's `src/conformance/everything-server.ts`);
  - serves `http://127.0.0.1:<port>/mcp`.
- **`everything_client`:**
  - takes the server URL as the last argument;
  - routes on `MCP_CONFORMANCE_SCENARIO`;
  - reads `MCP_CONFORMANCE_CONTEXT` (JSON with OAuth credentials and similar) and `MCP_CONFORMANCE_PROTOCOL_VERSION`.
- **CI:** `modelcontextprotocol/conformance` GitHub Action (pin by SHA; v0.1.11 at the time of writing) in both modes:
  ```
  npx @modelcontextprotocol/conformance server --url http://localhost:3001/mcp --expected-failures conformance-baseline.yml
  npx @modelcontextprotocol/conformance client --command "./build/examples/everything_client" --suite all
  npx @modelcontextprotocol/conformance tier-check --repo aoreshkov/libkamak \
      --conformance-server-url http://localhost:3001/mcp --client-cmd ./build/examples/everything_client \
      --requirements 2025-11-25,2026-07-28
  ```
- **Baseline:** `conformance-baseline.yml` lists known failures and shrinks with each phase. The suite fails CI when an entry goes stale, which enforces this.
- **Publishing:** results are published on every push to the default branch, as required by SEP-1730. Later, open a PR to add a `KNOWN_SDKS` entry in the conformance repo.

---

## 8. Security plan

- **Input limits** (configurable, safe defaults):
  - message size (4 MiB);
  - JSON depth (64);
  - string length;
  - array and object element counts;
  - number of headers and header size;
  - SSE line length;
  - MRTR rounds and `inputRequests` count.
  - Exceeding a limit returns a protocol error, never undefined behaviour.
- **Encoding:** strict UTF-8 validation. Reject lone surrogates in `\u` escapes. Reject NUL in names and URIs.
- **Arithmetic:** all size arithmetic goes through checked helpers (`ckd_*` or builtins). No `strcpy`, `sprintf` or `strtok`. Parsing does not depend on the locale.
- **HTTP:**
  - Origin allow-list (DNS-rebinding defence);
  - binds to localhost by default;
  - header/body consistency checks;
  - tokens never accepted in the query string.
- **Built-in HTTP/1.1 parser** (a new untrusted-input parser, held to the strictest bar):
  - written against RFC 9110 and RFC 9112;
  - request smuggling defences: reject a request that has both `Content-Length` and `Transfer-Encoding`, duplicate or conflicting `Content-Length`, obs-fold, bare CR or LF, invalid token characters, and absolute-form targets;
  - limits on request-line length, header count, header size, body size and idle time, plus header-read timeouts (slowloris defence);
  - a cap on concurrent connections;
  - a dedicated fuzz target, and a differential test against llhttp's verdicts in CI (test-time only);
  - a smuggling test corpus run with the proxy configurations documented in the deployment guide.
- **`requestState`:**
  - XChaCha20-Poly1305;
  - associated data = era, method, BLAKE2b(params without `inputResponses`/`requestState`), principal id and expiry;
  - key rotation via a key ring with key ids;
  - optional single-use enforcement through a replay-cache hook.
- **Secrets:** constant-time comparison. Secrets are zeroised. The OS CSPRNG is used (`getrandom`, `arc4random_buf`, `BCryptGenRandom`), with no fallback to `rand()`.
- **Fuzzing:** one libFuzzer target per untrusted parser (see `fuzz/`), plus a differential target that compares JSON-RPC classification with a reference model. Seed corpora come from the conformance-suite traffic.
- **Process:**
  - threat model in `docs/SECURITY-MODEL.md`;
  - private vulnerability reporting;
  - CVSS ≥ 7 is P0 with a 7-day fix (Tier 1 SLA).

---

## 9. Phased roadmap

Each phase ends with exit criteria that are checked in CI. Sizes are rough figures for 1–2 experienced C engineers.

| Phase | Scope | Exit criteria | Size |
|---|---|---|---|
| **P0 Foundations** | Repo, CMake presets, CI matrix (Linux gcc/clang, macOS, Windows MSVC/MinGW), warnings, hardening and sanitizers, clang-format/tidy, core (allocator, arena, str, utf8, base64, errors), JSON facade over yyjson, vendored `schema.json` + validator harness, fuzz scaffolding, `-ffreestanding` core check, Apache-2.0 `LICENSE` + CC-BY-4.0 for docs, `NOTICE`, DCO sign-off, governance files mirroring the MCP organisation's SDK repos (CONTRIBUTING, CODE_OF_CONDUCT, SECURITY, MAINTAINERS). **Settle the open items in §10** | CI is green on every platform. Core is fuzzed. Coverage ≥ 85% | M |
| **P1 Server engine (modern) + stdio** | JSON-RPC layer, protocol constants, `_meta` validation, version negotiation, `server/discover`, tools/resources/prompts/templates/completion registries, pagination, CacheableResult, progress, logging, cancellation, MRTR + AEAD state sealer, stdio transport, in-memory transport | Golden wire tests pass. Every emitted message validates against the 2026-07-28 schema. Interop with the TS SDK client over stdio | L |
| **P2 Streamable HTTP server** | HTTP adapter (all header rules, base64 sentinel, Origin, JSON/SSE selection), built-in HTTP/1.1 server + event loop + fuzzing, `subscriptions/listen`, `everything_server`, conformance server CI | **Server conformance 2026-07-28 ≥ 90%**. HTTP/1.1 parser fuzzed for 24 h of CPU time with no findings | M+ |
| **P3 Client** | Client engine, `_meta` injection, stdio client (process spawn), libcurl HTTP client + SSE parser, MRTR loop + callbacks, result cache, `x-mcp-header`, subscriptions, `everything_client`, blocking wrappers + `kamak_loop` | **Client conformance (core) 2026-07-28 ≥ 90%** | L |
| **P4 Dual-era** | Legacy server sessions (stdio + HTTP `Mcp-Session-Id`, GET stream, `ping`, `setLevel`, subscribe), MRTR→server-request adapter, client era probe/fallback + cache, legacy HTTP+SSE client fallback | Conformance passes for both `2025-11-25` and `2026-07-28` requirement sets (non-auth). **≥ 80% overall triggers first contact with the SDK Working Group** (§11) | L |
| **P5 Authorization** | RS helpers + PRM, OAuth 2.1 client (PKCE, discovery, CIMD, pre-reg, DCR, RFC 8707, RFC 9207, step-up), loopback redirect helper, token store interface | **Auth suite passes.** A third-party review of the auth module | L |
| **P6 Extensions and polish** | Tasks extension, OTel `_meta` passthrough, deprecation hooks, API review for consistency, ABI baseline, examples for every feature, guide plus Doxygen site | Docs cover every feature with examples (Tier 1 documentation bar) | M |
| **P7 1.0 release** | Freeze the API, OSS-Fuzz onboarding, Sigstore release, SBOM, published ROADMAP, DEPENDENCIES policy, VERSIONING policy, issue labels and SLAs, tier-check run | **Tier 2 application** (≥ 80%, stable 1.0). Then the **Tier 1 application** at 100% plus SLAs | S |

Critical path: P1 → P2 → P3 → P4. P5 can start in parallel after P3's HTTP client exists. After 1.0, new spec revisions must be implemented *before* their release date (Tier 1), so the team should track the `draft` spec and run `--suite draft` in CI without gating on it.

---

## 10. Spec questions: resolved in P0 (2026-12-05)

Settled against the vendored schema (`spec/2026-07-28/schema.json`, spec commit `e1effa0`, recorded in `spec/VERSIONS`) and the transport pages.

| # | Question | Answer |
|---|---|---|
| 1 | `DiscoverResult` shape | `{supportedVersions: string[], capabilities: ServerCapabilities, instructions?: string, ttlMs, cacheScope, resultType}`. All except `instructions` are required. `serverInfo` travels in result `_meta["io.modelcontextprotocol/serverInfo"]`, not as a field. The request params require `_meta`. |
| 2 | `subscriptions/listen` | Params: `{_meta, notifications: SubscriptionFilter}`. The filter is `{toolsListChanged?, promptsListChanged?, resourcesListChanged?: bool, resourceSubscriptions?: string[]}`. The ack is `notifications/subscriptions/acknowledged` with `{notifications: SubscriptionFilter}`. `SubscriptionsListenResult` requires `_meta` (carries the subscription id) and `resultType`. |
| 3 | stdio in 2026-07-28 | Unchanged framing: newline-delimited, no embedded newlines, one message per line; stderr for logs. No server→client requests. Cancellation via `notifications/cancelled`. Shutdown: close stdin, wait, then SIGTERM, then SIGKILL (Windows: `TerminateProcess` or Job Objects). The client SHOULD restart a crashed server. The same framing is RECOMMENDED for custom byte-stream transports (TCP, Unix sockets). |
| 4 | JSON-RPC batching | Not in the schema: `JSONRPCMessage` = request, notification, result response or error response. No batching on any transport. Of the older revisions, only 2025-03-26 has batches: sessions of that revision receive them, and libkamak never sends one except to answer one. |
| 5 | `completion/complete`, capabilities | `completion/complete` still exists. `ServerCapabilities` = `{completions, experimental, extensions, logging?, prompts, resources, tools}`. `ClientCapabilities` = `{elicitation{form,url}, experimental, extensions, roots?, sampling?}`. `ping` is gone. Full method list: `server/discover`, `subscriptions/listen`, `tools/list`, `tools/call`, `resources/list`, `resources/read`, `resources/templates/list`, `prompts/list`, `prompts/get`, `completion/complete`. Input requests: `elicitation/create`, `sampling/createMessage`, `roots/list`. Notifications: `cancelled`, `progress`, `message`, `*/list_changed`, `resources/updated`, `subscriptions/acknowledged`. |
| 6 | Tasks extension | Deferred to P6, implemented 2026-12-09 (server and client, §12). It lives in the separate `modelcontextprotocol/ext-tasks` repository. |
| 7 | Conformance pins | Resolved in P2: `@modelcontextprotocol/conformance` **0.2.0-alpha.12** (the first release with the frozen `requirements/2026-07-28.yaml`), pinned with a lockfile in `tests/conformance/` and installed with `npm ci --ignore-scripts`. Bump deliberately; the baseline file must change with it. |
| 8 | Licence | Apache-2.0 for code, CC-BY-4.0 for docs, DCO sign-off (see §11). |
| 9 | Ending a subscription (found in P2) | The pages disagree. `basic/patterns/cancellation` says a server that tears down a long-lived request **MUST** send `notifications/cancelled`; `basic/patterns/subscriptions` says it **SHOULD** end a `subscriptions/listen` stream with a final `SubscriptionsListenResult`. libkamak sends the final result on a graceful end (`kamak_server_end_subscriptions()`, HTTP server stop) and nothing when the client closed the stream. Reported upstream by others as [modelcontextprotocol#3348](https://github.com/modelcontextprotocol/modelcontextprotocol/issues/3348) (open, checked 2026-12-07). Its proposed fix aligns `cancellation.mdx` with Graceful Closure, which is what libkamak already does. |
| 10 | `initialize` on a modern-only server (found in P2) | The versioning page says a server SHOULD name its supported versions, while the conformance suite expects `404` + `-32601` for `initialize`. libkamak answers `-32601` with the versions in the message and in `data.supported`, which satisfies both. |

---

## 11. Owner decisions (recorded 2026-12-05)

| Topic | Decision | Consequences for the plan |
|---|---|---|
| Upstream intent | **Candidate official SDK; contact with the SDK Working Group postponed as long as practical** | Build to MCP organisation conventions from day one (layout, governance files, issue labels, conformance publishing, Apache-2.0) so adoption needs no rework. Never call the project "official" and never use MCP organisation branding before adoption. The README states "community implementation of the Model Context Protocol". **Trigger for first contact: end of P4, with dual-era conformance ≥ 80%.** Tier approval needs the WG in any case. Risk: another C effort is adopted first. Mitigation: watch the org's discussions and SDK listings monthly, and engage earlier if a competing C proposal appears. |
| Platform floor | **Hosted platforms only for 1.0; keep a freestanding port possible** | Core and engines make no OS calls, enforced in CI with `-ffreestanding`. No RTOS CI target. |
| HTTP server | **Built-in minimal HTTP/1.1 server, production-grade behind a reverse proxy** | No server dependency. TLS and HTTP/2 come from the proxy. Adds a parser held to the strictest security bar (§8), so P2 grows from M to M+. Document deployment recipes for nginx, Caddy and Envoy, including SSE buffering (`X-Accel-Buffering: no`, `proxy_buffering off`). |
| HTTP client | **libcurl** | Covers TLS and proxies for both the MCP transport and the OAuth flows. The libcurl multi interface is driven from an external loop. |
| Licence | **Follow MCP organisation policy: Apache-2.0 for code, CC-BY-4.0 for docs** | Vendored dependencies are MIT (yyjson) and CC0/BSD-2 (Monocypher), both compatible. Use a DCO sign-off unless the organisation requires a CLA at transfer time. |
| Naming | **Kamak: repo `libkamak` (`aoreshkov/libkamak`), library `libkamak`, prefix `kamak_`/`KAMAK_`, headers `<kamak/...>`, CMake package `kamak` (`kamak::kamak`), pkg-config `kamak`** | Kamak is the Bulgarian *камък*, "stone". One name for the repo, the library and future packages, so a search for any of them finds the project. The name leaves out "MCP": the Linux Foundation's trademark guidelines ask that a mark not be part of a product name ("<product> for <mark>" is the approved form), and the earlier name `libmcp` was shared by an unrelated C11 MCP client with the same `mcp_` prefix, `mcp.h` and `libmcp.pc`, by a Rust crate and, nearly, by Debian's `libmcp-perl`. Checked 2026-12-12, all free: `kamak` and `libkamak` on PyPI, npm, crates.io, RubyGems, Homebrew, AUR, the Go proxy and Repology (so in no distribution or port collection); no `kamak_` C prefix in public code; the Debian names `libkamak`, `libkamak-dev` and `libkamak0.1` (SONAME `libkamak.so.0.1`). Trademark registers (USPTO, EUIPO) are still to be searched before 0.1.0. Name the vcpkg port and the Conan recipe `libkamak`. If the project is adopted, the repo may be renamed to `modelcontextprotocol/c-sdk` at transfer (GitHub redirects web and git URLs) and the library keeps its name. The local directory `mcp-c-sdk` may stay as is. Revised 2026-12-12; earlier `libmcp`, first recorded as `c-sdk`. |
| SDK WG first contact (2026-12-08) | **Contact now**, without waiting for the third-party auth review | Supersedes the "postponed" part of the upstream-intent row: P4 met the trigger and P5 is functionally complete. Feedback and any listing or tier requirements can still land before the 1.0 API freeze. The owner sends the message. Clarified 2026-12-12: first contact means an introduction and technical participation in the working and interest groups, not a proposal to adopt libkamak; see §12 Next item 6. |
| Windows batch files (2026-12-08) | **Keep refusing `.bat`/`.cmd` in the stdio client for 1.0** | `cmd.exe` would parse the arguments again ("BatBadBut"). The documented workaround is to launch the script through its interpreter (for example `node` plus the script, rather than `npx.cmd`). An opt-in with cmd.exe escaping, refusing arguments that cannot be escaped safely, can come after 1.0 as an added options field. |
| `-32020` retry (2026-12-08) | **Keep the refresh-and-retry unconditional** | Follows the spec text. An unchanged schema costs one extra round trip, and only on an error path. No comparison of old and new headers. |
| Blocking OAuth flow (2026-12-08) | **Accept for 1.0: the flow blocks `kamak_client_poll()`; reserve a non-blocking form** | Documented workaround: `kamak_oauth_client_authorize()` on a worker thread. A later non-blocking flow must stay additive: discovery and token requests move onto the transport's curl multi handle internally, and a deferred authorize callback arrives as a new `kamak_oauth_client_options` field plus a completion function. `authorize` stays valid, and is no longer required once the deferred form is set. Checked 2026-12-08: the options struct is versioned by `struct_size` and copied by size, so this needs no ABI break. |

Related prior art to study (not depend on) in P0: Espressif's ESP32 C SDK, for embedded API ergonomics and to position this SDK as general-purpose and hosted.

---

## 12. Progress

### P1 (2026-12-05): exit criteria met, verified in CI 2026-12-06

- **Golden wire tests**: `tests/wire/wire_test.c` drives `examples/hello_stdio_server` through the 36 cases in `tests/wire/2026-07-28.cases` (discover, `_meta` validation, version errors, parse/batch/id errors, every list, tool text/structured/error, progress + logging, MRTR capability error, input required, retry, tampering and parameter binding, resources, templates, prompts, completion, cursors) and the 20 session cases in `tests/wire/2025-11-25.cases`, validating every emitted message against that revision's schema. CTest `wire_golden_2026-07-28` and `wire_golden_2025-11-25`.
- **Schema validation**: every one of the 43 messages emitted in those cases validates against `spec/2026-07-28/schema.json`, both as `JSONRPCMessage` and as the method's specific response/result definition.
- **TS SDK interop**: `tests/interop/ts-client` (pinned `@modelcontextprotocol/client` 2.4.0, modern era pinned to 2026-07-28) passes 11/11 checks over stdio, including automatic MRTR elicitation round trips; CI job `interop-ts`.
  - Observation: TS SDK 2.4.0 dispatches notifications on a microtask but responses synchronously, so progress notifications that arrive in the same read as the final response reach the client after its progress handler is gone. The wire order is correct. Already reported as [typescript-sdk#3018](https://github.com/modelcontextprotocol/typescript-sdk/issues/3018), confirmed there on 2.4.0, with fix PRs #3023 and #2967 open (checked 2026-12-07). Recheck the interop job when the pin moves past a release with the fix.
- **Unit tests**: crypto vectors (RFC 7693 BLAKE2b, XChaCha20-Poly1305 draft A.3.1), sort, URI templates (+ OOM sweep), JSON-RPC classification, server engine via in-memory sinks (registration validation, capabilities, pagination, handler errors, deferred completion and cancellation, completion from threads, progress monotonicity, log threshold, MRTR expiry / principal binding / round limit / key rotation / tampering, result-building APIs per kind, full-server OOM sweep), stdio framing with custom I/O.
- **Fuzzing**: new `fuzz_server` (dispatch with real sealed state substituted for `@STATE@`) and `fuzz_uritemplate`; seeds in `fuzz/corpus/server` and `fuzz/corpus/uritemplate` (first generated by a script, now edited directly).
- **Matrix**: dev, asan+ubsan, msan, tsan, release, shared, clang dev all green; clang-tidy clean; clang-format clean; freestanding check passes; line coverage 90%.
- **In-memory transport**: the sans-I/O `kamak_server_dispatch` + `kamak_sink` pair serves as the in-memory transport for server tests. A paired client/server in-memory transport arrives with the client engine (P3).
- **macOS and Windows**: built and tested in CI since 2026-12-06 (see "CI" below).

### P2 (2026-12-05): exit criteria met, verified in CI 2026-12-06 (fuzzing completed 2026-12-12)

- **Conformance**: `examples/everything_server` passes **all 37 scenarios** of `--requirements 2026-07-28` (100%, criterion ≥ 90%), 164 checks in total. The unscored `http-header-validation` (14/14) and `http-custom-header-server-validation` (10/10) also pass. Expected failures (`tests/conformance/conformance-baseline.yml`): the nine `tasks-*` extension scenarios (P6) and `json-schema-2020-12`, which connects with the legacy `initialize` handshake (P4). CI job `conformance` runs `tests/conformance/run.sh`. The suite also passes against the ASan/UBSan build of the server.
- **Engine**: `subscriptions/listen` (ack first, `subscriptionId` on every notification, honored subset of the filter, final result on graceful end, cancellation by stream close or `notifications/cancelled`), `kamak_server_notify_list_changed()` / `notify_resource_updated()`, runtime add/remove of tools, resources, templates and prompts after start (immutable catalog snapshots, automatic `list_changed` for declared lists), HTTP request-header validation (`MCP-Protocol-Version`, `Mcp-Method`, `Mcp-Name`, `Mcp-Param-*` for reachable `x-mcp-header` parameters, base64 sentinel, numeric integer comparison), and sink flags for `400`/`404`.
- **Adapter** (`kamak/http.h`): framework-neutral `kamak_http_handle()` with Host/Origin allow-lists (loopback by default), `405`/`403`/`415`/`406`/`413`, `202` for notifications, a JSON body for a lone response or an SSE stream otherwise, `X-Accel-Buffering: no`, keep-alive comments, cancellation on client disconnect, and allocation-free shutdown sweeps.
- **Built-in HTTP/1.1 server**: poll loop plus worker pool, keep-alive and pipelining, chunked SSE, `100-continue`, header/idle timeouts (`408`), size limits (`413`/`414`/`431`), `/healthz`, graceful drain (final subscription results, then cancellation after `drain_timeout_ms`), async-signal-safe stop. Strict request parser with the smuggling defences listed in `docs/DEPLOYMENT.md`. The parser is part of the freestanding core.
- **Deployment guide**: `docs/DEPLOYMENT.md` (nginx, Caddy, Envoy, scaling out with shared state keys).
- **Tests**: parser (every split point, smuggling vectors, limits), engine HTTP rules and subscriptions, adapter (transport rules, JSON/SSE/202/400/404, disconnect cancels, keep-alive, OOM sweep), built-in server over loopback (pipelining, chunked, errors, `100-continue`, `408`, drain). dev, ASan+UBSan (gcc, clang), TSan (30 repeated runs of the HTTP tests), MSan, clang-tidy and clang-format are clean; line coverage 89%.
- **Fuzzing**: `fuzz/fuzz_http.c` checks parser invariants (determinism, views in bounds, tokens, no early commit on any prefix) and drives every complete request through the adapter and engine header validation; seeds in `fuzz/corpus/http`. Local campaign (2026-12-05): 12 workers × 20 min ≈ 4 CPU-hours, 607 M executions, coverage plateaued at 3,755 edges, corpus 8,447 inputs, **no crashes, timeouts or OOMs**. That left about 20 of the 24 CPU-hours. CI added 4.1 (nightly `fuzz` workflow and PR runs), and a second local campaign on 2026-12-12 added about 16 (24 workers × 40 min, 468 M executions, coverage up to 4,177 edges, corpus 8,263 inputs, **no crashes, timeouts or OOMs**). That makes about 24 CPU-hours, so the criterion is met (see Next, item 3). OSS-Fuzz (P7) takes over from here.
- **macOS and Windows**: the socket code builds and its loopback tests pass in CI since 2026-12-06 (see "CI" below).

### P3 (2026-12-05): exit criteria met, verified in CI 2026-12-06

- **Client engine** (`kamak/client.h`, `src/client/`): sans-I/O over a transport vtable. Per-request `_meta` (protocol version, capabilities derived from the registered callbacks, client info, log level, progress token), `MCP-Protocol-Version` / `Mcp-Method` / `Mcp-Name` / `Mcp-Param-*` headers over HTTP, one retry on `-32022` with the best mutually supported version, MRTR loop (synchronous or deferred input callbacks, new id per round, `requestState` echoed verbatim and omitted when absent, round limit, unknown methods and result types rejected, missing `resultType` = complete), cancellation (stream close over HTTP, `notifications/cancelled` over stdio), timeouts, progress and notification routing by token, exchange and `subscriptionId`, `subscriptions/listen`, result cache (`ttlMs`, private entries bound to the auth context, invalidation by `list_changed` / `resources/updated`, LRU), and client-side `x-mcp-header` validation that drops invalid tools from `tools/list` with a warning. Blocking use: `kamak_client_wait()` / `kamak_client_poll()`. Integration with external event loops (`kamak_loop`, fd export) is deferred to P4 (and again in P4, see below); the fd export came in P6 (#36).
- **Transports**: in-memory pair (`kamak_memory_transport_create`, HTTP or stdio semantics), stdio client (`posix_spawnp`, non-blocking pipes, SIGPIPE-safe writes, close stdin → SIGTERM → SIGKILL on destroy; descriptor mode; Windows returns `KAMAK_ERR_UNSUPPORTED` for now), Streamable HTTP client on libcurl multi (`kamak/http_client.h`, JSON or SSE responses, no redirects, http/https only; optional via `KAMAK_WITH_CURL`). WHATWG SSE parser in the core (`src/transport/sse.c`).
- **Shared code**: `x-mcp-header` collection and value encoding moved to `src/protocol/xheader.c`, used by server and client.
- **`examples/everything_client`**: HTTP URL or `--stdio <cmd>`; discovers, lists and calls every tool (or the `toolCalls` from `MCP_CONFORMANCE_CONTEXT` after listing), reads resources, gets prompts; accepts elicitations with schema defaults. Verified over stdio against `hello_stdio_server`.
- **Conformance**: `examples/everything_client` passes **all 7 core client scenarios** of `--requirements 2026-07-28` (100%, criterion ≥ 90%), 55/55 checks: `tools_call` 2, `request-metadata` 8, `sep-2322-client-request-state` 5, `http-standard-headers` 9, `http-custom-headers` 18, `http-invalid-tool-headers` 12, `json-schema-ref-no-deref` 1. Two `http-standard-headers` checks are SKIPPED (`initialize`, `notifications/initialized`: the legacy handshake, P4). The 25 `auth/*` scenarios fail as expected (P5). The run is also clean against the ASan/UBSan build of the client. `tests/conformance/run_client.sh` runs the seven; CI job `conformance-client`.
- **Tests**: client engine via scripted transports (15), SSE at every split point, stdio client against `tests/stdio_peer.c` (concurrency, MRTR, progress, cancellation reaching the server, server exit, SIGKILL escalation, launch errors), HTTP client over loopback against the built-in server (SSE and JSON responses, base64 header values, MRTR, JSON-RPC errors, cancellation seen by the server, destroy with a request in flight, connection refused, header injection rejected). dev, release, shared, ASan+UBSan and TSan (HTTP client tests repeated 15×) are clean with libcurl 8.18; MSan builds without libcurl; clang-tidy and clang-format clean; line coverage 89% (`http_client.c` 87%).
- **Fix in P2 code**: a release-only GCC `-Wnull-dereference` false positive in `http_parser.c` (Content-Length lookup) broke `-Werror` release builds.
- **Fuzzing**: `fuzz_sse` (chunking invariance) and `fuzz_client` (scripted deliveries, cancels, timeouts; result/error invariants, header values visible ASCII). Short local runs: 10.5 M and 2.1 M executions, no findings. Both are added to the nightly `fuzz` workflow.
- **Open at the time**: refresh-and-retry on `-32020` for `tools/call` (spec SHOULD) and the Windows stdio client. Both done 2026-12-07, see Next.

### P4 (2026-12-05): exit criteria met, verified in CI 2026-12-06

- **Legacy server sessions** (`src/server/session.c`): `initialize` / `notifications/initialized` handshake (versions 2025-11-25, 2025-06-18, 2025-03-26), per-session log level (`logging/setLevel`), `ping`, `resources/subscribe` / `unsubscribe`, and list-changed and resource-updated notifications sent to every interested session. Over stdio the transport owns one session. Over HTTP the adapter issues `Mcp-Session-Id` (32 hex characters, random) on a successful `initialize` and serves the session's GET stream (one at a time: 409 for a second, 405 without a session, 404 for an unknown session). DELETE ends the session and its stream. Sessions are capped (`max_sessions`: the least recently used idle session is evicted) and end after `session_idle_timeout_ms`. Legacy errors travel as HTTP 200, except 400 for a mismatched `MCP-Protocol-Version`. A request with `Mcp-Method: initialize` may open a session. An `initialize` without `protocolVersion`, or on a modern-only server, gets the stateless `-32601` answer.
- **Input requests on legacy sessions**: a handler that returns `KAMAK_INPUT_REQUIRED` works unchanged. The adapter sends each input request to the client as a server-to-client request (`elicitation/create`, `sampling/createMessage`, `roots/list`) on the call's stream, collects the answers, and re-runs the handler with them as `inputResponses` and the sealed state. A client error, a decline, and cancellation while waiting are all covered. `kamak_call_input_response()` reads the answers in both eras.
- **Client eras** (`src/client/client.c`): the default version list is dual-era (2026-07-28, 2025-11-25, 2025-06-18, 2025-03-26). The first request probes with `server/discover`; the application's own first `server/discover` is the probe. Requests wait (`QUEUED`) until the era is known. Results:
  - HTTP: a 4xx without a recognised modern error means legacy.
  - stdio: any non-modern error, or no answer within 30 s, means legacy.
  - `-32022` naming a mutual modern version means modern.
  - Transport failures (I/O, timeouts, 5xx) leave the era unknown and fail the queued requests.
  - The result is cached for the life of the client.
  - Legacy: `initialize`, validation of the answered version, `notifications/initialized`, then `transport.session(version)`.
  - The client then answers server requests (`ping`, input callbacks; unknown methods get `-32601`, cancellation by `notifications/cancelled`).
  - A 404 on a legacy request opens a new session once and resends.
  - New API: `kamak_client_ping`, `kamak_client_set_log_level`, `kamak_client_subscribe_resource` / `unsubscribe`, `kamak_client_server_capabilities` / `_info` / `_instructions`, `kamak_client_exchange_pending`, and the transport hook `session`.
- **HTTP client**: adopts `Mcp-Session-Id` from the `initialize` response and sends it with every later request. It opens the session's GET stream and reopens it when it ends: after the server's `retry` delay, or after a failure with a backoff from 1 s doubling to 30 s. A 405 turns the stream off; after a 404 the session id is kept, so the next request gets the 404 too and the engine starts a new session, which opens a new stream. Interrupted legacy SSE responses resume with `Last-Event-ID` after the server's `retry` delay (default 1 s, at most 16 times). An expired session (404) is reported to the engine. Destroy sends DELETE (2 s timeout). The SSE parser now tracks `id` (persistent, NUL-free, under 256 bytes) and `retry` (digits only).
- **Conformance**:
  - Server `--requirements 2026-07-28`: 164 checks pass. The 30 failing checks all belong to the nine `tasks-*` extension scenarios (P6, in the baseline). `json-schema-2020-12` passes now and is out of the baseline.
  - Server `--requirements 2025-11-25`: all 33 scenarios, 80/80 checks.
  - Client: all 4 non-auth scenarios of 2025-11-25 (`initialize`, `tools_call`, `elicitation-sep1034-client-defaults`, `sse-retry`) plus the 7 of 2026-07-28.
  - `run.sh` loops over both revisions (`MCP_CONFORMANCE_REVISIONS`); `run_client.sh` takes `rev:scenario` entries.
  - Both directions are also clean against the ASan/UBSan builds.
  - Non-auth dual-era total: 85 of 94 scenarios (90%); 100% excluding the Tasks extension. **This meets the §11 trigger for first contact with the SDK Working Group (owner's call).**
- **Interop**: `everything_client` against `everything_server` works modern, pinned legacy (`--protocol-version 2025-11-25`) and dual (probes, stays modern). `everything_server` gained the 2025-11-25 conformance tools (`test_sampling`, `test_elicitation`, SEP-1034 defaults, SEP-1330 enums) and `test://watched-resource`.
- **Tests**:
  - Wire suite: 20 legacy cases against the 2025-11-25 schema (`--legacy-schema`).
  - Scripted client era tests (7).
  - In-memory end-to-end: legacy session, dual client against legacy-only and dual servers, legacy subscriptions.
  - HTTP adapter session lifecycle (headers, GET/409/405/404, DELETE ends the stream, 400 on version mismatch, LRU eviction, idle expiry).
  - HTTP client legacy loopback (session, elicitation round trip, errors as 200, GET-stream notifications, DELETE on destroy).
  - SSE `id` / `retry`.
- **Checks**:
  - Sanitizers and builds: dev, release, shared, ASan+UBSan (11/11), TSan and MSan (without libcurl) are clean.
  - Lint: clang-tidy and clang-format clean.
  - Line coverage: 88% overall, with `client.c` 89%, `session.c` 74% and `http_client.c` 79%.
  - Fuzzing: `fuzz_client` now also drives legacy-only clients and 404 session expiry (2.2 M runs). `fuzz_sse` ran 7.0 M. No findings.
  - UBSan fix: `memcpy` from NULL with length 0 when the HTTP client opened a stream without an event id.
- **Deferred**:
  - The 2024-11-05 HTTP+SSE client fallback (no requirement set tests it).
  - `kamak_loop` / fd export for external event loops (blocking `kamak_client_wait` / `kamak_client_poll` remain the integration points). The fd export was done in P6 (#36).
  - Server-side resumability of legacy SSE streams (event replay). Done in P6: response streams in #37, the session's GET stream in #41.
  - Refresh-and-retry on `-32020`, and the Windows stdio client, still open from P3 (both done 2026-12-07).

### CI (2026-12-06): every job green, P0 exit criteria met

- **Repository**: public at `aoreshkov/libkamak`. Run `47705526493` on `37d18de` passes all 22 `ci` jobs, plus `codeql` and `scorecard`.
- **Matrix**: Linux gcc and clang (dev, release, shared), ASan (gcc, clang), MSan, TSan, coverage, clang-tidy, format; macOS dev, release and ASan; Windows MSVC, clang-cl and MinGW (ucrt64), plus an MSVC ARM64 cross build that compiles but runs no tests; server and client conformance; TS SDK interop.
- **Tests per platform**:
  - macOS dev, macOS ASan and MinGW run all 13 CTest entries: unit, schema checks, wire goldens for both revisions, the freestanding check and the seven fuzz seed replays.
  - The release presets, MSVC and clang-cl run the same set without the seed replays (6 entries).
  - The built-in HTTP server's loopback tests run on every platform. The stdio client tests run on every platform since `6bdce3f` (run `47762422540`, all 22 jobs green).
  - The libcurl HTTP client is built and tested on Linux, macOS and MinGW. MSVC and clang-cl build without it, since those runners have no libcurl.
- **Conformance**: CI runs both requirement sets.
  - Server: 2026-07-28, with only the `tasks-*` scenarios in the baseline, and 2025-11-25 at 80/80 checks.
  - Client: all 11 scenarios (7 of 2026-07-28, 4 of 2025-11-25).
- **Coverage gate** (llvm-cov, `src/`): 86.6% of lines, 96.7% of functions and 71.7% of branches.
- **P0 exit criteria**: all met. CI is green on every platform, and line coverage is at least 85%. The core is fuzzed: the fuzz targets ran locally, CI replays the seeds, and the nightly `fuzz` workflow takes over from here.
- **Portability fixes**: CI needed three commits to go green:
  - The hardening flag probes now use `-Werror`. Without it, Apple clang's unused `-fstack-clash-protection` passed the check.
  - There is no `visibility` attribute on PE/COFF.
  - `<windows.h>` is included before `<bcrypt.h>`.
  - `_DARWIN_C_SOURCE` is defined on macOS, in the library and in the tests.
  - MSVC's C mode has no `max_align_t`, so the code uses an internal `kamak__max_align_t`.
  - `_CRT_SECURE_NO_WARNINGS` and `_CRT_NONSTDC_NO_WARNINGS` are defined, because `/sdl` turns C4996 into an error.
  - The unit tests use `/experimental:c11atomics`.
  - The `-ffreestanding` check is skipped for clang-cl.
  - A C4701 false positive is fixed by initializing the variable.
  - The `msvc` preset is now Ninja with `cl`. It must run from a Visual Studio Developer Command Prompt (CI uses `ilammy/msvc-dev-cmd`).

### Review and hardening (2026-12-08 to 2026-12-12)

- **First whole-project review** (2026-12-08): 11 modules × 10 lenses, the method of the auth pre-review applied to the whole tree, with an adversarial verifier per finding. 55 findings: 2 high, 17 medium, the rest low or info. Fixed in PRs #1–#11, each with tests.
- **Second whole-project review** (2026-12-10): 73 findings: 2 high, 15 medium, 54 low, 2 info. Fixed in PRs #23–#33; one low finding is only partly changed, by choice. The fixes cover:
  - server and HTTP lifecycle and connection handling;
  - client session handling and the error wire format;
  - stdio descriptor ownership, queues and read limits;
  - OAuth client and resource server hardening;
  - client callback lifetimes and input limits;
  - JSON-RPC batches in 2025-03-26 sessions, which that revision requires (§10 item 4);
  - a per-principal task limit;
  - sending notifications without holding a lock.
- Both reports stay private (`docs/private/`, not in git).
- **Fuzzing**: `fuzz_server` and `fuzz_http` reach session paths (#12). New targets: `fuzz_oauth` (#26) and `fuzz_stdio` (#28). That makes nine targets, all in the nightly workflow and run for 2 minutes on every PR.
- **CodeQL**: the alerts in library and example code are fixed (#33).

### P6 (2026-12-09 to 2026-12-12): done except the ABI baseline

- **Tasks extension** (`io.modelcontextprotocol/tasks`; #15, #17, #18):
  - Server: `kamak_server_options.tasks` turns it on, and tools opt in with `kamak_tool_def.task_support`.
    - `kamak_call_create_task()` hands the task to the client at once; the call carries on detached from its connection.
    - Input requests surface as `input_required` and resume once `tasks/update` has answered them.
    - `tasks/get`, `tasks/update` and `tasks/cancel` are served. Tasks are bound to the creating principal, expire after their TTL and are capped in number, per principal since #31.
    - A client without the extension gets `-32021` for a task-required tool.
  - Client: with `kamak_client_options.tasks` set, it follows a returned task to its end.
    - It polls `tasks/get` and answers input requests through the usual callbacks.
    - Cancelling, freeing or timing out the request sends `tasks/cancel`.
    - Tasks can also be driven by hand: `kamak_client_get_task`, `kamak_client_update_task`, `kamak_client_cancel_task`, the `on_task` callback and `kamak_client_request_task_id()`.
  - Status subscriptions: `subscriptions/listen` accepts `notifications.taskIds`, and each status change sends `notifications/tasks`. The client subscribes while following a task and then polls less often.
  - The extension's schema is vendored under `spec/ext-tasks` (test-only), and every task result is checked against it. All 2026-07-28 server scenarios pass, and the conformance baseline is empty.
- **OpenTelemetry and deprecations** (#16):
  - W3C trace context (`traceparent`, `tracestate`, `baggage`) and extension members can go in a request's `_meta`. They are validated, sent in both eras and kept out of the cache key. Servers read them with `kamak_call_trace_context()` and `kamak_call_meta()`.
  - Deprecated protocol features are reported once per object through `on_deprecation` hooks. Their API is marked `KAMAK_DEPRECATED`; `KAMAK_NO_DEPRECATION_WARNINGS` turns the compiler warnings off.
- **API review before the ABI baseline** (#14, #21):
  - Nested option structs are now pointers, so they can grow.
  - Transport constructors write only `struct_size` bytes.
  - The `*_INIT` macros work from C++11; the header test is built as C++11, 17 and 20.
  - `kamak_implementation` gained `description` and `icons`.
  - The OAuth credential and token structs start with `struct_size`.
  - `kamak_client_complete` was added.
  - `core.h` now writes down the API conventions.
  - The breaking changes have migration notes in `CHANGELOG.md`.
- **HTTP+SSE (2024-11-05) client fallback** (#20; deferred from P4): when the `initialize` POST gets a 4xx, the client opens the GET stream and waits for the `endpoint` event (same origin only), then posts there. The fallback is reported once as deprecated.
- **External event loops** (#36; deferred from P4): `kamak_client_poll_fds()` reports what the client waits on and the nearest deadline. The application waits on those in its own loop, then calls `kamak_client_poll(client, 0)`.
  - Entries are `kamak_poll_fd` (`fd`, `events`: `KAMAK_POLL_IN`, `KAMAK_POLL_OUT`, or `KAMAK_POLL_HANDLE` for a Windows event handle). Transports provide them through a new last member of `kamak_client_transport`, `fds`.
  - stdio: the pipe ends (event handles on Windows). Streamable HTTP: libcurl's sockets through `curl_multi_waitfds` (libcurl 8.8 and later) or `curl_multi_fdset`, with `curl_multi_timeout` bounded by pending reconnects.
  - The OAuth flow still blocks inside `kamak_client_poll()` (§11). A ready-made `kamak_loop` object was not added: the fd export covers the need.
- **SSE stream replay** (#37; deferred from P4): with `kamak_http_options.sse_replay_bytes` set, a session's SSE response stream gives each event an `id` and keeps its latest events up to that many bytes.
  - A client disconnect parks the stream instead of cancelling the request. A `GET` with the session id and `Last-Event-ID` replays the events after that id, then the stream carries on until the response. Resuming a stream that another connection still carries takes it over.
  - An id whose events are gone, or an unknown stream, gets 400 (404 stays for an expired session). A parked stream that is not resumed within `sse_replay_timeout_ms` (60 s by default) is cancelled.
  - The session's own `GET` stream (#41) gives its events ids too. The notifications sent while its client is away are kept and replayed to a `GET` with `Last-Event-ID`. A `GET` without it replaces a stream whose client has left; one while the stream is still connected gets 409. A left stream ends after `sse_replay_timeout_ms`, or on DELETE. Each session can hold up to `sse_replay_bytes` for it, so memory grows with `max_sessions` (`docs/DEPLOYMENT.md`).
  - The HTTP client already reopened the `GET` stream with `Last-Event-ID`. Since #41 it reopens without the id when the server refuses the resumption with a 4xx (other than 404, 405 and 429), instead of retrying the same id.
  - Off by default. Single-JSON-body responses are not resumable.
  - Tested end to end: the libkamak client resumes a response stream and the `GET` stream through a proxy that cuts the connection.
- **User guide** (#40): `docs/guide/`, ten chapters: getting started, servers, input requests, clients, transports, subscriptions and list changes, tasks, authorization, JSON, and operations (threads, memory and limits, scaling out, observability, deprecations, versioning). Every C block is compiled with the tests (`kamak_guide_snippets`, `cmake/KamakGuideSnippets.cmake`) under the project's warnings, so the guide cannot drift from the API. `CONTRIBUTING.md` asks for a guide update with every user-visible change. This meets the P6 exit bar, "docs cover every feature with examples".
- **Examples** (#22): one runnable example per feature area: `stdio_client`, `tasks`, `subscriptions`, `http_server` and `http_client`, next to `hello_stdio_server`, `everything_server` and `everything_client`. The three self-contained ones run as CTest smoke tests.
- **API reference and ABI check** (#34):
  - `docs/api/Doxyfile` builds the reference from the public headers.
  - Any Doxygen warning, including an undocumented declaration, fails the `api docs` CI job. CI uses Doxygen 1.15.0, pinned by checksum.
  - `scripts/abi_check.sh` compares the shared library with the PR base using libabigail's `abidiff`.
  - The `abi` job only reports before 1.0. From 1.0 it fails an incompatible change without a major version bump (`docs/VERSIONING.md`).
- **Hosted API reference**: the `pages` workflow publishes the reference of `main` to <https://aoreshkov.github.io/libkamak/> when a push changes `include/` or `docs/api/`, or by hand.
  - A build job without write permissions runs Doxygen and uploads the site; a deploy job with only `pages: write` and `id-token: write` deploys it through the `github-pages` environment, which accepts the default branch only. Pull requests never deploy; the `api docs` job still checks them.
  - Every page shows the branch and commit (`PROJECT_NUMBER` from `KAMAK_DOCS_VERSION`). Both workflows install Doxygen with `.github/scripts/install-doxygen.sh`, so they build with the same pinned release.
  - Each deployment replaces the whole site. Versioned references (one directory per release, plus `main`) can come with 0.1.0.
- **CI**: an MSVC ARM64 cross build (#13). The `ci` workflow has 26 jobs since #34 added the API docs and ABI jobs. A flaky unit test that could die of `SIGPIPE` when the server closed first was fixed in #39 (`MSG_NOSIGNAL`, or `SO_NOSIGPIPE` on macOS).
- **State of `main` on 2026-12-12** (run `48980173917`, `3e68e87`):
  - Server conformance: all 50 scenarios of 2026-07-28 (196/196 checks) and all 33 of 2025-11-25 (80/80).
  - Client conformance: 50 of 50 scenario runs, auth included.
  - Coverage (llvm-cov, `src/`): 89.3% of lines (the gate is 85%), 98.4% of functions, 75.4% of branches.
- **Still open in P6**: recording the ABI baseline at the first release.

### Next (as of 2026-12-12)

1. **Windows stdio client**: done 2026-12-07 (`6bdce3f`). MinGW, MSVC and clang-cl CI pass (run `47762422540`), and the tests also passed on a Windows 11 host from a local MinGW cross build.
   - `CreateProcessW` with an explicit handle list, started suspended and placed in a Job Object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`.
   - Overlapped named pipes on the client's side, ordinary synchronous handles on the server's side, and `WaitForMultipleObjects` in `poll`.
   - Arguments quoted for the Microsoft C runtime's parser. PATH lookup like `posix_spawnp`: `.exe` is tried first, and the current directory is not searched.
   - Batch files are refused with `KAMAK_ERR_UNSUPPORTED`, because `cmd.exe` would parse their arguments again. Descriptor mode stays POSIX only.
   - Shutdown: close stdin, wait, then terminate the job (there is no SIGTERM step).
   - The tests no longer need `sh`. The test peer has modes for exiting after one line and for ignoring EOF. New tests cover argument quoting, `cwd`, `envp`, messages larger than a pipe buffer, a program missing from PATH, and on Windows the refusal of batch files and of descriptor mode.
2. **`-32020` handling**: done 2026-12-07. Over Streamable HTTP, a `tools/call` answered with HeaderMismatch fetches `tools/list` again (following `nextCursor` until the tool is found, at most 32 pages) and is retried once with the refreshed headers.
   - The retry is unconditional, as the spec words it, so an unchanged schema costs one extra round trip before the error is reported.
   - A failed refresh reports the original `-32020`. Cancelling, freeing or timing out the call stops the refresh.
   - The cached `tools/list` results are dropped. There is no retry over stdio or in the legacy era.
3. **HTTP parser fuzzing** (the P2 criterion is 24 CPU-hours): done 2026-12-12. About 24 CPU-hours in total, with no findings.
   - Local campaign of 2026-12-05: about 4 CPU-hours.
   - CI: 4.1 CPU-hours, from five nightly runs of 30 minutes and 48 PR runs of 2 minutes, one core each.
   - Local campaign of 2026-12-12: about 16 CPU-hours (24 workers × 40 min with libFuzzer's `-fork`), 468 M executions. Coverage rose from the old plateau of 3,755 edges to 4,177.
   - The nightly runs still start from the seeds, because the corpus is not kept between runs. Keeping it remains an option until OSS-Fuzz (P7) takes over.
4. **P5 Authorization**: the next phase on the critical path.
   - Resource server: done 2026-12-07. `kamak/auth.h`, set through `kamak_http_options.auth`.
     - It serves the PRM document at the path-inserted well-known URI, through `kamak_http_endpoint_metadata()` or the built-in server's route.
     - It answers `401` (no token, with `resource_metadata` and the required `scope`), `400 invalid_request` (a malformed or repeated `Authorization`), `401 invalid_token` and `403 insufficient_scope`. The `403` lists every scope the operation needs.
     - Verification is left to the integrator's `verify` callback, which can use JWT validation or introspection. The library itself rejects a token whose reported audiences do not include the resource (or a configured audience), or whose expiry has passed. It does not trust the callback for these two.
     - Scope hierarchies are expressed by having `verify` add the implied scopes.
     - The subject becomes the principal, which is already bound into `requestState`. Legacy HTTP sessions are now bound to the principal too (`404` for any other caller).
     - The conformance suite has no server auth scenarios, so the unit tests cover this.
   - OAuth client: done 2026-12-07. `kamak/oauth.h` (needs libcurl), set through `kamak_http_client_options.oauth`.
     - All 39 non-extension `auth/*` client scenario runs pass: 25 for 2026-07-28 and 14 for 2025-11-25. They are now in `run_client.sh`'s default list, so CI runs them, and they also pass against the ASan/UBSan build.
     - The flow runs inside `kamak_client_poll()` and blocks it, and so does the `authorize` callback. `kamak_oauth_client_authorize()` lets an application authorize first, for example on a worker thread. A non-blocking flow on the curl multi handle is possible later without changing the API, except that the callback would need a deferred form.
     - Step-up re-authorizes only when the union of scopes grows. The transport caps each request at 3 authorizations, and a `401` tries the refresh token once before a full flow.
     - The PRM `resource` must have the server's origin and a path prefix of its URL. It is sent verbatim.
     - Not included: the 2025-03-26 back-compat scenarios (no PRM, and fallback endpoints), and the extension scenarios (client credentials, enterprise-managed authorization, DPoP, workload identity).
     - A unit test runs the client against the library's own resource server and a minimal authorization server: discovery, registration, the code flow, refresh, step-up and a declined authorization.
   - Token store: done 2026-12-07. The application persists; libkamak never writes to disk.
     - `save_tokens` reports the tokens held for a server URL after each authorization or refresh, and reports a forget (both tokens NULL) when they are dropped. The record carries the server URL, resource, issuer, scope, both tokens and `expires_at`, taken from `expires_in`.
     - `save_registration` reports each Dynamic Client Registration. Pre-registered and CIMD identities are not reported, because they come from the options.
     - `kamak_oauth_client_set_tokens()` and `kamak_oauth_client_set_registration()` restore them. They check what they are given in the same way as discovery does: the resource must name the server, the issuer must be https (or loopback), and tokens and scopes must contain only valid characters.
     - A restored token is sent as is. After a `401`, the refresh token is used once the issuer's metadata has been fetched, without fetching the PRM again.
     - Tokens are now dropped when a refresh is refused, because the access token was refused too. They are also dropped when the PRM names another issuer or resource. Before this change a refresh token could reach a new issuer.
     - `kamak_oauth_credentials` gained `token_endpoint_auth_method`, which is validated. A secret method without a secret is refused.
     - `expires_at` is only recorded. Refreshing before expiry is possible later.
   - Loopback redirect helper: done 2026-12-07. `kamak_oauth_loopback` in `kamak/oauth.h`, built without libcurl too (`src/auth/loopback.c`).
     - It listens at `127.0.0.1` from creation to destruction, on a port the system chooses (or a fixed one), so the redirect URI stays the same for every authorization. `kamak_oauth_loopback_authorize()` is an `kamak_oauth_authorize_fn`.
     - A wait shows the URL (the `open_url` hook, else the system browser), then polls up to 8 connections at once, so idle speculative connections from a browser cannot hold it up. The request that ends it is a `GET` of the redirect path, with `Host: 127.0.0.1:<port>`, whose `state` decodes to the authorization request's. Anything else is refused (404, 405, 400) and the wait goes on, so a forged or stray request cannot end the authorization.
     - The answer is a static page with `Cache-Control: no-store`, `Referrer-Policy: no-referrer` and a `default-src 'none'` CSP. A denial is passed on for the OAuth client to report.
     - Timeout (5 minutes by default), and `kamak_oauth_loopback_cancel()` from any thread, including before the wait starts.
     - `kamak_oauth_open_browser()` accepts only `http`/`https` URLs made of RFC 3986 characters: no quotes, spaces or backslashes that a launcher, or a Windows handler's `"browser" "%1"` command line, could reinterpret. Windows uses `ShellExecuteW`, macOS `open`, and other systems `xdg-open`, which a shell starts in the background (the URL is a positional parameter, never parsed) so that the browser is never a child to reap. A missing `xdg-open` gives `KAMAK_ERR_UNSUPPORTED`.
     - The socket helpers of the built-in HTTP server moved to `src/transport/sock.h` to be shared.
     - Tests: stray requests, an idle connection, decoded `state` matching, reuse, denial, a buffer too small, timeout, cancellation (before and during), the `open_url` status, URL validation, `xdg-open` replaced by a script (shell metacharacters reach it intact), and the OAuth client end to end through the helper.
     - Windows: built with MinGW and syntax-checked with clang for the Windows target. The local WSL interop would not start Windows executables that day, so the Windows tests run in CI only.
   - Found on the way: the built-in HTTP server's event loop drained its wake pipe with `recv()`, which fails on a POSIX pipe, and so spun on a whole core after the first response (`bd02801`, with a CPU-time regression test).
   - Internal pre-review: done 2026-12-08, as preparation for the independent review, not a substitute for it.
     - Method: six reviewer agents (the resource server, the OAuth client and the loopback helper, each through a protocol-security lens and a memory/concurrency lens), then an adversarial verifier per finding.
     - Result: nothing critical or high. 1 medium, 11 low and 5 info findings were confirmed, and 9 were refuted.
     - The fixes:
       - Tokens go only to `https` servers or `http` on loopback, and a transport with `oauth` refuses other `http://` URLs.
       - Loopback `http` in discovery is allowed only when the MCP server is on loopback.
       - A new grant drops the previous refresh token.
       - The user is asked at most once per request, and an unreachable token endpoint no longer prompts.
       - Calls back into the OAuth client from its callbacks are refused, and destroy is deferred.
       - Grant setters change all or nothing; the subject's uniqueness across issuers is documented.
       - Loopback helper: new connections replace silent ones when every slot is busy, and a request followed at once by a FIN is parsed.
       - The `xdg-open` lookup happens before spawning.
       - Wake pair: no double close on failure, and on Windows the accepted peer is checked.
       - Every entry point reads only `struct_size` bytes of a public struct. A struct newer than the library gets `KAMAK_ERR_UNSUPPORTED`, as `docs/VERSIONING.md` promises; before, all but the JSON limits returned `KAMAK_ERR_INVALID_ARGUMENT`.
     - Tests added for each fix. All presets, clang-tidy and clang-format are clean. Conformance against ASan: server 80/80, client 50/50 scenario runs.
     - The findings report stays private.
   - Brief for the independent reviewer: `docs/AUTH-REVIEW.md` (scope, design, threat model, questions, known limits, how to build and test).
   - Next in P5: the independent review itself, which the owner arranges.
5. **Upstream reports**: checked 2026-12-07; both are already filed by others, so no new issues.
   - §10 item 9 (ending a subscription): [modelcontextprotocol#3348](https://github.com/modelcontextprotocol/modelcontextprotocol/issues/3348), open. libkamak matches its proposed fix. Optional: a short comment there adding libkamak as another implementation that follows `subscriptions.mdx`.
   - TS SDK ordering of notifications against responses: [typescript-sdk#3018](https://github.com/modelcontextprotocol/typescript-sdk/issues/3018), open, fix PRs #3023 and #2967. Nothing to add.
6. **SDK Working Group**: decided 2026-12-08, contact now (§11); clarified 2026-12-12. The owner writes and sends every message.
   - First contact, now: an introduction on the MCP Contributors Discord (`#introductions`), then technical posts in running threads where a C implementation adds evidence (`#conformance-testing-wg`, `#tasks-events-wg`, `#auth-ig`, `#transports-wg`, `#sdk-wg`). Findings go to GitHub as issues or PRs on the spec, the conformance suite or an SDK. The server's rules allow self-introduction only in `#introductions`, and no AI-written messages.
   - Not yet: a proposal for an official C SDK. Tier review applies to official SDKs with broader community adoption ([modelcontextprotocol#2814](https://github.com/modelcontextprotocol/modelcontextprotocol/issues/2814)), and adding an SDK needs SDK WG consensus and Core Maintainer approval. The proposal comes later, as an issue in `modelcontextprotocol/modelcontextprotocol`, with a sponsor from the maintainers and evidence of adoption: a release, packages, users and a second maintainer.
7. **P6 remainder**: the ABI baseline at the first release. Done: the API reference on GitHub Pages, the user guide (#40), and the two items deferred from P4, the fd export for external event loops (#36) and server-side replay on `Last-Event-ID`, for response streams (#37) and the session's `GET` stream (#41).
8. **P7 (1.0)**:
   - API freeze.
   - OSS-Fuzz onboarding.
   - Sigstore-signed releases and an SBOM.
   - A published ROADMAP, issue labels and SLAs.
   - A tier-check run.
   - Then the Tier 2 application.

   `docs/VERSIONING.md` and `docs/DEPENDENCIES.md` already exist.
9. **Repository settings (owner)**: OpenSSF Scorecard also scores the following:
   - the OpenSSF Best Practices badge;
   - branch protection or a ruleset on `main`;
   - a second reviewer, for the Code-Review check.
