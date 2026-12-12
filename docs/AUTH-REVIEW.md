# libkamak authorization module: brief for an independent review

libkamak is a C17 SDK for the [Model Context Protocol](https://modelcontextprotocol.io) (MCP). It
supports protocol revision 2026-07-28 and the 2025-11-25 legacy era. This brief asks for an
independent security review of its authorization module. That review is the last exit criterion of
phase P5 in [PLAN.md](PLAN.md) and must be done before 1.0.

- **Repository:** <https://github.com/aoreshkov/libkamak>
- **Commit under review:** fixed when the review starts. The module has had an internal pre-review
  by the authors' tooling, and its fixes are in. A later whole-SDK review made these changes to
  the module, which are worth a look:
  - The resource server and the OAuth client share one loopback-host test,
    `kamak__http_host_is_loopback` in `src/transport/http_parser.c`. The resource server now accepts
    any `127.x.y.z`, as the client already did.
  - The resource server leaves trailing slashes out of the derived metadata URI, as the client does.
  - The loopback helper's wait ends with `KAMAK_ERR_IO` when `accept` fails in a lasting way, such as
    running out of descriptors (`kamak__sock_accept_retry` in `src/transport/sock.h`).
  - New tests: the redirect's `state`, repeated parameters and `iss`, and a test authorization
    server that checks the PKCE S256 challenge.
- **Licence:** Apache-2.0
- **Reporting:** for anything exploitable, use the private channel described in
  [SECURITY.md](../SECURITY.md). Everything else can go in a written report or in issues.

## Scope

About 3,800 lines in all.

| Part | Files | What it does |
|---|---|---|
| Resource server | `src/auth/rs.c`, `src/auth/auth_internal.h`, `include/kamak/auth.h`, `kamak__http_host_is_loopback` in `src/transport/http_parser.c`; the hooks in `src/transport/http.c` (`kamak__auth_rs_*`, `respond_auth`) | Bearer checks for an MCP server. Serves the Protected Resource Metadata (RFC 9728). Answers `400`, `401` and `403` per RFC 6750. Hands the token to the integrator's `verify` callback, then checks audience (RFC 8707) and expiry itself. Binds the subject into MRTR `requestState` and legacy sessions. |
| OAuth 2.1 client | `src/auth/oauth_client.c`, `src/auth/oauth_internal.h`, `include/kamak/oauth.h`; the hooks in `src/transport/http_client.c` (`auth_headers`, `run_auth`, the 401/403 handling, `WWW-Authenticate` capture) | Discovery: PRM, then RFC 8414 or OpenID metadata. Then PKCE S256, `state`, RFC 9207 `iss`, RFC 8707 `resource`, pre-registered clients, Client ID Metadata Documents, Dynamic Client Registration (RFC 7591), refresh, and step-up on `insufficient_scope`. Tokens are held in memory and reported to the application for storage. libcurl does all HTTPS. |
| Loopback redirect helper | `src/auth/loopback.c`, the loopback part of `include/kamak/oauth.h`, `src/transport/sock.h` | The RFC 8252 §7.3 redirect listener on `127.0.0.1`, and a browser launcher: `xdg-open` through `sh`, `/usr/bin/open`, or `ShellExecuteW`. |

Out of scope:
- the rest of the SDK (the JSON-RPC engines, the HTTP/1.1 parser, which has its own fuzzing, and stdio);
- vendored yyjson and Monocypher;
- libcurl itself.

The integrator's `verify` callback (JWT validation or introspection) is outside the library by
design. Where the library trusts it, that is in scope.

## Design and intended guarantees

Each public header has a header comment with the intended behaviour, and the code is reviewed
against it. The main points:

- **Resource server**
  - Every request to the MCP endpoint is authorized. The exceptions are the PRM document and
    `/healthz`.
  - The Host and Origin allow-lists are checked first, so an origin that is refused learns nothing
    about authorization.
  - A malformed or repeated `Authorization` header gets `400 invalid_request`.
  - A token whose audiences don't include the resource, or whose expiry (when `verify` reports one; 0 means none) has passed, is rejected
    whatever `verify` says.
  - A `403` lists every scope the operation needs. A JSON-RPC batch (2025-03-26 sessions
    only) needs the scopes of everything in it.
  - A `requestState` or legacy session that belongs to one principal is refused for any other.
- **OAuth client**
  - The PRM `resource` must have the MCP server's origin and a path prefix of its URL. It is sent
    verbatim.
  - The metadata `issuer` must match exactly the URL it was fetched for.
  - Only PKCE S256 is used.
  - The `iss` in the authorization response is checked whenever it is sent, and required when the
    server advertises it. `require_iss` refuses servers that do not.
  - `redirect_uri` must be `https`, `http` on a loopback host, or a private-use scheme.
  - Step-up re-authorizes only when the union of scopes grows.
  - The transport allows at most 3 authorizations per request. A `401` tries the refresh token once
    before a full flow.
  - The library never writes to disk.
- **Loopback helper**
  - It listens on `127.0.0.1` only, from create to destroy.
  - A wait ends only on a `GET` to the configured path that carries `Host: 127.0.0.1:PORT` and the
    expected `state`, compared after percent and form decoding. Any other request gets an error
    page, and the wait goes on.
  - Up to 8 connections at once, 10 s per connection, 5 minutes per wait.
  - `kamak_oauth_loopback_cancel()` may be called from any thread.
  - The launcher accepts only `http` and `https` URLs made of RFC 3986 characters. Its URL never
    passes through a parser: on POSIX it is a positional parameter of `sh`.

## Threat model

| Attacker | Capabilities | Must not be able to |
|---|---|---|
| Remote client of an MCP server | Sends arbitrary HTTP requests to the endpoint | Reach a tool, resource or prompt without a token the integrator accepts; use a token minted for another resource or an expired one; use another principal's session or `requestState`; inject into response headers |
| Malicious MCP server, or a network attacker for plain `http` on loopback | Controls the 401/403 challenges, the PRM, and redirects | Get a token issued for another server, or any credential meant for another authorization server; read a token in transit (tokens go only to `https`, or `http` on loopback); steer the client to an authorization server the PRM doesn't name; aim the client at plain-`http` services on the user's machine when the server itself is remote; prompt the user more than once per request, or loop; corrupt memory through metadata or token responses. Accepted: discovery may still send blind requests to `https` URLs the server names, as with other OAuth clients |
| Malicious authorization server (in a mix-up attack) | Answers discovery, registration and token requests | Obtain a code or token meant for another authorization server, when that server supports RFC 9207 or `require_iss` is set (see below); get tokens or secrets into logs |
| Local process on the user's machine | Can bind ports and connect to `127.0.0.1` | Capture the authorization code; complete or block the redirect wait. Holding connections is a known limit: see below |
| Web page in the user's browser | Can send cross-site requests to `127.0.0.1` | Complete the wait with a code of its own choosing (login CSRF), or read the redirect |

## Specific questions for the reviewer

1. Is the PRM `resource` check (same origin and a path prefix) strict enough, and is a token ever
   sent to an origin it wasn't obtained for, including after a redirect or a changed PRM?
2. Does the client handle every authorization-response shape correctly: `error`, a missing `code`,
   a repeated parameter, a missing `iss` when it is required?
3. Can a server's challenges drive unbounded work: registration, authorization or refresh loops,
   or metadata fetches?
4. Are network-controlled sizes bounded everywhere (metadata, token responses, challenges), and is
   every JSON string used within the lifetime of its document?
5. Resource server: can any route or method (OPTIONS, GET, DELETE, the legacy endpoints) reach the
   engine without the check?
6. Loopback: is the local denial of service accepted below acceptable, and is the launcher safe on
   all three systems?
7. Secret hygiene: the OAuth client allocates through an allocator that wipes every block when it
   is freed, and the transport wipes the `Authorization` header lines it built. Are there copies
   it misses, for example in libcurl's own buffers, in the loopback helper's request buffers
   (which hold the authorization code), or in the caller's output buffer?

## Known limits and decisions

- **Blocking flow:** the OAuth flow blocks `kamak_client_poll()`. This is accepted for 1.0, and a
  non-blocking form is reserved as an addition. See PLAN.md §11.
- **Not implemented:** the 2025-03-26 back-compat auth scenarios (no PRM, fallback endpoints) and
  the auth extensions (client credentials, enterprise-managed authorization, DPoP, workload
  identity).
- **Local processes:** with a fixed port, a local process can bind it first; ephemeral ports are
  the default. A flood of connections no longer keeps the browser out (new connections replace
  silent ones), but a local process can still slow the wait down or end it with a forged request
  that fails the `state` or PKCE checks.
- **Mix-up without RFC 9207:** when the authorization server neither sends `iss` nor advertises
  it, nothing ties the code to the server that issued it, so a malicious authorization server
  the client was sent to can relay a code the user obtained from another. A per-issuer redirect
  URI would not help a native client, whose loopback redirect URI anyone can register.
  `require_iss` refuses such servers; it is off by default because many do not support RFC 9207.
- **Fuzzing:** `fuzz_oauth` covers the `WWW-Authenticate` parser, the PRM `resource` check, the
  PRM and authorization server metadata, and the resource server's bearer and scope checks. The
  redirect parser and the token and registration responses are covered by unit tests only.

## How to build and test

You need Linux or macOS, CMake 3.25 or newer, Clang or GCC, and libcurl development headers.
Windows builds with MSVC, clang-cl or MinGW. The conformance runs also need Node.js.

```sh
cmake --preset asan && cmake --build build/asan     # ASan + UBSan
ctest --preset asan
build/asan/tests/kamak_unit_tests --filter='oauth*'    # OAuth client and loopback
build/asan/tests/kamak_unit_tests --filter='*auth*'    # resource server
tests/conformance/run_client.sh                      # auth/* client scenarios, MCP conformance suite
```

- `tests/unit/test_oauth.c` runs the client end to end against the library's own resource server,
  a minimal authorization server that checks PKCE S256, and a scripted browser. It also feeds the
  client redirects with a wrong `state`, a repeated `state` and a foreign `iss`.
- `tests/unit/test_oauth_loopback.c` covers the redirect helper and the launcher.
- The conformance suite runs 39 `auth/*` client scenarios: 25 for 2026-07-28 and 14 for 2025-11-25.
  All of them pass in CI.
