#ifdef AIR_BLE_HOST_TEST
#include "../tools/test_ble_sdk.h"
#else
#include "air_ble.h"
#include "air_ble_control.h"
#include "luma_ble_config.h"
#include "air_event.h"
#include "air_led.h"
#include "air_bthome.h"

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#endif

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

void ble_store_config_init(void);

static const char *TAG = "air_ble";
typedef struct { unsigned key; air_key_gesture_t gesture; uint32_t feedback; air_event_t identity; } key_event_t;
static QueueHandle_t s_events;
static SemaphoreHandle_t s_done;
static atomic_bool s_ready;
/* Host synchronization is asynchronous. A reset or unsynced host must never
   cause another caller to replace the queues of an existing BLE task. */
static atomic_int s_start_state; /* 0: stopped, 1: initializing, 2: started */
static portMUX_TYPE s_address_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_address[18];
static atomic_uint s_broadcasts, s_failed;
static atomic_int s_completion_reason;
static uint8_t s_addr_type;
static atomic_bool s_button_active;
static portMUX_TYPE s_telemetry_lock = portMUX_INITIALIZER_UNLOCKED;
static air_ble_telemetry_t s_telemetry = {.battery = 0xFF, .mode = LUMA_MODE_LOW_POWER, .wifi = LUMA_WIFI_OFF};
static void status_advertise(void);

static air_ble_telemetry_t telemetry_snapshot(void)
{
    air_ble_telemetry_t telemetry;
    portENTER_CRITICAL(&s_telemetry_lock);
    telemetry = s_telemetry;
    portEXIT_CRITICAL(&s_telemetry_lock);
    return telemetry;
}

static uint32_t status_interval_ms(air_ble_telemetry_t telemetry)
{
    /* BLE status also carries the connectable control service used for a
       remote Wi-Fi wake. Keep discovery fast during USB or active Wi-Fi
       management, but advertise only every 10 s in battery standby in BOTH
       radio modes. The gateway must allow >30 s before declaring offline. */
    return (telemetry.flags & LUMA_TELEMETRY_FLAG_USB) ||
           telemetry.wifi != LUMA_WIFI_OFF ? 2000u : 10000u;
}

static void on_reset(int reason)
{
    atomic_store(&s_ready, false);
    atomic_store(&s_completion_reason, -1);
    if (s_done) xSemaphoreGive(s_done);
    ESP_LOGW(TAG, "BLE host reset: %d", reason);
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (!rc) rc = ble_hs_id_infer_auto(0, &s_addr_type);
    uint8_t address[6];
    if (!rc) rc = ble_hs_id_copy_addr(s_addr_type, address, NULL);
    if (!rc) {
        char text[18];
        snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X",
                 address[5], address[4], address[3], address[2], address[1], address[0]);
        portENTER_CRITICAL(&s_address_lock);
        memcpy(s_address, text, sizeof(s_address));
        portEXIT_CRITICAL(&s_address_lock);
    }
    atomic_store(&s_ready, rc == 0);
    ESP_LOGI(TAG, "host sync rc=%d heap=%lu largest=%lu", rc,
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_8BIT),
        (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (rc) ESP_LOGE(TAG, "BLE address unavailable: %d", rc);
    else status_advertise();
}

