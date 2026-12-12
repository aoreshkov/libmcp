/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

kamak_str kamak_str_from_cstr(const char *s)
{
    kamak_str r = {NULL, 0};
    if (s != NULL) {
        r.ptr = s;
        r.len = strlen(s);
    }
    return r;
}

bool kamak_str_eq(kamak_str a, kamak_str b)
{
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0) {
        return true;
    }
    return memcmp(a.ptr, b.ptr, a.len) == 0;
}
