#include "air_mijia_crypto.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/base64.h"
#include "mbedtls/sha1.h"
#include "mbedtls/sha256.h"

void air_mijia_rc4_crypt(const uint8_t *key, size_t key_len,
                         uint8_t *data, size_t data_len)
{
    if (!key || key_len == 0 || !data) return;
    uint8_t s[256];
    for (unsigned i = 0; i < 256; ++i) s[i] = (uint8_t)i;
    uint8_t j = 0;
    for (unsigned i = 0; i < 256; ++i) {
        j = (uint8_t)(j + s[i] + key[i % key_len]);
        uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
    }
    uint8_t a = 0, b = 0;
    /* Xiaomi's RC4 protocol drops the first 1024 keystream bytes. */
    for (unsigned k = 0; k < 1024; ++k) {
        a = (uint8_t)(a + 1);
        b = (uint8_t)(b + s[a]);
        uint8_t t = s[a]; s[a] = s[b]; s[b] = t;
    }
    for (size_t k = 0; k < data_len; ++k) {
        a = (uint8_t)(a + 1);
        b = (uint8_t)(b + s[a]);
        uint8_t t = s[a]; s[a] = s[b]; s[b] = t;
        data[k] ^= s[(uint8_t)(s[a] + s[b])];
    }
}

bool air_mijia_gen_nonce(const uint8_t random8[8], uint64_t unix_ms,
                         char *out, size_t out_cap)
{
    if (!random8 || !out || out_cap < 24) return false;
    uint8_t buf[16];
    memcpy(buf, random8, 8);
    uint64_t mins = unix_ms / 60000ULL;
    uint8_t tmp[8];
    size_t n = 0;
    if (mins == 0) {
        tmp[n++] = 0;
    } else {
        uint8_t rev[8];
        size_t r = 0;
        while (mins > 0 && r < sizeof(rev)) {
            rev[r++] = (uint8_t)(mins & 0xffu);
            mins >>= 8;
        }
        for (size_t i = 0; i < r; ++i) tmp[n++] = rev[r - 1 - i];
    }
    memcpy(buf + 8, tmp, n);
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)out, out_cap, &olen, buf, 8 + n) != 0)
        return false;
    if (olen >= out_cap) return false;
    out[olen] = '\0';
    return true;
}

bool air_mijia_signed_nonce(const char *ssecurity_b64, const char *nonce_b64,
                            char *out, size_t out_cap)
{
    if (!ssecurity_b64 || !nonce_b64 || !out || out_cap < 48) return false;
    uint8_t sec[64], nce[32];
    size_t sec_len = 0, nce_len = 0;
    if (mbedtls_base64_decode(sec, sizeof(sec), &sec_len,
                              (const unsigned char *)ssecurity_b64, strlen(ssecurity_b64)) != 0)
        return false;
    if (mbedtls_base64_decode(nce, sizeof(nce), &nce_len,
                              (const unsigned char *)nonce_b64, strlen(nonce_b64)) != 0)
        return false;

    uint8_t digest[32];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    int rc = mbedtls_sha256_starts(&ctx, 0);
    if (rc == 0) rc = mbedtls_sha256_update(&ctx, sec, sec_len);
    if (rc == 0) rc = mbedtls_sha256_update(&ctx, nce, nce_len);
    if (rc == 0) rc = mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    memset(sec, 0, sizeof(sec));
    if (rc != 0) return false;

    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)out, out_cap, &olen, digest, sizeof(digest)) != 0)
        return false;
    if (olen >= out_cap) return false;
    out[olen] = '\0';
    return true;
}

static bool sha1_b64_parts(const char *const *parts, size_t count,
                           char *out, size_t out_cap)
{
    if (!out || out_cap < 32) return false;
    uint8_t digest[20];
    mbedtls_sha1_context ctx;
    mbedtls_sha1_init(&ctx);
    int rc = mbedtls_sha1_starts(&ctx);
    for (size_t i = 0; i < count && rc == 0; ++i) {
        if (i > 0) rc = mbedtls_sha1_update(&ctx, (const unsigned char *)"&", 1);
        if (rc == 0 && parts[i]) {
            rc = mbedtls_sha1_update(&ctx, (const unsigned char *)parts[i], strlen(parts[i]));
        }
    }
    if (rc == 0) rc = mbedtls_sha1_finish(&ctx, digest);
    mbedtls_sha1_free(&ctx);
    if (rc != 0) return false;

    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)out, out_cap, &olen, digest, sizeof(digest)) != 0)
        return false;
    if (olen >= out_cap) return false;
    out[olen] = '\0';
    return true;
}

static bool rc4_encrypt_b64(const uint8_t *key, size_t key_len,
                            const char *plain, char *out, size_t out_cap)
{
    size_t len = strlen(plain);
    uint8_t *tmp = malloc(len ? len : 1);
    if (!tmp) return false;
    if (len) memcpy(tmp, plain, len);
    air_mijia_rc4_crypt(key, key_len, tmp, len);
    size_t olen = 0;
    int rc = mbedtls_base64_encode((unsigned char *)out, out_cap, &olen, tmp, len);
    memset(tmp, 0, len);
    free(tmp);
    if (rc != 0 || olen >= out_cap) return false;
    out[olen] = '\0';
    return true;
}

static bool append_url_encoded(char *dst, size_t cap, size_t *used, const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)src; *p; ++p) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            if (*used + 2 > cap) return false;
            dst[(*used)++] = (char)*p;
        } else {
            if (*used + 4 > cap) return false;
            dst[(*used)++] = '%';
            dst[(*used)++] = hex[*p >> 4];
            dst[(*used)++] = hex[*p & 15];
        }
    }
    dst[*used] = '\0';
    return true;
}

