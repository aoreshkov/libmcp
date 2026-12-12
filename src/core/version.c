/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

const char *kamak_version_string(void)
{
    return KAMAK_VERSION_STRING;
}

uint32_t kamak_version_number(void)
{
    return ((uint32_t)KAMAK_VERSION_MAJOR << 16) | ((uint32_t)KAMAK_VERSION_MINOR << 8) |
           (uint32_t)KAMAK_VERSION_PATCH;
}
