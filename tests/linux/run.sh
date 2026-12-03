#!/bin/sh
# Builds the Linux x86-64 worker (runtime/linux/) and runs guest programs with each of its engines.
#
#   sh tests/linux/run.sh [OUT_DIR]
#
# Needs an x86-64 Linux host, and zig to build the static musl guest programs (ZIG, default: zig on PATH).
# CC selects the compiler for the worker and for the dynamically linked guest programs, which use the
# host's own C library and dynamic linker. ELFRUN_TEST_ROOTFS names an x86-64 Linux root file system
# (an unpacked Alpine minirootfs, for one) to also run its programs under ELFRUN_ROOT, and with it
# as the lower layer of an overlay (ELFRUN_ROOT_UPPER).
#
# The tests run as three parts at once, each a run of this script in OUT_DIR/part-NAME on the one
# build: shadow (the tests named shadow-*), aot (aot-*) and shared (the others). A test's name says
# its part, so a new test needs nothing more, as long as it reads only files its own part wrote; a
# check written out by hand asks `selected NAME` first. LINUX_TEST_PARTS=all runs every test in one
# process.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
zig=${ZIG:-zig}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

part=${LINUX_TEST_PART:-}
built=$out
if [ -n "$part" ]; then
    built=$LINUX_TEST_BUILT
    # Every program the build made, so a new one needs no list. The parts' own logs are not the build's.
    for file in "$built"/*; do
        case $file in "$built"/part-*) continue ;; esac
        if [ -f "$file" ]; then ln -sf "$file" "$out/${file##*/}"; fi
    done
else
sh "$runtime/linux/build.sh" "$out"
# Two link forms of the same program: a fixed-address executable and a static PIE.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/smoke.c" -o "$out/smoke"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/smoke.c" -o "$out/smoke_pie"
# And one the host's dynamic linker loads, with the host's C library.
"${CC:-cc}" -O1 -pthread "$here/smoke.c" -o "$out/smoke_dynamic"
# Terminal job control on pseudo-terminals, for the guest and, to check its expectations, the host.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/tty.c" -o "$out/tty"
"${CC:-cc}" -O1 "$here/tty.c" -o "$out/tty_host"
# Stops and continues of a process group that forks, for the guest and the host.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/stop_stress.c" -o "$out/stop_stress"
"${CC:-cc}" -O1 "$here/stop_stress.c" -o "$out/stop_stress_host"
# The loopback and identity program, for the guest, and for the host to play a host process outside the instance.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/loopback.c" -o "$out/loopback"
"${CC:-cc}" -O1 "$here/loopback.c" -o "$out/loopback_host"
# Escapes from translation (runtime/refactor/05-engine.md, "Isolation"): fixed-address, for its far branches.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/escape.c" -o "$out/escape"
# Credentials, ownership and permissions (runtime/refactor/15-credentials.md).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/cred.c" -o "$out/cred"
# Process creation under load: fork, exec, vfork and posix_spawn, many times over.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/spawn.c" -o "$out/spawn"
# A jobserver loop as GNU make's: waits with pselect6's, ppoll's and epoll_pwait's mask.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/jobserver.c" -o "$out/jobserver"
# The vDSO's clocks against the system calls (core/vdso.h).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/vdso_clock.c" -o "$out/vdso_clock"
# A program that loads a library with dlopen, and two builds of the library that differ in a value.
"${CC:-cc}" -O1 "$here/dlopen.c" -o "$out/dlopen" -ldl
for value in 1 2; do
    "${CC:-cc}" -O1 -shared -fPIC -DLIBRARY_VALUE="$value" "$here/dlopen.c" -o "$out/libdlopen-$value.so"
done
# A program built for x86-64-v3.
"${CC:-cc}" -O3 -march=x86-64-v3 "$here/march.c" -o "$out/march_v3"
# Snapshots, FUSE and AF_UNIX sockets in the guest.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/snapshot.c" -o "$out/snapshot"
"${CC:-cc}" -O1 -pthread "$here/snapshot.c" -o "$out/snapshot_dynamic"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/fuse.c" -o "$out/fuse"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/unix.c" -o "$out/unix"
# Code that changes as it runs, as a JIT compiler's.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/jit.c" -o "$out/jit"
# The instance broker in real host processes, against core/ and the broker alone.
. "$runtime/tools/sources.sh"
. "$runtime/tools/objects.sh"
objects_init "$runtime"
broker_sources="$(runtime_sources "$runtime" core host-linux abi-x86_64) $runtime/linux/broker.c $runtime/linux/host_process.c $runtime/linux/syscall_filter.c $here/broker.c"
# shellcheck disable=SC2046,SC2086 # one path or flag per word; paths contain no spaces
if ! objects=$(objects_compile "$out/broker-obj" "${CC:-cc}" -std=c11 -D_GNU_SOURCE -O1 -Wall -Wextra -Werror -I "$runtime" \
        $(runtime_cflags "$runtime" core host-linux abi-x86_64) -- $broker_sources); then
    # shellcheck disable=SC2086
    objects_failed "$out/broker-obj" $broker_sources
    exit 1
fi
# shellcheck disable=SC2086
"${CC:-cc}" $objects -lpthread -o "$out/broker"
# The worker's system call filter (linux/syscall_filter.h) in a host process.
"${CC:-cc}" -std=c11 -D_GNU_SOURCE -O1 -Wall -Wextra -Werror -I "$runtime" "$runtime/linux/syscall_filter.c" \
    "$here/syscall_filter.c" -lpthread -o "$out/syscall_filter"
fi
worker=$built/elfrun-linux

# Every program is built before any part starts: the parts only run them.
# The run that built starts the parts, each in its own directory and with its own cache, and reports
# them together.
if [ -z "$part" ] && [ "${LINUX_TEST_PARTS:-}" != all ]; then
    parts=${LINUX_TEST_PARTS:-shadow aot shared}
    for name in $parts; do
        LINUX_TEST_PART=$name LINUX_TEST_BUILT=$out sh "$0" "$out/part-$name" >"$out/part-$name.log" 2>&1 &
        eval "pid_$name=\$!"
    done
    total=0 failed=
    for name in $parts; do
        eval "wait \$pid_$name" || failed="$failed part-$name"
        grep -v '^linux engine tests' "$out/part-$name.log" || true
        count=$(sed -n 's/^linux engine tests: \([0-9]*\) passed$/\1/p' "$out/part-$name.log")
        total=$((total + ${count:-0}))
        sed -n 's/^linux engine tests failed://p' "$out/part-$name.log" | tr ' ' '\n' | sed '/^$/d' >>"$out/failed.list"
    done
    if [ -n "$failed" ]; then
        # A part that stopped before its verdict names no test, so the parts that failed are named too.
        printf 'linux engine tests failed:%s%s\n' "$failed" "$(tr '\n' ' ' <"$out/failed.list" | sed 's/^/ /;s/ $//')"
        exit 1
    fi
    printf 'linux engine tests: %d passed\n' "$total"
    exit 0
fi
[ -n "$part" ] || part=all
# Whether this run's part has the test NAME.
selected() { # name
    case $part in all) return 0 ;; esac
    case $1 in
        shadow-*) test "$part" = shadow ;;
        aot-*) test "$part" = aot ;;
        *) test "$part" = shared ;;
    esac
}

# Translated images go to a cache of this run's own, which starts empty.
rm -rf "$out/cache"
ELFRUN_CACHE_DIR=$out/cache
export ELFRUN_CACHE_DIR

failed=
passed=0
expect() { # name expected-status command...
    selected "$1" || return 0
    name=$1 expected=$2
    shift 2
    status=0
    "$@" >"$out/$name.out" 2>"$out/$name.err" </dev/null || status=$?
    if [ "$status" -eq "$expected" ]; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$name"
    else
        printf '%s: FAILED (status %s, expected %s)\n' "$name" "$status" "$expected"
        sed 's/^/    /' "$out/$name.out" "$out/$name.err" | tail -n 30
        failed="$failed $name"
    fi
}
# Checks that the last run of test NAME wrote a line matching PATTERN to stdout or stderr.
expect_line() { # name stdout|stderr pattern
    selected "$1" || return 0
    if grep -qx -- "$3" "$out/$1.$(test "$2" = stdout && echo out || echo err)"; then
        passed=$((passed + 1))
    else
        printf '%s: FAILED (no %s line "%s")\n' "$1" "$2" "$3"
        sed 's/^/    /' "$out/$1.out" "$out/$1.err" | tail -n 30
        failed="$failed $1-$2"
    fi
}

# The program's expectations are Linux's: check them on the host kernel first.
for program in smoke smoke_pie smoke_dynamic; do
    expect "$program-host" 0 env SMOKE_ENV=yes "$out/$program"
