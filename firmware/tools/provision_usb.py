"""Provision Wi-Fi over the board's USB console without printing a password."""

import argparse
import getpass
import json
import sys
import time

import serial


def wait_marker(port: serial.Serial, marker: bytes, seconds: float) -> bool:
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        line = port.readline().strip()
        if marker in line:
            return True
        if b"AIRCFG:ERR" in line:
            raise RuntimeError("board rejected the configuration")
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="USB Serial/JTAG COM port")
    parser.add_argument("--json-stdin", action="store_true", help="read one JSON line from stdin")
    args = parser.parse_args()
    if args.json_stdin:
        values = json.loads(sys.stdin.readline())
        ssid = values["ssid"]
        password = values["password"]
    else:
        ssid = input("2.4 GHz Wi-Fi SSID: ")
        password = getpass.getpass("Wi-Fi password: ")
    if not isinstance(ssid, str) or not 1 <= len(ssid.encode("utf-8")) <= 32:
        raise ValueError("SSID must be 1–32 UTF-8 bytes")
    if not isinstance(password, str) or (password and not 8 <= len(password) <= 63):
        raise ValueError("password must be empty or 8–63 characters")

    payload = json.dumps({"op": "wifi", "ssid": ssid, "password": password},
                         ensure_ascii=False, separators=(",", ":")).encode("utf-8") + b"\n"
    if len(payload) >= 384:
        raise ValueError("configuration message is too long")
    with serial.Serial(args.port, 115200, timeout=0.25, write_timeout=2) as port:
        port.dtr = False
        port.rts = False
        time.sleep(0.5)
        for _ in range(5):
            port.write(b"PING\n")
            port.flush()
            if wait_marker(port, b"AIRCFG:PONG", 2):
                break
        else:
            raise RuntimeError("USB setup console did not answer PING")
        port.write(payload)
        port.flush()
        if not wait_marker(port, b"AIRCFG:OK", 8):
            raise RuntimeError("board did not confirm saving Wi-Fi settings")
    print("Wi-Fi settings saved on the board; it is restarting.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
