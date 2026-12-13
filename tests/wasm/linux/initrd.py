"""Reproducible newc archive with a static init and the Linux console."""
from pathlib import Path
import sys


def archive(elf):
    data = bytearray()
    for ino, (name, mode, payload, major, minor) in enumerate([
        ("dev", 0o40755, b"", 0, 0),
        ("dev/console", 0o20600, b"", 5, 1),
        ("init", 0o100755, elf, 0, 0),
        ("TRAILER!!!", 0, b"", 0, 0),
    ], 1):
        fields = (ino, mode, 0, 0, 1, 0, len(payload), 0, 0, major, minor, len(name) + 1, 0)
        data.extend(("070701" + "".join(f"{v:08x}" for v in fields) + name + "\0").encode())
        data.extend(bytes(-len(data) % 4))
        data.extend(payload)
        data.extend(bytes(-len(data) % 4))
    return data


Path(sys.argv[2]).write_bytes(archive(Path(sys.argv[1]).read_bytes()))
