#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "air_led_pattern.h"

typedef enum { AIR_LED_RESULT_SENT, AIR_LED_RESULT_CONFIRMED,
               AIR_LED_RESULT_UNCERTAIN, AIR_LED_RESULT_FAILED } air_led_result_t;

typedef struct {
    uint8_t version;
    uint8_t idle_mode;
    uint8_t press_mode;   // one-shot on key press; INHERIT = AIR_LED_TAP
    uint8_t success_mode; // one-shot when a command confirmed; INHERIT = AIR_LED_CONFIRMED
    uint8_t failure_mode; // one-shot when a command failed; INHERIT = AIR_LED_FAILED
    uint8_t offline_mode; // persistent while Wi-Fi is managed but down; INHERIT = dark
    uint8_t entity_on_mode;
    uint8_t entity_off_mode;
    uint8_t channel_a;
    uint8_t channel_b;
    uint8_t red_channel; // 0=A, 1=B, 2=unknown
    char entity_id[97];
    uint8_t profile; // 0 standard, 1 night, 2 minimal; appended for v1 migration
    uint8_t idle_brightness;
    uint32_t idle_timeout_s; // default 30; 0 explicitly keeps patrol running indefinitely
    /* Charger indication, appended for the v4 migration and inert since v14:
       the charger now owns the red die outright (one flash per quarter of the
       state of charge, solid once the cycle terminated), so nothing reads these
       two. They stay in the layout, and the settings API keeps accepting them,
       because stored blobs and older pages still carry them; a value here
       changes nothing on the bar. */
    uint8_t charge_mode;      // inert
    uint8_t charge_full_mode; // inert
    /* Event hooks, appended for the v5 migration. INHERIT keeps the built-in
       lamp for the event; any real pattern replaces it. For the battery hooks
       a real pattern is also shown persistently while the condition holds,
       where the built-in only flashes once on the transition. */
    uint8_t sent_mode;         // command queued, not yet confirmed
    uint8_t pending_mode;      // command in flight ("executing")
    uint8_t uncertain_mode;    // gave up waiting for the result
    uint8_t batt_low_mode;     // since v9: the percent < 25 battery tier
    uint8_t batt_critical_mode; // legacy binding retained in saved configurations
    uint8_t batt_low_percent;  // legacy LED-side threshold, inert since v9 (kept 5..40)
    /* Power-phase hooks, appended for the v7 migration. INHERIT keeps the
       previous behaviour: active and idle leave the decorative light alone,
       sleeping stays dark. A bound pattern shows persistently while that
       phase holds; the sleep lamp also keeps the LED clock alive, which
       measurably costs standby power, so binding one there is deliberate. */
    uint8_t active_mode;      // grace window right after any interaction
    uint8_t idle_power_mode;  // idle phase; shares the decorative light timeout
    uint8_t sleep_mode;       // radio suspended, waiting for a key
    /* Battery tier hooks, appended for the v9 migration. They are displayed
       only when the user explicitly queries battery level. INHERIT selects the
       built-in red 1/2/3/4-flash gauge; a real binding overrides that tier.
       This does not change failure-feedback or charging LED behaviour. */
    uint8_t batt_full_mode; // percent <= 100: always matches on battery
    uint8_t batt_75_mode;   // percent < 75
    uint8_t batt_50_mode;   // percent < 50
    /* batt_low_mode is the < 25 percent query tier. The legacy critical
       binding stays in the blob for older builds. */
    /* BLE-mode alternatives, appended for the v12 migration. The device runs
       either the Wi-Fi stack or the BLE stack (exclusive radio modes), and
       every binding above can take a different effect while BLE runs. Each
       ble_* slot holds FOLLOW ("same as the Wi-Fi binding", the factory
       state), INHERIT, or a real mode id; the fields that are not bindings
       (channels, red_channel, profile, brightness, entity) stay shared. */
    uint8_t ble_idle_mode;
    uint8_t ble_press_mode;
    uint8_t ble_success_mode;
    uint8_t ble_failure_mode;
    uint8_t ble_offline_mode;
    uint8_t ble_entity_on_mode;
    uint8_t ble_entity_off_mode;
    uint8_t ble_charge_mode;
    uint8_t ble_charge_full_mode;
    uint8_t ble_sent_mode;
    uint8_t ble_pending_mode;
    uint8_t ble_uncertain_mode;
    uint8_t ble_batt_low_mode;
    uint8_t ble_batt_critical_mode;
    uint8_t ble_active_mode;
    uint8_t ble_idle_power_mode;
    uint8_t ble_sleep_mode;
    uint8_t ble_batt_full_mode;
    uint8_t ble_batt_75_mode;
    uint8_t ble_batt_50_mode;
    /* Battery level query gesture, appended for the v13 migration: 0 = off,
       1..6 = key 1..3 with double-press (odd) or long-press (even offset).
       The matched tier plays ONCE on the gesture and the gesture is consumed
       by the device - the level is never shown automatically. Unbound tiers
       use the built-in red 1/2/3/4-flash pattern. */
    uint8_t batt_display_gesture;
} air_led_config_t;

