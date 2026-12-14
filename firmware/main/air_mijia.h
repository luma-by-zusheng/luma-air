#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "air_event_policy.h"

#define AIR_MIJIA_PROGRAM_CAP 1025

esp_err_t air_mijia_load(void);
esp_err_t air_mijia_start(void);
bool air_mijia_linked(void);
const char *air_mijia_state(void);
bool air_mijia_double_configured(int key_index);
bool air_mijia_queue_key(int key_index, air_key_gesture_t gesture, uint32_t feedback);

/* Async QR-code login session (never blocks httpd). */
esp_err_t air_mijia_qr_start(char *reason, size_t reason_cap);
void air_mijia_qr_status_json(char *out, size_t out_cap);
esp_err_t air_mijia_logout(void);

/* Status + configured key programs JSON body (caller frees with cJSON_free). */
char *air_mijia_json_body(void);

/* Save key programs for short/long/double gestures. */
esp_err_t air_mijia_set_programs(const char *const programs[3],
                                 const char *const long_programs[3],
                                 const char *const double_programs[3]);

/* On-demand search + pagination of Mi Home manual scenes and light/switch devices.
 * Allocates the output JSON only AFTER any HTTPS refresh finishes (caller frees with cJSON_free). */
esp_err_t air_mijia_search_targets(const char *query, unsigned offset, bool refresh,
                                   char **out_json);
