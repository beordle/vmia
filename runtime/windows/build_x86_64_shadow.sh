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

. "$runtime/tools/sources.sh"
sections="core host-win32 abi-x86_64 arch-x86_64 windows-common windows-x64 shadow-x86_64"
sources=$(runtime_sources "$runtime" $sections)
cflags=$(runtime_cflags "$runtime" $sections)

# shellcheck disable=SC2086 # one path per word; paths contain no spaces
set -- "$zig_bin" cc -target x86_64-windows-gnu -municode \
    -std=c11 -O2 -Wall -Wextra -Werror -Wl,--stack,4194304 \
    -DELF_RUNTIME_X86_SHADOW \
    -I "$runtime" $cflags \
    $sources \
    -lbcrypt -luserenv -lole32 -ladvapi32 -lws2_32

"$@" -o "$build_dir/elfrun-shadow.exe"
printf 'Built %s\n' "$build_dir/elfrun-shadow.exe"

if [ "$engine_test" = 1 ]; then
    "$@" -DELF_RUNTIME_ENGINE_TEST -o "$build_dir/elfrun-shadow-engine-test.exe"
    printf 'Built %s\n' "$build_dir/elfrun-shadow-engine-test.exe"
fi
