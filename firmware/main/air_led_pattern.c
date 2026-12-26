#include "air_led_pattern.h"
#include <stddef.h>
#include "air_led_patterns_generated.h"

const air_led_pattern_t *air_led_pattern(int mode)
{
    return mode >= 0 && mode < AIR_LED_MODE_COUNT ? &s_patterns[mode] : NULL;
}
/* Dual-color double-blink for temporary BLE quick discovery / pairing:
   two crisp amber-warm flashes followed by ~1.66 s dark rest (2.2 s period),
   keeping LED PM lock off for ~75% of the window. */
const air_led_pattern_t *air_led_discovery_pattern(void)
{
    static const air_led_pattern_t s_discovery = {
        .count = 9,
        .loop = true,
        .decorative = false,
        .frames = {
            {0, 0, 0},
            {40, 300, 460},
            {140, 300, 460},
            {200, 0, 0},
            {340, 0, 0},
            {380, 300, 460},
            {480, 300, 460},
            {540, 0, 0},
            {2200, 0, 0},
        },
    };
    return &s_discovery;
}
uint32_t air_led_pattern_duration(const air_led_pattern_t *pattern)
{
    return pattern && pattern->count ? pattern->frames[pattern->count - 1].ms : 0;
}
uint32_t air_led_duration(int mode)
{
    return air_led_pattern_duration(air_led_pattern(mode));
}
int air_led_battery_gauge_mode(int percent, int selected_mode)
{
    if (percent < 0 || percent > 100) return -1;
    /* 255 = INHERIT, 254 = FOLLOW. Preserve custom effects and deliberate
       overrides; only an unspecified tier gets the built-in gauge. */
    if (selected_mode == 255 || selected_mode == 254)
        return percent < 25 ? AIR_LED_RED_BLINK : percent < 50 ? AIR_LED_RED_DOUBLE :
               percent < 75 ? AIR_LED_RED_TRIPLE : AIR_LED_RED_QUAD;
    /* Custom library effects live above AIR_LED_MODE_COUNT and are validated
       by air_led_mode_valid() in the caller; do not discard them here. */
    return selected_mode >= 0 && selected_mode < 254 ? selected_mode : -1;
}

int air_led_battery_notice(air_batt_level_t level, air_led_pattern_t *pattern)
{
    bool critical = level == AIR_BATT_LEVEL_CRITICAL;
    int mode = critical ? AIR_LED_RED_TRIPLE : AIR_LED_RED_DOUBLE;
    *pattern = *air_led_pattern(mode);
    pattern->loop = !critical;
    pattern->frames[pattern->count - 1].ms = critical ? AIR_BATT_CRITICAL_NOTICE_MS :
                                                       AIR_BATT_LOW_NOTICE_PERIOD_MS;
    return mode;
}

void air_led_sample_pattern(const air_led_pattern_t *p, uint32_t elapsed, uint16_t out[2])
{
    out[0] = out[1] = 0;
    if (!p || !p->count) return;
    uint32_t duration = air_led_pattern_duration(p);
    if (p->loop && duration) elapsed %= duration;
    air_led_frame_t a = p->frames[0], b = a;
    for (unsigned i = 1; i < p->count; ++i) {
        b = p->frames[i];
        if (elapsed <= b.ms) break;
        a = b;
    }
    uint32_t x = b.ms > a.ms && elapsed < b.ms ? (elapsed - a.ms) * 1000u / (b.ms - a.ms) : 1000u;
    uint32_t ease = (uint32_t)((uint64_t)x * x * (3000u - 2u * x) / 1000000u);
    out[0] = (uint16_t)((a.red * (1000u - ease) + b.red * ease) / 1000u);
    out[1] = (uint16_t)((a.green * (1000u - ease) + b.green * ease) / 1000u);
}
void air_led_sample(int mode, uint32_t elapsed, uint16_t out[2])
{
    air_led_sample_pattern(air_led_pattern(mode), elapsed, out);
}

uint32_t air_led_pattern_wait(const air_led_pattern_t *p, uint32_t elapsed, uint32_t frame_ms)
{
    if (!p || !p->count) return UINT32_MAX;
    uint32_t duration = air_led_pattern_duration(p);
    if (p->loop && duration) elapsed %= duration;
    bool constant = true;
    for (unsigned i = 1; i < p->count; ++i)
        if (p->frames[i].red != p->frames[0].red ||
            p->frames[i].green != p->frames[0].green) constant = false;
    if (constant) return UINT32_MAX;
    for (unsigned i = 1; i < p->count; ++i) {
        const air_led_frame_t *a = &p->frames[i - 1], *b = &p->frames[i];
        if (elapsed >= b->ms) continue;
        if (a->red == b->red && a->green == b->green) return b->ms - elapsed;
        uint32_t remaining = b->ms - elapsed;
        return remaining < frame_ms ? remaining : frame_ms;
    }
    return UINT32_MAX;
}

uint32_t air_led_wait_remaining(uint32_t sampled_at, uint32_t wait_ms, uint32_t now)
{
    if (wait_ms == UINT32_MAX) return UINT32_MAX;
    uint32_t spent = now - sampled_at;
    return spent < wait_ms ? wait_ms - spent : 1u;
}
