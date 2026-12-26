#include "air_led.h"
#include "esp_pm.h"
#include "air_event_policy.h"
#include "air_led_feedback.h"
#include "air_idle.h"

#include <ctype.h>
#include <stddef.h>
#include <string.h>

#include "board_pins.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#define LED_FRAME_MS 25
#define LED_CONFIG_VERSION 15
#define PLAY_CAP_MS 60000u

static const char *TAG = "air_led";
static const ledc_channel_t s_channels[2] = {LEDC_CHANNEL_0, LEDC_CHANNEL_1};
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_led_task;
static esp_timer_handle_t s_wake_timer;
static esp_pm_lock_handle_t s_pm_lock;
static air_led_config_t s_config;
static air_led_config_t s_preview_config;
static air_led_custom_t *s_library;
static air_led_custom_t *s_override; /* name unused; keyed by built-in id */
static uint8_t s_levels[2];
static uint16_t s_pwm_levels[2];
static uint8_t s_manual[2];
static int s_entity_state = -1;
static air_led_charge_t s_charge_state = AIR_LED_CHARGE_UNKNOWN;
/* Charger indication state, owned by led_task alone: the mode currently driving
   the red die and when its flash group started. -1 means the bound lamp keeps
   the red die because no charger verdict is available. */
static int s_charge_red = -1;
static uint32_t s_charge_red_started;
static bool s_wifi_connecting;
static int s_batt_percent = -1;
static air_batt_level_t s_batt_level;
static uint32_t s_batt_notice_started;
static air_led_mode_t s_overlay;
static uint32_t s_overlay_until;
static uint32_t s_overlay_started;
static bool s_gauge; /* overlay is the battery tier gauge, not a preview */
static bool s_preview;
static bool s_manual_preview;
static uint32_t s_preview_id;
static air_led_feedback_t s_feedback;
static air_idle_t s_idle;
static bool s_sleeping;
static bool s_power_active;
static bool s_radio_ble;
static air_led_runtime_t s_runtime;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

bool air_led_valid_mode(int mode)
{
    return mode >= AIR_LED_OFF && mode < AIR_LED_MODE_COUNT;
}

bool air_led_mode_valid(int mode)
{
    if (air_led_valid_mode(mode)) return true;
    return mode >= AIR_LED_CUSTOM_BASE && mode < AIR_LED_CUSTOM_BASE + AIR_LED_LIBRARY_MAX &&
        s_library[mode - AIR_LED_CUSTOM_BASE].count > 0;
}

static const air_led_pattern_t *resolve_pattern(int mode, air_led_pattern_t *scratch);

bool air_led_mode_loops(int mode)
{
    if (air_led_valid_mode(mode)) {
        if (s_override[mode].count) return s_override[mode].loop;
        return air_led_pattern(mode)->loop;
    }
    if (mode >= AIR_LED_CUSTOM_BASE && mode < AIR_LED_CUSTOM_BASE + AIR_LED_LIBRARY_MAX)
        return s_library[mode - AIR_LED_CUSTOM_BASE].count > 0 &&
            s_library[mode - AIR_LED_CUSTOM_BASE].loop;
    return false;
}

bool air_led_mode_decorative(int mode)
{
    /* Looping is what makes a lamp usable persistently; the untouched built-in
       table already pairs decorative with loop exactly, so one rule covers
       built-ins, overrides and library effects alike. */
    return air_led_mode_loops(mode);
}

uint32_t air_led_mode_duration(int mode)
{
    air_led_pattern_t scratch;
    return air_led_pattern_duration(resolve_pattern(mode, &scratch));
}

/* The effective curve for a mode: a library effect, the user's override of a
   built-in, or the built-in table itself. NULL renders dark. */
static const air_led_pattern_t *resolve_pattern(int mode, air_led_pattern_t *scratch)
{
    const air_led_custom_t *effect = NULL;
    if (air_led_valid_mode(mode)) {
        if (!s_override[mode].count) return air_led_pattern(mode);
        effect = &s_override[mode];
    } else if (mode >= AIR_LED_CUSTOM_BASE && mode < AIR_LED_CUSTOM_BASE + AIR_LED_LIBRARY_MAX) {
        effect = &s_library[mode - AIR_LED_CUSTOM_BASE];
        if (!effect->count) return NULL;
    } else {
        return NULL;
    }
    scratch->count = effect->count;
    scratch->loop = effect->loop;
    scratch->decorative = effect->loop;
    memcpy(scratch->frames, effect->frames, sizeof(scratch->frames));
    return scratch;
}

static bool frames_valid(uint8_t count, const air_led_frame_t *frames)
{
    if (!count || count > AIR_LED_CUSTOM_FRAMES) return false;
    if (frames[0].ms != 0) return false;
    for (unsigned i = 0; i < count; ++i) {
        if (frames[i].red > 1000 || frames[i].green > 1000) return false;
        if (i && frames[i].ms <= frames[i - 1].ms) return false;
    }
    return true;
}

static bool custom_effect_valid(const air_led_custom_t *effect)
{
    if (!effect->count) return true; /* empty slot */
    size_t len = strnlen(effect->name, AIR_LED_CUSTOM_NAME_LEN);
    if (!len || len == AIR_LED_CUSTOM_NAME_LEN) return false;
    return effect->loop <= 1 && frames_valid(effect->count, effect->frames);
}

static void follow_all_bindings(air_led_config_t *config);

static void defaults(void)
{
    s_config = (air_led_config_t){
        .version = LED_CONFIG_VERSION,
        /* Factory default: silent standby (no idle heartbeat), battery query
           bound to Key 3 long press, 3-layer Light Language (Red=power/error,
           Yellow-Green=scene control, Dual-Color=discovery/setup). */
        .idle_mode = AIR_LED_OFF,
        .press_mode = AIR_LED_MODE_INHERIT,
        .success_mode = AIR_LED_MODE_INHERIT,
        .failure_mode = AIR_LED_MODE_INHERIT,
        .offline_mode = AIR_LED_MODE_INHERIT,
        .entity_on_mode = AIR_LED_DIM,
        .entity_off_mode = AIR_LED_OFF,
        .channel_a = 8,
        .channel_b = 85,
        .red_channel = 0,
        .idle_brightness = 100,
        .idle_timeout_s = 30,
        .charge_mode = AIR_LED_MODE_INHERIT,
        .charge_full_mode = AIR_LED_MODE_INHERIT,
        .sent_mode = AIR_LED_MODE_INHERIT,
        .pending_mode = AIR_LED_MODE_INHERIT,
        .uncertain_mode = AIR_LED_MODE_INHERIT,
        .batt_low_mode = AIR_LED_RED_BLINK,
        .batt_critical_mode = AIR_LED_MODE_INHERIT,
        .batt_low_percent = 15,
        .active_mode = AIR_LED_MODE_INHERIT,
        .idle_power_mode = AIR_LED_MODE_INHERIT,
        .sleep_mode = AIR_LED_MODE_INHERIT,
        /* Factory tier gauge: flashing red is the level (4/3/2/1 flashes by
           tier); a bound anomaly lamp would be solid red. */
        .batt_full_mode = AIR_LED_RED_QUAD,
        .batt_75_mode = AIR_LED_RED_TRIPLE,
        .batt_50_mode = AIR_LED_RED_DOUBLE,
        .batt_display_gesture = 6,
    };
    follow_all_bindings(&s_config);
}

