# libkamak user guide

This guide explains how to build MCP servers and clients with libkamak, one
feature at a time. The [API reference](https://aoreshkov.github.io/libkamak/)
(built with Doxygen from the headers of `main`) lists every function and
option. The
[examples](../../examples) are complete programs.

The guide follows the protocol revision **2026-07-28**, where every request
stands on its own. libkamak also serves and talks to peers of the earlier,
session-based revisions (2025-03-26 to 2025-11-25) with the same code; the
chapters point out where the two differ.

## Chapters

1. [Getting started](getting-started.md): build and link libkamak, a first
   server and a first client, and the conventions every header follows.
2. [Servers](server.md): tools, resources, resource templates, prompts and
   completions; results and errors; progress, cancellation and deferred
   handlers; changing what a server offers while it runs.
3. [Input requests](input-requests.md): a server that asks the user
   (elicitation) or the client (sampling, roots) for input in the middle of a
   request, and a client that answers.
4. [Clients](client.md): requests and their results, waiting and polling,
   pagination, progress, cancellation and timeouts, the result cache, and the
   protocol-version probe.
5. [Transports](transports.md): stdio and Streamable HTTP on both sides, the
   in-memory transport, embedding the HTTP adapter in another server,
   external event loops, sessions of earlier revisions, and writing a
   transport of your own.
6. [Subscriptions](subscriptions.md): list changes and resource updates,
   from the server that announces them to the client that listens.
7. [Tasks](tasks.md): the Tasks extension, for tool calls that run longer
   than a request should.
8. [Authorization](authorization.md): protecting an HTTP server with OAuth
   bearer tokens, and authorizing a client in the browser.
9. [JSON](json.md): reading requests and results, and building values.
10. [Operating libkamak](operations.md): threads, memory and limits, scaling
    out, observability, deprecated protocol features, and versioning.

Running an HTTP server in production has its own document:
[Deploying a libkamak HTTP server](../DEPLOYMENT.md).

## The code in this guide

Every C block in these chapters is compiled by the test build with the
project's warnings (see `cmake/KamakGuideSnippets.cmake`), so it matches the
API of this version. The blocks of one chapter form one C file in which
`kamak/kamak.h` and the standard headers are already included; error handling is
complete but kept short.
