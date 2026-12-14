#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "air_event_policy.h"

#define AIR_HA_URL_CAP 161
#define AIR_HA_WEBHOOK_CAP 129
#define AIR_HA_SCENE_CAP 97
#define AIR_HA_OPTIONS_CAP 2049
#define AIR_HA_PROGRAM_CAP 1025
#define AIR_HA_LAN_NAME_CAP 64
/* The LAN scan stores at most this many devices, so one render covers a scan. */
#define AIR_HA_LAN_MAX 16

typedef struct {
    char url[AIR_HA_URL_CAP];
    char webhook_id[AIR_HA_WEBHOOK_CAP];
    char scenes[3][AIR_HA_SCENE_CAP];
    char available_scenes[AIR_HA_OPTIONS_CAP];
    char programs[3][AIR_HA_PROGRAM_CAP];
    /* Long-press action lists, same shape as programs. Empty means "no local
       long press": the gesture falls back to the legacy fire_event so
       automations written against the button event keep working. */
    char long_programs[3][AIR_HA_PROGRAM_CAP];
    /* Double-tap action lists. Empty means the double tap is not recognised
       at all, so the two taps stay two ordinary short presses. */
    char double_programs[3][AIR_HA_PROGRAM_CAP];
} air_ha_config_t;

esp_err_t air_ha_load(void);
esp_err_t air_ha_start(void);
/* Drop any pooled HTTP connection after Wi-Fi is suspended. The keep-alive
 * socket is otherwise stale on the next wake and makes the first command
 * ambiguous: HA may have executed it even though the device lost the reply. */
void air_ha_network_pause(void);
void air_ha_get_config(air_ha_config_t *out);
/* Stable content hash of the authoritative key-to-action assignments.
   Lighting bindings and radio settings deliberately do not change it. */
uint32_t air_ha_actions_revision(void);
/* Canonical JSON action array for a configured key/gesture. Empty is a no-op;
   returns false on malformed configuration or an insufficient output buffer. */
bool air_ha_action_list(unsigned key, air_key_gesture_t gesture, char *out, size_t capacity);
/* Read just one UI field under the HA configuration lock. This avoids an
   ~11KB heap allocation merely to render /api/ha on Wi-Fi+MQTT. */
typedef enum {
    AIR_HA_UI_URL, AIR_HA_UI_SCENE, AIR_HA_UI_PROGRAM,
    AIR_HA_UI_LONG_PROGRAM, AIR_HA_UI_DOUBLE_PROGRAM, AIR_HA_UI_OPTIONS
} air_ha_ui_field_t;
bool air_ha_ui_field(air_ha_ui_field_t field, unsigned key, char *out, size_t capacity);
bool air_ha_linked(void);
const char *air_ha_state(void);
uint32_t air_ha_events_sent(void);
uint32_t air_ha_events_failed(void);
uint32_t air_ha_last_action_ms(void);
uint32_t air_ha_last_event_ms(void);
uint32_t air_ha_last_total_ms(void);
/* Read-only USB diagnostic: elapsed time of an in-flight background sync. */
uint32_t air_ha_sync_busy_ms(void);
bool air_ha_queue_key(int key_index, air_key_gesture_t gesture, uint32_t feedback);
esp_err_t air_ha_link(const char *url, const char *code, const char *client_id,
                      char *reason, size_t reason_capacity);
esp_err_t air_ha_set_scenes(const char *const scenes[3]);
esp_err_t air_ha_set_long_programs(const char *const programs[3]);
esp_err_t air_ha_set_double_programs(const char *const programs[3]);
/* Whether this key has a double-tap action list. The scan task only spends
   the extra double-tap window on keys that do. */
bool air_ha_double_configured(int key_index);
esp_err_t air_ha_restore_registration(const char *url, const char *webhook_id);
esp_err_t air_ha_refresh_targets(void);
/* Product edition: query only a small page of HA entities through the saved
 * mobile_app webhook. No persistent access token or unbounded NVS catalogue. */
esp_err_t air_ha_search_targets(const char *query, unsigned offset,
                                char *out, size_t capacity);
/* Ask HA what these miIO device IDs are called in its device registry, replacing
 * the cached names. NULL when the cache was refreshed, otherwise a short reason
 * for the LAN panel to show next to the scan result. */
const char *air_ha_sync_lan_names(const uint32_t *dids, size_t count);
/* Cached HA name for one miIO ID; false when HA has no device using it. */
bool air_ha_lan_name(uint32_t did, char *out, size_t capacity);
esp_err_t air_ha_set_programs(const char *const programs[3]);
air_route_t air_ha_route(void);
esp_err_t air_ha_set_route(air_route_t route);
uint32_t air_ha_events_expired(void);
