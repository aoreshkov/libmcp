/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Strict RFC 4648 base64 (internal). Decoding is canonical: it rejects
 * characters outside the alphabet, whitespace, misplaced or missing padding,
 * and non-zero trailing bits, so each byte string has exactly one encoding.
 */
#ifndef KAMAK_BASE64_H
#define KAMAK_BASE64_H

#include "internal.h"

typedef enum kamak__b64_variant {
    KAMAK__B64_STD,      /* "+/" alphabet, '=' padding required (section 4) */
    KAMAK__B64_URL_NOPAD /* "-_" alphabet, no padding (section 5, as used by JOSE/PKCE) */
} kamak__b64_variant;

/* Exact encoded length, or SIZE_MAX on overflow. */
KAMAK__HIDDEN size_t kamak__base64_encoded_len(size_t n, kamak__b64_variant v);
/* Upper bound on the decoded length of n input characters. */
KAMAK__HIDDEN size_t kamak__base64_decoded_max(size_t n);

/* Writes the encoding plus a trailing NUL; out_cap must cover both. */
KAMAK__HIDDEN kamak_status kamak__base64_encode(const void *in, size_t n, kamak__b64_variant v,
                                                char *out, size_t out_cap, size_t *out_len);
KAMAK__HIDDEN kamak_status kamak__base64_decode(const char *in, size_t n, kamak__b64_variant v,
                                                void *out, size_t out_cap, size_t *out_len);

#endif /* KAMAK_BASE64_H */
