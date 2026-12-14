#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct { uint8_t packet_id; uint8_t buttons[3]; } gateway_buttons_t;
typedef struct { bool valid; gateway_buttons_t packet; uint64_t first_ms; } gateway_seen_t;

/* Current Air's unencrypted, trigger-based BTHome v2 three-button payload. */
bool gateway_parse_service(const uint8_t *data, size_t size, gateway_buttons_t *out);
bool gateway_parse_advertisement(const uint8_t *data, size_t size, gateway_buttons_t *out);
bool gateway_accept(gateway_seen_t seen[8], unsigned *cursor,
                    const gateway_buttons_t *packet, uint64_t now_ms);
/* Only call for a newly accepted unique event. Sequence jumps <=32 represent
   plausible missing transmissions; larger jumps are treated as a new epoch. */
unsigned gateway_sequence_missing(uint8_t previous, uint8_t current, bool *resync);
uint8_t gateway_crc8(const uint8_t *data, size_t size);
bool gateway_sht40(const uint8_t data[6], float *temperature, float *humidity);
const char *gateway_gesture(uint8_t event);
typedef enum { GATEWAY_ROUTE_NONE, GATEWAY_ROUTE_LAN, GATEWAY_ROUTE_MQTT } gateway_route_t;
/* Availability is evaluated before any command is sent. */
gateway_route_t gateway_route_select(bool mqtt_first, bool lan_available, bool mqtt_available);
bool gateway_event_live(uint64_t received_ms, uint64_t now_ms, int64_t expires_at,
                        int64_t wall_now, unsigned received_epoch, unsigned current_epoch);
