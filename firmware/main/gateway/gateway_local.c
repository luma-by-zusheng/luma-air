#include "gateway_local.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOCAL_COUNT (LUMA_AIR_MAX * 3)
typedef struct {
    char air_id[7], name[65], ip[16];
    air_local_target_t target;
    uint8_t key, enabled[3], action[3];
} local_binding_t;

/* gateway-0.2.4 saved only the short-press action. */
typedef struct {
    char air_id[7], name[65], ip[16];
    air_local_target_t target;
    uint8_t key, enabled, action;
} local_binding_v1_t;

typedef struct { char air_id[7]; uint8_t mqtt_first; } route_preference_t;

#define BINDINGS_BYTES (LOCAL_COUNT * sizeof(local_binding_t))
#define ROUTES_BYTES (LUMA_AIR_MAX * sizeof(route_preference_t))
static local_binding_t *bindings;
static route_preference_t *routes;
static SemaphoreHandle_t lock;

static int gesture_index(unsigned gesture)
{
    if (gesture == 1) return 0;
    if (gesture == 4) return 1;
    if (gesture == 2) return 2;
    return -1;
}

static local_binding_t *find(const char *air_id, unsigned key)
{
    for (unsigned i = 0; i < LOCAL_COUNT; ++i)
        if (bindings[i].key == key && !strcmp(bindings[i].air_id, air_id)) return &bindings[i];
    return NULL;
}

static bool private_ip(const char *ip)
{
    struct in_addr address;
    if (inet_pton(AF_INET, ip, &address) != 1) return false;
    uint32_t n = ntohl(address.s_addr);
    return (n & 255u) != 0 && (n & 255u) != 255 &&
        ((n >> 24) == 10 || (n >> 20) == 0xac1 || (n >> 16) == 0xc0a8);
}

static bool valid(const local_binding_t *b)
{
    return b->air_id[6] == 0 && b->key >= 1 && b->key <= 3 &&
        b->enabled[0] <= 1 && b->enabled[1] <= 1 && b->enabled[2] <= 1 &&
        b->action[0] <= AIR_LOCAL_OFF && b->action[1] <= AIR_LOCAL_OFF &&
        b->action[2] <= AIR_LOCAL_OFF &&
        memchr(b->name, 0, sizeof(b->name)) && memchr(b->ip, 0, sizeof(b->ip)) &&
        (!(b->enabled[0] || b->enabled[1] || b->enabled[2]) ||
         (b->name[0] && private_ip(b->ip) && b->target.did &&
          b->target.siid && b->target.piid));
}

