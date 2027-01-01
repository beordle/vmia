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

# Every run of a guest, every native run that is an oracle, and every script that runs guests ends
# within a limit: one that has not ended by then is ended, with what it started (its process group),
# and fails by name ("wasm: NAME: did not end in N s, ended"). A hang fails the check; it never holds
# the suite until the job's own limit (a native run of big_reservation once looped for six hours, on a
# kernel whose mremap it did not expect). The limits are far above any run's time: a native program
# takes seconds, a guest's run minutes.
native_limit=300 guest_limit=1800 script_limit=3600
failures=0
exec 3>&1 # the log, whatever the command's output is redirected to
bounded() { # seconds name command...: the command's status; 124 and a failure when it had to be ended
    bounded_limit=$1 bounded_name=$2 bounded_ended=
    shift 2
    rm -f "$out/.ended"
    bounded_status=0
    python3 "$repo/tests/wasm/bounded.py" "$bounded_limit" "$out/.ended" "$@" || bounded_status=$?
    if [ -e "$out/.ended" ]; then
        rm -f "$out/.ended"
        bounded_ended=1
        printf 'wasm: %s: did not end in %s s, ended\n' "$bounded_name" "$bounded_limit" >&3
        failures=$((failures + 1))
    fi
    return "$bounded_status"
}

sh "$runtime/tools/build_wasm.sh" "$out"
node=${NODE:-$(command -v node || :)}
if [ -z "$node" ] || ! "$node" --version >/dev/null 2>&1; then
    printf '%s\n' 'wasm: no Node (NODE): built vmia.wasm, ran nothing'
    exit 0
fi
# The cache of a lazy source's blocks that all workers share.
bounded "$native_limit" range_blocks.mjs "$node" "$repo/tests/wasm/range_blocks.mjs"
# When a replaced chunk of guest memory is used again: the pool as vmia-mt.wasm has it.
bounded "$native_limit" chunk_pool.sh env ZIG="${ZIG:-zig}" NODE="$node" sh "$repo/tests/wasm/chunk_pool.sh" "$out"
bounded "$script_limit" image_tool.py python3 "$repo/tests/wasm/image_tool.py" "$out/vmia.wasm" "${ZIG:-zig}" "$node"
bounded "$script_limit" native_wasm_guest.mjs \
    "$node" "$repo/tests/wasm/native_wasm_guest.mjs" "$out/vmia.wasm" "${ZIG:-zig}" "$out/native-wasm-guest"
bounded "$script_limit" native_wasm_threads_eh_simd.mjs "$node" "$repo/tests/wasm/native_wasm_threads_eh_simd.mjs" \
    "$out/vmia.wasm" "${ZIG:-zig}" "$out/native-wasm-threads-eh-simd"
python3 "$runtime/tools/build_guest_musl_sdk.py" "$out/musl-sdk"
bounded "$script_limit" native_wasm_dylink_advanced.mjs "$node" "$repo/tests/wasm/native_wasm_dylink_advanced.mjs" \
    "$out/vmia.wasm" "$out/musl-sdk" "$out/native-wasm-adv"
bounded "$script_limit" native_wasm_sjlj_signal.mjs "$node" "$repo/tests/wasm/native_wasm_sjlj_signal.mjs" \
    "$out/vmia.wasm" "$out/musl-sdk" "$out/native-wasm-sjlj"
zig=${ZIG:-zig}
# 32-bit ARM programs (tests/linux/arm32.c; refactor/58-aarch32.md), A32 and Thumb-2, each execing an
# AArch64 program, and one an AArch64 program execs.
mkdir -p "$out/arm32/bin" "$out/arm32/tmp"
for arch in arm thumb; do
    "$zig" cc -target $arch-linux-musleabihf -mcpu=cortex_a15 -O1 -static -Wall -Wextra -Werror -pthread \
        "$repo/tests/linux/arm32.c" -o "$out/arm32/bin/arm32_$arch"
done
"$zig" cc -target aarch64-linux-musl -O1 -static -Wall -Wextra -Werror "$repo/tests/linux/arm32.c" \
    -o "$out/arm32/bin/arm32_from64"
python3 "$runtime/tools/pack_rootfs.py" "$out/arm32" "$out/arm32.pack" >/dev/null
for command in "/bin/arm32_from64 /bin/arm32_arm" /bin/arm32_thumb; do
    # shellcheck disable=SC2086
    bounded "$guest_limit" "arm32: $command" "$node" "$runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" \
        --image arm32="$out/arm32.pack" run --root arm32 $command -small-files /bin/arm32_from64 /bin/arm32_arm -small-files \
        >"$out/arm32.out" 2>&1 || { cat "$out/arm32.out"; failures=$((failures + 1)); continue; }
    if [ "$(grep -cx PASSED "$out/arm32.out")" = 3 ]; then printf 'wasm: arm32: %s ok\n' "$command"
    else cat "$out/arm32.out"; failures=$((failures + 1)); fi
done
root=${VMIA_TEST_ROOTFS:-}
if [ -z "$root" ] || [ ! -x "$root/bin/busybox" ]; then
    printf '%s\n' 'wasm: no VMIA_TEST_ROOTFS with /bin/busybox: built vmia.wasm, ran no program of a root file system'
    [ "$failures" = 0 ]
    exit
fi
bounded "$script_limit" 'range_blocks.mjs, a guest' "$node" "$repo/tests/wasm/range_blocks.mjs" "$out/vmia.wasm" "$root"
if [ -x "$root/sbin/apk" ]; then
    bounded "$script_limit" native_wasm_apk_overlay.mjs "$node" "$repo/tests/wasm/native_wasm_apk_overlay.mjs" \
        "$out/vmia.wasm" "$out/musl-sdk" "$root" "$out/native-wasm-apk"
fi
python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$root" "$out/rootfs.pack"

