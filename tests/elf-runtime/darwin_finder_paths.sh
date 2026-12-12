#!/bin/sh
# Run on a disposable boot-darwin / guest. Startup may wait for LaunchServices.
set -eu
if [ "$#" != 3 ] || [ ! -d "$2" ] || [ ! -S "$3" ]; then
    echo "usage: $0 VMIA UPPER CONTROL_SOCKET" >&2
    exit 2
fi
probe=$(mktemp -d "$2/vmia-finder-test.XXXXXX")
trap 'rm -f "$probe/paths"; rmdir "$probe"' EXIT
chmod 755 "$probe"
xcrun clang -arch arm64 -Wall -Wextra -Werror -O2 \
    "$(dirname "$0")/fixtures/darwin_finder_paths.c" -framework CoreFoundation -o "$probe/paths"
"$1" exec-darwin "$3" --user 501:20 "/${probe##*/}/paths"