static bool persist(void)
{
    nvs_handle_t h;
    if (nvs_open("gwlocal", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e = nvs_set_blob(h, "v2", bindings, BINDINGS_BYTES);
    if (e == ESP_OK) {
        esp_err_t old = nvs_erase_key(h, "v1");
        if (old != ESP_OK && old != ESP_ERR_NVS_NOT_FOUND) e = old;
    }
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK;
}

void gateway_local_init(void)
{
    bindings = calloc(LOCAL_COUNT, sizeof(local_binding_t));
    routes = calloc(LUMA_AIR_MAX, sizeof(route_preference_t));
    lock = xSemaphoreCreateMutex();
    assert(bindings && routes && lock);
    nvs_handle_t h;
    if (nvs_open("gwlocal", NVS_READONLY, &h) == ESP_OK) {
        size_t size = BINDINGS_BYTES;
        if (nvs_get_blob(h, "v2", bindings, &size) != ESP_OK || size != BINDINGS_BYTES) {
            local_binding_v1_t *previous = calloc(LOCAL_COUNT, sizeof(*previous));
            size = LOCAL_COUNT * sizeof(*previous);
            if (previous && nvs_get_blob(h, "v1", previous, &size) == ESP_OK &&
                size == LOCAL_COUNT * sizeof(*previous)) {
                for (unsigned i = 0; i < LOCAL_COUNT; ++i) {
                    memcpy(bindings[i].air_id, previous[i].air_id, sizeof(previous[i].air_id));
                    memcpy(bindings[i].name, previous[i].name, sizeof(previous[i].name));
                    memcpy(bindings[i].ip, previous[i].ip, sizeof(previous[i].ip));
                    bindings[i].target = previous[i].target;
                    bindings[i].key = previous[i].key;
                    bindings[i].enabled[0] = previous[i].enabled;
                    bindings[i].action[0] = previous[i].action;
                }
            }
            free(previous);
        }
        size = ROUTES_BYTES;
        if (nvs_get_blob(h, "route", routes, &size) != ESP_OK || size != ROUTES_BYTES)
            memset(routes, 0, ROUTES_BYTES);
        nvs_close(h);
    }
    for (unsigned i = 0; i < LOCAL_COUNT; ++i)
        if (!valid(&bindings[i])) memset(&bindings[i], 0, sizeof(bindings[i]));
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
        if (routes[i].air_id[6] || routes[i].mqtt_first > 1)
            memset(&routes[i], 0, sizeof(routes[i]));
}

bool gateway_local_owns(const char *air_id, unsigned key, unsigned gesture)
{
    int index = gesture_index(gesture);
    if (index < 0) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    local_binding_t *b = find(air_id, key);
    bool owned = b && b->enabled[index];
    xSemaphoreGive(lock);
    return owned;
}

static size_t exchange(void *context, const uint8_t *out, size_t length,
                       uint8_t *in, size_t capacity)
{
    int fd = *(int *)context;
    if (send(fd, out, length, 0) != (int)length) return 0;
    int n = recv(fd, in, capacity, 0);
    return n > 0 ? (size_t)n : 0;
}

static air_local_result_t run(const local_binding_t *b, air_local_action_t action)
{
    air_local_result_t result = AIR_LOCAL_UNREACHABLE;
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return result;
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(54321)};
    struct timeval timeout = {.tv_sec = 1, .tv_usec = 0};
    if (inet_pton(AF_INET, b->ip, &peer.sin_addr) == 1 &&
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0 &&
        connect(fd, (struct sockaddr *)&peer, sizeof(peer)) == 0) {
        uint32_t id = 1 + esp_random() % 0x7ffffffbu;
        result = air_local_run(&b->target, action, id, exchange, &fd);
    }
    close(fd);
    return result;
}

air_local_result_t gateway_local_execute(const char *air_id, unsigned key, unsigned gesture)
{
    local_binding_t copy = {0};
    int index = gesture_index(gesture);
    if (index < 0) return AIR_LOCAL_INVALID;
    xSemaphoreTake(lock, portMAX_DELAY);
    local_binding_t *b = find(air_id, key);
    if (b && b->enabled[index]) copy = *b;
    xSemaphoreGive(lock);
    if (!copy.enabled[index]) return AIR_LOCAL_INVALID;
    air_local_result_t result = run(&copy, (air_local_action_t)copy.action[index]);
    memset(&copy, 0, sizeof(copy));
    return result;
}

cJSON *gateway_local_status(const char *air_id)
{
    cJSON *array = cJSON_CreateArray();
    if (!array) return NULL;
    xSemaphoreTake(lock, portMAX_DELAY);
    static const unsigned gestures[] = {1, 4, 2};
    for (unsigned key = 1; key <= 3; ++key) for (unsigned index = 0; index < 3; ++index) {
        local_binding_t *b = find(air_id, key);
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "key", key);
        cJSON_AddNumberToObject(item, "gesture", gestures[index]);
        cJSON_AddBoolToObject(item, "enabled", b && b->enabled[index]);
        cJSON_AddStringToObject(item, "name", b ? b->name : "");
        cJSON_AddStringToObject(item, "ip", b ? b->ip : "");
        cJSON_AddNumberToObject(item, "did", b ? b->target.did : 0);
        cJSON_AddNumberToObject(item, "siid", b ? b->target.siid : 0);
        cJSON_AddNumberToObject(item, "piid", b ? b->target.piid : 0);
        cJSON_AddNumberToObject(item, "action", b ? b->action[index] : 0);
        cJSON_AddBoolToObject(item, "token_saved", b && b->target.did);
        cJSON_AddItemToArray(array, item);
    }
    xSemaphoreGive(lock);
    return array;
}

static bool number(const cJSON *j, const char *name, uint32_t min, uint32_t max, uint32_t *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, name);
    if (!cJSON_IsNumber(v) || v->valuedouble < min || v->valuedouble > max) return false;
    *out = (uint32_t)v->valuedouble;
    return v->valuedouble == (double)*out;
}

static bool string(const cJSON *j, const char *name, char *out, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, name);
    if (!cJSON_IsString(v) || !v->valuestring || strlen(v->valuestring) >= cap) return false;
    strcpy(out, v->valuestring);
    return true;
}

