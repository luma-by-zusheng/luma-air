/* luma_miio.c — classic miIO transport packet core (see luma_miio.h). */

#include "luma_miio.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "luma_miio_crypto.h"

static uint16_t miio_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8u) | (uint16_t)p[1]);
}

static uint32_t miio_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) |
           ((uint32_t)p[2] << 8u) | (uint32_t)p[3];
}

static void miio_store_be32(uint8_t *p, const uint32_t value)
{
    p[0] = (uint8_t)((value >> 24u) & 0xffu);
    p[1] = (uint8_t)((value >> 16u) & 0xffu);
    p[2] = (uint8_t)((value >> 8u) & 0xffu);
    p[3] = (uint8_t)(value & 0xffu);
}

bool luma_miio_hello_request_build(uint8_t out[LUMA_MIIO_HEADER_BYTES])
{
    if (out == NULL) {
        return false;
    }
    out[0] = 0x21u;
    out[1] = 0x31u;
    out[2] = 0x00u;
    out[3] = 0x20u;
    memset(&out[4], 0xff, 28u);
    return true;
}

bool luma_miio_packet_parse(const uint8_t *buf, size_t len,
                            luma_miio_header_t *header,
                            const uint8_t **payload, size_t *payload_len)
{
    if (buf == NULL || header == NULL || len < LUMA_MIIO_HEADER_BYTES) {
        return false;
    }
    if (buf[0] != 0x21u || buf[1] != 0x31u) {
        return false;
    }
    const uint16_t total = miio_be16(&buf[2]);
    if ((size_t)total != len) {
        return false;
    }
    header->length = total;
    header->unknown = miio_be32(&buf[4]);
    header->device_id = miio_be32(&buf[8]);
    header->stamp = miio_be32(&buf[12]);
    if (payload != NULL) {
        *payload = &buf[LUMA_MIIO_HEADER_BYTES];
    }
    if (payload_len != NULL) {
        *payload_len = (size_t)total - LUMA_MIIO_HEADER_BYTES;
    }
    return true;
}

bool luma_miio_packet_verify_checksum(const uint8_t *buf, size_t len,
                                      const uint8_t token[LUMA_MIIO_TOKEN_BYTES])
{
    if (buf == NULL || token == NULL || len < LUMA_MIIO_HEADER_BYTES) {
        return false;
    }
    if (len == LUMA_MIIO_HEADER_BYTES) {
        return true; /* handshake: checksum field is opaque */
    }
    if (miio_be16(&buf[2]) != len) {
        return false;
    }
    luma_md5_ctx_t ctx;
    uint8_t digest[LUMA_MD5_DIGEST_BYTES];
    luma_md5_init(&ctx);
    luma_md5_update(&ctx, buf, 16u);
    luma_md5_update(&ctx, token, LUMA_MIIO_TOKEN_BYTES);
    luma_md5_update(&ctx, &buf[LUMA_MIIO_HEADER_BYTES],
                    len - LUMA_MIIO_HEADER_BYTES);
    luma_md5_final(&ctx, digest);
    return memcmp(digest, &buf[16], LUMA_MD5_DIGEST_BYTES) == 0;
}

bool luma_miio_key_iv(const uint8_t token[LUMA_MIIO_TOKEN_BYTES],
                      uint8_t key[LUMA_MIIO_TOKEN_BYTES],
                      uint8_t iv[LUMA_MIIO_TOKEN_BYTES])
{
    if (token == NULL || key == NULL || iv == NULL) {
        return false;
    }
    luma_md5(token, LUMA_MIIO_TOKEN_BYTES, key);
    uint8_t key_and_token[LUMA_MIIO_TOKEN_BYTES * 2u];
    memcpy(key_and_token, key, LUMA_MIIO_TOKEN_BYTES);
    memcpy(&key_and_token[LUMA_MIIO_TOKEN_BYTES], token, LUMA_MIIO_TOKEN_BYTES);
    luma_md5(key_and_token, sizeof(key_and_token), iv);
    memset(key_and_token, 0, sizeof(key_and_token));
    return true;
}

