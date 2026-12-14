#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct { uint32_t started; bool expired; } air_idle_t;
static inline void air_idle_reset(air_idle_t *idle, uint32_t now)
{
    idle->started = now;
    idle->expired = false;
}
/* Latch expiry until the next interaction, including across counter wraps. */
static inline uint32_t air_idle_remaining(air_idle_t *idle, uint32_t now, uint32_t duration)
{
    if (!duration) return UINT32_MAX;
    uint32_t elapsed = now - idle->started;
    if (idle->expired || elapsed >= duration) { idle->expired = true; return 0; }
    return duration - elapsed;
}
