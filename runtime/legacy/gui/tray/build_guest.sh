#!/bin/sh
set -eu
if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    printf '%s\n' 'usage: sh runtime/legacy/gui/tray/build_guest.sh OUTPUT [ALPINE_IMAGE]' >&2
    exit 2
fi
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
mkdir -p "$(dirname -- "$1")"
out=$(CDPATH= cd -- "$(dirname -- "$1")" && pwd)
docker run --rm --platform linux/arm64 -v "$runtime:/src:ro" -v "$out:/out"     "${2:-alpine:3.21.3}" sh -ec '
        apk add --no-cache build-base glib-dev pkgconf
        cc -std=c11 -O2 -Wall -Wextra -Werror /src/core/desktop_tray.c /src/gui/tray/guest_tray.c             $(pkg-config --cflags --libs gio-2.0) -o "/out/$1"
    ' sh "$(basename -- "$1")"
