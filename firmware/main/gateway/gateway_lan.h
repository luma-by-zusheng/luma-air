#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"
#include "gateway_registry_policy.h"

/* The Air's management surface is its own Wi-Fi REST API. The gateway only
   composes and replays it, so there is no second configuration protocol. */
typedef void (*gateway_lan_stage_fn)(const char *stage);
/* Called before every write. The Air reboots on the settings that change the
   link, so the caller brings it back and refreshes the address. */
typedef bool (*gateway_lan_ensure_fn)(gateway_air_t *air);

/* Reads the whole configuration into one versioned document. Returns NULL and
   fills error on the first failing request. */
cJSON *gateway_lan_export(const gateway_air_t *air, char *error, size_t error_size);

/* Replays a backup onto the Air, in an order that keeps the link alive: the
   settings that reboot the device (Wi-Fi credentials, MQTT, radio mode) come
   last, and radio mode very last, because it can take the station down. */
bool gateway_lan_import(gateway_air_t *air, const cJSON *backup,
                        gateway_lan_stage_fn stage, gateway_lan_ensure_fn ensure,
                        char *note, size_t note_size, char *error, size_t error_size);

/* True when the device answers its own status endpoint. */
bool gateway_lan_online(const gateway_air_t *air);
/* Fetch the Air's authoritative HA action configuration, with no wake/write.
   Caller owns the returned JSON. */
cJSON *gateway_lan_actions(const gateway_air_t *air, char *error, size_t error_size);
