#!/bin/sh
# Build the bare-syscall guest GLES 3.0 / EGL 1.4 shared libraries
# (libGLESv2.so.2 and libEGL.so.1) with zero libc dependency.
#
# Usage:
#   sh runtime/tools/build_guest_gles.sh OUT_DIR [ARCH] [--strip-debug]
#
# ARCH is x86_64, aarch64, or all (default: all).
# Output layout:
#   OUT_DIR/x86_64/libGLESv2.so.2, libEGL.so.1 (+ symlinks libGLESv2.so, libEGL.so)
#   OUT_DIR/aarch64/libGLESv2.so.2, libEGL.so.1 (+ symlinks libGLESv2.so, libEGL.so)
set -eu

if [ $# -lt 1 ]; then
    echo "usage: $0 OUT_DIR [x86_64|aarch64|all] [--strip-debug]" >&2
    exit 2
fi

OUT_DIR="$1"
ARCH="${2:-all}"
strip_debug="${3:-}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
RUNTIME="$ROOT/runtime"
. "$RUNTIME/tools/sources.sh"
ZIG="${ZIG:-zig}"

GLESV2_SRCS="$(runtime_target_sources "$RUNTIME" guest-glesv2)"
EGL_SRCS="$(runtime_target_sources "$RUNTIME" guest-egl)"
GL_SRCS="$(runtime_target_sources "$RUNTIME" guest-gl)"
VULKAN_SRCS="$(runtime_target_sources "$RUNTIME" guest-vulkan)"

build_one() {
    arch="$1"
    target="${arch}-linux-musl"
    dir="$OUT_DIR/$arch"
    mkdir -p "$dir"
    CFLAGS="-target $target -shared -fPIC -nostdlib -fno-builtin -O2 -Wall -Wextra -Werror -I$RUNTIME -I$RUNTIME/guest/gles"
    # The Wasm linker cannot strip debug paths from ELF libraries embedded as data.
    if [ "$strip_debug" = "--strip-debug" ]; then
        CFLAGS="$CFLAGS -g0 -Wl,--strip-debug"
    fi
    # shellcheck disable=SC2086
    "$ZIG" cc $CFLAGS \
        -Wl,-soname,libGLESv2.so.2 -Wl,--no-undefined \
        $GLESV2_SRCS \
        -o "$dir/libGLESv2.so.2"
    # shellcheck disable=SC2086
    "$ZIG" cc $CFLAGS \
        -Wl,-soname,libEGL.so.1 -Wl,--no-undefined \
        $EGL_SRCS \
        "$dir/libGLESv2.so.2" \
        -o "$dir/libEGL.so.1"
    # shellcheck disable=SC2086
    "$ZIG" cc $CFLAGS \
        -Wl,-soname,libGL.so.1 -Wl,--allow-shlib-undefined \
        $GL_SRCS \
        "$dir/libGLESv2.so.2" \
        -o "$dir/libGL.so.1"
    # shellcheck disable=SC2086
    "$ZIG" cc $CFLAGS \
        -Wl,-soname,libvulkan_vmia.so -Wl,--no-undefined \
        $VULKAN_SRCS \
        -o "$dir/libvulkan_vmia.so"
    ln -sf libGLESv2.so.2 "$dir/libGLESv2.so"
    ln -sf libEGL.so.1 "$dir/libEGL.so"
    ln -sf libGL.so.1 "$dir/libGL.so"
    ln -sf libGL.so.1 "$dir/libGLX.so.0"
    echo "built $arch: $dir/libGLESv2.so.2 ($(wc -c < "$dir/libGLESv2.so.2" | tr -d ' ') bytes), $dir/libEGL.so.1 ($(wc -c < "$dir/libEGL.so.1" | tr -d ' ') bytes), $dir/libGL.so.1 ($(wc -c < "$dir/libGL.so.1" | tr -d ' ') bytes), $dir/libvulkan_vmia.so ($(wc -c < "$dir/libvulkan_vmia.so" | tr -d ' ') bytes)"
}

case "$ARCH" in
    x86_64|aarch64)
        build_one "$ARCH"
        ;;
    all)
        build_one x86_64
        build_one aarch64
        ;;
    *)
        echo "unknown arch: $ARCH (expected x86_64, aarch64, or all)" >&2
        exit 2
        ;;
esac
