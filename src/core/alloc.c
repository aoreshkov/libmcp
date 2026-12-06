/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

void mcp_free(const mcp_allocator *alloc, void *ptr)
{
    mcp__free(alloc, ptr);
}
