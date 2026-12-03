#!/bin/sh
# Runs the guest smoke test (tests/linux/smoke.c) with the Windows x64 worker under wine,
# with each of its engines (--engine shadow, then aot), and compares the checks that fail with the
# list of known failures.
#
#   sh runtime/tools/wine_smoke.sh [OUT_DIR]
#
# The worker is the engine-test build (windows/build_x86_64.sh --engine-test), which runs
# the guest without an AppContainer, since wine has none. The run fails when a check fails that
# is not in tests/windows/smoke_expected_failures.txt, or when the guest does not finish, and it
# names the listed checks that pass now so that they can be taken off the list. The AOT pass starts
# with an empty translation cache (ELFRUN_CACHE_DIR=OUT_DIR/cache), which its fork children and
# execve already read from; a later run must then find the program there ("aot cache hit"), and a
# library a glibc program loads with dlopen must be translated as it is mapped (aot-wait), then
# loaded from the cache ("dlopen library"), and a fork child of that program must load every image
# its parent had, the libraries included, from the cache ("fork child"). It then runs the smoke test's instruction set checks (smoke isa) on
# an x86-64-v2 guest CPU, as tests/linux/run.sh does with the Linux worker, and its overlay checks
# with the root an overlay over a rootfs pack (--rootfs-writable), when python3 is there to pack
# it, the FUSE test (tests/linux/fuse.c): a daemon and its clients in separate guest processes,
# the AF_UNIX test (tests/linux/unix.c), the POSIX shared memory test (tests/linux/shm.c), and the
# credential checks (tests/linux/cred.c) that need no fork.
# The signal frame checks (smoke xstate) run on x86-64-v2, x86-64-v3 when the host has AVX, and the
# host's own CPU, which must give what the host kernel gives.
#
# Environment:
#   ZIG         zig executable (default: zig on PATH)
#   WINE        wine executable (default: wine on PATH)
#   WINEPREFIX  wine prefix to run in (default: OUT_DIR/wineprefix, created on the first run)
#   TIMEOUT     seconds the guest may run (default: 300)
#   CC          host C compiler for the dlopen checks (default: cc; skipped without one)
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
repository=$(CDPATH= cd -- "$runtime/.." && pwd)
expected_list=$repository/tests/windows/smoke_expected_failures.txt
zig=${ZIG:-zig}
wine=${WINE:-wine}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)
prefix=${WINEPREFIX:-$out/wineprefix}
wine=$(command -v "$wine") || { printf 'wine_smoke: wine not found; set WINE\n' >&2; exit 2; }

sh "$runtime/windows/build_x86_64.sh" "$out/build" --zig "$zig" --engine-test >"$out/build.log" 2>&1 || {
    tail -n 30 "$out/build.log" >&2
    exit 1
}
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/smoke.c" -o "$out/smoke_pie"

# Wine sees the Linux file system as drive Z:.
windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }
worker=$(windows_path "$out/build/elfrun-engine-test.exe")
guest=$(windows_path "$out/smoke_pie")

