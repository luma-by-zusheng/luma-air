#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "gateway_registry_policy.h"

/* NVS is a read-only *replica* of Air's action table. There are no editable
   actions on the Gateway. Unavailable/invalid cache is explicitly reported. */
void gateway_actions_init(void);
bool gateway_actions_sync(const gateway_air_t *air, char *error, size_t error_capacity);
/* Output is the JSON array of at most 6 verified HA actions. An empty array
   is a configured no-op; false means cache unavailable and legacy fallback. */
bool gateway_actions_get(const gateway_air_t *air, unsigned key, unsigned gesture,
                         char *json, size_t capacity, char revision[9]);
bool gateway_actions_status(const gateway_air_t *air, char revision[9]);
void gateway_actions_sync_result(const gateway_air_t *air, bool ok, const char *reason);
void gateway_actions_health(const gateway_air_t *air, char state[16], char reason[72]);
bool gateway_actions_validate(const cJSON *ha);
#if GATEWAY_AIR_BOARD
/* The board's own keys have their own editable map, separate from replicas of
   remote Air devices. The caller supplies and validates this board's identity. */
bool gateway_actions_store(const gateway_air_t *air, const cJSON *doc,
                           char *error, size_t error_capacity);
cJSON *gateway_actions_document(const gateway_air_t *air);
#endif