# jump_mirror takes worker/wasm_aot_rt.c whole for the part of it that needs nothing else.
case $(uname -s) in Darwin) unused=-Wl,-dead_strip ;; *) unused=-Wl,--gc-sections ;; esac
for test_name in jit_policy direct_span jump_mirror; do
    "${CC:-cc}" -std=c11 -D_GNU_SOURCE -O1 -ffunction-sections "$unused" -Wall -Wextra -Werror -I"$runtime" -I"$runtime/host/nommu" -I"$runtime/host/wasm" \
        "$repo/tests/wasm/$test_name.c" -o "$out/$test_name"
    bounded "$native_limit" "$test_name" "$out/$test_name"
done
bounded "$script_limit" worker_wasi.mjs "$node" "$repo/tests/wasm/worker_wasi.mjs"
bounded "$script_limit" snapshot_digest.mjs "$node" "$repo/tests/wasm/snapshot_digest.mjs" "$out/vmia.wasm" "$out/rootfs.pack"
bounded "$script_limit" test_wasm_aot_47bit.mjs \
    "$node" "$repo/tests/snapshot-lazy/test_wasm_aot_47bit.mjs" "$out/vmia.wasm" "$out/rootfs.pack"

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
    bounded "$guest_limit" "$name" "$node" "$runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" \
        --image "$image=$pack" "$@" <"$input" >"$out/got" 2>&1 || status=$?
    if [ -n "$check_drop" ]; then # lines the oracle cannot have (written_check)
        grep -Ev "$check_drop" "$out/got" >"$out/got.kept" || :
        mv "$out/got.kept" "$out/got"
    fi
    if [ -n "$bounded_ended" ]; then
        sed 's/^/    /' "$out/got" | tail -n 5
    elif [ "$status" -ne "$want_status" ] || ! cmp -s "$out/got" "$want"; then
        printf 'wasm: %s: status %s (want %s)\n' "$name" "$status" "$want_status"
        diff "$want" "$out/got" | sed 's/^/    /' | head -n 20
        failures=$((failures + 1))
    else
        printf 'wasm: %s ok\n' "$name"
    fi
}

check_drop= # an extended regular expression: the module's lines that match it are not compared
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

# A --debug switch the module does not know or that lacks its value, and a value its layer does not
# take, are a command line vmia does not understand: 2 (refactor/31-cli.md, section 3).
printf '%s\n' 'vmia: --debug no-such-switch: no such switch, or its value is missing, not wanted or not one it takes' >"$out/want"
check 'debug-unknown' 2 "$out/want" /dev/null -- run --debug no-such-switch alpine /bin/busybox true
printf '%s\n' 'vmia: --debug jit-budget: no such switch, or its value is missing, not wanted or not one it takes' >"$out/want"
check 'debug-missing-value' 2 "$out/want" /dev/null -- run --debug jit-budget alpine /bin/busybox true
printf '%s\n' 'vmia: --debug jit-budget=4097: not a whole number of MiB from 0 to 4096' >"$out/want"
check 'debug-jit-budget-too-large' 2 "$out/want" /dev/null -- run --debug jit-budget=4097 alpine /bin/busybox true
printf '%s\n' 'vmia: --debug aot=bogus: no such switch, or its value is missing, not wanted or not one it takes' >"$out/want"
check 'debug-not-one-of' 2 "$out/want" /dev/null -- run --debug aot=bogus alpine /bin/busybox true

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
    bounded "$script_limit" "vmia-aot-build $name" "$out/aot-tool/vmia-aot-build" -o "$out/aot/$name.idx" \
        --target wasm32 --guest x86_64 --root "$tree" "$@" >"$out/aot/$name.log" 2>&1 ||
        { cat "$out/aot/$name.log"; failures=$((failures + 1)); }
}
mode=profile
checks
build_image alpine "$root"
mode=aot
checks

# The image's code ran, and the interpreter ran less: --debug aot=stats.
bounded "$guest_limit" 'ahead of time: stats' "$node" "$runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" \
    --image alpine="$out/rootfs.pack" --aot "$out/aot/alpine.idx" run --debug aot=stats alpine /bin/busybox \
    sh -c 'cd / && md5sum bin/busybox' >/dev/null 2>"$out/got" || :
if grep -Eq '^vmia: aot: [1-9][0-9]* blocks run made ahead of time' "$out/got"; then
    printf 'wasm: %s\n' "$(sed -n 's/^vmia: aot: /ahead of time: /p' "$out/got")"
else
    printf '%s\n' 'wasm: no block ran made ahead of time' && cat "$out/got"
    failures=$((failures + 1))
fi

