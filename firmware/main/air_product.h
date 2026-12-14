#pragma once
#include <stdbool.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#ifndef CONFIG_LUMA_WIFI_PRODUCT
#define CONFIG_LUMA_WIFI_PRODUCT 0
#endif
#include "esp_err.h"
#ifdef ESP_PLATFORM
#include "esp_http_server.h"
#else
typedef struct httpd_req httpd_req_t;
#endif
esp_err_t air_product_init(void);
/* Only product namespaces are erased, preserving OTA/firmware and airbatt
 * calibration. Interrupted resets resume from a durable NVS marker on boot. */
esp_err_t air_product_resume_factory_reset(void);
esp_err_t air_product_factory_reset(void);
bool air_product_setup_complete(void);
esp_err_t air_product_finish_setup(void);
/* Product-only owner token. HTTP pairing is restricted to the setup AP;
 * physical key 2 hold 3s opens AP recovery, outer keys 1+3 hold 2s opens BLE. */
bool air_product_authorized(httpd_req_t *request);
bool air_product_pairable(httpd_req_t *request);
const char *air_product_owner_token(void);
void air_product_open_pairing(void);
bool air_product_ble_pairing_allowed(void);