bool air_led_valid_charge_mode(int mode)
{
    if (mode == AIR_LED_MODE_INHERIT) return true;
    return air_led_mode_valid(mode) && air_led_mode_decorative(mode);
}

/* Event hooks may bind any real pattern, including the interaction lamps:
   the built-in low-battery lamp (AIR_LED_WARNING) is not decorative, so the
   charge constraint would make it unselectable. */
static bool hook_mode_valid(int mode)
{
    return mode == AIR_LED_MODE_INHERIT || air_led_mode_valid(mode);
}

/* Configured hook value, or the built-in lamp when it still says INHERIT. */
static int resolve_hook(uint8_t configured, int builtin)
{
    return configured == AIR_LED_MODE_INHERIT ? builtin : configured;
}

/* Every BLE alternative starts on FOLLOW: BLE mode renders exactly the stored
   Wi-Fi bindings until a slot is given its own effect. Used by the factory
   defaults and by the v12 migration of stored blobs. */
static void follow_all_bindings(air_led_config_t *config)
{
    config->ble_idle_mode = AIR_LED_MODE_FOLLOW;
    config->ble_press_mode = AIR_LED_MODE_FOLLOW;
    config->ble_success_mode = AIR_LED_MODE_FOLLOW;
    config->ble_failure_mode = AIR_LED_MODE_FOLLOW;
    config->ble_offline_mode = AIR_LED_MODE_FOLLOW;
    config->ble_entity_on_mode = AIR_LED_MODE_FOLLOW;
    config->ble_entity_off_mode = AIR_LED_MODE_FOLLOW;
    config->ble_charge_mode = AIR_LED_MODE_FOLLOW;
    config->ble_charge_full_mode = AIR_LED_MODE_FOLLOW;
    config->ble_sent_mode = AIR_LED_MODE_FOLLOW;
    config->ble_pending_mode = AIR_LED_MODE_FOLLOW;
    config->ble_uncertain_mode = AIR_LED_MODE_FOLLOW;
    config->ble_batt_low_mode = AIR_LED_MODE_FOLLOW;
    config->ble_batt_critical_mode = AIR_LED_MODE_FOLLOW;
    config->ble_active_mode = AIR_LED_MODE_FOLLOW;
    config->ble_idle_power_mode = AIR_LED_MODE_FOLLOW;
    config->ble_sleep_mode = AIR_LED_MODE_FOLLOW;
    config->ble_batt_full_mode = AIR_LED_MODE_FOLLOW;
    config->ble_batt_75_mode = AIR_LED_MODE_FOLLOW;
    config->ble_batt_50_mode = AIR_LED_MODE_FOLLOW;
}

/* BLE-mode resolution: FOLLOW defers to the Wi-Fi binding, everything else
   replaces it while the BLE radio runs. */
static uint8_t bound_mode(uint8_t wifi_mode, uint8_t ble_mode)
{
    return ble_mode == AIR_LED_MODE_FOLLOW ? wifi_mode : ble_mode;
}

static void apply_radio_bindings(air_led_config_t *config)
{
    config->idle_mode = bound_mode(config->idle_mode, config->ble_idle_mode);
    config->press_mode = bound_mode(config->press_mode, config->ble_press_mode);
    config->success_mode = bound_mode(config->success_mode, config->ble_success_mode);
    config->failure_mode = bound_mode(config->failure_mode, config->ble_failure_mode);
    config->offline_mode = bound_mode(config->offline_mode, config->ble_offline_mode);
    config->entity_on_mode = bound_mode(config->entity_on_mode, config->ble_entity_on_mode);
    config->entity_off_mode = bound_mode(config->entity_off_mode, config->ble_entity_off_mode);
    config->charge_mode = bound_mode(config->charge_mode, config->ble_charge_mode);
    config->charge_full_mode = bound_mode(config->charge_full_mode, config->ble_charge_full_mode);
    config->sent_mode = bound_mode(config->sent_mode, config->ble_sent_mode);
    config->pending_mode = bound_mode(config->pending_mode, config->ble_pending_mode);
    config->uncertain_mode = bound_mode(config->uncertain_mode, config->ble_uncertain_mode);
    config->batt_low_mode = bound_mode(config->batt_low_mode, config->ble_batt_low_mode);
    config->batt_critical_mode = bound_mode(config->batt_critical_mode, config->ble_batt_critical_mode);
    config->active_mode = bound_mode(config->active_mode, config->ble_active_mode);
    config->idle_power_mode = bound_mode(config->idle_power_mode, config->ble_idle_power_mode);
    config->sleep_mode = bound_mode(config->sleep_mode, config->ble_sleep_mode);
    config->batt_full_mode = bound_mode(config->batt_full_mode, config->ble_batt_full_mode);
    config->batt_75_mode = bound_mode(config->batt_75_mode, config->ble_batt_75_mode);
    config->batt_50_mode = bound_mode(config->batt_50_mode, config->ble_batt_50_mode);
}

static void stamp_version(air_led_config_t *config)
{
    config->version = LED_CONFIG_VERSION;
}

static bool valid_config(const air_led_config_t *config)
{
    if (!config || config->version != LED_CONFIG_VERSION ||
        config->channel_a > 100 || config->channel_b > 100 ||
        config->red_channel > 1 || config->profile > 2 ||
        config->idle_brightness > 100 || config->idle_timeout_s > 86400 ||
        config->batt_low_percent < 5 || config->batt_low_percent > 40 ||
        !air_led_mode_valid(config->idle_mode) ||
        !air_led_mode_valid(config->entity_on_mode) ||
        !air_led_mode_valid(config->entity_off_mode)) return false;
    if (!air_led_valid_charge_mode(config->charge_mode) ||
        !air_led_valid_charge_mode(config->charge_full_mode)) return false;
    if (!hook_mode_valid(config->press_mode) ||
        !hook_mode_valid(config->success_mode) ||
        !hook_mode_valid(config->failure_mode) ||
        !hook_mode_valid(config->offline_mode) ||
        !hook_mode_valid(config->sent_mode) ||
        !hook_mode_valid(config->pending_mode) ||
        !hook_mode_valid(config->uncertain_mode) ||
        !hook_mode_valid(config->batt_low_mode) ||
        !hook_mode_valid(config->batt_critical_mode) ||
        !hook_mode_valid(config->batt_full_mode) ||
        !hook_mode_valid(config->batt_75_mode) ||
        !hook_mode_valid(config->batt_50_mode)) return false;
    if (!air_led_mode_decorative(config->idle_mode) ||
        !air_led_mode_decorative(config->entity_on_mode) ||
        !air_led_mode_decorative(config->entity_off_mode)) return false;
    /* BLE-mode alternatives (v12): FOLLOW defers to the Wi-Fi binding, and
       otherwise each slot obeys the same rule as its Wi-Fi counterpart. */
    enum { BLE_DECORATIVE, BLE_CHARGE, BLE_HOOK };
    const struct { uint8_t value; uint8_t rule; } ble_slots[] = {
        {config->ble_idle_mode, BLE_DECORATIVE},
        {config->ble_entity_on_mode, BLE_DECORATIVE},
        {config->ble_entity_off_mode, BLE_DECORATIVE},
        {config->ble_charge_mode, BLE_CHARGE},
        {config->ble_charge_full_mode, BLE_CHARGE},
        {config->ble_press_mode, BLE_HOOK},
        {config->ble_pending_mode, BLE_HOOK},
        {config->ble_sent_mode, BLE_HOOK},
        {config->ble_success_mode, BLE_HOOK},
        {config->ble_uncertain_mode, BLE_HOOK},
        {config->ble_failure_mode, BLE_HOOK},
        {config->ble_offline_mode, BLE_HOOK},
        {config->ble_batt_full_mode, BLE_HOOK},
        {config->ble_batt_75_mode, BLE_HOOK},
        {config->ble_batt_50_mode, BLE_HOOK},
        {config->ble_batt_low_mode, BLE_HOOK},
        {config->ble_batt_critical_mode, BLE_HOOK},
        {config->ble_active_mode, BLE_HOOK},
        {config->ble_idle_power_mode, BLE_HOOK},
        {config->ble_sleep_mode, BLE_HOOK},
    };
    for (unsigned i = 0; i < sizeof(ble_slots) / sizeof(ble_slots[0]); ++i) {
        if (ble_slots[i].value == AIR_LED_MODE_FOLLOW) continue;
        bool ok = ble_slots[i].rule == BLE_DECORATIVE ? air_led_mode_decorative(ble_slots[i].value)
            : ble_slots[i].rule == BLE_CHARGE ? air_led_valid_charge_mode(ble_slots[i].value)
            : hook_mode_valid(ble_slots[i].value);
        if (!ok) return false;
    }
    if (config->batt_display_gesture > 6) return false;
    bool terminated = false;
    size_t entity_len = 0;
    for (size_t i = 0; i < sizeof(config->entity_id); ++i) {
        char ch = config->entity_id[i];
        if (!ch) { terminated = true; entity_len = i; break; }
        if (!(islower((unsigned char)ch) || isdigit((unsigned char)ch) ||
              ch == '_' || ch == '.')) return false;
    }
    return terminated && (!entity_len ||
                          (strchr(config->entity_id, '.') &&
                           config->entity_id[entity_len - 1] != '.'));
}

