#!/usr/bin/env python3
"""Luma Air 电脑端 USB 管理器；无参数启动中文菜单。

提供串口扫描/备注、状态/日志、构建、刷写、重启、USB 配网和 Wi-Fi/BLE
模式切换；wake 子命令可唤醒 Wi-Fi。Python 3.10+ 与 pyserial 用于串口；构建/刷写还需 ESP-IDF，
支持 esptool 4.x/5.x。默认只刷应用并核对分区表，不提供擦除或 eFuse 操作。
本机备注不修改固件、BLE 或 HA 名称；启动工具不会写入设备。
使用说明见 firmware/README.md 与 docs/flashing.md。
"""
from __future__ import annotations

import argparse
import codecs
import contextlib
import getpass
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass

PROJECT = Path(__file__).resolve().parents[1]
CHIP = "esp32c3"


class ManagerError(Exception):
    pass


def config_path() -> Path:
    if os.name == "nt":
        base = Path(os.environ.get("APPDATA", Path.home() / "AppData/Roaming"))
    elif sys.platform == "darwin":
        base = Path.home() / "Library/Application Support"
    else:
        base = Path(os.environ.get("XDG_CONFIG_HOME", Path.home() / ".config"))
    return base / "LumaAir" / "manager.json"


class Settings:
    def __init__(self, path: Path | None = None):
        self.path = path or config_path()
        self.data = {"aliases": {}, "build_dir": "build-manager"}
        if self.path.exists():
            try:
                data = json.loads(self.path.read_text(encoding="utf-8"))
                if not isinstance(data, dict) or not isinstance(data.get("aliases", {}), dict):
                    raise ValueError("invalid settings")
                self.data.update(data)
            except (ValueError, OSError) as exc:
                raise ManagerError(f"设置文件损坏，未覆盖：{self.path}\n{exc}") from exc

    def save(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=self.path.parent,
                                         delete=False) as stream:
            temp = Path(stream.name)
            json.dump(self.data, stream, ensure_ascii=False, indent=2)
        try:
            if os.name != "nt":
                temp.chmod(0o600)
            os.replace(temp, self.path)
        finally:
            temp.unlink(missing_ok=True)


@dataclass(frozen=True)
class Device:
    port: str
    description: str = ""
    vid: int | None = None
    pid: int | None = None
    serial: str = ""
    location: str = ""
    manufacturer: str = ""

    @property
    def identity(self) -> str:
        usb = f"{self.vid or 0:04x}:{self.pid or 0:04x}"
        if self.serial:
            return f"usb:{usb}:{self.serial}"
        # No guess based only on product name/VID: multiple identical boards exist.
        return f"port:{usb}:{self.port}"

    @property
    def likely_esp(self) -> bool:
        return self.vid == 0x303A or "espressif" in self.manufacturer.lower()

    def as_dict(self, aliases: dict) -> dict:
        return {"port": self.port, "name": aliases.get(self.identity, ""),
                "description": self.description, "vid": self.vid, "pid": self.pid,
                "serial": self.serial, "location": self.location,
                "identity": self.identity, "likely_esp": self.likely_esp}


def serial_module():
    try:
        import serial
        return serial
    except ImportError as exc:
        raise ManagerError(f"缺少 pyserial。请运行：\n{sys.executable} -m pip install pyserial") from exc


def scan_devices() -> list[Device]:
    serial_module()
    from serial.tools import list_ports
    devices = [Device(p.device, p.description or "", p.vid, p.pid,
                      p.serial_number or "", p.location or "", p.manufacturer or "")
               for p in list_ports.comports()]
    # macOS exposes tty and cu names for one device; outgoing cu is preferred.
    ports = {p.port for p in devices}
    devices = [p for p in devices if not (p.port.startswith("/dev/tty.") and
               p.port.replace("/dev/tty.", "/dev/cu.", 1) in ports)]
    return sorted(devices, key=lambda p: (not p.likely_esp, p.port))


def filter_devices(devices, aliases, query="", vid=None, pid=None, esp_only=False):
    words = query.casefold().split()
    result = []
    for device in devices:
        if vid is not None and device.vid != vid:
            continue
        if pid is not None and device.pid != pid:
            continue
        if esp_only and not device.likely_esp:
            continue
        text = " ".join((device.port, device.description, device.serial,
                         device.manufacturer, device.location,
                         str(aliases.get(device.identity, "")))).casefold()
        if all(word in text for word in words):
            result.append(device)
    return result


