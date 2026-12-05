#!/bin/sh
# Exercise vmia run --gui with a Wayland client on a logged-in Mac.
set -eu

if [ "$#" -ne 3 ]; then
    printf '%s\n' 'usage: sh tests/gui/e2e/wayland_cli.sh VMIA PLATFORM IMAGE' >&2
    exit 2
fi
case "$2" in
    linux/amd64) target=x86_64-linux-musl; page_size=4096 ;;
    linux/arm64) target=aarch64-linux-musl; page_size=16384 ;;
    *) printf '%s\n' 'platform must be linux/amd64 or linux/arm64' >&2; exit 2 ;;
esac

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -r -- "$out"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "$here/../wayland_cli_windows.c" \
    -pthread -lm -o "$out/wayland-cli-windows"
"$out/wayland-cli-windows"
xcrun clang -std=c11 -Wall -Wextra -Werror -fobjc-arc "$here/../cocoa_cli_pixels.m" \
    -framework Cocoa -framework QuartzCore -framework IOSurface -o "$out/cocoa-cli-pixels"
"$out/cocoa-cli-pixels"
"${ZIG:-zig}" cc -target "$target" -fPIE -static -pie "-Wl,-z,max-page-size=$page_size" -Wall -Wextra -Werror \
    "$here/wayland_checkpoint.c" -o "$out/wayland-roundtrip"
VMIA_NO_XWAYLAND=1 "$1" run --platform "$2" --gui -v "$out:/root:ro" "$3" \
    /root/wayland-roundtrip --roundtrip
