#include <stdbool.h>
#include <stdatomic.h>
#include <ctype.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "lwip/sockets.h"

#include "air_battery.h"
#include "air_battery_ocv.h"
#include "air_diag.h"
#include "air_evtlog.h"
#include "air_config.h"
#include "air_event.h"
#include "air_access.h"
#include "air_product.h"
#if CONFIG_LUMA_WIFI_PRODUCT
#include "air_ble_setup.h"
#endif
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_rom_sys.h"
#include "air_wake_policy.h"
#include "air_power_policy.h"
#include "bootloader_random.h"
#include "air_ble.h"
#include "air_ble_control.h"
#include "luma_ble_config.h"
#include "air_ha.h"
#include "air_mijia.h"
#include "air_ota_online.h"
#include "air_led.h"
#include "air_mqtt.h"
#include "air_local.h"
#include "air_offline.h"
#include "air_offline_http.h"
#include "air_offline_keys.h"
#include "air_network.h"
#include "air_mode_gesture.h"
#if CONFIG_LUMA_WIFI_PRODUCT
#include "air_product_chord.h"
#include "gateway/air_gateway.h"
#endif
#include "air_lock.h"
#include "board_pins.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_bt.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "nimble/nimble_port.h"
#include "nvs.h"
#include "nvs_flash.h"

#define AIR_KEY_DEBOUNCE_TICKS 3
#define AIR_LONG_PRESS_MS 700
/* After a tap on a key with a double-tap list, wait this long for a second
   tap before sending the first one as an ordinary short press. */
#define AIR_DOUBLE_WINDOW_MS 400
#define AIR_BATT_POWER_CHECK_US 30000000ULL

/* Deep-sleep timer boots only check power until this latch is released. */
static RTC_DATA_ATTR bool s_battery_reserve;
/* Ultra-low-power (~20 uA) idle Deep Sleep state + hourly battery ring buffer. */
#define AIR_DEEP_LOG_RTC_MAGIC     0x444C4F47u
#define AIR_DEEP_LOG_INTERVAL_MIN  60u
#define AIR_DEEP_LOG_BATCH_MAX     12u
#define AIR_BATT_LOW_MV            3730
typedef struct {
    uint32_t magic;
    bool active;
    bool charge_enabled;
    bool time_uncertain;
    uint8_t count;
    uint32_t base_minute;
    int16_t full_mv;
    uint32_t total_sleep_min;
    uint32_t since_sample_min;
    uint32_t pending_discharge_min;
    int8_t last_soc;
    int16_t last_mv;
    uint8_t last_state;
    air_diag_point_t samples[AIR_DEEP_LOG_BATCH_MAX];
} air_deep_rtc_state_t;
static RTC_DATA_ATTR air_deep_rtc_state_t s_deep_rtc;
static TaskHandle_t s_main_task;
static int s_deep_wake_key = -1;
static int s_deep_wake_held_key = -1;
static bool s_deep_wake_dispatching;
#define AIR_IDLE_DEEP_SLEEP_DELAY_MS 120000u
#define AIR_IDLE_DEEP_SLEEP_USB_CHECK_US 60000000ULL
#define AIR_TEMP_BLE_WINDOW_US 180000000LL

static inline void wake_main_loop(void)
{
    if (s_main_task) xTaskNotifyGive(s_main_task);
}

static const char *TAG = "air_debug";
static const gpio_num_t s_key_gpio[3] = {AIR_GPIO_KEY1, AIR_GPIO_KEY2, AIR_GPIO_KEY3};
static portMUX_TYPE s_key_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_key_count[3];
static uint32_t s_key_last_ms[3];
static bool s_key_down[3];
static uint32_t s_events_sent;
static uint32_t s_events_missed;
static char s_last_action[24];
static air_config_t s_config;
static bool s_ble_mode;
static atomic_bool s_mqtt_reconfigure;
static atomic_bool s_wifi_reconfigure;
static httpd_handle_t s_web;
static int64_t s_setup_deadline;
static int64_t s_temp_ble_deadline;
static bool s_ble_paused_for_setup;
static atomic_bool s_reopen_setup;
static atomic_bool s_temp_ble_request;
#if CONFIG_LUMA_WIFI_PRODUCT
/* Key scanner never performs NVS writes, BLE initialization or restart.
 * Each milestone is handed to the slower app task, reset taking priority. */
static atomic_uint s_product_chord_events;
#endif
/* 0: none, 1: Wi-Fi, 2: BLE. NVS writes and restart belong to main. */
static atomic_int s_radio_request;
static TaskHandle_t s_key_task;
static TaskHandle_t s_wake_key_task;
static bool s_light_sleep;
static atomic_uint s_http_started_ms;
static _Atomic(const char *) s_http_path = "none";
static bool s_power_active_state;
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
static atomic_uint s_auto_sleep_ms;
static atomic_uint s_auto_sleep_count;

/* Called by the IDF idle task after an automatic sleep attempt. No IO,
   allocations, or blocking operations are allowed here. */
static esp_err_t IRAM_ATTR auto_sleep_exit(int64_t actual_us, void *unused)
{
    (void)unused;
    if (actual_us >= 1000) {
        atomic_fetch_add_explicit(&s_auto_sleep_ms, (uint32_t)(actual_us / 1000),
                                  memory_order_relaxed);
        atomic_fetch_add_explicit(&s_auto_sleep_count, 1, memory_order_relaxed);
    }
    return ESP_OK;
}
#endif
/* AIR_WIFI_PS_COUNT means "nothing programmed yet"; esp_wifi_start() also
   resets the mode, so the cache is dropped whenever the radio resumes. */
static uint8_t s_wifi_ps_applied = AIR_WIFI_PS_COUNT;
static uint32_t s_pm_min_mhz_applied;
static int8_t s_pm_light_sleep_applied = -1;
static atomic_bool s_wakeup_ready;
static atomic_uint s_wifi_idle_s, s_last_activity_ms, s_wake_pending;
/* Bounded web-session keepalive: lets an active browser page hold off idle
   Wi-Fi sleep while the user is editing, but enforces a hard ceiling per wake
   session so a stuck/buggy tab can never drain the battery indefinitely. */
static atomic_uint s_keepalive_start_ms;
#define AIR_KEEPALIVE_MAX_MS 600000u
static atomic_bool s_wake_network, s_network_recovering;
static atomic_bool s_power_fault;
/* Web recovery window. A failed start_web used to set power_fault, which also
   blocks sleep, so one failure kept the radio up for the whole night - the
   reason a device at 89% had been sitting in Wi-Fi-stays-on for hours. The web
   server now retries on its own for a bounded window and the fault flag is
   reserved for the radio resume, which is the failure that really matters. */
static atomic_uint s_web_retry_until, s_web_retry_at;
#define AIR_WEB_RETRY_MS 120000u
#define AIR_WEB_RETRY_STEP_MS 5000u
typedef struct { int key; air_key_gesture_t gesture; uint32_t feedback, created, lock_epoch; air_route_t route; } wake_key_t;
static QueueHandle_t s_wake_keys;

static uint32_t power_now(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static void power_activity(void)
{
    atomic_store(&s_last_activity_ms, power_now());
    atomic_store(&s_keepalive_start_ms, 0);
    wake_main_loop();
}

static esp_err_t start_web(void); /* defined with the other web setup helpers */

static void web_retry_arm(void)
{
    atomic_store(&s_web_retry_until, power_now() + AIR_WEB_RETRY_MS);
    atomic_store(&s_web_retry_at, 0); /* first attempt in this same pass */
    ESP_LOGW(TAG, "web unavailable; retrying for %u s", (unsigned)(AIR_WEB_RETRY_MS / 1000u));
}

/* Called every housekeeping pass. Succeeds once and the window closes;
   fails for the whole window and the device goes back to its normal sleep
   cycle instead of staying awake on a fault nobody can clear remotely. */
static void web_retry_poll(void)
{
    uint32_t until = atomic_load(&s_web_retry_until);
    if (!until) return;
    if (s_web) { atomic_store(&s_web_retry_until, 0); return; }
    uint32_t now = power_now();
    if ((int32_t)(now - until) >= 0) {
        atomic_store(&s_web_retry_until, 0);
        ESP_LOGW(TAG, "web still unavailable; sleeping again, next key press retries");
        return;
    }
    if ((int32_t)(now - atomic_load(&s_web_retry_at)) < 0) return;
    atomic_store(&s_web_retry_at, now + AIR_WEB_RETRY_STEP_MS);
    if (start_web() == ESP_OK) {
        atomic_store(&s_web_retry_until, 0);
        ESP_LOGI(TAG, "web recovered");
    }
}

/* The configured power policy is the only source for the Wi-Fi power save mode
   and for the CPU floor; the main loop re-runs this and the HTTP request path
   calls it once up front. A session in progress drops power save, because
   DTIM-paced delivery turns every request into ~100 ms and the 113 KiB page
   into most of a minute. */
static void power_sync(bool can_sleep)
{
    static const wifi_ps_type_t modes[AIR_WIFI_PS_COUNT] = {
        WIFI_PS_NONE, WIFI_PS_MIN_MODEM, WIFI_PS_MAX_MODEM};
    static bool was_suspended;
    bool suspended = air_network_suspended();
    if (was_suspended && !suspended) s_wifi_ps_applied = AIR_WIFI_PS_COUNT;
    was_suspended = suspended;
    air_power_config_t config = {.wifi_ps = s_config.wifi_ps, .web_fast = s_config.web_fast,
        .light_sleep = s_config.light_sleep,
        .active_grace_ms = s_config.power_active_s * 1000u};
    bool active = !suspended &&
        air_power_active(config.active_grace_ms, atomic_load(&s_last_activity_ms), power_now());
    /* The LED module renders the active/idle phases itself; it only needs the
       transition edge. The last edge also feeds the status report. */
    if (active != s_power_active_state) {
        s_power_active_state = active;
        air_led_set_power_active(active);
    }
    air_batt_status_t batt_now;
    air_battery_get(&batt_now);
    bool usb_power = batt_now.usb_present || usb_serial_jtag_is_connected();
    bool fast_now = active || (usb_power && !suspended);
    air_power_plan_t plan = air_power_plan(&config, fast_now, can_sleep && !usb_power);
    if (plan.wifi_ps != s_wifi_ps_applied && plan.wifi_ps < AIR_WIFI_PS_COUNT &&
        esp_wifi_set_ps(modes[plan.wifi_ps]) == ESP_OK) s_wifi_ps_applied = plan.wifi_ps;
    if (plan.cpu_min_mhz != s_pm_min_mhz_applied ||
        (int8_t)plan.light_sleep != s_pm_light_sleep_applied) {
        esp_pm_config_t pm = {.max_freq_mhz = AIR_POWER_CPU_MAX_MHZ,
            .min_freq_mhz = plan.cpu_min_mhz, .light_sleep_enable = plan.light_sleep};
        if (esp_pm_configure(&pm) == ESP_OK) {
            s_pm_min_mhz_applied = plan.cpu_min_mhz;
            s_pm_light_sleep_applied = (int8_t)plan.light_sleep;
            s_light_sleep = plan.light_sleep;
            /* Policy permitted, not measured residency in light sleep. */
            air_led_runtime_t led;
            air_led_runtime(&led);
            ESP_LOGI(TAG, "PM policy: auto_sleep=%d eligible=%d active=%d wifi_off=%d "
                         "usb=%d ble_link=%d keys_wake=%d led_lock=%d cpu_min=%luMHz",
                     plan.light_sleep, can_sleep, active, suspended,
                     usb_serial_jtag_is_connected(), air_ble_control_connected(),
                     atomic_load(&s_wakeup_ready), led.power_locked,
                     (unsigned long)plan.cpu_min_mhz);
        }
    }
}

static void request_network_wake(void)
{
    if (!air_event_accepting() || air_lock_active()) return;
    power_activity();
    if (air_network_suspended()) atomic_store(&s_network_recovering, true);
    atomic_store(&s_wake_network, true);
    wake_main_loop();
}
static bool dispatch_wifi_key(int key, air_key_gesture_t gesture, uint32_t feedback)
{
    if (!air_event_accepting() || air_lock_active()) return false;
    bool queued;
    if (air_offline_queue_key(key, gesture, feedback, &queued)) return queued;
    if (gesture == AIR_KEY_SHORT && air_local_queue_key(key, &queued, feedback)) return queued;
    if (CONFIG_LUMA_WIFI_PRODUCT && air_ha_route() == AIR_ROUTE_MIJIA)
        return air_mijia_queue_key(key, gesture, feedback);
    return air_ha_route() == AIR_ROUTE_MQTT ? air_mqtt_publish_key(key, gesture, feedback) :
        air_ha_queue_key(key, gesture, feedback);
}
/* Whether this key can be sent right now. The radio being up is not enough:
   the route itself decides. Previously a key pressed while the broker link
   was down failed on the spot and never reached the replay queue, so a
   device that was awake but cut off from MQTT swallowed every press. */
static bool key_route_ready(void)
{
    if (!air_network_sta_connected() || atomic_load(&s_network_recovering)) return false;
    if (air_offline_ready()) return true;
    switch (air_ha_route()) {
    case AIR_ROUTE_DIRECT: return true; /* LAN devices answer on their own */
    case AIR_ROUTE_MQTT: return air_mqtt_connected();
    case AIR_ROUTE_MIJIA: return air_mijia_linked();
    default: return air_ha_linked();
    }
}

/* Whether the selected route has any configuration behind it at all. A route
   that was never set up cannot be delivered by waiting, so the press is
   reported as failed on the spot - the error lamp answers the user - instead
   of holding the key for the whole wake window and flashing at the end of it.
   DIRECT is the one route with nothing to configure, but it still needs a
   station: the LAN devices answer on their own, over a network this device is
   not on yet. */
static bool key_route_configured(void)
{
    if (air_offline_ready()) return air_config_has_wifi(&s_config);
    switch (air_ha_route()) {
    case AIR_ROUTE_MQTT: return air_config_has_mqtt(&s_config);
    case AIR_ROUTE_HA: return air_ha_linked();
    case AIR_ROUTE_MIJIA: return air_mijia_linked();
    default: return air_config_has_wifi(&s_config);
    }
}

static bool queue_wifi_key(int key, air_key_gesture_t gesture, uint32_t feedback)
{
    if (atomic_load(&s_wake_pending)) return false;
    if (!key_route_configured()) return false;
    if (key_route_ready()) {
        if (dispatch_wifi_key(key, gesture, feedback)) return true;
        /* Looked ready but the send failed: fall through and wait rather than
           reporting the key lost while the link is visibly up. */
    }
    if (!s_wake_keys) return false;
    /* Keep the first completed gesture until its route is ready. Further
       presses are blocked by the scan task, rather than accumulating toggles
       or replacing the action that woke the device. */
    wake_key_t event = {.key=key, .gesture=gesture, .feedback=feedback, .created=power_now(), .lock_epoch=air_lock_epoch(), .route=air_ha_route()};
    unsigned expected = 0;
    if (!atomic_compare_exchange_strong(&s_wake_pending, &expected, 1)) return false;
    if (xQueueSend(s_wake_keys, &event, 0) == pdTRUE) return true;
    atomic_fetch_sub(&s_wake_pending, 1);
    return false;
}
static const char *key_gesture_name(air_key_gesture_t gesture);

/* The configured battery query is consumed by the device: it plays the level
   gauge once and is never routed anywhere. The lamp still has to answer for the
   press - with the four tier lamps left at INHERIT (their factory state) there
   is no gauge to play, and reporting that as "sent" told the user a key had
   worked when nothing had happened at all. */
static void play_battery_query(int key, air_key_gesture_t gesture, uint32_t feedback)
{
    air_led_wait(feedback);
    air_led_finish(feedback, AIR_LED_RESULT_SENT);
    bool shown = air_led_show_battery_level();
    if (!shown) air_led_finish(feedback, AIR_LED_RESULT_FAILED);
    ESP_LOGI(TAG, "Scene key %d %s: battery level %s", key + 1, key_gesture_name(gesture),
        shown ? "display" : "query has no tier lamp bound");
}

static void wake_key_worker(void *unused)
{
    (void)unused;
        wake_key_t event;
        for (;;) {
            if (xQueueReceive(s_wake_keys, &event, portMAX_DELAY) != pdTRUE) continue;
            if (air_lock_active() || event.lock_epoch != air_lock_epoch()) {
                atomic_fetch_sub(&s_wake_pending, 1);
                continue;
            }
            /* The battery query gesture is consumed even on the wake path:
               it plays the gauge and must not route an action. */
            if (air_led_battery_query(event.key, event.gesture)) {
                play_battery_query(event.key, event.gesture, event.feedback);
                atomic_fetch_sub(&s_wake_pending, 1);
                continue;
            }
            bool sent = false;
        air_wake_state_t last_state = {0};
        for (;;) {
            if (air_lock_active() || event.lock_epoch != air_lock_epoch()) break;
            bool local = air_offline_key_supported(event.key, event.gesture) ||
                (event.gesture == AIR_KEY_SHORT && air_local_owns_key(event.key));
            air_wake_state_t state = {
                .same_route = event.route == air_ha_route(),
                .station = air_network_sta_connected(),
                .needs_mqtt = !local && event.route == AIR_ROUTE_MQTT,
                .mqtt = air_mqtt_connected(),
                /* Mijia syncs wall clock directly via HTTP Date headers while SNTP runs in parallel. */
                .needs_time = !local && event.route != AIR_ROUTE_MIJIA &&
                              (event.gesture != AIR_KEY_SHORT || event.route != AIR_ROUTE_DIRECT),
                .clock = time(NULL) >= 1704067200,
            };
            last_state = state;
            air_wake_action_t action = air_wake_action(event.created, power_now(), state);
            if (action == AIR_WAKE_DROP) break;
            if (action == AIR_WAKE_SEND) { sent = dispatch_wifi_key(event.key, event.gesture, event.feedback); break; }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (!sent) {
            air_led_finish(event.feedback, AIR_LED_RESULT_FAILED);
            uint32_t dur = power_now() - event.created;
            uint16_t res = !last_state.station ? AIR_ACT_RES_WAKE_WIFI_TMO
                : (last_state.needs_mqtt && !last_state.mqtt) ? AIR_ACT_RES_WAKE_MQTT_TMO
                : (last_state.needs_time && !last_state.clock) ? AIR_ACT_RES_WAKE_CLK_TMO
                : AIR_ACT_RES_EXPIRED;
            const char *why = res == AIR_ACT_RES_WAKE_WIFI_TMO ? "wake_wifi_tmo"
                : res == AIR_ACT_RES_WAKE_MQTT_TMO ? "wake_mqtt_tmo"
                : res == AIR_ACT_RES_WAKE_CLK_TMO ? "wake_clk_tmo" : "wake_drop";
            air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_WAKE_DROP, AIR_EVT_LVL_ERR,
                              air_evtlog_trace_for_feedback(event.feedback), 0,
                              (int16_t)((event.key + 1) * 10 + (int)event.gesture),
                              (int16_t)(event.route * 100 + AIR_LED_RESULT_FAILED),
                              0, dur > 65535u ? 65535u : (uint16_t)dur, 0, res, why);
        }
        atomic_fetch_sub(&s_wake_pending, 1);
    }
}

static const char *key_gesture_name(air_key_gesture_t gesture)
{
    return gesture == AIR_KEY_LONG ? "long" : gesture == AIR_KEY_DOUBLE ? "double" : "short";
}

/* Hand one completed gesture to the radio path and paint its feedback. */
static void send_key_event(int key, air_key_gesture_t gesture, uint32_t feedback)
{
    int16_t kg = (int16_t)((key + 1) * 10 + (int)gesture);
    uint8_t kflags = s_deep_wake_dispatching ? AIR_EVT_FLAG_DEEP_WAKE : 0;
    if (!air_event_accepting()) {
        air_evtlog_record(AIR_EVT_CAT_KEY, AIR_EVT_KEY_DROPPED, AIR_EVT_LVL_WARN,
                          0, kflags, kg, AIR_KEY_DROP_LOW_BATT, 0, 0, 0, 0, "low_batt");
        return;
    }
    /* The lock hold is handled while pressed; its release is never an action. */
    if (air_lock_active() || (air_lock_key() == (unsigned)key + 1 && gesture == AIR_KEY_LONG)) {
        if (air_lock_active()) {
            air_evtlog_record(AIR_EVT_CAT_KEY, AIR_EVT_KEY_DROPPED, AIR_EVT_LVL_INFO,
                              0, kflags, kg, AIR_KEY_DROP_LOCKED, 0, 0, 0, 0, "locked");
        }
        return;
    }
    if (!s_ble_mode && (atomic_load(&s_wake_pending) || air_led_busy())) {
        ESP_LOGI(TAG, "Scene key %d ignored: action pending", key + 1);
        uint16_t why = atomic_load(&s_wake_pending) ? AIR_KEY_DROP_PENDING : AIR_KEY_DROP_LED_BUSY;
        air_evtlog_record(AIR_EVT_CAT_KEY, AIR_EVT_KEY_DROPPED, AIR_EVT_LVL_WARN,
                          0, kflags, kg, (int16_t)why, 0, 0, 0, 0,
                          why == AIR_KEY_DROP_PENDING ? "wake_pending" : "led_busy");
        return;
    }
    /* The configured battery query gesture is consumed by the device: it
       plays the level gauge once and is never routed anywhere. */
    if (air_led_battery_query(key, gesture)) {
        play_battery_query(key, gesture, feedback);
        air_evtlog_record(AIR_EVT_CAT_KEY, AIR_EVT_KEY_BATT_QUERY, AIR_EVT_LVL_INFO,
                          0, kflags, kg, 0, 0, 0, 0, 0, "batt_query");
        return;
    }
    uint16_t trace = air_evtlog_next_trace();
    air_evtlog_bind_feedback(feedback, trace);
    air_led_wait(feedback);
    bool sent = s_ble_mode ? air_ble_queue_key((unsigned)key, gesture, feedback)
                           : queue_wifi_key(key, gesture, feedback);
    if (!sent) air_led_finish(feedback, AIR_LED_RESULT_FAILED);
    portENTER_CRITICAL(&s_key_lock);
    if (sent) ++s_events_sent;
    else ++s_events_missed;
    snprintf(s_last_action, sizeof(s_last_action), "key_%d_%s", key + 1, key_gesture_name(gesture));
    portEXIT_CRITICAL(&s_key_lock);
    ESP_LOGI(TAG, "Scene key %d %s (%s)", key + 1, key_gesture_name(gesture), sent ? "queued" : "offline");
    air_evtlog_record(AIR_EVT_CAT_KEY, sent ? AIR_EVT_KEY_QUEUED : AIR_EVT_KEY_DROPPED,
                      sent ? AIR_EVT_LVL_INFO : AIR_EVT_LVL_WARN,
                      trace, kflags, kg,
                      sent ? (int16_t)(s_ble_mode ? 9 : (int)air_ha_route()) : AIR_KEY_DROP_UNCONFIGURED,
                      0, 0, (uint16_t)(air_network_sta_connected() ? 1 : 0), 0,
                      sent ? (s_deep_wake_dispatching ? "deep_key" : "queued") : "not_ready");
}

extern const uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_gz_end[] asm("_binary_index_html_gz_end");

static void init_board_gpio(void)
{
    /* The charger enable pin and the two charger status pins belong to
       air_battery; only the keys are configured here. */
    gpio_config_t keys = {
        .pin_bit_mask = (1ULL << AIR_GPIO_KEY1) | (1ULL << AIR_GPIO_KEY2) | (1ULL << AIR_GPIO_KEY3),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&keys));
}

static void key_edge(void *unused)
{
    gpio_intr_disable((gpio_num_t)(intptr_t)unused);
    BaseType_t woke = pdFALSE;
    vTaskNotifyGiveFromISR(s_key_task, &woke);
    if (woke) portYIELD_FROM_ISR();
}

