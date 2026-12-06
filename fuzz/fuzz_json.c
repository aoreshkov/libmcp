/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Invariants for any input accepted by mcp_json_parse:
 *   - serialising succeeds and contains no raw newline (stdio framing),
 *   - the output re-parses to an equal value, and serialises identically,
 *   - a builder deep copy serialises identically.
 */
#include <stdlib.h>
#include <string.h>

#include "mcp/mcp.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    mcp_json_limits lim = MCP_JSON_LIMITS_INIT;
    lim.max_input_bytes = 1 << 20;
    mcp_json_doc *doc = NULL;
    mcp_json_error err;
    if (mcp_json_parse((const char *)data, size, &lim, NULL, &doc, &err) != MCP_OK) {
        CHECK(doc == NULL);
        return 0;
    }
    char *out = NULL;
    size_t out_len = 0;
    CHECK(mcp_json_write(mcp_json_doc_root(doc), NULL, &out, &out_len) == MCP_OK);
    CHECK(memchr(out, '\n', out_len) == NULL);

    mcp_json_doc *again = NULL;
    lim.max_input_bytes = out_len; /* compact output is never larger than needed */
    CHECK(mcp_json_parse(out, out_len, &lim, NULL, &again, NULL) == MCP_OK);
    CHECK(mcp_json_equal(mcp_json_doc_root(doc), mcp_json_doc_root(again)));

    char *out2 = NULL;
    size_t out2_len = 0;
    CHECK(mcp_json_write(mcp_json_doc_root(again), NULL, &out2, &out2_len) == MCP_OK);
    CHECK(out_len == out2_len && memcmp(out, out2, out_len) == 0);

    mcp_json_builder *b = NULL;
    CHECK(mcp_json_builder_create(NULL, &b) == MCP_OK);
    mcp_json_mut *copy = mcp_json_mut_copy(b, mcp_json_doc_root(doc));
    char *out3 = NULL;
    size_t out3_len = 0;
    CHECK(mcp_json_mut_write(b, copy, NULL, &out3, &out3_len) == MCP_OK);
    CHECK(out_len == out3_len && memcmp(out, out3, out_len) == 0);

    mcp_free(NULL, out3);
    mcp_json_builder_free(b);
    mcp_free(NULL, out2);
    mcp_json_doc_free(again);
    mcp_free(NULL, out);
    mcp_json_doc_free(doc);
    return 0;
}
