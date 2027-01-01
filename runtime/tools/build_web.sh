#!/bin/sh
# Builds the browser page into one static directory (refactor/39-terminals.md, section 6): the page
# (runtime/embed/web/), the embedder every JavaScript host shares (runtime/embed/js/vmia.mjs,
# net.mjs), the Wisp client (runtime/embed/wisp/client.mjs, protocol.mjs; ?wisp=wss://RELAY/),
# xterm.js (runtime/third_party/xterm/), vmia.wasm (tools/build_wasm.sh) and rootfs.pack, an
# ELFROOT image of ROOTFS (tools/pack_rootfs.py; an Alpine minirootfs, as AGENTS.md fetches it), and
# beside it rootfs.aot and rootfs.aot.d/, the code made ahead of time of it for this vmia.wasm
# (tools/aot_wasm_image.sh; refactor/39-aot.md, sections 7 and 10). The pack is also
# rootfs-SHA256.pack, its name its content's digest (site.json's pack): the page loads that one and
# names it as the root source of its snapshots, so that a snapshot finds the very pack it was taken
# on after the site is built again (refactor/39-terminals.md, section 6.3).
#
#   sh runtime/tools/build_web.sh [--sdk DIR] [--wisp wss://RELAY/ [--wisp-ticket PATH]]
#       [--repo https://URL] [--aot-opt default|aggressive|max] [--wasm-opt PATH]
#       [--app APP.json] [--single-file OUT.html] ROOTFS OUT_DIR
#
# --sdk DIR takes a prebuilt @vmia/runtime installation, skipping Zig and offline AOT.
# Single-file HTML needs the source build.
# --wisp names the site's default relay (site.json): the page's guest has a network without
# ?wisp=, and ?wisp=off turns it off. Without --wisp there is no default. --wisp-ticket names where
# the site mints the relay's tickets (the page's Worker: /ticket; refactor/40-wisp.md, section 7.2):
# the page then fetches one for each WebSocket to the default relay. site.json holds what the page
# takes from the site (refactor/39-terminals.md, section 6). --repo is the project's repository, which
# the page's banner links to (GitHub, How it works: its README); default https://github.com/beordle/vmia,
# the repository the installers download from (install.sh's REPO); --repo '' for no links.
# --app makes the page one program's own: APP.json is site.json's `app` (refactor/40-display.md,
# section 4.1). What it names (posters, snapshots) is for the caller to put into OUT_DIR.
#
# Needs zig (ZIG) and python3; for the code made ahead of time Node (NODE, default: node on PATH)
# and a C compiler (CC), without which it says so and the page interprets everything (about a
# minute: most of it is the interpreter running the commands the image's profile is made of). Any
# web server can serve OUT_DIR; runtime/embed/web/serve.mjs is one with nothing but Node. The module
# objects go to OUT_DIR/.build, which the page does not use.
set -eu

sdk=
relay=
ticket=
repo=https://github.com/beordle/vmia
app=
single_file=
aot_opt=default
wasm_opt=
while [ "$#" -gt 0 ]; do
    case "${1:-}" in
        --wisp)
            [ "$#" -ge 2 ] || { printf '%s\n' 'build_web: --wisp requires a URL' >&2; exit 2; }
            relay=$2
            shift 2
            case $relay in
                ws://*|wss://*) ;;
                *) printf 'build_web: --wisp takes a ws:// or wss:// URL, not %s\n' "$relay" >&2; exit 2 ;;
            esac
            ;;
        --wisp-ticket)
            [ "$#" -ge 2 ] || { printf '%s\n' 'build_web: --wisp-ticket requires a path' >&2; exit 2; }
            ticket=$2
            shift 2
            ;;
        --app)
            [ "$#" -ge 2 ] && [ -f "$2" ] || { printf '%s\n' 'build_web: --app requires a JSON file' >&2; exit 2; }
            app=$2
            shift 2
            ;;
        --repo)
            [ "$#" -ge 2 ] || { printf '%s\n' 'build_web: --repo requires a URL' >&2; exit 2; }
            case $2 in
                https://* | '') repo=$2 ;;
                *) printf '%s\n' 'build_web: --repo takes an https:// URL, or nothing' >&2; exit 2 ;;
            esac
            shift 2
            ;;
        --sdk)
            [ -n "${2:-}" ] || { echo 'build_web: --sdk requires an installed SDK directory' >&2; exit 2; }
            sdk=$2
            shift 2
            ;;
        --single-file)
            [ "$#" -ge 2 ] || { printf '%s\n' 'build_web: --single-file requires an output path' >&2; exit 2; }
            single_file=$2
            shift 2
            ;;
        --aot-opt)
            [ "$#" -ge 2 ] || { printf '%s\n' 'build_web: --aot-opt requires default|aggressive|max' >&2; exit 2; }
            aot_opt=$2
            shift 2
            ;;
        --aot-opt=*)
            aot_opt=${1#--aot-opt=}
            shift
            ;;
        --wasm-opt)
            [ "$#" -ge 2 ] || { printf '%s\n' 'build_web: --wasm-opt requires a path' >&2; exit 2; }
            wasm_opt=$2
            shift 2
            ;;
        *) break ;;
    esac
