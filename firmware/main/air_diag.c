#include "air_diag.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"

static const char *TAG = "air_diag";
#define AIR_DIAG_VERSION 1u

typedef struct {
    uint32_t version;
    uint8_t count, head;
    uint8_t reserved[2];
    air_diag_point_t points[AIR_DIAG_POINTS];
} air_diag_store_t;

static air_diag_store_t *s_store_ptr;
#define s_store (*s_store_ptr)
static uint32_t s_start_ms, s_last_ms, s_previous_sleep_ms;
static uint32_t s_previous_keys, s_previous_ble_events, s_previous_ble_failures;
static uint32_t s_eligible_ms, s_led_lock_ms, s_wifi_ms, s_usb_ms, s_sleep_ms;
static bool s_started;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static uint16_t clamp_u16(uint32_t n)
{
    return n > UINT16_MAX ? UINT16_MAX : (uint16_t)n;
}

static void append(air_diag_point_t point)
{
    portENTER_CRITICAL(&s_lock);
    s_store.points[s_store.head] = point;
    s_store.head = (uint8_t)((s_store.head + 1u) % AIR_DIAG_POINTS);
    if (s_store.count < AIR_DIAG_POINTS) ++s_store.count;
    portEXIT_CRITICAL(&s_lock);
}

void air_diag_init(void)
{
    if (!s_store_ptr) {
        s_store_ptr = calloc(1, sizeof(air_diag_store_t));
        if (!s_store_ptr) return;
        s_store_ptr->version = AIR_DIAG_VERSION;
    }
    nvs_handle_t nvs;
    if (nvs_open("airdiag", NVS_READONLY, &nvs) == ESP_OK) {
        size_t size = sizeof(s_store);
        if (nvs_get_blob(nvs, "samples", &s_store, &size) != ESP_OK ||
            size != sizeof(s_store) || s_store.version != AIR_DIAG_VERSION ||
            s_store.count > AIR_DIAG_POINTS || s_store.head >= AIR_DIAG_POINTS) {
            memset(&s_store, 0, sizeof(s_store));
            s_store.version = AIR_DIAG_VERSION;
        }
        nvs_close(nvs);
    }
    ESP_LOGI(TAG, "NVS 48-hour diagnostics: restored %u / %u half-hour samples",
             s_store.count, AIR_DIAG_POINTS);
}

void air_diag_poll(const air_diag_input_t *in)
{
    if (!in) return;
    if (!s_started) {
        s_started = true;
        s_start_ms = s_last_ms = in->now_ms;
        s_previous_sleep_ms = in->actual_sleep_ms;
        s_previous_keys = in->keys_total;
        s_previous_ble_events = in->ble_events;
        s_previous_ble_failures = in->ble_failures;
        return;
    }
    uint32_t dt = in->now_ms - s_last_ms;
    s_last_ms = in->now_ms;
    if (dt > 65000u) dt = 65000u; /* tolerate 30 s event-driven battery standby polls */
    if (in->sleep_eligible) s_eligible_ms += dt;
    if (in->led_locked) s_led_lock_ms += dt;
    if (in->wifi_on) s_wifi_ms += dt;
    if (in->usb_connected) s_usb_ms += dt;
    uint32_t slept = in->actual_sleep_ms - s_previous_sleep_ms;
    s_previous_sleep_ms = in->actual_sleep_ms;
    if (slept <= 65000u) s_sleep_ms += slept;
    if ((uint32_t)(in->now_ms - s_start_ms) < AIR_DIAG_INTERVAL_MS) return;

    air_diag_point_t point = {
        .minute = in->minute,
        .battery_mv = in->battery_mv < 0 ? -1 :
                      in->battery_mv > INT16_MAX ? INT16_MAX : (int16_t)in->battery_mv,
        .soc = in->soc < 0 || in->soc > 100 ? 255 : (uint8_t)in->soc,
        .voltage_soc = in->voltage_soc < 0 || in->voltage_soc > 100 ? 255 : (uint8_t)in->voltage_soc,
        .charge_state = in->charge_state,
        .flags = (in->radio_ble ? AIR_DIAG_BLE_MODE : 0) |
                 (in->usb_connected ? AIR_DIAG_USB : 0) |
                 (in->uncertain_time ? AIR_DIAG_TIME_UNCERTAIN : 0),
        .auto_sleep_s = clamp_u16(s_sleep_ms / 1000u),
        .eligible_s = clamp_u16(s_eligible_ms / 1000u),
        .led_lock_s = clamp_u16(s_led_lock_ms / 1000u),
        .wifi_on_s = clamp_u16(s_wifi_ms / 1000u),
        .usb_s = clamp_u16(s_usb_ms / 1000u),
        .key_events = clamp_u16(in->keys_total - s_previous_keys),
        .ble_events = clamp_u16(in->ble_events - s_previous_ble_events),
        .ble_failures = clamp_u16(in->ble_failures - s_previous_ble_failures),
    };
    append(point);
    s_start_ms = in->now_ms;
    s_eligible_ms = s_led_lock_ms = s_wifi_ms = s_usb_ms = s_sleep_ms = 0;
    s_previous_keys = in->keys_total;
    s_previous_ble_events = in->ble_events;
    s_previous_ble_failures = in->ble_failures;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open("airdiag", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, "samples", &s_store, sizeof(s_store));
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "diagnostic NVS write failed: %s", esp_err_to_name(err));
    else ESP_LOGI(TAG, "30-min sample: mv=%d soc=%u ocv=%u actual_sleep=%us eligible=%us "
                       "led_lock=%us wifi=%us usb=%us keys=%u ble=%u failures=%u",
                  point.battery_mv, point.soc, point.voltage_soc, point.auto_sleep_s,
                  point.eligible_s, point.led_lock_s, point.wifi_on_s, point.usb_s,
                  point.key_events, point.ble_events, point.ble_failures);
}

unsigned air_diag_count(void)
{
    portENTER_CRITICAL(&s_lock);
    unsigned count = s_store.count;
    portEXIT_CRITICAL(&s_lock);
    return count;
}

bool air_diag_get(unsigned oldest_index, air_diag_point_t *out)
{
    if (!out) return false;
    portENTER_CRITICAL(&s_lock);
    bool found = oldest_index < s_store.count;
    if (found) {
        unsigned first = (s_store.head + AIR_DIAG_POINTS - s_store.count) % AIR_DIAG_POINTS;
        *out = s_store.points[(first + oldest_index) % AIR_DIAG_POINTS];
    }
    portEXIT_CRITICAL(&s_lock);
    return found;
}
