"""Compile the same bounded keyframes served to the H5 into a C table."""
import json
import sys
from pathlib import Path

source = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
patterns = source["patterns"]
assert source["version"] == 1 and len(patterns) == 31
rows = []
for index, pattern in enumerate(patterns):
    frames = pattern["frames"]
    assert pattern["id"] == index and 2 <= len(frames) <= 10
    assert frames[0][0] == 0 and 0 < frames[-1][0] <= 8000
    assert all(len(f) == 3 and all(type(v) is int for v in f) for f in frames)
    assert all(0 <= f[1] <= 1000 and 0 <= f[2] <= 1000 for f in frames)
    assert all(a[0] < b[0] for a, b in zip(frames, frames[1:]))
    if pattern["loop"]:
        assert frames[0][1:] == frames[-1][1:]
    values = ",".join("{%d,%d,%d}" % tuple(f) for f in frames)
    rows.append("{%d,%s,%s,{%s}}" % (len(frames), str(pattern["loop"]).lower(), str(pattern["decorative"]).lower(), values))
Path(sys.argv[2]).write_text("/* Generated from led_patterns.json; do not edit. */\nstatic const air_led_pattern_t s_patterns[AIR_LED_MODE_COUNT] = {\n" + ",\n".join(rows) + "\n};\n", encoding="utf-8")
