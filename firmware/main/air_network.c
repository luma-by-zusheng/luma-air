#include "air_network.h"
#include "air_network_retry.h"
#include "air_evtlog.h"
#include "air_lock.h"
#include "air_product.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>
#include <sys/time.h>
#include <time.h>

#include "esp_attr.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "ping/ping_sock.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"



static const char *TAG = "air_net";
/* Credentials exist, so the station interface is present and a station can be
   started at any time. The radio itself runs in three situations: the setup
   hotspot, the boot of a full-function device, and an on-demand wake from the
   BLE control plane. */
static bool s_wifi_configured;
/* A low-power device must not join the WLAN until the control plane asks for
   it: the interface exists, the connection is held back. */
static bool s_sta_wanted;
static bool s_started;
static atomic_bool s_sta_connected;
static bool s_sntp_started;
static atomic_bool s_sntp_synced;
static atomic_bool s_http_time_running;
static int64_t s_http_time_due_us;
static int64_t s_connect_started_us;
/* Deferred Flash event log flags so lwIP / sys_evt / ping callbacks never
   perform SPI Flash writes or mutex waits on small system task stacks. */
static atomic_bool s_log_sntp_pending;
static atomic_bool s_log_probe_fail_pending;
static bool s_log_disconn_pending;
static int16_t s_log_disconn_reason;
static bool s_log_disconn_sched;
static bool s_log_got_ip_pending;
static uint8_t s_log_got_ip_ch;
static int16_t s_log_got_ip_rssi;
static uint16_t s_log_got_ip_ms;
static char s_log_got_ip_addr[16];
static int64_t s_retry_at_us;
static int64_t s_connect_deadline_us;
static int64_t s_setup_until_us;
static bool s_probe_enabled;
static esp_ping_handle_t s_ping;
static uint32_t s_ping_gateway;
static int64_t s_probe_due_us;
static atomic_bool s_probe_running, s_recovery_pending;
static int64_t s_recovery_retry_at_us;
static portMUX_TYPE s_retry_lock = portMUX_INITIALIZER_UNLOCKED;
static air_net_retry_policy_t s_retry_policy;
static uint32_t s_good_response_epoch, s_probe_started_epoch;
static uint32_t s_association_epoch, s_probe_association_epoch;
static bool s_disconnect_scheduled, s_disconnect_required;
static char s_sta_ip[16];
static char s_ap_ssid[33];
static char s_ap_mac[18];
static char s_device_id[7];
/* The high bit excludes new jobs while Wi-Fi is suspended. */
static atomic_uint s_work;
static atomic_bool s_suspended;
static atomic_uint s_join_reason;
static wifi_config_t s_pending_wifi;
static bool s_wifi_apply_pending;
static air_wifi_scan_result_t s_scan;
static atomic_bool s_scan_done;
static atomic_uint s_scan_status;
static int64_t s_scan_deadline_us;
static bool s_scan_prepared;
static atomic_bool s_scan_draining;
/* Persisted across Light Sleep and Deep Sleep in RTC slow memory so Wi-Fi wake
   uses single-channel fast scan (~0.5 s) instead of full 1-13 channel scan (~3 s). */
static RTC_DATA_ATTR uint8_t s_fast_channel;
static RTC_DATA_ATTR uint8_t s_fast_bssid[6];
static RTC_DATA_ATTR char s_fast_ssid[33];
static RTC_DATA_ATTR bool s_fast_valid;
#define SUSPENDED (1u << 31)
#define RECOVERING (1u << 30)

/* Howard Hinnant civil-to-days algorithm (UTC). */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= (m <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? (unsigned)-3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

bool air_network_sync_clock_from_http_date(const char *http_date, const char *source)
{
    if (!http_date || !http_date[0]) return false;
    const char *comma = strchr(http_date, ',');
    if (!comma) return false;
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    char mon[8] = {0};
    if (sscanf(comma + 1, " %d %3s %d %d:%d:%d", &day, mon, &year, &hh, &mm, &ss) != 6)
        return false;
    static const char *const months[12] = {
        "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"
    };
    unsigned m = 0;
    for (unsigned i = 0; i < 12; ++i) {
        if (strncasecmp(mon, months[i], 3) == 0) { m = i + 1; break; }
    }
    if (m == 0 || year < 2024 || year > 2099 || day < 1 || day > 31 ||
        hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) {
        return false;
    }
    int64_t secs = days_from_civil(year, m, (unsigned)day) * 86400LL +
                   hh * 3600LL + mm * 60LL + ss;
    if (secs < 1704067200LL) return false;

    time_t cur = time(NULL);
    bool was_unset = cur < 1704067200;
    bool drifted = !atomic_load(&s_sntp_synced) && (cur < secs - 60 || cur > secs + 60);
    if (!was_unset && !drifted) return false;

    struct timeval tv = {.tv_sec = (time_t)secs, .tv_usec = 0};
    if (settimeofday(&tv, NULL) != 0) return false;
    ESP_LOGW(TAG, "system clock synced via HTTP Date (%s): %lld",
             source ? source : "http", (long long)secs);
    air_evtlog_record(AIR_EVT_CAT_NET, AIR_EVT_NET_TIME_SYNC, AIR_EVT_LVL_INFO,
                      0, 0, was_unset ? 1 : 2, 0, 0, 0, 0, 0,
                      source ? source : "http_date");
    return true;
}

static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    bool first = !atomic_exchange(&s_sntp_synced, true);
    if (first) {
        atomic_store(&s_log_sntp_pending, true);
    }
}

static esp_err_t http_time_event_cb(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value &&
        strcasecmp(evt->header_key, "Date") == 0) {
        air_network_sync_clock_from_http_date(evt->header_value, "http_204");
    }
    return ESP_OK;
}

