#pragma once

#include <stdbool.h>
#include <stdint.h>

/* STA reconnect backoff is independent of MQTT/HA delivery. Never replay a
 * side-effecting key command as part of link recovery. */
#define AIR_NET_RETRY_BASE_MS 3000u
#define AIR_NET_RETRY_MAX_MS 60000u
#define AIR_NET_PING_INTERVAL_MS 30000u
#define AIR_NET_PING_TIMEOUT_MS 1500u
#define AIR_NET_PING_FAILURE_LIMIT 3u

typedef struct {
    uint8_t reconnect_failures;
    uint8_t consecutive_probe_failures;
    bool gateway_verified;
} air_net_retry_policy_t;

static inline uint32_t air_net_retry_delay_ms(uint8_t failures, uint32_t entropy)
{
    uint32_t ms = AIR_NET_RETRY_BASE_MS;
    for (unsigned i = 1; i < failures && ms < AIR_NET_RETRY_MAX_MS; ++i) {
        ms = ms > AIR_NET_RETRY_MAX_MS / 2u ? AIR_NET_RETRY_MAX_MS : ms * 2u;
    }
    /* Small positive jitter prevents a fleet of Air devices reconnecting in
     * lockstep. The total delay remains capped at 60 seconds. */
    uint32_t range = ms / 5u + 1u;
    uint32_t jitter = entropy % range;
    return ms + jitter > AIR_NET_RETRY_MAX_MS ? AIR_NET_RETRY_MAX_MS : ms + jitter;
}

static inline uint32_t air_net_retry_disconnected(air_net_retry_policy_t *p, uint32_t entropy)
{
    if (p->reconnect_failures < 255) ++p->reconnect_failures;
    p->consecutive_probe_failures = 0;
    return air_net_retry_delay_ms(p->reconnect_failures, entropy);
}

static inline void air_net_retry_response(air_net_retry_policy_t *p, bool from_gateway_probe)
{
    p->reconnect_failures = 0;
    p->consecutive_probe_failures = 0;
    if (from_gateway_probe) p->gateway_verified = true;
}

static inline bool air_net_retry_probe_timeout(air_net_retry_policy_t *p)
{
    /* Routers sometimes block ICMP. Never reset the STA solely on ping
     * failures until this same association has answered a probe before. */
    if (!p->gateway_verified) return false;
    if (p->consecutive_probe_failures < 255) ++p->consecutive_probe_failures;
    return p->consecutive_probe_failures >= AIR_NET_PING_FAILURE_LIMIT;
}

static inline void air_net_retry_new_association(air_net_retry_policy_t *p)
{
    p->consecutive_probe_failures = 0;
    p->gateway_verified = false;
}