static void write_levels(uint16_t a, uint16_t b)
{
    const uint16_t values[2] = {a, b};
    for (int i = 0; i < 2; ++i) {
        if (s_pwm_levels[i] == values[i]) continue;
        uint32_t duty = values[i] * 1023u / 1000u;
        if (ledc_set_duty(LEDC_LOW_SPEED_MODE, s_channels[i], duty) == ESP_OK &&
            ledc_update_duty(LEDC_LOW_SPEED_MODE, s_channels[i]) == ESP_OK) {
            s_pwm_levels[i] = values[i];
            s_levels[i] = (values[i] + 5u) / 10u;
        }
    }
}

/* The charger owns the red die, and this is a fixed state of the bar rather
   than a binding: one flash under 25 %, two under 50 %, three under 75 %, four
   up to full, and solid once the charger terminated. A stored charge binding
   used to be the only way to see the charger at all, so an unconfigured device
   stayed dark through the whole cycle - the state is now always shown, and
   nothing a user binds can hide it. An unknown estimate counts as the lowest
   tier; the charger cannot report a verdict for a pack the ADC cannot see. */
static int charge_red_mode(void)
{
    if (s_charge_state == AIR_LED_CHARGE_FULL) return AIR_LED_RED_SOLID;
    if (s_charge_state != AIR_LED_CHARGE_ACTIVE) return -1;
    int percent = s_batt_percent;
    if (percent < 25) return AIR_LED_RED_BLINK;
    if (percent < 50) return AIR_LED_RED_DOUBLE;
    if (percent < 75) return AIR_LED_RED_TRIPLE;
    return AIR_LED_RED_QUAD;
}

static void render(const air_led_pattern_t *pattern, const air_led_config_t *config,
                   uint32_t elapsed, const uint8_t manual[2], bool manual_mode, uint8_t brightness,
                   int charge_red, uint32_t charge_elapsed)
{
    if (manual_mode) { write_levels(manual[0] * 10u, manual[1] * 10u); return; }
    uint16_t levels[2];
    air_led_sample_pattern(pattern, elapsed, levels);
    /* The red field of the frame belongs to the charger while it runs, whatever
       the bound lamp does with it; the yellow-green field stays the bound
       lamp's. That is what keeps the two states from interfering: the ambience
       effect is never replaced by the charger, only the die it does not own is
       overlaid. */
    if (charge_red >= 0) {
        uint16_t charge[2];
        air_led_pattern_t scratch;
        air_led_sample_pattern(resolve_pattern(charge_red, &scratch), charge_elapsed, charge);
        levels[0] = charge[0];
    }
    levels[0] = levels[0] * brightness / 100u;
    levels[1] = levels[1] * brightness / 100u;
    unsigned gain = config->profile == 1 ? 200u : 1000u;
    unsigned red = config->red_channel == 1 ? 1u : 0u;
    uint16_t a = levels[red ? 1 : 0] * config->channel_a / 100u;
    uint16_t b = levels[red ? 0 : 1] * config->channel_b / 100u;
    write_levels(a * gain / 1000u, b * gain / 1000u);
}

static void led_wake(void *unused)
{
    (void)unused;
    if (s_led_task) xTaskNotifyGive(s_led_task);
}

