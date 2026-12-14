/* luma_miio.h — classic miIO transport packet core (Issue #46).
 *
 * Framing rules follow the reference implementation byte-for-byte:
 *   header  = magic 0x2131 | total length | unknown 0 | device_id | stamp
 *   checksum = MD5(header[0..16] || token || payload)   (non-hello packets)
 *   payload  = AES-128-CBC(json + 0x00, PKCS#7), key=MD5(token),
 *              iv=MD5(key || token)
 * A 32-byte packet is a handshake; its checksum field is opaque.
 *
 * Request JSON is produced with snprintf so the bytes match the reference
 * client exactly (golden-vector tested). Response parsing uses cJSON and is
 * bounded: every string copy and entry count is capped.
 *
 * This header is transport- and OS-free so the MSVC host suite compiles the
 * same code that runs on ESP-IDF. */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUMA_MIIO_TOKEN_BYTES        16u
#define LUMA_MIIO_HEADER_BYTES       32u
#define LUMA_MIIO_JSON_MAX           256u  /* multi-property batches fit */
#define LUMA_MIIO_PACKET_MAX         320u  /* header + encrypted request */
#define LUMA_MIIO_RESPONSE_MAX       512u
#define LUMA_MIIO_RESPONSE_ENTRIES   4u    /* our batches stay at 1..3 */

/* Handshake request: 0x2131 0x0020 followed by 28 x 0xff (reference bytes). */
bool luma_miio_hello_request_build(uint8_t out[LUMA_MIIO_HEADER_BYTES]);

typedef struct {
    uint16_t length;   /* total packet length including the 32-byte header */
    uint32_t unknown;
    uint32_t device_id;
    uint32_t stamp;    /* device time reference; echo (+1 s) in commands */
} luma_miio_header_t;

/* Parses and bound-checks any packet; payload points into buf. */
bool luma_miio_packet_parse(const uint8_t *buf, size_t len,
                            luma_miio_header_t *header,
                            const uint8_t **payload, size_t *payload_len);

/* MD5(header[0..16] || token || payload). Handshake-sized packets (32 B)
 * carry an opaque checksum field and always verify true. */
bool luma_miio_packet_verify_checksum(const uint8_t *buf, size_t len,
                                      const uint8_t token[LUMA_MIIO_TOKEN_BYTES]);

bool luma_miio_key_iv(const uint8_t token[LUMA_MIIO_TOKEN_BYTES],
                      uint8_t key[LUMA_MIIO_TOKEN_BYTES],
                      uint8_t iv[LUMA_MIIO_TOKEN_BYTES]);

/* json + 0x00, PKCS#7 padded, AES-128-CBC encrypted. */
bool luma_miio_payload_encrypt(const uint8_t *plaintext, size_t plaintext_len,
                               const uint8_t token[LUMA_MIIO_TOKEN_BYTES],
                               uint8_t *out, size_t out_cap, size_t *out_len);

/* Inverse of payload_encrypt: CBC decrypt, validate+strip PKCS#7, strip the
 * trailing 0x00 padding some devices append, NUL-terminate for the parser. */
bool luma_miio_payload_decrypt(const uint8_t *ciphertext, size_t ciphertext_len,
                               const uint8_t token[LUMA_MIIO_TOKEN_BYTES],
                               uint8_t *out, size_t out_cap, size_t *out_len);

typedef struct {
    uint8_t siid;
    uint8_t piid;
} luma_miio_prop_ref_t;

typedef enum {
    LUMA_MIIO_VALUE_INT = 0,
    LUMA_MIIO_VALUE_BOOL,
} luma_miio_value_type_t;

typedef struct {
    uint8_t siid;
    uint8_t piid;
    luma_miio_value_type_t type;
    int32_t value; /* bool transports 0/1 */
} luma_miio_prop_value_t;

/* Byte-compatible with the reference client's json.dumps formatting:
 * {"id": N, "method": "get_properties", "params": [{"did": "2-1", ...}]} */
bool luma_miio_build_get_properties(uint32_t id,
                                    const luma_miio_prop_ref_t *props,
                                    size_t count,
                                    char *json, size_t cap);
bool luma_miio_build_set_properties(uint32_t id,
                                    const luma_miio_prop_value_t *props,
                                    size_t count,
                                    char *json, size_t cap);

/* Full encrypted command packet: header + checksum + ciphertext. */
bool luma_miio_command_packet_build(uint32_t device_id, uint32_t stamp,
                                    const uint8_t token[LUMA_MIIO_TOKEN_BYTES],
                                    const char *json,
                                    uint8_t *out, size_t out_cap,
                                    size_t *out_len);

typedef struct {
    int32_t code;
    bool has_value;   /* int/bool values only; anything else reads as absent */
    int32_t value;    /* bool arrives as 0/1 */
} luma_miio_response_entry_t;

typedef struct {
    int64_t id;
    bool is_error;
    int32_t error_code;
    char error_message[64u];
    size_t entry_count;
    luma_miio_response_entry_t entries[LUMA_MIIO_RESPONSE_ENTRIES];
} luma_miio_response_t;

/* Bounded cJSON parse of a decrypted, NUL-terminated payload. */
bool luma_miio_response_parse(const char *json, luma_miio_response_t *out);

#ifdef __cplusplus
}
#endif