static void host_task(void *unused)
{
    (void)unused;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static int on_gap(struct ble_gap_event *event, void *button)
{
    air_ble_control_gap(event);
    if (event->type == BLE_GAP_EVENT_ADV_COMPLETE) {
        if (button) {
            atomic_store(&s_completion_reason, event->adv_complete.reason);
            xSemaphoreGive(s_done);
        } else status_advertise(); /* the payload is rebuilt with fresh telemetry */
    }
    if (event->type == BLE_GAP_EVENT_DISCONNECT ||
        (event->type == BLE_GAP_EVENT_CONNECT && event->connect.status))status_advertise();
    return 0;
}

/* The status advertisement is what the gateway discovers the device by, in both
   radio modes, so it carries the identity, the battery and the transport state
   instead of a routing marker for the deleted configuration service. */
static void status_advertise(void)
{
    if (!air_event_accepting() || !air_ble_ready() || atomic_load(&s_button_active) ||
        !air_ble_control_advertising_allowed() || ble_gap_adv_active()) return;
    air_ble_telemetry_t telemetry = telemetry_snapshot();
    uint8_t data[31];
    unsigned n = 0;
    data[n++] = 2; data[n++] = 0x01; data[n++] = 0x06; /* general discoverable, no BR/EDR */
    data[n++] = 1 + 2 + LUMA_TELEMETRY_BYTES;
    data[n++] = 0xFF; /* manufacturer specific data */
    data[n++] = LUMA_TELEMETRY_COMPANY_ID & 0xFF;
    data[n++] = (LUMA_TELEMETRY_COMPANY_ID >> 8) & 0xFF;
    data[n++] = LUMA_TELEMETRY_VERSION;
    data[n++] = telemetry.battery;
    data[n++] = telemetry.mode;
    data[n++] = telemetry.wifi;
    memcpy(data + n, telemetry.ip, 4); n += 4;
    data[n++] = telemetry.flags;
    data[n++] = 0; /* reserved */
    char name[9];air_ble_control_name(name);
    data[n++] = 9; data[n++] = 0x09; memcpy(data + n, name, 8); n += 8;
    uint32_t interval_ms = status_interval_ms(telemetry);
    uint16_t interval_units = (uint16_t)(interval_ms * 8u / 5u); /* 0.625 ms */
    struct ble_gap_adv_params p={.conn_mode=BLE_GAP_CONN_MODE_UND,.disc_mode=BLE_GAP_DISC_MODE_GEN,
        .itvl_min=interval_units,.itvl_max=interval_units};
    /* A running advertisement keeps whatever payload it was given, so the
       telemetry (battery, radio mode, management address) would freeze at
       boot. Let it lapse and rebuild instead of rewriting under an active
       advertiser. */
    if(ble_gap_adv_active())return;
    int rc=ble_gap_adv_set_data(data,n);
    if(!rc)rc=ble_gap_adv_start(s_addr_type,NULL,(int32_t)(interval_ms * 2u),&p,on_gap,NULL);
    if(rc && rc!=BLE_HS_EALREADY)ESP_LOGW(TAG,"status advertisement failed: %d",rc);
}

static void event_task(void *unused)
{
    (void)unused;
    uint8_t packet_id = (uint8_t)esp_random();
    key_event_t event;
    for (;;) {
        /* Queue insertion still wakes this task immediately for a key. This
           timeout only retries status advertising after an idle failure. */
        uint32_t retry_ms = status_interval_ms(telemetry_snapshot());
        if (xQueueReceive(s_events, &event, pdMS_TO_TICKS(retry_ms)) != pdTRUE) {status_advertise();continue;}
        if (!atomic_load(&s_ready) || !air_event_current(&event.identity)) { atomic_fetch_add(&s_failed, 1); air_led_finish(event.feedback, AIR_LED_RESULT_FAILED); continue; }
        atomic_store(&s_button_active,true);
        ble_gap_adv_stop();
        uint8_t data[26];
        air_bthome_packet(data, ++packet_id, event.key, event.gesture);
        const uint8_t name[] = {9, 0x09, 'L', 'u', 'm', 'a', ' ', 'A', 'i', 'r'};
        memcpy(data + 16, name, sizeof(name));
        struct ble_gap_adv_params params = {
            .conn_mode = BLE_GAP_CONN_MODE_NON,
            .disc_mode = BLE_GAP_DISC_MODE_GEN,
            .itvl_min = 160, .itvl_max = 160, /* 100 ms */
        };
        int rc = ble_gap_adv_set_data(data, sizeof(data));
        xSemaphoreTake(s_done, 0);
        atomic_store(&s_completion_reason, -1);
        if (!rc) rc = ble_gap_adv_start(s_addr_type, NULL, 700, &params, on_gap, (void*)1);
        if (rc) {
            atomic_fetch_add(&s_failed, 1);
            ESP_LOGW(TAG, "button broadcast failed: %d", rc);
            air_led_finish(event.feedback, AIR_LED_RESULT_FAILED);
            atomic_store(&s_button_active,false);status_advertise();
            continue;
        }
        /* Wait for the host, rather than guessing when the controller stopped. */
        if (xSemaphoreTake(s_done, pdMS_TO_TICKS(2000)) == pdTRUE && air_ble_ready() &&
            atomic_load(&s_completion_reason) == BLE_HS_ETIMEOUT) {
            atomic_fetch_add(&s_broadcasts, 1);
            air_led_finish(event.feedback, AIR_LED_RESULT_SENT);
        } else {
            atomic_fetch_add(&s_failed, 1);
            ble_gap_adv_stop();
            air_led_finish(event.feedback, AIR_LED_RESULT_UNCERTAIN);
        }
        atomic_store(&s_button_active,false);status_advertise();
    }
}

esp_err_t air_ble_start(void)
{
    int expected = 0;
    if (!atomic_compare_exchange_strong(&s_start_state, &expected, 1))
        return expected == 2 ? ESP_OK : ESP_ERR_INVALID_STATE;
    esp_err_t err = ESP_ERR_NO_MEM;
    s_events = xQueueCreate(12, sizeof(key_event_t));
    if (!s_events) goto failed;
    s_done = xSemaphoreCreateBinary();
    if (!s_done) goto failed;
    err = nimble_port_init();
    ESP_LOGI(TAG, "port init=%s heap=%lu largest=%lu", esp_err_to_name(err),
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_8BIT),
        (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (err != ESP_OK) goto failed;
    err=air_ble_control_init();
    if(err!=ESP_OK){nimble_port_deinit();goto failed;}
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_store_config_init();
    if (xTaskCreate(event_task, "ble_keys", 3072, NULL, 5, NULL) != pdPASS) {
        nimble_port_deinit();
        err = ESP_ERR_NO_MEM;
        goto failed;
    }
    nimble_port_freertos_init(host_task);
    atomic_store(&s_start_state, 2);
    return ESP_OK;
failed:
    if (s_events) { vQueueDelete(s_events); s_events = NULL; }
    if (s_done) { vSemaphoreDelete(s_done); s_done = NULL; }
    atomic_store(&s_start_state, 0);
    return err;
}

bool air_ble_ready(void) { return atomic_load(&s_ready); }
bool air_ble_started(void) { return atomic_load(&s_start_state) == 2; }

void air_ble_set_telemetry(const air_ble_telemetry_t *telemetry)
{
    if (!telemetry) return;
    portENTER_CRITICAL(&s_telemetry_lock);
    s_telemetry = *telemetry;
    portEXIT_CRITICAL(&s_telemetry_lock);
}

void air_ble_address(char *out, size_t size)
{
    if (!out || !size) return;
    char address[sizeof(s_address)];
    portENTER_CRITICAL(&s_address_lock);
    memcpy(address, s_address, sizeof(address));
    portEXIT_CRITICAL(&s_address_lock);
    snprintf(out, size, "%s", address);
}

unsigned air_ble_broadcasts(void) { return atomic_load(&s_broadcasts); }
unsigned air_ble_failures(void) { return atomic_load(&s_failed); }

bool air_ble_queue_key(unsigned key, air_key_gesture_t gesture, uint32_t feedback)
{
    if (key >= 3 || !s_events || !air_ble_ready()) return false;
    key_event_t event = {.key = key, .gesture = gesture, .feedback = feedback, .identity = air_event_new()};
    return xQueueSend(s_events, &event, 0) == pdTRUE;
}
