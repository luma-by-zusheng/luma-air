#include "air_mijia.h"
#include "air_product.h"

#if CONFIG_LUMA_WIFI_PRODUCT

#include "air_mijia_crypto.h"
#include "air_event.h"
#include "air_evtlog.h"
#include "air_led.h"
#include "air_network.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#define MIJIA_HTTP_TIMEOUT_MS   15000
#define MIJIA_QR_TTL_S          120
#define MIJIA_QR_MAX_WAIT_MS    (MIJIA_QR_TTL_S * 1000u)
#define MIJIA_TARGET_MAX        48
#define MIJIA_TARGET_PAGE       12
#define MIJIA_TARGET_TTL_MS     300000
#define MIJIA_DEV_PAGE_LIMIT    8
#define MIJIA_DEV_MAX_PAGES     12
/* Target search needs a TLS handshake plus scene/device page responses. With
 * BLE telemetry on, the largest free block was observed at <= 40 KB and the
 * first HTTPS request failed. With BLE telemetry off it was 47 KB on AA0
 * right after a successful search (and >= 65 KB on A190), so a 44 KB gate
 * blocks the BLE-on case while leaving normal BLE-off searches passing. */
#define MIJIA_SEARCH_MIN_LARGEST (44u * 1024u)

static const char *TAG = "air_mijia";

typedef struct {
    char user_id[32];
    char c_user_id[64];
    char ssecurity[64];
    char service_token[512];
    char pass_token[512];
    char device_id[24];
    char pass_o[24];
    char ua[320];
    char home_id[32];
    char home_name[64];
    int64_t home_uid;
    /* Heap-allocated JSON arrays (NULL means empty "[]") to save ~9 KiB static BSS. */
    char *programs[3];
    char *long_programs[3];
    char *double_programs[3];
} mijia_config_t;

typedef struct {
    char state[24]; /* idle | starting | waiting_scan | completing | linked | error */
    char qr_url[384];
    char login_url[384];
    char error[128];
    uint32_t session_id;
    uint32_t created_ms;
    uint32_t ttl_s;
} mijia_qr_state_t;

#define MIOT_SPEC_DEV_PREFIX "urn:miot-spec-v2:device:"

typedef struct {
    bool is_scene;
    uint8_t siid;
    uint8_t piid;
    uint8_t channel;       /* 1-based channel for split multi-gang switches */
    char id[32];           /* scene_id or base did */
    char spec_suffix[44];  /* spec_type without MIOT_SPEC_DEV_PREFIX */
    char name[48];
} mijia_target_t;

typedef enum {
    MIJIA_WORK_KEY = 0,
    MIJIA_WORK_QR = 1,
} mijia_work_kind_t;

typedef struct {
    mijia_work_kind_t kind;
    uint8_t key;
    air_key_gesture_t gesture;
    uint32_t feedback;
    uint32_t created_ms;
    uint32_t qr_gen;
} mijia_work_item_t;

static mijia_config_t s_cfg;
static mijia_qr_state_t s_qr = {.state = "idle"};
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_http_lock;
static QueueHandle_t s_events;
static TaskHandle_t s_mijia_worker;
static atomic_bool s_qr_running;
static atomic_uint s_qr_generation;
static int64_t s_clock_offset_ms; /* server_unix_ms - uptime_ms */

static mijia_target_t *s_targets;
static unsigned s_target_cap;
static unsigned s_target_count;
static uint32_t s_target_fetched_ms;
/* Result of the last mijia_api_post_raw_locked() call. Callers read it while
 * holding s_http_lock so memory/page-limit failures stay distinct from
 * network/auth failures without changing every API call's signature. */
static esp_err_t s_api_last_err = ESP_ERR_INVALID_STATE;
typedef struct {
    int16_t  http_status;
    int32_t  api_code;
    int32_t  esp_err;
    uint8_t  res_enum;
    bool     token_refreshed;
    bool     has_res_bool;
    bool     res_bool;
} mijia_call_diag_t;
static mijia_call_diag_t s_last_diag;

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static const char *get_prog_slot(const char *slot)
{
    return (slot && slot[0]) ? slot : "[]";
}

static esp_err_t set_prog_slot(char **slot, const char *val)
{
    if (!val || !val[0] || strcmp(val, "[]") == 0) {
        free(*slot);
        *slot = NULL;
        return ESP_OK;
    }
    size_t len = strlen(val);
    if (len >= AIR_MIJIA_PROGRAM_CAP) return ESP_ERR_INVALID_SIZE;
    char *copy = malloc(len + 1);
    if (!copy) return ESP_ERR_NO_MEM;
    memcpy(copy, val, len + 1);
    free(*slot);
    *slot = copy;
    return ESP_OK;
}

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

static void sync_clock_from_http_date(const char *val)
{
    if (!val) return;
    /* Also feed the global system wall clock so SNTP-less or UDP/123-blocked
     * networks get valid time(NULL) immediately from Xiaomi HTTP headers. */
    (void)air_network_sync_clock_from_http_date(val, "mijia_hdr");
    /* Format: "Sun, 13 Dec 2026 08:30:00 GMT" */
    const char *comma = strchr(val, ',');
    if (!comma) return;
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    char mon[8] = {0};
    if (sscanf(comma + 1, " %d %3s %d %d:%d:%d", &day, mon, &year, &hh, &mm, &ss) != 6)
        return;
    static const char *const months[12] = {
        "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"
    };
    unsigned m = 0;
    for (unsigned i = 0; i < 12; ++i) {
        if (strncasecmp(mon, months[i], 3) == 0) { m = i + 1; break; }
    }
    if (m == 0 || year < 2024 || day < 1 || day > 31) return;
    int64_t secs = days_from_civil(year, m, (unsigned)day) * 86400LL +
                   hh * 3600LL + mm * 60LL + ss;
    s_clock_offset_ms = secs * 1000LL - (esp_timer_get_time() / 1000LL);
}

static uint64_t mijia_unix_ms(void)
{
    int64_t up = esp_timer_get_time() / 1000LL;
    if (s_clock_offset_ms > 0) return (uint64_t)(s_clock_offset_ms + up);
    struct timeval tv;
    if (gettimeofday(&tv, NULL) == 0 && tv.tv_sec >= 1704067200) {
        return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
    }
    /* Safe fallback if neither HTTP Date nor SNTP has synced yet. */
    return 1767225600000ULL + (uint64_t)up;
}

static void gen_random_chars(char *out, size_t len, const char *alphabet)
{
    size_t alpha_len = strlen(alphabet);
    uint8_t rnd[64];
    if (len > sizeof(rnd)) len = sizeof(rnd);
    esp_fill_random(rnd, len);
    for (size_t i = 0; i < len; ++i) out[i] = alphabet[rnd[i] % alpha_len];
    out[len] = '\0';
}

static void ensure_identity_locked(void)
{
    if (!s_cfg.device_id[0]) {
        gen_random_chars(s_cfg.device_id, 16,
                         "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ");
    }
    if (!s_cfg.pass_o[0]) {
        gen_random_chars(s_cfg.pass_o, 16, "0123456789abcdef");
    }
    if (!s_cfg.ua[0]) {
        char id1[41], id2[33], id3[33], id4[41];
        gen_random_chars(id1, 40, "0123456789ABCDEF");
        gen_random_chars(id2, 32, "0123456789ABCDEF");
        gen_random_chars(id3, 32, "0123456789ABCDEF");
        gen_random_chars(id4, 40, "0123456789ABCDEF");
        snprintf(s_cfg.ua, sizeof(s_cfg.ua),
                 "Android-15-11.0.701-Xiaomi-23046RP50C-OS2.0.212.0.VMYCNXM-"
                 "%s-CN-%s-%s-SmartHome-MI_APP_STORE-%s|%s|%s-64",
                 id1, id3, id2, id1, id4, s_cfg.pass_o);
    }
}

static esp_err_t read_nvs_str(nvs_handle_t h, const char *k, char *out, size_t cap)
{
    size_t n = cap;
    esp_err_t err = nvs_get_str(h, k, out, &n);
    if (err == ESP_ERR_NVS_NOT_FOUND) { out[0] = '\0'; return ESP_OK; }
    return err;
}

