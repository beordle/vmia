#!/bin/sh
# The virgl ledger against virglrenderer itself (test_ledger_vrend.c; refactor/63-gpu-snapshot.md):
# the vendored renderer, built for this Linux host on a GL that writes down its draws (gl_model.c).
# No GPU, no display.
#
#   sh tests/gpu/run.sh [OUT_DIR [FIRST_SEED COUNT]]
#
# CC selects the compiler, CFLAGS adds flags. Exits 1 when a draw differs.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
cc=${CC:-cc}
if [ "$#" -gt 0 ]; then
    out=$1
    shift
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

. "$runtime/tools/sources.sh"
. "$runtime/tools/objects.sh"
objects_init "$runtime"

# Every GL command the renderer may call, as one that ends the test: gl_model.c has the others.
header=$runtime/third_party/virglrenderer/vmia/epoxy/gl_generated.h
{
    printf '#include "epoxy/gl.h"\n#include <stdio.h>\n#include <stdlib.h>\n'
    sed -n 's/^VMIA_GL_IMPORT(\([A-Za-z0-9_]*\)) \(.*\);$/__attribute__((weak, noreturn)) \2 { fprintf(stderr, "gl_model: no \1\\n"); abort(); }/p' "$header"
} >"$out/gl_stubs.c"

flags=$(runtime_cflags "$runtime" virglrenderer)
# shellcheck disable=SC2046,SC2086 # lists of words; paths contain no spaces
{
    third=$(objects_compile "$out/obj" $cc -std=gnu11 -D_GNU_SOURCE -O1 -g -w ${CFLAGS:-} -I "$runtime" $flags -- \
        $(runtime_sources "$runtime" virglrenderer) "$out/gl_stubs.c" "$here/wire_matches.c") &&
        ours=$(objects_compile "$out/obj" $cc -std=gnu11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -UNDEBUG ${CFLAGS:-} \
            -I "$runtime" -I "$runtime/core" $flags -- \
            $(runtime_sources "$runtime" virgl-ledger-test) "$here/gl_model.c" "$here/test_ledger_vrend.c")
} || {
    objects_failed "$out/obj" $(runtime_sources "$runtime" virglrenderer) "$out/gl_stubs.c" "$here/wire_matches.c" \
        $(runtime_sources "$runtime" virgl-ledger-test) "$here/gl_model.c" "$here/test_ledger_vrend.c"
    exit 1
}
# shellcheck disable=SC2086
$cc ${CFLAGS:-} -o "$out/test_ledger_vrend" $ours $third -lm -lpthread
"$out/test_ledger_vrend" "$@"
