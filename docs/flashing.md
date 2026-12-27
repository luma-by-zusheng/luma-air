# 固件刷写指南

Luma Air 使用 ESP32-C3 原生 USB Serial/JTAG 接口，**无需外接 USB 转串口模块**，一根普通 USB-C 数据线即可刷机。

---

## 全新空白 PCB 首次上电必读（反复连接 / 断开）

全新贴片的 `ESP32-C3-WROOM-02-N4` 内部 Flash 为空，直接插 USB-C 上电后会因找不到有效固件触发看门狗反复重启（boot loop），电脑每隔 1–2 秒就会听到设备**反复连接、断开**——这属于正常现象。

首次烧录前，先用以下**任一方法**让芯片稳定停在 **ROM 下载模式（ROM Download Mode）**：

- **硬件方式（最稳，免装任何软件）**：断开电池与 USB → 用镊子短接 PCB 背面的 **`BOOT` 与 `GND`** 裸铜测试点 → 插入 USB-C 线 → 松开镊子。此时串口会稳定常驻，直接用下方网页或命令行刷写即可。
- **软件一键捕获（免短接、免手敲命令）**：运行仓库自带的 [`firmware/flash.ps1`](../firmware/flash.ps1)（Windows）或 [`firmware/flash.sh`](../firmware/flash.sh)（macOS / Linux），脚本会自动轮询捕捉重启窗口并锁定下载模式。

---

## 方式一：Chrome 浏览器一键刷机（最简单）

1. 使用桌面端 **Google Chrome** 或 **Microsoft Edge** 打开 Luma Air 官网的 **刷入固件** 页面。
2. 用 USB-C 数据线将 Luma Air 连接到电脑（若是全新空白主板且反复断连，先按上方方法进入 **ROM 下载模式**）。
3. 选择刷写模式：
   - **更新固件（保留配置）**：刷写 `partition-table.bin` (`0x8000`)、`ota_data_initial.bin` (`0x10000`) 与 `luma_air.bin` (`0x20000`)，**保留 NVS 分区 (`0x9000`)**，已保存的 Wi-Fi、米家登录、HA 令牌和按键配置不会丢失。
   - **全新首次烧录（新主板）**：完整写入 Bootloader、分区表、OTA 数据与固件，适用于刚焊接好的空白 ESP32-C3。
4. 点击连接并在浏览器弹窗中选择串口（通常显示为 `USB JTAG/serial debug unit`），等待进度条达到 100% 自动重启即可。

---

## 方式二：使用项目自带一键脚本（自动抓串口 / 进下载模式）

无需手敲一长串 `esptool` 地址参数；脚本支持读取本地编译目录 `firmware/build/`，也支持通过 `-BuildDirectory` / `--build-dir` 指定从 [GitHub Releases](https://github.com/luma-by-zusheng/luma-air/releases) 下载的 `.bin` 文件夹。只需已安装 ESP-IDF v5.5 或 `pip install esptool pyserial`。

### Windows (PowerShell)

```powershell
cd firmware

# 全新空白 PCB 首次完整烧录（自动等待串口、锁进下载模式并写入 4 个分区）
powershell -NoProfile -ExecutionPolicy Bypass -File .\flash.ps1 -Full

# 已有设备更新固件（保留 NVS 配置）
powershell -NoProfile -ExecutionPolicy Bypass -File .\flash.ps1

# 仅锁定进 ROM 下载模式不刷写（方便随后直接用 Chrome 网页一键刷机）
powershell -NoProfile -ExecutionPolicy Bypass -File .\flash.ps1 -DownloadOnly
```

### macOS / Linux

```bash
cd firmware
chmod +x ./flash.sh

./flash.sh --full           # 全新空白 PCB 首次完整烧录
./flash.sh                  # 已有设备更新固件（保留 NVS 配置）
./flash.sh --download-only  # 仅锁定进 ROM 下载模式
```

> **提示**：如果电脑同时插了多块 ESP32-C3，请追加 `-Port COMx`（Windows）或 `--port /dev/cu.usbmodem*`（macOS / Linux）；若通过背面 `BOOT + GND` 硬件进入下载模式，刷写完成后拔插一次 USB-C 即可正常启动。

---

## 方式三：手动使用 `esptool` 命令行刷写

从 [GitHub Releases](https://github.com/luma-by-zusheng/luma-air/releases) 下载对应版本的 4 个 `.bin` 文件（或自行编译 `firmware/build/`）。

### 全新空白主板首次刷写

```bash
esptool --chip esp32c3 -p COMx -b 460800 --before usb_reset --after hard_reset \
  write_flash --flash_mode dio --flash_size 4MB --flash_freq 80m \
  0x0 bootloader.bin \
  0x8000 partition-table.bin \
  0x10000 ota_data_initial.bin \
  0x20000 luma_air.bin
```

### 已有设备更新固件（保留 NVS 配置）

```bash
esptool --chip esp32c3 -p COMx -b 460800 --before usb_reset --after hard_reset \
  write_flash --flash_mode dio --flash_size 4MB --flash_freq 80m \
  0x8000 partition-table.bin \
  0x10000 ota_data_initial.bin \
  0x20000 luma_air.bin
```

> **说明**：写入 `0x8000 partition-table.bin` 会同步更新分区表（例如 `v1.0.5` 起启用末尾 `airlog` 128 KB 电池历史分区、`airevt` 128 KB 黑匣子事件日志分区与 `coredump` 64 KB 崩溃转储分区），**不会修改或擦除 `0x9000` NVS 分区**，原有 Wi-Fi、米家登录、HA 令牌、灯光配置与电池历史数据全部保留。
>
> **⚠️ 关于 `v1.0.5` 升级方式**：由于 `v1.0.5` 变更了分区表结构（schema `v2 → v3`），**无法通过 Wi-Fi / 局域网 OTA 升级**（OTA 仅写入 App 分区槽，不会更新 `0x8000` 分区表），从 `v1.0.4` 及更早版本升级时**必须通过 USB 刷写一次**（上述任一“保留配置”方式均可）。完成此次 USB 分区表升级后，后续同 schema 版本可继续使用 Wi-Fi OTA。

> **提示**：macOS / Linux 下将 `COMx` 替换为 `/dev/cu.usbmodem*` 或 `/dev/ttyACM*`。

---

## 无法识别串口或救砖方法

若固件异常导致 USB 串口无法响应：
1. 断开电池与 USB。
2. 用镊子短接 PCB 背面的 **`BOOT` 与 `GND`** 裸铜测试点。
3. 保持短接并插入 USB-C 线，随后松开镊子，芯片将强制进入 ROM 下载模式，此时即可用 Web Serial 或 `esptool` 重新烧录。
4. 烧录完成后，拔插一次 USB-C 线即可退出下载模式并正常启动。