static esp_err_t save_auth_nvs(const mijia_config_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("airmijia", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    if (err == ESP_OK) err = nvs_set_str(h, "uid", c->user_id);
    if (err == ESP_OK) err = nvs_set_str(h, "cuid", c->c_user_id);
    if (err == ESP_OK) err = nvs_set_str(h, "ssec", c->ssecurity);
    if (err == ESP_OK) err = nvs_set_str(h, "stoken", c->service_token);
    if (err == ESP_OK) err = nvs_set_str(h, "ptoken", c->pass_token);
    if (err == ESP_OK) err = nvs_set_str(h, "devid", c->device_id);
    if (err == ESP_OK) err = nvs_set_str(h, "passo", c->pass_o);
    if (err == ESP_OK) err = nvs_set_str(h, "ua", c->ua);
    if (err == ESP_OK) err = nvs_set_str(h, "home_id", c->home_id);
    if (err == ESP_OK) err = nvs_set_str(h, "home_name", c->home_name);
    if (err == ESP_OK) err = nvs_set_i64(h, "home_uid", c->home_uid);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static esp_err_t save_programs_nvs(const mijia_config_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("airmijia", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    for (int i = 0; i < 3 && err == ESP_OK; ++i) {
        char k[12];
        snprintf(k, sizeof(k), "prog%d", i);
        err = nvs_set_str(h, k, get_prog_slot(c->programs[i]));
        if (err == ESP_OK) {
            snprintf(k, sizeof(k), "lprog%d", i);
            err = nvs_set_str(h, k, get_prog_slot(c->long_programs[i]));
        }
        if (err == ESP_OK) {
            snprintf(k, sizeof(k), "dprog%d", i);
            err = nvs_set_str(h, k, get_prog_slot(c->double_programs[i]));
        }
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t air_mijia_load(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_http_lock) s_http_lock = xSemaphoreCreateMutex();
    if (!s_lock || !s_http_lock) return ESP_ERR_NO_MEM;

    for (int i = 0; i < 3; ++i) {
        free(s_cfg.programs[i]);
        free(s_cfg.long_programs[i]);
        free(s_cfg.double_programs[i]);
    }
    memset(&s_cfg, 0, sizeof(s_cfg));

    nvs_handle_t h;
    esp_err_t err = nvs_open("airmijia", NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ensure_identity_locked();
        return ESP_OK;
    }
    if (err != ESP_OK) return err;
    read_nvs_str(h, "uid", s_cfg.user_id, sizeof(s_cfg.user_id));
    read_nvs_str(h, "cuid", s_cfg.c_user_id, sizeof(s_cfg.c_user_id));
    read_nvs_str(h, "ssec", s_cfg.ssecurity, sizeof(s_cfg.ssecurity));
    read_nvs_str(h, "stoken", s_cfg.service_token, sizeof(s_cfg.service_token));
    read_nvs_str(h, "ptoken", s_cfg.pass_token, sizeof(s_cfg.pass_token));
    read_nvs_str(h, "devid", s_cfg.device_id, sizeof(s_cfg.device_id));
    read_nvs_str(h, "passo", s_cfg.pass_o, sizeof(s_cfg.pass_o));
    read_nvs_str(h, "ua", s_cfg.ua, sizeof(s_cfg.ua));
    read_nvs_str(h, "home_id", s_cfg.home_id, sizeof(s_cfg.home_id));
    read_nvs_str(h, "home_name", s_cfg.home_name, sizeof(s_cfg.home_name));
    nvs_get_i64(h, "home_uid", &s_cfg.home_uid);

    char *tmp = malloc(AIR_MIJIA_PROGRAM_CAP);
    if (tmp) {
        for (int i = 0; i < 3; ++i) {
            char k[12];
            snprintf(k, sizeof(k), "prog%d", i);
            if (read_nvs_str(h, k, tmp, AIR_MIJIA_PROGRAM_CAP) == ESP_OK)
                set_prog_slot(&s_cfg.programs[i], tmp);
            snprintf(k, sizeof(k), "lprog%d", i);
            if (read_nvs_str(h, k, tmp, AIR_MIJIA_PROGRAM_CAP) == ESP_OK)
                set_prog_slot(&s_cfg.long_programs[i], tmp);
            snprintf(k, sizeof(k), "dprog%d", i);
            if (read_nvs_str(h, k, tmp, AIR_MIJIA_PROGRAM_CAP) == ESP_OK)
                set_prog_slot(&s_cfg.double_programs[i], tmp);
        }
        free(tmp);
    }
    nvs_close(h);
    ensure_identity_locked();
    if (air_mijia_linked()) snprintf(s_qr.state, sizeof(s_qr.state), "linked");
    return ESP_OK;
}

bool air_mijia_linked(void)
{
    return s_cfg.user_id[0] && s_cfg.c_user_id[0] &&
           s_cfg.ssecurity[0] && s_cfg.service_token[0];
}

const char *air_mijia_state(void)
{
    return air_mijia_linked() ? "linked" : s_qr.state;
}

bool air_mijia_double_configured(int key_index)
{
    if (key_index < 0 || key_index > 2 || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const char *p = s_cfg.double_programs[key_index];
    bool has = p && p[0] == '[' && p[1] != ']';
    xSemaphoreGive(s_lock);
    return has;
}

/* Dynamic on-demand response buffer: allocates ZERO bytes during TLS handshake. */
typedef struct {
    char *body;
    size_t cap;
    size_t len;
    size_t max_cap;
    bool overflow;
    bool oom;
    char *service_token_out;
    size_t service_token_cap;
    char *location_out;
    size_t location_cap;
} http_ctx_t;

static esp_err_t http_event_cb(esp_http_client_event_t *evt)
{
    http_ctx_t *ctx = evt->user_data;
    if (!ctx) return ESP_OK;
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value) {
        if (strcasecmp(evt->header_key, "Date") == 0) {
            sync_clock_from_http_date(evt->header_value);
        } else if (ctx->location_out && strcasecmp(evt->header_key, "Location") == 0) {
            snprintf(ctx->location_out, ctx->location_cap, "%s", evt->header_value);
        } else if (ctx->service_token_out && strcasecmp(evt->header_key, "Set-Cookie") == 0) {
            const char *p = strstr(evt->header_value, "serviceToken=");
            if (p && (p == evt->header_value || *(p - 1) == ' ' || *(p - 1) == ';')) {
                p += sizeof("serviceToken=") - 1;
                const char *end = strchr(p, ';');
                size_t n = end ? (size_t)(end - p) : strlen(p);
                /* Ignore expired cookie markers such as "EXPIRED" or empty values. */
                if (n > 8 && n < ctx->service_token_cap && strncmp(p, "EXPIRED", 7) != 0) {
                    memcpy(ctx->service_token_out, p, n);
                    ctx->service_token_out[n] = '\0';
                }
            }
        }
    } else if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        if (ctx->max_cap == 0) return ESP_OK;
        size_t n = (size_t)evt->data_len;
        if (ctx->len + n + 1 > ctx->max_cap) {
            ctx->overflow = true;
            if (ctx->len + 1 >= ctx->max_cap) return ESP_OK;
            n = ctx->max_cap - ctx->len - 1;
        }
        size_t need = ctx->len + n + 1;
        if (need > ctx->cap) {
            size_t next_cap = ctx->cap ? ctx->cap * 2 : 1024;
            while (next_cap < need) next_cap *= 2;
            if (next_cap > ctx->max_cap) next_cap = ctx->max_cap;
            char *nb = realloc(ctx->body, next_cap);
            if (!nb) {
                ctx->oom = true;
                return ESP_FAIL;
            }
            ctx->body = nb;
            ctx->cap = next_cap;
        }
        memcpy(ctx->body + ctx->len, evt->data, n);
        ctx->len += n;
        ctx->body[ctx->len] = '\0';
    }
    return ESP_OK;
}

static esp_err_t mijia_http_req(const char *url, esp_http_client_method_t method,
                                const char *ua, const char *cookie,
                                bool enc_headers, const char *body,
                                char **resp_out, size_t max_body_cap,
                                char *stoken_out, size_t stoken_cap,
                                uint32_t timeout_ms, int *status_out)
{
    if (!url) return ESP_ERR_INVALID_ARG;
    if (resp_out) *resp_out = NULL;
    http_ctx_t ctx = {
        .max_cap = resp_out ? max_body_cap : 0,
        .service_token_out = stoken_out,
        .service_token_cap = stoken_cap,
    };
    int tx_buf = (cookie && strlen(cookie) > 256) ? 1536 : 1024;
    esp_http_client_config_t cfg = {
        .url = url,
        .method = method,
        .event_handler = http_event_cb,
        .user_data = &ctx,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = (int)timeout_ms,
        .buffer_size = 1024,
        .buffer_size_tx = tx_buf,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGW(TAG, "http init OOM heap=%lu largest=%lu",
                 (unsigned long)esp_get_free_heap_size(),
                 (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return ESP_ERR_NO_MEM;
    }
    if (ua && *ua) esp_http_client_set_header(client, "User-Agent", ua);
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    if (method == HTTP_METHOD_POST) {
        esp_http_client_set_header(client, "Content-Type", "application/x-www-form-urlencoded");
    }
    if (enc_headers) {
        esp_http_client_set_header(client, "miot-encrypt-algorithm", "ENCRYPT-RC4");
        esp_http_client_set_header(client, "x-xiaomi-protocal-flag-cli", "PROTOCAL-HTTP2");
    }
    if (cookie && *cookie) esp_http_client_set_header(client, "Cookie", cookie);
    if (body) esp_http_client_set_post_field(client, body, (int)strlen(body));

    esp_err_t err = esp_http_client_perform(client);
    int code = (err == ESP_OK) ? esp_http_client_get_status_code(client) : 0;
    if (status_out) *status_out = code;
    if (code > 0) air_network_response_received();
    esp_http_client_cleanup(client);

    if (ctx.oom) {
        free(ctx.body);
        ESP_LOGW(TAG, "http body OOM len=%u heap=%lu",
                 (unsigned)ctx.len, (unsigned long)esp_get_free_heap_size());
        return ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK || (code != 200 && code != 302)) {
        ESP_LOGW(TAG, "http err=%s status=%d len=%u heap=%lu largest=%lu url=%.72s",
                 esp_err_to_name(err), code, (unsigned)ctx.len,
                 (unsigned long)esp_get_free_heap_size(),
                 (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), url);
    }
    if (resp_out) {
        if (!ctx.body) {
            ctx.body = calloc(1, 1);
        }
        *resp_out = ctx.body;
    } else {
        free(ctx.body);
    }
    return ctx.overflow ? ESP_ERR_NO_MEM : err;
}

static cJSON *parse_xiaomi_json(const char *raw)
{
    if (!raw) return NULL;
    const char *p = strstr(raw, "&&&START&&&");
    if (p) p += sizeof("&&&START&&&") - 1;
    else p = raw;
    return cJSON_Parse(p);
}

/* Follow up to 6 STS callback redirects manually, preserving Set-Cookie across hops. */
static bool follow_sts_callback_locked(const char *start_url, const char *ua,
                                       char *stoken_out, size_t stoken_cap)
{
    if (!start_url || !stoken_out || stoken_cap < 32) return false;
    stoken_out[0] = '\0';
    char *cur = calloc(1, 1024);
    char *next_loc = calloc(1, 1024);
    if (!cur || !next_loc) { free(cur); free(next_loc); return false; }
    snprintf(cur, 1024, "%s", start_url);

    bool ok = false;
    for (int hop = 0; hop < 6; ++hop) {
        next_loc[0] = '\0';
        http_ctx_t ctx = {
            .max_cap = 0,
            .service_token_out = stoken_out,
            .service_token_cap = stoken_cap,
            .location_out = next_loc,
            .location_cap = 1024,
        };
        esp_http_client_config_t cfg = {
            .url = cur,
            .method = HTTP_METHOD_GET,
            .event_handler = http_event_cb,
            .user_data = &ctx,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms = MIJIA_HTTP_TIMEOUT_MS,
            .disable_auto_redirect = true,
            .buffer_size = 1024,
            .buffer_size_tx = 1024,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) break;
        if (ua && *ua) esp_http_client_set_header(client, "User-Agent", ua);
        esp_http_client_set_header(client, "Accept-Encoding", "identity");
        if (stoken_out[0]) {
            char ck[600];
            snprintf(ck, sizeof(ck), "serviceToken=%s", stoken_out);
            esp_http_client_set_header(client, "Cookie", ck);
        }
        esp_err_t err = esp_http_client_perform(client);
        int code = (err == ESP_OK) ? esp_http_client_get_status_code(client) : 0;
        if (code > 0) air_network_response_received();
        esp_http_client_cleanup(client);
        ESP_LOGW(TAG, "sts hop=%d err=%s status=%d has_stoken=%d",
                 hop, esp_err_to_name(err), code, stoken_out[0] != '\0');
        if (err != ESP_OK) break;
        if ((code == 301 || code == 302 || code == 303 || code == 307 || code == 308) && next_loc[0]) {
            snprintf(cur, 1024, "%s", next_loc);
            continue;
        }
        if (code == 200 && stoken_out[0]) ok = true;
        break;
    }
    free(cur);
    free(next_loc);
    return ok;
}

/* Refresh serviceToken & ssecurity using saved passToken. Caller must hold s_http_lock. */
static bool refresh_token_http_locked(void)
{
    uint32_t t0 = now_ms();
    char ua[320], cookie[1024];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ensure_identity_locked();
    if (!s_cfg.pass_token[0] || !s_cfg.user_id[0]) {
        xSemaphoreGive(s_lock);
        air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_TOKEN_REF, AIR_EVT_LVL_ERR,
                          0, 0, 0, 0, ESP_ERR_INVALID_STATE, 0, 0, AIR_ACT_RES_REFRESH_FAIL,
                          "no_passtoken");
        return false;
    }
    snprintf(ua, sizeof(ua), "%s", s_cfg.ua);
    snprintf(cookie, sizeof(cookie),
             "deviceId=%s;pass_o=%s;passToken=%s;userId=%s;cUserId=%s;uLocale=zh_CN",
             s_cfg.device_id, s_cfg.pass_o, s_cfg.pass_token,
             s_cfg.user_id, s_cfg.c_user_id);
    xSemaphoreGive(s_lock);

    char *resp = NULL;
    int status = 0;
    esp_err_t err = mijia_http_req(
        "https://account.xiaomi.com/pass/serviceLogin?_json=true&sid=mijia&_locale=zh_CN",
        HTTP_METHOD_GET, ua, cookie, false, NULL, &resp, 4096, NULL, 0,
        MIJIA_HTTP_TIMEOUT_MS, &status);
    if (err != ESP_OK || status != 200 || !resp) {
        free(resp);
        uint32_t dur = now_ms() - t0;
        air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_TOKEN_REF, AIR_EVT_LVL_ERR,
                          0, 0, (int16_t)status, 0, (int32_t)err,
                          dur > 65535u ? 65535u : (uint16_t)dur, 0, AIR_ACT_RES_REFRESH_FAIL,
                          "login_http_err");
        return false;
    }

    cJSON *root = parse_xiaomi_json(resp);
    free(resp);
    if (!root) {
        uint32_t dur = now_ms() - t0;
        air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_TOKEN_REF, AIR_EVT_LVL_ERR,
                          0, 0, (int16_t)status, 0, -1,
                          dur > 65535u ? 65535u : (uint16_t)dur, 0, AIR_ACT_RES_BAD_JSON,
                          "login_bad_json");
        return false;
    }
    cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
    cJSON *loc = cJSON_GetObjectItemCaseSensitive(root, "location");
    cJSON *ssec = cJSON_GetObjectItemCaseSensitive(root, "ssecurity");
    if (!cJSON_IsNumber(code) || code->valueint != 0 ||
        !cJSON_IsString(loc) || !cJSON_IsString(ssec)) {
        int32_t cval = cJSON_IsNumber(code) ? code->valueint : -999;
        cJSON_Delete(root);
        uint32_t dur = now_ms() - t0;
        air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_TOKEN_REF, AIR_EVT_LVL_ERR,
                          0, 0, (int16_t)status, 0, cval,
                          dur > 65535u ? 65535u : (uint16_t)dur, 0, AIR_ACT_RES_REFRESH_FAIL,
                          "login_code_err");
        return false;
    }

    char new_stoken[512] = {0};
    if (!follow_sts_callback_locked(loc->valuestring, ua, new_stoken, sizeof(new_stoken))) {
        cJSON_Delete(root);
        uint32_t dur = now_ms() - t0;
        air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_TOKEN_REF, AIR_EVT_LVL_ERR,
                          0, 0, (int16_t)status, 0, -2,
                          dur > 65535u ? 65535u : (uint16_t)dur, 0, AIR_ACT_RES_REFRESH_FAIL,
                          "sts_cb_fail");
        return false;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_cfg.ssecurity, sizeof(s_cfg.ssecurity), "%s", ssec->valuestring);
    snprintf(s_cfg.service_token, sizeof(s_cfg.service_token), "%s", new_stoken);
    save_auth_nvs(&s_cfg);
    xSemaphoreGive(s_lock);
    cJSON_Delete(root);
    uint32_t dur = now_ms() - t0;
    ESP_LOGW(TAG, "refreshed Mijia serviceToken via passToken");
    air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_TOKEN_REF, AIR_EVT_LVL_INFO,
                      0, AIR_EVT_FLAG_TOKEN_REFRESH, 200, 0, 0,
                      dur > 65535u ? 65535u : (uint16_t)dur, 0, AIR_ACT_RES_OK,
                      "stoken_refreshed");
    return true;
}

