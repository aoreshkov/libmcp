/* SPDX-License-Identifier: Apache-2.0 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "kamak/kamak.h"
#include "test_alloc.h"
#include "utest.h"

#if defined(_MSC_VER) && !defined(__clang__)
#  define TEST_MAX_ALIGN _Alignof(double) /* MSVC's C mode has no max_align_t */
#else
#  define TEST_MAX_ALIGN _Alignof(max_align_t)
#endif

UTEST(status, every_code_has_a_name)
{
    for (int s = KAMAK_OK; s <= KAMAK_ERR_UNAUTHORIZED; s++) {
        const char *name = kamak_status_str((kamak_status)s);
        ASSERT_TRUE(name != NULL);
        ASSERT_NE(0, strcmp(name, "unknown status"));
    }
    ASSERT_STREQ("unknown status", kamak_status_str((kamak_status)9999));
}

UTEST(str, from_cstr_and_eq)
{
    kamak_str n = kamak_str_from_cstr(NULL);
    ASSERT_TRUE(n.ptr == NULL);
    ASSERT_EQ((size_t)0, n.len);
    kamak_str e = kamak_str_from_cstr("");
    ASSERT_EQ((size_t)0, e.len);
    ASSERT_TRUE(kamak_str_eq(n, e));
    kamak_str a = kamak_str_from_cstr("abc");
    ASSERT_EQ((size_t)3, a.len);
    ASSERT_TRUE(kamak_str_eq(a, KAMAK_STR("abc")));
    ASSERT_FALSE(kamak_str_eq(a, KAMAK_STR("abd")));
    ASSERT_FALSE(kamak_str_eq(a, KAMAK_STR("ab")));
}

UTEST(version, matches_headers)
{
    ASSERT_STREQ(KAMAK_VERSION_STRING, kamak_version_string());
    uint32_t expected = ((uint32_t)KAMAK_VERSION_MAJOR << 16) |
                        ((uint32_t)KAMAK_VERSION_MINOR << 8) | (uint32_t)KAMAK_VERSION_PATCH;
    ASSERT_EQ(expected, kamak_version_number());
}

UTEST(alloc, default_allocator_and_free_null)
{
    const kamak_allocator *a = kamak_allocator_default();
    ASSERT_TRUE(a != NULL);
    void *p = a->alloc_fn(a->ctx, 16);
    ASSERT_TRUE(p != NULL);
    kamak_free(NULL, p);
    kamak_free(NULL, NULL);
}

UTEST(arena, alignment_strdup_and_reset)
{
    test_alloc t;
    test_alloc_init(&t, -1);
    kamak_arena *a = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_arena_create(&t.base, 256, 0, &a));

    char *c = kamak_arena_alloc(a, 1, 1);
    ASSERT_TRUE(c != NULL);
    uint64_t *q = kamak_arena_alloc(a, sizeof *q, _Alignof(uint64_t));
    ASSERT_TRUE(q != NULL);
    ASSERT_EQ((uintptr_t)0, (uintptr_t)q % _Alignof(uint64_t));
    void *m = kamak_arena_alloc(a, 3, 0);
    ASSERT_EQ((uintptr_t)0, (uintptr_t)m % TEST_MAX_ALIGN);

    kamak_str s = kamak_arena_strdup(a, KAMAK_STR("hello"));
    ASSERT_EQ((size_t)5, s.len);
    ASSERT_STREQ("hello", s.ptr);

    /* Oversized request gets a dedicated block. */
    void *big = kamak_arena_alloc(a, 10000, 0);
    ASSERT_TRUE(big != NULL);
    memset(big, 0xAB, 10000);
    size_t fp = kamak_arena_footprint(a);
    ASSERT_GT(fp, (size_t)10000);

    kamak_arena_reset(a);
    ASSERT_LT(kamak_arena_footprint(a), fp);
    ASSERT_TRUE(kamak_arena_alloc(a, 8, 0) != NULL);

    kamak_arena_destroy(a);
    ASSERT_EQ(0L, t.live);
}

