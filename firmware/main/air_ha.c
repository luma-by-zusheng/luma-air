#include "air_ha.h"
#include "air_ha_delivery.h"
#include "air_ha_lan.h"
#include "air_event.h"
#include "air_evtlog.h"
#include "air_config.h"
#include "air_product.h"
#include <stdatomic.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "air_network.h"
#include "air_battery.h"
#include "air_led.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#define HA_REQUEST_TIMEOUT_MS 12000
/* A name refresh runs while the reader waits on the discovery poll, so it gets
 * its own, shorter budget. The client is created for this one call, so a cold
 * DNS lookup and TLS handshake are part of the cost. */
#define HA_LAN_TIMEOUT_MS 10000
/* One bounded entry per requested device: 16 * ("did" + a 32-character name that
 * may be 4 bytes per character + JSON scaffolding) stays inside this. */
#define HA_LAN_RESPONSE_CAP 3072

typedef struct {
    char *body;
    size_t capacity;
    size_t length;
    bool overflow;
} response_capture_t;

typedef struct {
    uint8_t key;
    air_key_gesture_t gesture;
    uint32_t feedback;
    air_event_t identity;
    air_route_t route;
} key_event_t;

static const char *TAG = "air_ha";
static air_ha_config_t *s_config_ptr;
#define s_config (*s_config_ptr)
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_webhook_lock;
static QueueHandle_t s_events;
static TaskHandle_t s_ha_worker;
static volatile const char *s_state = "not_linked";
static volatile uint32_t s_sent;
static volatile uint32_t s_failed;
static atomic_uint s_expired;
static atomic_uint s_sync_started_ms;
static atomic_int s_route = AIR_ROUTE_HA;
static volatile uint32_t s_last_action_ms;
static volatile uint32_t s_last_event_ms;
static volatile uint32_t s_last_total_ms;
static esp_http_client_handle_t s_webhook_client;
static response_capture_t s_webhook_capture;
static char s_webhook_url[320];
static char s_webhook_response[512];

static esp_err_t capture_response(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key && event->header_value &&
        strcasecmp(event->header_key, "Date") == 0) {
        (void)air_network_sync_clock_from_http_date(event->header_value, "ha_hdr");
        return ESP_OK;
    }
    if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    response_capture_t *capture = event->user_data;
    if (!capture || !event->data || event->data_len <= 0) return ESP_OK;
    size_t length = (size_t)event->data_len;
    size_t remaining = capture->capacity - capture->length - 1;
    if (length > remaining) {
        capture->overflow = true;
        length = remaining;
    }
    memcpy(capture->body + capture->length, event->data, length);
    capture->length += length;
    capture->body[capture->length] = '\0';
    return ESP_OK;
}

static esp_err_t request(const char *url, esp_http_client_method_t method,
                         const char *content_type, const char *body, const char *bearer,
                         char *response, size_t capacity, uint32_t timeout_ms, int *status)
{
    if (!url || !response || capacity == 0) return ESP_ERR_INVALID_ARG;
    response[0] = '\0';
    response_capture_t capture = {.body = response, .capacity = capacity};
    esp_http_client_config_t config = {
        .url = url,
        .method = method,
        .event_handler = capture_response,
        .user_data = &capture,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = timeout_ms,
        .buffer_size = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return ESP_ERR_NO_MEM;
    if (content_type) esp_http_client_set_header(client, "Content-Type", content_type);
    char *auth = NULL;
    if (bearer) {
        size_t length = strlen(bearer) + sizeof("Bearer ");
        auth = malloc(length);
        if (!auth) { esp_http_client_cleanup(client); return ESP_ERR_NO_MEM; }
        snprintf(auth, length, "Bearer %s", bearer);
        esp_http_client_set_header(client, "Authorization", auth);
    }
    if (body) esp_http_client_set_post_field(client, body, strlen(body));
    esp_err_t err = esp_http_client_perform(client);
    int code = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
    if (status) *status = code;
    if (code > 0) air_network_response_received();
    esp_http_client_cleanup(client);
    if (auth) { memset(auth, 0, strlen(auth)); free(auth); }
    return capture.overflow ? ESP_ERR_NO_MEM : err;
}

static bool valid_ha_url(const char *url)
{
    /* http is accepted deliberately: this device posts from the owner
       home network to their own reverse proxy, and a second TLS context
       on top of MQTT did not fit in the heap anyway (mbedtls -0x7F00). */
    size_t offset = 0;
    if (!url) return false;
    if (strncmp(url, "https://", 8) == 0) offset = 8;
    else if (strncmp(url, "http://", 7) == 0) offset = 7;
    else return false;
    if (strlen(url) >= AIR_HA_URL_CAP) return false;
    const char *host = url + offset;
    if (!*host || *host == '.') return false;
    for (const char *p = host; *p; ++p) {
        if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '-' || *p == ':')) return false;
    }
    return true;
}

static bool valid_scene(const char *scene)
{
    if (!scene) return false;
    if (!*scene) return true;
    if ((strncmp(scene, "scene.", 6) != 0 && strncmp(scene, "light.", 6) != 0 &&
         strncmp(scene, "script.", 7) != 0 && strncmp(scene, "switch.", 7) != 0) ||
        strlen(scene) >= AIR_HA_SCENE_CAP) return false;
    const char *suffix = strchr(scene, '.') + 1;
    for (const char *p = suffix; *p; ++p) {
        if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p) || *p == '_')) return false;
    }
    return *suffix != '\0';
}

static esp_err_t read_string(nvs_handle_t handle, const char *name, char *out, size_t capacity)
{
    size_t size = capacity;
    esp_err_t err = nvs_get_str(handle, name, out, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) { out[0] = '\0'; return ESP_OK; }
    return err;
}

static esp_err_t save_config(const air_ha_config_t *config)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airha", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    if (err == ESP_OK) err = nvs_set_u8(handle, "route", atomic_load(&s_route));
    if (err == ESP_OK) err = nvs_set_str(handle, "url", config->url);
    if (err == ESP_OK) err = nvs_set_str(handle, "webhook", config->webhook_id);
    if (err == ESP_OK) err = nvs_set_str(handle, "options", config->available_scenes);
    for (int i = 0; i < 3 && err == ESP_OK; ++i) {
        char key[12];
        snprintf(key, sizeof(key), "scene%d", i);
        err = nvs_set_str(handle, key, config->scenes[i]);
        if (err == ESP_OK) {
            snprintf(key, sizeof(key), "prog%d", i);
            err = nvs_set_str(handle, key, config->programs[i]);
        }
        if (err == ESP_OK) {
            snprintf(key, sizeof(key), "lprog%d", i);
            err = nvs_set_str(handle, key, config->long_programs[i]);
        }
        if (err == ESP_OK) {
            snprintf(key, sizeof(key), "dprog%d", i);
            err = nvs_set_str(handle, key, config->double_programs[i]);
        }
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t air_ha_load(void)
{
    if (!s_config_ptr) s_config_ptr = calloc(1, sizeof(air_ha_config_t));
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_webhook_lock) s_webhook_lock = xSemaphoreCreateMutex();
    if (!s_config_ptr || !s_lock || !s_webhook_lock) return ESP_ERR_NO_MEM;
    memset(&s_config, 0, sizeof(s_config));
    snprintf(s_config.available_scenes, sizeof(s_config.available_scenes), "[]");
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airha", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        air_config_t network;
        if (air_config_load(&network) == ESP_OK && air_config_has_mqtt(&network))
            atomic_store(&s_route, AIR_ROUTE_MQTT);
        memset(&network, 0, sizeof(network));
        return ESP_OK;
    }
    if (err != ESP_OK) return err;
    err = read_string(handle, "url", s_config.url, sizeof(s_config.url));
    if (err == ESP_OK) err = read_string(handle, "webhook", s_config.webhook_id, sizeof(s_config.webhook_id));
    if (err == ESP_OK) {
        esp_err_t optional = read_string(handle, "options", s_config.available_scenes, sizeof(s_config.available_scenes));
        if (optional == ESP_ERR_NVS_NOT_FOUND || s_config.available_scenes[0] == '\0') {
            snprintf(s_config.available_scenes, sizeof(s_config.available_scenes), "[]");
        } else if (optional != ESP_OK) err = optional;
    }
    for (int i = 0; i < 3 && err == ESP_OK; ++i) {
        char key[12];
        snprintf(key, sizeof(key), "scene%d", i);
        err = read_string(handle, key, s_config.scenes[i], sizeof(s_config.scenes[i]));
        if (err == ESP_OK) {
            snprintf(key, sizeof(key), "prog%d", i);
            err = read_string(handle, key, s_config.programs[i], sizeof(s_config.programs[i]));
        }
        if (err == ESP_OK) {
            snprintf(key, sizeof(key), "lprog%d", i);
            err = read_string(handle, key, s_config.long_programs[i], sizeof(s_config.long_programs[i]));
        }
        if (err == ESP_OK) {
            snprintf(key, sizeof(key), "dprog%d", i);
            err = read_string(handle, key, s_config.double_programs[i], sizeof(s_config.double_programs[i]));
        }
    }
    uint8_t route = AIR_ROUTE_HA;
    esp_err_t route_err = nvs_get_u8(handle, "route", &route);
    if (route_err == ESP_ERR_NVS_NOT_FOUND) {
        route = s_config.webhook_id[0] ? AIR_ROUTE_DIRECT : AIR_ROUTE_MQTT;
    } else if (route_err != ESP_OK || route > AIR_ROUTE_MIJIA) {
        nvs_close(handle);
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store(&s_route, route);
    nvs_close(handle);
    if (err == ESP_OK && s_config.webhook_id[0]) s_state = "linked";
    return err;
}

