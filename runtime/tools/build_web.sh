#!/bin/sh
# Builds the browser page into one static directory (refactor/39-terminals.md, section 6): the page
# (runtime/embed/web/), the embedder every JavaScript host shares (runtime/embed/js/vmia.mjs,
# net.mjs), the Wisp client (runtime/embed/wisp/client.mjs, protocol.mjs; ?wisp=wss://RELAY/),
# xterm.js (runtime/third_party/xterm/), vmia.wasm (tools/build_wasm.sh) and rootfs.pack, an
# ELFROOT image of ROOTFS (tools/pack_rootfs.py; an Alpine minirootfs, as AGENTS.md fetches it).
#
#   sh runtime/tools/build_web.sh ROOTFS OUT_DIR
#
# Needs zig (ZIG) and python3. Any web server can serve OUT_DIR; runtime/embed/web/serve.mjs is one
# with nothing but Node. The module objects go to OUT_DIR/.build, which the page does not use.
set -eu

if [ "$#" -ne 2 ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_web.sh ROOTFS OUT_DIR' >&2
    exit 2
fi
rootfs=$1
if [ ! -x "$rootfs/bin/busybox" ] && [ ! -x "$rootfs/bin/sh" ]; then
    printf 'build_web: %s has no /bin/sh\n' "$rootfs" >&2
    exit 1
fi
mkdir -p "$2"
out=$(CDPATH= cd -- "$2" && pwd)
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

sh "$runtime/tools/build_wasm.sh" "$out/.build"
cp "$out/.build/vmia.wasm" "$out/vmia.wasm"
python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$rootfs" "$out/rootfs.pack"
cp "$runtime/embed/web/index.html" "$runtime/embed/web/page.mjs" "$runtime/embed/web/worker.mjs" \
    "$runtime/embed/js/vmia.mjs" "$runtime/embed/js/net.mjs" "$out/"
mkdir -p "$out/wisp"
cp "$runtime/embed/wisp/client.mjs" "$runtime/embed/wisp/protocol.mjs" "$out/wisp/"
mkdir -p "$out/vendor/xterm"
cp "$runtime/third_party/xterm/xterm.mjs" "$runtime/third_party/xterm/xterm.css" \
    "$runtime/third_party/xterm/addon-fit.mjs" "$runtime/third_party/xterm/LICENSE" \
    "$runtime/third_party/xterm/LICENSE-addon-fit" "$out/vendor/xterm/"
printf 'build_web: %s (vmia.wasm %s KiB, rootfs.pack %s KiB)\n' "$out" \
    "$(($(wc -c <"$out/vmia.wasm") / 1024))" "$(($(wc -c <"$out/rootfs.pack") / 1024))"