/* Stored in the configurable hooks to mean "keep the built-in lamp for this
   event". Pinned to the top of the uint8_t range instead of "one past the last
   mode id", so adding modes (user-programmed effects) can never collide with
   it and drift stored configs again; the v6 migration remaps the v5 sentinel
   (19) stored in older blobs. */
#define AIR_LED_MODE_INHERIT UINT8_MAX

/* Stored in a ble_* slot to mean "render the Wi-Fi binding for this hook".
   Pinned one below INHERIT for the same collision reason: user-programmed
   effect ids can never reach the top of the uint8_t range. */
#define AIR_LED_MODE_FOLLOW (UINT8_MAX - 1)

/* User-programmed effects ("light programming"). Two stores:
   - a library of named effects occupying the pattern ids right after the
     built-ins, addressable everywhere a mode is;
   - per-builtin overrides: editing a built-in replaces its curve while the
     id, name and role stay the same; erasing the override restores the
     factory curve ("reset to default").
   A mode loops exactly when it renders as a loop, and looping is also what
   makes it eligible as a persistent lamp (the untouched built-in table
   already satisfies decorative == loop). */
#define AIR_LED_CUSTOM_BASE AIR_LED_MODE_COUNT
#define AIR_LED_LIBRARY_MAX 24
#define AIR_LED_CUSTOM_FRAMES 8
#define AIR_LED_CUSTOM_NAME_LEN 32

typedef struct {
    char name[AIR_LED_CUSTOM_NAME_LEN]; /* keyword, exact-match key for /api/led/play */
    uint8_t loop;                       /* 0 one-shot, 1 loop */
    uint8_t count;                      /* keyframes, 0 marks an empty slot */
    air_led_frame_t frames[AIR_LED_CUSTOM_FRAMES]; /* frames[0].ms is 0, times strictly ascending */
} air_led_custom_t;

typedef enum {
    AIR_LED_CHARGE_UNKNOWN = -1, /* no pack, or the charger pins say nothing */
    AIR_LED_CHARGE_IDLE = 0,     /* on battery power */
    AIR_LED_CHARGE_ACTIVE = 1,   /* /CHRG low */
    AIR_LED_CHARGE_FULL = 2,     /* /STDBY low: cycle terminated */
} air_led_charge_t;

esp_err_t air_led_start(air_batt_level_t initial_battery_level);
void air_led_get_config(air_led_config_t *out);
esp_err_t air_led_save_config(const air_led_config_t *config);
bool air_led_valid_mode(int mode); /* built-in ids only */
bool air_led_valid_charge_mode(int mode);
/* Mode helpers that also resolve user-programmed effects; use these instead of
   air_led_pattern()/air_led_valid_mode() anywhere a stored mode id is handled. */
bool air_led_mode_valid(int mode);       /* built-in, or a configured custom slot */
bool air_led_mode_decorative(int mode);  /* custom: loops */
bool air_led_mode_loops(int mode);
uint32_t air_led_mode_duration(int mode);
void air_led_levels(uint8_t out[2]);
/* Read-only runtime evidence; does not renew the activity window. */
typedef struct {
    uint32_t frames, frame_ms, elapsed_ms, wait_ms, lit_frames, last_lit_ms;
    uint32_t ticks, stack_free, duty[2];
    /* mode is the bound lamp's mode (the yellow-green die while the charger
       runs); red_mode is the mode the charger drove on the red die, or -1 when
       the bound lamp kept that die too. */
    int mode, red_mode, task_state;
    bool sleeping, power_locked;
    uint32_t event_seq;
    int event_mode;
} air_led_runtime_t;
void air_led_runtime(air_led_runtime_t *out);
/* Diagnostic: the first lit frame colour of a mode's EFFECTIVE curve
   (user override > library > built-in) and whether an override bends it.
   False when the mode renders dark. */
