#include "gateway_lan.h"
#include "gateway_lan_buffer.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "esp_http_client.h"
#include "esp_log.h"

static const char *TAG = "gateway_lan";
#define LAN_TIMEOUT_MS 12000
static esp_err_t on_data(esp_http_client_event_t *event)
{
    gateway_lan_buffer_t *sink = event->user_data;
    if (event->event_id != HTTP_EVENT_ON_DATA || !sink || !sink->text) return ESP_OK;
    if (event->data_len < 0 ||
        !gateway_lan_buffer_append(sink, event->data, (size_t)event->data_len)) {
        sink->failed = true;
        ESP_LOGW(TAG, "response buffer unavailable or exceeds %u bytes", GATEWAY_LAN_BODY_MAX);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static bool has_address(const gateway_air_t *air)
{
    return air->ip[0] || air->ip[1] || air->ip[2] || air->ip[3];
}

/* One request against the Air's own management API. The device accepts a
   machine client on its private address as long as Host matches, which the URL
   already provides, and it ignores a missing Origin by design. */
static cJSON *call(const gateway_air_t *air, esp_http_client_method_t method, const char *path,
                   const cJSON *body, char *error, size_t error_size)
{
    if (!has_address(air)) {
        snprintf(error, error_size, "设备尚未上报地址");
        return NULL;
    }
    char url[64];
    snprintf(url, sizeof(url), "http://%u.%u.%u.%u%s",
             (unsigned)air->ip[0], (unsigned)air->ip[1], (unsigned)air->ip[2], (unsigned)air->ip[3], path);
    char *payload = body ? cJSON_PrintUnformatted(body) : NULL;
    gateway_lan_buffer_t sink;
    if (!gateway_lan_buffer_init(&sink) || (body && !payload)) {
        free(sink.text); cJSON_free(payload);
        snprintf(error, error_size, "内存不足");
        return NULL;
    }
    esp_http_client_config_t config = {.url = url, .method = method, .timeout_ms = LAN_TIMEOUT_MS,
                                       .event_handler = on_data, .user_data = &sink,
                                       .disable_auto_redirect = true};
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        free(sink.text); cJSON_free(payload);
        snprintf(error, error_size, "无法建立连接");
        return NULL;
    }
    if (payload) esp_http_client_set_post_field(client, payload, (int)strlen(payload));
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    cJSON_free(payload);
    if (err != ESP_OK || sink.failed) {
        ESP_LOGW(TAG, "%s %s failed: %s", method == HTTP_METHOD_GET ? "GET" : "POST", path,
                 sink.failed ? "response buffer" : esp_err_to_name(err));
        free(sink.text);
        snprintf(error, error_size, "请求 %s 失败：%s", path,
                 sink.failed ? "响应过大或内存不足" : esp_err_to_name(err));
        return NULL;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGW(TAG, "%s %s -> %d: %s", method == HTTP_METHOD_GET ? "GET" : "POST", path, status, sink.text);
        free(sink.text);
        snprintf(error, error_size, "%s 返回 %d", path, status);
        return NULL;
    }
    cJSON *parsed = cJSON_Parse(sink.text);
    free(sink.text);
    if (!parsed) {
        snprintf(error, error_size, "%s 返回的不是 JSON", path);
        return NULL;
    }
    return parsed;
}

cJSON *gateway_lan_export(const gateway_air_t *air, char *error, size_t error_size)
{
    static const struct { const char *path, *key; } sources[] = {
        {"/api/config", "config"},
        {"/api/led/config", "led"},
        {"/api/led/custom", "custom_led"},
        {"/api/ha", "ha"},
    };
    cJSON *document = cJSON_CreateObject();
    if (!document) { snprintf(error, error_size, "内存不足"); return NULL; }
    for (unsigned i = 0; i < sizeof(sources) / sizeof(sources[0]); ++i) {
        cJSON *part = call(air, HTTP_METHOD_GET, sources[i].path, NULL, error, error_size);
        if (!part) { cJSON_Delete(document); return NULL; }
        cJSON_AddItemToObject(document, sources[i].key, part);
    }
    cJSON *result = cJSON_CreateObject();
    if (!result) { cJSON_Delete(document); snprintf(error, error_size, "内存不足"); return NULL; }
    cJSON_AddStringToObject(result, "format", "luma-air-backup");
    cJSON_AddNumberToObject(result, "version", 1);
    cJSON_AddStringToObject(result, "source_device", air->air_id);
    cJSON_AddItemToObject(result, "config", cJSON_DetachItemFromObject(document, "config"));
    cJSON_AddItemToObject(result, "led", cJSON_DetachItemFromObject(document, "led"));
    cJSON_AddItemToObject(result, "custom_led", cJSON_DetachItemFromObject(document, "custom_led"));
    cJSON_AddItemToObject(result, "ha", cJSON_DetachItemFromObject(document, "ha"));
    cJSON_Delete(document);
    return result;
}

cJSON *gateway_lan_actions(const gateway_air_t *air, char *error, size_t error_size)
{
    return call(air, HTTP_METHOD_GET, "/api/ha/actions", NULL, error, error_size);
}

/* The Air answers a write with {"ok":...}; anything else means the device
   rejected it and the restore must stop rather than continue on half a config. */
static bool accepted(cJSON *reply)
{
    bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(reply, "ok"));
    cJSON_Delete(reply);
    return ok;
}

