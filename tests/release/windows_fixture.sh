#!/bin/sh
# Stage the Windows CLI, guest fixtures and smoke scripts. No rootfs download.
set -eu
out=${1:?expected output directory}
mkdir -p "$out/root/usr/bin"
out=$(cd "$out" && pwd)
cd "$(dirname "$0")/../.."
sh runtime/tools/release_artifact.sh windows-x86_64 preflight "$out"
python3 tests/release/verify_archive.py windows-x86_64 "$out/vmia-windows-x86_64.zip" preflight "$(git rev-parse HEAD)"
cp tests/release/windows_blender.ps1 "$out/"
mkdir -p "$out/blender"
cp docs/blender/scene.py "$out/blender/"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -fPIE -static -pie \
    -Wl,-z,max-page-size=4096 tests/matrix/counter.c -o "$out/root/usr/bin/counter"