static void key_scan_task(void *unused)
{
    uint8_t stable_ticks[3] = {0};
    bool candidate[3] = {false};
    uint32_t pressed_at[3] = {0};
    uint32_t feedback[3] = {0};
    bool suppress_release[3] = {false};
    uint8_t double_wait[3] = {0}; /* 1 = first tap waiting, 2 = second tap held */
    uint32_t first_release_ms[3] = {0};
    uint32_t deferred_feedback[3] = {0};
    int gesture_key = -1; /* Wi-Fi: finish the first gesture before accepting another key. */
    for (int i = 0; i < 3; ++i) suppress_release[i] = gpio_get_level(s_key_gpio[i]) == 0;
    air_mode_gesture_t mode_gesture = {0};
#if CONFIG_LUMA_WIFI_PRODUCT
    air_product_chord_t product_chord = {0};
#endif
    air_mode_gesture_t temp_ble_gesture = {0};
    air_mode_gesture_t setup_gesture = {0};
    air_mode_gesture_t lock_gesture = {0};
    if (s_deep_wake_held_key >= 0 && s_deep_wake_held_key < 3) {
        int hk = s_deep_wake_held_key;
        s_deep_wake_held_key = -1;
        uint32_t boot_ms = (uint32_t)(esp_timer_get_time() / 1000);
        uint32_t held_start = boot_ms > 250u ? boot_ms - 250u : 0u;
        suppress_release[hk] = false;
        candidate[hk] = true;
        stable_ticks[hk] = AIR_KEY_DEBOUNCE_TICKS;
        pressed_at[hk] = held_start;
        portENTER_CRITICAL(&s_key_lock);
        s_key_down[hk] = true;
        ++s_key_count[hk];
        s_key_last_ms[hk] = held_start;
        portEXIT_CRITICAL(&s_key_lock);
        if (hk == 0) {
            temp_ble_gesture.armed = true;
            temp_ble_gesture.active = true;
            temp_ble_gesture.started = held_start;
        } else if (hk == 1) {
            setup_gesture.armed = true;
            setup_gesture.active = true;
            setup_gesture.started = held_start;
        }
    }
    unsigned previous_lock_key = 0;
    s_key_task = xTaskGetCurrentTaskHandle();
    bool interrupts = gpio_install_isr_service(0) == ESP_OK;
    for (int i = 0; i < 3 && interrupts; ++i)
        interrupts = gpio_isr_handler_add(s_key_gpio[i], key_edge,
            (void *)(intptr_t)s_key_gpio[i]) == ESP_OK;
    esp_pm_lock_handle_t scan_lock = NULL;
    bool wakeup = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "keys", &scan_lock) == ESP_OK;
    if (scan_lock) esp_pm_lock_acquire(scan_lock);
    wakeup = esp_sleep_enable_gpio_wakeup() == ESP_OK && wakeup && interrupts;
    atomic_store(&s_wakeup_ready, wakeup);
    for (;;) {
        if (!air_event_accepting()) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        uint32_t scan_ms = (uint32_t)(esp_timer_get_time() / 1000);
        /* A held-back first tap whose double-tap window has expired was a
           plain short press after all. */
        for (int i = 0; i < 3; ++i) {
            if (double_wait[i] == 1 &&
                (uint32_t)(scan_ms - first_release_ms[i]) >= AIR_DOUBLE_WINDOW_MS) {
                double_wait[i] = 0;
                send_key_event(i, AIR_KEY_SHORT, deferred_feedback[i]);
                if (gesture_key == i) gesture_key = -1;
            }
        }
        if (stable_ticks[0] >= AIR_KEY_DEBOUNCE_TICKS &&
            stable_ticks[1] >= AIR_KEY_DEBOUNCE_TICKS &&
            stable_ticks[2] >= AIR_KEY_DEBOUNCE_TICKS) {
            unsigned lock_key = air_lock_key();
            if (lock_key != previous_lock_key) {
                memset(&lock_gesture, 0, sizeof(lock_gesture));
                previous_lock_key = lock_key;
            }
            if (lock_key && air_setup_gesture_update(&lock_gesture,
                    s_key_down[lock_key - 1],
                    s_key_down[lock_key % 3] || s_key_down[(lock_key + 1) % 3], scan_ms)) {
                esp_err_t lock_err = air_lock_toggle();
                memset(double_wait, 0, sizeof(double_wait));
                gesture_key = -1;
                memset(&mode_gesture, 0, sizeof(mode_gesture));
                memset(&setup_gesture, 0, sizeof(setup_gesture));
                for (int k = 0; k < 3; ++k) suppress_release[k] = s_key_down[k];
                air_led_hold(false);
                air_led_setup_result(lock_err == ESP_OK);
                if (lock_err == ESP_OK) {
                    if (!air_lock_active()) request_network_wake();
                    ESP_LOGI(TAG, "key %u hold: %s", lock_key, air_lock_active() ? "locked" : "unlocked");
                } else ESP_LOGE(TAG, "lock save failed: %s", esp_err_to_name(lock_err));
            }
            bool chord = !air_lock_active() && s_key_down[0] && s_key_down[2];
            if (chord) {
                suppress_release[0] = suppress_release[2] = true;
                double_wait[0] = double_wait[2] = 0;
                if (gesture_key == 0 || gesture_key == 2) gesture_key = -1;
            }
#if CONFIG_LUMA_WIFI_PRODUCT
            air_product_chord_event_t chord_event = air_product_chord_update(
                &product_chord,s_key_down[0],s_key_down[2],s_key_down[1],scan_ms);
            if (chord_event != AIR_PRODUCT_CHORD_NONE) {
                atomic_fetch_or(&s_product_chord_events, 1u << (unsigned)chord_event);
                wake_main_loop();
                /* A dedicated management gesture must not complete any
                 * pending first tap, short, double or long HA/MQTT action. */
                suppress_release[0] = suppress_release[2] = true;
                double_wait[0] = double_wait[2] = 0;
                if (gesture_key == 0 || gesture_key == 2) gesture_key = -1;
            }
#else
            if (!air_lock_active() && air_mode_gesture_update(&mode_gesture, s_key_down[0],
                                         s_key_down[2], s_key_down[1], scan_ms))
                atomic_store(&s_radio_request, s_ble_mode ? 1 : 2);
#endif
            /* Key 1 3 s hold opens a temporary BLE Quick Discovery window (180 s)
               so the HarmonyOS app can discover and wake the device without keeping
               BLE permanently enabled. */
            if (lock_key != 1 && !air_lock_active() &&
                air_setup_gesture_update(&temp_ble_gesture, s_key_down[0],
                                         s_key_down[1] || s_key_down[2], scan_ms)) {
                suppress_release[0] = true;
                double_wait[0] = 0;
                gesture_key = -1;
                atomic_store(&s_temp_ble_request, true);
                wake_main_loop();
            }
            /* Middle key 3 s hold ALWAYS opens Wi-Fi management, regardless of
               BLE mode, sleep state, or lock state. */
            if (lock_key != 2 && air_setup_gesture_update(&setup_gesture, s_key_down[1],
                                          s_key_down[0] || s_key_down[2], scan_ms)) {
                suppress_release[1] = true;
                double_wait[1] = 0;
                gesture_key = -1;
                atomic_store(&s_reopen_setup, true);
                wake_main_loop();
            }
        }
        for (int i = 0; i < 3; ++i) {
            bool down = gpio_get_level(s_key_gpio[i]) == 0;
            if (down != candidate[i]) {
                candidate[i] = down;
                stable_ticks[i] = 1;
            } else if (stable_ticks[i] < AIR_KEY_DEBOUNCE_TICKS) {
                ++stable_ticks[i];
            }
            if (stable_ticks[i] >= AIR_KEY_DEBOUNCE_TICKS && down != s_key_down[i]) {
                uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
                portENTER_CRITICAL(&s_key_lock);
                s_key_down[i] = down;
                if (down) {
                    ++s_key_count[i];
                    s_key_last_ms[i] = now_ms;
                    pressed_at[i] = now_ms;
                }
                portEXIT_CRITICAL(&s_key_lock);
                if (down) {
                    /* Only ordinary actions are gated. Physical key states
                       still feed the management/lock gestures above. Do not
                       restart LED feedback or extend the wake window for an
                       ignored press; its release remains ignored after unlock. */
                    if (!s_ble_mode && !air_lock_active() &&
                        (atomic_load(&s_wake_pending) || air_led_busy() ||
                         (gesture_key >= 0 && gesture_key != i))) {
                        suppress_release[i] = true;
                        double_wait[i] = 0;
                        ESP_LOGI(TAG, "Scene key %d ignored: action pending", i + 1);
                        int16_t why = atomic_load(&s_wake_pending) ? AIR_KEY_DROP_PENDING
                            : air_led_busy() ? AIR_KEY_DROP_LED_BUSY : AIR_KEY_DROP_OTHER_KEY;
                        air_evtlog_record(AIR_EVT_CAT_KEY, AIR_EVT_KEY_DROPPED, AIR_EVT_LVL_WARN,
                                          0, 0, (int16_t)((i + 1) * 10), why, 0, 0, 0, 0,
                                          why == AIR_KEY_DROP_PENDING ? "scan_pending"
                                          : why == AIR_KEY_DROP_LED_BUSY ? "scan_led_busy" : "scan_other_key");
                        continue;
                    }
                    if (!s_ble_mode) gesture_key = i;
                    if (double_wait[i] == 1) double_wait[i] = 2; /* second tap of a double */
                    if (!s_ble_mode) request_network_wake();
                    feedback[i] = air_lock_active() ? 0 : air_led_begin();
                    ESP_LOGI(TAG, "Scene key %d pressed", i + 1);
                } else {
                    if (suppress_release[i]) {
                        suppress_release[i] = false;
                        if (gesture_key == i) gesture_key = -1;
                        continue;
                    }
                    if (air_lock_active()) {
                        double_wait[i] = 0;
                        if (gesture_key == i) gesture_key = -1;
                        continue;
                    }
                    bool long_press = (uint32_t)(now_ms - pressed_at[i]) >= AIR_LONG_PRESS_MS;
                    if (double_wait[i] == 2) {
                        /* Second tap released: a quick release completes the
                           double tap, a hold counts as the long press. */
                        double_wait[i] = 0;
                        send_key_event(i, long_press ? AIR_KEY_LONG : AIR_KEY_DOUBLE, feedback[i]);
                        if (gesture_key == i) gesture_key = -1;
                    } else if (!long_press && ((air_ha_route() == AIR_ROUTE_MIJIA
                               ? air_mijia_double_configured(i)
                               : air_ha_double_configured(i)) ||
                               air_led_battery_query(i, AIR_KEY_DOUBLE))) {
                        /* The tap may still become a double: hold the short
                           press for the double-tap window. */
                        double_wait[i] = 1;
                        first_release_ms[i] = now_ms;
                        deferred_feedback[i] = feedback[i];
                    } else {
                        send_key_event(i, long_press ? AIR_KEY_LONG : AIR_KEY_SHORT, feedback[i]);
                        if (gesture_key == i) gesture_key = -1;
                    }
                }
            }
        }
        bool idle = interrupts;
        for (int i = 0; i < 3; ++i)
            idle = idle && !s_key_down[i] && !candidate[i] && !double_wait[i] &&
                stable_ticks[i] >= AIR_KEY_DEBOUNCE_TICKS && gpio_get_level(s_key_gpio[i]);
        if (idle && wakeup) {
            /* LOW_LEVEL wake and GPIO IRQ share the interrupt type register.
               Arm only when released; ISR disables the level IRQ before notifying. */
            ulTaskNotifyTake(pdTRUE, 0);
            for (int i = 0; i < 3; ++i) {
                if (gpio_wakeup_enable(s_key_gpio[i], GPIO_INTR_LOW_LEVEL) != ESP_OK ||
                    gpio_intr_enable(s_key_gpio[i]) != ESP_OK) {
                    wakeup = false;
                    atomic_store(&s_wakeup_ready, false);
                }
            }
            bool released = wakeup;
            for (int i = 0; i < 3; ++i) released = released && gpio_get_level(s_key_gpio[i]);
            if (released) {
                esp_pm_lock_release(scan_lock);
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
                esp_pm_lock_acquire(scan_lock);
            }
            for (int i = 0; i < 3; ++i) {
                gpio_intr_disable(s_key_gpio[i]);
                gpio_wakeup_disable(s_key_gpio[i]);
            }
        } else vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void no_cache(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

static esp_err_t page_get(httpd_req_t *req)
{
    if (!air_network_work_begin()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "sleeping");
    }
    power_activity();
    /* Switch before the body goes out: the first request after an idle period
       would otherwise be paced by DTIM for its whole transfer. */
    power_sync(false);
    no_cache(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    /* Browsers used for the setup UI universally support gzip. Serving the
       single compressed representation avoids carrying a second 159 KB copy
       of the same page in every OTA image. */
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    esp_err_t err = httpd_resp_send(req, (const char *)index_html_gz_start,
                                    index_html_gz_end - index_html_gz_start);
    air_network_work_end();
    return err;
}

static int status_json(char *json, size_t size)
{
    bool down[3];
    uint32_t count[3], last_ms[3];
    uint32_t events_sent, events_missed;
    air_network_retry_status_t net_retry = {0};
    air_network_retry_status(&net_retry);
    char last_action[sizeof(s_last_action)];
    portENTER_CRITICAL(&s_key_lock);
    memcpy(down, s_key_down, sizeof(down));
    memcpy(count, s_key_count, sizeof(count));
    memcpy(last_ms, s_key_last_ms, sizeof(last_ms));
    events_sent = s_events_sent;
    events_missed = s_events_missed;
    memcpy(last_action, s_last_action, sizeof(last_action));
    portEXIT_CRITICAL(&s_key_lock);

    air_batt_status_t batt;
    air_battery_get(&batt);
    air_batt_history_t hist;
    air_battery_history(&hist);
    uint32_t cycles_x10 = air_battery_cycles_x10();
    /* The charger verdict on its own, separate from battery_state: with CE held
       low the two status pins are high impedance and say nothing at all. */
    const char *charge_state;
    if (!batt.charge_enabled) charge_state = "disabled";
    else if (batt.state == AIR_BATT_STATE_CHARGING) charge_state = "charging";
    else if (batt.state == AIR_BATT_STATE_FULL) charge_state = "full";
    else if (batt.state == AIR_BATT_STATE_FAULT) charge_state = "fault";
    else charge_state = "idle";
    char ip[16];
    air_network_get_ip(ip, sizeof(ip));
    uint8_t led_levels[2];
    air_led_levels(led_levels);
    char ble_address[18];
    air_ble_address(ble_address, sizeof(ble_address));
    int length = snprintf(json, size,
        "{\"uptime_ms\":%llu,\"heap_bytes\":%lu,\"heap_largest\":%lu,\"reset_reason\":%d,"
        "\"mac\":\"%s\",\"ssid\":\"%s\",\"ap_clients\":%d,"
        "\"wifi_connected\":%s,\"wifi_ip\":\"%s\",\"wifi_rssi\":%d,"
        "\"wifi_retry_failures\":%u,\"wifi_retry_remaining_ms\":%lu,"
        "\"wifi_probe_failures\":%u,\"wifi_gateway_verified\":%s,\"wifi_recovery_pending\":%s,"
        "\"wifi_configured\":%s,\"mqtt_configured\":%s,\"mqtt_connected\":%s,\"mqtt_state\":\"%s\","
        "\"ha_linked\":%s,\"ha_state\":\"%s\",\"ha_events_sent\":%lu,\"ha_events_failed\":%lu,"
        "\"ha_last_action_ms\":%lu,\"ha_last_event_ms\":%lu,\"ha_last_total_ms\":%lu,"
        "\"event_topic\":\"%s\",\"events_sent\":%lu,\"events_missed\":%lu,"
        "\"last_action\":\"%s\",\"locked\":%s,\"ble_only\":%s,\"ble_started\":%s,\"ble_ready\":%s,\"ble_address\":\"%s\",\"ble_broadcasts\":%u,\"ble_failures\":%u,\"setup_remaining_s\":%ld,"
        "\"battery_raw\":%d,\"battery_mv\":%d,\"battery_mv_smooth\":%d,\"battery_percent\":%d,"
        "\"battery_voltage_soc\":%d,\"battery_soc_restored\":%s,"
        "\"battery_state\":\"%s\",\"battery_level\":\"%s\",\"battery_low\":%s,"
        "\"charge_enabled\":%s,\"charge_state\":\"%s\",\"usb_present\":%s,\"led_entity_state\":%d,"
        "\"charge_n\":%d,\"standby_n\":%d,"
        "\"battery_full_mv\":%d,\"battery_calibrations\":%lu,\"battery_min_mv\":%d,\"battery_max_mv\":%d,"
        "\"battery_sessions\":%lu,\"battery_charge_minutes\":%lu,\"battery_discharge_minutes\":%lu,"
        "\"battery_cycles_x10\":%lu,\"battery_capacity_mah\":%d,"
        "\"wifi_ps\":%d,\"light_sleep\":%s,\"power_active\":%s,"
        "\"keys\":[{\"down\":%s,\"count\":%lu,\"last_ms\":%lu},"
        "{\"down\":%s,\"count\":%lu,\"last_ms\":%lu},"
        "{\"down\":%s,\"count\":%lu,\"last_ms\":%lu}],"
        "\"led\":[%u,%u]}",
        (unsigned long long)(esp_timer_get_time() / 1000),
        (unsigned long)esp_get_free_heap_size(), (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
        (int)esp_reset_reason(),
        air_network_ap_mac(), air_network_ap_ssid(), air_network_ap_clients(),
        air_network_sta_connected() ? "true" : "false", ip, air_network_rssi(),
        (unsigned)net_retry.reconnect_failures, (unsigned long)net_retry.retry_remaining_ms,
        (unsigned)net_retry.probe_failures, net_retry.gateway_verified ? "true" : "false",
        net_retry.reconnect_pending ? "true" : "false",
        air_config_has_wifi(&s_config) ? "true" : "false",
        air_config_has_mqtt(&s_config) ? "true" : "false",
        air_mqtt_connected() ? "true" : "false", air_mqtt_state(),
        air_ha_linked() ? "true" : "false", air_ha_state(),
        (unsigned long)air_ha_events_sent(), (unsigned long)air_ha_events_failed(),
        (unsigned long)air_ha_last_action_ms(), (unsigned long)air_ha_last_event_ms(),
        (unsigned long)air_ha_last_total_ms(),
        air_mqtt_event_topic(),
        (unsigned long)events_sent, (unsigned long)events_missed, last_action,
        air_lock_active() ? "true" : "false",
        s_ble_mode ? "true" : "false", air_ble_started() ? "true" : "false",
        air_ble_ready() ? "true" : "false", ble_address,
        air_ble_broadcasts(), air_ble_failures(),
        (long)(s_ble_mode && s_setup_deadline > esp_timer_get_time()
            ? (s_setup_deadline - esp_timer_get_time()) / 1000000 : 0),
        batt.raw, batt.mv, batt.mv_smooth, batt.percent,
        batt.ocv_percent, batt.soc_restored ? "true" : "false",
        air_battery_state_name(batt.state), air_battery_level_name(batt.level),
        batt.level != AIR_BATT_LEVEL_NORMAL ? "true" : "false",
        batt.charge_enabled ? "true" : "false", charge_state,
        batt.usb_present ? "true" : "false",
        air_led_entity_state(),
        batt.chrg_n, batt.stdby_n,
        hist.full_mv, (unsigned long)hist.calibrations, hist.min_mv, hist.max_mv,
        (unsigned long)hist.charge_sessions, (unsigned long)hist.charge_minutes,
        (unsigned long)hist.discharge_minutes, (unsigned long)cycles_x10,
        AIR_BATT_CAPACITY_MAH,
        (int)s_wifi_ps_applied, s_light_sleep ? "true" : "false", s_power_active_state ? "true" : "false",
        down[0] ? "true" : "false", (unsigned long)count[0], (unsigned long)last_ms[0],
        down[1] ? "true" : "false", (unsigned long)count[1], (unsigned long)last_ms[1],
        down[2] ? "true" : "false", (unsigned long)count[2], (unsigned long)last_ms[2],
        led_levels[0], led_levels[1]);
    return (length < 0 || (size_t)length >= size) ? -1 : length;
}

static esp_err_t status_get(httpd_req_t *req)
{
    char json[2560];
    int length = status_json(json, sizeof(json));
    if (length < 0) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "status overflow");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_send(req, json, length);
}

static int diag_csv_row(const air_diag_point_t *p, char *out, size_t size)
{
    return snprintf(out, size, "%lu,%d,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
        (unsigned long)p->minute, p->battery_mv, p->soc, p->voltage_soc,
        p->charge_state, p->flags, p->auto_sleep_s, p->eligible_s,
        p->led_lock_s, p->wifi_on_s, p->usb_s, p->key_events,
        p->ble_events, p->ble_failures);
}

static const char *const DIAG_CSV_HEADER =
    "minute,mv,soc,voltage_soc,charge_state,flags,actual_light_sleep_s,"
    "sleep_eligible_s,led_lock_s,wifi_on_s,usb_s,key_events,ble_events,ble_failures\n";

/* No periodic network transmission: the user explicitly wakes Wi-Fi to
   download this CSV (optional ?limit=N keeps only the latest N rows). */
static esp_err_t diagnostics_get(httpd_req_t *req)
{
    unsigned limit = 0;
    char query[64];
    char val[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "limit", val, sizeof(val)) == ESP_OK) {
        char *end = NULL;
        long parsed = strtol(val, &end, 10);
        if (end != val && *end == '\0' && parsed > 0) limit = (unsigned)parsed;
    }
    no_cache(req);
    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=luma-air-diagnostics.csv");
    esp_err_t err = httpd_resp_send_chunk(req, DIAG_CSV_HEADER, HTTPD_RESP_USE_STRLEN);
    unsigned count = air_diag_count();
    unsigned start = (limit > 0 && limit < count) ? (count - limit) : 0;
    char batch[512];
    size_t used = 0;
    for (unsigned i = start; err == ESP_OK && i < count; ++i) {
        air_diag_point_t point;
        char row[160];
        if (!air_diag_get(i, &point)) break;
        int len = diag_csv_row(&point, row, sizeof(row));
        if (len < 0 || (size_t)len >= sizeof(row)) return ESP_FAIL;
        if (used + (size_t)len > sizeof(batch)) {
            err = httpd_resp_send_chunk(req, batch, (ssize_t)used);
            used = 0;
            if (err != ESP_OK) break;
        }
        memcpy(batch + used, row, (size_t)len);
        used += (size_t)len;
    }
    if (err == ESP_OK && used > 0) {
        err = httpd_resp_send_chunk(req, batch, (ssize_t)used);
    }
    if (err != ESP_OK) return err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static unsigned parse_limit_query(httpd_req_t *req, unsigned default_limit)
{
    unsigned limit = default_limit;
    char query[64];
    char val[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "limit", val, sizeof(val)) == ESP_OK) {
        char *end = NULL;
        long parsed = strtol(val, &end, 10);
        if (end != val && *end == '\0' && parsed >= 0) limit = (unsigned)parsed;
    }
    return limit;
}

static esp_err_t events_csv_get(httpd_req_t *req)
{
    unsigned limit = parse_limit_query(req, 0);
    no_cache(req);
    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=luma-air-events.csv");
    esp_err_t err = httpd_resp_send_chunk(req, air_evtlog_csv_header(), HTTPD_RESP_USE_STRLEN);
    unsigned count = air_evtlog_count();
    unsigned start = (limit > 0 && limit < count) ? (count - limit) : 0;
    char batch[512];
    size_t used = 0;
    for (unsigned i = start; err == ESP_OK && i < count; ++i) {
        air_evt_rec_t rec;
        char row[192];
        if (!air_evtlog_get(i, &rec)) break;
        int len = air_evtlog_format_csv(&rec, row, sizeof(row));
        if (len < 0 || (size_t)len >= sizeof(row)) return ESP_FAIL;
        if (used + (size_t)len > sizeof(batch)) {
            err = httpd_resp_send_chunk(req, batch, (ssize_t)used);
            used = 0;
            if (err != ESP_OK) break;
        }
        memcpy(batch + used, row, (size_t)len);
        used += (size_t)len;
    }
    if (err == ESP_OK && used > 0) err = httpd_resp_send_chunk(req, batch, (ssize_t)used);
    if (err != ESP_OK) return err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t events_json_get(httpd_req_t *req)
{
    unsigned limit = parse_limit_query(req, 200u);
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    unsigned count = air_evtlog_count();
    unsigned start = (limit > 0 && limit < count) ? (count - limit) : 0;
    char hdr[160];
    int hlen = snprintf(hdr, sizeof(hdr),
        "{\"ready\":%s,\"count\":%u,\"showing\":%u,\"capacity\":%u,\"coredump\":%s,\"events\":[",
        air_evtlog_ready() ? "true" : "false", count, count - start,
        air_evtlog_capacity(), air_evtlog_has_coredump() ? "true" : "false");
    if (hlen < 0 || (size_t)hlen >= sizeof(hdr)) return ESP_FAIL;
    esp_err_t err = httpd_resp_send_chunk(req, hdr, hlen);
    char batch[512];
    size_t used = 0;
    unsigned emitted = 0;
    for (unsigned i = start; err == ESP_OK && i < count; ++i) {
        air_evt_rec_t rec;
        char item[256];
        if (!air_evtlog_get(i, &rec)) break;
        int len = air_evtlog_format_json(&rec, item + (emitted ? 1 : 0),
                                         sizeof(item) - (emitted ? 1 : 0));
        if (len < 0 || (size_t)(len + (emitted ? 1 : 0)) >= sizeof(item)) return ESP_FAIL;
        if (emitted) { item[0] = ','; ++len; }
        if (used + (size_t)len > sizeof(batch)) {
            err = httpd_resp_send_chunk(req, batch, (ssize_t)used);
            used = 0;
            if (err != ESP_OK) break;
        }
        memcpy(batch + used, item, (size_t)len);
        used += (size_t)len;
        ++emitted;
    }
    if (err == ESP_OK && used > 0) err = httpd_resp_send_chunk(req, batch, (ssize_t)used);
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, "]}", 2);
    if (err != ESP_OK) return err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t led_runtime_get(httpd_req_t *req)
{
    air_led_runtime_t runtime;
    air_led_runtime(&runtime);
    char json[512];
    int length = snprintf(json, sizeof(json),
        "{\"now_ms\":%lu,\"frames\":%lu,\"frame_ms\":%lu,\"elapsed_ms\":%lu,"
        "\"wait_ms\":%lu,\"lit_frames\":%lu,\"last_lit_ms\":%lu,\"ticks\":%lu,"
        "\"mode\":%d,\"red_mode\":%d,\"event_seq\":%lu,\"event_mode\":%d,\"sleeping\":%s,\"power_locked\":%s,\"task_state\":%d,"
        "\"stack_free\":%lu,\"duty\":[%lu,%lu],\"wifi_off\":%s,\"radio_ble\":%s,"
        "\"light_sleep_enabled\":%s,\"wakeup_ready\":%s,\"usb_connected\":%s,"
        "\"ble_connected\":%s}",
        (unsigned long)power_now(), (unsigned long)runtime.frames,
        (unsigned long)runtime.frame_ms, (unsigned long)runtime.elapsed_ms,
        (unsigned long)runtime.wait_ms, (unsigned long)runtime.lit_frames,
        (unsigned long)runtime.last_lit_ms, (unsigned long)runtime.ticks,
        runtime.mode, runtime.red_mode, (unsigned long)runtime.event_seq, runtime.event_mode,
        runtime.sleeping ? "true" : "false",
        runtime.power_locked ? "true" : "false", runtime.task_state,
        (unsigned long)runtime.stack_free, (unsigned long)runtime.duty[0],
        (unsigned long)runtime.duty[1],
        air_network_suspended() ? "true" : "false", s_ble_mode ? "true" : "false",
        s_light_sleep ? "true" : "false",
        atomic_load(&s_wakeup_ready) ? "true" : "false",
        usb_serial_jtag_is_connected() ? "true" : "false",
        air_ble_control_connected() ? "true" : "false");
    if (length < 0 || (size_t)length >= sizeof(json))
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "LED runtime overflow");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_send(req, json, length);
}

/* Streamed long-term battery curve. Uses the dedicated airlog Flash ring when
   populated (preserving charge transitions and downsampling >240 points), then
   appends any newer 15-minute trend points. Points carry their own age in
   minutes so clients stay agnostic to reboot resets. */
static esp_err_t battery_history_get(httpd_req_t *req)
{
    uint32_t clock_min = 0;
    bool clock_uncertain = true;
    air_battery_clock(&clock_min, &clock_uncertain);
    air_batt_trend_t trend;
    air_battery_trend(&trend);
    if (trend.now_minute > clock_min) clock_min = trend.now_minute;
    bool uncertain = clock_uncertain || trend.time_uncertain;
    unsigned diag_count = air_diag_count();
    bool use_flash = air_diag_using_partition();
    uint32_t now_min = (uint32_t)(esp_timer_get_time() / 60000000ull);
    uint32_t span_min = AIR_BATT_TREND_SPAN_MIN;
    unsigned interval_min = AIR_BATT_TREND_INTERVAL_MIN;
    if (diag_count > 0) {
        air_diag_point_t oldest = {0};
        if (air_diag_get(0, &oldest) && clock_min > oldest.minute) {
            uint32_t dspan = clock_min - oldest.minute;
            if (dspan > span_min) span_min = dspan;
        }
        interval_min = (diag_count > 1 && span_min / diag_count > 15u) ? (span_min / diag_count) : 30u;
    }
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    char hdr[192];
    int hlen = snprintf(hdr, sizeof(hdr),
        "{\"interval_min\":%u,\"uptime_min\":%lu,\"time_uncertain\":%s,"
        "\"span_min\":%lu,\"storage\":\"%s\",\"total_samples\":%u,\"samples\":[",
        interval_min, (unsigned long)now_min, uncertain ? "true" : "false",
        (unsigned long)span_min, use_flash ? "flash" : "nvs", diag_count);
    if (hlen < 0 || (size_t)hlen >= sizeof(hdr)) return ESP_FAIL;
    esp_err_t err = httpd_resp_send_chunk(req, hdr, hlen);
    char batch[384];
    size_t used = 0;
    unsigned emitted = 0;
    uint32_t last_diag_minute = 0;
    if (err == ESP_OK && diag_count > 0) {
        const unsigned max_pts = 240u;
        unsigned step = diag_count > max_pts ? ((diag_count + max_pts - 1u) / max_pts) : 1u;
        int prev_state = -1;
        for (unsigned i = 0; err == ESP_OK && i < diag_count; ++i) {
            air_diag_point_t p;
            if (!air_diag_get(i, &p)) continue;
            if (p.minute > last_diag_minute) last_diag_minute = p.minute;
            bool state_edge = (prev_state >= 0 && (int)p.charge_state != prev_state);
            prev_state = (int)p.charge_state;
            if (step > 1u && i != 0 && i + 1u != diag_count && !state_edge && (i % step) != 0)
                continue;
            uint32_t age = clock_min > p.minute ? clock_min - p.minute : 0;
            char item[40];
            int ilen = snprintf(item, sizeof(item), "%s[%lu,%u,%u]",
                                emitted ? "," : "", (unsigned long)age,
                                (unsigned)p.soc, (unsigned)p.charge_state);
            if (ilen <= 0 || (size_t)ilen >= sizeof(item)) continue;
            if (used + (size_t)ilen > sizeof(batch)) {
                err = httpd_resp_send_chunk(req, batch, (ssize_t)used);
                used = 0;
                if (err != ESP_OK) break;
            }
            memcpy(batch + used, item, (size_t)ilen);
            used += (size_t)ilen;
            ++emitted;
        }
    }
    for (int i = 0; err == ESP_OK && i < trend.count; ++i) {
        const air_batt_trend_point_t *point = &trend.points[i];
        if (diag_count > 0 && point->minute <= last_diag_minute) continue;
        uint32_t age = clock_min > point->minute ? clock_min - point->minute : 0;
        char item[40];
        int ilen = snprintf(item, sizeof(item), "%s[%lu,%u,%u]",
                            emitted ? "," : "", (unsigned long)age,
                            (unsigned)point->percent, (unsigned)point->state);
        if (ilen <= 0 || (size_t)ilen >= sizeof(item)) continue;
        if (used + (size_t)ilen > sizeof(batch)) {
            err = httpd_resp_send_chunk(req, batch, (ssize_t)used);
            used = 0;
            if (err != ESP_OK) break;
        }
        memcpy(batch + used, item, (size_t)ilen);
        used += (size_t)ilen;
        ++emitted;
    }
    if (err == ESP_OK && used > 0) {
        err = httpd_resp_send_chunk(req, batch, (ssize_t)used);
    }
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, "]}", 2);
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, NULL, 0);
    return err;
}

