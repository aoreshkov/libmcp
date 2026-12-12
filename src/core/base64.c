/* SPDX-License-Identifier: Apache-2.0 */
#include "base64.h"

static const char b64_std[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char b64_url[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

size_t kamak__base64_encoded_len(size_t n, kamak__b64_variant v)
{
    size_t groups = n / 3;
    size_t rem = n % 3;
    size_t len;
    if (kamak__mul_overflow(groups, 4, &len)) {
        return SIZE_MAX;
    }
    size_t tail = 0;
    if (rem != 0) {
        tail = (v == KAMAK__B64_STD) ? 4 : rem + 1;
    }
    if (kamak__add_overflow(len, tail, &len)) {
        return SIZE_MAX;
    }
    return len;
}

size_t kamak__base64_decoded_max(size_t n)
{
    return (n / 4) * 3 + ((n % 4) * 3) / 4;
}

kamak_status kamak__base64_encode(const void *in, size_t n, kamak__b64_variant v, char *out,
                                  size_t out_cap, size_t *out_len)
{
    if ((in == NULL && n != 0) || out == NULL || out_len == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    size_t len = kamak__base64_encoded_len(n, v);
    if (len == SIZE_MAX) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    if (out_cap <= len) {
        return KAMAK_ERR_BUFFER_TOO_SMALL;
    }
    const char *alpha = (v == KAMAK__B64_STD) ? b64_std : b64_url;
    const unsigned char *p = in;
    size_t o = 0;
    size_t i = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t w = ((uint32_t)p[i] << 16) | ((uint32_t)p[i + 1] << 8) | p[i + 2];
        out[o++] = alpha[(w >> 18) & 63];
        out[o++] = alpha[(w >> 12) & 63];
        out[o++] = alpha[(w >> 6) & 63];
        out[o++] = alpha[w & 63];
    }
    size_t rem = n - i;
    if (rem != 0) {
        uint32_t w = (uint32_t)p[i] << 16;
        if (rem == 2) {
            w |= (uint32_t)p[i + 1] << 8;
        }
        out[o++] = alpha[(w >> 18) & 63];
        out[o++] = alpha[(w >> 12) & 63];
        if (rem == 2) {
            out[o++] = alpha[(w >> 6) & 63];
        } else if (v == KAMAK__B64_STD) {
            out[o++] = '=';
        }
        if (v == KAMAK__B64_STD) {
            out[o++] = '=';
        }
    }
    KAMAK__ASSERT(o == len);
    out[o] = '\0';
    *out_len = o;
    return KAMAK_OK;
}

/* Returns the 6-bit value of c, or -1 if c is not in the variant's alphabet. */
static int b64_value(unsigned char c, kamak__b64_variant v)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (v == KAMAK__B64_STD) {
        return c == '+' ? 62 : c == '/' ? 63 : -1;
    }
    return c == '-' ? 62 : c == '_' ? 63 : -1;
}

kamak_status kamak__base64_decode(const char *in, size_t n, kamak__b64_variant v, void *out,
                                  size_t out_cap, size_t *out_len)
{
    if ((in == NULL && n != 0) || out_len == NULL || (out == NULL && out_cap != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    const unsigned char *s = (const unsigned char *)in;
    size_t data_chars = n;

    if (v == KAMAK__B64_STD) {
        if (n % 4 != 0) {
            return KAMAK_ERR_PARSE;
        }
        if (n >= 1 && s[n - 1] == '=') {
            data_chars--;
            if (n >= 2 && s[n - 2] == '=') {
                data_chars--;
            }
        }
    } else if (n % 4 == 1) {
        return KAMAK_ERR_PARSE;
    }

    size_t rem = data_chars % 4;
    if (rem == 1) {
        return KAMAK_ERR_PARSE;
    }
    size_t decoded = (data_chars / 4) * 3 + (rem == 0 ? 0 : rem - 1);
    if (decoded > out_cap) {
        return KAMAK_ERR_BUFFER_TOO_SMALL;
    }

    if (decoded == 0) { /* data_chars == 0: nothing to validate or write */
        *out_len = 0;
        return KAMAK_OK;
    }
    unsigned char *o = out;
    size_t oi = 0;
    uint32_t acc = 0;
    for (size_t i = 0; i < data_chars; i++) {
        int val = b64_value(s[i], v);
        if (val < 0) {
            return KAMAK_ERR_PARSE; /* includes '=' before the end and whitespace */
        }
        acc = (acc << 6) | (uint32_t)val;
        if ((i & 3) == 3) {
            o[oi++] = (unsigned char)(acc >> 16);
            o[oi++] = (unsigned char)(acc >> 8);
            o[oi++] = (unsigned char)acc;
            acc = 0;
        }
    }
    if (rem == 2) {
        if ((acc & 0x0F) != 0) {
            return KAMAK_ERR_PARSE; /* non-canonical trailing bits */
        }
        o[oi++] = (unsigned char)(acc >> 4);
    } else if (rem == 3) {
        if ((acc & 0x03) != 0) {
            return KAMAK_ERR_PARSE;
        }
        o[oi++] = (unsigned char)(acc >> 10);
        o[oi++] = (unsigned char)(acc >> 2);
    }
    KAMAK__ASSERT(oi == decoded);
    *out_len = oi;
    return KAMAK_OK;
}