/* Parse top-level "code" strictly without trusting arbitrary response structure. */
static bool parse_top_level_code(const char *raw, size_t max_resp_cap, int32_t *code_out)
{
    if (!raw || !code_out || raw[0] != '{') return false;
    if (max_resp_cap <= 4096u) {
        cJSON *j = cJSON_Parse(raw);
        if (!cJSON_IsObject(j)) {
            cJSON_Delete(j);
            return false;
        }
        cJSON *c = cJSON_GetObjectItemCaseSensitive(j, "code");
        bool ok = cJSON_IsNumber(c);
        if (ok) *code_out = c->valueint;
        cJSON_Delete(j);
        return ok;
    }
    /* Large paginated responses (>4 KB) avoid double-buffering via cJSON. */
    const char *cp = strstr(raw, "\"code\":");
    if (!cp) return false;
    cp += 7;
    while (*cp == ' ' || *cp == '\t') ++cp;
    char *end = NULL;
    long v = strtol(cp, &end, 10);
    if (end == cp || (*end != ',' && *end != '}' && *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n'))
        return false;
    *code_out = (int32_t)v;
    return true;
}

/* Signed POST to https://api.mijia.tech/app<uri>. Caller holds s_http_lock.
 * Returns heap-allocated decrypted JSON string (caller frees) only when top-level code==0. */
static char *mijia_api_post_raw_locked(const char *uri, const char *json_data,
                                       size_t max_resp_cap, bool allow_refresh)
{
    s_api_last_err = ESP_FAIL;
    memset(&s_last_diag, 0, sizeof(s_last_diag));
    s_last_diag.res_enum = AIR_ACT_RES_HTTP_ERR;

    if (s_clock_offset_ms == 0 && time(NULL) < 1704067200) {
        /* Only sync clock via serviceLogin if SNTP has not synced system time yet. */
        if (refresh_token_http_locked()) s_last_diag.token_refreshed = true;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        char ua[320], ssec[64], cookie[1280];
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!air_mijia_linked()) { xSemaphoreGive(s_lock); return NULL; }
        snprintf(ua, sizeof(ua), "%s", s_cfg.ua);
        snprintf(ssec, sizeof(ssec), "%s", s_cfg.ssecurity);
        snprintf(cookie, sizeof(cookie),
                 "cUserId=%s;yetAnotherServiceToken=%s;serviceToken=%s;"
                 "channel=MI_APP_STORE;countryCode=CN;PassportDeviceId=%s;locale=zh_CN",
                 s_cfg.c_user_id, s_cfg.service_token, s_cfg.service_token, s_cfg.device_id);
        xSemaphoreGive(s_lock);

        uint8_t rnd8[8];
        esp_fill_random(rnd8, sizeof(rnd8));
        char nonce[32];
        if (!air_mijia_gen_nonce(rnd8, mijia_unix_ms(), nonce, sizeof(nonce))) return NULL;

        size_t form_cap = strlen(json_data) * 4 + 512;
        char *form = calloc(1, form_cap);
        if (!form) {
            s_api_last_err = ESP_ERR_NO_MEM;
            s_last_diag.esp_err = ESP_ERR_NO_MEM;
            s_last_diag.res_enum = AIR_ACT_RES_OOM;
            return NULL;
        }
        if (!air_mijia_build_enc_form(uri, ssec, nonce, json_data, form, form_cap)) {
            free(form);
            return NULL;
        }

        char url[192];
        snprintf(url, sizeof(url), "https://api.mijia.tech/app%s", uri);

        char *raw = NULL;
        int status = 0;
        esp_err_t err = mijia_http_req(url, HTTP_METHOD_POST, ua, cookie, true,
                                       form, &raw, max_resp_cap, NULL, 0,
                                       MIJIA_HTTP_TIMEOUT_MS, &status);
        free(form);
        s_last_diag.http_status = (int16_t)status;
        s_last_diag.esp_err = (int32_t)err;

        /* Memory exhaustion or a >24 KB page body cannot be fixed by a token
         * refresh; retrying only burns another TLS handshake and hides the
         * real failure from the caller. */
        if (err == ESP_ERR_NO_MEM) {
            s_api_last_err = ESP_ERR_NO_MEM;
            s_last_diag.res_enum = AIR_ACT_RES_OOM;
            free(raw);
            ESP_LOGW(TAG, "api memory/page overflow uri=%s status=%d; skip token refresh",
                     uri, status);
            return NULL;
        }

        if (err == ESP_OK && status == 200 && raw && raw[0]) {
            bool dec_ok = true;
            if (raw[0] != '{') {
                size_t raw_len = strlen(raw);
                /* Decrypt in-place: decoded plaintext is always <= 3/4 of base64 length. */
                dec_ok = air_mijia_decrypt_response(ssec, nonce, raw, raw, raw_len + 1, NULL);
                if (!dec_ok) {
                    ESP_LOGW(TAG, "decrypt failed uri=%s len=%u", uri, (unsigned)raw_len);
                }
            }
            int32_t code_val = -999;
            if (dec_ok && parse_top_level_code(raw, max_resp_cap, &code_val)) {
                s_last_diag.api_code = code_val;
                if (code_val == 0) {
                    s_api_last_err = ESP_OK;
                    s_last_diag.res_enum = AIR_ACT_RES_OK;
                    return raw;
                }
                s_last_diag.res_enum = AIR_ACT_RES_HTTP_ERR;
                ESP_LOGW(TAG, "api uri=%s returned code=%ld head=%.96s", uri, (long)code_val, raw);
            } else {
                s_last_diag.res_enum = AIR_ACT_RES_BAD_JSON;
                ESP_LOGW(TAG, "api uri=%s malformed/unparseable response", uri);
            }
            free(raw);
        } else {
            if (status == 401 || err == ESP_ERR_NOT_SUPPORTED) {
                s_last_diag.res_enum = AIR_ACT_RES_AUTH_401;
                if (s_last_diag.http_status == 0) s_last_diag.http_status = 401;
            } else {
                s_last_diag.res_enum = AIR_ACT_RES_HTTP_ERR;
            }
            free(raw);
        }

        if (allow_refresh && attempt == 0) {
            if (refresh_token_http_locked()) {
                s_last_diag.token_refreshed = true;
                continue;
            }
            s_last_diag.res_enum = AIR_ACT_RES_REFRESH_FAIL;
        }
        break;
    }
    return NULL;
}

static cJSON *mijia_api_post_locked(const char *uri, const char *json_data,
                                    size_t max_resp_cap, bool allow_refresh)
{
    char *raw = mijia_api_post_raw_locked(uri, json_data, max_resp_cap, allow_refresh);
    if (!raw) return NULL;
    cJSON *parsed = cJSON_Parse(raw);
    free(raw);
    return parsed;
}

static bool fetch_primary_home_locked(void)
{
    static const char body[] =
        "{\"fg\":true,\"fetch_share\":true,\"fetch_share_dev\":true,"
        "\"fetch_cariot\":true,\"limit\":50,\"app_ver\":7,\"plat_form\":0}";
    cJSON *resp = mijia_api_post_locked("/v2/homeroom/gethome_merged", body, 16384, true);
    if (!resp) return false;
    cJSON *res = cJSON_GetObjectItemCaseSensitive(resp, "result");
    cJSON *list = cJSON_GetObjectItemCaseSensitive(res, "homelist");
    bool ok = false;
    if (cJSON_IsArray(list) && cJSON_GetArraySize(list) > 0) {
        cJSON *home = cJSON_GetArrayItem(list, 0);
        cJSON *id = cJSON_GetObjectItemCaseSensitive(home, "id");
        cJSON *name = cJSON_GetObjectItemCaseSensitive(home, "name");
        cJSON *uid = cJSON_GetObjectItemCaseSensitive(home, "uid");
        if (cJSON_IsString(id) && id->valuestring[0]) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            snprintf(s_cfg.home_id, sizeof(s_cfg.home_id), "%s", id->valuestring);
            snprintf(s_cfg.home_name, sizeof(s_cfg.home_name), "%s",
                     cJSON_IsString(name) ? name->valuestring : "我的家");
            s_cfg.home_uid = cJSON_IsNumber(uid) ? (int64_t)uid->valuedouble : strtoll(s_cfg.user_id, NULL, 10);
            save_auth_nvs(&s_cfg);
            xSemaphoreGive(s_lock);
            ok = true;
        }
    }
    cJSON_Delete(resp);
    return ok;
}

static void set_qr_error(uint32_t gen, const char *msg)
{
    if (atomic_load(&s_qr_generation) != gen) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_qr.state, sizeof(s_qr.state), "error");
    snprintf(s_qr.error, sizeof(s_qr.error), "%s", msg);
    xSemaphoreGive(s_lock);
}

/* Build https://account.xiaomi.com/longPolling/loginUrl?... from serviceLogin's
 * location URL, stripping `_json` (which breaks browser loginUrl auth with
 * "非法请求"/JSON output) and deduplicating `theme`/`bizDeviceType`. */
