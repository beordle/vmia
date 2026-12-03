#!/bin/sh
# Builds the Linux x86-64 worker, which runs x86-64 Linux programs with its shadow or AOT engine
# (linux/engine.h).
#
#   sh runtime/linux/build.sh BUILD_DIR
#
# CC selects the compiler (default: cc). The worker must be a position-independent executable:
# every host mapping stays above the guest's address range.
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh runtime/linux/build.sh BUILD_DIR' >&2
    exit 2
fi
mkdir -p "$1"
build_dir=$(CDPATH= cd -- "$1" && pwd)
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cc=${CC:-cc}

. "$runtime/tools/sources.sh"
sections="core host-linux abi-x86_64 arch-x86_64 shadow-x86_64 linux-x86_64"
sources=$(runtime_sources "$runtime" $sections)
cflags=$(runtime_cflags "$runtime" $sections)

# shellcheck disable=SC2086 # one path per word; paths contain no spaces
"$cc" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -fPIE -pie -I "$runtime" $cflags \
    $sources -lpthread -o "$build_dir/elfrun-linux"
