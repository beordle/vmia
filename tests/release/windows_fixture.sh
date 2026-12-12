#!/bin/sh
# Stage only the native Windows CLI and a known Linux ELF. No rootfs download.
set -eu
out=${1:?expected output directory}
mkdir -p "$out"
out=$(cd "$out" && pwd)
cd "$(dirname "$0")/../.."
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
sh runtime/tools/release_artifact.sh windows-x86_64 preflight "$out"
python3 tests/release/verify_archive.py windows-x86_64 "$out/vmia-windows-x86_64.zip" preflight "$(git rev-parse HEAD)"
cp tests/release/windows_smoke.ps1 "$out/"
mkdir -p "$build/root/usr/bin"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -fPIE -static -pie \
    -Wl,-z,max-page-size=4096 tests/matrix/counter.c -o "$build/root/usr/bin/counter"
# Pack the fixture so the launcher can hand over one read-only file handle.
# This requires no changes to directory permissions on the Windows host.
python3 - "$build/root" "$out/counter.pack" <<'PY'
from pathlib import Path
import sys
from runtime.tools.pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[1]), Path(sys.argv[2]), ['.'])
PY
