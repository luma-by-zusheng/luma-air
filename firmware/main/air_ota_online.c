#include "air_ota_online.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_battery.h"
#include "air_event.h"
#include "air_network.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"

static const char *TAG = "air_ota_cdn";

#define OTA_MANIFEST_MAX_BYTES 4096
#define OTA_STREAM_CHUNK_BYTES 4096
#define OTA_TASK_STACK_BYTES   6144

static SemaphoreHandle_t s_lock;
static atomic_bool s_busy;
static air_ota_online_status_t s_status = {
    .state = "idle",
    .progress = 0,
};

static void status_set_usb(const char *state, uint8_t progress, uint32_t downloaded,
                           uint32_t total, const char *target_version, const char *error,
                           bool requires_usb, const char *usb_reason, const char *usb_url)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (state) snprintf(s_status.state, sizeof(s_status.state), "%s", state);
    s_status.progress = progress;
    s_status.downloaded = downloaded;
    s_status.total = total;
    if (target_version)
        snprintf(s_status.target_version, sizeof(s_status.target_version), "%.*s",
                 (int)(sizeof(s_status.target_version) - 1), target_version);
    if (error)
        snprintf(s_status.error, sizeof(s_status.error), "%.*s",
                 (int)(sizeof(s_status.error) - 1), error);
    s_status.requires_usb = requires_usb;
    if (usb_reason)
        snprintf(s_status.usb_reason, sizeof(s_status.usb_reason), "%.*s",
                 (int)(sizeof(s_status.usb_reason) - 1), usb_reason);
    if (usb_url)
        snprintf(s_status.usb_url, sizeof(s_status.usb_url), "%.*s",
                 (int)(sizeof(s_status.usb_url) - 1), usb_url);
    xSemaphoreGive(s_lock);
}

static void status_set(const char *state, uint8_t progress, uint32_t downloaded,
                       uint32_t total, const char *target_version, const char *error)
{
    status_set_usb(state, progress, downloaded, total, target_version, error, false, "", "");
}

uint8_t air_ota_partition_schema(void)
{
    bool has_airlog = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "airlog") != NULL;
    bool has_airevt = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "airevt") != NULL;
    bool has_coredump = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL) != NULL;
    if (has_airlog && has_airevt && has_coredump) return AIR_PARTITION_SCHEMA_VERSION;
    return has_airlog ? 2u : 1u;
}

void air_ota_online_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
}

bool air_ota_online_busy(void)
{
    return atomic_load(&s_busy);
}

void air_ota_online_status(air_ota_online_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_lock) {
        snprintf(out->state, sizeof(out->state), "idle");
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}

static bool parse_semver(const char *ver, int out[3])
{
    if (!ver) return false;
    const size_t pfx_len = strlen(AIR_OTA_VERSION_PFX);
    if (strncmp(ver, AIR_OTA_VERSION_PFX, pfx_len) != 0) return false;
    int a = 0, b = 0, c = 0;
    if (sscanf(ver + pfx_len, "%d.%d.%d", &a, &b, &c) != 3) return false;
    out[0] = a; out[1] = b; out[2] = c;
    return true;
}

static bool version_is_newer(const char *current, const char *candidate)
{
    int cur[3], cand[3];
    if (parse_semver(current, cur) && parse_semver(candidate, cand)) {
        for (int i = 0; i < 3; ++i) {
            if (cand[i] != cur[i]) return cand[i] > cur[i];
        }
        return false;
    }
    return strcmp(candidate, current) != 0;
}

static bool is_valid_sha256_hex(const char *s)
{
    if (!s || strlen(s) != 64) return false;
    for (size_t i = 0; i < 64; ++i) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static bool json_copy_str(const cJSON *obj, const char *key, char *out, size_t cap)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(item) || !item->valuestring || !item->valuestring[0]) return false;
    size_t len = strlen(item->valuestring);
    if (len >= cap) return false;
    memcpy(out, item->valuestring, len + 1);
    return true;
}

