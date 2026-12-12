# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/2.0.0/), and this project
follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html) as described in
[docs/VERSIONING.md](docs/VERSIONING.md). Before 1.0, any minor release may break the API or ABI.

## [Unreleased]

Nothing has been released yet. The first release will be 0.1.0.

### Changed

Migration notes for code written against earlier snapshots of `main`:

- The project is renamed from libmcp to libkamak. Every public name moves: the prefixes `mcp_` and
  `MCP_` become `kamak_` and `KAMAK_`, the headers `<mcp/...>` become `<kamak/...>` (the umbrella
  header `mcp/mcp.h` is now `kamak/kamak.h`), the CMake package and target `mcp`/`mcp::mcp` become
  `kamak`/`kamak::kamak`, the pkg-config module `mcp` becomes `kamak`, the library file `libmcp`
  becomes `libkamak`, and the CMake options `MCP_*` become `KAMAK_*`. The protocol's own names
  (`Mcp-Session-Id`, `MCP-Protocol-Version` and the like) do not change.
- The JSON-RPC error body of an HTTP-level refusal (404 unknown session, 406, 415, 413, ...) has no
  `"id"` member instead of `"id": null`: both supported schemas allow the id to be left out of
  an error response, and neither allows null. The client accepts either form, and fails the
  request of that exchange with the error.
- A malformed message that looks like a response (no `method`, but a `result` or `error`) is
  dropped without an answer, instead of getting an Invalid Request error with its id.
- `kamak_http_client_options.ca_file` is copied at create, like `url`.
- The HTTP client reopens the session's GET stream after any failure except 405, waiting from
  1 s up to 30 s between tries, and after a 404 on that stream keeps the session id, so the next
  request starts a new session.
- `kamak_client_destroy` may be called from a callback of the client or of its requests. No callback
  runs after that, and the transport is destroyed when the outermost call into the client returns.
  After `kamak_client_request_free`, none of the request's callbacks runs, including those of a
  `server/discover` that the client still uses as its era probe.
- The client answers at most `kamak_client_options.max_input_requests` input requests in one round
  (a new member, default 16 as on the server). A round with more fails with
  `KAMAK_ERR_LIMIT_EXCEEDED`, before any callback. An `input_required` result in a legacy-era session
  fails with `KAMAK_ERR_PROTOCOL`.
- A `subscriptions/listen` that the server ends with `notifications/cancelled` completes with
  `KAMAK_ERR_CANCELLED`.
- `kamak_client_input_respond` returns `KAMAK_ERR_INVALID_ARGUMENT` for malformed JSON in answer to a
  legacy-era server request too, and leaves the handle usable.
- The client does not cache a response to a request sent before a notification that the result
  changed, and applies its own `limits`, not the default ones, wherever it reads a result again.
- `kamak_client_create` refuses a transport whose `struct_size` ends before `ctx`.
- `kamak_client_wait` returns `KAMAK_PENDING`, with the request still in flight, when the request can
  only go on once the application answers an input request it holds. It used to block until the
  request's timeout, or forever without one. Answer the input request, then wait again.
- A caller that reaches the task limit gets the place of its oldest cancelled task whose handler
  has returned, so `tasks/get` may answer "Task not found" for that one before its TTL has passed.
- The engine holds no lock while it sends a notification, so a sink that blocks, such as a full
  stdout pipe, holds up only the thread that sends, where other threads used to wait busily for
  it. Replacing or destroying a session's sink still waits for calls of it. The sink of a session
  or of a `subscriptions/listen` request may now be called from several threads at once. Ending a
  subscription while a thread is sending on it returns at once; that thread then sends the final
  response and calls `done`.
- Sessions of 2025-03-26 take JSON-RPC batches, as that revision requires, on both sides. The
  server answers one with a single array, so `kamak_sink.send` may get an array in such a session.
  A batch holds at most 100 messages. `kamak_auth_resource_options.operation_scopes` is called for
  each of them.
