#include "air_local.h"
#include "air_lock.h"
#include "air_local_core.h"
#include "air_network.h"
#include "air_led.h"
#include "miio/luma_miio.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef struct {
    uint32_t version;
    air_local_target_t target;
    char name[65], ip[16];
    uint8_t enabled, action;
} local_slot_t;
typedef struct { local_slot_t slot; int key; int64_t queued_at; uint32_t generation, feedback, lock_epoch; } local_job_t;
static local_slot_t s_slots[3];
static uint32_t s_generations[3];
static SemaphoreHandle_t s_lock, s_io;
static QueueHandle_t s_jobs;
static bool s_ready, s_blocked[3];
static const char *s_results[3] = {"never", "never", "never"};
static const char *const results[] = {"confirmed", "unreachable", "invalid_response", "unconfirmed"};

#define DISCOVERY_LIMIT 16
static struct { char ip[16]; uint32_t did; } s_discovered[DISCOVERY_LIMIT];
static unsigned s_discovered_count;
static bool s_scanning;
static const char *s_scan_error = "";

static void discover_task(void *unused)
{
    (void)unused;
    int fd = -1;
    const char *error = "";
    esp_netif_ip_info_t net;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta || esp_netif_get_ip_info(sta, &net) != ESP_OK || !net.ip.addr) { error = "offline"; goto done; }
    fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) { error = "socket"; goto done; }
    int broadcast = 1;
    struct timeval timeout = {.tv_sec = 0, .tv_usec = 150000};
    struct sockaddr_in source = {.sin_family = AF_INET, .sin_addr.s_addr = net.ip.addr};
    struct sockaddr_in target = {.sin_family = AF_INET, .sin_port = htons(54321),
        .sin_addr.s_addr = net.ip.addr | ~net.netmask.addr};
    if (setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0 ||
        bind(fd, (struct sockaddr *)&source, sizeof(source)) != 0) { error = "socket"; goto done; }
    uint8_t hello[LUMA_MIIO_HEADER_BYTES]; luma_miio_hello_request_build(hello);
    if (sendto(fd, hello, sizeof(hello), 0, (struct sockaddr *)&target, sizeof(target)) != sizeof(hello)) {
        error = "send"; goto done;
    }
    int64_t deadline = esp_timer_get_time() + 3000000;
    while (esp_timer_get_time() < deadline) {
        uint8_t packet[64]; struct sockaddr_in peer; socklen_t length = sizeof(peer);
        int n = recvfrom(fd, packet, sizeof(packet), 0, (struct sockaddr *)&peer, &length);
        luma_miio_header_t header; const uint8_t *payload; size_t payload_length;
        if (n != LUMA_MIIO_HEADER_BYTES || peer.sin_port != htons(54321) ||
            (peer.sin_addr.s_addr & net.netmask.addr) != (net.ip.addr & net.netmask.addr) ||
            !luma_miio_packet_parse(packet, n, &header, &payload, &payload_length) ||
            !header.device_id || header.device_id == UINT32_MAX) continue;
        char ip[16]; inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        unsigned i = 0;
        while (i < s_discovered_count && s_discovered[i].did != header.device_id) ++i;
        if (i == s_discovered_count && i < DISCOVERY_LIMIT) {
            s_discovered[i].did = header.device_id;
            snprintf(s_discovered[i].ip, sizeof(s_discovered[i].ip), "%s", ip);
            ++s_discovered_count;
        }
        xSemaphoreGive(s_lock);
    }
done:
    if (fd >= 0) close(fd);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_scan_error = error; s_scanning = false;
    xSemaphoreGive(s_lock);
    air_network_work_end();
    vTaskDelete(NULL);
}

