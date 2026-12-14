#pragma once
#include <stdbool.h>
#include <stdint.h>

/* How long a queued event stays sendable. It has to outlast the worst wait in
   front of it: a wake-up reconnect (5-15 s) and an HA request already in
   flight (up to 15 s) both keep the next event sitting in the queue. At 5 s
   every key pressed during a cold wake expired before it was ever attempted. */
#define AIR_EVENT_TTL_MS 60000u
typedef enum { AIR_ROUTE_DIRECT, AIR_ROUTE_HA, AIR_ROUTE_MQTT, AIR_ROUTE_MIJIA } air_route_t;
/* Key gestures. A double tap is only recognised while the key has a double-tap
   action list configured; otherwise the two taps stay two short presses. */
typedef enum { AIR_KEY_SHORT = 0, AIR_KEY_LONG, AIR_KEY_DOUBLE } air_key_gesture_t;
/* Unsigned subtraction also handles the millisecond counter wrapping. */
static inline bool air_event_fresh(uint32_t created, uint32_t now)
{
    return (uint32_t)(now - created) < AIR_EVENT_TTL_MS;
}
