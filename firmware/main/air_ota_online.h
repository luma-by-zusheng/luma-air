#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdkconfig.h"

/* Optional HTTPS OTA manifest configuration for Luma Air.
 * Configure CONFIG_LUMA_OTA_MANIFEST_URL and CONFIG_LUMA_OTA_URL_PREFIX
 * in menuconfig if hosting your own OTA update server. */
#define AIR_OTA_PRODUCT_ID   "luma-air"
#define AIR_OTA_BOARD_ID     "rev1"
#define AIR_OTA_EDITION_ID   "wifi-product"
#define AIR_OTA_PROJECT_NAME "luma_air"
#define AIR_OTA_VERSION_PFX  "air-wifi-"
#define AIR_PARTITION_SCHEMA_VERSION 2u

#ifdef CONFIG_LUMA_OTA_URL_PREFIX
#define AIR_OTA_URL_PREFIX   CONFIG_LUMA_OTA_URL_PREFIX
#else
#define AIR_OTA_URL_PREFIX   ""
#endif

#ifdef CONFIG_LUMA_OTA_MANIFEST_URL
#define AIR_OTA_MANIFEST_URL CONFIG_LUMA_OTA_MANIFEST_URL
#else
#define AIR_OTA_MANIFEST_URL ""
#endif

typedef struct {
    char state[16];          /* idle | checking | downloading | verifying | rebooting | error */
    uint8_t progress;        /* 0..100 */
    uint32_t downloaded;
    uint32_t total;
    char target_version[32];
    char error[160];
    bool requires_usb;
    char usb_reason[160];
    char usb_url[256];
} air_ota_online_status_t;

typedef struct {
    bool ok;
    bool update_available;
    bool requires_usb;
    char current_version[32];
    char latest_version[32];
    char bin_url[256];
    char sha256[65];
    char notes[256];
    char usb_reason[160];
    char usb_url[256];
    uint32_t size;
    char error[160];
} air_ota_check_result_t;

uint8_t air_ota_partition_schema(void);
void air_ota_online_init(void);
bool air_ota_online_busy(void);
void air_ota_online_status(air_ota_online_status_t *out);

esp_err_t air_ota_online_check(air_ota_check_result_t *out);
esp_err_t air_ota_online_start(char *err_out, size_t err_cap);