# The guest's standard streams are a terminal (script(1)), as when a person runs it, and its
# environment holds only what the run needs: the launcher passes its own environment on to the
# guest, and the smoke test checks that SMOKE_ENV arrives. The worker's /tmp is the instance's
# tmpfs; the checks of files that several processes open (file locks) use a host directory
# mounted at /shared (SMOKE_SHARED_DIR).
# ELFRUN_TEST_HOOKS=1 tells the guest that the worker's test-only ioctls must answer (the
# engine-test build has them), so that the broker checks run rather than skip.
sed -e 's/#.*//' -e 's/[[:space:]]//g' -e '/^$/d' "$expected_list" | sort -u >"$out/expected"
rm -rf "$out/cache"
cache=$(windows_path "$out/cache")
problems=0
total_passed=0
total_failed=0
total_known=0
for engine in shadow aot; do
    rm -rf "$out/shared"
    mkdir -p "$out/shared"
    shared=$(windows_path "$out/shared")
    command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all SMOKE_ENV=yes"
    command="$command ELFRUN_TEST_HOOKS=1 ELFRUN_CACHE_DIR='$cache' SMOKE_SHARED_DIR=/shared"
    command="$command '$wine' '$worker' run --engine $engine --mount '/shared=$shared' '$guest'"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" script -qfc "$command" /dev/null) >"$out/smoke-$engine.raw" 2>&1 </dev/null ||
        status=$?
    # The terminal's output has carriage returns and wine's cursor escapes; the checks print a line each.
    escape=$(printf '\033')
    tr -d '\r' <"$out/smoke-$engine.raw" | sed "s/$escape\\[[0-9;?]*[A-Za-z]//g" >"$out/smoke-$engine.out"

    # A check prints "ok NAME" or "FAIL NAME: DETAIL". Output of the guest's child processes can land
    # inside a FAIL line before its colon (the worker does not keep a guest write in one piece yet);
    # such a line names the longest listed check it starts with.
    awk -v list="$out/expected" '
        BEGIN { while ((getline name < list) > 0) known[name] = 1 }
        /^ok / { print "ok", $2; next }
        /^FAIL / {
            name = substr($0, 6)
            if (index(name, ":")) name = substr(name, 1, index(name, ":") - 1)
            else for (k in known) if (index(name, k) == 1 && length(k) > length(best)) best = k
            if (best != "") name = best
            best = ""
            print "FAIL", name
        }' "$out/smoke-$engine.out" >"$out/results-$engine"
    sed -n 's/^FAIL //p' "$out/results-$engine" | sort -u >"$out/failed-$engine"
    sed -n 's/^ok //p' "$out/results-$engine" | sort -u >"$out/passed-$engine"

    if ! grep -qx 'PASSED\|FAILED' "$out/smoke-$engine.out"; then
        printf 'wine smoke (%s): the guest did not finish (status %s); last output:\n' "$engine" "$status"
        tail -n 20 "$out/smoke-$engine.out" | sed 's/^/    /'
        problems=1
    fi
    for name in $(comm -23 "$out/failed-$engine" "$out/expected"); do
        printf 'wine smoke (%s): %s fails and is not a known failure:\n' "$engine" "$name"
        grep "^FAIL $name:" "$out/smoke-$engine.out" | sed 's/^/    /'
        problems=1
    done
    for name in $(comm -12 "$out/passed-$engine" "$out/expected"); do
        printf 'wine smoke (%s): %s passes now; remove it from %s\n' "$engine" "$name" "${expected_list#"$repository"/}"
    done
    for name in $(comm -23 "$out/expected" "$out/failed-$engine" | comm -23 - "$out/passed-$engine"); do
        printf 'wine smoke (%s): %s is a known failure but did not run\n' "$engine" "$name"
    done
    total_passed=$((total_passed + $(wc -l <"$out/passed-$engine")))
    total_failed=$((total_failed + $(wc -l <"$out/failed-$engine")))
    total_known=$((total_known + $(comm -12 "$out/failed-$engine" "$out/expected" | wc -l)))
done

# The AOT pass left the program's translation in the cache (engine/shadow/x86_64_image.c), which
# the next run loads instead of translating it again.
hit_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all ELFRUN_CACHE_DIR='$cache'"
hit_command="$hit_command '$wine' '$worker' run --engine aot --trace=1 '$guest' isa"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$hit_command") >"$out/cache-hit.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/cache-hit.raw" >"$out/cache-hit.out"
if [ "$status" -ne 0 ] || ! grep -q '^elfrun-x86-shadow: image 0x400000000000-.* blocks loaded from the cache$' \
        "$out/cache-hit.out"; then
    printf 'wine smoke: the AOT engine did not load the program from the cache (status %s):\n' "$status"
    grep 'elfrun-x86-shadow' "$out/cache-hit.out" | sed 's/^/    /'
    problems=1
else
    printf 'wine smoke: aot cache hit (%d entries)\n' "$(ls "$out/cache/x86-64-image" | wc -l)"
fi