bool luma_miio_payload_encrypt(const uint8_t *plaintext, size_t plaintext_len,
                               const uint8_t token[LUMA_MIIO_TOKEN_BYTES],
                               uint8_t *out, size_t out_cap, size_t *out_len)
{
    if (plaintext == NULL || token == NULL || out == NULL || out_len == NULL) {
        return false;
    }
    /* json + NUL terminator, then PKCS#7 to the next block boundary. */
    if (plaintext_len > SIZE_MAX - 17u) return false;
    const size_t terminated = plaintext_len + 1u;
    const size_t padded = (terminated / 16u + 1u) * 16u;
    if (padded > out_cap) {
        return false;
    }
    uint8_t key[16u];
    uint8_t iv[16u];
    luma_miio_key_iv(token, key, iv);
    uint8_t chain[16u];
    memcpy(chain, iv, 16u);
    for (size_t off = 0u; off < padded; off += 16u) {
        uint8_t block_buf[16u];
        for (unsigned i = 0u; i < 16u; i++) {
            const size_t idx = off + i;
            uint8_t byte;
            if (idx < plaintext_len) {
                byte = plaintext[idx];
            } else if (idx == plaintext_len) {
                byte = 0x00u; /* reference terminator */
            } else {
                const size_t pad_len = padded - terminated;
                byte = (uint8_t)pad_len; /* PKCS#7 */
            }
            block_buf[i] = (uint8_t)(byte ^ chain[i]);
        }
        luma_aes128_encrypt_block(key, block_buf, &out[off]);
        memcpy(chain, &out[off], 16u);
    }
    memset(key, 0, sizeof(key));
    memset(iv, 0, sizeof(iv));
    *out_len = padded;
    return true;
}

bool luma_miio_payload_decrypt(const uint8_t *ciphertext, size_t ciphertext_len,
                               const uint8_t token[LUMA_MIIO_TOKEN_BYTES],
                               uint8_t *out, size_t out_cap, size_t *out_len)
{
    if (ciphertext == NULL || token == NULL || out == NULL || out_len == NULL) {
        return false;
    }
    if (ciphertext_len == 0u || (ciphertext_len % 16u) != 0u ||
        ciphertext_len > out_cap) {
        return false;
    }
    uint8_t key[16u];
    uint8_t iv[16u];
    luma_miio_key_iv(token, key, iv);
    if (ciphertext_len > out_cap) {
        return false;
    }
    uint8_t chain[16u];
    memcpy(chain, iv, 16u);
    /* Decrypt in place into out: the caller's buffer doubles as the CBC
     * sink, so the worker task never carries a second full-size scratch. */
    for (size_t off = 0u; off < ciphertext_len; off += 16u) {
        uint8_t block[16u];
        memcpy(block, &ciphertext[off], 16u);
        uint8_t plain[16u];
        luma_aes128_decrypt_block(key, block, plain);
        for (unsigned i = 0u; i < 16u; i++) {
            out[off + i] = (uint8_t)(plain[i] ^ chain[i]);
        }
        memcpy(chain, block, 16u);
    }
    memset(key, 0, sizeof(key));
    memset(iv, 0, sizeof(iv));
    /* Validate + strip PKCS#7. */
    const uint8_t pad = out[ciphertext_len - 1u];
    if (pad < 1u || pad > 16u) {
        return false;
    }
    for (unsigned i = 0u; i < pad; i++) {
        if (out[ciphertext_len - 1u - i] != pad) {
            return false;
        }
    }
    size_t plain_len = ciphertext_len - pad;
    /* Reference client rstrips trailing NULs (device-side zero padding). */
    while (plain_len > 0u && out[plain_len - 1u] == 0x00u) {
        plain_len--;
    }
    if (plain_len + 1u > out_cap) {
        return false;
    }
    out[plain_len] = '\0';
    *out_len = plain_len;
    return true;
}