def show_devices(devices, aliases):
    if not devices:
        print("未找到匹配串口。请检查数据线、驱动或清除筛选。")
    for i, d in enumerate(devices, 1):
        label = aliases.get(d.identity, "未命名")
        usb = f"{d.vid:04X}:{d.pid:04X}" if d.vid is not None and d.pid is not None else "非 USB / 未知"
        print(f"  {i:>2}. {label} · {d.port} · {d.description}\n"
              f"      USB {usb}  序列号 {d.serial or '无（备注仅关联当前端口）'}")


def resolve_device(selected: Device, devices: list[Device]) -> Device:
    matches = [d for d in devices if d.identity == selected.identity]
    if len(matches) != 1:
        raise ManagerError("已选设备不在线或标识不唯一；请重新扫描选择，不会自动改用其他设备。")
    return matches[0]


def select_device(settings: Settings, port: str | None = None) -> Device:
    devices = scan_devices()
    if port:
        matches = [d for d in devices if d.port.casefold() == port.casefold()]
        if len(matches) != 1:
            raise ManagerError(f"找不到唯一串口 {port}，先运行 scan。")
        return matches[0]
    saved = settings.data.get("selected")
    matches = [d for d in devices if d.identity == saved]
    if len(matches) == 1:
        return matches[0]
    show_devices(devices, settings.data["aliases"])
    if not devices:
        raise ManagerError("没有可选设备。")
    answer = input("选择设备编号（回车取消）：").strip()
    if not answer.isdigit() or not 1 <= int(answer) <= len(devices):
        raise ManagerError("已取消选择。")
    device = devices[int(answer) - 1]
    settings.data["selected"] = device.identity
    settings.save()
    return device


def ps_quote(value: str) -> str:
    return "'" + value.replace("'", "''") + "'"


