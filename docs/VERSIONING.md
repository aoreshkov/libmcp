# Versioning and compatibility policy

libmcp follows [Semantic Versioning 2.0.0](https://semver.org/).

## Before 1.0 (0.y.z)

- Any **minor** release may break the API or ABI. The shared-library SONAME is `libmcp.so.0.<minor>`.
- Patch releases are API- and ABI-compatible.

## From 1.0

- **Major**: may break API or ABI. SONAME `libmcp.so.<major>`.
- **Minor**: adds API in a backward-compatible way; ABI-compatible (CI will check this with libabigail from 1.0).
- **Patch**: bug and security fixes only.

## How the ABI stays stable

- Handles are opaque; their layout is never public.
- Option structs start with `uint32_t struct_size`. The library accepts smaller (older) structs,
  filling defaults for missing fields, and rejects larger (newer) ones with `MCP_ERR_UNSUPPORTED`.
- A struct the library fills in, such as the transport a constructor returns, works the same way
  in reverse: the caller sets `struct_size` with the `*_INIT` macro first, and the library writes
  only that many bytes.
- One extensible struct never embeds another by value, which would move the outer struct's later
  fields when the inner one grows. It points to it instead, with NULL meaning the defaults.
- A struct without `struct_size` (such as `mcp_str`, `mcp_implementation`, `mcp_tool_annotations`,
  `mcp_trace_context` or `mcp_cache_hint`) may be embedded by value or used in arrays, so from 1.0
  its layout is frozen until the next major release. New members go into the structs that use it.
- Enum values are never renumbered; new values are appended.
- Only `mcp_*` symbols are exported; everything else has hidden visibility.

## Protocol versions

Each release documents the MCP protocol revisions it supports (currently `2026-07-28` and
`2025-11-25`). Deprecated protocol features are marked `MCP_DEPRECATED` in headers for at least the
specification's deprecation window, and are removed only in a major release.

- The compile-time warnings cover functions in C and C++, and struct members in C only.
- `MCP_NO_DEPRECATION_WARNINGS`, defined before including any libmcp header, silences them, for
  applications that must keep supporting such a feature.
- At run time, the `on_deprecation` hooks of the server, client and OAuth client options report
  the first use of each deprecated feature (`mcp_deprecation` in `mcp/protocol.h`).

## Breaking-change process

Breaking changes need an issue labelled `breaking`, a migration note in [`CHANGELOG.md`](../CHANGELOG.md), and, after 1.0,
one minor release in which the old API is deprecated before it is removed.
