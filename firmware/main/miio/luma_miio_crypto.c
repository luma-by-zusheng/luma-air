/* luma_miio_crypto.c — MD5 (RFC 1321) and AES-128 (FIPS-197) for the miIO
 * transport. Standard algorithm implementations; verified against the
 * published vectors in tools/validation/host/test_miio_crypto.c. */

#include "luma_miio_crypto.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* MD5                                                                */
/* ------------------------------------------------------------------ */

static uint32_t md5_f(const uint32_t x, const uint32_t y, const uint32_t z)
{
    return (x & y) | (~x & z);
}

static uint32_t md5_g(const uint32_t x, const uint32_t y, const uint32_t z)
{
    return (x & z) | (y & ~z);
}

static uint32_t md5_h(const uint32_t x, const uint32_t y, const uint32_t z)
{
    return x ^ y ^ z;
}

static uint32_t md5_i(const uint32_t x, const uint32_t y, const uint32_t z)
{
    return y ^ (x | ~z);
}

static uint32_t md5_rotl(const uint32_t value, const uint32_t shift)
{
    return (value << shift) | (value >> (32u - shift));
}

static uint32_t md5_load32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static void md5_store32(uint8_t *p, const uint32_t value)
{
    p[0] = (uint8_t)(value & 0xffu);
    p[1] = (uint8_t)((value >> 8u) & 0xffu);
    p[2] = (uint8_t)((value >> 16u) & 0xffu);
    p[3] = (uint8_t)((value >> 24u) & 0xffu);
}

