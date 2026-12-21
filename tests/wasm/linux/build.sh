#!/bin/sh
set -eu
out=${1:?build directory required}
mkdir -p "$out"
here=$(cd "$(dirname "$0")" && pwd)
runtime=$(cd "$here/../../../runtime" && pwd)
. "$runtime/tools/sources.sh"
files=$(runtime_target_sources "$runtime" wasm32-external-aarch64)
flags=$(runtime_target_cflags "$runtime" wasm32-external-aarch64)
# shellcheck disable=SC2086
"${ZIG:-zig}" cc -target wasm32-wasi -mexec-model=reactor -msimd128 -O2 -DNDEBUG -Wall -Wextra -Werror -std=c11 \
    -D_GNU_SOURCE -I "$runtime" $flags "$here/bridge.c" $files -Wl,-z,stack-size=1048576 -o "$out/cpu.wasm"
"${ZIG:-zig}" cc -target aarch64-linux-musl -nostdlib -static -Wl,-z,max-page-size=4096 "$here/init.S" -o "$out/init"
python3 "$here/initrd.py" "$out/init" "$out/init.cpio"
# shellcheck disable=SC2086
"${ZIG:-zig}" cc -target wasm32-wasi -msimd128 -O2 -UNDEBUG -Wall -Wextra -Werror -std=c11 -D_GNU_SOURCE \
    -I "$runtime" $flags "$here/contract.c" $files -Wl,-z,stack-size=1048576 -o "$out/contract.wasm"
if command -v node >/dev/null; then
    # Within a limit (tests/wasm/bounded.py): a hang fails by name.
    rm -f "$out/.ended"
    status=0
    python3 "$here/../bounded.py" 600 "$out/.ended" node --no-warnings - "$out/contract.wasm" <<'JS' || status=$?
const {WASI} = require('node:wasi');
const wasi = new WASI({version:'preview1', returnOnExit:true});
const moduleBytes = require('node:fs').readFileSync(process.argv[2]);
process.exitCode = wasi.start(new WebAssembly.Instance(new WebAssembly.Module(moduleBytes),
  { wasi_snapshot_preview1: wasi.wasiImport }));
JS
    if [ -e "$out/.ended" ]; then
        rm -f "$out/.ended"
        printf '%s\n' 'wasm: the external CPU contract did not end in 600 s, ended'
    fi
    [ "$status" -eq 0 ] || exit "$status"
else
    echo 'wasm: no Node, skipped external CPU execution'
fi
