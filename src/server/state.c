/* SPDX-License-Identifier: Apache-2.0 */
/*
 * requestState sealing.
 *
 * Wire format: base64url (no padding) of
 *     version (1) | key id (1) | nonce (24) | expiry ms, big-endian (8)
 *     | ciphertext | Poly1305 tag (16)
 * Plaintext: round, big-endian (4) | flags (1) | handler state bytes
 * Associated data binds the header to the request it was issued for:
 *     "mcp-request-state-v1" NUL | header (34) | method | protocol version
 *     | BLAKE2b-256 of the canonical params (minus _meta, inputResponses,
 *       requestState) | principal
 * with every variable-length field prefixed by its length (u32, big-endian).
 * The specification requires integrity protection, principal binding, a
 * short expiry and request binding for attacker-controlled requestState.
 */
#include "base64.h"
#include "crypto.h"
#include "server_internal.h"
#include "sort.h"

#define STATE_VERSION 1u
#define HEADER_BYTES (1 + 1 + KAMAK__AEAD_NONCE_BYTES + 8)
#define PLAIN_PREFIX 5 /* round + flags */
#define FLAG_HAS_STATE 1u
#define DIGEST_BYTES 32

static const char ad_label[] = "mcp-request-state-v1";

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void put_u64(uint8_t *p, uint64_t v)
{
    for (int i = 7; i >= 0; i--) {
        p[i] = (uint8_t)v;
        v >>= 8;
    }
}

static uint64_t get_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

/* ---- Canonical digest of a JSON value ------------------------------------ */

static void hash_bytes(kamak__blake2b *h, uint8_t tag, const void *data, size_t len)
{
    uint8_t hdr[9];
    hdr[0] = tag;
    put_u64(hdr + 1, (uint64_t)len);
    kamak__blake2b_update(h, hdr, sizeof hdr);
    if (len != 0) {
        kamak__blake2b_update(h, data, len);
    }
}

/* A container header: tag plus element count, no payload. */
static void hash_count(kamak__blake2b *h, uint8_t tag, size_t count)
{
    uint8_t hdr[9];
    hdr[0] = tag;
    put_u64(hdr + 1, (uint64_t)count);
    kamak__blake2b_update(h, hdr, sizeof hdr);
}

typedef struct member {
    kamak_str key;
    const kamak_json *value;
} member;

static int member_cmp(const void *pa, const void *pb, void *ctx)
{
    (void)ctx;
    const member *a = pa;
    const member *b = pb;
    size_t n = a->key.len < b->key.len ? a->key.len : b->key.len;
    int c = n != 0 ? memcmp(a->key.ptr, b->key.ptr, n) : 0;
    if (c != 0) {
        return c;
    }
    return a->key.len < b->key.len ? -1 : (a->key.len > b->key.len ? 1 : 0);
}

static bool skip_top_level(kamak_str key)
{
    return kamak_str_eq(key, KAMAK_STR("_meta")) ||
           kamak_str_eq(key, KAMAK_STR("inputResponses")) ||
           kamak_str_eq(key, KAMAK_STR("requestState"));
}

