# Changelog

**English** | [简体中文](./CHANGELOG.zh-CN.md)

All notable changes to **Luma Air** (firmware, hardware, enclosure, and tools) are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [v1.0.5] - 2026-12-28

> **IMPORTANT — USB Flash Required (OTA Not Supported for This Upgrade)**
> Because `v1.0.5` updates the Flash partition table from **schema v2 → v3** (adding the 128 KiB `airevt` event log partition at `0x3A0000` and 64 KiB `coredump` partition at `0x3C0000`), upgrading from `v1.0.4` or earlier **cannot be performed via Wi-Fi / LAN OTA** (OTA only rewrites the inactive app slot and cannot rewrite the partition table at `0x8000`).
> You **must flash once via USB** using `.\flash.ps1` / `./flash.sh` or Chrome Web Serial (**"更新固件（保留配置）"**), which updates `0x8000` (`partition-table.bin`), `0x10000` (`ota_data_initial.bin`), and `0x20000` (`luma_air.bin`) while preserving `0x9000` (`nvs`) and `0x380000` (`airlog`) intact. Future releases on schema v3 can resume normal Wi-Fi OTA.

### Added
- **Dedicated Black-Box Event Log Partition (`airevt`, 128 KiB @ `0x3A0000`)**:
  - New `air_evtlog` raw Flash wear-leveled ring buffer (32 sectors × 63 records/sector = **1,953 guaranteed retained 64-byte events**, 0 bytes heap-resident table, CRC32 sector headers + CRC16 per-record integrity).
  - End-to-end `trace_id` correlation persisted across Deep Sleep (`RTC_DATA_ATTR`), linking `BOOT/WAKE` → `KEY` (queued / exact drop reason) → `ACTION` (route, HTTP status, API code, timing breakdown, token refresh flag, LED result played) → `NET` (Wi-Fi connect time/channel/RSSI, disconnect reason, probe failures, time sync source) → `SLEEP`.
  - Defensive parsing & sanitization: typed numeric status/error fields plus strictly bounded, printable-ASCII sanitized `detail[32]` (31 printable chars; strips control chars, commas, quotes, backslashes) so malformed or oversized remote responses can never overflow Flash or break CSV/JSON exports; zero credentials or tokens ever logged.
  - Anti-flood 60 s deduplication (`repeat_count`) for recurring network/MQTT faults.
- **Native ESP-IDF Flash CoreDump Partition (`coredump`, 64 KiB @ `0x3C0000`)**:
  - Enabled ELF CoreDump to Flash (`CRC32` verified on boot, `ESP_COREDUMP_LOGS=n` to preserve DRAM); boot records an `ERR` `BOOT/COREDUMP` event and exposes `coredump=1` in `STATUS` and `/api/events.json` when a crash dump is present.
- **USB & HTTP Black-Box Export Interfaces**:
  - USB serial commands: `EVENTS` / `EVENTS <N>` / `EVENTS ALL` (`AIREVT:BEGIN ... AIREVT:END`).
  - LAN HTTP endpoints: `GET /api/events.csv?limit=N` and `GET /api/events.json?limit=N`.
  - `firmware/tools/air_manager.py` adds `events --port <COMx> --limit <N>` subcommand.
- **4-Layer High-Availability Wall-Clock Sync**:
  - Upgraded SNTP from single `pool.ntp.org` to 3 servers (`ntp.aliyun.com`, `ntp.tencent.com`, `cn.pool.ntp.org`) with `CONFIG_LWIP_SNTP_STARTUP_DELAY=n` (applied to both Remote and Gateway modes).
  - Unified HTTP `Date` header system clock sync (`air_network_sync_clock_from_http_date()` calling `settimeofday()`) fed by Mijia & HA HTTP responses, plus a lightweight plaintext `HEAD http://connect.rom.miui.com/generate_204` fallback if SNTP does not complete within 3 s of `GOT_IP` (penetrates UDP/123 blocks).

### Changed
- **Partition Schema Bumped to v3 (`AIR_PARTITION_SCHEMA_VERSION = 3`)**:
  - Preserves `nvs` (`0x9000`) and `airlog` (`0x380000`) in-place so existing credentials, LED settings, and battery history survive partition-table updates untouched.
  - Factory reset (`air_product_resume_factory_reset`) now also erases `airevt` alongside `airlog`.
- **Mijia Cloud Execution Reliability (`air_mijia.c`)**:
  - Replaced fragile `strstr(raw, "\"code\":")` check on control responses with strict `cJSON` object/number validation.
  - `NewRunScene` now explicitly inspects the `result` field (`result: false` or nested non-zero `result.code` is treated as failure instead of false-positive green `CONFIRMED`).
  - `wake_key_worker` no longer blocks `AIR_ROUTE_MIJIA` on SNTP wall-clock readiness, since Mijia syncs time directly from HTTP `Date` headers while multi-server SNTP runs in parallel.

### Removed
- Removed obsolete, uncompiled `firmware/main/air_wifi_only.c` stub left over from pre-unified firmware and replaced deprecated `CONFIG_SW_COEXIST_ENABLE` with `CONFIG_ESP_COEX_SW_COEXIST_ENABLE` in `sdkconfig.defaults`.

### Preserved
- Zero changes to any user LED brightness, channel gain, or Light Language configuration.

---

## [v1.0.4] - 2026-12-27

### Fixed
- Fixed `1.0.3` 60-second Idle Deep Sleep USB false-wake loop caused by `pdMS_TO_TICKS(5)` truncating to `0` ticks at `CONFIG_FREERTOS_HZ=100` while ESP-IDF `usb_serial_jtag_is_connected()` defaults to `true` at boot (`5961dde`).
- Fixed `air_battery_quick_sample_mv()` 0-tick ADC settle delay and restored button GPIO configuration before re-entering Deep Sleep to avoid swallowing presses.

---

## [v1.0.3] - 2026-12-26

### Added
- Dedicated 128 KiB `airlog` Flash ring partition (`0x380000`, 3,937 samples) with hourly Deep Sleep battery logging (`f457bf7`).
- Fixed 3-key system gestures and 3-layer Light Language (`LED_CONFIG_VERSION 15`), cross-Deep-Sleep SOC restoration, automatic full-speed mode on USB power, and `event_seq` LED feedback latching.

---

## [v1.0.2] - 2026-12-17

### Added
- Event-driven battery standby, autonomous BLE advertising, lazy HA/Mijia workers, RTC-cached single-channel Wi-Fi fast reconnect, and 3-key GPIO Idle Deep Sleep (`d59695d`).

---

## [v1.0.1] - 2026-12-17

### Added
- BLE manufacturer payload Byte `[9]` LED telemetry, 2.5 s standby advertising interval, and faster Wi-Fi wake (`5f44dbb`).
