# 更新日志（Changelog）

[English](./CHANGELOG.md) | **简体中文**

本文件记录 **Luma Air**（固件、硬件、外壳与配套工具）的所有重要变更，格式遵循 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)。

## [v1.0.5] - 2026-12-28

> **⚠️ 重要提示：本版本无法通过 Wi-Fi / 局域网 OTA 升级，必须通过 USB 刷写一次**
>
> 由于 `v1.0.5` 将 Flash 分区表从 **schema v2 升级至 v3**（新增 `0x3A0000` 处的 128 KiB `airevt` 黑匣子事件日志分区与 `0x3C0000` 处的 64 KiB `coredump` 崩溃转储分区），而 Wi-Fi OTA 仅改写非活动 App 分区槽、无法更新 `0x8000` 分区表，因此从 `v1.0.4` 及更早版本升级时**必须通过 USB 刷写一次**。
> 使用 `.\flash.ps1`、`./flash.sh` 或 Chrome 网页刷机（**“更新固件（保留配置）”**模式）会同步写入 `0x8000`（`partition-table.bin`）、`0x10000`（`ota_data_initial.bin`）和 `0x20000`（`luma_air.bin`），**完整保留 `0x9000`（`nvs`）和 `0x380000`（`airlog`）**。完成此次 USB 分区表升级后，后续同 schema 版本可恢复正常 Wi-Fi OTA。

### 新增
- **独立黑匣子事件日志分区（`airevt`，128 KiB @ `0x3A0000`）**：
  - 新增 `air_evtlog` 磨损均衡 Flash 环形日志（32 扇区 × 63 条/扇区 = **至少留存 1,953 条 64 字节事件**，零堆常驻表，扇区头 CRC32 + 单条 CRC16 校验）。
  - 跨深睡单调递增 `trace_id`（`RTC_DATA_ATTR`），完整串联 `BOOT/WAKE` → `KEY`（入队 / 精确丢弃原因） → `ACTION`（路由、HTTP 状态码、业务 code、各阶段耗时、token 刷新标记、最终灯效结果） → `NET`（Wi-Fi 连接耗时/信道/RSSI、断连原因、网关探测失败、授时来源） → `SLEEP`。
  - 防御式解析与清洗：所有远端返回均存入强类型数值字段，`detail[32]`（31 字符）强制清洗为安全可打印 ASCII（过滤控制字符、逗号、引号、反斜杠），超长安全截断，永不记录任何 Token/密码；高频网络/MQTT 故障具备 60 s 防刷屏去重。
- **原生 ESP-IDF Flash CoreDump 分区（`coredump`，64 KiB @ `0x3C0000`）**：
  - 开启崩溃/看门狗自动写入 ELF CoreDump 至 Flash（`CRC32` 启动校验，`ESP_COREDUMP_LOGS=n` 节省 DRAM，`MAX_TASKS_NUM=24`）；开机存在转储时写入 `BOOT/COREDUMP` 错误事件并在 `STATUS` 和 `/api/events.json` 中暴露 `coredump=1`。
- **USB 与局域网黑匣子导出接口**：
  - USB 串口新增 `EVENTS` / `EVENTS <N>` / `EVENTS ALL`（`AIREVT:BEGIN ... AIREVT:END`）。
  - 局域网 HTTP 新增 `GET /api/events.csv?limit=N` 与 `GET /api/events.json?limit=N`。
  - `firmware/tools/air_manager.py` 新增 `events --port <COMx> --limit <N>` 子命令。
- **4 层高可用时钟授时**：
  - SNTP 从单一 `pool.ntp.org` 升级为国内 3 路多活（`ntp.aliyun.com`、`ntp.tencent.com`、`cn.pool.ntp.org`）并关闭启动随机延迟（遥控与网关模式同步生效）。
  - 统一 HTTP `Date` 响应头授时（`air_network_sync_clock_from_http_date()` 调用 `settimeofday()`），由米家 / HA 请求顺手同步；若 `GOT_IP` 后 3 s 内 SNTP 仍未成功，自动发送轻量明文 `HEAD http://connect.rom.miui.com/generate_204` 兜底（穿透 UDP/123 拦截）。

### 变更
- **分区表 Schema 升至 v3（`AIR_PARTITION_SCHEMA_VERSION = 3`）**：
  - 原地保留 `nvs`（`0x9000`）与 `airlog`（`0x380000`），升级分区表不丢失原有配网、米家/HA 凭证、灯光设置及电池历史。
  - 恢复出厂（`air_product_resume_factory_reset`）同步擦除 `airevt` 与 `airlog`。
- **米家云端执行可靠性增强（`air_mijia.c`）**：
  - 将脆弱的 `strstr(raw, "\"code\":")` 替换为严格 `cJSON` 对象/数值校验。
  - `NewRunScene` 显式检查 `result` 字段（`result: false` 或嵌套非零 `result.code` 判定为失败，不再误判绿灯 `CONFIRMED`）。
  - `wake_key_worker` 对 `AIR_ROUTE_MIJIA` 不再阻塞等待 SNTP 对表，由米家 HTTP `Date` 头与 3 路 SNTP 并行授时。

### 移除
- 移除早期未统一固件遗留的死文件 `firmware/main/air_wifi_only.c`，并将 `sdkconfig.defaults` 中已废弃的 `CONFIG_SW_COEXIST_ENABLE` 替换为 `CONFIG_ESP_COEX_SW_COEXIST_ENABLE`。

### 保持不变
- 未修改任何用户灯光亮度、通道增益或光语配置。

---

## [v1.0.4] - 2026-12-27

### 修复
- 修复 `1.0.3` 60 秒 Idle Deep Sleep 定时器误判插 USB 死循环：`CONFIG_FREERTOS_HZ=100` 将 `pdMS_TO_TICKS(5)` 截断为 `0` tick，而 ESP-IDF `usb_serial_jtag_is_connected()` 开机默认为 `true`（`5961dde`）。
- 修复 `air_battery_quick_sample_mv()` 的 0-tick ADC 稳定延时，并在重入 Deep Sleep 前恢复按键 GPIO 输入配置以防吞键。

---

## [v1.0.3] - 2026-12-26

### 新增
- 新增 128 KiB 独立 `airlog` Flash 环形诊断分区（`0x380000`，容量 3,937 条）与深睡每小时低功耗电量记录（`f457bf7`）。
- 固化出厂三键系统手势与三层光语（`LED_CONFIG_VERSION 15`）、跨深睡 SOC 恢复、插 USB 自动满速模式，以及 `/api/led/runtime` 的 `event_seq` 灯效锁存。

---

## [v1.0.2] - 2026-12-17

### 新增
- 事件驱动电池待机主循环、BLE 自主常驻广播、HA/米家 Worker 按需懒启动、RTC 缓存单信道 Wi-Fi 快连与三键 GPIO Idle Deep Sleep（`d59695d`）。

---

## [v1.0.1] - 2026-12-17

### 新增
- BLE 厂商载荷 Byte `[9]` 灯效遥测、2.5 s 待机广播间隔与更快 Wi-Fi 唤醒（`5f44dbb`）。
