#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define AIR_WIFI_SSID_CAP 33
#define AIR_WIFI_PASSWORD_CAP 65
#define AIR_MQTT_HOST_CAP 129
#define AIR_MQTT_USERNAME_CAP 65
#define AIR_MQTT_PASSWORD_CAP 129
#define AIR_NAME_CAP 65

typedef struct {
    char wifi_ssid[AIR_WIFI_SSID_CAP];
    char wifi_password[AIR_WIFI_PASSWORD_CAP];
    char mqtt_host[AIR_MQTT_HOST_CAP];
    char mqtt_username[AIR_MQTT_USERNAME_CAP];
    char mqtt_password[AIR_MQTT_PASSWORD_CAP];
    uint16_t mqtt_port;
    bool mqtt_tls;
    bool ble_only;
    bool ble_telemetry;   // keep BLE status/gateway advertising active in Wi-Fi mode
    bool gateway_mode;    // boot as Luma BLE Gateway instead of remote controller
    char device_name[AIR_NAME_CAP];
    char key_names[3][AIR_NAME_CAP];
    uint32_t wifi_idle_s; // 0 stays online; otherwise 15..86400 seconds
    uint8_t wifi_ps;      // air_wifi_ps_t, applied while idle
    bool web_fast;        // drop Wi-Fi power save while the device is in use
    bool light_sleep;     // allow automatic light sleep while idle
    bool charge_enabled;  // drive TP4056 CE high; the user can turn charging off
    uint32_t power_active_s; // "in use" grace after the last interaction, 5..600
} air_config_t;

esp_err_t air_config_load(air_config_t *out);
esp_err_t air_config_save(const air_config_t *config);
esp_err_t air_config_save_radio(bool ble_only);
esp_err_t air_config_save_role(bool gateway_mode);
bool air_config_has_wifi(const air_config_t *config);
bool air_config_has_mqtt(const air_config_t *config);