static void http_time_fallback_task(void *unused)
{
    (void)unused;
    if (time(NULL) < 1704067200 && air_network_sta_connected() && air_network_work_begin()) {
        esp_http_client_config_t cfg = {
            .url = "http://connect.rom.miui.com/generate_204",
            .method = HTTP_METHOD_HEAD,
            .event_handler = http_time_event_cb,
            .timeout_ms = 4000,
            .buffer_size = 512,
            .buffer_size_tx = 512,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client) {
            esp_err_t err = esp_http_client_perform(client);
            int status = (err == ESP_OK) ? esp_http_client_get_status_code(client) : 0;
            if (status > 0) air_network_response_received();
            esp_http_client_cleanup(client);
        }
        air_network_work_end();
    }
    if (time(NULL) < 1704067200) {
        s_http_time_due_us = esp_timer_get_time() + 30000000LL;
    } else {
        s_http_time_due_us = 0;
    }
    atomic_store(&s_http_time_running, false);
    vTaskDelete(NULL);
}

static void apply_sta_fast_hint(wifi_config_t *sta)
{
    if (s_fast_valid && s_fast_channel >= 1 && s_fast_channel <= 13 &&
        strcmp(s_fast_ssid, (const char *)sta->sta.ssid) == 0) {
        sta->sta.channel = s_fast_channel;
        sta->sta.bssid_set = true;
        memcpy(sta->sta.bssid, s_fast_bssid, 6);
        sta->sta.scan_method = WIFI_FAST_SCAN;
    } else {
        sta->sta.channel = 0;
        sta->sta.bssid_set = false;
        memset(sta->sta.bssid, 0, 6);
        sta->sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    }
}

void air_network_response_received(void)
{
    portENTER_CRITICAL(&s_retry_lock);
    if (s_sta_connected && !air_network_suspended()) {
        air_net_retry_response(&s_retry_policy, false);
        ++s_good_response_epoch;
        atomic_store(&s_recovery_pending, false);
        s_disconnect_required = false;
    }
    portEXIT_CRITICAL(&s_retry_lock);
}

void air_network_retry_status(air_network_retry_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_retry_lock);
    out->reconnect_failures = s_retry_policy.reconnect_failures;
    out->probe_failures = s_retry_policy.consecutive_probe_failures;
    out->gateway_verified = s_retry_policy.gateway_verified;
    out->reconnect_pending = atomic_load(&s_recovery_pending) || s_disconnect_required;
    int64_t remaining = (s_disconnect_required ? s_recovery_retry_at_us : s_retry_at_us) -
                        esp_timer_get_time();
    out->retry_remaining_ms = remaining > 0 ? (uint32_t)((remaining + 999) / 1000) : 0;
    portEXIT_CRITICAL(&s_retry_lock);
}

/* stop/delete do not join the ping task. Callbacks from a previous radio
 * association must never verify or reset the current link. Lock held. */
static bool probe_current(void)
{
    return s_probe_association_epoch == s_association_epoch &&
           s_sta_connected && !air_network_suspended();
}

static void probe_success(esp_ping_handle_t handle, void *unused)
{
    (void)handle; (void)unused;
    portENTER_CRITICAL(&s_retry_lock);
    if (probe_current()) {
        air_net_retry_response(&s_retry_policy, true);
        ++s_good_response_epoch;
        atomic_store(&s_recovery_pending, false);
        s_disconnect_required = false;
    }
    portEXIT_CRITICAL(&s_retry_lock);
}

static void probe_timeout(esp_ping_handle_t handle, void *unused)
{
    (void)handle; (void)unused;
    bool broken = false;
    portENTER_CRITICAL(&s_retry_lock);
    if (probe_current()) {
        if (s_good_response_epoch != s_probe_started_epoch)
            air_net_retry_response(&s_retry_policy, false);
        else broken = air_net_retry_probe_timeout(&s_retry_policy);
    }
    if (broken) atomic_store(&s_recovery_pending, true);
    portEXIT_CRITICAL(&s_retry_lock);
    if (broken) {
        ESP_LOGW(TAG, "gateway probe failed 3 times; scheduling bounded STA recovery");
        atomic_store(&s_log_probe_fail_pending, true);
    }
}

static void probe_end(esp_ping_handle_t handle, void *unused)
{
    (void)handle; (void)unused;
    portENTER_CRITICAL(&s_retry_lock);
    if (probe_current())
        s_probe_due_us = esp_timer_get_time() + (int64_t)AIR_NET_PING_INTERVAL_MS * 1000;
    atomic_store(&s_probe_running, false);
    portEXIT_CRITICAL(&s_retry_lock);
}

static void probe_defer(uint32_t delay_ms)
{
    portENTER_CRITICAL(&s_retry_lock);
    s_probe_due_us = esp_timer_get_time() + (int64_t)delay_ms * 1000;
    portEXIT_CRITICAL(&s_retry_lock);
}

