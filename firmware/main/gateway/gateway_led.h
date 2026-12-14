#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Status indication for the gateway board's plain LEDs.

   The MicroPython firmware this gateway replaced drove a "cruise" pulse from
   app/hw/led.py, so a healthy gateway was visibly alive. The ESP-IDF port never
   initialised a GPIO at all: the first article therefore looked dead while it
   was actually online, and the missing pin configuration was read as a hardware
   failure. This module restores a non-blocking indicator and can locate the LED
   pin on a board whose silkscreen is gone.

   Only pins 0, 1, 2, 3, 6, 7, 8, 9 and 10 are ever offered as candidates:
   GPIO4/5 are the SHT40 bus, GPIO11..17 are the in-package flash, GPIO18/19 are
   USB and GPIO20/21 are the console UART. */

#if GATEWAY_AIR_BOARD
#define GATEWAY_LED_CANDIDATE_COUNT 2
#else
#define GATEWAY_LED_CANDIDATE_COUNT 9
#endif

typedef enum {
    GATEWAY_LED_BOOT = 0,   /* three quick flashes after reset */
    GATEWAY_LED_WIFI_DOWN,  /* slow 1 s blink: no IP address yet */
    GATEWAY_LED_MQTT_DOWN,  /* double blink: Wi-Fi up, MQTT not connected */
    GATEWAY_LED_ONLINE,     /* 50 ms pulse every 1.5 s: the relay is usable */
} gateway_led_state_t;

void gateway_led_init(void);
void gateway_led_set_state(gateway_led_state_t state);
const char *gateway_led_state_name(void);
bool gateway_led_probing(void);
/* One short pulse for a relayed key press; the state pattern resumes by
   itself afterwards. */
void gateway_led_activity(void);
/* Current assignment. Returns the number of pins copied into out. */
size_t gateway_led_pins(uint8_t *out, size_t capacity, bool *active_low);
/* Safe candidate pins, in probe order. */
const uint8_t *gateway_led_candidates(size_t *count);
/* Apply a pin assignment; persist stores it in NVS so a board that can only be
   flashed over UART keeps the pin it was taught. An empty assignment turns the
   indicator off without disabling the module. */
bool gateway_led_configure(const uint8_t *pins, size_t count, bool active_low, bool persist);
/* Drive every safe candidate pin high and then low in turn, so the LED can be
   located by watching the board or the serial log. Transient by design. */
void gateway_led_probe(unsigned hold_ms);
