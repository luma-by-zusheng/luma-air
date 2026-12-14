#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "host/ble_gap.h"
#include "luma_ble_config.h"
#include "gateway_registry_policy.h"

void gateway_manager_init(const gateway_air_t *defaults,unsigned count);
void gateway_manager_ready(uint8_t address_type,bool ready);
/* The BLE connection slot is shared by Air control and sensor polling. */
bool gateway_manager_busy(void);
bool gateway_manager_scan_blocked(void);
bool gateway_manager_poll_sensor(const ble_addr_t *address);
uint32_t gateway_manager_stack_free_min(void);
uint32_t gateway_manager_sensor_pause_max_ms(void);
uint32_t gateway_manager_sensor_attempts(void);
void gateway_manager_scan_resumed(void);
int gateway_scan_resume(void);
/* Status advertisement: the only discovery and telemetry source. Refreshes both
   the discovered list and, for enrolled devices, the registry row. */
void gateway_manager_observe(const struct ble_gap_disc_desc *adv);
/* True when the advertisement carries the telemetry payload rather than a
   BTHome key event. */
bool gateway_manager_is_status(const struct ble_gap_disc_desc *adv);
/* Snapshot counters from the scanner; exposed by /api/manager for comparing
   Air broadcasts with gateway reception over a test window. */
typedef struct {
    uint32_t scan_active_ms, paused_wifi_ms, paused_manager_ms, paused_ble_ms;
    uint32_t sensor_pause_max_ms, sensor_connect_attempts;
    uint32_t inferred_missing, sequence_resyncs, scan_start_errors;
    uint32_t received, duplicates, forwarded, dropped;
} gateway_scan_stats_t;
void gateway_scan_snapshot(gateway_scan_stats_t *out);
bool gateway_air_snapshot(unsigned index,gateway_air_t *out);
/* Returns a registry row plus whether a matching status broadcast was seen
   within the presence timeout. Stored telemetry alone is not proof of presence. */
bool gateway_air_telemetry_snapshot(unsigned index,gateway_air_t *out,bool *online);
/* Fresh, address-matched observation for the shared HA topic. */
bool gateway_air_shared_snapshot(unsigned index,gateway_air_t *out);
unsigned gateway_registry_revision(void);
/* Recent routing outcomes and failures. ts is wall time after SNTP sync,
   otherwise negative uptime seconds. No credentials or target token are logged. */
#define GATEWAY_LOG_MAX 64
typedef struct {long ts;char air_id[7];uint8_t key,gesture;int8_t rssi;char route[8],outcome[24];} gateway_log_t;
void gateway_log_event(const char *air_id,unsigned key,unsigned gesture,int rssi,const char *outcome);
void gateway_log_route_event(const char *air_id,unsigned key,unsigned gesture,int rssi,
                             const char *route,const char *outcome);
