/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/*
 * Strict UTF-8 validation per RFC 3629 / Unicode Table 3-7: rejects overlong
 * forms, UTF-16 surrogates (U+D800..U+DFFF), code points above U+10FFFF and
 * truncated sequences. An ASCII fast path handles 8 bytes at a time.
 */
bool kamak_utf8_valid(kamak_str s)
{
    const unsigned char *p = (const unsigned char *)s.ptr;
    size_t n = s.len;
    size_t i = 0;

    if (p == NULL) {
        return n == 0;
    }

    while (i < n) {
        /* ASCII fast path. */
        while (i + 8 <= n) {
            uint64_t w;
            memcpy(&w, p + i, sizeof w);
            if ((w & UINT64_C(0x8080808080808080)) != 0) {
                break;
            }
            i += 8;
        }
        if (i >= n) {
            break;
        }

        unsigned char c = p[i];
        if (c < 0x80) {
            i++;
            continue;
        }

        size_t need;
        unsigned char lo = 0x80;
        unsigned char hi = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
        } else if (c == 0xE0) {
            need = 2;
            lo = 0xA0; /* no overlongs */
        } else if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) {
            need = 2;
        } else if (c == 0xED) {
            need = 2;
            hi = 0x9F; /* no surrogates */
        } else if (c == 0xF0) {
            need = 3;
            lo = 0x90; /* no overlongs */
        } else if (c >= 0xF1 && c <= 0xF3) {
            need = 3;
        } else if (c == 0xF4) {
            need = 3;
            hi = 0x8F; /* <= U+10FFFF */
        } else {
            return false; /* 0x80..0xC1, 0xF5..0xFF */
        }

        if (n - i <= need) {
            return false; /* truncated */
        }
        if (p[i + 1] < lo || p[i + 1] > hi) {
            return false;
        }
        for (size_t k = 2; k <= need; k++) {
            if ((p[i + k] & 0xC0) != 0x80) {
                return false;
            }
        }
        i += need + 1;
    }
    return true;
}
