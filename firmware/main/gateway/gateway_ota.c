#include "gateway_ota.h"
#include "air_diag.h"
#include "air_ota_online.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "gateway_ota";
static atomic_bool updating;
static int64_t pending_since_us;

static esp_err_t error_json(httpd_req_t *r, const char *status, const char *body)
{
    httpd_resp_set_status(r, status);
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, body);
}

static const char *state_name(const esp_partition_t *partition)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(partition, &state) != ESP_OK) return "undefined";
    switch (state) {
    case ESP_OTA_IMG_VALID: return "valid";
    case ESP_OTA_IMG_PENDING_VERIFY: return "pending-verify";
    case ESP_OTA_IMG_INVALID: return "invalid";
    case ESP_OTA_IMG_ABORTED: return "aborted";
    case ESP_OTA_IMG_NEW: return "new";
    default: return "undefined";
    }
}

esp_err_t gateway_ota_get(httpd_req_t *r)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    const esp_app_desc_t *app = esp_app_get_description();
    if (!running || !app)
        return error_json(r, "500 Internal Server Error", "{\"error\":\"partition_unavailable\"}");
    air_ota_online_status_t online = {0};
    air_ota_online_status(&online);
    cJSON *j = cJSON_CreateObject();
    if (!j) return error_json(r, "500 Internal Server Error", "{\"error\":\"memory\"}");
    cJSON_AddStringToObject(j, "project", app->project_name);
    cJSON_AddStringToObject(j, "version", app->version);
    cJSON_AddStringToObject(j, "running", running->label);
    cJSON_AddStringToObject(j, "state", state_name(running));
    cJSON_AddStringToObject(j, "update_slot", next ? next->label : "");
    cJSON_AddNumberToObject(j, "update_bytes", (double)(next ? next->size : 0));
    cJSON_AddBoolToObject(j, "busy", atomic_load(&updating) || air_ota_online_busy());
    cJSON_AddBoolToObject(j, "token_required", false);
    cJSON_AddStringToObject(j, "manifest_url", AIR_OTA_MANIFEST_URL);
    cJSON_AddNumberToObject(j, "partition_schema", air_ota_partition_schema());
    cJSON_AddBoolToObject(j, "partition_upgrade_needed", !air_diag_using_partition());
    cJSON_AddStringToObject(j, "log_storage", air_diag_using_partition() ? "flash" : "nvs");
    cJSON *on = cJSON_AddObjectToObject(j, "online");
    if (on) {
        cJSON_AddStringToObject(on, "state", online.state);
        cJSON_AddNumberToObject(on, "progress", online.progress);
        cJSON_AddNumberToObject(on, "downloaded", online.downloaded);
        cJSON_AddNumberToObject(on, "total", online.total);
        cJSON_AddStringToObject(on, "target_version", online.target_version);
        cJSON_AddStringToObject(on, "error", online.error);
        cJSON_AddBoolToObject(on, "requires_usb", online.requires_usb);
        cJSON_AddStringToObject(on, "usb_reason", online.usb_reason);
        cJSON_AddStringToObject(on, "usb_url", online.usb_url);
    }
    char *text = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!text) return error_json(r, "500 Internal Server Error", "{\"error\":\"memory\"}");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(r, text);
    cJSON_free(text);
    return err;
}

esp_err_t gateway_ota_post(httpd_req_t *r)
{
    char confirm[16], type[48];
    if (httpd_req_get_hdr_value_str(r, "X-Luma-Ota-Confirm", confirm, sizeof(confirm)) != ESP_OK ||
        strcmp(confirm, "apply") ||
        httpd_req_get_hdr_value_str(r, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strcmp(type, "application/octet-stream"))
        return error_json(r, "400 Bad Request", "{\"error\":\"expected_binary_and_confirmation\"}");
    if (air_ota_online_busy() || atomic_exchange(&updating, true))
        return error_json(r, "409 Conflict", "{\"error\":\"ota_busy\"}");
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    size_t size = (size_t)r->content_len;
    if (!next || !size || size < 0x10000 || size > next->size) {
        atomic_store(&updating, false);
        return error_json(r, "413 Payload Too Large",
            "{\"error\":\"当前固件无法通过 Wi-Fi OTA 完整刷入（分区容量或分区表不匹配），请连接 USB 并下载最新固件刷入\",\"requires_usb\":true}");
    }
    uint8_t *chunk = malloc(4096);
    if (!chunk) {
        atomic_store(&updating, false);
        return error_json(r, "500 Internal Server Error", "{\"error\":\"memory\"}");
    }
    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(next, size, &handle);
    size_t received = 0;
    unsigned timeouts = 0;
    if (err == ESP_OK) {
        while (received < size) {
            int want = size - received < 4096 ? (int)(size - received) : 4096;
            int n = httpd_req_recv(r, (char *)chunk, want);
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                if (++timeouts < 6) continue;
                err = ESP_ERR_TIMEOUT;
                break;
            }
            if (n <= 0) { err = ESP_FAIL; break; }
            timeouts = 0;
            err = esp_ota_write(handle, chunk, (size_t)n);
            if (err != ESP_OK) break;
            received += (size_t)n;
        }
        if (err == ESP_OK) err = esp_ota_end(handle);
        else esp_ota_abort(handle);
    }
    free(chunk);
    if (err == ESP_OK) {
        esp_app_desc_t candidate;
        err = esp_ota_get_partition_description(next, &candidate);
        if (err == ESP_OK && strcmp(candidate.project_name, AIR_OTA_PROJECT_NAME) != 0)
            err = ESP_ERR_OTA_VALIDATE_FAILED;
    }
    if (err == ESP_OK) err = esp_ota_set_boot_partition(next);
    atomic_store(&updating, false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA failure after %u/%u bytes: %s",
                 (unsigned)received, (unsigned)size, esp_err_to_name(err));
        if (err == ESP_ERR_INVALID_SIZE || err == ESP_ERR_OTA_PARTITION_CONFLICT) {
            return error_json(r, "400 Bad Request",
                "{\"error\":\"当前固件无法通过 Wi-Fi OTA 完整刷入（分区容量或分区表不匹配），请连接 USB 并下载最新固件刷入\",\"requires_usb\":true}");
        }
        return error_json(r, "400 Bad Request", "{\"error\":\"image_rejected_or_transfer_failed\"}");
    }
    ESP_LOGI(TAG, "Verified OTA payload (%u bytes) -> %s; rebooting",
             (unsigned)received, next->label);
    esp_err_t response = error_json(r, "200 OK", "{\"ok\":true,\"reboot\":true}");
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_restart();
    return response;
}

void gateway_ota_health_poll(bool wifi, bool mqtt_ok_or_unconfigured, bool ble)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (!running ||
        esp_ota_get_state_partition(running, &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) return;
    if (!pending_since_us) pending_since_us = esp_timer_get_time();
    /* Confirm image once BLE + Wi-Fi (+ MQTT if configured) are healthy, OR
       after 15 s if running cleanly in setup hotspot mode without credentials. */
    if ((wifi && mqtt_ok_or_unconfigured && ble) ||
        (ble && (esp_timer_get_time() - pending_since_us > 15000000LL))) {
        if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK)
            ESP_LOGI(TAG, "New unified image confirmed in gateway mode");
    } else if (esp_timer_get_time() - pending_since_us > 120000000LL) {
        ESP_LOGE(TAG, "New image health timeout: requesting rollback");
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
}
