# Luma Air Rev 1.0 硬件与 PCB

本目录包含一代 Luma Air 完整的电子设计源与可直接下单打板贴片的生产包。

## 核心硬件规格

| 项目 | 规格 |
|---|---|
| 主控模组 | `ESP32-C3-WROOM-02-N4`（RISC-V 单核 160 MHz / 4 MB Flash / 400 KB SRAM，LCSC `C2934560`） |
| 板框与工艺 | `28.0 × 99.0 mm`，2 层板，1.6 mm 板厚，1 oz 铜厚，**仅顶面单面 SMT**（适配嘉立创经济型 PCBA） |
| USB 接口 | 顶部 `USB Type-C 16Pin`（LCSC `C5178539`），原生 USB Serial/JTAG（GPIO18/19）+ `USBLC6-2SC6` ESD 保护 |
| 电源与充电 | `TP4056`（`RPROG = 6.2 kΩ`，约 `177–200 mA`）+ `AO3401A` / `1N5819WS` 负载路径管理 + `XC6220B331MR-G` 3.3 V LDO |
| 电池规格 | `402764` 单节 3.7 V / `900 mAh` 锂聚合物软包（带保护板 PCM），接口为 `JST SH1.0-2P`（`J2`） |
| 按键 | 3 颗 `TS-1187A-B-A-B` 轻触开关（间距 `22.5 mm`，GPIO0 / GPIO1 / GPIO3） |
| 状态灯 | 2 颗 `KT-0603RYG` 双色 LED（红 + 黄绿独立管芯，GPIO10 / GPIO2 低电平 PWM 驱动） |
| 背面调试点 | 7 个裸铜焊盘（`BAT / GND / EN / BOOT / UART_RX / UART_TX / 3V3`），装配电池前需贴绝缘胶带 |

## 引脚映射（GPIO）

| 功能 | GPIO | 说明 |
|---|---|---|
| 按键 1（上 · 日常） | `GPIO0` | 低电平有效，外部 100 kΩ 上拉 |
| 按键 2（中 · 氛围） | `GPIO1` | 低电平有效，外部 100 kΩ 上拉 |
| 按键 3（下 · 睡眠） | `GPIO3` | 低电平有效，支持深度睡眠唤醒 |
| 状态灯 A（红光） | `GPIO10` | 低电平 PWM 灌电流驱动，330 Ω 限流 |
| 状态灯 B（黄绿光） | `GPIO2` | 低电平 PWM 灌电流驱动，330 Ω 限流 |
| 电池电压检测 | `GPIO4` | `1 MΩ / 1 MΩ` 分压 + `100 nF` 滤波电容 |
| 充电使能 `CHG_EN` | `GPIO5` | 高电平开启充电，默认下拉关闭 |
| 充电状态 `/CHRG` | `GPIO7` | 低电平表示正在充电 |
| 充满状态 `/STDBY` | `GPIO6` | 低电平表示充电完成 |
| 原生 USB | `GPIO18` (`D-`) / `GPIO19` (`D+`) | 直接连接 USB-C，免外置串口芯片 |
| 底部串口 / 下载 | `GPIO9` (`BOOT`) / `GPIO20` (`RX`) / `GPIO21` (`TX`) | 仅救砖时需短接 `BOOT` 到 `GND` |

## 文件清单

- `source/Luma_Air_Rev1.eprj2` / `Luma_Air_Rev1.epro`：立创 EDA 专业版可编辑工程源文件与归档包。
- `schematic/`：三页高清原理图 PDF（电源与 USB、MCU 与按键、灯光与调试）。
- `manufacturing/`：
  - `Luma_Air_Rev1_Gerber.zip`：标准 Gerber 制板文件。
  - `Luma_Air_Rev1_BOM_JLC.csv` & `Luma_Air_Rev1_CPL_JLC.csv`：嘉立创 SMT 贴片专用 BOM 与坐标文件。
  - `Luma_Air_Rev1_BOM.csv` & `Luma_Air_Rev1_CPL.csv`：完整物料表与坐标表。
  - `Luma_Air_Rev1_Assembly.pdf`：位号与装配参考图。
- `cad/Luma_Air_Rev1_PCBA.step`：完整 3D PCBA 模型（用于外壳二次设计或装配核对）。
- `spec.yaml`：固件编译时自动生成 `board_pins.h` 所读取的硬件参数文件。

## 安全警告（装机前必读）

1. **电池线序无防反接保护**：市面上成品 `JST SH1.0-2P` 电池排线正负极并无统一标准！插上 `J2` 之前，**必须用万用表测量确认 `Pin 1 = BAT+（红线）`、`Pin 2 = GND（黑线）`**，插反会立刻烧毁充电芯片或电池保护板。
2. **先刷机测试，后贴绝缘胶带与装电池**：请先用 USB-C 刷入固件并测试三颗按键、双色 LED 与 Wi-Fi，确认无误后在 PCB 背面裸铜测试点区域贴好 **耐高温聚酰亚胺（Kapton）或 PET 绝缘胶带**，再粘贴电池并合盖。
