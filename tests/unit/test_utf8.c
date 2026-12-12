/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "kamak/kamak.h"
#include "utest.h"

static bool valid(const char *s, size_t n)
{
    kamak_str v = {s, n};
    return kamak_utf8_valid(v);
}

#define VALID(lit) valid(lit, sizeof(lit) - 1)

UTEST(utf8, accepts_well_formed)
{
    ASSERT_TRUE(valid(NULL, 0));
    ASSERT_TRUE(VALID(""));
    ASSERT_TRUE(VALID("plain ascii, long enough for the fast path"));
    ASSERT_TRUE(VALID("\x7F"));
    ASSERT_TRUE(VALID("\xC2\x80"));         /* U+0080 */
    ASSERT_TRUE(VALID("\xDF\xBF"));         /* U+07FF */
    ASSERT_TRUE(VALID("\xE0\xA0\x80"));     /* U+0800 */
    ASSERT_TRUE(VALID("\xED\x9F\xBF"));     /* U+D7FF */
    ASSERT_TRUE(VALID("\xEE\x80\x80"));     /* U+E000 */
    ASSERT_TRUE(VALID("\xEF\xBF\xBF"));     /* U+FFFF */
    ASSERT_TRUE(VALID("\xF0\x90\x80\x80")); /* U+10000 */
    ASSERT_TRUE(VALID("\xF4\x8F\xBF\xBF")); /* U+10FFFF */
    ASSERT_TRUE(VALID("caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80"));
    ASSERT_TRUE(VALID("a\0b")); /* NUL is valid UTF-8 */
}

UTEST(utf8, rejects_malformed)
{
    ASSERT_FALSE(valid(NULL, 1));
    ASSERT_FALSE(VALID("\x80"));             /* lone continuation */
    ASSERT_FALSE(VALID("\xC0\x80"));         /* overlong NUL */
    ASSERT_FALSE(VALID("\xC1\xBF"));         /* overlong */
    ASSERT_FALSE(VALID("\xE0\x80\x80"));     /* overlong */
    ASSERT_FALSE(VALID("\xE0\x9F\xBF"));     /* overlong */
    ASSERT_FALSE(VALID("\xF0\x80\x80\x80")); /* overlong */
    ASSERT_FALSE(VALID("\xF0\x8F\xBF\xBF")); /* overlong */
    ASSERT_FALSE(VALID("\xED\xA0\x80"));     /* U+D800 surrogate */
    ASSERT_FALSE(VALID("\xED\xBF\xBF"));     /* U+DFFF surrogate */
    ASSERT_FALSE(VALID("\xF4\x90\x80\x80")); /* > U+10FFFF */
    ASSERT_FALSE(VALID("\xF5\x80\x80\x80"));
    ASSERT_FALSE(VALID("\xFF"));
    ASSERT_FALSE(VALID("\xC2"));                 /* truncated */
    ASSERT_FALSE(VALID("\xE2\x82"));             /* truncated */
    ASSERT_FALSE(VALID("\xF0\x9F\x98"));         /* truncated */
    ASSERT_FALSE(VALID("\xE2\x28\xA1"));         /* bad continuation */
    ASSERT_FALSE(VALID("0123456789abcdef\xC3")); /* error after the fast path */
}
