/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Crypto backend: vendored Monocypher compiled into this translation unit, with
 * every symbol renamed to kamak__crypto_* (see monocypher_prefix.h).
 */
#include "crypto.h"

#include "monocypher_prefix.h"

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wpedantic"
#  pragma GCC diagnostic ignored "-Wconversion"
#  pragma GCC diagnostic ignored "-Wsign-conversion"
#  pragma GCC diagnostic ignored "-Wcast-qual"
#  pragma GCC diagnostic ignored "-Wcast-align"
#  pragma GCC diagnostic ignored "-Wmissing-prototypes"
#  pragma GCC diagnostic ignored "-Wmissing-declarations"
#  pragma GCC diagnostic ignored "-Wstrict-prototypes"
#  pragma GCC diagnostic ignored "-Wshadow"
#  pragma GCC diagnostic ignored "-Wundef"
#  pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#  pragma GCC diagnostic ignored "-Wdouble-promotion"
#  if defined(__clang__)
#    pragma GCC diagnostic ignored "-Wunknown-warning-option"
#    pragma GCC diagnostic ignored "-Wcomma"
#    pragma GCC diagnostic ignored "-Wshorten-64-to-32"
#    pragma GCC diagnostic ignored "-Wunsafe-buffer-usage"
#  endif
#elif defined(_MSC_VER)
#  pragma warning(push, 0)
#endif

#include "monocypher.c" /* NOLINT(bugprone-suspicious-include): single-TU vendoring */

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#  pragma warning(pop)
#endif

_Static_assert(sizeof(crypto_blake2b_ctx) <= sizeof(kamak__blake2b), "kamak__blake2b too small");
_Static_assert(_Alignof(crypto_blake2b_ctx) <= _Alignof(kamak__blake2b),
               "kamak__blake2b misaligned");

/* kamak__blake2b is opaque, suitably sized and aligned storage for the context. */
static crypto_blake2b_ctx *b2(kamak__blake2b *ctx)
{
    return (crypto_blake2b_ctx *)(void *)ctx; // NOLINT(bugprone-casting-through-void)
}

void kamak__aead_seal(uint8_t *cipher, uint8_t tag[KAMAK__AEAD_TAG_BYTES],
                      const uint8_t key[KAMAK__AEAD_KEY_BYTES],
                      const uint8_t nonce[KAMAK__AEAD_NONCE_BYTES], const uint8_t *ad,
                      size_t ad_len, const uint8_t *plain, size_t len)
{
    crypto_aead_lock(cipher, tag, key, nonce, ad, ad_len, plain, len);
}

bool kamak__aead_open(uint8_t *plain, const uint8_t tag[KAMAK__AEAD_TAG_BYTES],
                      const uint8_t key[KAMAK__AEAD_KEY_BYTES],
                      const uint8_t nonce[KAMAK__AEAD_NONCE_BYTES], const uint8_t *ad,
                      size_t ad_len, const uint8_t *cipher, size_t len)
{
    /* Monocypher verifies before decrypting and leaves plain untouched on failure. */
    return crypto_aead_unlock(plain, tag, key, nonce, ad, ad_len, cipher, len) == 0;
}

void kamak__blake2b_init(kamak__blake2b *ctx, size_t hash_size)
{
    KAMAK__ASSERT(hash_size >= 1 && hash_size <= 64);
    crypto_blake2b_init(b2(ctx), hash_size);
}

void kamak__blake2b_update(kamak__blake2b *ctx, const void *data, size_t len)
{
    crypto_blake2b_update(b2(ctx), (const uint8_t *)data, len);
}

void kamak__blake2b_final(kamak__blake2b *ctx, uint8_t *hash)
{
    crypto_blake2b_final(b2(ctx), hash);
}

void kamak__wipe(void *secret, size_t len)
{
    crypto_wipe(secret, len);
}

bool kamak__ct_equal(const void *a, const void *b, size_t len)
{
    const volatile uint8_t *x = (const volatile uint8_t *)a;
    const volatile uint8_t *y = (const volatile uint8_t *)b;
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(x[i] ^ y[i]);
    }
    return diff == 0;
}
