#!/bin/sh
# What tests/migrate/across.py needs, made on an x86-64 Linux host with zig: the counter guest
# (tests/matrix/counter.c) in a rootfs pack, the Linux vmia, vmia.wasm and the Windows x64 vmia
# (the engine-test build, which a Windows service runs without an AppContainer).
#
#   sh tests/migrate/across_stage.sh OUT_DIR [--no-windows]
#
# Writes OUT_DIR/counter.pack, OUT_DIR/linux/vmia, OUT_DIR/wasm/vmia.wasm and
# OUT_DIR/vmia-engine-test.exe. ZIG names zig (default: zig on PATH).
set -eu
out=${1:?usage: sh tests/migrate/across_stage.sh OUT_DIR [--no-windows]}
windows=1
[ "${2:-}" = --no-windows ] && windows=
mkdir -p "$out/root/usr/bin"
out=$(CDPATH= cd -- "$out" && pwd)
repository=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
zig=${ZIG:-zig}

build() { # name command...
    name=$1
    shift
    "$@" >"$out/$name.log" 2>&1 || { tail -n 30 "$out/$name.log" >&2; exit 1; }
}

"$zig" cc -target x86_64-linux-musl -O2 -fPIE -static -pie -Wl,-z,max-page-size=4096 \
    "$repository/tests/matrix/counter.c" -o "$out/root/usr/bin/counter"
python3 "$repository/runtime/tools/pack_rootfs.py" "$out/root" "$out/counter.pack"
rm -rf "$out/root"
build linux env ZIG="$zig" sh "$repository/runtime/tools/build_linux.sh" "$out/linux"
build wasm env ZIG="$zig" sh "$repository/runtime/tools/build_wasm.sh" "$out/wasm"
if [ -n "$windows" ]; then
    build windows sh "$repository/runtime/tools/build_windows.sh" "$out/windows" --zig "$zig" --engine-test
    cp "$out/windows/vmia-engine-test.exe" "$out/"
    rm -rf "$out/windows"
fi
