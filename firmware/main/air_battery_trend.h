#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AIR_BATT_TREND_POINTS 96
#define AIR_BATT_TREND_INTERVAL_MIN 15
#define AIR_BATT_TREND_SPAN_MIN 1440u

typedef struct {
    uint32_t minute;
    uint8_t percent;
    uint8_t state;
} air_batt_trend_point_t;

/* v1 had only uptime-stamped points. v2 keeps a persistent observation clock
   and a wall-clock checkpoint, so a reboot never discards the old curve. */
typedef struct {
    uint32_t version;
    uint8_t count;
    uint8_t reserved[3];
    uint32_t clock_minute;
    uint32_t epoch_minute;
    uint32_t uncertain_until_minute;
    air_batt_trend_point_t points[AIR_BATT_TREND_POINTS];
} air_batt_trend_storage_t;

typedef struct {
    air_batt_trend_point_t points[AIR_BATT_TREND_POINTS];
    uint32_t base_minute, saved_epoch_minute, uncertain_until_minute;
    uint8_t count, head, boot_points;
    bool restored, reconciled;
} air_batt_trend_clock_t;

typedef struct {
    air_batt_trend_point_t points[AIR_BATT_TREND_POINTS];
    uint32_t now_minute;
    uint8_t count; /* oldest first */
    bool time_uncertain;
} air_batt_trend_t;

bool air_batt_trend_restore(air_batt_trend_clock_t *clock, const void *data, size_t size);
bool air_batt_trend_sync(air_batt_trend_clock_t *clock, uint32_t uptime_minute,
                         uint32_t epoch_minute);
void air_batt_trend_append(air_batt_trend_clock_t *clock, uint32_t uptime_minute,
                           uint8_t percent, uint8_t state);
void air_batt_trend_snapshot(const air_batt_trend_clock_t *clock, uint32_t uptime_minute,
                             uint32_t epoch_minute, air_batt_trend_storage_t *out);
void air_batt_trend_read(const air_batt_trend_clock_t *clock, uint32_t uptime_minute,
                         air_batt_trend_t *out);