void air_ha_get_config(air_ha_config_t *out)
{
    if (!out) return;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_config;
    if (s_lock) xSemaphoreGive(s_lock);
}

uint32_t air_ha_actions_revision(void)
{
    uint32_t hash = 2166136261u; /* FNV-1a, constant for unchanged actions */
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    for (unsigned key = 0; key < 3; ++key) {
        const char *fields[] = {s_config.scenes[key], s_config.programs[key],
                                s_config.long_programs[key], s_config.double_programs[key]};
        for (unsigned part = 0; part < 4; ++part) {
            for (const unsigned char *p = (const unsigned char *)fields[part]; *p; ++p)
                hash = (hash ^ *p) * 16777619u;
            hash = (hash ^ 0xffu) * 16777619u;
        }
    }
    if (s_lock) xSemaphoreGive(s_lock);
    return hash ? hash : 1u;
}

bool air_ha_action_list(unsigned key, air_key_gesture_t gesture, char *out, size_t capacity)
{
    if (key >= 3 || !out || capacity < 3) return false;
    char source[AIR_HA_PROGRAM_CAP], scene[AIR_HA_SCENE_CAP];
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    const char *src = gesture == AIR_KEY_LONG ? s_config.long_programs[key] :
                      gesture == AIR_KEY_DOUBLE ? s_config.double_programs[key] :
                      gesture == AIR_KEY_SHORT ? s_config.programs[key] : NULL;
    if (!src) { if (s_lock) xSemaphoreGive(s_lock); return false; }
    snprintf(source, sizeof(source), "%s", src);
    snprintf(scene, sizeof(scene), "%s", s_config.scenes[key]);
    if (s_lock) xSemaphoreGive(s_lock);
    if (source[0]) {
        cJSON *parsed = cJSON_Parse(source);
        bool valid = cJSON_IsArray(parsed);
        cJSON_Delete(parsed);
        if (!valid || strlen(source) >= capacity) return false;
        strcpy(out, source);
        return true;
    }
    if (gesture != AIR_KEY_SHORT || !scene[0]) {
        strcpy(out, "[]");
        return true;
    }
    const char *service = !strncmp(scene, "light.", 6) || !strncmp(scene, "switch.", 7)
                          ? "toggle" : "turn_on";
    int len = snprintf(out, capacity, "[{\"entity_id\":\"%s\",\"service\":\"%s\"}]",
                       scene, service);
    return len > 0 && (size_t)len < capacity;
}

bool air_ha_ui_field(air_ha_ui_field_t field, unsigned key, char *out, size_t capacity)
{
    if (!out || !capacity) return false;
    if (key >= 3 && field != AIR_HA_UI_URL && field != AIR_HA_UI_OPTIONS) return false;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    const char *source = NULL;
    switch (field) {
    case AIR_HA_UI_URL: source = s_config.url; break;
    case AIR_HA_UI_SCENE: source = s_config.scenes[key]; break;
    case AIR_HA_UI_PROGRAM: source = s_config.programs[key]; break;
    case AIR_HA_UI_LONG_PROGRAM: source = s_config.long_programs[key]; break;
    case AIR_HA_UI_DOUBLE_PROGRAM: source = s_config.double_programs[key]; break;
    case AIR_HA_UI_OPTIONS: source = s_config.available_scenes; break;
    }
    bool fits = source && strlen(source) < capacity;
    if (fits) memcpy(out, source, strlen(source) + 1);
    if (s_lock) xSemaphoreGive(s_lock);
    return fits;
}

bool air_ha_linked(void) { return s_config.url[0] && s_config.webhook_id[0]; }
const char *air_ha_state(void) { return (const char *)s_state; }
uint32_t air_ha_events_sent(void) { return s_sent; }
uint32_t air_ha_events_failed(void) { return s_failed; }
uint32_t air_ha_last_action_ms(void) { return s_last_action_ms; }
uint32_t air_ha_last_event_ms(void) { return s_last_event_ms; }
uint32_t air_ha_last_total_ms(void) { return s_last_total_ms; }


air_route_t air_ha_route(void) { return (air_route_t)atomic_load(&s_route); }
uint32_t air_ha_events_expired(void) { return atomic_load(&s_expired); }
esp_err_t air_ha_set_route(air_route_t route)
{
    air_route_t max_route = CONFIG_LUMA_WIFI_PRODUCT ? AIR_ROUTE_MIJIA : AIR_ROUTE_MQTT;
    if (route < AIR_ROUTE_DIRECT || route > max_route) return ESP_ERR_INVALID_ARG;
    if (route != AIR_ROUTE_MQTT && route != AIR_ROUTE_MIJIA && !air_ha_linked()) return ESP_ERR_INVALID_STATE;
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airha", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(handle, "route", route);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err == ESP_OK) atomic_store(&s_route, route);
    return err;
}

static bool encode_component(const char *source, char *out, size_t capacity)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)source; *p; ++p) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            if (used + 2 > capacity) return false;
            out[used++] = *p;
        } else {
            if (used + 4 > capacity) return false;
            out[used++] = '%';
            out[used++] = hex[*p >> 4];
            out[used++] = hex[*p & 15];
        }
    }
    out[used] = '\0';
    return true;
}

static void set_reason(char *out, size_t capacity, const char *message)
{
    if (out && capacity) snprintf(out, capacity, "%s", message);
}

