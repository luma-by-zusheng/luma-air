#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Voltage-only SOC is an estimate, never a measured coulomb count.
   Rate-limit the displayed SOC independently of voltage-based safety alerts. */
typedef struct {
    int percent;
    int8_t direction;
    uint32_t accumulated_ms;
} air_batt_soc_filter_t;

/* Reuse a stored DISCHARGING or FULL estimate only if its voltage still agrees
   with this boot's observation. Charging and pack replacement must not inherit it. */
static inline bool air_batt_soc_can_restore(int saved_soc, int saved_mv,
                                            int saved_state, int fresh_soc,
                                            int measured_mv, int state)
{
    int delta = saved_mv - measured_mv;
    int diff = saved_soc - fresh_soc;
    bool state_ok = (saved_state == 1 || saved_state == 3) && state == 1;
    return state_ok && saved_soc >= 0 && saved_soc <= 100 && saved_mv >= 3200 &&
           saved_mv <= 4350 &&
           delta >= -120 && delta <= 120 && diff >= -18 && diff <= 18;
}

/* state: 1=discharging, 2=charging, 3=full.
   During CV charging terminal voltage is NOT OCV: a conservative time-based
   upper bound is more trustworthy than jumping straight to the OCV estimate.
   A genuine charge termination is the only trigger for 100%. */
static inline int air_batt_soc_step(air_batt_soc_filter_t *filter,
                                    int fresh, int mv, int state, uint32_t elapsed_ms)
{
    if (fresh < 0 || fresh > 100) return filter->percent;
    if (filter->percent < 0) {
        filter->percent = state == 3 ? 100 : state == 2 && fresh > 95 ? 95 : fresh;
        filter->accumulated_ms = 0;
        filter->direction = 0;
        return filter->percent;
    }
    if (state == 3) {
        filter->percent = 100;
        filter->direction = 0;
        filter->accumulated_ms = 0;
        return 100;
    }
    if (state == 2) {
        /* Re-entering the TP4056 charging phase after a FULL verdict must
           never make a verified 100% fall to 99% while the cable stays in. */
        if (filter->percent >= 100) return 100;
        fresh = filter->percent < 99 ? filter->percent + 1 : 99;
    } else if (state != 1) {
        return filter->percent;
    }
    /* Independently trigger low-voltage alerts at less stringent thresholds:
       this emergency display clamp just avoids claiming 80% at 3.4 V. */
    if (state == 1 && mv <= 3450 && filter->percent > 3) {
        filter->percent = 3;
        filter->direction = 0;
        filter->accumulated_ms = 0;
        return 3;
    }
    int8_t direction = fresh < filter->percent ? -1 : fresh > filter->percent ? 1 : 0;
    if (direction != filter->direction) {
        filter->direction = direction;
        filter->accumulated_ms = 0;
    }
    if (!direction) return filter->percent;
    const uint32_t interval = state == 2 ? 180000u : 90000u;
    filter->accumulated_ms += elapsed_ms > 5000u ? 5000u : elapsed_ms;
    if (filter->accumulated_ms >= interval) {
        filter->percent += direction;
        filter->accumulated_ms -= interval;
    }
    return filter->percent;
}
