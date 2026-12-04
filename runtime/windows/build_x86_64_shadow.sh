#!/bin/sh
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
exec sh "$runtime/legacy/windows/build_x86_64_shadow.sh" "$@"
