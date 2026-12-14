#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "luma_ble_config.h"
/* A 10 s standby BLE advertising interval needs multiple missed packets of
   tolerance before HA marks a device offline. The local management UI shares
   this age limit with MQTT availability reporting. */
#define GATEWAY_AIR_PRESENCE_TIMEOUT_US 60000000LL
/* Publish immediately for meaningful state changes. RSSI alone is diagnostic
   noise and is refreshed only on the 30-minute retained HA heartbeat. */
#define GATEWAY_AIR_HA_HEARTBEAT_MS 1800000ULL
/* Shared HA entities are fed only by fresh observations. No gateway may
   publish an offline state to the shared topic: another gateway may hear
   the same Air. HA expires live (non-retained) reports after 90 seconds. */
#define GATEWAY_AIR_SHARED_FRESH_US 25000000LL
#define GATEWAY_AIR_SHARED_HEARTBEAT_MS 20000ULL
#define GATEWAY_AIR_SHARED_EXPIRE_S 90
static inline bool gateway_air_shared_fresh(int64_t seen, int64_t now) {
    return seen > 0 && now >= seen && now - seen <= GATEWAY_AIR_SHARED_FRESH_US;
}
/* An enrolled Air. The stable BLE address pairs with the stable device id; the
   telemetry fields are refreshed from every status advertisement and are only
   meaningful for a device seen recently. Zero means "not seen since boot"
   except battery, where 0xFF is the explicit unknown the Air sends. */
typedef struct {
    uint8_t address[6];
    char air_id[7];
    char name[65];
    uint8_t battery; /* percent 0..100, 0xFF unknown, 0 = never seen */
    uint8_t mode;    /* LUMA_MODE_* + 1, 0 = never seen */
    uint8_t wifi;    /* LUMA_WIFI_* + 1, 0 = never seen */
    uint8_t ip[4];
    int8_t rssi;
} gateway_air_t;
static inline bool gateway_air_telemetry_changed(const gateway_air_t *current,
                                                 const gateway_air_t *previous,
                                                 bool online, bool was_online) {
    return strcmp(current->air_id, previous->air_id) ||
           memcmp(current->address, previous->address, sizeof(current->address)) ||
           online != was_online ||
           (online && (current->battery != previous->battery ||
                       current->mode != previous->mode ||
                       current->wifi != previous->wifi));
}

/* Layout of the previous firmware's registry, kept only so an update does not
   discard the enrolled devices. */
typedef struct {uint8_t address[6];char air_id[7];uint32_t reserved;char name[65];} gateway_air_v1_t;

/* Slots stay stable. An ID cannot move to another MAC and a MAC cannot acquire
   another ID without explicit removal. */
static inline int gateway_registry_slot(const gateway_air_t rows[LUMA_AIR_MAX],const gateway_air_t *target) {
    int empty=-1;
    for(unsigned i=0;i<LUMA_AIR_MAX;++i){
        if(!rows[i].air_id[0]){if(empty<0)empty=i;continue;}
        int address=!memcmp(rows[i].address,target->address,6),id=!strcmp(rows[i].air_id,target->air_id);
        if(address!=id)return -2;
        if(id)return i;
    }
    return empty;
}
