#include "gateway_manager.h"
#include <stdatomic.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "lwip/sockets.h"
#include "gateway_protocol.h"
#include "gateway_lan.h"
#include "gateway_local.h"
#include "gateway_actions.h"
#include "gateway_led.h"
#include "gateway_ota.h"
#include "air_offline_http.h"
#include "gateway_mibeacon.h"
#include "gateway_mibeacon_core.h"
#include "gateway_health.h"
#if GATEWAY_AIR_BOARD
#include "gateway_air_board.h"
#endif

static const char *TAG = "manager";
static const ble_uuid128_t service = BLE_UUID128_INIT(LUMA_CONFIG_UUID_BYTES);
static const ble_uuid128_t request_uuid = BLE_UUID128_INIT(LUMA_REQUEST_UUID_BYTES);
static const ble_uuid128_t reply_uuid = BLE_UUID128_INIT(LUMA_REPLY_UUID_BYTES);
static const ble_uuid128_t sensor_service = BLE_UUID128_INIT(0xa6,0xa3,0x7d,0x99,0xf2,0x6f,0x1a,0x8a,0x0c,0x4b,0x0a,0x7a,0xb0,0xcc,0xe0,0xeb);
static const ble_uuid128_t sensor_measurement = BLE_UUID128_INIT(0xa6,0xa3,0x7d,0x99,0xf2,0x6f,0x1a,0x8a,0x0c,0x4b,0x0a,0x7a,0xc1,0xcc,0xe0,0xeb);
static const ble_uuid128_t sensor_battery = BLE_UUID128_INIT(0xa6,0xa3,0x7d,0x99,0xf2,0x6f,0x1a,0x8a,0x0c,0x4b,0x0a,0x7a,0xc4,0xcc,0xe0,0xeb);
#define DEVICES_BYTES (LUMA_AIR_MAX * sizeof(gateway_air_t))
static gateway_air_t *devices;
static gateway_log_t *log_ring;
static unsigned log_cursor, log_count;
/* Devices seen advertising, whether enrolled or not. */
typedef struct { uint8_t address[6]; char id[7]; int rssi; int64_t seen; uint8_t battery, mode, wifi, ip[4]; } found_t;
static found_t *found;
static httpd_handle_t s_httpd;
static SemaphoreHandle_t lock, done;
static QueueHandle_t queue;
static atomic_bool busy, ready;
static atomic_bool sensor_scan_allowed, backup_busy;
static atomic_uint control_stack_free_min;
static atomic_uint sensor_pause_started_ms, sensor_pause_max_ms, sensor_attempts;
static atomic_uint revision;
static uint8_t own_type;
static uint16_t conn = BLE_HS_CONN_HANDLE_NONE, svc_start, svc_end, write_handle, read_handle;
static uint16_t measurement_handle, battery_handle;
static bool sensor_job;
static uint8_t sensor_read_buffer[8], sensor_read_size;
static int result;
static unsigned active_generation;
static const char *stage = "idle";
static char read_buffer[96];
static uint8_t read_size;
static char job_result[96] = "{\"state\":\"idle\"}";

extern const uint8_t manager_html_gz_start[] asm("_binary_manager_html_gz_start");
extern const uint8_t manager_html_gz_end[] asm("_binary_manager_html_gz_end");

/* ---------------------------------------------------------------- discovery */

/* The status advertisement is the only discovery and telemetry source. Key
   events travel as BTHome service data, so the two never collide: this payload
   is manufacturer specific data that only this gateway parses. */
static bool parse_status(const struct ble_gap_disc_desc *adv, char name[9], uint8_t payload[LUMA_TELEMETRY_BYTES])
{
    bool telemetry = false;
    for (unsigned i = 0; i < adv->length_data;) {
        unsigned length = adv->data[i];
        if (!length || i + length >= adv->length_data) break;
        unsigned type = adv->data[i + 1];
        if (type == 0xFF && length >= 1 + 2 + LUMA_TELEMETRY_BYTES) {
            unsigned company = adv->data[i + 2] | ((unsigned)adv->data[i + 3] << 8);
            if (company == LUMA_TELEMETRY_COMPANY_ID) {
                memcpy(payload, adv->data + i + 4, LUMA_TELEMETRY_BYTES);
                telemetry = true;
            }
        } else if (type == 0x09 && length >= 2 && length <= 9 && !name[0]) {
            memcpy(name, adv->data + i + 2, length - 1);
        }
        i += length + 1;
    }
    return telemetry;
}

bool gateway_manager_is_status(const struct ble_gap_disc_desc *adv)
{
    char name[9] = {0};
    uint8_t payload[LUMA_TELEMETRY_BYTES];
    return parse_status(adv, name, payload);
}

static bool valid_id(const char *id)
{
    if (!id || strlen(id) != 6) return false;
    for (unsigned i = 0; i < 6; ++i)
        if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) return false;
    return true;
}

void gateway_manager_observe(const struct ble_gap_disc_desc *adv)
{
    if (adv->addr.type != BLE_ADDR_PUBLIC) return;
    char name[9] = {0};
    uint8_t payload[LUMA_TELEMETRY_BYTES] = {0};
    if (!parse_status(adv, name, payload)) return;
    if (name[0] != 'L' || name[1] != 'A' || !valid_id(name + 2)) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    unsigned index = LUMA_AIR_MAX;
    int64_t oldest = INT64_MAX;
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i) {
        if (!memcmp(found[i].address, adv->addr.val, 6)) { index = i; break; }
        if (found[i].seen < oldest) { oldest = found[i].seen; index = i; }
    }
    found_t *row = &found[index];
    memcpy(row->address, adv->addr.val, 6);
    memcpy(row->id, name + 2, 6); row->id[6] = 0;
    row->rssi = adv->rssi;
    row->seen = esp_timer_get_time();
    /* The Air sends the explicit unknown for the battery and biases the radio
       states by one, so zero stays free for "never advertised". */
    row->battery = payload[1];
    row->mode = payload[2] + 1;
    row->wifi = payload[3] + 1;
    memcpy(row->ip, payload + 4, 4);
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i) {
        if (strcmp(devices[i].air_id, row->id)) continue;
        devices[i].battery = row->battery;
        devices[i].mode = row->mode;
        devices[i].wifi = row->wifi;
        devices[i].rssi = row->rssi;
        memcpy(devices[i].ip, row->ip, 4);
        break;
    }
    xSemaphoreGive(lock);
}

/* ------------------------------------------------------------ control plane */

static void complete(int status) { result = status; xSemaphoreGive(done); }
static void drain(void) { while (xSemaphoreTake(done, 0) == pdTRUE) {} result = 0; }
static int wait_result(int rc, unsigned seconds)
{
    if (rc) return rc;
    if (xSemaphoreTake(done, pdMS_TO_TICKS(seconds * 1000)) != pdTRUE) return BLE_HS_ETIMEOUT;
    return result;
}
static int wait_result_ms(int rc, unsigned ms)
{
    if (rc) return rc;
    if (xSemaphoreTake(done, pdMS_TO_TICKS(ms)) != pdTRUE) return BLE_HS_ETIMEOUT;
    return result;
}
static bool current_callback(void *arg) { return (unsigned)(uintptr_t)arg == active_generation; }