static void led_task(void *unused)
{
    (void)unused;
    bool power_locked = false;
    int last_event_mode = AIR_LED_OFF;
    uint32_t last_event_origin_ms = 0;
    for (;;) {
        air_led_config_t config;
        uint8_t manual[2];
        uint32_t elapsed = 0;
        uint32_t idle_remaining = UINT32_MAX;
        uint8_t brightness = 100;
        bool manual_mode = false;
        int charge_red = -1;
        air_led_pattern_t scratch;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint32_t now = now_ms();
        config = s_config;
        if (s_radio_ble) apply_radio_bindings(&config);
        memcpy(manual, s_manual, sizeof(manual));
        int mode = air_led_feedback_mode(&s_feedback, now, &elapsed);
        bool quiescent = mode < 0;
        bool gauge_wait = false;
        bool use_discovery = false;
        uint32_t gauge_wait_ms = UINT32_MAX;
        bool gauge_due = s_gauge && !s_preview && !s_manual_preview &&
            (int32_t)(now - s_overlay_started) >= 0 && (int32_t)(s_overlay_until - now) > 0;
        if (s_gauge && !s_preview && !s_manual_preview && (int32_t)(now - s_overlay_started) < 0) {
            gauge_wait = true;
            gauge_wait_ms = s_overlay_started - now;
        }
        bool preview = (s_preview || s_manual_preview) && (int32_t)(s_overlay_until - now) > 0;
        if (preview && !s_feedback.hold) {
            mode = s_overlay;
            elapsed = now - s_overlay_started;
            manual_mode = s_manual_preview;
            if (!manual_mode) config = s_preview_config;
            if (!manual_mode && air_led_mode_decorative(mode)) brightness = config.idle_brightness;
        } else if (gauge_due && !s_feedback.hold && !s_feedback.overlay_active) {
            /* An explicit query (or post-action <=20% reminder) plays one full battery tier cycle. */
            mode = s_overlay;
            elapsed = now - s_overlay_started;
        } else {
            s_gauge = gauge_due || gauge_wait;
            if (!preview) s_preview = s_manual_preview = false;
            bool from_feedback = !quiescent;
            if (mode < 0 && s_feedback.discovery) {
                /* Temporary BLE Quick Discovery: dual-color double-blink with long dark rest. */
                use_discovery = true;
                elapsed = now;
                mode = AIR_LED_ALTERNATE;
                from_feedback = false;
                quiescent = true;
                brightness = 100;
            } else if (mode < 0) {
                idle_remaining = air_idle_remaining(&s_idle, now, config.idle_timeout_s * 1000u);
                brightness = config.idle_brightness;
                mode = config.entity_id[0] && s_entity_state >= 0
                    ? (s_entity_state ? config.entity_on_mode : config.entity_off_mode) : config.idle_mode;
                elapsed = now - s_idle.started;
                /* Active/idle phase bindings are decorative too: apply them
                   before the common timeout, so they cannot relight an expired
                   standby lamp and keep its NO_LIGHT_SLEEP lock forever. */
                if (!s_sleeping && config.profile == 0) {
                    uint8_t phase = s_power_active ? config.active_mode : config.idle_power_mode;
                    if (phase != AIR_LED_MODE_INHERIT && air_led_mode_valid(phase)) mode = phase;
                }
                /* s_sleeping means Wi-Fi is stopped, NOT that BLE is stopped.
                   Keep the sparse BLE signature visible; it releases the LED
                   no-light-sleep lock during each dark interval. */
                if (s_sleeping && !s_radio_ble) mode = AIR_LED_OFF;
                /* A bound sleep lamp replaces the dark default. Holding any
                   pattern awake keeps the LEDC clock alive, which costs real
                   standby power in the very phase that exists to save it, so
                   this only ever shows when the user binds one deliberately.
                   The charger still outranks it below. */
                if (s_sleeping && config.profile == 0 &&
                    config.sleep_mode != AIR_LED_MODE_INHERIT &&
                    air_led_mode_valid(config.sleep_mode)) mode = config.sleep_mode;
                /* A custom sleep binding is still patrol: the activity timeout
                   also ends it. Charger and interaction feedback remain separate. */
                if (!idle_remaining) mode = AIR_LED_OFF;
                // Night/minimal profiles suppress persistent decorative light.
                if (config.profile != 0) mode = AIR_LED_OFF;
                /* Charger indication, applied after the idle timeout and the
                   sleep switch: a pack left on the charger is exactly when the
                   device is idle and asleep, so suppressing it there would make
                   the setting useless. Only the standard profile shows it, so
                   the night and minimal profiles stay dark. */
                if (config.profile == 0) {
                    charge_red = charge_red_mode();
                    /* Wi-Fi is managed but down: the radio is looking for the
                       network, which the idle light says nothing about. INHERIT
                       keeps the built-in behaviour, which is dark. */
                    if (s_wifi_connecting && !s_sleeping &&
                        config.offline_mode != AIR_LED_MODE_INHERIT) mode = config.offline_mode;
                    /* Battery tiers only play on an explicit query gesture. */
                }
            }
            /* Interaction hooks replace the built-in lamp for each event role.
               The profile filters below judge the role, not the replacement, so
               a user-bound lamp shows exactly where the built-in one did. */
            int semantic = mode;
            if (from_feedback) switch (semantic) {
                case AIR_LED_TAP: mode = resolve_hook(config.press_mode, semantic); break;
                case AIR_LED_SENT: mode = resolve_hook(config.sent_mode, semantic); break;
                case AIR_LED_CONFIRMED: mode = resolve_hook(config.success_mode, semantic); break;
                case AIR_LED_UNCERTAIN: mode = resolve_hook(config.uncertain_mode, semantic); break;
                /* Every error lands on this lamp - a command that failed, a
                   route with no configuration behind it, a key the radio
                   could not put out - so the factory default is a red triple
                   flash: unmistakable, short enough to stay one-shot, and
                   rebindable like any other hook. */
                case AIR_LED_FAILED: mode = resolve_hook(config.failure_mode, AIR_LED_FAILED); break;
                case AIR_LED_PENDING: mode = resolve_hook(config.pending_mode, semantic); break;
                default: break;
            }
            /* The minimal profile still shows warnings about the device's own
               state, including a low battery. */
            if (!use_discovery && config.profile == 2 && semantic != AIR_LED_TAP && semantic != AIR_LED_FAILED &&
                semantic != AIR_LED_UNCERTAIN && semantic != AIR_LED_HOLD &&
                semantic != AIR_LED_WARNING) mode = AIR_LED_OFF;
            if (config.profile == 1 && semantic == AIR_LED_SETUP) mode = AIR_LED_OFF;
        }
        const air_led_pattern_t *pattern;
        uint32_t notice_elapsed = now - s_batt_notice_started;
        /* Background periodic low-battery flashing is removed so low battery
           still enters Deep Sleep. Only critical (<=5%) overrides the lamp;
           <=20% appends a single battery-tier flash after a user action. */
        if (s_batt_level == AIR_BATT_LEVEL_CRITICAL) {
            mode = air_led_battery_notice(s_batt_level, &scratch);
            pattern = &scratch;
            elapsed = notice_elapsed;
            config = s_config;
            /* An intentionally dark standby or a preview cannot hide a
               safety warning. Keep the calibrated channel mapping. */
            uint8_t *red_gain = config.red_channel ? &config.channel_b : &config.channel_a;
            if (*red_gain < 25) *red_gain = 25;
            config.profile = 0;
            brightness = 100;
            idle_remaining = UINT32_MAX;
            charge_red = -1;
            quiescent = true;
            manual_mode = preview = gauge_due = false;
            use_discovery = false;
        } else if (use_discovery) {
            pattern = air_led_discovery_pattern();
            config.profile = 0;
        } else {
            pattern = resolve_pattern(mode, &scratch);
        }
        quiescent = quiescent && !preview;
        xSemaphoreGive(s_lock);
        /* A new count restarts the group, so a tier change, a completed cycle
           or a fresh cable never leaves the red die mid-way through a group. */
        if (charge_red != s_charge_red) {
            s_charge_red = charge_red;
            s_charge_red_started = now;
        }
        uint32_t charge_elapsed = charge_red >= 0 ? now - s_charge_red_started : 0;
        /* LEDC PWM stops in light sleep; retain the clock whenever light is visible. */
        if (!power_locked && s_pm_lock) { esp_pm_lock_acquire(s_pm_lock); power_locked = true; }
        render(pattern, &config, elapsed, manual, manual_mode, brightness,
               charge_red, charge_elapsed);
        if (!s_pwm_levels[0] && !s_pwm_levels[1] && power_locked) {
            esp_pm_lock_release(s_pm_lock); power_locked = false;
        }
        uint32_t wait = LED_FRAME_MS;
        if (quiescent && !preview && !gauge_due && !manual_mode) {
            wait = air_led_pattern_wait(pattern, elapsed, LED_FRAME_MS);
            /* Both dies have to reach their next keyframe, so the sooner of the
               two deadlines is the one that wakes the task. */
            if (charge_red >= 0) {
                air_led_pattern_t charge_pattern;
                uint32_t red_wait = air_led_pattern_wait(resolve_pattern(charge_red, &charge_pattern),
                                                        charge_elapsed, LED_FRAME_MS);
                if (red_wait < wait) wait = red_wait;
            }
        }
        if (gauge_wait && gauge_wait_ms < wait) wait = gauge_wait_ms;
        if (quiescent && !use_discovery && mode != AIR_LED_OFF && idle_remaining && idle_remaining != UINT32_MAX) {
            if (idle_remaining < wait) wait = idle_remaining;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        ++s_runtime.frames;
        s_runtime.frame_ms = now;
        s_runtime.elapsed_ms = elapsed;
        s_runtime.wait_ms = wait;
        s_runtime.mode = mode;
        s_runtime.red_mode = charge_red;
        s_runtime.sleeping = s_sleeping;
        s_runtime.power_locked = power_locked;
        uint32_t origin_ms = now - elapsed;
        if (mode != AIR_LED_OFF) {
            int32_t origin_diff = (int32_t)(origin_ms - last_event_origin_ms);
            bool origin_changed = origin_diff > 120 || origin_diff < -120;
            if (mode != last_event_mode || origin_changed) {
                ++s_runtime.event_seq;
                s_runtime.event_mode = mode;
                last_event_mode = mode;
                last_event_origin_ms = origin_ms;
            }
        } else {
            last_event_mode = AIR_LED_OFF;
        }
        if (s_pwm_levels[0] || s_pwm_levels[1]) {
            ++s_runtime.lit_frames;
            s_runtime.last_lit_ms = now;
        }
        xSemaphoreGive(s_lock);
        /* Animation phases and their deadlines must share esp_timer's clock.
           Tickless sleep rounds each sleep to RTOS ticks, so a tick timeout
           can wake after the entire short pulse and keep sampling darkness. */
        TickType_t fallback = portMAX_DELAY;
        if (wait != UINT32_MAX) {
            uint32_t remaining = air_led_wait_remaining(now, wait, now_ms());
            if (esp_timer_start_once(s_wake_timer, (uint64_t)remaining * 1000u) != ESP_OK)
                fallback = 1; /* retry next tick instead of losing the wake */
        }
        ulTaskNotifyTake(pdTRUE, fallback);
        /* An interaction may wake us before the deadline. Retire that alarm
           before choosing the next frame; an already-fired alarm is harmless. */
        esp_timer_stop(s_wake_timer);
    }
}

/* Historical config blobs were written with sizeof() of the struct as it was
   then, which rounds the member content up to the struct's 4-byte alignment
   (e.g. the v4 layout ends with two uint8_t after a uint32_t, so its blob is
   120 bytes, not the 118 offsetof() of the next field suggests). */
static size_t blob_size(size_t content)
{
    return (content + 3u) & ~(size_t)3u;
}

/* Shift every stored mode id inside [lo, hi] by delta; used by the id-space
   migrations when built-in presets join ahead of the effect library. */
static void shift_library_modes(air_led_config_t *config, int lo, int hi, int delta)
{
    uint8_t *modes[] = {&config->idle_mode, &config->entity_on_mode,
        &config->entity_off_mode, &config->charge_mode, &config->charge_full_mode,
        &config->press_mode, &config->success_mode, &config->failure_mode,
        &config->offline_mode, &config->sent_mode, &config->pending_mode,
        &config->uncertain_mode, &config->batt_low_mode, &config->batt_critical_mode,
        &config->active_mode, &config->idle_power_mode, &config->sleep_mode,
        &config->batt_full_mode, &config->batt_75_mode, &config->batt_50_mode,
        &config->ble_idle_mode, &config->ble_press_mode, &config->ble_success_mode,
        &config->ble_failure_mode, &config->ble_offline_mode, &config->ble_entity_on_mode,
        &config->ble_entity_off_mode, &config->ble_charge_mode, &config->ble_charge_full_mode,
        &config->ble_sent_mode, &config->ble_pending_mode, &config->ble_uncertain_mode,
        &config->ble_batt_low_mode, &config->ble_batt_critical_mode,
        &config->ble_active_mode, &config->ble_idle_power_mode, &config->ble_sleep_mode,
        &config->ble_batt_full_mode, &config->ble_batt_75_mode, &config->ble_batt_50_mode};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i)
        if (*modes[i] >= lo && *modes[i] <= hi) *modes[i] = (uint8_t)(*modes[i] + delta);
}