static bool build_clean_login_url(const char *loc, char *out, size_t out_cap)
{
    if (!loc || !out || out_cap < 128) return false;
    const char *q = strchr(loc, '?');
    if (!q || !q[1]) return false;
    int n = snprintf(out, out_cap, "https://account.xiaomi.com/longPolling/loginUrl?");
    if (n < 0 || (size_t)n >= out_cap) return false;
    size_t used = (size_t)n;
    bool first = true;

    const char *p = q + 1;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', len);
        size_t klen = eq ? (size_t)(eq - p) : len;
        bool drop = (klen == 0) ||
            (klen == 5 && strncmp(p, "_json", 5) == 0) ||
            (klen == 5 && strncmp(p, "theme", 5) == 0) ||
            (klen == 13 && strncmp(p, "bizDeviceType", 13) == 0) ||
            (klen == 8 && strncmp(p, "_hasLogo", 8) == 0) ||
            (klen == 7 && strncmp(p, "_qrsize", 7) == 0) ||
            (klen == 3 && strncmp(p, "_dc", 3) == 0);
        if (!drop) {
            if (used + (first ? 0 : 1) + len + 1 >= out_cap) return false;
            if (!first) out[used++] = '&';
            memcpy(out + used, p, len);
            used += len;
            out[used] = '\0';
            first = false;
        }
        if (!amp) break;
        p = amp + 1;
    }

    int tail = snprintf(out + used, out_cap - used,
                        "%stheme=&bizDeviceType=&_hasLogo=false&_qrsize=240&_dc=%llu",
                        first ? "" : "&", (unsigned long long)mijia_unix_ms());
    return tail > 0 && used + (size_t)tail < out_cap;
}

typedef struct {
    uint32_t gen;
    uint32_t ttl_s;
    const char *qr_url;
    const char *login_url;
    bool published;
} lp_publish_ctx_t;

static void publish_qr_ready(lp_publish_ctx_t *pub)
{
    if (!pub || pub->published) return;
    pub->published = true;
    uint32_t now = now_ms();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (atomic_load(&s_qr_generation) == pub->gen) {
        snprintf(s_qr.state, sizeof(s_qr.state), "waiting_scan");
        snprintf(s_qr.qr_url, sizeof(s_qr.qr_url), "%s", pub->qr_url ? pub->qr_url : "");
        snprintf(s_qr.login_url, sizeof(s_qr.login_url), "%s", pub->login_url ? pub->login_url : "");
        s_qr.error[0] = '\0';
        s_qr.created_ms = now;
        s_qr.ttl_s = pub->ttl_s;
    }
    xSemaphoreGive(s_lock);
    ESP_LOGW(TAG, "LP connected & QR published gen=%lu ttl=%lus heap=%lu stack_free=%lu",
             (unsigned long)pub->gen, (unsigned long)pub->ttl_s,
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)uxTaskGetStackHighWaterMark(NULL));
}

/* Cancellable single-connection HTTPS long poll using esp_http_client_open +
 * fetch_headers(1000ms) + read(). Publishes the QR / web auth URL ONLY AFTER
 * the GET request to Xiaomi's lp server is actually sent on the wire, so
 * Xiaomi's checkLPStatus is guaranteed code=0 from millisecond 0 (no 70036). */