static void network_probe_poll(void)
{
    portENTER_CRITICAL(&s_retry_lock);
    bool due = s_probe_enabled && s_sta_connected && !air_network_suspended() &&
        !atomic_load(&s_probe_running) && esp_timer_get_time() >= s_probe_due_us &&
        atomic_load(&s_work) == 0;
    uint32_t association = s_association_epoch;
    portEXIT_CRITICAL(&s_retry_lock);
    if (!due) return;
    /* Network probes are best-effort: under memory pressure, do not allocate
     * another socket or task just to run the watchdog. */
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info = {0};
    if (!netif || esp_netif_get_ip_info(netif, &info) != ESP_OK || !info.gw.addr) {
        probe_defer(AIR_NET_PING_INTERVAL_MS);
        return;
    }
    if (s_ping && s_ping_gateway != info.gw.addr) {
        esp_ping_delete_session(s_ping);
        s_ping = NULL;
    }
    if (!s_ping) {
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 8192) {
            probe_defer(10000);
            return;
        }
        esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
        config.count = 1;
        config.interval_ms = 1000;
        config.timeout_ms = AIR_NET_PING_TIMEOUT_MS;
        config.data_size = 8;
        config.task_stack_size = 2304;
        char address[16];
        esp_ip4addr_ntoa(&info.gw, address, sizeof(address));
        if (!ipaddr_aton(address, &config.target_addr)) {
            probe_defer(AIR_NET_PING_INTERVAL_MS);
            return;
        }
        esp_ping_callbacks_t callbacks = {
            .on_ping_success = probe_success, .on_ping_timeout = probe_timeout,
            .on_ping_end = probe_end,
        };
        if (esp_ping_new_session(&config, &callbacks, &s_ping) != ESP_OK) {
            probe_defer(AIR_NET_PING_INTERVAL_MS);
            return;
        }
        s_ping_gateway = info.gw.addr;
    }
    portENTER_CRITICAL(&s_retry_lock);
    if (association != s_association_epoch || !s_sta_connected || air_network_suspended()) {
        portEXIT_CRITICAL(&s_retry_lock);
        return;
    }
    s_probe_started_epoch = s_good_response_epoch;
    s_probe_association_epoch = association;
    atomic_store(&s_probe_running, true);
    portEXIT_CRITICAL(&s_retry_lock);
    if (esp_ping_start(s_ping) != ESP_OK) {
        atomic_store(&s_probe_running, false);
        probe_defer(AIR_NET_PING_INTERVAL_MS);
    }
}

static void sta_retry_schedule(void)
{
    uint32_t delay;
    portENTER_CRITICAL(&s_retry_lock);
    delay = air_net_retry_disconnected(&s_retry_policy, (uint32_t)esp_timer_get_time());
    s_retry_at_us = esp_timer_get_time() + (int64_t)delay * 1000;
    portEXIT_CRITICAL(&s_retry_lock);
    ESP_LOGW(TAG, "STA offline; reconnect backoff %lu ms", (unsigned long)delay);
}

bool air_network_work_begin(void)
{
    if (air_lock_active()) return false;
    unsigned value = atomic_load(&s_work);
    do { if (value & (SUSPENDED | RECOVERING)) return false; }
    while (!atomic_compare_exchange_weak(&s_work, &value, value + 1));
    return true;
}
void air_network_work_end(void) { atomic_fetch_sub(&s_work, 1); }
bool air_network_suspended(void) { return atomic_load(&s_suspended) || (atomic_load(&s_work) & SUSPENDED); }
bool air_network_setup_active(void)
{
    wifi_mode_t mode;
    return esp_wifi_get_mode(&mode) == ESP_OK && (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA);
}

static esp_err_t radio_start(wifi_mode_t mode)
{
    esp_err_t err = esp_wifi_set_mode(mode);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) return err;
    s_started = true;
    atomic_store(&s_suspended, false);
    atomic_store(&s_work, 0);
    portENTER_CRITICAL(&s_retry_lock);
    s_retry_at_us = esp_timer_get_time();
    s_connect_deadline_us = 0;
    s_probe_due_us = esp_timer_get_time() + 10000000;
    atomic_store(&s_recovery_pending, false);
    portEXIT_CRITICAL(&s_retry_lock);
    ESP_LOGI(TAG, "Wi-Fi radio started: mode=%d, station_wanted=%d", mode, s_sta_wanted);
    return ESP_OK;
}

esp_err_t air_network_suspend(void)
{
    if (!s_started) return ESP_ERR_INVALID_STATE;
    unsigned empty = 0;
    if (!atomic_compare_exchange_strong(&s_work, &empty, SUSPENDED)) return ESP_ERR_INVALID_STATE;
    atomic_store(&s_suspended, true);
    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK) { atomic_store(&s_suspended, false); atomic_store(&s_work, 0); return err; }
    s_started = false;
    portENTER_CRITICAL(&s_retry_lock);
    s_sta_connected = false;
    s_sta_ip[0] = '\0';
    s_retry_at_us = 0;
    s_connect_deadline_us = 0;
    atomic_store(&s_recovery_pending, false);
    ++s_association_epoch;
    s_disconnect_scheduled = s_disconnect_required = false;
    air_net_retry_new_association(&s_retry_policy);
    portEXIT_CRITICAL(&s_retry_lock);
    ESP_LOGI(TAG, "Wi-Fi radio stopped (on-demand management only)");
    return ESP_OK;
}

/* The station is the management path. A device with no credentials has no WLAN
   to join, so the setup hotspot is the only surface that can be reached. */
esp_err_t air_network_resume(void)
{
    if (air_lock_active()) return ESP_ERR_INVALID_STATE;
    if (!air_network_suspended()) return ESP_OK;
    return radio_start(s_wifi_configured ? WIFI_MODE_STA : WIFI_MODE_AP);
}