done
expect spawn-host 0 "$out/spawn"

# Every engine runs the same programs (runtime/linux/engine.h).
for engine in shadow aot; do
    run() { env ELFRUN_ENGINE=$engine "$@"; }
    for program in smoke smoke_pie smoke_dynamic; do
        test_name=$engine-$program
        # The broker checks import a sibling's descriptor through the worker's test-only ioctls.
        expect "$test_name" 0 run SMOKE_ENV=yes ELFRUN_TEST_HOOKS=1 "$worker" "$out/$program"
        if selected "$test_name" && { ! grep -qx PASSED "$out/$test_name.out" || ! grep -qx 'smoke stderr' "$out/$test_name.err"; }; then
            printf '%s: FAILED (output)\n' "$test_name"
            failed="$failed $test_name-output"
        fi
        expect "$test_name-exit" 42 run "$worker" "$out/$program" exit 42
        # A fault with no guest handler ends the process with SIGSEGV, as on Linux.
        expect "$test_name-fault" 139 sh -c 'ELFRUN_ENGINE=$1 "$2" "$3" fault; exit $?' sh "$engine" "$worker" "$out/$program"
    done
    expect "$engine-spawn" 0 run "$worker" "$out/spawn"
    expect_line "$engine-spawn" stdout PASSED
done

# POSIX shared memory on the instance's /dev/shm: shm_open, O_EXCL, MAP_SHARED shared with fork
# children, with processes that open it by name and with exec'd programs, and unlink while mapped.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/shm.c" -o "$out/shm"
expect shm-host 0 "$out/shm"
for engine in shadow aot; do
    expect "$engine-shm" 0 env ELFRUN_ENGINE=$engine "$worker" "$out/shm"
    expect_line "$engine-shm" stdout PASSED
done

# A cache of its own for the tests that follow, which starts empty: the copies of earlier runs
# that finish their translations for the cache (aot without -wait) write to the cache they had.
fresh_cache() { # name
    ELFRUN_CACHE_DIR=$out/cache-$1
    rm -rf "$ELFRUN_CACHE_DIR"
}

# The AOT engine translates the program before it starts (aot-wait: the guest waits for it), and
# the next run loads that translation from the cache (the guest layout is the same on every run).
for program in smoke smoke_pie; do
    fresh_cache "$program"
    for round in translate load; do
        test_name=aot-cache-$program-$round
        expect "$test_name" 0 env ELFRUN_ENGINE=aot-wait ELFRUN_SHADOW_TRACE=1 SMOKE_ENV=yes "$worker" "$out/$program"
        if [ "$round" = translate ]; then state='translated ahead of time'; else state='loaded from the cache'; fi
        expect_line "$test_name" stderr "elfrun-x86-shadow: image 0x[0-9a-f]*-0x[0-9a-f]*: [0-9]* blocks $state"
        expect_line "$test_name" stdout PASSED
    done
done

# A dynamically linked program is an image for each ELF file mapped executable: the program, its
# interpreter, the vDSO and the libraries the dynamic linker maps. All of them are cached.
fresh_cache smoke_dynamic
images=
for round in translate load; do
    test_name=aot-cache-smoke_dynamic-$round
    selected "$test_name" || continue
    expect "$test_name" 0 env ELFRUN_ENGINE=aot-wait ELFRUN_SHADOW_TRACE=1 SMOKE_ENV=yes "$worker" "$out/smoke_dynamic"
    if [ "$round" = translate ]; then state='translated ahead of time'; else state='loaded from the cache'; fi
    # The smoke test's own child processes run it again, so each image may be reported more than once.
    count=$(grep "^elfrun-x86-shadow: image .* blocks $state\$" "$out/$test_name.err" | sort -u | wc -l)
    if [ "$count" -ge 4 ] && [ "$count" = "${images:-$count}" ] &&
        ! grep -q '^elfrun-x86-shadow: image .* not installed$' "$out/$test_name.err"; then
        passed=$((passed + 1))
    else
        printf '%s: FAILED (%s images %s, expected at least 4, as many as before)\n' "$test_name" "$count" "$state"
        failed="$failed $test_name-images"
    fi
    images=$count
done