# Three dynamically linked guests, one loader, and three independent tiers.
# jit=off makes no code of what the image misses, so the image alone must account for every
# intrinsic hit in the final run.
loader=$root/lib/ld-musl-x86_64.so.1
if [ -f "$loader" ]; then
    mkdir -p "$out/musl/lib"
    cp "$loader" "$out/musl/lib/ld-musl-x86_64.so.1"
    for guest in decimal libc simd libc_patched; do
        "$zig" cc -target x86_64-linux-musl -O1 -dynamic -fno-builtin -Wall -Wextra -Werror \
            "$repo/tests/wasm/$guest.c" -o "$out/musl/$guest"
    done
    python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$out/musl" "$out/musl.pack"
    musl_run() {
        bounded "$guest_limit" "musl $guest" "$node" "$runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" \
            --image "musl=$out/musl.pack" "$@" musl "/$guest" </dev/null
    }
    for guest in decimal libc simd; do
        musl_run run --debug aot=off >"$out/$guest.off"
        musl_run run --debug aot=stats >"$out/$guest.jit" 2>"$out/$guest.jit.log" ||
            { cat "$out/$guest.jit.log"; exit 1; }
        musl_run --aot-profile "$out/aot/musl.$guest" run --debug aot-profile >"$out/$guest.record"
        diff -u "$out/$guest.off" "$out/$guest.record"
        if [ "$(uname -s)-$(uname -m)" = Linux-x86_64 ]; then
            bounded "$native_limit" "native $guest" "$out/musl/lib/ld-musl-x86_64.so.1" "$out/musl/$guest" \
                >"$out/$guest.native"
            diff -u "$out/$guest.native" "$out/$guest.off"
        else
            echo "wasm: $guest native comparison requires Linux x86-64, skipped"
        fi
    done
    bounded "$script_limit" 'vmia-aot-build musl' "$out/aot-tool/vmia-aot-build" -o "$out/aot/musl.idx" \
        --target wasm32 --guest x86_64 --root "$out/musl" -p "$out/aot/musl.decimal" -p "$out/aot/musl.libc" -p "$out/aot/musl.simd"
    for guest in decimal libc simd; do
        musl_run --aot "$out/aot/musl.idx" run --debug aot=stats --debug jit=off \
            >"$out/$guest.aot" 2>"$out/$guest.aot.log" || { cat "$out/$guest.aot.log"; exit 1; }
        expected_fns='strtof strtod'
        if [ "$guest" = simd ]; then
            expected_fns=
        elif [ "$guest" = libc ]; then
            expected_fns="$expected_fns strtol strtoul strcmp strncmp strchr sin cos sqrt snprintf sscanf"
            expected_fns="$expected_fns memcpy memmove memset memcmp memchr strlen wcslen"
        fi
        for tier in jit aot; do
            diff -u "$out/$guest.off" "$out/$guest.$tier"
            if [ "$guest" = simd ]; then
                # Three 20k-iteration SSE loops. Allow warmup
                # and startup helpers, but require the compiled loop to run directly.
                awk '/^vmia: aot: / && $3 >= 10000 {
                    for (i = 1; i <= NF; i++) if ($i ~ /^helpers=[0-9]+$/) {
                        split($i, h, "=")
                        if (h[2] + 0 < 10000) ok = 1
                    }
                } END { exit !ok }' "$out/$guest.$tier.log" ||
                    { cat "$out/$guest.$tier.log"; echo "wasm: missing $tier SIMD fast path"; exit 1; }
            fi
            for fn in $expected_fns; do
                grep -Eq " $fn=[1-9][0-9]*" "$out/$guest.$tier.log" ||
                    { cat "$out/$guest.$tier.log"; echo "wasm: no $tier hit for $fn"; exit 1; }
            done
        done
        echo "wasm: musl $guest interpreter, live JIT and offline AOT ok"
    done
    # The library's code changed while it runs, among mappings that come and go.
    guest=libc_patched
    musl_run run --debug aot=off >"$out/$guest.off"
    musl_run run >"$out/$guest.jit"
    diff -u "$out/$guest.off" "$out/$guest.jit"
    printf '%s\n' 'as it was: 10000' 'changed: 42 20000' 'changed: 42' 'back: 0' | sed 'p;p' | sort >"$out/$guest.want"
    sort "$out/$guest.jit" | diff -u "$out/$guest.want" -
    echo "wasm: musl $guest ok"
else
    echo 'wasm: no x86-64 musl loader, skipped libc intrinsics'
fi
mkdir -p "$out/written"
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/wasm/aot_large_mapping.c" -o "$out/written/large"
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/wasm/aot_code_written.c" -o "$out/written/written"
"$zig" cc -target x86_64-linux-musl -O1 -static -DSTEP_DELTA=3 "$repo/tests/wasm/aot_code_written.c" -o "$out/written/written3"
# SSE floating point (tests/linux/sse_float.c): the interpreter runs it through the helper, the
# image's code inline behind guards (refactor/37-ir.md, section 5); both print what the CPU does.
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/sse_float.c" -o "$out/written/sse_float"
# INT n for every n, INT3, ICEBP and INTO (tests/linux/int_gates.c): the signal, its trap number and
# error code as the kernel sends them (refactor/37-ir.md, section 3.1).
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/int_gates.c" -o "$out/written/int_gates"
# Length before validity, and an instruction cut short by a page (tests/linux/insn_fetch.c;
# refactor/37-ir.md, section 3.3): #GP(0) past 15 bytes, the page fault at the first byte not executable.
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/insn_fetch.c" -o "$out/written/insn_fetch"
# Page protection and the kernel's copies across chunks (tests/linux/page_protection.c; refactor/34-wasm.md,
# section 4.4): what each access did, as Linux does it.
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/page_protection.c" -o "$out/written/page_protection"
# Memory mapped but not written, and what a fork shares (tests/linux/lazy_memory.c; refactor/34-wasm.md,
# section 4.0): the chunk of zeroes and copy on write, which say nothing but that the bytes are Linux's.
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/lazy_memory.c" -o "$out/written/lazy_memory"
# Shared and private memory in one chunk (tests/linux/mixed_chunks.c; core/mm/guest_paged_apart.h).
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/mixed_chunks.c" -o "$out/written/mixed_chunks"
# What the parent writes after fork, clone and clone3 is its own (tests/linux/fork_after_write.c;
# refactor/34-wasm.md, section 4.0.1: the translations it held before the fork go).
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/fork_after_write.c" -o "$out/written/fork_after_write"
# What a system call, or the program through another pointer, writes into memory a fork shares is what
# is read next (tests/linux/fork_copy_out.c; core/mm/guest_paged.h, GuestPaged.moves).
"$zig" cc -target x86_64-linux-musl -O2 -static "$repo/tests/linux/fork_copy_out.c" -o "$out/written/fork_copy_out"
# Loops whose addresses are proved once and not checked round by round (tests/linux/loop_memory.c;
# refactor/61-regions.md, section 10.7): what they read and write, and what stops them, is Linux's.
"$zig" cc -target x86_64-linux-musl -O2 -static -Wall -Wextra -Werror "$repo/tests/linux/loop_memory.c" \
    -o "$out/written/loop_memory"
# REP MOVS and REP STOS, which are done many elements at a time, in 64-bit and 32-bit code
# (tests/linux/rep_strings.c; refactor/61-regions.md, section 10.7).
"$zig" cc -target x86_64-linux-musl -O2 -static -fno-PIE -no-pie -Wall -Wextra -Werror "$repo/tests/linux/rep_strings.c" \
    -o "$out/written/rep_strings"
# Calls made without leaving compiled code, with signals arriving between them
# (tests/linux/fast_calls.c; refactor/39-aot.md, section 10.20).
"$zig" cc -target x86_64-linux-musl -O2 -static -Wall -Wextra -Werror "$repo/tests/linux/fast_calls.c" \
    -o "$out/written/fast_calls"
