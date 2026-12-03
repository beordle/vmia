#!/bin/sh
set -eu

if [ "$#" -lt 1 ]; then
    printf '%s\n' 'usage: sh runtime/windows/build_x86_64_shadow.sh BUILD_DIR [--zig ZIG] [--engine-test]' >&2
    exit 2
fi

build_dir=$1
shift
zig_bin=${ZIG:-zig}
engine_test=0

while [ "$#" -gt 0 ]; do
    case "$1" in
        --zig) zig_bin=$2; shift 2 ;;
        --engine-test) engine_test=1; shift ;;
        *) printf 'unknown option: %s\n' "$1" >&2; exit 2 ;;
    esac
done

mkdir -p "$build_dir"
build_dir=$(CDPATH= cd -- "$build_dir" && pwd)
platform=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$platform/.." && pwd)

set -- "$zig_bin" cc -target x86_64-windows-gnu -municode \
    -std=c11 -O2 -Wall -Wextra -Werror -Wl,--stack,4194304 \
    -DELF_RUNTIME_X86_SHADOW \
    -I "$runtime" \
    "$runtime/core/elf.c" \
    "$runtime/core/linux.c" \
    "$runtime/core/futex.c" \
    "$runtime/core/waiter.c" \
    "$runtime/core/pipe.c" \
    "$runtime/core/epoll.c" \
    "$runtime/core/mm.c" \
    "$runtime/core/signal.c" \
    "$runtime/core/namecodec.c" \
    "$runtime/core/vfs.c" \
    "$runtime/core/netlink.c" \
    "$runtime/core/vdso.c" \
    "$runtime/core/fd_table.c" \
    "$runtime/core/file_io.c" \
    "$runtime/core/fd_events.c" \
    "$runtime/core/socket.c" \
    "$runtime/arch/x86_64/shadow_emit.c" \
    "$runtime/arch/x86_64/shadow_entry.S" \
    "$platform/x86_shadow.c" \
    "$platform/win_hal.c" \
    "$platform/host_dir.c" \
    "$platform/worker.c" \
    "$platform/memory.c" \
    "$platform/rootfs.c" \
    "$platform/fd_events.c" \
    "$platform/launcher.c" \
    -lbcrypt -luserenv -lole32 -ladvapi32 -lws2_32

"$@" -o "$build_dir/elfrun-shadow.exe"
printf 'Built %s\n' "$build_dir/elfrun-shadow.exe"

if [ "$engine_test" = 1 ]; then
    "$@" -DELF_RUNTIME_ENGINE_TEST -o "$build_dir/elfrun-shadow-engine-test.exe"
    printf 'Built %s\n' "$build_dir/elfrun-shadow-engine-test.exe"
fi