class Toolchain:
    """Activate a configured IDF only in the child process; no shell interpolation."""
    def __init__(self, settings: Settings):
        self.settings = settings
        self._esptool_major = None

    def idf_path(self) -> Path:
        candidates = [self.settings.data.get("idf_path"), os.environ.get("IDF_PATH"),
                      str(Path.home() / "esp/esp-idf")]
        for candidate in candidates:
            if candidate and (Path(candidate).expanduser() / "tools/idf.py").is_file():
                return Path(candidate).expanduser().resolve()
        raise ManagerError("未找到 ESP-IDF。先安装 Espressif ESP-IDF，运行其安装脚本，\n"
                           "然后设置 IDF_PATH，或在本工具“工具链/构建设置”中指定目录。")

    def shell_command(self, args: list[str], windows: bool | None = None) -> list[str]:
        idf = self.idf_path()
        windows = os.name == "nt" if windows is None else windows
        if windows:
            script = idf / "export.ps1"
            if not script.is_file():
                raise ManagerError(f"缺少 {script}")
            body = ("$ErrorActionPreference='Stop'; & " + ps_quote(str(script)) +
                    "; if (!$?) {exit 1}; & " + " ".join(ps_quote(a) for a in args) +
                    "; exit $LASTEXITCODE")
            return [shutil.which("pwsh") or "powershell.exe", "-NoProfile",
                    "-ExecutionPolicy", "Bypass", "-Command", body]
        if not (idf / "export.sh").is_file():
            raise ManagerError(f"缺少 {idf / 'export.sh'}")
        # $1 is a positional argument, not shell source. Export errors stay visible.
        return ["bash", "-c", 'source "$1/export.sh" >/dev/null || exit $?; shift; exec "$@"',
                "air-manager", str(idf), *args]

    def run(self, args: list[str], cwd: Path = PROJECT, capture=False, timeout=None):
        command = self.shell_command(args)
        env = os.environ.copy()
        env.update(PYTHONUTF8="1", PYTHONIOENCODING="utf-8", NO_COLOR="1")
        kwargs = dict(cwd=cwd, env=env, text=True, encoding="utf-8", errors="replace")
        if capture:
            kwargs.update(stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if os.name == "nt":
            kwargs["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
        else:
            kwargs["start_new_session"] = True
        process = subprocess.Popen(command, **kwargs)
        try:
            output, _ = process.communicate(timeout=timeout)
        except (KeyboardInterrupt, subprocess.TimeoutExpired):
            # Stop only our own process tree before returning to the menu. Never
            # leave a detached flasher running after reporting cancellation.
            try:
                if os.name == "nt":
                    process.send_signal(signal.CTRL_BREAK_EVENT)
                else:
                    os.killpg(process.pid, signal.SIGINT)
                process.wait(timeout=5)
            except (OSError, subprocess.TimeoutExpired):
                if os.name == "nt":
                    subprocess.run(["taskkill", "/PID", str(process.pid), "/T", "/F"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                else:
                    with contextlib.suppress(ProcessLookupError):
                        os.killpg(process.pid, signal.SIGKILL)
                process.wait()
            raise
        if process.returncode:
            if capture:
                print(output)
            raise ManagerError(f"操作失败，退出码 {process.returncode}；未自动重试。")
        return output if capture else ""

    def esptool_major(self):
        if self._esptool_major is None:
            output = self.run(["python", "-m", "esptool", "version"], capture=True, timeout=60)
            match = re.search(r"(?:esptool(?:\.py)?\s+v?|^\s*)([45])\.\d", output, re.M)
            if not match:
                raise ManagerError(f"无法识别 esptool 4.x/5.x 版本：\n{output}")
            self._esptool_major = int(match[1])
        return self._esptool_major

    def esp_args(self, port: str, operation: str, extra=(), before="default_reset", after="hard_reset", baud=460800):
        modern = self.esptool_major() >= 5
        def spelling(value):
            return value.replace("_", "-") if modern else value
        return ["python", "-m", "esptool", "--chip", CHIP, "--port", port,
                "--baud", str(baud), "--before", spelling(before), "--after", spelling(after),
                spelling(operation), *[spelling(x) if x.startswith("--") else x for x in extra]]


def build_directory(settings: Settings) -> Path:
    value = Path(settings.data.get("build_dir", "build-manager")).expanduser()
    path = (PROJECT / value).resolve() if not value.is_absolute() else value.resolve()
    # Dedicated build directories prevent accidentally writing into the source root.
    if path == PROJECT or not path.name.startswith("build"):
        raise ManagerError("构建目录名称须以 build 开头，且不能是固件源码目录。")
    return path


PRODUCT_DEFAULTS = (
    "CONFIG_LUMA_WIFI_PRODUCT=y",
    "CONFIG_BT_ENABLED=y",
    "CONFIG_BT_NIMBLE_ROLE_CENTRAL=y",
    "CONFIG_BT_NIMBLE_ROLE_OBSERVER=y",
    "CONFIG_BT_CTRL_BLE_SCAN=y",
    "CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT=12",
    "CONFIG_BT_NIMBLE_TRANSPORT_EVT_DISCARD_COUNT=4",
    "CONFIG_MQTT_SKIP_PUBLISH_IF_DISCONNECTED=y",
    "CONFIG_MQTT_OUTBOX_EXPIRED_TIMEOUT_MS=30000",
    "CONFIG_ESP_COEX_SW_COEXIST_ENABLE=y",
    "CONFIG_BT_NIMBLE_NVS_PERSIST=y",
    "CONFIG_BT_NIMBLE_HANDLE_REPEAT_PAIRING_DELETION=y",
    "CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL=y",
    "CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN=n",
    "CONFIG_LOG_DEFAULT_LEVEL_WARN=y",
    "CONFIG_LOG_DEFAULT_LEVEL=2",
)


def build(settings: Settings, tools: Toolchain):
    output = build_directory(settings)
    dev = settings.data.get("dev_config", "")
    if dev:
        dev_path = Path(dev).expanduser()
        dev = str((dev_path if dev_path.is_absolute() else PROJECT / dev_path).resolve(strict=True))
        print("这是含本地开发配置的构建；请勿将该固件发布给其他用户。")
    output.mkdir(parents=True, exist_ok=True)
    defaults_file = output / "luma.defaults"
    base_defaults = (PROJECT / "sdkconfig.defaults").read_text(encoding="utf-8").splitlines()
    defaults_file.write_text("\n".join([*base_defaults, *PRODUCT_DEFAULTS]) + "\n", encoding="utf-8")
    args = ["python", str(tools.idf_path() / "tools/idf.py"), "-B", str(output),
            "-D", f"SDKCONFIG={output / 'sdkconfig'}",
            "-D", f"SDKCONFIG_DEFAULTS={defaults_file.as_posix()}",
            "-D", f"AIR_DEV_CONFIG={dev}", "build"]
    print(f"构建目录：{output}")
    tools.run(args)
    print("构建完成。未执行刷写。")


@dataclass(frozen=True)
class Image:
    offset: int
    path: Path
    size: int
    digest: str


@dataclass(frozen=True)
class FlashPlan:
    build_dir: Path
    images: tuple[Image, ...]
    settings: tuple[str, ...]
    partition: Image
    full: bool


def image_at(root: Path, offset, filename: str) -> Image:
    address = int(str(offset), 0)
    path = (root / filename).resolve()
    if not path.is_relative_to(root.resolve()) or not path.is_file():
        raise ManagerError(f"构建镜像不存在或越出构建目录：{filename}")
    data = path.read_bytes()
    if address < 0 or address % 4096 or not data:
        raise ManagerError(f"镜像地址未按扇区对齐或文件为空：{filename}")
    return Image(address, path, len(data), hashlib.sha256(data).hexdigest())


def partition_entries(path: Path):
    data = path.read_bytes()
    entries = []
    for start in range(0, len(data), 32):
        block = data[start:start + 32]
        if len(block) != 32:
            raise ManagerError("分区表长度无效。")
        magic = struct.unpack_from("<H", block)[0]
        if magic in (0xFFFF, 0xEBEB):
            break
        if magic != 0x50AA:
            raise ManagerError("分区表格式无效。")
        _, kind, subtype, offset, size, label, flags = struct.unpack("<HBBII16sI", block)
        entries.append((kind, subtype, offset, size, label.rstrip(b"\0"), flags))
    if not entries:
        raise ManagerError("分区表没有有效条目。")
    return entries


def load_plan(build_dir: Path, full=False) -> FlashPlan:
    try:
        metadata = json.loads((build_dir / "project_description.json").read_text(encoding="utf-8"))
        manifest = json.loads((build_dir / "flasher_args.json").read_text(encoding="utf-8"))
        if metadata.get("project_name") != "luma_air" or metadata.get("target") != CHIP:
            raise ManagerError("构建产物不是 Luma Air / ESP32-C3。")
        if manifest.get("extra_esptool_args", {}).get("chip") != CHIP:
            raise ManagerError("刷写清单芯片型号不一致。")
        images = {}
        # otadata joins the whitelist with the A/B OTA layout: the initial
        # ota_data image is part of a full flash, like the partition table.
        for name in ("app", "bootloader", "partition-table", "otadata"):
            entry = manifest.get(name)
            if name == "otadata" and entry is None:
                continue  # pre-OTA build layouts have no otadata entry
            if entry is None:
                raise ManagerError("刷写清单缺少 %s。" % name)
            if entry.get("encrypted", False) not in (False, "false"):
                raise ManagerError("不支持加密镜像刷写。")
            images[name] = image_at(build_dir, entry["offset"], entry["file"])
        app, table = images["app"], images["partition-table"]
        partitions = partition_entries(table.path)
        app_part = next((p for p in partitions if p[0] == 0 and p[2] == app.offset), None)
        if not app_part or app.size > app_part[3]:
            raise ManagerError("应用镜像不在对应分区内或超过分区容量。")
        expected = {(i.offset, i.path) for i in images.values()}
        actual = {(int(k, 0), (build_dir / v).resolve()) for k, v in manifest["flash_files"].items()}
        if expected != actual:
            raise ManagerError("清单包含额外/不一致的刷写项；不会写入 NVS 或未知分区。")
        selected = tuple(sorted(images.values(), key=lambda i: i.offset)) if full else (app,)
        otadata = images.get("otadata")
        for index, image in enumerate(selected):
            end = image.offset + ((image.size + 4095) // 4096) * 4096
            if index + 1 < len(selected) and end > selected[index + 1].offset:
                raise ManagerError("镜像擦写范围互相重叠。")
            for kind, _, address, size, label, _ in partitions:
                if kind != 0 and image.offset < address + size and end > address:
                    # The initial otadata image legitimately writes its own
                    # partition; every other data partition (NVS) stays off-limits.
                    if otadata and image.offset == otadata.offset and label == b"otadata":
                        continue
                    raise ManagerError("镜像擦写范围覆盖数据分区，已拒绝。")
        flags = []
        settings = manifest["flash_settings"]
        for name in ("flash_mode", "flash_size", "flash_freq"):
            value = settings[name]
            if not isinstance(value, str) or not re.fullmatch(r"[A-Za-z0-9]+", value):
                raise ManagerError("无效的 flash 参数。")
            flags.extend(["--" + name, value])
        return FlashPlan(build_dir, selected, tuple(flags), table, full)
    except (OSError, ValueError, KeyError, TypeError, StopIteration) as exc:
        raise ManagerError(f"无法读取可信构建产物，请先构建：{build_dir}\n{exc}") from exc


def confirm(device: Device, action: str) -> bool:
    print(f"\n目标：{device.port} · {device.description} · 序列号 {device.serial or '无'}")
    if not device.serial:
        print("此设备无 USB 序列号，请核对物理连接；无法保证同一端口重新插入的还是原设备。")
    phrase = f"{action} {device.port}"
    return input(f"输入 {phrase} 确认（其他输入取消）：").strip() == phrase


def flash(settings: Settings, tools: Toolchain, selected: Device, full=False):
    plan = load_plan(build_directory(settings), full)
    device = resolve_device(selected, scan_devices())
    print("完整刷写：bootloader + 分区表 + 应用。" if full else "仅刷应用：先读回核对设备分区表。")
    print("完整刷写不主动擦除 NVS，但更改分区布局可能导致旧配置不可用。" if full else
          "设备分区表与构建不一致时将停止，不会自动转为完整刷写。")
    for image in plan.images:
        print(f"  0x{image.offset:08x}  {image.path.name}  {image.size:,} bytes\n    SHA256 {image.digest}")
    if not confirm(device, "FLASH"):
        print("已取消。")
        return
    # Recheck port identity and image contents after the user finishes reviewing.
    current = resolve_device(device, scan_devices())
    if current.port != device.port:
        raise ManagerError("确认后串口发生变化，请重新选择并确认。")
    for image in (*plan.images, plan.partition):
        if hashlib.sha256(image.path.read_bytes()).hexdigest() != image.digest:
            raise ManagerError("确认后构建产物发生变化，请重新检查。")
    baud = int(settings.data.get("flash_baud", 460800))
    with tempfile.TemporaryDirectory(prefix="luma-air-flash-") as temporary:
        staging = Path(temporary)
        # Freeze exact reviewed bytes; a concurrent build cannot alter what gets flashed.
        staged = []
        for index, image in enumerate(plan.images):
            target = staging / f"{index}-{image.path.name}"
            shutil.copyfile(image.path, target)
            if hashlib.sha256(target.read_bytes()).hexdigest() != image.digest:
                raise ManagerError("复制过程中镜像变更，请重新构建/确认。")
            staged.extend([hex(image.offset), str(target)])
        if not full:
            readback = staging / "device-partitions.bin"
            args = tools.esp_args(device.port, "read_flash",
                [hex(plan.partition.offset), str(plan.partition.size), str(readback)],
                after="no_reset", baud=baud)
            tools.run(args, timeout=120)
            if hashlib.sha256(readback.read_bytes()).hexdigest() != plan.partition.digest:
                raise ManagerError("设备分区表与本次构建不同。未写入；设备可能仍在下载模式。\n"
                                   "请核对版本，使用“重启”，或明确选择完整刷写。")
            device = resolve_device(device, scan_devices())
        args = tools.esp_args(device.port, "write_flash", [*plan.settings, *staged],
                             before="default_reset" if full else "no_reset", baud=baud)
        tools.run(args, timeout=180)
    print("刷写及 esptool 校验完成；已请求重启。启动与功能状态请另行读取。")


@contextlib.contextmanager
def open_serial(device: Device, baud=115200):
    device = resolve_device(device, scan_devices())
    serial = serial_module()
    port = serial.Serial(port=None, baudrate=baud, timeout=0.2, write_timeout=2)
    port.dtr = False
    port.rts = False
    port.port = device.port
    try:
        port.open()
        yield port
    finally:
        port.close()


def firmware_command(device: Device, payload: bytes, marker: bytes, timeout=6):
    with open_serial(device) as port:
        port.reset_input_buffer()
        port.write(payload + b"\n")
        port.flush()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            line = port.readline().strip()
            if line.startswith(b"AIRCFG:ERR"):
                raise ManagerError(line.decode("utf-8", "replace"))
            if line.startswith(marker):
                return line.decode("utf-8", "replace")
    raise ManagerError("固件没有响应。可能处于下载模式、运行旧固件或串口被占用；未自动复位/重试。")


def firmware_block_command(device: Device, payload: bytes, begin_marker: bytes,
                           end_marker: bytes, timeout=12) -> list[str]:
    with open_serial(device) as port:
        port.reset_input_buffer()
        port.write(payload + b"\n")
        port.flush()
        deadline = time.monotonic() + timeout
        started = False
        lines: list[str] = []
        while time.monotonic() < deadline:
            line = port.readline().strip()
            if not line:
                continue
            if line.startswith(b"AIRCFG:ERR"):
                raise ManagerError(line.decode("utf-8", "replace"))
            if line.startswith(begin_marker):
                started = True
                lines.append(line.decode("utf-8", "replace"))
                continue
            if started:
                text = line.decode("utf-8", "replace")
                lines.append(text)
                if line.startswith(end_marker):
                    return lines
    raise ManagerError("固件没有返回完整日志块。可能处于下载模式、运行旧固件或串口被占用。")


def monitor(device: Device):
    print("串口监视中，Ctrl+C 返回；不保存日志文件、不自动复位。")
    decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
    with open_serial(device) as port:
        try:
            while True:
                data = port.read(max(1, port.in_waiting))
                if data:
                    sys.stdout.write(decoder.decode(data))
                    sys.stdout.flush()
        except KeyboardInterrupt:
            print(decoder.decode(b"", final=True) + "\n已关闭串口监视。")


def device_operation(tools: Toolchain, selected: Device, operation: str):
    device = resolve_device(selected, scan_devices())
    if not confirm(device, operation.upper()):
        print("已取消。")
        return
    after = "no_reset" if operation == "download" else "hard_reset"
    tools.run(tools.esp_args(device.port, "read_mac", after=after), timeout=90)
    if operation == "download":
        print("已连接 ROM 下载器并保持下载模式。若 USB 重新枚举，请再次扫描。")
    elif operation == "reboot":
        print("已请求硬复位；原生 USB 手动进入下载模式后，可能需要断电重接才能启动。")
    else:
        device = resolve_device(device, scan_devices())
        tools.run(tools.esp_args(device.port, "flash_id"), timeout=90)


def rename(settings: Settings, device: Device, name: str):
    if len(name) > 64 or any(ord(c) < 32 for c in name):
        raise ManagerError("备注名须不超过 64 字符且不含控制字符。")
    if name:
        settings.data["aliases"][device.identity] = name
    else:
        settings.data["aliases"].pop(device.identity, None)
    settings.save()
    print("已保存本机备注；没有修改固件、BLE 名称或 HA 名称。")


def wifi_setup(device: Device):
    ssid = input("2.4 GHz Wi-Fi 名称：").strip()
    password = getpass.getpass("Wi-Fi 密码（不显示、不保存到电脑）：")
    if not 1 <= len(ssid.encode("utf-8")) <= 32 or (password and not 8 <= len(password.encode("utf-8")) <= 63):
        raise ManagerError("SSID 或密码长度无效。")
    payload = json.dumps({"op": "wifi", "ssid": ssid, "password": password},
                         ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    if len(payload) >= 383:
        raise ManagerError("配置超过串口消息长度限制。")
    if confirm(device, "WIFI"):
        print(firmware_command(device, payload, b"AIRCFG:OK", 10))
        print("设备已确认保存 Wi-Fi，并将重启；联网结果请另行读取。")


def configure(settings: Settings):
    print("直接回车保留；开发配置输入 - 可清除。路径不含外层引号。")
    for key, label in (("idf_path", "ESP-IDF 目录"), ("build_dir", "构建目录"),
                       ("dev_config", "本地开发 JSON（普通构建留空）")):
        value = input(f"{label} [{settings.data.get(key, '')}]：").strip()
        if value:
            settings.data[key] = "" if key == "dev_config" and value == "-" else value
    baud = input(f"刷写波特率 [{settings.data.get('flash_baud', 460800)}]：").strip()
    if baud:
        if baud not in ("115200", "230400", "460800", "921600"):
            raise ManagerError("支持 115200 / 230400 / 460800 / 921600。")
        settings.data["flash_baud"] = int(baud)
    build_directory(settings)
    settings.save()
    print("设置已保存。")


def doctor(settings: Settings, tools: Toolchain):
    print(f"Python：{sys.version.split()[0]} · {sys.platform}\n项目：{PROJECT}\n本机设置：{settings.path}")
    print(f"pyserial：{serial_module().__version__}\nESP-IDF：{tools.idf_path()}")
    print(tools.run(["python", str(tools.idf_path() / "tools/idf.py"), "--version"], capture=True, timeout=60).strip())
    print(f"esptool：{tools.esptool_major()}.x\n构建目录：{build_directory(settings)}")


def menu(settings: Settings, tools: Toolchain):
    device = None
    query = ""
    while True:
        name = settings.data["aliases"].get(device.identity, "未命名") if device else "未选择"
        print(f"\n━━ Luma Air 管理器 ━━  {name} {device.port if device else ''}")
        print("1 扫描/选择串口    2 设置本机备注名    3 固件状态\n"
              "4 串口监视        5 芯片/MAC/Flash    6 进入下载模式\n"
              "7 重启设备        8 构建固件         9 刷写应用（默认）\n"
              "10 完整刷写       11 构建并刷应用    12 USB 配网\n"
              "13 Wi-Fi/BLE 模式  14 工具链/构建设置  15 环境诊断\n"
              "0 退出")
        try:
            choice = input("选择：").strip()
            if choice == "0":
                return
            if choice == "1":
                query = input(f"筛选端口/名称/序列号（回车全部，当前 {query or '全部'}）：").strip()
                devices = filter_devices(scan_devices(), settings.data["aliases"], query)
                show_devices(devices, settings.data["aliases"])
                answer = input("设备编号（回车返回）：").strip()
                if answer:
                    if not answer.isdigit() or not 1 <= int(answer) <= len(devices):
                        raise ManagerError("设备编号无效。")
                    device = devices[int(answer) - 1]
                    settings.data["selected"] = device.identity
                    settings.save()
                continue
            if choice == "8":
                build(settings, tools)
                continue
            if choice == "14":
                configure(settings)
                tools._esptool_major = None
                continue
            if choice == "15":
                doctor(settings, tools)
                continue
            if choice not in {str(i) for i in range(2, 14)}:
                print("请选择菜单中的编号。")
                continue
            device = resolve_device(device, scan_devices()) if device else select_device(settings)
            if choice == "2":
                rename(settings, device, input("本机备注名（留空删除）：").strip())
            elif choice == "3":
                print(firmware_command(device, b"STATUS", b"AIRCFG:STATUS"))
            elif choice == "4":
                monitor(device)
            elif choice in ("5", "6", "7"):
                device_operation(tools, device, {"5": "info", "6": "download", "7": "reboot"}[choice])
            elif choice in ("9", "10", "11"):
                if choice == "11":
                    build(settings, tools)
                flash(settings, tools, device, full=choice == "10")
            elif choice == "12":
                wifi_setup(device)
            elif choice == "13":
                mode = input("输入 wifi 或 ble：").strip().lower()
                if mode not in ("wifi", "ble"):
                    raise ManagerError("模式无效。")
                if confirm(device, "MODE"):
                    payload = json.dumps({"op": "radio", "ble_only": mode == "ble"}).encode()
                    print(firmware_command(device, payload, b"AIRCFG:RADIO_"))
                    print("切换请求已被接受；保存/重启结果请重新读取状态。")
        except KeyboardInterrupt:
            print("\n已中断当前操作。刷写中断时请重新刷写同一镜像；没有自动重试。")
        except (ManagerError, OSError, ValueError, subprocess.TimeoutExpired) as exc:
            print(f"\n操作未完成：{exc}")


def main(argv=None):
    # Windows consoles support Unicode; redirected output otherwise defaults to
    # the legacy locale and corrupts Chinese menu text in IDEs and log viewers.
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure") and not stream.isatty():
            stream.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(
        description="Luma Air 跨平台交互管理器（无参数打开菜单）",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""首次使用：
  python -m pip install pyserial
  python air_manager.py                 打开菜单，选 14 配置 ESP-IDF
  python air_manager.py scan --esp-only  仅枚举，不打开设备
  python air_manager.py scan --vid 303A --pid 1001
  python air_manager.py status --port COM4
  python air_manager.py events --port COM4 --limit 80
  python air_manager.py wake --port COM4  唤醒已休眠的 Wi-Fi
  python air_manager.py flash --port /dev/cu.usbmodem101 --build

macOS 用 python3；默认独立构建目录 build-manager，不复用开发固件目录。
设备备注保存在本机用户配置目录；不会改写设备 BLE/HA 名称。
刷写必须当次输入 FLASH 加目标串口；未提供免确认或擦除/eFuse 功能。
自动下载失败时，核对数据线/串口占用，再按板卡实际 BOOT/RESET 方式进入；
三颗 Scene 键不是通用 BOOT 键，不要猜测或短接未知引脚。
""")
    parser.add_argument("--config", type=Path, help="本机工具设置 JSON 路径")
    sub = parser.add_subparsers(dest="command")
    sub.add_parser("menu", help="交互菜单")
    scan = sub.add_parser("scan", help="只枚举串口，不打开设备")
    scan.add_argument("--filter", default="", help="匹配名称/端口/序列号")
    scan.add_argument("--vid", type=lambda s: int(s, 16))
    scan.add_argument("--pid", type=lambda s: int(s, 16))
    scan.add_argument("--esp-only", action="store_true", help="仅原生 Espressif USB；不包含通用串口桥")
    scan.add_argument("--json", action="store_true")
    sub.add_parser("build", help="仅构建，不刷写")
    sub.add_parser("doctor", help="工具链诊断，不连接设备")
    sub.add_parser("configure", help="工具链与构建设置")
    for command in ("status", "events", "wake", "monitor", "info", "download", "reboot", "flash", "rename"):
        item = sub.add_parser(command)
        item.add_argument("--port", help="COM4 或 /dev/cu.usbmodem...")
        if command == "events":
            item.add_argument("--limit", type=int, default=80, help="导出最近 N 条黑匣子事件（0 表示全部）")
        if command == "flash":
            item.add_argument("--full", action="store_true", help="写 bootloader/分区表/应用；仍需交互确认")
            item.add_argument("--build", action="store_true", help="刷写前先构建")
        if command == "rename":
            item.add_argument("name", help="本机备注名（不改设备名称）")
    args = parser.parse_args(argv)
    try:
        settings = Settings(args.config)
        tools = Toolchain(settings)
        if args.command in (None, "menu"):
            menu(settings, tools)
        elif args.command == "scan":
            devices = filter_devices(scan_devices(), settings.data["aliases"], args.filter,
                                     args.vid, args.pid, args.esp_only)
            if args.json:
                print(json.dumps([d.as_dict(settings.data["aliases"]) for d in devices], ensure_ascii=False, indent=2))
            else:
                show_devices(devices, settings.data["aliases"])
        elif args.command == "build":
            build(settings, tools)
        elif args.command == "doctor":
            doctor(settings, tools)
        elif args.command == "configure":
            configure(settings)
        else:
            device = select_device(settings, args.port)
            if args.command == "status":
                print(firmware_command(device, b"STATUS", b"AIRCFG:STATUS"))
            elif args.command == "events":
                cmd = b"EVENTS ALL" if args.limit <= 0 else f"EVENTS {args.limit}".encode("ascii")
                for line in firmware_block_command(device, cmd, b"AIREVT:BEGIN", b"AIREVT:END", timeout=15):
                    print(line)
            elif args.command == "wake":
                print(firmware_command(device, b"WAKE", b"AIRCFG:WAKE_PENDING"))
            elif args.command == "monitor":
                monitor(device)
            elif args.command == "rename":
                rename(settings, device, args.name)
            elif args.command == "flash":
                if args.build:
                    build(settings, tools)
                flash(settings, tools, device, args.full)
            else:
                device_operation(tools, device, args.command)
        return 0
    except (ManagerError, OSError, ValueError, subprocess.TimeoutExpired) as exc:
        print(f"操作未完成：{exc}", file=sys.stderr)
        return 1
    except (KeyboardInterrupt, EOFError):
        print("\n已退出。")
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
