#pragma once
#include "air_event_policy.h"
#include "esp_err.h"
esp_err_t air_offline_keys_start(void);
/* Minimum unused bytes on the automatic LAN worker, or zero if unavailable. */
uint32_t air_offline_key_stack_free_min(void);
bool air_offline_key_supported(unsigned key,air_key_gesture_t gesture);
/* Returns whether the automatic local worker owns this key. */
bool air_offline_queue_key(unsigned key,air_key_gesture_t gesture,uint32_t feedback,bool *queued);
