# libmcp API reference {#mainpage}

libmcp is a C11 implementation of the Model Context Protocol (MCP): servers,
clients, and their stdio and Streamable HTTP transports.

Include `mcp/mcp.h` for everything, or a single header:

| Header | Contents |
|---|---|
| mcp/core.h | Status codes, strings, allocators, arenas, version |
| mcp/json.h | JSON parser, reader and builder |
| mcp/protocol.h | Protocol versions, method names, error codes and shared types |
| mcp/server.h | Server engine: tools, resources, prompts, calls, sessions |
| mcp/client.h | Client engine and the client transport interface |
| mcp/stdio.h | stdio transports for servers and clients |
| mcp/http.h | Streamable HTTP endpoint and built-in HTTP server |
| mcp/http_client.h | Streamable HTTP client transport (libcurl) |
| mcp/auth.h | Authorization for servers (protected resource) |
| mcp/oauth.h | OAuth 2.1 client and the loopback redirect helper |
| mcp/export.h | Export, attribute and linkage macros |
| mcp/config.h | Version and build configuration |

The copy at <https://aoreshkov.github.io/libmcp/> documents the development
version on `main`; the branch and commit appear next to the project name.
Nothing has been released yet, and the API may change until 1.0.

The conventions every header follows are listed in mcp/core.h. The
[user guide](https://github.com/aoreshkov/libmcp/blob/main/docs/guide/README.md)
explains each feature with examples.
