#!/usr/bin/env python3
"""Writes the manifest the page reads first beside an image of code made ahead of time.

    python3 runtime/tools/aot_manifest.py SITE/rootfs.aot    # writes SITE/rootfs.aot.json

It holds the digests of the index and of each module: the browser checks what it fetched against them, and
the page remembers by the index's which modules were used (embed/web/worker.mjs, takeImages).
"""
import hashlib
import json
import sys
from pathlib import Path


def manifest(index: Path) -> dict:
    data = index.read_bytes()
    modules = sorted(path.stem for path in Path(f"{index}.d").glob("*.wasm"))
    return {"index": index.name, "sha256": hashlib.sha256(data).hexdigest(), "bytes": len(data), "modules": modules}


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    index = Path(sys.argv[1])
    Path(f"{index}.json").write_text(json.dumps(manifest(index), indent=1), encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