esp_err_t air_network_wake(void)
{
    if (!s_wifi_configured) return air_network_open_setup();
    bool was_suspended = air_network_suspended();
    esp_err_t err = air_network_resume();
    if (err != ESP_OK) return err;
    /* This only grants permission; the retry loop does the connecting. The radio
       may already be up as the recovery hotspot and that is enough, because the
       station interface is in the mode whenever credentials exist. */
    s_sta_wanted = true;
    /* A physical key is not permission to hammer the AP. Preserve backoff
     * after an unsuccessful connection; only an actual radio wake or an
     * otherwise unscheduled disconnected station may connect immediately. */
    portENTER_CRITICAL(&s_retry_lock);
    if (was_suspended || !s_sta_connected) {
        s_retry_at_us = esp_timer_get_time();
        s_connect_deadline_us = 0;
    }
    portEXIT_CRITICAL(&s_retry_lock);
    ESP_LOGI(TAG, "wake: configured=%d started_before=%d", s_wifi_configured, s_started);
    return ESP_OK;
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        portENTER_CRITICAL(&s_retry_lock);
        if (atomic_exchange(&s_scan_draining, false)) {
            portEXIT_CRITICAL(&s_retry_lock);
            return;
        }
        wifi_event_sta_scan_done_t *event = data;
        atomic_store(&s_scan_status, event->status);
        atomic_store(&s_scan_done, true);
        portEXIT_CRITICAL(&s_retry_lock);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START && s_sta_wanted) {
        portENTER_CRITICAL(&s_retry_lock);
        s_retry_at_us = esp_timer_get_time();
        portEXIT_CRITICAL(&s_retry_lock);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = data;
        atomic_store(&s_join_reason, event->reason);
        portENTER_CRITICAL(&s_retry_lock);
        s_sta_connected = false;
        s_sta_ip[0] = '\0';
        s_connect_deadline_us = 0;
        atomic_store(&s_recovery_pending, false);
        ++s_association_epoch;
        air_net_retry_new_association(&s_retry_policy);
        bool scheduled = s_disconnect_scheduled;
        s_disconnect_scheduled = s_disconnect_required = false;
        portEXIT_CRITICAL(&s_retry_lock);
        if (s_sta_wanted && !air_network_suspended()) {
            ESP_LOGW(TAG, "station disconnected (reason %d)", event->reason);
            portENTER_CRITICAL(&s_retry_lock);
            s_log_disconn_pending = true;
            s_log_disconn_reason = (int16_t)event->reason;
            s_log_disconn_sched = scheduled;
            portEXIT_CRITICAL(&s_retry_lock);
            if (!scheduled) {
                /* Drop cached channel/BSSID on connection failure so the next retry
                   falls back to full all-channel scan if the router moved channels. */
                s_fast_valid = false;
                s_fast_channel = 0;
                sta_retry_schedule();
            }
        } else {
            portENTER_CRITICAL(&s_retry_lock);
            s_retry_at_us = 0;
            portEXIT_CRITICAL(&s_retry_lock);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        atomic_store(&s_join_reason, 0);
        ip_event_got_ip_t *event = data;
        portENTER_CRITICAL(&s_retry_lock);
        esp_ip4addr_ntoa(&event->ip_info.ip, s_sta_ip, sizeof(s_sta_ip));
        s_sta_connected = true;
        s_connect_deadline_us = 0;
        s_retry_at_us = 0;
        s_probe_due_us = esp_timer_get_time() + 10000000;
        ++s_association_epoch;
        s_disconnect_scheduled = s_disconnect_required = false;
        /* GOT_IP may reuse a lease; wait for an actual peer response before
         * resetting reconnect backoff. */
        air_net_retry_new_association(&s_retry_policy); /* ICMP verification is per association. */
        atomic_store(&s_recovery_pending, false);
        portEXIT_CRITICAL(&s_retry_lock);
        ESP_LOGI(TAG, "station ready, IP %s", s_sta_ip);
        wifi_ap_record_t ap = {0};
        uint8_t ch = 0;
        int rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK && ap.primary >= 1 && ap.primary <= 13 && ap.ssid[0]) {
            ch = ap.primary;
            rssi = ap.rssi;
            s_fast_channel = ap.primary;
            memcpy(s_fast_bssid, ap.bssid, 6);
            snprintf(s_fast_ssid, sizeof(s_fast_ssid), "%s", (const char *)ap.ssid);
            s_fast_valid = true;
        }
        int64_t conn_us = s_connect_started_us ? (esp_timer_get_time() - s_connect_started_us) : 0;
        uint16_t conn_ms = conn_us > 0 ? (uint16_t)((conn_us / 1000LL) > 65535LL ? 65535u : (conn_us / 1000LL)) : 0u;
        s_connect_started_us = 0;
        portENTER_CRITICAL(&s_retry_lock);
        s_log_got_ip_pending = true;
        s_log_got_ip_ch = ch;
        s_log_got_ip_rssi = (int16_t)rssi;
        s_log_got_ip_ms = conn_ms;
        snprintf(s_log_got_ip_addr, sizeof(s_log_got_ip_addr), "%s", s_sta_ip);
        portEXIT_CRITICAL(&s_retry_lock);
        if (!s_sntp_started) {
            esp_sntp_config_t clock_config = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
                3, ESP_SNTP_SERVER_LIST("ntp.aliyun.com", "ntp.tencent.com", "cn.pool.ntp.org"));
            clock_config.sync_cb = sntp_sync_cb;
            esp_err_t clock_err = esp_netif_sntp_init(&clock_config);
            s_sntp_started = clock_err == ESP_OK;
            if (clock_err != ESP_OK) ESP_LOGW(TAG, "time sync start failed: %s", esp_err_to_name(clock_err));
        }
        if (time(NULL) < 1704067200) {
            s_http_time_due_us = esp_timer_get_time() + 3000000LL;
        } else {
            s_http_time_due_us = 0;
        }
    }
}

esp_err_t air_network_start(const air_config_t *config)
{
    if (config == NULL) return ESP_ERR_INVALID_ARG;
    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK) return err;
    snprintf(s_device_id, sizeof(s_device_id), "%02x%02x%02x", mac[3], mac[4], mac[5]);
    err = esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    if (err != ESP_OK) return err;
    snprintf(s_ap_mac, sizeof(s_ap_mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "LumaAir-%02X%02X%02X", mac[3], mac[4], mac[5]);

    err = esp_netif_init();
    if (err != ESP_OK) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK) return err;
    if (!esp_netif_create_default_wifi_ap()) return ESP_FAIL;
    if (!esp_netif_create_default_wifi_sta()) return ESP_FAIL;
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init);
    if (err != ESP_OK) return err;
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) return err;
    err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
    if (err != ESP_OK) return err;
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL);
    if (err != ESP_OK) return err;

    wifi_config_t ap = {0};
    size_t ssid_len = strlen(s_ap_ssid);
    memcpy(ap.ap.ssid, s_ap_ssid, ssid_len);
    ap.ap.ssid_len = ssid_len;