bool air_led_mode_truth(int mode, uint16_t *red, uint16_t *green, bool *overridden);
uint32_t air_led_begin(void);
/* An accepted action is still waiting for transport or delivery feedback. */
bool air_led_busy(void);
void air_led_wait(uint32_t interaction);
void air_led_finish(uint32_t interaction, air_led_result_t result);
/* On-demand battery display: one cycle of the tier the current estimate
   matches, whatever the charge state. Wired to the gesture configured in
   batt_display_gesture; the module never plays it automatically. False when
   there was nothing to show (no estimate yet, or the matching tier is left at
   INHERIT), so the caller can report the press instead of losing it. */
bool air_led_show_battery_level(void);
/* True when (key, gesture) is the configured battery level query gesture. */
bool air_led_battery_query(int key, int gesture);
void air_led_hold(bool active);
void air_led_set_setup(bool active);
void air_led_set_discovery(bool active);
void air_led_setup_result(bool success);
/* Wi-Fi radio state: 0 nothing to show (BLE mode, no SSID, AP setup), 1 managed
   but down (booting, reconnecting), 2 connected. State 1 drives offline_mode. */
void air_led_set_wifi_state(int state);
/* Select which binding set renders: false = Wi-Fi mode, true = BLE mode.
   The radio mode is boot-constant, so call once during start-up; the BLE
   alternatives themselves live in the saved config (ble_* slots, FOLLOW
   defers to the Wi-Fi binding). */
void air_led_set_radio_mode(bool ble);
void air_led_set_entity_state(int state); // -1 unknown, 0 off, 1 on
void air_led_set_charge_state(air_led_charge_t state);
/* percent < 0 means unknown. Protection warnings are fixed red patterns;
   the estimate is used by the existing charge and query displays. */
void air_led_set_battery(int percent, air_batt_level_t level);
/* Power-phase signal from the main loop: true while the configured grace
   window after the last interaction holds, false once idle. Cheap, safe to
   call every housekeeping pass; the module reacts only on transitions. */
void air_led_set_power_active(bool active);
int air_led_entity_state(void);
uint32_t air_led_preview(air_led_mode_t mode, uint8_t a, uint8_t b,
                     uint8_t red_channel, uint8_t profile, uint32_t duration_ms, uint32_t elapsed_ms,
                     uint8_t idle_brightness);
void air_led_manual(uint8_t a, uint8_t b, uint32_t duration_ms);
void air_led_cancel_preview(void);
bool air_led_renew_preview(uint32_t id);
void air_led_set_sleeping(bool sleeping);
/* Light programming storage. Library slots are indexed 0..AIR_LED_LIBRARY_MAX-1
   and render as mode AIR_LED_CUSTOM_BASE+slot. Overrides are keyed by built-in
   mode id. Persistence: NVS namespace "airled", one key per effect
   ("fxNN" / "ovNN"), so edits rewrite one small entry instead of a big blob. */
bool air_led_library_get(int slot, air_led_custom_t *out); /* false when empty or out of range */
esp_err_t air_led_library_save(int slot, const air_led_custom_t *effect); /* count 0 clears */
bool air_led_override_get(int builtin_mode, air_led_custom_t *out); /* false when factory curve */
esp_err_t air_led_override_set(int builtin_mode, const air_led_custom_t *effect); /* count 0 resets */
bool air_led_override_active(int builtin_mode);
int air_led_custom_find(const char *keyword); /* library slot index or -1 */
/* Play a library effect as an overlay using the device's own channel gains.
   duration_ms 0 means one cycle for a loop, the run length for a one-shot;
   anything longer than 60 s is capped. */
void air_led_play_custom(int slot, uint32_t duration_ms);
