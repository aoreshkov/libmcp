/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

void kamak_free(const kamak_allocator *alloc, void *ptr)
{
    kamak__free(alloc, ptr);
}
