#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "air_config.h"

/* Product-only, versioned GATT commissioning. Not the personal BLE control
 * service: paired products run Wi-Fi only after their next boot. */
esp_err_t air_ble_setup_start(void);
/* Runs on the main housekeeping task, not inside the NimBLE host callbacks. */
bool air_ble_setup_poll(air_config_t *config);
bool air_ble_setup_connected(void);
void air_ble_setup_diagnostics(char *out, size_t capacity);
