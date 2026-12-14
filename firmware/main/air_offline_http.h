#pragma once
#include "esp_http_server.h"
/* Callers MUST enforce their existing LAN/origin/authentication policy. */
esp_err_t air_offline_http_get(httpd_req_t *request);
esp_err_t air_offline_http_post(httpd_req_t *request);
