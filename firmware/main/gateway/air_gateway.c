#include "air_gateway.h"
#include "air_battery.h"
#include "air_config.h"
#include "air_network.h"
#include "air_offline.h"
#include "air_ota_online.h"
#include "board_pins.h"
#include "gateway_actions.h"
#include "gateway_air_board.h"
#include "gateway_config.h"
#include "gateway_health.h"
#include "gateway_led.h"
#include "gateway_link_policy.h"
#include "gateway_local.h"
#include "gateway_manager.h"
#include "gateway_mibeacon.h"
#include "gateway_ota.h"
#include "gateway_protocol.h"
#include "gateway_registry_policy.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_pm.h"
#include "esp_random.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "mqtt_client.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

static const char *TAG = "air_gateway";
void ble_store_config_init(void);
httpd_handle_t gateway_manager_httpd(void);
bool gateway_manager_allowed(httpd_req_t *r);

typedef struct {
    uint8_t device, key, gesture, packet_id;
    int8_t rssi;
    uint64_t received_ms;
    time_t expires_at;
    unsigned connection_epoch;
    char air_id[7];
    uint8_t address[6];
} gw_button_event_t;

/* All large gateway tables live inside a dynamically allocated runtime struct
 * so Remote-Controller mode pays ZERO static .bss cost for gateway buffers. */
typedef struct {
    air_config_t cfg;
    esp_mqtt_client_handle_t mqtt;
    QueueHandle_t events;
    char mqtt_uri[192];
    char gateway_id[7];
    char client_id[40];
    char availability[96];
    uint32_t boot_id;
    uint32_t sequence;
    uint8_t address_type;
    struct { uint8_t last_packet; bool valid; } packet_sequences[LUMA_AIR_MAX];
    gateway_seen_t seen[LUMA_AIR_MAX][8];
    unsigned seen_cursor[LUMA_AIR_MAX];
    unsigned last_registry_rev;
    char action_json[1200];
    char mqtt_payload[1600];
    char disc_payload[1200];
    uint64_t last_air_sent[LUMA_AIR_MAX];
    gateway_air_t last_air_state[LUMA_AIR_MAX];
    bool last_air_online[LUMA_AIR_MAX];
    bool last_air_published[LUMA_AIR_MAX];
    uint64_t last_shared_sent[LUMA_AIR_MAX];
    gateway_air_t last_shared_state[LUMA_AIR_MAX];
    bool last_shared_published[LUMA_AIR_MAX];
    bool sntp_started;
} gw_rt_t;

static gw_rt_t *s_rt;
static atomic_bool wifi_online, mqtt_online, mqtt_started, mqtt_ack_seen;
static atomic_bool ble_ready, time_ready, refresh, mqtt_configured;
static atomic_uint connection_epoch, mqtt_connects, mqtt_disconnects, mqtt_errors;
static atomic_uint mqtt_acks, mqtt_enqueued, mqtt_enqueue_errors;
static atomic_uint mqtt_last_ack_ms, sensor_tick_ms;
static atomic_uint relay_stack_free_min, sensor_stack_free_min;
static atomic_int last_mqtt_error, last_tls_error, last_socket_errno;
static atomic_uint received, duplicates, forwarded, dropped;
static atomic_uint scan_active_ms, scan_wifi_paused_ms, scan_manager_paused_ms, scan_ble_paused_ms;
static atomic_uint inferred_missing, sequence_resyncs, scan_start_errors;

static uint64_t now_ms(void) { return (uint64_t)esp_timer_get_time() / 1000; }

static void led_refresh(void)
{
    bool wifi = atomic_load(&wifi_online);
    bool mqtt_ok = !atomic_load(&mqtt_configured) ||
        gateway_mqtt_ack_fresh(atomic_load(&mqtt_online), atomic_load(&mqtt_ack_seen),
                               (uint32_t)now_ms(), atomic_load(&mqtt_last_ack_ms));
    gateway_led_set_state(!wifi ? GATEWAY_LED_WIFI_DOWN :
                          !mqtt_ok ? GATEWAY_LED_MQTT_DOWN : GATEWAY_LED_ONLINE);
}

static void clock_sync(struct timeval *tv)
{
    atomic_store(&time_ready, tv->tv_sec > 1700000000);
    ESP_LOGI(TAG, "Network time synchronized");
}

static void board_key_event(unsigned key, unsigned gesture)
{
    if (!s_rt || !s_rt->events) return;
    gateway_air_t air;
    if (!gateway_air_board_identity(&air)) return;
    time_t wall = time(NULL);
    gw_button_event_t event = {
        .device = UINT8_MAX, .key = key, .gesture = gesture,
        .received_ms = now_ms(), .expires_at = wall + 5,
        .connection_epoch = atomic_load(&connection_epoch)
    };
    snprintf(event.air_id, sizeof(event.air_id), "%s", air.air_id);
    memcpy(event.address, air.address, sizeof(event.address));
    if (xQueueSend(s_rt->events, &event, 0) != pdTRUE) {
        atomic_fetch_add(&dropped, 1);
        gateway_log_event(event.air_id, key, gesture, 0, "queue_full");
    }
}

