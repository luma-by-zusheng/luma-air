#include "air_lock.h"
#include <stdatomic.h>
#include "nvs.h"

/* One byte commits configuration and state together; provisioning is untouched.
   Only unlocked HTTP configuration and the key scanner change this state. */
static atomic_uint s_value, s_epoch;
static esp_err_t save(unsigned value)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airlock", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(handle, "state", (uint8_t)value);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err == ESP_OK) {
        atomic_fetch_add(&s_epoch, 1);
        atomic_store(&s_value, value);
    }
    return err;
}
esp_err_t air_lock_load(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airlock", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    uint8_t value = 0;
    err = nvs_get_u8(handle, "state", &value);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    if ((value & ~7u) || ((value & 4u) && !(value & 3u))) return ESP_ERR_INVALID_ARG;
    atomic_store(&s_value, value);
    return ESP_OK;
}
unsigned air_lock_key(void) { return atomic_load(&s_value) & 3u; }
bool air_lock_active(void) { return (atomic_load(&s_value) & 4u) != 0; }
uint32_t air_lock_epoch(void) { return atomic_load(&s_epoch); }
esp_err_t air_lock_configure(unsigned key)
{
    if (key > 3 || air_lock_active()) return ESP_ERR_INVALID_ARG;
    return save(key);
}
esp_err_t air_lock_toggle(void)
{
    unsigned value = atomic_load(&s_value);
    if (!(value & 3u)) return ESP_ERR_INVALID_STATE;
    return save(value ^ 4u);
}
