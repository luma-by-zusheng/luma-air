#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "air_config.h"
#include "esp_err.h"

esp_err_t air_network_start(const air_config_t *config);
void air_network_poll(void);
esp_err_t air_network_open_setup(void);
esp_err_t air_network_close_setup(void);
esp_err_t air_network_configure_wifi(const air_config_t *config);
const char *air_network_join_state(void);
#define AIR_WIFI_SCAN_MAX 20
typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secured;
    bool supported;
} air_wifi_scan_entry_t;
typedef enum { AIR_WIFI_SCAN_IDLE, AIR_WIFI_SCAN_QUEUED, AIR_WIFI_SCAN_RUNNING,
               AIR_WIFI_SCAN_DONE, AIR_WIFI_SCAN_FAILED } air_wifi_scan_state_t;
typedef struct {
    air_wifi_scan_state_t state;
    uint8_t count;
    air_wifi_scan_entry_t networks[AIR_WIFI_SCAN_MAX];
} air_wifi_scan_result_t;
esp_err_t air_network_scan_request(void);
void air_network_scan_result(air_wifi_scan_result_t *out);
/* Brings the station up on demand. Low-power devices keep Wi-Fi off until the
   BLE control plane asks for it; a device with no credentials can only be
   provisioned, so the setup hotspot is what comes up instead. */
esp_err_t air_network_wake(void);
bool air_network_sta_connected(void);
void air_network_get_ip(char *out, size_t capacity);
int air_network_rssi(void);
int air_network_ap_clients(void);
const char *air_network_ap_ssid(void);
const char *air_network_ap_mac(void);
const char *air_network_device_id(void);
bool air_network_work_begin(void);
void air_network_work_end(void);
bool air_network_suspended(void);
bool air_network_setup_active(void);
esp_err_t air_network_suspend(void);
esp_err_t air_network_resume(void);

/* A real response (not merely Wi-Fi association) resets probe failures and
 * cancels deferred recovery. HA HTTP, MQTT and LAN replies qualify; serving
 * the setup AP does not prove that the station data path is healthy. */
void air_network_response_received(void);
typedef struct {
    uint8_t reconnect_failures;
    uint8_t probe_failures;
    bool gateway_verified;
    bool reconnect_pending;
    uint32_t retry_remaining_ms;
} air_network_retry_status_t;
void air_network_retry_status(air_network_retry_status_t *out);

/* Parse an HTTP Date header ("Sun, 28 Dec 2026 02:30:00 GMT") and sync the
 * system wall clock via settimeofday() when SNTP has not synced yet. */
bool air_network_sync_clock_from_http_date(const char *http_date, const char *source);
