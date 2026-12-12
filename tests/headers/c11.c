/* SPDX-License-Identifier: Apache-2.0 */
/* Public headers must compile as strict C11 with every warning enabled. */
#include "kamak/kamak.h"

int kamak_header_check_c11(void);
int kamak_header_check_c11(void)
{
    kamak_str s = KAMAK_STR("x");
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    return (int)s.len + (int)lim.max_depth;
}
