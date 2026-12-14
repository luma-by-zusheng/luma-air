#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "air_config.h"
#include "air_event_policy.h"

void air_mqtt_poll(const air_config_t *config);
bool air_mqtt_connected(void);
bool air_mqtt_started(void);
bool air_mqtt_publish_key(int key_index, air_key_gesture_t gesture, uint32_t feedback);
const char *air_mqtt_event_topic(void);
const char *air_mqtt_state(void);

void air_mqtt_pause(void);
void air_mqtt_stop(void);
