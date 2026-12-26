# 固件刷写指南

Luma Air 使用 ESP32-C3 原生 USB Serial/JTAG 接口，**无需外接 USB 转串口模块**，一根普通 USB-C 数据线即可刷机。

---

## 方式一：Chrome 浏览器一键刷机（最简单）

1. 使用桌面端 **Google Chrome** 或 **Microsoft Edge** 打开 Luma Air 官网的 **刷入固件** 页面。
2. 用 USB-C 数据线将 Luma Air 连接到电脑。
3. 选择刷写模式：
   - **更新固件（保留配置）**：仅刷写 `ota_data_initial.bin` (`0x10000`) 与 `luma_air.bin` (`0x20000`)，**保留 NVS 分区 (`0x9000`)**，已保存的 Wi-Fi、米家登录和按键配置不会丢失。
   - **全新首次烧录（新主板）**：完整写入 Bootloader、分区表、OTA 数据与固件，适用于刚焊接好的空白 ESP32-C3。
4. 点击连接并在浏览器弹窗中选择串口（通常显示为 `USB JTAG/serial debug unit`），等待进度条达到 100% 自动重启即可。

---

## 方式二：使用 `esptool` 命令行刷写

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

> **说明**：写入 `0x8000 partition-table.bin` 会同步更新分区表（例如启用末尾 `airlog` 128 KB 独立日志分区），**不会修改或擦除 `0x9000` NVS 分区**，原有 Wi-Fi、米家登录、HA 令牌与电池历史数据全部保留。

> **提示**：macOS / Linux 下将 `COMx` 替换为 `/dev/cu.usbmodem*` 或 `/dev/ttyACM*`。

---

## 无法识别串口或救砖方法

若固件异常导致 USB 串口无法响应：
1. 断开电池与 USB。
2. 用镊子短接 PCB 背面的 **`BOOT` 与 `GND`** 裸铜测试点。
3. 保持短接并插入 USB-C 线，随后松开镊子，芯片将强制进入 ROM 下载模式，此时即可用 Web Serial 或 `esptool` 重新烧录。