#if CONFIG_LUMA_WIFI_PRODUCT
    ap.ap.authmode = WIFI_AUTH_OPEN;
#else
    memcpy(ap.ap.password, "25845600", sizeof("25845600"));
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
#endif
    ap.ap.channel = 1;
    ap.ap.max_connection = 2;
    s_wifi_configured = air_config_has_wifi(config);
    s_sta_wanted = !config->ble_only && s_wifi_configured;
    s_probe_enabled = !config->ble_only;
    /* The station joins the mode as soon as credentials exist, because
       esp_wifi_set_config() refuses an interface the mode does not carry and the
       on-demand wake has to find a configured station. Only a full-function
       device joins the WLAN at boot; a low-power device keeps the recovery
       hotspot and waits to be asked. */
    wifi_mode_t initial_mode = s_wifi_configured ? WIFI_MODE_APSTA : WIFI_MODE_AP;
#if CONFIG_LUMA_WIFI_PRODUCT
    if (s_wifi_configured) initial_mode = WIFI_MODE_STA;
#endif
    err = esp_wifi_set_mode(initial_mode);
    if (err != ESP_OK) return err;
    /* AP configuration requires the interface present, even on normal boots. */
#if CONFIG_LUMA_WIFI_PRODUCT
    if (s_wifi_configured) err = esp_wifi_set_mode(WIFI_MODE_APSTA);
#endif
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) return err;
    if (s_wifi_configured) {
        wifi_config_t sta = {0};
        memcpy(sta.sta.ssid, config->wifi_ssid, strlen(config->wifi_ssid));
        memcpy(sta.sta.password, config->wifi_password, strlen(config->wifi_password));
        sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        apply_sta_fast_hint(&sta);
        err = esp_wifi_set_config(WIFI_IF_STA, &sta);
        if (err != ESP_OK) return err;
    }
    /* BLE is the steady-state transport. Configure interfaces for future
       management requests but DO NOT start a recovery AP at every BLE boot.
       A USB/BLE wake or a deliberate key-2 hold can start Wi-Fi later. */
    if (air_lock_active() || config->ble_only) {
        s_sta_wanted = false;
        atomic_store(&s_suspended, true);
        atomic_store(&s_work, SUSPENDED);
        ESP_LOGI(TAG, "Wi-Fi configured but kept OFF at boot: ble_only=%d locked=%d",
                 config->ble_only, air_lock_active());
        return ESP_OK;
    }
#if CONFIG_LUMA_WIFI_PRODUCT
    err = esp_wifi_set_mode(initial_mode);
    if (err != ESP_OK) return err;
#endif
    err = esp_wifi_start();
    if (err == ESP_OK) {
        s_started = true;
        ESP_LOGI(TAG, "setup AP %s at http://192.168.4.1/", s_ap_ssid);
        ESP_LOGI(TAG, "station target \"%s\" wanted=%d", s_wifi_configured ? "set" : "none", s_sta_wanted);
    }
    return err;
}

/* The driver call is asynchronous. Arm recovery before calling it, so a
 * missing DISCONNECTED event cannot strand the retry loop. The eventual
 * event consumes this flag without counting the same failure twice. */
static void sta_disconnect_retry(bool recovery)
{
    portENTER_CRITICAL(&s_retry_lock);
    /* A business reply may have arrived after poll took its snapshot. */
    if (recovery && !s_disconnect_required &&
        !(s_sta_connected && atomic_load(&s_recovery_pending))) {
        portEXIT_CRITICAL(&s_retry_lock);
        return;
    }
    if (!recovery && (s_sta_connected || !s_connect_deadline_us ||
                      esp_timer_get_time() < s_connect_deadline_us)) {
        portEXIT_CRITICAL(&s_retry_lock);
        return;
    }
    bool connected = s_sta_connected;
    bool gateway_verified = s_retry_policy.gateway_verified;
    char ip[sizeof(s_sta_ip)];
    memcpy(ip, s_sta_ip, sizeof(ip));
    s_disconnect_scheduled = true;
    s_sta_connected = false;
    s_sta_ip[0] = '\0';
    s_connect_deadline_us = 0;
    ++s_association_epoch;
    uint32_t association = s_association_epoch;
    air_net_retry_new_association(&s_retry_policy);
    atomic_store(&s_recovery_pending, false);
    s_disconnect_required = false;
    s_recovery_retry_at_us = esp_timer_get_time() + 10000000;
    portEXIT_CRITICAL(&s_retry_lock);
    ESP_LOGW(TAG, "%s; requesting backed-off STA recovery",
             recovery ? "STA unresponsive" : "STA association timed out");
    sta_retry_schedule();
    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_retry_lock);
        /* No driver transition occurred. Keep its actual association usable
         * and retry disconnect in 10s instead of connecting an already-joined
         * station forever. A concurrently delivered driver event wins. */
        if (association == s_association_epoch) {
            s_sta_connected = connected;
            memcpy(s_sta_ip, ip, sizeof(s_sta_ip));
            s_retry_policy.gateway_verified = gateway_verified;
            s_disconnect_scheduled = false;
            s_disconnect_required = true;
            s_retry_at_us = 0;
            atomic_store(&s_recovery_pending, connected);
        }
        portEXIT_CRITICAL(&s_retry_lock);
        ESP_LOGW(TAG, "STA disconnect request failed: %s; retrying in 10s", esp_err_to_name(err));
    }
}