static esp_err_t mijia_lp_poll_once(const char *url, const char *ua,
                                    uint32_t gen, uint32_t max_wait_ms,
                                    lp_publish_ctx_t *pub,
                                    char **resp_out, int *status_out)
{
    if (resp_out) *resp_out = NULL;
    if (status_out) *status_out = 0;
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 12000,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_ERR_NO_MEM;
    if (ua && *ua) esp_http_client_set_header(client, "User-Agent", ua);
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    esp_http_client_set_header(client, "Connection", "keep-alive");

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "LP open failed gen=%lu err=%s", (unsigned long)gen, esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    /* Request is now live on Xiaomi's lp server -> safe to show QR / open web auth! */
    publish_qr_ready(pub);

    esp_http_client_set_timeout_ms(client, 1000);
    uint32_t t0 = now_ms();
    int64_t hdr = -ESP_ERR_HTTP_EAGAIN;
    while (atomic_load(&s_qr_generation) == gen &&
           (uint32_t)(now_ms() - t0) < max_wait_ms) {
        hdr = esp_http_client_fetch_headers(client);
        if (hdr == -ESP_ERR_HTTP_EAGAIN) {
            continue;
        }
        break;
    }

    char *body = NULL;
    int code = 0;
    if (atomic_load(&s_qr_generation) != gen) {
        err = ESP_ERR_INVALID_STATE;
    } else if (hdr == -ESP_ERR_HTTP_EAGAIN) {
        err = ESP_ERR_TIMEOUT;
    } else if (hdr < 0) {
        err = ESP_FAIL;
    } else {
        code = esp_http_client_get_status_code(client);
        if (code > 0) air_network_response_received();
        esp_http_client_set_timeout_ms(client, 8000);
        size_t cap = 4096, len = 0;
        body = calloc(1, cap);
        if (!body) {
            err = ESP_ERR_NO_MEM;
        } else {
            while (len + 1 < cap) {
                int r = esp_http_client_read(client, body + len, (int)(cap - 1 - len));
                if (r > 0) {
                    len += (size_t)r;
                    body[len] = '\0';
                } else if (r == 0) {
                    break;
                } else if (r == -ESP_ERR_HTTP_EAGAIN) {
                    continue;
                } else {
                    break;
                }
            }
            err = ESP_OK;
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (status_out) *status_out = code;
    if (resp_out) *resp_out = body;
    else free(body);
    return err;
}

static void run_qr_login(uint32_t gen)
{
    if (atomic_load(&s_qr_generation) != gen) {
        atomic_store(&s_qr_running, false);
        return;
    }
    if (!air_network_work_begin()) {
        set_qr_error(gen, "网络忙，请稍后重试");
        atomic_store(&s_qr_running, false);
        return;
    }

    char *resp = NULL;
    char *url = NULL;
    int status = 0;

    size_t free_heap = esp_get_free_heap_size();
    size_t largest_blk = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    ESP_LOGW(TAG, "QR login start gen=%lu heap=%lu largest=%lu stack_free=%lu",
             (unsigned long)gen, (unsigned long)free_heap,
             (unsigned long)largest_blk,
             (unsigned long)uxTaskGetStackHighWaterMark(NULL));
    if (largest_blk < 16384u) {
        set_qr_error(gen, "设备可用连续内存不足（如已开启蓝牙状态上报，请先关闭重启后再登录米家）");
        goto done;
    }

    char ua[320], cookie[256];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ensure_identity_locked();
    snprintf(ua, sizeof(ua), "%s", s_cfg.ua);
    snprintf(cookie, sizeof(cookie), "deviceId=%s;pass_o=%s;uLocale=zh_CN",
             s_cfg.device_id, s_cfg.pass_o);
    xSemaphoreGive(s_lock);

    xSemaphoreTake(s_http_lock, portMAX_DELAY);
    esp_err_t err = mijia_http_req(
        "https://account.xiaomi.com/pass/serviceLogin?_json=true&sid=mijia&_locale=zh_CN",
        HTTP_METHOD_GET, ua, cookie, false, NULL, &resp, 4096, NULL, 0,
        MIJIA_HTTP_TIMEOUT_MS, &status);
    xSemaphoreGive(s_http_lock);
    if (err != ESP_OK || status != 200 || !resp) {
        set_qr_error(gen, "无法连接小米登录服务");
        goto done;
    }

    cJSON *sl = parse_xiaomi_json(resp);
    free(resp);
    resp = NULL;
    cJSON *loc = cJSON_GetObjectItemCaseSensitive(sl, "location");
    url = malloc(1024);
    if (!url) {
        cJSON_Delete(sl);
        set_qr_error(gen, "设备内存不足");
        goto done;
    }
    if (!cJSON_IsString(loc) || !build_clean_login_url(loc->valuestring, url, 1024)) {
        cJSON_Delete(sl);
        set_qr_error(gen, "小米登录参数异常");
        goto done;
    }
    cJSON_Delete(sl);

    xSemaphoreTake(s_http_lock, portMAX_DELAY);
    err = mijia_http_req(url, HTTP_METHOD_GET, ua, NULL, false, NULL,
                         &resp, 4096, NULL, 0, MIJIA_HTTP_TIMEOUT_MS, &status);
    xSemaphoreGive(s_http_lock);
    if (err != ESP_OK || status != 200 || !resp) {
        set_qr_error(gen, "获取米家二维码失败");
        goto done;
    }

    cJSON *qr_json = parse_xiaomi_json(resp);
    free(resp);
    resp = NULL;
    cJSON *qr_img = cJSON_GetObjectItemCaseSensitive(qr_json, "qr");
    cJSON *login_url = cJSON_GetObjectItemCaseSensitive(qr_json, "loginUrl");
    cJSON *lp = cJSON_GetObjectItemCaseSensitive(qr_json, "lp");
    if (!cJSON_IsString(qr_img) || !cJSON_IsString(lp)) {
        cJSON_Delete(qr_json);
        set_qr_error(gen, "二维码响应缺少必要字段");
        goto done;
    }

    char qr_copy[384], login_copy[384];
    snprintf(qr_copy, sizeof(qr_copy), "%s", qr_img->valuestring);
    snprintf(login_copy, sizeof(login_copy), "%s",
             cJSON_IsString(login_url) ? login_url->valuestring : "");
    snprintf(url, 1024, "%s", lp->valuestring);
    cJSON_Delete(qr_json);

    /* Hold a persistent cancellable LP connection; publish QR/loginUrl once LP is live. */
    lp_publish_ctx_t pub = {
        .gen = gen,
        .ttl_s = MIJIA_QR_TTL_S,
        .qr_url = qr_copy,
        .login_url = login_copy,
        .published = false,
    };
    uint32_t started = now_ms();
    uint32_t max_wait_ms = MIJIA_QR_MAX_WAIT_MS;
    cJSON *lp_json = NULL;
    while ((uint32_t)(now_ms() - started) < max_wait_ms &&
           atomic_load(&s_qr_generation) == gen) {
        uint32_t rem_ms = max_wait_ms - (uint32_t)(now_ms() - started);
        xSemaphoreTake(s_http_lock, portMAX_DELAY);
        err = mijia_lp_poll_once(url, ua, gen, rem_ms, &pub, &resp, &status);
        xSemaphoreGive(s_http_lock);
        if (atomic_load(&s_qr_generation) != gen) {
            free(resp);
            resp = NULL;
            break;
        }
        if (err == ESP_OK && status == 200 && resp && resp[0]) {
            ESP_LOGW(TAG, "LP body gen=%lu len=%u head=%.120s",
                     (unsigned long)gen, (unsigned)strlen(resp), resp);
            cJSON *j = parse_xiaomi_json(resp);
            if (j) {
                cJSON *c = cJSON_GetObjectItemCaseSensitive(j, "code");
                cJSON *cb = cJSON_GetObjectItemCaseSensitive(j, "location");
                int code_val = cJSON_IsNumber(c) ? c->valueint : -1;
                ESP_LOGW(TAG, "LP parsed gen=%lu code=%d has_loc=%d",
                         (unsigned long)gen, code_val, cJSON_IsString(cb));
                if (code_val == 0 && cJSON_IsString(cb)) {
                    lp_json = j;
                    free(resp);
                    resp = NULL;
                    break;
                }
                cJSON_Delete(j);
                if (code_val != 0 && code_val != 70001 && code_val != 70002) {
                    free(resp);
                    resp = NULL;
                    set_qr_error(gen, "授权已失效，请重新发起");
                    goto done;
                }
            } else if (resp[0] == '<') {
                free(resp);
                resp = NULL;
                set_qr_error(gen, "小米拒绝了本次授权会话，请重新发起");
                goto done;
            }
        } else if (err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "LP retry gen=%lu err=%s status=%d",
                     (unsigned long)gen, esp_err_to_name(err), status);
        }
        free(resp);
        resp = NULL;
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    if (atomic_load(&s_qr_generation) != gen) {
        if (lp_json) cJSON_Delete(lp_json);
        goto done;
    }
    if (!lp_json) {
        set_qr_error(gen, "授权超时，请重新发起");
        goto done;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_qr.state, sizeof(s_qr.state), "completing");
    xSemaphoreGive(s_lock);

    cJSON *ssec = cJSON_GetObjectItemCaseSensitive(lp_json, "ssecurity");
    cJSON *ptok = cJSON_GetObjectItemCaseSensitive(lp_json, "passToken");
    cJSON *uid = cJSON_GetObjectItemCaseSensitive(lp_json, "userId");
    cJSON *cuid = cJSON_GetObjectItemCaseSensitive(lp_json, "cUserId");
    cJSON *cb = cJSON_GetObjectItemCaseSensitive(lp_json, "location");
    if (!cJSON_IsString(ssec) || !cJSON_IsString(cb) || !cJSON_IsString(cuid)) {
        cJSON_Delete(lp_json);
        set_qr_error(gen, "米家登录凭据不完整");
        goto done;
    }

    char stoken[512] = {0};
    xSemaphoreTake(s_http_lock, portMAX_DELAY);
    bool got_token = follow_sts_callback_locked(cb->valuestring, ua, stoken, sizeof(stoken));
    xSemaphoreGive(s_http_lock);
    if (!got_token) {
        cJSON_Delete(lp_json);
        set_qr_error(gen, "获取米家会话令牌失败");
        goto done;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (cJSON_IsNumber(uid)) snprintf(s_cfg.user_id, sizeof(s_cfg.user_id), "%.0f", uid->valuedouble);
    else if (cJSON_IsString(uid)) snprintf(s_cfg.user_id, sizeof(s_cfg.user_id), "%s", uid->valuestring);
    snprintf(s_cfg.c_user_id, sizeof(s_cfg.c_user_id), "%s", cuid->valuestring);
    snprintf(s_cfg.ssecurity, sizeof(s_cfg.ssecurity), "%s", ssec->valuestring);
    snprintf(s_cfg.service_token, sizeof(s_cfg.service_token), "%s", stoken);
    if (cJSON_IsString(ptok)) snprintf(s_cfg.pass_token, sizeof(s_cfg.pass_token), "%s", ptok->valuestring);
    save_auth_nvs(&s_cfg);
    s_target_fetched_ms = 0;
    xSemaphoreGive(s_lock);
    cJSON_Delete(lp_json);

    xSemaphoreTake(s_http_lock, portMAX_DELAY);
    fetch_primary_home_locked();
    xSemaphoreGive(s_http_lock);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_qr.state, sizeof(s_qr.state), "linked");
    s_qr.error[0] = '\0';
    xSemaphoreGive(s_lock);
    ESP_LOGW(TAG, "Mijia linked uid=%s home=%s", s_cfg.user_id, s_cfg.home_name);

done:
    free(url);
    free(resp);
    atomic_store(&s_qr_running, false);
    air_network_work_end();
}

static bool ensure_mijia_worker(void);

esp_err_t air_mijia_qr_start(char *reason, size_t reason_cap)
{
    if (!s_lock || !s_events || !air_network_sta_connected()) {
        if (reason && reason_cap) snprintf(reason, reason_cap, "请先连接家庭 Wi-Fi");
        return ESP_ERR_INVALID_STATE;
    }
    if (!ensure_mijia_worker()) {
        if (reason && reason_cap) snprintf(reason, reason_cap, "内存不足，请稍后重试");
        return ESP_ERR_NO_MEM;
    }
    /* Bump generation so any active async long-poll exits within ~150 ms and
     * immediately picks up the newly queued QR session without rejecting clicks. */
    uint32_t gen = atomic_fetch_add(&s_qr_generation, 1) + 1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_qr.state, sizeof(s_qr.state), "starting");
    s_qr.qr_url[0] = '\0';
    s_qr.login_url[0] = '\0';
    s_qr.error[0] = '\0';
    s_qr.session_id = gen;
    s_qr.created_ms = now_ms();
    s_qr.ttl_s = MIJIA_QR_TTL_S;
    xSemaphoreGive(s_lock);

    atomic_store(&s_qr_running, true);
    mijia_work_item_t work = {
        .kind = MIJIA_WORK_QR,
        .qr_gen = gen,
    };
    if (xQueueSend(s_events, &work, pdMS_TO_TICKS(100)) != pdTRUE) {
        /* Queue full: drop stale queued items and push the fresh QR request. */
        mijia_work_item_t dummy;
        while (xQueueReceive(s_events, &dummy, 0) == pdTRUE) {}
        if (xQueueSend(s_events, &work, pdMS_TO_TICKS(100)) != pdTRUE) {
            atomic_store(&s_qr_running, false);
            if (reason && reason_cap) snprintf(reason, reason_cap, "米家任务忙，请稍后重试");
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void air_mijia_qr_status_json(char *out, size_t out_cap)
{
    cJSON *j = cJSON_CreateObject();
    if (!j) { snprintf(out, out_cap, "{}"); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const char *st = (air_mijia_linked() && strcmp(s_qr.state, "starting") != 0 &&
                      strcmp(s_qr.state, "waiting_scan") != 0 &&
                      strcmp(s_qr.state, "completing") != 0) ? "linked" : s_qr.state;
    uint32_t rem_s = 0;
    if (strcmp(st, "waiting_scan") == 0 && s_qr.ttl_s > 0) {
        uint32_t elapsed_s = (uint32_t)(now_ms() - s_qr.created_ms) / 1000u;
        rem_s = elapsed_s < s_qr.ttl_s ? (s_qr.ttl_s - elapsed_s) : 0;
    }
    cJSON_AddStringToObject(j, "state", st);
    cJSON_AddBoolToObject(j, "linked", air_mijia_linked());
    cJSON_AddNumberToObject(j, "session_id", (double)s_qr.session_id);
    cJSON_AddNumberToObject(j, "remaining_s", (double)rem_s);
    cJSON_AddStringToObject(j, "qr", s_qr.qr_url);
    cJSON_AddStringToObject(j, "login_url", s_qr.login_url);
    cJSON_AddStringToObject(j, "error", s_qr.error);
    cJSON_AddStringToObject(j, "user_id", s_cfg.user_id);
    cJSON_AddStringToObject(j, "home_name", s_cfg.home_name);
    xSemaphoreGive(s_lock);
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    snprintf(out, out_cap, "%s", s ? s : "{}");
    cJSON_free(s);
}

esp_err_t air_mijia_logout(void)
{
    atomic_fetch_add(&s_qr_generation, 1);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg.user_id[0] = '\0';
    s_cfg.c_user_id[0] = '\0';
    s_cfg.ssecurity[0] = '\0';
    s_cfg.service_token[0] = '\0';
    s_cfg.pass_token[0] = '\0';
    s_cfg.home_id[0] = '\0';
    s_cfg.home_name[0] = '\0';
    s_cfg.home_uid = 0;
    snprintf(s_qr.state, sizeof(s_qr.state), "idle");
    s_qr.qr_url[0] = '\0';
    s_qr.login_url[0] = '\0';
    s_qr.error[0] = '\0';
    s_target_count = 0;
    s_target_fetched_ms = 0;
    esp_err_t err = save_auth_nvs(&s_cfg);
    xSemaphoreGive(s_lock);
    return err;
}

static bool is_controllable_device(const char *model, const char *spec_type)
{
    static const char *const kws[] = {
        "light", "lamp", "bulb", "ceiling", "switch", "plug",
        "outlet", "strip", "relay", "fan", "airpurifier", "air-purifier",
        "heater", "humidifier", "bath-heater"
    };
    for (unsigned i = 0; i < sizeof(kws) / sizeof(kws[0]); ++i) {
        if (model && strstr(model, kws[i])) return true;
        if (spec_type && strstr(spec_type, kws[i])) return true;
    }
    return false;
}

static bool ci_contains(const char *hay, const char *needle)
{
    if (!needle || !*needle) return true;
    if (!hay || !*hay) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        if (strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

/* Parse split multi-gang switch DIDs such as "123456789.s2" into base DID + channel. */
static void parse_split_did(const char *raw_did, char *base_out, size_t base_cap, uint8_t *channel_out)
{
    *channel_out = 1;
    const char *dot = strstr(raw_did, ".s");
    if (dot && isdigit((unsigned char)dot[2])) {
        int ch = atoi(dot + 2);
        if (ch >= 1 && ch <= 8) {
            size_t blen = (size_t)(dot - raw_did);
            if (blen > 0 && blen < base_cap) {
                memcpy(base_out, raw_did, blen);
                base_out[blen] = '\0';
                *channel_out = (uint8_t)ch;
                return;
            }
        }
    }
    if (base_cap > 0) snprintf(base_out, base_cap, "%.*s", (int)(base_cap - 1), raw_did);
}

/* Lightweight streaming parser for https://miot-spec.org/miot-spec-v2/instance?type=<spec>.
 * Finds the N-th (channel) controllable service's boolean "on" property (siid, piid)
 * without allocating a full cJSON tree in RAM. */
typedef struct {
    uint8_t want_channel;
    uint8_t match_count;
    bool found;
    uint8_t found_siid;
    uint8_t found_piid;
    uint8_t first_siid;
    uint8_t first_piid;
    /* Small sliding window across chunk boundaries for JSON token matching. */
    char win[512];
    size_t win_len;
    int cur_siid;
    bool cur_svc_power;
    int pending_iid;
} spec_scan_ctx_t;

static bool is_power_service_type(const char *s, size_t len)
{
    static const char *const svcs[] = {
        ":service:light:", ":service:switch:", ":service:outlet:",
        ":service:fan:", ":service:air-purifier:", ":service:heater:",
        ":service:humidifier:", ":service:bath-heater:"
    };
    for (unsigned i = 0; i < sizeof(svcs) / sizeof(svcs[0]); ++i) {
        size_t sl = strlen(svcs[i]);
        if (len >= sl && memmem(s, len, svcs[i], sl)) return true;
    }
    return false;
}

static void spec_scan_window(spec_scan_ctx_t *sc)
{
    /* Process complete key-value snippets inside sc->win. Keep tail 160 bytes for boundary safety. */
    const char *p = sc->win;
    const char *end = sc->win + sc->win_len;
    while (p < end && !sc->found) {
        const char *q_iid = strstr(p, "\"iid\":");
        const char *q_type = strstr(p, "\"type\":\"");
        if (!q_iid && !q_type) break;

        bool pick_iid = q_iid && (!q_type || q_iid < q_type);
        if (pick_iid) {
            if ((size_t)(end - q_iid) < 16) break; /* Wait for more bytes */
            const char *v = q_iid + 6;
            while (v < end && (*v == ' ' || *v == '\t')) ++v;
            int val = 0;
            bool ok = false;
            while (v < end && isdigit((unsigned char)*v)) {
                val = val * 10 + (*v - '0');
                ok = true;
                ++v;
            }
            if (ok && val > 0 && val < 255) sc->pending_iid = val;
            p = v;
        } else {
            const char *v = q_type + 8;
            const char *close = memchr(v, '"', (size_t)(end - v));
            if (!close) break; /* Wait for closing quote */
            size_t tlen = (size_t)(close - v);
            if (memmem(v, tlen, ":service:", 9)) {
                sc->cur_siid = sc->pending_iid;
                sc->cur_svc_power = is_power_service_type(v, tlen);
            } else if (sc->cur_svc_power && memmem(v, tlen, ":property:on:", 13)) {
                if (sc->cur_siid > 0 && sc->pending_iid > 0) {
                    ++sc->match_count;
                    if (sc->first_siid == 0) {
                        sc->first_siid = (uint8_t)sc->cur_siid;
                        sc->first_piid = (uint8_t)sc->pending_iid;
                    }
                    if (sc->match_count == sc->want_channel) {
                        sc->found = true;
                        sc->found_siid = (uint8_t)sc->cur_siid;
                        sc->found_piid = (uint8_t)sc->pending_iid;
                    }
                }
            }
            p = close + 1;
        }
    }
    /* Keep unconsumed tail (at most 160 bytes) for next chunk. */
    size_t consumed = (size_t)(p - sc->win);
    if (consumed == 0 && sc->win_len > 256) consumed = sc->win_len - 160;
    if (consumed > 0) {
        size_t rem = sc->win_len - consumed;
        if (rem > 0) memmove(sc->win, sc->win + consumed, rem);
        sc->win_len = rem;
        sc->win[sc->win_len] = '\0';
    }
}

static esp_err_t spec_http_cb(esp_http_client_event_t *evt)
{
    spec_scan_ctx_t *sc = evt->user_data;
    if (!sc || evt->event_id != HTTP_EVENT_ON_DATA || !evt->data || evt->data_len <= 0)
        return ESP_OK;
    if (sc->found) return ESP_OK;
    const char *src = (const char *)evt->data;
    size_t rem = (size_t)evt->data_len;
    while (rem > 0 && !sc->found) {
        size_t avail = sizeof(sc->win) - 1 - sc->win_len;
        if (avail == 0) {
            spec_scan_window(sc);
            avail = sizeof(sc->win) - 1 - sc->win_len;
            if (avail == 0) { sc->win_len = 0; avail = sizeof(sc->win) - 1; }
        }
        size_t take = rem < avail ? rem : avail;
        memcpy(sc->win + sc->win_len, src, take);
        sc->win_len += take;
        sc->win[sc->win_len] = '\0';
        src += take;
        rem -= take;
        spec_scan_window(sc);
    }
    return ESP_OK;
}

/* Caller holds s_http_lock. Queries miot-spec.org to resolve real power (siid, piid). */
static bool resolve_spec_power_prop_locked(const char *spec_type, uint8_t channel,
                                           uint8_t *siid_out, uint8_t *piid_out)
{
    if (!spec_type || strncmp(spec_type, "urn:", 4) != 0) return false;
    char url[160];
    snprintf(url, sizeof(url), "https://miot-spec.org/miot-spec-v2/instance?type=%s", spec_type);

    spec_scan_ctx_t sc = {.want_channel = channel > 0 ? channel : 1};
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .event_handler = spec_http_cb,
        .user_data = &sc,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    esp_err_t err = esp_http_client_perform(client);
    int code = (err == ESP_OK) ? esp_http_client_get_status_code(client) : 0;
    esp_http_client_cleanup(client);

    if (err != ESP_OK || code != 200) return false;
    if (sc.found) {
        *siid_out = sc.found_siid;
        *piid_out = sc.found_piid;
        return true;
    }
    if (sc.first_siid > 0 && sc.first_piid > 0) {
        *siid_out = sc.first_siid;
        *piid_out = sc.first_piid;
        return true;
    }
    return false;
}

/* Zero-allocation JSON helpers for extracting scenes and devices directly from
 * decrypted response strings without building a 30+ KiB cJSON DOM on ESP32-C3. */
static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse a JSON string starting at opening '"'. Writes UTF-8 into out and returns pointer past closing '"'. */
static const char *json_read_str(const char *p, char *out, size_t cap)
{
    if (!p || *p != '"') return p;
    ++p;
    size_t w = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            ++p;
            char ch = *p++;
            if (ch == 'u' && p[0] && p[1] && p[2] && p[3]) {
                int h0 = hex_digit(p[0]), h1 = hex_digit(p[1]), h2 = hex_digit(p[2]), h3 = hex_digit(p[3]);
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    p += 4;
                    if (out && cap) {
                        if (cp < 0x80 && w + 1 < cap) {
                            out[w++] = (char)cp;
                        } else if (cp < 0x800 && w + 2 < cap) {
                            out[w++] = (char)(0xC0 | (cp >> 6));
                            out[w++] = (char)(0x80 | (cp & 0x3F));
                        } else if (w + 3 < cap) {
                            out[w++] = (char)(0xE0 | (cp >> 12));
                            out[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            out[w++] = (char)(0x80 | (cp & 0x3F));
                        }
                    }
                    continue;
                }
            }
            if (out && w + 1 < cap) {
                if (ch == 'n') out[w++] = '\n';
                else if (ch == 'r') out[w++] = '\r';
                else if (ch == 't') out[w++] = '\t';
                else out[w++] = ch;
            }
        } else {
            if (out && w + 1 < cap) out[w++] = *p;
            ++p;
        }
    }
    if (out && cap) out[w] = '\0';
    return (*p == '"') ? (p + 1) : p;
}

static const char *json_skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    return p;
}

/* Skip any JSON value (object, array, string, number, bool, null). */
static const char *json_skip_val(const char *p)
{
    p = json_skip_ws(p);
    if (*p == '"') return json_read_str(p, NULL, 0);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') { p = json_read_str(p, NULL, 0); continue; }
            if (*p == '{' || *p == '[') ++depth;
            else if (*p == '}' || *p == ']') { if (--depth <= 0) return p + 1; }
            ++p;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
    return p;
}

/* Read string or integer scalar into out. */
static const char *json_read_scalar(const char *p, char *out, size_t cap)
{
    p = json_skip_ws(p);
    if (*p == '"') return json_read_str(p, out, cap);
    size_t w = 0;
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        if (out && w + 1 < cap) out[w++] = *p;
        ++p;
    }
    if (out && cap) out[w] = '\0';
    return p;
}

static mijia_target_t *append_target_slot(mijia_target_t **arr, unsigned *cap, unsigned *count)
{
    if (*count >= MIJIA_TARGET_MAX) return NULL;
    if (*count >= *cap) {
        unsigned next_cap = (*cap == 0) ? 16 : (*cap * 2);
        if (next_cap > MIJIA_TARGET_MAX) next_cap = MIJIA_TARGET_MAX;
        mijia_target_t *nb = realloc(*arr, next_cap * sizeof(mijia_target_t));
        if (!nb) return NULL;
        *arr = nb;
        *cap = next_cap;
    }
    mijia_target_t *t = &(*arr)[*count];
    memset(t, 0, sizeof(*t));
    ++(*count);
    return t;
}

static void extract_manual_scenes_from_json(const char *json,
                                            mijia_target_t **arr, unsigned *cap, unsigned *count)
{
    const char *p = strstr(json, "\"manual_scene_info_list\"");
    if (!p) return;
    p = strchr(p, '[');
    if (!p) return;
    ++p;
    while (*p && *count < MIJIA_TARGET_MAX) {
        p = json_skip_ws(p);
        if (*p == ']') break;
        if (*p == ',') { ++p; continue; }
        if (*p != '{') { p = json_skip_val(p); continue; }
        ++p;
        char sid[32] = {0}, name[48] = {0};
        while (*p && *p != '}') {
            p = json_skip_ws(p);
            if (*p == ',') { ++p; continue; }
            if (*p != '"') { ++p; continue; }
            char key[32] = {0};
            p = json_read_str(p, key, sizeof(key));
            p = json_skip_ws(p);
            if (*p != ':') continue;
            ++p;
            if (strcmp(key, "scene_id") == 0) p = json_read_scalar(p, sid, sizeof(sid));
            else if (strcmp(key, "name") == 0) p = json_read_scalar(p, name, sizeof(name));
            else p = json_skip_val(p);
        }
        if (*p == '}') ++p;
        if (sid[0] && name[0]) {
            mijia_target_t *t = append_target_slot(arr, cap, count);
            if (t) {
                t->is_scene = true;
                snprintf(t->id, sizeof(t->id), "%s", sid);
                snprintf(t->name, sizeof(t->name), "%s", name);
            }
        }
    }
}

static void extract_devices_from_json(const char *json,
                                      mijia_target_t **arr, unsigned *cap, unsigned *count,
                                      bool *has_more_out, char *max_did_out, size_t max_did_cap)
{
    *has_more_out = false;
    if (max_did_out && max_did_cap) max_did_out[0] = '\0';

    const char *hm = strstr(json, "\"has_more\"");
    if (hm) {
        const char *c = strchr(hm, ':');
        if (c) {
            c = json_skip_ws(c + 1);
            if (strncmp(c, "true", 4) == 0) *has_more_out = true;
        }
    }
    const char *md = strstr(json, "\"max_did\"");
    if (!md) md = strstr(json, "\"next_start_did\"");
    if (md && max_did_out && max_did_cap) {
        const char *c = strchr(md, ':');
        if (c) json_read_scalar(c + 1, max_did_out, max_did_cap);
    }

    const char *p = strstr(json, "\"device_info\"");
    if (!p) return;
    p = strchr(p, '[');
    if (!p) return;
    ++p;
    while (*p && *count < MIJIA_TARGET_MAX) {
        p = json_skip_ws(p);
        if (*p == ']') break;
        if (*p == ',') { ++p; continue; }
        if (*p != '{') { p = json_skip_val(p); continue; }
        ++p;
        char did[40] = {0}, name[48] = {0}, model[48] = {0}, spec[80] = {0};
        while (*p && *p != '}') {
            p = json_skip_ws(p);
            if (*p == ',') { ++p; continue; }
            if (*p != '"') { ++p; continue; }
            char key[32] = {0};
            p = json_read_str(p, key, sizeof(key));
            p = json_skip_ws(p);
            if (*p != ':') continue;
            ++p;
            if (strcmp(key, "did") == 0) p = json_read_scalar(p, did, sizeof(did));
            else if (strcmp(key, "name") == 0) p = json_read_scalar(p, name, sizeof(name));
            else if (strcmp(key, "model") == 0) p = json_read_scalar(p, model, sizeof(model));
            else if (strcmp(key, "spec_type") == 0) p = json_read_scalar(p, spec, sizeof(spec));
            else p = json_skip_val(p);
        }
        if (*p == '}') ++p;
        if (!did[0] || !name[0]) continue;
        if (!is_controllable_device(model[0] ? model : NULL, spec[0] ? spec : NULL)) continue;
        mijia_target_t *t = append_target_slot(arr, cap, count);
        if (!t) break;
        t->is_scene = false;
        parse_split_did(did, t->id, sizeof(t->id), &t->channel);
        t->siid = (uint8_t)(t->channel + 1);
        t->piid = 1;
        if (spec[0]) {
            const char *suf = strncmp(spec, MIOT_SPEC_DEV_PREFIX, sizeof(MIOT_SPEC_DEV_PREFIX) - 1) == 0
                ? spec + sizeof(MIOT_SPEC_DEV_PREFIX) - 1 : spec;
            snprintf(t->spec_suffix, sizeof(t->spec_suffix), "%.*s", (int)(sizeof(t->spec_suffix) - 1), suf);
        }
        snprintf(t->name, sizeof(t->name), "%s", name);
    }
}

static esp_err_t refresh_target_cache(void)
{
    /* Free existing cache BEFORE TLS requests so mbedTLS gets the largest contiguous block. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    free(s_targets);
    s_targets = NULL;
    s_target_cap = 0;
    s_target_count = 0;
    s_target_fetched_ms = 0;
    xSemaphoreGive(s_lock);

    xSemaphoreTake(s_http_lock, portMAX_DELAY);
    /* Fail before the first TLS handshake when contiguous heap is already too
     * small (typically BLE telemetry on). This keeps a low-memory condition
     * distinguishable from network/auth failures at the HTTP API. */
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largest < MIJIA_SEARCH_MIN_LARGEST) {
        xSemaphoreGive(s_http_lock);
        ESP_LOGW(TAG, "target search blocked: largest=%lu < %u heap=%lu",
                 (unsigned long)largest, (unsigned)MIJIA_SEARCH_MIN_LARGEST,
                 (unsigned long)esp_get_free_heap_size());
        return ESP_ERR_NO_MEM;
    }
    if (!s_cfg.home_id[0]) fetch_primary_home_locked();

    char home_id[32];
    int64_t home_uid = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(home_id, sizeof(home_id), "%s", s_cfg.home_id);
    home_uid = s_cfg.home_uid;
    xSemaphoreGive(s_lock);
    if (!home_id[0]) {
        xSemaphoreGive(s_http_lock);
        return ESP_ERR_INVALID_STATE;
    }

    mijia_target_t *fresh = NULL;
    unsigned fresh_cap = 0, count = 0;
    bool any_ok = false;
    esp_err_t devices_err = ESP_OK;

    /* 1) Manual scenes (zero-cJSON scan) */
    char req[288];
    snprintf(req, sizeof(req),
             "{\"app_version\":12,\"get_type\":2,\"home_id\":\"%s\",\"owner_uid\":%lld}",
             home_id, (long long)home_uid);
    char *sc_raw = mijia_api_post_raw_locked(
        "/appgateway/miot/appsceneservice/AppSceneService/GetSimpleSceneList",
        req, 24576, true);
    if (sc_raw) {
        any_ok = true;
        extract_manual_scenes_from_json(sc_raw, &fresh, &fresh_cap, &count);
        free(sc_raw);
    }
    unsigned scene_count = count;

    /* 2) Controllable light/switch devices (paginated with small limit=8 & max_did cursor) */
    char start_did[48] = {0};
    for (unsigned page = 0; page < MIJIA_DEV_MAX_PAGES && count < MIJIA_TARGET_MAX; ++page) {
        snprintf(req, sizeof(req),
                 "{\"home_owner\":%lld,\"home_id\":%lld,\"limit\":%d,\"start_did\":\"%s\","
                 "\"get_split_device\":true,\"support_smart_home\":true,"
                 "\"get_cariot_device\":false,\"get_third_device\":true}",
                 (long long)home_uid, strtoll(home_id, NULL, 10),
                 MIJIA_DEV_PAGE_LIMIT, start_did);
        char *dev_raw = mijia_api_post_raw_locked("/home/home_device_list", req, 24576, true);
        if (!dev_raw) {
            devices_err = (s_api_last_err == ESP_ERR_NO_MEM) ? ESP_ERR_NO_MEM : ESP_FAIL;
            ESP_LOGW(TAG, "device list page %u failed: %s (scenes=%u devices=%u)",
                     page, esp_err_to_name(devices_err), scene_count, count - scene_count);
            break;
        }
        any_ok = true;
        bool has_more = false;
        char next_did[48] = {0};
        extract_devices_from_json(dev_raw, &fresh, &fresh_cap, &count,
                                  &has_more, next_did, sizeof(next_did));
        free(dev_raw);
        if (!has_more || !next_did[0] || strcmp(next_did, start_did) == 0) break;
        snprintf(start_did, sizeof(start_did), "%s", next_did);
    }

    xSemaphoreGive(s_http_lock);
    if (devices_err != ESP_OK) {
        /* Never publish a scene-only/partial cache as a successful result after
         * the device list failed; the API must surface the failure instead of
         * letting the UI claim there are no controllable devices. */
        free(fresh);
        ESP_LOGW(TAG, "target cache refresh failed: device list err=%s scenes=%u devices=%u heap=%lu largest=%lu",
                 esp_err_to_name(devices_err), scene_count, count - scene_count,
                 (unsigned long)esp_get_free_heap_size(),
                 (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return devices_err;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_targets = fresh;
    s_target_cap = fresh_cap;
    s_target_count = count;
    if (any_ok) s_target_fetched_ms = now_ms();
    xSemaphoreGive(s_lock);
    ESP_LOGW(TAG, "target cache refreshed: ok=%d scenes=%u devices=%u heap=%lu largest=%lu",
             any_ok, scene_count, count - scene_count,
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    return any_ok ? ESP_OK : ESP_FAIL;
}

esp_err_t air_mijia_search_targets(const char *query, unsigned offset, bool refresh,
                                   char **out_json)
{
    if (!out_json) return ESP_ERR_INVALID_ARG;
    *out_json = NULL;
    if (!air_mijia_linked()) return ESP_ERR_INVALID_STATE;
    if (refresh || !s_target_fetched_ms ||
        (uint32_t)(now_ms() - s_target_fetched_ms) > MIJIA_TARGET_TTL_MS) {
        esp_err_t err = refresh_target_cache();
        if (err != ESP_OK) return err;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON *items = cJSON_AddArrayToObject(root, "items");
    unsigned matched = 0, added = 0;
    bool more = false;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (unsigned i = 0; i < s_target_count; ++i) {
        const mijia_target_t *t = &s_targets[i];
        if (!ci_contains(t->name, query) && !ci_contains(t->id, query)) continue;
        if (matched < offset) { ++matched; continue; }
        if (added >= MIJIA_TARGET_PAGE) { more = true; break; }
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "kind", t->is_scene ? "scene" : "prop");
        cJSON_AddStringToObject(obj, "id", t->id);
        cJSON_AddStringToObject(obj, "name", t->name);
        if (t->is_scene) {
            cJSON_AddStringToObject(obj, "home_id", s_cfg.home_id);
            cJSON_AddNumberToObject(obj, "owner_uid", (double)s_cfg.home_uid);
        } else {
            cJSON_AddNumberToObject(obj, "siid", t->siid);
            cJSON_AddNumberToObject(obj, "piid", t->piid);
            if (t->channel > 1) cJSON_AddNumberToObject(obj, "ch", t->channel);
            if (t->spec_suffix[0]) {
                char full_spec[80];
                if (strncmp(t->spec_suffix, "urn:", 4) == 0)
                    snprintf(full_spec, sizeof(full_spec), "%s", t->spec_suffix);
                else
                    snprintf(full_spec, sizeof(full_spec), "%s%s", MIOT_SPEC_DEV_PREFIX, t->spec_suffix);
                cJSON_AddStringToObject(obj, "spec_type", full_spec);
            }
        }
        cJSON_AddItemToArray(items, obj);
        ++matched;
        ++added;
    }
    xSemaphoreGive(s_lock);

    cJSON_AddBoolToObject(root, "more", more);
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!s) return ESP_ERR_NO_MEM;
    *out_json = s;
    return ESP_OK;
}

static bool prop_action_once_locked(const char *did, int siid, int piid, const char *op_s)
{
    bool next_val = true;
    if (strcmp(op_s, "off") == 0) {
        next_val = false;
    } else if (strcmp(op_s, "toggle") == 0) {
        char get_req[192];
        snprintf(get_req, sizeof(get_req),
                 "{\"params\":[{\"did\":\"%s\",\"siid\":%d,\"piid\":%d}],\"datasource\":1}",
                 did, siid, piid);
        cJSON *gr = mijia_api_post_locked("/miotspec/prop/get", get_req, 2048, true);
        if (!gr) return false;
        cJSON *res = cJSON_GetObjectItemCaseSensitive(gr, "result");
        cJSON *first = cJSON_IsArray(res) ? cJSON_GetArrayItem(res, 0) : NULL;
        cJSON *gcode = cJSON_GetObjectItemCaseSensitive(first, "code");
        cJSON *val = cJSON_GetObjectItemCaseSensitive(first, "value");
        bool get_ok = cJSON_IsNumber(gcode) && gcode->valueint == 0 && (cJSON_IsBool(val) || cJSON_IsNumber(val));
        if (!get_ok) {
            ESP_LOGW(TAG, "prop/get failed did=%s siid=%d piid=%d code=%d",
                     did, siid, piid, cJSON_IsNumber(gcode) ? gcode->valueint : -999);
            cJSON_Delete(gr);
            return false;
        }
        if (cJSON_IsBool(val)) next_val = !cJSON_IsTrue(val);
        else next_val = (val->valueint == 0);
        cJSON_Delete(gr);
    }

    char set_req[192];
    snprintf(set_req, sizeof(set_req),
             "{\"params\":[{\"did\":\"%s\",\"siid\":%d,\"piid\":%d,\"value\":%s}]}",
             did, siid, piid, next_val ? "true" : "false");
    cJSON *sr = mijia_api_post_locked("/miotspec/prop/set", set_req, 2048, true);
    if (!sr) return false;
    bool ok = false;
    cJSON *res = cJSON_GetObjectItemCaseSensitive(sr, "result");
    cJSON *first = cJSON_IsArray(res) ? cJSON_GetArrayItem(res, 0) : NULL;
    cJSON *code = cJSON_GetObjectItemCaseSensitive(first, "code");
    if (cJSON_IsNumber(code) && (code->valueint == 0 || code->valueint == 1)) {
        ok = true;
    } else {
        ESP_LOGW(TAG, "prop/set failed did=%s siid=%d piid=%d code=%d",
                 did, siid, piid, cJSON_IsNumber(code) ? code->valueint : -999);
    }
    cJSON_Delete(sr);
    return ok;
}

/* Executes one action; if a prop action fails and spec_type yields a different (siid, piid),
 * retries with the resolved property and marks *mutated=true so the caller persists it. */
static bool execute_one_action_locked(cJSON *act, bool *mutated, char *tag_out, size_t tag_cap)
{
    if (tag_out && tag_cap) tag_out[0] = '\0';
    cJSON *kind = cJSON_GetObjectItemCaseSensitive(act, "kind");
    if (!cJSON_IsString(kind)) return false;
    if (strcmp(kind->valuestring, "scene") == 0) {
        cJSON *sid = cJSON_GetObjectItemCaseSensitive(act, "id");
        cJSON *hid = cJSON_GetObjectItemCaseSensitive(act, "home_id");
        cJSON *uid = cJSON_GetObjectItemCaseSensitive(act, "owner_uid");
        if (!cJSON_IsString(sid) || !cJSON_IsString(hid)) return false;
        size_t slen = strlen(sid->valuestring);
        const char *stail = slen > 6 ? sid->valuestring + slen - 6 : sid->valuestring;
        int64_t owner = cJSON_IsNumber(uid) ? (int64_t)uid->valuedouble : s_cfg.home_uid;
        char req[256];
        snprintf(req, sizeof(req),
                 "{\"scene_id\":\"%s\",\"scene_type\":2,\"phone_id\":\"null\","
                 "\"home_id\":\"%s\",\"owner_uid\":%lld}",
                 sid->valuestring, hid->valuestring, (long long)owner);
        cJSON *resp = mijia_api_post_locked(
            "/appgateway/miot/appsceneservice/AppSceneService/NewRunScene",
            req, 2048, true);
        bool ok = false;
        const char *rtag = "err";
        if (resp) {
            cJSON *res = cJSON_GetObjectItemCaseSensitive(resp, "result");
            if (cJSON_IsBool(res)) {
                s_last_diag.has_res_bool = true;
                s_last_diag.res_bool = cJSON_IsTrue(res);
                ok = s_last_diag.res_bool;
                rtag = ok ? "T" : "F";
                if (!ok) {
                    s_last_diag.res_enum = AIR_ACT_RES_RESULT_FALSE;
                    ESP_LOGW(TAG, "NewRunScene sid=..%s returned result=false", stail);
                }
            } else if (cJSON_IsObject(res)) {
                cJSON *rc = cJSON_GetObjectItemCaseSensitive(res, "code");
                if (cJSON_IsNumber(rc) && rc->valueint != 0) {
                    s_last_diag.api_code = rc->valueint;
                    s_last_diag.res_enum = AIR_ACT_RES_RESULT_FALSE;
                    rtag = "rc";
                    ok = false;
                } else {
                    rtag = "obj";
                    ok = true;
                }
            } else {
                rtag = res ? "ok" : "nil";
                ok = true;
            }
            cJSON_Delete(resp);
        }
        if (tag_out && tag_cap) {
            snprintf(tag_out, tag_cap, "sc=%s r=%s", stail, rtag);
        }
        return ok;
    }
    if (strcmp(kind->valuestring, "prop") == 0) {
        cJSON *did = cJSON_GetObjectItemCaseSensitive(act, "id");
        cJSON *siid = cJSON_GetObjectItemCaseSensitive(act, "siid");
        cJSON *piid = cJSON_GetObjectItemCaseSensitive(act, "piid");
        cJSON *op = cJSON_GetObjectItemCaseSensitive(act, "op");
        cJSON *spec = cJSON_GetObjectItemCaseSensitive(act, "spec_type");
        cJSON *ch = cJSON_GetObjectItemCaseSensitive(act, "ch");
        if (!cJSON_IsString(did) || !cJSON_IsNumber(siid) || !cJSON_IsNumber(piid))
            return false;
        size_t dlen = strlen(did->valuestring);
        const char *dtail = dlen > 6 ? did->valuestring + dlen - 6 : did->valuestring;
        const char *op_s = cJSON_IsString(op) ? op->valuestring : "toggle";
        int cur_s = siid->valueint, cur_p = piid->valueint;
        if (tag_out && tag_cap) {
            snprintf(tag_out, tag_cap, "p=%s %d.%d", dtail, cur_s, cur_p);
        }
        if (prop_action_once_locked(did->valuestring, cur_s, cur_p, op_s)) return true;

        /* Fallback: dynamically resolve real (siid, piid) via miot-spec.org if spec_type is present. */
        uint8_t rs = 0, rp = 0;
        uint8_t chan = (cJSON_IsNumber(ch) && ch->valueint >= 1) ? (uint8_t)ch->valueint : 1;
        if (cJSON_IsString(spec) &&
            resolve_spec_power_prop_locked(spec->valuestring, chan, &rs, &rp) &&
            (rs != cur_s || rp != cur_p)) {
            ESP_LOGW(TAG, "resolved spec %s -> siid=%u piid=%u (was %d,%d)",
                     spec->valuestring, rs, rp, cur_s, cur_p);
            if (prop_action_once_locked(did->valuestring, rs, rp, op_s)) {
                cJSON_SetNumberValue(siid, rs);
                cJSON_SetNumberValue(piid, rp);
                if (mutated) *mutated = true;
                return true;
            }
        }
        return false;
    }
    return false;
}

static void mijia_worker_task(void *unused)
{
    (void)unused;
    mijia_work_item_t ev;
    while (xQueueReceive(s_events, &ev, portMAX_DELAY) == pdTRUE) {
        if (ev.kind == MIJIA_WORK_QR) {
            run_qr_login(ev.qr_gen);
            continue;
        }
        uint16_t trace = air_evtlog_trace_for_feedback(ev.feedback);
        int16_t kg = (int16_t)((ev.key + 1) * 10 + (int)ev.gesture);
        uint32_t t0 = now_ms();
        if (!air_event_fresh(ev.created_ms, t0)) {
            air_led_finish(ev.feedback, AIR_LED_RESULT_FAILED);
            air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE, AIR_EVT_LVL_WARN,
                              trace, 0, kg, (int16_t)(AIR_ROUTE_MIJIA * 100 + AIR_LED_RESULT_FAILED),
                              0, 0, 0, AIR_ACT_RES_EXPIRED, "mijia_expired");
            continue;
        }
        char *prog = NULL;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        const char *src = ev.gesture == AIR_KEY_LONG ? s_cfg.long_programs[ev.key]
            : ev.gesture == AIR_KEY_DOUBLE ? s_cfg.double_programs[ev.key]
            : s_cfg.programs[ev.key];
        if (src && src[0]) prog = strdup(src);
        xSemaphoreGive(s_lock);

        cJSON *arr = prog ? cJSON_Parse(prog) : NULL;
        free(prog);
        if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) {
            cJSON_Delete(arr);
            air_led_finish(ev.feedback, AIR_LED_RESULT_FAILED);
            air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE, AIR_EVT_LVL_WARN,
                              trace, 0, kg, (int16_t)(AIR_ROUTE_MIJIA * 100 + AIR_LED_RESULT_FAILED),
                              0, 0, 0, AIR_ACT_RES_EMPTY_PROG, "mijia_empty_prog");
            continue;
        }
        if (!air_network_work_begin()) {
            cJSON_Delete(arr);
            air_led_finish(ev.feedback, AIR_LED_RESULT_FAILED);
            air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE, AIR_EVT_LVL_WARN,
                              trace, 0, kg, (int16_t)(AIR_ROUTE_MIJIA * 100 + AIR_LED_RESULT_FAILED),
                              0, 0, 0, AIR_ACT_RES_NET_BUSY, "mijia_net_busy");
            continue;
        }
        air_led_wait(ev.feedback);
        bool all_ok = true;
        bool mutated = false;
        char last_tag[24] = {0};
        mijia_call_diag_t diag = {0};
        xSemaphoreTake(s_http_lock, portMAX_DELAY);
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, arr) {
            char tag[24] = {0};
            if (!execute_one_action_locked(item, &mutated, tag, sizeof(tag))) all_ok = false;
            if (tag[0]) snprintf(last_tag, sizeof(last_tag), "%s", tag);
            diag = s_last_diag;
        }
        xSemaphoreGive(s_http_lock);
        if (mutated) {
            char *updated = cJSON_PrintUnformatted(arr);
            if (updated) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                char **slot = ev.gesture == AIR_KEY_LONG ? &s_cfg.long_programs[ev.key]
                    : ev.gesture == AIR_KEY_DOUBLE ? &s_cfg.double_programs[ev.key]
                    : &s_cfg.programs[ev.key];
                if (set_prog_slot(slot, updated) == ESP_OK) save_programs_nvs(&s_cfg);
                xSemaphoreGive(s_lock);
                cJSON_free(updated);
            }
        }
        cJSON_Delete(arr);
        air_network_work_end();
        air_led_result_t led_res = all_ok ? AIR_LED_RESULT_CONFIRMED : AIR_LED_RESULT_FAILED;
        air_led_finish(ev.feedback, led_res);
        uint32_t dur = now_ms() - t0;
        int32_t err_out = all_ok ? 0 : (diag.api_code ? diag.api_code : diag.esp_err);
        uint8_t eflags = diag.token_refreshed ? AIR_EVT_FLAG_TOKEN_REFRESH : 0;
        air_evtlog_record(AIR_EVT_CAT_ACTION, AIR_EVT_ACT_DONE,
                          all_ok ? AIR_EVT_LVL_INFO : AIR_EVT_LVL_ERR,
                          trace, eflags, kg,
                          (int16_t)(AIR_ROUTE_MIJIA * 100 + (int)led_res),
                          err_out, dur > 65535u ? 65535u : (uint16_t)dur,
                          (uint16_t)(diag.http_status > 0 ? diag.http_status : 0),
                          (uint16_t)(all_ok ? AIR_ACT_RES_OK : diag.res_enum),
                          last_tag[0] ? last_tag : "mijia");
    }
}

