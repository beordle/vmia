#!/bin/sh
# Builds the translator for ARCH (runtime/arch/ARCH/, its C files), with the CPU model the
# translator shows the guest (runtime/abi/cpu_model.c), into each tests/arch/ARCH/test_*.c and
# runs it; each tests/arch/ARCH/engine_*.c gets the whole shadow engine as well (target
# arch-ARCH-engine-tests) and runs as a guest_*.c does.
#
#   sh tests/arch/run.sh ARCH [OUT_DIR]
#
# Needs an x86-64 Linux host for x86_64: those tests run translated code, with the GS base set as
# the Linux worker sets it. The aarch64 test_*.c only inspect what the translator emits, on any host;
# its guest_*.c run translated code on an aarch64 CPU: built by zig for aarch64 Linux and run under
# qemu-aarch64 as each CPU of QEMU_CPUS (default: cortex-a57, without LSE, so the translator
# emulates it; neoverse-n1, with it; max), or natively on an aarch64 Linux host. Skipped, and
# said so, where neither zig nor qemu-aarch64 (on another host) is found, or that qemu is older than
# 8.0 (its page tracking cannot hold the engine's reservations). An aarch64 guest_*.c or
# engine_*.c whose source names ENGINE_THREADED (or engine_tier.h) is built and run a second time
# with it 1, as NAME.threaded: its guests in the threaded tier (arch/aarch64/threaded.h) instead of
# translated.
# aarch32's test_a32_diff.c compares the AArch32 front end with qemu-arm (see the test).
# Tests include tests/core/check.h. CC selects the compiler (default: cc); CFLAGS adds flags; ZIG
# the zig executable (default: zig on PATH).
set -eu

arch=$1
shift
here=$(CDPATH= cd -- "$(dirname -- "$0")/$arch" && pwd)
runtime=$(CDPATH= cd -- "$here/../../../runtime" && pwd)
cc=${CC:-cc}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

. "$runtime/tools/sources.sh"

# shellcheck disable=SC2086 # CFLAGS is a list of words
set -- -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -UNDEBUG ${CFLAGS:-} \
    -I "$runtime" -I "$here/../../core" $(runtime_target_cflags "$runtime" "arch-$arch-tests")
translator=$(runtime_target_sources "$runtime" "arch-$arch-tests" | grep -v '\.S$')

# The translator and the tests compile once each, many at once, through the shared cache of
# objects (tools/objects.sh); each test links with the translator's objects.
. "$runtime/tools/objects.sh"
objects_init "$runtime"
tests=$(ls "$here"/test_*.c)
# shellcheck disable=SC2086 # one path per word; paths contain no spaces
objects_compile "$out/obj" "$cc" "$@" -- $translator $tests >/dev/null || :
translator_objects=$(for source in $translator; do objects_name "$out/obj" "$source"; done)
translator_built=1
for object in $translator_objects; do [ -f "$object" ] || translator_built=0; done

# A test that fails runs again alone, and one that then passes is a flake: it fails the run unless
# tests/flaky/known.txt registers it (tests/flaky/flaky.sh, refactor/50-flaky.md). A guest's case
# is NAME(CPU).
. "$here/../../flaky/flaky.sh"
flaky_init "$(CDPATH= cd -- "$here/../../.." && pwd)" "arch-$arch" "$out" \
    "sh tests/arch/run.sh $arch OUT && OUT/{case}"
arch_attempt() { "$out/$1" >"$out/$1.log" 2>&1; }

# aarch32: test_a32_diff.c's oracle, an ARM Linux program built by zig and run under qemu-arm.
# Without zig or qemu-arm the test says it skipped.
if [ "$arch" = aarch32 ]; then
    zig=${ZIG:-zig}
    A32_QEMU=$(command -v qemu-arm-static || command -v qemu-arm || :)
    A32_ORACLE=
    if command -v "$zig" >/dev/null 2>&1 &&
            "$zig" cc -target arm-linux-musleabihf -marm -O1 -Wall -Wextra -Werror \
                "$here/a32_oracle.c" -o "$out/a32_oracle" 2>"$out/a32_oracle.build.log"; then
        A32_ORACLE=$out/a32_oracle
    else
        sed 's/^/    /' "$out/a32_oracle.build.log" 2>/dev/null || :
        printf 'a32_oracle: not built (zig: %s)\n' "$zig"
    fi
    A32_WORK=$out
    export A32_QEMU A32_ORACLE A32_WORK
fi