const char *gateway_local_save(const char *air_id, const cJSON *config)
{
    uint32_t key, gesture, value;
    if (!number(config, "key", 1, 3, &key)) return "invalid_key";
    if (!number(config, "gesture", 1, 4, &gesture) || gesture_index(gesture) < 0)
        return "invalid_gesture";
    int index = gesture_index(gesture);
    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(config, "enabled");
    if (!cJSON_IsBool(enabled)) return "invalid_config";
    local_binding_t next = {.key = (uint8_t)key};
    strcpy(next.air_id, air_id);
    xSemaphoreTake(lock, portMAX_DELAY);
    local_binding_t *current = find(air_id, key);
    if (current) next = *current;
    xSemaphoreGive(lock);
    next.enabled[index] = cJSON_IsTrue(enabled);
    if (next.enabled[index]) {
        char token[33];
        if (!string(config, "name", next.name, sizeof(next.name)) ||
            !string(config, "ip", next.ip, sizeof(next.ip)) ||
            !string(config, "token", token, sizeof(token)) ||
            !number(config, "did", 1, UINT32_MAX, &next.target.did) ||
            !number(config, "siid", 1, 255, &value)) return "invalid_config";
        next.target.siid = (uint8_t)value;
        if (!number(config, "piid", 1, 255, &value)) return "invalid_config";
        next.target.piid = (uint8_t)value;
        if (!number(config, "action", 0, 2, &value)) return "invalid_config";
        next.action[index] = (uint8_t)value;
        if (!valid(&next)) return "invalid_config";
        if (!token[0]) {
            bool same = current && current->target.did == next.target.did;
            if (same) memcpy(next.target.token, current->target.token, 16);
            if (!same) return "token_required";
        } else {
            if (strlen(token) != 32 || strspn(token, "0123456789abcdefABCDEF") != 32) return "invalid_token";
            for (int i = 0; i < 16; ++i) {
                unsigned byte;
                sscanf(token + i * 2, "%2x", &byte);
                next.target.token[i] = (uint8_t)byte;
            }
        }
        memset(token, 0, sizeof(token));
        if (run(&next, AIR_LOCAL_PROBE) != AIR_LOCAL_OK) {
            memset(&next, 0, sizeof(next));
            return "probe_failed";
        }
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    local_binding_t *slot = find(air_id, key);
    if (!slot) for (unsigned i = 0; i < LOCAL_COUNT; ++i)
        if (!bindings[i].key) { slot = &bindings[i]; break; }
    if (!slot) { xSemaphoreGive(lock); return "storage_full"; }
    local_binding_t old = *slot;
    *slot = next;
    bool saved = persist();
    if (!saved) *slot = old;
    xSemaphoreGive(lock);
    memset(&next, 0, sizeof(next));
    memset(&old, 0, sizeof(old));
    return saved ? NULL : "storage_failed";
}

bool gateway_local_mqtt_first(const char *air_id)
{
    bool mqtt_first = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
        if (!strcmp(routes[i].air_id, air_id)) { mqtt_first = routes[i].mqtt_first; break; }
    xSemaphoreGive(lock);
    return mqtt_first;
}

const char *gateway_local_set_priority(const char *air_id, const char *priority)
{
    if (!priority || (strcmp(priority, "lan") && strcmp(priority, "mqtt")))
        return "invalid_priority";
    xSemaphoreTake(lock, portMAX_DELAY);
    route_preference_t *slot = NULL;
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
        if (!strcmp(routes[i].air_id, air_id)) { slot = &routes[i]; break; }
    if (!slot) for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
        if (!routes[i].air_id[0]) { slot = &routes[i]; break; }
    if (!slot) { xSemaphoreGive(lock); return "storage_full"; }
    route_preference_t previous = *slot;
    strcpy(slot->air_id, air_id);
    slot->mqtt_first = !strcmp(priority, "mqtt");
    nvs_handle_t h;
    esp_err_t err = nvs_open("gwlocal", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, "route", routes, ROUTES_BYTES);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) *slot = previous;
    xSemaphoreGive(lock);
    return err == ESP_OK ? NULL : "storage_failed";
}

bool gateway_local_remove(const char *air_id)
{
    local_binding_t old[3] = {0};
    unsigned slots[3], count = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (unsigned i = 0; i < LOCAL_COUNT; ++i)
        if (!strcmp(bindings[i].air_id, air_id)) ++count;
    if (count > 3) { xSemaphoreGive(lock); return false; }
    count = 0;
    for (unsigned i = 0; i < LOCAL_COUNT; ++i) {
        if (strcmp(bindings[i].air_id, air_id)) continue;
        old[count] = bindings[i];
        slots[count++] = i;
        memset(&bindings[i], 0, sizeof(bindings[i]));
    }
    route_preference_t previous_route = {0};
    route_preference_t *route = NULL;
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
        if (!strcmp(routes[i].air_id, air_id)) { route = &routes[i]; break; }
    if (route) { previous_route = *route; memset(route, 0, sizeof(*route)); }
    bool saved = count == 0 || persist();
    if (saved && route) {
        nvs_handle_t h;
        esp_err_t err = nvs_open("gwlocal", NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_blob(h, "route", routes, ROUTES_BYTES);
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        saved = err == ESP_OK;
    }
    if (!saved) for (unsigned i = 0; i < count; ++i) bindings[slots[i]] = old[i];
    if (!saved && route) *route = previous_route;
    xSemaphoreGive(lock);
    memset(old, 0, sizeof(old));
    return saved;
}
