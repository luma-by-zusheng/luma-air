#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Product edition only. Debounced inputs are polled at ~10 ms.
 * A press carried over a reboot is never a valid reset gesture.
 * The first event opens BLE pairing after two seconds, without releasing;
 * six seconds warns, eight seconds arms reset; only release commits it.
 */
typedef enum {
    AIR_PRODUCT_CHORD_NONE = 0,
    AIR_PRODUCT_CHORD_PAIR,
    AIR_PRODUCT_CHORD_WARN,
    AIR_PRODUCT_CHORD_RESET_ARMED,
    AIR_PRODUCT_CHORD_FACTORY_RESET,
} air_product_chord_event_t;

typedef struct {
    uint32_t started_ms;
    uint8_t stage; /* 0=idle, 1=pair, 2=warning, 3=reset armed */
    bool armed, active, blocked;
} air_product_chord_t;

static inline air_product_chord_event_t
air_product_chord_update(air_product_chord_t *s, bool left, bool right,
                         bool middle, uint32_t now_ms)
{
    if (!left && !right) {
        /* Both outer keys must be released before the first attempt and
         * before any subsequent one. The scanner may observe both keys
         * going up in the SAME debounce tick; this must still confirm an
         * eight-second hold rather than silently losing the reset event. */
        bool reset = s->armed && s->active && s->stage == 3;
        s->armed = true;
        s->active = s->blocked = false;
        s->stage = 0;
        return reset ? AIR_PRODUCT_CHORD_FACTORY_RESET : AIR_PRODUCT_CHORD_NONE;
    }
    if (!s->armed || s->blocked) return AIR_PRODUCT_CHORD_NONE;
    if (middle) {
        s->blocked = true;
        s->active = false;
        return AIR_PRODUCT_CHORD_NONE;
    }
    if (!left || !right) {
        if (!s->active) return AIR_PRODUCT_CHORD_NONE;
        bool reset = s->stage == 3;
        s->active = false;
        s->blocked = true; /* wait for both keys to return up */
        return reset ? AIR_PRODUCT_CHORD_FACTORY_RESET : AIR_PRODUCT_CHORD_NONE;
    }
    if (!s->active) {
        s->started_ms = now_ms;
        s->active = true;
        s->stage = 0;
    }
    uint32_t elapsed = (uint32_t)(now_ms - s->started_ms);
    if (elapsed >= 8000u && s->stage == 2) {
        s->stage = 3;
        return AIR_PRODUCT_CHORD_RESET_ARMED;
    }
    if (elapsed >= 6000u && s->stage == 1) {
        s->stage = 2;
        return AIR_PRODUCT_CHORD_WARN;
    }
    if (elapsed >= 2000u && s->stage == 0) {
        s->stage = 1;
        return AIR_PRODUCT_CHORD_PAIR;
    }
    return AIR_PRODUCT_CHORD_NONE;
}
