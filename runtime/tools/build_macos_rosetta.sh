#!/bin/sh
# Builds the Rosetta runtime: vmia for x86-64 at OUTPUT, which Rosetta runs, and which is also the
# worker of its instances (host/darwin/launch.c): it runs linux/amd64 programs.
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_macos_rosetta.sh OUTPUT' >&2
    exit 2
fi
if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
    printf '%s\n' 'build on Apple Silicon macOS' >&2
    exit 2
fi

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
output=$1
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
. "$source_dir/tools/sources.sh"
sources=$(runtime_target_sources "$source_dir" darwin-x86_64-vmia)
cflags="$(runtime_target_cflags "$source_dir" darwin-x86_64-vmia) ${EXTRA_CFLAGS:-}"

set --
if [ -n "${VMIA_X86_COMPAT_UNICORN:-}" ]; then
    unicorn_archive="$VMIA_X86_COMPAT_UNICORN/lib/libunicorn.a"
    if ! xcrun nm -arch x86_64 -gUj "$unicorn_archive" | grep -Fxq '_uc_vmia_shared_x86_v2'; then
        printf '%s\n' 'WoW64 requires an x86_64 Unicorn 2.1.4 build with runtime/host/darwin/unicorn-2.1.4-shared-x86.patch' >&2
        exit 2
    fi
    # shellcheck disable=SC2046 # one path per word; paths contain no spaces
    set -- $(runtime_target_sources "$source_dir" darwin-x86_64-compat) -DVMIA_X86_COMPAT_UNICORN \
        -I "$VMIA_X86_COMPAT_UNICORN/include" "$unicorn_archive"
fi
cocoa_src=$(runtime_sources "$source_dir" display-cocoa)
cocoa_obj="$stage/display_cocoa.o"
gpu_metal_obj="$stage/gpu_metal.o"
xcrun clang -arch x86_64 -O2 -Wall -Wextra -Werror -fobjc-arc -I "$source_dir" -c "$(runtime_sources "$source_dir" darwin-metal)" -o "$gpu_metal_obj"
xcrun clang -arch x86_64 -O2 -Wall -Wextra -Werror -fobjc-arc -I "$source_dir" -c $cocoa_src -o "$cocoa_obj"
# shellcheck disable=SC2086 # one path or flag per word; paths contain no spaces
xcrun clang -arch x86_64 -O2 -Wall -Wextra -Werror -DVMIA_HAS_COCOA -I "$source_dir" $cflags $sources "$cocoa_obj" "$gpu_metal_obj" \
    -framework IOKit -framework CoreFoundation -framework CFNetwork -framework Security \
    -framework Cocoa -framework QuartzCore -framework IOSurface -framework ImageIO -framework Metal \
    -Wl,-headerpad,0x1000 -Wl,-no_fixup_chains "$@" -o "$stage/vmia"
# An x86-64 guest's addresses below 4 GiB: a page zero of one page, a reservation segment over the
# rest, not position-independent (tools/macho_low.py, which renumbers the dyld information's
# segments: hence no chained fixups above).
python3 "$source_dir/tools/macho_low.py" "$stage/vmia"
codesign --force --sign - "$stage/vmia"
codesign --verify --strict "$stage/vmia"
mkdir -p -- "$(dirname -- "$output")"
mv -f -- "$stage/vmia" "$output"
