#include "air_config.h"
#include "air_dev_config.h"
#include "air_power_policy.h"
#include "air_product.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "nvs.h"

#define AIR_CONFIG_MAGIC 0x41495231u

// Keep the original NVS blob layout so an app-only update preserves provisioning.
typedef struct {
    char wifi_ssid[AIR_WIFI_SSID_CAP];
    char wifi_password[AIR_WIFI_PASSWORD_CAP];
    char mqtt_host[AIR_MQTT_HOST_CAP];
    char mqtt_username[AIR_MQTT_USERNAME_CAP];
    char mqtt_password[AIR_MQTT_PASSWORD_CAP];
    uint16_t mqtt_port;
} air_config_v1_t;

typedef struct {
    uint32_t magic;
    air_config_v1_t config;
} stored_config_t;

_Static_assert(offsetof(air_config_t, mqtt_tls) == sizeof(air_config_v1_t),
               "NVS v1 fields must stay unchanged");

bool air_config_has_wifi(const air_config_t *config)
{
    return config != NULL && config->wifi_ssid[0] != '\0';
}

bool air_config_has_mqtt(const air_config_t *config)
{
    return config != NULL && config->mqtt_host[0] != '\0';
}

esp_err_t air_config_load(air_config_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->mqtt_port = 1883;
    air_power_config_t power = air_power_config_default();
    out->wifi_ps = power.wifi_ps;
    out->web_fast = power.web_fast;
    out->light_sleep = power.light_sleep;
    out->power_active_s = AIR_POWER_ACTIVE_GRACE_MS / 1000u;
    /* Charging defaults to on: the charger terminates its own cycle, and CE is
       the only path that ever replenishes the pack. A pre-existing NVS blob has
       no key for this, so the default is also the migration path. */
    out->charge_enabled = true;
    strcpy(out->device_name, "Luma Air");
    memcpy(out->wifi_ssid, AIR_DEV_WIFI_SSID, sizeof(AIR_DEV_WIFI_SSID));
    memcpy(out->wifi_password, AIR_DEV_WIFI_PASSWORD, sizeof(AIR_DEV_WIFI_PASSWORD));
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airuser", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    stored_config_t stored = {0};
    size_t size = sizeof(stored);
    err = nvs_get_blob(handle, "settings", &stored, &size);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    if (err == ESP_OK) {
        if (size != sizeof(stored) || stored.magic != AIR_CONFIG_MAGIC) {
            nvs_close(handle);
            return ESP_ERR_INVALID_VERSION;
        }
        stored.config.wifi_ssid[AIR_WIFI_SSID_CAP - 1] = '\0';
        stored.config.wifi_password[AIR_WIFI_PASSWORD_CAP - 1] = '\0';
        stored.config.mqtt_host[AIR_MQTT_HOST_CAP - 1] = '\0';
        stored.config.mqtt_username[AIR_MQTT_USERNAME_CAP - 1] = '\0';
        stored.config.mqtt_password[AIR_MQTT_PASSWORD_CAP - 1] = '\0';
        if (stored.config.mqtt_port == 0) { nvs_close(handle); return ESP_ERR_INVALID_ARG; }
        memcpy(out, &stored.config, sizeof(stored.config));
    }
    uint8_t tls = 0;
    err = nvs_get_u8(handle, "mqtt_tls", &tls);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    uint8_t ble_only = 0;
    err = nvs_get_u8(handle, "ble_only", &ble_only);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    uint8_t ble_telem = 0;
    err = nvs_get_u8(handle, "ble_telem", &ble_telem);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    uint8_t gw_mode = 0;
    err = nvs_get_u8(handle, "gw_mode", &gw_mode);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    const char *name_keys[] = {"device_name", "key_name_1", "key_name_2", "key_name_3"};
    char *names[] = {out->device_name, out->key_names[0], out->key_names[1], out->key_names[2]};
    for (int i = 0; i < 4; ++i) {
        size_t capacity = AIR_NAME_CAP;
        err = nvs_get_str(handle, name_keys[i], names[i], &capacity);
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    }
    err = nvs_get_u32(handle, "wifi_idle_s", &out->wifi_idle_s);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    if (out->wifi_idle_s && (out->wifi_idle_s < 15 || out->wifi_idle_s > 86400)) out->wifi_idle_s = 0;
    /* Power policy is stored per key, next to mqtt_tls, so the provisioning
       blob above stays byte-compatible with older firmware. */
    uint8_t wifi_ps = 0, web_fast = 0, light_sleep = 0;
    err = nvs_get_u8(handle, "wifi_ps", &wifi_ps);
    if (err == ESP_OK) out->wifi_ps = air_wifi_ps_clamp(wifi_ps);
    else if (err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    err = nvs_get_u8(handle, "web_fast", &web_fast);
    if (err == ESP_OK) out->web_fast = web_fast != 0;
    else if (err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    err = nvs_get_u8(handle, "light_sleep", &light_sleep);
    if (err == ESP_OK) out->light_sleep = light_sleep != 0;
    else if (err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    uint32_t power_active_s = 0;
    err = nvs_get_u32(handle, "pwr_active_s", &power_active_s);
    if (err == ESP_OK && power_active_s >= AIR_POWER_ACTIVE_MIN_S &&
        power_active_s <= AIR_POWER_ACTIVE_MAX_S) out->power_active_s = power_active_s;
    else if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    uint8_t charge_en = 1;
    err = nvs_get_u8(handle, "charge_en", &charge_en);
    if (err == ESP_OK) out->charge_enabled = charge_en != 0;
    else if (err != ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return err; }
    nvs_close(handle);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    out->mqtt_tls = tls != 0;
    out->ble_only = ble_only == 1;
    out->ble_telemetry = ble_telem == 1;
    out->gateway_mode = gw_mode == 1;
    /* Local dev fallback only; never replace saved credentials or BLE mode,
       and never persist defaults just by booting. */
    if (!out->wifi_ssid[0]) {
        memcpy(out->wifi_ssid, AIR_DEV_WIFI_SSID, sizeof(AIR_DEV_WIFI_SSID));
        memcpy(out->wifi_password, AIR_DEV_WIFI_PASSWORD, sizeof(AIR_DEV_WIFI_PASSWORD));
    }
    return ESP_OK;
}

esp_err_t air_config_save(const air_config_t *config)
{
    if (config == NULL) return ESP_ERR_INVALID_ARG;
    stored_config_t stored = {.magic = AIR_CONFIG_MAGIC};
    memcpy(&stored.config, config, sizeof(stored.config));
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airuser", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, "settings", &stored, sizeof(stored));
    if (err == ESP_OK) err = nvs_set_u8(handle, "mqtt_tls", config->mqtt_tls ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(handle, "ble_only", config->ble_only ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(handle, "ble_telem", config->ble_telemetry ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(handle, "gw_mode", config->gateway_mode ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_str(handle, "device_name", config->device_name);
    if (err == ESP_OK) err = nvs_set_u32(handle, "wifi_idle_s", config->wifi_idle_s);
    if (err == ESP_OK) err = nvs_set_u8(handle, "wifi_ps", air_wifi_ps_clamp(config->wifi_ps));
    if (err == ESP_OK) err = nvs_set_u8(handle, "web_fast", config->web_fast ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(handle, "light_sleep", config->light_sleep ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u32(handle, "pwr_active_s", config->power_active_s);
    if (err == ESP_OK) err = nvs_set_u8(handle, "charge_en", config->charge_enabled ? 1 : 0);
    for (int i = 0; i < 3 && err == ESP_OK; ++i) {
        char key[16]; snprintf(key, sizeof(key), "key_name_%d", i + 1);
        err = nvs_set_str(handle, key, config->key_names[i]);
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    memset(&stored, 0, sizeof(stored));
    return err;
}

esp_err_t air_config_save_radio(bool ble_only)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airuser", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(handle, "ble_only", ble_only ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t air_config_save_role(bool gateway_mode)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airuser", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(handle, "gw_mode", gateway_mode ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}
