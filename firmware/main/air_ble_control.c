#include "air_ble_control.h"
#include "luma_ble_config.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "esp_mac.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

/* One short request in, one short reply out. The whole control surface is a few
   dozen bytes, so there is no queue, no worker and no long write: the access
   callbacks run on the NimBLE host task, which serialises them, and the handler
   only records transport intent for the main loop to act on. */
#define CONTROL_MAX 64
static air_ble_control_fn handler;
static atomic_bool connected;
static char reply[CONTROL_MAX + 1] = "{\"ok\":true}";

void air_ble_control_handler(air_ble_control_fn fn) { handler = fn; }

void air_ble_control_name(char out[9]) {
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, 9, "LA%02x%02x%02x", mac[3], mac[4], mac[5]);
}

static int access_control(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg) {
    (void)conn;
    if (arg == (void *)1) {
        if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_READ_NOT_PERMITTED;
        return os_mbuf_append(ctxt->om, reply, strlen(reply)) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    uint16_t size = OS_MBUF_PKTLEN(ctxt->om);
    if (!size || size > CONTROL_MAX) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    char request[CONTROL_MAX + 1] = {0};
    if (os_mbuf_copydata(ctxt->om, 0, size, request)) return BLE_ATT_ERR_UNLIKELY;
    if (memchr(request, 0, size)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    strcpy(reply, "{\"ok\":false,\"error\":\"unsupported\"}");
    if (handler) handler(request, reply, sizeof(reply));
    memset(request, 0, sizeof(request));
    return 0;
}

static const ble_uuid128_t service = BLE_UUID128_INIT(LUMA_CONFIG_UUID_BYTES);
static const ble_uuid128_t request = BLE_UUID128_INIT(LUMA_REQUEST_UUID_BYTES);
static const ble_uuid128_t response = BLE_UUID128_INIT(LUMA_REPLY_UUID_BYTES);
static const struct ble_gatt_svc_def services[] = {
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &service.u, .characteristics = (struct ble_gatt_chr_def[]){
        {.uuid = &request.u, .access_cb = access_control, .flags = BLE_GATT_CHR_F_WRITE},
        {.uuid = &response.u, .access_cb = access_control, .arg = (void *)1, .flags = BLE_GATT_CHR_F_READ},
        {0}}}, {0}};

esp_err_t air_ble_control_init(void) {
    ble_svc_gap_init();
    ble_svc_gatt_init();
    char name[9];
    air_ble_control_name(name);
    ble_svc_gap_device_name_set(name);
    int rc = ble_gatts_count_cfg(services);
    if (!rc) rc = ble_gatts_add_svcs(services);
    return rc ? ESP_FAIL : ESP_OK;
}

void air_ble_control_gap(struct ble_gap_event *e) {
    if (e->type == BLE_GAP_EVENT_CONNECT && !e->connect.status) {
        atomic_store(&connected, true);
    } else if (e->type == BLE_GAP_EVENT_DISCONNECT) {
        atomic_store(&connected, false);
    }
}

bool air_ble_control_connected(void) { return atomic_load(&connected); }
bool air_ble_control_advertising_allowed(void) { return !atomic_load(&connected); }
