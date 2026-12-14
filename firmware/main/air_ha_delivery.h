#pragma once
#include "air_ha.h"
#include <string.h>

/* One action snapshot, without the other eight lists or the UI catalogue. */
typedef struct {
    char url[AIR_HA_URL_CAP];
    char webhook_id[AIR_HA_WEBHOOK_CAP];
    char scene[AIR_HA_SCENE_CAP];
    char actions[AIR_HA_PROGRAM_CAP];
} air_ha_delivery_t;

static inline bool air_ha_delivery_snapshot(air_ha_delivery_t *out,
        const air_ha_config_t *source, unsigned key, air_key_gesture_t gesture)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!source || key >= 3 || gesture < AIR_KEY_SHORT || gesture > AIR_KEY_DOUBLE)
        return false;
    memcpy(out->url, source->url, sizeof(out->url));
    memcpy(out->webhook_id, source->webhook_id, sizeof(out->webhook_id));
    memcpy(out->scene, source->scenes[key], sizeof(out->scene));
    const char *actions = gesture == AIR_KEY_LONG ? source->long_programs[key]
        : gesture == AIR_KEY_DOUBLE ? source->double_programs[key] : source->programs[key];
    memcpy(out->actions, actions, sizeof(out->actions));
    return true;
}
