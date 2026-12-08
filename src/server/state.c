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
#define HEADER_BYTES (1 + 1 + MCP__AEAD_NONCE_BYTES + 8)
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

static void hash_bytes(mcp__blake2b *h, uint8_t tag, const void *data, size_t len)
{
    uint8_t hdr[9];
    hdr[0] = tag;
    put_u64(hdr + 1, (uint64_t)len);
    mcp__blake2b_update(h, hdr, sizeof hdr);
    if (len != 0) {
        mcp__blake2b_update(h, data, len);
    }
}

/* A container header: tag plus element count, no payload. */
static void hash_count(mcp__blake2b *h, uint8_t tag, size_t count)
{
    uint8_t hdr[9];
    hdr[0] = tag;
    put_u64(hdr + 1, (uint64_t)count);
    mcp__blake2b_update(h, hdr, sizeof hdr);
}

typedef struct member {
    mcp_str key;
    const mcp_json *value;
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

static bool skip_top_level(mcp_str key)
{
    return mcp_str_eq(key, MCP_STR("_meta")) || mcp_str_eq(key, MCP_STR("inputResponses")) ||
           mcp_str_eq(key, MCP_STR("requestState"));
}

/* Depth is bounded by the parser's max_depth. */
static mcp_status hash_value(mcp__blake2b *h, const mcp_json *v, const mcp_allocator *alloc,
                             bool top)
{
    switch (mcp_json_type_of(v)) {
    case MCP_JSON_NULL:
        hash_bytes(h, 'n', NULL, 0);
        return MCP_OK;
    case MCP_JSON_BOOL: {
        bool b = false;
        MCP__TRY(mcp_json_get_bool(v, &b));
        hash_bytes(h, b ? 't' : 'f', NULL, 0);
        return MCP_OK;
    }
    case MCP_JSON_NUMBER: {
        int64_t i;
        uint8_t buf[8];
        if (mcp_json_is_integer(v) && mcp_json_get_int64(v, &i) == MCP_OK) {
            put_u64(buf, (uint64_t)i);
            hash_bytes(h, 'i', buf, sizeof buf);
        } else {
            double d = 0;
            MCP__TRY(mcp_json_get_double(v, &d));
            d += 0.0; /* -0 + 0 == +0: both zeros hash alike */
            uint64_t bits;
            memcpy(&bits, &d, sizeof bits);
            put_u64(buf, bits);
            hash_bytes(h, 'd', buf, sizeof buf);
        }
        return MCP_OK;
    }
    case MCP_JSON_STRING: {
        mcp_str s = {NULL, 0};
        MCP__TRY(mcp_json_get_string(v, &s));
        hash_bytes(h, 's', s.ptr, s.len);
        return MCP_OK;
    }
    case MCP_JSON_ARRAY: {
        hash_count(h, '[', mcp_json_size(v));
        mcp_json_iter it;
        (void)mcp_json_arr_iter_init(v, &it);
        const mcp_json *item;
        while ((item = mcp_json_arr_iter_next(&it)) != NULL) {
            MCP__TRY(hash_value(h, item, alloc, false));
        }
        return MCP_OK;
    }
    case MCP_JSON_OBJECT: {
        size_t n = mcp_json_size(v);
        if (n == 0) {
            hash_count(h, '{', 0);
            return MCP_OK;
        }
        member *members = mcp__calloc(alloc, n, sizeof *members);
        const void **order = (const void **)mcp__calloc(alloc, n, sizeof *order);
        if (members == NULL || order == NULL) {
            mcp__free(alloc, members);
            mcp__free(alloc, (void *)order);
            return MCP_ERR_NO_MEMORY;
        }
        size_t kept = 0;
        mcp_json_iter it;
        (void)mcp_json_obj_iter_init(v, &it);
        const mcp_json *val;
        mcp_str key;
        while (kept < n && (val = mcp_json_obj_iter_next(&it, &key)) != NULL) {
            if (top && skip_top_level(key)) {
                continue;
            }
            members[kept].key = key;
            members[kept].value = val;
            order[kept] = &members[kept];
            kept++;
        }
        mcp__sort_ptrs(order, kept, member_cmp, NULL);
        hash_count(h, '{', kept);
        mcp_status st = MCP_OK;
        for (size_t i = 0; i < kept && st == MCP_OK; i++) {
            const member *m = order[i];
            hash_bytes(h, 'k', m->key.ptr, m->key.len);
            st = hash_value(h, m->value, alloc, false);
        }
        mcp__free(alloc, members);
        mcp__free(alloc, (void *)order);
        return st;
    }
    default:
        return MCP_ERR_INTERNAL;
    }
}

static mcp_status params_digest(const mcp_call *call, uint8_t out[DIGEST_BYTES])
{
    mcp__blake2b h;
    mcp__blake2b_init(&h, DIGEST_BYTES);
    mcp_status st = MCP_OK;
    if (call->params != NULL) {
        st = hash_value(&h, call->params, call->srv->alloc, true);
    }
    mcp__blake2b_final(&h, out);
    return st;
}

/* ---- Associated data ------------------------------------------------------- */

static mcp_status ad_field(mcp__buf *ad, mcp_str s)
{
    uint8_t len[4];
    if (s.len > UINT32_MAX) {
        return MCP_ERR_LIMIT_EXCEEDED;
    }
    put_u32(len, (uint32_t)s.len);
    MCP__TRY(mcp__buf_append(ad, len, sizeof len));
    return mcp__buf_append(ad, s.ptr, s.len);
}

static mcp_status build_ad(const mcp_call *call, const uint8_t header[HEADER_BYTES], mcp__buf *ad)
{
    uint8_t digest[DIGEST_BYTES];
    MCP__TRY(params_digest(call, digest));
    MCP__TRY(mcp__buf_append(ad, ad_label, sizeof ad_label)); /* includes the NUL */
    MCP__TRY(mcp__buf_append(ad, header, HEADER_BYTES));
    MCP__TRY(ad_field(ad, call->method_name));
    MCP__TRY(ad_field(ad, call->version));
    MCP__TRY(mcp__buf_append(ad, digest, sizeof digest));
    return ad_field(ad, call->principal);
}

/* ---- Seal / open ---------------------------------------------------------------- */

mcp_status mcp__state_seal(mcp_call *call, mcp_str *out_b64, char **out_owned)
{
    mcp_server *srv = call->srv;
    const mcp_allocator *alloc = srv->alloc;
    const mcp_state_key *key = &srv->keys[0];
    size_t user_len = call->has_new_state ? call->new_state.len : 0;
    size_t plain_len = PLAIN_PREFIX + user_len;
    size_t bin_len = HEADER_BYTES + plain_len + MCP__AEAD_TAG_BYTES;

    uint8_t *bin = mcp__malloc(alloc, bin_len);
    if (bin == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    uint8_t *header = bin;
    uint8_t *cipher = bin + HEADER_BYTES;
    uint8_t *tag = cipher + plain_len;

    header[0] = STATE_VERSION;
    header[1] = key->id;
    mcp_status st = mcp__server_random(srv, header + 2, MCP__AEAD_NONCE_BYTES);
    uint64_t expiry = mcp__server_now(srv) + srv->opts.state_ttl_ms;
    put_u64(header + 2 + MCP__AEAD_NONCE_BYTES, expiry);

    put_u32(cipher, call->round + 1);
    cipher[4] = call->has_new_state ? FLAG_HAS_STATE : 0;
    if (user_len != 0) {
        memcpy(cipher + PLAIN_PREFIX, call->new_state.data, user_len);
    }

    mcp__buf ad;
    mcp__buf_init(&ad, alloc, 0);
    if (st == MCP_OK) {
        st = build_ad(call, header, &ad);
    }
    char *text = NULL;
    size_t text_len = 0;
    if (st == MCP_OK) {
        mcp__aead_seal(cipher, tag, key->key, header + 2, (const uint8_t *)ad.data, ad.len, cipher,
                       plain_len);
        size_t cap = mcp__base64_encoded_len(bin_len, MCP__B64_URL_NOPAD);
        text = cap != SIZE_MAX ? mcp__malloc(alloc, cap + 1) : NULL;
        st = text == NULL
                 ? MCP_ERR_NO_MEMORY
                 : mcp__base64_encode(bin, bin_len, MCP__B64_URL_NOPAD, text, cap + 1, &text_len);
    }
    mcp__buf_dispose(&ad);
    mcp__wipe(bin, bin_len);
    mcp__free(alloc, bin);
    if (st != MCP_OK) {
        mcp__free(alloc, text);
        return st;
    }
    *out_owned = text;
    *out_b64 = (mcp_str){text, text_len};
    return MCP_OK;
}

mcp_status mcp__state_open(mcp_call *call, mcp_str sealed)
{
    mcp_server *srv = call->srv;
    const mcp_allocator *alloc = srv->alloc;
    size_t max_bin;
    if (mcp__add_overflow(srv->opts.max_state_bytes,
                          (size_t)HEADER_BYTES + PLAIN_PREFIX + MCP__AEAD_TAG_BYTES, &max_bin)) {
        max_bin = SIZE_MAX; /* the bound saturates rather than wrapping to a few bytes */
    }
    size_t max_text = mcp__base64_encoded_len(max_bin, MCP__B64_URL_NOPAD);
    if (sealed.len == 0 || sealed.len > max_text) {
        return MCP_ERR_PROTOCOL;
    }
    size_t cap = mcp__base64_decoded_max(sealed.len);
    uint8_t *bin = mcp__malloc(alloc, cap);
    if (bin == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    size_t bin_len = 0;
    mcp_status st =
        mcp__base64_decode(sealed.ptr, sealed.len, MCP__B64_URL_NOPAD, bin, cap, &bin_len);
    if (st != MCP_OK || bin_len < HEADER_BYTES + PLAIN_PREFIX + MCP__AEAD_TAG_BYTES ||
        bin[0] != STATE_VERSION) {
        mcp__free(alloc, bin);
        return st == MCP_ERR_NO_MEMORY ? st : MCP_ERR_PROTOCOL;
    }
    const uint8_t *header = bin;
    const mcp_state_key *key = NULL;
    for (size_t i = 0; i < srv->key_count; i++) {
        if (srv->keys[i].id == header[1]) {
            key = &srv->keys[i];
            break;
        }
    }
    uint64_t expiry = get_u64(header + 2 + MCP__AEAD_NONCE_BYTES);
    if (key == NULL || mcp__server_now(srv) >= expiry) {
        mcp__free(alloc, bin);
        return MCP_ERR_PROTOCOL;
    }
    size_t plain_len = bin_len - HEADER_BYTES - MCP__AEAD_TAG_BYTES;
    uint8_t *cipher = bin + HEADER_BYTES;
    const uint8_t *tag = cipher + plain_len;

    mcp__buf ad;
    mcp__buf_init(&ad, alloc, 0);
    st = build_ad(call, header, &ad);
    if (st == MCP_OK && !mcp__aead_open(cipher, tag, key->key, header + 2, (const uint8_t *)ad.data,
                                        ad.len, cipher, plain_len)) {
        st = MCP_ERR_PROTOCOL;
    }
    mcp__buf_dispose(&ad);
    if (st == MCP_OK) {
        call->round = get_u32(cipher);
        call->has_state = (cipher[4] & FLAG_HAS_STATE) != 0;
        mcp__buf_clear(&call->state);
        st = mcp__buf_append(&call->state, cipher + PLAIN_PREFIX, plain_len - PLAIN_PREFIX);
    }
    mcp__wipe(bin, bin_len);
    mcp__free(alloc, bin);
    return st;
}
