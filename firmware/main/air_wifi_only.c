/* Link-compatible absence of the personal BLE/diagnostic subsystem. No radio,
   host, pairing data, tasks, callbacks or periodic NVS writes exist here. */
#include "air_ble.h"
#include "air_ble_control.h"
#include "air_diag.h"
#include "air_ble_setup.h"
esp_err_t air_ble_start(void) { return ESP_ERR_NOT_SUPPORTED; }
bool air_ble_queue_key(unsigned key, air_key_gesture_t gesture, uint32_t feedback)
{ (void)key; (void)gesture; (void)feedback; return false; }
void air_ble_set_telemetry(const air_ble_telemetry_t *value) { (void)value; }
bool air_ble_ready(void) { return false; }
bool air_ble_started(void) { return false; }
void air_ble_address(char *out, size_t size) { if (out && size) out[0] = 0; }
unsigned air_ble_broadcasts(void) { return 0; }
unsigned air_ble_failures(void) { return 0; }
void air_ble_control_handler(air_ble_control_fn fn) { (void)fn; }
esp_err_t air_ble_control_init(void) { return ESP_ERR_NOT_SUPPORTED; }
void air_ble_control_gap(struct ble_gap_event *event) { (void)event; }
bool air_ble_control_connected(void) { return air_ble_setup_connected(); }
bool air_ble_control_advertising_allowed(void) { return false; }
void air_ble_control_name(char out[9]) { out[0] = 0; }
void air_diag_init(void) {}
void air_diag_poll(const air_diag_input_t *input) { (void)input; }
unsigned air_diag_count(void) { return 0; }
bool air_diag_get(unsigned index, air_diag_point_t *out) { (void)index; (void)out; return false; }
