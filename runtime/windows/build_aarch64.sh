#!/bin/sh
set -eu

if [ "$#" -lt 1 ]; then
    printf '%s\n' 'usage: sh runtime/windows/build_aarch64.sh BUILD_DIR [--zig ZIG]' >&2
    exit 2
fi

build_dir=$1
shift
zig_bin=${ZIG:-zig}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --zig) zig_bin=$2; shift 2 ;;
        *) printf 'unknown option: %s\n' "$1" >&2; exit 2 ;;
    esac
done

mkdir -p "$build_dir"
build_dir=$(CDPATH= cd -- "$build_dir" && pwd)
platform=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$platform/.." && pwd)

"$zig_bin" cc -target aarch64-windows-gnu \
    -std=c11 -O2 -Wall -Wextra -Werror -Wl,--stack,4194304 \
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
    "$runtime/core/dns.c" \
    "$runtime/core/egress.c" \
    "$runtime/arch/aarch64/shadow_emit.c" \
    "$runtime/arch/aarch64/shadow_entry.S" \
    "$platform/win_hal.c" \
    "$platform/host_dir.c" \
    "$platform/memory.c" \
    "$platform/rootfs.c" \
    "$platform/fd_events.c" \
    "$platform/aarch64_worker.c" \
    -lbcrypt -lws2_32 \
    -o "$build_dir/elfrun-arm64.exe"
printf 'Built %s\n' "$build_dir/elfrun-arm64.exe"
