/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>

#include "utest.h"

UTEST_STATE();

int main(int argc, const char *const argv[])
{
    /* Unbuffered, so that the log of a run that crashes names the test. */
    (void)setvbuf(stdout, NULL, _IONBF, 0);
    return utest_main(argc, argv);
}