static bool append_kv(char *dst, size_t cap, size_t *used,
                      const char *key, const char *val, bool first)
{
    size_t klen = strlen(key);
    if (*used + (first ? 0 : 1) + klen + 2 > cap) return false;
    if (!first) dst[(*used)++] = '&';
    memcpy(dst + *used, key, klen);
    *used += klen;
    dst[(*used)++] = '=';
    dst[*used] = '\0';
    return append_url_encoded(dst, cap, used, val);
}

bool air_mijia_build_enc_form(const char *uri,
                              const char *ssecurity_b64,
                              const char *nonce_b64,
                              const char *json_data,
                              char *out_form, size_t out_cap)
{
    if (!uri || !ssecurity_b64 || !nonce_b64 || !json_data || !out_form || out_cap < 128)
        return false;

    char signed_nonce[64];
    if (!air_mijia_signed_nonce(ssecurity_b64, nonce_b64, signed_nonce, sizeof(signed_nonce)))
        return false;

    uint8_t key[32];
    size_t key_len = 0;
    if (mbedtls_base64_decode(key, sizeof(key), &key_len,
                              (const unsigned char *)signed_nonce, strlen(signed_nonce)) != 0)
        return false;

    /* 1) rc4_hash__ = SHA1_B64("POST&<uri>&data=<json>&<signed_nonce>") */
    size_t data_kv_cap = strlen(json_data) + 8;
    char *data_kv = malloc(data_kv_cap);
    if (!data_kv) { memset(key, 0, sizeof(key)); return false; }
    snprintf(data_kv, data_kv_cap, "data=%s", json_data);

    char rc4_hash_plain[40];
    const char *pre_parts[4] = {"POST", uri, data_kv, signed_nonce};
    bool ok = sha1_b64_parts(pre_parts, 4, rc4_hash_plain, sizeof(rc4_hash_plain));
    free(data_kv);
    if (!ok) { memset(key, 0, sizeof(key)); return false; }

    /* 2) RC4-encrypt data and rc4_hash__ */
    size_t enc_data_cap = ((strlen(json_data) + 2) / 3) * 4 + 8;
    char *enc_data = malloc(enc_data_cap);
    char enc_hash[64];
    if (!enc_data) { memset(key, 0, sizeof(key)); return false; }

    ok = rc4_encrypt_b64(key, key_len, json_data, enc_data, enc_data_cap) &&
         rc4_encrypt_b64(key, key_len, rc4_hash_plain, enc_hash, sizeof(enc_hash));
    memset(key, 0, sizeof(key));
    if (!ok) { free(enc_data); return false; }

    /* 3) signature = SHA1_B64("POST&<uri>&data=<enc_data>&rc4_hash__=<enc_hash>&<signed_nonce>") */
    size_t ed_kv_cap = strlen(enc_data) + 8;
    char *ed_kv = malloc(ed_kv_cap);
    char eh_kv[80];
    if (!ed_kv) { free(enc_data); return false; }
    snprintf(ed_kv, ed_kv_cap, "data=%s", enc_data);
    snprintf(eh_kv, sizeof(eh_kv), "rc4_hash__=%s", enc_hash);

    char sig[40];
    const char *post_parts[5] = {"POST", uri, ed_kv, eh_kv, signed_nonce};
    ok = sha1_b64_parts(post_parts, 5, sig, sizeof(sig));
    free(ed_kv);

    /* 4) Assemble URL-encoded form body */
    size_t used = 0;
    if (ok) {
        ok = append_kv(out_form, out_cap, &used, "data", enc_data, true) &&
             append_kv(out_form, out_cap, &used, "rc4_hash__", enc_hash, false) &&
             append_kv(out_form, out_cap, &used, "signature", sig, false) &&
             append_kv(out_form, out_cap, &used, "ssecurity", ssecurity_b64, false) &&
             append_kv(out_form, out_cap, &used, "_nonce", nonce_b64, false);
    }
    free(enc_data);
    return ok;
}

static int b64_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Base64 decoder that is explicitly safe when dst == src (in-place). */
static bool b64_decode_safe(uint8_t *dst, size_t dst_cap, size_t *out_len,
                            const char *src, size_t src_len)
{
    size_t di = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < src_len; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t') {
            if (c == '=') break;
            continue;
        }
        int v = b64_val(c);
        if (v < 0) return false;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (di >= dst_cap) return false;
            dst[di++] = (uint8_t)((acc >> bits) & 0xffu);
        }
    }
    *out_len = di;
    return true;
}

bool air_mijia_decrypt_response(const char *ssecurity_b64,
                                const char *nonce_b64,
                                const char *b64_payload,
                                char *out, size_t out_cap,
                                size_t *out_len)
{
    if (!ssecurity_b64 || !nonce_b64 || !b64_payload || !out || out_cap < 2)
        return false;

    char signed_nonce[64];
    if (!air_mijia_signed_nonce(ssecurity_b64, nonce_b64, signed_nonce, sizeof(signed_nonce)))
        return false;

    uint8_t key[32];
    size_t key_len = 0;
    if (mbedtls_base64_decode(key, sizeof(key), &key_len,
                              (const unsigned char *)signed_nonce, strlen(signed_nonce)) != 0)
        return false;

    size_t decoded_len = 0;
    if (!b64_decode_safe((uint8_t *)out, out_cap - 1, &decoded_len,
                         b64_payload, strlen(b64_payload))) {
        memset(key, 0, sizeof(key));
        return false;
    }

    air_mijia_rc4_crypt(key, key_len, (uint8_t *)out, decoded_len);
    memset(key, 0, sizeof(key));
    out[decoded_len] = '\0';
    if (out_len) *out_len = decoded_len;
    return true;
}
