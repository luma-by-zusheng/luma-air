#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct { bool temperature_valid,humidity_valid,battery_valid; int16_t temperature; uint16_t humidity; uint8_t battery; uint32_t counter; } gateway_mibeacon_value_t;
/* Input starts at frame control (FE95 UUID already removed); MAC is BLE LE
 * address order. Only the enrolled LYWSD03MMC model is accepted in this release. */
bool gateway_mibeacon_decode(const uint8_t *frame,size_t size,const uint8_t mac_le[6],
                             const uint8_t key[16],gateway_mibeacon_value_t *out);
/* LYWSD03MMC vendor characteristics: raw device-reported percentage and the
 * five-byte temperature/humidity/voltage reading. No percentage is estimated. */
bool gateway_mibeacon_gatt_battery(const uint8_t *data, size_t size, uint8_t *percent);
bool gateway_mibeacon_gatt_voltage(const uint8_t *data, size_t size, uint16_t *millivolts);