static int gap(struct ble_gap_event *e, void *arg)
{
    if (!current_callback(arg)) return 0;
    if (e->type == BLE_GAP_EVENT_CONNECT) {
        if (e->connect.status) complete(e->connect.status);
        else { conn = e->connect.conn_handle; complete(0); }
    } else if (e->type == BLE_GAP_EVENT_DISCONNECT) {
        conn = BLE_HS_CONN_HANDLE_NONE;
        complete(BLE_HS_ENOTCONN);
    }
    return 0;
}
/* The control link carries one short command, so a write and a read at the
   default MTU are enough: no MTU exchange, no long write, no polling. */
static int svc_cb(uint16_t h, const struct ble_gatt_error *e, const struct ble_gatt_svc *s, void *arg)
{
    (void)h;
    if (!current_callback(arg)) return BLE_HS_ENOTCONN;
    if (!e->status && s) { svc_start = s->start_handle; svc_end = s->end_handle; return 0; }
    complete(e->status == BLE_HS_EDONE && svc_start ? 0 : (e->status ? e->status : BLE_HS_ENOENT));
    return 0;
}
static int chars_cb(uint16_t h, const struct ble_gatt_error *e, const struct ble_gatt_chr *c, void *arg)
{
    (void)h;
    if (!current_callback(arg)) return BLE_HS_ENOTCONN;
    if (!e->status && c) {
        if (sensor_job && (c->properties & BLE_GATT_CHR_F_READ)) {
            if (!ble_uuid_cmp(&c->uuid.u, &sensor_measurement.u)) measurement_handle = c->val_handle;
            if (!ble_uuid_cmp(&c->uuid.u, &sensor_battery.u)) battery_handle = c->val_handle;
        } else if (!sensor_job) {
            if (!ble_uuid_cmp(&c->uuid.u, &request_uuid.u)) write_handle = c->val_handle;
            if (!ble_uuid_cmp(&c->uuid.u, &reply_uuid.u)) read_handle = c->val_handle;
        }
        return 0;
    }
    bool found = sensor_job ? (measurement_handle || battery_handle) : (write_handle && read_handle);
    complete(e->status == BLE_HS_EDONE && found ? 0 : (e->status ? e->status : BLE_HS_ENOENT));
    return 0;
}
static int write_cb(uint16_t h, const struct ble_gatt_error *e, struct ble_gatt_attr *a, void *arg)
{
    (void)h; (void)a;
    if (current_callback(arg)) complete(e->status);
    return 0;
}
static int read_cb(uint16_t h, const struct ble_gatt_error *e, struct ble_gatt_attr *a, void *arg)
{
    (void)h;
    if (!current_callback(arg)) return BLE_HS_ENOTCONN;
    /* A reply longer than one ATT payload arrives in successive chunks, so the
       offset has to be honoured; the final callback reports EDONE and carries no
       data, which is completion rather than failure. */
    if (!e->status && a) {
        unsigned n = OS_MBUF_PKTLEN(a->om);
        if (a->offset != read_size || n > sizeof(read_buffer) - 1 - read_size) {
            complete(BLE_HS_EMSGSIZE);
            return BLE_HS_EMSGSIZE;
        }
        if (os_mbuf_copydata(a->om, 0, n, read_buffer + read_size)) { complete(BLE_HS_EUNKNOWN); return BLE_HS_EUNKNOWN; }
        read_size += (uint8_t)n;
        read_buffer[read_size] = 0;
        return 0;
    }
    complete(e->status == BLE_HS_EDONE ? 0 : e->status);
    return 0;
}

static int sensor_read_cb(uint16_t h, const struct ble_gatt_error *e, struct ble_gatt_attr *a, void *arg)
{
    (void)h;
    if (!current_callback(arg)) return BLE_HS_ENOTCONN;
    if (e->status || !a || !a->om || OS_MBUF_PKTLEN(a->om) > sizeof(sensor_read_buffer)) {
        complete(e->status ? e->status : BLE_HS_EMSGSIZE);
        return 0;
    }
    sensor_read_size = (uint8_t)OS_MBUF_PKTLEN(a->om);
    complete(os_mbuf_copydata(a->om, 0, sensor_read_size, sensor_read_buffer) ? BLE_HS_EUNKNOWN : 0);
    return 0;
}

typedef struct { char air_id[7]; uint8_t address[6], address_type; bool sensor; } wake_job_t;

bool gateway_manager_poll_sensor(const ble_addr_t *address)
{
    if (!address || !queue || !atomic_load(&ready) || atomic_load(&backup_busy)) return false;
    bool expected = false;
    if (!atomic_compare_exchange_strong(&busy, &expected, true)) return false;
    atomic_store(&sensor_scan_allowed, true);
    wake_job_t job = {.sensor=true, .address_type=address->type};
    memcpy(job.address, address->val, sizeof(job.address));
    if (xQueueSend(queue, &job, 0) == pdTRUE) return true;
    atomic_store(&sensor_scan_allowed, false);
    atomic_store(&busy, false);
    return false;
}