UTEST(arena, rejects_bad_requests)
{
    kamak_arena *a = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_arena_create(NULL, 0, 0, &a));
    ASSERT_TRUE(kamak_arena_alloc(a, 0, 0) == NULL);
    ASSERT_TRUE(kamak_arena_alloc(a, 8, 3) == NULL);                  /* not a power of two */
    ASSERT_TRUE(kamak_arena_alloc(a, 8, TEST_MAX_ALIGN * 2) == NULL); /* over the maximum */
    ASSERT_TRUE(kamak_arena_alloc(a, 8, TEST_MAX_ALIGN) != NULL);
    ASSERT_TRUE(kamak_arena_alloc(a, SIZE_MAX, 1) == NULL); /* overflow */
    ASSERT_TRUE(kamak_arena_alloc(a, SIZE_MAX - 8, 8) == NULL);
    ASSERT_TRUE(kamak_arena_alloc(NULL, 8, 0) == NULL);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_arena_create(NULL, 0, 0, NULL));
    kamak_arena_destroy(a);
    kamak_arena_destroy(NULL);
}

/* Blocks that are 8 bytes off maximal alignment, like malloc's on 32-bit Windows. */
static void *off8_alloc(void *ctx, size_t size)
{
    (void)ctx;
    char *p = size <= SIZE_MAX - 16 ? malloc(size + 16) : NULL;
    return p != NULL ? p + 8 : NULL;
}

static void off8_free(void *ctx, void *ptr)
{
    (void)ctx;
    free((char *)ptr - 8);
}

UTEST(arena, aligns_in_blocks_that_are_not)
{
    kamak_allocator off8 = {off8_alloc, NULL, off8_free, NULL};
    kamak_arena *a = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_arena_create(&off8, 256, 0, &a));
    for (size_t size = 1; size < 600; size += 7) { /* also larger than a block */
        for (size_t align = 1; align <= TEST_MAX_ALIGN; align *= 2) {
            unsigned char *p = kamak_arena_alloc(a, size, align);
            ASSERT_TRUE(p != NULL);
            ASSERT_EQ((uintptr_t)0, (uintptr_t)p % align);
            memset(p, 0xAB, size);
        }
    }
    kamak_arena_destroy(a);
}

UTEST(arena, max_bytes_cap)
{
    kamak_arena *a = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_arena_create(NULL, 128, 1024, &a));
    int got = 0;
    while (kamak_arena_alloc(a, 100, 1) != NULL) {
        got++;
        ASSERT_LT(got, 100);
    }
    ASSERT_GT(got, 0);
    ASSERT_LE(kamak_arena_footprint(a), (size_t)1024);
    kamak_arena_destroy(a);
}

UTEST(arena, out_of_memory)
{
    test_alloc t;
    test_alloc_init(&t, 0);
    kamak_arena *a = (kamak_arena *)&t; /* must be overwritten with NULL */
    ASSERT_EQ(KAMAK_ERR_NO_MEMORY, kamak_arena_create(&t.base, 0, 0, &a));
    ASSERT_TRUE(a == NULL);

    test_alloc_init(&t, 1);
    ASSERT_EQ(KAMAK_OK, kamak_arena_create(&t.base, 0, 0, &a));
    ASSERT_TRUE(kamak_arena_alloc(a, 8, 0) == NULL);
    ASSERT_TRUE(kamak_arena_alloc(a, 8, 0) != NULL);
    kamak_arena_destroy(a);
    ASSERT_EQ(0L, t.live);
}

/* W3C Trace Context and Baggage syntax. */
static bool trace_ok(const char *tp, const char *ts, const char *bg)
{
    kamak_trace_context t = {kamak_str_from_cstr(tp), kamak_str_from_cstr(ts),
                             kamak_str_from_cstr(bg)};
    return kamak_trace_context_valid(&t);
}

