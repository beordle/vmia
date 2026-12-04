#!/bin/sh
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/." && pwd)
exec sh "$runtime/legacy/build_macos_iosurface_mesa.sh" "$@"