/* Depth is bounded by the parser's max_depth. */
static kamak_status hash_value(kamak__blake2b *h, const kamak_json *v, const kamak_allocator *alloc,
                               bool top)
{
    switch (kamak_json_type_of(v)) {
    case KAMAK_JSON_NULL:
        hash_bytes(h, 'n', NULL, 0);
        return KAMAK_OK;
    case KAMAK_JSON_BOOL: {
        bool b = false;
        KAMAK__TRY(kamak_json_get_bool(v, &b));
        hash_bytes(h, b ? 't' : 'f', NULL, 0);
        return KAMAK_OK;
    }
    case KAMAK_JSON_NUMBER: {
        int64_t i;
        uint8_t buf[8];
        if (kamak_json_is_integer(v) && kamak_json_get_int64(v, &i) == KAMAK_OK) {
            put_u64(buf, (uint64_t)i);
            hash_bytes(h, 'i', buf, sizeof buf);
        } else {
            double d = 0;
            KAMAK__TRY(kamak_json_get_double(v, &d));
            d += 0.0; /* -0 + 0 == +0: both zeros hash alike */
            uint64_t bits;
            memcpy(&bits, &d, sizeof bits);
            put_u64(buf, bits);
            hash_bytes(h, 'd', buf, sizeof buf);
        }
        return KAMAK_OK;
    }
    case KAMAK_JSON_STRING: {
        kamak_str s = {NULL, 0};
        KAMAK__TRY(kamak_json_get_string(v, &s));
        hash_bytes(h, 's', s.ptr, s.len);
        return KAMAK_OK;
    }
    case KAMAK_JSON_ARRAY: {
        hash_count(h, '[', kamak_json_size(v));
        kamak_json_iter it;
        (void)kamak_json_arr_iter_init(v, &it);
        const kamak_json *item;
        while ((item = kamak_json_arr_iter_next(&it)) != NULL) {
            KAMAK__TRY(hash_value(h, item, alloc, false));
        }
        return KAMAK_OK;
    }
    case KAMAK_JSON_OBJECT: {
        size_t n = kamak_json_size(v);
        if (n == 0) {
            hash_count(h, '{', 0);
            return KAMAK_OK;
        }
        member *members = kamak__calloc(alloc, n, sizeof *members);
        const void **order = (const void **)kamak__calloc(alloc, n, sizeof *order);
        if (members == NULL || order == NULL) {
            kamak__free(alloc, members);
            kamak__free(alloc, (void *)order);
            return KAMAK_ERR_NO_MEMORY;
        }
        size_t kept = 0;
        kamak_json_iter it;
        (void)kamak_json_obj_iter_init(v, &it);
        const kamak_json *val;
        kamak_str key;
        while (kept < n && (val = kamak_json_obj_iter_next(&it, &key)) != NULL) {
            if (top && skip_top_level(key)) {
                continue;
            }
            members[kept].key = key;
            members[kept].value = val;
            order[kept] = &members[kept];
            kept++;
        }
        kamak__sort_ptrs(order, kept, member_cmp, NULL);
        hash_count(h, '{', kept);
        kamak_status st = KAMAK_OK;
        for (size_t i = 0; i < kept && st == KAMAK_OK; i++) {
            const member *m = order[i];
            hash_bytes(h, 'k', m->key.ptr, m->key.len);
            st = hash_value(h, m->value, alloc, false);
        }
        kamak__free(alloc, members);
        kamak__free(alloc, (void *)order);
        return st;
    }
    default:
        return KAMAK_ERR_INTERNAL;
    }
}

static kamak_status params_digest(const kamak_call *call, uint8_t out[DIGEST_BYTES])
{
    kamak__blake2b h;
    kamak__blake2b_init(&h, DIGEST_BYTES);
    kamak_status st = KAMAK_OK;
    if (call->params != NULL) {
        st = hash_value(&h, call->params, call->srv->alloc, true);
    }
    kamak__blake2b_final(&h, out);
    return st;
}

/* ---- Associated data ------------------------------------------------------- */

static kamak_status ad_field(kamak__buf *ad, kamak_str s)
{
    uint8_t len[4];
    if (s.len > UINT32_MAX) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    put_u32(len, (uint32_t)s.len);
    KAMAK__TRY(kamak__buf_append(ad, len, sizeof len));
    return kamak__buf_append(ad, s.ptr, s.len);
}

static kamak_status build_ad(const kamak_call *call, const uint8_t header[HEADER_BYTES],
                             kamak__buf *ad)
{
    uint8_t digest[DIGEST_BYTES];
    KAMAK__TRY(params_digest(call, digest));
    KAMAK__TRY(kamak__buf_append(ad, ad_label, sizeof ad_label)); /* includes the NUL */
    KAMAK__TRY(kamak__buf_append(ad, header, HEADER_BYTES));
    KAMAK__TRY(ad_field(ad, call->method_name));
    KAMAK__TRY(ad_field(ad, call->version));
    KAMAK__TRY(kamak__buf_append(ad, digest, sizeof digest));
    return ad_field(ad, call->principal);
}

/* ---- Seal / open ---------------------------------------------------------------- */

