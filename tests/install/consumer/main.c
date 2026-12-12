/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>

#include "kamak/kamak.h"

int main(void)
{
    const char *s = kamak_status_str(KAMAK_OK);
    if (s == NULL) {
        return 1;
    }
    puts(s);
    return 0;
}
