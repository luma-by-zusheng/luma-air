#pragma once

#include <stdint.h>
#include <stddef.h>

/* Provisional 1S LiPo voltage-to-SOC model, NOT a cell-specific capacity test.
 * 70%-40% uses a uniform interpolation between the existing 3950 mV/70% and
 * 3800 mV/40% reference points. The former model packed 60%-50% into just
 * 30 mV, amplifying ADC/load variation into an artificial-looking knee near
 * 60%. Keep the low-voltage tail and independent safety voltage thresholds.
 * Replace this lookup only after comparing discharge CSV with measured mV.
 */
static inline int air_batt_ocv_percent(int mv)
{
    static const struct { int mv; int percent; } points[] = {
        {4200, 100}, {4150, 95}, {4110, 90}, {4080, 85}, {4020, 80},
        {3980, 75},  {3950, 70}, {3925, 65}, {3900, 60}, {3875, 55},
        {3850, 50},  {3825, 45}, {3800, 40}, {3790, 35}, {3770, 30},
        {3750, 25},  {3730, 20}, {3710, 15}, {3690, 10}, {3610, 5},
        {3270, 0},
    };
    const size_t count = sizeof(points) / sizeof(points[0]);
    if (mv >= points[0].mv) return 100;
    if (mv <= points[count - 1].mv) return 0;
    for (size_t i = 1; i < count; ++i) {
        if (mv < points[i].mv) continue;
        int high_mv = points[i - 1].mv, low_mv = points[i].mv;
        int high_pct = points[i - 1].percent, low_pct = points[i].percent;
        return low_pct + (int)((int64_t)(mv - low_mv) * (high_pct - low_pct) / (high_mv - low_mv));
    }
    return 0;
}

/* Upper-end single-point calibration anchored to this board's observed full
 * charge voltage (1M/1M divider + ESP32-C3 ADC can vary +/-85 mV per board).
 * Remaps only voltages above 3850 mV (50% SOC) smoothly toward 4200 mV so
 * unplugging from a verified full charge no longer jumps 100% -> 86%, while
 * leaving <= 3850 mV and all low-voltage safety thresholds completely raw. */
static inline int air_batt_ocv_percent_calibrated(int mv, int full_mv)
{
    const int pivot_mv = 3850;
    if (mv > pivot_mv && full_mv >= 4050 && full_mv <= 4260) {
        int rest_full = full_mv - 15;
        if (rest_full < 4035) rest_full = 4035;
        if (rest_full > 4240) rest_full = 4240;
        if (rest_full != 4200) {
            int mapped = pivot_mv +
                (int)((int64_t)(mv - pivot_mv) * (4200 - pivot_mv) / (rest_full - pivot_mv));
            if (mapped > 4200) mapped = 4200;
            if (mapped < pivot_mv) mapped = pivot_mv;
            mv = mapped;
        }
    }
    return air_batt_ocv_percent(mv);
}