static esp_err_t led_post(httpd_req_t *req)
{
    char query[64], channel[8], value_text[8];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "channel", channel, sizeof(channel)) != ESP_OK ||
        httpd_query_key_value(query, "value", value_text, sizeof(value_text)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "channel and value required");
    }
    char *end;
    long value = strtol(value_text, &end, 10);
    int index = strcmp(channel, "a") == 0 ? 0 : strcmp(channel, "b") == 0 ? 1 : -1;
    if (index < 0 || end == value_text || *end != '\0' || value < 0 || value > 100) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid LED setting");
    }
    uint8_t levels[2];
    air_led_levels(levels);
    levels[index] = (uint8_t)value;
    air_led_manual(levels[0], levels[1], 15000);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static bool setup_client(httpd_req_t *req)
{
    struct sockaddr_storage peer = {0};
    socklen_t length = sizeof(peer);
    int socket = httpd_req_to_sockfd(req);
    if (socket < 0 || getpeername(socket, (struct sockaddr *)&peer, &length) != 0) {
        ESP_LOGW(TAG, "setup peer unavailable, fd=%d errno=%d", socket, errno);
        return false;
    }
    if (peer.ss_family == AF_INET6) {
        const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)&peer;
        const uint8_t *bytes = v6->sin6_addr.s6_addr;
        bool mapped = true;
        for (int i = 0; i < 10; ++i) mapped = mapped && bytes[i] == 0;
        mapped = mapped && bytes[10] == 0xff && bytes[11] == 0xff;
        if (!mapped) return false;
        uint32_t address = ((uint32_t)bytes[12] << 24) | ((uint32_t)bytes[13] << 16) |
                           ((uint32_t)bytes[14] << 8) | bytes[15];
        return (address & 0xff000000u) == 0x0a000000u ||
               (address & 0xfff00000u) == 0xac100000u ||
               (address & 0xffff0000u) == 0xc0a80000u;
    }
    if (peer.ss_family != AF_INET) {
        ESP_LOGW(TAG, "setup peer family %d unsupported", peer.ss_family);
        return false;
    }
    uint32_t address = ntohl(((struct sockaddr_in *)&peer)->sin_addr.s_addr);
    bool local = (address & 0xff000000u) == 0x0a000000u ||
                 (address & 0xfff00000u) == 0xac100000u ||
                 (address & 0xffff0000u) == 0xc0a80000u;
    if (!local) ESP_LOGW(TAG, "setup peer outside private IPv4 range: %08lx", (unsigned long)address);
    return local;
}

static esp_err_t setup_only(httpd_req_t *req)
{
    if (setup_client(req)) return ESP_OK;
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                               "Connect from the local network or setup hotspot");
}

static char *config_json_body(void)
{
    cJSON *json = cJSON_CreateObject();
    if (!json) return NULL;
    cJSON_AddStringToObject(json, "wifi_ssid", s_config.wifi_ssid);
#if !CONFIG_LUMA_WIFI_PRODUCT
    cJSON_AddStringToObject(json, "wifi_password", s_config.wifi_password);
    cJSON_AddStringToObject(json, "mqtt_password", s_config.mqtt_password);
#endif
    cJSON_AddStringToObject(json, "edition", CONFIG_LUMA_WIFI_PRODUCT ? "wifi-product" : "personal");
    cJSON_AddStringToObject(json, "version", esp_app_get_description()->version);
    cJSON_AddStringToObject(json, "wifi_join_state", air_network_join_state());
    cJSON_AddStringToObject(json, "setup_ssid", air_network_ap_ssid());
    cJSON_AddStringToObject(json, "device_name", s_config.device_name);
    cJSON *names = cJSON_AddArrayToObject(json, "key_names");
    for (int i = 0; i < 3; ++i) cJSON_AddItemToArray(names, cJSON_CreateString(s_config.key_names[i]));
    cJSON_AddBoolToObject(json, "wifi_password_saved", s_config.wifi_password[0] != '\0');
    cJSON_AddStringToObject(json, "mqtt_host", s_config.mqtt_host);
    cJSON_AddNumberToObject(json, "mqtt_port", s_config.mqtt_port);
    cJSON_AddBoolToObject(json, "mqtt_tls", s_config.mqtt_tls);
    cJSON_AddBoolToObject(json, "ble_only", s_config.ble_only);
    cJSON_AddBoolToObject(json, "ble_telemetry", s_config.ble_telemetry);
    cJSON_AddBoolToObject(json, "gateway_mode", s_config.gateway_mode);
    cJSON_AddNumberToObject(json, "lock_key", air_lock_key());
    cJSON_AddBoolToObject(json, "locked", air_lock_active());
    cJSON_AddNumberToObject(json, "wifi_idle_s", s_config.wifi_idle_s);
    cJSON_AddNumberToObject(json, "wifi_ps", s_config.wifi_ps);
    cJSON_AddBoolToObject(json, "web_fast", s_config.web_fast);
    cJSON_AddBoolToObject(json, "light_sleep", s_config.light_sleep);
    cJSON_AddNumberToObject(json, "power_active_s", s_config.power_active_s);
    cJSON_AddBoolToObject(json, "charge_enabled", s_config.charge_enabled);
    cJSON_AddBoolToObject(json, "power_fault", atomic_load(&s_power_fault));
    cJSON_AddStringToObject(json, "mqtt_username", s_config.mqtt_username);
    cJSON_AddBoolToObject(json, "mqtt_password_saved", s_config.mqtt_password[0] != '\0');
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    return body;
}

static esp_err_t config_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    char *body = config_json_body();
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static cJSON *read_json_body(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 4096) return NULL;
    char *body = malloc(req->content_len + 1);
    if (!body) return NULL;
    size_t received = 0;
    while (received < (size_t)req->content_len) {
        int chunk = httpd_req_recv(req, body + received, req->content_len - received);
        if (chunk <= 0) { free(body); return NULL; }
        received += chunk;
    }
    body[received] = '\0';
    cJSON *json = cJSON_ParseWithLength(body, received);
    free(body);
    return json;
}

static bool json_text(const cJSON *root, const char *name, char *out,
                      size_t capacity, bool required)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!item) return !required;
    if (!cJSON_IsString(item) || !item->valuestring) return false;
    size_t length = strlen(item->valuestring);
    if (length >= capacity) return false;
    memcpy(out, item->valuestring, length + 1);
    return true;
}

static void delayed_restart(void *unused)
{
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_restart();
}

/* The BLE control plane carries transport state only: the gateway can ask the
   device to bring its station up, and nothing else. Every configuration change
   goes through the Wi-Fi management surface instead. */
static void ble_control_command(const char *request, char *reply, unsigned capacity)
{
    cJSON *j = cJSON_Parse(request);
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(j, "op");
    bool wake = !air_lock_active() && cJSON_IsString(op) && !strcmp(op->valuestring, "wake");
    if (wake) request_network_wake();
    snprintf(reply, capacity, "{\"ok\":%s,\"wifi\":\"%s\"}", wake ? "true" : "false",
             wake ? (air_network_sta_connected() ? "ready" : "starting") : "idle");
    cJSON_Delete(j);
}

static esp_err_t save_and_restart(httpd_req_t *req, air_config_t *next)
{
    esp_err_t err = air_config_save(next);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
    }
    s_config = *next;
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    err = httpd_resp_sendstr(req, "{\"ok\":true,\"restarting\":true}");
    xTaskCreate(delayed_restart, "apply_config", 2048, NULL, 5, NULL);
    return err;
}

static esp_err_t radio_config_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(json, "ble_only");
    const cJSON *telem = cJSON_GetObjectItemCaseSensitive(json, "ble_telemetry");
    if (!cJSON_IsBool(mode) && !cJSON_IsBool(telem)) {
        cJSON_Delete(json);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ble_only or ble_telemetry boolean required");
    }
    air_config_t next = s_config;
    if (cJSON_IsBool(mode)) next.ble_only = cJSON_IsTrue(mode);
    if (cJSON_IsBool(telem)) next.ble_telemetry = cJSON_IsTrue(telem);
    cJSON_Delete(json);
    return save_and_restart(req, &next);
}

static esp_err_t role_config_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    const cJSON *gm = cJSON_GetObjectItemCaseSensitive(json, "gateway_mode");
    if (!cJSON_IsBool(gm)) {
        cJSON_Delete(json);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "gateway_mode boolean required");
    }
    air_config_t next = s_config;
    next.gateway_mode = cJSON_IsTrue(gm);
    cJSON_Delete(json);
    return save_and_restart(req, &next);
}

static void usb_setup_task(void *unused)
{
    char line[384];
    size_t used = 0;
    for (;;) {
        char ch;
        /* RX interrupts wake this task when bytes arrive. Polling an empty
           USB console every 100 ms also wakes a battery-powered BLE device. */
        int count = usb_serial_jtag_read_bytes(&ch, 1, portMAX_DELAY);
        if (count != 1) continue;
        if (ch == '\r') continue;
        if (ch != '\n') {
            if (used + 1 < sizeof(line)) line[used++] = ch;
            else used = 0;
            continue;
        }
        line[used] = '\0';
        used = 0;
        if (strcmp(line, "PING") == 0) {
            puts("AIRCFG:PONG");
            fflush(stdout);
            continue;
        }
        if (strcmp(line, "STATUS") == 0) {
            char ip[16];
            air_network_get_ip(ip, sizeof(ip));
            air_led_runtime_t led_rt;
            air_led_runtime(&led_rt);
            air_led_config_t led_config;
            air_led_get_config(&led_config);
            uint16_t frame_r = 0, frame_g = 0;bool frame_ov = false;
            /* The lamp the bar is actually showing: the charger's red die when it
               owns that die and the bound lamp renders dark, otherwise the bound
               lamp. Diagnosing led_rt.mode alone would call a charging device
               dark. */
            int visible = led_rt.mode == AIR_LED_OFF && led_rt.red_mode >= 0 ? led_rt.red_mode : led_rt.mode;
            bool frame_known = air_led_mode_truth(visible, &frame_r, &frame_g, &frame_ov);
            uint32_t http_started = atomic_load(&s_http_started_ms);
            printf("AIRCFG:STATUS role=remote ver=%s mijia=%d wifi=%d ip=%s mqtt=%d ble=%d sleep=%d pm=%d power_error=%d wifi_ps=%d heap=%lu largest=%lu ble_started=%d ble_ready=%d led=%d red=%d fr=%d,%d ov=%d red_channel=%u pwm=%lu,%lu led_lock=%d led_sleep=%d key_wake=%d usb=%d ble_link=%d http_ms=%lu ha_sync_ms=%lu http_path=%s key_stack=%lu wake_stack=%lu auto_lan_stack=%lu evt=%u coredump=%d\n",
                   esp_app_get_description()->version, air_mijia_linked() ? 1 : 0,
                   air_network_sta_connected(), ip[0] ? ip : "none",
                   air_mqtt_connected(), s_ble_mode, air_network_suspended(), s_light_sleep, atomic_load(&s_power_fault),
                   (int)s_wifi_ps_applied, (unsigned long)esp_get_free_heap_size(),
                   (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                   air_ble_started(), air_ble_ready(), led_rt.mode, led_rt.red_mode,
                   frame_known ? frame_r : -1, frame_known ? frame_g : -1, frame_ov,
                   (unsigned)led_config.red_channel, (unsigned long)led_rt.duty[0],
                   (unsigned long)led_rt.duty[1], led_rt.power_locked, led_rt.sleeping,
                   atomic_load(&s_wakeup_ready), usb_serial_jtag_is_connected(),
                   air_ble_control_connected(),
                   (unsigned long)(http_started ? power_now() - http_started : 0),
                   (unsigned long)air_ha_sync_busy_ms(), atomic_load(&s_http_path),
                   (unsigned long)(s_key_task ? uxTaskGetStackHighWaterMark(s_key_task) : 0),
                   (unsigned long)(s_wake_key_task ? uxTaskGetStackHighWaterMark(s_wake_key_task) : 0),
                   (unsigned long)air_offline_key_stack_free_min(),
                   air_evtlog_count(), air_evtlog_has_coredump() ? 1 : 0);
            fflush(stdout);
            continue;
        }
        if (strcmp(line, "EVENTS") == 0 || strncmp(line, "EVENTS ", 7) == 0) {
            unsigned count = air_evtlog_count();
            unsigned limit = 80u;
            if (strncmp(line, "EVENTS ", 7) == 0) {
                const char *arg = line + 7;
                if (strcmp(arg, "ALL") == 0 || strcmp(arg, "all") == 0) {
                    limit = 0u;
                } else {
                    char *end = NULL;
                    long parsed = strtol(arg, &end, 10);
                    if (end != arg && *end == '\0' && parsed > 0) limit = (unsigned)parsed;
                }
            }
            unsigned start = (limit > 0u && limit < count) ? (count - limit) : 0u;
            printf("AIREVT:BEGIN count=%u showing=%u capacity=%u ready=%d coredump=%d\n",
                   count, count - start, air_evtlog_capacity(),
                   air_evtlog_ready() ? 1 : 0, air_evtlog_has_coredump() ? 1 : 0);
            printf("AIREVT:%s", air_evtlog_csv_header());
            for (unsigned i = start; i < count; ++i) {
                air_evt_rec_t rec;
                char row[192];
                if (!air_evtlog_get(i, &rec)) break;
                int len = air_evtlog_format_csv(&rec, row, sizeof(row));
                if (len > 0 && (size_t)len < sizeof(row)) printf("AIREVT:%s", row);
                if (((i - start) % 6u) == 5u) { fflush(stdout); vTaskDelay(pdMS_TO_TICKS(20)); }
            }
            puts("AIREVT:END");
            fflush(stdout);
            continue;
        }
        if (strcmp(line, "DIAG") == 0 || strncmp(line, "DIAG ", 5) == 0) {
            unsigned count = air_diag_count();
            unsigned limit = 96u;
            if (strncmp(line, "DIAG ", 5) == 0) {
                const char *arg = line + 5;
                if (strcmp(arg, "ALL") == 0 || strcmp(arg, "all") == 0) {
                    limit = 0u;
                } else {
                    char *end = NULL;
                    long parsed = strtol(arg, &end, 10);
                    if (end != arg && *end == '\0' && parsed > 0) limit = (unsigned)parsed;
                }
            }
            unsigned start = (limit > 0u && limit < count) ? (count - limit) : 0u;
            printf("AIRDIAG:BEGIN count=%u showing=%u interval_min=30 capacity=%u storage=%s\n",
                   count, count - start, air_diag_capacity(),
                   air_diag_using_partition() ? "flash" : "nvs");
            printf("AIRDIAG:%s", DIAG_CSV_HEADER);
            for (unsigned i = start; i < count; ++i) {
                air_diag_point_t point;
                char row[160];
                if (!air_diag_get(i, &point)) break;
                int len = diag_csv_row(&point, row, sizeof(row));
                if (len > 0 && (size_t)len < sizeof(row)) printf("AIRDIAG:%s", row);
                /* Let the USB Serial/JTAG TX FIFO drain; this is an explicit
                   diagnostic export, never a background periodic task. */
                if (((i - start) % 8u) == 7u) { fflush(stdout); vTaskDelay(pdMS_TO_TICKS(20)); }
            }
            puts("AIRDIAG:END");
            fflush(stdout);
            continue;
        }
#if CONFIG_LUMA_WIFI_PRODUCT
        if (strcmp(line, "ROLE GATEWAY") == 0 || strcmp(line, "ROLE REMOTE") == 0) {
            bool to_gw = strcmp(line, "ROLE GATEWAY") == 0;
            esp_err_t rerr = air_config_save_role(to_gw);
            printf("AIRCFG:ROLE %s %s\n", to_gw ? "gateway" : "remote", rerr == ESP_OK ? "OK" : "ERR");
            fflush(stdout);
            if (rerr == ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(200));
                esp_restart();
            }
            continue;
        }
        if (strcmp(line, "SETUP") == 0) {
            printf("AIRCFG:SETUP ssid=%s url=http://192.168.4.1/ version=%s\n",
                   air_network_ap_ssid(), esp_app_get_description()->version);
            memset(line, 0, sizeof(line));
            fflush(stdout);
            continue;
        }
        /* USB-accessible acceptance hook: an existing paired board can
         * exercise the three-minute Web Bluetooth recovery path without
         * erasing NVS or pressing a button inside an enclosure. */
        if (strcmp(line, "PAIR_BLE") == 0) {
            air_product_open_pairing();
            esp_err_t pair_err=air_ble_setup_start();
            puts(pair_err==ESP_OK?"AIRCFG:BLE_PAIR_OK":"AIRCFG:BLE_PAIR_ERR");
            memset(line,0,sizeof(line));
            fflush(stdout);
            continue;
        }
        if (strcmp(line, "BLE_STATUS") == 0) {
            char info[420];
            air_ble_setup_diagnostics(info,sizeof(info));
            printf("AIRCFG:BLE_STATUS %s\n",info);
            memset(line,0,sizeof(line));
            fflush(stdout);
            continue;
        }
#endif
        if (!air_event_accepting()) {
            memset(line, 0, sizeof(line));
            puts("AIRCFG:LOW_BATTERY");
            fflush(stdout);
            continue;
        }
        if (air_lock_active()) {
            memset(line, 0, sizeof(line));
            puts("AIRCFG:LOCKED");
            fflush(stdout);
            continue;
        }
        if (strcmp(line, "HA_TEST_1") == 0) {
            puts(!CONFIG_LUMA_WIFI_PRODUCT && air_ha_queue_key(0, false, air_led_begin()) ? "AIRCFG:HA_TEST_OK" : "AIRCFG:ERR");
            fflush(stdout);
            continue;
        }
        if (strcmp(line, "WAKE") == 0) {
            request_network_wake();
            puts("AIRCFG:WAKE_PENDING");
            fflush(stdout);
            continue;
        }
        if (strcmp(line, "OPEN_SETUP") == 0) {
            atomic_store(&s_reopen_setup, true);
            puts("AIRCFG:SETUP_PENDING");
            fflush(stdout);
            continue;
        }
        cJSON *json = cJSON_Parse(line);
        const cJSON *op = cJSON_GetObjectItemCaseSensitive(json, "op");
        if (cJSON_IsString(op) && strcmp(op->valuestring, "radio") == 0) {
            const cJSON *mode = cJSON_GetObjectItemCaseSensitive(json, "ble_only");
            const cJSON *telem = cJSON_GetObjectItemCaseSensitive(json, "ble_telemetry");
            bool has_mode = cJSON_IsBool(mode);
            bool has_telem = cJSON_IsBool(telem);
            bool next_ble = has_mode ? cJSON_IsTrue(mode) : s_config.ble_only;
            bool next_telem = has_telem ? cJSON_IsTrue(telem) : s_config.ble_telemetry;
            cJSON_Delete(json);
            memset(line, 0, sizeof(line));
            if (!has_mode && !has_telem) {
                puts("AIRCFG:ERR");
                fflush(stdout);
                continue;
            }
            air_config_t next = s_config;
            next.ble_only = next_ble;
            next.ble_telemetry = next_telem;
            esp_err_t rerr = air_config_save(&next);
            memset(&next, 0, sizeof(next));
            if (rerr == ESP_OK) {
                s_config.ble_only = next_ble;
                s_config.ble_telemetry = next_telem;
                printf("AIRCFG:RADIO_OK mode=%s telemetry=%d\n", next_ble ? "ble" : "wifi", next_telem ? 1 : 0);
                fflush(stdout);
                vTaskDelay(pdMS_TO_TICKS(500));
                esp_restart();
            } else {
                puts("AIRCFG:ERR");
                fflush(stdout);
            }
            continue;
        }
        if (cJSON_IsString(op) && strcmp(op->valuestring, "ha_restore") == 0) {
            char url[AIR_HA_URL_CAP] = {0};
            char webhook[AIR_HA_WEBHOOK_CAP] = {0};
            bool valid = json_text(json, "url", url, sizeof(url), true) &&
                         json_text(json, "webhook_id", webhook, sizeof(webhook), true);
            cJSON_Delete(json);
            memset(line, 0, sizeof(line));
            esp_err_t err = valid ? air_ha_restore_registration(url, webhook) : ESP_ERR_INVALID_ARG;
            memset(webhook, 0, sizeof(webhook));
            puts(err == ESP_OK ? "AIRCFG:HA_OK" : "AIRCFG:ERR");
            fflush(stdout);
            continue;
        }
        char ssid[AIR_WIFI_SSID_CAP] = {0};
        char password[AIR_WIFI_PASSWORD_CAP] = {0};
        bool valid = cJSON_IsString(op) && strcmp(op->valuestring, "wifi") == 0 &&
                     json_text(json, "ssid", ssid, sizeof(ssid), true) && ssid[0] &&
                     json_text(json, "password", password, sizeof(password), true) &&
                     (password[0] == '\0' ||
                      (strlen(password) >= 8 && strlen(password) <= 63));
        cJSON_Delete(json);
        memset(line, 0, sizeof(line));
        if (!valid) {
            memset(password, 0, sizeof(password));
            puts("AIRCFG:ERR");
            fflush(stdout);
            continue;
        }
        air_config_t next = s_config;
        snprintf(next.wifi_ssid, sizeof(next.wifi_ssid), "%s", ssid);
        snprintf(next.wifi_password, sizeof(next.wifi_password), "%s", password);
        memset(password, 0, sizeof(password));
        esp_err_t err = air_config_save(&next);
        memset(&next, 0, sizeof(next));
        if (err != ESP_OK) {
            puts("AIRCFG:ERR");
            fflush(stdout);
            continue;
        }
        puts("AIRCFG:OK");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
}

static esp_err_t wifi_config_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid JSON");
    }
    air_config_t next = s_config;
    char ssid[AIR_WIFI_SSID_CAP] = {0};
    char password[AIR_WIFI_PASSWORD_CAP] = {0};
    bool valid = json_text(json, "ssid", ssid, sizeof(ssid), true) &&
                 json_text(json, "password", password, sizeof(password), false);
    const cJSON *clear = cJSON_GetObjectItemCaseSensitive(json, "clear_password");
    if (valid && ssid[0] != '\0' && password[0] != '\0' &&
        (strlen(password) < 8 || strlen(password) > 63)) valid = false;
    if (valid && clear && !cJSON_IsBool(clear)) valid = false;
    if (!valid) {
        cJSON_Delete(json);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid Wi-Fi settings");
    }
    snprintf(next.wifi_ssid, sizeof(next.wifi_ssid), "%s", ssid);
    if (password[0] != '\0') snprintf(next.wifi_password, sizeof(next.wifi_password), "%s", password);
    else if (cJSON_IsTrue(clear) || ssid[0] == '\0' || strcmp(ssid, s_config.wifi_ssid)) next.wifi_password[0] = '\0';
    cJSON_Delete(json);
