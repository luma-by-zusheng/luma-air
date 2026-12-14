#include "gateway_protocol.h"

unsigned gateway_sequence_missing(uint8_t previous, uint8_t current, bool *resync)
{
    unsigned delta = (uint8_t)(current - previous);
    if (resync) *resync = delta > 32;
    return delta >= 2 && delta <= 32 ? delta - 1 : 0;
}
#include <string.h>

const char *gateway_gesture(uint8_t event)
{
    switch (event) {
    case 1: return "short";
    case 2: return "double";
    case 4: return "long";
    default: return NULL;
    }
}

gateway_route_t gateway_route_select(bool mqtt_first, bool lan_available, bool mqtt_available)
{
    if (mqtt_first && mqtt_available) return GATEWAY_ROUTE_MQTT;
    if (lan_available) return GATEWAY_ROUTE_LAN;
    if (mqtt_available) return GATEWAY_ROUTE_MQTT;
    return GATEWAY_ROUTE_NONE;
}

bool gateway_event_live(uint64_t received_ms, uint64_t now_ms, int64_t expires_at,
                        int64_t wall_now, unsigned received_epoch, unsigned current_epoch)
{
    return received_epoch == current_epoch && now_ms >= received_ms &&
        now_ms - received_ms < 5000 && wall_now < expires_at && expires_at <= wall_now + 6;
}

bool gateway_parse_service(const uint8_t *data, size_t size, gateway_buttons_t *out)
{
    /* UUID little-endian, info=0x44, packet ID, then three ordered buttons.
       Reject other layouts/encryption rather than assigning a wrong key. */
    if (!data || !out || size != 11 || data[0] != 0xd2 || data[1] != 0xfc ||
        data[2] != 0x44 || data[3] != 0 || data[5] != 0x3a ||
        data[7] != 0x3a || data[9] != 0x3a) return false;
    gateway_buttons_t result = {.packet_id = data[4]};
    for (unsigned i = 0; i < 3; ++i) {
        result.buttons[i] = data[6 + i * 2];
        if (result.buttons[i] && !gateway_gesture(result.buttons[i])) return false;
    }
    *out = result;
    return true;
}

bool gateway_parse_advertisement(const uint8_t *data, size_t size, gateway_buttons_t *out)
{
    if (!data || !out) return false;
    gateway_buttons_t result = {0};
    bool found = false;
    for (size_t offset = 0; offset < size;) {
        size_t length = data[offset++];
        if (!length) break;
        if (length > size - offset) return false;
        if (data[offset] == 0x16 && length >= 3 &&
            data[offset + 1] == 0xd2 && data[offset + 2] == 0xfc) {
            if (found || !gateway_parse_service(data + offset + 1, length - 1, &result)) return false;
            found = true;
        }
        offset += length;
    }
    if (found) *out = result;
    return found;
}

bool gateway_accept(gateway_seen_t seen[8], unsigned *cursor,
                    const gateway_buttons_t *packet, uint64_t now_ms)
{
    for (unsigned i = 0; i < 8; ++i) {
        if (seen[i].valid && now_ms >= seen[i].first_ms &&
            now_ms - seen[i].first_ms < 1500 &&
            seen[i].packet.packet_id == packet->packet_id &&
            !memcmp(seen[i].packet.buttons, packet->buttons, sizeof(packet->buttons))) return false;
    }
    seen[*cursor % 8] = (gateway_seen_t){.valid = true, .packet = *packet, .first_ms = now_ms};
    *cursor = (*cursor + 1) % 8;
    return true;
}

uint8_t gateway_crc8(const uint8_t *data, size_t size)
{
    uint8_t crc = 0xff;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (uint8_t)((crc & 0x80) ? (crc << 1) ^ 0x31 : crc << 1);
    }
    return crc;
}

bool gateway_sht40(const uint8_t data[6], float *temperature, float *humidity)
{
    if (!data || !temperature || !humidity || gateway_crc8(data, 2) != data[2] ||
        gateway_crc8(data + 3, 2) != data[5]) return false;
    *temperature = -45.0f + 175.0f * ((data[0] << 8) | data[1]) / 65535.0f;
    float rh = -6.0f + 125.0f * ((data[3] << 8) | data[4]) / 65535.0f;
    *humidity = rh < 0 ? 0 : rh > 100 ? 100 : rh;
    return true;
}
