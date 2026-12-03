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

. "$runtime/tools/sources.sh"
sections="core host-win32 abi-aarch64 arch-aarch64 windows-common windows-arm64"
sources=$(runtime_sources "$runtime" $sections)
cflags=$(runtime_cflags "$runtime" $sections)

# shellcheck disable=SC2086 # one path per word; paths contain no spaces
"$zig_bin" cc -target aarch64-windows-gnu -municode \
    -std=c11 -O2 -Wall -Wextra -Werror -Wl,--stack,4194304 \
    -I "$runtime" $cflags \
    $sources \
    -lbcrypt -luserenv -lole32 -ladvapi32 -lws2_32 \
    -o "$build_dir/elfrun-arm64.exe"
printf 'Built %s\n' "$build_dir/elfrun-arm64.exe"