#if CONFIG_LUMA_WIFI_PRODUCT
    if (!ssid[0]) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID required");
    esp_err_t err = air_config_save(&next);
    if (err != ESP_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
    s_config = next;
    atomic_store(&s_wifi_reconfigure, true);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"connecting\":true}");
#else
    return save_and_restart(req, &next);
#endif
}

static bool valid_host(const char *host)
{
    for (const char *p = host; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!isalnum(c) && c != '.' && c != '-' && c != '_') return false;
    }
    return true;
}

static esp_err_t mqtt_config_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid JSON");
    }
    air_config_t next = s_config;
    char host[AIR_MQTT_HOST_CAP] = {0};
    char username[AIR_MQTT_USERNAME_CAP] = {0};
    char password[AIR_MQTT_PASSWORD_CAP] = {0};
    const cJSON *port = cJSON_GetObjectItemCaseSensitive(json, "port");
    const cJSON *tls = cJSON_GetObjectItemCaseSensitive(json, "tls");
    const cJSON *clear = cJSON_GetObjectItemCaseSensitive(json, "clear_password");
    bool valid = json_text(json, "host", host, sizeof(host), true) &&
                 json_text(json, "username", username, sizeof(username), true) &&
                 json_text(json, "password", password, sizeof(password), false) &&
                 valid_host(host) && cJSON_IsNumber(port) &&
                 port->valuedouble >= 1 && port->valuedouble <= 65535 &&
                 port->valuedouble == (double)port->valueint &&
                 cJSON_IsBool(tls) &&
                 (!clear || cJSON_IsBool(clear));
    if (!valid) {
        cJSON_Delete(json);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid broker settings");
    }
    snprintf(next.mqtt_host, sizeof(next.mqtt_host), "%s", host);
    snprintf(next.mqtt_username, sizeof(next.mqtt_username), "%s", username);
    next.mqtt_port = (uint16_t)port->valueint;
    next.mqtt_tls = cJSON_IsTrue(tls);
    if (cJSON_IsTrue(clear) || host[0] == '\0') next.mqtt_password[0] = '\0';
    else if (password[0] != '\0') snprintf(next.mqtt_password, sizeof(next.mqtt_password), "%s", password);
    cJSON_Delete(json);
#if CONFIG_LUMA_WIFI_PRODUCT
    esp_err_t err = air_config_save(&next);
    if (err != ESP_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
    s_config = next;
    atomic_store(&s_mqtt_reconfigure, true);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
#else
    return save_and_restart(req, &next);
#endif
}

/* Emit one section at a time. Previously the HA page simultaneously allocated
   an 11KB configuration copy, multiple cJSON trees and a second full JSON
   string: Wi-Fi+MQTT could not supply that much *contiguous* heap. */
static esp_err_t ha_emit(httpd_req_t *req, const char *text)
{
    return httpd_resp_send_chunk(req, text, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t ha_emit_string(httpd_req_t *req, const char *value)
{
    cJSON *str = cJSON_CreateString(value);
    if (!str) return ESP_ERR_NO_MEM;
    char *escaped = cJSON_PrintUnformatted(str);
    cJSON_Delete(str);
    if (!escaped) return ESP_ERR_NO_MEM;
    esp_err_t err = ha_emit(req, escaped);
    cJSON_free(escaped);
    return err;
}

static esp_err_t ha_emit_program(httpd_req_t *req, air_ha_ui_field_t field, unsigned key)
{
    char value[AIR_HA_PROGRAM_CAP];
    if (!air_ha_ui_field(field, key, value, sizeof(value))) return ESP_ERR_INVALID_STATE;
    /* Persisted actions are validated at save time. Older/empty entries
       retain the same fallback shape as the legacy JSON builder. */
    if (value[0] == '[') {
        cJSON *parsed = cJSON_Parse(value);
        bool valid = cJSON_IsArray(parsed);
        cJSON_Delete(parsed);
        if (valid) return ha_emit(req, value);
    }
    if (field != AIR_HA_UI_PROGRAM) return ha_emit(req, "[]");
    char scene[AIR_HA_SCENE_CAP];
    if (!air_ha_ui_field(AIR_HA_UI_SCENE, key, scene, sizeof(scene)))
        return ESP_ERR_INVALID_STATE;
    if (!scene[0]) return ha_emit(req, "[]");
    esp_err_t err = ha_emit(req, "[{\"entity_id\":");
    if (err == ESP_OK) err = ha_emit_string(req, scene);
    if (err == ESP_OK) err = ha_emit(req,
        (strncmp(scene, "light.", 6) == 0 || strncmp(scene, "switch.", 7) == 0)
        ? ",\"service\":\"toggle\"}]" : ",\"service\":\"turn_on\"}]");
    return err;
}

static esp_err_t ha_stream_json(httpd_req_t *req)
{
    char header[320];
    int len = snprintf(header, sizeof(header),
        "{\"route\":%d,\"owner\":\"%s\",\"actions_revision\":\"%08lx\",\"events_expired\":%lu,"
        "\"light_sleep_enabled\":%s,\"power_measured\":false,\"linked\":%s,\"device_id\":",
        air_ha_route(), air_ha_route() == AIR_ROUTE_DIRECT ? "device" : "ha",
        (unsigned long)air_ha_actions_revision(),
        (unsigned long)air_ha_events_expired(), s_light_sleep ? "true" : "false",
        air_ha_linked() ? "true" : "false");
    if (len < 0 || (size_t)len >= sizeof(header)) return ESP_ERR_INVALID_SIZE;
    esp_err_t err = ha_emit(req, header);
    if (err == ESP_OK) err = ha_emit_string(req, air_network_device_id());
    char value[AIR_HA_OPTIONS_CAP];
    if (err == ESP_OK) err = ha_emit(req, ",\"url\":");
    if (err == ESP_OK) {
        if (!air_ha_ui_field(AIR_HA_UI_URL, 0, value, sizeof(value))) return ESP_ERR_INVALID_STATE;
        err = ha_emit_string(req, value);
    }
    if (err == ESP_OK) err = ha_emit(req, ",\"state\":");
    if (err == ESP_OK) err = ha_emit_string(req, air_ha_state());
    if (err == ESP_OK) err = ha_emit(req, ",\"scenes\":[");
    for (unsigned i = 0; i < 3 && err == ESP_OK; ++i) {
        if (!air_ha_ui_field(AIR_HA_UI_SCENE, i, value, sizeof(value))) return ESP_ERR_INVALID_STATE;
        if (i) err = ha_emit(req, ",");
        if (err == ESP_OK) err = ha_emit_string(req, value);
    }
    if (err == ESP_OK) err = ha_emit(req, "]");
    static const struct { const char *name; air_ha_ui_field_t field; } groups[] = {
        {",\"programs\":[", AIR_HA_UI_PROGRAM},
        {",\"long_programs\":[", AIR_HA_UI_LONG_PROGRAM},
        {",\"double_programs\":[", AIR_HA_UI_DOUBLE_PROGRAM},
    };
    for (unsigned g = 0; g < 3 && err == ESP_OK; ++g) {
        err = ha_emit(req, groups[g].name);
        for (unsigned i = 0; i < 3 && err == ESP_OK; ++i) {
            if (i) err = ha_emit(req, ",");
            if (err == ESP_OK) err = ha_emit_program(req, groups[g].field, i);
        }
        if (err == ESP_OK) err = ha_emit(req, "]");
    }
    if (err == ESP_OK) err = ha_emit(req, ",\"available_scenes\":");
    if (err == ESP_OK) {
        if (!air_ha_ui_field(AIR_HA_UI_OPTIONS, 0, value, sizeof(value))) return ESP_ERR_INVALID_STATE;
        cJSON *parsed = cJSON_Parse(value);
        bool valid = cJSON_IsArray(parsed);
        cJSON_Delete(parsed);
        err = ha_emit(req, valid ? value : "[]");
    }
    if (err == ESP_OK) err = ha_emit(req, "}");
    return err;
}

static esp_err_t ha_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = ha_stream_json(req);
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : err;
}

/* Lean, read-only transfer format for the Gateway's action cache. No LED
   bindings, HA credentials, scene catalogue or radio settings. */
static esp_err_t ha_actions_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    /* One Content-Length response avoids dozens of tiny chunk writes holding
       the single HTTP task while the Gateway consumes its action cache. Size
       from the actual lists rather than retaining a worst-case 9 KB buffer. */
    static const struct { const char *name; air_key_gesture_t gesture; } groups[] = {
        {",\"programs\":[", AIR_KEY_SHORT},
        {",\"long_programs\":[", AIR_KEY_LONG},
        {",\"double_programs\":[", AIR_KEY_DOUBLE},
    };
    char value[AIR_HA_PROGRAM_CAP];
    size_t capacity = 256;
    for (unsigned g = 0; g < 3; ++g) {
        for (unsigned key = 0; key < 3; ++key) {
            if (!air_ha_action_list(key, groups[g].gesture, value, sizeof(value)))
                return ESP_ERR_INVALID_STATE;
            capacity += strlen(value);
        }
    }
    char *body = malloc(capacity);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    int used = snprintf(body, capacity, "{\"device_id\":\"%s\",\"actions_revision\":\"%08lx\"",
                        air_network_device_id(), (unsigned long)air_ha_actions_revision());
    esp_err_t err = ESP_ERR_INVALID_SIZE;
    if (used < 0 || (size_t)used >= capacity) goto done;
    for (unsigned g = 0; g < 3; ++g) {
        int n = snprintf(body + used, capacity - used, "%s", groups[g].name);
        if (n < 0 || (size_t)n >= capacity - used) goto done;
        used += n;
        for (unsigned key = 0; key < 3; ++key) {
            if (!air_ha_action_list(key, groups[g].gesture, value, sizeof(value))) {
                err = ESP_ERR_INVALID_STATE; goto done;
            }
            n = snprintf(body + used, capacity - used, "%s%s", key ? "," : "", value);
            if (n < 0 || (size_t)n >= capacity - used) goto done;
            used += n;
        }
        if ((size_t)used + 1 >= capacity) goto done;
        body[used++] = ']';
    }
    if ((size_t)used + 1 >= capacity) goto done;
    body[used++] = '}';
    err = httpd_resp_send(req, body, used);
done:
    free(body);
    return err;
}

static esp_err_t ha_json_error(httpd_req_t *req, const char *status, const char *message)
{
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "error", message);
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static char *local_json_body(void)
{
    cJSON *json = air_local_status();
    char *body = json ? cJSON_PrintUnformatted(json) : NULL;
    cJSON_Delete(json);
    return body;
}

static esp_err_t local_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    char *body = local_json_body();
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static esp_err_t local_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    const char *error = cJSON_IsObject(json) ? air_local_save(json) : "invalid_config";
    cJSON_Delete(json);
    if (error) return ha_json_error(req, "400 Bad Request", error);
    return local_get(req);
}

static esp_err_t offline_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    return air_offline_http_get(req);
}
static esp_err_t offline_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    return air_offline_http_post(req);
}

extern const uint8_t led_patterns_gz_start[] asm("_binary_led_patterns_json_gz_start");
extern const uint8_t led_patterns_gz_end[] asm("_binary_led_patterns_json_gz_end");
static esp_err_t led_patterns_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)led_patterns_gz_start,
                           led_patterns_gz_end - led_patterns_gz_start);
}

static char *led_json_body(void)
{
    air_led_config_t config;
    air_led_get_config(&config);
    cJSON *json = cJSON_CreateObject();
    if (!json) return NULL;
    cJSON_AddNumberToObject(json, "profile", config.profile);
    cJSON_AddNumberToObject(json, "idle_mode", config.idle_mode);
    cJSON_AddNumberToObject(json, "idle_brightness", config.idle_brightness);
    cJSON_AddNumberToObject(json, "idle_timeout_s", config.idle_timeout_s);
    cJSON_AddNumberToObject(json, "press_mode", config.press_mode);
    cJSON_AddNumberToObject(json, "success_mode", config.success_mode);
    cJSON_AddNumberToObject(json, "failure_mode", config.failure_mode);
    cJSON_AddNumberToObject(json, "offline_mode", config.offline_mode);
    cJSON_AddNumberToObject(json, "entity_on_mode", config.entity_on_mode);
    cJSON_AddNumberToObject(json, "entity_off_mode", config.entity_off_mode);
    cJSON_AddNumberToObject(json, "charge_mode", config.charge_mode);
    cJSON_AddNumberToObject(json, "charge_full_mode", config.charge_full_mode);
    cJSON_AddNumberToObject(json, "pending_mode", config.pending_mode);
    cJSON_AddNumberToObject(json, "sent_mode", config.sent_mode);
    cJSON_AddNumberToObject(json, "uncertain_mode", config.uncertain_mode);
    cJSON_AddNumberToObject(json, "batt_low_mode", config.batt_low_mode);
    cJSON_AddNumberToObject(json, "batt_critical_mode", config.batt_critical_mode);
    cJSON_AddNumberToObject(json, "batt_full_mode", config.batt_full_mode);
    cJSON_AddNumberToObject(json, "batt_75_mode", config.batt_75_mode);
    cJSON_AddNumberToObject(json, "batt_50_mode", config.batt_50_mode);
    cJSON_AddNumberToObject(json, "active_mode", config.active_mode);
    cJSON_AddNumberToObject(json, "idle_power_mode", config.idle_power_mode);
    cJSON_AddNumberToObject(json, "sleep_mode", config.sleep_mode);
    cJSON_AddNumberToObject(json, "batt_low_percent", config.batt_low_percent);
    cJSON_AddNumberToObject(json, "channel_a", config.channel_a);
    cJSON_AddNumberToObject(json, "channel_b", config.channel_b);
    cJSON_AddNumberToObject(json, "red_channel", config.red_channel);
    cJSON_AddStringToObject(json, "entity_id", config.entity_id);
    cJSON_AddBoolToObject(json, "radio_ble", s_ble_mode);
    /* BLE-mode alternatives: FOLLOW (one below INHERIT) defers to the flat
       Wi-Fi binding above. */
    cJSON *ble = cJSON_AddObjectToObject(json, "ble");
    if (ble) {
        cJSON_AddNumberToObject(ble, "idle_mode", config.ble_idle_mode);
        cJSON_AddNumberToObject(ble, "press_mode", config.ble_press_mode);
        cJSON_AddNumberToObject(ble, "success_mode", config.ble_success_mode);
        cJSON_AddNumberToObject(ble, "failure_mode", config.ble_failure_mode);
        cJSON_AddNumberToObject(ble, "offline_mode", config.ble_offline_mode);
        cJSON_AddNumberToObject(ble, "entity_on_mode", config.ble_entity_on_mode);
        cJSON_AddNumberToObject(ble, "entity_off_mode", config.ble_entity_off_mode);
        cJSON_AddNumberToObject(ble, "charge_mode", config.ble_charge_mode);
        cJSON_AddNumberToObject(ble, "charge_full_mode", config.ble_charge_full_mode);
        cJSON_AddNumberToObject(ble, "sent_mode", config.ble_sent_mode);
        cJSON_AddNumberToObject(ble, "pending_mode", config.ble_pending_mode);
        cJSON_AddNumberToObject(ble, "uncertain_mode", config.ble_uncertain_mode);
        cJSON_AddNumberToObject(ble, "batt_low_mode", config.ble_batt_low_mode);
        cJSON_AddNumberToObject(ble, "batt_critical_mode", config.ble_batt_critical_mode);
        cJSON_AddNumberToObject(ble, "active_mode", config.ble_active_mode);
        cJSON_AddNumberToObject(ble, "idle_power_mode", config.ble_idle_power_mode);
        cJSON_AddNumberToObject(ble, "sleep_mode", config.ble_sleep_mode);
        cJSON_AddNumberToObject(ble, "batt_full_mode", config.ble_batt_full_mode);
        cJSON_AddNumberToObject(ble, "batt_75_mode", config.ble_batt_75_mode);
        cJSON_AddNumberToObject(ble, "batt_50_mode", config.ble_batt_50_mode);
    }
    cJSON_AddNumberToObject(json, "batt_display_gesture", config.batt_display_gesture);
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    return body;
}

