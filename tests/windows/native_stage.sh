#!/bin/sh
# Stages what tests/windows/native_smoke.py runs on Windows: the Windows x64 worker's engine-test
# build (tools/build_windows.sh --engine-test) and the guest smoke test, both made here with zig,
# so that the Windows machine needs no compiler.
#
#   sh tests/windows/native_stage.sh STAGE_DIR
#
# Environment: ZIG, the zig executable (default: zig on PATH).
set -eu
out=${1:?usage: sh tests/windows/native_stage.sh STAGE_DIR}
mkdir -p "$out"
out=$(CDPATH= cd -- "$out" && pwd)
repository=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
zig=${ZIG:-zig}
sh "$repository/runtime/tools/build_windows.sh" "$out/build" --zig "$zig" --engine-test >"$out/build.log" 2>&1 || {
    tail -n 30 "$out/build.log" >&2
    exit 1
}
cp "$out/build/vmia-engine-test.exe" "$out/"
rm -rf "$out/build"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/smoke.c" -o "$out/smoke_pie"