cJSON *gateway_health_json(void)
{
    cJSON *j = cJSON_CreateObject();
    if (!j || !s_rt) return j;
    uint32_t now = (uint32_t)now_ms();
    bool ack = atomic_load(&mqtt_ack_seen);
    air_batt_status_t batt = {0};
    air_battery_get(&batt);
    char ip[24] = {0};
    air_network_get_ip(ip, sizeof(ip));
    cJSON_AddStringToObject(j, "version", esp_app_get_description()->version);
    cJSON_AddStringToObject(j, "role", "gateway");
    cJSON_AddStringToObject(j, "gateway_id", s_rt->gateway_id);
    cJSON_AddStringToObject(j, "wifi_ip", ip);
    cJSON_AddStringToObject(j, "setup_ssid", air_network_ap_ssid());
    cJSON_AddNumberToObject(j, "uptime_s", (double)(now_ms() / 1000u));
    cJSON_AddNumberToObject(j, "boot_id", s_rt->boot_id);
    cJSON_AddNumberToObject(j, "reset_reason", esp_reset_reason());
    cJSON_AddBoolToObject(j, "wifi_connected", atomic_load(&wifi_online));
    cJSON_AddBoolToObject(j, "mqtt_configured", atomic_load(&mqtt_configured));
    cJSON_AddBoolToObject(j, "mqtt_connected", atomic_load(&mqtt_online));
    cJSON_AddBoolToObject(j, "mqtt_started", atomic_load(&mqtt_started));
    cJSON_AddBoolToObject(j, "mqtt_verified", gateway_mqtt_ack_fresh(
        atomic_load(&mqtt_online), ack, now, atomic_load(&mqtt_last_ack_ms)));
    cJSON_AddBoolToObject(j, "ble_ready", atomic_load(&ble_ready));
    cJSON_AddBoolToObject(j, "clock_ready", atomic_load(&time_ready));
    cJSON_AddNumberToObject(j, "mqtt_ack_age_s", ack ?
        (double)((uint32_t)(now - atomic_load(&mqtt_last_ack_ms)) / 1000u) : -1);
    cJSON_AddNumberToObject(j, "sensor_task_age_ms", (uint32_t)(now - atomic_load(&sensor_tick_ms)));
    cJSON_AddNumberToObject(j, "sensor_task_stack_free_min", atomic_load(&sensor_stack_free_min));
    cJSON_AddNumberToObject(j, "relay_task_stack_free_min", atomic_load(&relay_stack_free_min));
    cJSON_AddNumberToObject(j, "control_task_stack_free_min", gateway_manager_stack_free_min());
    cJSON_AddNumberToObject(j, "mqtt_connects", atomic_load(&mqtt_connects));
    cJSON_AddNumberToObject(j, "mqtt_disconnects", atomic_load(&mqtt_disconnects));
    cJSON_AddNumberToObject(j, "mqtt_errors", atomic_load(&mqtt_errors));
    cJSON_AddNumberToObject(j, "mqtt_acks", atomic_load(&mqtt_acks));
    cJSON_AddNumberToObject(j, "mqtt_enqueued", atomic_load(&mqtt_enqueued));
    cJSON_AddNumberToObject(j, "mqtt_enqueue_errors", atomic_load(&mqtt_enqueue_errors));
    cJSON_AddNumberToObject(j, "last_mqtt_error", atomic_load(&last_mqtt_error));
    cJSON_AddNumberToObject(j, "last_tls_error", atomic_load(&last_tls_error));
    cJSON_AddNumberToObject(j, "last_socket_errno", atomic_load(&last_socket_errno));
    cJSON_AddNumberToObject(j, "battery_percent", batt.percent);
    cJSON_AddNumberToObject(j, "battery_mv", batt.mv_smooth);
    cJSON_AddBoolToObject(j, "usb_present", batt.usb_present || usb_serial_jtag_is_connected());
    cJSON_AddBoolToObject(j, "charge_enabled", batt.charge_enabled);
    cJSON_AddNumberToObject(j, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(j, "min_free_heap", esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(j, "largest_free_block", heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    return j;
}

static int gap_event(struct ble_gap_event *event, void *unused)
{
    (void)unused;
    if (!s_rt) return 0;
    if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) return 0;
    if (event->type != BLE_GAP_EVENT_DISC) return 0;
    const struct ble_gap_disc_desc *adv = &event->disc;
    gateway_manager_observe(adv);
    gateway_mibeacon_observe(adv);
    if (!gateway_air_board_relay_enabled()) return 0;

    unsigned current_revision = gateway_registry_revision();
    if (s_rt->last_registry_rev != current_revision) {
        memset(s_rt->seen, 0, sizeof(s_rt->seen));
        memset(s_rt->seen_cursor, 0, sizeof(s_rt->seen_cursor));
        memset(s_rt->packet_sequences, 0, sizeof(s_rt->packet_sequences));
        s_rt->last_registry_rev = current_revision;
    }
    gateway_air_t air;
    unsigned index;
    for (index = 0; index < LUMA_AIR_MAX; ++index)
        if (gateway_air_snapshot(index, &air) && !memcmp(air.address, adv->addr.val, 6)) break;
    if (index == LUMA_AIR_MAX) return 0;
    gateway_buttons_t packet;
    if (!gateway_parse_advertisement(adv->data, adv->length_data, &packet)) {
        if (!gateway_manager_is_status(adv))
            gateway_log_event(air.air_id, 0, 0, adv->rssi, "invalid");
        return 0;
    }
    atomic_fetch_add(&received, 1);
    uint64_t current_ms = now_ms();
    if (!gateway_accept(s_rt->seen[index], &s_rt->seen_cursor[index], &packet, current_ms)) {
        atomic_fetch_add(&duplicates, 1);
        for (unsigned key = 0; key < 3; ++key)
            if (packet.buttons[key]) gateway_log_event(air.air_id, key + 1, packet.buttons[key], adv->rssi, "dup");
        return 0;
    }
    if (s_rt->packet_sequences[index].valid) {
        bool resync = false;
        unsigned missing = gateway_sequence_missing(s_rt->packet_sequences[index].last_packet,
                                                    packet.packet_id, &resync);
        if (missing) atomic_fetch_add(&inferred_missing, missing);
        if (resync) atomic_fetch_add(&sequence_resyncs, 1);
    }
    s_rt->packet_sequences[index].last_packet = packet.packet_id;
    s_rt->packet_sequences[index].valid = true;
    time_t wall = time(NULL);
    for (unsigned key = 0; key < 3; ++key) {
        if (!packet.buttons[key]) continue;
        gw_button_event_t message = {
            .device = index, .key = key + 1,
            .gesture = packet.buttons[key], .packet_id = packet.packet_id,
            .rssi = adv->rssi, .received_ms = current_ms, .expires_at = wall + 5,
            .connection_epoch = atomic_load(&connection_epoch)
        };
        strcpy(message.air_id, air.air_id);
        memcpy(message.address, air.address, 6);
        if (xQueueSend(s_rt->events, &message, 0) != pdTRUE) {
            atomic_fetch_add(&dropped, 1);
            gateway_log_event(air.air_id, key + 1, packet.buttons[key], adv->rssi, "queue_full");
        }
    }
    return 0;
}

int gateway_scan_resume(void)
{
    if (!s_rt || !atomic_load(&ble_ready) || gateway_manager_scan_blocked()) return BLE_HS_EBUSY;
    if (ble_gap_disc_active()) { gateway_manager_scan_resumed(); return 0; }
    struct ble_gap_disc_params params = {.passive = 1, .filter_duplicates = 0, .itvl = 160, .window = 120};
    int rc = ble_gap_disc(s_rt->address_type, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (!rc || rc == BLE_HS_EALREADY) { gateway_manager_scan_resumed(); return 0; }
    atomic_fetch_add(&scan_start_errors, 1);
    ESP_LOGW(TAG, "scan start failed: %d", rc);
    return rc;
}

static void scan_update(void)
{
    if (!atomic_load(&ble_ready)) return;
    bool active = ble_gap_disc_active();
    if (gateway_manager_scan_blocked()) {
        if (active) ble_gap_disc_cancel();
    } else if (!active) {
        gateway_scan_resume();
    }
}

void gateway_scan_snapshot(gateway_scan_stats_t *out)
{
    if (!out) return;
    *out = (gateway_scan_stats_t){
        .scan_active_ms = atomic_load(&scan_active_ms),
        .paused_wifi_ms = atomic_load(&scan_wifi_paused_ms),
        .paused_manager_ms = atomic_load(&scan_manager_paused_ms),
        .paused_ble_ms = atomic_load(&scan_ble_paused_ms),
        .sensor_pause_max_ms = gateway_manager_sensor_pause_max_ms(),
        .sensor_connect_attempts = gateway_manager_sensor_attempts(),
        .inferred_missing = atomic_load(&inferred_missing),
        .sequence_resyncs = atomic_load(&sequence_resyncs),
        .scan_start_errors = atomic_load(&scan_start_errors),
        .received = atomic_load(&received),
        .duplicates = atomic_load(&duplicates),
        .forwarded = atomic_load(&forwarded),
        .dropped = atomic_load(&dropped),
    };
}

static void ble_sync(void)
{
    if (!s_rt) return;
    int rc = ble_hs_util_ensure_addr(0);
    if (!rc) rc = ble_hs_id_infer_auto(0, &s_rt->address_type);
    atomic_store(&ble_ready, rc == 0);
    gateway_manager_ready(s_rt->address_type, rc == 0);
    if (rc) ESP_LOGW(TAG, "BLE address unavailable: %d", rc);
    else ESP_LOGW(TAG, "BLE scanner synced heap=%lu largest=%lu",
                  (unsigned long)esp_get_free_heap_size(),
                  (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

static void ble_reset(int reason)
{
    atomic_store(&ble_ready, false);
    if (s_rt) gateway_manager_ready(s_rt->address_type, false);
    ESP_LOGW(TAG, "BLE host reset: %d", reason);
}

static void ble_task(void *unused)
{
    (void)unused;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    esp_mqtt_event_handle_t event = data;
    if (id == MQTT_EVENT_CONNECTED) {
        atomic_store(&mqtt_online, true);
        atomic_store(&mqtt_ack_seen, false);
        atomic_fetch_add(&mqtt_connects, 1);
        atomic_fetch_add(&connection_epoch, 1);
        atomic_store(&refresh, true);
        if (s_rt && s_rt->mqtt) esp_mqtt_client_subscribe(s_rt->mqtt, "homeassistant/status", 0);
        led_refresh();
        ESP_LOGW(TAG, "Gateway MQTT connected");
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        atomic_fetch_add(&mqtt_disconnects, 1);
        atomic_store(&mqtt_online, false);
        atomic_store(&mqtt_ack_seen, false);
        atomic_fetch_add(&connection_epoch, 1);
        led_refresh();
    } else if (id == MQTT_EVENT_PUBLISHED) {
        uint32_t now = (uint32_t)now_ms();
        atomic_store(&mqtt_last_ack_ms, now);
        atomic_fetch_add(&mqtt_acks, 1);
        atomic_store(&mqtt_ack_seen, true);
        led_refresh();
    } else if (id == MQTT_EVENT_ERROR) {
        atomic_fetch_add(&mqtt_errors, 1);
        if (event && event->error_handle) {
            atomic_store(&last_mqtt_error, event->error_handle->error_type);
            atomic_store(&last_tls_error, event->error_handle->esp_tls_last_esp_err);
            atomic_store(&last_socket_errno, event->error_handle->esp_transport_sock_errno);
        }
    } else if (id == MQTT_EVENT_DATA && event->topic_len == 20 &&
               !memcmp(event->topic, "homeassistant/status", 20) &&
               event->data_len == 6 && !memcmp(event->data, "online", 6)) {
        atomic_store(&refresh, true);
    }
}

static bool retained(const char *topic, const char *payload)
{
    if (!s_rt || !s_rt->mqtt || !atomic_load(&mqtt_online)) return false;
    int r = esp_mqtt_client_enqueue(s_rt->mqtt, topic, payload, 0, 1, 1, true);
    if (r >= 0) atomic_fetch_add(&mqtt_enqueued, 1);
    else atomic_fetch_add(&mqtt_enqueue_errors, 1);
    return r >= 0;
}

static bool air_discovery(const gateway_air_t *air)
{
    static const struct { const char *component, *key, *name, *extra; } entities[] = {
        {"sensor", "battery", "电量", "\"device_class\":\"battery\",\"unit_of_measurement\":\"%\",\"state_class\":\"measurement\","},
        {"sensor", "mode", "运行模式", "\"device_class\":\"enum\",\"options\":[\"low_power\",\"full_wifi\",\"unknown\"],"},
        {"sensor", "wifi", "Wi-Fi 状态", "\"device_class\":\"enum\",\"options\":[\"off\",\"connecting\",\"ready\",\"unknown\"],"},
        {"sensor", "rssi", "BLE 信号", "\"device_class\":\"signal_strength\",\"unit_of_measurement\":\"dBm\",\"state_class\":\"measurement\","},
        {"binary_sensor", "online", "在线", ""},
    };
    char topic[160], state[96];
    snprintf(state, sizeof(state), "luma/air/%s/gateway_telemetry", air->air_id);
    for (unsigned i = 0; i < sizeof(entities) / sizeof(entities[0]); ++i) {
        const char *key = entities[i].key;
        snprintf(topic, sizeof(topic), "homeassistant/%s/luma_air_%s_bridge_%s/config",
                 entities[i].component, air->air_id, key);
        int size = snprintf(s_rt->disc_payload, sizeof(s_rt->disc_payload),
            "{\"name\":\"%s\",\"unique_id\":\"luma_air_%s_bridge_%s\","
            "\"state_topic\":\"%s\",\"value_template\":\"{{ value_json.%s }}\",%s"
            "\"expire_after\":%d,"
            "\"device\":{\"identifiers\":[\"luma_air_%s_bridge\"],"
            "\"name\":\"Air %s\",\"manufacturer\":\"Luma\",\"model\":\"Luma Air\"}}",
            entities[i].name, air->air_id, key, state, key,
            entities[i].extra, GATEWAY_AIR_SHARED_EXPIRE_S, air->air_id, air->air_id);
        if (size <= 0 || (size_t)size >= sizeof(s_rt->disc_payload)) return false;
        if (!retained(topic, s_rt->disc_payload)) return false;
    }
    return true;
}

static bool discovery(void)
{
    if (!s_rt) return false;
    char topic[160];
    static const char *const gestures[] = {"short", "long", "double"};
    static const char *const types[] = {"button_short_press", "button_long_press", "button_double_press"};
    for (unsigned device = 0; device < LUMA_AIR_MAX; ++device) {
        gateway_air_t air;
        if (!gateway_air_snapshot(device, &air)) continue;
        if (!air_discovery(&air)) return false;
        const char *id = air.air_id;
        for (unsigned key = 1; key <= 3; ++key) {
            for (unsigned gesture = 0; gesture < 3; ++gesture) {
                snprintf(topic, sizeof(topic),
                    "homeassistant/device_automation/luma_gateway_%s_air_%s_key_%u_%s/config",
                    s_rt->gateway_id, id, key, gestures[gesture]);
                snprintf(s_rt->disc_payload, sizeof(s_rt->disc_payload),
                    "{\"automation_type\":\"trigger\",\"type\":\"%s\",\"subtype\":\"scene_%u\","
                    "\"payload\":\"key_%u_%s\",\"value_template\":\"{{ value_json.action }}\","
                    "\"topic\":\"luma/gateway/%s/air/%s/event\","
                    "\"device\":{\"identifiers\":[\"luma_gateway_%s_air_%s\"],"
                    "\"name\":\"Air %s via Gateway %s\",\"manufacturer\":\"Luma\",\"model\":\"BLE MQTT bridge\"}}",
                    types[gesture], key, key, gestures[gesture], s_rt->gateway_id, id,
                    s_rt->gateway_id, id, id, s_rt->gateway_id);
                if (!retained(topic, s_rt->disc_payload)) return false;
            }
        }
    }
    return retained(s_rt->availability, "online");
}

static void format_air_telemetry(const gateway_air_t *air, bool online, char payload[160])
{
    char battery[8], rssi[8];
    if (online && air->battery <= 100) snprintf(battery, sizeof(battery), "%u", air->battery);
    else snprintf(battery, sizeof(battery), "null");
    if (online) snprintf(rssi, sizeof(rssi), "%d", air->rssi);
    else snprintf(rssi, sizeof(rssi), "null");
    snprintf(payload, 160,
        "{\"battery\":%s,\"mode\":\"%s\",\"wifi\":\"%s\",\"rssi\":%s,\"online\":\"%s\"}",
        battery, online ? (air->mode == 1 ? "low_power" : air->mode == 2 ? "full_wifi" : "unknown") : "unknown",
        online ? (air->wifi == 1 ? "off" : air->wifi == 2 ? "connecting" : air->wifi == 3 ? "ready" : "unknown") : "unknown",
        rssi, online ? "ON" : "OFF");
}

static bool publish_air_telemetry(const gateway_air_t *air, bool online, const char *payload)
{
    if (!s_rt) return false;
    char topic[96], air_availability[96];
    snprintf(topic, sizeof(topic), "luma/gateway/%s/air/%s/telemetry", s_rt->gateway_id, air->air_id);
    snprintf(air_availability, sizeof(air_availability),
             "luma/gateway/%s/air/%s/availability", s_rt->gateway_id, air->air_id);
    return retained(topic, payload) && retained(air_availability, online ? "online" : "offline");
}

static bool publish_shared_air(const gateway_air_t *air)
{
    if (!s_rt || !s_rt->mqtt || !atomic_load(&mqtt_online)) return false;
    char topic[96], payload[160];
    snprintf(topic, sizeof(topic), "luma/air/%s/gateway_telemetry", air->air_id);
    format_air_telemetry(air, true, payload);
    int r = esp_mqtt_client_enqueue(s_rt->mqtt, topic, payload, 0, 0, 0, true);
    if (r < 0) atomic_fetch_add(&mqtt_enqueue_errors, 1);
    return r >= 0;
}

static void publish_button(const gw_button_event_t *event)
{
    if (!s_rt) return;
    time_t wall = time(NULL);
    uint64_t current = now_ms();
    gateway_air_t air;
    bool still_registered = false;
    bool board_key = event->device == UINT8_MAX;
    if (board_key) {
        still_registered = gateway_air_board_identity(&air) &&
            !strcmp(air.air_id, event->air_id) && !memcmp(air.address, event->address, 6);
    } else {
        for (unsigned i = 0; i < LUMA_AIR_MAX; ++i) {
            if (gateway_air_snapshot(i, &air) && !strcmp(air.air_id, event->air_id) &&
                !memcmp(air.address, event->address, 6)) {
                still_registered = true;
                break;
            }
        }
    }
    if (!still_registered) {
        atomic_fetch_add(&dropped, 1);
        gateway_log_route_event(event->air_id, event->key, event->gesture, event->rssi, "none", "device_removed");
        return;
    }
    char action_revision[9] = {0};
    bool mapped = gateway_actions_get(&air, event->key, event->gesture,
                                      s_rt->action_json, sizeof(s_rt->action_json), action_revision);
    if (board_key && !mapped) {
        atomic_fetch_add(&dropped, 1);
        gateway_log_route_event(event->air_id, event->key, event->gesture, 0, "none", "not_configured");
        return;
    }
    bool wifi = atomic_load(&wifi_online);
    if (mapped && wifi && current >= event->received_ms && current - event->received_ms < 3000 &&
        air_offline_supports(s_rt->action_json)) {
        air_offline_result_t local = air_offline_execute(s_rt->action_json, false);
        if (local != OFFLINE_NOT_HANDLED) {
            bool ok = local == OFFLINE_CONFIRMED;
            if (ok) { atomic_fetch_add(&forwarded, 1); gateway_led_activity(); }
            else atomic_fetch_add(&dropped, 1);
            gateway_log_route_event(event->air_id, event->key, event->gesture, event->rssi,
                "AUTO_LAN", ok ? "lan_ok" : local == OFFLINE_BUSY ? "lan_busy" : "lan_unknown");
            return;
        }
        current = now_ms();
        wall = time(NULL);
    }
    bool lan_configured = !mapped && gateway_local_owns(event->air_id, event->key, event->gesture);
    bool lan_ready = wifi && lan_configured && current >= event->received_ms && current - event->received_ms < 3000;
    bool mqtt_ready = wifi && s_rt->mqtt && atomic_load(&mqtt_online) && atomic_load(&time_ready) &&
        gateway_event_live(event->received_ms, current, event->expires_at, wall,
                           event->connection_epoch, atomic_load(&connection_epoch));
    bool mqtt_first = gateway_local_mqtt_first(event->air_id);
    gateway_route_t route = gateway_route_select(mqtt_first, lan_ready, mqtt_ready);
    if (route == GATEWAY_ROUTE_NONE) {
        const char *reason = !wifi ? "wifi_offline" :
            (current < event->received_ms || current - event->received_ms >= 5000) ? "event_expired" :
            !atomic_load(&mqtt_configured) ? "mqtt_unconfigured" :
            !atomic_load(&mqtt_online) ? "mqtt_offline" :
            !atomic_load(&time_ready) ? "clock_unsynced" :
            event->connection_epoch != atomic_load(&connection_epoch) ? "mqtt_reconnect" : "mqtt_stale";
        atomic_fetch_add(&dropped, 1);
        gateway_log_route_event(event->air_id, event->key, event->gesture, event->rssi, "none", reason);
        return;
    }
    if (route == GATEWAY_ROUTE_LAN) {
        air_local_result_t res = gateway_local_execute(event->air_id, event->key, event->gesture);
        const char *outcome = res == AIR_LOCAL_OK ? "lan_ok" :
            res == AIR_LOCAL_UNCONFIRMED ? "lan_unknown" :
            res == AIR_LOCAL_UNREACHABLE ? "lan_unreachable" : "lan_invalid";
        if (res == AIR_LOCAL_OK) { atomic_fetch_add(&forwarded, 1); gateway_led_activity(); }
        else atomic_fetch_add(&dropped, 1);
        gateway_log_route_event(event->air_id, event->key, event->gesture, event->rssi, "LAN", outcome);
        return;
    }
    char topic[96];
    snprintf(topic, sizeof(topic), "luma/gateway/%s/air/%s/event", s_rt->gateway_id, event->air_id);
    const uint8_t *mac = event->address;
    snprintf(s_rt->mqtt_payload, sizeof(s_rt->mqtt_payload),
        "{\"action\":\"key_%u_%s\",\"event_id\":\"%08lx-%08lx\",\"expires_at\":%lld,"
        "\"source\":\"ble_gateway\",\"address\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
        "\"packet_id\":%u,\"rssi\":%d}", event->key, gateway_gesture(event->gesture),
        (unsigned long)s_rt->boot_id, (unsigned long)++s_rt->sequence, (long long)event->expires_at,
        mac[5], mac[4], mac[3], mac[2], mac[1], mac[0], event->packet_id, event->rssi);
    if (mapped) {
        size_t len = strlen(s_rt->mqtt_payload);
        if (len && s_rt->mqtt_payload[len - 1] == '}') {
            int n = snprintf(s_rt->mqtt_payload + len - 1, sizeof(s_rt->mqtt_payload) - len + 1,
                             ",\"action_contract\":1,\"actions_revision\":\"%s\",\"actions\":%s}",
                             action_revision, s_rt->action_json);
            if (n < 0 || (size_t)n >= sizeof(s_rt->mqtt_payload) - len + 1) {
                atomic_fetch_add(&dropped, 1);
                gateway_log_route_event(event->air_id, event->key, event->gesture, event->rssi,
                                        "MQTT", "action_payload_too_large");
                return;
            }
        }
    }
    if (esp_mqtt_client_publish(s_rt->mqtt, topic, s_rt->mqtt_payload, 0, 0, 0) >= 0) {
        atomic_fetch_add(&forwarded, 1);
        gateway_led_activity();
        gateway_log_route_event(event->air_id, event->key, event->gesture, event->rssi, "MQTT", "mqtt_sent");
    } else {
        atomic_fetch_add(&dropped, 1);
        gateway_log_route_event(event->air_id, event->key, event->gesture, event->rssi, "MQTT", "mqtt_rejected");
    }
}

static void start_mqtt_if_configured(void)
{
    if (!s_rt || !air_config_has_mqtt(&s_rt->cfg)) {
        atomic_store(&mqtt_configured, false);
        return;
    }
    atomic_store(&mqtt_configured, true);
    if (s_rt->mqtt) return;
    uint16_t port = s_rt->cfg.mqtt_port ? s_rt->cfg.mqtt_port : (s_rt->cfg.mqtt_tls ? 8883 : 1883);
    snprintf(s_rt->mqtt_uri, sizeof(s_rt->mqtt_uri), "%s://%s:%u",
             s_rt->cfg.mqtt_tls ? "mqtts" : "mqtt", s_rt->cfg.mqtt_host, (unsigned)port);
    esp_mqtt_client_config_t mc = {
        .broker.address.uri = s_rt->mqtt_uri,
        .credentials.username = s_rt->cfg.mqtt_username[0] ? s_rt->cfg.mqtt_username : NULL,
        .credentials.authentication.password = s_rt->cfg.mqtt_password[0] ? s_rt->cfg.mqtt_password : NULL,
        .credentials.client_id = s_rt->client_id,
        .session.keepalive = 60,
        .session.last_will.topic = s_rt->availability,
        .session.last_will.msg = "offline",
        .session.last_will.qos = 1,
        .session.last_will.retain = 1,
        .network.timeout_ms = 10000,
        .network.reconnect_timeout_ms = 10000,
        .outbox.limit = 16384,
    };
    if (s_rt->cfg.mqtt_tls) mc.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    s_rt->mqtt = esp_mqtt_client_init(&mc);
    if (s_rt->mqtt) {
        esp_mqtt_client_register_event(s_rt->mqtt, ESP_EVENT_ANY_ID, mqtt_event, NULL);
        esp_mqtt_client_start(s_rt->mqtt);
        atomic_store(&mqtt_started, true);
    }
}

static void action_sync_task(void *unused)
{
    (void)unused;
    uint64_t last_try[LUMA_AIR_MAX] = {0};
    char last_id[LUMA_AIR_MAX][7] = {{0}};
    uint8_t last_ip[LUMA_AIR_MAX][4] = {{0}};
    for (;;) {
        if (atomic_load(&wifi_online) && !gateway_manager_busy()) {
            for (unsigned i = 0; i < LUMA_AIR_MAX; ++i) {
                gateway_air_t air; bool online = false;
                if (!gateway_air_telemetry_snapshot(i, &air, &online) || !online ||
                    air.wifi != LUMA_WIFI_READY + 1) {
                    last_try[i] = 0;
                    continue;
                }
                uint64_t now = now_ms();
                bool changed = strcmp(last_id[i], air.air_id) || memcmp(last_ip[i], air.ip, sizeof(air.ip));
                if (!changed && last_try[i] && now - last_try[i] < 10000) continue;
                last_try[i] = now;
                snprintf(last_id[i], sizeof(last_id[i]), "%s", air.air_id);
                memcpy(last_ip[i], air.ip, sizeof(air.ip));
                char error[96] = {0};
                bool ok = gateway_actions_sync(&air, error, sizeof(error));
                gateway_actions_sync_result(&air, ok, error);
                vTaskDelay(pdMS_TO_TICKS(200));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

static void gw_usb_poll_line(bool usb_ready, char *line, size_t cap, size_t *pos)
{
    if (!usb_ready) return;
    uint8_t ch = 0;
    while (usb_serial_jtag_read_bytes(&ch, 1, 0) == 1) {
        if (ch == '\r') continue;
        if (ch == '\n') {
            line[*pos] = '\0';
            *pos = 0;
            if (!strcmp(line, "STATUS")) {
                char ip[24] = {0};
                air_network_get_ip(ip, sizeof(ip));
                printf("AIRCFG:STATUS role=gateway ver=%s wifi=%d ip=%s mqtt=%d ble_ready=%d scan=%d heap=%lu largest=%lu min_heap=%lu rx=%u fwd=%u relay_stk=%lu sensor_stk=%lu ctrl_stk=%lu\n",
                       esp_app_get_description()->version,
                       atomic_load(&wifi_online) ? 1 : 0, ip[0] ? ip : "none",
                       atomic_load(&mqtt_online) ? 1 : 0, atomic_load(&ble_ready) ? 1 : 0,
                       ble_gap_disc_active() ? 1 : 0,
                       (unsigned long)esp_get_free_heap_size(),
                       (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                       (unsigned long)esp_get_minimum_free_heap_size(),
                       atomic_load(&received), atomic_load(&forwarded),
                       (unsigned long)atomic_load(&relay_stack_free_min),
                       (unsigned long)atomic_load(&sensor_stack_free_min),
                       (unsigned long)gateway_manager_stack_free_min());
                fflush(stdout);
            } else if (!strcmp(line, "ROLE REMOTE") || !strcmp(line, "ROLE GATEWAY")) {
                bool to_gw = !strcmp(line, "ROLE GATEWAY");
                esp_err_t rerr = air_config_save_role(to_gw);
                printf("AIRCFG:ROLE %s %s\n", to_gw ? "gateway" : "remote", rerr == ESP_OK ? "OK" : "ERR");
                fflush(stdout);
                if (rerr == ESP_OK) {
                    vTaskDelay(pdMS_TO_TICKS(200));
                    esp_restart();
                }
            }
        } else if (*pos + 1 < cap && ch >= 32 && ch < 127) {
            line[(*pos)++] = (char)ch;
        }
    }
}

static void sensor_task(void *arg)
{
    bool usb_ready = arg != NULL;
    uint64_t last_discovery_attempt = 0;
    uint64_t next_air_poll = 0;
    uint64_t last_tick_ms = 0;
    unsigned last_air_epoch = 0;
    bool air_force = true;
    uint64_t last_availability = 0;
    char usb_line[64];
    size_t usb_pos = 0;
    for (;;) {
        gw_usb_poll_line(usb_ready, usb_line, sizeof(usb_line), &usb_pos);
        uint64_t current = now_ms();
        if (current - last_tick_ms < 500) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        last_tick_ms = current;
        atomic_store(&sensor_stack_free_min, uxTaskGetStackHighWaterMark(NULL));
        atomic_store(&sensor_tick_ms, (uint32_t)current);

        /* Drive unified network & battery protection while in gateway mode */
        air_network_poll();
        bool sta = air_network_sta_connected();
        if (sta != atomic_load(&wifi_online)) {
            atomic_store(&wifi_online, sta);
            led_refresh();
            if (sta) {
                if (!s_rt->sntp_started) {
                    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
                        3, ESP_SNTP_SERVER_LIST("ntp.aliyun.com", "ntp.tencent.com", "cn.pool.ntp.org"));
                    sntp.sync_cb = clock_sync;
                    esp_netif_sntp_init(&sntp);
                    s_rt->sntp_started = true;
                }
                start_mqtt_if_configured();
            }
        }
        air_battery_poll(false);
        air_batt_status_t batt = {0};
        air_battery_get(&batt);
        if (batt.level == AIR_BATT_LEVEL_CRITICAL && !batt.usb_present && !usb_serial_jtag_is_connected()) {
            ESP_LOGW(TAG, "Gateway battery critical (%d mV) unplugged: entering reserve deep sleep", batt.mv_smooth);
            air_battery_hold_charge_for_deep_sleep();
            esp_deep_sleep_start();
        }

        bool mqtt_ok = !atomic_load(&mqtt_configured) ||
            gateway_mqtt_ack_fresh(atomic_load(&mqtt_online), atomic_load(&mqtt_ack_seen),
                                   (uint32_t)current, atomic_load(&mqtt_last_ack_ms));
        gateway_ota_health_poll(sta, mqtt_ok, atomic_load(&ble_ready));

        if (atomic_load(&mqtt_online)) {
            if (!last_availability || current - last_availability >= GATEWAY_AVAILABILITY_HEARTBEAT_MS) {
                if (retained(s_rt->availability, "online")) last_availability = current;
            }
            unsigned epoch = atomic_load(&connection_epoch);
            if (epoch != last_air_epoch) { last_air_epoch = epoch; air_force = true; }
            if (atomic_load(&refresh) && current - last_discovery_attempt >= 5000) {
                last_discovery_attempt = current;
                atomic_store(&refresh, false);
                if (!discovery()) atomic_store(&refresh, true);
                air_force = true;
            }
            if (current >= next_air_poll) {
                next_air_poll = current + 10000;
                gateway_mibeacon_publish(s_rt->gateway_id, air_force, retained);
                for (unsigned i = 0; i < LUMA_AIR_MAX; ++i) {
                    gateway_air_t shared;
                    if (gateway_air_shared_snapshot(i, &shared)) {
                        if (air_force || !s_rt->last_shared_published[i] ||
                            gateway_air_telemetry_changed(&shared, &s_rt->last_shared_state[i], true, true) ||
                            current - s_rt->last_shared_sent[i] >= GATEWAY_AIR_SHARED_HEARTBEAT_MS) {
                            if (publish_shared_air(&shared)) {
                                s_rt->last_shared_sent[i] = current;
                                s_rt->last_shared_state[i] = shared;
                                s_rt->last_shared_published[i] = true;
                            }
                        }
                    } else {
                        s_rt->last_shared_published[i] = false;
                    }
                    gateway_air_t air;
                    bool online;
                    if (!gateway_air_telemetry_snapshot(i, &air, &online)) continue;
                    char payload[160];
                    format_air_telemetry(&air, online, payload);
                    bool important_change = s_rt->last_air_published[i] &&
                        gateway_air_telemetry_changed(&air, &s_rt->last_air_state[i], online, s_rt->last_air_online[i]);
                    if (!air_force && s_rt->last_air_published[i] && !important_change &&
                        current - s_rt->last_air_sent[i] < GATEWAY_AIR_HA_HEARTBEAT_MS)
                        continue;
                    if (publish_air_telemetry(&air, online, payload)) {
                        s_rt->last_air_sent[i] = current;
                        s_rt->last_air_state[i] = air;
                        s_rt->last_air_online[i] = online;
                        s_rt->last_air_published[i] = true;
                    }
                }
                air_force = false;
            }
        }
    }
}

static void relay_task(void *unused)
{
    (void)unused;
    gw_button_event_t event;
    uint64_t last_scan_sample_ms = now_ms();
    unsigned registry_revision = gateway_registry_revision();
    for (;;) {
        unsigned changed = gateway_registry_revision();
        if (changed != registry_revision) { registry_revision = changed; atomic_store(&refresh, true); }
        scan_update();
        uint64_t sample_ms = now_ms();
        uint32_t dt = sample_ms > last_scan_sample_ms && sample_ms - last_scan_sample_ms <= 1000
            ? (uint32_t)(sample_ms - last_scan_sample_ms) : 0;
        last_scan_sample_ms = sample_ms;
        if (!atomic_load(&ble_ready)) atomic_fetch_add(&scan_ble_paused_ms, dt);
        else if (gateway_manager_scan_blocked()) atomic_fetch_add(&scan_manager_paused_ms, dt);
        else if (ble_gap_disc_active()) atomic_fetch_add(&scan_active_ms, dt);
        if (xQueueReceive(s_rt->events, &event, pdMS_TO_TICKS(250)) == pdTRUE) publish_button(&event);
        else if (atomic_load(&ble_ready)) gateway_mibeacon_poll_tick();
        atomic_store(&relay_stack_free_min, uxTaskGetStackHighWaterMark(NULL));
    }
}

/* --- Unified Config / Role / Wi-Fi / MQTT / Online OTA endpoints on Gateway HTTP --- */
static esp_err_t send_json_obj(httpd_req_t *r, cJSON *j)
{
    if (!j) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    char *text = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!text) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(r, text);
    cJSON_free(text);
    return e;
}

static bool read_req_json(httpd_req_t *r, cJSON **out, size_t max_len)
{
    if (r->content_len <= 0 || (size_t)r->content_len >= max_len) return false;
    char *buf = malloc((size_t)r->content_len + 1);
    if (!buf) return false;
    size_t got = 0;
    while (got < (size_t)r->content_len) {
        int n = httpd_req_recv(r, buf + got, (int)((size_t)r->content_len - got));
        if (n <= 0) { free(buf); return false; }
        got += (size_t)n;
    }
    buf[got] = '\0';
    *out = cJSON_ParseWithLength(buf, got);
    memset(buf, 0, got);
    free(buf);
    return *out != NULL;
}

static esp_err_t gw_config_get(httpd_req_t *r)
{
    if (!gateway_manager_allowed(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "lan_only");
    cJSON *j = cJSON_CreateObject();
    if (!j) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    cJSON_AddStringToObject(j, "version", esp_app_get_description()->version);
    cJSON_AddBoolToObject(j, "gateway_mode", true);
    cJSON_AddStringToObject(j, "device_name", s_rt->cfg.device_name);
    cJSON_AddStringToObject(j, "wifi_ssid", s_rt->cfg.wifi_ssid);
    cJSON_AddBoolToObject(j, "wifi_password_saved", s_rt->cfg.wifi_password[0] != '\0');
    cJSON_AddStringToObject(j, "mqtt_host", s_rt->cfg.mqtt_host);
    cJSON_AddNumberToObject(j, "mqtt_port", s_rt->cfg.mqtt_port ? s_rt->cfg.mqtt_port : 1883);
    cJSON_AddBoolToObject(j, "mqtt_tls", s_rt->cfg.mqtt_tls);
    cJSON_AddStringToObject(j, "mqtt_username", s_rt->cfg.mqtt_username);
    cJSON_AddBoolToObject(j, "mqtt_password_saved", s_rt->cfg.mqtt_password[0] != '\0');
    cJSON_AddBoolToObject(j, "charge_enabled", air_battery_charge_enabled());
    cJSON_AddStringToObject(j, "setup_ssid", air_network_ap_ssid());
    return send_json_obj(r, j);
}

static esp_err_t gw_role_post(httpd_req_t *r)
{
    if (!gateway_manager_allowed(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "lan_only");
    cJSON *doc = NULL;
    if (!read_req_json(r, &doc, 256)) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid json");
    const cJSON *gm = cJSON_GetObjectItemCaseSensitive(doc, "gateway_mode");
    if (!cJSON_IsBool(gm)) { cJSON_Delete(doc); return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "gateway_mode boolean required"); }
    bool next_role = cJSON_IsTrue(gm);
    cJSON_Delete(doc);
    if (air_config_save_role(next_role) != ESP_OK)
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "role save failed");
    s_rt->cfg.gateway_mode = next_role;
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    httpd_resp_sendstr(r, next_role ? "{\"ok\":true,\"gateway_mode\":true,\"restarting\":true}"
                                    : "{\"ok\":true,\"gateway_mode\":false,\"restarting\":true}");
    vTaskDelay(pdMS_TO_TICKS(350));
    esp_restart();
    return ESP_OK;
}

static esp_err_t gw_wifi_post(httpd_req_t *r)
{
    if (!gateway_manager_allowed(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "lan_only");
    cJSON *doc = NULL;
    if (!read_req_json(r, &doc, 512)) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid json");
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(doc, "ssid");
    const cJSON *pass = cJSON_GetObjectItemCaseSensitive(doc, "password");
    const cJSON *clear_pw = cJSON_GetObjectItemCaseSensitive(doc, "clear_password");
    if (!cJSON_IsString(ssid) || !ssid->valuestring[0] || strlen(ssid->valuestring) >= AIR_WIFI_SSID_CAP) {
        cJSON_Delete(doc);
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid ssid");
    }
    air_config_t next = s_rt->cfg;
    snprintf(next.wifi_ssid, sizeof(next.wifi_ssid), "%s", ssid->valuestring);
    if (cJSON_IsTrue(clear_pw)) next.wifi_password[0] = '\0';
    else if (cJSON_IsString(pass) && pass->valuestring[0]) {
        if (strlen(pass->valuestring) >= AIR_WIFI_PASSWORD_CAP) {
            cJSON_Delete(doc);
            return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "password too long");
        }
        snprintf(next.wifi_password, sizeof(next.wifi_password), "%s", pass->valuestring);
    }
    cJSON_Delete(doc);
    if (air_config_save(&next) != ESP_OK)
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "wifi save failed");
    s_rt->cfg = next;
    (void)air_network_configure_wifi(&s_rt->cfg);
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    return httpd_resp_sendstr(r, "{\"ok\":true}");
}

static esp_err_t gw_wifi_scan_post(httpd_req_t *r)
{
    if (!gateway_manager_allowed(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "lan_only");
    (void)air_network_scan_request();
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    return httpd_resp_sendstr(r, "{\"ok\":true}");
}

static esp_err_t gw_wifi_scan_get(httpd_req_t *r)
{
    if (!gateway_manager_allowed(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "lan_only");
    air_wifi_scan_result_t res = {0};
    air_network_scan_result(&res);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "scanning", res.state == AIR_WIFI_SCAN_QUEUED || res.state == AIR_WIFI_SCAN_RUNNING);
    cJSON *arr = cJSON_AddArrayToObject(j, "networks");
    for (unsigned i = 0; i < res.count; ++i) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "ssid", res.networks[i].ssid);
        cJSON_AddNumberToObject(it, "rssi", res.networks[i].rssi);
        cJSON_AddBoolToObject(it, "open", !res.networks[i].secured);
        cJSON_AddItemToArray(arr, it);
    }
    return send_json_obj(r, j);
}

static esp_err_t gw_mqtt_post(httpd_req_t *r)
{
    if (!gateway_manager_allowed(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "lan_only");
    cJSON *doc = NULL;
    if (!read_req_json(r, &doc, 768)) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid json");
    const cJSON *host = cJSON_GetObjectItemCaseSensitive(doc, "host");
    const cJSON *port = cJSON_GetObjectItemCaseSensitive(doc, "port");
    const cJSON *tls = cJSON_GetObjectItemCaseSensitive(doc, "tls");
    const cJSON *user = cJSON_GetObjectItemCaseSensitive(doc, "username");
    const cJSON *pass = cJSON_GetObjectItemCaseSensitive(doc, "password");
    air_config_t next = s_rt->cfg;
    if (cJSON_IsString(host)) snprintf(next.mqtt_host, sizeof(next.mqtt_host), "%s", host->valuestring);
    if (cJSON_IsNumber(port) && port->valueint >= 1 && port->valueint <= 65535) next.mqtt_port = (uint16_t)port->valueint;
    if (cJSON_IsBool(tls)) next.mqtt_tls = cJSON_IsTrue(tls);
    if (cJSON_IsString(user)) snprintf(next.mqtt_username, sizeof(next.mqtt_username), "%s", user->valuestring);
    if (cJSON_IsString(pass) && pass->valuestring[0]) snprintf(next.mqtt_password, sizeof(next.mqtt_password), "%s", pass->valuestring);
    cJSON_Delete(doc);
    if (air_config_save(&next) != ESP_OK)
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "mqtt save failed");
    s_rt->cfg = next;
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    httpd_resp_sendstr(r, "{\"ok\":true,\"restarting\":true}");
    vTaskDelay(pdMS_TO_TICKS(350));
    esp_restart();
    return ESP_OK;
}

static esp_err_t gw_power_post(httpd_req_t *r)
{
    if (!gateway_manager_allowed(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "lan_only");
    cJSON *doc = NULL;
    if (!read_req_json(r, &doc, 256)) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid json");
    const cJSON *chg = cJSON_GetObjectItemCaseSensitive(doc, "charge_enabled");
    if (cJSON_IsBool(chg)) {
        s_rt->cfg.charge_enabled = cJSON_IsTrue(chg);
        (void)air_battery_set_charge(s_rt->cfg.charge_enabled);
        (void)air_config_save(&s_rt->cfg);
    }
    cJSON_Delete(doc);
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    return httpd_resp_sendstr(r, "{\"ok\":true}");
}

static esp_err_t gw_ota_check_post(httpd_req_t *r)
{
    if (!gateway_manager_allowed(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "lan_only");
    air_ota_check_result_t res = {0};
    (void)air_ota_online_check(&res);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "ok", res.ok);
    cJSON_AddBoolToObject(j, "update_available", res.update_available);
    cJSON_AddStringToObject(j, "current_version", res.current_version);
    cJSON_AddStringToObject(j, "latest_version", res.latest_version);
    cJSON_AddStringToObject(j, "notes", res.notes);
    cJSON_AddNumberToObject(j, "size", res.size);
    cJSON_AddStringToObject(j, "error", res.error);
    return send_json_obj(r, j);
}

static esp_err_t gw_ota_online_post(httpd_req_t *r)
{
    if (!gateway_manager_allowed(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "lan_only");
    char err[128] = {0};
    if (air_ota_online_start(err, sizeof(err)) != ESP_OK) {
        cJSON *j = cJSON_CreateObject();
        cJSON_AddBoolToObject(j, "ok", false);
        cJSON_AddStringToObject(j, "error", err[0] ? err : "无法启动在线更新");
        httpd_resp_set_status(r, "400 Bad Request");
        return send_json_obj(r, j);
    }
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    return httpd_resp_sendstr(r, "{\"ok\":true,\"started\":true}");
}

/* gw_usb_poll_line runs inside sensor_loop on main task to save a 3 KiB stack */

void air_gateway_run(air_config_t *cfg)
{
    s_rt = calloc(1, sizeof(gw_rt_t));
    assert(s_rt);
    s_rt->cfg = *cfg;
    s_rt->boot_id = esp_random();

    /* Hold NO_LIGHT_SLEEP so continuous BLE scanning and MQTT relay never stall */
    esp_pm_lock_handle_t pm_lock = NULL;
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "gateway", &pm_lock) == ESP_OK && pm_lock)
        esp_pm_lock_acquire(pm_lock);

    /* Keep battery protection active on battery-equipped Air PCBs */
    (void)air_battery_start(s_rt->cfg.charge_enabled);

    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    snprintf(s_rt->gateway_id, sizeof(s_rt->gateway_id), "%02x%02x%02x", mac[3], mac[4], mac[5]);
    snprintf(s_rt->client_id, sizeof(s_rt->client_id), "luma_gateway_%s", s_rt->gateway_id);
    snprintf(s_rt->availability, sizeof(s_rt->availability), "luma/gateway/%s/availability", s_rt->gateway_id);

    gateway_led_init();
    air_ota_online_init();

    ESP_LOGW(TAG, "Starting unified Luma BLE Gateway %s (%s) heap=%lu",
             s_rt->gateway_id, esp_app_get_description()->version,
             (unsigned long)esp_get_free_heap_size());

    s_rt->events = xQueueCreate(16, sizeof(gw_button_event_t));
    assert(s_rt->events);

    /* Reuse unified air_network (supports STA + LumaAir-* SoftAP provisioning) */
    ESP_ERROR_CHECK(air_network_start(&s_rt->cfg));

    gateway_local_init();
    (void)gateway_mibeacon_init();
    (void)air_offline_init();
    gateway_actions_init();
    gateway_manager_init(gateway_air_defaults, GATEWAY_DEFAULT_AIR_COUNT);

    /* Mount unified config / role / Wi-Fi / MQTT / Online OTA endpoints */
    httpd_handle_t server = gateway_manager_httpd();
    if (server) {
        const httpd_uri_t extra[] = {
            {.uri = "/api/config", .method = HTTP_GET, .handler = gw_config_get},
            {.uri = "/api/config/role", .method = HTTP_POST, .handler = gw_role_post},
            {.uri = "/api/config/wifi", .method = HTTP_POST, .handler = gw_wifi_post},
            {.uri = "/api/wifi/scan", .method = HTTP_POST, .handler = gw_wifi_scan_post},
            {.uri = "/api/wifi/scan", .method = HTTP_GET, .handler = gw_wifi_scan_get},
            {.uri = "/api/config/mqtt", .method = HTTP_POST, .handler = gw_mqtt_post},
            {.uri = "/api/config/power", .method = HTTP_POST, .handler = gw_power_post},
            {.uri = "/api/ota/check", .method = HTTP_POST, .handler = gw_ota_check_post},
            {.uri = "/api/ota/online", .method = HTTP_POST, .handler = gw_ota_online_post},
        };
        for (unsigned i = 0; i < sizeof(extra) / sizeof(extra[0]); ++i)
            ESP_ERROR_CHECK(httpd_register_uri_handler(server, &extra[i]));
    }

    ESP_ERROR_CHECK(gateway_air_board_start(s_rt->gateway_id, board_key_event));

    /* Start NimBLE in Central/Observer role for continuous BLE gateway scanning */
    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.sync_cb = ble_sync;
    ble_hs_cfg.reset_cb = ble_reset;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_store_config_init();
    nimble_port_freertos_init(ble_task);

    usb_serial_jtag_driver_config_t usb_cfg = {.tx_buffer_size = 512, .rx_buffer_size = 512};
    bool usb_ready = usb_serial_jtag_driver_install(&usb_cfg) == ESP_OK;
    if (usb_ready) usb_serial_jtag_vfs_use_driver();

    assert(xTaskCreate(relay_task, "gateway_relay", 8192, NULL, 5, NULL) == pdPASS);
    assert(xTaskCreate(action_sync_task, "action_sync", 4608, NULL, 3, NULL) == pdPASS);
    assert(xTaskCreate(sensor_task, "gateway_sensor", 6144, usb_ready ? (void *)1 : NULL, 3, NULL) == pdPASS);
    /* Returning from app_main() frees the 3.5 KiB main task stack back to heap! */
}
