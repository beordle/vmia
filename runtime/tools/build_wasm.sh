#!/bin/sh
# Compiles core/ for wasm32 with the WebAssembly host (target wasm32-core in sources.txt;
# refactor/34-wasm.md, milestone M0). It links nothing yet: it says which units do not compile
# for a 32-bit wasm target, and why.
#
#   sh runtime/tools/build_wasm.sh BUILD_DIR
#
# Needs zig 0.15.2 (ZIG, default: zig), whose clang and wasi-libc it uses. Prints, for each unit
# that did not compile, what the compiler said, then how many of how many compiled, and exits 1
# when one did not. EXTRA_CFLAGS adds options to every compilation.
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_wasm.sh BUILD_DIR' >&2
    exit 2
fi
mkdir -p "$1"
build_dir=$(CDPATH= cd -- "$1" && pwd)
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
zig=${ZIG:-zig}

. "$runtime/tools/sources.sh"
sources=$(runtime_target_sources "$runtime" wasm32-core)
cflags="$(runtime_target_cflags "$runtime" wasm32-core) ${EXTRA_CFLAGS:-}"

. "$runtime/tools/objects.sh"
objects_init "$runtime"
# The same language as the Linux build (build_linux.sh): C11 with the C library's extensions;
# wasi-libc keeps clock() behind _WASI_EMULATED_PROCESS_CLOCKS (host_thread_cpu_ns).
status=0
# shellcheck disable=SC2086 # one path per word; paths contain no spaces
objects=$(objects_compile "$build_dir/obj" "$zig" cc -target wasm32-wasi -std=c11 -D_GNU_SOURCE -D_WASI_EMULATED_PROCESS_CLOCKS -O2 \
    -Wall -Wextra -Werror -I "$runtime" $cflags -- $sources) || status=1
total=$(printf '%s\n' $sources | wc -l)
compiled=$(printf '%s\n' $objects | grep -c . || :)
if [ "$status" -ne 0 ]; then
    # shellcheck disable=SC2086
    objects_failed "$build_dir/obj" $sources >&2
fi
printf 'wasm32: %s of %s units compiled\n' "$compiled" "$total"
exit "$status"
