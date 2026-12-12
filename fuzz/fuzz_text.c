/* SPDX-License-Identifier: Apache-2.0 */
/*
 * UTF-8 validation and base64: decode(encode(x)) == x, and any input that
 * decodes re-encodes to exactly itself (canonical decoding).
 */
#include <stdlib.h>
#include <string.h>

#include "base64.h"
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
    kamak_str s = {(const char *)data, size};
    (void)kamak_utf8_valid(s);

    for (int v = 0; v < 2; v++) {
        kamak__b64_variant var = v == 0 ? KAMAK__B64_STD : KAMAK__B64_URL_NOPAD;

        size_t enc_len = kamak__base64_encoded_len(size, var);
        char *enc = malloc(enc_len + 1);
        uint8_t *dec = malloc(size + 1);
        CHECK(enc != NULL && dec != NULL);
        size_t n = 0;
        size_t m = 0;
        CHECK(kamak__base64_encode(data, size, var, enc, enc_len + 1, &n) == KAMAK_OK);
        CHECK(n == enc_len);
        CHECK(kamak__base64_decode(enc, n, var, dec, size, &m) == KAMAK_OK);
        CHECK(m == size && (size == 0 || memcmp(dec, data, size) == 0));
        free(enc);
        free(dec);

        size_t max = kamak__base64_decoded_max(size);
        uint8_t *raw = malloc(max + 1);
        CHECK(raw != NULL);
        if (kamak__base64_decode((const char *)data, size, var, raw, max, &m) == KAMAK_OK) {
            char *re = malloc(size + 1);
            CHECK(re != NULL);
            CHECK(kamak__base64_encode(raw, m, var, re, size + 1, &n) == KAMAK_OK);
            CHECK(n == size && memcmp(re, data, size) == 0);
            free(re);
        }
        free(raw);
    }
    return 0;
}
