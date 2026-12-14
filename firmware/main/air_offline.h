#pragma once
#include <stdbool.h>
#include "cJSON.h"
#include "esp_err.h"

typedef enum {
    /* No write was issued: it is safe for the caller to choose its cloud path. */
    OFFLINE_NOT_HANDLED,
    OFFLINE_CONFIRMED,
    /* A write may have executed: never replay this event on a second path. */
    OFFLINE_UNCERTAIN,
    OFFLINE_BUSY
} air_offline_result_t;

esp_err_t air_offline_init(void);
bool air_offline_ready(void);
bool air_offline_supports(const char *actions);
const char *air_offline_save(const cJSON *document);
air_offline_result_t air_offline_execute(const char *actions, bool read_only);
cJSON *air_offline_status(void);
