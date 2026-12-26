#!/bin/sh
# Build the Android ARM64 Bionic dynamic-PIE vmia worker + CLI binary.
#
# Usage:
#   sh runtime/tools/build_android.sh BUILD_DIR [--api 31] [--arch aarch64]
#
# Unlike Linux musl static-pie (build_linux.sh), Android targets Bionic dynamic PIE
# (/system/bin/linker64) so runtime dlopen() can load Android's /system/lib64/libvulkan.so
# (hardware GPU Vulkan or SwiftShader/Ranchu Vulkan) and libvk_swiftshader.so.
#
# Compiler lookup order:
#   1. $CC if explicitly set
#   2. $ANDROID_NDK_HOME / $ANDROID_NDK_ROOT / $ANDROID_HOME/ndk/* / ~/Library/Android/sdk/ndk/*
set -eu

arch=aarch64
api=31
out_dir=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --arch)
            shift
            arch=${1:?missing arch}
            ;;
        --arch=*)
            arch=${1#--arch=}
            ;;
        --api)
            shift
            api=${1:?missing api}
            ;;
        --api=*)
            api=${1#--api=}
            ;;
        -*)
            printf '%s\n' 'usage: sh runtime/tools/build_android.sh BUILD_DIR [--api 31] [--arch aarch64]' >&2
            exit 2
            ;;
        *)
            if [ -n "$out_dir" ]; then
                printf '%s\n' 'usage: sh runtime/tools/build_android.sh BUILD_DIR [--api 31] [--arch aarch64]' >&2
                exit 2
            fi
            out_dir=$1
            ;;
    esac
    shift
done
if [ -z "$out_dir" ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_android.sh BUILD_DIR [--api 31] [--arch aarch64]' >&2
    exit 2
fi

case "$arch" in
    aarch64)
        target=linux-aarch64-worker
        triple="aarch64-linux-android${api}"
        ;;
    *)
        printf 'build_android.sh: unsupported arch %s (expected aarch64)\n' "$arch" >&2
        exit 2
        ;;
esac

mkdir -p "$out_dir"
build_dir=$(CDPATH= cd -- "$out_dir" && pwd)
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

find_ndk_clang() {
    for host_tag in darwin-arm64 darwin-x86_64 linux-x86_64; do
        for ndk_root in \
            "${ANDROID_NDK_HOME:-}" \
            "${ANDROID_NDK_ROOT:-}" \
            "${ANDROID_HOME:-}/ndk/"* \
            "${HOME:-}/Library/Android/sdk/ndk/"* \
            "${HOME:-}/Android/Sdk/ndk/"*; do
            [ -n "$ndk_root" ] && [ -d "$ndk_root" ] || continue
            cand="$ndk_root/toolchains/llvm/prebuilt/$host_tag/bin/${triple}-clang"
            if [ -x "$cand" ]; then
                printf '%s\n' "$cand"
                return 0
            fi
        done
    done
    return 1
}

if [ -n "${CC:-}" ]; then
    cc=$CC
elif cc=$(find_ndk_clang); then
    :
else
    printf 'build_android.sh: Android NDK clang (%s-clang) not found; set ANDROID_NDK_HOME or CC\n' "$triple" >&2
    exit 1
fi

. "$runtime/tools/sources.sh"
sources=$(runtime_target_sources "$runtime" "$target")
cflags="$(runtime_target_cflags "$runtime" "$target") ${EXTRA_CFLAGS:-}"

. "$runtime/tools/objects.sh"
objects_init "$runtime"

# shellcheck disable=SC2086 # one path per word; paths contain no spaces
if ! objects=$(objects_compile "$build_dir/obj" "$cc" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -fPIE \
        -I "$runtime" $cflags -- $sources); then
    # shellcheck disable=SC2086
    objects_failed "$build_dir/obj" $sources >&2
    exit 1
fi

# Android Bionic ships pthread inside libc.so; link dynamically against Bionic so
# dlopen("libvulkan.so") / libvk_swiftshader.so work at runtime.
# shellcheck disable=SC2086
"$cc" -fPIE -pie $objects -ldl -lm -o "$build_dir/vmia"
