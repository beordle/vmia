#!/bin/sh
set -eu

if [ "$#" -lt 1 ]; then
    printf '%s\n' 'usage: sh runtime/windows/build_x86_64_shadow.sh BUILD_DIR [--zig ZIG] [--alpine-rootfs DIR | --desktop-template] [--curl-prefix DIR --openssl-prefix DIR] [--engine-test]' >&2
    exit 2
fi

build_dir=$1
shift
zig_bin=${ZIG:-zig}
engine_test=0
alpine_rootfs=
desktop_template=0
curl_prefix=
openssl_prefix=

while [ "$#" -gt 0 ]; do
    case "$1" in
        --zig) zig_bin=$2; shift 2 ;;
        --alpine-rootfs) alpine_rootfs=$2; shift 2 ;;
        --desktop-template) desktop_template=1; shift ;;
        --curl-prefix) curl_prefix=$2; shift 2 ;;
        --openssl-prefix) openssl_prefix=$2; shift 2 ;;
        --engine-test) engine_test=1; shift ;;
        *) printf 'unknown option: %s\n' "$1" >&2; exit 2 ;;
    esac
done

if [ -n "$alpine_rootfs" ] && [ "$desktop_template" -eq 1 ]; then
    printf '%s\n' 'Use either --alpine-rootfs or --desktop-template' >&2
    exit 2
fi
if { [ -n "$curl_prefix" ] && [ -z "$openssl_prefix" ]; } ||
   { [ -z "$curl_prefix" ] && [ -n "$openssl_prefix" ]; }; then
    printf '%s\n' 'Strict DNS requires both --curl-prefix and --openssl-prefix' >&2
    exit 2
fi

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
    "$runtime/core/job_control.c" \
    "$runtime/core/fd_events.c" \
    "$runtime/core/socket.c" \
    "$runtime/core/dns.c" \
    "$runtime/core/egress.c" \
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

output=elfrun-shadow
if [ -n "$alpine_rootfs" ]; then
    stage=$(mktemp -d "${TMPDIR:-/tmp}/vmia-windows.XXXXXX")
    trap 'rm -rf "$stage"' EXIT
    python3 "$platform/pack_rootfs.py" "$alpine_rootfs" "$stage/alpine-rootfs.bin"
    "$zig_bin" cc -target x86_64-windows-gnu -c -Wa,-I,"$stage" \
        "$platform/rootfs_blob.S" -o "$stage/rootfs.o"
    set -- "$@" -DVMIA_LINKED_ROOTFS "$stage/rootfs.o"
    output=vmia
fi
if [ "$desktop_template" -eq 1 ]; then
    output=vmia-template
fi
if [ -n "$alpine_rootfs" ] || [ "$desktop_template" -eq 1 ]; then
    set -- "$@" -DVMIA_EMBED_ALPINE "$platform/desktop_process.c" "$platform/unix_pair.c" \
        "$runtime/bundle/payload.c" "$runtime/bundle/tar.c" -liphlpapi
fi
if [ -n "$curl_prefix" ]; then
    openssl_lib="$openssl_prefix/lib"
    if [ ! -f "$openssl_lib/libssl.a" ]; then openssl_lib="$openssl_prefix/lib64"; fi
    set -- "$@" -DVMIA_DOH -DCURL_STATICLIB -I "$curl_prefix/include" "$curl_prefix/lib/libcurl.a" \
        "$openssl_lib/libssl.a" "$openssl_lib/libcrypto.a" \
        -lcrypt32 -lsecur32 -lws2_32 -liphlpapi -lgdi32 -luser32
fi

"$@" -o "$build_dir/$output.exe"
printf 'Built %s\n' "$build_dir/$output.exe"

if [ "$engine_test" = 1 ]; then
    "$@" -DELF_RUNTIME_ENGINE_TEST -o "$build_dir/$output-engine-test.exe"
    printf 'Built %s\n' "$build_dir/$output-engine-test.exe"
fi