esp_err_t air_ha_link(const char *url, const char *code, const char *client_id,
                      char *reason, size_t reason_capacity)
{
    if (!valid_ha_url(url) || !code || !*code || strlen(code) > 128 ||
        !client_id || strncmp(client_id, "http://", 7) != 0 || strlen(client_id) > 96) {
        set_reason(reason, reason_capacity, "授权参数无效");
        return ESP_ERR_INVALID_ARG;
    }
    char encoded_code[385], encoded_client[289], endpoint[224], body[740];
    if (!encode_component(code, encoded_code, sizeof(encoded_code)) ||
        !encode_component(client_id, encoded_client, sizeof(encoded_client))) {
        set_reason(reason, reason_capacity, "授权参数过长");
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(endpoint, sizeof(endpoint), "%s/auth/token", url);
    snprintf(body, sizeof(body), "grant_type=authorization_code&code=%s&client_id=%s",
             encoded_code, encoded_client);
    char *response = calloc(1, 4096);
    air_ha_config_t *next = calloc(1, sizeof(*next));
    if (!response || !next) {
        free(response); free(next);
        set_reason(reason, reason_capacity, "设备内存不足");
        return ESP_ERR_NO_MEM;
    }
    s_state = "linking";
    int status = 0;
    esp_err_t err = request(endpoint, HTTP_METHOD_POST, "application/x-www-form-urlencoded",
                            body, NULL, response, 4096, HA_REQUEST_TIMEOUT_MS, &status);
    memset(body, 0, sizeof(body));
    if (err != ESP_OK || status != 200) {
        set_reason(reason, reason_capacity, "HA 授权码交换失败");
        goto failed;
    }
    cJSON *token = cJSON_Parse(response);
    cJSON *access = cJSON_GetObjectItemCaseSensitive(token, "access_token");
    if (!cJSON_IsString(access) || !access->valuestring) {
        cJSON_Delete(token);
        set_reason(reason, reason_capacity, "HA 未返回访问令牌");
        err = ESP_FAIL;
        goto failed;
    }
    char *access_token = strdup(access->valuestring);
    memset(access->valuestring, 0, strlen(access->valuestring));
    cJSON_Delete(token);
    memset(response, 0, 4096);
    if (!access_token) { err = ESP_ERR_NO_MEM; goto failed; }

    // A new OAuth grant can refresh scene names without registering a duplicate device.
    air_ha_get_config(next);
    if (next->webhook_id[0] && strcmp(next->url, url) == 0) goto fetch_scenes;
    memset(next, 0, sizeof(*next));

    cJSON *registration = cJSON_CreateObject();
    char name[48], device_id[32];
    snprintf(device_id, sizeof(device_id), "luma_air_%s", air_network_device_id());
    snprintf(name, sizeof(name), "Luma Air %s", air_network_device_id());
    cJSON_AddStringToObject(registration, "device_id", device_id);
    cJSON_AddStringToObject(registration, "app_id", "cc.luma.air");
    cJSON_AddStringToObject(registration, "app_name", "Luma Air");
    cJSON_AddStringToObject(registration, "app_version", "1");
    cJSON_AddStringToObject(registration, "device_name", name);
    cJSON_AddStringToObject(registration, "manufacturer", "Luma");
    cJSON_AddStringToObject(registration, "model", "Luma Air");
    cJSON_AddStringToObject(registration, "os_name", "Luma firmware");
    cJSON_AddStringToObject(registration, "os_version", "0.2.0");
    cJSON_AddBoolToObject(registration, "supports_encryption", false);
    char *registration_body = cJSON_PrintUnformatted(registration);
    cJSON_Delete(registration);
    if (!registration_body) {
        memset(access_token, 0, strlen(access_token)); free(access_token);
        err = ESP_ERR_NO_MEM;
        goto failed;
    }
    snprintf(endpoint, sizeof(endpoint), "%s/api/mobile_app/registrations", url);
    err = request(endpoint, HTTP_METHOD_POST, "application/json", registration_body,
                  access_token, response, 4096, HA_REQUEST_TIMEOUT_MS, &status);
    cJSON_free(registration_body);
    if (err != ESP_OK || (status != 200 && status != 201)) {
        if (status == 404) set_reason(reason, reason_capacity, "HA 未启用 mobile_app 集成");
        else if (status) snprintf(reason, reason_capacity, "HA 设备注册失败（HTTP %d）", status);
        else set_reason(reason, reason_capacity, "无法连接 HA 设备注册接口");
        memset(access_token, 0, strlen(access_token)); free(access_token);
        goto failed;
    }
    cJSON *registered = cJSON_Parse(response);
    cJSON *webhook = cJSON_GetObjectItemCaseSensitive(registered, "webhook_id");
    cJSON *secret = cJSON_GetObjectItemCaseSensitive(registered, "secret");
    if (!cJSON_IsString(webhook) || !webhook->valuestring ||
        strlen(webhook->valuestring) >= AIR_HA_WEBHOOK_CAP || cJSON_IsString(secret)) {
        cJSON_Delete(registered);
        memset(access_token, 0, strlen(access_token)); free(access_token);
        set_reason(reason, reason_capacity, "HA 返回了不支持的设备配置");
        err = ESP_FAIL;
        goto failed;
    }
    snprintf(next->url, sizeof(next->url), "%s", url);
    snprintf(next->webhook_id, sizeof(next->webhook_id), "%s", webhook->valuestring);
    snprintf(next->available_scenes, sizeof(next->available_scenes), "[]");
    cJSON_Delete(registered);
    memset(response, 0, 4096);

fetch_scenes:
    /* The product UI pages/searches targets over the mobile_app webhook.
     * Fetching every HA entity here previously overflowed the 2 KiB cache
     * in large households and left the user with an empty target picker. */
    if (CONFIG_LUMA_WIFI_PRODUCT) goto save_link;
    // Fetch supported action targets, avoiding a potentially huge /api/states response.
    static const char scene_template[] =
        "[{% for s in (states.light | list) + (states.switch | list) + (states.scene | list) + (states.script | list) %}{\"id\":{{ s.entity_id | to_json }},"
        "\"name\":{{ s.name | to_json }}}{% if not loop.last %},{% endif %}{% endfor %}]";
    cJSON *template = cJSON_CreateObject();
    cJSON_AddStringToObject(template, "template", scene_template);
    char *template_body = cJSON_PrintUnformatted(template);
    cJSON_Delete(template);
    if (template_body) {
        snprintf(endpoint, sizeof(endpoint), "%s/api/template", url);
        err = request(endpoint, HTTP_METHOD_POST, "application/json", template_body,
                      access_token, response, 4096, HA_REQUEST_TIMEOUT_MS, &status);
        cJSON_free(template_body);
        if (err == ESP_OK && status == 200 && strlen(response) < AIR_HA_OPTIONS_CAP) {
            cJSON *options = cJSON_Parse(response);
            if (cJSON_IsArray(options)) snprintf(next->available_scenes,
                                                 sizeof(next->available_scenes), "%s", response);
            cJSON_Delete(options);
        }
    }
save_link:
    memset(access_token, 0, strlen(access_token));
    free(access_token);
    err = save_config(next);
    if (err != ESP_OK) {
        set_reason(reason, reason_capacity, "设备保存 HA 连接失败");
        goto failed;
    }
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    s_config = *next;
    if (s_lock) xSemaphoreGive(s_lock);
    s_state = "linked";
    set_reason(reason, reason_capacity, "");
    memset(response, 0, 4096);
    free(response); free(next);
    return ESP_OK;

failed:
    s_state = "link_failed";
    memset(response, 0, 4096);
    free(response); free(next);
    return err == ESP_OK ? ESP_FAIL : err;
}

esp_err_t air_ha_set_scenes(const char *const scenes[3])
{
    if (!scenes || !air_ha_linked()) return ESP_ERR_INVALID_STATE;
    for (int i = 0; i < 3; ++i) if (!valid_scene(scenes[i])) return ESP_ERR_INVALID_ARG;
    air_ha_config_t *next = malloc(sizeof(*next));
    if (!next) return ESP_ERR_NO_MEM;
    air_ha_get_config(next);
    for (int i = 0; i < 3; ++i) snprintf(next->scenes[i], sizeof(next->scenes[i]), "%s", scenes[i]);
    esp_err_t err = save_config(next);
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_config = *next;
        xSemaphoreGive(s_lock);
    }
    free(next);
    return err;
}

