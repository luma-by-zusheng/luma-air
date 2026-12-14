/* luma_miio_crypto.h — self-contained MD5 + AES-128-CBC for the miIO
 * transport (Issue #46 Local Driver).
 *
 * Plain C, no platform dependencies, so the packet core compiles unchanged
 * in the MSVC host suite and on ESP-IDF. The algorithms are the standard
 * RFC 1321 / FIPS-197 / NIST SP 800-38A definitions; the miIO framing rules
 * (key/IV derivation, PKCS#7 + NUL terminator) live in luma_miio.c.
 *
 * Security note: this protects the token on the wire exactly like every
 * other miIO client; it is not a general-purpose crypto library. */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUMA_MD5_DIGEST_BYTES 16u
#define LUMA_AES_BLOCK_BYTES  16u
#define LUMA_AES_KEY_BYTES    16u

/* ---------------- MD5 (RFC 1321) ---------------- */

typedef struct {
    uint32_t state[4];
    uint64_t bit_count;
    uint8_t buffer[64u];
} luma_md5_ctx_t;

void luma_md5_init(luma_md5_ctx_t *ctx);
void luma_md5_update(luma_md5_ctx_t *ctx, const uint8_t *data, size_t len);
void luma_md5_final(luma_md5_ctx_t *ctx, uint8_t digest[LUMA_MD5_DIGEST_BYTES]);

void luma_md5(const uint8_t *data, size_t len,
              uint8_t digest[LUMA_MD5_DIGEST_BYTES]);

/* ---------------- AES-128 (FIPS-197, CBC per NIST SP 800-38A) ----------------
 * Single-block primitives plus CBC wrappers. No key schedule expansion
 * buffer larger than 176 bytes; CBC wrappers require whole blocks only. */

void luma_aes128_encrypt_block(const uint8_t key[LUMA_AES_KEY_BYTES],
                               const uint8_t in[LUMA_AES_BLOCK_BYTES],
                               uint8_t out[LUMA_AES_BLOCK_BYTES]);
void luma_aes128_decrypt_block(const uint8_t key[LUMA_AES_KEY_BYTES],
                               const uint8_t in[LUMA_AES_BLOCK_BYTES],
                               uint8_t out[LUMA_AES_BLOCK_BYTES]);

/* CBC encrypts/decrypts len whole blocks (len % 16 == 0) in place-free form.
 * iv is updated to the final chain value (caller may pass a scratch copy). */
bool luma_aes128_cbc_encrypt(const uint8_t key[LUMA_AES_KEY_BYTES],
                             uint8_t iv[LUMA_AES_BLOCK_BYTES],
                             const uint8_t *plaintext, size_t len,
                             uint8_t *out, size_t out_cap);
bool luma_aes128_cbc_decrypt(const uint8_t key[LUMA_AES_KEY_BYTES],
                             uint8_t iv[LUMA_AES_BLOCK_BYTES],
                             const uint8_t *ciphertext, size_t len,
                             uint8_t *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