- A client whose server answers `initialize` with a protocol version the client does not support
  fails every later request with `KAMAK_ERR_UNSUPPORTED`, instead of starting a new handshake on the
  same connection. Destroy the client to disconnect.
- The built-in HTTP server listens on every address `kamak_http_server_options.host` resolves to
  (both `127.0.0.1` and `::1` for `"localhost"`), all on one port; it used to take the first one
  only. If the port is taken on one of them, create fails with `KAMAK_ERR_IO`. `"::"` takes IPv4
  connections too on every OS that can. A new connection has `header_timeout_ms`, not
  `idle_timeout_ms`, to send its first request.
- When the HTTP session table is full, a new session ends the least recently used idle session of
  the same principal, if it has one, before anyone else's.
- The SSE parser skips a leading byte order mark also when it arrives in pieces.
- `kamak_server_options.limits` and `kamak_client_options.limits` are now `const kamak_json_limits *`,
  and `kamak_http_server_options.http` is `const kamak_http_options *`. NULL means the defaults, and
  create copies the struct. Instead of `o.limits.max_depth = 32;`, set up an `kamak_json_limits`
  with `KAMAK_JSON_LIMITS_INIT`, change it, and pass `o.limits = &lim;`. A by-value member would
  have moved the later fields of the outer struct whenever the inner struct grew. The client now
  refuses a bad `limits.struct_size` at create, as the server already did.
- The transport constructors (`kamak_memory_transport_create`, `kamak_stdio_client_transport_create`
  and `kamak_http_client_transport_create`) need `out` set to `KAMAK_CLIENT_TRANSPORT_INIT` first.
  They write only its `struct_size` bytes, so an application built against an older, shorter
  `kamak_client_transport` is never written past its end. A `struct_size` of 0 is refused with
  `KAMAK_ERR_INVALID_ARGUMENT`.
- The stdio client transport takes `read_fd` and `write_fd` only when it is created: if creating
  it fails, they stay open and the caller closes them. They may be the same descriptor, which is
  then closed once. Messages the server has not read are queued up to 32 MiB; past that, sends
  fail with `KAMAK_ERR_LIMIT_EXCEEDED`. When the server stops reading its stdin, sends fail with
  `KAMAK_ERR_IO` but its output is still read until it ends, so answers it already wrote arrive.
  On macOS such a send no longer ends the process with `SIGPIPE`.
  The `cwd` option works wherever the C library has `posix_spawn_file_actions_addchdir_np`
  (now found by the build, so also musl and FreeBSD); elsewhere it is `KAMAK_ERR_UNSUPPORTED`.
- `kamak_stdio_serve()` answers every line longer than `max_line_bytes` with -32600, also one that
  arrives whole in a single read.
- The `*_INIT` macros now work from C++11 on: in C++ they expand to a lambda that
  value-initializes the struct and sets its members, instead of designated initializers, which
  C++ has only from C++20 (and then warns about the members left out).
- API for features the 2026-07-28 specification deprecates now warns at compile time
  (`KAMAK_DEPRECATED`). This covers logging (`kamak_server_options.logging`, `kamak_call_log*`,
  `kamak_client_set_log_level`, the request options `log` and `log_level`), sampling
  (`kamak_client_options.on_sample`) and roots (`kamak_client_options.on_roots`). Struct members
  are marked in C only, because C++ compilers would warn on every copy of the struct. An
  application that must keep supporting these features defines `KAMAK_NO_DEPRECATION_WARNINGS`
  before including any libkamak header. In C, `KAMAK_SERVER_OPTIONS_INIT` now uses designated
  initializers so that it does not name the deprecated member.
- `kamak_listen_filter` starts with `struct_size`, like the other extensible structs: initialize it
  with `KAMAK_LISTEN_FILTER_INIT` instead of `{0}`. `kamak_client_listen` refuses a `struct_size` of
  0 with `KAMAK_ERR_INVALID_ARGUMENT`.
