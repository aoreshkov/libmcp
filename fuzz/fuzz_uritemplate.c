/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Input: "<template>\n<uri>". Compiles the template; if it compiles, matches
 * the URI. Invariants: matching terminates (bounded backtracking), every
 * defined value is a slice of the URI, and percent-decoding never grows.
 */
#include <stdlib.h>
#include <string.h>

#include "uritemplate.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    const char *text = (const char *)data;
    const char *nl = memchr(text, '\n', size);
    if (nl == NULL) {
        return 0;
    }
    mcp_str tmpl = {text, (size_t)(nl - text)};
    mcp_str uri = {nl + 1, size - tmpl.len - 1};
    mcp__uritemplate *t = NULL;
    if (mcp__uritemplate_compile(NULL, tmpl, &t) != MCP_OK) {
        CHECK(t == NULL);
        return 0;
    }
    mcp__uri_var vars[MCP__URITEMPLATE_MAX_VARS];
    if (mcp__uritemplate_match(t, uri, vars)) {
        for (size_t i = 0; i < mcp__uritemplate_var_count(t); i++) {
            if (!vars[i].defined) {
                continue;
            }
            CHECK(vars[i].value.ptr >= uri.ptr);
            CHECK(vars[i].value.ptr + vars[i].value.len <= uri.ptr + uri.len);
            char *out = malloc(vars[i].value.len + 1);
            CHECK(out != NULL);
            size_t n = 0;
            if (mcp__pct_decode(vars[i].value, out, &n) == MCP_OK) {
                CHECK(n <= vars[i].value.len);
            }
            free(out);
        }
    }
    mcp__uritemplate_free(t);
    return 0;
}