/* ------------------------------------------------------------------ */
/* Request JSON builders (byte-compatible with the reference client)   */
/* ------------------------------------------------------------------ */

bool luma_miio_build_get_properties(uint32_t id,
                                    const luma_miio_prop_ref_t *props,
                                    size_t count,
                                    char *json, size_t cap)
{
    if (props == NULL || count == 0u || count > LUMA_MIIO_RESPONSE_ENTRIES ||
        json == NULL) {
        return false;
    }
    int n = snprintf(json, cap,
                     "{\"id\": %lu, \"method\": \"get_properties\", "
                     "\"params\": [",
                     (unsigned long)id);
    if (n < 0 || (size_t)n >= cap) {
        return false;
    }
    for (size_t i = 0u; i < count; i++) {
        int m = snprintf(&json[n], cap - (size_t)n,
                         "{\"did\": \"%u-%u\", \"siid\": %u, \"piid\": %u}%s",
                         props[i].siid, props[i].piid,
                         props[i].siid, props[i].piid,
                         i + 1u < count ? ", " : "");
        if (m < 0 || (size_t)m >= cap - (size_t)n) {
            return false;
        }
        n += m;
    }
    n += snprintf(&json[n], cap - (size_t)n, "]}");
    if (n < 0 || (size_t)n >= cap) {
        return false;
    }
    return true;
}

bool luma_miio_build_set_properties(uint32_t id,
                                    const luma_miio_prop_value_t *props,
                                    size_t count,
                                    char *json, size_t cap)
{
    if (props == NULL || count == 0u || count > LUMA_MIIO_RESPONSE_ENTRIES ||
        json == NULL) {
        return false;
    }
    int n = snprintf(json, cap,
                     "{\"id\": %lu, \"method\": \"set_properties\", "
                     "\"params\": [",
                     (unsigned long)id);
    if (n < 0 || (size_t)n >= cap) {
        return false;
    }
    for (size_t i = 0u; i < count; i++) {
        int m;
        if (props[i].type == LUMA_MIIO_VALUE_BOOL) {
            m = snprintf(&json[n], cap - (size_t)n,
                         "{\"did\": \"set-%u-%u\", \"siid\": %u, \"piid\": %u, "
                         "\"value\": %s}%s",
                         props[i].siid, props[i].piid,
                         props[i].siid, props[i].piid,
                         props[i].value != 0 ? "true" : "false",
                         i + 1u < count ? ", " : "");
        } else {
            m = snprintf(&json[n], cap - (size_t)n,
                         "{\"did\": \"set-%u-%u\", \"siid\": %u, \"piid\": %u, "
                         "\"value\": %ld}%s",
                         props[i].siid, props[i].piid,
                         props[i].siid, props[i].piid,
                         (long)props[i].value,
                         i + 1u < count ? ", " : "");
        }
        if (m < 0 || (size_t)m >= cap - (size_t)n) {
            return false;
        }
        n += m;
    }
    n += snprintf(&json[n], cap - (size_t)n, "]}");
    if (n < 0 || (size_t)n >= cap) {
        return false;
    }
    return true;
}

