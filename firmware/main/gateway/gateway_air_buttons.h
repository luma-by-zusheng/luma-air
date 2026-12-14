#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Board-local gestures use the same wire values and timings as Air BLE keys. */
typedef struct { uint8_t key, gesture; } gateway_air_button_event_t;
typedef struct {
    bool candidate[3], down[3], suppress[3], pending[3], second[3], chord;
    uint8_t samples[3];
    uint32_t pressed_ms[3], released_ms[3];
} gateway_air_buttons_t;

static inline void gateway_air_buttons_init(gateway_air_buttons_t *s, const bool raw[3])
{
    memset(s, 0, sizeof(*s));
    for (unsigned i = 0; i < 3; ++i) {
        s->candidate[i] = s->down[i] = s->suppress[i] = raw[i];
        s->samples[i] = 3;
    }
}

static inline void gateway_air_buttons_emit(gateway_air_button_event_t out[6],
                                             unsigned *count, unsigned key, unsigned gesture)
{
    if (*count < 6) out[(*count)++] = (gateway_air_button_event_t){(uint8_t)(key + 1), (uint8_t)gesture};
}

/* Called every 10 ms; three equal samples debounce a transition. A key held at
 * boot or involved in a multi-key chord cannot launch a home action. */
static inline unsigned gateway_air_buttons_update(gateway_air_buttons_t *s, const bool raw[3],
                                                   const bool double_enabled[3], uint32_t now,
                                                   gateway_air_button_event_t out[6])
{
    unsigned count = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (s->pending[i] && !s->down[i] && (uint32_t)(now - s->released_ms[i]) >= 400u) {
            s->pending[i] = false;
            gateway_air_buttons_emit(out, &count, i, 1);
        }
    }
    bool previous[3]; unsigned down_count = 0;
    for (unsigned i = 0; i < 3; ++i) {
        previous[i] = s->down[i];
        if (raw[i] != s->candidate[i]) { s->candidate[i] = raw[i]; s->samples[i] = 1; }
        else if (s->samples[i] < 3) ++s->samples[i];
        if (s->samples[i] >= 3) s->down[i] = s->candidate[i];
        if (s->down[i]) ++down_count;
    }
    if (down_count >= 2) s->chord = true;
    if (s->chord) {
        for (unsigned i = 0; i < 3; ++i) {
            if (s->down[i] || previous[i]) s->suppress[i] = true;
            s->pending[i] = s->second[i] = false;
        }
        if (!down_count) s->chord = false;
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (previous[i] == s->down[i]) continue;
        if (s->down[i]) {
            s->pressed_ms[i] = now;
            if (s->suppress[i]) continue;
            s->second[i] = s->pending[i];
            s->pending[i] = false;
        } else if (s->suppress[i]) {
            s->suppress[i] = s->pending[i] = s->second[i] = false;
        } else if ((uint32_t)(now - s->pressed_ms[i]) >= 700u) {
            s->pending[i] = s->second[i] = false;
            gateway_air_buttons_emit(out, &count, i, 4);
        } else if (s->second[i]) {
            s->second[i] = false;
            gateway_air_buttons_emit(out, &count, i, 2);
        } else if (double_enabled[i]) {
            s->pending[i] = true;
            s->released_ms[i] = now;
        } else {
            gateway_air_buttons_emit(out, &count, i, 1);
        }
    }
    return count;
}