/* One 64-byte block over the chained state (RFC 1321 section 3.4). */
static void md5_transform(uint32_t state[4], const uint8_t block[64])
{
    static const uint32_t k[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
        0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
        0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
        0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
        0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
        0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
        0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
        0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
    };
    static const uint32_t r[64] = {
        7u, 12u, 17u, 22u, 7u, 12u, 17u, 22u, 7u, 12u, 17u, 22u, 7u, 12u, 17u, 22u,
        5u, 9u, 14u, 20u, 5u, 9u, 14u, 20u, 5u, 9u, 14u, 20u, 5u, 9u, 14u, 20u,
        4u, 11u, 16u, 23u, 4u, 11u, 16u, 23u, 4u, 11u, 16u, 23u, 4u, 11u, 16u, 23u,
        6u, 10u, 15u, 21u, 6u, 10u, 15u, 21u, 6u, 10u, 15u, 21u, 6u, 10u, 15u, 21u,
    };
    uint32_t m[16];
    for (unsigned i = 0u; i < 16u; i++) {
        m[i] = md5_load32(&block[i * 4u]);
    }
    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    for (unsigned i = 0u; i < 64u; i++) {
        uint32_t f;
        unsigned g;
        if (i < 16u) {
            f = md5_f(b, c, d);
            g = i;
        } else if (i < 32u) {
            f = md5_g(b, c, d);
            g = (5u * i + 1u) & 15u;
        } else if (i < 48u) {
            f = md5_h(b, c, d);
            g = (3u * i + 5u) & 15u;
        } else {
            f = md5_i(b, c, d);
            g = (7u * i) & 15u;
        }
        const uint32_t tmp = d;
        d = c;
        c = b;
        b = b + md5_rotl(a + f + k[i] + m[g], r[i]);
        a = tmp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void luma_md5_init(luma_md5_ctx_t *ctx)
{
    ctx->state[0] = 0x67452301u;
    ctx->state[1] = 0xefcdab89u;
    ctx->state[2] = 0x98badcfeu;
    ctx->state[3] = 0x10325476u;
    ctx->bit_count = 0u;
    memset(ctx->buffer, 0, sizeof(ctx->buffer));
}

void luma_md5_update(luma_md5_ctx_t *ctx, const uint8_t *data, size_t len)
{
    size_t buffered = (size_t)((ctx->bit_count / 8u) % 64u);
    ctx->bit_count += (uint64_t)len * 8u;
    if (buffered > 0u) {
        const size_t take = (64u - buffered) < len ? (64u - buffered) : len;
        memcpy(&ctx->buffer[buffered], data, take);
        buffered += take;
        data += take;
        len -= take;
        if (buffered == 64u) {
            md5_transform(ctx->state, ctx->buffer);
            buffered = 0u;
        }
    }
    while (len >= 64u) {
        md5_transform(ctx->state, data);
        data += 64u;
        len -= 64u;
    }
    if (len > 0u) {
        memcpy(ctx->buffer, data, len);
    }
}

void luma_md5_final(luma_md5_ctx_t *ctx, uint8_t digest[LUMA_MD5_DIGEST_BYTES])
{
    const size_t buffered = (size_t)((ctx->bit_count / 8u) % 64u);
    /* 0x80 then zeros until 56 mod 64, then the little-endian bit length. */
    uint8_t pad[72];
    const size_t pad_len = (buffered < 56u ? 56u : 120u) - buffered;
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80u;
    const uint64_t bits = ctx->bit_count;
    for (unsigned i = 0u; i < 8u; i++) {
        pad[pad_len + i] = (uint8_t)((bits >> (8u * i)) & 0xffu);
    }
    /* bit_count already includes the message; feed the pad AND the 8-byte
     * little-endian length so the final block(s) reach the transform, then
     * restore the pre-pad count nobody reads afterwards. */
    luma_md5_update(ctx, pad, pad_len + 8u);
    ctx->bit_count = bits;
    for (unsigned i = 0u; i < 4u; i++) {
        md5_store32(&digest[i * 4u], ctx->state[i]);
    }
}

void luma_md5(const uint8_t *data, size_t len,
              uint8_t digest[LUMA_MD5_DIGEST_BYTES])
{
    luma_md5_ctx_t ctx;
    luma_md5_init(&ctx);
    luma_md5_update(&ctx, data, len);
    luma_md5_final(&ctx, digest);
}

/* ------------------------------------------------------------------ */
/* AES-128                                                            */
/* ------------------------------------------------------------------ */

static const uint8_t aes_sbox[256u] = {
    0x63u, 0x7cu, 0x77u, 0x7bu, 0xf2u, 0x6bu, 0x6fu, 0xc5u,
    0x30u, 0x01u, 0x67u, 0x2bu, 0xfeu, 0xd7u, 0xabu, 0x76u,
    0xcau, 0x82u, 0xc9u, 0x7du, 0xfau, 0x59u, 0x47u, 0xf0u,
    0xadu, 0xd4u, 0xa2u, 0xafu, 0x9cu, 0xa4u, 0x72u, 0xc0u,
    0xb7u, 0xfdu, 0x93u, 0x26u, 0x36u, 0x3fu, 0xf7u, 0xccu,
    0x34u, 0xa5u, 0xe5u, 0xf1u, 0x71u, 0xd8u, 0x31u, 0x15u,
    0x04u, 0xc7u, 0x23u, 0xc3u, 0x18u, 0x96u, 0x05u, 0x9au,
    0x07u, 0x12u, 0x80u, 0xe2u, 0xebu, 0x27u, 0xb2u, 0x75u,
    0x09u, 0x83u, 0x2cu, 0x1au, 0x1bu, 0x6eu, 0x5au, 0xa0u,
    0x52u, 0x3bu, 0xd6u, 0xb3u, 0x29u, 0xe3u, 0x2fu, 0x84u,
    0x53u, 0xd1u, 0x00u, 0xedu, 0x20u, 0xfcu, 0xb1u, 0x5bu,
    0x6au, 0xcbu, 0xbeu, 0x39u, 0x4au, 0x4cu, 0x58u, 0xcfu,
    0xd0u, 0xefu, 0xaau, 0xfbu, 0x43u, 0x4du, 0x33u, 0x85u,
    0x45u, 0xf9u, 0x02u, 0x7fu, 0x50u, 0x3cu, 0x9fu, 0xa8u,
    0x51u, 0xa3u, 0x40u, 0x8fu, 0x92u, 0x9du, 0x38u, 0xf5u,
    0xbcu, 0xb6u, 0xdau, 0x21u, 0x10u, 0xffu, 0xf3u, 0xd2u,
    0xcdu, 0x0cu, 0x13u, 0xecu, 0x5fu, 0x97u, 0x44u, 0x17u,
    0xc4u, 0xa7u, 0x7eu, 0x3du, 0x64u, 0x5du, 0x19u, 0x73u,
    0x60u, 0x81u, 0x4fu, 0xdcu, 0x22u, 0x2au, 0x90u, 0x88u,
    0x46u, 0xeeu, 0xb8u, 0x14u, 0xdeu, 0x5eu, 0x0bu, 0xdbu,
    0xe0u, 0x32u, 0x3au, 0x0au, 0x49u, 0x06u, 0x24u, 0x5cu,
    0xc2u, 0xd3u, 0xacu, 0x62u, 0x91u, 0x95u, 0xe4u, 0x79u,
    0xe7u, 0xc8u, 0x37u, 0x6du, 0x8du, 0xd5u, 0x4eu, 0xa9u,
    0x6cu, 0x56u, 0xf4u, 0xeau, 0x65u, 0x7au, 0xaeu, 0x08u,
    0xbau, 0x78u, 0x25u, 0x2eu, 0x1cu, 0xa6u, 0xb4u, 0xc6u,
    0xe8u, 0xddu, 0x74u, 0x1fu, 0x4bu, 0xbdu, 0x8bu, 0x8au,
    0x70u, 0x3eu, 0xb5u, 0x66u, 0x48u, 0x03u, 0xf6u, 0x0eu,
    0x61u, 0x35u, 0x57u, 0xb9u, 0x86u, 0xc1u, 0x1du, 0x9eu,
    0xe1u, 0xf8u, 0x98u, 0x11u, 0x69u, 0xd9u, 0x8eu, 0x94u,
    0x9bu, 0x1eu, 0x87u, 0xe9u, 0xceu, 0x55u, 0x28u, 0xdfu,
    0x8cu, 0xa1u, 0x89u, 0x0du, 0xbfu, 0xe6u, 0x42u, 0x68u,
    0x41u, 0x99u, 0x2du, 0x0fu, 0xb0u, 0x54u, 0xbbu, 0x16u,
};

static const uint8_t aes_inv_sbox[256u] = {
    0x52u, 0x09u, 0x6au, 0xd5u, 0x30u, 0x36u, 0xa5u, 0x38u,
    0xbfu, 0x40u, 0xa3u, 0x9eu, 0x81u, 0xf3u, 0xd7u, 0xfbu,
    0x7cu, 0xe3u, 0x39u, 0x82u, 0x9bu, 0x2fu, 0xffu, 0x87u,
    0x34u, 0x8eu, 0x43u, 0x44u, 0xc4u, 0xdeu, 0xe9u, 0xcbu,
    0x54u, 0x7bu, 0x94u, 0x32u, 0xa6u, 0xc2u, 0x23u, 0x3du,
    0xeeu, 0x4cu, 0x95u, 0x0bu, 0x42u, 0xfau, 0xc3u, 0x4eu,
    0x08u, 0x2eu, 0xa1u, 0x66u, 0x28u, 0xd9u, 0x24u, 0xb2u,
    0x76u, 0x5bu, 0xa2u, 0x49u, 0x6du, 0x8bu, 0xd1u, 0x25u,
    0x72u, 0xf8u, 0xf6u, 0x64u, 0x86u, 0x68u, 0x98u, 0x16u,
    0xd4u, 0xa4u, 0x5cu, 0xccu, 0x5du, 0x65u, 0xb6u, 0x92u,
    0x6cu, 0x70u, 0x48u, 0x50u, 0xfdu, 0xedu, 0xb9u, 0xdau,
    0x5eu, 0x15u, 0x46u, 0x57u, 0xa7u, 0x8du, 0x9du, 0x84u,
    0x90u, 0xd8u, 0xabu, 0x00u, 0x8cu, 0xbcu, 0xd3u, 0x0au,
    0xf7u, 0xe4u, 0x58u, 0x05u, 0xb8u, 0xb3u, 0x45u, 0x06u,
    0xd0u, 0x2cu, 0x1eu, 0x8fu, 0xcau, 0x3fu, 0x0fu, 0x02u,
    0xc1u, 0xafu, 0xbdu, 0x03u, 0x01u, 0x13u, 0x8au, 0x6bu,
    0x3au, 0x91u, 0x11u, 0x41u, 0x4fu, 0x67u, 0xdcu, 0xeau,
    0x97u, 0xf2u, 0xcfu, 0xceu, 0xf0u, 0xb4u, 0xe6u, 0x73u,
    0x96u, 0xacu, 0x74u, 0x22u, 0xe7u, 0xadu, 0x35u, 0x85u,
    0xe2u, 0xf9u, 0x37u, 0xe8u, 0x1cu, 0x75u, 0xdfu, 0x6eu,
    0x47u, 0xf1u, 0x1au, 0x71u, 0x1du, 0x29u, 0xc5u, 0x89u,
    0x6fu, 0xb7u, 0x62u, 0x0eu, 0xaau, 0x18u, 0xbeu, 0x1bu,
    0xfcu, 0x56u, 0x3eu, 0x4bu, 0xc6u, 0xd2u, 0x79u, 0x20u,
    0x9au, 0xdbu, 0xc0u, 0xfeu, 0x78u, 0xcdu, 0x5au, 0xf4u,
    0x1fu, 0xddu, 0xa8u, 0x33u, 0x88u, 0x07u, 0xc7u, 0x31u,
    0xb1u, 0x12u, 0x10u, 0x59u, 0x27u, 0x80u, 0xecu, 0x5fu,
    0x60u, 0x51u, 0x7fu, 0xa9u, 0x19u, 0xb5u, 0x4au, 0x0du,
    0x2du, 0xe5u, 0x7au, 0x9fu, 0x93u, 0xc9u, 0x9cu, 0xefu,
    0xa0u, 0xe0u, 0x3bu, 0x4du, 0xaeu, 0x2au, 0xf5u, 0xb0u,
    0xc8u, 0xebu, 0xbbu, 0x3cu, 0x83u, 0x53u, 0x99u, 0x61u,
    0x17u, 0x2bu, 0x04u, 0x7eu, 0xbau, 0x77u, 0xd6u, 0x26u,
    0xe1u, 0x69u, 0x14u, 0x63u, 0x55u, 0x21u, 0x0cu, 0x7du,
};

static uint8_t aes_xtime(const uint8_t value)
{
    return (uint8_t)((value << 1u) ^ ((value & 0x80u) ? 0x1bu : 0x00u));
}

/* GF(2^8) multiply used by the InvMixColumn path. */
static uint8_t aes_mul(const uint8_t a, const uint8_t b)
{
    uint8_t result = 0u;
    uint8_t base = a;
    uint8_t mult = b;
    while (mult != 0u) {
        if ((mult & 1u) != 0u) {
            result ^= base;
        }
        base = aes_xtime(base);
        mult >>= 1u;
    }
    return result;
}

/* Round constants for key expansion. */
static const uint8_t aes_rcon[10u] = {
    0x01u, 0x02u, 0x04u, 0x08u, 0x10u, 0x20u, 0x40u, 0x80u, 0x1bu, 0x36u,
};

static void aes_key_expansion(const uint8_t key[16u], uint8_t round_keys[176u])
{
    memcpy(round_keys, key, 16u);
    for (unsigned i = 4u; i < 44u; i++) {
        uint8_t temp[4];
        memcpy(temp, &round_keys[(i - 1u) * 4u], 4u);
        if ((i % 4u) == 0u) {
            const uint8_t first = temp[0];
            temp[0] = (uint8_t)(aes_sbox[temp[1]] ^ aes_rcon[i / 4u - 1u]);
            temp[1] = aes_sbox[temp[2]];
            temp[2] = aes_sbox[temp[3]];
            temp[3] = aes_sbox[first];
        }
        for (unsigned j = 0u; j < 4u; j++) {
            round_keys[i * 4u + j] =
                (uint8_t)(round_keys[(i - 4u) * 4u + j] ^ temp[j]);
        }
    }
}

/* State is column-major: state[r + 4*c] = in[r + 4*c]. */
static void aes_add_round_key(uint8_t state[16u], const uint8_t *round_key)
{
    for (unsigned i = 0u; i < 16u; i++) {
        state[i] ^= round_key[i];
    }
}

static void aes_sub_bytes(uint8_t state[16u], const uint8_t *box)
{
    for (unsigned i = 0u; i < 16u; i++) {
        state[i] = box[state[i]];
    }
}

static void aes_shift_rows(uint8_t state[16u])
{
    uint8_t temp;
    /* Row r (bytes state[r], state[r+4], state[r+8], state[r+12]) shifts left r. */
    temp = state[1]; state[1] = state[5]; state[5] = state[9]; state[9] = state[13]; state[13] = temp;
    temp = state[2]; state[2] = state[10]; state[10] = temp;
    temp = state[6]; state[6] = state[14]; state[14] = temp;
    temp = state[15]; state[15] = state[11]; state[11] = state[7]; state[7] = state[3]; state[3] = temp;
}

static void aes_inv_shift_rows(uint8_t state[16u])
{
    uint8_t temp;
    temp = state[13]; state[13] = state[9]; state[9] = state[5]; state[5] = state[1]; state[1] = temp;
    temp = state[2]; state[2] = state[10]; state[10] = temp;
    temp = state[6]; state[6] = state[14]; state[14] = temp;
    temp = state[3]; state[3] = state[7]; state[7] = state[11]; state[11] = state[15]; state[15] = temp;
}

static void aes_mix_columns(uint8_t state[16u])
{
    for (unsigned c = 0u; c < 4u; c++) {
        uint8_t *col = &state[c * 4u];
        const uint8_t a0 = col[0];
        const uint8_t a1 = col[1];
        const uint8_t a2 = col[2];
        const uint8_t a3 = col[3];
        col[0] = (uint8_t)(aes_xtime(a0) ^ (uint8_t)(aes_xtime(a1) ^ a1) ^
                           a2 ^ a3);
        col[1] = (uint8_t)(a0 ^ aes_xtime(a1) ^ (uint8_t)(aes_xtime(a2) ^ a2) ^
                           a3);
        col[2] = (uint8_t)(a0 ^ a1 ^ aes_xtime(a2) ^ (uint8_t)(aes_xtime(a3) ^ a3));
        col[3] = (uint8_t)((uint8_t)(aes_xtime(a0) ^ a0) ^ a1 ^ a2 ^ aes_xtime(a3));
    }
}

static void aes_inv_mix_columns(uint8_t state[16u])
{
    for (unsigned c = 0u; c < 4u; c++) {
        uint8_t *col = &state[c * 4u];
        const uint8_t a0 = col[0];
        const uint8_t a1 = col[1];
        const uint8_t a2 = col[2];
        const uint8_t a3 = col[3];
        col[0] = (uint8_t)(aes_mul(a0, 0x0eu) ^ aes_mul(a1, 0x0bu) ^
                           aes_mul(a2, 0x0du) ^ aes_mul(a3, 0x09u));
        col[1] = (uint8_t)(aes_mul(a0, 0x09u) ^ aes_mul(a1, 0x0eu) ^
                           aes_mul(a2, 0x0bu) ^ aes_mul(a3, 0x0du));
        col[2] = (uint8_t)(aes_mul(a0, 0x0du) ^ aes_mul(a1, 0x09u) ^
                           aes_mul(a2, 0x0eu) ^ aes_mul(a3, 0x0bu));
        col[3] = (uint8_t)(aes_mul(a0, 0x0bu) ^ aes_mul(a1, 0x0du) ^
                           aes_mul(a2, 0x09u) ^ aes_mul(a3, 0x0eu));
    }
}

void luma_aes128_encrypt_block(const uint8_t key[LUMA_AES_KEY_BYTES],
                               const uint8_t in[LUMA_AES_BLOCK_BYTES],
                               uint8_t out[LUMA_AES_BLOCK_BYTES])
{
    uint8_t round_keys[176u];
    aes_key_expansion(key, round_keys);
    uint8_t state[16u];
    memcpy(state, in, 16u);
    aes_add_round_key(state, round_keys);
    for (unsigned round = 1u; round < 10u; round++) {
        aes_sub_bytes(state, aes_sbox);
        aes_shift_rows(state);
        aes_mix_columns(state);
        aes_add_round_key(state, &round_keys[round * 16u]);
    }
    aes_sub_bytes(state, aes_sbox);
    aes_shift_rows(state);
    aes_add_round_key(state, &round_keys[160u]);
    memcpy(out, state, 16u);
}

void luma_aes128_decrypt_block(const uint8_t key[LUMA_AES_KEY_BYTES],
                               const uint8_t in[LUMA_AES_BLOCK_BYTES],
                               uint8_t out[LUMA_AES_BLOCK_BYTES])
{
    uint8_t round_keys[176u];
    aes_key_expansion(key, round_keys);
    uint8_t state[16u];
    memcpy(state, in, 16u);
    aes_add_round_key(state, &round_keys[160u]);
    for (unsigned round = 9u; round >= 1u; round--) {
        aes_inv_shift_rows(state);
        aes_sub_bytes(state, aes_inv_sbox);
        aes_add_round_key(state, &round_keys[round * 16u]);
        aes_inv_mix_columns(state);
    }
    aes_inv_shift_rows(state);
    aes_sub_bytes(state, aes_inv_sbox);
    aes_add_round_key(state, round_keys);
    memcpy(out, state, 16u);
}

bool luma_aes128_cbc_encrypt(const uint8_t key[LUMA_AES_KEY_BYTES],
                             uint8_t iv[LUMA_AES_BLOCK_BYTES],
                             const uint8_t *plaintext, size_t len,
                             uint8_t *out, size_t out_cap)
{
    if (len == 0u || (len % LUMA_AES_BLOCK_BYTES) != 0u || len > out_cap) {
        return false;
    }
    uint8_t chain[16u];
    uint8_t block[16u];
    memcpy(chain, iv, 16u);
    for (size_t off = 0u; off < len; off += 16u) {
        for (unsigned i = 0u; i < 16u; i++) {
            block[i] = (uint8_t)(plaintext[off + i] ^ chain[i]);
        }
        luma_aes128_encrypt_block(key, block, &out[off]);
        memcpy(chain, &out[off], 16u);
    }
    memcpy(iv, chain, 16u);
    return true;
}

bool luma_aes128_cbc_decrypt(const uint8_t key[LUMA_AES_KEY_BYTES],
                             uint8_t iv[LUMA_AES_BLOCK_BYTES],
                             const uint8_t *ciphertext, size_t len,
                             uint8_t *out, size_t out_cap)
{
    if (len == 0u || (len % LUMA_AES_BLOCK_BYTES) != 0u || len > out_cap) {
        return false;
    }
    uint8_t chain[16u];
    uint8_t block[16u];
    memcpy(chain, iv, 16u);
    for (size_t off = 0u; off < len; off += 16u) {
        memcpy(block, &ciphertext[off], 16u);
        luma_aes128_decrypt_block(key, block, &out[off]);
        for (unsigned i = 0u; i < 16u; i++) {
            out[off + i] ^= chain[i];
        }
        memcpy(chain, block, 16u);
    }
    memcpy(iv, chain, 16u);
    return true;
}
