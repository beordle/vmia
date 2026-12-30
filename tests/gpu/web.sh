#!/bin/sh
# What virglrenderer's resources hold, on a browser's WebGL2 (test_contents.c): the vendored renderer and
# the page's GL (host/wasm/gl.c, embed/web/gl.mjs), in headless Chromium.
#
#   ZIG=.../zig sh tests/gpu/web.sh OUT_DIR PLAYWRIGHT_PACKAGE_DIRECTORY
#
# NODE names Node.js. Exits 1 when an image differs.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
zig=${ZIG:-zig}
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
playwright=$2

. "$runtime/tools/sources.sh"
. "$runtime/tools/objects.sh"
objects_init "$runtime"
target='-target wasm32-wasi -msimd128 -mbulk-memory'
flags="$(runtime_cflags "$runtime" virglrenderer) $(runtime_cflags "$runtime" virglrenderer-wasi)"
third=$(runtime_sources "$runtime" virglrenderer; runtime_sources "$runtime" virglrenderer-wasi)
ours="$(runtime_sources "$runtime" virgl-web-test) $here/test_contents.c"
# shellcheck disable=SC2046,SC2086 # lists of words; paths contain no spaces
objects=$(objects_compile "$out/obj" "$zig" cc $target -std=gnu11 -D_GNU_SOURCE -D_WASI_EMULATED_PROCESS_CLOCKS -O2 -w \
    -I "$runtime" -I "$runtime/core" $flags -- $third $ours) || {
    objects_failed "$out/obj" $third $ours
    exit 1
}
# shellcheck disable=SC2086
"$zig" cc $target -O2 -o "$out/test_contents.wasm" $objects -lwasi-emulated-process-clocks -lwasi-emulated-signal -Wl,-z,stack-size=1048576
"${NODE:-node}" "$here/web.mjs" "$playwright" "$out/test_contents.wasm"
