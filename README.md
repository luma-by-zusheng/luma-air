# Luma Air (Gen 1)

**三颗实体按键，把常用的灯光与智能家居场景留在手边。**
完整开源的一代 Luma Air Monorepo：包含 **PCB 原理图与生产文件**、**一体式 3D 打印外壳** 与 **统一 ESP-IDF 固件**（支持米家直连、Home Assistant、MQTT、局域网离线直控，并可一键切换为 Luma 蓝牙网关）。

![Luma Air 三色产品渲染](./assets/hero-finishes.webp)

---

## 核心特性

- **一体式三键工业设计**：`111.6 × 37.6 × 14.55 mm`，单 U 一体前壳 + 嵌入式对比色图标 + 半透明双色光窗 + 内嵌可拆后盖（4× M2.5×15 螺丝）。
- **低功耗双面 2 层 PCB**：ESP32-C3-WROOM-02-N4（4 MB Flash / 400 KB SRAM）、原生 USB-C（充电 + 串口调试/刷机）、TP4056 + 负载路径管理、900 mAh 锂聚合物电池、双色独立 LED（红 + 黄绿）。
- **多生态直连，一套固件通吃**：
  - **米家云端直连**：内置浏览器扫码登录，直接触发米家手动场景与灯光/开关设备。
  - **Home Assistant**：支持 REST API 与 MQTT Discovery 自动发现（按键事件 + 电量/电压传感器）。
  - **局域网离线直控**：支持本地 miIO / MIoT 协议，断外网仍可低延迟控灯。
  - **可切换 BLE 极低功耗模式**：支持 BTHome / Luma BLE 广播 + 蓝牙网关桥接，也可以在 Wi-Fi 模式下可选开启 BLE 状态上报。
- **一板双角色（遥控器 ↔ 蓝牙网关）**：同一块 Luma Air 硬件与同一份固件，插电即可在网页设置中一键切换为 **Luma BLE 网关**（接收周围多个 Luma Air 按键与米家温湿度计并转发至 MQTT / 局域网），随时切回遥控器模式且保留原有登录配置。
- **免装 App、浏览器配置与刷机**：内置局域网 Web 管理页、Wi-Fi A/B 分区 OTA 升级（支持失败自动回滚），以及基于 Chrome Web Serial 的网页一键刷机。

![Luma Air 内部结构爆炸图](./assets/exploded.webp)

---

## 仓库目录

```text
luma-air/
├── firmware/       # 统一 ESP-IDF 5.5 固件（遥控器 + 可切换 BLE 网关）
├── hardware/       # Rev 1.0 PCB 源码（立创 EDA）、原理图 PDF、Gerber、BOM、CPL、PCBA STEP
├── enclosure/      # 3D 打印外壳（完整分盘 .3mf + 各零件独立 .stl）
├── docs/           # 刷机指南、配网与双角色切换、按键与灯效说明
├── assets/         # 产品渲染图
├── LICENSE         # 个人 DIY 非商用双协议说明
```

---

## 快速上手（DIY 复刻流程）

1. **制作主板**：前往 [`hardware/`](./hardware/README.md)，直接上传 `manufacturing/` 中的 Gerber / BOM_JLC / CPL_JLC 到嘉立创（经济型单面 SMT），或用立创 EDA 专业版打开 `source/Luma_Air_Rev1.eprj2` 二次修改。
2. **打印外壳**：前往 [`enclosure/`](./enclosure/README.md)，使用 Bambu Studio / OrcaSlicer 打开 `Luma_Air_Enclosure.3mf`（或使用 `stl/` 中的单件模型），推荐使用 PETG 打印，准备 4 颗 `M2.5×15` 螺丝与 `402764`（900 mAh）带 JST SH1.0-2P 插头的锂电池。
   > **重要安全提示**：主板电池座无防反接保护，插电池前务必用万用表确认 **Pin 1 = BAT+（红线），Pin 2 = GND（黑线）**！
3. **烧录固件**：用 USB-C 数据线连接电脑，访问官网 Web Serial 一键刷机页，或按照 [`docs/flashing.md`](./docs/flashing.md) 从本仓库 Release 下载 `.bin` 使用 `esptool` 刷写，也可自行用 ESP-IDF 5.5 编译 [`firmware/`](./firmware/README.md)。
4. **配网与使用**：参考 [`docs/setup-and-modes.md`](./docs/setup-and-modes.md) 与 [`docs/buttons-and-leds.md`](./docs/buttons-and-leds.md) 连接家庭 Wi-Fi，绑定米家 / Home Assistant / 局域网设备或切换为蓝牙网关。

---

## 开源协议（允许个人 DIY 与学习，禁止未经授权商用）

本项目欢迎所有个人爱好者自由复刻、学习和改进，但**禁止商家直接用于商业生产、套件售卖或预刷固件销售**：

- **固件与软件代码 (`firmware/`)**：采用 **PolyForm Noncommercial License 1.0.0**（见 [`LICENSE-FIRMWARE`](./LICENSE-FIRMWARE)）
- **硬件、PCB、3D 外壳与文档 (`hardware/`, `enclosure/`, `docs/`)**：采用 **CC BY-NC-SA 4.0**（见 [`LICENSE-HARDWARE`](./LICENSE-HARDWARE)）

详细说明请阅读 [`LICENSE`](./LICENSE)。

---

## English Summary

**Luma Air (Gen 1)** is a fully open-source, three-key ESP32-C3 wireless smart home scene controller and switchable BLE gateway.

- **Hardware (`hardware/`)**: 2-layer top-only SMT PCB (`28 × 99 mm`), ESP32-C3-WROOM-02-N4, native USB-C, TP4056 with load-sharing, 900 mAh LiPo (`402764`), dual-color status LEDs, EasyEDA Pro source + Gerber + JLCPCB BOM/CPL + Schematic PDFs + PCBA STEP.
- **Enclosure (`enclosure/`)**: Integrated single-U front shell with inlaid icons, recessed rear cover (4× M2.5×15 screws), translucent light window — provided as ready-to-print `.3mf` and individual `.stl` meshes.
- **Unified Firmware (`firmware/`)**: Self-contained ESP-IDF 5.5 project supporting Mijia Cloud direct control, Home Assistant, MQTT, Local LAN miIO/MIoT, BLE low-power mode, and one-click switching into **BLE Gateway mode** on the exact same board.
- **License**: Free for personal DIY builds and learning; commercial use/resale prohibited without written permission (`PolyForm-Noncommercial-1.0.0` for firmware, `CC-BY-NC-SA-4.0` for hardware/enclosure/docs).