passed=0
failed=
for test in $tests; do
    name=$(basename "$test" .c)
    object=$(objects_name "$out/obj" "$test")
    rm -f "$out/$name.build.log"
    # shellcheck disable=SC2086 # one path per word; paths contain no spaces
    if [ "$translator_built" = 0 ] || [ ! -f "$object" ] ||
            ! "$cc" "$object" $translator_objects -lm -o "$out/$name" 2>"$out/$name.build.log"; then
        # shellcheck disable=SC2086
        objects_failed "$out/obj" $translator "$test" | sed 's/^/  /'
        sed 's/^/    /' "$out/$name.build.log" 2>/dev/null || :
        printf '%s: build FAILED\n' "$name"
        failed="$failed $name"
        continue
    fi
    if "$out/$name" >"$out/$name.log" 2>&1; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$name"
        sed 's/^/    /' "$out/$name.log"
    else
        sed 's/^/    /' "$out/$name.log"
        printf '%s: attempt 1 failed; it runs again alone\n' "$name"
        if flaky_retry "$name" "$out/$name.log" arch_attempt "$name"; then
            passed=$((passed + 1))
        else
            failed="$failed $name"
        fi
    fi
done

# guest_*.c and engine_*.c: on an aarch64 CPU (see above).
guests=$(ls "$here"/guest_*.c "$here"/engine_*.c 2>/dev/null || true)
zig=${ZIG:-zig}
if [ -n "$guests" ]; then
    if [ "$(uname -m)" = "$arch" ]; then
        runner=
        cpus=host
    elif command -v "qemu-$arch" >/dev/null 2>&1; then
        runner=qemu-$arch
        cpus=${QEMU_CPUS:-cortex-a57 neoverse-n1 max}
    else
        runner=none
    fi
    if [ "$runner" = none ] || ! command -v "$zig" >/dev/null 2>&1; then
        printf '%s guest tests skipped: needs zig and qemu-%s (or an %s host)\n' "$arch" "$arch" "$arch"
        guests=
    elif [ -n "$runner" ]; then
        # QEMU before 8.0 keeps a descriptor for every page a guest reserves, so the engine's windows
        # (a chunked window reserves 2^40 bytes) grow it past 9 GiB in seconds: engine_window and
        # engine_threaded_diff did under 6.2 (Ubuntu 22.04) and 7.2 (Debian 12), and the machine ran out
        # of memory; 6.2 also fails engine_threads on neoverse-n1. 8.0 tracks pages by interval.
        qemu_major=$("$runner" --version | sed -n '1s/.*version \([0-9][0-9]*\)\..*/\1/p')
        if [ "${qemu_major:-0}" -lt 8 ]; then
            printf '%s guest tests skipped: they need QEMU 8.0 or later, and this is %s\n' \
                "$arch" "$("$runner" --version | head -n 1)"
            guests=
        fi
    fi
fi
translator=$(runtime_target_sources "$runtime" "arch-$arch-tests")
guest_attempt() { # name cpu
    # shellcheck disable=SC2086 # runner and its option are words, or none
    ${runner:+$runner -cpu $2 $qemu_flags} "$out/$1" >"$out/$1.$2.log" 2>&1
}
for test in $guests; do
    base_name=$(basename "$test" .c)
    sources=$translator
    flags=
    case $base_name in
    engine_*)
        sources=$(runtime_target_sources "$runtime" "arch-$arch-engine-tests")
        flags=$(runtime_target_cflags "$runtime" "arch-$arch-engine-tests")
        # Keep the memory paths the engine calls when linking core's lazy-memory support.
        flags="$flags -ffunction-sections -fdata-sections -Wl,--gc-sections"
        ;;
    esac
    qemu_flags=
    if [ "$base_name" = engine_jit_thread_diff ] && [ -n "$runner" ]; then
        # QEMU linux-user 9.0 can take a stale chained block in the native
        # reference after another thread patches the next instruction.
        # Leave Shadow's own block links and return cache enabled.
        qemu_flags="-d nochain"
    fi
    # A test that knows ENGINE_THREADED (or includes a header that does) runs again in the threaded tier
    # (refactor/32-no-jit.md, M1): built with it 1, as NAME.threaded.
    variants=plain
    grep -q -e ENGINE_THREADED -e engine_tier.h -e guest_runner.h -e guest_differential.h "$test" &&
        variants="plain threaded"
    for variant in $variants; do
        name=$base_name
        variant_flags=
        variant_sources=$sources
        if [ "$variant" = threaded ]; then
            name=$base_name.threaded
            variant_flags=-DENGINE_THREADED=1
            # A guest test's runner then has the tier as well.
            case $base_name in
            guest_*) variant_sources=$(runtime_target_sources "$runtime" "arch-$arch-guest-tests") ;;
            esac
        fi
        # shellcheck disable=SC2086 # one path per word; paths contain no spaces
        if ! "$zig" cc -target "$arch-linux-musl" "$@" $flags $variant_flags "$test" $variant_sources \
            -o "$out/$name" 2>"$out/$name.build.log"; then
            sed 's/^/    /' "$out/$name.build.log"
            printf '%s: build FAILED\n' "$name"
            failed="$failed $name"
            continue
        fi
        for cpu in $cpus; do
            if guest_attempt "$name" "$cpu"; then
                passed=$((passed + 1))
                printf '%s (%s): ok\n' "$name" "$cpu"
                sed 's/^/    /' "$out/$name.$cpu.log"
            else
                sed 's/^/    /' "$out/$name.$cpu.log"
                printf '%s(%s): attempt 1 failed; it runs again alone\n' "$name" "$cpu"
                flaky_reproduce="${zig:+ZIG=$zig }sh tests/arch/run.sh $arch OUT && ${runner:+$runner -cpu $cpu $qemu_flags }OUT/$name"
                if flaky_retry "$name($cpu)" "$out/$name.$cpu.log" guest_attempt "$name" "$cpu"; then
                    passed=$((passed + 1))
                else
                    failed="$failed $name($cpu)"
                fi
            fi
        done
    done