esp_err_t air_led_start(air_batt_level_t initial_battery_level)
{
    if (!s_library) s_library = calloc(AIR_LED_LIBRARY_MAX, sizeof(air_led_custom_t));
    if (!s_override) s_override = calloc(AIR_LED_MODE_COUNT, sizeof(air_led_custom_t));
    if (!s_library || !s_override) return ESP_ERR_NO_MEM;
    defaults();
    s_runtime.red_mode = -1;
    air_idle_reset(&s_idle, now_ms());
    nvs_handle_t handle;
    if (nvs_open("airled", NVS_READONLY, &handle) == ESP_OK) {
        /* Light programming lives one key per effect, so an edit rewrites a
           single small NVS entry instead of one large blob. Load it before the
           settings: a stored hook may point at a library slot, and the
           settings validation only accepts ids the library can resolve. */
        for (int i = 0; i < AIR_LED_LIBRARY_MAX; ++i) {
            char key[6];
            snprintf(key, sizeof(key), "fx%02d", i);
            air_led_custom_t effect = {0};
            size_t size = sizeof(effect);
            if (nvs_get_blob(handle, key, &effect, &size) == ESP_OK &&
                size == sizeof(effect) && custom_effect_valid(&effect)) s_library[i] = effect;
        }
        for (int i = 0; i < AIR_LED_MODE_COUNT; ++i) {
            char key[6];
            snprintf(key, sizeof(key), "ov%02d", i);
            air_led_custom_t effect = {0};
            size_t size = sizeof(effect);
            if (nvs_get_blob(handle, key, &effect, &size) == ESP_OK &&
                size == sizeof(effect) && effect.loop <= 1 &&
                frames_valid(effect.count, effect.frames)) {
                effect.name[0] = 0;
                s_override[i] = effect;
            }
        }
        air_led_config_t stored = {.idle_brightness = 100};
        size_t size = sizeof(stored);
        if (nvs_get_blob(handle, "settings", &stored, &size) == ESP_OK &&
            ((size == sizeof(stored) && stored.version >= 9 &&
              stored.version <= LED_CONFIG_VERSION) ||
             (size == blob_size(offsetof(air_led_config_t, batt_display_gesture)) &&
              stored.version >= 9 && stored.version <= 12) ||
             (size == blob_size(offsetof(air_led_config_t, ble_idle_mode)) &&
              stored.version >= 9 && stored.version <= 11) ||
             (size == blob_size(offsetof(air_led_config_t, batt_full_mode)) &&
              stored.version >= 7 && stored.version <= 8) ||
             (size == blob_size(offsetof(air_led_config_t, active_mode)) && stored.version == 6) ||
             (size == blob_size(offsetof(air_led_config_t, sent_mode)) && stored.version == 4) ||
             (size == blob_size(offsetof(air_led_config_t, charge_mode)) && stored.version == 3) ||
             (size == blob_size(offsetof(air_led_config_t, idle_brightness)) && stored.version == 2) ||
             (size == blob_size(offsetof(air_led_config_t, profile)) && stored.version == 1))) {
            if (stored.version < 4) {
                stored.charge_mode = AIR_LED_MODE_INHERIT;
                stored.charge_full_mode = AIR_LED_MODE_INHERIT;
            }
            if (stored.version < 5) {
                stored.sent_mode = AIR_LED_MODE_INHERIT;
                stored.pending_mode = AIR_LED_MODE_INHERIT;
                stored.uncertain_mode = AIR_LED_MODE_INHERIT;
                stored.batt_low_mode = AIR_LED_MODE_INHERIT;
                stored.batt_critical_mode = AIR_LED_MODE_INHERIT;
                stored.batt_low_percent = 15;
            }
            if (stored.version < 6) {
                /* v5 stored the INHERIT sentinel as 19, "one past the last
                   built-in"; the custom effects now own that id, so remap every
                   hook field to the pinned sentinel. Real patterns are all
                   below 19 and pass untouched. */
                uint8_t *hooks[] = {&stored.press_mode, &stored.success_mode,
                    &stored.failure_mode, &stored.offline_mode, &stored.charge_mode,
                    &stored.charge_full_mode, &stored.sent_mode, &stored.pending_mode,
                    &stored.uncertain_mode, &stored.batt_low_mode, &stored.batt_critical_mode};
                for (unsigned i = 0; i < sizeof(hooks) / sizeof(hooks[0]); ++i)
                    if (*hooks[i] == AIR_LED_CUSTOM_BASE) *hooks[i] = AIR_LED_MODE_INHERIT;
            }
            if (stored.version < 7) {
                /* The power-phase hooks arrived with v7; keep every previous
                   behaviour by leaving them on the pinned sentinel. */
                stored.active_mode = AIR_LED_MODE_INHERIT;
                stored.idle_power_mode = AIR_LED_MODE_INHERIT;
                stored.sleep_mode = AIR_LED_MODE_INHERIT;
            }
            if (stored.version < 8)
                /* The first preset wave moved the effect library by 8: ids
                   19..42 became 27..50. The pinned sentinel (255) and
                   built-ins 0..18 pass untouched. */
                shift_library_modes(&stored, 19, 42, 8);
            if (stored.version < 9) {
                /* The battery tier hooks arrived with three appended fields,
                   and three more presets joined; the library moved again,
                   27..50 -> 30..53 (a v7 blob runs both steps). The new
                   tiers start dark. */
                shift_library_modes(&stored, 27, 50, 3);
                stored.batt_full_mode = AIR_LED_MODE_INHERIT;
                stored.batt_75_mode = AIR_LED_MODE_INHERIT;
                stored.batt_50_mode = AIR_LED_MODE_INHERIT;
            }
            if (stored.version < 10) {
                /* The tier gauge is the factory behaviour: flashing red counts
                   the level down 4/3/2/1. Tiers still on the sentinel get the
                   plan, and the legacy low-battery binding is superseded - the
                   one-shot crossing warning it belonged to was retired with
                   v9. Users rebind per tier in the UI. */
                if (stored.batt_full_mode == AIR_LED_MODE_INHERIT)
                    stored.batt_full_mode = AIR_LED_RED_QUAD;
                if (stored.batt_75_mode == AIR_LED_MODE_INHERIT)
                    stored.batt_75_mode = AIR_LED_RED_TRIPLE;
                if (stored.batt_50_mode == AIR_LED_MODE_INHERIT)
                    stored.batt_50_mode = AIR_LED_RED_DOUBLE;
                stored.batt_low_mode = AIR_LED_RED_BLINK;
            }
            if (stored.version < 11) {
                /* The new built-in uses id 30. Library slot contents stay at
                   fx00..fx23; all their bindings move by one. The first-board
                   dim-green standby becomes a short pulse with the SAME
                   timeout: 0 continues pulsing rather than turning off. */
                shift_library_modes(&stored, 30, 53, 1);
                if (stored.idle_mode == AIR_LED_DIM)
                    stored.idle_mode = AIR_LED_STANDBY_PULSE;
            }
            if (stored.version < 12) {
                /* The BLE-mode alternatives arrive on FOLLOW: BLE mode renders
                   the stored Wi-Fi bindings until a slot gets its own effect. */
                follow_all_bindings(&stored);
            }
            if (stored.version < 13)
                stored.batt_display_gesture = 0; /* the level is queried, never automatic */
            if (stored.version < 14 && stored.idle_mode == AIR_LED_STANDBY_PULSE) {
                /* Upgrade only the previous factory patrol. Explicit custom
                   patterns and mode-specific BLE overrides remain intact. */
                stored.idle_mode = AIR_LED_GREEN_BLINK;
                if (stored.ble_idle_mode == AIR_LED_MODE_FOLLOW)
                    stored.ble_idle_mode = AIR_LED_GREEN_DOUBLE;
            }
            if (stored.version < 15) {
                /* Default v15 Light Language: silent idle, Key 3 long press
                   queries battery level. Preserve custom non-default choices. */
                if (stored.idle_mode == AIR_LED_GREEN_BLINK)
                    stored.idle_mode = AIR_LED_OFF;
                if (stored.ble_idle_mode == AIR_LED_GREEN_DOUBLE)
                    stored.ble_idle_mode = AIR_LED_MODE_FOLLOW;
                if (stored.batt_display_gesture == 0)
                    stored.batt_display_gesture = 6;
            }
            if (stored.version == 1) {
                stored.profile = 0;
                stored.red_channel = stored.red_channel > 1 ? 0 : stored.red_channel;
                uint8_t *modes[] = {&stored.idle_mode, &stored.entity_on_mode, &stored.entity_off_mode};
                for (unsigned i = 0; i < 3; ++i)
                    if (!air_led_valid_mode(*modes[i]) || !air_led_pattern(*modes[i])->decorative) *modes[i] = AIR_LED_OFF;
            }
            stamp_version(&stored);
            if (valid_config(&stored)) s_config = stored;
        }
        nvs_close(handle);
    }
    ESP_LOGI(TAG, "LED policy loaded: version=%u wifi_idle=%u ble_idle=%u "
                  "wifi_offline=%u ble_offline=%u wifi_sleep=%u ble_sleep=%u "
                  "profile=%u idle_timeout=%lus",
             s_config.version, s_config.idle_mode, s_config.ble_idle_mode,
             s_config.offline_mode, s_config.ble_offline_mode,
             s_config.sleep_mode, s_config.ble_sleep_mode,
             s_config.profile, (unsigned long)s_config.idle_timeout_s);
    const gpio_num_t pins[2] = {AIR_GPIO_LED_A, AIR_GPIO_LED_B};
    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 4000,
        /* AUTO prefers APB on C3, which is not DFS compatible. The LED's
           NO_LIGHT_SLEEP lock protects visible frames, not APB frequency. */
        .clk_cfg = LEDC_USE_XTAL_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) return err;
    for (int i = 0; i < 2; ++i) {
        ledc_channel_config_t channel = {
            .gpio_num = pins[i],
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel = s_channels[i],
            .intr_type = LEDC_INTR_DISABLE,
            .timer_sel = LEDC_TIMER_0,
            .duty = 0,
            .hpoint = 0,
            .flags.output_invert = 1,
        };
        err = ledc_channel_config(&channel);
        if (err != ESP_OK) return err;
        err = gpio_set_drive_capability(pins[i], GPIO_DRIVE_CAP_2);
        if (err != ESP_OK) return err;
    }
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "led", &s_pm_lock) != ESP_OK) return ESP_FAIL;
    const esp_timer_create_args_t wake_timer = {.callback = led_wake, .name = "air_led"};
    err = esp_timer_create(&wake_timer, &s_wake_timer);
    if (err != ESP_OK) return err;
    s_batt_level = initial_battery_level;
    s_batt_notice_started = now_ms();
    return xTaskCreate(led_task, "air_led", 3072, NULL, 3, &s_led_task) == pdPASS ?
           ESP_OK : ESP_ERR_NO_MEM;
}

