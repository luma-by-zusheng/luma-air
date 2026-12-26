#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "air_battery_protection.h"

/* IDs 0..6 retain their meaning for stored decoration preferences. 19..29 are
   the single-lamp presets (breathe, one/two/three/four-flash and solid per
   die); 30 is the low-duty standby pulse. The effect library starts right
   after them (AIR_LED_CUSTOM_BASE). */
typedef enum {
    AIR_LED_OFF, AIR_LED_SOLID, AIR_LED_BREATHE, AIR_LED_FLOW,
    AIR_LED_BLINK, AIR_LED_WARNING, AIR_LED_FADE,
    AIR_LED_TAP, AIR_LED_SENT, AIR_LED_CONFIRMED, AIR_LED_UNCERTAIN,
    AIR_LED_FAILED, AIR_LED_PENDING, AIR_LED_SETUP, AIR_LED_HOLD,
    AIR_LED_PHASE, AIR_LED_ALTERNATE, AIR_LED_LONG_SHORT, AIR_LED_DIM,
    AIR_LED_RED_BREATHE, AIR_LED_RED_BLINK, AIR_LED_RED_DOUBLE, AIR_LED_RED_TRIPLE,
    AIR_LED_RED_QUAD, AIR_LED_RED_SOLID,
    AIR_LED_GREEN_BREATHE, AIR_LED_GREEN_BLINK, AIR_LED_GREEN_DOUBLE, AIR_LED_GREEN_TRIPLE,
    AIR_LED_GREEN_QUAD, AIR_LED_STANDBY_PULSE,
    AIR_LED_MODE_COUNT
} air_led_mode_t;
typedef struct { uint32_t ms; uint16_t red, green; } air_led_frame_t;
/* Built-in curves only; the NVS custom struct keeps its own (8) frame cap so
   stored effect blobs keep their size. The four-flash presets need 10. */
typedef struct { uint8_t count; bool loop, decorative; air_led_frame_t frames[10]; } air_led_pattern_t;
const air_led_pattern_t *air_led_pattern(int mode);
const air_led_pattern_t *air_led_discovery_pattern(void);
void air_led_sample(int mode, uint32_t elapsed, uint16_t out[2]);
void air_led_sample_pattern(const air_led_pattern_t *pattern, uint32_t elapsed, uint16_t out[2]);
uint32_t air_led_duration(int mode);
/* Query-only gauge: when a tier is unbound (INHERIT or FOLLOW), use the
   built-in red 1/2/3/4-flash effect. Explicit valid effects take priority. */
int air_led_battery_gauge_mode(int percent, int selected_mode);
int air_led_battery_notice(air_batt_level_t level, air_led_pattern_t *pattern);
uint32_t air_led_pattern_duration(const air_led_pattern_t *pattern);
/* Time until another sample can change the output. Constant segments can
   sleep until their next keyframe; ramps still use the normal frame cadence. */
uint32_t air_led_pattern_wait(const air_led_pattern_t *pattern, uint32_t elapsed,
                             uint32_t frame_ms);
/* Remaining real time to the sampled frame's deadline, including render cost
   and the 32-bit millisecond rollover. UINT32_MAX means no timed wake. */
uint32_t air_led_wait_remaining(uint32_t sampled_at, uint32_t wait_ms, uint32_t now);
