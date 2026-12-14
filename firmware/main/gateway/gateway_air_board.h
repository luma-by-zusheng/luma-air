#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"
#include "gateway_registry_policy.h"

typedef void (*gateway_air_board_event_fn)(unsigned key, unsigned gesture);
esp_err_t gateway_air_board_start(const char *id, gateway_air_board_event_fn emit);
bool gateway_air_board_identity(gateway_air_t *out);
cJSON *gateway_air_board_actions(void);
const char *gateway_air_board_set_actions(const cJSON *input);
bool gateway_air_board_relay_enabled(void);
esp_err_t gateway_air_board_set_relay(bool enabled);
