#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#include "luma_ble_config.h"
#include "air_local_core.h"

void gateway_local_init(void);
bool gateway_local_owns(const char *air_id, unsigned key, unsigned gesture);
air_local_result_t gateway_local_execute(const char *air_id, unsigned key, unsigned gesture);
cJSON *gateway_local_status(const char *air_id);
/* NULL means saved. An empty token retains the token only for the same DID. */
const char *gateway_local_save(const char *air_id, const cJSON *config);
bool gateway_local_mqtt_first(const char *air_id);
const char *gateway_local_set_priority(const char *air_id, const char *priority);
bool gateway_local_remove(const char *air_id);
