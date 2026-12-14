#pragma once
#include <stdbool.h>
#include "esp_err.h"
struct ble_gap_event;

/* The BLE control plane carries transport state only: it can ask the device to
   bring its station up, and nothing else. Configuration lives on the Wi-Fi
   management surface, so there is no business protocol here and no pairing. */
typedef void (*air_ble_control_fn)(const char *request, char *reply, unsigned capacity);
void air_ble_control_handler(air_ble_control_fn handler);
esp_err_t air_ble_control_init(void);
void air_ble_control_gap(struct ble_gap_event *event);
bool air_ble_control_connected(void);
bool air_ble_control_advertising_allowed(void);
void air_ble_control_name(char out[9]);
