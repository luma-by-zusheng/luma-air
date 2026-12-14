#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RC4 in-place encryption/decryption with Xiaomi's mandatory 1024-byte drop. */
void air_mijia_rc4_crypt(const uint8_t *key, size_t key_len,
                         uint8_t *data, size_t data_len);

/* Generate Xiaomi cloud _nonce: Base64(8 random bytes || big-endian minutes). */
bool air_mijia_gen_nonce(const uint8_t random8[8], uint64_t unix_ms,
                         char *out, size_t out_cap);

/* Base64(SHA256(Base64Dec(ssecurity) || Base64Dec(nonce))). */
bool air_mijia_signed_nonce(const char *ssecurity_b64, const char *nonce_b64,
                            char *out, size_t out_cap);

/* Build application/x-www-form-urlencoded POST body for api.mijia.tech:
 *   data=<rc4_b64>&rc4_hash__=<rc4_b64>&signature=<sha1_b64>&ssecurity=...&_nonce=...
 * uri must start with '/' (e.g. "/miotspec/prop/set", without "/app"). */
bool air_mijia_build_enc_form(const char *uri,
                              const char *ssecurity_b64,
                              const char *nonce_b64,
                              const char *json_data,
                              char *out_form, size_t out_cap);

/* Decrypt Base64 RC4 response payload from api.mijia.tech.
 * Output is NUL-terminated UTF-8 JSON on success. */
bool air_mijia_decrypt_response(const char *ssecurity_b64,
                                const char *nonce_b64,
                                const char *b64_payload,
                                char *out, size_t out_cap,
                                size_t *out_len);

#ifdef __cplusplus
}
#endif
