/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "buf.h"
#include "test_alloc.h"
#include "utest.h"

UTEST(buf, append_consume_and_terminate)
{
    test_alloc t;
    test_alloc_init(&t, -1);
    kamak__buf b;
    kamak__buf_init(&b, &t.base, 0);
    ASSERT_EQ(KAMAK_OK, kamak__buf_append(&b, "hello ", 6));
    ASSERT_EQ(KAMAK_OK, kamak__buf_append(&b, "world", 5));
    ASSERT_EQ(KAMAK_OK, kamak__buf_append_byte(&b, '\n'));
    ASSERT_EQ((size_t)12, b.len);
    ASSERT_STREQ("hello world\n", b.data);
    kamak__buf_consume(&b, 6);
    ASSERT_STREQ("world\n", b.data);
    for (int i = 0; i < 1000; i++) {
        ASSERT_EQ(KAMAK_OK, kamak__buf_append(&b, "0123456789", 10));
    }
    ASSERT_EQ((size_t)10006, b.len);
    ASSERT_EQ('\0', b.data[b.len]);
    kamak__buf_consume(&b, b.len);
    ASSERT_EQ((size_t)0, b.len);
    kamak__buf_clear(&b);
    kamak__buf_dispose(&b);
    ASSERT_EQ(0L, t.live);
}

UTEST(buf, max_and_oom)
{
    kamak__buf b;
    kamak__buf_init(&b, NULL, 8);
    ASSERT_EQ(KAMAK_OK, kamak__buf_append(&b, "12345678", 8));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak__buf_append(&b, "9", 1));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak__buf_reserve(&b, SIZE_MAX));
    kamak__buf_dispose(&b);

    test_alloc t;
    test_alloc_init(&t, 0);
    kamak__buf_init(&b, &t.base, 0);
    ASSERT_EQ(KAMAK_ERR_NO_MEMORY, kamak__buf_append(&b, "x", 1));
    ASSERT_EQ(KAMAK_OK, kamak__buf_append(&b, "x", 1));
    kamak__buf_dispose(&b);
    ASSERT_EQ(0L, t.live);
}