static esp_err_t fetch_and_validate_manifest(air_ota_check_result_t *out)
{
    memset(out, 0, sizeof(*out));
    const esp_app_desc_t *app = esp_app_get_description();
    snprintf(out->current_version, sizeof(out->current_version), "%.*s",
             (int)(sizeof(out->current_version) - 1), app->version);

    if (!AIR_OTA_MANIFEST_URL[0]) {
        snprintf(out->error, sizeof(out->error),
                 "当前编译未配置线上更新地址，请上传本地 .bin 固件或使用网页串口工具更新");
        return ESP_ERR_NOT_SUPPORTED;
    }

    char manifest_url[256];
    snprintf(manifest_url, sizeof(manifest_url), "%s?t=%llu",
             AIR_OTA_MANIFEST_URL, (unsigned long long)(esp_timer_get_time() / 1000ULL));

    esp_http_client_config_t cfg = {
        .url = manifest_url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 12000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = false,
        .max_redirection_count = 5,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        snprintf(out->error, sizeof(out->error), "设备内存不足，无法初始化更新请求");
        return ESP_ERR_NO_MEM;
    }
    esp_http_client_set_header(client, "Cache-Control", "no-cache");

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "manifest open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        snprintf(out->error, sizeof(out->error), "无法连接更新服务器，请检查外网连接");
        return err;
    }

    int64_t content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status == 404) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        snprintf(out->error, sizeof(out->error),
                 "线上暂未发布适用于 Luma Air 的更新清单");
        return ESP_ERR_NOT_FOUND;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "manifest HTTP %d", status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        snprintf(out->error, sizeof(out->error), "更新服务器返回异常状态 (%d)", status);
        return ESP_FAIL;
    }
    if (content_len > OTA_MANIFEST_MAX_BYTES) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        snprintf(out->error, sizeof(out->error), "更新清单体积超出限制");
        return ESP_ERR_INVALID_SIZE;
    }

    char *buf = malloc(OTA_MANIFEST_MAX_BYTES + 1);
    if (!buf) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        snprintf(out->error, sizeof(out->error), "设备内存不足");
        return ESP_ERR_NO_MEM;
    }
    size_t got = 0;
    while (got < OTA_MANIFEST_MAX_BYTES) {
        int r = esp_http_client_read(client, buf + got, (int)(OTA_MANIFEST_MAX_BYTES - got));
        if (r < 0) { err = ESP_FAIL; break; }
        if (r == 0) break;
        got += (size_t)r;
    }
    buf[got] = '\0';
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK || got == 0) {
        free(buf);
        snprintf(out->error, sizeof(out->error), "读取更新清单失败");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        snprintf(out->error, sizeof(out->error), "更新清单格式无效");
        return ESP_ERR_INVALID_RESPONSE;
    }

    char product[32] = {0}, board[32] = {0}, edition[32] = {0}, project[32] = {0};
    bool id_ok = json_copy_str(root, "product", product, sizeof(product)) &&
                 json_copy_str(root, "board", board, sizeof(board)) &&
                 json_copy_str(root, "edition", edition, sizeof(edition)) &&
                 json_copy_str(root, "project", project, sizeof(project)) &&
                 strcmp(product, AIR_OTA_PRODUCT_ID) == 0 &&
                 strcmp(board, AIR_OTA_BOARD_ID) == 0 &&
                 strcmp(edition, AIR_OTA_EDITION_ID) == 0 &&
                 strcmp(project, AIR_OTA_PROJECT_NAME) == 0;
    if (!id_ok) {
        cJSON_Delete(root);
        snprintf(out->error, sizeof(out->error),
                 "线上固件标识不匹配（仅允许 Luma Air 固件）");
        return ESP_ERR_INVALID_VERSION;
    }

    if (!json_copy_str(root, "version", out->latest_version, sizeof(out->latest_version)) ||
        strncmp(out->latest_version, AIR_OTA_VERSION_PFX, strlen(AIR_OTA_VERSION_PFX)) != 0 ||
        !json_copy_str(root, "bin_url", out->bin_url, sizeof(out->bin_url)) ||
        (AIR_OTA_URL_PREFIX[0] && strncmp(out->bin_url, AIR_OTA_URL_PREFIX, strlen(AIR_OTA_URL_PREFIX)) != 0) ||
        strstr(out->bin_url, "..") != NULL ||
        !json_copy_str(root, "sha256", out->sha256, sizeof(out->sha256)) ||
        !is_valid_sha256_hex(out->sha256)) {
        cJSON_Delete(root);
        snprintf(out->error, sizeof(out->error),
                 "更新清单缺少必需校验字段或下载地址不在 Luma Air 目录内");
        return ESP_ERR_INVALID_RESPONSE;
    }

    const cJSON *size_item = cJSON_GetObjectItemCaseSensitive(root, "size");
    if (cJSON_IsNumber(size_item) && size_item->valuedouble > 256 &&
        size_item->valuedouble <= 4194304) {
        out->size = (uint32_t)size_item->valuedouble;
    }
    const cJSON *notes_item = cJSON_GetObjectItemCaseSensitive(root, "notes");
    if (cJSON_IsString(notes_item) && notes_item->valuestring) {
        size_t cap = sizeof(out->notes) - 1;
        size_t len = strnlen(notes_item->valuestring, cap);
        /* Avoid splitting a multi-byte UTF-8 character at the buffer boundary. */
        while (len > 0 && ((unsigned char)notes_item->valuestring[len] & 0xC0) == 0x80) --len;
        memcpy(out->notes, notes_item->valuestring, len);
        out->notes[len] = '\0';
    }
    bool manifest_usb = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "requires_usb"));
    const cJSON *min_schema = cJSON_GetObjectItemCaseSensitive(root, "min_partition_schema");
    if (cJSON_IsNumber(min_schema) && min_schema->valuedouble > (double)air_ota_partition_schema()) {
        manifest_usb = true;
    }
    const cJSON *req_parts = cJSON_GetObjectItemCaseSensitive(root, "required_partitions");
    if (cJSON_IsArray(req_parts)) {
        const cJSON *part_item = NULL;
        cJSON_ArrayForEach(part_item, req_parts) {
            if (cJSON_IsString(part_item) && part_item->valuestring && part_item->valuestring[0]) {
                if (!esp_partition_find_first(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY,
                                              part_item->valuestring)) {
                    manifest_usb = true;
                    break;
                }
            }
        }
    }
    char custom_reason[160] = {0};
    (void)json_copy_str(root, "usb_reason", custom_reason, sizeof(custom_reason));
    (void)json_copy_str(root, "usb_url", out->usb_url, sizeof(out->usb_url));
    cJSON_Delete(root);

    const esp_partition_t *next_slot = esp_ota_get_next_update_partition(NULL);
    if (manifest_usb) {
        out->requires_usb = true;
        snprintf(out->usb_reason, sizeof(out->usb_reason), "%s",
                 custom_reason[0] ? custom_reason :
                 "当前更新包含分区表或底层结构变更，无法通过 Wi-Fi OTA 完整刷入，请连接 USB 并下载最新固件刷入");
    } else if (!next_slot || (out->size && out->size > next_slot->size)) {
        out->requires_usb = true;
        snprintf(out->usb_reason, sizeof(out->usb_reason), "%s",
                 "新版本固件体积超出 Wi-Fi OTA 分区容量或缺少可用槽位，请连接 USB 并下载最新固件刷入");
    }

    for (size_t i = 0; i < 64; ++i) out->sha256[i] = (char)tolower((unsigned char)out->sha256[i]);
    out->ok = true;
    out->update_available = version_is_newer(out->current_version, out->latest_version);
    return ESP_OK;
}

