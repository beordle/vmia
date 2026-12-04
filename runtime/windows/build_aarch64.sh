#!/bin/sh
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
exec sh "$runtime/legacy/windows/build_aarch64.sh" "$@"
