#!/bin/sh
# Builds vmia for an x86-64 Linux host (cli/main.c with the Linux worker), which runs x86-64 Linux programs with its shadow engine
# (host/linux/engine.h).
#
#   sh runtime/tools/build_linux.sh BUILD_DIR
#
# CC selects the compiler (default: cc); EXTRA_CFLAGS adds options to every compilation (such as
# -DX86_SHADOW_COUNTERS=1, the engine's counting build: tests/perf/README.md). The worker must be
# a position-independent executable: every host mapping stays above the guest's address range.
# It is linked static-pie against the C library: a process's start then maps one file and runs no
# dynamic linker (its loading and relocations were about a twentieth of a start,
# refactor/08-periphery.md "启动预算"), and a fork copies fewer dirty pages. glibc's static
# getaddrinfo (host/posix/fetch.c) reads only files and DNS: no NSS module is loaded.
#
# CC='zig cc -target x86_64-linux-musl' builds the same worker static-pie against musl, and it
# passes the Linux guest tests (WORKER_CC=... sh tests/linux/run.sh OUT). Measured 2026-12-08
# (tests/perf, interleaved, 4-vCPU Xeon 2.1 GHz VM, ratios to glibc's worker), once a task's
# socket staging was its kept transfer buffer (core/task/call_memory.h) and no longer a block
# musl's malloc gave back to the host on every receive: most cases within noise, start 0.89,
# tcp-throughput 1.02 (1.40-1.62 before), mmap-munmap 1.08 (1.24-1.59 before), thread 1.29.
# mimalloc linked over musl's malloc changed nothing more but made start 1.27 and posix-spawn
# 1.44-2.14. So glibc stays the default; the thread gap is musl's pthread_create (glibc keeps
# exited threads' stacks for the next).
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
cc=${CC:-cc}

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