# The bases of FS and GS, by the four instructions (tests/linux/fsgsbase.c); processes that read each
# other's /proc (tests/linux/proc_peers.c); signals to many threads (tests/linux/thread_signals.c).
for name in fsgsbase proc_peers thread_signals; do
    "$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$repo/tests/linux/$name.c" -o "$out/written/$name"
done
# Code made hot without end, as a JIT makes it (tests/wasm/jit_churn.c; refactor/39-aot.md, section 10.14).
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/wasm/jit_churn.c" -o "$out/written/jit_churn"
# Code that becomes hot a part at a time (tests/wasm/jit_joins.c; refactor/39-aot.md, section 10.25).
"$zig" cc -target x86_64-linux-musl -O2 -static -Wall -Wextra -Werror "$repo/tests/wasm/jit_joins.c" -o "$out/written/jit_joins"
# Read-only chunks replaced by equal ones while others read them (tests/wasm/replaced_chunks.c).
"$zig" cc -target x86_64-linux-musl -O2 -static -Wall -Wextra -Werror "$repo/tests/wasm/replaced_chunks.c" \
    -o "$out/written/replaced_chunks"
# Threads in one translation at three places (tests/wasm/aot_threads.c).
"$zig" cc -target x86_64-linux-musl -O2 -fPIE -static-pie -Wall -Wextra -Werror -Wno-unused-command-line-argument \
    "$repo/tests/wasm/aot_threads.c" -o "$out/written/aot_threads"
# Reservations of terabytes that allow nothing, held at once, used in part, forked and moved
# (tests/linux/big_reservation.c; refactor/34-wasm.md, section 4.0: no band until a page is used).
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/big_reservation.c" -o "$out/written/big_reservation"
mkdir -p "$out/written/tmp" # where it makes its file
# mremap growing a private mapping of a file, in place and moved, what it reads in the grown part
# (tests/linux/remap_file.c; refactor/34-wasm.md, section 4.0): the file's bytes, of /big and of one it
# writes in /tmp.
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$repo/tests/linux/remap_file.c" \
    -o "$out/written/remap_file"
# Snapshots of what a guest holds where vmia.wasm takes them (tests/wasm/snapshot_ready.mjs, below).
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/snapshot.c" -o "$out/written/snapshot"
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/inet_local.c" -o "$out/written/inet_local"
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/jit.c" -o "$out/written/jit"
# A file it maps, over several chunks and not a whole number of them, in the image (read in place).
python3 -c 'import random, sys; random.seed(7); open(sys.argv[1], "wb").write(random.randbytes(1048576 + 12345))' "$out/written/big"
python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$out/written" "$out/written.pack"
image=written pack=$out/written.pack
# JavaScript's view of a memory that another thread grows (refactor/34-wasm.md, section 4).
bounded "$script_limit" module_memory.mjs "$node" "$repo/tests/wasm/module_memory.mjs"
bounded "$script_limit" aot_large_mapping.mjs "$node" "$repo/tests/wasm/aot_large_mapping.mjs" "$out/vmia.wasm" "$pack"
bounded "$script_limit" aot_retire.mjs "$node" "$repo/tests/wasm/aot_retire.mjs" "$out/vmia.wasm" "$out/rootfs.pack"
bounded "$script_limit" 'aot_retire.mjs aot_threads' "$node" "$repo/tests/wasm/aot_retire.mjs" "$out/vmia.wasm" "$pack" \
    /aot_threads
bounded "$script_limit" replaced_chunks.mjs "$node" "$repo/tests/wasm/replaced_chunks.mjs" "$out/vmia.wasm" "$pack" \
    /replaced_chunks
bounded "$script_limit" jit_reuse.mjs "$node" "$repo/tests/wasm/jit_reuse.mjs" "$out/vmia.wasm" "$pack" "$out/rootfs.pack"
# The live JIT's memory: the native run decides the output; elsewhere the interpreter does.
if bounded "$native_limit" 'native jit_churn' "$out/written/jit_churn" >"$out/want-churn" 2>/dev/null; then
    churn_want=$out/want-churn
else
    churn_want=-
fi
bounded "$script_limit" jit_churn.mjs "$node" "$repo/tests/wasm/jit_churn.mjs" "$out/vmia.wasm" "$pack" "$churn_want"
# Hot code made a part at a time is put together: likewise.
if bounded "$native_limit" 'native jit_joins' "$out/written/jit_joins" >"$out/want-joins" 2>/dev/null; then
    joins_want=$out/want-joins
else
    joins_want=-
