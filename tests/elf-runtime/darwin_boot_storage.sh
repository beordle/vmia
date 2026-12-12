#!/bin/sh
# Check volume identities in a live disposable boot-darwin guest.
set -eu
if [ "$#" -lt 3 ] || [ "$#" -gt 4 ] || { [ "$#" = 4 ] && [ "$4" != --disk-description ] && [ "$4" != --volume ]; } ||
   [ ! -d "$2" ] || [ ! -S "$3" ]; then
    echo "usage: $0 VMIA UPPER CONTROL_SOCKET [--disk-description|--volume]" >&2
    exit 2
fi
fixtures=$(dirname "$0")/fixtures
probe=$(mktemp -d "$2/vmia-storage-test.XXXXXX")
trap 'rm -f "$probe/volume" "$probe/iokit" "$probe/disk"; rmdir "$probe"' EXIT
xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror "$fixtures/darwin_volume_attrs.c" \
    -framework CoreFoundation -o "$probe/volume"
xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations \
    "$fixtures/darwin_iokit_child.c" -framework IOKit -framework CoreFoundation -framework IOSurface -o "$probe/iokit"
"$1" exec-darwin "$3" "/${probe##*/}/volume" --mount-ids
"$1" exec-darwin "$3" "/${probe##*/}/iokit" --storage
echo "Guest volume identities and IOMedia lookup passed"
if [ "$#" = 4 ]; then
    xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror "$fixtures/darwin_disk_description.c" \
        -framework DiskArbitration -framework IOKit -framework CoreFoundation -o "$probe/disk"
    if [ "$4" = --volume ]; then
        "$1" exec-darwin "$3" "/${probe##*/}/disk" --volume
    else
        "$1" exec-darwin "$3" "/${probe##*/}/disk"
    fi
fi