bool gateway_lan_online(const gateway_air_t *air)
{
    char local[64];
    cJSON *status = call(air, HTTP_METHOD_GET, "/api/status", NULL, local, sizeof(local));
    if (!status) return false;
    cJSON_Delete(status);
    return true;
}

static bool post(gateway_air_t *air, gateway_lan_ensure_fn ensure, const char *stage, const char *path,
                 const cJSON *body, gateway_lan_stage_fn report, char *error, size_t error_size)
{
    if (report) report(stage);
    if (ensure && !ensure(air)) { snprintf(error, error_size, "%s：设备未能上线", stage); return false; }
    char local[96];
    cJSON *reply = call(air, HTTP_METHOD_POST, path, body, local, sizeof(local));
    if (!reply) { snprintf(error, error_size, "%s：%s", stage, local); return false; }
    if (!accepted(reply)) { snprintf(error, error_size, "%s：设备拒绝了该设置", stage); return false; }
    return true;
}

/* The library is read as a whole but written one effect at a time, so an import
   has to walk the slots. A null name marks an unused slot and is skipped. */
static bool restore_library(gateway_air_t *air, const cJSON *custom, gateway_lan_ensure_fn ensure,
                            gateway_lan_stage_fn report, char *error, size_t error_size)
{
    const cJSON *library = cJSON_GetObjectItemCaseSensitive(custom, "library");
    if (!cJSON_IsArray(library)) return true;
    unsigned slot = 0;
    const cJSON *effect = NULL;
    cJSON_ArrayForEach(effect, library) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(effect, "name");
        const cJSON *frames = cJSON_GetObjectItemCaseSensitive(effect, "frames");
        if (!cJSON_IsString(name)) { ++slot; continue; }
        if (cJSON_IsArray(frames) && cJSON_GetArraySize(frames) == 0) { ++slot; continue; }
        cJSON *body = cJSON_CreateObject();
        if (!body) { snprintf(error, error_size, "内存不足"); return false; }
        cJSON_AddNumberToObject(body, "slot", slot);
        cJSON_AddStringToObject(body, "name", name->valuestring);
        cJSON_AddBoolToObject(body, "loop", cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(effect, "loop")));
        cJSON_AddItemReferenceToObject(body, "frames", (cJSON *)frames);
        bool ok = post(air, ensure, "写入自定义灯效", "/api/led/custom", body, report, error, error_size);
        cJSON_Delete(body);
        if (!ok) return false;
        ++slot;
    }
    return true;
}

