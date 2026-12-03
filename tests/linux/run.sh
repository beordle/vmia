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

sh "$runtime/linux/build.sh" "$out"
worker=$out/elfrun-linux

# Two link forms of the same program: a fixed-address executable and a static PIE.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/smoke.c" -o "$out/smoke"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/smoke.c" -o "$out/smoke_pie"
# And one the host's dynamic linker loads, with the host's C library.
"${CC:-cc}" -O1 -pthread "$here/smoke.c" -o "$out/smoke_dynamic"

# Translated images go to a cache of this run's own, which starts empty.
rm -rf "$out/cache"
ELFRUN_CACHE_DIR=$out/cache
export ELFRUN_CACHE_DIR

failed=
passed=0
expect() { # name expected-status command...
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

# Every engine runs the same programs (runtime/linux/engine.h).
for engine in shadow aot; do
    run() { env ELFRUN_ENGINE=$engine "$@"; }
    for program in smoke smoke_pie smoke_dynamic; do
        test_name=$engine-$program
        expect "$test_name" 0 run SMOKE_ENV=yes "$worker" "$out/$program"
        if ! grep -qx PASSED "$out/$test_name.out" || ! grep -qx 'smoke stderr' "$out/$test_name.err"; then
            printf '%s: FAILED (output)\n' "$test_name"
            failed="$failed $test_name-output"
        fi
        expect "$test_name-exit" 42 run "$worker" "$out/$program" exit 42
        # A fault with no guest handler ends the process with SIGSEGV, as on Linux.
        expect "$test_name-fault" 139 sh -c 'ELFRUN_ENGINE=$1 "$2" "$3" fault; exit $?' sh "$engine" "$worker" "$out/$program"
    done
done

# The AOT engine translates the program before it starts, and the next run loads that translation
# from the cache (the guest layout is the same on every run).
for program in smoke smoke_pie; do
    rm -rf "$ELFRUN_CACHE_DIR"
    for round in translate load; do
        test_name=aot-cache-$program-$round
        expect "$test_name" 0 env ELFRUN_ENGINE=aot ELFRUN_SHADOW_TRACE=1 SMOKE_ENV=yes "$worker" "$out/$program"
        if [ "$round" = translate ]; then state='translated ahead of time'; else state='loaded from the cache'; fi
        expect_line "$test_name" stderr "elfrun-x86-shadow: image 0x[0-9a-f]*-0x[0-9a-f]*: [0-9]* blocks $state"
        expect_line "$test_name" stdout PASSED
    done
done

# A dynamically linked program is two images, the program and its interpreter, and both are cached.
rm -rf "$ELFRUN_CACHE_DIR"
for round in translate load; do
    test_name=aot-cache-smoke_dynamic-$round
    expect "$test_name" 0 env ELFRUN_ENGINE=aot ELFRUN_SHADOW_TRACE=1 SMOKE_ENV=yes "$worker" "$out/smoke_dynamic"
    if [ "$round" = translate ]; then state='translated ahead of time'; else state='loaded from the cache'; fi
    # The smoke test's own child processes run it again, so each image may be reported more than once.
    if [ "$(grep "^elfrun-x86-shadow: image .* blocks $state\$" "$out/$test_name.err" | sort -u | wc -l)" -eq 2 ]; then
        passed=$((passed + 1))
    else
        printf '%s: FAILED (not two images %s)\n' "$test_name" "$state"
        failed="$failed $test_name-images"
    fi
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
    expect "$engine-overlay-layers" 0 sh -c 'cd "$1" && test "$(cat lower/etc/hosts)" = lower && test -f lower/etc/dir/x &&
        test "$(cat upper/bin/ls)" = new && test -f upper/etc/dir/.wh..wh..opq && test -f upper/etc/hosts && ! test -e upper/usr2' \
        sh "$layers"
done

if [ -n "${ELFRUN_TEST_ROOTFS:-}" ]; then
    for engine in shadow aot; do
        rootfs() { env ELFRUN_ENGINE=$engine ELFRUN_ROOT=$ELFRUN_TEST_ROOTFS "$worker" "$@"; }
        expect "$engine-rootfs-sh" 0 rootfs /bin/sh -c 'cd /etc/../.. && pwd && echo $((6 * 7))'
        expect_line "$engine-rootfs-sh" stdout /
        expect_line "$engine-rootfs-sh" stdout 42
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
        # The rootfs under an overlay: the shell and apk change it, a later run sees the changes,
        # and the rootfs itself stays as it was. apk wants root (ELFRUN_FAKEROOT).
        upper=$out/rootfs-upper-$engine
        rm -rf "$upper"
        mkdir -p "$upper"
        overlay() {
            env ELFRUN_ENGINE=$engine ELFRUN_FAKEROOT=1 ELFRUN_ROOT=$ELFRUN_TEST_ROOTFS ELFRUN_ROOT_UPPER=$upper \
                "$worker" "$@"
        }
        expect "$engine-overlay-sh" 0 overlay /bin/sh -c \
            'echo x > /etc/hosts; rm /bin/ls; ls /bin; echo "ls $?"; busybox ls /bin; cat /etc/hosts'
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
        expect "$engine-overlay-again" 0 overlay /bin/sh -c 'cat /etc/hosts; test -e /etc/apk || echo moved'
        expect_line "$engine-overlay-again" stdout x
        expect_line "$engine-overlay-again" stdout moved
        expect "$engine-overlay-lower" 0 sh -c 'test -f "$1/etc/apk/world" && test -L "$1/bin/ls" && ! grep -qx x "$1/etc/hosts"' \
            sh "$ELFRUN_TEST_ROOTFS"
    done
fi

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
    expect "$test_name" 0 env ELFRUN_ENGINE=$engine ELFRUN_CPU=x86-64-v2 ELFRUN_INSN_POLICY=rdrand=emulate \
        "$worker" "$out/smoke" insn
    expect_line "$test_name" stdout 'cpuid-1-ecx 0x982201'
done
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

expect worker-usage 2 "$worker"
expect worker-missing-program 125 "$worker" "$out/does-not-exist"

if [ -n "$failed" ]; then
    printf 'linux engine tests failed:%s\n' "$failed"
    exit 1
fi
printf 'linux engine tests: %d passed\n' "$passed"
