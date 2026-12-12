/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/*
 * Blocks form a singly linked list, newest first. Each block's header is
 * followed by its payload. Oversized requests get a dedicated block.
 *
 * The payload is aligned by its address, not by its offset: some malloc()s
 * align to less than max_align_t (8 bytes instead of 16 on 32-bit Windows).
 */
typedef struct arena_block {
    struct arena_block *next;
    size_t size; /* total bytes obtained from the allocator, header included */
    size_t used; /* payload bytes consumed */
    unsigned char data[];
} arena_block;

struct kamak_arena {
    const kamak_allocator *alloc;
    arena_block *head;
    size_t block_size;
    size_t max_bytes;
    size_t footprint;
};

#define ARENA_DEFAULT_BLOCK ((size_t)4096)

/* Bytes to skip so that b->data + used is aligned to @p align, a power of two. */
static size_t arena_padding(const arena_block *b, size_t used, size_t align)
{
    return (size_t)(0u - (uintptr_t)(b->data + used)) & (align - 1);
}

static arena_block *arena_new_block(kamak_arena *a, size_t min_payload)
{
    size_t payload = a->block_size > min_payload ? a->block_size : min_payload;
    size_t total;
    if (kamak__add_overflow(payload, offsetof(arena_block, data), &total)) {
        return NULL;
    }
    size_t new_footprint;
    if (kamak__add_overflow(a->footprint, total, &new_footprint)) {
        return NULL;
    }
    if (a->max_bytes != 0 && new_footprint > a->max_bytes) {
        return NULL;
    }
    arena_block *b = kamak__malloc(a->alloc, total);
    if (b == NULL) {
        return NULL;
    }
    b->size = total;
    b->used = 0;
    b->next = a->head;
    a->head = b;
    a->footprint = new_footprint;
    return b;
}

kamak_status kamak_arena_create(const kamak_allocator *alloc, size_t block_size, size_t max_bytes,
                                kamak_arena **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    alloc = kamak__alloc_or_default(alloc);
    kamak_arena *a = kamak__malloc(alloc, sizeof *a);
    if (a == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    a->alloc = alloc;
    a->head = NULL;
    a->block_size = block_size != 0 ? block_size : ARENA_DEFAULT_BLOCK;
    a->max_bytes = max_bytes;
    a->footprint = 0;
    *out = a;
    return KAMAK_OK;
}

static void arena_free_blocks(kamak_arena *a, arena_block *stop)
{
    arena_block *b = a->head;
    while (b != stop) {
        arena_block *next = b->next;
        a->footprint -= b->size;
        kamak__free(a->alloc, b);
        b = next;
    }
    a->head = stop;
}

void kamak_arena_destroy(kamak_arena *arena)
{
    if (arena == NULL) {
        return;
    }
    arena_free_blocks(arena, NULL);
    kamak__free(arena->alloc, arena);
}

void *kamak_arena_alloc(kamak_arena *arena, size_t size, size_t align)
{
    if (arena == NULL || size == 0) {
        return NULL;
    }
    if (align == 0) {
        align = alignof(kamak__max_align_t);
    }
    if ((align & (align - 1)) != 0 || align > alignof(kamak__max_align_t)) {
        return NULL; /* not a power of two, or stricter than any type needs */
    }

    arena_block *b = arena->head;
    if (b != NULL) {
        size_t payload_cap = b->size - offsetof(arena_block, data);
        size_t start;
        size_t end;
        if (!kamak__add_overflow(b->used, arena_padding(b, b->used, align), &start) &&
            !kamak__add_overflow(start, size, &end) && end <= payload_cap) {
            b->used = end;
            return b->data + start;
        }
    }

    size_t payload; /* with room for the padding */
    if (kamak__add_overflow(size, align - 1, &payload)) {
        return NULL;
    }
    b = arena_new_block(arena, payload);
    if (b == NULL) {
        return NULL;
    }
    size_t pad = arena_padding(b, 0, align);
    b->used = pad + size;
    return b->data + pad;
}

kamak_str kamak_arena_strdup(kamak_arena *arena, kamak_str s)
{
    kamak_str r = {NULL, 0};
    size_t n;
    if (s.ptr == NULL && s.len != 0) {
        return r;
    }
    if (kamak__add_overflow(s.len, 1, &n)) {
        return r;
    }
    char *p = kamak_arena_alloc(arena, n, 1);
    if (p == NULL) {
        return r;
    }
    if (s.len != 0) {
        memcpy(p, s.ptr, s.len);
    }
    p[s.len] = '\0';
    r.ptr = p;
    r.len = s.len;
    return r;
}

void kamak_arena_reset(kamak_arena *arena)
{
    if (arena == NULL || arena->head == NULL) {
        return;
    }
    /* Keep the oldest block (normally a standard-sized one) for reuse. */
    arena_block *oldest = arena->head;
    while (oldest->next != NULL) {
        oldest = oldest->next;
    }
    arena_free_blocks(arena, oldest);
    oldest->used = 0;
}

size_t kamak_arena_footprint(const kamak_arena *arena)
{
    return arena != NULL ? arena->footprint : 0;
}
