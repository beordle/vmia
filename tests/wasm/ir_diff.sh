#!/bin/sh
# The IR's WebAssembly back end (runtime/arch/ir/wasm.h) against the IR interpreter
# (refactor/39-aot.md, section 5): builds tests/wasm/ir_wasm_diff.c for wasm32-wasi with the IR and
# its x86-64 front end, and runs it in Node: random IR blocks, blocks of random x86-64-v3-crypto
# instructions (VEX and the rest), then x86-64 blocks lifted from VMIA_TEST_ROOTFS's /bin/busybox,
# each seed's cases run both ways and compared.
#
#   sh tests/wasm/ir_diff.sh [--mt] BUILD_DIR [SEEDS [CASES]]
#
# Needs zig (ZIG) and Node (NODE); without Node it builds and says so (exit 0). SEEDS (default 8)
# seeds of CASES (default 3000) cases in each mode. Exits 1 at the first difference.
set -eu

target="-target wasm32-wasi"
ldflags=
if [ "${1:-}" = --mt ]; then
    shift
    # Match the shared memory imported by code generated for vmia-mt.wasm.
    target="$target -pthread -matomics -mbulk-memory"
    ldflags="-Wl,--shared-memory -Wl,--max-memory=4294901760"
fi
if [ "$#" -lt 1 ]; then
    printf '%s\n' 'usage: sh tests/wasm/ir_diff.sh [--mt] BUILD_DIR [SEEDS [CASES]]' >&2
    exit 2
fi
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
seeds=${2:-8}
cases=${3:-3000}
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
runtime=$repo/runtime
zig=${ZIG:-zig}

. "$runtime/tools/sources.sh"
sources=$(runtime_target_sources "$runtime" wasm32-ir-tests)
cflags=$(runtime_target_cflags "$runtime" wasm32-ir-tests)
. "$runtime/tools/objects.sh"
objects_init "$runtime"
objects=$(objects_compile "$out/obj" "$zig" cc $target -std=c11 -D_GNU_SOURCE -O2 -msimd128 \
    -Wall -Wextra -Werror -I "$runtime" -I "$runtime/host/nommu" $cflags -- $sources) || {
    objects_failed "$out/obj" $sources >&2
    exit 1
}
"$zig" cc $target -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -I "$runtime" -I "$runtime/host/nommu" $cflags \
    -o "$out/ir_wasm_diff.wasm" "$repo/tests/wasm/ir_wasm_diff.c" $objects \
    $ldflags -Wl,--import-table -Wl,-z,stack-size=1048576

node=${NODE:-$(command -v node || :)}
if [ -z "$node" ] || ! "$node" --version >/dev/null 2>&1; then
    printf '%s\n' 'ir_diff: no Node (NODE): built ir_wasm_diff.wasm, ran nothing'
    exit 0
fi
# With the branch hints the modules carry (arch/ir/wasm.h), where Node still has them behind a flag.
hints=--experimental-wasm-branch-hinting
"$node" "$hints" -e 0 >/dev/null 2>&1 || hints=--no-warnings
# Each run ends within a limit far above its time (tests/wasm/bounded.py, as tests/wasm/run.sh's runs):
# one that has not ended by then is ended and fails by name.
limit=1800
run() { # mode seed cases [file]
    rm -f "$out/.ended"
    status=0
    python3 "$repo/tests/wasm/bounded.py" "$limit" "$out/.ended" \
        "$node" --no-warnings "$hints" "$repo/tests/wasm/ir_wasm_diff.mjs" "$out/ir_wasm_diff.wasm" "$@" || status=$?
    if [ -e "$out/.ended" ]; then
        rm -f "$out/.ended"
        printf 'ir_diff: %s, seed %s: did not end in %s s, ended\n' "$1" "$2" "$limit"
        exit 1
    fi
    return "$status"
}
seed=1
while [ "$seed" -le "$seeds" ]; do
    run cfg "$seed" "$cases"
    run loops "$seed" "$cases"
    run flags "$seed" "$cases"
    run ir "$seed" "$cases"
    run vex "$seed" "$cases"
    run x87 "$seed" "$cases"
    seed=$((seed + 1))
done
busybox=${VMIA_TEST_ROOTFS:+$VMIA_TEST_ROOTFS/bin/busybox}
if [ -n "$busybox" ] && [ -f "$busybox" ]; then
    file=$(CDPATH= cd -- "$(dirname -- "$busybox")" && pwd -P)/$(basename -- "$busybox")
    seed=1
    while [ "$seed" -le "$seeds" ]; do
        run x86 "$seed" "$cases" "/host$file"
        seed=$((seed + 1))
    done
else
    printf '%s\n' 'ir_diff: no VMIA_TEST_ROOTFS with /bin/busybox: no x86-64 blocks'
fi
