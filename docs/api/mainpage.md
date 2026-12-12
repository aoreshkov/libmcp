# libkamak API reference {#mainpage}

libkamak is a C11 implementation of the Model Context Protocol (MCP): servers,
clients, and their stdio and Streamable HTTP transports.

Include `kamak/kamak.h` for everything, or a single header:

| Header | Contents |
|---|---|
| kamak/core.h | Status codes, strings, allocators, arenas, version |
| kamak/json.h | JSON parser, reader and builder |
| kamak/protocol.h | Protocol versions, method names, error codes and shared types |
| kamak/server.h | Server engine: tools, resources, prompts, calls, sessions |
| kamak/client.h | Client engine and the client transport interface |
| kamak/stdio.h | stdio transports for servers and clients |
| kamak/http.h | Streamable HTTP endpoint and built-in HTTP server |
| kamak/http_client.h | Streamable HTTP client transport (libcurl) |
| kamak/auth.h | Authorization for servers (protected resource) |
| kamak/oauth.h | OAuth 2.1 client and the loopback redirect helper |
| kamak/export.h | Export, attribute and linkage macros |
| kamak/config.h | Version and build configuration |

The copy at <https://aoreshkov.github.io/libkamak/> documents the development
version on `main`; the branch and commit appear next to the project name.
Nothing has been released yet, and the API may change until 1.0.

The conventions every header follows are listed in kamak/core.h. The
[user guide](https://github.com/aoreshkov/libkamak/blob/main/docs/guide/README.md)
explains each feature with examples.
