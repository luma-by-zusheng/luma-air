#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Keep charger edge and low-voltage supervision at the original 500 ms
   cadence. Only relax the eight-read ADC sampling while the radio is off,
   the cell is healthy, and there has been no charger pin transition. */
#define AIR_BATT_STANDBY_SAMPLE_MS 2000u
#define AIR_BATT_FAST_SAMPLE_MS 500u
#define AIR_BATT_FAST_VOLTAGE_MV 3750

static inline bool air_batt_sample_due(uint32_t elapsed_ms, bool radio_off,
                                        bool discharging, bool level_normal,
                                        int previous_mv, bool charger_edge)
{
    if (charger_edge || !radio_off || !discharging || !level_normal ||
        previous_mv < AIR_BATT_FAST_VOLTAGE_MV)
        return elapsed_ms >= AIR_BATT_FAST_SAMPLE_MS || charger_edge;
    return elapsed_ms >= AIR_BATT_STANDBY_SAMPLE_MS;
}

/* Preserve the original 1/8-per-500ms ADC filter time constant when sampling
   every 2 seconds. Integer Q15 arithmetic avoids floating point on C3. */
static inline int air_batt_ema(int previous_mv, int sample_mv, uint32_t elapsed_ms)
{
    if (previous_mv < 0) return sample_mv;
    uint32_t steps = (elapsed_ms + 250u) / 500u;
    if (steps < 1) steps = 1;
    if (steps > 10) steps = 10;
    uint32_t remaining = 32768u;
    for (uint32_t i = 0; i < steps; ++i) remaining = remaining * 7u / 8u;
    return previous_mv + (int)(((int64_t)(sample_mv - previous_mv) * (32768u - remaining)) / 32768);
}
