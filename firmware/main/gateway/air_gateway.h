#pragma once

#include "air_config.h"

/* Enter unified BLE Gateway mode on Luma Air Rev 1 PCB.
 * Called early from app_main() when cfg->gateway_mode is true.
 * Never returns; remote-controller tasks (Mijia/HA/personal LED) are never started. */
void air_gateway_run(air_config_t *cfg);