fi
bounded "$script_limit" jit_joins.mjs "$node" "$repo/tests/wasm/jit_joins.mjs" "$out/vmia.wasm" "$pack" "$joins_want"
# Each program runs natively first, the oracle: what vmia.wasm must print. One that does not run
# natively here is skipped, by its own name and with why (its status and last line; written_check);
# the others run all the same. One that does not end fails (bounded).
written_native() { # want program [argument...]: the oracle in `want`, and `want`.ran once it ran
    written_want=$1
    shift
    rm -f "$written_want.ran" "$written_want.why" "$written_want.hung" "$written_want.drop" "$written_want.kept"
    written_status=0
    bounded "$native_limit" "native ${1##*/}" "$@" >"$written_want" 2>&1 || written_status=$?
    if [ "$written_status" -eq 0 ]; then
        : >"$written_want.ran"
    elif [ -n "$bounded_ended" ]; then
        : >"$written_want.hung"
    else
        printf 'does not run natively here: status %s, last line: %s' "$written_status" "$(tail -n 1 "$written_want")" \
            >"$written_want.why"
    fi
}
written_check() { # name want program [argument...]: vmia.wasm, in this $mode, against the oracle
    written_name=$1 written_want=$2
    shift 2
    # Named as check names it, its mode's suffix included (the loop over '' and profile leaves
    # mode=profile for written_others' first run).
    case $mode in
        profile) written_shown="$written_name (profile)" ;;
        aot) written_shown="$written_name (ahead of time)" ;;
        *) written_shown=$written_name ;;
    esac
    if [ -e "$written_want.ran" ] && [ -e "$written_want.drop" ]; then
        # What the native run could not measure here (the reason in `want`.why) is left out of the
        # module's output; the rest is compared, line for line.
        printf 'wasm: %s: %s; the rest compared\n' "$written_shown" "$(cat "$written_want.why")"
        check_drop=$(cat "$written_want.drop")
        check "$written_name" 0 "$written_want.kept" /dev/null -- run written "$@"
        check_drop=
    elif [ -e "$written_want.ran" ]; then
        check "$written_name" 0 "$written_want" /dev/null -- run written "$@"
    elif [ -e "$written_want.hung" ]; then
        printf 'wasm: %s: not run, its native run did not end (a failure, above)\n' "$written_shown"
    else
        printf 'wasm: %s: skipped (%s)\n' "$written_shown" "$(cat "$written_want.why")"
    fi
}
written_native "$out/want" "$out/written/written"
written_native "$out/want-sse" "$out/written/sse_float"
written_native "$out/want-gates" "$out/written/int_gates"
written_native "$out/want-fetch" "$out/written/insn_fetch"
# The lengths of refused encodings are measured on Intel's CPUs (tests/linux/insn_fetch.c): on another
# vendor's the native run skips those lines (the "Nx cs" ones, and the cut lengths of d4, 0f a6, 62 f1
# and 8F with a byte after it), while vmia.wasm shows its guest an Intel CPU and prints them. There they
# are left out of the module's output and its other lines are compared with the native run's, which do
# not depend on the vendor: the page faults of a cut instruction, across into another mapping, jumps
# into one (on the project's AMD runner, 105 of the 345 lines).
if [ -e "$out/want-fetch.ran" ] && grep -q '^refused encodings and their cut lengths: skipped' "$out/want-fetch"; then
    printf 'the refused encodings and their cut lengths not compared: the native run skipped them, %s, and vmia.wasm shows its guest GenuineIntel' \
        "$(sed -n 's/^refused encodings and their cut lengths: skipped, //p' "$out/want-fetch")" >"$out/want-fetch.why"
    grep -v '^refused encodings and their cut lengths: skipped' "$out/want-fetch" >"$out/want-fetch.kept" || :
    printf '%s' '^[0-9]+x cs |^end, next [a-z ]+: (d4|0f a6|62 f1|8f( [0-9a-f]{2})+): ' >"$out/want-fetch.drop"
fi
written_native "$out/want-protection" "$out/written/page_protection"
written_native "$out/want-lazy" "$out/written/lazy_memory"
written_native "$out/want-mixed" "$out/written/mixed_chunks"
written_native "$out/want-fork-write" "$out/written/fork_after_write"
written_native "$out/want-fork-copy-out" "$out/written/fork_copy_out"
written_native "$out/want-loops" "$out/written/loop_memory"
written_native "$out/want-rep" "$out/written/rep_strings"
written_native "$out/want-calls" "$out/written/fast_calls"
printf 'fsgsbase ok\n' >"$out/want-bases" # what a kernel that allows them prints
: >"$out/want-bases.ran"                    # the oracle is that line, whatever this host's kernel allows
written_native "$out/want-peers" "$out/written/proc_peers"
written_native "$out/want-signals" "$out/written/thread_signals"
written_native "$out/want-reservation" "$out/written/big_reservation"
written_native "$out/want-remap" "$out/written/remap_file" "$out/written/big" "$out/written/tmp"
# In the interpreter and with the profile: code written over, and a file mapping's growth, which the
# interpreter and the profiling run both read through core (core/mm/mm.c, fill_grown).
for mode in '' profile; do
    written_check 'code written over' "$out/want" /written
    written_check 'a file mapping grown' "$out/want-remap" /remap_file /big /tmp
done
written_others() { # the rest, in this $mode
    written_check 'sse floating point' "$out/want-sse" /sse_float
    written_check 'interrupt gates' "$out/want-gates" /int_gates
    written_check 'instruction fetch' "$out/want-fetch" /insn_fetch
    written_check 'page protection' "$out/want-protection" /page_protection
    written_check 'memory not written, copy on write' "$out/want-lazy" /lazy_memory
    written_check 'shared and private pages in one chunk' "$out/want-mixed" /mixed_chunks
    written_check 'what the parent writes after a fork' "$out/want-fork-write" /fork_after_write
    written_check 'what the kernel writes after a fork' "$out/want-fork-copy-out" /fork_copy_out
    written_check 'loops over memory' "$out/want-loops" /loop_memory
    written_check 'repeated string instructions' "$out/want-rep" /rep_strings
    written_check 'calls from compiled code' "$out/want-calls" /fast_calls
    written_check 'the bases of FS and GS' "$out/want-bases" /fsgsbase
    written_check 'processes that read each other' "$out/want-peers" /proc_peers
    written_check 'signals to threads that run' "$out/want-signals" /thread_signals
    written_check 'terabytes reserved' "$out/want-reservation" /big_reservation
}
written_others
# Again with each address a loop does not check checked all the same: a proof that is wrong is a trap.
if [ -e "$out/want-loops.ran" ]; then
    check 'loops over memory, each proof checked' 0 "$out/want-loops" /dev/null -- run --debug aot=check-loops written /loop_memory
fi
if ls "$out/aot/written."* >/dev/null 2>&1; then
    build_image written "$out/written"
fi
mode=aot
written_check 'code written over' "$out/want" /written
written_check 'a file mapping grown' "$out/want-remap" /remap_file /big /tmp
written_others
# Code written over as a JIT compiler of the guest's writes it (tests/linux/jit.c), here with the live
# compiler: blocks of memory the guest can write check the bytes they were made of.
for jit_mode in smc forms dual hot; do
    printf 'ok %s 100\n' "$jit_mode" >"$out/want-jit"
    check "a guest's JIT compiler, $jit_mode" 0 "$out/want-jit" /dev/null -- run written /jit "$jit_mode" 100
