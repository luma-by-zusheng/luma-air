/* Luma Air Wi-Fi product commissioning over Web Bluetooth (protocol v1).
 *
 * 128-bit service: E6F51A5A-33AE-4C40-A22F-9D947A04C501
 * WRITE char:      E6F51A5A-33AE-4C40-A22F-9D947A04C502
 * READ char:       E6F51A5A-33AE-4C40-A22F-9D947A04C503
 * SECURITY char:   E6F51A5A-33AE-4C40-A22F-9D947A04C504
 *                  one-byte read-only link-encrypted state (no secrets).
 *
 * Writes are 18-byte data fragments (2-byte header: flags BEGIN=1 / END=2,
 * monotonically increasing 8-bit sequence) so even default ATT MTU=23 works.
 * Each complete payload is a bounded JSON request with an integer id.
 * Read returns the last JSON result; while processing it returns busy=true.
 * All NVS/Wi-Fi changes run in app_main's task, never the NimBLE host task.
 * Just Works encryption protects passive interception, NOT active MITM:
 * only advertise for unbound devices or a physical three-minute pairing window.
 */
#include "air_ble_setup.h"
#include "air_product.h"
#include "air_network.h"
#include "air_ha.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/util/util.h"
#include "store/config/ble_store_config.h"
/* ESP-IDF's NimBLE Security sample declares this entrypoint explicitly;
 * ble_store_config.h in this SDK does not export its prototype. */
void ble_store_config_init(void);
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define SETUP_PAYLOAD_CAP 512
#define SETUP_REPLY_CAP 505
static const char *TAG="air_ble_setup";
static const ble_uuid128_t svc_uuid=BLE_UUID128_INIT(0x01,0xC5,0x04,0x7A,0x94,0x9D,0x2F,0xA2,0x40,0x4C,0xAE,0x33,0x5A,0x1A,0xF5,0xE6);
static const ble_uuid128_t rx_uuid=BLE_UUID128_INIT(0x02,0xC5,0x04,0x7A,0x94,0x9D,0x2F,0xA2,0x40,0x4C,0xAE,0x33,0x5A,0x1A,0xF5,0xE6);
static const ble_uuid128_t tx_uuid=BLE_UUID128_INIT(0x03,0xC5,0x04,0x7A,0x94,0x9D,0x2F,0xA2,0x40,0x4C,0xAE,0x33,0x5A,0x1A,0xF5,0xE6);
/* Public, read-only security status: never includes credentials, token,
 * device identifiers, or keys. Android must not write while SMP is pending. */
static const ble_uuid128_t state_uuid=BLE_UUID128_INIT(0x04,0xC5,0x04,0x7A,0x94,0x9D,0x2F,0xA2,0x40,0x4C,0xAE,0x33,0x5A,0x1A,0xF5,0xE6);
static atomic_bool started,ready,connected;
static atomic_int last_advert_rc, last_sync_rc;
static atomic_uint advert_attempts, sync_count;
/* Diagnostic counters are volatile and contain no user data. They reveal
 * whether Android failed at link establishment, SMP encryption, or GATT. */
static atomic_uint link_ok_count, link_fail_count, disconnect_count;
static atomic_uint enc_ok_count, enc_fail_count, gatt_read_count, gatt_write_count;
static atomic_int last_connect_status, last_disconnect_reason, last_enc_status;
static atomic_uint sec_attempt_count;
static atomic_int last_sec_initiate_rc;
static uint8_t addr_type;
static SemaphoreHandle_t reply_lock;
static QueueHandle_t incoming;
static char reply[SETUP_REPLY_CAP]="{\"busy\":false}";
static char assembling[SETUP_PAYLOAD_CAP];
static size_t used;
static uint8_t seq_expected;
static bool receiving;
static uint16_t connection_handle=0xffffu;
typedef struct { char json[SETUP_PAYLOAD_CAP]; } setup_command_t;

static void send_reply(const char *json)
{
    if (!reply_lock) return;
    xSemaphoreTake(reply_lock,portMAX_DELAY);
    snprintf(reply,sizeof(reply),"%s",json);
    xSemaphoreGive(reply_lock);
}