esp_err_t air_local_discover(void)
{
    if (!s_lock || !air_network_sta_connected()) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_scanning) { xSemaphoreGive(s_lock); return ESP_OK; }
    if (!air_network_work_begin()) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    s_scanning = true; s_discovered_count = 0; s_scan_error = "";
    xSemaphoreGive(s_lock);
    if (xTaskCreate(discover_task, "lan_scan", 4096, NULL, 2, NULL) != pdPASS) {
        xSemaphoreTake(s_lock, portMAX_DELAY); s_scanning = false; s_scan_error = "memory"; xSemaphoreGive(s_lock);
        air_network_work_end();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

cJSON *air_local_discovered(void)
{
    cJSON *json = cJSON_CreateObject();
    if (!json) return NULL;
    cJSON *items = cJSON_AddArrayToObject(json, "devices");
    if (!s_lock) { cJSON_AddStringToObject(json, "error", "unavailable"); return json; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddBoolToObject(json, "scanning", s_scanning);
    cJSON_AddStringToObject(json, "error", s_scan_error);
    for (unsigned i = 0; i < s_discovered_count; ++i) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ip", s_discovered[i].ip);
        cJSON_AddNumberToObject(item, "did", s_discovered[i].did);
        cJSON_AddItemToArray(items, item);
    }
    xSemaphoreGive(s_lock);
    return json;
}

static bool private_ip(const char *ip)
{
    struct in_addr address;
    if (inet_pton(AF_INET, ip, &address) != 1) return false;
    uint32_t n = ntohl(address.s_addr);
    return (n & 0xffu) != 0 && (n & 0xffu) != 255 &&
        ((n >> 24) == 10 || (n >> 20) == 0xac1 || (n >> 16) == 0xc0a8);
}
static bool valid_slot(const local_slot_t *s)
{
    return s->version == 1 && s->enabled <= 1 && s->action <= AIR_LOCAL_OFF &&
        memchr(s->name, 0, sizeof(s->name)) && memchr(s->ip, 0, sizeof(s->ip)) &&
        (!s->enabled || (s->name[0] && private_ip(s->ip) && s->target.did &&
                         s->target.siid && s->target.piid));
}
static size_t exchange(void *context, const uint8_t *out, size_t length,
                       uint8_t *in, size_t capacity)
{
    int fd = *(int *)context;
    if (air_lock_active()) return 0;
    if (send(fd, out, length, 0) != (int)length) return 0;
    int count = recv(fd, in, capacity, 0);
    if (count > 0) air_network_response_received();
    return count > 0 ? (size_t)count : 0;
}
static air_local_result_t run(const local_slot_t *slot, air_local_action_t action)
{
    if (!air_network_sta_connected()) return AIR_LOCAL_UNREACHABLE;
    if (xSemaphoreTake(s_io, pdMS_TO_TICKS(100)) != pdTRUE) return AIR_LOCAL_UNREACHABLE;
    air_local_result_t result = AIR_LOCAL_UNREACHABLE;
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd >= 0) {
        struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(54321)};
        inet_pton(AF_INET, slot->ip, &peer.sin_addr);
        struct timeval timeout = {.tv_sec = 2, .tv_usec = 0};
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0 &&
            connect(fd, (struct sockaddr *)&peer, sizeof(peer)) == 0) {
            /* Connected UDP rejects packets from a different IP or port. */
            uint32_t id = 1 + (esp_random() % 0x7ffffffbu);
            result = air_local_run(&slot->target, action, id, exchange, &fd);
        }
        close(fd);
    }
    xSemaphoreGive(s_io);
    return result;
}
static void worker(void *unused)
{
    local_job_t job;
    for (;;) {
        if (xQueueReceive(s_jobs, &job, portMAX_DELAY) != pdTRUE) continue;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool current = job.generation == s_generations[job.key] &&
            !air_lock_active() && job.lock_epoch == air_lock_epoch();
        xSemaphoreGive(s_lock);
        if (!current) { air_led_finish(job.feedback, AIR_LED_RESULT_FAILED); memset(&job, 0, sizeof(job)); air_network_work_end(); continue; }
        air_local_result_t result = esp_timer_get_time() - job.queued_at > 3000000
            ? AIR_LOCAL_UNREACHABLE : run(&job.slot, (air_local_action_t)job.slot.action);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        current = job.generation == s_generations[job.key];
        if (current) s_results[job.key] = results[result];
        xSemaphoreGive(s_lock);
        if (current) air_led_finish(job.feedback, result == AIR_LOCAL_OK ? AIR_LED_RESULT_CONFIRMED :
            result == AIR_LOCAL_UNCONFIRMED ? AIR_LED_RESULT_UNCERTAIN : AIR_LED_RESULT_FAILED);
        memset(&job, 0, sizeof(job));
        air_network_work_end();
    }
}
static bool ensure_worker_started(void)
{
    if (s_ready) return true;
    if (!s_lock || !s_jobs) return false;
    s_ready = xTaskCreate(worker, "lan_keys", 6144, NULL, 4, NULL) == pdPASS;
    return s_ready;
}
esp_err_t air_local_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_io = xSemaphoreCreateMutex();
    s_jobs = xQueueCreate(3, sizeof(local_job_t));
    if (!s_lock || !s_io || !s_jobs) return ESP_ERR_NO_MEM;
    bool any_enabled = false;
    nvs_handle_t handle;
    esp_err_t err = nvs_open("air_local", NVS_READONLY, &handle);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    if (err == ESP_OK) {
        for (int i = 0; i < 3; ++i) {
            char key[8]; snprintf(key, sizeof(key), "key%d", i);
            size_t size = sizeof(local_slot_t);
            local_slot_t slot = {0};
            esp_err_t read = nvs_get_blob(handle, key, &slot, &size);
            if (read == ESP_OK && size == sizeof(slot) && valid_slot(&slot)) {
                s_slots[i] = slot;
                if (slot.enabled) any_enabled = true;
            }
            else if (read != ESP_ERR_NVS_NOT_FOUND) { s_results[i] = "config_invalid"; s_blocked[i] = true; }
        }
        nvs_close(handle);
    }
    /* Lazy-create the 6 KiB worker stack only when at least one LAN slot is
       enabled so Mijia/HA-only devices keep full TLS heap headroom. */
    if (any_enabled && !ensure_worker_started()) return ESP_ERR_NO_MEM;
    return ESP_OK;
}
bool air_local_owns_key(int key)
{
    if (!s_lock || key < 0 || key > 2) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool owned = s_slots[key].enabled || s_blocked[key];
    xSemaphoreGive(s_lock);
    return owned;
}
bool air_local_queue_key(int key, bool *queued, uint32_t feedback)
{
    *queued = false;
    if (!s_lock || key < 0 || key > 2) return false;
    local_job_t job = {.key = key, .feedback = feedback, .queued_at = esp_timer_get_time(), .lock_epoch = air_lock_epoch()};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    job.slot = s_slots[key];
    job.generation = s_generations[key];
    bool handled = job.slot.enabled || s_blocked[key];
    if (handled) {
        bool ready = ensure_worker_started();
        bool reserved = ready && !s_blocked[key] && s_jobs && air_network_work_begin();
        *queued = reserved && xQueueSend(s_jobs, &job, 0) == pdTRUE;
        if (reserved && !*queued) air_network_work_end();
        if (!s_blocked[key]) s_results[key] = *queued ? "queued" : ready ? "queue_full" : "unavailable";
    }
    xSemaphoreGive(s_lock);
    memset(&job, 0, sizeof(job));
    return handled;
}
cJSON *air_local_status(void)
{
    cJSON *array = cJSON_CreateArray();
    if (!array || !s_lock) return array;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < 3; ++i) {
        const local_slot_t *s = &s_slots[i];
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "key", i + 1);
        cJSON_AddBoolToObject(item, "enabled", s->enabled);
        cJSON_AddStringToObject(item, "name", s->name);
        cJSON_AddStringToObject(item, "ip", s->ip);
        cJSON_AddNumberToObject(item, "did", s->target.did);
        cJSON_AddNumberToObject(item, "siid", s->target.siid);
        cJSON_AddNumberToObject(item, "piid", s->target.piid);
        cJSON_AddNumberToObject(item, "action", s->action);
        cJSON_AddBoolToObject(item, "token_saved", s->enabled);
        char token[33] = {0};
        if (s->enabled) for (int n = 0; n < 16; ++n) snprintf(token + n * 2, 3, "%02x", s->target.token[n]);
        cJSON_AddStringToObject(item, "token", token);
        cJSON_AddStringToObject(item, "result", s_results[i]);
        cJSON_AddItemToArray(array, item);
    }
    xSemaphoreGive(s_lock);
    return array;
}
static bool integer(const cJSON *json, const char *key, uint32_t min, uint32_t max, uint32_t *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(json, key);
    if (!cJSON_IsNumber(v) || v->valuedouble < min || v->valuedouble > max) return false;
    *out = (uint32_t)v->valuedouble;
    return v->valuedouble == (double)*out;
}
static bool text(const cJSON *json, const char *key, char *out, size_t size)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(json, key);
    if (!cJSON_IsString(v) || strlen(v->valuestring) >= size) return false;
    strcpy(out, v->valuestring);
    return true;
}
const char *air_local_save(const cJSON *json)
{
    uint32_t key, value;
    if (!s_lock || !s_jobs || !integer(json, "key", 1, 3, &key)) return "invalid_key";
    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(json, "enabled");
    if (!cJSON_IsBool(enabled)) return "invalid_config";
    if (cJSON_IsTrue(enabled) && !ensure_worker_started()) return "memory";
    local_slot_t next = {.version = 1};
    next.enabled = cJSON_IsTrue(enabled);
    if (next.enabled) {
        char token[33];
        if (!text(json, "name", next.name, sizeof(next.name)) ||
            !text(json, "ip", next.ip, sizeof(next.ip)) || !text(json, "token", token, sizeof(token)) ||
            !integer(json, "did", 1, UINT32_MAX, &next.target.did) ||
            !integer(json, "siid", 1, 255, &value)) return "invalid_config";
        next.target.siid = (uint8_t)value;
        if (!integer(json, "piid", 1, 255, &value)) return "invalid_config";
        next.target.piid = (uint8_t)value;
        if (!integer(json, "action", 0, 2, &value)) return "invalid_config";
        next.action = (uint8_t)value;
        if (!valid_slot(&next)) return "invalid_config";
        if (!token[0]) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            bool same = s_slots[key - 1].enabled && s_slots[key - 1].target.did == next.target.did;
            if (same) memcpy(next.target.token, s_slots[key - 1].target.token, 16);
            xSemaphoreGive(s_lock);
            if (!same) return "token_required";
        } else {
            if (strlen(token) != 32 || strspn(token, "0123456789abcdefABCDEF") != 32) return "invalid_token";
            for (int i = 0; i < 16; ++i) {
                unsigned byte; sscanf(token + i * 2, "%2x", &byte); next.target.token[i] = (uint8_t)byte;
            }
        }
        memset(token, 0, sizeof(token));
        air_local_result_t result = run(&next, AIR_LOCAL_PROBE);
        if (result != AIR_LOCAL_OK) { memset(&next, 0, sizeof(next)); return "probe_failed"; }
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open("air_local", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        char slot_key[8]; snprintf(slot_key, sizeof(slot_key), "key%u", (unsigned)(key - 1));
        err = nvs_set_blob(handle, slot_key, &next, sizeof(next));
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_slots[key - 1] = next;
        ++s_generations[key - 1];
        s_blocked[key - 1] = false;
        s_results[key - 1] = next.enabled ? "verified" : "never";
        xSemaphoreGive(s_lock);
    }
    memset(&next, 0, sizeof(next));
    return err == ESP_OK ? NULL : "storage_failed";
}