esp_err_t air_ota_online_check(air_ota_check_result_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    air_ota_online_init();
    if (!air_network_sta_connected()) {
        memset(out, 0, sizeof(*out));
        snprintf(out->error, sizeof(out->error), "请先连接家庭 Wi-Fi 后再检查线上更新");
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_exchange(&s_busy, true)) {
        memset(out, 0, sizeof(*out));
        snprintf(out->error, sizeof(out->error), "已有固件任务在进行，请稍候");
        return ESP_ERR_INVALID_STATE;
    }
    if (!air_network_work_begin()) {
        atomic_store(&s_busy, false);
        memset(out, 0, sizeof(*out));
        snprintf(out->error, sizeof(out->error), "网络正忙，请稍后再试");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = fetch_and_validate_manifest(out);
    air_network_work_end();
    atomic_store(&s_busy, false);
    return err;
}

static void online_ota_task(void *arg)
{
    (void)arg;
    bool network_held = air_network_work_begin();
    if (!network_held) {
        status_set("error", 0, 0, 0, "", "网络正忙，无法启动在线更新");
        atomic_store(&s_busy, false);
        vTaskDelete(NULL);
        return;
    }

    air_ota_check_result_t manifest;
    status_set("checking", 0, 0, 0, "", "");
    if (fetch_and_validate_manifest(&manifest) != ESP_OK || !manifest.ok) {
        status_set("error", 0, 0, 0, "", manifest.error[0] ? manifest.error : "获取更新清单失败");
        air_network_work_end();
        atomic_store(&s_busy, false);
        vTaskDelete(NULL);
        return;
    }

    if (manifest.requires_usb) {
        const char *reason = manifest.usb_reason[0] ? manifest.usb_reason :
            "当前更新无法通过 Wi-Fi OTA 完整刷入，请连接 USB 并下载最新固件刷入";
        status_set_usb("error", 0, 0, manifest.size, manifest.latest_version,
                       reason, true, reason, manifest.usb_url);
        air_network_work_end();
        atomic_store(&s_busy, false);
        vTaskDelete(NULL);
        return;
    }

    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (!next) {
        const char *reason = "没有可用的备用固件槽位，请连接 USB 并下载最新固件刷入";
        status_set_usb("error", 0, 0, 0, manifest.latest_version, reason, true, reason, manifest.usb_url);
        air_network_work_end();
        atomic_store(&s_busy, false);
        vTaskDelete(NULL);
        return;
    }
    if (manifest.size && manifest.size > next->size) {
        const char *reason = "线上固件体积超出 Wi-Fi OTA 分区容量，请连接 USB 并下载最新固件刷入";
        status_set_usb("error", 0, 0, manifest.size, manifest.latest_version, reason, true, reason, manifest.usb_url);
        air_network_work_end();
        atomic_store(&s_busy, false);
        vTaskDelete(NULL);
        return;
    }

    char *chunk_buf = malloc(OTA_STREAM_CHUNK_BYTES);
    if (!chunk_buf) {
        status_set("error", 0, 0, manifest.size, manifest.latest_version, "设备内存不足");
        air_network_work_end();
        atomic_store(&s_busy, false);
        vTaskDelete(NULL);
        return;
    }

    esp_http_client_config_t cfg = {
        .url = manifest.bin_url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 20000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = false,
        .max_redirection_count = 2,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        free(chunk_buf);
        status_set("error", 0, 0, manifest.size, manifest.latest_version, "初始化固件下载失败");
        air_network_work_end();
        atomic_store(&s_busy, false);
        vTaskDelete(NULL);
        return;
    }

    status_set("downloading", 0, 0, manifest.size, manifest.latest_version, "");
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        free(chunk_buf);
        status_set("error", 0, 0, manifest.size, manifest.latest_version, "连接固件下载地址失败");
        air_network_work_end();
        atomic_store(&s_busy, false);
        vTaskDelete(NULL);
        return;
    }

    int64_t content_len = esp_http_client_fetch_headers(client);
    int http_status = esp_http_client_get_status_code(client);
    uint32_t expected_total = content_len > 0 ? (uint32_t)content_len : manifest.size;
    if (http_status != 200 || expected_total < 256 || expected_total > next->size ||
        (manifest.size && content_len > 0 && (uint32_t)content_len != manifest.size)) {
        ESP_LOGE(TAG, "firmware download rejected: http=%d len=%lld manifest_size=%lu",
                 http_status, (long long)content_len, (unsigned long)manifest.size);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        free(chunk_buf);
        status_set("error", 0, 0, expected_total, manifest.latest_version,
                   http_status == 404 ? "线上固件文件不存在 (404)" : "固件响应大小或状态异常");
        air_network_work_end();
        atomic_store(&s_busy, false);
        vTaskDelete(NULL);
        return;
    }

    esp_ota_handle_t ota_handle = 0;
    err = air_event_accepting() ? esp_ota_begin(next, expected_total, &ota_handle) : ESP_ERR_INVALID_STATE;
    mbedtls_sha256_context sha_ctx;
    mbedtls_sha256_init(&sha_ctx);
    bool sha_started = false;
    uint32_t received = 0;
    if (err == ESP_OK) {
        mbedtls_sha256_starts(&sha_ctx, 0);
        sha_started = true;
        while (air_event_accepting()) {
            int r = esp_http_client_read(client, chunk_buf, OTA_STREAM_CHUNK_BYTES);
            if (r < 0) {
                err = ESP_FAIL;
                break;
            }
            if (r == 0) {
                if (esp_http_client_is_complete_data_received(client)) break;
                err = ESP_FAIL;
                break;
            }
            if (received + (uint32_t)r > next->size) {
                err = ESP_ERR_INVALID_SIZE;
                break;
            }
            err = esp_ota_write(ota_handle, chunk_buf, (size_t)r);
            if (err != ESP_OK) break;
            mbedtls_sha256_update(&sha_ctx, (const unsigned char *)chunk_buf, (size_t)r);
            received += (uint32_t)r;
            uint8_t pct = expected_total ? (uint8_t)((uint64_t)received * 100u / expected_total) : 0;
            if (pct > 99) pct = 99;
            status_set("downloading", pct, received, expected_total, manifest.latest_version, "");
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    free(chunk_buf);

    unsigned char digest[32] = {0};
    char digest_hex[65] = {0};
    if (sha_started) {
        mbedtls_sha256_finish(&sha_ctx, digest);
        for (int i = 0; i < 32; ++i) sprintf(digest_hex + i * 2, "%02x", digest[i]);
    }
    mbedtls_sha256_free(&sha_ctx);

    const char *fail_msg = "固件下载中断，未切换启动槽";
    if (err == ESP_OK) {
        status_set("verifying", 99, received, expected_total, manifest.latest_version, "");
        if (manifest.size && received != manifest.size) {
            err = ESP_ERR_INVALID_SIZE;
            fail_msg = "下载字节数与清单不一致，已中止";
        } else if (strcmp(digest_hex, manifest.sha256) != 0) {
            ESP_LOGE(TAG, "SHA-256 mismatch: got=%s want=%s", digest_hex, manifest.sha256);
            err = ESP_ERR_OTA_VALIDATE_FAILED;
            fail_msg = "固件 SHA-256 校验失败，已拒绝写入";
        }
    }

    if (err == ESP_OK) {
        err = esp_ota_end(ota_handle);
        if (err != ESP_OK) fail_msg = "ESP32 固件镜像校验失败";
    } else if (ota_handle) {
        esp_ota_abort(ota_handle);
    }

    if (err == ESP_OK) {
        esp_app_desc_t candidate;
        err = esp_ota_get_partition_description(next, &candidate);
        if (err != ESP_OK ||
            strcmp(candidate.project_name, AIR_OTA_PROJECT_NAME) != 0 ||
            strncmp(candidate.version, AIR_OTA_VERSION_PFX, strlen(AIR_OTA_VERSION_PFX)) != 0 ||
            strcmp(candidate.version, manifest.latest_version) != 0) {
            ESP_LOGE(TAG, "candidate descriptor mismatch: project=%s ver=%s want=%s",
                     err == ESP_OK ? candidate.project_name : "?",
                     err == ESP_OK ? candidate.version : "?", manifest.latest_version);
            err = ESP_ERR_OTA_VALIDATE_FAILED;
            fail_msg = "固件镜像不属于 Luma Air Wi-Fi 消费版或版本不符";
        }
    }

    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(next);
        if (err != ESP_OK) fail_msg = "切换启动分区失败";
    }

    air_network_work_end();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "online OTA failed (%s): %s", esp_err_to_name(err), fail_msg);
        status_set("error", 0, received, expected_total, manifest.latest_version, fail_msg);
        atomic_store(&s_busy, false);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "online OTA verified (%lu B -> %s, %s), rebooting",
             (unsigned long)received, next->label, manifest.latest_version);
    status_set("rebooting", 100, received, expected_total, manifest.latest_version, "");
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
}

