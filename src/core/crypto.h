/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Crypto facade (internal): AEAD, hashing and secret hygiene. The backend is
 * vendored Monocypher (src/core/crypto_monocypher.c); nothing outside that file
 * sees Monocypher types or names. Freestanding-clean.
 */
#ifndef MCP_CRYPTO_H
#define MCP_CRYPTO_H

#include "internal.h"

#define MCP__AEAD_KEY_BYTES 32
#define MCP__AEAD_NONCE_BYTES 24
#define MCP__AEAD_TAG_BYTES 16

/* XChaCha20-Poly1305. cipher and plain may alias exactly. */
MCP__HIDDEN void mcp__aead_seal(uint8_t *cipher, uint8_t tag[MCP__AEAD_TAG_BYTES],
                                const uint8_t key[MCP__AEAD_KEY_BYTES],
                                const uint8_t nonce[MCP__AEAD_NONCE_BYTES], const uint8_t *ad,
                                size_t ad_len, const uint8_t *plain, size_t len);

/* Returns false if authentication fails; plain is then left as it was (nothing
 * is decrypted). cipher and plain may alias exactly. */
MCP__HIDDEN bool mcp__aead_open(uint8_t *plain, const uint8_t tag[MCP__AEAD_TAG_BYTES],
                                const uint8_t key[MCP__AEAD_KEY_BYTES],
                                const uint8_t nonce[MCP__AEAD_NONCE_BYTES], const uint8_t *ad,
                                size_t ad_len, const uint8_t *cipher, size_t len);

/* Incremental BLAKE2b (RFC 7693), unkeyed. hash_size is 1..64. */
typedef struct mcp__blake2b {
    uint64_t opaque_[32];
} mcp__blake2b;

MCP__HIDDEN void mcp__blake2b_init(mcp__blake2b *ctx, size_t hash_size);
MCP__HIDDEN void mcp__blake2b_update(mcp__blake2b *ctx, const void *data, size_t len);
/* Writes hash_size bytes and wipes the context. */
MCP__HIDDEN void mcp__blake2b_final(mcp__blake2b *ctx, uint8_t *hash);

#define MCP__SHA256_BYTES 32

/* SHA-256 (FIPS 180-4) of data. */
MCP__HIDDEN void mcp__sha256(const void *data, size_t len, uint8_t out[MCP__SHA256_BYTES]);

/* Overwrites a secret in a way the compiler may not elide. */
MCP__HIDDEN void mcp__wipe(void *secret, size_t len);

/* Constant-time equality for equal-length buffers. */
MCP__HIDDEN bool mcp__ct_equal(const void *a, const void *b, size_t len);

#endif /* MCP_CRYPTO_H */