static void worker(void *unused)
{
    (void)unused;
    wake_job_t job;
    for (;;) {
        if (xQueueReceive(queue, &job, portMAX_DELAY) != pdTRUE) continue;
        active_generation = (unsigned)esp_timer_get_time() | 1u;
        svc_start = svc_end = write_handle = read_handle = 0;
        measurement_handle = battery_handle = 0;
        sensor_job = job.sensor;
        bool battery_valid = false, voltage_valid = false;
        uint8_t battery = 0;
        uint16_t millivolts = 0;
        conn = BLE_HS_CONN_HANDLE_NONE;
        stage = "connect";
        int rc = atomic_load(&ready) ? 0 : BLE_HS_ENOTSYNCED;
        if (!rc) {
            if (job.sensor) {
                /* Keep each initiation shorter than an Air's 700 ms button
                   broadcast; retries are separated by a scanning interval. */
                atomic_store(&sensor_pause_started_ms, (uint32_t)(esp_timer_get_time()/1000));
                atomic_fetch_add(&sensor_attempts, 1);
                atomic_store(&sensor_scan_allowed, false);
                ble_gap_disc_cancel();
            } else {
                ble_gap_disc_cancel();
                vTaskDelay(pdMS_TO_TICKS(150));
            }
            drain();
            ble_addr_t peer = {.type = job.sensor ? job.address_type : BLE_ADDR_PUBLIC};
            memcpy(peer.val, job.address, 6);
            if (!rc && job.sensor) rc = wait_result_ms(ble_gap_connect(own_type, &peer, 300, NULL, gap,
                                                        (void *)(uintptr_t)active_generation), 550);
            else if (!rc) rc = wait_result(ble_gap_connect(own_type, &peer, 30000, NULL, gap,
                                                (void *)(uintptr_t)active_generation), 35);
            if (job.sensor) {
                if (ble_gap_conn_active()) {
                    drain();
                    if (!ble_gap_conn_cancel()) xSemaphoreTake(done, pdMS_TO_TICKS(200));
                }
                atomic_store(&sensor_scan_allowed, true);
                gateway_scan_resume();
            }
        }
        /* Once the sensor is connected the second controller activity can scan
           Air advertisements while the read-only GATT exchange completes. */
        if (!rc && job.sensor) atomic_store(&sensor_scan_allowed, true);
        if (!rc) { stage = "service"; drain(); rc = wait_result(ble_gattc_disc_svc_by_uuid(conn, job.sensor ? &sensor_service.u : &service.u, svc_cb,
                                                                       (void *)(uintptr_t)active_generation), 6); }
        if (!rc) { stage = "characteristic"; drain(); rc = wait_result(ble_gattc_disc_all_chrs(conn, svc_start, svc_end, chars_cb,
                                                                     (void *)(uintptr_t)active_generation), 6); }
        if (!rc && job.sensor) {
            int last_error = 0;
            if (measurement_handle) {
                stage = "measurement"; sensor_read_size = 0; drain();
                last_error = wait_result(ble_gattc_read(conn, measurement_handle, sensor_read_cb,
                                         (void *)(uintptr_t)active_generation), 4);
                if (!last_error) voltage_valid = gateway_mibeacon_gatt_voltage(sensor_read_buffer, sensor_read_size, &millivolts);
            }
            if (battery_handle) {
                stage = "battery"; sensor_read_size = 0; drain();
                int read_error = wait_result(ble_gattc_read(conn, battery_handle, sensor_read_cb,
                                         (void *)(uintptr_t)active_generation), 4);
                if (!read_error) battery_valid = gateway_mibeacon_gatt_battery(sensor_read_buffer, sensor_read_size, &battery);
                if (read_error) last_error = read_error;
            }
            if (!battery_valid && !voltage_valid && !last_error) last_error = BLE_HS_ENOENT;
            rc = last_error;
        }
        if (!rc && !job.sensor) {
            stage = "write";
            const char *wake = "{\"op\":\"wake\"}";
            drain();
            struct os_mbuf *om = ble_hs_mbuf_from_flat(wake, strlen(wake));
            rc = om ? wait_result(ble_gattc_write(conn, write_handle, om, write_cb,
                                                  (void *)(uintptr_t)active_generation), 6) : BLE_HS_ENOMEM;
        }
        if (!rc && !job.sensor) {
            stage = "read";
            read_size = 0;
            read_buffer[0] = 0;
            drain();
            rc = wait_result(ble_gattc_read_long(conn, read_handle, 0, read_cb,
                                                 (void *)(uintptr_t)active_generation), 6);
        }
        if (job.sensor) {
            gateway_mibeacon_gatt_result(job.address, battery_valid, battery, voltage_valid, millivolts, rc);
            ESP_LOGI(TAG, "sensor read rc=%d stage=%s battery=%d voltage=%d", rc, stage, battery_valid, voltage_valid);
        } else {
            xSemaphoreTake(lock, portMAX_DELAY);
            if (rc) snprintf(read_buffer, sizeof(read_buffer), "{\"ok\":false,\"error\":\"ble_operation_failed\",\"stage\":\"%s\",\"code\":%d}", stage, rc);
            snprintf(job_result, sizeof(job_result), "%s", read_buffer);
            ESP_LOGI(TAG, "wake %s rc=%d stage=%s reply=%s", job.air_id, rc, stage, job_result);
            xSemaphoreGive(lock);
        }
        if (conn != BLE_HS_CONN_HANDLE_NONE) {
            drain();
            ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
            xSemaphoreTake(done, pdMS_TO_TICKS(3000));
        } else ble_gap_conn_cancel();
        vTaskDelay(pdMS_TO_TICKS(150));
        atomic_store(&sensor_scan_allowed, false);
        atomic_store(&busy, false);
        atomic_store(&control_stack_free_min, uxTaskGetStackHighWaterMark(NULL));
    }
}

/* --------------------------------------------------------------- backup job */

typedef struct { uint8_t kind; char air_id[7]; char *document; } backup_job_t;
static QueueHandle_t backup_queue;
static bool backup_task_started;
static atomic_bool backup_done;
static char backup_stage[32] = "idle";
static char backup_message[96];
static char *backup_result;

static void import_stage(const char *stage)
{
    snprintf(backup_stage, sizeof(backup_stage), "%s", stage);
    ESP_LOGI(TAG, "restore: %s", stage);
}

static bool find_device(const char *air_id, gateway_air_t *out)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    bool located = false;
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
        if (!strcmp(devices[i].air_id, air_id)) { *out = devices[i]; located = true; break; }
    xSemaphoreGive(lock);
    return located;
}

/* The Air reboots on the settings that change its link, and a low-power device
   comes back with the station down. Every write therefore starts by making sure
   the device is reachable, waking it over BLE if it is not. */
