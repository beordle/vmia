#!/bin/sh
# When a replaced chunk of guest memory is used again (tests/wasm/chunk_pool.c;
# runtime/refactor/34-wasm.md, section 4.0.2): builds the chunk pool of vmia-mt.wasm with the test, for
# wasm32 with atomics, and runs it in Node.
#
#   sh tests/wasm/chunk_pool.sh BUILD_DIR
#
# Needs zig (ZIG) and Node (NODE); without Node it builds and says so (exit 0).
set -eu
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
runtime=$repo/runtime
. "$runtime/tools/sources.sh"
sources=$(runtime_target_sources "$runtime" wasm32-pool-tests)
cflags=$(runtime_target_cflags "$runtime" wasm32-pool-tests)
# One thread, so its memory is not a shared one; the atomic instructions are valid on it as well.
# shellcheck disable=SC2086 # one path or option per word
"${ZIG:-zig}" cc -target wasm32-wasi -matomics -mbulk-memory -msimd128 -O2 -UNDEBUG -Wall -Wextra -Werror -std=c11 \
    -D_GNU_SOURCE -I "$runtime" $cflags "$repo/tests/wasm/chunk_pool.c" $sources \
    -Wl,-z,stack-size=1048576 -o "$out/chunk_pool.wasm"
node=${NODE:-$(command -v node || :)}
if [ -z "$node" ] || ! "$node" --version >/dev/null 2>&1; then
    printf '%s\n' 'wasm: no Node (NODE): built chunk_pool.wasm, ran nothing'
    exit 0
fi
"$node" --no-warnings - "$out/chunk_pool.wasm" <<'JS'
const {WASI} = require('node:wasi');
const wasi = new WASI({version: 'preview1', returnOnExit: true});
const pool = new WebAssembly.Module(require('node:fs').readFileSync(process.argv[2]));
process.exitCode = wasi.start(new WebAssembly.Instance(pool, {wasi_snapshot_preview1: wasi.wasiImport}));
JS
