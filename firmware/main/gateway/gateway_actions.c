#include "gateway_actions.h"
#include "gateway_lan.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "actions";
#define CACHE_NAMESPACE "airactions"
#define CACHE_MAX_BYTES 8192u
typedef struct {char id[7]; uint8_t mac[6]; bool attempted, last_ok; char reason[72];} sync_health_t;
static sync_health_t *s_health;
static SemaphoreHandle_t s_health_lock;

static bool valid_entity(const char *s)
{
    if (!s || strlen(s) > 96) return false;
    const char *dot = strchr(s, '.');
    if (!dot || dot == s || !dot[1]) return false;
    size_t domain = (size_t)(dot - s);
    if (!((domain == 5 && !memcmp(s, "scene", 5)) ||
          (domain == 6 && !memcmp(s, "script", 6)) ||
          (domain == 5 && !memcmp(s, "light", 5)) ||
          (domain == 6 && !memcmp(s, "switch", 6)))) return false;
    for (const char *p = dot + 1; *p; ++p)
        if (!(*p >= 'a' && *p <= 'z') && !(*p >= '0' && *p <= '9') && *p != '_')
            return false;
    return true;
}

static bool valid_action(const cJSON *action)
{
    if (!cJSON_IsObject(action) || cJSON_GetArraySize(action) != 2) return false;
    const cJSON *entity = cJSON_GetObjectItemCaseSensitive(action, "entity_id");
    const cJSON *service = cJSON_GetObjectItemCaseSensitive(action, "service");
    if (!cJSON_IsString(entity) || !cJSON_IsString(service) ||
        !valid_entity(entity->valuestring) || !service->valuestring) return false;
    const char *dot = strchr(entity->valuestring, '.');
    bool switchable = ((size_t)(dot - entity->valuestring) == 5 &&
                          !memcmp(entity->valuestring, "light", 5)) ||
                      ((size_t)(dot - entity->valuestring) == 6 &&
                          !memcmp(entity->valuestring, "switch", 6));
    return !strcmp(service->valuestring, "turn_on") ||
           (switchable && (!strcmp(service->valuestring, "turn_off") ||
                           !strcmp(service->valuestring, "toggle")));
}

static const char *group_name(unsigned gesture)
{
    return gesture == 1 ? "programs" : gesture == 4 ? "long_programs" :
           gesture == 2 ? "double_programs" : NULL;
}

bool gateway_actions_validate(const cJSON *ha)
{
    const cJSON *revision = cJSON_GetObjectItemCaseSensitive(ha, "actions_revision");
    const cJSON *source = cJSON_GetObjectItemCaseSensitive(ha, "device_id");
    if (!cJSON_IsObject(ha) || !cJSON_IsString(revision) ||
        strlen(revision->valuestring) != 8 || !cJSON_IsString(source) ||
        strlen(source->valuestring) != 6) return false;
    for (unsigned i = 0; i < 8; ++i)
        if (!isxdigit((unsigned char)revision->valuestring[i])) return false;
    const unsigned gestures[] = {1, 4, 2};
    for (unsigned g = 0; g < 3; ++g) {
        const cJSON *keys = cJSON_GetObjectItemCaseSensitive(ha, group_name(gestures[g]));
        if (!cJSON_IsArray(keys) || cJSON_GetArraySize(keys) != 3) return false;
        for (unsigned k = 0; k < 3; ++k) {
            const cJSON *list = cJSON_GetArrayItem(keys, k);
            if (!cJSON_IsArray(list) || cJSON_GetArraySize(list) > 6) return false;
            const cJSON *action;
            cJSON_ArrayForEach(action, list) if (!valid_action(action)) return false;
        }
    }
    return true;
}

static void key_for(const char *id, char key[16])
{
    snprintf(key, 16, "c%s", id);
}

/* NVS blob length includes the terminating NUL. Blob supports larger action
   maps than NVS strings (whose per-entry limit is one flash page). A source
   identity and MAC guard avoid using a different board's old map. */