static bool restore_ensure(gateway_air_t *air)
{
    /* A reboot plus a fresh BLE wake and the station coming up takes the better
       part of a minute, so the window has to outlast one round trip. */
    for (unsigned attempt = 0; attempt < 24; ++attempt) {
        gateway_air_t live;
        if (find_device(air->air_id, &live)) *air = live;
        if (air->wifi == LUMA_WIFI_READY + 1 &&
            (air->ip[0] || air->ip[1] || air->ip[2] || air->ip[3]) && gateway_lan_online(air)) return true;
        gateway_air_t target;
        if (find_device(air->air_id, &target)) {
            wake_job_t job = {0};
            memcpy(job.air_id, air->air_id, 6);
            memcpy(job.address, target.address, 6);
            bool expected = false;
            if (atomic_compare_exchange_strong(&busy, &expected, true) &&
                xQueueSend(queue, &job, 0) != pdTRUE) atomic_store(&busy, false);
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    return false;
}

static void backup_worker(void *unused)
{
    (void)unused;
    backup_job_t job;
    for (;;) {
        if (xQueueReceive(backup_queue, &job, portMAX_DELAY) != pdTRUE) continue;
        gateway_air_t air;
        char error[96] = {0};
        if (!find_device(job.air_id, &air)) snprintf(error, sizeof(error), "设备不在注册表中");
        /* No address is not an error: the device may simply be asleep, and
           bringing it up is exactly what the session does. */
        else if (!restore_ensure(&air)) snprintf(error, sizeof(error), "设备未能上线");
        else if (job.kind == 1) {
            snprintf(backup_stage, sizeof(backup_stage), "读取设备配置");
            cJSON *document = gateway_lan_export(&air, error, sizeof(error));
            if (document) {
                backup_result = cJSON_PrintUnformatted(document);
                cJSON_Delete(document);
                if (!backup_result) snprintf(error, sizeof(error), "内存不足");
            }
        } else {
            cJSON *document = cJSON_Parse(job.document);
            if (!document) snprintf(error, sizeof(error), "备份文件不是有效 JSON");
            else {
                char note[96] = {0};
                if (!gateway_lan_import(&air, document, import_stage, restore_ensure,
                                        note, sizeof(note), error, sizeof(error)) && !error[0])
                    snprintf(error, sizeof(error), "恢复中断");
                else if (!error[0] && note[0]) snprintf(backup_message, sizeof(backup_message), "%s", note);
                cJSON_Delete(document);
            }
        }
        xSemaphoreTake(lock, portMAX_DELAY);
        /* Only an error replaces the message: a caveat recorded by a skipped
           step has to survive into the final report. */
        if (error[0]) snprintf(backup_message, sizeof(backup_message), "%s", error);
        snprintf(backup_stage, sizeof(backup_stage), "%s", error[0] ? "failed" : "done");
        xSemaphoreGive(lock);
        free(job.document);
        atomic_store(&backup_busy, false);
        atomic_store(&backup_done, true);
    }
}

/* ----------------------------------------------------------------- registry */

static bool persist(const gateway_air_t *rows)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open("gwairs", NVS_READWRITE, &h);
    if (e != ESP_OK) return false;
    e = nvs_set_blob(h, "v2", rows, DEVICES_BYTES);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    if (e != ESP_OK) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    memcpy(devices, rows, DEVICES_BYTES);
    atomic_fetch_add(&revision, 1);
    xSemaphoreGive(lock);
    return true;
}

bool gateway_air_snapshot(unsigned index, gateway_air_t *out)
{
    if (index >= LUMA_AIR_MAX) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = devices[index];
    xSemaphoreGive(lock);
    return out->air_id[0] != 0;
}
bool gateway_air_telemetry_snapshot(unsigned index, gateway_air_t *out, bool *online)
{
    if (index >= LUMA_AIR_MAX || !out || !online) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = devices[index];
    *online = false;
    if (out->air_id[0]) {
        int64_t now = esp_timer_get_time();
        for (unsigned i = 0; i < LUMA_AIR_MAX; ++i) {
            if (found[i].seen && now - found[i].seen <= GATEWAY_AIR_PRESENCE_TIMEOUT_US &&
                !strcmp(found[i].id, out->air_id) &&
                !memcmp(found[i].address, out->address, sizeof(out->address))) {
                *online = true;
                break;
            }
        }
    }
    xSemaphoreGive(lock);
    return out->air_id[0] != 0;
}
bool gateway_air_shared_snapshot(unsigned index, gateway_air_t *out)
{
    if (index >= LUMA_AIR_MAX || !out) return false;
    bool fresh = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = devices[index];
    int64_t now = esp_timer_get_time();
    for (unsigned i = 0; out->air_id[0] && i < LUMA_AIR_MAX; ++i) {
        if (gateway_air_shared_fresh(found[i].seen, now) &&
            !strcmp(found[i].id, out->air_id) &&
            !memcmp(found[i].address, out->address, sizeof(out->address))) {
            /* Take the telemetry from this exact observation, not a cached
               registry row potentially updated by an unrelated address. */
            out->battery = found[i].battery;
            out->mode = found[i].mode;
            out->wifi = found[i].wifi;
            out->rssi = found[i].rssi;
            fresh = true;
            break;
        }
    }
    xSemaphoreGive(lock);
    return fresh;
}
unsigned gateway_registry_revision(void) { return atomic_load(&revision); }
bool gateway_manager_busy(void) { return atomic_load(&busy); }
bool gateway_manager_scan_blocked(void) { return atomic_load(&busy) && !atomic_load(&sensor_scan_allowed); }
uint32_t gateway_manager_stack_free_min(void) { return atomic_load(&control_stack_free_min); }
uint32_t gateway_manager_sensor_pause_max_ms(void) { return atomic_load(&sensor_pause_max_ms); }
uint32_t gateway_manager_sensor_attempts(void) { return atomic_load(&sensor_attempts); }
void gateway_manager_scan_resumed(void)
{
    uint32_t start=atomic_exchange(&sensor_pause_started_ms,0);
    if(!start)return;
    uint32_t duration=(uint32_t)(esp_timer_get_time()/1000)-start;
    uint32_t previous=atomic_load(&sensor_pause_max_ms);
    while(duration>previous&&!atomic_compare_exchange_weak(&sensor_pause_max_ms,&previous,duration)){}
}

void gateway_log_route_event(const char *air_id, unsigned key, unsigned gesture, int rssi,
                             const char *route, const char *outcome)
{
    gateway_log_t row = {0};
    time_t now = time(NULL);
    row.ts = now >= 1600000000L ? (long)now : -(long)(esp_timer_get_time() / 1000000LL);
    if (air_id) snprintf(row.air_id, sizeof(row.air_id), "%s", air_id);
    row.key = (uint8_t)key;
    row.gesture = (uint8_t)gesture;
    row.rssi = (int8_t)rssi;
    snprintf(row.route, sizeof(row.route), "%s", route);
    snprintf(row.outcome, sizeof(row.outcome), "%s", outcome);
    xSemaphoreTake(lock, portMAX_DELAY);
    log_ring[log_cursor] = row;
    log_cursor = (log_cursor + 1) % GATEWAY_LOG_MAX;
    if (log_count < GATEWAY_LOG_MAX) ++log_count;
    xSemaphoreGive(lock);
}

void gateway_log_event(const char *air_id, unsigned key, unsigned gesture, int rssi, const char *outcome)
{
    gateway_log_route_event(air_id, key, gesture, rssi, "BLE", outcome);
}

/* ------------------------------------------------------------------- web UI */

static void address_text(const uint8_t *a, char out[18])
{
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
}
static const char *mode_text(uint8_t biased) { return biased == 1 ? "low_power" : biased == 2 ? "full_wifi" : "unknown"; }
static const char *wifi_text(uint8_t biased) { return biased == 1 ? "off" : biased == 2 ? "connecting" : biased == 3 ? "ready" : "unknown"; }
static void ip_text(const uint8_t *ip, char out[18])
{
    if (!ip[0] && !ip[1] && !ip[2] && !ip[3]) { out[0] = 0; return; }
    snprintf(out, 18, "%u.%u.%u.%u", (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2], (unsigned)ip[3]);
}

static bool lan(httpd_req_t *r)
{
    struct sockaddr_storage peer = {0};
    socklen_t n = sizeof(peer);
    uint32_t ip;
    if (getpeername(httpd_req_to_sockfd(r), (struct sockaddr *)&peer, &n)) return false;
    if (peer.ss_family == AF_INET) ip = ntohl(((struct sockaddr_in *)&peer)->sin_addr.s_addr);
    else if (peer.ss_family == AF_INET6) {
        const uint8_t *a = ((struct sockaddr_in6 *)&peer)->sin6_addr.s6_addr;
        for (unsigned i = 0; i < 10; ++i) if (a[i]) return false;
        if (a[10] != 0xff || a[11] != 0xff) return false;
        ip = ((uint32_t)a[12] << 24) | ((uint32_t)a[13] << 16) | ((uint32_t)a[14] << 8) | a[15];
    } else return false;
    return (ip >> 24) == 10 || (ip >> 16) == 0xc0a8 || (ip >> 20) == 0xac1;
}
static bool allowed(httpd_req_t *r)
{
    if (!lan(r)) return false;
    if (httpd_req_get_hdr_value_len(r, "Origin")) {
        char origin[128], host[96], url[128];
        if (httpd_req_get_hdr_value_str(r, "Origin", origin, sizeof(origin)) ||
            httpd_req_get_hdr_value_str(r, "Host", host, sizeof(host))) return false;
        snprintf(url, sizeof(url), "http://%s", host);
        if (strcmp(url, origin)) return false;
    }
    return true;
}
static esp_err_t send_json(httpd_req_t *r, cJSON *j)
{
    char *text = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!text) return ESP_FAIL;
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(r, text);
    cJSON_free(text);
    return e;
}
static esp_err_t denied(httpd_req_t *r) { httpd_resp_set_status(r, "403 Forbidden"); return httpd_resp_sendstr(r, "{\"error\":\"lan_only\"}"); }

