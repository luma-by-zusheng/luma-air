#pragma once
#include "cJSON.h"

/* Read-only runtime health; never contains network passwords or OTA keys. */
cJSON *gateway_health_json(void);
