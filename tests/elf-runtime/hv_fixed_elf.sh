#!/bin/sh
# Regression for demand-mapping fixed-address Linux ELF image pages on Apple HV.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$here/../.." && pwd)
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
mkdir "$scratch/root"

if [ "$#" -eq 0 ]; then
    sh "$repo/runtime/tools/build_macos.sh" "$scratch/worker"
    vmia=$scratch/worker/vmia
else
    vmia=$1
fi

"${ZIG:-zig}" cc -target aarch64-linux-musl -nostdlib -static -Wl,-z,max-page-size=16384 \
    "$here/fixtures/hv_fixed_aarch64.S" -o "$scratch/root/echo"
status=0
output=$(VMIA_HOME="$scratch/state" "$vmia" run --engine hv --root "$scratch/root:ro" /echo) || status=$?
if [ "$status" -ne 0 ]; then
    printf 'HV failed to run fixed-address ARM64 ELF (exit %s)\n' "$status" >&2
    exit 1
fi
if [ "$output" != 'fixed ELF via HV' ]; then
    printf 'Unexpected fixed ELF output: %s\n' "$output" >&2
    exit 1
fi
printf 'Fixed-address Linux ELF ran via HV.\n'

"${ZIG:-zig}" cc -target aarch64-linux-musl -O2 -static -Wl,-z,max-page-size=16384 \
    "$here/fixtures/futex_shared.c" -o "$scratch/root/futex_shared"
VMIA_HOME="$scratch/state" "$vmia" run --engine hv --root "$scratch/root:ro" /futex_shared
