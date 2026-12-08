#!/bin/sh
# Builds the Rosetta runtime: macOS's vmia for the x86-64 worker (host/darwin/launch.c, with
# VMIA_DARWIN_X86_64_WORKER) at OUTPUT, and next to it that worker (vmia-worker), which Rosetta runs.
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh runtime/build_rosetta_macos.sh OUTPUT' >&2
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
launcher_sources=$(runtime_target_sources "$source_dir" darwin-launcher)
launcher_cflags=$(runtime_target_cflags "$source_dir" darwin-launcher)
worker_sources=$(runtime_target_sources "$source_dir" darwin-x86_64-worker)
worker_cflags=$(runtime_target_cflags "$source_dir" darwin-x86_64-worker)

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
# shellcheck disable=SC2086 # one path or flag per word; paths contain no spaces
xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror -I "$source_dir" $launcher_cflags $launcher_sources \
    -DVMIA_DARWIN_X86_64_WORKER -framework IOKit -framework CoreFoundation -framework CFNetwork \
    -framework Security -o "$stage/vmia"
# shellcheck disable=SC2086
xcrun clang -arch x86_64 -O2 -Wall -Wextra -Werror -I "$source_dir" $worker_cflags $worker_sources \
    -Wl,-pagezero_size,0x1000 "$@" -o "$stage/vmia-worker"
for binary in vmia vmia-worker; do
    codesign --force --sign - "$stage/$binary"
    codesign --verify --strict "$stage/$binary"
done
directory=$(dirname -- "$output")
mkdir -p -- "$directory"
mv -f -- "$stage/vmia-worker" "$directory/vmia-worker"
mv -f -- "$stage/vmia" "$output"
