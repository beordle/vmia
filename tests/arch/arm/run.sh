#!/bin/sh
# The AArch32 front end of the IR against an ARM CPU (test_ir_diff.c): built by zig for ARM Linux, it
# runs under qemu-arm, or natively on a host that runs 32-bit ARM programs.
#
#   ZIG=.../zig sh tests/arch/arm/run.sh [COUNT [SEED]]
#
# Skipped, and said so, without zig or qemu-arm.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../../runtime" && pwd)
zig=${ZIG:-zig}
if ! command -v "$zig" >/dev/null 2>&1; then
    echo "tests/arch/arm: skipped: needs zig"
    exit 0
fi
case $(uname -m) in
arm*) runner= ;;
*)
    qemu=$(command -v qemu-arm-static || command -v qemu-arm || :)
    if [ -z "$qemu" ]; then
        echo "tests/arch/arm: skipped: needs qemu-arm (qemu-user) or an ARM host"
        exit 0
    fi
    runner="$qemu -cpu max" ;;
esac
. "$runtime/tools/sources.sh"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

# shellcheck disable=SC2046 # one path or flag a word
"$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a15 -static -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror \
    -UNDEBUG -fno-sanitize=all -I "$runtime" $(runtime_target_cflags "$runtime" arch-arm-tests) \
    "$here/test_ir_diff.c" $(runtime_target_sources "$runtime" arch-arm-tests) -lm -o "$out/test_ir_diff"
# It takes half a minute; one that ran away into its data is stopped, and fails.
# shellcheck disable=SC2086 # the runner's words
timeout -k 10 900 $runner "$out/test_ir_diff" "$@"
