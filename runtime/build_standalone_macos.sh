#!/bin/sh
set -eu

out_path=${1:-dist/vmia}
source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out_dir=$(dirname -- "$out_path")
mkdir -p "$out_dir"

stage=$(mktemp -d "${TMPDIR:-/tmp}/vmia-standalone.XXXXXX")
trap 'rm -rf "$stage"' EXIT

ELFRUN_BUILD_NETWORK=1 sh "$source_dir/build.sh" "$stage/rt"

elfrun="$stage/rt/elfrun"
bundle="$stage/rt/ELFRuntimeWorker.app"
worker="$bundle/Contents/MacOS/ELFRuntimeWorker"
plist="$bundle/Contents/Info.plist"
sig="$bundle/Contents/_CodeSignature/CodeResources"

embed_id=$(cat "$elfrun" "$worker" "$plist" "$sig" | /usr/bin/shasum -a 256 | awk '{print substr($1,1,16)}')

header="$stage/embedded_runtime.h"
{
    printf '#ifndef VMIA_EMBEDDED_RUNTIME_H\n#define VMIA_EMBEDDED_RUNTIME_H\n'
    printf '#define VMIA_EMBED_ID "%s"\n' "$embed_id"
    /usr/bin/xxd -i -n embedded_elfrun "$elfrun"
    /usr/bin/xxd -i -n embedded_worker "$worker"
    /usr/bin/xxd -i -n embedded_info_plist "$plist"
    /usr/bin/xxd -i -n embedded_code_resources "$sig"
    printf '#endif\n'
} >"$header"

xcrun clang -std=c11 -O2 -Wall -Wextra -Werror -DVMIA_EMBED_RUNTIME -I "$stage" \
    "$source_dir/cli/vmia.c" "$source_dir/cli/images.c" "$source_dir/cli/instances.c" \
    "$source_dir/cli/runtime_locate.c" "$source_dir/cli/gui.c" "$source_dir/display/wayland.c" "$source_dir/display/display_cocoa.m" \
    -fobjc-arc -framework Cocoa -framework QuartzCore -framework IOSurface -o "$out_path"
strip -x "$out_path"
codesign --force --sign - "$out_path"

printf 'Built standalone macOS binary: %s (%s)\n' "$out_path" "$(ls -lh "$out_path" | awk '{print $5}')"
otool -L "$out_path"
