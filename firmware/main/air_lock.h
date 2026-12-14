#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t air_lock_load(void);
unsigned air_lock_key(void); /* 0 disabled, 1..3 solitary 3-second hold */
bool air_lock_active(void);
uint32_t air_lock_epoch(void);
esp_err_t air_lock_configure(unsigned key);
esp_err_t air_lock_toggle(void);
