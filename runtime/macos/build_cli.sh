#!/bin/sh
set -eu

out_path=$1
shift
source_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
. "$source_dir/tools/sources.sh"
cli_sources=$(runtime_target_sources "$source_dir" darwin-cli)
# shellcheck disable=SC2086 # one path per word; paths contain no spaces
exec xcrun clang -std=c11 -O2 -Wall -Wextra -Werror "$@" $cli_sources \
    -fobjc-arc -framework Cocoa -framework QuartzCore -framework IOSurface -o "$out_path"
