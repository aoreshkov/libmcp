/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Renames every Monocypher symbol to mcp__crypto_*, so a static libmcp never
 * clashes with an application's own copy of Monocypher. Generated from
 * third_party/monocypher/monocypher.h by scripts/gen_monocypher_prefix.cmake.
 */
#ifndef MCP_MONOCYPHER_PREFIX_H
#define MCP_MONOCYPHER_PREFIX_H

/* clang-format off */

#define crypto_aead_ctx             mcp__crypto_aead_ctx
#define crypto_aead_init_djb        mcp__crypto_aead_init_djb
#define crypto_aead_init_ietf       mcp__crypto_aead_init_ietf
#define crypto_aead_init_x          mcp__crypto_aead_init_x
#define crypto_aead_lock            mcp__crypto_aead_lock
#define crypto_aead_read            mcp__crypto_aead_read
#define crypto_aead_unlock          mcp__crypto_aead_unlock
#define crypto_aead_write           mcp__crypto_aead_write
#define crypto_argon2               mcp__crypto_argon2
#define crypto_argon2_config        mcp__crypto_argon2_config
#define crypto_argon2_extras        mcp__crypto_argon2_extras
#define crypto_argon2_inputs        mcp__crypto_argon2_inputs
#define crypto_argon2_no_extras     mcp__crypto_argon2_no_extras
#define crypto_blake2b              mcp__crypto_blake2b
#define crypto_blake2b_ctx          mcp__crypto_blake2b_ctx
#define crypto_blake2b_final        mcp__crypto_blake2b_final
#define crypto_blake2b_init         mcp__crypto_blake2b_init
#define crypto_blake2b_keyed        mcp__crypto_blake2b_keyed
#define crypto_blake2b_keyed_init   mcp__crypto_blake2b_keyed_init
#define crypto_blake2b_update       mcp__crypto_blake2b_update
#define crypto_chacha20_djb         mcp__crypto_chacha20_djb
#define crypto_chacha20_h           mcp__crypto_chacha20_h
#define crypto_chacha20_ietf        mcp__crypto_chacha20_ietf
#define crypto_chacha20_x           mcp__crypto_chacha20_x
#define crypto_eddsa_check          mcp__crypto_eddsa_check
#define crypto_eddsa_check_equation mcp__crypto_eddsa_check_equation
#define crypto_eddsa_key_pair       mcp__crypto_eddsa_key_pair
#define crypto_eddsa_mul_add        mcp__crypto_eddsa_mul_add
#define crypto_eddsa_reduce         mcp__crypto_eddsa_reduce
#define crypto_eddsa_scalarbase     mcp__crypto_eddsa_scalarbase
#define crypto_eddsa_sign           mcp__crypto_eddsa_sign
#define crypto_eddsa_to_x25519      mcp__crypto_eddsa_to_x25519
#define crypto_eddsa_trim_scalar    mcp__crypto_eddsa_trim_scalar
#define crypto_elligator_key_pair   mcp__crypto_elligator_key_pair
#define crypto_elligator_map        mcp__crypto_elligator_map
#define crypto_elligator_rev        mcp__crypto_elligator_rev
#define crypto_lock                 mcp__crypto_lock
#define crypto_poly1305             mcp__crypto_poly1305
#define crypto_poly1305_ctx         mcp__crypto_poly1305_ctx
#define crypto_poly1305_final       mcp__crypto_poly1305_final
#define crypto_poly1305_init        mcp__crypto_poly1305_init
#define crypto_poly1305_update      mcp__crypto_poly1305_update
#define crypto_verify16             mcp__crypto_verify16
#define crypto_verify32             mcp__crypto_verify32
#define crypto_verify64             mcp__crypto_verify64
#define crypto_wipe                 mcp__crypto_wipe
#define crypto_x25519               mcp__crypto_x25519
#define crypto_x25519_dirty_fast    mcp__crypto_x25519_dirty_fast
#define crypto_x25519_dirty_small   mcp__crypto_x25519_dirty_small
#define crypto_x25519_inverse       mcp__crypto_x25519_inverse
#define crypto_x25519_public_key    mcp__crypto_x25519_public_key
#define crypto_x25519_to_eddsa      mcp__crypto_x25519_to_eddsa

/* clang-format on */

#endif /* MCP_MONOCYPHER_PREFIX_H */
