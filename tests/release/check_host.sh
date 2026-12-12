#!/bin/sh
# Identical acceptance on an operator's host and a project runner.
set -eu
cd "$(dirname "$0")/../.."
sh tests/release/check_tools.sh
moon run vmia:release-preflight
if [ "$(uname -s)" = Linux ]; then
    moon run vmia:unit-core
fi