bool luma_miio_command_packet_build(uint32_t device_id, uint32_t stamp,
                                    const uint8_t token[LUMA_MIIO_TOKEN_BYTES],
                                    const char *json,
                                    uint8_t *out, size_t out_cap,
                                    size_t *out_len)
{
    if (token == NULL || json == NULL || out == NULL || out_len == NULL) {
        return false;
    }
    const size_t json_len = strlen(json);
    const size_t terminated = json_len + 1u;
    const size_t padded = (terminated / 16u + 1u) * 16u;
    if (LUMA_MIIO_HEADER_BYTES + padded > out_cap) {
        return false;
    }
    uint8_t key[16u];
    uint8_t iv[16u];
    luma_miio_key_iv(token, key, iv);
    uint8_t chain[16u];
    memcpy(chain, iv, 16u);
    for (size_t off = 0u; off < padded; off += 16u) {
        uint8_t block[16u];
        for (unsigned i = 0u; i < 16u; i++) {
            const size_t idx = off + i;
            uint8_t byte;
            if (idx < json_len) {
                byte = (uint8_t)json[idx];
            } else if (idx == json_len) {
                byte = 0x00u;
            } else {
                byte = (uint8_t)(padded - terminated);
            }
            block[i] = (uint8_t)(byte ^ chain[i]);
        }
        luma_aes128_encrypt_block(key, block, &out[LUMA_MIIO_HEADER_BYTES + off]);
        memcpy(chain, &out[LUMA_MIIO_HEADER_BYTES + off], 16u);
    }
    memset(key, 0, sizeof(key));
    memset(iv, 0, sizeof(iv));

    out[0] = 0x21u;
    out[1] = 0x31u;
    out[2] = (uint8_t)(((LUMA_MIIO_HEADER_BYTES + padded) >> 8) & 0xffu);
    out[3] = (uint8_t)((LUMA_MIIO_HEADER_BYTES + padded) & 0xffu);
    out[4] = 0u;
    out[5] = 0u;
    out[6] = 0u;
    out[7] = 0u;
    miio_store_be32(&out[8], device_id);
    miio_store_be32(&out[12], stamp);
    luma_md5_ctx_t ctx;
    luma_md5_init(&ctx);
    luma_md5_update(&ctx, out, 16u);
    luma_md5_update(&ctx, token, LUMA_MIIO_TOKEN_BYTES);
    luma_md5_update(&ctx, &out[LUMA_MIIO_HEADER_BYTES], padded);
    luma_md5_final(&ctx, &out[16]);
    *out_len = LUMA_MIIO_HEADER_BYTES + padded;
    return true;
}

/* ------------------------------------------------------------------ */
/* Response parsing (bounded cJSON)                                    */
/* ------------------------------------------------------------------ */

static bool response_entry(const cJSON *item,
                           luma_miio_response_entry_t *entry)
{
    memset(entry, 0, sizeof(*entry));
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(item, "code");
    if (!cJSON_IsNumber(code)) {
        return false;
    }
    entry->code = (int32_t)code->valuedouble;
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(item, "value");
    if (cJSON_IsNumber(value)) {
        entry->has_value = true;
        entry->value = (int32_t)value->valuedouble;
    } else if (cJSON_IsBool(value)) {
        entry->has_value = true;
        entry->value = cJSON_IsTrue(value) ? 1 : 0;
    }
    return true;
}

bool luma_miio_response_parse(const char *json, luma_miio_response_t *out)
{
    if (json == NULL || out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_Parse(json);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (cJSON_IsNumber(id)) {
        out->id = (int64_t)id->valuedouble;
    }
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
    if (cJSON_IsObject(error)) {
        out->is_error = true;
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(error, "code");
        if (cJSON_IsNumber(code)) {
            out->error_code = (int32_t)code->valuedouble;
        }
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(error, "message");
        if (cJSON_IsString(message) && message->valuestring != NULL) {
            strncpy(out->error_message, message->valuestring,
                    sizeof(out->error_message) - 1u);
        }
        cJSON_Delete(root);
        return true;
    }
    const cJSON *result = cJSON_GetObjectItemCaseSensitive(root, "result");
    if (cJSON_IsArray(result)) {
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, result) {
            if (out->entry_count >= LUMA_MIIO_RESPONSE_ENTRIES) {
                break; /* bounded: our batches never exceed the cap */
            }
            if (cJSON_IsObject(item) &&
                response_entry(item,
                               &out->entries[out->entry_count])) {
                out->entry_count++;
            }
        }
    }
    cJSON_Delete(root);
    return true;
}