/* esp_http_server has no 409 constant; a busy control or backup job is the
   only conflict this page can meet. */
static esp_err_t conflict(httpd_req_t *r) { httpd_resp_set_status(r, "409 Conflict"); return httpd_resp_sendstr(r, "{\"error\":\"busy\"}"); }

static esp_err_t page(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, (const char *)manager_html_gz_start, manager_html_gz_end - manager_html_gz_start);
}

static void device_json(const gateway_air_t *device, cJSON *out)
{
    char mac[18], ip[18];
    address_text(device->address, mac);
    ip_text(device->ip, ip);
    cJSON_AddStringToObject(out, "id", device->air_id);
    cJSON_AddStringToObject(out, "mac", mac);
    cJSON_AddStringToObject(out, "name", device->name);
    cJSON_AddNumberToObject(out, "battery", device->battery == 0xFF ? -1 : device->battery);
    cJSON_AddStringToObject(out, "mode", mode_text(device->mode));
    cJSON_AddStringToObject(out, "wifi", wifi_text(device->wifi));
    cJSON_AddStringToObject(out, "ip", ip);
    cJSON_AddNumberToObject(out, "rssi", device->rssi);
    char revision[9] = {0}, state[16], reason[72];
    bool cached = gateway_actions_status(device, revision);
    gateway_actions_health(device, state, reason);
    cJSON_AddStringToObject(out, "actions_revision", cached ? revision : "");
    cJSON_AddStringToObject(out, "action_sync", state);
    cJSON_AddStringToObject(out, "action_sync_error", reason);
}

static esp_err_t list(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    cJSON *j = cJSON_CreateObject();
    cJSON *rows = cJSON_AddArrayToObject(j, "devices");
    cJSON *seen = cJSON_AddArrayToObject(j, "discovered");
    cJSON *log = cJSON_AddArrayToObject(j, "log");
    xSemaphoreTake(lock, portMAX_DELAY);
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
        if (devices[i].air_id[0]) { cJSON *d = cJSON_CreateObject(); device_json(&devices[i], d); cJSON_AddItemToArray(rows, d); }
    for (unsigned i = 0; i < LUMA_AIR_MAX; ++i) {
        if (!found[i].seen || esp_timer_get_time() - found[i].seen > GATEWAY_AIR_PRESENCE_TIMEOUT_US) continue;
        char mac[18], ip[18];
        address_text(found[i].address, mac);
        ip_text(found[i].ip, ip);
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "id", found[i].id);
        cJSON_AddStringToObject(d, "mac", mac);
        cJSON_AddNumberToObject(d, "rssi", found[i].rssi);
        cJSON_AddNumberToObject(d, "battery", found[i].battery == 0xFF ? -1 : found[i].battery);
        cJSON_AddStringToObject(d, "mode", mode_text(found[i].mode));
        cJSON_AddStringToObject(d, "wifi", wifi_text(found[i].wifi));
        cJSON_AddStringToObject(d, "ip", ip);
        cJSON_AddItemToArray(seen, d);
    }
    for (unsigned i = 0; i < log_count; ++i) {
        unsigned index = (log_cursor + GATEWAY_LOG_MAX - log_count + i) % GATEWAY_LOG_MAX;
        const gateway_log_t *row = &log_ring[index];
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "time", (double)row->ts);
        cJSON_AddStringToObject(d, "id", row->air_id);
        cJSON_AddNumberToObject(d, "key", row->key);
        cJSON_AddStringToObject(d, "gesture", gateway_gesture(row->gesture));
        cJSON_AddNumberToObject(d, "rssi", row->rssi);
        cJSON_AddStringToObject(d, "outcome", row->outcome);
        cJSON_AddStringToObject(d, "route", row->route);
        cJSON_AddItemToArray(log, d);
    }
    cJSON_AddBoolToObject(j, "busy", atomic_load(&busy));
    gateway_scan_stats_t stats;
    gateway_scan_snapshot(&stats);
    cJSON *scan = cJSON_AddObjectToObject(j, "scan_diagnostics");
    if (scan) {
        cJSON_AddNumberToObject(scan, "active_ms", stats.scan_active_ms);
        cJSON_AddNumberToObject(scan, "paused_wifi_ms", stats.paused_wifi_ms);
        cJSON_AddNumberToObject(scan, "paused_manager_ms", stats.paused_manager_ms);
        cJSON_AddNumberToObject(scan, "paused_ble_ms", stats.paused_ble_ms);
        cJSON_AddNumberToObject(scan, "sensor_pause_max_ms", stats.sensor_pause_max_ms);
        cJSON_AddNumberToObject(scan, "sensor_connect_attempts", stats.sensor_connect_attempts);
        cJSON_AddNumberToObject(scan, "inferred_missing", stats.inferred_missing);
        cJSON_AddNumberToObject(scan, "sequence_resyncs", stats.sequence_resyncs);
        cJSON_AddNumberToObject(scan, "scan_start_errors", stats.scan_start_errors);
        cJSON_AddNumberToObject(scan, "received", stats.received);
        cJSON_AddNumberToObject(scan, "duplicates", stats.duplicates);
        cJSON_AddNumberToObject(scan, "forwarded", stats.forwarded);
        cJSON_AddNumberToObject(scan, "dropped", stats.dropped);
    }
    cJSON *wake = cJSON_Parse(job_result);
    if (wake) cJSON_AddItemToObject(j, "wake", wake);
    xSemaphoreGive(lock);
    return send_json(r, j);
}