void air_led_get_config(air_led_config_t *out)
{
    if (!out) return;
    if (!s_lock) { memset(out, 0, sizeof(*out)); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_config;
    xSemaphoreGive(s_lock);
}

esp_err_t air_led_save_config(const air_led_config_t *config)
{
    if (!config || !s_lock) return ESP_ERR_INVALID_ARG;
    air_led_config_t normalized = *config;
    stamp_version(&normalized);
    config = &normalized;
    if (!valid_config(config)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airled", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, "settings", config, sizeof(*config));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_config = *config;
        s_entity_state = -1;
        air_idle_reset(&s_idle, now_ms());
        xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
    }
    return err;
}

void air_led_levels(uint8_t out[2])
{
    if (!out) return;
    out[0] = s_levels[0];
    out[1] = s_levels[1];
}

void air_led_runtime(air_led_runtime_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_runtime;
    xSemaphoreGive(s_lock);
    out->ticks = xTaskGetTickCount();
    out->task_state = eTaskGetState(s_led_task);
    out->stack_free = uxTaskGetStackHighWaterMark(s_led_task);
    for (int i = 0; i < 2; ++i)
        out->duty[i] = ledc_get_duty(LEDC_LOW_SPEED_MODE, s_channels[i]);
}

/* Diagnostic: the first lit frame colour of a mode's EFFECTIVE curve
   (user override > library > built-in). False when the mode renders dark. */
bool air_led_mode_truth(int mode, uint16_t *red, uint16_t *green, bool *overridden)
{
    air_led_pattern_t scratch;
    const air_led_pattern_t *pattern = resolve_pattern(mode, &scratch);
    if (!pattern || !pattern->count) return false;
    unsigned frame = 0;
    while (frame + 1 < pattern->count && !pattern->frames[frame].red &&
           !pattern->frames[frame].green) ++frame;
    if (red) *red = pattern->frames[frame].red;
    if (green) *green = pattern->frames[frame].green;
    if (overridden) *overridden = air_led_valid_mode(mode) && s_override[mode].count > 0;
    return true;
}

bool air_led_busy(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = s_feedback.pending;
    xSemaphoreGive(s_lock);
    return busy;
}

uint32_t air_led_begin(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t id = air_led_feedback_begin(&s_feedback, now_ms());
    air_idle_reset(&s_idle, now_ms());
    s_preview = s_manual_preview = false;
    s_gauge = false;
    xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
    return id;
}
void air_led_wait(uint32_t id)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    air_led_feedback_wait(&s_feedback, id, now_ms());
    xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
}
void air_led_finish(uint32_t id, air_led_result_t result)
{
    static const int modes[] = {AIR_LED_SENT, AIR_LED_CONFIRMED, AIR_LED_UNCERTAIN, AIR_LED_FAILED};
    if (!s_lock || (unsigned)result >= sizeof(modes) / sizeof(modes[0])) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t now = now_ms();
    bool finished = air_led_feedback_finish(&s_feedback, id, modes[result], now);
    /* No background periodic low-battery flash (would block Deep Sleep).
       When discharging at <= 20%, append a single battery-tier flash right
       after the action feedback finishes. */
    if (finished && s_batt_level == AIR_BATT_LEVEL_LOW &&
        s_charge_state == AIR_LED_CHARGE_IDLE && s_batt_percent >= 0) {
        uint8_t selected = s_batt_percent < 25
            ? bound_mode(s_config.batt_low_mode, s_config.ble_batt_low_mode)
            : s_batt_percent < 50 ? bound_mode(s_config.batt_50_mode, s_config.ble_batt_50_mode)
            : s_batt_percent < 75 ? bound_mode(s_config.batt_75_mode, s_config.ble_batt_75_mode)
            : bound_mode(s_config.batt_full_mode, s_config.ble_batt_full_mode);
        int tier = air_led_battery_gauge_mode(s_batt_percent, selected);
        if (tier >= 0 && air_led_mode_valid(tier)) {
            s_overlay = (air_led_mode_t)tier;
            s_overlay_started = s_feedback.overlay_until + 180u;
            s_overlay_until = s_overlay_started + air_led_mode_duration(tier);
            s_preview = s_manual_preview = false;
            s_gauge = true;
        }
    }
    xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
}