static bool valid_program(const char *source)
{
    if (!source || strlen(source) >= AIR_HA_PROGRAM_CAP) return false;
    cJSON *actions = cJSON_Parse(source);
    bool valid = cJSON_IsArray(actions) && cJSON_GetArraySize(actions) <= 6;
    for (int i = 0; valid && i < cJSON_GetArraySize(actions); ++i) {
        cJSON *item = cJSON_GetArrayItem(actions, i);
        cJSON *entity = cJSON_GetObjectItemCaseSensitive(item, "entity_id");
        cJSON *service = cJSON_GetObjectItemCaseSensitive(item, "service");
        valid = cJSON_IsObject(item) && cJSON_IsString(entity) && cJSON_IsString(service) &&
                valid_scene(entity->valuestring) && entity->valuestring[0];
        if (!valid) break;
        if (strncmp(entity->valuestring, "light.", 6) == 0 ||
            strncmp(entity->valuestring, "switch.", 7) == 0) {
            valid = strcmp(service->valuestring, "toggle") == 0 ||
                    strcmp(service->valuestring, "turn_on") == 0 ||
                    strcmp(service->valuestring, "turn_off") == 0;
        } else {
            valid = strcmp(service->valuestring, "turn_on") == 0;
        }
    }
    cJSON_Delete(actions);
    return valid;
}

esp_err_t air_ha_set_programs(const char *const programs[3])
{
    if (!programs || !air_ha_linked()) return ESP_ERR_INVALID_STATE;
    for (int i = 0; i < 3; ++i) if (!valid_program(programs[i])) return ESP_ERR_INVALID_ARG;
    air_ha_config_t *next = malloc(sizeof(*next));
    if (!next) return ESP_ERR_NO_MEM;
    air_ha_get_config(next);
    for (int i = 0; i < 3; ++i) {
        snprintf(next->programs[i], sizeof(next->programs[i]), "%s", programs[i]);
        next->scenes[i][0] = '\0';
    }
    esp_err_t err = save_config(next);
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_config = *next;
        xSemaphoreGive(s_lock);
    }
    free(next);
    return err;
}

esp_err_t air_ha_set_long_programs(const char *const programs[3])
{
    if (!programs || !air_ha_linked()) return ESP_ERR_INVALID_STATE;
    for (int i = 0; i < 3; ++i) if (!valid_program(programs[i])) return ESP_ERR_INVALID_ARG;
    air_ha_config_t *next = malloc(sizeof(*next));
    if (!next) return ESP_ERR_NO_MEM;
    air_ha_get_config(next);
    for (int i = 0; i < 3; ++i)
        snprintf(next->long_programs[i], sizeof(next->long_programs[i]), "%s", programs[i]);
    esp_err_t err = save_config(next);
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_config = *next;
        xSemaphoreGive(s_lock);
    }
    free(next);
    return err;
}

esp_err_t air_ha_set_double_programs(const char *const programs[3])
{
    if (!programs || !air_ha_linked()) return ESP_ERR_INVALID_STATE;
    for (int i = 0; i < 3; ++i) if (!valid_program(programs[i])) return ESP_ERR_INVALID_ARG;
    air_ha_config_t *next = malloc(sizeof(*next));
    if (!next) return ESP_ERR_NO_MEM;
    air_ha_get_config(next);
    for (int i = 0; i < 3; ++i)
        snprintf(next->double_programs[i], sizeof(next->double_programs[i]), "%s", programs[i]);
    esp_err_t err = save_config(next);
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_config = *next;
        xSemaphoreGive(s_lock);
    }
    free(next);
    return err;
}

bool air_ha_double_configured(int key_index)
{
    if (key_index < 0 || key_index > 2 || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool configured = s_config.double_programs[key_index][0] != '\0';
    xSemaphoreGive(s_lock);
    return configured;
}
esp_err_t air_ha_restore_registration(const char *url, const char *webhook_id)
{
    if (!valid_ha_url(url) || !webhook_id || strlen(webhook_id) != 64) return ESP_ERR_INVALID_ARG;
    for (const char *p = webhook_id; *p; ++p) {
        if (!isxdigit((unsigned char)*p)) return ESP_ERR_INVALID_ARG;
    }
    air_ha_config_t *next = malloc(sizeof(*next));
    if (!next) return ESP_ERR_NO_MEM;
    air_ha_get_config(next);
    snprintf(next->url, sizeof(next->url), "%s", url);
    snprintf(next->webhook_id, sizeof(next->webhook_id), "%s", webhook_id);
    esp_err_t err = save_config(next);
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_config = *next;
        xSemaphoreGive(s_lock);
        s_state = "linked";
    }
    memset(next, 0, sizeof(*next));
    free(next);
    return err;
}

/* The device keeps no long-lived HA token: the webhook the mobile_app
 * registration handed back is its only credential, and asking HA to render a
 * template through that webhook is how it reads anything back. The rendered
 * value comes back under the same key the template was sent with. */
static esp_err_t render_template(const char *url, const char *webhook_id, const char *key,
                                 const char *template, char *response, size_t capacity,
                                 uint32_t timeout_ms, int *status)
{
    cJSON *message = cJSON_CreateObject();
    cJSON *data = cJSON_AddObjectToObject(message, "data");
    cJSON *slot = cJSON_AddObjectToObject(data, key);
    cJSON_AddStringToObject(message, "type", "render_template");
    cJSON_AddStringToObject(slot, "template", template);
    char *body = cJSON_PrintUnformatted(message);
    cJSON_Delete(message);
    if (!body) return ESP_ERR_NO_MEM;
    char endpoint[320];
    snprintf(endpoint, sizeof(endpoint), "%s/api/webhook/%s", url, webhook_id);
    esp_err_t err = request(endpoint, HTTP_METHOD_POST, "application/json", body,
                            NULL, response, capacity, timeout_ms, status);
    cJSON_free(body);
    return err;
}

