#!/bin/sh
# Build the native bridge's guest components (runtime/refactor/60-native-bridge.md, section 6.1), which
# run AArch64 JNI libraries inside an x86-64 Android process on `vmia run --isa aarch64`.
#
# Usage:
#   sh runtime/tools/build_guest_bridge.sh OUT_DIR
#
# Output layout, as the files stand in /system/lib64:
#   OUT_DIR/libvmia_bridge.so        x86-64, what Android's libnativebridge loads
#   OUT_DIR/arm64/vmia_bridge_arm    AArch64, started by it through the arm64 image's linker64
#   OUT_DIR/arm64/cpuinfo            what an app of this ABI finds in /proc/cpuinfo
# Neither holds any code of a C library: they are linked against shells of its names
# (guest/bridge/api/libc.txt), which are not part of the output.
set -eu

if [ $# -ne 1 ]; then
    echo "usage: $0 OUT_DIR" >&2
    exit 2
fi
OUT_DIR=$1
RUNTIME="$(cd "$(dirname "$0")/.." && pwd)"
. "$RUNTIME/tools/sources.sh"
ZIG="${ZIG:-zig}"
mkdir -p "$OUT_DIR/arm64"
shells=$(mktemp -d)
trap 'rm -rf "$shells"' EXIT

CFLAGS="-nostdlib -fno-builtin -fno-stack-protector -fvisibility=hidden -O2 -g0 -Wall -Wextra -Werror -I$RUNTIME -I$RUNTIME/guest/bridge"

shell() { # arch library
    mkdir -p "$shells/$1"
    "$ZIG" cc -target "$1-linux-musl" -shared -fPIC -nostdlib -Wl,-soname,"$2.so" \
        "$(runtime_sources "$RUNTIME" "guest-bridge-$2-$1")" -o "$shells/$1/$2.so"
}
shell x86_64 libc
shell x86_64 libdl
shell aarch64 libc
shell aarch64 libdl
shell aarch64 libdl_android

# shellcheck disable=SC2046,SC2086 # words; no path here contains a space
"$ZIG" cc -target x86_64-linux-musl -mcpu=x86_64 -shared -fPIC $CFLAGS -Wl,-soname,libvmia_bridge.so -Wl,--no-undefined \
    -Wl,-z,max-page-size=4096 $(runtime_target_sources "$RUNTIME" guest-bridge) \
    "$shells/x86_64/libc.so" "$shells/x86_64/libdl.so" -o "$OUT_DIR/libvmia_bridge.so"
# shellcheck disable=SC2046,SC2086
"$ZIG" cc -target aarch64-linux-musl -pie -fPIE $CFLAGS -Wl,--no-undefined -Wl,-z,max-page-size=4096 \
    -Wl,--dynamic-linker=/system/bin/linker64 $(runtime_target_sources "$RUNTIME" guest-bridge-arm) \
    "$shells/aarch64/libc.so" "$shells/aarch64/libdl.so" "$shells/aarch64/libdl_android.so" -o "$OUT_DIR/arm64/vmia_bridge_arm"
cp "$RUNTIME/guest/bridge/etc/cpuinfo" "$OUT_DIR/arm64/cpuinfo"
for file in libvmia_bridge.so arm64/vmia_bridge_arm; do
    echo "built $OUT_DIR/$file ($(wc -c <"$OUT_DIR/$file" | tr -d ' ') bytes)"
done
