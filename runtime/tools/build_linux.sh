#!/bin/sh
# Builds vmia for an x86-64 Linux host (cli/main.c with the Linux worker), which runs x86-64 Linux programs with its shadow engine
# (host/linux/engine.h).
#
#   sh runtime/tools/build_linux.sh BUILD_DIR
#
# The worker is linked static-pie against musl, by any C compiler that builds for it (below: zig
# cc first, an Alpine cc, musl-gcc). CC builds with another compiler and its own C library instead:
# CC=cc is glibc's static-pie, which stays a supported build.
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
# SANITIZE=undefined builds the worker with UndefinedBehaviorSanitizer (tests/ubsan/run.sh): it has
# no shadow memory either, and its reports go on (recoverable), each to UBSAN_OPTIONS's log_path.
# Not -fsanitize=function: the worker calls the code its engine generates through function
# pointers, and that code has no type signature before it for the check to read. The no-vector
# zone (core/no_vector.h) cannot call the sanitizer's runtime, which uses vector registers while
# the guest's are live: its sources check the same with -fsanitize-trap, an inline ud2 for each.
# AddressSanitizer cannot build a worker: its shadow memory lies in the guest's arena.
set -eu

arch=x86_64
dynamic=0
out_dir=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --arch)
            shift
            arch=${1:?missing arch}
            ;;
        --arch=*)
            arch=${1#--arch=}
            ;;
        --dynamic)
            dynamic=1
            ;;
        -*)
            printf '%s\n' 'usage: sh runtime/tools/build_linux.sh BUILD_DIR [--arch x86_64|aarch64] [--dynamic]' >&2
            exit 2
            ;;
        *)
            if [ -n "$out_dir" ]; then
                printf '%s\n' 'usage: sh runtime/tools/build_linux.sh BUILD_DIR [--arch x86_64|aarch64]' >&2
                exit 2
            fi
            out_dir=$1
            ;;
    esac
    shift
done
if [ -z "$out_dir" ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_linux.sh BUILD_DIR [--arch x86_64|aarch64]' >&2
    exit 2
fi
case "$arch" in
    x86_64)  target=linux-x86_64-worker; zig_target=x86_64-linux-musl ;;
    aarch64) target=linux-aarch64-worker; zig_target=aarch64-linux-musl ;;
    *)
        printf 'build_linux.sh: unsupported arch %s (expected x86_64 or aarch64)\n' "$arch" >&2
        exit 2
        ;;
esac
mkdir -p "$out_dir"
build_dir=$(CDPATH= cd -- "$out_dir" && pwd)
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
# The compiler: CC; else one that builds for musl, the first of:
# - zig cc (ZIG, or zig on PATH): one pinned toolchain (0.15.2) whatever the distribution, which
#   carries musl and the kernel's headers, and the one that builds every other host's worker;
#   a release tarball or `pip install ziglang==0.15.2`, nothing to install system-wide;
# - cc when its own C library is musl (Alpine);
# - musl-gcc (musl-tools on Debian and Ubuntu).
if [ -n "${CC:-}" ]; then
    cc=$CC
elif zig_path=$(command -v "${ZIG:-zig}"); then
    # One word for the compiler, as every other CC is; its name starts with zig, so the object
    # cache leaves it to zig's own (tools/objects.sh).
    cc=$build_dir/zig-cc-$zig_target
    printf '#!/bin/sh\nexec %s cc -target %s "$@"\n' "'$zig_path'" "$zig_target" >"$cc.tmp"
    chmod +x "$cc.tmp"
    mv "$cc.tmp" "$cc"
elif cc -dumpmachine 2>/dev/null | grep -q musl; then
    cc=cc
elif command -v musl-gcc >/dev/null 2>&1; then
    cc=musl-gcc
else
    printf '%s\n' 'build_linux.sh: no C compiler for musl: zig (ZIG; pip install ziglang==0.15.2, or a release' \
        '  tarball), musl-gcc (apt install musl-tools), CC=... for another, or CC=cc for a glibc build' >&2
    exit 1
fi