done
# Bytes written into memory that then allows nothing (mprotect PROT_NONE, a terabyte-sized reservation's
# part that was used) through a snapshot, restored at once and lazily (refactor/34-wasm.md, section
# 4.0, "快照"): what the native run printed after "ready".
if bounded "$native_limit" 'native snapshot protnone' "$out/written/snapshot" protnone @0 >"$out/want-protnone" 2>&1; then
    bounded "$script_limit" snapshot_ready.mjs "$node" "$repo/tests/wasm/snapshot_ready.mjs" "$out/vmia.wasm" \
        "$out/written.pack" "$out/want-protnone" /snapshot protnone @300 || failures=$((failures + 1))
else
    printf '%s\n' 'wasm: memory that allows nothing, through a snapshot: does not run natively here, skipped'
fi
# Memory that a lazy restore has not loaded yet, through a second snapshot (tests/wasm/snapshot_again.mjs).
if bounded "$native_limit" 'native snapshot kept-twice' "$out/written/snapshot" kept-twice @0 >"$out/want-again" 2>&1; then
    bounded "$script_limit" 'snapshot_ready.mjs kept-twice' "$node" "$repo/tests/wasm/snapshot_ready.mjs" "$out/vmia.wasm" \
        "$out/written.pack" "$out/want-again" /snapshot kept-twice @300 || failures=$((failures + 1))
    bounded "$script_limit" snapshot_again.mjs "$node" "$repo/tests/wasm/snapshot_again.mjs" "$out/vmia.wasm" \
        "$out/written.pack" "$out/want-again" /snapshot kept-twice @300 || failures=$((failures + 1))
else
    printf '%s\n' 'wasm: memory not loaded yet, through a second snapshot: does not run natively here, skipped'
fi
# The same guest's snapshot laid out in the order a restore reads it (tools/snapshot_slim.c, without Zstd,
# which needs a library of the host's).
if [ -s "$out/want-again" ]; then
    . "$runtime/tools/sources.sh"
    # shellcheck disable=SC2046 # one word a unit
    "$zig" cc -O1 -DSNAPSHOT_SLIM_NO_ZSTD $(runtime_sources "$runtime" snapshot-slim) -o "$out/snapshot-slim"
    bounded "$script_limit" snapshot_order.mjs "$node" "$repo/tests/wasm/snapshot_order.mjs" "$out/vmia.wasm" \
        "$out/written.pack" "$out/want-again" "$out/snapshot-slim" "$out/order" /snapshot kept-twice @300 || \
        failures=$((failures + 1))
fi
# Three processes' loopback TCP through a snapshot, restored at once and lazily.
if bounded "$native_limit" 'native inet_local hold' "$out/written/inet_local" hold 1 >"$out/want-inet" 2>&1; then
    bounded "$script_limit" snapshot_ready.mjs "$node" "$repo/tests/wasm/snapshot_ready.mjs" "$out/vmia.wasm" \
        "$out/written.pack" "$out/want-inet" /inet_local hold 2 || failures=$((failures + 1))
else
    printf '%s\n' 'wasm: loopback connections, through a snapshot: do not run natively here, skipped'
fi

# Shared mappings (host/wasm/memory.h, "Shared mappings"): a memfd and shared anonymous memory
# between processes and the kernel, against the same program run natively.
mkdir -p "$out/shared"
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/wasm/shared_memory.c" -o "$out/shared/shared_memory"
# Two processes with other code at one address (tests/linux/chain_owner.c): the interpreter's links
# between blocks never lead into what the other one's code was lifted to (arch/ir/ir_interp.h,
# IrInterpLink; refactor/37-ir.md, section 7), with the whole slice chained (aot=off) and as it is
# by default.
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/chain_owner.c" -o "$out/shared/chain_owner"
# FS and GS bases set by arch_prctl and read in the next instruction, in hot code: the generated
# code makes the call without leaving (arch/ir/wasm.c, emit_fast_syscall).
"$zig" cc -target x86_64-linux-musl -O2 -static "$repo/tests/linux/seg_bases.c" -o "$out/shared/seg_bases"
# RLIMIT_NOFILE kept through fork, vfork and posix_spawn, and set by prlimit on another process, or
# on a thread of one (tests/linux/nofile_inherit.c; refactor/03-files.md, "描述符表有多大"): the
# processes of the module are scheduled M:1, with no transfer blocks between them. `alone`: the
# instance counts the descriptors in flight of its own processes only, so SCM_RIGHTS's exact
# boundary is checked there always; the native run checks it only as root, and unprivileged says
# that it skipped it (shown here, and not part of what the module's run must print).
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/nofile_inherit.c" -o "$out/shared/nofile_inherit"
# Thousands of memfds sent to another process and mapped shared by it, all open at once, as Wine's
# server has them: the instance's tables are one size on every host (core/instance/instance_limits.h).
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/memfd_many.c" -o "$out/shared/memfd_many"
python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$out/shared" "$out/shared.pack"
image=shared pack=$out/shared.pack mode=
if bounded "$native_limit" 'native shared_memory' "$out/shared/shared_memory" >"$out/want" 2>&1; then
    check 'shared mappings' 0 "$out/want" /dev/null -- run shared /shared_memory
else
    printf '%s\n' 'wasm: shared mappings: does not run natively here, skipped'
fi
printf 'memfd_many ok (10000 memfds)\n' >"$out/want"
check 'thousands of shared files' 0 "$out/want" /dev/null -- run shared /memfd_many
if ! bounded "$native_limit" 'native nofile_inherit' "$out/shared/nofile_inherit" >"$out/want" 2>&1; then
    printf '%s\n' 'wasm: RLIMIT_NOFILE: does not run natively here, skipped'
elif grep -q '^nofile_inherit skipped' "$out/want"; then
    printf 'wasm: RLIMIT_NOFILE: skipped natively (%s)\n' "$(cat "$out/want")"
else
    sed -n 's/^nofile_inherit: \(SCM_RIGHTS boundary skipped natively\)/wasm: RLIMIT_NOFILE: \1/p' "$out/want"
    grep -v '^nofile_inherit: SCM_RIGHTS boundary skipped natively' "$out/want" >"$out/want.nofile" || :
    check 'RLIMIT_NOFILE through exec and prlimit' 0 "$out/want.nofile" /dev/null -- run shared /nofile_inherit alone
