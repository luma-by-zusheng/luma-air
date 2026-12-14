#pragma once
#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"

/* Local-network-only gateway OTA. Access policy is enforced by manager. */
esp_err_t gateway_ota_get(httpd_req_t *req);
esp_err_t gateway_ota_post(httpd_req_t *req);
/* Only confirm a new image once all core radio functions are healthy. */
void gateway_ota_health_poll(bool wifi, bool mqtt, bool ble);
