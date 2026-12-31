<div align="center">

# Luma Air

**三颗实体按键，把常用的灯光与智能家居场景留在手边。**

[官方产品页](https://luma.zusheng.cc/air/) · [网页一键刷机](https://luma.zusheng.cc/air/flash/) · [固件发行版](https://github.com/luma-by-zusheng/luma-air/releases) · [更新日志](./CHANGELOG.zh-CN.md) · [作者主页 zusheng.cc](https://zusheng.cc)

[English](./README.md) | **简体中文**

<br>

![Luma Air 三色产品渲染](./assets/hero-finishes.webp)

</div>

---

## 项目简介

**Luma Air** 是由 **[Zusheng](https://zusheng.cc)** 发起的开源三键无线智能家居场景控制器与可切换蓝牙网关项目。

本 Monorepo 完整开放复刻一台 Luma Air 所需的全部设计资料：**两层 PCB 原理图与生产包**、**一体式 3D 打印外壳** 以及 **统一 ESP-IDF 5.5 固件**。

## 核心特性

- **一体式三键工业设计**（`111.6 × 37.6 × 14.55 mm`）：单 U 悬臂一体前壳 + 平齐嵌入式对比色图标 + 磨砂匀光双色灯窗 + 内嵌可拆后盖（4 颗 `M2.5×15` 螺丝固定）。
- **低功耗双面 2 层 PCB**：`ESP32-C3-WROOM-02-N4`（4 MB Flash / 400 KB SRAM）、原生 USB-C（充电 + 免驱串口调试/刷机）、`TP4056` + 负载路径管理、`900 mAh` 锂聚合物电池（`402764`）、红 + 黄绿独立双色 LED。
- **多生态直连，一套固件通吃**：
  - **米家云端直连**：内置浏览器扫码登录，直接搜索并触发米家手动场景、灯光与开关设备。
  - **Home Assistant**：支持局域网 REST API 与 MQTT / MQTTS（TLS 8883）自动发现（按键事件 + 电量/电压传感器）。
  - **局域网离线直控**：支持本地 `miIO / MIoT` 协议，断外网仍可毫秒级控灯。
  - **BLE 极低功耗模式**：支持 BTHome / Luma BLE 广播桥接，也支持 Wi-Fi 模式下按需开启 BLE 状态上报。
- **一板双角色（遥控器 ⇄ 蓝牙网关）**：同一块主板、同一份固件，插上 USB-C 即可在设备网页设置中一键切换为 **Luma BLE 网关**（接收周边多台电池版 Luma Air 按键与米家温湿度计并转发至 Home Assistant），随时无损切回遥控器模式且保留原有登录配置。
- **免装 App、浏览器配置与刷机**：内置局域网 Web 控制台、A/B 分区 Wi-Fi OTA 升级（支持失败自动回滚），以及基于 [Chrome Web Serial 的网页一键刷机](https://luma.zusheng.cc/air/flash/)。

![Luma Air 内部结构爆炸图](./assets/exploded.webp)

---

## 仓库目录

```text
luma-air/
├── firmware/       # 自包含 ESP-IDF 5.5 统一固件（遥控器 + 可切换 BLE 网关）
├── hardware/       # 立创 EDA 专业版 PCB 源码、原理图 PDF、Gerber、嘉立创 BOM/CPL、PCBA STEP
├── enclosure/      # 3D 打印外壳（完整分盘 .3mf + 各零件独立 .stl 与装机指南）
├── docs/              # 刷机指南、配网与双角色切换、按键与灯效说明
├── assets/            # 产品渲染图
├── CHANGELOG.zh-CN.md # 中英双语版本更新日志（同步维护 CHANGELOG.md）
└── LICENSE            # 个人 DIY 非商用双协议说明
```

---

## 快速上手（DIY 复刻流程）

1. **制作主板**：前往 [`hardware/`](./hardware/README.md)，直接上传 `manufacturing/` 中的 Gerber / `BOM_JLC` / `CPL_JLC` 到嘉立创（单面经济型 SMT），或使用立创 EDA 专业版打开 `source/Luma_Air_Rev1.eprj2` 二次修改。
2. **打印外壳**：前往 [`enclosure/`](./enclosure/README.md)，内置两套开箱即切的 3MF 工程——标准版 `Luma_Air_Enclosure.3mf`（推荐 PLA Metal / Matte，含平齐嵌入式图标）与半透明专版 `Luma_Air_Enclosure_PETG_Translucent.3mf`（推荐充分烘干后的半透明 PETG），也可使用 `stl/` 独立模型。准备 4 颗 `M2.5×15` 螺丝与 `402764`（`900 mAh`）带 `JST SH1.0-2P` 插头的锂电池。
   > **重要安全提示**：主板电池座无防反接保护，插电池前务必用万用表确认 **`Pin 1 = BAT+（红线）`**、**`Pin 2 = GND（黑线）`**！
3. **烧录固件**：用 USB-C 数据线连接电脑，打开 [Chrome 网页一键刷机工具](https://luma.zusheng.cc/air/flash/) 直接写入；或参考 [`docs/flashing.md`](./docs/flashing.md) 从 [Releases](https://github.com/luma-by-zusheng/luma-air/releases) 下载 `.bin` 使用 `esptool` 刷写，也可自行用 ESP-IDF 5.5 编译 [`firmware/`](./firmware/README.md)。
4. **配网与使用**：参考 [`docs/setup-and-modes.md`](./docs/setup-and-modes.md) 与 [`docs/buttons-and-leds.md`](./docs/buttons-and-leds.md) 连接家庭 Wi-Fi，绑定米家 / Home Assistant / 局域网设备或一键切换为蓝牙网关。

---

## 纯 Agent 出品与技术致谢

本项目由 **[Zusheng](https://zusheng.cc)** 主导方向与体验把关，硬件、结构、固件与官网全程由 **纯 AI Agent** 协作设计与工程实现：

| 模块 | 提供技术支持的 Agent |
|---|---|
| **PCB 硬件与工业外壳设计** | **GPT-6-Astra** |
| **统一固件与官方网站开发** | **Gemini 4 Neon** |

欢迎访问我的个人主页 **[zusheng.cc](https://zusheng.cc)** 查看更多软硬件作品与工程记录，或前往 **[luma.zusheng.cc/air](https://luma.zusheng.cc/air/)** 体验完整产品站。

---

## 开源协议（允许个人 DIY 与学习，禁止未经授权商用）

本项目欢迎所有个人爱好者自由复刻、学习和改进，但**禁止商家直接用于商业生产、套件售卖或预刷固件销售**：

- **固件与软件代码 (`firmware/`)**：采用 **PolyForm Noncommercial License 1.0.0**（见 [`LICENSE-FIRMWARE`](./LICENSE-FIRMWARE)）
- **硬件、PCB、3D 外壳与文档 (`hardware/`, `enclosure/`, `docs/`)**：采用 **CC BY-NC-SA 4.0**（见 [`LICENSE-HARDWARE`](./LICENSE-HARDWARE)）

详细说明请阅读 [`LICENSE`](./LICENSE)。
