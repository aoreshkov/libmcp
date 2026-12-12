/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Renames every Monocypher symbol to kamak__crypto_*, so a static libkamak never
 * clashes with an application's own copy of Monocypher. Generated from
 * third_party/monocypher/monocypher.h by scripts/gen_monocypher_prefix.cmake.
 */
#ifndef KAMAK_MONOCYPHER_PREFIX_H
#define KAMAK_MONOCYPHER_PREFIX_H

/* clang-format off */

#define crypto_aead_ctx             kamak__crypto_aead_ctx
#define crypto_aead_init_djb        kamak__crypto_aead_init_djb
#define crypto_aead_init_ietf       kamak__crypto_aead_init_ietf
#define crypto_aead_init_x          kamak__crypto_aead_init_x
#define crypto_aead_lock            kamak__crypto_aead_lock
#define crypto_aead_read            kamak__crypto_aead_read
#define crypto_aead_unlock          kamak__crypto_aead_unlock
#define crypto_aead_write           kamak__crypto_aead_write
#define crypto_argon2               kamak__crypto_argon2
#define crypto_argon2_config        kamak__crypto_argon2_config
#define crypto_argon2_extras        kamak__crypto_argon2_extras
#define crypto_argon2_inputs        kamak__crypto_argon2_inputs
#define crypto_argon2_no_extras     kamak__crypto_argon2_no_extras
#define crypto_blake2b              kamak__crypto_blake2b
#define crypto_blake2b_ctx          kamak__crypto_blake2b_ctx
#define crypto_blake2b_final        kamak__crypto_blake2b_final
#define crypto_blake2b_init         kamak__crypto_blake2b_init
#define crypto_blake2b_keyed        kamak__crypto_blake2b_keyed
#define crypto_blake2b_keyed_init   kamak__crypto_blake2b_keyed_init
#define crypto_blake2b_update       kamak__crypto_blake2b_update
#define crypto_chacha20_djb         kamak__crypto_chacha20_djb
#define crypto_chacha20_h           kamak__crypto_chacha20_h
#define crypto_chacha20_ietf        kamak__crypto_chacha20_ietf
#define crypto_chacha20_x           kamak__crypto_chacha20_x
#define crypto_eddsa_check          kamak__crypto_eddsa_check
#define crypto_eddsa_check_equation kamak__crypto_eddsa_check_equation
#define crypto_eddsa_key_pair       kamak__crypto_eddsa_key_pair
#define crypto_eddsa_mul_add        kamak__crypto_eddsa_mul_add
#define crypto_eddsa_reduce         kamak__crypto_eddsa_reduce
#define crypto_eddsa_scalarbase     kamak__crypto_eddsa_scalarbase
#define crypto_eddsa_sign           kamak__crypto_eddsa_sign
#define crypto_eddsa_to_x25519      kamak__crypto_eddsa_to_x25519
#define crypto_eddsa_trim_scalar    kamak__crypto_eddsa_trim_scalar
#define crypto_elligator_key_pair   kamak__crypto_elligator_key_pair
#define crypto_elligator_map        kamak__crypto_elligator_map
#define crypto_elligator_rev        kamak__crypto_elligator_rev
#define crypto_lock                 kamak__crypto_lock
#define crypto_poly1305             kamak__crypto_poly1305
#define crypto_poly1305_ctx         kamak__crypto_poly1305_ctx
#define crypto_poly1305_final       kamak__crypto_poly1305_final
#define crypto_poly1305_init        kamak__crypto_poly1305_init
#define crypto_poly1305_update      kamak__crypto_poly1305_update
#define crypto_verify16             kamak__crypto_verify16
#define crypto_verify32             kamak__crypto_verify32
#define crypto_verify64             kamak__crypto_verify64
#define crypto_wipe                 kamak__crypto_wipe
#define crypto_x25519               kamak__crypto_x25519
#define crypto_x25519_dirty_fast    kamak__crypto_x25519_dirty_fast
#define crypto_x25519_dirty_small   kamak__crypto_x25519_dirty_small
#define crypto_x25519_inverse       kamak__crypto_x25519_inverse
#define crypto_x25519_public_key    kamak__crypto_x25519_public_key
#define crypto_x25519_to_eddsa      kamak__crypto_x25519_to_eddsa

/* clang-format on */

#endif /* KAMAK_MONOCYPHER_PREFIX_H */
