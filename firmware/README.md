# Luma Air 统一固件（ESP-IDF 5.5）

本固件基于 **ESP-IDF 5.5**（目标芯片 `esp32c3`），将 **智能家居无线场景遥控器** 与 **可切换 Luma 蓝牙网关** 整合在单一镜像内，通过 A/B OTA 分区表支持免线 Wi-Fi 升级与异常自动回滚。

## 环境准备

- 安装 [ESP-IDF v5.5](https://docs.espressif.com/projects/esp-idf/zh_CN/v5.5/esp32c3/get-started/)
- Python 3（已安装 `pyyaml`，用于从 `../hardware/spec.yaml` 自动生成引脚头文件）

## 编译命令

### Windows (PowerShell)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

### macOS / Linux

```bash
chmod +x ./build.sh
./build.sh
```

编译产物位于 `firmware/build/`：
- `bootloader/bootloader.bin` (`0x0`)
- `partition_table/partition-table.bin` (`0x8000`)
- `ota_data_initial.bin` (`0x10000`)
- `luma_air.bin` (`0x20000`)

## 可选：配置自建在线 OTA 服务器

默认开源构建不绑定任何私人服务器域名。如果你想自建 HTTPS 在线更新清单，可在编译前运行 `idf.py menuconfig`：
- `Luma Air` → `Optional online OTA manifest URL`（填写你的 `latest.json` 地址）
- `Luma Air` → `Allowed HTTPS URL prefix for online OTA binaries`

否则你可以随时通过设备局域网网页上传 `.bin` 升级，或使用 Chrome Web Serial 一键更新。