done

# The aarch64 counting build (arch/aarch64/shadow_emit.h, AARCH64_SHADOW_COUNTERS): guest_call_return
# again with it, on the first CPU, so that its code keeps working; it prints the counts.
if [ "$arch" = aarch64 ] && [ -n "$guests" ]; then
    name=guest_call_return.counting
    cpu=${cpus%% *}
    # shellcheck disable=SC2086 # one path per word; paths contain no spaces
    if ! "$zig" cc -target "$arch-linux-musl" "$@" -DAARCH64_SHADOW_COUNTERS=1 "$here/guest_call_return.c" \
        $translator -o "$out/$name" 2>"$out/$name.build.log"; then
        sed 's/^/    /' "$out/$name.build.log"
        printf '%s: build FAILED\n' "$name"
        failed="$failed $name"
    # shellcheck disable=SC2086 # runner and its option are words, or none
    elif ${runner:+$runner -cpu $cpu} "$out/$name" >"$out/$name.$cpu.log" 2>&1; then
        passed=$((passed + 1))
        printf '%s (%s): ok\n' "$name" "$cpu"
        sed 's/^/    /' "$out/$name.$cpu.log"
    else
        sed 's/^/    /' "$out/$name.$cpu.log"
        printf '%s (%s): FAILED\n' "$name" "$cpu"
        failed="$failed $name($cpu)"
    fi
fi

# The build tool of images made ahead of time (runtime/tools/aot_build.sh), on this host: a profile
# of a file's units builds an image of them, and of a changed file nothing (test_aot_image.c and
# engine_aot.c check the images themselves).
if [ "$arch" = aarch64 ]; then
    name=aot_build_tool
    tool=$out/aot/vmia-aot-build
    rm -rf "$out/aot"
    mkdir -p "$out/aot/root/lib"
    if CC=$cc sh "$runtime/tools/aot_build.sh" "$out/aot" >"$out/$name.build.log" 2>&1; then
        # 8 KiB of the build of this tool itself, as a library's code.
        head -c 8192 "$tool" >"$out/aot/root/lib/libx.so"
        digest=$(sha256sum "$out/aot/root/lib/libx.so" | cut -d ' ' -f 1)
        printf 'vmia-aot-profile 1\nregion %s 8192 400000 400000 402000\nunit 0\nunit 400\nunit 1c00\n' \
            "$digest" >"$out/aot/profile"
        if "$tool" -o "$out/aot/image" -p "$out/aot/profile" --root "$out/aot/root" >"$out/$name.log" 2>&1 &&
                grep -q '1 of 1 regions found in 1 files; 3 units, 3 translated' "$out/$name.log" &&
                printf 'x' >>"$out/aot/root/lib/libx.so" &&
                ! "$tool" -o "$out/aot/image" -p "$out/aot/profile" --root "$out/aot/root" >>"$out/$name.log" 2>&1; then
            passed=$((passed + 1))
            printf '%s: ok\n' "$name"
            sed 's/^/    /' "$out/$name.log"
        else
            sed 's/^/    /' "$out/$name.log"
            printf '%s: FAILED\n' "$name"
            failed="$failed $name"
        fi
    else
        sed 's/^/    /' "$out/$name.build.log"
        printf '%s: build FAILED\n' "$name"
        failed="$failed $name"
    fi
fi

flaky_done

if [ -n "$failed" ]; then
    printf '%s translator tests failed:%s\n' "$arch" "$failed"
    exit 1
fi
printf '%s translator tests: %d passed\n' "$arch" "$passed"