static esp_err_t led_config_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    char *body = led_json_body();
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static esp_err_t led_config_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        return ha_json_error(req, "400 Bad Request", "灯光设置无效");
    }
    air_led_config_t config;
    air_led_get_config(&config);
    struct {
        const char *name;
        uint8_t *slot;
        int min, max;
    } fields[] = {
        {"profile", &config.profile, 0, 2},
        {"idle_mode", &config.idle_mode, 0, AIR_LED_CUSTOM_BASE + AIR_LED_LIBRARY_MAX - 1},
        {"entity_on_mode", &config.entity_on_mode, 0, AIR_LED_CUSTOM_BASE + AIR_LED_LIBRARY_MAX - 1},
        {"entity_off_mode", &config.entity_off_mode, 0, AIR_LED_CUSTOM_BASE + AIR_LED_LIBRARY_MAX - 1},
        /* AIR_LED_MODE_INHERIT (top of the uint8_t range) means "keep the
           built-in lamp for this event"; the custom effects below the built-in
           count are also legal hook values. */
        {"charge_mode", &config.charge_mode, 0, AIR_LED_MODE_INHERIT},
        {"charge_full_mode", &config.charge_full_mode, 0, AIR_LED_MODE_INHERIT},
        {"press_mode", &config.press_mode, 0, AIR_LED_MODE_INHERIT},
        {"pending_mode", &config.pending_mode, 0, AIR_LED_MODE_INHERIT},
        {"sent_mode", &config.sent_mode, 0, AIR_LED_MODE_INHERIT},
        {"success_mode", &config.success_mode, 0, AIR_LED_MODE_INHERIT},
        {"uncertain_mode", &config.uncertain_mode, 0, AIR_LED_MODE_INHERIT},
        {"failure_mode", &config.failure_mode, 0, AIR_LED_MODE_INHERIT},
        {"offline_mode", &config.offline_mode, 0, AIR_LED_MODE_INHERIT},
        {"batt_low_mode", &config.batt_low_mode, 0, AIR_LED_MODE_INHERIT},
        {"batt_critical_mode", &config.batt_critical_mode, 0, AIR_LED_MODE_INHERIT},
        {"batt_full_mode", &config.batt_full_mode, 0, AIR_LED_MODE_INHERIT},
        {"batt_75_mode", &config.batt_75_mode, 0, AIR_LED_MODE_INHERIT},
        {"batt_50_mode", &config.batt_50_mode, 0, AIR_LED_MODE_INHERIT},
        {"active_mode", &config.active_mode, 0, AIR_LED_MODE_INHERIT},
        {"idle_power_mode", &config.idle_power_mode, 0, AIR_LED_MODE_INHERIT},
        {"sleep_mode", &config.sleep_mode, 0, AIR_LED_MODE_INHERIT},
        {"batt_low_percent", &config.batt_low_percent, 5, 40},
        {"channel_a", &config.channel_a, 0, 100},
        {"channel_b", &config.channel_b, 0, 100},
        {"red_channel", &config.red_channel, 0, 2},
    };
    bool valid = true;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        cJSON *item = cJSON_GetObjectItemCaseSensitive(json, fields[i].name);
        if (!cJSON_IsNumber(item) || item->valuedouble != item->valueint ||
            item->valueint < fields[i].min || item->valueint > fields[i].max) {
            valid = false;
            break;
        }
        *fields[i].slot = (uint8_t)item->valueint;
    }
    if (valid) valid = json_text(json, "entity_id", config.entity_id,
                                 sizeof(config.entity_id), false);
    /* BLE-mode alternatives are optional: absent means "unchanged", so pages
       and scripts that POST only the flat fields keep working. The numeric
       range stays lenient here (FOLLOW defers to the Wi-Fi binding, INHERIT
       keeps the built-in lamp); the decorative/hook semantics per slot are
       enforced by air_led_save_config. */
    cJSON *ble = cJSON_GetObjectItemCaseSensitive(json, "ble");
    if (ble) {
        struct { const char *name; uint8_t *slot; } ble_fields[] = {
            {"idle_mode", &config.ble_idle_mode},
            {"press_mode", &config.ble_press_mode},
            {"success_mode", &config.ble_success_mode},
            {"failure_mode", &config.ble_failure_mode},
            {"offline_mode", &config.ble_offline_mode},
            {"entity_on_mode", &config.ble_entity_on_mode},
            {"entity_off_mode", &config.ble_entity_off_mode},
            {"charge_mode", &config.ble_charge_mode},
            {"charge_full_mode", &config.ble_charge_full_mode},
            {"sent_mode", &config.ble_sent_mode},
            {"pending_mode", &config.ble_pending_mode},
            {"uncertain_mode", &config.ble_uncertain_mode},
            {"batt_low_mode", &config.ble_batt_low_mode},
            {"batt_critical_mode", &config.ble_batt_critical_mode},
            {"active_mode", &config.ble_active_mode},
            {"idle_power_mode", &config.ble_idle_power_mode},
            {"sleep_mode", &config.ble_sleep_mode},
            {"batt_full_mode", &config.ble_batt_full_mode},
            {"batt_75_mode", &config.ble_batt_75_mode},
            {"batt_50_mode", &config.ble_batt_50_mode},
        };
        if (!cJSON_IsObject(ble)) valid = false;
        for (size_t i = 0; valid && i < sizeof(ble_fields) / sizeof(ble_fields[0]); ++i) {
            cJSON *item = cJSON_GetObjectItemCaseSensitive(ble, ble_fields[i].name);
            if (!item) continue;
            if (!cJSON_IsNumber(item) || item->valuedouble != item->valueint ||
                item->valueint < 0 || item->valueint > AIR_LED_MODE_INHERIT) {
                valid = false;
                break;
            }
            *ble_fields[i].slot = (uint8_t)item->valueint;
        }
    }
    cJSON *brightness = cJSON_GetObjectItemCaseSensitive(json, "idle_brightness");
    cJSON *timeout = cJSON_GetObjectItemCaseSensitive(json, "idle_timeout_s");
    if (brightness) {
        valid = valid && cJSON_IsNumber(brightness) && brightness->valuedouble == brightness->valueint &&
            brightness->valueint >= 0 && brightness->valueint <= 100;
        if (valid) config.idle_brightness = brightness->valueint;
    }
    if (timeout) {
        valid = valid && cJSON_IsNumber(timeout) && timeout->valuedouble == timeout->valueint &&
            timeout->valueint >= 0 && timeout->valueint <= 86400;
        if (valid) config.idle_timeout_s = timeout->valueint;
    }
    /* Optional: the on-demand battery level query gesture (0 = off, 1..6 =
       key 1..3 double/long). Absent keeps the stored value for older pages. */
    cJSON *batt_display = cJSON_GetObjectItemCaseSensitive(json, "batt_display_gesture");
    if (batt_display) {
        valid = valid && cJSON_IsNumber(batt_display) && batt_display->valuedouble == batt_display->valueint &&
            batt_display->valueint >= 0 && batt_display->valueint <= 6;
        if (valid) config.batt_display_gesture = batt_display->valueint;
    }
    cJSON_Delete(json);
    if (!valid || air_led_save_config(&config) != ESP_OK) {
        return ha_json_error(req, "400 Bad Request", "灯光设置无效或保存失败");
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static cJSON *effect_frames_json(const air_led_custom_t *effect)
{
    cJSON *frames = cJSON_CreateArray();
    if (!frames) return NULL;
    for (unsigned i = 0; i < effect->count; ++i) {
        cJSON *frame = cJSON_CreateArray();
        if (!frame || !cJSON_AddItemToArray(frames, frame)) { cJSON_Delete(frame); cJSON_Delete(frames); return NULL; }
        cJSON_AddItemToArray(frame, cJSON_CreateNumber(effect->frames[i].ms));
        cJSON_AddItemToArray(frame, cJSON_CreateNumber(effect->frames[i].red));
        cJSON_AddItemToArray(frame, cJSON_CreateNumber(effect->frames[i].green));
    }
    return frames;
}

static esp_err_t led_custom_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = cJSON_CreateObject();
    if (!json) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    cJSON_AddNumberToObject(json, "version", 2);
    cJSON *library = cJSON_AddArrayToObject(json, "library");
    cJSON *overrides = cJSON_AddObjectToObject(json, "overrides");
    if (!library || !overrides) { cJSON_Delete(json); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory"); }
    for (int slot = 0; slot < AIR_LED_LIBRARY_MAX; ++slot) {
        air_led_custom_t effect;
        cJSON *item = cJSON_CreateObject();
        if (!item || !cJSON_AddItemToArray(library, item)) { cJSON_Delete(item); cJSON_Delete(json); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory"); }
        if (!air_led_library_get(slot, &effect)) {
            cJSON_AddNullToObject(item, "name");
            cJSON_AddNumberToObject(item, "loop", 1);
            cJSON *empty = cJSON_AddArrayToObject(item, "frames");
            if (!empty) { cJSON_Delete(json); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory"); }
            continue;
        }
        cJSON_AddStringToObject(item, "name", effect.name);
        cJSON_AddNumberToObject(item, "loop", effect.loop);
        cJSON *frames = effect_frames_json(&effect);
        if (!frames || !cJSON_AddItemToObject(item, "frames", frames)) { cJSON_Delete(frames); cJSON_Delete(json); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory"); }
    }
    for (int mode = 0; mode < AIR_LED_MODE_COUNT; ++mode) {
        air_led_custom_t effect;
        if (!air_led_override_get(mode, &effect)) continue;
        cJSON *item = cJSON_CreateObject();
        if (!item) { cJSON_Delete(json); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory"); }
        cJSON_AddNumberToObject(item, "loop", effect.loop);
        cJSON *frames = effect_frames_json(&effect);
        char mode_key[8];
        snprintf(mode_key, sizeof(mode_key), "%d", mode);
        if (!frames || !cJSON_AddItemToObject(item, "frames", frames) ||
            !cJSON_AddItemToObject(overrides, mode_key, item)) {
            cJSON_Delete(frames); cJSON_Delete(item); cJSON_Delete(json);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
        }
    }
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

/* Shared keyframe parser: 1..8 frames, times strictly ascending from 0,
   channel values 0..1000. Writes into effect->frames and returns the count,
   or 0 after emitting an error response. */
static unsigned parse_effect_frames(cJSON *frames, air_led_custom_t *effect,
                                    httpd_req_t *req)
{
    if (!cJSON_IsArray(frames) || cJSON_GetArraySize(frames) < 1 ||
        cJSON_GetArraySize(frames) > AIR_LED_CUSTOM_FRAMES) {
        ha_json_error(req, "400 Bad Request", "需要 1-8 个关键帧");
        return 0;
    }
    unsigned count = (unsigned)cJSON_GetArraySize(frames);
    int last_ms = -1;
    unsigned index = 0;
    cJSON *frame;
    cJSON_ArrayForEach(frame, frames) {
        cJSON *t = cJSON_GetArrayItem(frame, 0);
        cJSON *a = cJSON_GetArrayItem(frame, 1);
        cJSON *b = cJSON_GetArrayItem(frame, 2);
        if (!cJSON_IsNumber(t) || !cJSON_IsNumber(a) || !cJSON_IsNumber(b) ||
            t->valuedouble != t->valueint || a->valuedouble != a->valueint ||
            b->valuedouble != b->valueint || t->valueint < 0 || t->valueint > 60000 ||
            t->valueint <= last_ms || a->valueint < 0 || a->valueint > 1000 ||
            b->valueint < 0 || b->valueint > 1000) {
            ha_json_error(req, "400 Bad Request", "关键帧必须时间递增、首帧为 0 ms、亮度 0-1000");
            return 0;
        }
        last_ms = t->valueint;
        effect->frames[index].ms = (uint32_t)t->valueint;
        effect->frames[index].red = (uint16_t)a->valueint;
        effect->frames[index].green = (uint16_t)b->valueint;
        ++index;
    }
    return count;
}

static esp_err_t led_custom_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    cJSON *builtin = cJSON_GetObjectItemCaseSensitive(json, "builtin");
    if (cJSON_IsNumber(builtin)) {
        /* Editing a built-in: same id and name, user curve on top; an empty
           frames array resets it to the factory curve. */
        if (builtin->valuedouble != builtin->valueint || builtin->valueint < 0 ||
            builtin->valueint >= AIR_LED_MODE_COUNT) {
            cJSON_Delete(json);
            return ha_json_error(req, "400 Bad Request", "内置灯效编号无效");
        }
        cJSON *frames = cJSON_GetObjectItemCaseSensitive(json, "frames");
        air_led_custom_t effect = {0};
        if (cJSON_IsArray(frames) && cJSON_GetArraySize(frames) == 0) {
            cJSON_Delete(json);
            esp_err_t err = air_led_override_set(builtin->valueint, &effect);
            if (err != ESP_OK) return ha_json_error(req, "500 Internal Server Error", "复位失败");
            return httpd_resp_sendstr(req, "{\"ok\":true}");
        }
        cJSON *loop = cJSON_GetObjectItemCaseSensitive(json, "loop");
        effect.loop = cJSON_IsBool(loop) && cJSON_IsTrue(loop) ? 1 : 0;
        unsigned count = parse_effect_frames(frames, &effect, req);
        if (!count) { cJSON_Delete(json); return ESP_FAIL; }
        effect.count = (uint8_t)count;
        cJSON_Delete(json);
        esp_err_t err = air_led_override_set(builtin->valueint, &effect);
        if (err != ESP_OK) return ha_json_error(req, "400 Bad Request", "灯效覆盖保存失败");
        return httpd_resp_sendstr(req, "{\"ok\":true}");
    }
    cJSON *slot_item = cJSON_GetObjectItemCaseSensitive(json, "slot");
    if (!cJSON_IsNumber(slot_item) || slot_item->valuedouble != slot_item->valueint ||
        slot_item->valueint < 0 || slot_item->valueint >= AIR_LED_LIBRARY_MAX) {
        cJSON_Delete(json);
        return ha_json_error(req, "400 Bad Request", "灯效槽位无效");
    }
    int slot = slot_item->valueint;
    cJSON *frames = cJSON_GetObjectItemCaseSensitive(json, "frames");
    if (cJSON_IsArray(frames) && cJSON_GetArraySize(frames) == 0) {
        cJSON_Delete(json);
        esp_err_t err = air_led_library_save(slot, &(air_led_custom_t){0});
        if (err != ESP_OK) return ha_json_error(req, "500 Internal Server Error", "灯效删除失败");
        return httpd_resp_sendstr(req, "{\"ok\":true}");
    }
    air_led_custom_t effect = {0};
    if (!json_text(json, "name", effect.name, sizeof(effect.name), true)) {
        cJSON_Delete(json);
        return ha_json_error(req, "400 Bad Request", "灯效名称或关键帧无效");
    }
    cJSON *loop = cJSON_GetObjectItemCaseSensitive(json, "loop");
    effect.loop = cJSON_IsBool(loop) && cJSON_IsTrue(loop) ? 1 : 0;
    unsigned count = parse_effect_frames(frames, &effect, req);
    if (!count) { cJSON_Delete(json); return ESP_FAIL; }
    effect.count = (uint8_t)count;
    cJSON_Delete(json);
    esp_err_t err = air_led_library_save(slot, &effect);
    if (err != ESP_OK) return ha_json_error(req, "400 Bad Request", "灯效保存失败");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t led_play_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    cJSON *keyword = cJSON_GetObjectItemCaseSensitive(json, "keyword");
    if (!cJSON_IsString(keyword) || !keyword->valuestring || !keyword->valuestring[0]) {
        cJSON_Delete(json);
        return ha_json_error(req, "400 Bad Request", "缺少灯效关键字");
    }
    int slot = air_led_custom_find(keyword->valuestring);
    cJSON *duration = cJSON_GetObjectItemCaseSensitive(json, "duration_ms");
    uint32_t duration_ms = cJSON_IsNumber(duration) && duration->valuedouble > 0 &&
        duration->valuedouble <= 60000 ? (uint32_t)duration->valuedouble : 0;
    cJSON_Delete(json);
    if (slot < 0) return ha_json_error(req, "404 Not Found", "没有这个关键字的灯效");
    air_led_play_custom(slot, duration_ms);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ---- Firmware update over Wi-Fi (A/B slots + rollback) ----
   POST /api/ota streams an app image into the non-running slot, validates it,
   points otadata at it and reboots. The bootloader boots the new slot in the
   pending-verify state; app_main confirms it once the radio is healthy, so a
   bad image reverts to the previous slot on the next reboot. */

#define OTA_CHUNK_BUF_SIZE 4096
static atomic_bool s_ota_busy;
static bool s_fw_confirmed;

static const char *ota_state_name(const esp_partition_t *partition)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(partition, &state) != ESP_OK) return "undefined";
    switch (state) {
        case ESP_OTA_IMG_VALID: return "valid";
        case ESP_OTA_IMG_PENDING_VERIFY: return "pending-verify";
        case ESP_OTA_IMG_INVALID: return "invalid";
        case ESP_OTA_IMG_ABORTED: return "aborted";
        default: return "unknown";
    }
}

static esp_err_t ota_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    cJSON *json = cJSON_CreateObject();
    if (!json) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    cJSON_AddStringToObject(json, "version", app->version);
    cJSON_AddStringToObject(json, "project", app->project_name);
    cJSON_AddStringToObject(json, "running", running->label);
    cJSON_AddStringToObject(json, "state", ota_state_name(running));
    cJSON_AddNumberToObject(json, "running_bytes", running->size);
    if (next) {
        cJSON_AddStringToObject(json, "update_slot", next->label);
        cJSON_AddNumberToObject(json, "update_bytes", next->size);
    }
    cJSON_AddStringToObject(json, "product", AIR_OTA_PRODUCT_ID);
    cJSON_AddStringToObject(json, "board", AIR_OTA_BOARD_ID);
    cJSON_AddStringToObject(json, "edition", AIR_OTA_EDITION_ID);
    cJSON_AddStringToObject(json, "manifest_url", AIR_OTA_MANIFEST_URL);
    cJSON_AddNumberToObject(json, "partition_schema", air_ota_partition_schema());
    cJSON_AddBoolToObject(json, "partition_upgrade_needed", !air_diag_using_partition());
    cJSON_AddStringToObject(json, "log_storage", air_diag_using_partition() ? "flash" : "nvs");
    cJSON_AddBoolToObject(json, "busy", atomic_load(&s_ota_busy) || air_ota_online_busy());
    air_ota_online_status_t ost;
    air_ota_online_status(&ost);
    cJSON *online = cJSON_AddObjectToObject(json, "online");
    if (online) {
        cJSON_AddStringToObject(online, "state", ost.state);
        cJSON_AddNumberToObject(online, "progress", ost.progress);
        cJSON_AddNumberToObject(online, "downloaded", ost.downloaded);
        cJSON_AddNumberToObject(online, "total", ost.total);
        cJSON_AddStringToObject(online, "target_version", ost.target_version);
        cJSON_AddStringToObject(online, "error", ost.error);
        cJSON_AddBoolToObject(online, "requires_usb", ost.requires_usb);
        cJSON_AddStringToObject(online, "usb_reason", ost.usb_reason);
        cJSON_AddStringToObject(online, "usb_url", ost.usb_url);
    }
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static esp_err_t ota_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    if (atomic_load(&s_ota_busy) || air_ota_online_busy())
        return ha_json_error(req, "409 Conflict", "已有固件传输在进行");
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (!next) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        no_cache(req);
        return httpd_resp_sendstr(req,
            "{\"error\":\"没有可用的 Wi-Fi OTA 槽位，请连接 USB 并下载最新固件刷入\",\"requires_usb\":true}");
    }
    air_batt_status_t batt;
    air_battery_get(&batt);
    if (batt.level == AIR_BATT_LEVEL_CRITICAL)
        return ha_json_error(req, "409 Conflict", "电量极低，拒绝固件更新");
    size_t total = (size_t)req->content_len;
    if (total <= 0) return ha_json_error(req, "400 Bad Request", "缺少固件内容");
    if (total > next->size) {
        httpd_resp_set_status(req, "413 Payload Too Large");
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        no_cache(req);
        return httpd_resp_sendstr(req,
            "{\"error\":\"当前固件无法通过 Wi-Fi OTA 完整刷入（分区容量或分区表不匹配），请连接 USB 并下载最新固件刷入\",\"requires_usb\":true}");
    }
    if (!air_network_work_begin()) return ha_json_error(req, "503 Service Unavailable", "网络正忙，稍后再试");
    char *ota_chunk_buf = malloc(OTA_CHUNK_BUF_SIZE);
    if (!ota_chunk_buf) {
        air_network_work_end();
        return ha_json_error(req, "500 Internal Server Error", "设备内存不足");
    }
    atomic_store(&s_ota_busy, true);
    esp_ota_handle_t handle = 0;
    esp_err_t err = air_event_accepting() ? esp_ota_begin(next, total, &handle) : ESP_ERR_INVALID_STATE;
    size_t received = 0;
    if (err == ESP_OK) {
        while (received < total && air_event_accepting()) {
            int chunk = httpd_req_recv(req, ota_chunk_buf,
                total - received < OTA_CHUNK_BUF_SIZE ? total - received : OTA_CHUNK_BUF_SIZE);
            if (chunk < 0) {
                if (chunk == HTTPD_SOCK_ERR_TIMEOUT) continue;
                err = ESP_FAIL;
                break;
            }
            if (chunk == 0) { err = ESP_FAIL; break; }
            err = esp_ota_write(handle, ota_chunk_buf, (size_t)chunk);
            if (err != ESP_OK) break;
            received += (size_t)chunk;
        }
        if (!air_event_accepting()) err = ESP_ERR_INVALID_STATE;
        if (err == ESP_OK) err = esp_ota_end(handle); /* validates magic, segments, hash */
        else esp_ota_abort(handle);
    }
    free(ota_chunk_buf);
#if CONFIG_LUMA_WIFI_PRODUCT
    if (err == ESP_OK) {
        esp_app_desc_t candidate;
        err = esp_ota_get_partition_description(next, &candidate);
        if (err == ESP_OK && (strcmp(candidate.project_name, "luma_air") ||
                             strncmp(candidate.version, "air-wifi-", 9)))
            err = ESP_ERR_OTA_VALIDATE_FAILED;
    }
#endif
    if (err == ESP_OK) err = esp_ota_set_boot_partition(next);
    air_network_work_end();
    if (err != ESP_OK) {
        atomic_store(&s_ota_busy, false);
        ESP_LOGE(TAG, "OTA write failed after %u/%u bytes: %s", (unsigned)received, (unsigned)total,
                 esp_err_to_name(err));
        /* esp_ota_write already rejects a wrong magic byte on the first chunk
           (received then stays 0), so the error kind decides, not the count. */
        if (err == ESP_ERR_INVALID_SIZE || err == ESP_ERR_OTA_PARTITION_CONFLICT) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "application/json; charset=utf-8");
            no_cache(req);
            return httpd_resp_sendstr(req,
                "{\"error\":\"当前固件无法通过 Wi-Fi OTA 完整刷入（分区容量或分区表不匹配），请连接 USB 并下载最新固件刷入\",\"requires_usb\":true}");
        }
        return ha_json_error(req, "400 Bad Request",
            err == ESP_ERR_OTA_VALIDATE_FAILED || received == total ?
            "固件校验失败，未切换启动槽" : "固件传输中断，未切换启动槽");
    }
    ESP_LOGI(TAG, "OTA complete: %u bytes -> %s, rebooting", (unsigned)received, next->label);
    esp_err_t send_err = httpd_resp_sendstr(req, "{\"ok\":true,\"reboot\":true}");
    vTaskDelay(pdMS_TO_TICKS(400)); /* let the response reach the client first */
    esp_restart();
    return send_err;
}

static esp_err_t ota_online_check_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    power_activity();
    if (atomic_load(&s_ota_busy)) return ha_json_error(req, "409 Conflict", "已有固件传输在进行");
    air_ota_check_result_t res;
    esp_err_t err = air_ota_online_check(&res);
    cJSON *json = cJSON_CreateObject();
    if (!json) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    cJSON_AddBoolToObject(json, "ok", err == ESP_OK && res.ok);
    cJSON_AddStringToObject(json, "product", AIR_OTA_PRODUCT_ID);
    cJSON_AddStringToObject(json, "board", AIR_OTA_BOARD_ID);
    cJSON_AddStringToObject(json, "edition", AIR_OTA_EDITION_ID);
    cJSON_AddStringToObject(json, "manifest_url", AIR_OTA_MANIFEST_URL);
    cJSON_AddStringToObject(json, "current", res.current_version);
    if (err == ESP_OK && res.ok) {
        cJSON_AddStringToObject(json, "latest", res.latest_version);
        cJSON_AddBoolToObject(json, "update_available", res.update_available);
        cJSON_AddNumberToObject(json, "size", res.size);
        cJSON_AddStringToObject(json, "sha256", res.sha256);
        cJSON_AddStringToObject(json, "notes", res.notes);
        cJSON_AddStringToObject(json, "bin_url", res.bin_url);
        cJSON_AddBoolToObject(json, "requires_usb", res.requires_usb);
        cJSON_AddStringToObject(json, "usb_reason", res.usb_reason);
        cJSON_AddStringToObject(json, "usb_url", res.usb_url);
    } else {
        cJSON_AddStringToObject(json, "error",
            res.error[0] ? res.error : "检查线上更新失败");
    }
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t send_err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return send_err;
}

static esp_err_t ota_online_start_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    power_activity();
    if (atomic_load(&s_ota_busy)) return ha_json_error(req, "409 Conflict", "已有固件传输在进行");
    char err_msg[128] = {0};
    esp_err_t err = air_ota_online_start(err_msg, sizeof(err_msg));
    if (err != ESP_OK) {
        return ha_json_error(req, err == ESP_ERR_INVALID_STATE ? "409 Conflict" : "500 Internal Server Error",
                             err_msg[0] ? err_msg : "无法启动在线更新");
    }
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"started\":true}");
}

static esp_err_t led_preview_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    cJSON *renew = cJSON_GetObjectItemCaseSensitive(json, "preview_id");
    if (renew) {
        bool valid = cJSON_IsNumber(renew) && renew->valuedouble >= 1 && renew->valuedouble <= UINT32_MAX;
        uint32_t id = valid ? (uint32_t)renew->valuedouble : 0;
        valid = valid && renew->valuedouble == (double)id;
        cJSON_Delete(json);
        if (!valid || !air_led_renew_preview(id)) return ha_json_error(req, "409 Conflict", "预览已停止");
        return httpd_resp_sendstr(req, "{\"ok\":true}");
    }
    cJSON *mode = cJSON_GetObjectItemCaseSensitive(json, "mode");
    air_led_config_t config;
    air_led_get_config(&config);
    cJSON *channel_a = cJSON_GetObjectItemCaseSensitive(json, "channel_a");
    cJSON *channel_b = cJSON_GetObjectItemCaseSensitive(json, "channel_b");
    cJSON *red_channel = cJSON_GetObjectItemCaseSensitive(json, "red_channel");
    cJSON *profile = cJSON_GetObjectItemCaseSensitive(json, "profile");
    cJSON *offset = cJSON_GetObjectItemCaseSensitive(json, "elapsed_ms");
    cJSON *brightness = cJSON_GetObjectItemCaseSensitive(json, "idle_brightness");
    uint32_t elapsed = 0;
    bool valid = cJSON_IsNumber(mode) && mode->valuedouble == mode->valueint &&
                 air_led_mode_valid(mode->valueint);
    if (channel_a) valid = valid && cJSON_IsNumber(channel_a) &&
        channel_a->valuedouble == channel_a->valueint &&
        channel_a->valueint >= 0 && channel_a->valueint <= 100;
    if (channel_b) valid = valid && cJSON_IsNumber(channel_b) &&
        channel_b->valuedouble == channel_b->valueint &&
        channel_b->valueint >= 0 && channel_b->valueint <= 100;
    if (red_channel) valid = valid && cJSON_IsNumber(red_channel) &&
        red_channel->valuedouble == red_channel->valueint &&
        red_channel->valueint >= 0 && red_channel->valueint <= 1;
    if (profile) valid = valid && cJSON_IsNumber(profile) && profile->valuedouble == profile->valueint &&
        profile->valueint >= 0 && profile->valueint <= 2;
    if (valid && profile) config.profile = profile->valueint;
    if (offset) {
        valid = valid && cJSON_IsNumber(offset) && offset->valuedouble == offset->valueint &&
            offset->valueint >= 0 && offset->valueint <= 60000;
        if (valid) elapsed = offset->valueint;
    }
    int chosen = valid ? mode->valueint : 0;
    if (brightness) {
        valid = valid && cJSON_IsNumber(brightness) && brightness->valuedouble == brightness->valueint &&
            brightness->valueint >= 0 && brightness->valueint <= 100;
        if (valid) config.idle_brightness = brightness->valueint;
    }
    if (valid && channel_a) config.channel_a = channel_a->valueint;
    if (valid && channel_b) config.channel_b = channel_b->valueint;
    if (valid && red_channel) config.red_channel = red_channel->valueint;
    cJSON_Delete(json);
    if (!valid) return ha_json_error(req, "400 Bad Request", "灯光预设无效");
    bool loops = air_led_mode_loops(chosen);
    uint32_t duration = air_led_mode_duration(chosen);
    if (!duration) duration = 1;
    elapsed = loops ? elapsed % duration : (elapsed < duration ? elapsed : 0);
    uint32_t preview_id = air_led_preview((air_led_mode_t)chosen, config.channel_a, config.channel_b,
                    config.red_channel, config.profile, loops ? 15000 : duration - elapsed, elapsed,
                    config.idle_brightness);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    char result[64]; snprintf(result, sizeof(result), "{\"preview_id\":%lu}", (unsigned long)preview_id);
    return httpd_resp_sendstr(req, result);
}

static esp_err_t led_cancel_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    air_led_cancel_preview();
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t ha_link_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    char url[AIR_HA_URL_CAP] = {0};
    char code[129] = {0};
    char client_id[97] = {0};
    bool valid = cJSON_IsObject(json) &&
                 json_text(json, "url", url, sizeof(url), true) &&
                 json_text(json, "code", code, sizeof(code), true) &&
                 json_text(json, "client_id", client_id, sizeof(client_id), true);
    cJSON_Delete(json);
    char host[84] = {0};
    size_t host_length = httpd_req_get_hdr_value_len(req, "Host");
    if (!host_length || host_length >= sizeof(host) ||
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) valid = false;
    char expected[97];
    snprintf(expected, sizeof(expected), "http://%s", host);
    if (strcmp(client_id, expected) != 0) valid = false;
    if (!valid) {
        memset(code, 0, sizeof(code));
        return ha_json_error(req, "400 Bad Request", "授权请求无效，请重新登录");
    }
    char reason[128] = {0};
    esp_err_t err = air_ha_link(url, code, client_id, reason, sizeof(reason));
    memset(code, 0, sizeof(code));
    if (err != ESP_OK) return ha_json_error(req, "502 Bad Gateway", reason[0] ? reason : "连接失败");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"linked\":true}");
}

static esp_err_t ha_scenes_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    cJSON *items = cJSON_GetObjectItemCaseSensitive(json, "scenes");
    char chosen[3][AIR_HA_SCENE_CAP] = {{0}};
    bool valid = cJSON_IsArray(items) && cJSON_GetArraySize(items) == 3;
    for (int i = 0; i < 3 && valid; ++i) {
        cJSON *item = cJSON_GetArrayItem(items, i);
        valid = cJSON_IsString(item) && item->valuestring &&
                strlen(item->valuestring) < sizeof(chosen[i]);
        if (valid) snprintf(chosen[i], sizeof(chosen[i]), "%s", item->valuestring);
    }
    cJSON_Delete(json);
    if (!valid) return ha_json_error(req, "400 Bad Request", "按键场景无效");
    const char *scenes[3] = {chosen[0], chosen[1], chosen[2]};
    esp_err_t err = air_ha_set_scenes(scenes);
    if (err != ESP_OK) return ha_json_error(req, "400 Bad Request", "场景未保存，请检查选择");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t ha_refresh_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    esp_err_t err = air_ha_refresh_targets();
    if (err != ESP_OK) return ha_json_error(req, "502 Bad Gateway", "读取 HA 设备失败，请稍后重试");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t ha_programs_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    cJSON *items = cJSON_GetObjectItemCaseSensitive(json, "programs");
    cJSON *long_items = cJSON_GetObjectItemCaseSensitive(json, "long_programs");
    cJSON *double_items = cJSON_GetObjectItemCaseSensitive(json, "double_programs");
    char *programs[3] = {0};
    char *long_programs[3] = {0};
    char *double_programs[3] = {0};
    bool valid = cJSON_IsArray(items) && cJSON_GetArraySize(items) == 3;
    for (int i = 0; valid && i < 3; ++i) {
        cJSON *item = cJSON_GetArrayItem(items, i);
        valid = cJSON_IsArray(item) && (programs[i] = cJSON_PrintUnformatted(item));
    }
    /* Long-press and double-tap lists are optional: an absent field leaves the
       current lists untouched (older clients), but a present one must be
       well-formed. */
    bool long_present = long_items != NULL;
    bool long_valid = !long_present;
    if (long_present) {
        long_valid = cJSON_IsArray(long_items) && cJSON_GetArraySize(long_items) == 3;
        for (int i = 0; long_valid && i < 3; ++i) {
            cJSON *item = cJSON_GetArrayItem(long_items, i);
            long_valid = cJSON_IsArray(item) && (long_programs[i] = cJSON_PrintUnformatted(item));
        }
    }
    bool double_present = double_items != NULL;
    bool double_valid = !double_present;
    if (double_present) {
        double_valid = cJSON_IsArray(double_items) && cJSON_GetArraySize(double_items) == 3;
        for (int i = 0; double_valid && i < 3; ++i) {
            cJSON *item = cJSON_GetArrayItem(double_items, i);
            double_valid = cJSON_IsArray(item) && (double_programs[i] = cJSON_PrintUnformatted(item));
        }
    }
    cJSON_Delete(json);
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (valid && long_valid && double_valid) {
        const char *values[3] = {programs[0], programs[1], programs[2]};
        err = air_ha_set_programs(values);
        if (err == ESP_OK && long_present) {
            const char *long_values[3] = {long_programs[0], long_programs[1], long_programs[2]};
            err = air_ha_set_long_programs(long_values);
        }
        if (err == ESP_OK && double_present) {
            const char *double_values[3] = {double_programs[0], double_programs[1], double_programs[2]};
            err = air_ha_set_double_programs(double_values);
        }
    }
    for (int i = 0; i < 3; ++i) if (programs[i]) cJSON_free(programs[i]);
    for (int i = 0; i < 3; ++i) if (long_programs[i]) cJSON_free(long_programs[i]);
    for (int i = 0; i < 3; ++i) if (double_programs[i]) cJSON_free(double_programs[i]);
    if (err != ESP_OK) return ha_json_error(req, "400 Bad Request", "按键动作无效或过多，请检查设置");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t route_post(httpd_req_t *req)
{
    cJSON *json = read_json_body(req);
    cJSON *route = cJSON_GetObjectItemCaseSensitive(json, "route");
    bool valid = cJSON_IsNumber(route) && route->valuedouble == route->valueint &&
        route->valueint >= AIR_ROUTE_DIRECT &&
        route->valueint <= (CONFIG_LUMA_WIFI_PRODUCT ? AIR_ROUTE_MIJIA : AIR_ROUTE_MQTT);
    esp_err_t err = valid ? air_ha_set_route(route->valueint) : ESP_ERR_INVALID_ARG;
    cJSON_Delete(json);
    if (err != ESP_OK) return ha_json_error(req, "400 Bad Request", "请先选择有效的家庭服务连接方式");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}
