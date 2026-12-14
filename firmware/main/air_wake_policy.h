#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { AIR_WAKE_WAIT, AIR_WAKE_SEND, AIR_WAKE_DROP } air_wake_action_t;
typedef struct {
    bool same_route, station, needs_mqtt, mqtt, needs_time, clock;
} air_wake_state_t;

/* The recovery barrier follows the selected action route, not the presence
   of optional MQTT telemetry credentials. DIRECT/HA actions can proceed
   while the background MQTT client is offline or rebuilding. */
static inline bool air_wake_link_recovered(bool station, bool needs_mqtt, bool mqtt)
{
    return station && (!needs_mqtt || mqtt);
}

/* How long a key pressed during wake-up keeps waiting for the network.
   A cold resume walks the whole chain - radio restart, DHCP, association,
   TLS, broker login - which on a weak signal regularly outlasted the old
   20 s, and the key was then dropped with only a red flash to show for it.
   45 s covers that chain without letting a queue of pressed keys linger. */
#define AIR_WAKE_WAIT_MS 45000u
static inline air_wake_action_t air_wake_action(uint32_t created, uint32_t now,
                                               air_wake_state_t state)
{
    if (!state.same_route || (uint32_t)(now - created) >= AIR_WAKE_WAIT_MS) return AIR_WAKE_DROP;
    if (!state.station || (state.needs_mqtt && !state.mqtt) ||
        (state.needs_time && !state.clock)) return AIR_WAKE_WAIT;
    return AIR_WAKE_SEND;
}
