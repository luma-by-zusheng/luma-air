#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Wi-Fi power save mode; app_main maps it onto esp_wifi_set_ps().
   DTIM-paced delivery costs about 100 ms per request and stretches the
   113 KiB page to 8-77 s, so standby power and page latency stay separate
   options instead of one hardcoded behaviour. */
typedef enum {
    AIR_WIFI_PS_OFF = 0, /* WIFI_PS_NONE: receiver stays on, highest throughput */
    AIR_WIFI_PS_MIN = 1, /* WIFI_PS_MIN_MODEM: DTIM wakeup, ESP-IDF default */
    AIR_WIFI_PS_MAX = 2, /* WIFI_PS_MAX_MODEM: lowest power, highest latency */
} air_wifi_ps_t;

#define AIR_WIFI_PS_COUNT 3
/* Default for how long after the last activity the device still counts as in
   use; the user config overrides it in seconds via power_active_s. */
#define AIR_POWER_ACTIVE_GRACE_MS 30000u
#define AIR_POWER_ACTIVE_MIN_S 5u
#define AIR_POWER_ACTIVE_MAX_S 600u
/* A low-power device only keeps its station while the gateway is managing it.
   wifi_idle_s may be 0 ("stay online"), which cannot apply to an on-demand
   station, so an idle management session falls back to this window. */
#define AIR_MANAGEMENT_IDLE_S 300u
#define AIR_POWER_CPU_MIN_MHZ 40u
#define AIR_POWER_CPU_MAX_MHZ 160u

typedef struct {
    uint8_t wifi_ps;  /* air_wifi_ps_t, applied while idle */
    bool web_fast;    /* while in use: no Wi-Fi power save and no downclocking */
    bool light_sleep; /* allow automatic light sleep while idle */
    uint32_t active_grace_ms; /* "in use" window after the last interaction */
} air_power_config_t;

typedef struct {
    uint8_t wifi_ps;
    uint32_t cpu_min_mhz;
    bool light_sleep;
} air_power_plan_t;

typedef struct {
    bool wakeup_ready;
    bool usb_connected;
    bool ble_connected;
    bool wifi_connected;
    bool wifi_suspended;
    bool setup_active;
    bool web_running;
} air_power_state_t;

static inline uint8_t air_wifi_ps_clamp(int value)
{
    return (value < AIR_WIFI_PS_OFF || value > AIR_WIFI_PS_MAX) ? AIR_WIFI_PS_MIN : (uint8_t)value;
}

static inline air_power_config_t air_power_config_default(void)
{
    air_power_config_t config = {.wifi_ps = AIR_WIFI_PS_MIN, .web_fast = true, .light_sleep = true,
                                 .active_grace_ms = AIR_POWER_ACTIVE_GRACE_MS};
    return config;
}

static inline bool air_power_active(uint32_t grace_ms, uint32_t last_activity_ms, uint32_t now_ms)
{
    return (uint32_t)(now_ms - last_activity_ms) < grace_ms;
}

/* A listening HTTP server does not prevent automatic light sleep: the Wi-Fi
   driver wakes the station for incoming traffic and holds its own PM locks.
   Recovery APs and an attached USB debug host still keep the system awake. */
static inline bool air_power_sleep_ready(air_power_state_t state)
{
    if (!state.wakeup_ready || state.usb_connected) return false;
    /* BLE now runs in both radio modes. Advertising tolerates a delayed wake -
       the 5 s idle status advertisement and a key burst only have to leave the radio
       eventually - but a live control connection does not. The configuration
       session that used to hold a connection open for seconds went away with
       the BLE configuration service, so light sleep no longer has to be
       disabled outright; only an attached controller keeps it awake. */
    if (state.ble_connected) return false;
    return state.wifi_suspended || (state.wifi_connected && !state.setup_active);
}

static inline air_power_plan_t air_power_plan(const air_power_config_t *config, bool active,
                                             bool can_sleep)
{
    air_power_plan_t plan = {.wifi_ps = air_wifi_ps_clamp(config->wifi_ps),
                             .cpu_min_mhz = AIR_POWER_CPU_MIN_MHZ,
                             .light_sleep = config->light_sleep && can_sleep && !active};
    if (active && config->web_fast) {
        plan.wifi_ps = AIR_WIFI_PS_OFF;
        plan.cpu_min_mhz = AIR_POWER_CPU_MAX_MHZ;
    }
    return plan;
}
