#include "air_mqtt.h"
#include "air_event.h"
#include "air_evtlog.h"
#include "air_ha.h"
#include "air_battery.h"
#include "air_battery_mqtt.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

#include "air_network.h"
#include "air_led.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_random.h"
#include "mqtt_client.h"

static portMUX_TYPE s_feedback_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_connection_generation;
typedef struct { int key; air_key_gesture_t gesture; uint32_t feedback, generation; air_event_t identity; } mqtt_key_t;
static QueueHandle_t s_keys;
static void key_worker(void *unused);

static const char *TAG = "air_mqtt";
static esp_mqtt_client_handle_t s_client;
static bool s_connected;
static bool s_waiting_time_logged;
static const char *s_state = "idle";
static char s_event_topic[64];
static char s_availability_topic[64];
static char s_client_id[32];
static char s_telemetry_topic[64];
static atomic_bool s_discovery_requested, s_telemetry_requested, s_availability_requested;
static unsigned s_discovery_cursor = 9u + AIR_BATT_MQTT_SENSOR_COUNT;
static int64_t s_discovery_retry_at, s_telemetry_retry_at;
static bool s_telemetry_force;
static bool s_availability_pending;
static int64_t s_availability_retry_at;
static air_batt_mqtt_report_t s_battery_report;

/* Reconnect policy. A TLS attempt is not free: on the first article one that
   fails takes about 1.5 s of work, and retrying it every three seconds starved
   the whole device - HTTP went from ~30 ms to 5-12 s and half the pings were
   lost. So: exponential backoff with jitter, and after a few consecutive
   failures rebuild the client entirely, because esp_mqtt_client_reconnect()
   does not recover from every transport failure. The first article sat wedged
   in that loop for an hour until a reboot. */
#define AIR_MQTT_RETRY_BASE_MS 1000
#define AIR_MQTT_RETRY_MAX_MS 60000
#define AIR_MQTT_RETRY_FACTOR 2
#define AIR_MQTT_CONNECT_GRACE_MS 10000
/* When HA actions travel over DIRECT/HA, broker telemetry is optional.
   An unreachable broker must not contend with time-sensitive key HTTP work
   every few seconds on the C3's limited heap. */
#define AIR_MQTT_OPTIONAL_RETRY_MIN_MS 30000
/* Consecutive failed attempts after which the client is destroyed and built
   again instead of being nudged with reconnect(). */
#define AIR_MQTT_REBUILD_AFTER 3

static int64_t s_retry_at;
/* esp_mqtt_client_start/reconnect are asynchronous. The next 500-ms poll
   must not issue another reconnect while TLS is still handshaking: doing so
   multiplies peak mbedTLS allocations and can starve the DIRECT/HTTP route. */
static int64_t s_connect_deadline;
static uint32_t s_retry_delay_ms;
static uint32_t s_retry_failures;

static int64_t mqtt_next_retry(void)
{
    uint32_t delay = s_retry_delay_ms;
    delay = delay ? delay * AIR_MQTT_RETRY_FACTOR : AIR_MQTT_RETRY_BASE_MS;
    if (delay > AIR_MQTT_RETRY_MAX_MS) delay = AIR_MQTT_RETRY_MAX_MS;
    s_retry_delay_ms = delay;
    if (air_ha_route() != AIR_ROUTE_MQTT && delay < AIR_MQTT_OPTIONAL_RETRY_MIN_MS)
        delay = AIR_MQTT_OPTIONAL_RETRY_MIN_MS;
    /* Jitter so a fleet of devices does not retry in lockstep. */
    uint32_t spread = delay / 5;
    if (spread) delay += esp_random() % (2 * spread) - spread;
    return esp_timer_get_time() + (int64_t)delay * 1000;
}

static void publish_discovery(void)
{
    /* The 4 KiB outbox cannot hold all key and battery discoveries at once.
       The main poll sends one at a time, retaining failed items for retry. */
    atomic_store(&s_discovery_requested, true);
    atomic_store(&s_telemetry_requested, true);
    atomic_store(&s_availability_requested, true);
}