static bool ensure_mijia_worker(void)
{
    if (s_mijia_worker) return true;
    if (!s_events) return false;
    return xTaskCreate(mijia_worker_task, "mijia_exec", 6144, NULL, 4, &s_mijia_worker) == pdPASS;
}

esp_err_t air_mijia_start(void)
{
    if (!s_events) s_events = xQueueCreate(4, sizeof(mijia_work_item_t));
    if (!s_events) return ESP_ERR_NO_MEM;
    /* Lazy-create the 6 KiB Mijia worker only when Mijia is linked (or when QR
       login starts) so HA/MQTT-only devices preserve +6 KiB contiguous heap. */
    if (air_mijia_linked() && !ensure_mijia_worker()) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

bool air_mijia_queue_key(int key_index, air_key_gesture_t gesture, uint32_t feedback)
{
    if (!s_events || !air_mijia_linked() || key_index < 0 || key_index > 2) return false;
    if (!ensure_mijia_worker()) return false;
    mijia_work_item_t ev = {
        .kind = MIJIA_WORK_KEY,
        .key = (uint8_t)key_index,
        .gesture = gesture,
        .feedback = feedback,
        .created_ms = now_ms(),
    };
    return xQueueSend(s_events, &ev, 0) == pdTRUE;
}

static void add_prog_array(cJSON *parent, const char *name, char *const progs[3])
{
    cJSON *arr = cJSON_AddArrayToObject(parent, name);
    for (int i = 0; i < 3; ++i) {
        cJSON *parsed = (progs[i] && progs[i][0]) ? cJSON_Parse(progs[i]) : NULL;
        if (!cJSON_IsArray(parsed)) {
            cJSON_Delete(parsed);
            parsed = cJSON_CreateArray();
        }
        cJSON_AddItemToArray(arr, parsed);
    }
}

char *air_mijia_json_body(void)
{
    cJSON *j = cJSON_CreateObject();
    if (!j) return NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddBoolToObject(j, "linked", air_mijia_linked());
    cJSON_AddStringToObject(j, "state", air_mijia_state());
    cJSON_AddStringToObject(j, "user_id", s_cfg.user_id);
    cJSON_AddStringToObject(j, "home_name", s_cfg.home_name);
    add_prog_array(j, "programs", s_cfg.programs);
    add_prog_array(j, "long_programs", s_cfg.long_programs);
    add_prog_array(j, "double_programs", s_cfg.double_programs);
    xSemaphoreGive(s_lock);
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    return s;
}

esp_err_t air_mijia_set_programs(const char *const programs[3],
                                 const char *const long_programs[3],
                                 const char *const double_programs[3])
{
    if (!programs || !long_programs || !double_programs) return ESP_ERR_INVALID_ARG;
    for (int i = 0; i < 3; ++i) {
        if (strlen(programs[i]) >= AIR_MIJIA_PROGRAM_CAP ||
            strlen(long_programs[i]) >= AIR_MIJIA_PROGRAM_CAP ||
            strlen(double_programs[i]) >= AIR_MIJIA_PROGRAM_CAP)
            return ESP_ERR_INVALID_SIZE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    for (int i = 0; i < 3 && err == ESP_OK; ++i) {
        err = set_prog_slot(&s_cfg.programs[i], programs[i]);
        if (err == ESP_OK) err = set_prog_slot(&s_cfg.long_programs[i], long_programs[i]);
        if (err == ESP_OK) err = set_prog_slot(&s_cfg.double_programs[i], double_programs[i]);
    }
    if (err == ESP_OK) err = save_programs_nvs(&s_cfg);
    xSemaphoreGive(s_lock);
    return err;
}

#else

esp_err_t air_mijia_load(void) { return ESP_OK; }
esp_err_t air_mijia_start(void) { return ESP_OK; }
bool air_mijia_linked(void) { return false; }
const char *air_mijia_state(void) { return "unsupported"; }
bool air_mijia_double_configured(int key_index) { (void)key_index; return false; }
bool air_mijia_queue_key(int key_index, air_key_gesture_t gesture, uint32_t feedback)
{ (void)key_index; (void)gesture; (void)feedback; return false; }
esp_err_t air_mijia_qr_start(char *reason, size_t reason_cap)
{ (void)reason; (void)reason_cap; return ESP_ERR_NOT_SUPPORTED; }
void air_mijia_qr_status_json(char *out, size_t out_cap)
{ if (out && out_cap) out[0] = '\0'; }
esp_err_t air_mijia_logout(void) { return ESP_ERR_NOT_SUPPORTED; }
char *air_mijia_json_body(void) { return NULL; }
esp_err_t air_mijia_set_programs(const char *const p[3], const char *const l[3], const char *const d[3])
{ (void)p; (void)l; (void)d; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t air_mijia_search_targets(const char *q, unsigned o, bool r, char **out)
{ (void)q; (void)o; (void)r; if (out) *out = NULL; return ESP_ERR_NOT_SUPPORTED; }

#endif