/* One cycle of the tier matched by the on-demand query gesture. Unbound
   NVS tiers use their built-in red flash counts; a valid custom binding
   overrides them. An unavailable SOC still reports no display. */
bool air_led_show_battery_level(void)
{
    if (!s_lock || s_batt_percent < 0) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t selected = s_batt_percent < 25
        ? bound_mode(s_config.batt_low_mode, s_config.ble_batt_low_mode)
        : s_batt_percent < 50 ? bound_mode(s_config.batt_50_mode, s_config.ble_batt_50_mode)
        : s_batt_percent < 75 ? bound_mode(s_config.batt_75_mode, s_config.ble_batt_75_mode)
        : bound_mode(s_config.batt_full_mode, s_config.ble_batt_full_mode);
    int tier = air_led_battery_gauge_mode(s_batt_percent, selected);
    if (tier < 0 || !air_led_mode_valid(tier)) {
        xSemaphoreGive(s_lock);
        return false;
    }
    uint32_t now = now_ms();
    s_overlay = (air_led_mode_t)tier;
    s_overlay_started = now;
    s_overlay_until = now + air_led_mode_duration(tier);
    /* A query is consumed rather than sent; command feedback must not eat
       the beginning of this one-shot display. */
    s_feedback.pending = false;
    s_feedback.overlay_active = false;
    s_preview = s_manual_preview = false;
    s_gauge = true;
    xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
    return true;
}

/* True when (key, gesture) is the configured battery level query. */
bool air_led_battery_query(int key, int gesture)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t cfg = s_config.batt_display_gesture;
    xSemaphoreGive(s_lock);
    if (!cfg) return false;
    return key == (int)((cfg - 1) / 2) && gesture == ((cfg - 1) % 2 ? AIR_KEY_LONG : AIR_KEY_DOUBLE);
}
void air_led_hold(bool active)
{
    /* Hold progress glow intentionally disabled for cleaner 3-layer Light Language. */
    (void)active;
}
void air_led_set_setup(bool active)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = s_feedback.setup != active;
    s_feedback.setup = active;
    xSemaphoreGive(s_lock);
    if (changed) ESP_LOGI(TAG, "setup LED %s", active ? "active" : "cleared");
    if (changed && s_led_task) xTaskNotifyGive(s_led_task);
}
void air_led_set_discovery(bool active)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = s_feedback.discovery != active;
    s_feedback.discovery = active;
    xSemaphoreGive(s_lock);
    if (changed) ESP_LOGI(TAG, "discovery LED %s", active ? "active" : "cleared");
    if (changed && s_led_task) xTaskNotifyGive(s_led_task);
}
void air_led_setup_result(bool success)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_feedback.hold = false;
    air_led_feedback_finish(&s_feedback, s_feedback.generation,
        success ? AIR_LED_SENT : AIR_LED_FAILED, now_ms());
    xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
}

void air_led_set_wifi_state(int state)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool connecting = state == 1;
    bool changed = s_wifi_connecting != connecting;
    s_wifi_connecting = connecting;
    xSemaphoreGive(s_lock);
    if (changed) ESP_LOGI(TAG, "Wi-Fi offline LED hook: %s", connecting ? "active" : "cleared");
    if (changed && s_led_task) xTaskNotifyGive(s_led_task);
}

void air_led_set_radio_mode(bool ble)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = s_radio_ble != ble;
    s_radio_ble = ble;
    xSemaphoreGive(s_lock);
    if (changed) ESP_LOGI(TAG, "radio LED profile: %s", ble ? "BLE" : "Wi-Fi");
    if (changed && s_led_task) xTaskNotifyGive(s_led_task);
}

