#!/usr/bin/env bash
set -euo pipefail

# Luma Air (ESP32-C3) one-command flasher & ROM Download Mode helper.
# Usage:
#   ./flash.sh [--port /dev/cu.usbmodem*] [--build-dir build] [--full] [--download-only] [--baud 460800] [--wait 30]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

PORT=""
BUILD_DIR="build"
FULL=0
DOWNLOAD_ONLY=0
BAUD=460800
WAIT_SECONDS=30

while [ "$#" -gt 0 ]; do
  case "$1" in
    -p|--port)
      PORT="${2:?missing port value}"
      shift 2
      ;;
    -B|--build-dir)
      BUILD_DIR="${2:?missing build directory}"
      shift 2
      ;;
    --full)
      FULL=1
      shift
      ;;
    --download-only)
      DOWNLOAD_ONLY=1
      shift
      ;;
    -b|--baud)
      BAUD="${2:?missing baud value}"
      shift 2
      ;;
    --wait)
      WAIT_SECONDS="${2:?missing wait seconds}"
      shift 2
      ;;
    -h|--help)
      cat <<'EOF'
Luma Air (ESP32-C3) flasher & ROM Download Mode helper

Usage:
  ./flash.sh [options]

Options:
  -p, --port PORT        Serial port (default: auto-detect single ESP32-C3 USB port)
  -B, --build-dir DIR    Build or Release binary directory (default: build)
      --full             Full initial flash for a blank PCB (0x0 + 0x8000 + 0x10000 + 0x20000)
      --download-only    Only lock the board into ROM Download Mode (e.g. for Chrome Web Serial)
  -b, --baud RATE        Flash baud rate (default: 460800)
      --wait SECONDS     Max seconds to wait for a rebooting blank PCB (default: 30)
EOF
      exit 0
      ;;
    *)
      echo "Unknown option: $1 (use --help for usage)" >&2
      exit 2
      ;;
  esac
done

PYTHON_BIN=""
ESPTOOL_VER=""

try_python_esptool() {
  local bin="$1"
  if command -v "$bin" >/dev/null 2>&1; then
    local out
    if out="$("$bin" -m esptool version 2>&1)"; then
      PYTHON_BIN="$bin"
      ESPTOOL_VER="$out"
      return 0
    fi
  fi
  return 1
}

if ! try_python_esptool python3 && ! try_python_esptool python; then
  IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"
  if [ -f "$IDF_PATH/export.sh" ]; then
    echo "Activating ESP-IDF environment: $IDF_PATH"
    # shellcheck disable=SC1091
    source "$IDF_PATH/export.sh" >/dev/null
    try_python_esptool python || try_python_esptool python3 || true
  fi
fi

if [ -z "$PYTHON_BIN" ]; then
  echo "esptool not found. Activate ESP-IDF v5.5 or install with: python3 -m pip install esptool pyserial" >&2
  exit 1
fi

MODERN=0
if printf '%s\n' "$ESPTOOL_VER" | grep -Eq '(esptool(\.py)?[[:space:]]+v?|^[[:space:]]*)5\.[0-9]'; then
  MODERN=1
fi

fmt_arg() {
  if [ "$MODERN" -eq 1 ]; then
    printf '%s' "${1//_/-}"
  else
    printf '%s' "$1"
  fi
}

resolve_bin() {
  local label="$1"
  shift
  for rel in "$@"; do
    if [ -f "$BUILD_DIR/$rel" ]; then
      printf '%s' "$BUILD_DIR/$rel"
      return 0
    fi
  done
  echo "Missing $label in '$BUILD_DIR'. Run ./build.sh first or pass --build-dir pointing to downloaded Release binaries." >&2
  exit 1
}

FLASH_ARGS=()
if [ "$DOWNLOAD_ONLY" -eq 0 ]; then
  if [ ! -d "$BUILD_DIR" ]; then
    echo "Build directory not found: $BUILD_DIR. Run ./build.sh first or pass --build-dir." >&2
    exit 1
  fi
  PART_BIN="$(resolve_bin "partition-table.bin" "partition_table/partition-table.bin" "partition-table.bin")"
  OTA_BIN="$(resolve_bin "ota_data_initial.bin" "ota_data_initial.bin")"
  APP_BIN="$(resolve_bin "luma_air.bin" "luma_air.bin")"
  if [ "$FULL" -eq 1 ]; then
    BOOT_BIN="$(resolve_bin "bootloader.bin" "bootloader/bootloader.bin" "bootloader.bin")"
    FLASH_ARGS=(0x0 "$BOOT_BIN" 0x8000 "$PART_BIN" 0x10000 "$OTA_BIN" 0x20000 "$APP_BIN")
  else
    FLASH_ARGS=(0x8000 "$PART_BIN" 0x10000 "$OTA_BIN" 0x20000 "$APP_BIN")
  fi
