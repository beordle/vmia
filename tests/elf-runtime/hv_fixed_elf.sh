#!/bin/sh
# Apple HV regressions for ELF mappings, guest page faults and thread group exit.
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

python3 - "$scratch/root/pages" <<'PY'
from pathlib import Path
import sys
Path(sys.argv[1]).write_bytes(b''.join(bytes([n]) * 4096 for n in range(65)))
PY

build_fixture() {
    "${ZIG:-zig}" cc -target aarch64-linux-musl -O2 -UNDEBUG -fPIE -pie -static -Wall -Wextra -Werror \
        -Wl,-z,max-page-size=16384 "$here/fixtures/$1.c" -o "$scratch/root/$1"
}
build_fixture hv_fault_range
build_fixture hv_group_exit
build_fixture hv_sched_clock
run_hv() {
    VMIA_HOME="$scratch/state" "$vmia" run --engine hv --root "$scratch/root:immutable" "$@"
}
run_hv --debug aarch64-4k --debug hv-vcpus=1 /hv_sched_clock
run_hv --debug aarch64-4k /hv_fault_range 4096
run_hv /hv_fault_range 16384
run_hv --debug aarch64-4k --debug hv-vcpus=4 /hv_group_exit
