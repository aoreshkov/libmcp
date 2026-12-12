/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "base64.h"
#include "utest.h"

static const struct {
    const char *raw;
    const char *std;
    const char *url;
} rfc4648[] = {
    {"", "", ""},
    {"f", "Zg==", "Zg"},
    {"fo", "Zm8=", "Zm8"},
    {"foo", "Zm9v", "Zm9v"},
    {"foob", "Zm9vYg==", "Zm9vYg"},
    {"fooba", "Zm9vYmE=", "Zm9vYmE"},
    {"foobar", "Zm9vYmFy", "Zm9vYmFy"},
};

UTEST(base64, rfc4648_vectors)
{
    char enc[32];
    unsigned char dec[32];
    size_t n;
    for (size_t i = 0; i < sizeof rfc4648 / sizeof rfc4648[0]; i++) {
        size_t rl = strlen(rfc4648[i].raw);
        ASSERT_EQ(KAMAK_OK,
                  kamak__base64_encode(rfc4648[i].raw, rl, KAMAK__B64_STD, enc, sizeof enc, &n));
        ASSERT_STREQ(rfc4648[i].std, enc);
        ASSERT_EQ(strlen(rfc4648[i].std), kamak__base64_encoded_len(rl, KAMAK__B64_STD));
        ASSERT_EQ(KAMAK_OK, kamak__base64_encode(rfc4648[i].raw, rl, KAMAK__B64_URL_NOPAD, enc,
                                                 sizeof enc, &n));
        ASSERT_STREQ(rfc4648[i].url, enc);

        ASSERT_EQ(KAMAK_OK, kamak__base64_decode(rfc4648[i].std, strlen(rfc4648[i].std),
                                                 KAMAK__B64_STD, dec, sizeof dec, &n));
        ASSERT_EQ(rl, n);
        ASSERT_EQ(0, memcmp(dec, rfc4648[i].raw, rl));
        ASSERT_EQ(KAMAK_OK, kamak__base64_decode(rfc4648[i].url, strlen(rfc4648[i].url),
                                                 KAMAK__B64_URL_NOPAD, dec, sizeof dec, &n));
        ASSERT_EQ(rl, n);
        ASSERT_EQ(0, memcmp(dec, rfc4648[i].raw, rl));
    }
}

static kamak_status dec_std(const char *s)
{
    unsigned char out[64];
    size_t n;
    return kamak__base64_decode(s, strlen(s), KAMAK__B64_STD, out, sizeof out, &n);
}

static kamak_status dec_url(const char *s)
{
    unsigned char out[64];
    size_t n;
    return kamak__base64_decode(s, strlen(s), KAMAK__B64_URL_NOPAD, out, sizeof out, &n);
}

UTEST(base64, strict_decoding)
{
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_std("Zg="));  /* bad length */
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_std("Zg"));   /* padding required */
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_std("Zh==")); /* non-zero trailing bits */
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_std("Zm9=")); /* non-zero trailing bits */
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_std("Zm=v")); /* padding in the middle */
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_std("Z==="));
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_std("===="));
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_std("Zm9v\n"));
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_std("Zm 9"));
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_std("-_-_")); /* URL alphabet in STD */
    ASSERT_EQ(KAMAK_OK, dec_std("+/+/"));
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_url("+/+/")); /* STD alphabet in URL */
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_url("Zg==")); /* no padding allowed */
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_url("Z"));    /* impossible length */
    ASSERT_EQ(KAMAK_ERR_PARSE, dec_url("Zh"));
    ASSERT_EQ(KAMAK_OK, dec_url("-_-_"));
}

UTEST(base64, buffer_limits_and_args)
{
    char enc[4];
    unsigned char dec[2];
    size_t n;
    ASSERT_EQ(KAMAK_ERR_BUFFER_TOO_SMALL,
              kamak__base64_encode("foo", 3, KAMAK__B64_STD, enc, 4, &n));
    ASSERT_EQ(KAMAK_ERR_BUFFER_TOO_SMALL,
              kamak__base64_decode("Zm9v", 4, KAMAK__B64_STD, dec, sizeof dec, &n));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak__base64_encode(NULL, 1, KAMAK__B64_STD, enc, 4, &n));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak__base64_decode(NULL, 1, KAMAK__B64_STD, dec, 2, &n));
    ASSERT_EQ(KAMAK_OK, kamak__base64_decode("", 0, KAMAK__B64_STD, NULL, 0, &n));
    ASSERT_EQ((size_t)0, n);
    ASSERT_EQ(SIZE_MAX, kamak__base64_encoded_len(SIZE_MAX, KAMAK__B64_STD));
}

UTEST(base64, roundtrip_all_bytes)
{
    unsigned char raw[300];
    for (size_t i = 0; i < sizeof raw; i++) {
        raw[i] = (unsigned char)(i * 131u + 7u);
    }
    char enc[512];
    unsigned char dec[400];
    for (size_t len = 0; len <= sizeof raw; len += 7) {
        for (int v = 0; v < 2; v++) {
            kamak__b64_variant var = v == 0 ? KAMAK__B64_STD : KAMAK__B64_URL_NOPAD;
            size_t el, dl;
            ASSERT_EQ(KAMAK_OK, kamak__base64_encode(raw, len, var, enc, sizeof enc, &el));
            ASSERT_LE(kamak__base64_decoded_max(el), sizeof dec);
            ASSERT_EQ(KAMAK_OK, kamak__base64_decode(enc, el, var, dec, sizeof dec, &dl));
            ASSERT_EQ(len, dl);
            ASSERT_EQ(0, memcmp(raw, dec, len));
        }
    }
}