static bool read_body(httpd_req_t *r, char *buffer, size_t capacity, unsigned *length)
{
    if (r->content_len <= 0 || (size_t)r->content_len >= capacity) return false;
    unsigned received = 0;
    while (received < (unsigned)r->content_len) {
        int chunk = httpd_req_recv(r, buffer + received, r->content_len - received);
        if (chunk <= 0) return false;
        received += chunk;
    }
    buffer[received] = 0;
    *length = received;
    return true;
}

static esp_err_t submit(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    char *body = malloc(1024);
    if (!body) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    unsigned length = 0;
    if (!read_body(r, body, 1024, &length)) { free(body); return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "request size"); }
    cJSON *j = cJSON_ParseWithLength(body, length);
    free(body);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(j, "id");
    const cJSON *action = cJSON_GetObjectItemCaseSensitive(j, "action");
    bool valid = cJSON_IsString(id) && valid_id(id->valuestring) && cJSON_IsString(action);
    esp_err_t reply = ESP_OK;
    if (!valid) reply = httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid device or action");
    else if (!strcmp(action->valuestring, "enroll")) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(j, "name");
        gateway_air_t rows[LUMA_AIR_MAX];
        gateway_air_t target = {0};
        memcpy(target.air_id, id->valuestring, 6);
        if (name) snprintf(target.name, sizeof(target.name), "%s", cJSON_IsString(name) ? name->valuestring : "");
        xSemaphoreTake(lock, portMAX_DELAY);
        memcpy(rows, devices, sizeof(rows));
        bool located = false;
        for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
            if (!strcmp(found[i].id, id->valuestring) && found[i].seen && esp_timer_get_time() - found[i].seen < GATEWAY_AIR_PRESENCE_TIMEOUT_US) {
                memcpy(target.address, found[i].address, 6);
                target.battery = found[i].battery; target.mode = found[i].mode;
                target.wifi = found[i].wifi; target.rssi = found[i].rssi;
                memcpy(target.ip, found[i].ip, 4);
                located = true;
                break;
            }
        int slot = located ? gateway_registry_slot(rows, &target) : -3;
        xSemaphoreGive(lock);
        if (slot < 0) reply = httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST,
            slot == -2 ? "identity conflict" : "device not in range");
        else { rows[slot] = target; if (!persist(rows)) reply = httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "save"); }
    } else if (!strcmp(action->valuestring, "remove")) {
        gateway_air_t rows[LUMA_AIR_MAX];
        xSemaphoreTake(lock, portMAX_DELAY);
        memcpy(rows, devices, sizeof(rows));
        xSemaphoreGive(lock);
        for (unsigned i = 0; i < LUMA_AIR_MAX; ++i)
            if (!strcmp(rows[i].air_id, id->valuestring)) memset(&rows[i], 0, sizeof(rows[i]));
        if (!gateway_local_remove(id->valuestring) || !persist(rows))
            reply = httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "save");
    } else if (!strcmp(action->valuestring, "wake")) {
        gateway_air_t target;
        wake_job_t job = {0};
        memcpy(job.air_id, id->valuestring, 6);
        if (!find_device(id->valuestring, &target)) reply = httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "unknown device");
        else {
            memcpy(job.address, target.address, 6);
            bool expected = false;
            if (!atomic_compare_exchange_strong(&busy, &expected, true))
                reply = conflict(r);
            else if (xQueueSend(queue, &job, 0) != pdTRUE) { atomic_store(&busy, false); reply = ESP_FAIL; }
        }
    } else reply = httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "unknown action");
    cJSON_Delete(j);
    if (reply != ESP_OK) return reply;
    return send_json(r, cJSON_CreateObject());
}

/* The gateway proxies the Air's REST API because the browser cannot: the device
   accepts a request only when Host names itself, which points the Origin check
   at the Air and would reject a page served from the gateway. */
static esp_err_t backup_start(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    static char *body;
    if (!body) { body = malloc(24576); if (!body) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "memory"); }
    if (r->content_len <= 0 || r->content_len >= 24576) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "request size");
    unsigned received = 0;
    while (received < (unsigned)r->content_len) {
        int chunk = httpd_req_recv(r, body + received, r->content_len - received);
        if (chunk <= 0) return ESP_FAIL;
        received += chunk;
    }
    body[received] = 0;
    cJSON *j = cJSON_ParseWithLength(body, received);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(j, "id");
    const cJSON *action = cJSON_GetObjectItemCaseSensitive(j, "action");
    if (!cJSON_IsString(id) || !valid_id(id->valuestring) || !cJSON_IsString(action)) {
        cJSON_Delete(j);
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid request");
    }
    bool exporting = !strcmp(action->valuestring, "export");
    backup_job_t job = {.kind = exporting ? 1 : 2};
    memcpy(job.air_id, id->valuestring, 6);
    if (!exporting) {
        const cJSON *document = cJSON_GetObjectItemCaseSensitive(j, "backup");
        char *text = document ? cJSON_PrintUnformatted(document) : NULL;
        job.document = text;
        if (!text) { cJSON_Delete(j); return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "backup required"); }
    }
    cJSON_Delete(j);
    bool expected = false;
    if (!atomic_compare_exchange_strong(&backup_busy, &expected, true)) {
        free(job.document);
        return conflict(r);
    }
    atomic_store(&backup_done, false);
    xSemaphoreTake(lock, portMAX_DELAY);
    free(backup_result);
    backup_result = NULL;
    backup_message[0] = 0;
    snprintf(backup_stage, sizeof(backup_stage), "pending");
    xSemaphoreGive(lock);
    if (!backup_task_started) {
        if (xTaskCreate(backup_worker, "gateway_backup", 6144, NULL, 4, NULL) != pdPASS) {
            free(job.document);
            return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
        }
        backup_task_started = true;
    }
    if (xQueueSend(backup_queue, &job, 0) != pdTRUE) {
        free(job.document);
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "queue unavailable");
    }
    return send_json(r, cJSON_CreateObject());
}

static esp_err_t backup_status(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    cJSON *j = cJSON_CreateObject();
    xSemaphoreTake(lock, portMAX_DELAY);
    cJSON_AddBoolToObject(j, "done", atomic_load(&backup_done));
    cJSON_AddStringToObject(j, "stage", backup_stage);
    cJSON_AddStringToObject(j, "message", backup_message);
    if (atomic_load(&backup_done) && backup_result) {
        cJSON *document = cJSON_Parse(backup_result);
        if (document) cJSON_AddItemToObject(j, "backup", document);
    }
    xSemaphoreGive(lock);
    return send_json(r, j);
}