UTEST(trace, context_syntax)
{
    const char *tp = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
    EXPECT_FALSE(kamak_trace_context_valid(NULL));
    EXPECT_TRUE(trace_ok(NULL, NULL, NULL));
    EXPECT_TRUE(trace_ok(tp, NULL, NULL));
    EXPECT_TRUE(trace_ok("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00", NULL, NULL));
    /* Future versions may append fields after a dash; version 00 may not. */
    EXPECT_TRUE(trace_ok("01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", NULL, NULL));
    EXPECT_TRUE(
        trace_ok("01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-xyz", NULL, NULL));
    EXPECT_FALSE(
        trace_ok("01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01xyz", NULL, NULL));
    EXPECT_FALSE(
        trace_ok("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-xyz", NULL, NULL));
    EXPECT_FALSE(trace_ok("ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", NULL, NULL));
    EXPECT_FALSE(trace_ok("00-00000000000000000000000000000000-00f067aa0ba902b7-01", NULL, NULL));
    EXPECT_FALSE(trace_ok("00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01", NULL, NULL));
    EXPECT_FALSE(trace_ok("00-4BF92F3577B34DA6A3CE929D0E0E4736-00f067aa0ba902b7-01", NULL, NULL));
    EXPECT_FALSE(trace_ok("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-0", NULL, NULL));
    EXPECT_FALSE(trace_ok("00_4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", NULL, NULL));
    EXPECT_FALSE(trace_ok("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-zz", NULL, NULL));
    EXPECT_FALSE(trace_ok("hello", NULL, NULL));

    /* tracestate: only with a traceparent; keys, values, empty members, 32 entries. */
    EXPECT_TRUE(trace_ok(tp, "rojo=00f067aa0ba902b7,congo=t61rcWkgMzE", NULL));
    EXPECT_TRUE(trace_ok(tp, " rojo=1 ,, tenant@vendor=x ", NULL));
    EXPECT_FALSE(trace_ok(NULL, "rojo=1", NULL));
    EXPECT_FALSE(trace_ok(tp, "Rojo=1", NULL));
    EXPECT_FALSE(trace_ok(tp, "rojo", NULL));
    EXPECT_FALSE(trace_ok(tp, "rojo=", NULL));
    EXPECT_FALSE(trace_ok(tp, "rojo=a=b", NULL));
    EXPECT_FALSE(trace_ok(tp, "=1", NULL));
    EXPECT_FALSE(trace_ok(tp, "rojo=\x01", NULL));
    char many[33 * 5 + 1];
    size_t n = 0;
    for (int i = 0; i < 33; i++) {
        many[n++] = (char)('a' + i % 26);
        many[n++] = (char)('a' + i / 26);
        many[n++] = '=';
        many[n++] = '1';
        many[n++] = ',';
    }
    many[n - 1] = '\0';
    EXPECT_FALSE(trace_ok(tp, many, NULL));
    many[32 * 5 - 1] = '\0'; /* 32 entries */
    EXPECT_TRUE(trace_ok(tp, many, NULL));

    /* baggage: independent of the traceparent; properties; limits. */
    EXPECT_TRUE(trace_ok(NULL, NULL, "userId=alice,serverNode=DF%2028,isProduction=false"));
    EXPECT_TRUE(trace_ok(NULL, NULL, "key1 = value1;property1;property2, key2=value2"));
    EXPECT_TRUE(trace_ok(NULL, NULL, "empty="));
    EXPECT_FALSE(trace_ok(NULL, NULL, "novalue"));
    EXPECT_FALSE(trace_ok(NULL, NULL, "a=b,,c=d"));
    EXPECT_FALSE(trace_ok(NULL, NULL, "a=\"quoted\""));
    EXPECT_FALSE(trace_ok(NULL, NULL, "a b=c"));
    EXPECT_FALSE(trace_ok(NULL, NULL, "a=\xc3\xa9"));
    static char big[8200];
    memset(big, 'v', sizeof big - 1);
    big[0] = 'k';
    big[1] = '=';
    EXPECT_FALSE(trace_ok(NULL, NULL, big));
}