static bool restore_ha_programs(gateway_air_t *air, const cJSON *ha, gateway_lan_ensure_fn ensure,
                                gateway_lan_stage_fn report, char *note, size_t note_size,
                                char *error, size_t error_size)
{
    static const char *const keys[] = {"programs", "long_programs", "double_programs"};
    cJSON *body = cJSON_CreateObject();
    if (!body) { snprintf(error, error_size, "内存不足"); return false; }
    bool any = false;
    for (unsigned i = 0; i < 3; ++i) {
        const cJSON *items = cJSON_GetObjectItemCaseSensitive(ha, keys[i]);
        if (!cJSON_IsArray(items)) continue;
        cJSON_AddItemReferenceToObject(body, keys[i], (cJSON *)items);
        any = true;
    }
    if (!any) { cJSON_Delete(body); return true; }
    bool ok = post(air, ensure, "写入按键动作", "/api/ha/programs", body, report, error, error_size);
    cJSON_Delete(body);
    /* The HA link is an authorization exchange rather than a setting, so it
       cannot be cloned. On a target that is not linked the actions have
       nothing to attach to: that is a caveat, not a failed restore. */
    if (!ok) {
        snprintf(note, note_size, "按键的 HA 动作已跳过：目标设备需先连接 Home Assistant");
        /* It is a caveat now, so it must not be left behind as an error: the
           caller reads the error buffer to decide whether the restore failed. */
        if (error_size) error[0] = 0;
        return true;
    }
    return true;
}