static cJSON *read_cache(const gateway_air_t *air)
{
    if (!air || strlen(air->air_id) != 6) return NULL;
    char key[16];
    key_for(air->air_id, key);
    nvs_handle_t h;
    if (nvs_open(CACHE_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return NULL;
    size_t size = 0;
    esp_err_t err = nvs_get_blob(h, key, NULL, &size);
    if (err != ESP_OK || size < 8 || size > CACHE_MAX_BYTES) {
        nvs_close(h);
        return NULL;
    }
    char *raw = malloc(size);
    if (!raw) { nvs_close(h); return NULL; }
    err = nvs_get_blob(h, key, raw, &size);
    nvs_close(h);
    cJSON *doc = err == ESP_OK && raw[size - 1] == '\0' ? cJSON_Parse(raw) : NULL;
    free(raw);
    const cJSON *mac = cJSON_GetObjectItemCaseSensitive(doc, "source_mac");
    char expected[13];
    snprintf(expected, sizeof(expected), "%02x%02x%02x%02x%02x%02x",
             air->address[0], air->address[1], air->address[2],
             air->address[3], air->address[4], air->address[5]);
    if (!gateway_actions_validate(doc) ||
        strcmp(cJSON_GetObjectItemCaseSensitive(doc, "device_id")->valuestring, air->air_id) ||
        !cJSON_IsString(mac) || strcmp(mac->valuestring, expected)) {
        cJSON_Delete(doc);
        return NULL;
    }
    return doc;
}

#if GATEWAY_AIR_BOARD
cJSON *gateway_actions_document(const gateway_air_t *air) { return read_cache(air); }

bool gateway_actions_store(const gateway_air_t *air, const cJSON *source,
                           char *error, size_t error_capacity)
{
    if (!air || !gateway_actions_validate(source) ||
        strcmp(cJSON_GetObjectItemCaseSensitive(source, "device_id")->valuestring, air->air_id)) {
        snprintf(error, error_capacity, "invalid board action map");
        return false;
    }
    cJSON *doc = cJSON_Duplicate(source, true);
    if (!doc) { snprintf(error, error_capacity, "allocation"); return false; }
    cJSON_DeleteItemFromObjectCaseSensitive(doc, "source_mac");
    char mac[13];
    snprintf(mac, sizeof(mac), "%02x%02x%02x%02x%02x%02x",
             air->address[0], air->address[1], air->address[2],
             air->address[3], air->address[4], air->address[5]);
    cJSON_AddStringToObject(doc, "source_mac", mac);
    char *raw = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    if (!raw) { snprintf(error, error_capacity, "allocation"); return false; }
    size_t length = strlen(raw) + 1;
    if (length > CACHE_MAX_BYTES) {
        cJSON_free(raw); snprintf(error, error_capacity, "action map too large"); return false;
    }
    char key[16]; key_for(air->air_id, key);
    nvs_handle_t h;
    esp_err_t err = nvs_open(CACHE_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, key, raw, length);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    cJSON_free(raw);
    if (err != ESP_OK) { snprintf(error, error_capacity, "NVS: %s", esp_err_to_name(err)); return false; }
    return true;
}
#endif

void gateway_actions_init(void)
{
    s_health = calloc(LUMA_AIR_MAX, sizeof(sync_health_t));
    s_health_lock = xSemaphoreCreateMutex();
    if (!s_health || !s_health_lock) return;
    ESP_LOGI(TAG, "action cache is Air-owned, gateway only persists verified replicas");
}

void gateway_actions_sync_result(const gateway_air_t *air, bool ok, const char *reason)
{
    if (!air || !s_health_lock) return;
    xSemaphoreTake(s_health_lock, portMAX_DELAY);
    unsigned slot = LUMA_AIR_MAX;
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
        if (!strcmp(s_health[i].id, air->air_id) &&
            !memcmp(s_health[i].mac, air->address, 6)) { slot = i; break; }
    if (slot == LUMA_AIR_MAX)
        for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
            if (!s_health[i].id[0]) { slot = i; break; }
    if (slot < LUMA_AIR_MAX) {
        sync_health_t *row = &s_health[slot];
        snprintf(row->id, sizeof(row->id), "%s", air->air_id);
        memcpy(row->mac, air->address, 6);
        row->attempted = true;
        row->last_ok = ok;
        snprintf(row->reason, sizeof(row->reason), "%s", ok ? "" : reason ? reason : "sync failed");
    }
    xSemaphoreGive(s_health_lock);
}

void gateway_actions_health(const gateway_air_t *air, char state[16], char reason[72])
{
    snprintf(state, 16, "missing");
    reason[0] = 0;
    if (!air) return;
    char rev[9];
    bool cached = gateway_actions_status(air, rev);
    snprintf(state, 16, "%s", cached ? "cached" : "missing");
    if (!s_health_lock) return;
    xSemaphoreTake(s_health_lock, portMAX_DELAY);
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i) {
        const sync_health_t *row = &s_health[i];
        if (!row->attempted || strcmp(row->id, air->air_id) ||
            memcmp(row->mac, air->address, 6)) continue;
        snprintf(state, 16, "%s", !row->last_ok ? (cached ? "stale" : "error") :
                 air->wifi == 3 ? "synced" : "cached");
        snprintf(reason, 72, "%s", row->reason);
        break;
    }
    xSemaphoreGive(s_health_lock);
}

bool gateway_actions_sync(const gateway_air_t *air, char *error, size_t error_capacity)
{
    if (!air || !air->air_id[0]) return false;
    cJSON *doc = gateway_lan_actions(air, error, error_capacity);
    if (!doc) return false;
    bool valid = gateway_actions_validate(doc) &&
                 !strcmp(cJSON_GetObjectItemCaseSensitive(doc, "device_id")->valuestring, air->air_id);
    if (!valid) {
        cJSON_Delete(doc);
        snprintf(error, error_capacity, "invalid Air action map or source identity");
        return false;
    }
    const cJSON *fresh = cJSON_GetObjectItemCaseSensitive(doc, "actions_revision");
    cJSON *previous = read_cache(air);
    const cJSON *old = cJSON_GetObjectItemCaseSensitive(previous, "actions_revision");
    if (cJSON_IsString(old) && !strcmp(old->valuestring, fresh->valuestring)) {
        cJSON_Delete(previous);
        cJSON_Delete(doc);
        return true;
    }
    cJSON_Delete(previous);
    char mac[13];
    snprintf(mac, sizeof(mac), "%02x%02x%02x%02x%02x%02x",
             air->address[0], air->address[1], air->address[2],
             air->address[3], air->address[4], air->address[5]);
    cJSON_AddStringToObject(doc, "source_mac", mac);
    char *raw = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    if (!raw) { snprintf(error, error_capacity, "cache serialization allocation"); return false; }
    size_t length = strlen(raw) + 1;
    if (length > CACHE_MAX_BYTES) {
        cJSON_free(raw);
        snprintf(error, error_capacity, "action map too large");
        return false;
    }
    char key[16]; key_for(air->air_id, key);
    nvs_handle_t h;
    esp_err_t err = nvs_open(CACHE_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, key, raw, length);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    cJSON_free(raw);
    if (err != ESP_OK) {
        snprintf(error, error_capacity, "NVS cache: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "Air %s action map synchronized", air->air_id);
    return true;
}

bool gateway_actions_get(const gateway_air_t *air, unsigned key, unsigned gesture,
                         char *json, size_t capacity, char revision[9])
{
    if (!json || !capacity || !revision || key < 1 || key > 3) return false;
    cJSON *doc = read_cache(air);
    if (!doc) return false;
    const char *name = group_name(gesture);
    const cJSON *group = name ? cJSON_GetObjectItemCaseSensitive(doc, name) : NULL;
    const cJSON *actions = cJSON_GetArrayItem(group, key - 1);
    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(doc, "actions_revision");
    char *raw = cJSON_PrintUnformatted(actions);
    bool ok = raw && rev && strlen(raw) < capacity;
    if (ok) {
        strcpy(json, raw);
        snprintf(revision, 9, "%s", rev->valuestring);
    }
    cJSON_free(raw);
    cJSON_Delete(doc);
    return ok;
}

bool gateway_actions_status(const gateway_air_t *air, char revision[9])
{
    cJSON *doc = read_cache(air);
    if (!doc) return false;
    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(doc, "actions_revision");
    bool valid = cJSON_IsString(rev);
    if (valid) snprintf(revision, 9, "%s", rev->valuestring);
    cJSON_Delete(doc);
    return valid;
}