static char *s_mqtt_scratch;
static void publish_connected(int64_t now)
{
    /* Lazily allocate scratch once when remote MQTT actually connects. */
    if (!s_mqtt_scratch) {
        s_mqtt_scratch = malloc(112 + 896);
        if (!s_mqtt_scratch) return;
    }
    char *topic = s_mqtt_scratch;
    char *payload = s_mqtt_scratch + 112;
    const size_t topic_cap = 112;
    const size_t payload_cap = 896;
    (void)topic_cap;
    if (atomic_exchange(&s_availability_requested, false)) s_availability_pending = true;
    if (s_availability_pending) {
        if (now < s_availability_retry_at) return;
        if (esp_mqtt_client_enqueue(s_client, s_availability_topic, "online", 0, 1, 1, true) < 0) {
            s_availability_retry_at = now + 5000000;
            return;
        }
        s_availability_pending = false;
    }
    if (atomic_exchange(&s_telemetry_requested, false)) s_telemetry_force = true;
    air_batt_status_t batt;
    air_battery_get(&batt);
    air_batt_mqtt_sample_t sample = {batt.percent, batt.mv_smooth, batt.state};
    uint64_t now_ms = (uint64_t)(now / 1000);
    if (now >= s_telemetry_retry_at &&
        air_batt_mqtt_due(&s_battery_report, sample, now_ms, s_telemetry_force)) {
        int len = air_batt_mqtt_payload(sample, payload, payload_cap);
        if (len > 0 && esp_mqtt_client_enqueue(s_client, s_telemetry_topic, payload, len, 1, 1, true) >= 0) {
            air_batt_mqtt_sent(&s_battery_report, sample, now_ms);
            s_telemetry_force = false;
        } else s_telemetry_retry_at = now + 5000000;
    }
    /* Finish an interrupted batch before starting a requested refresh. Short
       Wi-Fi sessions must make progress to the battery sensors; a HA restart
       during the batch still gets a complete refresh on the following pass. */
    if (s_discovery_cursor >= 9u + AIR_BATT_MQTT_SENSOR_COUNT &&
        atomic_exchange(&s_discovery_requested, false)) {
        s_discovery_cursor = 0;
        s_discovery_retry_at = 0;
    }
    if (s_discovery_cursor >= 9u + AIR_BATT_MQTT_SENSOR_COUNT || now < s_discovery_retry_at) return;
    const char *id = air_network_device_id();
    int topic_len = 0, payload_len;
    int retain = 0;
    if (s_discovery_cursor < 9) {
        int key = (int)(s_discovery_cursor / 3) + 1;
        static const struct { const char *action, *type; } k_gestures[] = {
            {"short", "button_short_press"}, {"long", "button_long_press"},
            {"double", "button_double_press"},
        };
        unsigned hold = s_discovery_cursor % 3;
        const char *action = k_gestures[hold].action;
        const char *type = k_gestures[hold].type;
        topic_len = snprintf(topic, topic_cap,
                "homeassistant/device_automation/luma_air_%s_key_%d_%s/config",
                id, key, action);
        payload_len = snprintf(payload, payload_cap,
                "{\"automation_type\":\"trigger\",\"type\":\"%s\","
                "\"subtype\":\"scene_%d\",\"payload\":\"key_%d_%s\","
                "\"value_template\":\"{{ value_json.action }}\",\"topic\":\"%s\",\"device\":{\"identifiers\":[\"luma_air_%s\"],"
                "\"name\":\"Luma Air %s\",\"manufacturer\":\"Luma\","
                "\"model\":\"Luma Air\"}}",
                type, key, key, action, s_event_topic, id, id);
    } else {
        payload_len = air_batt_mqtt_discovery(s_discovery_cursor - 9, id,
            esp_app_get_description()->version, topic, topic_cap, payload, payload_cap);
        if (payload_len > 0) topic_len = (int)strlen(topic);
        retain = 1;
    }
    if (topic_len <= 0 || (size_t)topic_len >= topic_cap || payload_len <= 0 ||
        (size_t)payload_len >= payload_cap ||
        esp_mqtt_client_enqueue(s_client, topic, payload, payload_len, 1, retain, true) < 0)
        s_discovery_retry_at = now + 5000000;
    else ++s_discovery_cursor;
}

