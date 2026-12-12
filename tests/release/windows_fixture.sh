#!/bin/sh
# Stage only the native Windows CLI and a known Linux ELF. No rootfs download.
set -eu
out=${1:?expected output directory}
mkdir -p "$out/root/usr/bin"
out=$(cd "$out" && pwd)
cd "$(dirname "$0")/../.."
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
sh runtime/tools/build_windows.sh "$build" --arch x86_64
cp "$build/vmia.exe" "$out/"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -fPIE -static -pie \
    -Wl,-z,max-page-size=4096 tests/matrix/counter.c -o "$out/root/usr/bin/counter"