# A library the program loads with dlopen is translated when the dynamic linker maps it: none of its
# blocks waits for its first run, not even one only a pointer reaches. The next run loads it from
# the cache, and a library of the same name and address with other contents is another entry.
# Checks that the last run of test NAME mapped the library at the image whose state is STATE, and
# translated none of its blocks at run time.
expect_library() { # name state
    selected "$1" || return 0
    function=$(sed -n 's/^function \(0x[0-9a-f]*\)$/\1/p' "$out/$1.out")
    range=
    for line in $(sed -n "s/^elfrun-x86-shadow: image \(0x[0-9a-f]*-0x[0-9a-f]*\): [0-9]* blocks $2\$/\1/p" "$out/$1.err"); do
        if [ -n "$function" ] && [ $((function >= ${line%-*})) = 1 ] && [ $((function < ${line#*-})) = 1 ]; then range=$line; fi
    done
    late=0
    for block in $(sed -n 's/^elfrun-x86-shadow: block \(0x[0-9a-f]*\) translated at run time$/\1/p' "$out/$1.err"); do
        if [ -n "$range" ] && [ $((block >= ${range%-*})) = 1 ] && [ $((block < ${range#*-})) = 1 ]; then late=$((late + 1)); fi
    done
    if [ -n "$range" ] && [ "$late" = 0 ]; then
        passed=$((passed + 1))
    else
        printf '%s: FAILED (library %s at %s %s, %s of its blocks translated at run time)\n' "$1" "$function" "${range:-no image}" "$2" "$late"
        sed 's/^/    /' "$out/$1.out" "$out/$1.err" | tail -n 30
        failed="$failed $1-library"
    fi
}
fresh_cache dlopen
for round in 1-translate 1-load 2-translate 2-load; do
    value=${round%-*}
    cp "$out/libdlopen-$value.so" "$out/libdlopen.so"
    [ "${round#*-}" = translate ] && state='translated ahead of time' || state='loaded from the cache'
    test_name=aot-dlopen-$round
    expect "$test_name" 0 env ELFRUN_ENGINE=aot-wait ELFRUN_SHADOW_TRACE=1 "$worker" "$out/dlopen" "$out/libdlopen.so"
    expect_line "$test_name" stdout "value $value"
    expect_library "$test_name" "$state"
done
# A cache entry holds wherever the image is (position-independent translation): the same library
# at another address loads from the cache, its code fixed up for the address, and gives the same
# result.
test_name=aot-relocate
"${CC:-cc}" -O1 -shared -fPIC -DLIBRARY_VALUE=7 "$here/dlopen.c" -o "$out/librelocate.so"
fresh_cache relocate
expect "$test_name-first" 0 env ELFRUN_ENGINE=aot-wait ELFRUN_SHADOW_TRACE=1 "$worker" "$out/dlopen" "$out/librelocate.so"
expect_library "$test_name-first" 'translated ahead of time'
expect "$test_name" 0 env ELFRUN_ENGINE=aot-wait ELFRUN_SHADOW_TRACE=1 ELFRUN_SHADOW_STATS=1 \
    "$worker" "$out/dlopen" "$out/librelocate.so" shift
expect_line "$test_name" stdout 'value 7'
expect_library "$test_name" 'loaded from the cache'
if ! selected "$test_name"; then
    :
elif [ "$(sed -n 's/^function //p' "$out/$test_name.out")" != "$(sed -n 's/^function //p' "$out/$test_name-first.out")" ] &&
    grep -q '^elfrun-x86-shadow: stats .* image_relocations=[1-9]' "$out/$test_name.err"; then
    passed=$((passed + 1))
else
    printf '%s: FAILED (the library is not at another address, or its entry was not relocated)\n' "$test_name"
    failed="$failed $test_name-moved"
fi

# Without -wait, an image the cache does not have is translated on the engine's thread while the
# guest goes on, and installed when done: here while the program sleeps. The thread stores what it
# translated, so the next run loads every image.
fresh_cache background
for round in translate load; do
    test_name=aot-background-$round
    expect "$test_name" 0 env ELFRUN_ENGINE=aot ELFRUN_SHADOW_TRACE=1 ELFRUN_SHADOW_STATS=1 "$worker" /bin/sleep 1
    if [ "$round" = translate ]; then
        expect_line "$test_name" stderr 'elfrun-x86-shadow: image 0x[0-9a-f]*-0x[0-9a-f]*: translating in the background'
        expect_line "$test_name" stderr 'elfrun-x86-shadow: image 0x[0-9a-f]*-0x[0-9a-f]*: [1-9][0-9]* blocks translated in the background'
        expect_line "$test_name" stderr 'elfrun-x86-shadow: stats .* image_background=[1-9][0-9]* .*'
    else
        expect_line "$test_name" stderr 'elfrun-x86-shadow: image 0x[0-9a-f]*-0x[0-9a-f]*: [1-9][0-9]* blocks loaded from the cache'
        if selected "$test_name" && grep -q 'in the background' "$out/$test_name.err"; then
            printf '%s: FAILED (an image was not in the cache)\n' "$test_name"
            failed="$failed $test_name-cached"
        fi
    fi
done
# A program that ends before the thread is done leaves the rest to a copy of its process, which
# outlives it (the instance does not wait for it) and fills the cache for the next run.
fresh_cache apart
test_name=aot-apart
expect "$test_name-first" 0 env ELFRUN_ENGINE=aot "$worker" /bin/true
expect "$test_name-wait" 0 sh -c 'for i in $(seq 200); do [ "$(ls "$1" 2>/dev/null | grep -vc "\.")" -ge 4 ] && exit 0; sleep 0.1; done; exit 1' \
    sh "$ELFRUN_CACHE_DIR/x86-64-image"
expect "$test_name" 0 env ELFRUN_ENGINE=aot ELFRUN_SHADOW_TRACE=1 "$worker" /bin/true
if selected "$test_name" && { grep -q 'in the background' "$out/$test_name.err" ||
        ! grep -q 'blocks loaded from the cache$' "$out/$test_name.err"; }; then
    printf '%s: FAILED (the images were not all in the cache)\n' "$test_name"
    failed="$failed $test_name-cached"
fi
expect shadow-dlopen 0 env ELFRUN_ENGINE=shadow "$worker" "$out/dlopen" "$out/libdlopen.so"
expect_line shadow-dlopen stdout 'value 2'

# Code space is reused once full (engine/shadow/x86_64.c, recycle_locked): with six banks of 64 KiB
# of code, which the program's own code shares, every version of the generated code fills them many
# times over, while two other threads run translated code all the time, one of them without system
# calls.
for engine in shadow aot; do
    expect "$engine-jit-churn" 0 env ELFRUN_ENGINE=$engine ELFRUN_SHADOW_BANKS=6:65536 ELFRUN_SHADOW_STATS=1 \
        "$worker" "$out/jit" churn
    expect_line "$engine-jit-churn" stdout 'ok churn 20000'
    expect_line "$engine-jit-churn" stderr '.* recycles=[1-9][0-9]* .*'
    # Signals interrupt translations anywhere, also where they keep guest registers below RSP or on
    # the guest's stack; code another thread rewrites is never run as it was before (the page is
    # watched before its bytes are read).
    expect "$engine-jit-kicks" 0 env ELFRUN_ENGINE=$engine "$worker" "$out/jit" kicks
    expect_line "$engine-jit-kicks" stdout 'ok kicks 20000'
    expect "$engine-jit-smc" 0 env ELFRUN_ENGINE=$engine "$worker" "$out/jit" smc
    expect_line "$engine-jit-smc" stdout 'ok smc 20000'
done

# The host's own programs, through its dynamic linker.
for engine in shadow aot; do
    expect "$engine-host-echo" 0 env ELFRUN_ENGINE=$engine "$worker" /bin/echo dynamic echo
    expect_line "$engine-host-echo" stdout 'dynamic echo'
    expect "$engine-host-ls" 0 env ELFRUN_ENGINE=$engine "$worker" /bin/ls -a "$here"
    expect_line "$engine-host-ls" stdout 'smoke.c'
    # A shell that runs other programs: fork, execve, pipes and wait.
    expect "$engine-host-sh" 0 env ELFRUN_ENGINE=$engine "$worker" /bin/sh -c "ls '$here' | grep -c 'smoke\\.c' && echo done"
    expect_line "$engine-host-sh" stdout 1
    expect_line "$engine-host-sh" stdout done
done

# The signal a wait's temporary mask lets in is delivered with that mask still in force (make -j's
# jobserver loop spun when it was not: tests/linux/jobserver.c).
for engine in shadow aot; do
    expect "$engine-jobserver" 0 env ELFRUN_ENGINE=$engine "$worker" "$out/jobserver"
    expect_line "$engine-jobserver" stdout PASSED
done

# The vDSO's clocks read the time data page the worker keeps (core/vdso.h): they agree with the
# system calls and never step back, under every RDTSC policy. Where the host keeps its own time
# on the TSC the page reads it directly, and a call must cost well under a system call.
fast=
[ "$(cat /sys/devices/system/clocksource/clocksource0/current_clocksource 2>/dev/null)" = tsc ] && fast=fast
for engine in shadow aot; do
    expect "$engine-vdso-clock" 0 env ELFRUN_ENGINE=$engine "$worker" "$out/vdso_clock" $fast
    expect_line "$engine-vdso-clock" stdout PASSED
    for policy in emulate forbid; do
        expect "$engine-vdso-clock-$policy" 0 env ELFRUN_ENGINE=$engine ELFRUN_INSN_POLICY=rdtsc=$policy \
            "$worker" "$out/vdso_clock"
        expect_line "$engine-vdso-clock-$policy" stdout PASSED
    done
done

# Terminal job control (core/sys_process.h, "Terminals"): on pseudo-terminals the guest makes
# (tests/linux/tty.c), and on the terminal the worker runs on, which pty_expect.py makes the
# controlling terminal of a login shell's job: ^C and ^Z typed at it reach the guest's foreground
# job, not its parent. Linux's answers first.
terminal() { python3 "$here/pty_expect.py" 30 expect:ready "send:\x03" expect:ready "send:\x1a" expect:done -- "$@" foreground; }
# The guest's sessions are the instance's own, whatever host session the worker runs in: also as a
# host session leader (setsid), where the host sees the workers' group as orphaned and would drop a
# stop signal the guest's ^Z sends.
expect tty-host 0 "$out/tty_host"
expect_line tty-host stdout PASSED
if command -v setsid >/dev/null 2>&1; then
    expect tty-host-setsid 0 setsid -w "$out/tty_host"
    expect_line tty-host-setsid stdout PASSED
fi
if command -v python3 >/dev/null 2>&1; then
    expect tty-host-terminal 0 terminal "$out/tty_host"
fi
for engine in shadow aot; do
    expect "$engine-tty" 0 env ELFRUN_ENGINE=$engine "$worker" "$out/tty"
    expect_line "$engine-tty" stdout PASSED
    if command -v setsid >/dev/null 2>&1; then
        expect "$engine-tty-setsid" 0 setsid -w env ELFRUN_ENGINE=$engine "$worker" "$out/tty"
        expect_line "$engine-tty-setsid" stdout PASSED
    fi
    if command -v python3 >/dev/null 2>&1; then
        expect "$engine-tty-terminal" 0 terminal env ELFRUN_ENGINE=$engine "$worker" "$out/tty"
        for check in terminal-sigint terminal-sigtstp terminal-foreground-only; do
            expect_line "$engine-tty-terminal" stdout ".*ok $check" # after the echo of what was typed
        done
    fi
done

# A guest stop takes effect only where the stopped worker holds no lock of the kernel's
# (core/sys_signal.c, "Stops"): a process group that forks is stopped and continued again and
# again, and nothing waits forever on a lock a stopped process holds. A hang ends at the time limit.
expect stop-stress-host 0 timeout 60 "$out/stop_stress_host"
expect_line stop-stress-host stdout PASSED
for engine in shadow aot; do
    expect "$engine-stop-stress" 0 timeout 120 env ELFRUN_ENGINE=$engine "$worker" "$out/stop_stress"
    expect_line "$engine-stop-stress" stdout PASSED
done

# The worker's system call filter (linux/syscall_filter.h): 32-bit and x32 system calls end the
# process. Every process of the instance has it, the broker too, unless ELFRUN_UNSAFE_NO_SECCOMP=1.
expect syscall-filter 0 "$out/syscall_filter"
expect_line syscall-filter stdout PASSED
expect syscall-filter-unsafe 0 "$out/syscall_filter" unsafe
expect_line syscall-filter-unsafe stdout PASSED
# The filters of the worker's processes, broker and guest, while the guest waits: "2" for each
# (SECCOMP_MODE_FILTER).
filters() { # expected-mode env...
    mode=$1
    shift
    env "$@" "$worker" "$out/smoke" pause &
    broker=$!
    found=
    tries=0
    while [ "$tries" -lt 100 ]; do
        guest=$(pgrep -P "$broker") && found="$(sed -n 's/^Seccomp:[[:space:]]*//p' "/proc/$broker/status" \
            "/proc/$guest/status" | tr '\n' ' ')" && [ "$found" = "$mode $mode " ] && break
        tries=$((tries + 1))
        sleep 0.1
    done
    kill "$broker"
    wait "$broker" || :
    printf 'filters: %s\n' "$found"
    test "$found" = "$mode $mode "
}
expect syscall-filter-worker 0 filters 2
expect syscall-filter-worker-unsafe 0 filters 0 ELFRUN_UNSAFE_NO_SECCOMP=1

# Instructions that would leave translated code, enter a kernel or change the host's thread state
# (tests/linux/escape.c): each does what it does on 64-bit Linux, never on the host. Linux's
# answers first.
expect escape-host 0 env ESCAPE_HOST=1 "$out/escape"
expect_line escape-host stdout PASSED
for engine in shadow aot; do
    expect "$engine-escape" 0 env ELFRUN_ENGINE=$engine "$worker" "$out/escape"
    expect_line "$engine-escape" stdout PASSED
done
expect shadow-escape-baseline 0 env ELFRUN_ENGINE=shadow ELFRUN_CPU=x86-64-v2 "$worker" "$out/escape"
expect_line shadow-escape-baseline stdout PASSED

# A root file system of the guest's own, which its paths, ".." and symbolic links cannot leave.
root=$out/root
rm -rf "$root"
mkdir -p "$root/bin" "$root/tmp"
cp "$out/smoke" "$root/bin/smoke"
for engine in shadow aot; do
    expect "$engine-confined-root" 0 env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$root SMOKE_ENV=yes "$worker" /bin/smoke
    expect_line "$engine-confined-root" stdout PASSED
done
expect confined-root-missing 125 env ELFRUN_ROOT=$root "$worker" "$out/smoke"

# Path resolution and its cache (runtime/refactor/18-path-resolution.md) under each policy of a
# confined root: what the guest changes is seen at once, by its other processes too. With
# revalidate, a change made outside the instance is seen too.
for engine in shadow aot; do
    for cache in trust revalidate none; do
        rm -rf "$root/p"
        expect "$engine-paths-$cache" 0 env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$root ELFRUN_ROOT_CACHE=$cache \
            "$worker" /bin/smoke paths
        expect_line "$engine-paths-$cache" stdout PASSED
    done
    if selected "$engine-paths-external"; then
        rm -rf "$root/ext"
        mkdir -p "$root/ext/a"
        : >"$root/ext/a/f"
        (for _ in $(seq 1000); do
            if [ -e "$root/ext/ready" ]; then mv "$root/ext/a" "$root/ext/b"; break; fi
            sleep 0.01
        done) &
        renamer=$!
        expect "$engine-paths-external" 0 env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$root ELFRUN_ROOT_CACHE=revalidate \
            "$worker" /bin/smoke external
        expect_line "$engine-paths-external" stdout PASSED
        wait "$renamer" || true
    fi
done

# The root as an overlay (core/fs/overlayfs.h): ELFRUN_ROOT is only read, the changes go to
# ELFRUN_ROOT_UPPER, with whiteouts for what the guest removed.
for engine in shadow aot; do
    layers=$out/overlay-$engine
    rm -rf "$layers"
    mkdir -p "$layers/upper"
    "$out/smoke" overlay-lower "$layers/lower"
    cp "$out/smoke" "$layers/lower/bin/smoke"
    expect "$engine-overlay" 0 env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$layers/lower ELFRUN_ROOT_UPPER=$layers/upper \
        "$worker" /bin/smoke overlay
    expect_line "$engine-overlay" stdout PASSED
    expect "$engine-overlay-layers" 0 sh -c 'cd "$1" && test "$(cat lower/etc/issue)" = lower && test -f lower/etc/dir/x &&
        test "$(cat upper/bin/ls)" = new && test -f upper/etc/dir/.wh..wh..opq && test -f upper/etc/issue && ! test -e upper/usr2 &&
        test -f lower/opt/deep/f && test -f upper/usr/lib/f && test -f upper/opt/deep/new && test -e upper/opt/.wh.g' \
        sh "$layers"
done

# Credentials (runtime/refactor/15-credentials.md). The expectations are Linux's: as root, the host
# kernel checks them first.
# The checks switch to other users, who must be able to reach their directories: where a directory
# above OUT_DIR is closed to others, they work in a directory of their own under /tmp.
cred_base=$out
path=$out
while [ "$path" != / ]; do
    case $(stat -c %A "$path") in
        *[xt]) ;;
        *) cred_base=$(mktemp -d /tmp/vmia-cred.XXXXXX) && chmod 755 "$cred_base" && break ;;
    esac
    path=$(dirname "$path")
done
if [ "$(id -u)" = 0 ] && selected cred-host-root; then
    rm -rf "$cred_base/cred-host"
    mkdir -m 755 "$cred_base/cred-host"
    expect cred-host-root 0 "$out/cred" root "$cred_base/cred-host"
    expect_line cred-host-root stdout PASSED
fi
for engine in shadow aot; do
    cred() { # [NAME=VALUE...] MODE ARGS...: the guest program, with those variables for the worker
        assignments=
        while case $1 in *=*) true ;; *) false ;; esac; do
            assignments="$assignments $1"
            shift
        done
        # shellcheck disable=SC2086 # NAME=VALUE words without spaces
        env ELFRUN_ENGINE=$engine $assignments "$worker" "$out/cred" "$@"
    }
    selected "$engine-cred-root" || continue
    dir=$cred_base/cred-$engine
    rm -rf "$dir"
    mkdir -m 755 "$dir" "$dir/root" "$dir/user" "$dir/setuid-off" "$dir/setuid-on"
    # root by default: set*id, capabilities, prctl, groups, DAC, the sticky bit and kill.
    expect "$engine-cred-root" 0 cred root "$dir/root"
    expect_line "$engine-cred-root" stdout PASSED
    expect "$engine-cred-whoami" 0 cred whoami
    expect_line "$engine-cred-whoami" stdout 'uid=0 euid=0 suid=0 gid=0 egid=0 secure=0'
    # --user: a plain user, without capabilities, owning the host's files and what it makes.
    expect "$engine-cred-user" 0 cred ELFRUN_USER=1000:1000 user 1000 1000 "$dir/user"
    expect_line "$engine-cred-user" stdout PASSED
    expect "$engine-cred-user-whoami" 0 cred ELFRUN_USER=1000:100 whoami
    expect_line "$engine-cred-user-whoami" stdout 'uid=1000 euid=1000 suid=1000 gid=100 egid=100 secure=0'
    # An owner the guest gives a host file stays with the file (its user.vmia.owner attribute),
    # whatever identity a later run has.
    expect "$engine-cred-chown" 0 cred chown "$dir/owned" 1234 5678
    expect "$engine-cred-owner" 0 cred owner "$dir/owned" 1234 5678 644
    expect "$engine-cred-owner-user" 0 cred ELFRUN_USER=1000 owner "$dir/owned" 1234 5678 644
    # A file of another user's, mode 0600: closed to a plain user, through either identity.
    expect "$engine-cred-secret" 0 cred chown "$dir/secret" 1 1
    chmod 600 "$dir/secret"
    expect "$engine-cred-unreadable" 0 cred unreadable "$dir/secret"
    expect "$engine-cred-unreadable-user" 0 cred ELFRUN_USER=1000 unreadable "$dir/secret"
    # A host file system that cannot record owners refuses a chown that would change one.
    expect "$engine-cred-chown-refused" 0 cred ELFRUN_TEST_HOOKS=owner-unsupported chown-refused "$dir/refused"
    # Set-ID bits count only with ELFRUN_ALLOW_SETUID, and then not under no_new_privs.
    expect "$engine-cred-setuid-off" 0 cred setuid-exec "$dir/setuid-off" 0
    expect "$engine-cred-setuid-on" 0 cred ELFRUN_ALLOW_SETUID=1 setuid-exec "$dir/setuid-on" 1
    expect_line "$engine-cred-setuid-on" stdout 'ok setuid-exec-no-new-privs'
done
[ "$cred_base" = "$out" ] || rm -rf "$cred_base"

if [ -n "${ELFRUN_TEST_ROOTFS:-}" ]; then
    for engine in shadow aot; do
        rootfs() { env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$ELFRUN_TEST_ROOTFS "$worker" "$@"; }
        expect "$engine-rootfs-sh" 0 rootfs /bin/sh -c 'cd /etc/../.. && pwd && echo $((6 * 7))'
        expect_line "$engine-rootfs-sh" stdout /
        expect_line "$engine-rootfs-sh" stdout 42
        # An interactive busybox sh with job control, on the terminal the worker runs on and on a
        # pseudo-terminal the guest makes (tty.c, from an overlay over the rootfs): ^C ends its
        # foreground "sleep 100", and the shell prompts again and runs the next command; ^Z stops it.
        # The job says when it runs, in the foreground ("25ready", which the shell's echo of the
        # line does not show).
        if command -v python3 >/dev/null 2>&1; then
            expect "$engine-rootfs-tty-interrupt" 0 env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$ELFRUN_TEST_ROOTFS \
                python3 "$here/pty_expect.py" 30 'expect:[#$] ' 'send:(echo $((5*5))ready; exec sleep 100)\n' expect:25ready 'send:\x03' 'expect:[#$] ' \
                'send:echo alive$((40+2))\n' expect:alive42 'send:exit\n' -- "$worker" /bin/sh -i
            expect "$engine-rootfs-tty-stop" 0 env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$ELFRUN_TEST_ROOTFS \
                python3 "$here/pty_expect.py" 30 'expect:[#$] ' 'send:(echo $((5*5))ready; exec sleep 100)\n' expect:25ready 'send:\x1a' expect:Stopped \
                'expect:[#$] ' 'send:kill -9 %1; wait; echo gone$((1+1))\n' expect:gone2 'send:exit\n' sleep:1 \
                'send:exit\n' -- "$worker" /bin/sh -i
        fi
        upper=$out/rootfs-tty-$engine
        rm -rf "$upper"
        mkdir -p "$upper"
        cp "$out/tty" "$upper/tty"
        expect "$engine-rootfs-tty-shell" 0 env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$ELFRUN_TEST_ROOTFS \
            ELFRUN_ROOT_UPPER=$upper "$worker" /tty shell /bin/sh
        expect_line "$engine-rootfs-tty-shell" stdout 'ok shell-survives-interrupt'
        expect "$engine-rootfs-ls" 0 rootfs /bin/ls /
        expect_line "$engine-rootfs-ls" stdout etc
        expect "$engine-rootfs-cat" 0 rootfs /bin/cat /etc/os-release
        expect_line "$engine-rootfs-cat" stdout 'ID=.*'
        # A script with a "#!" line, made executable and run with pipes in between.
        expect "$engine-rootfs-script" 0 rootfs /bin/sh -c \
            'printf "#!/bin/sh\nseq 1 \$1 | wc -l\n" > /tmp/count && chmod +x /tmp/count && /tmp/count 5 | tr 5 x && rm /tmp/count'
        expect_line "$engine-rootfs-script" stdout x
        # The shell's trap is a signal handler; a background job ends by the host's default action.
        expect "$engine-rootfs-signals" 0 rootfs /bin/sh -c \
            'trap "echo trapped" USR1; kill -USR1 $$; sleep 5 & kill -TERM $!; wait $!; echo "status $?"'
        expect_line "$engine-rootfs-signals" stdout trapped
        expect_line "$engine-rootfs-signals" stdout 'status 143'
        # busybox's process tools read every process of the instance from /proc: two children of
        # the shell, one stopped, each with its parent and state; then killed by what pidof finds.
        expect "$engine-rootfs-processes" 0 rootfs /bin/sh -c '
            sleep 30 & a=$!; sleep 31 & b=$!
            for pid in $a $b; do
                until [ "$(cat /proc/$pid/comm)" = sleep ]; do sleep 0.1; done
            done
            kill -STOP $b
            both=$(printf "%s\n" $a $b | sort -n | tr "\n" " ")
            for try in 1 2 3 4 5 6 7 8 9 10; do
                ps -o pid,stat | grep -q "^ *$b T" && break
                sleep 0.1
            done
            ps -o pid,ppid,stat,comm,args | awk -v a=$a -v b=$b -v shell=$$ "
                \$1 == a && \$2 == shell { print \"running\", substr(\$3, 1, 1), \$4, \$5, \$6 }
                \$1 == b && \$2 == shell { print \"stopped\", substr(\$3, 1, 1), \$4, \$5, \$6 }"
            test "$(pgrep -P $$ sleep | sort -n | tr "\n" " ")" = "$both" && echo pgrep
            test "$(pgrep -f "^sleep 31$")" = $b && echo pgrep-f
            test "$(pidof sleep | tr " " "\n" | sort -n | tr "\n" " ")" = "$both" && echo pidof
            echo "top $(top -b -n 1 | grep -c " sleep 3[01]$")"
            kill -CONT $b; kill $(pidof sleep); wait
            pidof sleep || echo gone'
        expect_line "$engine-rootfs-processes" stdout 'running S sleep sleep 30'
        expect_line "$engine-rootfs-processes" stdout 'stopped T sleep sleep 31'
        expect_line "$engine-rootfs-processes" stdout pgrep
        expect_line "$engine-rootfs-processes" stdout pgrep-f
        expect_line "$engine-rootfs-processes" stdout pidof
        expect_line "$engine-rootfs-processes" stdout 'top 2'
        expect_line "$engine-rootfs-processes" stdout gone
        # The rootfs under an overlay: the shell and apk change it, a later run sees the changes,
        # and the rootfs itself stays as it was. apk wants root, the default identity.
        upper=$out/rootfs-upper-$engine
        rm -rf "$upper"
        mkdir -p "$upper"
        overlay() {
            env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$ELFRUN_TEST_ROOTFS ELFRUN_ROOT_UPPER=$upper \
                "$worker" "$@"
        }
        expect "$engine-overlay-sh" 0 overlay /bin/sh -c \
            'echo x > /etc/issue; rm /bin/ls; ls /bin; echo "ls $?"; busybox ls /bin; cat /etc/issue'
        expect_line "$engine-overlay-sh" stdout 'ls 127'
        expect_line "$engine-overlay-sh" stdout cat
        expect_line "$engine-overlay-sh" stdout x
        expect "$engine-overlay-sh-no-ls" 1 grep -qx ls "$out/$engine-overlay-sh.out"
        expect "$engine-overlay-apk" 0 overlay /bin/sh -c \
            'apk --no-network del libc-utils >/dev/null 2>&1; echo "del $?"; apk info 2>/dev/null | grep -c libc-utils
             mv /etc/apk /etc/apk2 && cat /etc/apk2/world'
        expect_line "$engine-overlay-apk" stdout 'del 0'
        expect_line "$engine-overlay-apk" stdout 0
        expect_line "$engine-overlay-apk" stdout alpine-baselayout
        expect "$engine-overlay-again" 0 overlay /bin/sh -c 'cat /etc/issue; test -e /etc/apk || echo moved'
        expect_line "$engine-overlay-again" stdout x
        expect_line "$engine-overlay-again" stdout moved
        expect "$engine-overlay-lower" 0 sh -c 'test -f "$1/etc/apk/world" && test -L "$1/bin/ls" && ! grep -qx x "$1/etc/issue"' \
            sh "$ELFRUN_TEST_ROOTFS"
        # The network identity's files stay mounted over the overlay, read-only.
        expect "$engine-overlay-identity" 0 overlay /bin/sh -c 'cat /etc/hostname; echo x > /etc/hostname || echo refused'
        expect_line "$engine-overlay-identity" stdout elfrun
        expect_line "$engine-overlay-identity" stdout refused
        # Users (refactor/15-credentials.md): root adds one, su becomes it, and it meets the
        # permission bits; the owners stay in the upper layer for the next run.
        expect "$engine-overlay-users" 0 overlay /bin/sh -c '
            adduser -D -s /bin/sh alice && id alice
            echo secret > /root/secret && chmod 600 /root/secret
            su alice -c "id; cat /root/secret || echo cat refused; touch /etc/x || echo touch refused
                         touch /home/alice/mine && ls -ln /home/alice/mine"
            setpriv --nnp su alice -c "setpriv -d" | grep no_new_privs'
        expect_line "$engine-overlay-users" stdout 'uid=1000(alice) gid=1000(alice) groups=1000(alice)'
        expect_line "$engine-overlay-users" stdout 'cat refused'
        expect_line "$engine-overlay-users" stdout 'touch refused'
        expect_line "$engine-overlay-users" stdout '-rw-r--r-- *1 1000 *1000 .* /home/alice/mine'
        expect_line "$engine-overlay-users" stdout 'no_new_privs: 1'
        expect "$engine-overlay-users-again" 0 overlay /bin/sh -c 'stat -c "%U %G %a" /root/secret /home/alice/mine'
        expect_line "$engine-overlay-users-again" stdout 'root root 600'
        expect_line "$engine-overlay-users-again" stdout 'alice alice 644'
        # The guest's network identity, as busybox's tools read it from netlink, ioctls and files.
        expect "$engine-rootfs-network" 0 rootfs /bin/sh -c 'hostname; hostname -i; ip addr; ip route; ifconfig eth0'
        expect_line "$engine-rootfs-network" stdout elfrun
        expect_line "$engine-rootfs-network" stdout 10.0.2.15
        expect_line "$engine-rootfs-network" stdout '    inet 127.0.0.1/8 scope host lo'
        expect_line "$engine-rootfs-network" stdout '    inet 10.0.2.15/24 brd 10.0.2.255 scope global eth0'
        expect_line "$engine-rootfs-network" stdout '    link/ether 02:00:00:00:00:01 brd ff:ff:ff:ff:ff:ff'
        expect_line "$engine-rootfs-network" stdout 'default via 10.0.2.2 dev eth0 *'
        expect_line "$engine-rootfs-network" stdout ' *inet addr:10.0.2.15  Bcast:10.0.2.255  Mask:255.255.255.0'
    done
fi

# The instance broker (refactor/13-broker.md): a member imports a sibling's descriptor; another
# instance's member cannot, and dies with its broker; the members still running when the first
# process ends end with the instance.
expect broker 0 "$out/broker"
expect_line broker stdout PASSED
expect broker-instance-ended 0 sh -c 'pids=$(sed -n "s/^lingering //p" "$1"); test "$(echo $pids | wc -w)" -eq 2 || exit 2
    for pid in $pids; do for try in 1 2 3 4 5 6 7 8 9 10; do kill -0 "$pid" 2>/dev/null || continue 2; sleep 0.1; done; exit 1; done' \
    sh "$out/broker.out"

# The guest's network (refactor/10-network.md). Its loopback is the instance's own: two processes
# talk over 127.0.0.1 as on Linux, which the host checks first.
expect net-loopback-host 0 "$out/loopback_host" all
expect net-loopback 0 "$worker" "$out/loopback" all
expect_line net-loopback stdout 'tcp accepted 127.0.0.1:32768 from 127.0.0.1:32769'
expect_line net-loopback stdout 'udp done'
expect_line net-loopback stdout 'tcp6 done'
# Two instances each have port 8080 of their own 127.0.0.1, at the same time.
expect net-two-instances 0 sh -c '"$1" "$2" hold 8080 & first=$!; "$1" "$2" hold 8080 || exit 1; wait $first' \
    sh "$worker" "$out/loopback"
expect_line net-two-instances stdout 'held 8080'
# A host process reaches a guest's listener only at a port it publishes, from the gateway's address.
serve_and_connect() { # guest-port host-port [publish]
    rm -f "$out/net-serve.log"
    ELFRUN_PUBLISH=${3:-} "$worker" "$out/loopback" serve "$1" >"$out/net-serve.log" 2>&1 &
    server=$!
    tries=0
    until grep -q listening "$out/net-serve.log" 2>/dev/null || [ "$tries" -ge 50 ]; do
        sleep 0.1
        tries=$((tries + 1))
    done
    "$out/loopback_host" connect "$2"
    kill "$server" 2>/dev/null || true
    wait "$server" 2>/dev/null || true
    cat "$out/net-serve.log"
}
# Host ports are picked free at run time: other runs of these tests may be using the host's ports.
host_port=$("$out/loopback_host" free-port)
expect net-unpublished 0 serve_and_connect "$host_port" "$host_port"
expect_line net-unpublished stdout 'connect: refused'
host_port=$("$out/loopback_host" free-port)
expect net-published 0 serve_and_connect 8082 "$host_port" "$host_port:8082"
expect_line net-published stdout 'connect: served'
expect_line net-published stdout 'served 10\.0\.2\.2:[0-9]*'
expect net-bad-publish 125 env ELFRUN_PUBLISH=8082 "$worker" "$out/loopback" all
# The guest's network identity, the same through each of the kernel's ways of telling it.
expect net-identity 0 "$worker" "$out/loopback" identity
expect_line net-identity stdout 'hostname elfrun nodename elfrun'
expect_line net-identity stdout 'if lo index 1 up loopback addr 127.0.0.1 mask 255.0.0.0 mtu 65536 mac 00:00:00:00:00:00'
expect_line net-identity stdout 'if eth0 index 2 up addr 10.0.2.15 mask 255.255.255.0 mtu 1500 mac 02:00:00:00:00:01'
expect_line net-identity stdout 'nameindex 2 eth0'
expect_line net-identity stdout 'bound 10.0.2.15:0'
expect_line net-identity stdout 'outbound from 10.0.2.15'
expect_line net-identity stdout 'tun ENODEV'
expect_line net-identity stdout '/etc/hostname| elfrun'
expect_line net-identity stdout '/etc/resolv.conf| nameserver 8.8.8.8'
expect_line net-identity stdout '/proc/net/route| eth0	00000000	0202000A	0003.*'
expect_line net-identity stdout '/sys/class/net/eth0/address| 02:00:00:00:00:01'
expect_line net-identity stdout '/proc/net/tcp| *0: 0100007F:1092 00000000:0000 0A .*'

# The instruction policy: emulated instructions see what the policy says, forbidden ones raise
# SIGILL. RDRAND is only ever emulated here, so the host CPU need not have it.
emulate='rdtsc=emulate,rdtscp=emulate,rdrand=emulate,cpuid-clear=1:0:ecx:0xffffffff'
for engine in shadow aot; do
    test_name=$engine-policy-emulate
    expect "$test_name" 0 env ELFRUN_ENGINE=$engine ELFRUN_INSN_POLICY=$emulate "$worker" "$out/smoke" insn
    expect_line "$test_name" stdout 'cpuid-1-ecx 0'
    expect_line "$test_name" stdout 'tsc advances'
    expect_line "$test_name" stdout 'rdrand ready'
    expect "$engine-policy-forbid" 132 sh -c 'ELFRUN_ENGINE=$1 ELFRUN_INSN_POLICY=rdtsc=forbid "$2" "$3" insn; exit $?' \
        sh "$engine" "$worker" "$out/smoke"
    # A CPU baseline (abi/cpu_model.h): CPUID 1 ECX has exactly x86-64-v2's bits, whatever the host.
    test_name=$engine-cpu-baseline
    # RDTSCP and RDRAND are not x86-64-v2's: they run only emulated.
    expect "$test_name" 0 env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v2 ELFRUN_INSN_POLICY=rdrand=emulate,rdtscp=emulate \
        "$worker" "$out/smoke" insn
    expect_line "$test_name" stdout 'cpuid-1-ecx 0x982201'
    expect "$engine-cpu-baseline-rdtscp" 132 sh -c 'ELFRUN_ENGINE=$1 ELFRUN_CPU=x86-64-v2 "$2" "$3" insn; exit $?' \
        sh "$engine" "$worker" "$out/smoke"
done

# The instruction set (arch/x86_64/insn_isa.h): a named baseline is the guest's, whatever the host
# has. What it lacks raises SIGILL at the instruction, with the registers before it; LZCNT is BSR
# on a CPU without it. The x86-64-v3 cases need a host that has x86-64-v3.
host_v3=0
env ELFRUN_CPU=x86-64-v3 "$worker" "$out/smoke" exit 0 >/dev/null 2>&1 && host_v3=1
for engine in shadow aot; do
    for program in smoke smoke_dynamic; do
        test_name=$engine-isa-v2-$program
        expect "$test_name" 0 env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v2 "$worker" "$out/$program" isa
        for name in avx2 bmi2 movbe avx512 avx512-fp16; do expect_line "$test_name" stdout "isa $name sigill"; done
        expect_line "$test_name" stdout 'isa lzcnt 7'
        expect_line "$test_name" stdout 'isa skip red zone 16'
        [ "$host_v3" = 1 ] || continue
        test_name=$engine-isa-v3-$program
        expect "$test_name" 0 env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v3 "$worker" "$out/$program" isa
        for name in avx2 bmi2 movbe; do expect_line "$test_name" stdout "isa $name ran"; done
        for name in avx512 avx512-fp16; do expect_line "$test_name" stdout "isa $name sigill"; done
        expect_line "$test_name" stdout 'isa lzcnt 56'
        expect_line "$test_name" stdout 'isa skip ran'
    done
    # A program built for x86-64-v3 dies of SIGILL on a v2 guest; the host's C library picks its
    # functions by CPUID (ifunc), so an ordinary program runs every check there.
    expect "$engine-march-v3-on-v2" 132 sh -c 'ELFRUN_ENGINE=$1 ELFRUN_CPU=x86-64-v2 "$2" "$3"; exit $?' \
        sh "$engine" "$worker" "$out/march_v3"
    expect "$engine-dynamic-on-v2" 0 env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v2 SMOKE_ENV=yes \
        "$worker" "$out/smoke_dynamic"
    if [ "$host_v3" = 1 ]; then
        for cpu in x86-64-v3 host; do
            expect "$engine-march-v3-on-$cpu" 0 env ELFRUN_ENGINE=$engine ELFRUN_CPU=$cpu "$worker" "$out/march_v3"
            expect_line "$engine-march-v3-on-$cpu" stdout 'sum 45796237312'
        done
    fi
done

# The signal frame follows the guest's CPU (abi/signal_layout.h): its fpstate holds the components
# the guest's XCR0 has, where its CPUID puts them, and AT_MINSIGSTKSZ is Linux's for that CPU. The
# program checks the frame against CPUID itself; the lines are the baselines' sizes. A 2048-byte
# sigaltstack holds a v3 frame but not a v4 one (SIGSEGV, as on Linux). The host baseline gives
# what the host kernel gives.
expect xstate-host 0 "$out/smoke" xstate
host_v4=0
env ELFRUN_CPU=x86-64-v4 "$worker" "$out/smoke" exit 0 >/dev/null 2>&1 && host_v4=1
for engine in shadow aot; do
    test_name=$engine-xstate-v2
    expect "$test_name" 0 env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v2 "$worker" "$out/smoke" xstate
    expect_line "$test_name" stdout 'xstate minsigstksz 1440'
    expect_line "$test_name" stdout 'xstate fxsave 512'
    expect_line "$test_name" stdout 'xstate restored xmm'
    expect_line "$test_name" stdout 'xstate altstack 2048 ran'
    if [ "$host_v3" = 1 ]; then
        test_name=$engine-xstate-v3
        expect "$test_name" 0 env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v3 "$worker" "$out/smoke" xstate
        expect_line "$test_name" stdout 'xstate minsigstksz 1776'
        expect_line "$test_name" stdout 'xstate xfeatures 0x7 size 832'
        expect_line "$test_name" stdout 'xstate restored ymm'
        expect_line "$test_name" stdout 'xstate altstack 2048 ran'
    fi
    if [ "$host_v4" = 1 ]; then
        test_name=$engine-xstate-v4
        expect "$test_name" 0 env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v4 "$worker" "$out/smoke" xstate
        expect_line "$test_name" stdout 'xstate minsigstksz 3632'
        expect_line "$test_name" stdout 'xstate xfeatures 0xe7 size 2688'
        expect_line "$test_name" stdout 'xstate restored ymm'
        expect_line "$test_name" stdout 'xstate altstack 2048 sigsegv'
    fi
    test_name=$engine-xstate-host
    expect "$test_name" 0 env ELFRUN_ENGINE=$engine ELFRUN_CPU=host "$worker" "$out/smoke" xstate
    # The host kernel's answer, from this run's own native run: a test reads only what its part wrote.
    if ! selected "$test_name"; then
        :
    elif "$out/smoke" xstate >"$out/$test_name.expected" 2>&1 && cmp -s "$out/$test_name.expected" "$out/$test_name.out"; then
        passed=$((passed + 1))
    else
        printf '%s: FAILED (not what the host kernel gives)\n' "$test_name"
        diff "$out/$test_name.expected" "$out/$test_name.out" | sed 's/^/    /'
        failed="$failed $test_name-output"
    fi
done

# AOT translations differ between baselines, and so do their cache entries.
rm -rf "$out/cache-isa"
for run in first second; do
    for cpu in host x86-64-v2; do
        test_name=aot-cache-$cpu-$run
        expect "$test_name" 0 env ELFRUN_ENGINE=aot-wait ELFRUN_CACHE_DIR="$out/cache-isa" ELFRUN_SHADOW_TRACE=1 ELFRUN_CPU=$cpu \
            "$worker" "$out/smoke" exit 0
        if [ $run = first ]; then how='translated ahead of time'; else how='loaded from the cache'; fi
        expect_line "$test_name" stderr "elfrun-x86-shadow: image .*: [0-9]* blocks $how"
    done
done
# The program and the vDSO, for each baseline.
if ! selected aot-cache-entries; then
    :
elif [ "$(ls "$out/cache-isa/x86-64-image" | wc -l)" -eq 4 ]; then
    passed=$((passed + 1))
else
    printf 'aot-cache-entries: FAILED (expected two entries per baseline)\n'
    failed="$failed aot-cache-entries"
fi
# Without ELFRUN_ENGINE the AOT engine runs the program.
expect default-engine 0 env ELFRUN_SHADOW_TRACE=1 ELFRUN_INSN_POLICY=$emulate "$worker" "$out/smoke" insn
expect_line default-engine stderr 'elfrun-x86-shadow: image .*'
expect_line default-engine stdout 'cpuid-1-ecx 0'
expect unknown-engine 125 env ELFRUN_ENGINE=native "$worker" "$out/smoke"
expect bad-policy 125 env ELFRUN_INSN_POLICY=rdtsc=sometimes "$worker" "$out/smoke" insn
expect bad-cpu 125 env ELFRUN_CPU=armv8 "$worker" "$out/smoke" insn

# Guest sockets through the instance's egress handler (runtime/core/net/egress.h), with a SOCKS5
# server (tests/net/run.sh).
if command -v python3 >/dev/null 2>&1; then
    expect net 0 env ZIG="$zig" sh "$here/../net/run.sh" linux "$worker" "$out/net"
else
    printf 'net: skipped (no python3 for the SOCKS5 server)\n'
fi

# Snapshots (runtime/refactor/11-snapshot.md): a guest is snapshotted through its control FIFO,
# killed, and restored in a new worker, where it goes on. Each runs on a named CPU baseline, which
# a snapshot needs.
# Waits up to 10 seconds for a line matching PATTERN in FILE.
wait_line() { # file pattern
    tries=0
    until grep -q -- "$2" "$1" 2>/dev/null; do
        tries=$((tries + 1))
        [ "$tries" -le 200 ] || return 1
        sleep 0.05
    done
}
# Runs a guest until it prints READY, asks for a snapshot in $out/NAME.snap, and kills it once the
# snapshot is whole, or once it said why it took none (NAME-run.err).
snapshot_run() { # name ready command...
    selected "$1" || return 0
    name=$1 ready=$2
    shift 2
    rm -f "$out/$name.snap" "$out/$name.ctl" "$out/$name-run.out" "$out/$name-run.err"
    env ELFRUN_CONTROL="$out/$name.ctl" "$@" >"$out/$name-run.out" 2>"$out/$name-run.err" </dev/null &
    guest=$!
    wait_line "$out/$name-run.out" "$ready" &&
        timeout 10 sh -c 'echo "snapshot $1" >"$2"' sh "$out/$name.snap" "$out/$name.ctl"
    tries=0
    until [ -f "$out/$name.snap" ] || grep -q 'no snapshot' "$out/$name-run.err" || [ "$tries" -gt 200 ]; do
        tries=$((tries + 1))
        sleep 0.05
    done
    kill -9 "$guest" 2>/dev/null || :
    wait "$guest" 2>/dev/null || :
}
for engine in shadow aot; do
    for program in snapshot snapshot_dynamic; do
        # A counting loop goes on from where it was, and its monotonic clock never goes back.
        test_name=$engine-$program-counter
        snapshot_run "$test_name" 'count 10' env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v2 "$worker" "$out/$program" counter 60
        expect "$test_name" 0 env ELFRUN_ENGINE=$engine "$worker" --restore "$out/$test_name.snap"
        expect_line "$test_name" stdout 'count 59'
        expect_line "$test_name" stdout done
        if grep -qx 'count 0' "$out/$test_name.out"; then
            printf '%s: FAILED (the restored process started over)\n' "$test_name"
            failed="$failed $test_name-continued"
        fi
    done
    # A pipe with bytes in it, an eventfd, a timerfd, an epoll instance and a thread blocked in read().
    test_name=$engine-snapshot-state
    rm -f "$out/$test_name.go"
    snapshot_run "$test_name" ready env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v2 "$worker" "$out/snapshot" state "$out/$test_name.go"
    touch "$out/$test_name.go"
    expect "$test_name" 0 env ELFRUN_ENGINE=$engine "$worker" --restore "$out/$test_name.snap"
    for line in 'thread read 9: unblocked' 'pipe held 10: held bytes' 'epoll 1 0x5eed' 'eventfd 7' 'timerfd fired' 'hostname continued' 'socket reset, port free' \
            'signalfd 12' 'directory kept' 'shared kept' 'shared after fork' 'robust list kept' PASSED; do
        expect_line "$test_name" stdout "$line"
    done
    # A signal frame on the stack at the snapshot: the restored process returns through it with the
    # layout of the CPU it was saved with, not the restoring worker's (the host's).
    [ "$host_v3" = 1 ] || continue
    test_name=$engine-snapshot-signal
    rm -f "$out/$test_name.go"
    snapshot_run "$test_name" 'in handler' env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v3 "$worker" "$out/snapshot" signal "$out/$test_name.go"
    touch "$out/$test_name.go"
    expect "$test_name" 0 env ELFRUN_ENGINE=$engine "$worker" --restore "$out/$test_name.snap"
    expect_line "$test_name" stdout PASSED
done
# What a snapshot cannot hold is refused, and the guest goes on: another process, a shared file
# mapping, and the host's own CPU unless the snapshot may restore only on this CPU.
test_name=snapshot-other-process
snapshot_run "$test_name" started env ELFRUN_CPU=x86-64-v2 "$worker" /bin/sh -c 'sleep 2 & echo started; wait'
expect_line "$test_name-run" stderr 'elfrun-linux: no snapshot: the instance has another process (pid [0-9]*): .*'
test_name=snapshot-host-cpu
snapshot_run "$test_name" 'count 5' env ELFRUN_CPU=host "$worker" "$out/snapshot" counter 60
expect_line "$test_name-run" stderr 'elfrun-linux: no snapshot: the guest sees the host.s own CPU: .*'
test_name=snapshot-shared-file
snapshot_run "$test_name" 'count 5' env ELFRUN_CPU=x86-64-v2 "$worker" "$out/snapshot" mapped "$out/$test_name.map"
expect_line "$test_name-run" stderr 'elfrun-linux: no snapshot: a shared file mapping at 0x[0-9a-f]*: only shared mappings of tmpfs files are saved'
# /dev/shm's files are in the snapshot, and its shared mappings and open files are its files again,
# an unlinked one's included.
for engine in shadow aot; do
    test_name=$engine-snapshot-shm
    rm -f "$out/$test_name.go"
    snapshot_run "$test_name" ready env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v2 "$worker" "$out/snapshot" shm "$out/$test_name.go"
    touch "$out/$test_name.go"
    expect "$test_name" 0 env ELFRUN_ENGINE=$engine "$worker" --restore "$out/$test_name.snap"
    expect_line "$test_name" stdout PASSED
done
test_name=snapshot-same-cpu
snapshot_run "$test_name" 'count 5' env ELFRUN_CPU=host ELFRUN_SNAPSHOT_SAME_CPU=1 "$worker" "$out/snapshot" counter 60
expect "$test_name" 0 "$worker" --restore "$out/$test_name.snap"
expect_line "$test_name" stdout done
expect snapshot-missing 125 "$worker" --restore "$out/does-not-exist.snap"
# The instance's fake-ip names are in a snapshot: a name keeps its address across the restore, which
# needs the DNS rules the guest ran with. The proxy is never reached: no connection is made.
test_name=snapshot-fake-ip
fake_ip() { env ELFRUN_EGRESS=socks5://127.0.0.1:9 ELFRUN_DNS='.test fake-ip:198.18.0.0/16' "$@"; }
snapshot_run "$test_name" 'count 10' env ELFRUN_EGRESS=socks5://127.0.0.1:9 \
    ELFRUN_DNS='.test fake-ip:198.18.0.0/16' ELFRUN_CPU=x86-64-v2 "$worker" "$out/snapshot" names 60
expect "$test_name-no-rules" 125 "$worker" --restore "$out/$test_name.snap"
expect_line "$test_name-no-rules" stderr '.*restore it with the DNS setting it ran with.*'
expect "$test_name" 0 fake_ip "$worker" --restore "$out/$test_name.snap"
expect_line "$test_name" stdout "again $(sed -n 's/^before //p' "$out/$test_name-run.out")"
expect_line "$test_name" stdout 'after 198\.18\..*'
# An overlay root of host directories is saved as its layers; the restoring worker is given them
# again, and refuses without an overlay there.
test_name=snapshot-overlay
layers=$out/$test_name
rm -rf "$layers"
mkdir -p "$layers/lower/bin" "$layers/upper"
cp "$out/snapshot" "$layers/lower/bin/snapshot"
overlay_root() { env ELFRUN_ROOT="$layers/lower" ELFRUN_ROOT_UPPER="$layers/upper" "$@"; }
snapshot_run "$test_name" 'count 10' env ELFRUN_ROOT="$layers/lower" ELFRUN_ROOT_UPPER="$layers/upper" \
    ELFRUN_CPU=x86-64-v2 "$worker" /bin/snapshot counter 60
expect "$test_name" 0 overlay_root "$worker" --restore "$out/$test_name.snap"
expect_line "$test_name" stdout done
expect "$test_name-no-overlay" 125 env ELFRUN_ROOT="$layers/lower" "$worker" --restore "$out/$test_name.snap"
expect_line "$test_name-no-overlay" stderr '.*/ is not a file system of kind overlay here.*'

# FUSE inside the guest (refactor/12-fuse.md): a raw-protocol daemon and its clients, all guest
# processes; the host's FUSE is never used.
for engine in shadow aot; do
    expect "$engine-fuse" 0 env ELFRUN_ENGINE=$engine "$worker" "$out/fuse" all
    expect_line "$engine-fuse" stdout PASSED
    expect_line "$engine-fuse" stdout 'client files checked'
    expect_line "$engine-fuse" stdout 'client daemon death checked'
    expect_line "$engine-fuse" stdout 'client umount checked'
    expect_line "$engine-fuse" stdout 'daemon passthrough checked'
    expect_line "$engine-fuse" stdout 'client passthrough checked'
    expect_line "$engine-fuse" stdout 'daemon destroy'
    expect_line "$engine-fuse" stdout 'daemon read ends: ENODEV'
    expect_line "$engine-fuse" stdout 'daemon getxattr requests 1'
done
# AF_UNIX sockets (refactor/14-unix-sockets.md): the instance's own, in its shared memory. The
# program's expectations are Linux's: checked on the host kernel first. The ping-pong prints the
# latency and throughput of a socketpair stream between two processes.
expect unix-host 0 "$out/unix" all
for engine in shadow aot; do
    expect "$engine-unix" 0 env ELFRUN_ENGINE=$engine "$worker" "$out/unix" all
    for line in stream seqpacket dgram names fork rights cycle credentials blocking; do
        expect_line "$engine-unix" stdout "check $line"
    done
    expect_line "$engine-unix" stdout PASSED
    expect "$engine-unix-pingpong" 0 env ELFRUN_ENGINE=$engine "$worker" "$out/unix" pingpong 5000
    expect_line "$engine-unix-pingpong" stdout 'latency [0-9]* ns'
done
# Python's socket module over them, from an Alpine root file system with python3 installed
# (ELFRUN_TEST_PYROOTFS; skipped without one).
# The script goes on the command line, so that the parts write nothing into the root file system.
if [ -n "${ELFRUN_TEST_PYROOTFS:-}" ]; then
    for engine in shadow aot; do
        expect "$engine-unix-python" 0 env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$ELFRUN_TEST_PYROOTFS "$worker" \
            /usr/bin/python3 -c "$(cat "$here/unix_demo.py")"
        for line in 'demo peer child' 'demo fds fd through a pipe' 'demo echo ECHO ME' 'demo done'; do
            expect_line "$engine-unix-python" stdout "$line"
        done
    done
fi
# A snapshot refuses an AF_UNIX socket rather than lose what is queued in it.
test_name=snapshot-unix
snapshot_run "$test_name" holding env ELFRUN_CPU=x86-64-v2 "$worker" "$out/unix" hold
expect_line "$test_name-run" stderr 'elfrun-linux: no snapshot: descriptor [0-9]* (socket:\[[0-9]*\]) is an AF_UNIX socket: .*'

# A snapshot refuses while a FUSE mount exists (here one whose daemon is gone, in the instance's
# only process), and the guest goes on.
test_name=snapshot-fuse
point=$(mktemp -d /tmp/vmia-fuse.XXXXXX)
snapshot_run "$test_name" 'orphan mounted' env ELFRUN_CPU=x86-64-v2 "$worker" "$out/fuse" orphan "$point"
expect_line "$test_name-run" stderr "elfrun-linux: no snapshot: a fuse file system is mounted at $point: .*"
rmdir "$point"

expect worker-usage 2 "$worker"
expect worker-missing-program 125 "$worker" "$out/does-not-exist"

if [ -n "$failed" ]; then
    printf 'linux engine tests failed:%s\n' "$failed"
    exit 1
fi
printf 'linux engine tests: %d passed\n' "$passed"
