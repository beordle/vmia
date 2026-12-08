#!/bin/sh
# vmia.wasm in Node against the native answer (refactor/34-wasm.md, M2): builds the module
# (runtime/tools/build_wasm.sh), packs VMIA_TEST_ROOTFS (an Alpine minirootfs) into an ELFROOT image
# (runtime/tools/pack_rootfs.py), and runs guest commands through the Node embedder
# (runtime/embed/js/node.mjs), each compared with what the same files give natively.
#
#   sh tests/wasm/run.sh BUILD_DIR
#
# Needs zig (ZIG), VMIA_TEST_ROOTFS, python3 and Node (NODE, default: node on PATH). Without Node
# or a root file system it builds the module and says what it skipped (exit 0). Exits 1 when a
# guest's output or status is not the native one.
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh tests/wasm/run.sh BUILD_DIR' >&2
    exit 2
fi
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
runtime=$repo/runtime

sh "$runtime/tools/build_wasm.sh" "$out"
node=${NODE:-$(command -v node || :)}
if [ -z "$node" ] || ! "$node" --version >/dev/null 2>&1; then
    printf '%s\n' 'wasm: no Node (NODE): built vmia.wasm, ran nothing'
    exit 0
fi
root=${VMIA_TEST_ROOTFS:-}
if [ -z "$root" ] || [ ! -x "$root/bin/busybox" ]; then
    printf '%s\n' 'wasm: no VMIA_TEST_ROOTFS with /bin/busybox: built vmia.wasm, ran nothing'
    exit 0
fi
python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$root" "$out/rootfs.pack"

failures=0
# check NAME EXPECTED_STATUS EXPECTED_OUTPUT_FILE [STDIN_FILE] -- VMIA_ARGS...
check() {
    name=$1 want_status=$2 want=$3 input=$4
    shift 5
    status=0
    "$node" "$runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" --image alpine="$out/rootfs.pack" "$@" \
        <"$input" >"$out/got" 2>&1 || status=$?
    if [ "$status" -ne "$want_status" ] || ! cmp -s "$out/got" "$want"; then
        printf 'wasm: %s: status %s (want %s)\n' "$name" "$status" "$want_status"
        diff "$want" "$out/got" | sed 's/^/    /' | head -n 20
        failures=$((failures + 1))
    else
        printf 'wasm: %s ok\n' "$name"
    fi
}

# The acceptance command: a pipeline of two processes, fork and exec in the module.
( cd "$root" && LC_ALL=C ls | wc -l | tr -d ' ' ) >"$out/want"
check 'ls / | wc -l' 0 "$out/want" /dev/null -- run alpine /bin/busybox sh -c 'ls / | wc -l'

cp "$root/etc/alpine-release" "$out/want"
check 'cat a file' 0 "$out/want" /dev/null -- run alpine /bin/busybox cat /etc/alpine-release

# A file's bytes as the image holds them, through mmap and read.
( cd "$root" && md5sum bin/busybox etc/passwd ) >"$out/want"
check 'md5sum' 0 "$out/want" /dev/null -- run alpine /bin/busybox sh -c 'cd / && md5sum bin/busybox etc/passwd'

# Standard input from the embedder, a guest's exit status, writes to the upper layer.
seq 1 20000 >"$out/input"
printf '20000\nhello\n' >"$out/want"
check 'stdin and status' 7 "$out/want" "$out/input" -- run alpine /bin/busybox sh -c \
    'wc -l; echo hello >/tmp/f; cat /tmp/f; exit 7'

printf '%s\n' 'vmia: cannot run /bin/missing: No such file or directory' >"$out/want"
check 'no program' 125 "$out/want" /dev/null -- run alpine /bin/missing

[ "$failures" -eq 0 ]