esp_err_t air_ha_search_targets(const char *query, unsigned offset,
                                char *out, size_t capacity)
{
    if (!query || !out || capacity < 32 || strlen(query) > 48 || offset > 4096)
        return ESP_ERR_INVALID_ARG;
    out[0] = '\0';
    char url[AIR_HA_URL_CAP], webhook[AIR_HA_WEBHOOK_CAP];
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(url, sizeof(url), "%s", s_config.url);
    snprintf(webhook, sizeof(webhook), "%s", s_config.webhook_id);
    if (s_lock) xSemaphoreGive(s_lock);
    if (!url[0] || !webhook[0]) return ESP_ERR_INVALID_STATE;

    char normalized[49];
    snprintf(normalized, sizeof(normalized), "%s", query);
    for (char *p = normalized; *p; ++p)
        if ((unsigned char)*p >= 'A' && (unsigned char)*p <= 'Z') *p += 'a' - 'A';
    cJSON *search = cJSON_CreateString(normalized);
    char *quoted = search ? cJSON_PrintUnformatted(search) : NULL;
    cJSON_Delete(search);
    if (!quoted) return ESP_ERR_NO_MEM;
    /* A JSON string literal is a safe Jinja string literal too. Query text
     * cannot escape into template instructions (including quotes/braces). */
    static const char head[] = "{% set q = ";
    static const char page[] = " %}{% set off = ";
    static const char body[] =
        " %}{% set ns = namespace(found=0,sent=0,comma=false) %}"
        "{\"items\":["
        "{% for s in (states.light | list) + (states.switch | list) + (states.scene | list) + (states.script | list) %}"
        "{% if q in ((s.name | string) | lower) or q in s.entity_id %}"
        "{% if ns.found >= off and ns.sent < 8 %}"
        "{% if ns.comma %},{% endif %}"
        "{\"id\":{{ s.entity_id | to_json }},\"name\":{{ (s.name | string)[:40] | to_json }}}"
        "{% set ns.sent=ns.sent+1 %}{% set ns.comma=true %}"
        "{% endif %}{% set ns.found=ns.found+1 %}"
        "{% endif %}{% endfor %}"
        "],\"more\":{{ (ns.found > off + 8) | to_json }}}";
    char page_number[16];
    snprintf(page_number, sizeof(page_number), "%u", offset);
    size_t length = strlen(head) + strlen(quoted) + strlen(page) +
                    strlen(page_number) + strlen(body) + 1;
    char *source = malloc(length);
    if (!source) { cJSON_free(quoted); return ESP_ERR_NO_MEM; }
    snprintf(source, length, "%s%s%s%s%s", head, quoted, page, page_number, body);
    cJSON_free(quoted);
    char *response = calloc(1, 4096);
    if (!response) { free(source); return ESP_ERR_NO_MEM; }
    int status = 0;
    esp_err_t err = render_template(url, webhook, "targets", source,
                                     response, 4096, HA_REQUEST_TIMEOUT_MS, &status);
    free(source);
    if (err != ESP_OK || status != 200) {
        free(response);
        return err == ESP_OK ? ESP_FAIL : err;
    }
    cJSON *result = cJSON_Parse(response);
    free(response);
    /* The mobile_app render_template webhook normally wraps the rendered
     * result as a JSON string. Some HA versions may resolve native JSON
     * values; accept both, but validate the inner page shape either way. */
    cJSON *wrapped = cJSON_GetObjectItemCaseSensitive(result, "targets");
    cJSON *decoded = cJSON_IsString(wrapped) && wrapped->valuestring ?
                     cJSON_Parse(wrapped->valuestring) : NULL;
    const cJSON *page_result = decoded ? decoded : wrapped;
    if (!cJSON_IsObject(page_result) ||
        !cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(page_result, "items")) ||
        !cJSON_IsBool(cJSON_GetObjectItemCaseSensitive(page_result, "more"))) {
        cJSON_Delete(decoded);
        cJSON_Delete(result);
        return ESP_FAIL;
    }
    char *serialized = cJSON_PrintUnformatted(page_result);
    cJSON_Delete(decoded);
    cJSON_Delete(result);
    if (!serialized) return ESP_ERR_NO_MEM;
    if (strlen(serialized) >= capacity) err = ESP_ERR_NO_MEM;
    else memcpy(out, serialized, strlen(serialized) + 1);
    cJSON_free(serialized);
    return err;
}

esp_err_t air_ha_refresh_targets(void)
{
    air_ha_config_t *next = malloc(sizeof(*next));
    if (!next) return ESP_ERR_NO_MEM;
    air_ha_get_config(next);
    if (!next->url[0] || !next->webhook_id[0]) { free(next); return ESP_ERR_INVALID_STATE; }
    static const char target_template[] =
        "[{% for s in (states.light | list) + (states.switch | list) + (states.scene | list) + (states.script | list) %}{\"id\":{{ s.entity_id | to_json }},"
        "\"name\":{{ s.name | to_json }}}{% if not loop.last %},{% endif %}{% endfor %}]";
    char response[4096];
    int status = 0;
    esp_err_t err = render_template(next->url, next->webhook_id, "targets", target_template,
                                    response, sizeof(response), HA_REQUEST_TIMEOUT_MS, &status);
    if (err != ESP_OK || status != 200) { free(next); return err == ESP_OK ? ESP_FAIL : err; }
    cJSON *result = cJSON_Parse(response);
    cJSON *list = cJSON_GetObjectItemCaseSensitive(result, "targets");
    char *serialized = cJSON_IsArray(list) ? cJSON_PrintUnformatted(list) : NULL;
    cJSON_Delete(result);
    if (!serialized) { free(next); return ESP_FAIL; }
    size_t length = strlen(serialized);
    if (length >= sizeof(next->available_scenes)) {
        cJSON_free(serialized); free(next); return ESP_ERR_NO_MEM;
    }
    memcpy(next->available_scenes, serialized, length + 1);
    cJSON_free(serialized);
    err = save_config(next);
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_config = *next;
        xSemaphoreGive(s_lock);
    }
    free(next);
    return err;
}

/* A device can carry several entities (a light and its flex switch, a purifier's
 * five switches), all reporting the same registry name, so one entry per device
 * is stored and the rest are dropped. */
typedef struct { uint32_t did; char name[AIR_HA_LAN_NAME_CAP]; } lan_name_t;
static lan_name_t s_lan_names[AIR_HA_LAN_MAX];
static size_t s_lan_names_count;

/* Clip to the buffer without cutting a UTF-8 sequence in half, so a long name
 * never renders as a replacement glyph at the end. */
static void copy_utf8(char *out, size_t capacity, const char *source)
{
    size_t length = strlen(source);
    if (length > capacity - 1) {
        length = capacity - 1;
        while (length && ((unsigned char)source[length] & 0xc0) == 0x80) --length;
    }
    memcpy(out, source, length);
    out[length] = '\0';
}

static void lan_name_store(uint32_t did, const char *name)
{
    size_t slot = s_lan_names_count;
    for (size_t i = 0; i < s_lan_names_count; ++i) {
        if (s_lan_names[i].did == did) { slot = i; break; }
    }
    if (slot >= AIR_HA_LAN_MAX) return;
    s_lan_names[slot].did = did;
    copy_utf8(s_lan_names[slot].name, sizeof(s_lan_names[slot].name), name);
    if (slot == s_lan_names_count) ++s_lan_names_count;
}

static void lan_name_forget(uint32_t did)
{
    for (size_t i = 0; i < s_lan_names_count; ++i) {
        if (s_lan_names[i].did != did) continue;
        s_lan_names[i] = s_lan_names[--s_lan_names_count];
        return;
    }
}

const char *air_ha_sync_lan_names(const uint32_t *dids, size_t count)
{
    if (!dids || !count) return NULL;
    if (count > AIR_HA_LAN_MAX) count = AIR_HA_LAN_MAX;
    if (!air_network_sta_connected()) return "Wi-Fi 未连接";
    char url[AIR_HA_URL_CAP], webhook_id[AIR_HA_WEBHOOK_CAP];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(url, sizeof(url), "%s", s_config.url);
    snprintf(webhook_id, sizeof(webhook_id), "%s", s_config.webhook_id);
    xSemaphoreGive(s_lock);
    if (!url[0] || !webhook_id[0]) return "HA 未连接";
    /* The HTTP server serves one request at a time, so one set of scratch buffers
     * is enough. They are static on purpose: the handshake to HA verifies a chain
     * ending in an RSA-4096 root, and that verification allocates big-number
     * scratch space, so it gets every byte of heap this call can leave alone. */
    static char template[AIR_HA_LAN_TEMPLATE_CAP];
    static char response[HA_LAN_RESPONSE_CAP];
    const char *error = NULL;
    if (!air_ha_lan_template(template, sizeof(template), dids, count)) return "模板超出容量";
    int status = 0;
    int64_t started_us = esp_timer_get_time();
    esp_err_t err = ESP_FAIL;
    /* The handshake verifies a chain whose top certificate is signed with a
     * 4096-bit RSA key. The ESP32-C3's MPI hardware stops at 3072 bits, so that
     * one signature is checked in software, and when the heap has no room left
     * for its big-number scratch the whole handshake is lost. */
    ESP_LOGI(TAG, "HA name lookup starting with %u bytes free, largest block %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt) vTaskDelay(pdMS_TO_TICKS(300));
        status = 0;
        err = render_template(url, webhook_id, "lan_names", template, response,
                              sizeof(response), HA_LAN_TIMEOUT_MS, &status);
        if (err == ESP_OK) break;
        ESP_LOGW(TAG, "HA name lookup attempt %d: err=%s", attempt + 1, esp_err_to_name(err));
        /* Only a lost connection is worth repeating: it never reached HA, so the
         * read cannot apply twice. */
        if (err != ESP_ERR_HTTP_CONNECT) break;
    }
    uint32_t elapsed_ms = (uint32_t)((esp_timer_get_time() - started_us) / 1000);
    if (err != ESP_OK || status != 200) {
        /* HA explains a refused template in the body, and that explanation is the
         * only way to tell a rejected template from a rejected connection. */
        ESP_LOGW(TAG, "HA name lookup after %ums: err=%s status=%d body=%.160s", (unsigned)elapsed_ms,
                 esp_err_to_name(err), status, response);
        return "HA 名称读取失败";
    }
    ESP_LOGI(TAG, "HA names for %u device(s) in %ums", (unsigned)count, (unsigned)elapsed_ms);
    cJSON *result = cJSON_Parse(response);
    cJSON *list = cJSON_GetObjectItemCaseSensitive(result, "lan_names");
    if (!cJSON_IsArray(list)) {
        error = "HA 名称解析失败";
    } else {
        /* A device HA does not know loses its cached name; a parse failure above
         * leaves the whole cache alone rather than blanking the list. */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (size_t i = 0; i < count; ++i) lan_name_forget(dids[i]);
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, list) {
            const cJSON *did = cJSON_GetObjectItemCaseSensitive(item, "did");
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
            if (cJSON_IsNumber(did) && did->valuedouble >= 1 && did->valuedouble <= UINT32_MAX &&
                cJSON_IsString(name) && name->valuestring[0]) {
                lan_name_store((uint32_t)did->valuedouble, name->valuestring);
            }
        }
        xSemaphoreGive(s_lock);
    }
    cJSON_Delete(result);
    return error;
}