static esp_err_t key_test_post(httpd_req_t *req)
{
    cJSON *json = read_json_body(req);
    cJSON *key = cJSON_GetObjectItemCaseSensitive(json, "key");
    cJSON *gesture = cJSON_GetObjectItemCaseSensitive(json, "gesture");
    cJSON *transport = cJSON_GetObjectItemCaseSensitive(json, "transport");
    bool valid = cJSON_IsNumber(key) && key->valuedouble == key->valueint && key->valueint >= 1 && key->valueint <= 3 &&
        cJSON_IsNumber(gesture) && gesture->valuedouble == gesture->valueint &&
        gesture->valueint >= AIR_KEY_SHORT && gesture->valueint <= AIR_KEY_DOUBLE &&
        (!transport || (cJSON_IsString(transport) &&
            (!strcmp(transport->valuestring, "ble") || !strcmp(transport->valuestring, "wifi") ||
             !strcmp(transport->valuestring, "auto"))));
    if (!valid) {
        cJSON_Delete(json);
        return ha_json_error(req, "400 Bad Request", "按键测试参数无效");
    }
    int index = key->valueint - 1;
    air_key_gesture_t kind = (air_key_gesture_t)gesture->valueint;
    if (air_lock_key() == (unsigned)index + 1 && kind == AIR_KEY_LONG) {
        cJSON_Delete(json);
        return ha_json_error(req, "409 Conflict", "该长按已用于锁定，请在设备上单独按住 3 秒");
    }
    bool use_ble = s_ble_mode;
    if (transport && !strcmp(transport->valuestring, "ble")) use_ble = true;
    if (transport && !strcmp(transport->valuestring, "wifi")) use_ble = false;
    if (use_ble != s_ble_mode || (use_ble && !air_ble_ready())) {
        cJSON_Delete(json);
        return ha_json_error(req, "503 Service Unavailable", "所选链路未就绪，事件未发送");
    }
    uint32_t feedback = air_led_begin();
    bool queued = use_ble ? air_ble_queue_key(index, kind, feedback)
                             : queue_wifi_key(index, kind, feedback);
    if (!queued) air_led_finish(feedback, AIR_LED_RESULT_FAILED);
    cJSON_Delete(json);
    if (!queued) return ha_json_error(req, "503 Service Unavailable", "执行链路未就绪，事件未入队");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, use_ble
        ? "{\"queued\":true,\"confirmed\":false,\"transport\":\"ble\"}"
        : "{\"queued\":true,\"confirmed\":false,\"transport\":\"wifi\"}");
}
static esp_err_t names_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    air_config_t next = s_config;
    const cJSON *device = cJSON_GetObjectItemCaseSensitive(json, "device_name");
    const cJSON *keys = cJSON_GetObjectItemCaseSensitive(json, "key_names");
    bool valid = cJSON_IsObject(json) && (device || keys);
    if (device) valid = valid && json_text(json, "device_name", next.device_name, AIR_NAME_CAP, true) && next.device_name[0];
    if (keys) {
        valid = valid && cJSON_IsArray(keys) && cJSON_GetArraySize(keys) == 3;
        for (int i = 0; valid && i < 3; ++i) {
            const cJSON *name = cJSON_GetArrayItem(keys, i);
            valid = cJSON_IsString(name) && strlen(name->valuestring) < AIR_NAME_CAP;
            if (valid) strcpy(next.key_names[i], name->valuestring);
        }
    }
    cJSON_Delete(json);
    if (!valid) return ha_json_error(req, "400 Bad Request", "名称过长或格式无效");
    if (air_config_save(&next) != ESP_OK) return ha_json_error(req, "500 Internal Server Error", "保存失败");
    s_config = next;
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* A finished scan gets one more question answered: what its owner calls each
 * device in HA. The answer rides along with the scan result, so the reader picks
 * a device by the name they already use instead of typing it in again. */
static void annotate_scan_names(cJSON *json, cJSON *devices)
{
    uint32_t dids[AIR_HA_LAN_MAX];
    size_t count = 0;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, devices) {
        const cJSON *did = cJSON_GetObjectItemCaseSensitive(item, "did");
        if (count < AIR_HA_LAN_MAX && cJSON_IsNumber(did) && did->valuedouble >= 1) {
            dids[count++] = (uint32_t)did->valuedouble;
        }
    }
    const char *error = air_ha_sync_lan_names(dids, count);
    if (error) cJSON_AddStringToObject(json, "names_error", error);
    cJSON_ArrayForEach(item, devices) {
        const cJSON *did = cJSON_GetObjectItemCaseSensitive(item, "did");
        char name[AIR_HA_LAN_NAME_CAP];
        if (cJSON_IsNumber(did) && air_ha_lan_name((uint32_t)did->valuedouble, name, sizeof(name))) {
            cJSON_AddStringToObject(item, "name", name);
        }
    }
}

static esp_err_t local_discovery_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = air_local_discovered();
    cJSON *devices = cJSON_GetObjectItemCaseSensitive(json, "devices");
    bool scanning = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "scanning"));
    if (!scanning && cJSON_IsArray(devices)) annotate_scan_names(json, devices);
    char *body = json ? cJSON_PrintUnformatted(json) : NULL;
    cJSON_Delete(json);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    no_cache(req); httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, body); cJSON_free(body); return err;
}

static esp_err_t local_discovery_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    if (air_local_discover() != ESP_OK) return ha_json_error(req, "409 Conflict", "请先连接家庭 Wi-Fi");
    return local_discovery_get(req);
}

typedef esp_err_t (*api_handler_t)(httpd_req_t *);
static esp_err_t power_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    cJSON *seconds = cJSON_GetObjectItemCaseSensitive(json, "wifi_idle_s");
    bool valid = cJSON_IsNumber(seconds) && seconds->valuedouble == seconds->valueint &&
        (seconds->valueint == 0 || (seconds->valueint >= 15 && seconds->valueint <= 86400));
    uint32_t value = valid ? seconds->valueint : 0;
    cJSON *ps = cJSON_GetObjectItemCaseSensitive(json, "wifi_ps");
    bool ps_present = cJSON_IsNumber(ps);
    bool ps_valid = !ps_present || (ps->valuedouble == ps->valueint &&
        ps->valueint >= AIR_WIFI_PS_OFF && ps->valueint <= AIR_WIFI_PS_MAX);
    cJSON *web_fast = cJSON_GetObjectItemCaseSensitive(json, "web_fast");
    cJSON *light_sleep = cJSON_GetObjectItemCaseSensitive(json, "light_sleep");
    cJSON *charge_enabled = cJSON_GetObjectItemCaseSensitive(json, "charge_enabled");
    cJSON *active_s = cJSON_GetObjectItemCaseSensitive(json, "power_active_s");
    bool active_s_present = cJSON_IsNumber(active_s);
    bool active_s_valid = !active_s_present || (active_s->valuedouble == active_s->valueint &&
        active_s->valueint >= (int)AIR_POWER_ACTIVE_MIN_S && active_s->valueint <= (int)AIR_POWER_ACTIVE_MAX_S);
    /* Power options are optional so older clients keep saving the idle timeout alone. */
    air_config_t next = s_config;
    if (ps_present) next.wifi_ps = (uint8_t)ps->valueint;
    if (cJSON_IsBool(web_fast)) next.web_fast = cJSON_IsTrue(web_fast);
    if (cJSON_IsBool(light_sleep)) next.light_sleep = cJSON_IsTrue(light_sleep);
    if (active_s_present) next.power_active_s = (uint32_t)active_s->valueint;
    bool charge_changed = cJSON_IsBool(charge_enabled) &&
        cJSON_IsTrue(charge_enabled) != next.charge_enabled;
    if (cJSON_IsBool(charge_enabled)) next.charge_enabled = cJSON_IsTrue(charge_enabled);
    cJSON_Delete(json);
    if (!valid) return ha_json_error(req, "400 Bad Request", "请选择保持在线，或设置 15 秒至 24 小时的闲置时长");
    if (!ps_valid) return ha_json_error(req, "400 Bad Request", "Wi-Fi 省电模式只能选择高速、平衡或最省电");
    if (!active_s_valid) return ha_json_error(req, "400 Bad Request",
        "活动期宽限只能是 5 到 600 秒");
    next.wifi_idle_s = value;
    if (air_config_save(&next) != ESP_OK) return ha_json_error(req, "500 Internal Server Error", "保存失败");
    s_config = next;
    if (charge_changed) air_battery_set_charge(next.charge_enabled);
    power_activity();
    atomic_store(&s_wifi_idle_s, value);
    atomic_store(&s_power_fault, false);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}
static esp_err_t keepalive_post(httpd_req_t *req)
{
    no_cache(req);
    httpd_resp_set_type(req, "application/json");
    uint32_t now = power_now();
    if (!now) now = 1;
    uint32_t start = atomic_load(&s_keepalive_start_ms);
    if (!start) {
        start = now;
        atomic_store(&s_keepalive_start_ms, start);
    }
    uint32_t elapsed = (uint32_t)(now - start);
    uint32_t idle_s = atomic_load(&s_wifi_idle_s);
    if (elapsed >= AIR_KEEPALIVE_MAX_MS) {
        char buf[96];
        snprintf(buf, sizeof(buf),
                 "{\"ok\":false,\"capped\":true,\"remaining_s\":0,\"idle_s\":%lu}",
                 (unsigned long)idle_s);
        return httpd_resp_sendstr(req, buf);
    }
    atomic_store(&s_last_activity_ms, now);
    power_sync(false);
    uint32_t rem_s = (AIR_KEEPALIVE_MAX_MS - elapsed + 999u) / 1000u;
    char buf[96];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"capped\":false,\"remaining_s\":%lu,\"idle_s\":%lu}",
             (unsigned long)rem_s, (unsigned long)idle_s);
    return httpd_resp_sendstr(req, buf);
}
/* Registered /api/ handlers plus headroom. The 29 the httpd config used to
   carry was set before OTA and light programming added their endpoints, and
   the overflow failed start_web on every boot and every wake - which also
   set power_fault and blocked idle sleep for as long as the device ran.
   When adding an endpoint, bump this and the count log will confirm it. */
#define AIR_WEB_URI_HANDLERS 74
static api_handler_t s_handlers[AIR_WEB_URI_HANDLERS];
static const char *s_handler_paths[AIR_WEB_URI_HANDLERS];
static unsigned s_handler_count;
static esp_err_t lock_config_post(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    cJSON *json = read_json_body(req);
    const cJSON *key = cJSON_GetObjectItemCaseSensitive(json, "lock_key");
    bool valid = cJSON_IsNumber(key) && key->valuedouble == key->valueint &&
        key->valueint >= 0 && key->valueint <= 3;
    unsigned value = valid ? (unsigned)key->valueint : 0;
    cJSON_Delete(json);
    if (!valid) return ha_json_error(req, "400 Bad Request", "请选择关闭或按键 1、2、3");
    if (air_lock_configure(value) != ESP_OK)
        return ha_json_error(req, "500 Internal Server Error", "锁定手势未保存");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t same_origin_handler(httpd_req_t *req)
{
    if (air_lock_active()) {
        httpd_resp_set_status(req, "423 Locked");
        return httpd_resp_sendstr(req, "locked");
    }
    if (!air_access_same_origin(req))
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "origin");
    if (CONFIG_LUMA_WIFI_PRODUCT && strcmp(req->uri, "/api/auth/pair") != 0 &&
        !air_product_authorized(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"请按住中间键 3 秒，连接 LumaAir 热点重新授权此浏览器\"}");
    }
    if (!air_event_accepting()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "low_battery");
    }
    api_handler_t *handler = req->user_ctx;
    if (!air_network_work_begin()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "sleeping");
    }
    /* Background telemetry must not renew the fast/awake grace window every
       1.6 s just because a settings tab was left open. User actions and the
       initial page/bootstrap requests still get the fast response path. */
    bool activity = strcmp(req->uri, "/api/status") != 0 &&
                    strcmp(req->uri, "/api/setup") != 0 &&
                    strcmp(req->uri, "/api/keepalive") != 0 &&
                    !(req->method == HTTP_GET && strcmp(req->uri, "/api/wifi/scan") == 0) &&
                    strcmp(req->uri, "/api/led/runtime") != 0 &&
                    strcmp(req->uri, "/api/battery/history") != 0 &&
                    /* Gateway background sync must not keep BLE-mode Wi-Fi
                       awake indefinitely by resetting the idle grace timer. */
                    strcmp(req->uri, "/api/ha/actions") != 0;
    if (activity) { power_activity(); power_sync(false); }
    atomic_store(&s_http_path, s_handler_paths[handler - s_handlers]);
    atomic_store(&s_http_started_ms, power_now());
    esp_err_t err = (*handler)(req);
    atomic_store(&s_http_started_ms, 0);
    atomic_store(&s_http_path, "none");
    if (activity) power_activity();
    air_network_work_end();
    return err;
}
static esp_err_t register_api(httpd_handle_t server, const httpd_uri_t *uri)
{
    httpd_uri_t secured = *uri;
    if (strncmp(uri->uri, "/api/", 5) == 0) {
        if (s_handler_count >= AIR_WEB_URI_HANDLERS) return ESP_ERR_NO_MEM;
        s_handlers[s_handler_count] = uri->handler;
        s_handler_paths[s_handler_count] = uri->uri;
        secured.user_ctx = &s_handlers[s_handler_count++];
        secured.handler = same_origin_handler;
    }
    return httpd_register_uri_handler(server, &secured);
}

static esp_err_t product_info_get(httpd_req_t *req)
{
    no_cache(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, CONFIG_LUMA_WIFI_PRODUCT
        ? "{\"edition\":\"wifi-product\",\"ble\":true,\"ble_setup\":true,\"authentication\":false}"
        : "{\"edition\":\"personal\",\"ble\":true,\"authentication\":false}");
}
static esp_err_t product_pair_post(httpd_req_t *req)
{
    if (!air_product_pairable(req))
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                                   "Hold middle key for 3 seconds, then join LumaAir setup Wi-Fi");
    char json[64];
    snprintf(json, sizeof(json), "{\"token\":\"%s\"}", air_product_owner_token());
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}
static esp_err_t product_targets_post(httpd_req_t *req)
{
    cJSON *json = read_json_body(req);
    const cJSON *search = cJSON_GetObjectItemCaseSensitive(json, "query");
    const cJSON *offset = cJSON_GetObjectItemCaseSensitive(json, "offset");
    bool valid = cJSON_IsString(search) && search->valuestring &&
                 strlen(search->valuestring) <= 48 && cJSON_IsNumber(offset) &&
                 offset->valuedouble >= 0 && offset->valuedouble <= 4096 &&
                 offset->valuedouble == offset->valueint;
    char term[49] = {0};
    unsigned page = valid ? (unsigned)offset->valueint : 0;
    if (valid) snprintf(term, sizeof(term), "%s", search->valuestring);
    cJSON_Delete(json);
    if (!valid) return ha_json_error(req, "400 Bad Request", "搜索参数无效");
    char body[3072];
    esp_err_t err = air_ha_search_targets(term, page, body, sizeof(body));
    if (err != ESP_OK) return ha_json_error(req, "502 Bad Gateway",
                                             "无法读取 HA 设备；请缩短关键词或稍后重试");
    no_cache(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}
static esp_err_t mijia_get(httpd_req_t *req)
{
    char *body = air_mijia_json_body();
    if (!body) return ha_json_error(req, "500 Internal Server Error", "读取米家状态失败");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}
static esp_err_t mijia_qr_start_post(httpd_req_t *req)
{
    char reason[128] = {0};
    esp_err_t err = air_mijia_qr_start(reason, sizeof(reason));
    if (err != ESP_OK)
        return ha_json_error(req, "409 Conflict", reason[0] ? reason : "暂时无法生成米家登录二维码");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"state\":\"starting\"}");
}
static esp_err_t mijia_qr_status_get(httpd_req_t *req)
{
    char body[1024];
    air_mijia_qr_status_json(body, sizeof(body));
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, body);
}
static esp_err_t mijia_logout_post(httpd_req_t *req)
{
    if (air_mijia_logout() != ESP_OK)
        return ha_json_error(req, "500 Internal Server Error", "退出米家账号失败");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}
static esp_err_t mijia_targets_post(httpd_req_t *req)
{
    power_activity();
    cJSON *json = read_json_body(req);
    const cJSON *search = cJSON_GetObjectItemCaseSensitive(json, "query");
    const cJSON *offset = cJSON_GetObjectItemCaseSensitive(json, "offset");
    const cJSON *refresh = cJSON_GetObjectItemCaseSensitive(json, "refresh");
    bool valid = cJSON_IsString(search) && search->valuestring &&
                 strlen(search->valuestring) <= 48 && cJSON_IsNumber(offset) &&
                 offset->valuedouble >= 0 && offset->valuedouble <= 4096 &&
                 offset->valuedouble == offset->valueint;
    char term[49] = {0};
    unsigned page = valid ? (unsigned)offset->valueint : 0;
    bool force = cJSON_IsBool(refresh) && cJSON_IsTrue(refresh);
    if (valid) snprintf(term, sizeof(term), "%s", search->valuestring);
    cJSON_Delete(json);
    if (!valid) return ha_json_error(req, "400 Bad Request", "搜索参数无效");
    char *body = NULL;
    esp_err_t err = air_mijia_search_targets(term, page, force, &body);
    if (err != ESP_OK || !body) {
        if (body) cJSON_free(body);
        if (err == ESP_ERR_NO_MEM) {
            return ha_json_error(req, "503 Service Unavailable",
                                 "当前可用内存不足（或单页数据超限），请确认已关闭蓝牙状态上报后重试");
        }
        return ha_json_error(req, "502 Bad Gateway", "无法读取米家设备或场景，请检查网络或点击刷新重试");
    }
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t send_err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return send_err;
}
static esp_err_t mijia_programs_post(httpd_req_t *req)
{
    cJSON *json = read_json_body(req);
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        return ha_json_error(req, "400 Bad Request", "按键动作参数无效");
    }
    static const char *const fields[3] = {"programs", "long_programs", "double_programs"};
    char *encoded[3][3] = {{0}};
    bool ok = true;
    for (int g = 0; g < 3 && ok; ++g) {
        cJSON *arr = cJSON_GetObjectItemCaseSensitive(json, fields[g]);
        if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) != 3) {
            ok = false;
            break;
        }
        for (int k = 0; k < 3; ++k) {
            cJSON *item = cJSON_GetArrayItem(arr, k);
            if (!cJSON_IsArray(item) || cJSON_GetArraySize(item) > 4) {
                ok = false;
                break;
            }
            encoded[g][k] = cJSON_PrintUnformatted(item);
            if (!encoded[g][k] || strlen(encoded[g][k]) >= AIR_MIJIA_PROGRAM_CAP) {
                ok = false;
                break;
            }
        }
    }
    cJSON_Delete(json);
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (ok) {
        const char *p0[3] = {encoded[0][0], encoded[0][1], encoded[0][2]};
        const char *p1[3] = {encoded[1][0], encoded[1][1], encoded[1][2]};
        const char *p2[3] = {encoded[2][0], encoded[2][1], encoded[2][2]};
        err = air_mijia_set_programs(p0, p1, p2);
    }
    for (int g = 0; g < 3; ++g)
        for (int k = 0; k < 3; ++k)
            if (encoded[g][k]) cJSON_free(encoded[g][k]);
    if (err != ESP_OK) return ha_json_error(req, "400 Bad Request", "米家按键动作无效或过多，请检查设置");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}
static esp_err_t setup_state_get(httpd_req_t *req)
{
    char ip[16], json[256];
    air_network_get_ip(ip, sizeof(ip));
    snprintf(json, sizeof(json), "{\"complete\":%s,\"wifi_state\":\"%s\",\"ip\":\"%s\"}",
        air_product_setup_complete() ? "true" : "false", air_network_join_state(), ip);
    no_cache(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}
static esp_err_t setup_finish_post(httpd_req_t *req)
{
    if (!air_network_sta_connected()) return ha_json_error(req, "409 Conflict", "请先连接家庭 Wi-Fi");
    bool service_ready = air_ha_route() == AIR_ROUTE_MQTT ? air_mqtt_connected()
        : air_ha_route() == AIR_ROUTE_MIJIA ? air_mijia_linked()
        : air_ha_linked();
    if (!service_ready)
        return ha_json_error(req, "409 Conflict", "请先完成家庭服务连接");
    if (air_product_finish_setup() != ESP_OK) return ha_json_error(req, "500 Internal Server Error", "保存失败");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t wifi_scan_get(httpd_req_t *req)
{
    air_wifi_scan_result_t result;
    air_network_scan_result(&result);
    const char *states[] = {"idle", "scanning", "scanning", "ready", "error"};
    cJSON *json = cJSON_CreateObject();
    if (!json) return ha_json_error(req, "500 Internal Server Error", "读取网络列表失败");
    cJSON_AddStringToObject(json, "state", states[result.state]);
    cJSON *networks = cJSON_AddArrayToObject(json, "networks");
    for (uint8_t i = 0; i < result.count; ++i) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", result.networks[i].ssid);
        cJSON_AddNumberToObject(item, "rssi", result.networks[i].rssi);
        cJSON_AddBoolToObject(item, "secured", result.networks[i].secured);
        cJSON_AddBoolToObject(item, "supported", result.networks[i].supported);
        cJSON_AddItemToArray(networks, item);
    }
    no_cache(req);
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!body) return ha_json_error(req, "500 Internal Server Error", "读取网络列表失败");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(req, body);
    free(body);
    return err;
}

static esp_err_t wifi_scan_post(httpd_req_t *req)
{
    if (air_network_scan_request() != ESP_OK)
        return ha_json_error(req, "409 Conflict", "网络正在切换，请稍后重新查找");
    no_cache(req);
    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"state\":\"scanning\"}");
}

/* One document for the first screen. The page used to fetch status, settings, HA
   state, LAN slots and LED settings one after another, and esp_http_server being
   a single task served those requests back to back anyway, so the round trips
   only added latency. LED timelines stay out on purpose: 8.7 kB that only the
   light panel reads. Chunked, so memory is bounded by the largest single part
   instead of by their sum. */
static esp_err_t bootstrap_get(httpd_req_t *req)
{
    if (!setup_client(req)) return setup_only(req);
    char status[2560];
    int length = status_json(status, sizeof(status));
    if (length < 0) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "status overflow");
    no_cache(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_send_chunk(req, "{\"status\":", HTTPD_RESP_USE_STRLEN);
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, status, length);
    /* Construct and release one section before allocating the next. */
    static const char *const keys[] = {",\"config\":", ",\"ha\":", ",\"local\":", ",\"led\":"};
    for (unsigned i = 0; i < 4 && err == ESP_OK; ++i) {
        err = ha_emit(req, keys[i]);
        if (err != ESP_OK) break;
        if (i == 1) { err = ha_stream_json(req); continue; }
        char *body = i == 0 ? config_json_body() :
                     i == 2 ? local_json_body() : led_json_body();
        if (!body) {
            ESP_LOGE(TAG, "bootstrap %u allocation failed: heap=%lu largest=%lu",
                     i, (unsigned long)esp_get_free_heap_size(),
                     (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
            return ESP_ERR_NO_MEM;
        }
        err = ha_emit(req, body);
        cJSON_free(body);
    }
    if (CONFIG_LUMA_WIFI_PRODUCT && err == ESP_OK) {
        err = ha_emit(req, ",\"mijia\":");
        if (err == ESP_OK) {
            char *mbody = air_mijia_json_body();
            if (!mbody) return ESP_ERR_NO_MEM;
            err = ha_emit(req, mbody);
            cJSON_free(mbody);
        }
        if (err == ESP_OK) {
            char ip[16];
            air_network_get_ip(ip, sizeof(ip));
            char sbuf[160];
            snprintf(sbuf, sizeof(sbuf),
                     ",\"setup\":{\"complete\":%s,\"wifi_state\":\"%s\",\"ip\":\"%s\"}",
                     air_product_setup_complete() ? "true" : "false",
                     air_network_join_state(), ip);
            err = ha_emit(req, sbuf);
        }
    }
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, "}", HTTPD_RESP_USE_STRLEN);
    if (err != ESP_OK) return err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* esp_http_server writes a response with several send() calls: the status line
   and Content-Length first, then each additional header field by field, then the
   body. With Nagle left on, every one of those replies after the first waits for
   the client's delayed ACK, which measured as a fixed ~60 ms stall per request -
   the response arrived as two segments about 60 ms apart regardless of size.
   Nothing else in the stack sets this, so it is set per accepted session. */
static esp_err_t session_open(httpd_handle_t server, int fd)
{
    (void)server;
    int nodelay = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)) != 0) {
        ESP_LOGW(TAG, "TCP_NODELAY unavailable on session %d: errno %d", fd, errno);
    }
    return ESP_OK;
}

/* Registration failure used to leak the already-started server: the first 29
   endpoints stayed alive while s_web stayed NULL, so wake-up re-ran start_web
   into the same failure and every other consumer of s_web reasoned about a
   server that did not officially exist. Stop the instance on the way out. */
#define WEB_REGISTER(server_, uri_, tag_) do { \
    esp_err_t reg_err_ = register_api((server_), (uri_)); \
    if (reg_err_ != ESP_OK) { \
        httpd_stop(server_); s_web = NULL; \
        ESP_LOGE(TAG, "start_web: %s: %s", tag_, esp_err_to_name(reg_err_)); \
        return reg_err_; \
    } \
} while (0)