static esp_err_t local_get(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    char query[48], id[16];
    if (httpd_req_get_url_query_str(r, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "id", id, sizeof(id)) != ESP_OK || !valid_id(id))
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid device");
    gateway_air_t air;
    if (!find_device(id, &air)) return httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "unknown device");
    cJSON *j = cJSON_CreateObject();
    if (!j) return ESP_FAIL;
    cJSON_AddStringToObject(j, "priority", gateway_local_mqtt_first(id) ? "mqtt" : "lan");
    cJSON_AddItemToObject(j, "keys", gateway_local_status(id));
    return send_json(r, j);
}

static esp_err_t local_post(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    char body[512];
    unsigned length;
    if (!read_body(r, body, sizeof(body), &length))
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "request size");
    cJSON *j = cJSON_ParseWithLength(body, length);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(j, "id");
    if (!cJSON_IsString(id) || !valid_id(id->valuestring)) {
        cJSON_Delete(j);
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid device");
    }
    gateway_air_t air;
    if (!find_device(id->valuestring, &air)) {
        cJSON_Delete(j);
        return httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "unknown device");
    }
    /* A synced Air owns every HA action. Disallow editing a conflicting LAN
       override on the gateway; older devices without a cache keep legacy UI. */
    char revision[9];
    if (gateway_actions_status(&air, revision)) {
        cJSON_Delete(j);
        httpd_resp_set_status(r, "409 Conflict");
        return httpd_resp_sendstr(r, "{\"error\":\"configure_actions_on_air\"}");
    }
    const cJSON *priority = cJSON_GetObjectItemCaseSensitive(j, "priority");
    const char *error = priority ? gateway_local_set_priority(id->valuestring,
        cJSON_IsString(priority) ? priority->valuestring : NULL)
        : gateway_local_save(id->valuestring, j);
    cJSON_Delete(j);
    if (error) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, error);
    return send_json(r, cJSON_CreateObject());
}

/* ------------------------------------------------ status LED: read and teach */

static void led_json(cJSON *out)
{
    uint8_t pins[8];
    bool active_low = false;
    size_t count = gateway_led_pins(pins, sizeof(pins), &active_low);
    cJSON *assigned = cJSON_AddArrayToObject(out, "pins");
    for (unsigned i = 0; i < count; ++i) cJSON_AddItemToArray(assigned, cJSON_CreateNumber(pins[i]));
    cJSON_AddBoolToObject(out, "active_low", active_low);
    cJSON_AddStringToObject(out, "state", gateway_led_state_name());
    cJSON_AddBoolToObject(out, "probing", gateway_led_probing());
    size_t candidates = 0;
    const uint8_t *safe = gateway_led_candidates(&candidates);
    cJSON *allowed = cJSON_AddArrayToObject(out, "candidates");
    for (unsigned i = 0; i < candidates; ++i) cJSON_AddItemToArray(allowed, cJSON_CreateNumber(safe[i]));
}

static esp_err_t led_get(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    cJSON *j = cJSON_CreateObject();
    if (!j) return ESP_FAIL;
    led_json(j);
    return send_json(r, j);
}

static esp_err_t ota_get(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    return gateway_ota_get(r);
}

/* A normal restart does not require ROM download mode. The HTTP response
   must be flushed before resetting the MCU, or the operator cannot tell
   a lost request from an accepted restart. This is LAN-only (same origin
   for browser requests), and requires an explicit confirmation header. */
static void restart_task(void *unused)
{
    (void)unused;
    vTaskDelay(pdMS_TO_TICKS(750));
    esp_restart();
    vTaskDelete(NULL);
}

static esp_err_t reboot_post(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    if (gateway_manager_busy()) return conflict(r);
    char confirm[16] = {0};
    if (httpd_req_get_hdr_value_str(r, "X-Luma-Confirm", confirm,
                                    sizeof(confirm)) != ESP_OK ||
        strcmp(confirm, "reboot")) {
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST,
                                   "X-Luma-Confirm: reboot required");
    }
    if (xTaskCreate(restart_task, "lan_reboot", 2048, NULL, 5, NULL) != pdPASS)
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "reboot task unavailable");
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, "{\"ok\":true,\"restarting\":true}");
}

static esp_err_t offline_get(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    return air_offline_http_get(r);
}

static esp_err_t sensors_get(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    return send_json(r, gateway_mibeacon_status());
}
static esp_err_t sensors_post(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    char body[384]; unsigned length = 0;
    if (!read_body(r, body, sizeof(body), &length))
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "sensor_size");
    cJSON *doc = cJSON_ParseWithLength(body, length);
    const char *error = gateway_mibeacon_configure(doc);
    cJSON_Delete(doc); memset(body, 0, sizeof(body));
    if (error) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, error);
    return sensors_get(r);
}
static esp_err_t offline_post(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    if (gateway_manager_busy()) return conflict(r);
    return air_offline_http_post(r);
}

static esp_err_t health_get(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    cJSON *status = gateway_health_json();
    if (!status) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    return send_json(r, status);
}

#if GATEWAY_AIR_BOARD
static esp_err_t board_actions_get(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    return send_json(r, gateway_air_board_actions());
}

static esp_err_t board_actions_post(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    char *body = malloc(4096); unsigned length = 0;
    if (!body) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    if (!read_body(r, body, 4096, &length)) { free(body); return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "request size"); }
    cJSON *input = cJSON_ParseWithLength(body, length);
    const char *error = input ? gateway_air_board_set_actions(input) : "invalid json";
    cJSON_Delete(input);
    memset(body, 0, 4096); free(body);
    if (error) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, error);
    return board_actions_get(r);
}

static esp_err_t board_relay_get(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    cJSON *out = cJSON_CreateObject();
    if (!out) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    cJSON_AddBoolToObject(out, "enabled", gateway_air_board_relay_enabled());
    return send_json(r, out);
}

static esp_err_t board_relay_post(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    char body[64]; unsigned length = 0;
    if (!read_body(r, body, sizeof(body), &length))
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "request size");
    cJSON *doc = cJSON_ParseWithLength(body, length);
    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(doc, "enabled");
    if (!cJSON_IsBool(enabled)) { cJSON_Delete(doc); return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "enabled boolean required"); }
    bool value = cJSON_IsTrue(enabled);
    cJSON_Delete(doc);
    if (gateway_air_board_set_relay(value) != ESP_OK)
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "relay save failed");
    return board_relay_get(r);
}
#endif

static esp_err_t ota_post(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    if (gateway_manager_busy()) return conflict(r);
    return gateway_ota_post(r);
}

/* POST {"probe":true,"hold_ms":1200} drives every safe candidate pin in turn so
   an unlabelled LED can be located without another UART flash.
   POST {"pins":[8],"active_low":false,"persist":true} assigns the pin; a
   persisted assignment lives in NVS and survives the reboot. */