bool air_ha_lan_name(uint32_t did, char *out, size_t capacity)
{
    if (!out || !capacity) return false;
    out[0] = '\0';
    if (!s_lock) return false;
    bool found = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < s_lan_names_count; ++i) {
        if (s_lan_names[i].did != did) continue;
        snprintf(out, capacity, "%s", s_lan_names[i].name);
        found = true;
        break;
    }
    xSemaphoreGive(s_lock);
    return found;
}

/* One POST attempt over the existing (possibly just rebuilt) client. */
static bool webhook_attempt(const air_ha_delivery_t *config, const char *body)
{
    char endpoint[320];
    snprintf(endpoint, sizeof(endpoint), "%s/api/webhook/%s", config->url, config->webhook_id);
    if (s_webhook_client && strcmp(s_webhook_url, endpoint) != 0) {
        esp_http_client_cleanup(s_webhook_client);
        s_webhook_client = NULL;
    }
    if (!s_webhook_client) {
        s_webhook_capture = (response_capture_t){
            .body = s_webhook_response,
            .capacity = sizeof(s_webhook_response),
        };
        esp_http_client_config_t http_config = {
            .url = endpoint,
            .method = HTTP_METHOD_POST,
            .event_handler = capture_response,
            .user_data = &s_webhook_capture,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms = HA_REQUEST_TIMEOUT_MS,
            .buffer_size = 1024,
            .keep_alive_enable = true,
        };
        s_webhook_client = esp_http_client_init(&http_config);
        if (!s_webhook_client) return false;
        esp_http_client_set_header(s_webhook_client, "Content-Type", "application/json");
        snprintf(s_webhook_url, sizeof(s_webhook_url), "%s", endpoint);
    }
    s_webhook_capture.length = 0;
    s_webhook_capture.overflow = false;
    s_webhook_response[0] = '\0';
    esp_http_client_set_post_field(s_webhook_client, body, strlen(body));
    esp_err_t err = esp_http_client_perform(s_webhook_client);
    int status = err == ESP_OK ? esp_http_client_get_status_code(s_webhook_client) : 0;
    if (status > 0) air_network_response_received();
    if (err != ESP_OK || s_webhook_capture.overflow) {
        esp_http_client_close(s_webhook_client);
    }
    /* The mobile_app API returns 201 for register_sensor. HTTP 200 on this
     * request can be an empty response to an unknown/invalid webhook and
     * must NOT advance the registration state machine. */
    bool is_sensor_register = strstr(body, "\"type\":\"register_sensor\"") != NULL;
    bool accepted_status = is_sensor_register ? (status == 201 || status == 200) : status == 200;
    if (err != ESP_OK || !accepted_status) {
        ESP_LOGW(TAG, "HA webhook request failed: err=%s status=%d", esp_err_to_name(err), status);
    }
    return err == ESP_OK && !s_webhook_capture.overflow && accepted_status;
}

static void reset_webhook_client_locked(void)
{
    if (s_webhook_client) {
        esp_http_client_cleanup(s_webhook_client);
        s_webhook_client = NULL;
    }
    s_webhook_url[0] = '\0';
}

void air_ha_network_pause(void)
{
    if (s_webhook_lock) xSemaphoreTake(s_webhook_lock, portMAX_DELAY);
    reset_webhook_client_locked();
    if (s_webhook_lock) xSemaphoreGive(s_webhook_lock);
}

static bool post_webhook(const air_ha_delivery_t *config, const char *body, bool retry_safe)
{
    if (s_webhook_lock) xSemaphoreTake(s_webhook_lock, portMAX_DELAY);
    /* User actions must never ride an old keep-alive connection. A server can
       close an idle socket without the client noticing; the first later write
       then fails immediately. Starting those side-effecting requests on a
       fresh connection keeps the request single-shot without sacrificing the
       pooled client used by idempotent heartbeats and state reads. */
    if (!retry_safe) reset_webhook_client_locked();
    bool ok = webhook_attempt(config, body);
    if (!ok) {
        /* A failed write is ambiguous: the peer can execute the request and drop
           the reply. Never repeat a user action (call_service / fire_event), or a
           toggle can run twice. Reads and heartbeats are idempotent, so those may
           rebuild the socket and try once more. */
        reset_webhook_client_locked();
        ok = retry_safe && webhook_attempt(config, body);
        if (!ok) reset_webhook_client_locked();
    }
    if (s_webhook_lock) xSemaphoreGive(s_webhook_lock);
    return ok;
}

/* The Wi-Fi product reuses its OAuth mobile_app registration to publish three
 * native HA diagnostic entities. No MQTT broker or stored OAuth token needed.
 * One idempotent registration per idle heartbeat keeps peak heap/latency small.
 * Updates are bounded to once a minute, or 15 minutes when unchanged, and
 * never wake a deliberately suspended Wi-Fi radio. */