static esp_err_t start_web(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = AIR_WEB_URI_HANDLERS;
    s_handler_count = 0;
    config.stack_size = 10240;
    // The H5 issues several requests at once; reclaim idle browser sockets for another client.
    config.lru_purge_enable = true;
    /* LWIP has 10 sockets total; leave headroom for HA actions and the
     * bounded gateway probe instead of letting HTTP occupy nearly all of
     * them while clients hold slow/half-closed keep-alive sessions. */
    config.max_open_sockets = 5;
    config.open_fn = session_open;
    httpd_handle_t server = NULL;
    esp_err_t start_err = httpd_start(&server, &config);
    if (start_err != ESP_OK) {
        ESP_LOGE(TAG, "start_web: HTTP server start: %s", esp_err_to_name(start_err));
        return start_err;
    }
    s_web = server;
    const httpd_uri_t product = {.uri = "/api/product", .method = HTTP_GET, .handler = product_info_get};
    /* Configuration APIs retain the common Host/Origin checks. */
    esp_err_t product_err = httpd_register_uri_handler(server, &product);
    if (product_err != ESP_OK) { httpd_stop(server); s_web = NULL; return product_err; }
    if (CONFIG_LUMA_WIFI_PRODUCT) {
        const httpd_uri_t pair = {.uri = "/api/auth/pair", .method = HTTP_POST, .handler = product_pair_post};
        WEB_REGISTER(server, &pair, "owner pairing");
        const httpd_uri_t targets = {.uri = "/api/ha/targets", .method = HTTP_POST, .handler = product_targets_post};
        WEB_REGISTER(server, &targets, "HA target search");
        const httpd_uri_t setup = {.uri = "/api/setup", .method = HTTP_GET, .handler = setup_state_get};
        const httpd_uri_t finish = {.uri = "/api/setup/finish", .method = HTTP_POST, .handler = setup_finish_post};
        WEB_REGISTER(server, &setup, "setup state");
        WEB_REGISTER(server, &finish, "setup finish");
        const httpd_uri_t scan_get = {.uri = "/api/wifi/scan", .method = HTTP_GET, .handler = wifi_scan_get};
        const httpd_uri_t scan_post = {.uri = "/api/wifi/scan", .method = HTTP_POST, .handler = wifi_scan_post};
        WEB_REGISTER(server, &scan_get, "Wi-Fi scan result");
        WEB_REGISTER(server, &scan_post, "Wi-Fi scan request");
        const httpd_uri_t mj_get = {.uri = "/api/mijia", .method = HTTP_GET, .handler = mijia_get};
        const httpd_uri_t mj_qr_start = {.uri = "/api/mijia/qr/start", .method = HTTP_POST, .handler = mijia_qr_start_post};
        const httpd_uri_t mj_qr_status = {.uri = "/api/mijia/qr/status", .method = HTTP_GET, .handler = mijia_qr_status_get};
        const httpd_uri_t mj_logout = {.uri = "/api/mijia/logout", .method = HTTP_POST, .handler = mijia_logout_post};
        const httpd_uri_t mj_targets = {.uri = "/api/mijia/targets", .method = HTTP_POST, .handler = mijia_targets_post};
        const httpd_uri_t mj_programs = {.uri = "/api/mijia/programs", .method = HTTP_POST, .handler = mijia_programs_post};
        WEB_REGISTER(server, &mj_get, "Mijia status");
        WEB_REGISTER(server, &mj_qr_start, "Mijia QR start");
        WEB_REGISTER(server, &mj_qr_status, "Mijia QR status");
        WEB_REGISTER(server, &mj_logout, "Mijia logout");
        WEB_REGISTER(server, &mj_targets, "Mijia target search");
        WEB_REGISTER(server, &mj_programs, "Mijia key programs");
    }
    const httpd_uri_t power = {.uri = "/api/config/power", .method = HTTP_POST, .handler = power_post};
    const httpd_uri_t keepalive = {.uri = "/api/keepalive", .method = HTTP_POST, .handler = keepalive_post};
    const httpd_uri_t lock = {.uri = "/api/config/lock", .method = HTTP_POST, .handler = lock_config_post};
    if (!CONFIG_LUMA_WIFI_PRODUCT) WEB_REGISTER(server, &lock, "lock settings");
    WEB_REGISTER(server, &power, "power settings");
    WEB_REGISTER(server, &keepalive, "bounded keepalive");
    const httpd_uri_t names = {.uri = "/api/config/names", .method = HTTP_POST, .handler = names_post};
    const httpd_uri_t discovery_get = {.uri = "/api/local/devices", .method = HTTP_GET, .handler = local_discovery_get};
    const httpd_uri_t discovery_post = {.uri = "/api/local/devices", .method = HTTP_POST, .handler = local_discovery_post};
    WEB_REGISTER(server, &names, "names");
    WEB_REGISTER(server, &discovery_get, "LAN discovery status");
    WEB_REGISTER(server, &discovery_post, "LAN discovery");
    const httpd_uri_t route = {.uri = "/api/ha/route", .method = HTTP_POST, .handler = route_post};
    const httpd_uri_t trial = {.uri = "/api/key/test", .method = HTTP_POST, .handler = key_test_post};
    WEB_REGISTER(server, &route, "execution route");
    if (!CONFIG_LUMA_WIFI_PRODUCT) WEB_REGISTER(server, &trial, "key trial");
    const httpd_uri_t radio = {.uri = "/api/config/radio", .method = HTTP_POST, .handler = radio_config_post};
    WEB_REGISTER(server, &radio, "register radio");
    const httpd_uri_t role = {.uri = "/api/config/role", .method = HTTP_POST, .handler = role_config_post};
    WEB_REGISTER(server, &role, "register role");
    const httpd_uri_t local_get_uri = {.uri = "/api/local", .method = HTTP_GET, .handler = local_get};
    const httpd_uri_t local_post_uri = {.uri = "/api/local", .method = HTTP_POST, .handler = local_post};
    const httpd_uri_t offline_get_uri = {.uri = "/api/offline", .method = HTTP_GET, .handler = offline_get};
    const httpd_uri_t offline_post_uri = {.uri = "/api/offline", .method = HTTP_POST, .handler = offline_post};
    WEB_REGISTER(server, &offline_get_uri, "register offline status");
    WEB_REGISTER(server, &offline_post_uri, "register offline manifest");
    WEB_REGISTER(server, &local_get_uri, "register LAN status");
    WEB_REGISTER(server, &local_post_uri, "register LAN settings");
    const httpd_uri_t boot = {.uri = "/api/bootstrap", .method = HTTP_GET, .handler = bootstrap_get};
    const httpd_uri_t page = {.uri = "/", .method = HTTP_GET, .handler = page_get};
    const httpd_uri_t status = {.uri = "/api/status", .method = HTTP_GET, .handler = status_get};
    const httpd_uri_t battery_trend = {.uri = "/api/battery/history", .method = HTTP_GET, .handler = battery_history_get};
    const httpd_uri_t diagnostics = {.uri = "/api/diagnostics.csv", .method = HTTP_GET, .handler = diagnostics_get};
    const httpd_uri_t events_csv = {.uri = "/api/events.csv", .method = HTTP_GET, .handler = events_csv_get};
    const httpd_uri_t events_json = {.uri = "/api/events.json", .method = HTTP_GET, .handler = events_json_get};
    const httpd_uri_t led_runtime = {.uri = "/api/led/runtime", .method = HTTP_GET, .handler = led_runtime_get};
    const httpd_uri_t led = {.uri = "/api/led", .method = HTTP_POST, .handler = led_post};
    const httpd_uri_t settings = {.uri = "/api/config", .method = HTTP_GET, .handler = config_get};
    const httpd_uri_t wifi = {.uri = "/api/config/wifi", .method = HTTP_POST, .handler = wifi_config_post};
    const httpd_uri_t mqtt = {.uri = "/api/config/mqtt", .method = HTTP_POST, .handler = mqtt_config_post};
    const httpd_uri_t home = {.uri = "/api/ha", .method = HTTP_GET, .handler = ha_get};
    const httpd_uri_t action_map = {.uri = "/api/ha/actions", .method = HTTP_GET, .handler = ha_actions_get};
    const httpd_uri_t ha_link = {.uri = "/api/ha/link", .method = HTTP_POST, .handler = ha_link_post};
    const httpd_uri_t ha_scenes = {.uri = "/api/ha/scenes", .method = HTTP_POST, .handler = ha_scenes_post};
    const httpd_uri_t ha_refresh = {.uri = "/api/ha/refresh", .method = HTTP_POST, .handler = ha_refresh_post};
    const httpd_uri_t ha_programs = {.uri = "/api/ha/programs", .method = HTTP_POST, .handler = ha_programs_post};
    const httpd_uri_t led_patterns = {.uri = "/api/led/patterns", .method = HTTP_GET, .handler = led_patterns_get};
    WEB_REGISTER(server, &led_patterns, "register LED timelines");
    const httpd_uri_t led_custom_read = {.uri = "/api/led/custom", .method = HTTP_GET, .handler = led_custom_get};
    const httpd_uri_t led_custom_write = {.uri = "/api/led/custom", .method = HTTP_POST, .handler = led_custom_post};
    const httpd_uri_t led_play = {.uri = "/api/led/play", .method = HTTP_POST, .handler = led_play_post};
    const httpd_uri_t ota_status = {.uri = "/api/ota", .method = HTTP_GET, .handler = ota_get};
    const httpd_uri_t ota_upload = {.uri = "/api/ota", .method = HTTP_POST, .handler = ota_post};
    const httpd_uri_t ota_check = {.uri = "/api/ota/check", .method = HTTP_GET, .handler = ota_online_check_get};
    const httpd_uri_t ota_online = {.uri = "/api/ota/online", .method = HTTP_POST, .handler = ota_online_start_post};
    WEB_REGISTER(server, &led_custom_read, "register light programming read");
    WEB_REGISTER(server, &led_custom_write, "register light programming write");
    WEB_REGISTER(server, &led_play, "register keyword playback");
    WEB_REGISTER(server, &ota_status, "register OTA status");
    WEB_REGISTER(server, &ota_upload, "register OTA upload");
    WEB_REGISTER(server, &ota_check, "register online OTA check");
    WEB_REGISTER(server, &ota_online, "register online OTA start");
    const httpd_uri_t led_settings = {.uri = "/api/led/config", .method = HTTP_GET, .handler = led_config_get};
    const httpd_uri_t led_save = {.uri = "/api/led/config", .method = HTTP_POST, .handler = led_config_post};
    const httpd_uri_t led_preview = {.uri = "/api/led/preview", .method = HTTP_POST, .handler = led_preview_post};
    const httpd_uri_t led_cancel = {.uri = "/api/led/cancel", .method = HTTP_POST, .handler = led_cancel_post};
    WEB_REGISTER(server, &boot, "register bootstrap");
    WEB_REGISTER(server, &page, "register page");
    WEB_REGISTER(server, &status, "register status");
    WEB_REGISTER(server, &led_runtime, "register LED runtime");
    WEB_REGISTER(server, &battery_trend, "register battery trend");
    WEB_REGISTER(server, &diagnostics, "register 48-hour diagnostic CSV");
    WEB_REGISTER(server, &events_csv, "register black-box event CSV");
    WEB_REGISTER(server, &events_json, "register black-box event JSON");
    WEB_REGISTER(server, &led, "register LED control");
    WEB_REGISTER(server, &settings, "register settings");
    WEB_REGISTER(server, &wifi, "register Wi-Fi settings");
    WEB_REGISTER(server, &mqtt, "register broker settings");
    WEB_REGISTER(server, &home, "register HA status");
    WEB_REGISTER(server, &action_map, "register authoritative action map");
    WEB_REGISTER(server, &ha_link, "register HA link");
    WEB_REGISTER(server, &ha_scenes, "register HA scenes");
    WEB_REGISTER(server, &ha_refresh, "register HA refresh");
    WEB_REGISTER(server, &ha_programs, "register HA programs");
    WEB_REGISTER(server, &led_settings, "register LED settings");
    WEB_REGISTER(server, &led_save, "register LED save");
    WEB_REGISTER(server, &led_preview, "register LED preview");
    WEB_REGISTER(server, &led_cancel, "register LED cancel");
    ESP_LOGI(TAG, "web: %u URI handlers registered (limit %u)",
             (unsigned)s_handler_count, (unsigned)AIR_WEB_URI_HANDLERS);
    return ESP_OK;
}

static bool ota_pending_verification(void)
{
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

static void battery_wait_for_power(void)
{
    /* A pending OTA would be rolled back by a deep-sleep reboot. Hold the
       battery in light sleep until there is external power to finish boot. */
    ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup(3000000ULL));
    while (!air_battery_external_power()) {
        esp_light_sleep_start();
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
}

static void battery_reserve_sleep(void)
{
    /* Charger status is on GPIO6/7, outside the C3's deep-sleep wake pins.
       Keep CE at its saved level and check for input power on timer wake. */
    air_batt_status_t batt = {0};
    air_battery_get(&batt);
    air_evtlog_record(AIR_EVT_CAT_SLEEP, AIR_EVT_SLEEP_RESERVE, AIR_EVT_LVL_WARN,
                      0, 0, (int16_t)batt.mv_smooth, (int16_t)batt.percent, 0, 0, 0, 0, "reserve_sleep");
    s_battery_reserve = true;
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    air_battery_hold_charge_for_deep_sleep();
    esp_deep_sleep(AIR_BATT_POWER_CHECK_US);
}

static void reenter_idle_deep_sleep(void)
{
    /* Re-configure button GPIOs as pulled-up inputs before re-entering low-level
       deep-sleep wakeup (timer wakes bypass init_board_gpio()). If a button is
       already being pressed at this exact moment, abort sleep and handle it. */
    init_board_gpio();
    esp_rom_delay_us(500);
    for (int i = 0; i < 3; ++i) {
        if (gpio_get_level(s_key_gpio[i]) == 0) {
            s_deep_wake_key = i;
            return;
        }
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    air_battery_hold_charge_for_deep_sleep();
    const uint64_t key_mask = (1ULL << AIR_GPIO_KEY1) |
                              (1ULL << AIR_GPIO_KEY2) |
                              (1ULL << AIR_GPIO_KEY3);
    if (esp_deep_sleep_enable_gpio_wakeup(key_mask, ESP_GPIO_WAKEUP_GPIO_LOW) == ESP_OK) {
        esp_sleep_enable_timer_wakeup(AIR_IDLE_DEEP_SLEEP_USB_CHECK_US);
        esp_deep_sleep_start();
    }
    s_deep_rtc.active = false;
}

static void idle_deep_sleep(void)
{
    /* Ultra-low-power standby (~20 uA) when BLE discovery is off and Wi-Fi has
       been suspended on battery. All 3 physical keys sit on ESP32-C3 RTC GPIOs
       (0/1/3) so any key press wakes immediately; a 60 s timer checks USB power
       and samples battery once per hour into RTC memory for batched Flash flush. */
    uint32_t now_min = 0;
    bool uncertain = true;
    air_battery_clock(&now_min, &uncertain);
    air_batt_history_t hist = {0};
    air_battery_history(&hist);
    air_batt_status_t batt = {0};
    air_battery_get(&batt);
    memset(&s_deep_rtc, 0, sizeof(s_deep_rtc));
    s_deep_rtc.magic = AIR_DEEP_LOG_RTC_MAGIC;
    s_deep_rtc.active = true;
    s_deep_rtc.charge_enabled = s_config.charge_enabled;
    s_deep_rtc.time_uncertain = uncertain;
    s_deep_rtc.base_minute = now_min;
    s_deep_rtc.full_mv = (int16_t)hist.full_mv;
    s_deep_rtc.last_soc = (batt.percent >= 0 && batt.percent <= 100) ? (int8_t)batt.percent : -1;
    s_deep_rtc.last_mv = (int16_t)batt.mv_smooth;
    s_deep_rtc.last_state = batt.state;
    ESP_LOGI(TAG, "idle deep sleep: 3-key GPIO wake + 60s USB check + hourly log");
    air_evtlog_record(AIR_EVT_CAT_SLEEP, AIR_EVT_SLEEP_DEEP, AIR_EVT_LVL_INFO,
                      0, 0, (int16_t)batt.mv_smooth, (int16_t)batt.percent, 0, 0, 0, 0, "idle_deep");
    reenter_idle_deep_sleep();
}

static void battery_stop_radios(void *unused)
{
    (void)unused;
    if (!air_network_suspended()) esp_wifi_stop();
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED && nimble_port_stop() == 0)
        nimble_port_deinit();
    vTaskDelete(NULL);
}

void app_main(void)
{
    s_main_task = xTaskGetCurrentTaskHandle();
    bool idle_deep_wake = (esp_reset_reason() == ESP_RST_DEEPSLEEP) &&
                          (s_deep_rtc.magic == AIR_DEEP_LOG_RTC_MAGIC) && s_deep_rtc.active;
    if (idle_deep_wake) {
        esp_sleep_wakeup_cause_t wake_cause = esp_sleep_get_wakeup_cause();
        if (wake_cause == ESP_SLEEP_WAKEUP_TIMER) {
            ++s_deep_rtc.total_sleep_min;
            ++s_deep_rtc.since_sample_min;
            ++s_deep_rtc.pending_discharge_min;
            if (!air_battery_fast_external_power(!s_deep_rtc.charge_enabled)) {
                if (s_deep_rtc.since_sample_min >= AIR_DEEP_LOG_INTERVAL_MIN) {
                    int mv = -1;
                    bool got_mv = air_battery_quick_sample_mv(&mv);
                    int soc = got_mv ? air_batt_ocv_percent_calibrated(mv, s_deep_rtc.full_mv) : 255;
                    int vsoc = got_mv ? air_batt_ocv_percent(mv) : 255;
                    if (got_mv && soc >= 0 && soc <= 100) {
                        s_deep_rtc.last_soc = (int8_t)soc;
                        s_deep_rtc.last_mv = (int16_t)mv;
                        s_deep_rtc.last_state = AIR_BATT_STATE_DISCHARGING;
                    }
                    uint32_t interval_s = s_deep_rtc.since_sample_min * 60u;
                    if (s_deep_rtc.count < AIR_DEEP_LOG_BATCH_MAX) {
                        s_deep_rtc.samples[s_deep_rtc.count++] = (air_diag_point_t){
                            .minute = s_deep_rtc.base_minute + s_deep_rtc.total_sleep_min,
                            .battery_mv = got_mv ? (int16_t)mv : -1,
                            .soc = (uint8_t)soc,
                            .voltage_soc = (uint8_t)vsoc,
                            .charge_state = AIR_BATT_STATE_DISCHARGING,
                            .flags = AIR_DIAG_DEEP_SLEEP | (s_deep_rtc.time_uncertain ? AIR_DIAG_TIME_UNCERTAIN : 0),
                            .auto_sleep_s = interval_s > UINT16_MAX ? UINT16_MAX : (uint16_t)interval_s,
                            .eligible_s = interval_s > UINT16_MAX ? UINT16_MAX : (uint16_t)interval_s,
                        };
                    }
                    s_deep_rtc.since_sample_min = 0;
                    bool critical = got_mv && air_batt_boot_protect(false, false, mv);
                    bool low_batt = got_mv && mv <= AIR_BATT_LOW_MV;
                    if (s_deep_rtc.count >= AIR_DEEP_LOG_BATCH_MAX || low_batt || critical) {
                        if (nvs_flash_init() == ESP_OK) {
                            air_diag_init();
                            for (unsigned i = 0; i < s_deep_rtc.count; ++i) {
                                (void)air_diag_append_point(&s_deep_rtc.samples[i]);
                            }
                            air_battery_start(s_deep_rtc.charge_enabled);
                            air_battery_record_deep_sleep(s_deep_rtc.pending_discharge_min,
                                                          got_mv ? mv : -1,
                                                          got_mv ? soc : -1);
                            s_deep_rtc.count = 0;
                            s_deep_rtc.pending_discharge_min = 0;
                        }
                        if (critical) {
                            s_deep_rtc.active = false;
                            battery_reserve_sleep();
                        }
                    }
                }
                reenter_idle_deep_sleep();
            }
        } else if (wake_cause == ESP_SLEEP_WAKEUP_GPIO) {
            uint64_t wake_pins = esp_sleep_get_gpio_wakeup_status();
            for (int i = 0; i < 3; ++i) {
                if (wake_pins & (1ULL << s_key_gpio[i])) {
                    s_deep_wake_key = i;
                    break;
                }
            }
        }
    }
    ESP_LOGI(TAG, "Luma Air setup firmware");
    if (idle_deep_wake) {
        ESP_LOGI(TAG, "idle deep wake: cause=%d key=%d sleep_min=%lu samples=%u",
                 (int)esp_sleep_get_wakeup_cause(), s_deep_wake_key,
                 (unsigned long)s_deep_rtc.total_sleep_min, (unsigned)s_deep_rtc.count);
    }
    esp_pm_config_t initial_pm = {.max_freq_mhz = 160, .min_freq_mhz = 40, .light_sleep_enable = false};
    ESP_ERROR_CHECK(esp_pm_configure(&initial_pm));
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
    esp_pm_sleep_cbs_register_config_t sleep_callbacks = {.exit_cb = auto_sleep_exit};
    esp_err_t cb_err = esp_pm_light_sleep_register_cbs(&sleep_callbacks);
    if (cb_err != ESP_OK) ESP_LOGW(TAG, "Light Sleep residency instrumentation disabled: %s",
                                  esp_err_to_name(cb_err));
#else
    ESP_LOGW(TAG, "Light Sleep callbacks unavailable: check sdkconfig");
#endif
    init_board_gpio();

    esp_err_t err = nvs_flash_init();
    /* Recover a power-interrupted factory reset before loading diagnostics:
     * otherwise the old diagnostics RAM snapshot could be saved again. */
    if (err == ESP_OK) err = air_product_resume_factory_reset();
    /* Charging stays on unless the saved policy says otherwise, including when
       NVS or the radio never come up. */
    bool charge_enabled = true;
    /* The radio is not running yet. Enable the internal entropy source before
       ADC initialization; disable it before either ADC or RF starts. */
    bootloader_random_enable();
    air_event_init();
    if (err == ESP_OK) err = air_product_init();
    bootloader_random_disable();
    if (err == ESP_OK) {
        err = air_config_load(&s_config);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "saved configuration unreadable: %s", esp_err_to_name(err));
            memset(&s_config, 0, sizeof(s_config));
            s_config.mqtt_port = 1883;
        } else {
            charge_enabled = s_config.charge_enabled;
        }
    }
#if CONFIG_LUMA_WIFI_PRODUCT
    if (s_config.gateway_mode) {
        air_gateway_run(&s_config);
        return;
    }
#endif
    air_battery_start(charge_enabled);
    if (idle_deep_wake && s_deep_rtc.last_soc >= 0 && s_deep_rtc.last_mv > 0) {
        air_battery_seed_rtc_soc(s_deep_rtc.last_soc, s_deep_rtc.last_mv, s_deep_rtc.last_state);
    }
    bool reserve_wake = s_battery_reserve && esp_reset_reason() == ESP_RST_DEEPSLEEP;
    /* The ADC divider and charger pins need time to settle. With CE off, a
       reserve wake gives USB data hosts extra time to start sending SOF. */
    vTaskDelay(pdMS_TO_TICKS(idle_deep_wake ? 30 : (reserve_wake && !charge_enabled ? 1000 : 250)));
    if (air_batt_boot_protect(reserve_wake, air_battery_external_power(), -1)) battery_reserve_sleep();
    s_battery_reserve = false;
    bool critical_boot = air_battery_boot_critical();
    esp_err_t led_err = air_led_start(critical_boot ? AIR_BATT_LEVEL_CRITICAL : AIR_BATT_LEVEL_NORMAL);
    if (led_err != ESP_OK) ESP_LOGW(TAG, "LED animation unavailable: %s", esp_err_to_name(led_err));
    if (critical_boot) {
        ESP_LOGW(TAG, "battery reserve: critical on boot");
        vTaskDelay(pdMS_TO_TICKS(AIR_BATT_CRITICAL_NOTICE_MS));
        if (!air_battery_external_power()) {
            if (ota_pending_verification()) battery_wait_for_power();
            else battery_reserve_sleep();
        }
        air_led_set_battery(-1, AIR_BATT_LEVEL_NORMAL);
    }
    if (err == ESP_OK) {
        air_diag_init();
        air_evtlog_init();
        uint32_t deep_sleep_min_logged = 0;
        if (s_deep_rtc.magic == AIR_DEEP_LOG_RTC_MAGIC &&
            (s_deep_rtc.active || s_deep_rtc.count > 0 || s_deep_rtc.pending_discharge_min > 0)) {
            deep_sleep_min_logged = s_deep_rtc.total_sleep_min;
            for (unsigned i = 0; i < s_deep_rtc.count; ++i) {
                (void)air_diag_append_point(&s_deep_rtc.samples[i]);
            }
            if (s_deep_rtc.pending_discharge_min > 0) {
                air_battery_record_deep_sleep(s_deep_rtc.pending_discharge_min, -1, -1);
            }
            s_deep_rtc.active = false;
            s_deep_rtc.count = 0;
            s_deep_rtc.pending_discharge_min = 0;
        }
        usb_serial_jtag_driver_config_t usb = {.tx_buffer_size = 512, .rx_buffer_size = 512};
        esp_err_t usb_err = usb_serial_jtag_driver_install(&usb);
        if (usb_err == ESP_OK) {
            usb_serial_jtag_vfs_use_driver();
        } else {
            ESP_LOGW(TAG, "USB setup input unavailable: %s", esp_err_to_name(usb_err));
        }
        ESP_ERROR_CHECK(air_lock_load());
        esp_err_t ha_err = air_ha_load();
        if (ha_err != ESP_OK) ESP_LOGW(TAG, "saved HA link unavailable: %s", esp_err_to_name(ha_err));
        if (CONFIG_LUMA_WIFI_PRODUCT) {
            esp_err_t mj_err = air_mijia_load();
            if (mj_err != ESP_OK) ESP_LOGW(TAG, "saved Mijia link unavailable: %s", esp_err_to_name(mj_err));
        }
        {
            air_batt_status_t boot_batt = {0};
            air_battery_get(&boot_batt);
            int rst = (int)esp_reset_reason();
            int wcause = (int)esp_sleep_get_wakeup_cause();
            char boot_det[24];
            snprintf(boot_det, sizeof(boot_det), "k%d slp%lum r%d",
                     s_deep_wake_key >= 0 ? s_deep_wake_key + 1 : 0,
                     (unsigned long)deep_sleep_min_logged,
                     (int)air_ha_route());
            air_evtlog_record(AIR_EVT_CAT_BOOT, AIR_EVT_BOOT_START,
                              (rst == ESP_RST_PANIC || rst == ESP_RST_INT_WDT ||
                               rst == ESP_RST_TASK_WDT || rst == ESP_RST_WDT ||
                               rst == ESP_RST_BROWNOUT) ? AIR_EVT_LVL_ERR : AIR_EVT_LVL_INFO,
                              0, idle_deep_wake ? AIR_EVT_FLAG_DEEP_WAKE : 0,
                              (int16_t)rst, (int16_t)wcause, 0, 0,
                              (uint16_t)(boot_batt.mv_smooth > 0 ? boot_batt.mv_smooth : 0),
                              (uint16_t)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024u),
                              boot_det);
            if (air_evtlog_has_coredump()) {
                air_evtlog_record(AIR_EVT_CAT_BOOT, AIR_EVT_BOOT_COREDUMP, AIR_EVT_LVL_ERR,
                                  0, 0, (int16_t)rst, 0, 0, 0, 0, 0, "coredump_in_flash");
            }
        }
        air_ble_control_handler(ble_control_command);
        s_ble_mode = s_config.ble_only;
        air_led_set_radio_mode(s_ble_mode);
        atomic_store(&s_wifi_idle_s, s_config.wifi_idle_s);
        power_activity();
        /* Start BTHome + gateway telemetry BLE when in BLE-only mode, OR when
           the user explicitly opted into Wi-Fi + BLE telemetry coexistence. */
        if (!CONFIG_LUMA_WIFI_PRODUCT || s_ble_mode || s_config.ble_telemetry) {
            esp_err_t ble_err = air_ble_start();
            if (ble_err != ESP_OK) ESP_LOGE(TAG, "BLE unavailable: %s", esp_err_to_name(ble_err));
        }
        if (!s_ble_mode) {
            esp_err_t local_err = air_local_start();
            if (local_err != ESP_OK) ESP_LOGE(TAG, "LAN unavailable: %s", esp_err_to_name(local_err));
            esp_err_t offline_err = air_offline_keys_start();
            if (offline_err != ESP_OK) ESP_LOGW(TAG, "Automatic LAN unavailable: %s", esp_err_to_name(offline_err));
            ha_err = air_ha_start();
            if (ha_err != ESP_OK) ESP_LOGW(TAG, "HA event task unavailable: %s", esp_err_to_name(ha_err));
            if (CONFIG_LUMA_WIFI_PRODUCT) {
                esp_err_t mj_err = air_mijia_start();
                if (mj_err != ESP_OK) ESP_LOGW(TAG, "Mijia worker unavailable: %s", esp_err_to_name(mj_err));
            }
        }
        if (usb_err == ESP_OK) {
            xTaskCreate(usb_setup_task, "usb_setup", 4096, NULL, 4, NULL);
        }
