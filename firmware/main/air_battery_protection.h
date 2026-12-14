#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    AIR_BATT_LEVEL_NORMAL = 0,
    AIR_BATT_LEVEL_LOW,
    AIR_BATT_LEVEL_CRITICAL,
} air_batt_level_t;

#define AIR_BATT_PRESENT_MV 1000
#define AIR_BATT_CRITICAL_MV 3610
#define AIR_BATT_LOW_NOTICE_PERIOD_MS 15000u
#define AIR_BATT_CRITICAL_NOTICE_MS 1000u

typedef struct {
    air_batt_level_t level;
    air_batt_level_t candidate;
    uint8_t consecutive;
} air_batt_protection_t;

static inline bool air_batt_boot_protect(bool reserve, bool external_power, int mv)
{
    /* A sleeping pack can rebound. Only external power releases the latch. */
    return !external_power && (reserve || (mv >= AIR_BATT_PRESENT_MV && mv <= AIR_BATT_CRITICAL_MV));
}

static inline air_batt_level_t air_batt_protection_step(air_batt_protection_t *protection,
        bool external_power, int percent, int mv, int filtered_mv)
{
    if (external_power) {
        *protection = (air_batt_protection_t){0};
        return AIR_BATT_LEVEL_NORMAL;
    }

    air_batt_level_t next = protection->level;
    if (mv >= AIR_BATT_PRESENT_MV && next != AIR_BATT_LEVEL_CRITICAL) {
        if ((percent >= 0 && percent <= 5) || mv <= AIR_BATT_CRITICAL_MV) {
            next = AIR_BATT_LEVEL_CRITICAL;
        } else if (next == AIR_BATT_LEVEL_NORMAL &&
                   ((percent >= 0 && percent <= 15) || filtered_mv <= 3710)) {
            next = AIR_BATT_LEVEL_LOW;
        } else if (next == AIR_BATT_LEVEL_LOW && percent >= 22 && filtered_mv > 3730) {
            next = AIR_BATT_LEVEL_NORMAL;
        }
    }
    if (next != protection->candidate) {
        protection->candidate = next;
        protection->consecutive = 0;
    }
    /* A filtered voltage can lag a falling cell. Require three fresh low
       readings at the critical threshold and six for the ordinary warning. */
    uint8_t required = next == AIR_BATT_LEVEL_CRITICAL ? 3 : next == AIR_BATT_LEVEL_LOW ? 6 : 1;
    if (next != protection->level && ++protection->consecutive >= required) {
        protection->level = next;
        protection->consecutive = 0;
    }
    return protection->level;
}