fi
if bounded "$native_limit" 'native chain_owner' "$out/shared/chain_owner" >"$out/want" 2>&1; then
    check 'links between blocks, other code at one address (aot=off)' 0 "$out/want" /dev/null -- \
        run --debug aot=off shared /chain_owner
    check 'links between blocks, other code at one address' 0 "$out/want" /dev/null -- run shared /chain_owner
else
    printf '%s\n' 'wasm: links between blocks: does not run natively here, skipped'
fi
if bounded "$native_limit" 'native seg_bases' "$out/shared/seg_bases" >"$out/want" 2>&1; then
    check 'FS and GS bases in hot code' 0 "$out/want" /dev/null -- run shared /seg_bases
    check 'FS and GS bases (aot=off)' 0 "$out/want" /dev/null -- run --debug aot=off shared /seg_bases
else
    printf '%s\n' 'wasm: FS and GS bases: does not run natively here, skipped'
fi

# A directory made in the record of removed tmpfs nodes and used by its handle, in the in-memory
# tmpfs over the image (tests/linux/reused_node.c; core/fs/tmpfs.c): wasm32 once dropped the
# handle's generation, and nothing could be made in such a directory (Wine's system32/drivers).
mkdir -p "$out/reused/tmp" "$out/reused-native"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$repo/tests/linux/reused_node.c" \
    -o "$out/reused/reused_node"
python3 "$runtime/tools/pack_rootfs.py" "$out/reused" "$out/reused.pack" >/dev/null
image=reused pack=$out/reused.pack mode=
if bounded "$native_limit" 'native reused_node' "$out/reused/reused_node" "$out/reused-native" >"$out/want" 2>&1; then
    check 'a directory in a reused tmpfs node' 0 "$out/want" /dev/null -- run reused /reused_node
else
    printf '%s\n' 'wasm: a directory in a reused tmpfs node: does not run natively here, skipped'
fi

# SCM_RIGHTS of each kind of file between two processes (tests/linux/rights.c;
# refactor/14-unix-sockets.md, section 6): the directory sent is one of the image's, under its
# overlay; against the same program run natively, in a host directory.
mkdir -p "$out/rights/data" "$out/rights-native"
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/rights.c" -o "$out/rights/rights"
python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$out/rights" "$out/rights.pack"
image=rights pack=$out/rights.pack mode=
if bounded "$native_limit" 'native rights' "$out/rights/rights" "$out/rights-native" >"$out/want" 2>&1; then
    check 'SCM_RIGHTS of each kind of file' 0 "$out/want" /dev/null -- run rights /rights /data
else
    printf '%s\n' 'wasm: SCM_RIGHTS of each kind of file: does not run natively here, skipped'
fi

# The sound card (tests/linux/sound.c), what it plays (its ramp, whole), and a snapshot while it plays:
# both as the browser page's mixer hears them (refactor/62-audio.md, section 4).
mkdir -p "$out/sound"
"$zig" cc -target x86_64-linux-musl -O1 -static "$repo/tests/linux/sound.c" -o "$out/sound/sound"
python3 "$runtime/tools/pack_rootfs.py" "$out/sound" "$out/sound.pack" >/dev/null
python3 -c 'import struct, sys
sys.stdout.buffer.write(struct.pack("<88200H", *(i & 0xffff for i in range(88200))))' >"$out/ramp.raw"
bounded "$guest_limit" 'the sound card' "$node" "$repo/tests/wasm/sound.mjs" --expect "$out/ramp.raw" \
    "$out/vmia.wasm" "$out/sound.pack" /sound || failures=$((failures + 1))
bounded "$guest_limit" 'sound through a snapshot' "$node" "$repo/tests/wasm/sound.mjs" --snapshot 'sound: holding' \
    "$out/vmia.wasm" "$out/sound.pack" /sound held || failures=$((failures + 1))

# 32-bit code (refactor/37-ir.md, section 6.1), as the CPU runs it, in each of the tiers 64-bit code
# has (refactor/39-aot.md, section 10): every case of tests/linux/compat.c, and random code
# (compat_fuzz.c, "defined": the results the architecture says), which the interpreter runs as it is
# written and code made while it runs with hot=N, read-only and N times over. The random code has the
# instructions of x86-64-v3, which the guest's CPU must then have too.
mkdir -p "$out/compat32"
for program in compat compat_fuzz; do
    "$zig" cc -target x86_64-linux-musl -O1 -static -fno-PIE -no-pie "$repo/tests/linux/$program.c" \
        -o "$out/compat32/$program"
done
python3 "$runtime/tools/pack_rootfs.py" "$out/compat32" "$out/compat32.pack" >/dev/null
compat32() { # TIER EMBEDDER-OPTIONS RUN-OPTIONS PROGRAM ARGUMENT...: its lines are the CPU's
    tier=$1 embedder=$2 options=$3 program=$4
    shift 4
    if ! bounded "$native_limit" "$program $*, natively" "$out/compat32/$program" "$@" >"$out/want" 2>/dev/null; then
        printf 'wasm: 32-bit code, %s %s: does not run natively here, skipped\n' "$program" "$*"
        return
    fi
    # shellcheck disable=SC2086 # options
    bounded "$guest_limit" "$program $*, $tier" "$node" "$runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" \
        --image "c=$out/compat32.pack" $embedder run $options c "/$program" "$@" >"$out/got" 2>"$out/compat32.err" || :
    if cmp -s "$out/want" "$out/got"; then
        printf 'wasm: 32-bit code, %s, %s: %s lines as the CPU gives them\n' "$program${*:+ $*}" "$tier" \
            "$(wc -l <"$out/want")"
    else
        printf 'wasm: 32-bit code, %s, %s: differs from the CPU\n' "$program${*:+ $*}" "$tier"
        diff "$out/want" "$out/got" | head -n 10
        head -n 5 "$out/compat32.err"
        failures=$((failures + 1))
    fi
}
compat32 interpreted '' '' compat
for seed in 1 2; do
    compat32 interpreted '' '--cpu x86-64-v3-crypto' compat_fuzz "seed=$seed" count=400 isa=sse defined skip=int80,tf,xsave,smc
    compat32 'made while it runs' '' '--cpu x86-64-v3-crypto --debug aot=stats' \
        compat_fuzz "seed=$seed" count=200 isa=sse defined skip=int80,tf,xsave,smc hot=40
    sed -n 's/^vmia: aot: \([0-9]* .* interpreter\).*/wasm: 32-bit code:   \1/p' "$out/compat32.err"
    compat32 'made while it runs' '' '--cpu x86-64-v3-crypto' \
        compat_fuzz "seed=$seed" count=200 isa=avx2 defined skip=int80,tf,xsave,smc hot=40