#if CONFIG_LUMA_WIFI_PRODUCT
        /* Existing personal-edition boards upgraded in-place already have
           Wi-Fi + HA/MQTT/Mijia credentials in NVS; mark setup complete so
           they enter the dashboard directly without starting BLE commissioning. */
        if (!air_product_setup_complete() && air_config_has_wifi(&s_config) &&
            (air_ha_linked() || air_mijia_linked() || air_config_has_mqtt(&s_config))) {
            (void)air_product_finish_setup();
        }
        /* Wi-Fi product commissioning uses the LumaAir-* SoftAP web flow.
           Do NOT auto-start Web-BLE NimBLE at boot: it permanently fragments
           ~48 KiB of SRAM (dropping largest block to ~11 KiB) and causes
           immediate mbedTLS OOM when linking Mijia right after Wi-Fi setup.
           Physical 1+3 hold 2s / serial PAIR_BLE remain available on demand. */
#endif
        err = air_network_start(&s_config);
        if (err == ESP_OK) air_led_set_sleeping(air_network_suspended());
    }
    if (err == ESP_OK && !air_network_suspended() && !air_lock_active()) {
        err = start_web();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Setup service unavailable: %s; retrying", esp_err_to_name(err));
            web_retry_arm();
        }
    }
    if (err == ESP_OK) {
        if (air_network_suspended())
            ESP_LOGI(TAG, "BLE standby: Wi-Fi OFF at boot; BLE wake or key-2 hold opens management");
        else
            ESP_LOGI(TAG, "Setup AP %s at http://192.168.4.1/", air_network_ap_ssid());
    } else {
        ESP_LOGE(TAG, "Setup service unavailable: %s", esp_err_to_name(err));
    }
    s_wake_keys = xQueueCreate(1, sizeof(wake_key_t));
    /* Wi-Fi key dispatch nests an action snapshot and JSON parsing on both
       the scan and wake paths; 3 KiB overflowed during real scene presses.
       Product builds skip offline/local LAN dispatch, so 4 KiB leaves >3 KiB free. */
#if CONFIG_LUMA_WIFI_PRODUCT
    const uint32_t key_task_stack = 5120;
#else
    const uint32_t key_task_stack = 6144;
#endif
    if (s_wake_keys && xTaskCreate(wake_key_worker, "wake_keys", key_task_stack, NULL, 3, &s_wake_key_task) != pdPASS) {
        vQueueDelete(s_wake_keys); s_wake_keys = NULL;
    }
    if (s_deep_wake_key >= 0 && s_deep_wake_key < 3 && !air_lock_active()) {
        int wk = s_deep_wake_key;
        s_deep_wake_key = -1;
        if (gpio_get_level(s_key_gpio[wk]) == 0) {
            /* Key is still held across Deep Sleep boot: hand to key_scan_task so
               holding Key 1/2/3 runs the real hold gesture instead of firing a false short press. */
            s_deep_wake_held_key = wk;
        } else {
            uint32_t fb = air_led_begin();
            if (!s_ble_mode) request_network_wake();
            s_deep_wake_dispatching = true;
            send_key_event(wk, AIR_KEY_SHORT, fb);
            s_deep_wake_dispatching = false;
        }
    }
    if (xTaskCreate(key_scan_task, "key_scan", key_task_stack, NULL, 5, &s_key_task) != pdPASS)
        ESP_LOGE(TAG, "Scene key scanner unavailable: out of memory");
    bool was_external_power = false;
    uint32_t standby_since_ms = 0;
    for (;;) {
        air_battery_poll(air_network_suspended());
        air_batt_status_t batt;
        air_battery_get(&batt);
        if (batt.level == AIR_BATT_LEVEL_CRITICAL && !air_battery_external_power() && air_event_accepting()) {
            air_event_quiesce();
            ESP_LOGW(TAG, "battery reserve: %d mV, %d%%; scene actions stopped", batt.mv, batt.percent);
        }
        if (!air_event_accepting()) {
            air_led_set_battery(batt.percent, AIR_BATT_LEVEL_CRITICAL);
            if (atomic_load(&s_ota_busy) || air_ota_online_busy()) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            /* Give the radio drivers the time of the warning, then sleep
               even if a driver cannot complete its stop call. */
            xTaskCreate(battery_stop_radios, "battery_stop", 3072, NULL, 2, NULL);
            vTaskDelay(pdMS_TO_TICKS(AIR_BATT_CRITICAL_NOTICE_MS));
            if (ota_pending_verification()) {
                battery_wait_for_power();
                esp_restart();
            }
            battery_reserve_sleep();
        }
        air_led_set_battery(batt.percent, batt.level);
        air_led_set_charge_state(batt.state == AIR_BATT_STATE_CHARGING ? AIR_LED_CHARGE_ACTIVE
            : batt.state == AIR_BATT_STATE_FULL ? AIR_LED_CHARGE_FULL
            : batt.state == AIR_BATT_STATE_DISCHARGING ? AIR_LED_CHARGE_IDLE
            : AIR_LED_CHARGE_UNKNOWN);
        /* A key press asks for the station in full mode; the BLE control plane
           asks for it in either mode, which is how a low-power device gets its
           management surface. */
        if (atomic_exchange(&s_wake_network, false) && !air_lock_active()) {
            bool was_sleeping = air_network_suspended();
            if (was_sleeping) atomic_store(&s_network_recovering, true);
            esp_err_t wake_err = air_network_wake();
            atomic_store(&s_power_fault, wake_err != ESP_OK);
            if (wake_err == ESP_OK) {
                /* Lock Wi-Fi into full-speed active window immediately on explicit wake
                   so the first /api/bootstrap request never stalls in modem sleep. */
                power_activity();
                power_sync(false);
                /* The radio is the thing a wake failure must report; a web
                   server that refuses to start is recoverable inside the
                   retry window and must not pin the device awake. */
                if (!s_web && start_web() != ESP_OK) web_retry_arm();
                if (was_sleeping) {
                    air_led_set_sleeping(false);
                    ESP_LOGI(TAG, "Wi-Fi waking");
                }
                /* A low-power device keeps the station only for the session
                   that asked for it. */
                if (s_ble_mode)
                    s_setup_deadline = esp_timer_get_time() + (int64_t)AIR_MANAGEMENT_IDLE_S * 1000000;
            } else ESP_LOGE(TAG, "Wi-Fi wake failed: %s", esp_err_to_name(wake_err));
        }
        if (air_lock_active() && !atomic_load(&s_reopen_setup)) {
            atomic_store(&s_web_retry_until, 0);
            atomic_store(&s_radio_request, 0);
            if (!air_network_suspended()) {
                esp_err_t stop_err = air_network_suspend();
                if (stop_err == ESP_OK) {
                    air_ha_network_pause();
                    air_mqtt_pause();
                    if (s_web) { httpd_stop(s_web); s_web = NULL; }
                    s_setup_deadline = 0;
                    air_led_set_sleeping(true);
                    ESP_LOGI(TAG, "locked: Wi-Fi and MQTT suspended; BLE status remains");
                } else if (stop_err != ESP_ERR_INVALID_STATE) {
                    ESP_LOGE(TAG, "lock Wi-Fi suspend failed: %s", esp_err_to_name(stop_err));
                }
            }
        } else if (!air_network_suspended()) web_retry_poll();
#if CONFIG_LUMA_WIFI_PRODUCT
        unsigned chord_events = atomic_exchange(&s_product_chord_events, 0);
        if (chord_events & (1u << AIR_PRODUCT_CHORD_FACTORY_RESET)) {
            /* Reset only after the outer-key release was debounced. Never
             * erase all NVS or the OTA partition, even on write failure. */
            air_led_hold(false);
            air_led_cancel_preview();
            esp_err_t reset_err = air_product_factory_reset();
            if (reset_err == ESP_OK) {
                ESP_LOGW(TAG, "physical 1+3 reset: user namespaces cleared; rebooting");
                air_led_setup_result(true);
                vTaskDelay(pdMS_TO_TICKS(650));
                esp_restart();
            }
            ESP_LOGE(TAG, "physical reset failed (will resume from marker at next boot): %s",
                     esp_err_to_name(reset_err));
            air_led_setup_result(false);
            /* If the marker was committed but a later erase failed, do not
             * continue servicing HA/MQTT using a partly reset RAM snapshot. */
            vTaskDelay(pdMS_TO_TICKS(650));
            esp_restart();
        } else {
            if (chord_events & (1u << AIR_PRODUCT_CHORD_PAIR)) {
                if (!s_ble_mode && !air_ble_started() && !air_config_has_wifi(&s_config)) {
                    air_product_open_pairing();
                    esp_err_t pair_err = air_ble_setup_start();
                    power_activity();
                    ESP_LOGI(TAG,"1+3 hold 2s: BLE pairing %s, 180-second window",
                             pair_err==ESP_OK?"opened":"failed");
                    air_led_hold(false);
                    if (pair_err == ESP_OK) {
                        s_temp_ble_deadline = esp_timer_get_time() + AIR_TEMP_BLE_WINDOW_US;
                        air_led_set_discovery(true);
                    } else {
                        air_led_setup_result(false);
                    }
                } else {
                    ESP_LOGI(TAG, "1+3 hold 2s: Wi-Fi already configured or BLE active; skipping Web-BLE to preserve TLS heap");
                }
            }
            if (chord_events & ((1u << AIR_PRODUCT_CHORD_WARN) |
                                (1u << AIR_PRODUCT_CHORD_RESET_ARMED))) {
                bool armed = (chord_events & (1u << AIR_PRODUCT_CHORD_RESET_ARMED))!=0;
                air_led_config_t led;
                air_led_get_config(&led);
                air_led_preview(armed?AIR_LED_RED_SOLID:AIR_LED_RED_BLINK,
                                led.channel_a,led.channel_b,led.red_channel,
                                led.profile,armed?12000:3500,0,led.idle_brightness);
                ESP_LOGW(TAG,"1+3 held: %s",armed?"reset armed; release to confirm":
                         "6-second reset warning; release before 8 seconds to cancel");
            }
        }
        if (air_ble_setup_poll(&s_config)) atomic_store(&s_wifi_reconfigure,true);
#endif
        if (atomic_exchange(&s_wifi_reconfigure, false)) {
            esp_err_t apply_err = air_network_configure_wifi(&s_config);
            if (apply_err != ESP_OK) {
                ESP_LOGW(TAG, "Wi-Fi configuration apply failed: %s", esp_err_to_name(apply_err));
                air_led_setup_result(false);
            }
        }
        air_network_poll();
        /* The status advertisement is the only telemetry the gateway sees while
           the station is down, so it carries the battery, the radio mode and the
           management address. */
        air_led_runtime_t ble_led_rt;
        air_led_runtime(&ble_led_rt);
        int visible_led = (ble_led_rt.mode == AIR_LED_OFF && ble_led_rt.red_mode >= 0)
            ? ble_led_rt.red_mode : ble_led_rt.mode;
        air_ble_telemetry_t telemetry = {
            .battery = batt.percent,
            .mode = s_ble_mode ? LUMA_MODE_LOW_POWER : LUMA_MODE_FULL_WIFI,
            .wifi = air_network_sta_connected() ? LUMA_WIFI_READY :
                    (air_network_suspended() ? LUMA_WIFI_OFF : LUMA_WIFI_CONNECTING),
            .flags = (batt.state == AIR_BATT_STATE_CHARGING ? LUMA_TELEMETRY_FLAG_CHARGING : 0) |
                     (batt.usb_present ? LUMA_TELEMETRY_FLAG_USB : 0) |
                     (air_lock_active() ? LUMA_TELEMETRY_FLAG_LOCKED : 0),
            .led_mode = (visible_led > 0 && visible_led <= 255) ? (uint8_t)visible_led : 0,
        };
        if (telemetry.wifi == LUMA_WIFI_READY) {
            char ip[16];
            unsigned part[4];
            air_network_get_ip(ip, sizeof(ip));
            if (sscanf(ip, "%u.%u.%u.%u", &part[0], &part[1], &part[2], &part[3]) == 4)
                for (unsigned i = 0; i < 4; ++i) telemetry.ip[i] = (uint8_t)part[i];
        }
        air_ble_set_telemetry(&telemetry);
        int radio = atomic_exchange(&s_radio_request, 0);
        if (radio) {
            esp_err_t radio_err = air_config_save_radio(radio == 2);
            air_led_setup_result(radio_err == ESP_OK);
            if (radio_err == ESP_OK) {
                printf("AIRCFG:RADIO_OK mode=%s\n", radio == 2 ? "ble" : "wifi");
                fflush(stdout);
                vTaskDelay(pdMS_TO_TICKS(600));
                esp_restart();
            } else {
                ESP_LOGE(TAG, "radio mode save failed: %s", esp_err_to_name(radio_err));
                puts("AIRCFG:ERR");
                fflush(stdout);
            }
        }
        if (atomic_exchange(&s_temp_ble_request, false) && !air_lock_active()) {
            /* Mutual exclusion with Key 2 SoftAP: close AP+STA SoftAP first so
               NimBLE has clean heap headroom and only one discovery mode runs. */
            if (air_network_setup_active()) {
                (void)air_network_close_setup();
                s_setup_deadline = 0;
                air_led_set_setup(false);
            }
            s_ble_paused_for_setup = false;
            power_activity();
            if (!s_ble_mode && s_config.wifi_ssid[0]) request_network_wake();
            esp_err_t ble_err = air_ble_started() ? ESP_OK : air_ble_start();
            if (ble_err == ESP_OK) {
                s_temp_ble_deadline = esp_timer_get_time() + AIR_TEMP_BLE_WINDOW_US;
                air_led_set_discovery(true);
                ESP_LOGI(TAG, "key 1 hold: temporary BLE quick discovery opened for 180 s");
            } else {
                air_led_setup_result(false);
                ESP_LOGE(TAG, "key 1 BLE discovery failed: %s", esp_err_to_name(ble_err));
            }
        }
        if (atomic_exchange(&s_reopen_setup, false)) {
            /* Key-2 3 s hold ALWAYS opens Wi-Fi, even if locked or in BLE mode.
               Mutually exclude Key 1 temporary BLE discovery (and pause permanent
               BLE telemetry while SoftAP + HTTPD are running to preserve heap). */
            if (air_lock_active()) (void)air_lock_toggle();
            atomic_store(&s_power_fault, false);
            if (s_temp_ble_deadline) {
                s_temp_ble_deadline = 0;
                air_led_set_discovery(false);
            }
            if (!s_ble_mode && air_ble_started()) {
                if (s_config.ble_telemetry) s_ble_paused_for_setup = true;
                (void)air_ble_stop();
            }
            power_activity();
            esp_err_t recovery_err = air_network_open_setup();
            if (recovery_err == ESP_OK && !s_web && start_web() != ESP_OK) {
                web_retry_arm();
                recovery_err = ESP_FAIL;
            }
            if (recovery_err == ESP_OK) {
                if (CONFIG_LUMA_WIFI_PRODUCT) {
                    air_product_open_pairing();
                }
                air_led_set_sleeping(false);
                s_setup_deadline = esp_timer_get_time() + 180000000;
                air_led_set_setup(true);
                ESP_LOGI(TAG, "key 2 hold: Wi-Fi + setup AP reopened for 180 s");
            } else {
                air_led_setup_result(false);
                ESP_LOGE(TAG, "setup recovery failed: %s", esp_err_to_name(recovery_err));
            }
        }
        if (!s_fw_confirmed && (air_network_sta_connected() || air_network_ap_clients() > 0 ||
            (s_ble_mode && air_ble_ready()) ||
            esp_timer_get_time() > 90 * 1000000LL)) {
            /* Healthy radio or a long quiet boot: keep the running image out of
               pending-verify, so a failed update rolls back instead of sticking. */
            s_fw_confirmed = true;
            esp_ota_mark_app_valid_cancel_rollback();
        }
        if (!s_ble_mode && !air_lock_active()) {
            if (atomic_exchange(&s_mqtt_reconfigure, false)) air_mqtt_stop();
            if (air_ha_route() == AIR_ROUTE_MQTT) air_mqtt_poll(&s_config);
            else air_mqtt_stop();
            /* 2 connected, 1 managed but down (booting or reconnecting, which
               is what the offline hook can light up), 0 nothing to show. */
            air_led_set_wifi_state(air_network_sta_connected() ? 2 :
                s_config.wifi_ssid[0] && !air_network_suspended() &&
                !air_network_setup_active() ? 1 : 0);
        } else {
            /* BLE does not need Wi-Fi: avoid the Wi-Fi offline light pattern. */
            air_led_set_wifi_state(air_ble_ready() ? 2 : 0);
        }
        /* The low-power setup window ends through the same suspend the
           full-function device uses, so a later wake finds a tracked state
           instead of a stopped controller nobody recorded. */
        if (s_ble_mode && s_setup_deadline &&
            esp_timer_get_time() >= s_setup_deadline) {
            /* An actively used management session extends by one idle window;
               an untouched 180 s recovery window shuts Wi-Fi off promptly. */
            uint32_t idle_cfg = atomic_load(&s_wifi_idle_s);
            uint32_t mgmt_grace_s = idle_cfg && idle_cfg < 180u ? idle_cfg : 120u;
            bool session_active = (air_network_ap_clients() > 0) ||
                (air_network_sta_connected() &&
                 (uint32_t)(power_now() - atomic_load(&s_last_activity_ms)) < mgmt_grace_s * 1000u);
            if (session_active) {
                s_setup_deadline = esp_timer_get_time() + (int64_t)mgmt_grace_s * 1000000;
            } else if (air_network_suspended()) {
                s_setup_deadline = 0;
            } else {
                esp_err_t stop_err = air_network_suspend();
                if (stop_err == ESP_OK) {
                    air_ha_network_pause();
                    air_mqtt_pause();
                    if (s_web) { httpd_stop(s_web); s_web = NULL; }
                    atomic_store(&s_web_retry_until, 0);
                    air_led_set_sleeping(true);
                    ESP_LOGI(TAG, "low-power mode: Wi-Fi suspended; hold key 2 for 3 s to reopen setup");
                    s_setup_deadline = 0;
                } else if (stop_err != ESP_ERR_INVALID_STATE) {
                    /* A failed stop must not strand Wi-Fi permanently on. */
                    ESP_LOGE(TAG, "Wi-Fi suspend failed: %s", esp_err_to_name(stop_err));
                    s_setup_deadline = esp_timer_get_time() + 5000000;
                }
            }
        }
        /* Resume permanent BLE telemetry (if paused for Key 2 SoftAP) once AP closes. */
        if (!s_ble_mode && !air_network_setup_active()) {
            s_setup_deadline = 0;
            if (s_ble_paused_for_setup && s_config.ble_telemetry && !air_ble_started()) {
                if (air_ble_start() == ESP_OK) {
                    s_ble_paused_for_setup = false;
                    ESP_LOGI(TAG, "setup AP closed: permanent BLE telemetry resumed");
                }
            }
        }
        /* Temporary Key 1 BLE discovery window: keep alive while HarmonyOS App is
           connected over BLE or actively using the web API, then stop BLE cleanly. */
        if (s_temp_ble_deadline > 0) {
            bool app_active = air_ble_control_connected()
#if CONFIG_LUMA_WIFI_PRODUCT
                || air_ble_setup_connected()
#endif
                || (s_web && (uint32_t)(power_now() - atomic_load(&s_last_activity_ms)) < 60000u);
            if (app_active) {
                int64_t renew_to = esp_timer_get_time() + 120000000LL;
                if (renew_to > s_temp_ble_deadline) s_temp_ble_deadline = renew_to;
            } else if (esp_timer_get_time() >= s_temp_ble_deadline) {
                s_temp_ble_deadline = 0;
                air_led_set_discovery(false);
                if (!s_ble_mode && !s_config.ble_telemetry && air_ble_started()) {
                    (void)air_ble_stop();
                    ESP_LOGI(TAG, "temporary BLE discovery expired; returning to normal power policy");
                }
            }
        }
        air_led_set_setup(s_web && !air_network_suspended() &&
                          (s_ble_mode ? air_network_setup_active() &&
                           s_setup_deadline > esp_timer_get_time() :
                          air_network_setup_active() || !s_config.wifi_ssid[0]));
        uint32_t idle_s = atomic_load(&s_wifi_idle_s);
        /* "Stay online" only means anything to a device that was online. */
        if (s_ble_mode && !idle_s) idle_s = AIR_MANAGEMENT_IDLE_S;
        bool keys_released;
        portENTER_CRITICAL(&s_key_lock);
        keys_released = !s_key_down[0] && !s_key_down[1] && !s_key_down[2];
        portEXIT_CRITICAL(&s_key_lock);
        if (keys_released && !atomic_load(&s_wake_pending) &&
            air_wake_link_recovered(air_network_sta_connected(),
                                    air_ha_route() == AIR_ROUTE_MQTT &&
                                    air_config_has_mqtt(&s_config),
                                    air_mqtt_connected()))
            atomic_store(&s_network_recovering, false);
        /* Never cut off Wi-Fi while on external USB power (charger or USB host);
           on battery power, grant a fresh idle window on USB unplug, then strictly
           enforce wifi_idle_s to stop the Wi-Fi radio. */
        bool on_external_power = batt.usb_present || usb_serial_jtag_is_connected();
        if (was_external_power && !on_external_power) {
            power_activity();
        }
        was_external_power = on_external_power;
        if (idle_s && !on_external_power && s_wake_keys && !atomic_load(&s_power_fault) && keys_released &&
            !atomic_load(&s_wake_pending) && !air_network_suspended() && !air_network_setup_active() &&
            (uint32_t)(power_now() - atomic_load(&s_last_activity_ms)) >= idle_s * 1000u) {
            esp_err_t sleep_err = air_network_suspend();
            if (sleep_err == ESP_OK) {
                air_ha_network_pause();
                air_mqtt_pause();
                if (s_web) { httpd_stop(s_web); s_web = NULL; }
                air_led_set_sleeping(true);
                ESP_LOGI(TAG, "Wi-Fi sleeping; press a key or use USB WAKE");
                air_evtlog_record(AIR_EVT_CAT_SLEEP, AIR_EVT_SLEEP_WIFI_OFF, AIR_EVT_LVL_INFO,
                                  0, 0, (int16_t)batt.mv_smooth, (int16_t)batt.percent, 0, 0, 0, 0, "wifi_idle");
            } else if (sleep_err != ESP_ERR_INVALID_STATE) {
                atomic_store(&s_power_fault, true);
                ESP_LOGE(TAG, "Wi-Fi sleep failed: %s", esp_err_to_name(sleep_err));
            }
        }
        air_power_state_t power_state = {
            .wakeup_ready = atomic_load(&s_wakeup_ready),
            .usb_connected = usb_serial_jtag_is_connected(),
            .ble_connected = air_ble_control_connected()
#if CONFIG_LUMA_WIFI_PRODUCT
                || air_ble_setup_connected()
#endif
            ,
            .wifi_connected = air_network_sta_connected(),
            .wifi_suspended = air_network_suspended(),
            .setup_active = air_network_setup_active(), .web_running = s_web != NULL,
        };
        /* Wi-Fi STA uses driver-managed DTIM wakeups in automatic Light Sleep.
           Do not hold the CPU awake for the lifetime of full-function mode.
           A lost association blocks sleep via wifi_connected; the existing
           data-plane watchdog and bounded reconnect recover the link. */
        bool can_sleep = air_power_sleep_ready(power_state);
        power_sync(can_sleep);
        /* 500 ms state observations stay in RAM; one compact NVS blob is
           committed per 30 minutes. No Wi-Fi wake or MQTT publish for logging. */
        air_led_runtime_t led_runtime;
        air_led_runtime(&led_runtime);
        uint32_t keys_total;
        portENTER_CRITICAL(&s_key_lock);
        keys_total = s_key_count[0] + s_key_count[1] + s_key_count[2];
        portEXIT_CRITICAL(&s_key_lock);
        uint32_t diag_minute = 0;
        bool diag_uncertain = true;
        air_battery_clock(&diag_minute, &diag_uncertain);
        air_diag_input_t diagnostic = {
            .now_ms = power_now(), .minute = diag_minute,
            .battery_mv = batt.mv_smooth, .soc = batt.percent,
            .voltage_soc = batt.ocv_percent, .charge_state = batt.state,
            .radio_ble = s_ble_mode, .usb_connected = power_state.usb_connected,
            .uncertain_time = diag_uncertain,
            .sleep_eligible = s_light_sleep,
            .led_locked = led_runtime.power_locked,
            .wifi_on = !power_state.wifi_suspended,
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
            .actual_sleep_ms = atomic_load(&s_auto_sleep_ms),
#else
            .actual_sleep_ms = 0,
#endif
            .keys_total = keys_total, .ble_events = air_ble_broadcasts(),
            .ble_failures = air_ble_failures(),
        };
        air_diag_poll(&diagnostic);
        bool battery_standby = air_network_suspended() && !on_external_power && !s_web &&
            keys_released && !atomic_load(&s_wake_network) && !atomic_load(&s_wake_pending) &&
            !air_network_setup_active() && !s_setup_deadline && !s_temp_ble_deadline &&
            batt.level != AIR_BATT_LEVEL_CRITICAL;
        if (battery_standby) {
            if (!standby_since_ms) standby_since_ms = power_now();
            if (!s_ble_mode && !s_config.ble_telemetry && !air_ble_started() &&
                !air_lock_active() && !ota_pending_verification() &&
                (uint32_t)(power_now() - standby_since_ms) >= AIR_IDLE_DEEP_SLEEP_DELAY_MS) {
                idle_deep_sleep();
            }
        } else {
            standby_since_ms = 0;
        }
        /* Event-driven standby: wake immediately (<1 ms) on any key/BLE/HTTP event,
           otherwise sleep 30 s in battery standby instead of 500 ms (60x fewer wakeups). */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(battery_standby ? 30000u : 500u));
    }
}
