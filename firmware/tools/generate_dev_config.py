"""Generate opt-in local Wi-Fi defaults; never log credentials."""
import json
import sys
from pathlib import Path

data = json.loads(Path(sys.argv[2]).read_text(encoding="utf-8-sig")) if len(sys.argv) > 2 and sys.argv[2] else {}
ssid = data.get("wifi_ssid", "")
password = data.get("wifi_password", "")
if not isinstance(ssid, str) or not isinstance(password, str):
    raise SystemExit("Dev Wi-Fi values must be strings")
if "\0" in ssid or "\0" in password or len(ssid.encode()) > 32 or len(password.encode()) > 63:
    raise SystemExit("Invalid dev Wi-Fi lengths")
if data and (not ssid or not 8 <= len(password.encode()) <= 63):
    raise SystemExit("Dev Wi-Fi requires an SSID and WPA password")

def literal(value):
    return '"' + ''.join('\\%03o' % byte for byte in value.encode()) + '"'

Path(sys.argv[1]).write_text(
    "/* Generated local defaults; do not publish dev binaries. */\n"
    + "#define AIR_DEV_WIFI_SSID " + literal(ssid) + "\n"
    + "#define AIR_DEV_WIFI_PASSWORD " + literal(password) + "\n", encoding="utf-8")