kamak_status kamak__state_seal(kamak_call *call, kamak_str *out_b64, char **out_owned)
{
    kamak_server *srv = call->srv;
    const kamak_allocator *alloc = srv->alloc;
    const kamak_state_key *key = &srv->keys[0];
    size_t user_len = call->has_new_state ? call->new_state.len : 0;
    size_t plain_len = PLAIN_PREFIX + user_len;
    size_t bin_len = HEADER_BYTES + plain_len + KAMAK__AEAD_TAG_BYTES;

    uint8_t *bin = kamak__malloc(alloc, bin_len);
    if (bin == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    uint8_t *header = bin;
    uint8_t *cipher = bin + HEADER_BYTES;
    uint8_t *tag = cipher + plain_len;

    header[0] = STATE_VERSION;
    header[1] = key->id;
    kamak_status st = kamak__server_random(srv, header + 2, KAMAK__AEAD_NONCE_BYTES);
    uint64_t expiry = kamak__server_now(srv) + srv->opts.state_ttl_ms;
    put_u64(header + 2 + KAMAK__AEAD_NONCE_BYTES, expiry);

    put_u32(cipher, call->round + 1);
    cipher[4] = call->has_new_state ? FLAG_HAS_STATE : 0;
    if (user_len != 0) {
        memcpy(cipher + PLAIN_PREFIX, call->new_state.data, user_len);
    }

    kamak__buf ad;
    kamak__buf_init(&ad, alloc, 0);
    if (st == KAMAK_OK) {
        st = build_ad(call, header, &ad);
    }
    char *text = NULL;
    size_t text_len = 0;
    if (st == KAMAK_OK) {
        kamak__aead_seal(cipher, tag, key->key, header + 2, (const uint8_t *)ad.data, ad.len,
                         cipher, plain_len);
        size_t cap = kamak__base64_encoded_len(bin_len, KAMAK__B64_URL_NOPAD);
        text = cap != SIZE_MAX ? kamak__malloc(alloc, cap + 1) : NULL;
        st = text == NULL ? KAMAK_ERR_NO_MEMORY
                          : kamak__base64_encode(bin, bin_len, KAMAK__B64_URL_NOPAD, text, cap + 1,
                                                 &text_len);
    }
    kamak__buf_dispose(&ad);
    kamak__wipe(bin, bin_len);
    kamak__free(alloc, bin);
    if (st != KAMAK_OK) {
        kamak__free(alloc, text);
        return st;
    }
    *out_owned = text;
    *out_b64 = (kamak_str){text, text_len};
    return KAMAK_OK;
}

kamak_status kamak__state_open(kamak_call *call, kamak_str sealed)
{
    kamak_server *srv = call->srv;
    const kamak_allocator *alloc = srv->alloc;
    size_t max_bin;
    if (kamak__add_overflow(srv->opts.max_state_bytes,
                            (size_t)HEADER_BYTES + PLAIN_PREFIX + KAMAK__AEAD_TAG_BYTES,
                            &max_bin)) {
        max_bin = SIZE_MAX; /* the bound saturates rather than wrapping to a few bytes */
    }
    size_t max_text = kamak__base64_encoded_len(max_bin, KAMAK__B64_URL_NOPAD);
    if (sealed.len == 0 || sealed.len > max_text) {
        return KAMAK_ERR_PROTOCOL;
    }
    size_t cap = kamak__base64_decoded_max(sealed.len);
    uint8_t *bin = kamak__malloc(alloc, cap);
    if (bin == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    size_t bin_len = 0;
    kamak_status st =
        kamak__base64_decode(sealed.ptr, sealed.len, KAMAK__B64_URL_NOPAD, bin, cap, &bin_len);
    if (st != KAMAK_OK || bin_len < HEADER_BYTES + PLAIN_PREFIX + KAMAK__AEAD_TAG_BYTES ||
        bin[0] != STATE_VERSION) {
        kamak__free(alloc, bin);
        return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_PROTOCOL;
    }
    const uint8_t *header = bin;
    const kamak_state_key *key = NULL;
    for (size_t i = 0; i < srv->key_count; i++) {
        if (srv->keys[i].id == header[1]) {
            key = &srv->keys[i];
            break;
        }
    }
    uint64_t expiry = get_u64(header + 2 + KAMAK__AEAD_NONCE_BYTES);
    if (key == NULL || kamak__server_now(srv) >= expiry) {
        kamak__free(alloc, bin);
        return KAMAK_ERR_PROTOCOL;
    }
    size_t plain_len = bin_len - HEADER_BYTES - KAMAK__AEAD_TAG_BYTES;
    uint8_t *cipher = bin + HEADER_BYTES;
    const uint8_t *tag = cipher + plain_len;

    kamak__buf ad;
    kamak__buf_init(&ad, alloc, 0);
    st = build_ad(call, header, &ad);
    if (st == KAMAK_OK && !kamak__aead_open(cipher, tag, key->key, header + 2,
                                            (const uint8_t *)ad.data, ad.len, cipher, plain_len)) {
        st = KAMAK_ERR_PROTOCOL;
    }
    kamak__buf_dispose(&ad);
    if (st == KAMAK_OK) {
        call->round = get_u32(cipher);
        call->has_state = (cipher[4] & FLAG_HAS_STATE) != 0;
        kamak__buf_clear(&call->state);
        st = kamak__buf_append(&call->state, cipher + PLAIN_PREFIX, plain_len - PLAIN_PREFIX);
    }
    kamak__wipe(bin, bin_len);
    kamak__free(alloc, bin);
    return st;
}
