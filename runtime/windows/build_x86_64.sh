#!/bin/sh
# Builds the Windows x64 worker, which runs x86-64 Linux programs with the shadow engine or its
# ahead-of-time mode (engine/shadow/x86_64.h); with --engine-test also the build that runs without
# the AppContainer (Wine has none) and answers the tests' test-only operation.
#
#   sh runtime/windows/build_x86_64.sh BUILD_DIR [--zig ZIG] [--engine-test]
set -eu

if [ "$#" -lt 1 ]; then
    printf '%s\n' 'usage: sh runtime/windows/build_x86_64.sh BUILD_DIR [--zig ZIG] [--engine-test]' >&2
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
    -I "$runtime" $cflags \
    $sources \
    -lbcrypt -luserenv -lole32 -ladvapi32 -lws2_32

"$@" -o "$build_dir/elfrun.exe"
printf 'Built %s\n' "$build_dir/elfrun.exe"

if [ "$engine_test" = 1 ]; then
    "$@" -DELF_RUNTIME_ENGINE_TEST -o "$build_dir/elfrun-engine-test.exe"
    printf 'Built %s\n' "$build_dir/elfrun-engine-test.exe"
fi