. "$runtime/tools/sources.sh"
sources=$(runtime_target_sources "$runtime" "$target")
cflags="$(runtime_target_cflags "$runtime" "$target") ${EXTRA_CFLAGS:-}"
# The kernel's own headers (linux/, asm/, asm-generic/): glibc's compilers and zig cc have them,
# but a C library that is not the system's own may come without, as musl leaves them to the
# system (musl-gcc of musl-tools has musl's headers alone). Then the system's three, and nothing
# else of /usr/include: glibc's headers must not mix with musl's.
hwcap_header=asm/hwcap2.h
[ "$arch" = "aarch64" ] && hwcap_header=asm/hwcap.h
if ! printf '#include <linux/futex.h>\n#include <%s>\n' "$hwcap_header" | "$cc" -E -x c - >/dev/null 2>&1; then
    asm=
    for directory in "/usr/include/$(uname -m)-linux-gnu/asm" /usr/include/asm; do
        if [ -d "$directory" ]; then asm=$directory; break; fi
    done
    if [ -z "$asm" ] || [ ! -d /usr/include/linux ] || [ ! -d /usr/include/asm-generic ]; then
        printf 'build_linux.sh: %s has no Linux kernel headers, nor has the system (linux-libc-dev, linux-headers)\n' "$cc" >&2
        exit 1
    fi
    kernel_headers=$build_dir/kernel-headers
    rm -rf "$kernel_headers"
    mkdir "$kernel_headers"
    ln -s /usr/include/linux "$kernel_headers/linux"
    ln -s /usr/include/asm-generic "$kernel_headers/asm-generic"
    ln -s "$asm" "$kernel_headers/asm"
    cflags="$cflags -isystem $kernel_headers"
fi
case ${SANITIZE:-} in
    '')
        if [ "$dynamic" = 1 ]; then
            case $(basename -- "$cc") in
                zig*) link='-pie -dynamic' ;;
                *)    link='-pie' ;;
            esac
        else
            link=-static-pie
        fi
        ;;
    leak)
        cflags="$cflags -fsanitize=leak -fno-omit-frame-pointer"
        link='-pie -fsanitize=leak'
        ;;
    undefined)
        cflags="$cflags -fsanitize=undefined -fno-sanitize=function -fno-omit-frame-pointer"
        zone_cflags='-fsanitize-trap=undefined'
        link='-pie -fsanitize=undefined'
        ;;
    *)
        printf 'build_linux.sh: SANITIZE=%s: only leak and undefined are supported\n' "$SANITIZE" >&2
        exit 2
        ;;
esac

# Each source compiles on its own, many at once, through the shared cache of objects
# (tools/objects.sh), into BUILD_DIR/obj.
. "$runtime/tools/objects.sh"
objects_init "$runtime"
# The no-vector zone's sources (core/no_vector.h) apart, when the build gives them flags of their own.
zone_sources= other_sources=$sources
if [ -n "${zone_cflags:-}" ]; then
    other_sources=
    for source in $sources; do
        if grep -q '^#include "core/no_vector.h"' "$source"; then zone_sources="$zone_sources $source"
        else other_sources="$other_sources $source"; fi
    done
fi
# shellcheck disable=SC2086 # one path per word; paths contain no spaces
if ! objects=$(objects_compile "$build_dir/obj" "$cc" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -fPIE \
        -I "$runtime" $cflags -- $other_sources); then
    # shellcheck disable=SC2086
    objects_failed "$build_dir/obj" $other_sources >&2
    exit 1
fi
if [ -n "$zone_sources" ]; then
    # shellcheck disable=SC2086
    if ! zone_objects=$(objects_compile "$build_dir/obj" "$cc" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror \
            -fPIE -I "$runtime" $cflags $zone_cflags -- $zone_sources); then
        # shellcheck disable=SC2086
        objects_failed "$build_dir/obj" $zone_sources >&2
        exit 1
    fi
    objects="$objects $zone_objects"
fi
# The no-vector zone's objects keep to its rules (core/no_vector.h), x86-64 only.
if [ "$arch" = "x86_64" ]; then
    zone=
    for source in $sources; do
        if grep -q '^#include "core/no_vector.h"' "$source"; then zone="$zone $(objects_name "$build_dir/obj" "$source")"; fi
    done
    # shellcheck disable=SC2086
    sh "$runtime/tools/check_no_vector.sh" $zone
fi
# shellcheck disable=SC2086
# -fPIE again at the link: zig cc links -static-pie as a fixed-address executable without it.
"$cc" -fPIE $link $objects -lpthread -lm -o "$build_dir/vmia"