static void product_battery_sync(const air_ha_delivery_t *config)
{
    air_route_t cur_route = air_ha_route();
    if (!CONFIG_LUMA_WIFI_PRODUCT || !config->webhook_id[0] ||
        !air_network_sta_connected() ||
        (cur_route != AIR_ROUTE_DIRECT && cur_route != AIR_ROUTE_HA)) return;
    static char owner[AIR_HA_WEBHOOK_CAP];
    static unsigned registered, fail_streak;
    static uint32_t last_try_ms, last_report_ms;
    static int last_percent=-2, last_mv=-2, last_state=-2;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (strcmp(owner, config->webhook_id)) {
        snprintf(owner, sizeof(owner), "%s", config->webhook_id);
        registered=0;fail_streak=0;last_try_ms=last_report_ms=0;
        last_percent=last_mv=last_state=-2;
    }
    uint32_t retry_gap = fail_streak >= 3 ? 600000u : fail_streak > 0 ? 60000u : 15000u;
    if (last_try_ms && (uint32_t)(now-last_try_ms) < retry_gap) return;
    air_batt_status_t battery;
    air_battery_get(&battery);
    char percent[24], voltage[24], state[32];
    if (battery.percent < 0 || battery.percent > 100) snprintf(percent,sizeof(percent),"\"unavailable\"");
    else snprintf(percent,sizeof(percent),"%d",battery.percent);
    if (battery.mv_smooth < 0) snprintf(voltage,sizeof(voltage),"\"unavailable\"");
    else snprintf(voltage,sizeof(voltage),"%d.%03d",
                  battery.mv_smooth/1000,battery.mv_smooth%1000);
    snprintf(state,sizeof(state),"\"%s\"",air_battery_state_name(battery.state));

    char message[640];
    if (registered < 3) {
        static const char *const definitions[] = {
            "\"unique_id\":\"battery_level\",\"name\":\"Battery level\",\"device_class\":\"battery\",\"unit_of_measurement\":\"%\",\"state_class\":\"measurement\"",
            "\"unique_id\":\"battery_voltage\",\"name\":\"Battery voltage\",\"device_class\":\"voltage\",\"unit_of_measurement\":\"V\",\"state_class\":\"measurement\"",
            "\"unique_id\":\"charging_state\",\"name\":\"Charging state\""
        };
        const char *value=registered==0?percent:registered==1?voltage:state;
        snprintf(message,sizeof(message),
                 "{\"type\":\"register_sensor\",\"data\":{\"type\":\"sensor\",%s,\"entity_category\":\"diagnostic\",\"state\":%s}}",
                 definitions[registered],value);
        last_try_ms=now;
        if (post_webhook(config,message,true)) {
            cJSON *ack=cJSON_Parse(s_webhook_response);
            bool accepted=cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ack,"success"));
            cJSON_Delete(ack);
            if (accepted) { ++registered; fail_streak=0; }
            else { if (fail_streak < 10) ++fail_streak; }
        } else {
            if (fail_streak < 10) ++fail_streak;
        }
        return;
    }
    bool changed=battery.percent!=last_percent || battery.mv_smooth!=last_mv ||
                 battery.state!=last_state;
    if (last_report_ms && (uint32_t)(now-last_report_ms) < (changed?60000u:900000u)) return;
    snprintf(message,sizeof(message),
             "{\"type\":\"update_sensor_states\",\"data\":["
             "{\"type\":\"sensor\",\"unique_id\":\"battery_level\",\"state\":%s},"
             "{\"type\":\"sensor\",\"unique_id\":\"battery_voltage\",\"state\":%s},"
             "{\"type\":\"sensor\",\"unique_id\":\"charging_state\",\"state\":%s}]}",
             percent,voltage,state);
    last_try_ms=now;
    if (post_webhook(config,message,true)) {
        cJSON *ack=cJSON_Parse(s_webhook_response);
        static const char *const ids[]={"battery_level","battery_voltage","charging_state"};
        bool accepted=cJSON_IsObject(ack);
        for (unsigned i=0;i<3 && accepted;++i) {
            cJSON *row=cJSON_GetObjectItemCaseSensitive(ack,ids[i]);
            accepted=cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(row,"success"));
        }
        cJSON_Delete(ack);
        if (accepted) {
            last_report_ms=now;last_percent=battery.percent;
            last_mv=battery.mv_smooth;last_state=battery.state;
        } else {
            /* 200 may contain an empty response for a missing registration.
             * Re-register rather than reporting a phantom successful update. */
            registered=0;
            ESP_LOGW(TAG,"HA battery entity update unacknowledged; re-registering");
        }
    }
}

static bool post_service(const air_ha_delivery_t *config, const char *entity_id, const char *service)
{
    const char *separator = strchr(entity_id, '.');
    if (!separator || separator - entity_id >= 16) return false;
    char domain[16];
    size_t length = (size_t)(separator - entity_id);
    memcpy(domain, entity_id, length);
    domain[length] = '\0';
    cJSON *message = cJSON_CreateObject();
    cJSON *data = cJSON_AddObjectToObject(message, "data");
    cJSON *service_data = cJSON_AddObjectToObject(data, "service_data");
    cJSON_AddStringToObject(message, "type", "call_service");
    cJSON_AddStringToObject(data, "domain", domain);
    cJSON_AddStringToObject(data, "service", service);
    cJSON_AddStringToObject(service_data, "entity_id", entity_id);
    char *body = cJSON_PrintUnformatted(message);
    cJSON_Delete(message);
    bool ok = body && post_webhook(config, body, false);
    if (body) cJSON_free(body);
    return ok;
}

static void sync_led_entity(const air_ha_delivery_t *config)
{
    air_led_config_t led;
    air_led_get_config(&led);
    if (!led.entity_id[0]) {
        // A harmless template request keeps the TLS session ready for the next key press.
        static const char heartbeat[] =
            "{\"type\":\"render_template\",\"data\":{\"heartbeat\":{\"template\":\"ok\"}}}";
        (void)post_webhook(config, heartbeat, true);
        return;
    }
    char body[260];
    snprintf(body, sizeof(body),
             "{\"type\":\"render_template\",\"data\":{\"state\":{\"template\":\"{{ states('%s') }}\"}}}",
             led.entity_id);
    if (!post_webhook(config, body, true)) {
        air_led_set_entity_state(-1);
        return;
    }
    cJSON *result = cJSON_Parse(s_webhook_response);
    cJSON *state = cJSON_GetObjectItemCaseSensitive(result, "state");
    if (cJSON_IsString(state)) {
        if (strcmp(state->valuestring, "on") == 0) air_led_set_entity_state(1);
        else if (strcmp(state->valuestring, "off") == 0) air_led_set_entity_state(0);
        else air_led_set_entity_state(-1);
    } else {
        air_led_set_entity_state(-1);
    }
    cJSON_Delete(result);
}

static void delivery_config(air_ha_delivery_t *out, unsigned key, air_key_gesture_t gesture)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    air_ha_delivery_snapshot(out, &s_config, key, gesture);
    xSemaphoreGive(s_lock);
}

uint32_t air_ha_sync_busy_ms(void)
{
    uint32_t started = atomic_load(&s_sync_started_ms);
    return started ? (uint32_t)(esp_timer_get_time() / 1000) - started : 0;
}

