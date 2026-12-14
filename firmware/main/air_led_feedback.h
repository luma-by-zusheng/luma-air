#pragma once
#include "air_led_pattern.h"

typedef struct {
    uint32_t generation, overlay_started, overlay_until, pending_started, hold_started;
    int overlay;
    bool pending, hold, setup, overlay_active;
} air_led_feedback_t;

static inline uint32_t air_led_feedback_begin(air_led_feedback_t *s, uint32_t now)
{
    if (++s->generation == 0) ++s->generation;
    s->pending = false;
    s->overlay_active = true;
    s->overlay = AIR_LED_TAP;
    s->overlay_started = now;
    s->overlay_until = now + 260;
    return s->generation;
}
static inline void air_led_feedback_wait(air_led_feedback_t *s, uint32_t id, uint32_t now)
{
    if (!id || id != s->generation) return;
    s->pending = true;
    s->pending_started = now;
}
static inline bool air_led_feedback_finish(air_led_feedback_t *s, uint32_t id, int mode, uint32_t now)
{
    if (!id || id != s->generation || s->hold) return false;
    s->pending = false;
    s->overlay_active = true;
    s->overlay = mode;
    s->overlay_started = now;
    s->overlay_until = now + air_led_duration(mode);
    return true;
}
static inline int air_led_feedback_mode(air_led_feedback_t *s, uint32_t now, uint32_t *elapsed)
{
    if (s->hold) { *elapsed = now - s->hold_started; return AIR_LED_HOLD; }
    if (s->overlay_active && (int32_t)(s->overlay_until - now) > 0) {
        *elapsed = now - s->overlay_started;
        return s->overlay;
    }
    s->overlay_active = false;
    if (s->pending) {
        uint32_t age = now - s->pending_started;
        if (age >= 120000u) {
            s->pending = false;
            s->overlay_active = true;
            s->overlay = AIR_LED_UNCERTAIN;
            s->overlay_started = now;
            s->overlay_until = now + air_led_duration(AIR_LED_UNCERTAIN);
            *elapsed = 0;
            return AIR_LED_UNCERTAIN;
        }
        if (age >= 350u) { *elapsed = age - 350u; return AIR_LED_PENDING; }
        *elapsed = 0;
        return AIR_LED_OFF;
    }
    *elapsed = now;
    return s->setup ? AIR_LED_SETUP : -1;
}
