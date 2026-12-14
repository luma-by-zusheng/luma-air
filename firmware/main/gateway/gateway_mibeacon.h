#pragma once
#include "cJSON.h"
#include "esp_err.h"
#include "host/ble_gap.h"
esp_err_t gateway_mibeacon_init(void);
void gateway_mibeacon_observe(const struct ble_gap_disc_desc *advertisement);
void gateway_mibeacon_poll_tick(void);
void gateway_mibeacon_gatt_result(const uint8_t mac[6], bool battery_valid, uint8_t battery,
                                  bool voltage_valid, uint16_t millivolts, int error);
cJSON *gateway_mibeacon_status(void);
const char *gateway_mibeacon_configure(const cJSON *document);
void gateway_mibeacon_publish(const char *gateway_id,bool force,bool (*publish)(const char *,const char *));
