"""Offline preflight for the source tree. Never print captured data."""
import argparse
import gzip
import hashlib
from pathlib import Path
import subprocess
import zlib

ROOT = Path(__file__).resolve().parents[2]


def check_snapshot(path):
    if path.is_symlink() or not path.is_file():
        return
    with path.open("rb") as f:
        check_header(f, path.name)


def check_header(f, label):
    header = f.read(8)
    if header.startswith(b"\x1f\x8b"):
        f.seek(0)
        try:
            with gzip.GzipFile(fileobj=f) as stream:
                header = stream.read(8)
        except (gzip.BadGzipFile, EOFError, zlib.error):
            raise ValueError(f"unreadable gzip header in {label}") from None
    if header == b"VMIASNAP":
        raise ValueError(f"captured snapshot in {label}, generate a synthetic header during the test")


def check_source_snapshots():
    if not (ROOT / ".git").exists():
        # An exported tree may sit under another repository's ignored build
        # directory. Inspect the export itself, including all ignored files.
        for directory, _, names in ROOT.walk(on_error=raise_walk_error):
            for name in names:
                check_snapshot(directory / name)
        return
    # Check untracked candidates too, so a new fixture fails locally before git add.
    paths = subprocess.check_output(["git", "ls-files", "-co", "--exclude-standard", "-z"], cwd=ROOT)
    for raw in paths.split(b"\0"):
        if raw:
            check_snapshot(ROOT / raw.decode("utf-8", "surrogateescape"))


def raise_walk_error(error):
    raise error


def check_sources():
    check_source_snapshots()
    soft = ROOT / "runtime/third_party/softfloat3"
    lines = "".join(f"{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.name}\n"
                    for p in sorted(soft.iterdir()) if p.name != "UPSTREAM.txt" and p.is_file())
    digest = hashlib.sha256(lines.encode()).hexdigest()
    if f"tree       {digest}" not in (soft / "UPSTREAM.txt").read_text().splitlines():
        raise ValueError("SoftFloat import differs from UPSTREAM.txt")
    for name, title in (("LGPL-2.1.txt", "GNU LESSER GENERAL PUBLIC LICENSE"),
                        ("GPL-3.0.txt", "GNU GENERAL PUBLIC LICENSE")):
        if not (ROOT / "tests/external/ltp" / name).read_text().startswith(title):
            raise ValueError(f"missing LTP license text in {name}")


def check_notices(package):
    # Independent of the packing list, so dropping a required notice cannot pass silently.
    required = {"runtime/third_party/mbedtls/LICENSE", "runtime/third_party/zstd/LICENSE",
                "runtime/third_party/softfloat3/COPYING.txt", "runtime/third_party/virglrenderer/COPYING",
                "runtime/third_party/xterm/LICENSE", "runtime/third_party/xterm/LICENSE-addon-fit",
                "LICENSES/virglrenderer.txt", "LICENSES/zig.txt"}
    listed = (ROOT / "runtime/tools/release_notices.txt").read_text().splitlines()
    if not required.issubset(listed):
        raise ValueError(f"missing release notices: {sorted(required.difference(listed))}")
    for name in ["LICENSE", "SECURITY.md", *listed]:
        if not (package / name).is_file() or (package / name).read_bytes() != (ROOT / name).read_bytes():
            raise ValueError(f"missing or incorrect release document: {name}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", type=Path, help="verify an unpacked SDK instead of the source tree")
    args = parser.parse_args()
    if args.package:
        check_notices(args.package)
    else:
        check_sources()
        check_notices(ROOT)
        print("Source snapshot and license checks passed")
