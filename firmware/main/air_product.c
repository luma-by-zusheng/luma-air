#include <stdbool.h>
#include "air_diag.h"
#include "air_evtlog.h"
#include "air_product.h"
#if CONFIG_LUMA_WIFI_PRODUCT
#include <stdatomic.h>
#include <string.h>
#include "esp_random.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "nvs.h"
static bool setup_complete;
static char s_token[33];
static atomic_uint s_pair_until_ms;

/* App-owned user data, including stale personal-mode settings if this board
 * was ever reflashed. Keep airbatt (calibration) and all ESP-IDF/OTA storage. */
static const char *const user_namespaces[] = {
    "airuser", "airha", "airled", "airlock", "air_local",
    "auto_lan", "airdiag", "nimble_bond", "airmijia",
    "gwairs", "gwboard", "gwlocal", "mibeacon", "airactions", "airsetup"
};

static esp_err_t erase_user_namespace(const char *name)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(name, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_erase_all(handle);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t air_product_resume_factory_reset(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airsetup", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    uint8_t pending = 0;
    err = nvs_get_u8(handle, "reset_pending", &pending);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    if (!pending) return ESP_OK;
    /* airsetup is last so a power cut always leaves the marker in place until
     * all user-owned namespaces have been committed empty. */
    for (unsigned i = 0; i < sizeof(user_namespaces)/sizeof(user_namespaces[0]); ++i) {
        err = erase_user_namespace(user_namespaces[i]);
        if (err != ESP_OK) return err;
    }
    (void)air_diag_erase_all();
    (void)air_evtlog_erase_all();
    memset(s_token, 0, sizeof(s_token));
    setup_complete = false;
    atomic_store(&s_pair_until_ms, 0);
    return ESP_OK;
}

esp_err_t air_product_factory_reset(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airsetup", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(handle, "reset_pending", 1);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) return err;
    return air_product_resume_factory_reset();
}

static bool token_format(const char *value)
{
    if (strlen(value) != 32) return false;
    for (unsigned i = 0; i < 32; ++i)
        if (!((value[i] >= '0' && value[i] <= '9') ||
              (value[i] >= 'a' && value[i] <= 'f'))) return false;
    return true;
}

esp_err_t air_product_init(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airsetup", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    uint8_t complete = 0;
    err = nvs_get_u8(handle, "complete", &complete);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    setup_complete = complete == 1;
    if (err == ESP_OK) {
        size_t cap = sizeof(s_token);
        err = nvs_get_str(handle, "owner", s_token, &cap);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            uint8_t bytes[16];
            static const char hex[] = "0123456789abcdef";
            esp_fill_random(bytes, sizeof(bytes));
            for (unsigned i = 0; i < sizeof(bytes); ++i) {
                s_token[i * 2] = hex[bytes[i] >> 4];
                s_token[i * 2 + 1] = hex[bytes[i] & 15];
            }
            s_token[32] = '\0';
            memset(bytes, 0, sizeof(bytes));
            err = nvs_set_str(handle, "owner", s_token);
            if (err == ESP_OK) err = nvs_commit(handle);
        } else if (err == ESP_OK && !token_format(s_token)) {
            err = ESP_ERR_INVALID_STATE; /* Never silently rotate an existing owner. */
        }
    }
    nvs_close(handle);
    return err;
}
bool air_product_setup_complete(void) { return setup_complete; }
const char *air_product_owner_token(void) { return s_token; }
void air_product_open_pairing(void)
{
    atomic_store(&s_pair_until_ms, (uint32_t)(esp_timer_get_time() / 1000) + 180000u);
}
bool air_product_ble_pairing_allowed(void)
{
    if (!setup_complete) return true;
    uint32_t until=atomic_load(&s_pair_until_ms);
    return until && (int32_t)(until-(uint32_t)(esp_timer_get_time()/1000))>0;
}
bool air_product_pairable(httpd_req_t *request)
{
    (void)request;
    return true;
}
bool air_product_authorized(httpd_req_t *request)
{
    (void)request;
    return true;
}
esp_err_t air_product_finish_setup(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airsetup", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(handle, "complete", 1);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err == ESP_OK) {
        setup_complete = true;
        atomic_store(&s_pair_until_ms, 0);
    }
    return err;
}
#else
esp_err_t air_product_resume_factory_reset(void) { return ESP_OK; }
esp_err_t air_product_factory_reset(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t air_product_init(void) { return ESP_OK; }
bool air_product_setup_complete(void) { return true; }
esp_err_t air_product_finish_setup(void) { return ESP_OK; }
bool air_product_authorized(httpd_req_t *request) { (void)request; return true; }
bool air_product_pairable(httpd_req_t *request) { (void)request; return false; }
const char *air_product_owner_token(void) { return ""; }
void air_product_open_pairing(void) {}
bool air_product_ble_pairing_allowed(void) { return false; }
#endif
