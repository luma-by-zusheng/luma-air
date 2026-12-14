#pragma once

#include <stdbool.h>
#include <stdint.h>

/* 96 half-hour observations: 48 hours retained, even across power cycles.
   Times use the battery trend's persistent minute clock (not necessarily UTC). */
#define AIR_DIAG_POINTS 96u
#define AIR_DIAG_INTERVAL_MS 1800000u
#define AIR_DIAG_BLE_MODE    0x01u
#define AIR_DIAG_USB         0x02u
#define AIR_DIAG_TIME_UNCERTAIN 0x04u

typedef struct {
    uint32_t minute;
    int16_t battery_mv;
    uint8_t soc;
    uint8_t voltage_soc;
    uint8_t charge_state;
    uint8_t flags;
    uint16_t auto_sleep_s;   /* ACTUAL time in Light Sleep, from IDF callback */
    uint16_t eligible_s;     /* policy allowed sleep, not proof of sleeping */
    uint16_t led_lock_s;     /* approximate PM lock occupancy */
    uint16_t wifi_on_s;
    uint16_t usb_s;
    uint16_t key_events;
    uint16_t ble_events;
    uint16_t ble_failures;
} air_diag_point_t;

typedef struct {
    uint32_t now_ms;
    uint32_t minute;
    int battery_mv;
    int soc;
    int voltage_soc;
    uint8_t charge_state;
    bool radio_ble;
    bool usb_connected;
    bool uncertain_time;
    bool sleep_eligible;
    bool led_locked;
    bool wifi_on;
    uint32_t actual_sleep_ms; /* monotonic accumulated counter, wraps naturally */
    uint32_t keys_total;
    uint32_t ble_events;
    uint32_t ble_failures;
} air_diag_input_t;

void air_diag_init(void);
void air_diag_poll(const air_diag_input_t *input);
unsigned air_diag_count(void);
bool air_diag_get(unsigned oldest_index, air_diag_point_t *out);
