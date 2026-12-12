#!/bin/sh
# Use the same release build for the standalone modules and the JavaScript package.
set -eu
version=${1:?expected version}
out=${2:?expected output directory}
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
sh "$root/runtime/tools/release_artifact.sh" wasm "$version" "$out"
python3 "$root/runtime/tools/wasm_sdk.py" pack "$version" "$out"
