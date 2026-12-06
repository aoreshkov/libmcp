/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

mcp_str mcp_str_from_cstr(const char *s)
{
    mcp_str r = {NULL, 0};
    if (s != NULL) {
        r.ptr = s;
        r.len = strlen(s);
    }
    return r;
}

bool mcp_str_eq(mcp_str a, mcp_str b)
{
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0) {
        return true;
    }
    return memcmp(a.ptr, b.ptr, a.len) == 0;
}
