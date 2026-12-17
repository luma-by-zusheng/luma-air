#pragma once
/* Private service UUIDs, little-endian NimBLE representation.
   The control service carries transport state only: one short request, one
   short reply. Configuration lives on the Wi-Fi management surface. */
#define LUMA_CONFIG_UUID_BYTES 0x91,0x8c,0x62,0x42,0x35,0x85,0x4a,0xb1,0xa1,0x45,0x51,0x5d,0x00,0x01,0x8a,0x7c
#define LUMA_REQUEST_UUID_BYTES 0x91,0x8c,0x62,0x42,0x35,0x85,0x4a,0xb1,0xa1,0x45,0x51,0x5d,0x01,0x01,0x8a,0x7c
#define LUMA_REPLY_UUID_BYTES 0x91,0x8c,0x62,0x42,0x35,0x85,0x4a,0xb1,0xa1,0x45,0x51,0x5d,0x02,0x01,0x8a,0x7c
#define LUMA_CONFIG_MAX 64
#define LUMA_AIR_MAX 16

/* Telemetry advertisement: manufacturer specific data, protocol v1. Fits beside
   the flags and the "LAxxxxxx" name in a 31-byte legacy advertisement. Layout
   after the 2-byte company id:
     [0] version        LUMA_TELEMETRY_VERSION
     [1] battery        percent 0..100, 0xFF when unknown
     [2] mode           LUMA_MODE_*
     [3] wifi           LUMA_WIFI_*
     [4..7] IPv4        network order, zero unless wifi is LUMA_WIFI_READY
     [8] flags          LUMA_TELEMETRY_FLAG_*
     [9] led_mode       visible LED pattern id (0=off, 1..255=active pattern/charger mode)
   The company id is a placeholder in the unassigned range: this advertisement
   is read by our own gateway, not by third-party scanners. */
#define LUMA_TELEMETRY_COMPANY_ID 0xFFFFu
#define LUMA_TELEMETRY_VERSION 1
#define LUMA_TELEMETRY_BYTES 10
#define LUMA_MODE_LOW_POWER 0
#define LUMA_MODE_FULL_WIFI 1
#define LUMA_WIFI_OFF 0
#define LUMA_WIFI_CONNECTING 1
#define LUMA_WIFI_READY 2
#define LUMA_TELEMETRY_FLAG_CHARGING 0x01
#define LUMA_TELEMETRY_FLAG_USB 0x02
#define LUMA_TELEMETRY_FLAG_LOCKED 0x04