esp_err_t air_network_scan_request(void)
{
    portENTER_CRITICAL(&s_retry_lock);
    if (atomic_load(&s_scan_draining)) {
        portEXIT_CRITICAL(&s_retry_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_scan.state == AIR_WIFI_SCAN_QUEUED || s_scan.state == AIR_WIFI_SCAN_RUNNING) {
        portEXIT_CRITICAL(&s_retry_lock);
        return ESP_OK;
    }
    if (!air_network_work_begin()) {
        portEXIT_CRITICAL(&s_retry_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_scan.state = AIR_WIFI_SCAN_QUEUED;
    s_scan_prepared = false;
    s_scan_deadline_us = esp_timer_get_time() + 12000000;
    atomic_store(&s_scan_done, false);
    portEXIT_CRITICAL(&s_retry_lock);
    return ESP_OK;
}

void air_network_scan_result(air_wifi_scan_result_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_retry_lock);
    *out = s_scan;
    portEXIT_CRITICAL(&s_retry_lock);
}

static void scan_finish(bool ok)
{
    portENTER_CRITICAL(&s_retry_lock);
    s_scan.state = ok ? AIR_WIFI_SCAN_DONE : AIR_WIFI_SCAN_FAILED;
    portEXIT_CRITICAL(&s_retry_lock);
    air_network_work_end();
}

static void scan_cancel(void)
{
    air_wifi_scan_result_t result;
    air_network_scan_result(&result);
    if (result.state != AIR_WIFI_SCAN_QUEUED && result.state != AIR_WIFI_SCAN_RUNNING) return;
    portENTER_CRITICAL(&s_retry_lock);
    bool stop = result.state == AIR_WIFI_SCAN_RUNNING && !atomic_load(&s_scan_done);
    if (stop) atomic_store(&s_scan_draining, true);
    portEXIT_CRITICAL(&s_retry_lock);
    if (stop) {
        if (esp_wifi_scan_stop() != ESP_OK) atomic_store(&s_scan_draining, false);
    }
    esp_wifi_clear_ap_list();
    scan_finish(false);
}

/* One driver-control task owns scanning, connection and configuration. The
   request keeps the radio awake; HTTP only reads a small, locked snapshot. */
static bool scan_poll(void)
{
    air_wifi_scan_state_t state;
    portENTER_CRITICAL(&s_retry_lock);
    state = s_scan.state;
    portEXIT_CRITICAL(&s_retry_lock);
    if (state != AIR_WIFI_SCAN_QUEUED && state != AIR_WIFI_SCAN_RUNNING) return false;
    if (s_wifi_apply_pending || (esp_timer_get_time() >= s_scan_deadline_us &&
                                !atomic_load(&s_scan_done))) {
        scan_cancel();
        return false;
    }
    if (state == AIR_WIFI_SCAN_QUEUED) {
        if (!s_scan_prepared) {
            wifi_mode_t mode;
            esp_err_t err = esp_wifi_get_mode(&mode);
            if (err == ESP_OK && mode == WIFI_MODE_AP) err = esp_wifi_set_mode(WIFI_MODE_APSTA);
            if (err == ESP_OK && !s_sta_connected && s_connect_deadline_us) {
                err = esp_wifi_disconnect();
                if (err == ESP_ERR_WIFI_NOT_CONNECT) err = ESP_OK;
                s_connect_deadline_us = 0;
                if (err == ESP_OK && !s_retry_at_us)
                    s_retry_at_us = esp_timer_get_time() + 500000;
            }
            if (err != ESP_OK) { scan_finish(false); return false; }
            s_scan_prepared = true;
        }
        const wifi_scan_config_t config = { .show_hidden = false };
        esp_err_t err = esp_wifi_scan_start(&config, false);
        if (err == ESP_ERR_WIFI_STATE) return true; /* disconnect is asynchronous */
        if (err != ESP_OK) { scan_finish(false); return false; }
        portENTER_CRITICAL(&s_retry_lock);
        s_scan.state = AIR_WIFI_SCAN_RUNNING;
        portEXIT_CRITICAL(&s_retry_lock);
    } else if (atomic_exchange(&s_scan_done, false)) {
        wifi_ap_record_t records[AIR_WIFI_SCAN_MAX];
        uint16_t count = AIR_WIFI_SCAN_MAX;
        esp_err_t err = esp_wifi_scan_get_ap_records(&count, records);
        if (err != ESP_OK) esp_wifi_clear_ap_list();
        if (err == ESP_OK && atomic_load(&s_scan_status) == 0) {
            portENTER_CRITICAL(&s_retry_lock);
            s_scan.count = 0;
            for (uint16_t i = 0; i < count; ++i) {
                if (!records[i].ssid[0]) continue;
                bool secured = records[i].authmode != WIFI_AUTH_OPEN;
                bool duplicate = false;
                for (uint8_t j = 0; j < s_scan.count; ++j)
                    if (!strcmp(s_scan.networks[j].ssid, (const char *)records[i].ssid) &&
                        s_scan.networks[j].secured == secured) duplicate = true;
                if (duplicate) continue; /* SDK returns strongest AP first */
                air_wifi_scan_entry_t *entry = &s_scan.networks[s_scan.count++];
                memcpy(entry->ssid, records[i].ssid, 32);
                entry->ssid[32] = 0;
                entry->rssi = records[i].rssi;
                entry->secured = secured;
                entry->supported = records[i].authmode != WIFI_AUTH_WEP &&
                                   records[i].authmode != WIFI_AUTH_WPA2_ENTERPRISE;
            }
            portEXIT_CRITICAL(&s_retry_lock);
            scan_finish(true);
        } else scan_finish(false);
        return false;
    }
    return true;
}

static void flush_deferred_net_events(void)
{
    if (atomic_exchange(&s_log_sntp_pending, false)) {
        air_evtlog_record(AIR_EVT_CAT_NET, AIR_EVT_NET_TIME_SYNC, AIR_EVT_LVL_INFO,
                          0, 0, 0, 0, 0, 0, 0, 0, "sntp");
    }
    if (atomic_exchange(&s_log_probe_fail_pending, false)) {
        air_evtlog_record_dedup(60000u, AIR_EVT_CAT_NET, AIR_EVT_NET_PROBE_FAIL, AIR_EVT_LVL_WARN,
                                0, 0, 3, (int16_t)air_network_rssi(), 0, 0, 0, "gw_ping_3x");
    }
    bool got_ip = false, disconn = false, disconn_sched = false;
    uint8_t ip_ch = 0;
    int16_t ip_rssi = 0, disconn_reason = 0;
    uint16_t ip_ms = 0;
    char ip_addr[16] = {0};
    portENTER_CRITICAL(&s_retry_lock);
    if (s_log_got_ip_pending) {
        got_ip = true;
        s_log_got_ip_pending = false;
        ip_ch = s_log_got_ip_ch;
        ip_rssi = s_log_got_ip_rssi;
        ip_ms = s_log_got_ip_ms;
        memcpy(ip_addr, s_log_got_ip_addr, sizeof(ip_addr));
    }
    if (s_log_disconn_pending) {
        disconn = true;
        s_log_disconn_pending = false;
        disconn_reason = s_log_disconn_reason;
        disconn_sched = s_log_disconn_sched;
    }
    portEXIT_CRITICAL(&s_retry_lock);
    if (got_ip) {
        char ip_det[24];
        snprintf(ip_det, sizeof(ip_det), "ch%u %s", (unsigned)ip_ch, ip_addr);
        air_evtlog_record(AIR_EVT_CAT_NET, AIR_EVT_NET_GOT_IP, AIR_EVT_LVL_INFO,
                          0, 0, (int16_t)ip_ch, ip_rssi, 0, ip_ms,
                          (uint16_t)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024u),
                          0, ip_det);
    }
    if (disconn) {
        air_evtlog_record_dedup(60000u, AIR_EVT_CAT_NET, AIR_EVT_NET_DISCONN, AIR_EVT_LVL_WARN,
                                0, 0, disconn_reason, 0, (int32_t)disconn_reason, 0, 0,
                                disconn_sched ? "sched_recover" : "sta_lost");
    }
}

void air_network_poll(void)
{
    flush_deferred_net_events();
    if (scan_poll()) return;
    if (s_wifi_apply_pending) {
        /* disconnect completion is asynchronous. Keep the AP and retry from
           this sole driver-control task while the old association drains. */
        esp_err_t apply_err = esp_wifi_set_config(WIFI_IF_STA, &s_pending_wifi);
        if (apply_err == ESP_ERR_WIFI_STATE) return;
        s_wifi_apply_pending = false;
        if (apply_err != ESP_OK) {
            atomic_store(&s_join_reason, 999);
            ESP_LOGW(TAG, "cannot apply station configuration: %s", esp_err_to_name(apply_err));
            return;
        }
        s_sta_wanted = true;
        s_retry_at_us = esp_timer_get_time() + 500000;
    }
    if (air_network_suspended()) return;
    int64_t now = esp_timer_get_time();
    /* A driver can report a connected STA while the data plane is stuck.
     * Confirmed gateway reachability is the only automatic trigger for a
     * recovery disconnect. Do not interrupt in-flight user actions. */
    portENTER_CRITICAL(&s_retry_lock);
    bool disconnect_required = s_disconnect_required;
    bool recover = (disconnect_required || (s_probe_enabled && s_sta_connected &&
        atomic_load(&s_recovery_pending) && !atomic_load(&s_probe_running))) &&
        now >= s_recovery_retry_at_us;
    bool timed_out = !s_sta_connected && s_connect_deadline_us && now >= s_connect_deadline_us;
    portEXIT_CRITICAL(&s_retry_lock);
    if (recover && !disconnect_required && air_network_setup_active()) recover = false;
    unsigned idle = 0;
    if ((recover || timed_out) && atomic_compare_exchange_strong(&s_work, &idle, RECOVERING)) {
        sta_disconnect_retry(recover);
        atomic_store(&s_work, 0);
    }
    /* Close the recovery SoftAP once its 180 s window expires (and no phone is
       still attached to the AP), EVEN if STA is not associated to the home
       router — otherwise opening setup away from home would hold APSTA open
       forever, blocking both Light Sleep and wifi_idle_s until battery drain. */
    bool setup_expired = s_setup_until_us && esp_timer_get_time() >= s_setup_until_us &&
                         air_network_ap_clients() == 0;
    if (s_wifi_configured &&
        (setup_expired || (!s_setup_until_us && s_sta_connected))) {
        wifi_mode_t mode;
        if (esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_APSTA) {
            esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
            if (err == ESP_OK) {
                s_setup_until_us = 0;
                ESP_LOGI(TAG, "setup AP closed; station %s",
                         s_sta_connected ? "remains available" : "offline (sleep allowed)");
            } else ESP_LOGW(TAG, "cannot close setup AP: %s", esp_err_to_name(err));
        } else if (setup_expired) {
            s_setup_until_us = 0;
        }
    }
    portENTER_CRITICAL(&s_retry_lock);
    bool connect = s_sta_wanted && !s_sta_connected && !s_disconnect_required && !s_connect_deadline_us &&
                   s_retry_at_us != 0 && esp_timer_get_time() >= s_retry_at_us;
    if (connect) {
        s_retry_at_us = 0;
        s_disconnect_scheduled = false;
        s_connect_deadline_us = esp_timer_get_time() + 20000000;
    }
    portEXIT_CRITICAL(&s_retry_lock);
    if (connect) {
        wifi_config_t sta = {0};
        if (esp_wifi_get_config(WIFI_IF_STA, &sta) == ESP_OK && sta.sta.ssid[0]) {
            uint8_t prev_ch = sta.sta.channel;
            bool prev_bssid = sta.sta.bssid_set;
            wifi_scan_method_t prev_scan = sta.sta.scan_method;
            apply_sta_fast_hint(&sta);
            if (sta.sta.channel != prev_ch || sta.sta.bssid_set != prev_bssid ||
                sta.sta.scan_method != prev_scan) {
                (void)esp_wifi_set_config(WIFI_IF_STA, &sta);
            }
        }
        ESP_LOGI(TAG, "station connecting now (fast=%d ch=%u)", s_fast_valid ? 1 : 0, (unsigned)s_fast_channel);
        s_connect_started_us = esp_timer_get_time();
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) ESP_LOGW(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
        if (err != ESP_OK) {
            portENTER_CRITICAL(&s_retry_lock);
            s_connect_deadline_us = 0;
            portEXIT_CRITICAL(&s_retry_lock);
            sta_retry_schedule();
        }
    }
    if (s_sta_connected && s_http_time_due_us && esp_timer_get_time() >= s_http_time_due_us &&
        time(NULL) < 1704067200 && !atomic_exchange(&s_http_time_running, true)) {
        if (xTaskCreate(http_time_fallback_task, "http_time", 4096, NULL, 2, NULL) != pdPASS) {
            atomic_store(&s_http_time_running, false);
            s_http_time_due_us = esp_timer_get_time() + 15000000LL;
        }
    }
    network_probe_poll();
}

esp_err_t air_network_open_setup(void)
{
    esp_err_t err = air_network_resume();
    if (err != ESP_OK) return err;
    if (s_wifi_configured) {
        /* Match SoftAP channel to the associated STA router channel so single-radio
           ESP32-C3 AP+STA does not drop STA packets or force a channel-switch stall. */
        wifi_ap_record_t sta_ap = {0};
        uint8_t target_ch = 0;
        if (s_sta_connected && esp_wifi_sta_get_ap_info(&sta_ap) == ESP_OK &&
            sta_ap.primary >= 1 && sta_ap.primary <= 13) {
            target_ch = sta_ap.primary;
        }
        err = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (err != ESP_OK) return err;
        if (target_ch) {
            wifi_config_t ap_cfg = {0};
            if (esp_wifi_get_config(WIFI_IF_AP, &ap_cfg) == ESP_OK &&
                ap_cfg.ap.channel != target_ch) {
                ap_cfg.ap.channel = target_ch;
                (void)esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
            }
        }
        s_sta_wanted = true;
        portENTER_CRITICAL(&s_retry_lock);
        air_net_retry_new_association(&s_retry_policy);
        if (!s_sta_connected && !s_connect_deadline_us) s_retry_at_us = esp_timer_get_time();
        portEXIT_CRITICAL(&s_retry_lock);
    }
    s_setup_until_us = esp_timer_get_time() + 180000000;
    return ESP_OK;
}

esp_err_t air_network_close_setup(void)
{
    s_setup_until_us = 0;
    if (air_network_suspended()) return ESP_OK;
    if (s_wifi_configured) {
        wifi_mode_t mode;
        if (esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_APSTA) {
            esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
            if (err != ESP_OK) return err;
            ESP_LOGI(TAG, "setup AP closed cleanly; keeping STA");
        }
        return ESP_OK;
    }
    return air_network_suspend();
}

bool air_network_sta_connected(void) { return s_sta_connected && !air_network_suspended(); }

void air_network_get_ip(char *out, size_t capacity)
{
    portENTER_CRITICAL(&s_retry_lock);
    if (out && capacity) snprintf(out, capacity, "%s", s_sta_ip);
    portEXIT_CRITICAL(&s_retry_lock);
}

int air_network_rssi(void)
{
    wifi_ap_record_t ap;
    return s_sta_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

int air_network_ap_clients(void)
{
    wifi_sta_list_t clients = {0};
    return esp_wifi_ap_get_sta_list(&clients) == ESP_OK ? clients.num : 0;
}

const char *air_network_ap_ssid(void) { return s_ap_ssid; }
const char *air_network_ap_mac(void) { return s_ap_mac; }
const char *air_network_device_id(void) { return s_device_id; }

esp_err_t air_network_configure_wifi(const air_config_t *config)
{
    if (!config || !config->wifi_ssid[0]) return ESP_ERR_INVALID_ARG;
    scan_cancel();
    esp_err_t err = air_network_open_setup();
    if (err != ESP_OK) return err;
    err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) return err;
    /* Old association callbacks may arrive while replacing credentials. They
       clear readiness and schedule the same bounded reconnect path. */
    s_sta_wanted = false;
    err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_CONNECT) {
        atomic_store(&s_join_reason, 999);
        return err;
    }
    memset(&s_pending_wifi, 0, sizeof(s_pending_wifi));
    s_fast_valid = false;
    s_fast_channel = 0;
    memcpy(s_pending_wifi.sta.ssid, config->wifi_ssid, strlen(config->wifi_ssid));
    memcpy(s_pending_wifi.sta.password, config->wifi_password, strlen(config->wifi_password));
    s_pending_wifi.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    s_pending_wifi.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    portENTER_CRITICAL(&s_retry_lock);
    s_wifi_configured = true;
    s_wifi_apply_pending = true;
    s_sta_connected = false;
    s_sta_ip[0] = 0;
    ++s_association_epoch;
    air_net_retry_new_association(&s_retry_policy);
    s_connect_deadline_us = 0;
    s_disconnect_scheduled = s_disconnect_required = false;
    atomic_store(&s_recovery_pending, false);
    atomic_store(&s_join_reason, 0);
    s_retry_at_us = 0;
    /* The phone can read the real LAN address and continue at the same page.
       A failed join never closes the recovery hotspot. */
    s_setup_until_us = esp_timer_get_time() + 600000000;
    portEXIT_CRITICAL(&s_retry_lock);
    return ESP_OK;
}

const char *air_network_join_state(void)
{
    if (air_network_sta_connected()) return "connected";
    if (!s_wifi_configured) return "not_configured";
    unsigned reason = atomic_load(&s_join_reason);
    if (reason == 201) return "network_not_found";
    if (reason == 202 || reason == 15 || reason == 204) return "authentication_failed";
    if (reason == 999) return "configuration_failed";
    return "connecting";
}
