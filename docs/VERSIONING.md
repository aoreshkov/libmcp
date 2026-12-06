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
- Enum values are never renumbered; new values are appended.
- Only `mcp_*` symbols are exported; everything else has hidden visibility.

## Protocol versions

Each release documents the MCP protocol revisions it supports (currently `2026-07-28` and
`2025-11-25`). Deprecated protocol features are marked `MCP_DEPRECATED` in headers for at least the
specification's deprecation window, and are removed only in a major release.

## Breaking-change process

Breaking changes need an issue labelled `breaking`, a migration note in [`CHANGELOG.md`](../CHANGELOG.md), and, after 1.0,
one minor release in which the old API is deprecated before it is removed.