fi

find_esp_ports() {
  "$PYTHON_BIN" - <<'PY'
from serial.tools import list_ports
ports = [p.device for p in list_ports.comports() if p.vid == 0x303A]
port_set = set(ports)
ports = [p for p in ports if not (p.startswith("/dev/tty.") and p.replace("/dev/tty.", "/dev/cu.", 1) in port_set)]
for p in sorted(ports):
    print(p)
PY
}

if [ "$DOWNLOAD_ONLY" -eq 1 ]; then
  echo "Mode: ROM Download Mode only (no flash)"
elif [ "$FULL" -eq 1 ]; then
  echo "Mode: Full initial flash (0x0 bootloader + 0x8000 partition-table + 0x10000 otadata + 0x20000 app)"
else
  echo "Mode: Firmware update (0x8000 partition-table + 0x10000 otadata + 0x20000 app; preserves NVS)"
fi

START_TS="$(date +%s)"
DEADLINE=$((START_TS + WAIT_SECONDS))
HINT_SHOWN=0
LOCKED_PORT=""

echo "Waiting for Luma Air (ESP32-C3 USB Serial/JTAG) up to ${WAIT_SECONDS}s..."

while [ "$(date +%s)" -lt "$DEADLINE" ]; do
  TARGET_PORT="$PORT"
  if [ -z "$TARGET_PORT" ]; then
    PORTS=()
    while IFS= read -r line; do
      [ -n "$line" ] && PORTS+=("$line")
    done < <(find_esp_ports 2>/dev/null || true)
    if [ "${#PORTS[@]}" -gt 1 ]; then
      echo "Multiple ESP32-C3 USB ports detected (${PORTS[*]}). Re-run with --port." >&2
      exit 1
    elif [ "${#PORTS[@]}" -eq 1 ]; then
      TARGET_PORT="${PORTS[0]}"
    fi
  fi

  if [ -n "$TARGET_PORT" ]; then
    echo "Trying to enter ROM Download Mode on $TARGET_PORT..."
    if "$PYTHON_BIN" -m esptool \
      --chip esp32c3 \
      --port "$TARGET_PORT" \
      --baud "$BAUD" \
      --before "$(fmt_arg usb_reset)" \
      --after "$(fmt_arg no_reset)" \
      "$(fmt_arg read_mac)" >/dev/null 2>&1; then
      LOCKED_PORT="$TARGET_PORT"
      break
    fi
  fi

  NOW_TS="$(date +%s)"
  if [ "$HINT_SHOWN" -eq 0 ] && [ $((NOW_TS - START_TS)) -ge 6 ]; then
    HINT_SHOWN=1
    echo "Tip: If a blank PCB reconnects too quickly, unplug USB/battery, short rear BOOT + GND pads with tweezers, plug in USB-C, then release."
  fi
  sleep 0.3
done

if [ -z "$LOCKED_PORT" ]; then
  echo "Timed out waiting for ESP32-C3 ROM Download Mode. Short rear BOOT + GND while plugging in USB-C, then re-run." >&2
  exit 1
fi

echo "Locked in ROM Download Mode on $LOCKED_PORT."

if [ "$DOWNLOAD_ONLY" -eq 1 ]; then
  echo "Port $LOCKED_PORT is now stable. You can flash via https://luma.zusheng.cc/air/flash/ or esptool."
  exit 0
fi

"$PYTHON_BIN" -m esptool \
  --chip esp32c3 \
  --port "$LOCKED_PORT" \
  --baud "$BAUD" \
  --before "$(fmt_arg no_reset)" \
  --after "$(fmt_arg hard_reset)" \
  "$(fmt_arg write_flash)" \
  "$(fmt_arg --flash_mode)" dio \
  "$(fmt_arg --flash_size)" 4MB \
  "$(fmt_arg --flash_freq)" 80m \
  "${FLASH_ARGS[@]}"

echo "Flash complete on $LOCKED_PORT. Note: if you entered Download Mode via BOOT+GND, unplug and replug USB-C once to boot."