- `kamak_oauth_credentials` and `kamak_oauth_tokens` start with `struct_size`, so they can grow
  without breaking the ABI. Initialize them with `KAMAK_OAUTH_CREDENTIALS_INIT` and
  `KAMAK_OAUTH_TOKENS_INIT`. `kamak_oauth_client_options.credentials` is now an array of pointers
  (`const kamak_oauth_credentials *const *`), so that each entry carries its own size:
  `const kamak_oauth_credentials *list[] = {&k}; o.credentials = list;`. A `struct_size` of 0 is
  refused with `KAMAK_ERR_INVALID_ARGUMENT`, and one larger than the library knows with
  `KAMAK_ERR_UNSUPPORTED`. The structs passed to `save_tokens` and `save_registration` have
  `struct_size` set.
- `kamak_oauth_client_create()` refuses a `redirect_uri` that is plain `http` to a host other than
  a loopback address (`KAMAK_ERR_INVALID_ARGUMENT`): the authorization code would travel in the
  clear. `https`, loopback `http` and private-use schemes are accepted as before. The client
  reads at most 1024 entries of a metadata document's `scopes_supported` and
  `token_endpoint_auth_methods_supported`. The new `kamak_oauth_client_options.require_iss` refuses
  authorization servers that do not support the RFC 9207 `iss` parameter (off by default).
- `kamak_auth_grant_set_subject()` keeps the previous subject when it fails, as documented. The
  OAuth loopback helper wipes received requests when it closes a connection. Listening and
  accepted sockets (HTTP server, loopback helper) are created close-on-exec where the platform
  can do so atomically (`SOCK_CLOEXEC`, `accept4`, `WSA_FLAG_NO_HANDLE_INHERIT`).
