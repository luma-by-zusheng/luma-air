#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Dedicated 128 KiB "airevt" raw Flash ring buffer for black-box event logs.
 * 32 x 4 KiB sectors, 64-byte sector header + 63 x 64-byte records per sector
 * (~1,953 guaranteed retained events, 0 bytes resident heap table). */
#define AIR_EVT_DETAIL_CAP 32u

typedef enum {
    AIR_EVT_CAT_BOOT   = 1,
    AIR_EVT_CAT_SLEEP  = 2,
    AIR_EVT_CAT_KEY    = 3,
    AIR_EVT_CAT_ACTION = 4,
    AIR_EVT_CAT_NET    = 5,
    AIR_EVT_CAT_SYS    = 6,
    AIR_EVT_CAT_GW     = 7,
} air_evt_cat_t;

typedef enum {
    AIR_EVT_LVL_INFO = 0,
    AIR_EVT_LVL_WARN = 1,
    AIR_EVT_LVL_ERR  = 2,
} air_evt_lvl_t;

/* Sub-event codes scoped by category. */
typedef enum {
    /* BOOT */
    AIR_EVT_BOOT_START     = 1,
    AIR_EVT_BOOT_COREDUMP  = 2,
    /* SLEEP */
    AIR_EVT_SLEEP_WIFI_OFF = 1,
    AIR_EVT_SLEEP_DEEP     = 2,
    AIR_EVT_SLEEP_RESERVE  = 3,
    /* KEY */
    AIR_EVT_KEY_QUEUED     = 1,
    AIR_EVT_KEY_DROPPED    = 2,
    AIR_EVT_KEY_BATT_QUERY = 3,
    AIR_EVT_KEY_CHORD      = 4,
    /* ACTION */
    AIR_EVT_ACT_DONE       = 1,
    AIR_EVT_ACT_WAKE_DROP  = 2,
    AIR_EVT_ACT_TOKEN_REF  = 3,
    /* NET */
    AIR_EVT_NET_GOT_IP     = 1,
    AIR_EVT_NET_DISCONN    = 2,
    AIR_EVT_NET_PROBE_FAIL = 3,
    AIR_EVT_NET_TIME_SYNC  = 4,
    AIR_EVT_NET_MQTT_STATE = 5,
    /* SYS */
    AIR_EVT_SYS_LOW_HEAP   = 1,
    AIR_EVT_SYS_NVS_ERR    = 2,
    AIR_EVT_SYS_OTA        = 3,
    /* GW */
    AIR_EVT_GW_STATE       = 1,
    AIR_EVT_GW_ERR         = 2,
} air_evt_code_t;

/* Explicit key drop reasons stored in arg1 when cat=KEY, evt=KEY_DROPPED. */
typedef enum {
    AIR_KEY_DROP_PENDING      = 1,
    AIR_KEY_DROP_LED_BUSY     = 2,
    AIR_KEY_DROP_LOCKED       = 3,
    AIR_KEY_DROP_UNCONFIGURED = 4,
    AIR_KEY_DROP_QUEUE_FULL   = 5,
    AIR_KEY_DROP_LOW_BATT     = 6,
    AIR_KEY_DROP_EMPTY_PROG   = 7,
    AIR_KEY_DROP_OTHER_KEY    = 8,
} air_key_drop_reason_t;

/* Strict action/network result classification stored in aux1 for ACTION events. */
typedef enum {
    AIR_ACT_RES_OK             = 0,
    AIR_ACT_RES_RESULT_FALSE   = 1,
    AIR_ACT_RES_BAD_JSON       = 2,
    AIR_ACT_RES_HTTP_ERR       = 3,
    AIR_ACT_RES_AUTH_401       = 4,
    AIR_ACT_RES_REFRESH_FAIL   = 5,
    AIR_ACT_RES_OOM            = 6,
    AIR_ACT_RES_EXPIRED        = 7,
    AIR_ACT_RES_WIFI_OFFLINE   = 8,
    AIR_ACT_RES_WAKE_WIFI_TMO  = 9,
    AIR_ACT_RES_WAKE_CLK_TMO   = 10,
    AIR_ACT_RES_WAKE_MQTT_TMO  = 11,
    AIR_ACT_RES_EMPTY_PROG     = 12,
    AIR_ACT_RES_NET_BUSY       = 13,
    AIR_ACT_RES_DELIVERY_FAIL  = 14,
} air_act_result_t;

/* Event flags bitmask. */
#define AIR_EVT_FLAG_TIME_UNCERTAIN 0x01u
#define AIR_EVT_FLAG_USB            0x02u
#define AIR_EVT_FLAG_DEEP_WAKE      0x04u
#define AIR_EVT_FLAG_TOKEN_REFRESH  0x08u
#define AIR_EVT_FLAG_DEDUP_SUMMARY  0x10u

typedef struct {
    uint32_t ts_sec;      /* Unix seconds if wall clock valid, else uptime/clock minute (FLAG_TIME_UNCERTAIN set) */
    uint32_t uptime_ms;
    uint16_t trace_id;
    uint8_t  cat;
    uint8_t  evt;
    uint8_t  level;
    uint8_t  flags;
    int16_t  arg0;
    int16_t  arg1;
    int32_t  err_code;
    uint16_t dur_ms;
    uint16_t aux0;
    uint16_t aux1;
    char     detail[AIR_EVT_DETAIL_CAP];
} air_evt_rec_t;

void air_evtlog_init(void);
bool air_evtlog_ready(void);
unsigned air_evtlog_capacity(void);
unsigned air_evtlog_count(void);
bool air_evtlog_get(unsigned oldest_index, air_evt_rec_t *out);
esp_err_t air_evtlog_erase_all(void);

uint16_t air_evtlog_next_trace(void);
void air_evtlog_bind_feedback(uint32_t feedback, uint16_t trace_id);
uint16_t air_evtlog_trace_for_feedback(uint32_t feedback);
bool air_evtlog_has_coredump(void);

/* Append one structured event. Automatically populates ts_sec, uptime_ms,
 * USB/TIME_UNCERTAIN flags, and sanitizes detail[] into safe ASCII. */
esp_err_t air_evtlog_record(uint8_t cat, uint8_t evt, uint8_t level,
                            uint16_t trace_id, uint8_t extra_flags,
                            int16_t arg0, int16_t arg1, int32_t err_code,
                            uint16_t dur_ms, uint16_t aux0, uint16_t aux1,
                            const char *detail);

/* Rate-limited variant for noisy recurring faults (Wi-Fi drops, ping timeouts).
 * Suppresses identical (cat, evt, arg0, err_code) bursts within window_ms and
 * records the folded count in aux1 when the window elapses or fault changes. */
esp_err_t air_evtlog_record_dedup(uint32_t window_ms,
                                  uint8_t cat, uint8_t evt, uint8_t level,
                                  uint16_t trace_id, uint8_t extra_flags,
                                  int16_t arg0, int16_t arg1, int32_t err_code,
                                  uint16_t dur_ms, uint16_t aux0,
                                  const char *detail);

const char *air_evtlog_csv_header(void);
const char *air_evtlog_cat_name(uint8_t cat);
const char *air_evtlog_evt_name(uint8_t cat, uint8_t evt);
const char *air_evtlog_level_name(uint8_t level);
int air_evtlog_format_csv(const air_evt_rec_t *rec, char *out, size_t size);
int air_evtlog_format_json(const air_evt_rec_t *rec, char *out, size_t size);
