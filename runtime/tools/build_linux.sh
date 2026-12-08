#!/bin/sh
# Builds vmia for an x86-64 Linux host (cli/main.c with the Linux worker), which runs x86-64 Linux programs with its shadow engine
# (host/linux/engine.h).
#
#   sh runtime/tools/build_linux.sh BUILD_DIR
#
# The worker is linked static-pie against musl, compiled by zig cc for x86_64-linux-musl (ZIG,
# default: zig on PATH; zig 0.15.2, as the other checks use). CC builds with another compiler and
# its own C library instead: CC=cc is glibc's static-pie, which stays a supported build.
# EXTRA_CFLAGS adds options to every compilation (such as -DX86_SHADOW_COUNTERS=1, the engine's
# counting build: tests/perf/README.md). The worker must be a position-independent executable:
# every host mapping stays above the guest's address range. Static-pie, a process's start maps
# one file and runs no dynamic linker (its loading and relocations were about a twentieth of a
# start, refactor/08-periphery.md "启动预算"), and a fork copies fewer dirty pages.
#
# Why musl (refactor/08-periphery.md): one small C library, with no NSS and nothing loaded at run
# time, the same binary on every x86-64 Linux whatever its distribution's libc. Measured
# 2026-12-08 against glibc's worker (tests/perf, interleaved, 4-vCPU Xeon 2.1 GHz VM; ratio musl
# to glibc), once a task's socket staging was its kept transfer buffer (core/task/call_memory.h)
# and no longer a block musl's malloc gave back to the host on every receive: most cases within
# noise, start 0.89, tcp-throughput 1.02, mmap-munmap 1.08, thread creation 1.29 (musl maps a
# host thread's stack and its signal stack afresh for each guest thread; glibc keeps them).
# mimalloc linked over musl's malloc gained nothing more and made start 1.27 and posix-spawn
# 1.44-2.14 slower.
#
# SANITIZE=leak builds the leak-checking worker instead (tests/leak/run.sh): LeakSanitizer, which
# needs no shadow memory, linked as an ordinary PIE (a sanitizer's runtime is not linked
# statically), and the process's end asks for its check (host/linux/leak_check.h).
# AddressSanitizer cannot build a worker: its shadow memory lies in the guest's arena.
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_linux.sh BUILD_DIR' >&2
    exit 2
fi
mkdir -p "$1"
build_dir=$(CDPATH= cd -- "$1" && pwd)
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
if [ -n "${CC:-}" ]; then
    cc=$CC
else
    zig=${ZIG:-zig}
    if ! zig_path=$(command -v "$zig"); then
        printf 'build_linux.sh: no zig (ZIG, or zig on PATH) to build the musl worker: pip install ziglang==0.15.2, or CC=cc for a glibc build\n' >&2
        exit 1
    fi
    # One word for the compiler, as every other CC is; its name starts with zig, so the object
    # cache leaves it to zig's own (tools/objects.sh).
    cc=$build_dir/zig-cc-x86_64-linux-musl
    printf '#!/bin/sh\nexec %s cc -target x86_64-linux-musl "$@"\n' "'$zig_path'" >"$cc.tmp"
    chmod +x "$cc.tmp"
    mv "$cc.tmp" "$cc"
fi

. "$runtime/tools/sources.sh"
sources=$(runtime_target_sources "$runtime" linux-x86_64-worker)
cflags="$(runtime_target_cflags "$runtime" linux-x86_64-worker) ${EXTRA_CFLAGS:-}"
case ${SANITIZE:-} in
    '') link=-static-pie ;;
    leak)
        cflags="$cflags -fsanitize=leak -fno-omit-frame-pointer"
        link='-pie -fsanitize=leak'
        ;;
    *)
        printf 'build_linux.sh: SANITIZE=%s: only leak is supported\n' "$SANITIZE" >&2
        exit 2
        ;;
esac

# Each source compiles on its own, many at once, through the shared cache of objects
# (tools/objects.sh), into BUILD_DIR/obj.
. "$runtime/tools/objects.sh"
objects_init "$runtime"
# shellcheck disable=SC2086 # one path per word; paths contain no spaces
if ! objects=$(objects_compile "$build_dir/obj" "$cc" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -fPIE \
        -I "$runtime" $cflags -- $sources); then
    # shellcheck disable=SC2086
    objects_failed "$build_dir/obj" $sources >&2
    exit 1
fi
# The no-vector zone's objects keep to its rules (core/no_vector.h).
zone=
for source in $sources; do
    if grep -q '^#include "core/no_vector.h"' "$source"; then zone="$zone $(objects_name "$build_dir/obj" "$source")"; fi
done
# shellcheck disable=SC2086
sh "$runtime/tools/check_no_vector.sh" $zone
# shellcheck disable=SC2086
# -fPIE again at the link: zig cc links -static-pie as a fixed-address executable without it.
"$cc" -fPIE $link $objects -lpthread -o "$build_dir/vmia"
