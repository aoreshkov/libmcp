/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "crypto.h"
#include "sort.h"
#include "utest.h"

static void hex_decode(const char *hex, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        for (int k = 0; k < 2; k++) {
            char c = hex[2 * i + (size_t)k];
            v = (v << 4) | (unsigned)(c <= '9' ? c - '0' : c - 'a' + 10);
        }
        out[i] = (uint8_t)v;
    }
}

/* RFC 7693, Appendix A. */
UTEST(crypto, blake2b_rfc7693_abc)
{
    uint8_t expect[64];
    hex_decode("ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d1"
               "7d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923",
               expect, 64);
    uint8_t out[64];
    kamak__blake2b h;
    kamak__blake2b_init(&h, 64);
    kamak__blake2b_update(&h, "a", 1);
    kamak__blake2b_update(&h, "bc", 2); /* incremental == one shot */
    kamak__blake2b_final(&h, out);
    ASSERT_EQ(0, memcmp(out, expect, 64));
}

/* draft-irtf-cfrg-xchacha-03, Appendix A.3.1 (cross-checked with an independent
   HChaCha20 + IETF ChaCha20-Poly1305 computation). */
UTEST(crypto, xchacha20_poly1305_vector_and_tamper)
{
    static const char pt[] = "Ladies and Gentlemen of the class of '99: If I could offer you "
                             "only one tip for the future, sunscreen would be it.";
    const size_t n = sizeof pt - 1;
    uint8_t key[32];
    uint8_t nonce[24];
    for (int i = 0; i < 32; i++) {
        key[i] = (uint8_t)(0x80 + i);
    }
    for (int i = 0; i < 24; i++) {
        nonce[i] = (uint8_t)(0x40 + i);
    }
    uint8_t ad[12];
    hex_decode("50515253c0c1c2c3c4c5c6c7", ad, sizeof ad);
    uint8_t expect_ct[114];
    hex_decode("bd6d179d3e83d43b9576579493c0e939572a1700252bfaccbed2902c21396cbb"
               "731c7f1b0b4aa6440bf3a82f4eda7e39ae64c6708c54c216cb96b72e1213b452"
               "2f8c9ba40db5d945b11b69b982c1bb9e3f3fac2bc369488f76b2383565d3fff9"
               "21f9664c97637da9768812f615c68b13b52e",
               expect_ct, n);
    uint8_t expect_tag[16];
    hex_decode("c0875924c1c7987947deafd8780acf49", expect_tag, 16);

    uint8_t ct[114];
    uint8_t tag[16];
    ASSERT_EQ((size_t)114, n);
    kamak__aead_seal(ct, tag, key, nonce, ad, sizeof ad, (const uint8_t *)pt, n);
    ASSERT_EQ(0, memcmp(ct, expect_ct, n));
    ASSERT_EQ(0, memcmp(tag, expect_tag, 16));

    uint8_t back[114];
    ASSERT_TRUE(kamak__aead_open(back, tag, key, nonce, ad, sizeof ad, ct, n));
    ASSERT_EQ(0, memcmp(back, pt, n));

    ct[7] ^= 1;
    ASSERT_FALSE(kamak__aead_open(back, tag, key, nonce, ad, sizeof ad, ct, n));
    ct[7] ^= 1;
    ad[0] ^= 1;
    ASSERT_FALSE(kamak__aead_open(back, tag, key, nonce, ad, sizeof ad, ct, n));
}

/* FIPS 180-4 examples, both padding cases and a multi-block message. */
UTEST(crypto, sha256_vectors)
{
    static const struct {
        const char *msg;
        const char *hex;
    } v[] = {
        {"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
        {"abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrl"
         "m"
         "nopqrsmnopqrstnopqrstu",
         "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"},
    };
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
        uint8_t want[32], got[32];
        hex_decode(v[i].hex, want, 32);
        kamak__sha256(v[i].msg, strlen(v[i].msg), got);
        ASSERT_EQ(0, memcmp(want, got, 32));
    }
}

UTEST(crypto, ct_equal_and_wipe)
{
    uint8_t a[5] = {1, 2, 3, 4, 5};
    uint8_t b[5] = {1, 2, 3, 4, 5};
    ASSERT_TRUE(kamak__ct_equal(a, b, 5));
    b[4] = 6;
    ASSERT_FALSE(kamak__ct_equal(a, b, 5));
    ASSERT_TRUE(kamak__ct_equal(a, b, 0));
    kamak__wipe(a, sizeof a);
    for (size_t i = 0; i < sizeof a; i++) {
        ASSERT_EQ(0, a[i]);
    }
}

static int int_cmp(const void *a, const void *b, void *ctx)
{
    (void)ctx;
    int x = *(const int *)a;
    int y = *(const int *)b;
    return (x > y) - (x < y);
}

UTEST(sort, heapsort_and_bsearch)
{
    enum { N = 257 };
    int values[N];
    const void *ptrs[N];
    unsigned seed = 12345;
    for (int i = 0; i < N; i++) {
        seed = seed * 1103515245u + 12345u;
        values[i] = (int)(seed >> 16) % 1000;
        ptrs[i] = &values[i];
    }
    kamak__sort_ptrs(ptrs, N, int_cmp, NULL);
    for (int i = 1; i < N; i++) {
        ASSERT_LE(*(const int *)ptrs[i - 1], *(const int *)ptrs[i]);
    }
    for (int i = 0; i < N; i++) {
        size_t at = kamak__bsearch_ptrs(&values[i], ptrs, N, int_cmp, NULL);
        ASSERT_NE(SIZE_MAX, at);
        ASSERT_EQ(values[i], *(const int *)ptrs[at]);
    }
    int missing = 5000;
    ASSERT_EQ(SIZE_MAX, kamak__bsearch_ptrs(&missing, ptrs, N, int_cmp, NULL));
    kamak__sort_ptrs(ptrs, 0, int_cmp, NULL);
    kamak__sort_ptrs(ptrs, 1, int_cmp, NULL);
    ASSERT_EQ(SIZE_MAX, kamak__bsearch_ptrs(&missing, ptrs, 0, int_cmp, NULL));
}
