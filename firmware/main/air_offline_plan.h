#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"

#define OFFLINE_DEVICES 8
#define OFFLINE_SCENES 8
#define OFFLINE_STEPS 12
#define OFFLINE_ENTITY 97
#define OFFLINE_SCHEMA 1

typedef struct {
    char entity[OFFLINE_ENTITY], alias[OFFLINE_ENTITY], ip[16];
    uint32_t did;
    uint8_t token[16], siid, power_pi, brightness_pi, temperature_pi;
    uint16_t temperature_min, temperature_max;
} offline_device_t;
/* power: -1 untouched, 0 off, 1 on, 2 toggle. Brightness zero = untouched. */
typedef struct { uint8_t device, brightness; int8_t power; uint16_t kelvin; } offline_step_t;
typedef struct { char entity[OFFLINE_ENTITY]; uint8_t count; offline_step_t steps[OFFLINE_DEVICES]; } offline_scene_t;
typedef struct {
    uint32_t schema;
    char revision[33];
    uint8_t device_count, scene_count;
    offline_device_t devices[OFFLINE_DEVICES];
    offline_scene_t scenes[OFFLINE_SCENES];
} offline_config_t;

/* Parsing is all-or-nothing. No network or persistence is performed here. */
bool offline_config_parse(const cJSON *document, offline_config_t *out);
bool offline_plan(const offline_config_t *config, const cJSON *actions,
                  offline_step_t out[OFFLINE_STEPS], unsigned *count);