static esp_err_t led_post(httpd_req_t *r)
{
    if (!allowed(r)) return denied(r);
    char body[256];
    unsigned length = 0;
    if (!read_body(r, body, sizeof(body), &length))
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "request size");
    cJSON *j = cJSON_ParseWithLength(body, length);
    if (!j) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid json");
    const cJSON *probe = cJSON_GetObjectItemCaseSensitive(j, "probe");
    if (cJSON_IsTrue(probe)) {
#if GATEWAY_AIR_BOARD
        cJSON_Delete(j);
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "Air board LED pins are fixed");
#else
        const cJSON *hold = cJSON_GetObjectItemCaseSensitive(j, "hold_ms");
        unsigned hold_ms = cJSON_IsNumber(hold) && hold->valueint > 0 ? (unsigned)hold->valueint : 1200;
        cJSON_Delete(j);
        gateway_led_probe(hold_ms);
        cJSON *out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "probing", true);
        cJSON_AddNumberToObject(out, "hold_ms", hold_ms);
        return send_json(r, out);
#endif
    }
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(j, "pins");
    if (!cJSON_IsArray(list)) {
        cJSON_Delete(j);
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "pins required");
    }
    uint8_t pins[8];
    size_t count = 0;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, list) {
        if (!cJSON_IsNumber(item) || count >= sizeof(pins)) {
            cJSON_Delete(j);
            return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "invalid pins");
        }
        pins[count++] = (uint8_t)item->valueint;
    }
    const cJSON *low = cJSON_GetObjectItemCaseSensitive(j, "active_low");
    const cJSON *persist = cJSON_GetObjectItemCaseSensitive(j, "persist");
    bool ok = gateway_led_configure(pins, count, cJSON_IsTrue(low), cJSON_IsTrue(persist));
    cJSON_Delete(j);
    if (!ok) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "unsupported led pin");
    cJSON *out = cJSON_CreateObject();
    led_json(out);
    return send_json(r, out);
}

void gateway_manager_ready(uint8_t t, bool r)
{
    own_type = t;
    atomic_store(&ready, r);
    if (!r) complete(BLE_HS_ENOTSYNCED);
}

void gateway_manager_init(const gateway_air_t *defaults, unsigned count)
{
    devices = calloc(LUMA_AIR_MAX, sizeof(gateway_air_t));
    log_ring = calloc(GATEWAY_LOG_MAX, sizeof(gateway_log_t));
    found = calloc(LUMA_AIR_MAX, sizeof(found_t));
    lock = xSemaphoreCreateMutex();
    done = xSemaphoreCreateBinary();
    queue = xQueueCreate(1, sizeof(wake_job_t));
    backup_queue = xQueueCreate(1, sizeof(backup_job_t));
    assert(devices && log_ring && found && lock && done && queue && backup_queue);
    assert(count <= LUMA_AIR_MAX);
    /* The registry has two sources: the current layout, and the previous one,
       which is carried over so a firmware update does not discard the enrolled
       devices. The old row is 88 bytes (the reserved word is 4-byte aligned),
       so it must be sized by its own type rather than by the new array. */
    bool loaded = false;
    nvs_handle_t h;
    esp_err_t e = nvs_open("gwairs", NVS_READONLY, &h);
    if (e == ESP_OK) {
        size_t size = DEVICES_BYTES;
        memset(devices, 0, DEVICES_BYTES);
        if (nvs_get_blob(h, "v2", devices, &size) == ESP_OK && size == DEVICES_BYTES) {
            loaded = true;
        } else {
            gateway_air_v1_t *previous = calloc(LUMA_AIR_MAX, sizeof(gateway_air_v1_t));
            size_t old_size = LUMA_AIR_MAX * sizeof(gateway_air_v1_t);
            if (previous && nvs_get_blob(h, "v1", previous, &old_size) == ESP_OK && old_size &&
                old_size % sizeof(gateway_air_v1_t) == 0) {
                memset(devices, 0, DEVICES_BYTES);
                for (unsigned i = 0; i < old_size / sizeof(gateway_air_v1_t) && i < LUMA_AIR_MAX; ++i) {
                    memcpy(devices[i].address, previous[i].address, 6);
                    memcpy(devices[i].air_id, previous[i].air_id, sizeof(devices[i].air_id));
                    memcpy(devices[i].name, previous[i].name, sizeof(devices[i].name));
                }
                loaded = true;
                ESP_LOGI(TAG, "registry migrated from the previous layout");
            }
            free(previous);
        }
        nvs_close(h);
    }
    if (!loaded) {
        memset(devices, 0, DEVICES_BYTES);
        memcpy(devices, defaults, count * sizeof(gateway_air_t));
        ESP_LOGI(TAG, "registry empty; seeded with %u configured device(s)", count);
    }
    assert(xTaskCreate(worker, "gateway_control", 6144, NULL, 3, NULL) == pdPASS);
    /* gateway_backup is lazily created on first /api/backup POST to preserve ~8 KiB heap */
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 8192;
#if GATEWAY_AIR_BOARD
    c.max_uri_handlers = 38;
#else
    c.max_uri_handlers = 20;
#endif
    c.lru_purge_enable = true;
    httpd_handle_t server;
    ESP_ERROR_CHECK(httpd_start(&server, &c));
    s_httpd = server;
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page},
        {.uri = "/api/airs", .method = HTTP_GET, .handler = list},
        {.uri = "/api/airs", .method = HTTP_POST, .handler = submit},
        {.uri = "/api/backup", .method = HTTP_GET, .handler = backup_status},
        {.uri = "/api/backup", .method = HTTP_POST, .handler = backup_start},
        {.uri = "/api/local", .method = HTTP_GET, .handler = local_get},
        {.uri = "/api/local", .method = HTTP_POST, .handler = local_post},
        {.uri = "/api/led", .method = HTTP_GET, .handler = led_get},
        {.uri = "/api/led", .method = HTTP_POST, .handler = led_post},
        {.uri = "/api/ota", .method = HTTP_GET, .handler = ota_get},
        {.uri = "/api/ota", .method = HTTP_POST, .handler = ota_post},
        {.uri = "/api/reboot", .method = HTTP_POST, .handler = reboot_post},
        {.uri = "/api/offline", .method = HTTP_GET, .handler = offline_get},
        {.uri = "/api/offline", .method = HTTP_POST, .handler = offline_post},
        {.uri = "/api/ble-sensors", .method = HTTP_GET, .handler = sensors_get},
        {.uri = "/api/ble-sensors", .method = HTTP_POST, .handler = sensors_post},
        {.uri = "/api/health", .method = HTTP_GET, .handler = health_get},
#if GATEWAY_AIR_BOARD
        {.uri = "/api/board/actions", .method = HTTP_GET, .handler = board_actions_get},
        {.uri = "/api/board/actions", .method = HTTP_POST, .handler = board_actions_post},
        {.uri = "/api/board/relay", .method = HTTP_GET, .handler = board_relay_get},
        {.uri = "/api/board/relay", .method = HTTP_POST, .handler = board_relay_post},
#endif
    };
    for (unsigned i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uris[i]));
}

httpd_handle_t gateway_manager_httpd(void) { return s_httpd; }
bool gateway_manager_allowed(httpd_req_t *r) { return allowed(r); }
