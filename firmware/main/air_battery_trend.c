#include "air_battery_trend.h"

#include <string.h>

typedef struct {
    uint32_t version;
    uint8_t count;
    uint8_t reserved[3];
    air_batt_trend_point_t points[AIR_BATT_TREND_POINTS];
} trend_v1_t;

typedef struct {
    uint32_t version;
    uint8_t count;
    uint8_t reserved[3];
    uint32_t clock_minute, epoch_minute, uncertain_until_minute;
} trend_header_t;

_Static_assert(sizeof(air_batt_trend_point_t) == 8, "NVS point ABI changed");
_Static_assert(sizeof(trend_v1_t) == 776, "v1 NVS ABI changed");
_Static_assert(sizeof(air_batt_trend_storage_t) == 788, "v2 NVS ABI changed");
_Static_assert(sizeof(trend_header_t) == offsetof(air_batt_trend_storage_t, points),
               "v2 NVS header ABI changed");

static void append_point(air_batt_trend_clock_t *clock, air_batt_trend_point_t point)
{
    clock->points[clock->head] = point;
    clock->head = (uint8_t)((clock->head + 1) % AIR_BATT_TREND_POINTS);
    if (clock->count < AIR_BATT_TREND_POINTS) ++clock->count;
}

bool air_batt_trend_restore(air_batt_trend_clock_t *clock, const void *data, size_t size)
{
    memset(clock, 0, sizeof(*clock));
    uint32_t version;
    if (!data || size < sizeof(version)) return false;
    memcpy(&version, data, sizeof(version));
    const uint8_t *bytes = data;
    trend_header_t stored = {0};
    size_t points_offset;
    if (version == 1 && size == sizeof(trend_v1_t)) {
        points_offset = offsetof(trend_v1_t, points);
        memcpy(&stored, data, points_offset);
        if (stored.count > AIR_BATT_TREND_POINTS) return false;
        for (unsigned i = 0; i < stored.count; ++i) {
            air_batt_trend_point_t point;
            memcpy(&point, bytes + points_offset + i * sizeof(point), sizeof(point));
            if (point.minute > stored.clock_minute) stored.clock_minute = point.minute;
        }
        if (stored.count) stored.uncertain_until_minute = stored.clock_minute + AIR_BATT_TREND_SPAN_MIN;
    } else if (version == 2 && size == sizeof(air_batt_trend_storage_t)) {
        points_offset = sizeof(stored);
        memcpy(&stored, data, sizeof(stored));
    } else return false;
    if (stored.count > AIR_BATT_TREND_POINTS) return false;
    uint32_t previous_minute = 0;
    for (unsigned i = 0; i < stored.count; ++i) {
        air_batt_trend_point_t point;
        memcpy(&point, bytes + points_offset + i * sizeof(point), sizeof(point));
        if (point.minute > stored.clock_minute || point.state > 4 ||
            (point.percent > 100 && point.percent != 255) ||
            (i && point.minute < previous_minute)) return false;
        previous_minute = point.minute;
    }
    clock->base_minute = stored.clock_minute;
    clock->saved_epoch_minute = stored.epoch_minute;
    clock->uncertain_until_minute = stored.uncertain_until_minute;
    clock->restored = stored.count != 0;
    for (unsigned i = 0; i < stored.count; ++i) {
        air_batt_trend_point_t point;
        memcpy(&point, bytes + points_offset + i * sizeof(point), sizeof(point));
        append_point(clock, point);
    }
    return true;
}

bool air_batt_trend_sync(air_batt_trend_clock_t *clock, uint32_t uptime_minute,
                         uint32_t epoch_minute)
{
    if (!epoch_minute || clock->reconciled) return false;
    if (clock->restored) {
        if (!clock->saved_epoch_minute || epoch_minute < clock->saved_epoch_minute ||
            epoch_minute - clock->saved_epoch_minute < uptime_minute) {
            uint32_t until = clock->base_minute + AIR_BATT_TREND_SPAN_MIN;
            if (until > clock->uncertain_until_minute) clock->uncertain_until_minute = until;
        } else {
            uint32_t gap = epoch_minute - clock->saved_epoch_minute - uptime_minute;
            /* Only points measured during THIS boot move with its recovered
               time origin; old points stay at their persisted timestamps. */
            for (unsigned i = 0; i < clock->boot_points; ++i) {
                unsigned index = (clock->head + AIR_BATT_TREND_POINTS - 1 - i) % AIR_BATT_TREND_POINTS;
                clock->points[index].minute += gap;
            }
            clock->base_minute += gap;
        }
    }
    clock->reconciled = true;
    return true;
}

void air_batt_trend_append(air_batt_trend_clock_t *clock, uint32_t uptime_minute,
                           uint8_t percent, uint8_t state)
{
    append_point(clock, (air_batt_trend_point_t){clock->base_minute + uptime_minute, percent, state});
    if (clock->boot_points < AIR_BATT_TREND_POINTS) ++clock->boot_points;
}

void air_batt_trend_snapshot(const air_batt_trend_clock_t *clock, uint32_t uptime_minute,
                             uint32_t epoch_minute, air_batt_trend_storage_t *out)
{
    memset(out, 0, sizeof(*out));
    out->version = 2;
    out->count = clock->count;
    out->clock_minute = clock->base_minute + uptime_minute;
    out->epoch_minute = clock->reconciled ? epoch_minute : 0;
    out->uncertain_until_minute = clock->uncertain_until_minute;
    if (clock->restored && !clock->reconciled &&
        out->uncertain_until_minute < out->clock_minute + AIR_BATT_TREND_SPAN_MIN)
        out->uncertain_until_minute = out->clock_minute + AIR_BATT_TREND_SPAN_MIN;
    unsigned oldest = clock->count < AIR_BATT_TREND_POINTS ? 0 : clock->head;
    for (unsigned i = 0; i < clock->count; ++i)
        out->points[i] = clock->points[(oldest + i) % AIR_BATT_TREND_POINTS];
}

void air_batt_trend_read(const air_batt_trend_clock_t *clock, uint32_t uptime_minute,
                         air_batt_trend_t *out)
{
    out->now_minute = clock->base_minute + uptime_minute;
    out->count = clock->count;
    out->time_uncertain = (clock->restored && !clock->reconciled) ||
                          out->now_minute < clock->uncertain_until_minute;
    unsigned oldest = clock->count < AIR_BATT_TREND_POINTS ? 0 : clock->head;
    for (unsigned i = 0; i < clock->count; ++i)
        out->points[i] = clock->points[(oldest + i) % AIR_BATT_TREND_POINTS];
}
