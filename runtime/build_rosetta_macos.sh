#!/bin/sh
set -eu

if [ "$#" -ne 1 ] && { [ "$#" -ne 3 ] || [ "${2:-}" != --embed ]; }; then
    printf '%s\n' 'usage: sh runtime/build_rosetta_macos.sh OUTPUT [--embed ELF]' >&2
    exit 2
fi
if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
    printf '%s\n' 'build on Apple Silicon macOS' >&2
    exit 2
fi

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
output=$1
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
. "$source_dir/tools/sources.sh"
launcher_sources=$(runtime_target_sources "$source_dir" darwin-rosetta-launcher)
launcher_cflags=$(runtime_target_cflags "$source_dir" darwin-rosetta-launcher)
worker_sources=$(runtime_target_sources "$source_dir" darwin-x86_64-worker)
worker_cflags=$(runtime_target_cflags "$source_dir" darwin-x86_64-worker)

if [ "$#" -eq 3 ]; then
    set -- -Xlinker -sectcreate -Xlinker __DATA_CONST -Xlinker __guest_elf -Xlinker "$3"
else
    set --
fi

# shellcheck disable=SC2086 # one path or flag per word; paths contain no spaces
xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror $launcher_cflags $launcher_sources -o "$stage/arm64"
if [ -n "${VMIA_X86_COMPAT_UNICORN:-}" ]; then
    set -- "$source_dir/host/darwin/compat_x86.c" -DVMIA_X86_COMPAT_UNICORN         -I "$VMIA_X86_COMPAT_UNICORN/include" "$VMIA_X86_COMPAT_UNICORN/lib/libunicorn.a" "$@"
fi
# shellcheck disable=SC2086
xcrun clang -arch x86_64 -O2 -Wall -Wextra -Werror -I "$source_dir" $worker_cflags $worker_sources \
    -Wl,-pagezero_size,0x1000 "$@" -o "$stage/x86_64"
xcrun lipo -create "$stage/arm64" "$stage/x86_64" -output "$stage/elfrun"
codesign --force --sign - "$stage/elfrun"
codesign --verify --strict "$stage/elfrun"
mkdir -p -- "$(dirname -- "$output")"
mv -f -- "$stage/elfrun" "$output"
