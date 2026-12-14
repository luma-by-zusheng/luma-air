#include "gateway_air_board.h"
#include "gateway_air_buttons.h"
#include "gateway_actions.h"
#include "air_mode_gesture.h"
#include "air_product.h"
#include "air_product_chord.h"
#include "air_network.h"
#include "board_pins.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "gw_board";
static gateway_air_t self;
static gateway_air_board_event_fn emit_event;
static atomic_bool double_enabled[3];
static atomic_bool relay_enabled;
static const gpio_num_t keys[3] = {AIR_GPIO_KEY1, AIR_GPIO_KEY2, AIR_GPIO_KEY3};

bool gateway_air_board_identity(gateway_air_t *out)
{
    if (!out || !self.air_id[0]) return false;
    *out = self;
    return true;
}

bool gateway_air_board_relay_enabled(void) { return atomic_load(&relay_enabled); }

esp_err_t gateway_air_board_set_relay(bool enabled)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("gwboard", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, "relay", enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) atomic_store(&relay_enabled, enabled);
    return err;
}

static void update_double_enabled(const cJSON *doc)
{
    const cJSON *group = cJSON_GetObjectItemCaseSensitive(doc, "double_programs");
    for (unsigned i = 0; i < 3; ++i) {
        const cJSON *list = cJSON_GetArrayItem(group, i);
        atomic_store(&double_enabled[i], cJSON_IsArray(list) && cJSON_GetArraySize(list) > 0);
    }
}

cJSON *gateway_air_board_actions(void)
{
    cJSON *doc = gateway_actions_document(&self);
    if (doc) {
        cJSON_DeleteItemFromObjectCaseSensitive(doc, "source_mac");
        cJSON_AddBoolToObject(doc, "configured", true);
        return doc;
    }
    doc = cJSON_CreateObject();
    if (!doc) return NULL;
    cJSON_AddStringToObject(doc, "device_id", self.air_id);
    cJSON_AddBoolToObject(doc, "configured", false);
    return doc;
}

const char *gateway_air_board_set_actions(const cJSON *input)
{
    static const char *const groups[] = {"programs", "long_programs", "double_programs"};
    cJSON *doc = cJSON_CreateObject();
    if (!doc) return "allocation";
    cJSON_AddStringToObject(doc, "device_id", self.air_id);
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < 3; ++i) {
        const cJSON *group = cJSON_GetObjectItemCaseSensitive(input, groups[i]);
        if (!cJSON_IsArray(group) || cJSON_GetArraySize(group) != 3) {
            cJSON_Delete(doc); return "invalid action groups";
        }
        char *raw = cJSON_PrintUnformatted(group);
        cJSON *copy = cJSON_Duplicate(group, true);
        if (!raw || !copy) { cJSON_free(raw); cJSON_Delete(copy); cJSON_Delete(doc); return "allocation"; }
        for (const unsigned char *p = (const unsigned char *)raw; *p; ++p) hash = (hash ^ *p) * 16777619u;
        hash = (hash ^ 0xffu) * 16777619u;
        cJSON_free(raw);
        cJSON_AddItemToObject(doc, groups[i], copy);
    }
    char revision[9]; snprintf(revision, sizeof(revision), "%08lx", (unsigned long)hash);
    cJSON_AddStringToObject(doc, "actions_revision", revision);
    if (!gateway_actions_validate(doc)) { cJSON_Delete(doc); return "invalid actions"; }
    char error[96] = {0};
    bool ok = gateway_actions_store(&self, doc, error, sizeof(error));
    if (ok) update_double_enabled(doc);
    cJSON_Delete(doc);
    return ok ? NULL : "action storage failed";
}

static void board_keys_task(void *unused)
{
    (void)unused;
    bool raw[3];
    for (unsigned i = 0; i < 3; ++i) raw[i] = gpio_get_level(keys[i]) == 0;
    gateway_air_buttons_t state;
    gateway_air_buttons_init(&state, raw);
    air_mode_gesture_t setup_gesture = {0};
    air_product_chord_t reset_chord = {0};
    bool suppress_mid = false;
    bool suppress_outer = false;
    for (;;) {
        bool doubles[3];
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        for (unsigned i = 0; i < 3; ++i) {
            raw[i] = gpio_get_level(keys[i]) == 0;
            doubles[i] = atomic_load(&double_enabled[i]);
        }
        /* Middle key 3s hold ALWAYS opens LumaAir-* management hotspot */
        if (air_setup_gesture_update(&setup_gesture, raw[1], raw[0] || raw[2], now_ms)) {
            suppress_mid = true;
            ESP_LOGW(TAG, "gateway key 2 hold 3s: opening setup hotspot");
            (void)air_network_open_setup();
        }
        if (!raw[1]) suppress_mid = false;

        /* Outer keys 1+3 hold 8s + release factory resets back to default remote mode */
        air_product_chord_event_t ce = air_product_chord_update(&reset_chord, raw[0], raw[2], raw[1], now_ms);
        if (raw[0] && raw[2]) suppress_outer = true;
        if (!raw[0] && !raw[2]) suppress_outer = false;
        if (ce == AIR_PRODUCT_CHORD_WARN || ce == AIR_PRODUCT_CHORD_RESET_ARMED) {
            ESP_LOGW(TAG, "gateway 1+3 hold: %s",
                     ce == AIR_PRODUCT_CHORD_RESET_ARMED ? "reset armed; release to confirm" : "6s reset warning");
        } else if (ce == AIR_PRODUCT_CHORD_FACTORY_RESET) {
            ESP_LOGW(TAG, "gateway 1+3 factory reset: clearing user namespaces and rebooting to remote mode");
            (void)air_product_factory_reset();
            vTaskDelay(pdMS_TO_TICKS(400));
            esp_restart();
        }

        gateway_air_button_event_t events[6];
        unsigned count = gateway_air_buttons_update(&state, raw, doubles, now_ms, events);
        for (unsigned i = 0; i < count; ++i) {
            if (suppress_mid && events[i].key == 2) continue;
            if (suppress_outer && (events[i].key == 1 || events[i].key == 3)) continue;
            emit_event(events[i].key, events[i].gesture);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

esp_err_t gateway_air_board_start(const char *id, gateway_air_board_event_fn emit)
{
    if (!id || strlen(id) != 6 || !emit) return ESP_ERR_INVALID_ARG;
    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_BT);
    if (err != ESP_OK) return err;
    snprintf(self.air_id, sizeof(self.air_id), "%s", id);
    for (unsigned i = 0; i < 6; ++i) self.address[i] = mac[5 - i];
    emit_event = emit;
    nvs_handle_t h;
    if (nvs_open("gwboard", NVS_READONLY, &h) == ESP_OK) {
        uint8_t enabled = 0;
        if (nvs_get_u8(h, "relay", &enabled) == ESP_OK && enabled == 1)
            atomic_store(&relay_enabled, true);
        nvs_close(h);
    }
    cJSON *saved = gateway_actions_document(&self);
    if (saved) { update_double_enabled(saved); cJSON_Delete(saved); }
    gpio_config_t config = {
        .pin_bit_mask = (1ULL << AIR_GPIO_KEY1) | (1ULL << AIR_GPIO_KEY2) | (1ULL << AIR_GPIO_KEY3),
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&config);
    if (err != ESP_OK) return err;
    return xTaskCreate(board_keys_task, "gateway_keys", 3584, NULL, 4, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
