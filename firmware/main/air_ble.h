#pragma once
#include <stdint.h>
#include <stddef.h>

#include <stdbool.h>
#include "esp_err.h"
#include "air_event_policy.h"

/* Lightweight telemetry carried by the status advertisement. The main loop
   publishes it; the advertisement task only formats it. */
typedef struct {
    uint8_t battery;  /* percent 0..100, 0xFF when unknown */
    uint8_t mode;     /* LUMA_MODE_* */
    uint8_t wifi;     /* LUMA_WIFI_* */
    uint8_t ip[4];    /* network order, zero unless wifi is LUMA_WIFI_READY */
    uint8_t flags;    /* LUMA_TELEMETRY_FLAG_* */
    uint8_t led_mode; /* visible LED pattern id (0=off, >0=active pattern/charger mode) */
} air_ble_telemetry_t;

esp_err_t air_ble_start(void);
esp_err_t air_ble_stop(void);
bool air_ble_queue_key(unsigned key, air_key_gesture_t gesture, uint32_t feedback);
void air_ble_set_telemetry(const air_ble_telemetry_t *telemetry);
bool air_ble_ready(void);
bool air_ble_started(void);
void air_ble_address(char *out, size_t size);
unsigned air_ble_broadcasts(void);
unsigned air_ble_failures(void);
