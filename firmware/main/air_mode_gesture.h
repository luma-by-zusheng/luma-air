#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool armed, active, fired, blocked;
    uint32_t started;
} air_mode_gesture_t;

/* Feed debounced keys. A held key at boot must be released before arming;
   overlapping another key cancels this press, not just its timer. */
static inline bool air_setup_gesture_update(air_mode_gesture_t *s, bool middle,
                                           bool outer, uint32_t now)
{
    if (!middle) {
        s->armed = true;
        s->active = s->fired = s->blocked = false;
        return false;
    }
    if (!s->armed || s->fired) return false;
    if (outer) { s->active = false; s->blocked = true; }
    if (s->blocked) return false;
    if (!s->active) { s->started = now; s->active = true; }
    if ((uint32_t)(now - s->started) < 3000u) return false;
    s->fired = true;
    return true;
}

/* Both outer keys must be released after boot and after each attempt. A
   staggered press is allowed, but releasing either key or pressing the middle
   key during the hold cancels the attempt until both outer keys are up. */
static inline bool air_mode_gesture_update(air_mode_gesture_t *s, bool left,
                                           bool right, bool middle, uint32_t now)
{
    if (!left && !right) {
        s->armed = true;
        s->active = s->fired = s->blocked = false;
        return false;
    }
    if (!s->armed || s->fired) return false;
    if (middle || (s->active && (!left || !right))) {
        s->active = false;
        s->blocked = true;
    }
    if (s->blocked || !left || !right) return false;
    if (!s->active) { s->started = now; s->active = true; }
    if ((uint32_t)(now - s->started) < 3000u) return false;
    s->fired = true;
    return true;
}
