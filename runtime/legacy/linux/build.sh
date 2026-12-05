#!/bin/sh
set -eu

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    printf '%s\n' 'usage: sh runtime/legacy/linux/build.sh OUTPUT_TEMPLATE [linux architecture: aarch64 or x86_64]' >&2
    exit 2
fi
out=$1
target=${2:-}
source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
mkdir -p "$(dirname -- "$out")"
if [ -n "${ZIG:-}" ]; then
    case "$target" in aarch64|x86_64) ;; *)
        printf '%s\n' 'ZIG builds require aarch64 or x86_64' >&2
        exit 2
    esac
    set -- "$ZIG" cc -target "$target-linux-musl"
else
    if [ "$(uname -s)" != Linux ] || { [ -n "$target" ] && [ "$target" != "$(uname -m)" ]; }; then
        printf '%s\n' 'Set ZIG to a Zig executable for cross-compilation' >&2
        exit 2
    fi
    set -- "${CC:-cc}"
fi
core_dir="$source_dir/../core"
curl_libs=
if [ "${VMIA_DOH:-0}" = 1 ] || [ "${VMIA_S3:-0}" = 1 ]; then
    curl_flags=$(pkg-config --static --cflags libcurl)
    curl_libs=$(pkg-config --static --libs libcurl)
    set -- "$@" $curl_flags
fi
if [ "${VMIA_DOH:-0}" = 1 ]; then set -- "$@" -DVMIA_DOH; fi
if [ "${VMIA_S3:-0}" = 1 ]; then set -- "$@" -DVMIA_S3; fi
"$@" -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -static -pthread \
    "$source_dir/launcher.c" "$source_dir/runtime.c" "$source_dir/filesystem.c" \
    "$source_dir/memory.c" "$source_dir/state.c" "$source_dir/network.c" "$source_dir/entry.S" \
    "$source_dir/checkpoint.c" "$source_dir/registers.c" "$source_dir/session.c" \
    "$source_dir/checkpoint_s3.c" "$source_dir/checkpoint_pager.c" \
    "$source_dir/../bundle/payload.c" "$source_dir/../bundle/tar.c" \
    "$core_dir/elf.c" "$core_dir/linux.c" "$core_dir/mm.c" "$core_dir/vfs.c" \
    "$core_dir/../../core/mm/pager.c" \
    "$core_dir/fd_table.c" "$core_dir/file_io.c" "$core_dir/waiter.c" "$core_dir/dns.c" \
    "$core_dir/egress.c" "$core_dir/socket.c" "$core_dir/netlink.c" \
    "$core_dir/session_checkpoint.c" "$core_dir/job_control.c" -lm $curl_libs -o "$out"
