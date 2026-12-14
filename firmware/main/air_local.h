#pragma once
#include "cJSON.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
esp_err_t air_local_start(void);
/* Returns whether this short key belongs to LAN, including queue failures.
 * The caller MUST NOT dispatch the same press to HA/MQTT when true. */
bool air_local_queue_key(int key, bool *queued, uint32_t feedback);
cJSON *air_local_status(void);
/* Validate and read-only probe before committing one slot. NULL on success. */
const char *air_local_save(const cJSON *json);
esp_err_t air_local_discover(void);
bool air_local_owns_key(int key);
cJSON *air_local_discovered(void);
