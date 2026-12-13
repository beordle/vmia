#!/bin/sh
# Explicit Linux integration test. Dependencies and generated images stay outside the checkout.
set -eu
out=${1:?supply a scratch directory}
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out"
out=$(cd "$out" && pwd)
deps="$out/deps/node_modules"
sh "$here/build.sh" "$out"
if ! node -e 'process.exit(typeof WebAssembly.Suspending === "function" ? 0 : 1)'; then
    set -- --experimental-wasm-jspi
else
    set --
fi
node "$@" -e 'if (!WebAssembly.Suspending || !WebAssembly.promising) throw Error("JSPI required")'
python3 "$here/kernel.py" "$deps" "$out/linux.wasm"
node "$@" "$here/boot.mjs" "$deps/unkernel/dist/node.mjs" "$out/linux.wasm" "$out/cpu.wasm" "$out/init.cpio"
