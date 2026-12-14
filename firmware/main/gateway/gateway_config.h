#pragma once
/* Unified Luma Air BLE Gateway compile-time constants.
 * Wi-Fi and MQTT credentials are loaded dynamically from NVS via air_config_t
 * instead of embedding static dev.local.json headers. */
#include "driver/gpio.h"
#include "board_pins.h"
#include "gateway_manager.h"

#ifndef GATEWAY_AIR_BOARD
#define GATEWAY_AIR_BOARD 1
#endif

#define GATEWAY_DEFAULT_AIR_COUNT 0u
static const gateway_air_t gateway_air_defaults[] __attribute__((unused)) = {{.address = {0}}};

#define GATEWAY_LEGACY_ID ""
#define GATEWAY_SDA 4
#define GATEWAY_SCL 5
#define GATEWAY_SHT_ADDRESS 0x44
#define GATEWAY_SENSOR_INTERVAL 60

/* Luma Air dual-color LED bar (GPIO0 = Red, GPIO1 = Yellow-Green) */
#define GATEWAY_LED_ENABLED 1
#define GATEWAY_LED_ACTIVE_LOW 0
#define GATEWAY_LED_AUTOPROBE 0
#define GATEWAY_LED_COUNT 1
static const uint8_t gateway_led_defaults[] __attribute__((unused)) = {AIR_GPIO_LED_B};