static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    esp_mqtt_event_handle_t event = data;
    if (id == MQTT_EVENT_CONNECTED || id == MQTT_EVENT_DATA ||
        id == MQTT_EVENT_SUBSCRIBED || id == MQTT_EVENT_PUBLISHED)
        air_network_response_received();
    if (id == MQTT_EVENT_CONNECTED) {
        portENTER_CRITICAL(&s_feedback_lock);
        s_connected = true;
        ++s_connection_generation;
        portEXIT_CRITICAL(&s_feedback_lock);
        s_state = "connected";
        s_retry_delay_ms = 0;
        s_retry_failures = 0;
        ESP_LOGI(TAG, "broker connected");
        air_evtlog_record_dedup(60000u, AIR_EVT_CAT_NET, AIR_EVT_NET_MQTT_STATE, AIR_EVT_LVL_INFO,
                                0, 0, 1, 0, 0, 0, 0, "mqtt_conn");
        esp_mqtt_client_subscribe(s_client, "homeassistant/status", 0);
        publish_discovery();
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        portENTER_CRITICAL(&s_feedback_lock);
        s_connected = false;
        ++s_connection_generation;
        portEXIT_CRITICAL(&s_feedback_lock);
        if (strcmp(s_state, "connected") == 0) s_state = "disconnected";
        ESP_LOGW(TAG, "broker disconnected");
        air_evtlog_record_dedup(60000u, AIR_EVT_CAT_NET, AIR_EVT_NET_MQTT_STATE, AIR_EVT_LVL_WARN,
                                0, 0, 0, 0, 0, 0, 0, "mqtt_disc");
    } else if (id == MQTT_EVENT_DATA && event->topic_len == 20 &&
               memcmp(event->topic, "homeassistant/status", 20) == 0 &&
               event->data_len == 6 && memcmp(event->data, "online", 6) == 0) {
        publish_discovery();
    } else if (id == MQTT_EVENT_ERROR) {
        if (event->error_handle && event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            int code = event->error_handle->connect_return_code;
            s_state = code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED ||
                      code == MQTT_CONNECTION_REFUSE_BAD_USERNAME ? "auth_failed" : "refused";
        } else {
            s_state = "transport_error";
        }
        ESP_LOGW(TAG, "broker error: %s", s_state);
    }
}