static int access_setup(uint16_t conn,uint16_t handle,
                        struct ble_gatt_access_ctxt *ctxt,void *arg)
{
    (void)handle;
    if (!air_product_ble_pairing_allowed() || conn!=connection_handle)
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    if (arg==(void*)2) {
        if (ctxt->op!=BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_READ_NOT_PERMITTED;
        struct ble_gap_conn_desc desc={0};
        if (ble_gap_conn_find(conn,&desc)) return BLE_ATT_ERR_UNLIKELY;
        const uint8_t encrypted=desc.sec_state.encrypted?1:0;
        return os_mbuf_append(ctxt->om,&encrypted,1)?BLE_ATT_ERR_INSUFFICIENT_RES:0;
    }
    if (arg==(void*)1) {
        if (ctxt->op!=BLE_GATT_ACCESS_OP_READ_CHR)
            return BLE_ATT_ERR_READ_NOT_PERMITTED;
        atomic_fetch_add(&gatt_read_count,1);
        xSemaphoreTake(reply_lock,portMAX_DELAY);
        int rc=os_mbuf_append(ctxt->om,reply,strlen(reply));
        xSemaphoreGive(reply_lock);
        return rc?BLE_ATT_ERR_INSUFFICIENT_RES:0;
    }
    if (ctxt->op!=BLE_GATT_ACCESS_OP_WRITE_CHR)
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    atomic_fetch_add(&gatt_write_count,1);
    uint16_t length=OS_MBUF_PKTLEN(ctxt->om);
    if (length<3 || length>20) { receiving=false; used=0; return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN; }
    uint8_t fragment[20];
    if (os_mbuf_copydata(ctxt->om,0,length,fragment)) return BLE_ATT_ERR_UNLIKELY;
    uint8_t flags=fragment[0],sequence=fragment[1];
    if ((flags&~3u)!=0 || (!flags && !receiving) ||
        (flags&1u && sequence!=0) ||
        (!(flags&1u) && (!receiving || sequence!=seq_expected))) {
        receiving=false;used=0;return BLE_ATT_ERR_INVALID_PDU;
    }
    if (flags&1u) { receiving=true;used=0;seq_expected=0; }
    if (used+length-2>=sizeof(assembling)) {
        receiving=false;used=0;return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    memcpy(assembling+used,fragment+2,length-2);
    used+=length-2;
    seq_expected=(uint8_t)(sequence+1);
    if (flags&2u) {
        assembling[used]='\0';
        setup_command_t command={0};
        memcpy(command.json,assembling,used+1);
        receiving=false;used=0;
        if (xQueueSend(incoming,&command,0)!=pdTRUE) return BLE_ATT_ERR_INSUFFICIENT_RES;
        send_reply("{\"busy\":true}");
        memset(assembling,0,sizeof(assembling));
        memset(&command,0,sizeof(command));
    }
    return 0;
}

static const struct ble_gatt_svc_def services[]={
    {.type=BLE_GATT_SVC_TYPE_PRIMARY,.uuid=&svc_uuid.u,
     .characteristics=(struct ble_gatt_chr_def[]){
        {.uuid=&rx_uuid.u,.access_cb=access_setup,
         .flags=BLE_GATT_CHR_F_WRITE|BLE_GATT_CHR_F_WRITE_ENC},
        {.uuid=&tx_uuid.u,.access_cb=access_setup,.arg=(void*)1,
         .flags=BLE_GATT_CHR_F_READ|BLE_GATT_CHR_F_READ_ENC},
        {.uuid=&state_uuid.u,.access_cb=access_setup,.arg=(void*)2,
         .flags=BLE_GATT_CHR_F_READ},
        {0}}},
    {0}};

static int gap_event(struct ble_gap_event *event,void *arg);
static void advertising(void)
{
    atomic_fetch_add(&advert_attempts,1);
    if (!atomic_load(&ready) || !air_product_ble_pairing_allowed() ||
        atomic_load(&connected) || ble_gap_adv_active()) return;
    /* Service UUID in primary advertisement, local name in scan response.
     * Both fit the legacy 31-byte limit, and Web Bluetooth can filter by
     * the service UUID before opening the system chooser. */
    uint8_t advert[21]={2,0x01,0x06,17,0x07};
    memcpy(advert+5,svc_uuid.value,16);
    char name[20];
    /* Advertising can start before Wi-Fi init in a factory-unbound product.
     * Derive the same suffix directly from the chip MAC, not a Wi-Fi runtime
     * field which is populated by air_network_start. */
    uint8_t mac[6]={0};
    if (esp_read_mac(mac,ESP_MAC_WIFI_STA)!=ESP_OK) return;
    snprintf(name,sizeof(name),"LumaAir-%02X%02X%02X",mac[3],mac[4],mac[5]);
    uint8_t scan[24];
    size_t name_length=strlen(name);
    scan[0]=(uint8_t)(name_length+1);
    scan[1]=0x09;
    memcpy(scan+2,name,name_length);
    int rc=ble_gap_adv_set_data(advert,sizeof(advert));
    if (!rc) rc=ble_gap_adv_rsp_set_data(scan,name_length+2);
    struct ble_gap_adv_params params={.conn_mode=BLE_GAP_CONN_MODE_UND,
                                      .disc_mode=BLE_GAP_DISC_MODE_GEN,
                                      .itvl_min=160,.itvl_max=200};
    if (!rc) rc=ble_gap_adv_start(addr_type,NULL,BLE_HS_FOREVER,&params,gap_event,NULL);
    atomic_store(&last_advert_rc,rc);
    if (rc && rc!=BLE_HS_EALREADY) ESP_LOGW(TAG,"advertise failed: %d",rc);
}
static int gap_event(struct ble_gap_event *event,void *arg)
{
    (void)arg;
    if (event->type==BLE_GAP_EVENT_CONNECT) {
        atomic_store(&last_connect_status,event->connect.status);
        if (event->connect.status==0) {
            atomic_fetch_add(&link_ok_count,1);
            connection_handle=event->connect.conn_handle;
            atomic_store(&connected,true);
            send_reply("{\"busy\":false}");
            ESP_LOGI(TAG,"GAP connected handle=%u",connection_handle);
            /* Android Web Bluetooth successfully discovers the service, but
             * some Android stacks fail the first encrypted GATT write and
             * disconnect without ever completing an ENC_CHANGE. As the BLE
             * peripheral, initiate the Security Request immediately after
             * CONNECT rather than depending on the central to initiate SMP
             * after ATT rejects the first write. Keep WRITE_ENC/READ_ENC:
             * neither credentials nor owner token may travel in plaintext. */
            atomic_fetch_add(&sec_attempt_count,1);
            int sec_rc=ble_gap_security_initiate(connection_handle);
            atomic_store(&last_sec_initiate_rc,sec_rc);
            ESP_LOGI(TAG,"GAP security initiated handle=%u rc=%d",connection_handle,sec_rc);
        } else {
            atomic_fetch_add(&link_fail_count,1);
            ESP_LOGW(TAG,"GAP connect failed status=%d",event->connect.status);
            advertising();
        }
    } else if (event->type==BLE_GAP_EVENT_DISCONNECT) {
        atomic_fetch_add(&disconnect_count,1);
        atomic_store(&last_disconnect_reason,event->disconnect.reason);
        ESP_LOGW(TAG,"GAP disconnected handle=%u reason=%d",connection_handle,
                 event->disconnect.reason);
        connection_handle=0xffffu;
        atomic_store(&connected,false);
        receiving=false;used=0;
        advertising();
    } else if (event->type==BLE_GAP_EVENT_ENC_CHANGE) {
        atomic_store(&last_enc_status,event->enc_change.status);
        if (event->enc_change.status==0) atomic_fetch_add(&enc_ok_count,1);
        else atomic_fetch_add(&enc_fail_count,1);
        ESP_LOGI(TAG,"GAP encryption change status=%d",event->enc_change.status);
    } else if (event->type==BLE_GAP_EVENT_REPEAT_PAIRING) {
        ESP_LOGW(TAG,"GAP repeat pairing requested handle=%u",
                 event->repeat_pairing.conn_handle);
    } else if (event->type==BLE_GAP_EVENT_ADV_COMPLETE) advertising();
    return 0;
}
static void on_sync(void)
{
    int rc=ble_hs_util_ensure_addr(0);
    if (!rc) rc=ble_hs_id_infer_auto(0,&addr_type);
    atomic_store(&last_sync_rc,rc);
    atomic_fetch_add(&sync_count,1);
    atomic_store(&ready,rc==0);
    if (!rc) advertising();
    else ESP_LOGE(TAG,"NimBLE address unavailable: %d",rc);
}
static void on_reset(int reason)
{
    atomic_store(&ready,false);
    ESP_LOGW(TAG,"NimBLE reset: %d",reason);
}
static void host_task(void *unused)
{
    (void)unused;
    nimble_port_run();
    nimble_port_freertos_deinit();
}
esp_err_t air_ble_setup_start(void)
{
    if (!air_product_ble_pairing_allowed()) return ESP_ERR_INVALID_STATE;
    if (atomic_load(&started)) { advertising(); return ESP_OK; }
    reply_lock=xSemaphoreCreateMutex();
    incoming=xQueueCreate(1,sizeof(setup_command_t));
    if (!reply_lock || !incoming) return ESP_ERR_NO_MEM;
    esp_err_t err=nimble_port_init();
    if (err!=ESP_OK) return err;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc=ble_gatts_count_cfg(services);
    if (!rc) rc=ble_gatts_add_svcs(services);
    if (rc) { nimble_port_deinit();return ESP_FAIL; }
    ble_hs_cfg.sync_cb=on_sync;
    ble_hs_cfg.reset_cb=on_reset;
    /* Android expects a durable bond for encrypted GATT data. Pair with Just
     * Works and keep keys in NimBLE's dedicated nimble_bond namespace, which
     * the product's factory-reset routine explicitly clears. */
    ble_hs_cfg.sm_bonding=1;
    ble_hs_cfg.sm_mitm=0;
    ble_hs_cfg.sm_sc=1;
    ble_hs_cfg.sm_io_cap=BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_our_key_dist=BLE_SM_PAIR_KEY_DIST_ENC|BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist=BLE_SM_PAIR_KEY_DIST_ENC|BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.store_status_cb=ble_store_util_status_rr;
    ble_store_config_init();
    nimble_port_freertos_init(host_task);
    atomic_store(&started,true);
    ESP_LOGI(TAG,"BLE commissioning started (unbound/physical window only)");
    return ESP_OK;
}

static bool get_text(const cJSON *item,const char *field,char *out,size_t capacity)
{
    const cJSON *value=cJSON_GetObjectItemCaseSensitive(item,field);
    if (!cJSON_IsString(value) || !value->valuestring ||
        strlen(value->valuestring)>=capacity) return false;
    memcpy(out,value->valuestring,strlen(value->valuestring)+1);
    return true;
}
bool air_ble_setup_poll(air_config_t *config)
{
    if (!atomic_load(&started)) return false;
    if (!air_product_ble_pairing_allowed()) {
        if (ble_gap_adv_active()) ble_gap_adv_stop();
        if (atomic_load(&connected) && connection_handle != 0xffffu) {
            ble_gap_terminate(connection_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    setup_command_t command;
    if (xQueueReceive(incoming,&command,0)!=pdTRUE) return false;
    bool wifi_changed=false;
    cJSON *input=cJSON_Parse(command.json);
    const cJSON *id=cJSON_GetObjectItemCaseSensitive(input,"id");
    const cJSON *op=cJSON_GetObjectItemCaseSensitive(input,"op");
    int request_id=cJSON_IsNumber(id)&&id->valueint>0?id->valueint:0;
    cJSON *result=cJSON_CreateObject();
    if (!result) {cJSON_Delete(input);send_reply("{\"ok\":false,\"error\":\"memory\"}");return false;}
    cJSON_AddNumberToObject(result,"id",request_id);
    cJSON_AddBoolToObject(result,"ok",false);
    const char *error=NULL;
    if (!request_id || !cJSON_IsString(op) || !op->valuestring)
        error="invalid_request";
    else if (!air_product_ble_pairing_allowed()) error="pairing_closed";
    else if (!strcmp(op->valuestring,"info") || !strcmp(op->valuestring,"status")) {
        cJSON_ReplaceItemInObjectCaseSensitive(result,"ok",cJSON_CreateBool(true));
        cJSON_AddNumberToObject(result,"protocol",1);
        cJSON_AddStringToObject(result,"device",air_network_ap_ssid());
        cJSON_AddStringToObject(result,"version",esp_app_get_description()->version);
        cJSON_AddBoolToObject(result,"bound",air_product_setup_complete());
        cJSON_AddStringToObject(result,"wifi",air_network_join_state());
        char ip[16];air_network_get_ip(ip,sizeof(ip));
        cJSON_AddStringToObject(result,"ip",ip);
        cJSON_AddStringToObject(result,"token",air_product_owner_token());
    } else if (!strcmp(op->valuestring,"scan")) {
        esp_err_t err=air_network_scan_request();
        if (err==ESP_OK) cJSON_ReplaceItemInObjectCaseSensitive(result,"ok",cJSON_CreateBool(true));
        else error="wifi_scan_busy";
    } else if (!strcmp(op->valuestring,"networks")) {
        air_wifi_scan_result_t scan;
        air_network_scan_result(&scan);
        cJSON_ReplaceItemInObjectCaseSensitive(result,"ok",cJSON_CreateBool(true));
        cJSON_AddStringToObject(result,"state",
            scan.state==AIR_WIFI_SCAN_DONE?"ready":
            scan.state==AIR_WIFI_SCAN_FAILED?"error":"scanning");
        cJSON *nets=cJSON_AddArrayToObject(result,"networks");
        for (unsigned i=0;i<scan.count && i<5 && nets;++i) {
            cJSON *row=cJSON_CreateObject();
            if (!row) break;
            cJSON_AddStringToObject(row,"ssid",scan.networks[i].ssid);
            cJSON_AddNumberToObject(row,"rssi",scan.networks[i].rssi);
            cJSON_AddBoolToObject(row,"secured",scan.networks[i].secured);
            cJSON_AddBoolToObject(row,"supported",scan.networks[i].supported);
            cJSON_AddItemToArray(nets,row);
        }
    } else if (!strcmp(op->valuestring,"wifi")) {
        char ssid[AIR_WIFI_SSID_CAP],password[AIR_WIFI_PASSWORD_CAP];
        bool valid=get_text(input,"ssid",ssid,sizeof(ssid)) && ssid[0] &&
                   get_text(input,"password",password,sizeof(password)) &&
                   (!password[0] || (strlen(password)>=8 && strlen(password)<=63));
        if (!valid) error="invalid_wifi";
        else if (!config) error="unavailable";
        else {
            air_config_t next=*config;
            snprintf(next.wifi_ssid,sizeof(next.wifi_ssid),"%s",ssid);
            snprintf(next.wifi_password,sizeof(next.wifi_password),"%s",password);
            if (air_config_save(&next)!=ESP_OK) error="save_failed";
            else {
                *config=next;
                wifi_changed=true;
                cJSON_ReplaceItemInObjectCaseSensitive(result,"ok",cJSON_CreateBool(true));
                cJSON_AddStringToObject(result,"state","connecting");
            }
            memset(&next,0,sizeof(next));
        }
        memset(password,0,sizeof(password));
    } else error="unsupported";
    if (error) cJSON_AddStringToObject(result,"error",error);
    char encoded[SETUP_REPLY_CAP];
    if (!cJSON_PrintPreallocated(result,encoded,sizeof(encoded),false)) {
        snprintf(encoded,sizeof(encoded),"{\"id\":%d,\"ok\":false,\"error\":\"reply_too_large\"}",request_id);
    }
    send_reply(encoded);
    cJSON_Delete(result);
    cJSON_Delete(input);
    memset(&command,0,sizeof(command));
    return wifi_changed;
}
bool air_ble_setup_connected(void) { return atomic_load(&connected); }
void air_ble_setup_diagnostics(char *out, size_t capacity)
{
    if (!out || !capacity) return;
    snprintf(out,capacity,"start=%d ready=%d sync=%lu sync_rc=%d allowed=%d advertising=%d adv_calls=%lu adv_rc=%d connected=%d link_ok=%lu link_fail=%lu link_rc=%d disconnects=%lu disc_reason=%d sec_attempts=%lu sec_rc=%d enc_ok=%lu enc_fail=%lu enc_rc=%d gatt_read=%lu gatt_write=%lu",
             atomic_load(&started),atomic_load(&ready),
             (unsigned long)atomic_load(&sync_count),atomic_load(&last_sync_rc),
             air_product_ble_pairing_allowed(),ble_gap_adv_active(),
             (unsigned long)atomic_load(&advert_attempts),atomic_load(&last_advert_rc),
             atomic_load(&connected),
             (unsigned long)atomic_load(&link_ok_count),
             (unsigned long)atomic_load(&link_fail_count),
             atomic_load(&last_connect_status),
             (unsigned long)atomic_load(&disconnect_count),
             atomic_load(&last_disconnect_reason),
             (unsigned long)atomic_load(&sec_attempt_count),
             atomic_load(&last_sec_initiate_rc),
             (unsigned long)atomic_load(&enc_ok_count),
             (unsigned long)atomic_load(&enc_fail_count),
             atomic_load(&last_enc_status),
             (unsigned long)atomic_load(&gatt_read_count),
             (unsigned long)atomic_load(&gatt_write_count));
}