esp_err_t air_ota_online_start(char *err_out, size_t err_cap)
{
    air_ota_online_init();
    if (!air_network_sta_connected()) {
        if (err_out && err_cap) snprintf(err_out, err_cap, "请先连接家庭 Wi-Fi 后再在线更新");
        return ESP_ERR_INVALID_STATE;
    }
    air_batt_status_t batt;
    air_battery_get(&batt);
    if (batt.level == AIR_BATT_LEVEL_CRITICAL) {
        if (err_out && err_cap) snprintf(err_out, err_cap, "电量极低，拒绝固件更新");
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_ota_get_next_update_partition(NULL)) {
        if (err_out && err_cap)
            snprintf(err_out, err_cap, "没有可用的备用槽位，请连接 USB 并下载最新固件刷入");
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_exchange(&s_busy, true)) {
        if (err_out && err_cap) snprintf(err_out, err_cap, "已有固件更新在进行");
        return ESP_ERR_INVALID_STATE;
    }
    status_set("checking", 0, 0, 0, "", "");
    if (xTaskCreate(online_ota_task, "ota_online", OTA_TASK_STACK_BYTES, NULL, 4, NULL) != pdPASS) {
        atomic_store(&s_busy, false);
        status_set("error", 0, 0, 0, "", "内存不足，无法启动更新任务");
        if (err_out && err_cap) snprintf(err_out, err_cap, "内存不足，无法启动更新任务");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