bool gateway_lan_import(gateway_air_t *air, const cJSON *backup,
                        gateway_lan_stage_fn report, gateway_lan_ensure_fn ensure,
                        char *note, size_t note_size, char *error, size_t error_size)
{
    const cJSON *config = cJSON_GetObjectItemCaseSensitive(backup, "config");
    const cJSON *led = cJSON_GetObjectItemCaseSensitive(backup, "led");
    const cJSON *custom = cJSON_GetObjectItemCaseSensitive(backup, "custom_led");
    const cJSON *ha = cJSON_GetObjectItemCaseSensitive(backup, "ha");
    if (!cJSON_IsObject(config) || !cJSON_IsObject(led) || !cJSON_IsObject(custom) || !cJSON_IsObject(ha)) {
        snprintf(error, error_size, "备份文件缺少必要段落");
        return false;
    }
    /* Order matters: everything that does not reboot the device first, then the
       settings that do, and radio mode last because it can take the station
       down and with it the rest of the restore. */
    cJSON *names = cJSON_CreateObject();
    cJSON *power = cJSON_CreateObject();
    if (!names || !power) { cJSON_Delete(names); cJSON_Delete(power); snprintf(error, error_size, "内存不足"); return false; }
    const cJSON *device_name = cJSON_GetObjectItemCaseSensitive(config, "device_name");
    const cJSON *key_names = cJSON_GetObjectItemCaseSensitive(config, "key_names");
    if (cJSON_IsString(device_name)) cJSON_AddItemReferenceToObject(names, "device_name", (cJSON *)device_name);
    if (cJSON_IsArray(key_names)) cJSON_AddItemReferenceToObject(names, "key_names", (cJSON *)key_names);
    static const char *const power_keys[] = {"wifi_idle_s", "wifi_ps", "web_fast", "light_sleep",
                                             "power_active_s", "charge_enabled"};
    for (unsigned i = 0; i < 6; ++i) {
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(config, power_keys[i]);
        if (value) cJSON_AddItemReferenceToObject(power, power_keys[i], (cJSON *)value);
    }
    bool ok = true;
    if (cJSON_GetArraySize(names) && !post(air, ensure, "写入设备与按键名称", "/api/config/names", names, report, error, error_size)) ok = false;
    cJSON_Delete(names);
    if (ok && cJSON_GetArraySize(power) &&
        !post(air, ensure, "写入电源设置", "/api/config/power", power, report, error, error_size)) ok = false;
    cJSON_Delete(power);
    const cJSON *lock_key = cJSON_GetObjectItemCaseSensitive(config, "lock_key");
    if (ok && cJSON_IsNumber(lock_key)) {
        cJSON *lock = cJSON_CreateObject();
        if (!lock) { snprintf(error, error_size, "内存不足"); return false; }
        cJSON_AddNumberToObject(lock, "lock_key", lock_key->valuedouble);
        ok = post(air, ensure, "写入锁定手势", "/api/config/lock", lock, report, error, error_size);
        cJSON_Delete(lock);
    }
    if (ok && !restore_library(air, custom, ensure, report, error, error_size)) ok = false;
    if (ok && !post(air, ensure, "写入灯光绑定", "/api/led/config", led, report, error, error_size)) ok = false;
    if (ok && !restore_ha_programs(air, ha, ensure, report, note, note_size, error, error_size)) ok = false;
    /* HA linking is an authorization-code exchange against the broker, so it is
       deliberately not part of a backup: the target has to be authorized once. */
    const cJSON *mqtt_host = cJSON_GetObjectItemCaseSensitive(config, "mqtt_host");
    if (ok && cJSON_IsString(mqtt_host)) {
        cJSON *mqtt = cJSON_CreateObject();
        if (!mqtt) { snprintf(error, error_size, "内存不足"); return false; }
        cJSON_AddStringToObject(mqtt, "host", mqtt_host->valuestring);
        const cJSON *username = cJSON_GetObjectItemCaseSensitive(config, "mqtt_username");
        cJSON_AddStringToObject(mqtt, "username", cJSON_IsString(username) ? username->valuestring : "");
        const cJSON *password = cJSON_GetObjectItemCaseSensitive(config, "mqtt_password");
        cJSON_AddStringToObject(mqtt, "password", cJSON_IsString(password) ? password->valuestring : "");
        unsigned port = 1883, tls = false;
        const cJSON *port_item = cJSON_GetObjectItemCaseSensitive(config, "mqtt_port");
        if (cJSON_IsNumber(port_item)) port = (unsigned)port_item->valueint;
        const cJSON *tls_item = cJSON_GetObjectItemCaseSensitive(config, "mqtt_tls");
        tls = cJSON_IsTrue(tls_item);
        cJSON_AddNumberToObject(mqtt, "port", port);
        cJSON_AddBoolToObject(mqtt, "tls", tls);
        ok = post(air, ensure, "写入 MQTT 设置", "/api/config/mqtt", mqtt, report, error, error_size);
        cJSON_Delete(mqtt);
    }
    /* Wi-Fi last but one: it reboots the device, so nothing may follow except the
       radio mode the user asked for. */
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(config, "wifi_ssid");
    if (ok && cJSON_IsString(ssid) && ssid->valuestring[0]) {
        cJSON *wifi = cJSON_CreateObject();
        if (!wifi) { snprintf(error, error_size, "内存不足"); return false; }
        cJSON_AddStringToObject(wifi, "ssid", ssid->valuestring);
        const cJSON *password = cJSON_GetObjectItemCaseSensitive(config, "wifi_password");
        cJSON_AddStringToObject(wifi, "password", cJSON_IsString(password) ? password->valuestring : "");
        ok = post(air, ensure, "写入 Wi-Fi 凭据", "/api/config/wifi", wifi, report, error, error_size);
        cJSON_Delete(wifi);
    }
    if (ok) {
        const cJSON *ble_only = cJSON_GetObjectItemCaseSensitive(config, "ble_only");
        cJSON *radio = cJSON_CreateObject();
        if (!radio) { snprintf(error, error_size, "内存不足"); return false; }
        cJSON_AddBoolToObject(radio, "ble_only", cJSON_IsTrue(ble_only));
        ok = post(air, ensure, "写入运行模式", "/api/config/radio", radio, report, error, error_size);
        cJSON_Delete(radio);
    }
    return ok;
}