void air_mqtt_poll(const air_config_t *config)
{
    /* MQTT is an action transport, not a prerequisite for DIRECT/HA.
       Starting an optional TLS client in those modes competes with HA's
       own TLS session and the management HTTP server on ESP32-C3. */
    if (air_ha_route() != AIR_ROUTE_MQTT) return;
    /* No attempt before the network is actually up: with the station down or
       suspended a TLS connect cannot succeed and would only burn the CPU. */
    if (!air_network_sta_connected() || air_network_suspended() ||
        !air_config_has_mqtt(config)) return;
    if (s_client) {
        if (s_connected) {
            /* Async telemetry does not renew user activity or wake suspended
               Wi-Fi, and never occupies the live key-command queue. */
            publish_connected(esp_timer_get_time());
            return;
        }
        int64_t now = esp_timer_get_time();
        if (now < s_retry_at || now < s_connect_deadline) return;
        ++s_retry_failures;
        if (s_retry_failures % AIR_MQTT_REBUILD_AFTER == 0) {
            ESP_LOGW(TAG, "reconnect failed %u times in a row, rebuilding the client",
                     (unsigned)s_retry_failures);
            s_state = "rebuilding";
            esp_mqtt_client_destroy(s_client);
            s_client = NULL;
            s_connect_deadline = 0;
            s_retry_at = mqtt_next_retry();
            return;
        }
        esp_err_t err = esp_mqtt_client_reconnect(s_client);
        s_state = "connecting";
        if (err != ESP_OK) ESP_LOGW(TAG, "reconnect request failed: %s", esp_err_to_name(err));
        else s_connect_deadline = now + (int64_t)AIR_MQTT_CONNECT_GRACE_MS * 1000;
        s_retry_at = mqtt_next_retry();
        return;
    }
    if (config->mqtt_tls && time(NULL) < 1704067200) {
        s_state = "waiting_time";
        if (!s_waiting_time_logged) ESP_LOGI(TAG, "waiting for network time before TLS");
        s_waiting_time_logged = true;
        return;
    }
    if (esp_timer_get_time() < s_retry_at) return; /* backing off after a failed build */
    const char *id = air_network_device_id();
    snprintf(s_event_topic, sizeof(s_event_topic), "luma/air/%s/event", id);
    snprintf(s_availability_topic, sizeof(s_availability_topic),
             "luma/air/%s/availability", id);
    snprintf(s_client_id, sizeof(s_client_id), "luma-air-%s", id);
    snprintf(s_telemetry_topic, sizeof(s_telemetry_topic), "luma/air/%s/telemetry", id);
    esp_mqtt_client_config_t mqtt = {
        .broker.address.hostname = config->mqtt_host,
        .broker.address.port = config->mqtt_port,
        .broker.address.transport = config->mqtt_tls ? MQTT_TRANSPORT_OVER_SSL : MQTT_TRANSPORT_OVER_TCP,
        .broker.verification.crt_bundle_attach = config->mqtt_tls ? esp_crt_bundle_attach : NULL,
        .credentials.client_id = s_client_id,
        .credentials.username = config->mqtt_username[0] ? config->mqtt_username : NULL,
        .credentials.authentication.password = config->mqtt_password[0] ? config->mqtt_password : NULL,
        .session.last_will.topic = s_availability_topic,
        .session.last_will.msg = "offline",
        .session.last_will.qos = 1,
        .session.last_will.retain = true,
        .session.keepalive = 30,
        .network.timeout_ms = 5000,
        .network.disable_auto_reconnect = true,
        .buffer.size = 2048,
        .outbox.limit = 4096,
    };
    if (!s_keys) {
        s_keys = xQueueCreate(8, sizeof(mqtt_key_t));
        if (!s_keys) return;
        if (xTaskCreate(key_worker, "mqtt_keys", 4096, NULL, 4, NULL) != pdPASS) {
            vQueueDelete(s_keys); s_keys = NULL; return;
        }
    }
    s_client = esp_mqtt_client_init(&mqtt);
    if (!s_client) {
        ESP_LOGE(TAG, "broker client init failed");
        s_retry_at = mqtt_next_retry();
        return;
    }
    esp_err_t err = esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event, NULL);
    s_state = "connecting";
    if (err == ESP_OK) err = esp_mqtt_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "broker client start failed: %s", esp_err_to_name(err));
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        s_connect_deadline = 0;
        s_retry_at = mqtt_next_retry();
    } else s_connect_deadline = esp_timer_get_time() +
                               (int64_t)AIR_MQTT_CONNECT_GRACE_MS * 1000;
}

void air_mqtt_pause(void)
{
    if (!s_client) return;
    s_connect_deadline = 0;
    portENTER_CRITICAL(&s_feedback_lock);
    s_connected = false;
    ++s_connection_generation;
    portEXIT_CRITICAL(&s_feedback_lock);
    s_state = "sleeping";
    /* Resume promptly when the radio comes back, with the backoff reset so a
       suspend/resume cycle is not treated as a broker failure. */
    s_retry_delay_ms = 0;
    s_retry_failures = 0;
    s_retry_at = 0;
    esp_mqtt_client_disconnect(s_client);
}

void air_mqtt_stop(void)
{
    if (!s_client) return;
    ESP_LOGI(TAG, "broker client stopped: action route does not use MQTT");
    portENTER_CRITICAL(&s_feedback_lock);
    s_connected = false;
    ++s_connection_generation;
    portEXIT_CRITICAL(&s_feedback_lock);
    esp_mqtt_client_stop(s_client);
    esp_mqtt_client_destroy(s_client);
    s_client = NULL;
    s_state = "disabled";
    s_connect_deadline = s_retry_at = 0;
    s_retry_delay_ms = s_retry_failures = 0;
}
bool air_mqtt_connected(void) { return s_connected && !air_network_suspended(); }
bool air_mqtt_started(void) { return s_client != NULL; }
const char *air_mqtt_event_topic(void) { return s_event_topic; }
const char *air_mqtt_state(void) { return s_state; }

