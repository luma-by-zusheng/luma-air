/* Non-blocking status LEDs for the USB BLE gateway.
 *
 * Patterns are time tables, not delays: one 20 ms esp_timer tick toggles the
 * configured pins, so the scanner, the Wi-Fi retry loop and the MQTT relay never
 * block behind an indicator. The old cruise pulse (50 ms on / 1500 ms off) is
 * kept for the healthy state because a gateway runs around the clock and must
 * not become a night light.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "gateway_config.h"
#include "gateway_led.h"
#if GATEWAY_AIR_BOARD
#include "board_pins.h"
#endif

static const char *TAG = "gateway_led";

#define LED_MAX_PINS 2
#define LED_TICK_US 20000
#define LED_ACTIVITY_MS 80
#define LED_PROBE_GAP_US 200000
#define LED_PROBE_MIN_MS 200
#define LED_PROBE_MAX_MS 3000
#define LED_AUTOPROBE_DELAY_US 2500000

typedef struct { uint16_t on_ms, off_ms; } led_step_t;
typedef struct { const led_step_t *steps; uint8_t count, repeats; } led_pattern_t;

static const led_step_t boot_steps[] = {{120, 120}};
static const led_step_t wifi_steps[] = {{1000, 1000}};
static const led_step_t mqtt_steps[] = {{140, 160}, {140, 1360}};
static const led_step_t online_steps[] = {{50, 1500}};
static const led_pattern_t patterns[] = {
    [GATEWAY_LED_BOOT] = {boot_steps, 1, 3},
    [GATEWAY_LED_WIFI_DOWN] = {wifi_steps, 1, 0},
    [GATEWAY_LED_MQTT_DOWN] = {mqtt_steps, 2, 0},
    [GATEWAY_LED_ONLINE] = {online_steps, 1, 0},
};
#if GATEWAY_AIR_BOARD
static const uint8_t candidates[GATEWAY_LED_CANDIDATE_COUNT] = {AIR_GPIO_LED_A, AIR_GPIO_LED_B};
#else
static const uint8_t candidates[GATEWAY_LED_CANDIDATE_COUNT] = {0, 1, 2, 3, 6, 7, 8, 9, 10};
#endif
static const char *const state_names[] = {"boot", "wifi_down", "mqtt_down", "online"};

static bool enabled = GATEWAY_LED_ENABLED;
static uint8_t pins[LED_MAX_PINS];
static unsigned pin_count;
static bool active_low;
static gateway_led_state_t state = GATEWAY_LED_BOOT;
static esp_timer_handle_t ticker;
static unsigned step, cycle;
static bool in_on_phase;
static int64_t phase_end_us;
static int64_t activity_end_us;
static bool probing;
static unsigned probe_index, probe_stage, probe_hold_ms;
static int64_t probe_end_us;
static bool autoprobe_pending;
static int64_t autoprobe_at_us;

static int64_t now_us(void) { return esp_timer_get_time(); }

static bool pin_allowed(unsigned pin)
{
    for (unsigned i = 0; i < GATEWAY_LED_CANDIDATE_COUNT; ++i)
        if (candidates[i] == pin) return true;
    return false;
}

static void drive(bool on)
{
    int level = on != active_low ? 1 : 0;
    for (unsigned i = 0; i < pin_count; ++i) gpio_set_level(pins[i], level);
}

static void release_pins(void)
{
    for (unsigned i = 0; i < pin_count; ++i) gpio_reset_pin(pins[i]);
    pin_count = 0;
}

static void claim_pins(void)
{
    if (!pin_count) return;
    uint64_t mask = 0;
    for (unsigned i = 0; i < pin_count; ++i) {
        mask |= 1ull << pins[i];
#if GATEWAY_AIR_BOARD
        gpio_set_level(pins[i], 1); /* active-low LEDs start off */
#endif
    }
    gpio_config_t config = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&config);
    drive(false);
}

/* NVS keeps the assignment across reboots. This board can only be flashed over
   UART once the USB-C input fails, so a pin taught once must not be lost. */
