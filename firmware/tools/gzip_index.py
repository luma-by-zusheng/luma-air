"""Pre-compress the embedded web UI for the firmware build.

Run by main/CMakeLists.txt, not by hand. The gzip wrapper is written with a
fixed mtime and no original name so the same page always produces the same
bytes, which keeps the firmware image reproducible.
"""

import gzip
import sys
from pathlib import Path


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: gzip_index.py <page.html> <page.html.gz>", file=sys.stderr)
        return 2
    source, target = Path(sys.argv[1]), Path(sys.argv[2])
    raw = source.read_bytes()
    with open(target, "wb") as handle:
        with gzip.GzipFile(filename="", mode="wb", compresslevel=9, mtime=0, fileobj=handle) as stream:
            stream.write(raw)
    packed = target.read_bytes()
    if gzip.decompress(packed) != raw:
        print(f"{target}: compressed copy does not round-trip", file=sys.stderr)
        return 1
    print(f"web UI {source.name}: {len(raw)} B -> {len(packed)} B ({100 * len(packed) / len(raw):.1f}%)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
