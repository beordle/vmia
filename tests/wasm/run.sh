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
# How the checks run (refactor/39-aot.md, section 8): in the interpreter (""), recording a profile
# of what ran ("profile"), and with the image of code made ahead of time of those profiles ("aot").
mode= image=alpine pack=$out/rootfs.pack profiles=0
# check NAME EXPECTED_STATUS EXPECTED_OUTPUT_FILE STDIN_FILE -- run VMIA_RUN_ARGS...
check() {
    name=$1 want_status=$2 want=$3 input=$4
    shift 6 # and `run`
    case $mode in
        profile)
            profiles=$((profiles + 1))
            name="$name (profile)"
            set -- --aot-profile "$out/aot/$image.$profiles" run --debug aot-profile "$@" ;;
        aot)
            name="$name (ahead of time)"
            set -- --aot "$out/aot/$image.idx" run "$@" ;;
        *) set -- run "$@" ;;
    esac
    status=0
    "$node" "$runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" --image "$image=$pack" "$@" \
        <"$input" >"$out/got" 2>&1 || status=$?
    if [ "$status" -ne "$want_status" ] || ! cmp -s "$out/got" "$want"; then
        printf 'wasm: %s: status %s (want %s)\n' "$name" "$status" "$want_status"
        diff "$want" "$out/got" | sed 's/^/    /' | head -n 20
        failures=$((failures + 1))
    else
        printf 'wasm: %s ok\n' "$name"
    fi
}

checks() {
    # The acceptance command: a pipeline of two processes, fork and exec in the module.
    ( cd "$root" && LC_ALL=C ls | wc -l | tr -d ' ' ) >"$out/want"
    check 'ls / | wc -l' 0 "$out/want" /dev/null -- run alpine /bin/busybox sh -c 'ls / | wc -l'

    cp "$root/etc/alpine-release" "$out/want"
    check 'cat a file' 0 "$out/want" /dev/null -- run alpine /bin/busybox cat /etc/alpine-release

    # A file's bytes as the image holds them, through mmap and read.
    ( cd "$root" && md5sum bin/busybox etc/passwd ) >"$out/want"
    check 'md5sum' 0 "$out/want" /dev/null -- run alpine /bin/busybox sh -c 'cd / && md5sum bin/busybox etc/passwd'

    # busybox cat copies with sendfile: into a pipe whose reader waits, the call waits for room
    # and goes on until the whole file is through (it parks on this host, core/event/park.h).
    ( cd "$root" && wc -c <bin/busybox | tr -d ' ' ) >"$out/want"
    check 'sendfile into a full pipe' 0 "$out/want" /dev/null -- run alpine /bin/busybox sh -c \
        'cat /bin/busybox | (sleep 1; wc -c)'

    # Standard input from the embedder, a guest's exit status, writes to the upper layer.
    seq 1 20000 >"$out/input"
    printf '20000\nhello\n' >"$out/want"
    check 'stdin and status' 7 "$out/want" "$out/input" -- run alpine /bin/busybox sh -c \
        'wc -l; echo hello >/tmp/f; cat /tmp/f; exit 7'

    # A name lookup: musl sends its query to the nameserver (127.0.0.1 without resolv.conf), a
    # datagram that goes through core's send path and fails; native: in a network namespace with
    # only loopback, `unshare -rn chroot ROOT /bin/busybox wget ...` prints the same.
    printf '%s\n' "wget: bad address 'example.com'" 'wget=1' >"$out/want"
    check 'name lookup without a network' 0 "$out/want" /dev/null -- run alpine /bin/busybox sh -c \
        'wget -q -T 2 -O- http://example.com/; echo "wget=$?"'

    printf '%s\n' 'vmia: cannot run /bin/missing: No such file or directory' >"$out/want"
    check 'no program' 125 "$out/want" /dev/null -- run alpine /bin/missing
}

checks

# The same with code made ahead of time: a profile of each, vmia-aot-build's image of them all
# (tools/aot_build.sh, with the host's C compiler), each again with it. Then a program that writes
# over its own code after it ran: what runs after must be the new code.
sh "$runtime/tools/aot_build.sh" "$out/aot-tool" >/dev/null
rm -rf "$out/aot" && mkdir "$out/aot"
build_image() { # NAME ROOT
    set -- "$1" "$2" "$out/aot/$1".*
    name=$1 tree=$2
    shift 2
    for profile do set -- "$@" -p "$profile"; shift; done
    "$out/aot-tool/vmia-aot-build" -o "$out/aot/$name.idx" --target wasm32 --guest x86_64 --root "$tree" "$@" \
        >"$out/aot/$name.log" 2>&1 || { cat "$out/aot/$name.log"; failures=$((failures + 1)); }
}
mode=profile
checks
build_image alpine "$root"
mode=aot
checks

# The image's code ran, and the interpreter ran less: --debug aot=stats.
"$node" "$runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" --image alpine="$out/rootfs.pack" \
    --aot "$out/aot/alpine.idx" run --debug aot=stats alpine /bin/busybox sh -c 'cd / && md5sum bin/busybox' \
    >/dev/null 2>"$out/got" || :
if grep -Eq '^vmia: aot: [1-9][0-9]* blocks run made ahead of time' "$out/got"; then
    printf 'wasm: %s\n' "$(sed -n 's/^vmia: aot: /ahead of time: /p' "$out/got")"