done
# Ahead of time: the image alone (jit=off makes no code while it runs) must run the cases' loops.
# Its modules arrive while the program runs, which the interpreter does until then: a slice or two of
# 16384 blocks, more on a busy machine, of the about 477000 there are.
compat32 'a profile' "--aot-profile $out/aot/compat32.profile" '--debug aot-profile' compat
build_image compat32 "$out/compat32"
compat32 'ahead of time' "--aot $out/aot/compat32.idx" '--debug aot=stats --debug jit=off' compat
if grep -q ' compat$' "$out/aot/compat32.profile" &&
    awk '/^vmia: aot: / { ok = $3 > 5 * $10 } END { exit !ok }' "$out/compat32.err"; then
    sed -n 's/^vmia: aot: \([0-9]* .* interpreter\).*/wasm: 32-bit code:   \1/p' "$out/compat32.err"
else
    printf '%s\n' 'wasm: 32-bit code: the image made ahead of time did not run it'
    grep '^vmia: aot' "$out/compat32.err" || :
    failures=$((failures + 1))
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
    bounded "$guest_limit" "$name" "$node" "$runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" \
        --image alpine="$out/rootfs.pack" "$@" <"$out/input" >"$out/got.raw" 2>&1 || status=$?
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

# Snapshots between the Linux worker and vmia.wasm, each with its default CPU baseline (the Linux
# worker's: the best named one this machine has, x86-64-v3-crypto on most; vmia.wasm's: x86-64-v2)
# and vmia.wasm with --cpu x86-64-v3-crypto (tests/migrate/across.py's wasm-v3): the counter of
# tests/matrix/counter.c, and tests/migrate/vector_counter.c, whose state is in YMM registers
# (XMM ones under x86-64-v2) while the snapshot is taken (refactor/34-wasm.md section 5.4).
# vector_counter reports no CPU (counter.c does, on stderr: across.py checks it).
across_step() { # program across.py-argument...
    step_program=$1
    shift
    report=
    [ "$step_program" = vector ] && report=--no-cpu-report
    if bounded "$script_limit" "$step_program: across.py $1 $2" python3 "$repo/tests/migrate/across.py" "$@" $report \
            >"$across/step.log" 2>&1; then
        sed "s/^/wasm: $step_program: /" "$across/step.log"
    else
        sed "s/^/wasm: $step_program: FAILED: /" "$across/step.log"
        failures=$((failures + 1))
    fi
}
if [ "$(uname -s)-$(uname -m)" = Linux-x86_64 ]; then
    across=$out/across
    rm -rf "$across" && mkdir -p "$across/counter/usr/bin" "$across/vector/usr/bin"
    sh "$runtime/tools/build_linux.sh" "$across/linux" >"$across/build.log" 2>&1 || {
        tail -n 20 "$across/build.log"
        failures=$((failures + 1))
    }
    for program in counter vector; do
        source=$repo/tests/matrix/counter.c
        [ "$program" = vector ] && source=$repo/tests/migrate/vector_counter.c
        "$zig" cc -target x86_64-linux-musl -O2 -fPIE -static -pie -Wall -Wextra -Werror \
            -Wl,-z,max-page-size=4096 "$source" -o "$across/$program/usr/bin/counter"
        python3 "$runtime/tools/pack_rootfs.py" "$across/$program" "$across/$program.pack"
    done
    if [ -x "$across/linux/vmia" ] &&
            bounded "$native_limit" 'native vector_counter' "$across/vector/usr/bin/counter" >"$across/native.out" 2>&1 &&
            grep -qx 'vector: avx2 fma aes' "$across/native.out"; then
        for program in counter vector; do
            for host in linux wasm wasm-v3; do
                runner=$across/linux/vmia
                [ "$host" = linux ] || runner=$out/vmia.wasm
                across_step "$program" freeze "$host" "$runner" "$across/$program.pack" "$across/$program.snaps"
            done
            for from in linux wasm wasm-v3; do
                for host in linux wasm; do
                    runner=$across/linux/vmia
                    [ "$host" = linux ] || runner=$out/vmia.wasm
                    [ -f "$across/$program.snaps/$from.snap" ] || continue
                    across_step "$program" restore "$host" "$runner" "$across/$program.pack" \
                        "$across/$program.snaps" "$from"
                done
            done
        done
    elif [ -x "$across/linux/vmia" ]; then
        printf '%s\n' 'wasm: migration with the Linux worker: skipped (this CPU has no AVX2, FMA and AES-NI to run vector_counter natively)'
    fi
else
    printf '%s\n' 'wasm: migration with the Linux worker: skipped (not an x86-64 Linux host)'
fi

# The network through a Wisp relay (refactor/40-wisp.md): tests/wisp/run.sh, on this vmia.wasm.
bounded "$script_limit" tests/wisp/run.sh env NODE="$node" sh "$repo/tests/wisp/run.sh" "$out" ||
    failures=$((failures + 1))

# Native wasm32 dynamic linking (dylink.0, dlopen/dlsym/dlclose, C++17+EH .so, fork, libc stress).
ZIG="${ZIG:-zig}" sh "$runtime/tools/build_guest_wasm_sdk.sh" "$out/wasm-sdk" >/dev/null && \
    bounded "$script_limit" native_wasm_dylink.mjs "$node" "$repo/tests/wasm/native_wasm_dylink.mjs" "$out/vmia.wasm" \
        "$out/wasm-sdk" "$out/native-dylink" || failures=$((failures + 1))

[ "$failures" -eq 0 ]
