#!/bin/sh
# Builds vmia-aot-build (tools/aot_build.c), the tool that makes an image of AArch64 translations
# made ahead of time from a profile and a base image's files (engine/shadow/share_aot.h;
# refactor/32-no-jit.md, M5), for the machine it runs on, with the translator of this tree:
#
#   sh runtime/tools/aot_build.sh OUT_DIR        # writes OUT_DIR/vmia-aot-build
#
# then, for example:
#
#   OUT_DIR/vmia-aot-build -o base.aot -p run1.profile -p run2.profile --root /path/to/rootfs
#
# An image goes with the build of the runtime whose translator made it (its digest is in the
# image): build the tool from the same tree as the runtime it ships with. CC selects the compiler
# (default: cc).
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=${1:?usage: aot_build.sh OUT_DIR}
mkdir -p "$out"
. "$runtime/tools/sources.sh"
# shadow_entry.S is the device's assembly, not the build machine's.
sources=$(runtime_target_sources "$runtime" aarch64-aot-build | grep -v '\.S$')
# shellcheck disable=SC2046,SC2086 # one path or flag per word; paths contain no spaces
"${CC:-cc}" -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror ${CFLAGS:-} -I "$runtime" \
    $(runtime_target_cflags "$runtime" aarch64-aot-build) $sources -o "$out/vmia-aot-build"