else
    printf '%s\n' 'wasm: no block ran made ahead of time' && cat "$out/got"
    failures=$((failures + 1))
fi

zig=${ZIG:-zig}
mkdir -p "$out/written"
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/wasm/aot_code_written.c" -o "$out/written/written"
# SSE floating point (tests/linux/sse_float.c): the interpreter runs it through the helper, the
# image's code inline behind guards (refactor/37-ir.md, section 5); both print what the CPU does.
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/sse_float.c" -o "$out/written/sse_float"
# Page protection and the kernel's copies across chunks (tests/linux/page_protection.c; refactor/34-wasm.md,
# section 4.4): what each access did, as Linux does it.
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/page_protection.c" -o "$out/written/page_protection"
# Memory mapped but not written, and what a fork shares (tests/linux/lazy_memory.c; refactor/34-wasm.md,
# section 4.0): the chunk of zeroes and copy on write, which say nothing but that the bytes are Linux's.
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/lazy_memory.c" -o "$out/written/lazy_memory"
# Shared and private memory in one chunk (tests/linux/mixed_chunks.c; core/mm/guest_paged_apart.h).
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/mixed_chunks.c" -o "$out/written/mixed_chunks"
mkdir -p "$out/written/tmp" # where it makes its file
# A file it maps, over several chunks and not a whole number of them, in the image (read in place).
python3 -c 'import random, sys; random.seed(7); open(sys.argv[1], "wb").write(random.randbytes(1048576 + 12345))' "$out/written/big"
python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$out/written" "$out/written.pack"
image=written pack=$out/written.pack
if "$out/written/written" >"$out/want" 2>&1 && "$out/written/sse_float" >"$out/want-sse" 2>&1 &&
    "$out/written/page_protection" >"$out/want-protection" 2>&1 &&
    "$out/written/lazy_memory" >"$out/want-lazy" 2>&1 && "$out/written/mixed_chunks" >"$out/want-mixed" 2>&1; then
    for mode in '' profile; do check 'code written over' 0 "$out/want" /dev/null -- run written /written; done
    check 'sse floating point' 0 "$out/want-sse" /dev/null -- run written /sse_float
    check 'page protection' 0 "$out/want-protection" /dev/null -- run written /page_protection
    check 'memory not written, copy on write' 0 "$out/want-lazy" /dev/null -- run written /lazy_memory
    check 'shared and private pages in one chunk' 0 "$out/want-mixed" /dev/null -- run written /mixed_chunks
    build_image written "$out/written"
    mode=aot
    check 'code written over' 0 "$out/want" /dev/null -- run written /written
    check 'sse floating point' 0 "$out/want-sse" /dev/null -- run written /sse_float
    check 'page protection' 0 "$out/want-protection" /dev/null -- run written /page_protection
    check 'memory not written, copy on write' 0 "$out/want-lazy" /dev/null -- run written /lazy_memory
    check 'shared and private pages in one chunk' 0 "$out/want-mixed" /dev/null -- run written /mixed_chunks
else
    printf '%s\n' 'wasm: code written over: does not run natively here, skipped'
fi

# Shared mappings (host/wasm/memory.h, "Shared mappings"): a memfd and shared anonymous memory
# between processes and the kernel, against the same program run natively.
mkdir -p "$out/shared"
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/wasm/shared_memory.c" -o "$out/shared/shared_memory"
python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$out/shared" "$out/shared.pack"
image=shared pack=$out/shared.pack mode=
if "$out/shared/shared_memory" >"$out/want" 2>&1; then
    check 'shared mappings' 0 "$out/want" /dev/null -- run shared /shared_memory
else
    printf '%s\n' 'wasm: shared mappings: does not run natively here, skipped'
fi

# A terminal (-t; refactor/39-terminals.md, section 4): the guest's standard streams are a
# pseudo-terminal of the module's, of the size asked, that is the session's controlling terminal;
# what the embedder hands over is typed at it. Its output modes end lines with CR LF, as Linux's;
# the echo of what was typed comes as it is typed, maybe before the guest starts, so it is left out.
printf '%s\n' '30 100' /dev/pts/0 'a terminal' '[hello]' >"$out/want"
printf 'hello\n' >"$out/input"
check_tty() {
    name=$1
    shift
    status=0
    "$node" "$runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" --image alpine="$out/rootfs.pack" "$@" \
        <"$out/input" >"$out/got.raw" 2>&1 || status=$?
    tr -d '\r' <"$out/got.raw" | grep -vx hello >"$out/got" || :
    if [ "$status" -ne 0 ] || ! cmp -s "$out/got" "$out/want" || [ "$(grep -c "$(printf '\r$')" "$out/got.raw")" -ne 5 ]; then
        printf 'wasm: %s: status %s\n' "$name" "$status"
        od -c "$out/got.raw" | sed 's/^/    /' | head -n 20
        failures=$((failures + 1))
    else
        printf 'wasm: %s ok\n' "$name"
    fi
}
check_tty 'terminal' run -t --tty-size 100x30 alpine /bin/busybox sh -c \
    'stty size; tty; [ -t 1 ] && echo a terminal; read x; echo "[$x]"'

# The network through a Wisp relay (refactor/40-wisp.md): tests/wisp/run.sh, on this vmia.wasm.
NODE=$node sh "$repo/tests/wisp/run.sh" "$out" || failures=$((failures + 1))

[ "$failures" -eq 0 ]