done
case "$aot_opt" in
    default|aggressive|max) ;;
    *) printf 'build_web: --aot-opt takes default, aggressive, or max, not %s\n' "$aot_opt" >&2; exit 2 ;;
esac
if [ "$#" -ne 2 ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_web.sh [--sdk DIR] [--wisp wss://RELAY/ [--wisp-ticket PATH]] [--repo https://URL] [--aot-opt default|aggressive|max] [--wasm-opt PATH] [--app APP.json] [--single-file OUT.html] ROOTFS OUT_DIR' >&2
    exit 2
fi
if [ -n "$ticket" ] && [ -z "$relay" ]; then
    printf '%s\n' 'build_web: --wisp-ticket needs --wisp' >&2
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

if [ -n "$sdk" ]; then
    # Single-file HTML inlines repository JS and the AOT builder embeds this tree's translator.
    [ -z "$single_file" ] || { echo 'build_web: --single-file requires a source build' >&2; exit 2; }
    python3 "$runtime/tools/wasm_sdk.py" web "$out" --sdk "$sdk"
else
    sh "$runtime/tools/build_wasm.sh" "$out/.build"
    sh "$runtime/tools/build_wasm.sh" "$out/.build" --mt
    python3 "$runtime/tools/wasm_sdk.py" web "$out" --build "$out/.build"
fi
python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$rootfs" "$out/rootfs.pack"
rm -f "$out"/rootfs-*.pack
pack=rootfs-$(python3 -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest())' "$out/rootfs.pack").pack
ln -f "$out/rootfs.pack" "$out/$pack" 2>/dev/null || cp "$out/rootfs.pack" "$out/$pack"
# The same pack as gzip's, which the page takes and the browser unpacks (site.json's packed; embed/web/
# worker.mjs): 3.5 of 8.0 MB for Alpine's minirootfs, from any static server. Not named .gz: servers
# exist that then send it as an encoding, already unpacked by the time the page has it. rootfs.pack stays: a
# lazy root and a snapshot's root source read it by ranges and by its digest.
python3 -c 'import gzip, sys
data = open(sys.argv[1], "rb").read()
open(sys.argv[2], "wb").write(gzip.compress(data, 9, mtime=0))' "$out/rootfs.pack" "$out/rootfs.gzpack"
rm -rf "$out/rootfs.aot" "$out/rootfs.aot.d" "$out/rootfs.aot.json"
if [ -n "$sdk" ]; then
    echo 'build_web: using packaged runtime without ahead-of-time images'
elif "${NODE:-node}" --version >/dev/null 2>&1; then
    if [ -n "$wasm_opt" ]; then
        sh "$runtime/tools/aot_wasm_image.sh" --opt "$aot_opt" --wasm-opt "$wasm_opt" "$out/vmia.wasm" "$rootfs" "$out/rootfs.pack" >"$out/.build/aot.log" 2>&1 ||
            { cat "$out/.build/aot.log" >&2; exit 1; }
    else
        sh "$runtime/tools/aot_wasm_image.sh" --opt "$aot_opt" "$out/vmia.wasm" "$rootfs" "$out/rootfs.pack" >"$out/.build/aot.log" 2>&1 ||
            { cat "$out/.build/aot.log" >&2; exit 1; }
    fi
    tail -n 1 "$out/.build/aot.log"
    python3 "$runtime/tools/aot_manifest.py" "$out/rootfs.aot"
else
    printf '%s\n' 'build_web: no Node (NODE): no code made ahead of time, the page interprets everything'
fi
cp "$runtime/embed/web/index.html" "$runtime/embed/web/mini_desktop.html" "$runtime/embed/web/page.mjs" "$runtime/embed/web/worker.mjs" \
    "$runtime/embed/web/app.mjs" "$runtime/embed/web/app.css" "$runtime/embed/web/desktop.mjs" "$runtime/embed/web/screen.mjs" "$runtime/embed/web/keys.mjs" "$runtime/embed/web/input.mjs" \
    "$runtime/embed/web/gl.mjs" "$runtime/embed/web/gl_state.mjs" "$runtime/embed/web/gl_buffers.mjs" "$runtime/embed/web/gl_contents.mjs" "$runtime/embed/web/webgpu_gl.mjs" "$runtime/embed/web/webgpu_vk.mjs" "$runtime/embed/web/glsl2wgsl.wasm" "$runtime/embed/web/audio.mjs" "$runtime/embed/web/mixer.mjs" \
    "$runtime/embed/web/translator.mjs" "$runtime/embed/web/downloads.mjs" "$runtime/embed/web/downloads_worker.mjs" "$runtime/embed/web/store.mjs" "$runtime/embed/web/installer.mjs" "$runtime/embed/web/workspace_store.mjs" "$out/"
# The one-line installers of the native vmia (refactor/51-release.md): the page's site serves them
# (curl -fsSL https://play.wisp.me/install.sh | sh); they download from GitHub Releases.
cp "$runtime/../install.sh" "$runtime/../install.ps1" "$out/"
# What the page takes from the site (page.mjs): each key only when it has a value.
python3 -c 'import json, os, sys
pairs = zip(sys.argv[3::2], sys.argv[4::2])
app = {"app": json.load(open(sys.argv[2], encoding="utf-8"))} if sys.argv[2] else {}
packed = {"url": "rootfs.gzpack", "size": os.path.getsize(sys.argv[1])}
print(json.dumps({**{key: value for key, value in pairs if value}, "packed": packed, **app}, indent=1))' \
    "$out/rootfs.pack" "$app" pack "$pack" wisp "$relay" ticket "$ticket" repo "$repo" >"$out/site.json"
mkdir -p "$out/probe"
cp "$runtime/embed/web/probe/index.html" "$runtime/embed/web/probe/probe.mjs" "$runtime/embed/web/probe/worker.mjs" \
    "$out/probe/"
mkdir -p "$out/vendor/xterm"
cp "$runtime/third_party/xterm/xterm.mjs" "$runtime/third_party/xterm/xterm.css" \
    "$runtime/third_party/xterm/addon-fit.mjs" "$runtime/third_party/xterm/LICENSE" \
    "$runtime/third_party/xterm/LICENSE-addon-fit" "$out/vendor/xterm/"
# The example programs the page offers (refactor/39-terminals.md, section 6.6): each unit of the
# guest-examples target built static against musl for x86-64 and AArch64, and the list the page reads.
rm -rf "$out/examples"
if "${ZIG:-zig}" version >/dev/null 2>&1; then
    . "$runtime/tools/sources.sh"
    mkdir -p "$out/examples"
    listed=
    for source in $(runtime_target_sources "$runtime" guest-examples); do
        name=$(basename "$source" .c)
        for arch in x86_64 aarch64; do
            "${ZIG:-zig}" cc -target "$arch-linux-musl" -Os -static -s -Wall -Wextra -Werror "$source" \
                -o "$out/examples/$name-$arch"
            listed="$listed${listed:+,}{\"name\": \"$name\", \"arch\": \"$arch\", \"file\": \"$name-$arch\"}"
        done
    done
    printf '[%s]\n' "$listed" >"$out/examples/examples.json"
else
    printf '%s\n' 'build_web: no zig (ZIG): the page offers no example programs'
fi
printf 'build_web: %s (vmia.wasm %s KiB, rootfs.pack %s KiB, compressed %s KiB)\n' "$out" \
    "$(($(wc -c <"$out/vmia.wasm") / 1024))" "$(($(wc -c <"$out/rootfs.pack") / 1024))" \
    "$(($(wc -c <"$out/rootfs.gzpack") / 1024))"
if [ -n "$single_file" ]; then
    python3 "$runtime/tools/build_html.py" --wasm "$out/vmia.wasm" --rootfs "$out/rootfs.pack" \
        ${relay:+--wisp "$relay"} -o "$single_file"
fi
