#!/bin/sh
# mk.sh VERSION [CFLAGS]: builds this tree's vmia.wasm, the AOT tool, and the AOT image of $WB/root
# from the profiles $WB/aot-new/p.* (recorded with --debug aot-profile), under $WB/*-VERSION.
# Needs ZIG and WB; run from the repository's top.
v=$1 flag=$2
EXTRA_CFLAGS="$flag" sh runtime/tools/build_wasm.sh "$WB/out-$v" >/dev/null 2>&1 || { echo wasm fail $v; exit 1; }
CFLAGS="$flag" sh runtime/tools/aot_build.sh "$WB/aot-tool-$v" >/dev/null 2>&1 || { echo tool fail; exit 1; }
mkdir -p "$WB/aot-$v"; set --; for p in "$WB"/aot-new/p.*; do set -- "$@" -p "$p"; done
"$WB/aot-tool-$v/vmia-aot-build" -o "$WB/aot-$v/img.idx" --target wasm32 --guest x86_64 --root "$WB/root" "$@" > "$WB/aot-$v/build.log" 2>&1
echo $v $(grep -o "[0-9]* bytes of code" "$WB/aot-$v/build.log")
node runtime/embed/js/node.mjs --wasm "$WB/out-$v/vmia.wasm" --aot "$WB/aot-$v/img.idx" --image b="$WB/root.pack" \
  run --debug aot=stats b /bin/busybox sh -c 'i=0; while [ $i -lt 2000 ]; do i=$((i+1)); done' 2>&1 | tail -1
