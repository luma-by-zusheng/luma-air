#pragma once
#include <stdbool.h>
#include <stdint.h>

/* These deadlines apply only to the USB-powered gateway, never to Air's
 * battery telemetry. MQTT enqueue success is NOT broker acknowledgement. */
#define GATEWAY_MQTT_PROGRESS_TIMEOUT_MS 120000u
#define GATEWAY_MQTT_RESTART_COOLDOWN_MS 60000u
#define GATEWAY_AVAILABILITY_HEARTBEAT_MS 60000u
#define GATEWAY_WIFI_CONNECT_TIMEOUT_MS 20000u
#define GATEWAY_WIFI_RESET_FAILURES 6u

static inline bool gateway_mqtt_stalled(bool wifi, bool started,
        uint32_t now, uint32_t progress, uint32_t last_restart)
{
    return wifi && started &&
        (uint32_t)(now - progress) >= GATEWAY_MQTT_PROGRESS_TIMEOUT_MS &&
        (uint32_t)(now - last_restart) >= GATEWAY_MQTT_RESTART_COOLDOWN_MS;
}

static inline uint32_t gateway_wifi_backoff_ms(unsigned failures)
{
    return (1u << (failures > 5u ? 5u : failures)) * 1000u;
}

static inline bool gateway_mqtt_ack_fresh(bool connected, bool acknowledged,
                                         uint32_t now, uint32_t last_ack)
{
    return connected && acknowledged &&
        (uint32_t)(now - last_ack) < GATEWAY_MQTT_PROGRESS_TIMEOUT_MS;
}
