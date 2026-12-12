// SPDX-License-Identifier: Apache-2.0
// Public headers must be consumable from C++11 on, with every *_INIT macro
// expanding to the same values as in C. Built once per standard (see
// tests/CMakeLists.txt) and run as a test; nothing is linked from libkamak.
// <stdio.h>, not <cstdio>: the MSVC C++ library refuses a clang-cl older than
// the one it was built for, and the C runtime headers carry no such check.
#include <stdio.h>

#include "kamak/kamak.h"

static int failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

// The struct_size is the type's size; the rest is checked by the caller.
#define CHECK_SIZE(T, init)                                                                        \
    do {                                                                                           \
        T v_ = init;                                                                               \
        CHECK(v_.struct_size == sizeof(T));                                                        \
    } while (0)

// A namespace-scope object initialized by a macro.
static const kamak_tool_def g_tool = KAMAK_TOOL_DEF_INIT;

int main()
{
    kamak_str s = KAMAK_STR("x");
    CHECK(s.len == 1);
    kamak_str si = KAMAK_STR_INIT("xy");
    CHECK(si.len == 2);
    CHECK(g_tool.struct_size == sizeof(kamak_tool_def) && g_tool.fn == nullptr);

    CHECK_SIZE(kamak_auth_resource_options, KAMAK_AUTH_RESOURCE_OPTIONS_INIT);
    CHECK_SIZE(kamak_client_transport, KAMAK_CLIENT_TRANSPORT_INIT);
    CHECK_SIZE(kamak_client_options, KAMAK_CLIENT_OPTIONS_INIT);
    CHECK_SIZE(kamak_client_request_options, KAMAK_CLIENT_REQUEST_OPTIONS_INIT);
    CHECK_SIZE(kamak_http_options, KAMAK_HTTP_OPTIONS_INIT);
    CHECK_SIZE(kamak_http_request, KAMAK_HTTP_REQUEST_INIT);
    CHECK_SIZE(kamak_http_server_options, KAMAK_HTTP_SERVER_OPTIONS_INIT);
    CHECK_SIZE(kamak_http_client_options, KAMAK_HTTP_CLIENT_OPTIONS_INIT);
    CHECK_SIZE(kamak_json_limits, KAMAK_JSON_LIMITS_INIT);
    CHECK_SIZE(kamak_oauth_client_options, KAMAK_OAUTH_CLIENT_OPTIONS_INIT);
    CHECK_SIZE(kamak_oauth_loopback_options, KAMAK_OAUTH_LOOPBACK_OPTIONS_INIT);
    CHECK_SIZE(kamak_server_options, KAMAK_SERVER_OPTIONS_INIT);
    CHECK_SIZE(kamak_tool_def, KAMAK_TOOL_DEF_INIT);
    CHECK_SIZE(kamak_resource_def, KAMAK_RESOURCE_DEF_INIT);
    CHECK_SIZE(kamak_resource_template_def, KAMAK_RESOURCE_TEMPLATE_DEF_INIT);
    CHECK_SIZE(kamak_prompt_def, KAMAK_PROMPT_DEF_INIT);
    CHECK_SIZE(kamak_inbound, KAMAK_INBOUND_INIT);
    CHECK_SIZE(kamak_stdio_options, KAMAK_STDIO_OPTIONS_INIT);
    CHECK_SIZE(kamak_stdio_client_options, KAMAK_STDIO_CLIENT_OPTIONS_INIT);

    // Members the macros set besides struct_size, and a sample left zero.
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    CHECK(r.size == -1 && r.uri.ptr == nullptr && r.fn == nullptr);
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    CHECK(so.read_fd == -1 && so.write_fd == -1 && so.argv == nullptr);
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    CHECK(lim.max_depth == 64 && lim.max_input_bytes == 4u * 1024 * 1024 &&
          lim.max_string_bytes == 1024u * 1024 && lim.max_container_items == 100000 &&
          !lim.allow_duplicate_keys);
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    CHECK(o.limits == nullptr && o.page_size == 100 && o.state_ttl_ms == 600000u &&
          o.max_input_rounds == 8 && o.max_input_requests == 16 &&
          o.max_state_bytes == 16u * 1024 && o.subscribe_check == nullptr);
    kamak_client_options co = KAMAK_CLIENT_OPTIONS_INIT;
    CHECK(co.limits == nullptr && co.allocator == nullptr);
    kamak_http_server_options ho = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    CHECK(ho.http == nullptr && ho.port == 0);

    // Assignment after declaration, as option code often does.
    kamak_client_transport tr;
    tr = KAMAK_CLIENT_TRANSPORT_INIT;
    CHECK(tr.struct_size == sizeof tr && tr.send == nullptr);

    if (failures == 0) {
        printf("C++ %ld: all initializers match\n", static_cast<long>(__cplusplus));
    }
    return failures == 0 ? 0 : 1;
}
