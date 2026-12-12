/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Invariants for any input accepted by kamak_json_parse:
 *   - serialising succeeds and contains no raw newline (stdio framing),
 *   - the output re-parses to an equal value, and serialises identically,
 *   - a builder deep copy serialises identically.
 */
#include <stdlib.h>
#include <string.h>

#include "kamak/kamak.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_input_bytes = 1 << 20;
    kamak_json_doc *doc = NULL;
    kamak_json_error err;
    if (kamak_json_parse((const char *)data, size, &lim, NULL, &doc, &err) != KAMAK_OK) {
        CHECK(doc == NULL);
        return 0;
    }
    char *out = NULL;
    size_t out_len = 0;
    CHECK(kamak_json_write(kamak_json_doc_root(doc), NULL, &out, &out_len) == KAMAK_OK);
    CHECK(memchr(out, '\n', out_len) == NULL);

    kamak_json_doc *again = NULL;
    lim.max_input_bytes = out_len; /* compact output is never larger than needed */
    CHECK(kamak_json_parse(out, out_len, &lim, NULL, &again, NULL) == KAMAK_OK);
    CHECK(kamak_json_equal(kamak_json_doc_root(doc), kamak_json_doc_root(again)));

    char *out2 = NULL;
    size_t out2_len = 0;
    CHECK(kamak_json_write(kamak_json_doc_root(again), NULL, &out2, &out2_len) == KAMAK_OK);
    CHECK(out_len == out2_len && memcmp(out, out2, out_len) == 0);

    kamak_json_builder *b = NULL;
    CHECK(kamak_json_builder_create(NULL, &b) == KAMAK_OK);
    kamak_json_mut *copy = kamak_json_mut_copy(b, kamak_json_doc_root(doc));
    char *out3 = NULL;
    size_t out3_len = 0;
    CHECK(kamak_json_mut_write(b, copy, NULL, &out3, &out3_len) == KAMAK_OK);
    CHECK(out_len == out3_len && memcmp(out, out3, out_len) == 0);

    kamak_free(NULL, out3);
    kamak_json_builder_free(b);
    kamak_free(NULL, out2);
    kamak_json_doc_free(again);
    kamak_free(NULL, out);
    kamak_json_doc_free(doc);
    return 0;
}
