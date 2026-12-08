#!/bin/sh
# Builds a Windows worker: for x86_64 (the default) the x64 worker, which runs x86-64 Linux
# programs with the shadow engine (engine/shadow/x86_64.h), as BUILD_DIR/vmia.exe; with
# --engine-test also the build that runs without the AppContainer (Wine has none) and answers the
# tests' test-only operation. For aarch64 the ARM64 worker, which runs AArch64 Linux programs with
# the AArch64 shadow engine (engine/shadow/aarch64.h), as BUILD_DIR/vmia-arm64.exe.
#
#   sh runtime/tools/build_windows.sh BUILD_DIR [--arch x86_64|aarch64] [--zig ZIG] [--engine-test]
set -eu

usage='usage: sh runtime/tools/build_windows.sh BUILD_DIR [--arch x86_64|aarch64] [--zig ZIG] [--engine-test]'
if [ "$#" -lt 1 ]; then
    printf '%s\n' "$usage" >&2
    exit 2
fi

build_dir=$1
shift
zig_bin=${ZIG:-zig}
arch=x86_64
engine_test=0

while [ "$#" -gt 0 ]; do
    case "$1" in
        --arch) arch=$2; shift 2 ;;
        --zig) zig_bin=$2; shift 2 ;;
        --engine-test) engine_test=1; shift ;;
        *) printf 'unknown option: %s\n' "$1" >&2; exit 2 ;;
    esac
done
case $arch in
    x86_64) target=win32-x86_64-worker exe=vmia.exe ;;
    aarch64) target=win32-aarch64-worker exe=vmia-arm64.exe ;;
    *) printf '%s\n' "$usage" >&2; exit 2 ;;
esac
if [ "$engine_test" = 1 ] && [ "$arch" != x86_64 ]; then
    printf '%s\n' '--engine-test builds only for x86_64' >&2
    exit 2
fi

mkdir -p "$build_dir"
build_dir=$(CDPATH= cd -- "$build_dir" && pwd)
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

. "$runtime/tools/sources.sh"
sources=$(runtime_target_sources "$runtime" "$target")
cflags="$(runtime_target_cflags "$runtime" "$target") ${EXTRA_CFLAGS:-}" # as build_linux.sh

# shellcheck disable=SC2086 # one path per word; paths contain no spaces
set -- "$zig_bin" cc -target "$arch-windows-gnu" -municode \
    -std=c11 -O2 -Wall -Wextra -Werror -Wl,--stack,4194304 \
    -I "$runtime" $cflags \
    $sources \
    -lbcrypt -luserenv -lole32 -ladvapi32 -lws2_32 -luser32 -lwinmm -lcrypt32 -lwinhttp

"$@" -o "$build_dir/$exe"
printf 'Built %s\n' "$build_dir/$exe"

if [ "$engine_test" = 1 ]; then
    "$@" -DELF_RUNTIME_ENGINE_TEST -o "$build_dir/vmia-engine-test.exe"
    printf 'Built %s\n' "$build_dir/vmia-engine-test.exe"
fi
