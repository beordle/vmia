#!/bin/sh
# Fail before building if a dedicated host has the wrong toolchain.
set -eu
check_version() {
    actual=$("$1" "$2")
    if [ "$actual" != "$3" ]; then
        echo "Expected $1 $3, found $actual" >&2
        exit 1
    fi
}
check_version "${ZIG:-zig}" version 0.15.2
check_version moon --version 'moon 2.6.8'
python3 -c 'import sys; sys.exit("Python 3.12+ required") if sys.version_info < (3, 12) else None'
if [ "${1:-}" != --no-node ]; then
    node -e 'if (parseInt(process.versions.node, 10) < 22) throw Error("Node.js 22+ required")'
fi
