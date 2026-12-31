#!/bin/sh
# Makes the image of code made ahead of time that a page's site ships for what the page runs, from
# what ran in it (refactor/39-aot.md, section 10.23): SITE/rootfs-mt.aot, its modules and its manifest,
# or rootfs.aot's without --mt.
#
#   sh runtime/tools/aot_page_image.sh [--mt] SITE TRAINING...
#
# A TRAINING is a directory that holds what the page's vmiaAotTraining() gave: `profile`, and each
# region's bytes in a file of its own; node.mjs's --aot-profile DIR/profile --aot-regions DIR write the
# same. The page must run the vmia.wasm of this tree: an image of another translator is refused by it.
# Needs a C compiler for the tool (CC).
set -eu

mt=
name=rootfs.aot
if [ "${1:-}" = --mt ]; then
    mt=--mt
    name=rootfs-mt.aot
    shift
fi
if [ "$#" -lt 2 ]; then
    printf '%s\n' 'usage: sh runtime/tools/aot_page_image.sh [--mt] SITE TRAINING...' >&2
    exit 2
fi
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
index=$1/$name
shift
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

sh "$runtime/tools/aot_build.sh" $mt "$work"
mkdir "$work/regions"
n=0
for training in "$@"; do
    n=$((n + 1))
    cp "$training/profile" "$work/$n.profile"
    find "$training" -maxdepth 1 -type f ! -name profile ! -name order -exec cp {} "$work/regions/" \;
done
set --
for profile in "$work"/*.profile; do set -- "$@" -p "$profile"; done
rm -rf "${index:?}" "$index.d" "$index.json"
"$work/vmia-aot-build" -o "$index" --target wasm32 --guest x86_64 --keep-all --root "$work/regions" "$@"
python3 "$runtime/tools/aot_manifest.py" "$index"
