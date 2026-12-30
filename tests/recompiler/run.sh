#!/bin/sh
# The recompiler's lowest level against the IR's interpreter (runtime/refactor/63-recompiler.md,
# sections 0.4 and 0.8): guest.c, built by zig as a static x86-64 Linux program, runs natively, then
# on the interpreter, which writes the functions it called as C (runtime/recompiler); that C,
# compiled by the host's compiler, runs the program again, each block's first COMPARE runs of
# compiled code beside the interpreter from the same registers and memory. Fails when an output is
# not the native one, a function was not written, a run differs or a block was still interpreted.
#
#   sh tests/recompiler/run.sh [OUT_DIR]
#
# Needs an x86-64 Linux host (the guest's memory is the host's at the same addresses and its
# system calls the host's) and zig for the guest; says that it skipped without them. CC selects the
# host compiler (default: cc), ZIG the zig executable (default: zig on PATH).
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
cc=${CC:-cc}
zig=${ZIG:-zig}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

case $(uname -s)-$(uname -m) in
Linux-x86_64) ;;
*)
    echo "recompiler: skipped (needs an x86-64 Linux host)"
    exit 0
    ;;
esac
if ! command -v "$zig" >/dev/null 2>&1; then
    echo "recompiler: skipped (no zig to build the guest: $zig)"
    exit 0
fi

. "$runtime/tools/sources.sh"
# shellcheck disable=SC2046 # one flag or path per word; paths contain no spaces
"$cc" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -UNDEBUG -rdynamic -I "$runtime" \
    $(runtime_target_cflags "$runtime" recompiler-tests) "$here/rc_guest.c" \
    $(runtime_target_sources "$runtime" recompiler-tests) -lm -ldl -o "$out/rc_guest"

"$zig" cc -target x86_64-linux-musl -mcpu=x86_64 -O2 -fno-stack-protector -fno-sanitize=all -fno-builtin \
    -Wall -Wextra -Werror -DROUNDS=60 -nostdlib -static -fno-pie -no-pie -Wl,--image-base=0x1000000 \
    "$here/guest.c" -o "$out/guest"

"$out/guest" >"$out/native.out"
"$out/rc_guest" emit "$out/guest.rc.c" "$out/guest" >"$out/interp.out" 2>"$out/emit.log"
cmp "$out/native.out" "$out/interp.out"
grep -q ' functions written (.*), 0 not$' "$out/emit.log" || { cat "$out/emit.log"; exit 1; }

# The flags the emitted C is written for (63-recompiler.md, section 0.5).
"$cc" -std=c11 -O2 -shared -fPIC -fno-strict-aliasing -fwrapv -ffp-contract=off -Wall -Wextra -Werror \
    -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable -I "$runtime" \
    $(runtime_target_cflags "$runtime" recompiler-tests) "$out/guest.rc.c" -o "$out/guest.rc.so"

"$out/rc_guest" run "$out/guest.rc.so" "${COMPARE:-1000}" "$out/guest" >"$out/compiled.out" 2>"$out/run.log"
cmp "$out/native.out" "$out/compiled.out"
grep -q ' 0 blocks interpreted; [1-9][0-9]* runs compared, 0 differ$' "$out/run.log" || { cat "$out/run.log"; exit 1; }
sed -n 's/^rc_guest: /recompiler: /p' "$out/emit.log" "$out/run.log"