- `kamak_implementation` gains `description` and `icons` (the schema's `Implementation`), which
  appear in `serverInfo` and `clientInfo`. Icons are validated like those of tools, at create.
  The struct is embedded in the server and client options, so this moves their later fields:
  rebuild against the new headers.
- `kamak_auth_resource_options.ctx` is renamed `user`, the name every other options struct uses
  for the pointer passed to its callbacks.
- `kamak_http_server_run()` runs once. Stopping closes the listener, so a second call returns
  `KAMAK_ERR_INVALID_ARGUMENT` instead of serving nothing. Create a new server to serve again.
- A session-based (2025-11-25 and earlier) session keeps the `tools`, `resources` and `prompts`
  capabilities it was told about at `initialize`: once the last item is removed, its list
  requests get an empty list, not -32601. Outside HTTP, `ping` is answered before `initialize`
  too, as the session-based lifecycle allows.

### Added

- `KAMAK_USE_SYSTEM_YYJSON` (default `OFF`), for distributions: builds the JSON backend against an
  installed yyjson 0.10.0 or later, found through its CMake package or pkg-config, instead of the
  bundled copy. A static library built this way names yyjson in `kamakConfig.cmake` and in
  `Requires.private` of `kamak.pc`. CI tests it with yyjson 0.10.0 and 0.13.0.
- A user guide, `docs/guide/`: getting started, servers, input requests, clients, transports,
  subscriptions, tasks, authorization, JSON, and operating libkamak. The test build compiles every C
  block of the guide with the project's warnings (`cmake/KamakGuideSnippets.cmake`).
- `kamak_client_poll_fds`: drives a client from an external event loop. It reports the descriptors
  the transport waits on (stdio: the pipes, on Windows their event handles; HTTP: libcurl's
  sockets) and the longest wait before `kamak_client_poll(client, 0)` must run, request timeouts
  and task polls included. Custom transports opt in with the new `kamak_client_transport.fds`.
- Stream resumption on the HTTP server, for sessions of 2025-03-26 to 2025-11-25:
  `kamak_http_options.sse_replay_bytes` (off by default) gives SSE events ids and keeps each response
  stream's latest events. A client that loses the connection resumes with a GET carrying
  `Last-Event-ID`: the events after it are replayed, and the stream goes on until the response.
  The request is cancelled only if no resume comes within `sse_replay_timeout_ms` (60 s by
  default). The session's GET stream is resumable too: the notifications sent while its client
  is away are kept and replayed, and a GET without `Last-Event-ID` replaces the stream. The HTTP
  client reopens that stream with `Last-Event-ID`, and without it when the server refuses the
  resumption with a 4xx.
- API reference: `doxygen docs/api/Doxyfile` builds it into `build/docs/html`. Every public
  declaration is documented, and CI fails on any Doxygen warning.
- An ABI check in CI: `scripts/abi_check.sh` compares the shared library with the pull request's
  base using libabigail. It reports changes before 1.0, and from 1.0 fails on an incompatible one
  without a new major version.
- `kamak_task_options.max_tasks_per_principal`: how many tasks one caller may have at once, within
  `max_tasks` (off by default).
- Examples: `stdio_client`, `http_server` (with OAuth bearer-token protection), `http_client`
  (with OAuth in the browser), `tasks` and `subscriptions`. The self-contained ones run as tests.
- `kamak_client_complete`: a typed starter for `completion/complete`, for a prompt or resource
  template argument with optional `context.arguments`.
- `KAMAK_RPC_URL_ELICITATION_REQUIRED` (`-32042`) and `KAMAK_NOTIFICATION_ELICITATION_COMPLETE`, for
  URL-mode elicitation on 2025-11-25 sessions.

- Core library (`kamak/core.h`, `kamak/json.h`): status codes, string slices, strict UTF-8 validation,
  injectable allocators, arenas, and a strict RFC 8259 / I-JSON facade over vendored yyjson with
  input limits.
- Server engine (`kamak/server.h`) for protocol revision 2026-07-28: `server/discover`, tools,
  resources, resource templates, prompts, completion, pagination, caching hints, progress,
  logging, cancellation, multi round-trip requests with a sealed `requestState`,
  `subscriptions/listen`, and runtime list changes. `kamak_server_create` refuses an invalid
  `limits.struct_size`. An `kamak_call_set_state` refused for size keeps the earlier state. On a
  2025-11-25 or older session, a missing client capability is answered with `-32602` (HTTP 200).
  An optional `subscribe_check` callback decides which resource URIs a caller may watch, given
  its principal and scopes: a refused `resources/subscribe` gets the same error as an unknown
  resource, and a `subscriptions/listen` filter leaves the URI out of its acknowledgement.
- Tasks extension (`io.modelcontextprotocol/tasks`, SEP-2663), server side. Set
  `kamak_server_options.tasks` (`kamak_task_options`: TTL, poll interval, task limit) to enable it,
  and mark tools with `kamak_tool_def.task_support` (forbidden, optional or required). A handler
  calls `kamak_call_create_task`: the caller gets a `CreateTaskResult` at once, the call keeps
  running, and its outcome settles the task (a tool error completes it, a protocol error fails
  it). Input requests park the task as `input_required` until `tasks/update` has answered all of
  them; wire keys stay unique for the task's lifetime. `tasks/cancel` and
  `kamak_server_cancel_tasks` cancel cooperatively. Tasks are bound to the caller's principal,
  expire after their TTL, and outlive the connection of their request. A client that did not
  declare the extension gets `-32021`; a required-task tool is refused before its handler runs.
  The 2025-11-25 `initialize` result does not advertise the extension. A `subscriptions/listen`
  with `taskIds` acknowledges the caller's own tasks and sends `notifications/tasks` for them,
  each carrying the task as `tasks/get` would return it: the current state first, then every
  change of status or status message. A tasks server offers `subscriptions/listen` even without
  list-changed or resource notifications.
- Tasks extension, client side. With `kamak_client_options.tasks` the client declares the
  extension and follows a `tools/call` answered with a task to its end. It polls `tasks/get` at
  the server's suggested interval, answers input requests through the usual callbacks and
  `tasks/update`, and completes the request with the task's result (`KAMAK_OK`), error
  (`KAMAK_ERR_RPC`) or cancellation (`KAMAK_ERR_CANCELLED`). Cancelling, freeing or timing out the
  request, or a failing input callback, sends `tasks/cancel`. The request option `on_task`
  reports status changes; `kamak_client_request_task_id` gives the id. `kamak_client_get_task`,
  `kamak_client_update_task` and `kamak_client_cancel_task` drive a task by hand; a client that
  declares the extension through `extra_capabilities` gets the `CreateTaskResult` as its result.
  The client also subscribes to each task it follows with `subscriptions/listen`. While the
  server agrees, a notification fetches the task at once and the regular polls slow down to one
  every 30 seconds as a fallback; the subscription ends with the request.
  `kamak_listen_filter.task_ids` subscribes by hand.
- stdio transport (`kamak/stdio.h`) for servers and clients. The client launches the server with
  `posix_spawnp` on POSIX, or on Windows with `CreateProcessW` in a Job Object over overlapped pipes.
  Its pipes are created close-on-exec where `pipe2` exists, so a process spawned on another thread
  cannot inherit them. A server that writes many short lines no longer slows the client down. A
  message that cannot be queued in full is not queued at all. Sockets of the built-in HTTP server
  and the OAuth loopback listener are not inherited by child processes on Windows, as on POSIX.
  Timed waits use the monotonic clock, so a wall-clock change does not stretch them.
- Streamable HTTP (`kamak/http.h`): a framework-neutral adapter and a built-in HTTP/1.1 server with
  a hardened request parser. Destroying an endpoint waits for deferred handlers of cancelled
  requests to complete. The built-in server drops a client that leaves a complete response unread
  for 5 s. A session's GET and DELETE answer 400 to a repeated or mismatched MCP-Protocol-Version,
  and transport-level error bodies carry `"id":null`.
- Client engine (`kamak/client.h`): `_meta` injection, version negotiation, multi round-trip input
  callbacks, list caching, `x-mcp-header` (with a `tools/list` refresh and one retry of
  `tools/call` after a HeaderMismatch error), subscriptions, cancellation, blocking wrappers, and
  an in-memory transport. An input handle held with `KAMAK_PENDING` stays valid until it is answered
  or failed, even if its request ends first; answering it then returns `KAMAK_ERR_CANCELLED`.
  When several requests see an expired 2025-11-25 session, they all wait for the one new session
  and are sent again. Before `initialized`, a server's `ping` is answered and other server
  requests get `-32601`. `kamak_client_create` refuses `extra_capabilities` with a NULL pointer
  and a nonzero length.
- Optional Streamable HTTP client on libcurl (`kamak/http_client.h`). When a server refuses the
  `initialize` POST with a 4xx, the client falls back to the deprecated HTTP+SSE transport of
  2024-11-05. It opens a GET stream at the URL, sends every message to the `endpoint` that the
  stream names, and reads the answers from the stream. The endpoint must have the URL's scheme,
  host, port and credentials, so a server cannot redirect the client's messages or its token.
  When the stream ends, the requests awaiting an answer fail, and the next request starts a new
  session. The client's default versions now include 2024-11-05 (`KAMAK_PROTOCOL_2024_11_05`), for
  these servers and for older stdio servers.
- Authorization for servers (`kamak/auth.h`): the Streamable HTTP endpoint can act as an OAuth 2.1
  resource server. It serves the Protected Resource Metadata document (RFC 9728) and answers
  `401`, `400` and `403 insufficient_scope` with `WWW-Authenticate` challenges. It checks tokens
  through a `verify` callback, then enforces audience, expiry, required scopes and per-operation
  scopes. Handlers get the subject from `kamak_call_principal()` and the scopes from
  `kamak_call_has_scope()`. HTTP sessions are now bound to the principal that started them, so the
  subject must be unique across the issuers `verify` accepts. A grant setter that fails leaves
  the grant unchanged. `http` resources are accepted on any `127.x.y.z` host, as in the OAuth
  client. The derived metadata URI leaves out trailing slashes of the resource path, as clients
  do, so `https://h/mcp/` serves its metadata at `/.well-known/oauth-protected-resource/mcp`.
- Authorization for clients (`kamak/oauth.h`, with libcurl): set `kamak_http_client_options.oauth`
  and the transport sends a Bearer token, authorizing when the server answers `401` or `403`.
  It discovers the Protected Resource Metadata and the authorization server metadata (RFC 9728,
  RFC 8414, OpenID Connect) and checks that both name the server and issuer exactly. It identifies
  the client by pre-registration, a Client ID Metadata Document or Dynamic Client Registration,
  and runs the authorization code grant with PKCE S256, `resource` (RFC 8707) and the RFC 9207
  `iss` check. It also handles scope step-up, refresh tokens and authorization server changes.
  Tokens go only to an `https` server, or `http` on a loopback host: creating a transport with
  `oauth` and any other `http://` URL fails. Metadata and endpoints must be `https`, and `http` on
  loopback is accepted only when the MCP server itself is on loopback. The user is asked at most
  once per request, and a token endpoint that can't be reached fails the request without asking.
  From the client's own callbacks, calls that change its state are refused, and
  `kamak_oauth_client_destroy()` takes effect when the flow returns.
  The application supplies the callback that shows the authorization URL to the user. Tokens and
  secrets are wiped when freed. A refused request fails with the new `KAMAK_ERR_UNAUTHORIZED`.
  To keep authorizations across runs, the application saves what the `save_tokens` and
  `save_registration` callbacks report and restores it with `kamak_oauth_client_set_tokens()` and
  `kamak_oauth_client_set_registration()`. libkamak writes nothing to disk itself. A restored
  refresh token is used after fetching only the issuer's metadata. Tokens are dropped, and the
  store told, when they are refused or the server names another issuer or resource.
  `kamak_oauth_credentials` has a `token_endpoint_auth_method` field, so initialize it with
  designated initializers. For native applications, `kamak_oauth_loopback` supplies the redirect
  URI and the `authorize` callback: it listens at `127.0.0.1` (RFC 8252), opens the system browser
  (`kamak_oauth_open_browser()`), and captures the redirect that carries the request's `state`. It
  works without libcurl. When every connection slot is busy, a new connection replaces a silent
  one, so another local process can't keep the browser out. When connections can't be accepted
  at all, for example because the process is out of file descriptors, the wait fails with
  `KAMAK_ERR_IO` instead of spinning until it times out.
- OpenTelemetry trace context in `_meta`:
  - Clients set `kamak_client_request_options.trace` (`traceparent`, `tracestate`, `baggage`),
    which is checked against the W3C syntax with `kamak_trace_context_valid()`.
  - Clients can also add extension members with `kamak_client_request_options.meta`. Both are
    sent in either era and on every round of a request, and are left out of the cache key.
  - Handlers read the trace context with `kamak_call_trace_context()`, which leaves out values
    that are not valid, and the whole `_meta` with `kamak_call_meta()`.
- Deprecation reporting: an `on_deprecation` hook in the server, client and OAuth client options
  reports the first use of each deprecated feature (`kamak_deprecation`). The features are roots,
  sampling and its `includeContext` values, logging, Dynamic Client Registration, and the
  HTTP+SSE transport (reported when the HTTP client falls back to it).
- Dual-era support for 2025-11-25 peers: server sessions over stdio and HTTP (`Mcp-Session-Id`,
  GET stream), input requests sent as server-to-client requests, a client era probe with
  `initialize` fallback, and SSE resumption.
- Examples: `hello_stdio_server`, `everything_server`, `everything_client`. The example servers
  refuse text that does not fit their format buffers (`-32602` "Input too long").
- Server and client conformance runs for both protocol revisions in CI, fuzz targets for every
  parser of untrusted input, and `docs/DEPLOYMENT.md` for running behind a reverse proxy. The
  server and HTTP fuzz targets also cover sessions of 2025-11-25 and older revisions.
- Installation: CMake package (`find_package(kamak)`) and a relocatable `kamak.pc` for pkg-config,
  which also resolves under a multiarch libdir such as `lib/x86_64-linux-gnu`. A static install
  links libm by name, not by a host path.

[Unreleased]: https://github.com/aoreshkov/libkamak/commits/main