static void key_worker(void *unused)
{
    mqtt_key_t event;
    for (;;) {
        if (xQueueReceive(s_keys, &event, portMAX_DELAY) != pdTRUE) continue;
        uint16_t trace = air_evtlog_trace_for_feedback(event.feedback);
        int16_t kg = (int16_t)((event.key + 1) * 10 + (int)event.gesture);
        portENTER_CRITICAL(&s_feedback_lock);
        bool current = s_connected && event.generation == s_connection_generation;
        portEXIT_CRITICAL(&s_feedback_lock);
        if (!current || !air_event_current(&event.identity) || air_ha_route() != AIR_ROUTE_MQTT) {
            air_led_finish(event.feedback, AIR_LED_RESULT_FAILED);
            air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE, AIR_EVT_LVL_WARN,
                              trace, 0, kg, (int16_t)(AIR_ROUTE_MQTT * 100 + AIR_LED_RESULT_FAILED),
                              0, 0, 0, !current ? AIR_ACT_RES_WIFI_OFFLINE : AIR_ACT_RES_EXPIRED,
                              "mqtt_skip");
            air_network_work_end();
            continue;
        }
        char *payload = malloc(1500);
        char *actions = malloc(AIR_HA_PROGRAM_CAP + 128);
        if (!payload || !actions) {
            free(payload); free(actions);
            air_led_finish(event.feedback, AIR_LED_RESULT_FAILED);
            air_network_work_end();
            continue;
        }
        if (!air_ha_action_list(event.key, event.gesture, actions, AIR_HA_PROGRAM_CAP + 128)) {
            free(payload); free(actions);
            air_led_finish(event.feedback, AIR_LED_RESULT_FAILED);
            air_network_work_end();
            continue;
        }
        int len = snprintf(payload, 1500,
            "{\"action\":\"key_%d_%s\",\"event_id\":\"%s\",\"expires_at\":%lld,"
            "\"action_contract\":1,\"actions_revision\":\"%08lx\",\"actions\":%s}",
            event.key + 1,
            event.gesture == AIR_KEY_LONG ? "long" : event.gesture == AIR_KEY_DOUBLE ? "double" : "short",
            event.identity.id,
            (long long)event.identity.expires_at,
            (unsigned long)air_ha_actions_revision(), actions);
        /* Live commands use QoS 0, no retained data and no reconnect outbox replay.
           HA verifies expiry and event identity. A socket write is not a target ACK. */
        int result = len > 0 && len < 1500
            ? esp_mqtt_client_publish(s_client, s_event_topic, payload, len, 0, 0) : -1;
        free(payload); free(actions);
        air_led_result_t led_res = result < 0 ? AIR_LED_RESULT_UNCERTAIN : AIR_LED_RESULT_SENT;
        air_led_finish(event.feedback, led_res);
        air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE,
                          result < 0 ? AIR_EVT_LVL_ERR : AIR_EVT_LVL_INFO,
                          trace, 0, kg, (int16_t)(AIR_ROUTE_MQTT * 100 + (int)led_res),
                          result < 0 ? result : 0, 0, 0,
                          result < 0 ? AIR_ACT_RES_DELIVERY_FAIL : AIR_ACT_RES_OK,
                          result < 0 ? "mqtt_pub_err" : "mqtt_pub_ok");
        air_network_work_end();
    }
}

bool air_mqtt_publish_key(int key_index, air_key_gesture_t gesture, uint32_t feedback)
{
    if (!s_client || !s_keys || key_index < 0 || key_index > 2) return false;
    mqtt_key_t event = {.key = key_index, .gesture = gesture, .feedback = feedback,
        .identity = air_event_new()};
    if (!event.identity.expires_at) { s_state = "waiting_time"; return false; }
    portENTER_CRITICAL(&s_feedback_lock);
    bool connected = s_connected;
    event.generation = s_connection_generation;
    portEXIT_CRITICAL(&s_feedback_lock);
    if (!connected || !air_network_work_begin()) return false;
    bool queued = xQueueSend(s_keys, &event, 0) == pdTRUE;
    if (!queued) air_network_work_end();
    return queued;
}
