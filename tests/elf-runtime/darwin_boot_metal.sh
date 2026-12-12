#!/bin/sh
# Run against a live boot-darwin / instance with a fresh upper and a control socket.
set -eu
if [ "$#" != 3 ] || [ ! -d "$2" ] || [ ! -S "$3" ]; then
    echo "usage: $0 VMIA UPPER CONTROL_SOCKET" >&2
    exit 2
fi
bundle="$2/System/Library/Extensions/VMIAMetal.bundle"
codesign --verify --strict "$bundle"
diff -r "$(dirname "$1")/VMIAMetal.bundle" "$bundle"
probe=$(mktemp -d "$2/vmia-metal-test.XXXXXX")
trap 'rm -f "$probe/device"; rmdir "$probe"' EXIT
xcrun clang -arch arm64 -Wall -Wextra -Werror -fobjc-arc \
    "$(dirname "$0")/fixtures/darwin_boot_metal.m" -framework Metal -framework Foundation -o "$probe/device"
"$1" exec-darwin "$3" "/${probe##*/}/device"