#if !GATEWAY_AIR_BOARD
static bool load_pins(void)
{
    nvs_handle_t h;
    if (nvs_open("gwled", NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t blob[4] = {0};
    size_t size = sizeof(blob);
    bool ok = nvs_get_blob(h, "pins", blob, &size) == ESP_OK &&
              size == sizeof(blob) && blob[0] <= LED_MAX_PINS;
    nvs_close(h);
    if (!ok) return false;
    for (unsigned i = 0; i < blob[0]; ++i)
        if (!pin_allowed(blob[1 + i])) return false;
    pin_count = blob[0];
    for (unsigned i = 0; i < pin_count; ++i) pins[i] = blob[1 + i];
    active_low = (blob[3] & 1) != 0;
    /* A stored empty assignment is a real answer: the operator turned the
       indicator off on purpose, so it must not fall back to probing. */
    return true;
}
#endif

static void store_pins(void)
{
    nvs_handle_t h;
    if (nvs_open("gwled", NVS_READWRITE, &h) != ESP_OK) return;
    uint8_t blob[4] = {(uint8_t)pin_count, pin_count > 0 ? pins[0] : 0,
                       pin_count > 1 ? pins[1] : 0, (uint8_t)(active_low ? 1 : 0)};
    if (nvs_set_blob(h, "pins", blob, sizeof(blob)) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

static void pattern_start(gateway_led_state_t next)
{
    const led_pattern_t *p = &patterns[next];
    state = next;
    step = 0;
    cycle = 0;
    in_on_phase = true;
    phase_end_us = now_us() + (int64_t)p->steps[0].on_ms * 1000;
    drive(true);
}

static void probe_claim(unsigned pin)
{
    gpio_config_t config = {
        .pin_bit_mask = 1ull << pin,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&config);
}

static void probe_tick(int64_t now)
{
    if (now < probe_end_us) return;
    unsigned pin = candidates[probe_index];
    if (probe_stage == 0) {
        if (pin_count) drive(false);
        probe_claim(pin);
        gpio_set_level(pin, 1);
        ESP_LOGI(TAG, "probe GPIO%u high (%u/%u)", pin, probe_index + 1,
                 GATEWAY_LED_CANDIDATE_COUNT);
        probe_stage = 1;
        probe_end_us = now + (int64_t)probe_hold_ms * 1000;
    } else if (probe_stage == 1) {
        gpio_set_level(pin, 0);
        ESP_LOGI(TAG, "probe GPIO%u low", pin);
        probe_stage = 2;
        probe_end_us = now + (int64_t)probe_hold_ms * 1000;
    } else {
        gpio_reset_pin(pin);
        probe_stage = 0;
        if (++probe_index >= GATEWAY_LED_CANDIDATE_COUNT) {
            probing = false;
            ESP_LOGI(TAG, "probe finished: %u candidate pins, %u ms per level",
                     GATEWAY_LED_CANDIDATE_COUNT, probe_hold_ms);
            if (pin_count) {
                claim_pins();
                pattern_start(state);
            }
        } else {
            probe_end_us = now + LED_PROBE_GAP_US;
        }
    }
}

static void tick(void *arg)
{
    (void)arg;
    int64_t now = now_us();
    if (autoprobe_pending && now >= autoprobe_at_us) {
        autoprobe_pending = false;
        gateway_led_probe(1500);
    }
    if (probing) {
        probe_tick(now);
        return;
    }
    if (activity_end_us && now < activity_end_us) {
        drive(true);
        return;
    }
    if (activity_end_us) activity_end_us = 0;
    if (!pin_count) return;
    if (now < phase_end_us) return;
    const led_pattern_t *p = &patterns[state];
    if (in_on_phase) {
        in_on_phase = false;
        phase_end_us = now + (int64_t)p->steps[step].off_ms * 1000;
        drive(false);
    } else {
        if (++step >= p->count) {
            step = 0;
            if (p->repeats && ++cycle >= p->repeats) {
                /* The boot flash is a greeting, not a state: hand over to the
                   slow blink until Wi-Fi reports an address. */
                pattern_start(GATEWAY_LED_WIFI_DOWN);
                return;
            }
        }
        in_on_phase = true;
        phase_end_us = now + (int64_t)p->steps[step].on_ms * 1000;
        drive(true);
    }
}

void gateway_led_init(void)
{
#if GATEWAY_AIR_BOARD
    /* Air's two known LEDs are active-low. Never load another board's pin map. */
    enabled = true;
    pin_count = 2;
    pins[0] = AIR_GPIO_LED_A;
    pins[1] = AIR_GPIO_LED_B;
    active_low = true;
#else
    if (!enabled) {
        ESP_LOGW(TAG, "status LEDs disabled by configuration");
        return;
    }
    bool stored = load_pins();
    if (!stored) {
        pin_count = GATEWAY_LED_COUNT;
        active_low = GATEWAY_LED_ACTIVE_LOW;
        unsigned kept = 0;
        for (unsigned i = 0; i < pin_count; ++i) {
            uint8_t pin = gateway_led_defaults[i];
            if (!pin_allowed(pin)) {
                /* GPIO12..17 are the flash pins: the old MicroPython table named
                   them, which is why that indicator could never light up. */
                ESP_LOGW(TAG, "GPIO%u is not a safe LED pin; ignored", pin);
                continue;
            }
            pins[kept++] = pin;
        }
        pin_count = kept;
        if (pin_count) store_pins();
    }
#endif
    claim_pins();
    const esp_timer_create_args_t args = {.callback = tick, .name = "gateway_led"};
    if (esp_timer_create(&args, &ticker) != ESP_OK) {
        ESP_LOGE(TAG, "timer unavailable; status indicator inactive");
        enabled = false;
        return;
    }
    esp_timer_start_periodic(ticker, LED_TICK_US);
    if (pin_count) {
        char list[24] = {0};
        size_t used = 0;
        for (unsigned i = 0; i < pin_count && used < sizeof(list); ++i)
            used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%u",
                                     i ? "," : "", pins[i]);
        ESP_LOGI(TAG, "status LEDs: GPIO %s%s", list, active_low ? " (active low)" : "");
        pattern_start(GATEWAY_LED_BOOT);
    }
#if GATEWAY_LED_AUTOPROBE && !GATEWAY_AIR_BOARD
    if (!pin_count && !stored) {
        autoprobe_pending = true;
        autoprobe_at_us = now_us() + LED_AUTOPROBE_DELAY_US;
        ESP_LOGW(TAG, "no LED pin configured: probing GPIO 0,1,2,3,6,7,8,9,10 in 2 s");
    }
#endif
}

void gateway_led_set_state(gateway_led_state_t next)
{
    if (!enabled || next > GATEWAY_LED_ONLINE) return;
    if (state == next && (phase_end_us || !pin_count)) return;
    if (!pin_count) {
        state = next;
        return;
    }
    if (probing) {
        state = next;
        return;
    }
    pattern_start(next);
}

const char *gateway_led_state_name(void)
{
    return state_names[state <= GATEWAY_LED_ONLINE ? state : GATEWAY_LED_BOOT];
}

bool gateway_led_probing(void) { return probing; }

void gateway_led_activity(void)
{
    if (!enabled || !pin_count) return;
    activity_end_us = now_us() + (int64_t)LED_ACTIVITY_MS * 1000;
    drive(true);
}

size_t gateway_led_pins(uint8_t *out, size_t capacity, bool *low)
{
    size_t copied = pin_count < capacity ? pin_count : capacity;
    for (unsigned i = 0; i < copied; ++i) out[i] = pins[i];
    if (low) *low = active_low;
    return copied;
}

const uint8_t *gateway_led_candidates(size_t *count)
{
    if (count) *count = GATEWAY_LED_CANDIDATE_COUNT;
    return candidates;
}

bool gateway_led_configure(const uint8_t *next_pins, size_t count, bool next_low, bool persist)
{
#if GATEWAY_AIR_BOARD
    if (!next_low) return false;
#endif
    if (count > LED_MAX_PINS) return false;
    for (unsigned i = 0; i < count; ++i)
        if (!pin_allowed(next_pins[i])) return false;
    enabled = true;
    if (pin_count) release_pins();
    pin_count = (unsigned)count;
    for (unsigned i = 0; i < pin_count; ++i) pins[i] = next_pins[i];
    active_low = next_low;
    claim_pins();
    if (persist) store_pins();
    if (ticker) pattern_start(state);
    ESP_LOGI(TAG, "assignment updated: %u pin(s)%s%s", pin_count,
             active_low ? ", active low" : "", persist ? ", stored in NVS" : ", transient");
    return true;
}

void gateway_led_probe(unsigned hold_ms)
{
#if GATEWAY_AIR_BOARD
    (void)hold_ms;
    return; /* Known pins only; never probe the Air PCB. */
#endif
    if (!enabled) return;
    if (hold_ms < LED_PROBE_MIN_MS) hold_ms = LED_PROBE_MIN_MS;
    if (hold_ms > LED_PROBE_MAX_MS) hold_ms = LED_PROBE_MAX_MS;
    probe_hold_ms = hold_ms;
    probe_index = 0;
    probe_stage = 0;
    probe_end_us = now_us();
    probing = true;
    if (pin_count) drive(false);
    ESP_LOGI(TAG, "probe: driving %u safe candidate pins, %u ms per level",
             GATEWAY_LED_CANDIDATE_COUNT, hold_ms);
}
