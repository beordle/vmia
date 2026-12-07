#!/bin/sh
# Builds and runs the no-JIT prototype (runtime/refactor/32-no-jit.md, "原型"). Not part of any
# check; nothing in runtime/ uses it.
#
#   sh tests/proto/no-jit/build.sh OUT_DIR [ENGINE...]
#
# The guest: kernels.c built by zig for aarch64 (no SIMD, no libc, no relocations), its .text as a
# blob (OUT_DIR/guest.bin) that the interpreter loads at guest address 0x10000. Then the interpreter
# twice: for aarch64 Linux, run under qemu-aarch64 (native there is the blob itself, called
# directly), and for this host when it is x86-64 Linux (native is kernels.c compiled for x86-64).
# ZIG: the zig executable (default: zig on PATH). QEMU: qemu-aarch64 (default: on PATH).
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=$1
shift
mkdir -p "$out"
zig=${ZIG:-zig}
qemu=${QEMU:-qemu-aarch64}
flags="-O2 -fno-vectorize -fno-slp-vectorize -fno-builtin -fno-jump-tables -fno-stack-protector"

$zig cc -target aarch64-linux-musl -mcpu=generic $flags -DKERNELS_GUEST -fno-pic -g0 \
    -fno-unwind-tables -fno-asynchronous-unwind-tables -c "$here/kernels.c" -o "$out/guest.o"
llvm-objcopy -O binary -j .text "$out/guest.o" "$out/guest.bin"

# shellcheck disable=SC2086 # flags is a list of words
$zig cc -target aarch64-linux-musl -mcpu=generic -O2 -static -Wall -Wextra -Werror \
    "$here/interp.c" -o "$out/interp-aarch64"
# shellcheck disable=SC2086
$zig cc -target aarch64-linux-musl -mcpu=generic $flags -c "$here/kernels.c" -o "$out/kernels-aarch64.o"
$zig cc -target aarch64-linux-musl -mcpu=generic -O2 -static -Wall -Wextra -Werror "$here/pinned.c" \
    "$here/pinned_aarch64.S" "$out/kernels-aarch64.o" -o "$out/pinned-aarch64"
if [ "$(uname -m)" = x86_64 ]; then
    # shellcheck disable=SC2086
    clang $flags -c "$here/kernels.c" -o "$out/kernels-x86_64.o"
    clang -O2 -Wall -Wextra -Werror "$here/interp.c" "$out/kernels-x86_64.o" -o "$out/interp-x86_64"
    clang -O2 -Wall -Wextra -Werror "$here/pinned.c" "$out/kernels-x86_64.o" -o "$out/pinned-x86_64"
fi

echo "== aarch64 interpreter under $qemu (ratios only)"
$qemu "$out/interp-aarch64" "$out/guest.bin" "$@"
echo "== k_loop with pinned registers, under $qemu"
$qemu "$out/pinned-aarch64"
if [ -x "$out/interp-x86_64" ]; then
    echo "== x86-64 interpreter on this host's CPU"
    "$out/interp-x86_64" "$out/guest.bin" "$@"
    echo "== k_loop with pinned registers, on this host's CPU"
    "$out/pinned-x86_64"
fi