# Libraries (ExecHooks.image_mapped): the host's dynamic linker maps libc, and the program a library
# with dlopen (tests/linux/dlopen.c), each translated as it is mapped, none of the library's blocks
# at run time; the next run loads them from the cache. The guest's root is a directory with the
# library, and the host's dynamic linker and libc at their own paths.
if command -v "${CC:-cc}" >/dev/null 2>&1 && command -v ldd >/dev/null 2>&1; then
    root=$out/dlopen-root
    rm -rf "$root" "$out/dlopen-cache"
    mkdir -p "$root/t"
    "${CC:-cc}" -O1 "$repository/tests/linux/dlopen.c" -o "$root/t/dlopen" -ldl
    "${CC:-cc}" -O1 -shared -fPIC -DLIBRARY_VALUE=1 "$repository/tests/linux/dlopen.c" -o "$root/t/libdlopen.so"
    for file in $(ldd "$root/t/dlopen" | sed -n 's/^[^/]*\(\/[^ ]*\) (0x[0-9a-f]*)$/\1/p'); do
        mkdir -p "$root$(dirname "$file")"
        cp -L "$file" "$root$file"
    done
    dlopen_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
    dlopen_command="$dlopen_command ELFRUN_CACHE_DIR='$(windows_path "$out/dlopen-cache")'"
    dlopen_command="$dlopen_command '$wine' '$worker' run --engine aot-wait --trace=1 --mount '/=$(windows_path "$root")'"
    dlopen_command="$dlopen_command '$(windows_path "$root/t/dlopen")' /t/libdlopen.so"
    # The number of trace lines of the last run for the image that holds the library's function
    # with STATE, and of the library's blocks translated at run time.
    library_lines() { # state
        function=$(sed -n 's/.*function \(0x[0-9a-f]*\)$/\1/p' "$out/dlopen.out")
        lines=0 late=0 range=
        for line in $(sed -n "s/^elfrun-x86-shadow: image \(0x[0-9a-f]*-0x[0-9a-f]*\): [0-9]* blocks $1\$/\1/p" \
                "$out/dlopen.out"); do
            if [ -n "$function" ] && [ $((function >= ${line%-*})) = 1 ] && [ $((function < ${line#*-})) = 1 ]; then
                range=$line lines=$((lines + 1))
            fi
        done
        for block in $(sed -n 's/.*block \(0x[0-9a-f]*\) translated at run time$/\1/p' "$out/dlopen.out"); do
            if [ -n "$range" ] && [ $((block >= ${range%-*})) = 1 ] && [ $((block < ${range#*-})) = 1 ]; then
                late=$((late + 1))
            fi
        done
    }
    for state in 'translated ahead of time' 'loaded from the cache'; do
        status=0
        (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$dlopen_command") >"$out/dlopen.raw" 2>&1 </dev/null || status=$?
        tr -d '\r' <"$out/dlopen.raw" >"$out/dlopen.out"
        library_lines "$state"
        if [ "$status" -ne 0 ] || ! grep -qx 'value 1' "$out/dlopen.out" || [ -z "$range" ] || [ "$late" != 0 ]; then
            printf 'wine smoke: the dlopen library was not %s (status %s, library %s at %s, %s blocks at run time):\n' \
                "$state" "$status" "$function" "${range:-no image}" "$late"
            grep -v 'translated at run time\|^linux syscall' "$out/dlopen.out" | tail -n 20 | sed 's/^/    /'
            problems=1
            break
        fi
        printf 'wine smoke: dlopen library %s\n' "$state"
    done
    # A fork child is a new worker: it loads from the cache every image its parent had, the
    # libraries the dynamic linker and dlopen mapped included, here just after the parent stored
    # them, and translates none of the library's blocks at run time.
    rm -rf "$out/dlopen-cache"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$dlopen_command fork") >"$out/dlopen.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/dlopen.raw" >"$out/dlopen.out"
    library_lines 'loaded from the cache'
    if [ "$status" -ne 0 ] || ! grep -qx 'child value 1' "$out/dlopen.out" || [ "$lines" != 1 ] || [ "$late" != 0 ] ||
        [ "$(grep -c '^elfrun-x86-shadow: image .* blocks loaded from the cache$' "$out/dlopen.out")" -lt 4 ]; then
        printf 'wine smoke: the fork child did not load the libraries from the cache (status %s, library %s at %s, %s blocks at run time):\n' \
            "$status" "$function" "${range:-no image}" "$late"
        grep -v 'translated at run time\|^linux syscall' "$out/dlopen.out" | tail -n 20 | sed 's/^/    /'
        problems=1
    else
        printf 'wine smoke: fork child loaded %s images from the cache\n' \
            "$(grep -c '^elfrun-x86-shadow: image .* blocks loaded from the cache$' "$out/dlopen.out")"
    fi
else
    printf 'wine smoke: dlopen checks skipped (no host C compiler)\n'
fi

# The instruction set (arch/x86_64/insn_isa.h): what x86-64-v2 lacks raises SIGILL at the
# instruction, with the registers before it, whose handler leaves by siglongjmp or returns past it
# with the red zone below RSP kept. The AOT engine translates the program for this baseline
# (its own cache entry).
for engine in shadow aot; do
    isa_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all ELFRUN_CACHE_DIR='$cache'"
    isa_command="$isa_command '$wine' '$worker' run --engine $engine --cpu=x86-64-v2 '$guest' isa"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$isa_command") >"$out/isa-$engine.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/isa-$engine.raw" >"$out/isa-$engine.out"
    for line in 'isa avx2 sigill' 'isa bmi2 sigill' 'isa movbe sigill' 'isa avx512 sigill' 'isa avx512-fp16 sigill' \
            'isa lzcnt 7' 'isa skip red zone 16'; do
        grep -qx "$line" "$out/isa-$engine.out" && continue
        printf 'wine smoke (%s): smoke isa on x86-64-v2 did not print "%s" (status %s):\n' "$engine" "$line" "$status"
        sed 's/^/    /' "$out/isa-$engine.out"
        problems=1
    done
done

# The signal frame follows the guest's CPU (abi/signal_layout.h), as tests/linux/run.sh checks
# with the Linux worker: the fpstate's components, sizes and AT_MINSIGSTKSZ of x86-64-v2 and
# x86-64-v3, and with --cpu=host what the host kernel gives the same program.
"$out/smoke_pie" xstate >"$out/xstate-native.out"
xstate_cpus=x86-64-v2
grep -q '^xstate xfeatures' "$out/xstate-native.out" && xstate_cpus="$xstate_cpus x86-64-v3"
for engine in shadow aot; do
    for cpu in $xstate_cpus host; do
        case $cpu in
        x86-64-v2) lines='xstate minsigstksz 1440|xstate fxsave 512|xstate restored xmm|xstate altstack 2048 ran' ;;
        x86-64-v3) lines='xstate minsigstksz 1776|xstate xfeatures 0x7 size 832|xstate restored ymm|xstate altstack 2048 ran' ;;
        host) lines=$(paste -sd '|' "$out/xstate-native.out") ;;
        esac
        xstate_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all ELFRUN_CACHE_DIR='$cache'"
        xstate_command="$xstate_command '$wine' '$worker' run --engine $engine --cpu=$cpu '$guest' xstate"
        status=0
        (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$xstate_command") >"$out/xstate-$engine-$cpu.raw" 2>&1 </dev/null ||
            status=$?
        tr -d '\r' <"$out/xstate-$engine-$cpu.raw" >"$out/xstate-$engine-$cpu.out"
        printf '%s\n' "$lines" | tr '|' '\n' >"$out/xstate-$engine-$cpu.expected"
        if [ "$status" -ne 0 ] || ! grep -vx -f "$out/xstate-$engine-$cpu.out" "$out/xstate-$engine-$cpu.expected" |
                { ! grep -q .; }; then
            printf 'wine smoke (%s): smoke xstate on %s did not print what Linux does (status %s):\n' "$engine" "$cpu" \
                "$status"
            sed 's/^/    /' "$out/xstate-$engine-$cpu.out"
            printf '  expected:\n'
            sed 's/^/    /' "$out/xstate-$engine-$cpu.expected"
            problems=1
        fi
    done
done

# Instructions that would leave translated code, enter a kernel or change the host's thread state
# (tests/linux/escape.c, refactor/05-engine.md "Isolation"): each does what it does on 64-bit
# Linux, through the shared engine, with both engines.
"$zig" cc -target x86_64-linux-musl -O1 -static "$repository/tests/linux/escape.c" -o "$out/escape"
for engine in shadow aot; do
    escape_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
    escape_command="$escape_command '$wine' '$worker' run --engine $engine '$(windows_path "$out/escape")'"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$escape_command") >"$out/escape-$engine.raw" 2>&1 </dev/null ||
        status=$?
    tr -d '\r' <"$out/escape-$engine.raw" >"$out/escape-$engine.out"
    if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/escape-$engine.out"; then
        printf 'wine smoke (%s): escape failed (status %s):\n' "$engine" "$status"
        tail -n 20 "$out/escape-$engine.out" | sed 's/^/    /'
        problems=1
    fi
done

# FUSE inside the guest (refactor/12-fuse.md): a daemon on /dev/fuse and its clients, all guest
# processes; the mount point is in the host directory every process sees (/shared).
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/fuse.c" -o "$out/fuse"
fuse_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
fuse_command="$fuse_command '$wine' '$worker' run --mount '/shared=$shared' '$(windows_path "$out/fuse")' all /shared"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$fuse_command") >"$out/fuse.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/fuse.raw" >"$out/fuse.out"
for line in 'client files checked' 'client daemon death checked' 'client umount checked' \
        'daemon passthrough checked' 'client passthrough checked' 'daemon read ends: ENODEV' PASSED; do
    grep -qx "$line" "$out/fuse.out" && continue
    printf 'wine smoke: fuse did not print "%s" (status %s):\n' "$line" "$status"
    tail -n 20 "$out/fuse.out" | sed 's/^/    /'
    problems=1
    break
done

# AF_UNIX sockets (refactor/14-unix-sockets.md): the instance's own, across guest processes; the
# host file sent in SCM_RIGHTS is in the host directory every process sees (/shared). A host
# directory cannot hold a socket node on Windows (90-known-defects.md, AF_UNIX), so the pathname
# sockets are in the process's own /tmp, and the connection across fork uses an abstract name.
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/unix.c" -o "$out/unix"
unix_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
unix_command="$unix_command '$wine' '$worker' run --mount '/shared=$shared' '$(windows_path "$out/unix")' all /shared /tmp"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$unix_command") >"$out/unix.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/unix.raw" >"$out/unix.out"
for line in 'check stream' 'check seqpacket' 'check dgram' 'check names' 'check fork' 'check rights' 'check cycle' \
        'check credentials' 'check blocking' PASSED; do
    grep -qx "$line" "$out/unix.out" && continue
    printf 'wine smoke: unix did not print "%s" (status %s):\n' "$line" "$status"
    tail -n 20 "$out/unix.out" | sed 's/^/    /'
    problems=1
    break
done

# POSIX shared memory on /dev/shm (tests/linux/shm.c): the instance's tmpfs, whose files are
# sections every process of the instance maps, fork children and exec'd programs included.
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/shm.c" -o "$out/shm"
shm_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
shm_command="$shm_command '$wine' '$worker' run '$(windows_path "$out/shm")'"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$shm_command") >"$out/shm.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/shm.raw" >"$out/shm.out"
if ! grep -qx PASSED "$out/shm.out"; then
    printf 'wine smoke: shm did not print "PASSED" (status %s):\n' "$status"
    grep -v '^ok ' "$out/shm.out" | tail -n 20 | sed 's/^/    /'
    problems=1
fi

# Credentials (tests/linux/cred.c, refactor/15-credentials.md): root by default, --user's ids and
# a plain user's limits, and a chown to another owner refused on a host directory, where Wine keeps
# no extended attribute to record it in. The checks that fork need a file system their children
# share and that records owners, which Wine has not: tests/linux/run.sh runs those.
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/cred.c" -o "$out/cred"
rm -rf "$out/cred-shared"
mkdir -p "$out/cred-shared"
cred() { # NAME LAUNCHER-OPTION... -- GUEST-ARGUMENT...: runs the guest into OUT_DIR/cred-NAME.out
    name=$1
    shift
    options=
    while [ "$1" != -- ]; do
        options="$options '$1'"
        shift
    done
    shift
    command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
    command="$command '$wine' '$worker' run --mount '/shared=$(windows_path "$out/cred-shared")' $options"
    command="$command '$(windows_path "$out/cred")'"
    for argument in "$@"; do command="$command '$argument'"; done
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$command") >"$out/cred-$name.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/cred-$name.raw" >"$out/cred-$name.out"
}
cred_expect() { # NAME LINE: the run printed LINE
    grep -qx -- "$2" "$out/cred-$1.out" && return 0
    printf 'wine smoke: cred %s did not print "%s" (status %s):\n' "$1" "$2" "$status"
    tail -n 20 "$out/cred-$1.out" | sed 's/^/    /'
    problems=1
}
cred whoami -- whoami
cred_expect whoami 'uid=0 euid=0 suid=0 gid=0 egid=0 secure=0'
cred user-whoami --user 1000:100 -- whoami
cred_expect user-whoami 'uid=1000 euid=1000 suid=1000 gid=100 egid=100 secure=0'
cred user --user 1000 -- user 1000 1000 /tmp/cred-user
cred_expect user PASSED
cred chown-refused -- chown-refused /shared/refused
cred_expect chown-refused PASSED

# Code space is reused once full (engine/shadow/x86_64.c, recycle_locked), as tests/linux/run.sh
# checks with the Linux worker: here the thread that never makes a system call is kicked with
# SuspendThread and SetThreadContext.
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/jit.c" -o "$out/jit"
for engine in shadow aot; do
    jit_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all ELFRUN_CACHE_DIR='$cache'"
    jit_command="$jit_command ELFRUN_SHADOW_BANKS=6:65536"
    jit_command="$jit_command '$wine' '$worker' run --stats --engine $engine '$(windows_path "$out/jit")' churn"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$jit_command") >"$out/jit-$engine.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/jit-$engine.raw" >"$out/jit-$engine.out"
    if [ "$status" -ne 0 ] || ! grep -qx 'ok churn 20000' "$out/jit-$engine.out" ||
            ! grep -q 'recycles=[1-9]' "$out/jit-$engine.out"; then
        printf 'wine smoke (%s): jit churn did not reuse code space (status %s):\n' "$engine" "$status"
        tail -n 20 "$out/jit-$engine.out" | sed 's/^/    /'
        problems=1
    fi
    # A storm of guest signals, each a kick of the thread (SuspendThread, SetThreadContext) anywhere
    # in its translations, and code another thread rewrites while three run it. Fewer kicks than
    # tests/linux/run.sh: each takes wine milliseconds.
    for mode in 'kicks 1000' 'smc 20000'; do
        jit_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all ELFRUN_CACHE_DIR='$cache'"
        jit_command="$jit_command '$wine' '$worker' run --engine $engine '$(windows_path "$out/jit")' $mode"
        status=0
        (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$jit_command") >"$out/jit-${mode% *}-$engine.raw" 2>&1 </dev/null || status=$?
        tr -d '\r' <"$out/jit-${mode% *}-$engine.raw" >"$out/jit-${mode% *}-$engine.out"
        if [ "$status" -ne 0 ] || ! grep -qx "ok $mode" "$out/jit-${mode% *}-$engine.out"; then
            printf 'wine smoke (%s): jit %s failed (status %s):\n' "$engine" "$mode" "$status"
            tail -n 20 "$out/jit-${mode% *}-$engine.out" | sed 's/^/    /'
            problems=1
        fi
    done
done

# The root as an overlay of a tmpfs on a pack of the lower layer "smoke overlay" expects, which
# runtime/windows/build.py packs. The checks run in one process: a fork child would start from an
# empty tmpfs. The pack's files belong to root (ELFROOT3 records), as the guest is by default.
if command -v python3 >/dev/null 2>&1; then
    rm -rf "$out/lower" "$out/rootfs.bin"
    "$out/smoke_pie" overlay-lower "$out/lower"
    python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from build import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/windows" "$out/lower" "$out/rootfs.bin"
    rootfs=$(windows_path "$out/rootfs.bin")
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        ELFRUN_CACHE_DIR="$cache" "$wine" "$worker" run --rootfs "$rootfs" --rootfs-writable "$guest" overlay) \
        >"$out/overlay.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/overlay.raw" >"$out/overlay.out"
    if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/overlay.out"; then
        printf 'wine smoke: the overlay checks failed (status %s):\n' "$status"
        grep -v '^ok ' "$out/overlay.out" | tail -n 20 | sed 's/^/    /'
        problems=1
    else
        printf 'wine smoke: %d overlay checks passed\n' "$(grep -c '^ok ' "$out/overlay.out")"
    fi
else
    printf 'wine smoke: overlay checks skipped (no python3 to pack a rootfs)\n'
fi
printf 'wine smoke: %d checks passed, %d failed (%d known), with both engines\n' "$total_passed" "$total_failed" \
    "$total_known"
exit "$problems"