void air_led_set_entity_state(int state)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_entity_state = state < 0 ? -1 : state > 0 ? 1 : 0;
    xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
}

int air_led_entity_state(void)
{
    if (!s_lock) return -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int state = s_entity_state;
    xSemaphoreGive(s_lock);
    return state;
}

void air_led_set_charge_state(air_led_charge_t state)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = s_charge_state != state;
    s_charge_state = state;
    xSemaphoreGive(s_lock);
    if (changed && s_led_task) xTaskNotifyGive(s_led_task);
}

void air_led_set_sleeping(bool sleeping)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = s_sleeping != sleeping;
    s_sleeping = sleeping;
    if (!sleeping) air_idle_reset(&s_idle, now_ms());
    xSemaphoreGive(s_lock);
    if (changed) ESP_LOGI(TAG, "Wi-Fi state for LED: %s", sleeping ? "OFF" : "ON");
    if (s_led_task) xTaskNotifyGive(s_led_task);
}

void air_led_set_power_active(bool active)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = s_power_active != active;
    s_power_active = active;
    xSemaphoreGive(s_lock);
    if (changed && s_led_task) xTaskNotifyGive(s_led_task);
}

void air_led_set_battery(int percent, air_batt_level_t level)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = s_batt_level != level || s_batt_percent != percent;
    if (s_batt_level != level) s_batt_notice_started = now_ms();
    s_batt_level = level;
    s_batt_percent = percent;
    xSemaphoreGive(s_lock);
    if (changed && s_led_task) xTaskNotifyGive(s_led_task);
}

uint32_t air_led_preview(air_led_mode_t mode, uint8_t a, uint8_t b,
                     uint8_t red_channel, uint8_t profile, uint32_t duration_ms, uint32_t elapsed_ms,
                     uint8_t idle_brightness)
{
    if (!s_lock || !air_led_mode_valid(mode) || a > 100 || b > 100 || red_channel > 1 || profile > 2 || idle_brightness > 100) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_preview_config = s_config;
    s_preview_config.channel_a = a;
    s_preview_config.channel_b = b;
    s_preview_config.red_channel = red_channel;
    s_preview_config.profile = profile;
    s_preview_config.idle_brightness = idle_brightness;
    s_overlay = mode;
    uint32_t now = now_ms();
    s_overlay_started = now - elapsed_ms;
    s_overlay_until = now + duration_ms;
    s_preview = true;
    s_manual_preview = false;
    if (++s_preview_id == 0) ++s_preview_id;
    uint32_t id = s_preview_id;
    xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
    return id;
}

bool air_led_renew_preview(uint32_t id)
{
    if (!s_lock || !id) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t now = now_ms();
    bool valid = s_preview && !s_manual_preview && s_preview_id == id &&
        (int32_t)(s_overlay_until - now) > 0 && air_led_mode_loops((int)s_overlay);
    if (valid) s_overlay_until = now + 15000;
    xSemaphoreGive(s_lock);
    return valid;
}

void air_led_manual(uint8_t a, uint8_t b, uint32_t duration_ms)
{
    if (!s_lock || a > 100 || b > 100) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_manual[0] = a;
    s_manual[1] = b;
    s_overlay = AIR_LED_SOLID;
    s_overlay_started = now_ms();
    s_overlay_until = s_overlay_started + duration_ms;
    s_preview = true;
    s_manual_preview = true;
    xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
}

void air_led_cancel_preview(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_overlay_until = 0;
    s_preview = false;
    s_manual_preview = false;
    s_gauge = false;
    xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
}

static esp_err_t store_effect(const char *prefix, int index, const air_led_custom_t *effect)
{
    char key[6];
    snprintf(key, sizeof(key), "%s%02d", prefix, index);
    nvs_handle_t handle;
    esp_err_t err = nvs_open("airled", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    if (effect->count) {
        err = nvs_set_blob(handle, key, effect, sizeof(*effect));
    } else {
        err = nvs_erase_key(handle, key);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK; /* already at factory */
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

bool air_led_library_get(int slot, air_led_custom_t *out)
{
    if (!out || slot < 0 || slot >= AIR_LED_LIBRARY_MAX) return false;
    if (!s_lock) { memset(out, 0, sizeof(*out)); return false; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_library[slot];
    xSemaphoreGive(s_lock);
    return s_library[slot].count > 0;
}

esp_err_t air_led_library_save(int slot, const air_led_custom_t *effect)
{
    if (!effect || slot < 0 || slot >= AIR_LED_LIBRARY_MAX || !s_lock ||
        !custom_effect_valid(effect)) return ESP_ERR_INVALID_ARG;
    esp_err_t err = store_effect("fx", slot, effect);
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_library[slot] = *effect;
        xSemaphoreGive(s_lock);
        if (s_led_task) xTaskNotifyGive(s_led_task);
    }
    return err;
}

bool air_led_override_get(int builtin_mode, air_led_custom_t *out)
{
    if (!out || !air_led_valid_mode(builtin_mode)) return false;
    if (!s_lock) { memset(out, 0, sizeof(*out)); return false; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_override[builtin_mode];
    xSemaphoreGive(s_lock);
    return s_override[builtin_mode].count > 0;
}

esp_err_t air_led_override_set(int builtin_mode, const air_led_custom_t *effect)
{
    if (!effect || !air_led_valid_mode(builtin_mode) || !s_lock ||
        (effect->count && (effect->loop > 1 || !frames_valid(effect->count, effect->frames))))
        return ESP_ERR_INVALID_ARG;
    air_led_custom_t stored = *effect;
    stored.name[0] = 0;
    esp_err_t err = store_effect("ov", (int)builtin_mode, &stored);
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_override[builtin_mode] = stored;
        xSemaphoreGive(s_lock);
        if (s_led_task) xTaskNotifyGive(s_led_task);
    }
    return err;
}

bool air_led_override_active(int builtin_mode)
{
    if (!s_lock || !air_led_valid_mode(builtin_mode)) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_override[builtin_mode].count > 0;
    xSemaphoreGive(s_lock);
    return active;
}

int air_led_custom_find(const char *keyword)
{
    if (!keyword || !keyword[0]) return -1;
    if (!s_lock) return -1;
    int found = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < AIR_LED_LIBRARY_MAX && found < 0; ++i)
        if (s_library[i].count && !strcmp(s_library[i].name, keyword)) found = i;
    xSemaphoreGive(s_lock);
    return found;
}

void air_led_play_custom(int slot, uint32_t duration_ms)
{
    if (slot < 0 || slot >= AIR_LED_LIBRARY_MAX || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const air_led_custom_t *effect = &s_library[slot];
    if (!effect->count) { xSemaphoreGive(s_lock); return; }
    air_led_pattern_t scratch = {.count = effect->count, .loop = effect->loop,
                                 .decorative = effect->loop};
    memcpy(scratch.frames, effect->frames, sizeof(scratch.frames));
    uint32_t default_ms = air_led_pattern_duration(&scratch);
    if (!duration_ms || duration_ms > PLAY_CAP_MS) duration_ms = default_ms > PLAY_CAP_MS ? PLAY_CAP_MS : default_ms;
    uint32_t now = now_ms();
    s_feedback.overlay_active = true;
    s_feedback.overlay = AIR_LED_CUSTOM_BASE + slot;
    s_feedback.overlay_started = now;
    s_feedback.overlay_until = now + duration_ms;
    xSemaphoreGive(s_lock);
    if (s_led_task) xTaskNotifyGive(s_led_task);
}