static void key_worker(void *unused)
{
    key_event_t event;
    air_ha_delivery_t *config = malloc(sizeof(*config));
    if (!config) { ESP_LOGE(TAG, "HA worker out of memory"); vTaskDelete(NULL); return; }
    bool primed = false;
    for (;;) {
        air_led_config_t led;
        air_led_get_config(&led);
        /* A BLE-only station cannot prime its HA link. Do not wake every
           second forever waiting for Wi-Fi that was deliberately suspended.
           A queued action still wakes the worker without waiting this timer. */
        uint32_t wait_ms = air_network_suspended() ? 15000u :
                           !primed ? 1000u : led.entity_id[0] ? 5000u : 15000u;
        if (xQueueReceive(s_events, &event, pdMS_TO_TICKS(wait_ms)) != pdTRUE) {
            delivery_config(config, 0, AIR_KEY_SHORT);
            if (config->webhook_id[0] && air_network_sta_connected() && air_network_work_begin()) {
                product_battery_sync(config);
                if (led.entity_id[0]) {
                    atomic_store(&s_sync_started_ms, (uint32_t)(esp_timer_get_time() / 1000));
                    sync_led_entity(config);
                    atomic_store(&s_sync_started_ms, 0);
                }
                air_network_work_end();
                primed = true;
            }
            continue;
        }
        int64_t started_us = esp_timer_get_time();
        uint16_t trace = air_evtlog_trace_for_feedback(event.feedback);
        int16_t kg = (int16_t)((event.key + 1) * 10 + (int)event.gesture);
        delivery_config(config, event.key, event.gesture);
        if (!config->webhook_id[0]) {
            air_led_finish(event.feedback, AIR_LED_RESULT_FAILED);
            air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE, AIR_EVT_LVL_WARN,
                              trace, 0, kg, (int16_t)(event.route * 100 + AIR_LED_RESULT_FAILED),
                              0, 0, 0, AIR_ACT_RES_EMPTY_PROG, "ha_no_webhook");
            air_network_work_end();
            continue;
        }
        if (!air_event_current(&event.identity) || event.route != air_ha_route()) {
            atomic_fetch_add(&s_expired, 1);
            s_state = "event_expired";
            air_led_finish(event.feedback, AIR_LED_RESULT_FAILED);
            air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE, AIR_EVT_LVL_WARN,
                              trace, 0, kg, (int16_t)(event.route * 100 + AIR_LED_RESULT_FAILED),
                              0, 0, 0, AIR_ACT_RES_EXPIRED, "ha_expired");
            air_network_work_end();
            continue;
        }
        if (!air_network_sta_connected()) {
            ++s_failed;
            s_state = "wifi_offline";
            air_led_finish(event.feedback, AIR_LED_RESULT_FAILED);
            air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE, AIR_EVT_LVL_WARN,
                              trace, 0, kg, (int16_t)(event.route * 100 + AIR_LED_RESULT_FAILED),
                              0, 0, 0, AIR_ACT_RES_WIFI_OFFLINE, "ha_wifi_offline");
            air_network_work_end();
            continue;
        }
        bool action_ok = true;
        int64_t action_started_us = esp_timer_get_time();
        /* A long press or double tap with its own action list behaves like a
           short press: the list runs and the legacy button event is not sent.
           With no list configured the gesture keeps the historic fire_event,
           so automations written against the button event are unaffected. */
        const char *actions_source = config->actions;
        if (event.route == AIR_ROUTE_DIRECT && actions_source[0]) {
            cJSON *actions = cJSON_Parse(actions_source);
            if (!cJSON_IsArray(actions)) action_ok = false;
            for (int i = 0; action_ok && i < cJSON_GetArraySize(actions); ++i) {
                cJSON *item = cJSON_GetArrayItem(actions, i);
                cJSON *entity = cJSON_GetObjectItemCaseSensitive(item, "entity_id");
                cJSON *service = cJSON_GetObjectItemCaseSensitive(item, "service");
                action_ok = air_event_current(&event.identity) && cJSON_IsString(entity) && cJSON_IsString(service) &&
                     post_service(config, entity->valuestring, service->valuestring);
                if (!action_ok) ESP_LOGW(TAG, "HA key action %d failed", i + 1);
            }
            cJSON_Delete(actions);
        } else if (event.route == AIR_ROUTE_DIRECT && event.gesture == AIR_KEY_SHORT &&
                   config->scene[0]) {
            const char *entity = config->scene;
            action_ok = post_service(config, entity,
                              (strncmp(entity, "light.", 6) == 0 ||
                               strncmp(entity, "switch.", 7) == 0) ? "toggle" : "turn_on");
        }
        s_last_action_ms = (uint32_t)((esp_timer_get_time() - action_started_us) / 1000);
        cJSON *message = cJSON_CreateObject();
        cJSON *data = cJSON_AddObjectToObject(message, "data");
        cJSON *event_data = cJSON_AddObjectToObject(data, "event_data");
        cJSON_AddStringToObject(message, "type", "fire_event");
        cJSON_AddStringToObject(data, "event_type", "luma_air_button");
        cJSON_AddStringToObject(event_data, "event_id", event.identity.id);
        cJSON_AddNumberToObject(event_data, "expires_at", event.identity.expires_at);
        cJSON_AddStringToObject(event_data, "device_id", air_network_device_id());
        cJSON_AddNumberToObject(event_data, "button", event.key + 1);
        cJSON_AddStringToObject(event_data, "action",
            event.gesture == AIR_KEY_LONG ? "long" : event.gesture == AIR_KEY_DOUBLE ? "double" : "short");
        /* HA-owned execution uses the same Air action map as DIRECT and MQTT.
           Preserve legacy fields for other consumers of luma_air_button. */
        char configured[AIR_HA_PROGRAM_CAP + 128];
        bool mapped = air_ha_action_list(event.key, event.gesture, configured, sizeof(configured));
        if (mapped) {
            cJSON_AddNumberToObject(event_data, "action_contract", 1);
            char revision[9];
            snprintf(revision, sizeof(revision), "%08lx", (unsigned long)air_ha_actions_revision());
            cJSON_AddStringToObject(event_data, "actions_revision", revision);
            cJSON *actions = cJSON_Parse(configured);
            if (actions) cJSON_AddItemToObject(event_data, "actions", actions);
        }
        char *body = cJSON_PrintUnformatted(message);
        cJSON_Delete(message);
        int64_t event_started_us = esp_timer_get_time();
        bool gesture_ran_actions = event.route == AIR_ROUTE_DIRECT && actions_source[0];
        bool send_event = (event.route == AIR_ROUTE_HA || event.gesture != AIR_KEY_SHORT) &&
                          !gesture_ran_actions;
        bool event_ok = !send_event || (air_event_current(&event.identity) &&
            event.identity.expires_at && body && post_webhook(config, body, false));
        if (body) cJSON_free(body);
        s_last_event_ms = (uint32_t)((esp_timer_get_time() - event_started_us) / 1000);
        s_last_total_ms = (uint32_t)((esp_timer_get_time() - started_us) / 1000);
        if (!event_ok) ESP_LOGW(TAG, "HA key event failed");
        if (action_ok && event_ok) {
            ++s_sent;
            s_state = "linked";
            air_led_finish(event.feedback, AIR_LED_RESULT_SENT);
            air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE, AIR_EVT_LVL_INFO,
                              trace, 0, kg, (int16_t)(event.route * 100 + AIR_LED_RESULT_SENT),
                              0, s_last_total_ms > 65535u ? 65535u : (uint16_t)s_last_total_ms,
                              0, AIR_ACT_RES_OK, "ha_ok");
        } else {
            ++s_failed;
            s_state = "delivery_failed";
            air_led_finish(event.feedback, AIR_LED_RESULT_UNCERTAIN);
            ESP_LOGW(TAG, "HA webhook delivery failed");
            air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE, AIR_EVT_LVL_ERR,
                              trace, 0, kg, (int16_t)(event.route * 100 + AIR_LED_RESULT_UNCERTAIN),
                              -1, s_last_total_ms > 65535u ? 65535u : (uint16_t)s_last_total_ms,
                              0, AIR_ACT_RES_DELIVERY_FAIL,
                              !action_ok ? "ha_act_fail" : "ha_evt_fail");
        }
        air_network_work_end();
        primed = true;
    }
}

static bool ensure_ha_worker(void)
{
    if (s_ha_worker) return true;
    if (!s_lock || !s_events) return false;
    return xTaskCreate(key_worker, "ha_events", 8192, NULL, 4, &s_ha_worker) == pdPASS;
}

esp_err_t air_ha_start(void)
{
    if (!s_events) s_events = xQueueCreate(8, sizeof(key_event_t));
    if (!s_lock || !s_events) return ESP_ERR_NO_MEM;
    /* Lazy-create the 8 KiB HA worker only when HA is linked so Mijia-only
       devices keep +8 KiB contiguous heap for mbedTLS + BLE coexistence. */
    if (air_ha_linked() && !ensure_ha_worker()) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

bool air_ha_queue_key(int key_index, air_key_gesture_t gesture, uint32_t feedback)
{
    if (!s_events || !air_ha_linked() || key_index < 0 || key_index > 2) return false;
    if (!ensure_ha_worker()) return false;
    if (!air_network_sta_connected()) return false;
    key_event_t event = {.key = key_index, .gesture = gesture, .feedback = feedback,
        .identity = air_event_new(), .route = air_ha_route()};
    if (event.route == AIR_ROUTE_MQTT ||
        ((event.route == AIR_ROUTE_HA || gesture != AIR_KEY_SHORT) && !event.identity.expires_at)) return false;
    if (!air_network_work_begin()) return false;
    bool queued = xQueueSend(s_events, &event, 0) == pdTRUE;
    if (!queued) air_network_work_end();
    return queued;
}
