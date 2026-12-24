#!/bin/sh
# A run on a Mac of the macOS archive cross-built on Linux (runtime/tools/build_macos_cross.sh,
# runtime/refactor/51-release.md section 2.3): its one universal vmia, on Apple Silicon (the arm64
# slice, and the x86_64 slice under Rosetta) or on an Intel Mac (the x86_64 slice, natively). The
# release workflow and suites.yml run it on GitHub's hosted runners, macos-15 and macos-26 (arm64)
# and macos-15-intel and macos-26-intel. Its diagnostics (no PASS or FAIL) say what Rosetta's CPU
# runs, one instruction each, what the engine's vector saves cost, and where the x86_64 slice's own
# memory is below 4 GiB; a restore of a snapshot from elsewhere says when it printed what, and
# where vmia's processes are when it runs long. A few minutes; needs the archive, curl and the network (Alpine's minirootfs,
# checked against its SHA-256), no checkout, no Xcode, no zig.
#
#   sh tests/release/macos_cross.sh vmia-macos-arm64.tar.gz [vmia-macos-check.tar.gz]
#
# vmia-macos-check.tar.gz holds x86-64 snapshots taken elsewhere: by the browser page's code path
# (vmia.wasm) and by the Linux vmia, with the root they ran on. tests/release/macos_fixtures.sh makes
# it on Linux, and the release workflow keeps it as the artifact macos-check. Without it, the steps
# that restore them are skipped.
#
# Steps, each PASS, FAIL or SKIP, then a summary to send back:
#   - The archive: vmia is universal (x86_64 and arm64) and there is no other vmia; Apple's
#     codesign checks the signatures of both slices and of the worker and the entitlements
#     rcodesign wrote; --version of the whole and of each slice this Mac runs (arch -arm64,
#     arch -x86_64).
#   - AArch64 (Apple Silicon): busybox in Alpine for AArch64; --gpu and a --gui window refused as
#     "not in this build"; a counting shell snapshotted with --exit and restored, counting on.
#     On an Intel Mac the busybox alone: the x86_64 slice translates it, and takes no snapshot of it.
#   - x86-64, which the arm64 slice hands to its own x86_64 slice under Rosetta, and which an Intel
#     Mac runs natively (runtime/refactor/06-hosts.md section 6.4.7): busybox in Alpine for
#     x86-64, from a directory, from a rootfs pack and with --platform linux/amd64; `vmia exec` into
#     a named x86-64 instance; a counting shell snapshotted and restored on this Mac; and the two
#     snapshots from elsewhere restored, counting on. Without Rosetta, the run must say how to
#     install it.
#   - Which slice ran: the process of a named instance is translated (the kernel's P_TRANSLATED,
#     as ps -o flags shows it) for an x86-64 guest on Apple Silicon, and not for an AArch64 one or on
#     an Intel Mac.
set -u

archive=${1:?usage: sh tests/release/macos_cross.sh vmia-macos-arm64.tar.gz [vmia-macos-check.tar.gz]}
check=${2:-}
# host: arm64 (Apple Silicon) or intel. A shell under Rosetta says x86_64 too: run this natively.
case "$(uname -s)-$(uname -m)" in
    Darwin-arm64) host=arm64 ;;
    Darwin-x86_64)
        if [ "$(sysctl -n sysctl.proc_translated 2>/dev/null || echo 0)" = 1 ]; then
            echo 'run this natively, not under Rosetta' >&2
            exit 2
        fi
        host=intel
        ;;
    *) echo 'run this on macOS' >&2; exit 2 ;;
esac
absolute() { printf '%s/%s\n' "$(CDPATH= cd -- "$(dirname -- "$1")" && pwd)" "$(basename -- "$1")"; }
archive=$(absolute "$archive")
[ -z "$check" ] || check=$(absolute "$check")
work=$(mktemp -d -t vmia-macos-cross)
guest=
cleanup() {
    [ -z "$guest" ] || kill "$guest" 2>/dev/null || true
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
export VMIA_HOME="$work/home"

results=$work/results
: >"$results"
current=
# begin NAME: a step starts. pass, fail WHY, skip WHY: how it ended (the first word counts).
begin() { current=$1; printf '\n== %s\n' "$1"; }
record() { printf '%s %s%s\n' "$1" "$current" "${2:+: $2}" | tee -a "$results"; current=; }
pass() { [ -z "$current" ] || record PASS; }
fail() { [ -z "$current" ] || record FAIL "$*"; }
skip() { [ -z "$current" ] || record SKIP "$*"; }
# Runs a command for at most SECONDS (macOS has no timeout(1)).
limit() { seconds=$1; shift; perl -e 'alarm shift; exec @ARGV or exit 127' "$seconds" "$@"; }
# counts_on BEFORE AFTER: AFTER goes on from where BEFORE stopped, to 60. Says so, or why not.
counts_on() {
    last=$(sed -n 's/^tick //p' "$1" | tail -n 1)
    first=$(sed -n 's/^tick //p' "$2" | head -n 1)
    end=$(sed -n 's/^tick //p' "$2" | tail -n 1)
    printf 'before the snapshot: up to %s; after the restore: %s to %s\n' "${last:-nothing}" "${first:-nothing}" "${end:-nothing}"
    [ -n "$last" ] && [ "$last" -lt 60 ] && [ "$first" = $((last + 1)) ] && [ "$end" = 60 ]
}
# The counting shell: 60 ticks, 0.1 s apart.
script='i=0; while [ $i -lt 60 ]; do i=$((i+1)); echo tick $i; sleep 0.1; done'
# snapshot_here NAME ROOT: the counting shell, run with --name NAME on ROOT, snapshotted with --exit
# after a while, then restored on ROOT; it must count on.
snapshot_here() {
    name=$1 guest_root=$2
    "$vmia" run --name "$name" --root "$guest_root" /bin/busybox sh -c "$script" >"$work/$name.before" 2>&1 </dev/null &
    guest=$!
    sleep 2
    if ! limit 60 "$vmia" snapshot --exit "$name" "$work/$name.snap" >"$work/$name.snapshot" 2>&1; then
        wait "$guest" 2>/dev/null
        guest=
        fail "vmia snapshot: $(tail -n 3 "$work/$name.snapshot")"
        return
    fi
    wait "$guest" 2>/dev/null
    guest=
    if ! limit 120 "$vmia" restore --root "$guest_root" "$work/$name.snap" >"$work/$name.after" 2>&1; then
        fail "vmia restore: $(tail -n 3 "$work/$name.after")"
    elif counts_on "$work/$name.before" "$work/$name.after"; then
        pass
    else
        fail 'the restored counter did not go on from where it stopped'
    fi
}
# translated PID: whether the kernel translates process PID (Rosetta): P_TRANSLATED, 0x20000, of
# its flags as ps prints them, in hexadecimal. Fails when there is no such process.
translated() {
    flags=$(ps -o flags= -p "$1" 2>/dev/null | tr -d ' ')
    [ -n "$flags" ] || return 2
    [ $((0x$flags & 0x20000)) != 0 ]
}
# slice_of PID: what runs process PID, as `translated` tells it: x86_64 under Rosetta on Apple
# Silicon, the host's own slice otherwise (arm64, or x86_64 on an Intel Mac); gone when it ended.
slice_of() {
    translated "$1"
    case $? in
        0) echo x86_64-rosetta ;;
        1) if [ "$host" = arm64 ]; then echo arm64; else echo x86_64; fi ;;
        *) echo gone ;;
    esac
}
# vmia_processes: the pids of this archive's vmia processes now running (the command, its
# supervisor, its workers).
vmia_processes() { pgrep -f -- "$package/vmia" 2>/dev/null; }
# low_layout PID: the host's regions of process PID below 4 GiB, as vmmap lists them (sudo where it
# needs no password: vmmap reads another process's task). The x86_64 slice reserves the guest's
# addresses there as it starts (runtime/host/darwin/memory_x86_64.c): tag 247 is that reservation;
# anything else in that range is the host's.
low_layout() {
    { sudo -n vmmap -interleaved "$1" 2>/dev/null || vmmap -interleaved "$1" 2>&1; } | awk '
        { for (i = 1; i <= NF; i++) if ($i ~ /^[0-9a-f]+-[0-9a-f]+$/) { split($i, r, "-"); if (length(r[1]) <= 8) print; break } }
        /^vmmap|cannot|denied|Error/ { print }' | sed 's/^/      /' | head -n 60
}
# stacks PID: where the threads of process PID are, three seconds of sample(1) (sudo where it needs
# no password), its call graph's first lines.
stacks() {
    { sudo -n sample "$1" 3 2>/dev/null || sample "$1" 3 2>&1; } |
        sed -n '/^Call graph:/,/^Total number in stack/p' | sed 's/^/      /' | head -n 80
}
# alpine ARCH SHA256 DIR: Alpine 3.21.3's minirootfs for ARCH, checked, unpacked into DIR.
alpine() {
    file=$work/alpine-$1.tar.gz
    curl -fsSL -o "$file" "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/$1/alpine-minirootfs-3.21.3-$1.tar.gz" &&
        echo "$2  $file" | shasum -a 256 -c - >/dev/null && mkdir -p "$3" && tar -xzf "$file" -C "$3"
}

begin "unpack $(basename -- "$archive")"
package=$work/vmia-macos-arm64
vmia=$package/vmia
if tar -xzf "$archive" -C "$work" && [ -x "$vmia" ] && [ -d "$package/ELFRuntimeWorker.app" ]; then
    pass
else
    fail 'the archive has no vmia-macos-arm64/vmia and ELFRuntimeWorker.app'
    cat "$results"
    exit 1
fi

begin 'one universal vmia'
# lipo comes with Xcode's command line tools; file(1) with every macOS.
if command -v lipo >/dev/null 2>&1 && lipo -archs "$vmia" >/dev/null 2>&1; then
    archs=$(lipo -archs "$vmia")
    worker_archs=$(lipo -archs "$package/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker")
else
    archs=$(file -b "$vmia" | grep -o 'executable [a-z0-9_]*$' | sed 's/executable //' | tr '\n' ' ' | sed 's/ $//')
    worker_archs=$(file -b "$package/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker" |
        grep -o 'executable [a-z0-9_]*$' | sed 's/executable //')
fi
printf 'vmia: %s; ELFRuntimeWorker: %s\n' "$archs" "$worker_archs"
if [ -e "$package/vmia-x86_64" ]; then
    fail 'the archive still has vmia-x86_64 beside vmia'
elif [ "$archs" = 'x86_64 arm64' ] && [ "$worker_archs" = arm64 ]; then
    pass
else
    fail "vmia's slices: $archs (expected x86_64 arm64); the worker's: $worker_archs (expected arm64)"
fi
if [ -n "$check" ]; then
    begin "unpack $(basename -- "$check")"
    if tar -xzf "$check" -C "$work" && [ -f "$work/vmia-macos-check/page.snap" ]; then
        fixtures=$work/vmia-macos-check
        sed 's/^/    /' "$fixtures/MANIFEST"
        pass
    else
        fixtures=
        fail 'not a vmia-macos-check archive (tests/release/macos_fixtures.sh)'
    fi
else
    fixtures=
fi

begin 'signatures'
why=
for file in "$vmia" "$package/ELFRuntimeWorker.app"; do
    codesign --verify --strict --verbose=2 "$file" >"$work/codesign" 2>&1 || why="$why codesign rejects $(basename -- "$file");"
    sed 's/^/    /' "$work/codesign"
done
# Each slice of vmia is signed alone: the arm64 one with the hypervisor entitlement, the x86_64 one
# with none (runtime/tools/build_macos_cross.sh).
for arch in arm64 x86_64; do
    codesign --verify --strict --arch "$arch" "$vmia" >/dev/null 2>&1 || why="$why codesign rejects vmia's $arch slice;"
done
codesign -d --entitlements - --arch arm64 "$vmia" 2>/dev/null | grep -q com.apple.security.hypervisor ||
    why="$why vmia's arm64 slice lacks the hypervisor entitlement;"
! codesign -d --entitlements - --arch x86_64 "$vmia" 2>/dev/null | grep -q 'com\.apple\.' ||
    why="$why vmia's x86_64 slice has entitlements;"
codesign -d --entitlements - "$package/ELFRuntimeWorker.app" 2>/dev/null | grep -q com.apple.security.app-sandbox ||
    why="$why the worker lacks the App Sandbox entitlement;"
if [ -z "$why" ]; then pass; else fail "$why"; fi

begin 'vmia --version'
version=$("$vmia" --version 2>&1)
printf '%s\n' "$version"
if [ "$version" = "$(cat "$package/BUILD-INFO")" ]; then pass; else fail "--version said $version"; fi

# Rosetta, which the x86_64 slice needs on Apple Silicon: without it, the x86-64 steps check the
# message that says so. An Intel Mac runs that slice itself.
rosetta=1
if [ "$host" = arm64 ]; then /usr/bin/arch -x86_64 /usr/bin/true 2>/dev/null || rosetta=0; fi
begin 'the x86_64 slice: arch -x86_64 vmia --version'
if [ "$rosetta" = 0 ]; then
    skip 'Rosetta is not installed (softwareupdate --install-rosetta --agree-to-license)'
else
    version=$(/usr/bin/arch -x86_64 "$vmia" --version 2>&1)
    printf '%s\n' "$version"
    if [ "$version" = "$(cat "$package/BUILD-INFO")" ]; then pass; else fail "--version said $version"; fi
fi
if [ "$host" = arm64 ]; then
    begin 'the arm64 slice: arch -arm64 vmia --version'
    version=$(/usr/bin/arch -arm64 "$vmia" --version 2>&1)
    printf '%s\n' "$version"
    if [ "$version" = "$(cat "$package/BUILD-INFO")" ]; then pass; else fail "--version said $version"; fi
fi

# ---- AArch64 ----
begin 'Alpine for AArch64'
arm_root=$work/alpine-aarch64
if alpine aarch64 ead8a4b37867bd19e7417dd078748e2312c0aea364403d96758d63ea8ff261ea "$arm_root"; then pass; else
    fail 'cannot fetch, check or unpack the AArch64 minirootfs'
    arm_root=
fi
# left_out ROOT: --gpu and a --gui window, refused as not in this build, with a guest of ROOT.
left_out() {
    why=
    for option in --gpu --gui; do
        status=0
        limit 60 "$vmia" run "$option" --root "$1" /bin/true 2>"$work/refused" || status=$?
        [ "$status" = 125 ] && grep -q 'not in this build' "$work/refused" ||
            why="$why $option: status $status, $(cat "$work/refused");"
    done
    if [ -z "$why" ]; then pass; else fail "$why"; fi
}
# The arm64 slice runs it on Apple Silicon, and the x86_64 slice, by translation, on an Intel Mac.
begin 'AArch64 busybox'
if [ -z "$arm_root" ]; then skip 'no AArch64 root'; else
    release=$(limit 60 "$vmia" run --root "$arm_root" /bin/busybox cat /etc/alpine-release 2>&1)
    machine=$(limit 60 "$vmia" run --root "$arm_root" /bin/busybox uname -m 2>&1)
    count=$(limit 60 "$vmia" run --root "$arm_root" /bin/busybox sh -c 'ls / | wc -l' 2>&1)
    if [ "$release" = 3.21.3 ] && [ "$machine" = aarch64 ] && [ "$count" -gt 10 ] 2>/dev/null; then pass; else
        fail "cat /etc/alpine-release: $release; uname -m: $machine; ls / | wc -l: $count"
        # Which step of a shell's child fails: a fork, a program it starts, a pipe, the shared code.
        for command in '(echo a child)' '(/bin/busybox echo a program); echo ended' '/bin/busybox echo a program; echo ended' \
            'echo a pipe | cat' 'ls / | wc -l'; do
            for option in '' 'shadow-share=off'; do
                echo "    [$command] ${option:+--debug }$option"
                limit 15 "$vmia" run --trace=proc,sig,mem ${option:+--debug "$option"} --root "$arm_root" \
                    /bin/busybox sh -c "$command" 2>&1 | tail -n 25 | sed 's/^/      /'
            done
        done
    fi
fi
if [ "$host" = arm64 ]; then
begin 'what this build leaves out (--gpu, --gui)'
if [ -z "$arm_root" ]; then skip 'no AArch64 root'; else left_out "$arm_root"; fi
begin 'AArch64 snapshot and restore'
if [ -z "$arm_root" ]; then skip 'no AArch64 root'; else snapshot_here arm "$arm_root"; fi
begin 'an AArch64 instance runs the arm64 slice'
if [ -z "$arm_root" ]; then skip 'no AArch64 root'; else
    "$vmia" run --name armslice --root "$arm_root" /bin/busybox sh -c 'echo up; sleep 30' >"$work/armslice.out" 2>&1 </dev/null &
    guest=$!
    tries=0
    until grep -q up "$work/armslice.out" || [ "$tries" -ge 300 ]; do tries=$((tries + 1)); sleep 0.1; done
    ran=$(slice_of "$guest")
    limit 30 "$vmia" stop armslice >/dev/null 2>&1
    wait "$guest" 2>/dev/null
    guest=
    if [ "$ran" = arm64 ]; then pass; else fail "the instance's vmia ran as $ran: $(tail -n 3 "$work/armslice.out")"; fi
fi
fi

# ---- x86-64: the x86_64 slice, under Rosetta on Apple Silicon, natively on an Intel Mac ----
begin 'Alpine for x86-64'
x86_root=$work/alpine-x86_64
if [ -n "$fixtures" ]; then
    if mkdir -p "$x86_root" && tar -xzf "$fixtures/alpine-x86_64.tar.gz" -C "$x86_root"; then pass; else
        fail 'cannot unpack the fixtures minirootfs'
        x86_root=
    fi
elif alpine x86_64 1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239 "$x86_root"; then pass; else
    fail 'cannot fetch, check or unpack the x86-64 minirootfs'
    x86_root=
fi
# ---- Diagnostics, not steps: what this Mac's x86-64 CPU runs, three ways ----
# What CPUID and sysctl say, what one instruction each actually executes (a probe compiled here,
# when there is a compiler), and the CPU vmia shows a guest with --cpu host and by default
# (host/darwin/rosetta_cpu.c refines CPUID by execution under Rosetta). They tell why an x86-64
# step failed when it does: a feature refused that runs, or one taken that faults.
x86_diagnostics() {
    printf '\n== diagnostics: the x86-64 CPU (no PASS or FAIL)\n'
    /usr/sbin/sysctl kern.osrelease sysctl.proc_translated 2>&1 | sed 's/^/    /'
    printf '    under arch -x86_64:\n'
    /usr/bin/arch -x86_64 /usr/sbin/sysctl sysctl.proc_translated machdep.cpu.brand_string machdep.cpu.features \
        machdep.cpu.leaf7_features machdep.cpu.extfeatures 2>&1 | sed 's/^/      /'
    cc=$(command -v cc || command -v clang || true)
    if [ -n "$cc" ] && cat >"$work/probe.c" <<'PROBE' && "$cc" -arch x86_64 -O1 -o "$work/probe" "$work/probe.c" 2>"$work/probe.err"; then
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
static sigjmp_buf back;
static void fault(int s) { (void)s; siglongjmp(back, 1); }
static unsigned char area[4096] __attribute__((aligned(64)));
#define TRY(name, body) do { if (!sigsetjmp(back, 1)) { body; printf("    %-10s runs\n", name); } \
                             else printf("    %-10s SIGILL\n", name); } while (0)
int main(void) {
    struct sigaction a = {.sa_handler = fault};
    sigaction(SIGILL, &a, 0);
    volatile uint32_t one = 1; uint32_t r = one, lo = 0, hi = 0;
    TRY("fma", __asm__ volatile("vfmadd231ps %%xmm0,%%xmm0,%%xmm0" ::: "xmm0"));
    TRY("avx", __asm__ volatile("vaddps %%ymm0,%%ymm0,%%ymm0" ::: "xmm0"));
    TRY("avx2", __asm__ volatile("vpaddd %%ymm0,%%ymm0,%%ymm0" ::: "xmm0"));
    TRY("bmi1", __asm__ volatile("andn %%eax,%%eax,%%eax" ::: "eax", "cc"));
    TRY("bmi2", __asm__ volatile("pdep %%eax,%%eax,%%eax" ::: "eax"));
    TRY("f16c", __asm__ volatile("vcvtph2ps %%xmm0,%%xmm0" ::: "xmm0"));
    __asm__ volatile("lzcnt %1,%0" : "=r"(r) : "r"(r) : "cc");
    printf("    %-10s %s\n", "lzcnt", r == 31 ? "runs" : "is bsr");
    TRY("movbe", __asm__ volatile("movbe %1,%0" : "=r"(r) : "m"(one)));
    TRY("aes", __asm__ volatile("aesenc %%xmm0,%%xmm0" ::: "xmm0"));
    TRY("pclmulqdq", __asm__ volatile("pclmulqdq $0,%%xmm0,%%xmm0" ::: "xmm0"));
    TRY("sha", __asm__ volatile("sha1nexte %%xmm0,%%xmm0" ::: "xmm0"));
    TRY("adx", __asm__ volatile("adcx %%eax,%%eax" ::: "eax", "cc"));
    TRY("fxsave", __asm__ volatile("fxsave64 %0\n\tfxrstor64 %0" : "+m"(area) :: "memory"));
    TRY("xgetbv", __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0)); printf("    xcr0 %#x%s\n", lo, lo & 4 ? " (YMM)" : ""));
    /* XSAVE and XRSTOR of x87, SSE and AVX: ymm0's upper half must come back. */
    static unsigned char in[32] __attribute__((aligned(32))), out[32] __attribute__((aligned(32)));
    for (int i = 0; i < 32; ++i) in[i] = (unsigned char)(i * 7 + 1);
    TRY("xsave", __asm__ volatile("vmovdqu %1,%%ymm0\n\txsave64 %0" : "+m"(area) : "m"(in), "a"(7), "d"(0) : "memory", "xmm0"));
    TRY("xrstor", __asm__ volatile("vpxor %%ymm0,%%ymm0,%%ymm0\n\txrstor64 %1\n\tvmovdqu %%ymm0,%0" : "=m"(out) : "m"(area), "a"(7), "d"(0) : "memory", "xmm0");
        printf("    ymm0 upper half %s\n", __builtin_memcmp(in + 16, out + 16, 16) ? "LOST" : "round-trips"));
    TRY("xsaveopt", __asm__ volatile("xsaveopt64 %0" : "+m"(area) : "a"(7), "d"(0) : "memory"));
    TRY("xsavec", __asm__ volatile("xsavec64 %0" : "+m"(area) : "a"(7), "d"(0) : "memory"));
    unsigned a, b, c, d;
    for (unsigned sub = 0; sub < 3; ++sub) {
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0xd), "c"(sub));
        printf("    cpuid 0xd.%u: %#x %#x %#x %#x\n", sub, a, b, c, d);
    }
    return 0;
}
PROBE
        /usr/bin/arch -x86_64 "$work/probe" 2>&1
    else
        printf '    instruction probes: not compiled (%s)\n' "${cc:-no cc}: $(tail -n 1 "$work/probe.err" 2>/dev/null)"
    fi
    if [ -n "$x86_root" ]; then
        for cpu in host default; do
            set --
            [ "$cpu" = default ] || set -- --cpu "$cpu"
            flags=$(limit 60 "$vmia" run "$@" --root "$x86_root" /bin/busybox grep -m 1 '^flags' /proc/cpuinfo 2>&1)
            printf '    vmia --cpu %s: %s\n' "$cpu" "$flags"
        done
    fi
}
[ "$rosetta" = 0 ] || x86_diagnostics
begin 'x86-64 busybox (the x86_64 slice runs it)'
if [ -z "$x86_root" ]; then skip 'no x86-64 root'; elif [ "$rosetta" = 0 ]; then
    auto_machine=$(limit 60 "$vmia" run --root "$x86_root" /bin/busybox uname -m 2>&1)
    status=0
    limit 60 "$vmia" run --engine shadow --root "$x86_root" /bin/busybox uname -m >"$work/no-rosetta" 2>&1 || status=$?
    cat "$work/no-rosetta"
    if [ "$auto_machine" = x86_64 ] && [ "$status" = 125 ] && grep -q 'softwareupdate --install-rosetta' "$work/no-rosetta"; then pass; else
        fail "without Rosetta: auto uname -m=$auto_machine, --engine shadow status $status"
    fi
else
    release=$(limit 120 "$vmia" run --root "$x86_root" /bin/busybox cat /etc/alpine-release 2>&1)
    machine=$(limit 60 "$vmia" run --root "$x86_root" /bin/sh -c 'uname -m' 2>&1)
    count=$(limit 60 "$vmia" run --root "$x86_root" /bin/busybox sh -c 'ls / | wc -l' 2>&1)
    platform=$(limit 60 "$vmia" run --platform linux/amd64 --root "$x86_root" /bin/busybox uname -m 2>&1)
    if [ "$release" = 3.21.3 ] && [ "$machine" = x86_64 ] && [ "$count" -gt 10 ] 2>/dev/null &&
            [ "$platform" = x86_64 ]; then
        pass
    else
        fail "cat /etc/alpine-release: $release; uname -m: $machine; ls / | wc -l: $count; --platform linux/amd64: $platform"
    fi
fi
x86=1
[ -n "$x86_root" ] && [ "$rosetta" = 1 ] || x86=0
if [ "$host" = intel ]; then
    begin 'what this build leaves out (--gpu, --gui)'
    if [ -z "$x86_root" ]; then skip 'no x86-64 root'; else left_out "$x86_root"; fi
fi
begin 'x86-64 busybox from a rootfs pack'
if [ "$x86" = 0 ]; then skip 'no x86-64 root or no Rosetta'; elif [ -z "$fixtures" ]; then skip 'no vmia-macos-check'; else
    machine=$(limit 60 "$vmia" run --root "$fixtures/rootfs.pack" /bin/busybox uname -m 2>&1)
    if [ "$machine" = x86_64 ]; then pass; else fail "uname -m: $machine"; fi
fi
begin 'vmia exec into an x86-64 instance'
if [ "$x86" = 0 ]; then skip 'no x86-64 root or no Rosetta'; else
    "$vmia" run --name x86 --root "$x86_root" /bin/busybox sh -c 'echo up; sleep 60' >"$work/x86.out" 2>&1 </dev/null &
    guest=$!
    tries=0
    until grep -q up "$work/x86.out" || [ "$tries" -ge 300 ]; do tries=$((tries + 1)); sleep 0.1; done
    # The process started as `vmia run` is the x86_64 slice now: the arm64 slice became it.
    ran=$(slice_of "$guest")
    machine=$(limit 60 "$vmia" exec x86 /bin/busybox uname -m 2>&1)
    listed=$("$vmia" ps 2>&1)
    limit 30 "$vmia" stop x86 >/dev/null 2>&1
    wait "$guest" 2>/dev/null
    guest=
    if [ "$machine" = x86_64 ] && printf '%s\n' "$listed" | grep -q '^x86 '; then pass; else
        fail "vmia exec x86 uname -m: $machine; vmia ps: $listed; the instance said: $(tail -n 3 "$work/x86.out")"
    fi
    begin 'an x86-64 instance runs the x86_64 slice'
    expected=x86_64
    [ "$host" = intel ] || expected=x86_64-rosetta
    if [ "$ran" = "$expected" ]; then pass; else fail "the instance's vmia ran as $ran, not $expected"; fi
fi
begin "the guest's XSAVE family (xsave, --cpu x86-64-v3-crypto)"
if [ "$x86" = 0 ]; then skip 'no x86-64 root or no Rosetta'; elif [ -z "$fixtures" ] || [ ! -f "$fixtures/xsave.want" ]; then
    skip 'no vmia-macos-check with xsave'
else
    limit 60 "$vmia" run --cpu x86-64-v3-crypto -v "$fixtures:/fixtures:ro" --root "$x86_root" /fixtures/xsave \
        >"$work/xsave.out" 2>&1 || true
    if cmp -s "$fixtures/xsave.want" "$work/xsave.out"; then pass; else
        fail "not what the Linux vmia printed: $(diff "$fixtures/xsave.want" "$work/xsave.out" | head -n 12)"
    fi
fi
# Where the x86_64 slice's own memory is below 4 GiB, which a fixed-address program (xsave: zig's
# lld links it at 0x1000000) needs (no PASS or FAIL): a named instance's processes, while its guest
# sleeps. Every free range there should be the guest's reservation (tag 247).
if [ "$x86" = 1 ]; then
    printf '\n== diagnostics: the x86_64 slice below 4 GiB (no PASS or FAIL)\n'
    "$vmia" run --name layout --root "$x86_root" /bin/busybox sleep 30 >"$work/layout.out" 2>&1 </dev/null &
    guest=$!
    tries=0
    until "$vmia" ps 2>/dev/null | grep -q '^layout ' || [ "$tries" -ge 100 ]; do sleep 0.1; tries=$((tries + 1)); done
    for pid in $(vmia_processes); do
        printf '    %s\n' "$(ps -o pid=,ppid=,command= -p "$pid" | cut -c1-150)"
        low_layout "$pid"
    done
    limit 30 "$vmia" stop layout >/dev/null 2>&1
    wait "$guest" 2>/dev/null
    guest=
fi
# What the engine's saves cost (no PASS or FAIL): a system call the engine answers without saving the
# guest's vector registers (getpid), a signal's round trip (they are saved and restored), and the
# guest's XSAVE and XRSTOR, emulated where the host has no XSAVE family (Rosetta 2); and on a host
# that runs XSAVE (Rosetta on macOS 26, an Intel Mac) the same with the host's (--debug
# shadow-host-xsave), for the comparison.
if [ "$x86" = 1 ] && [ -n "$fixtures" ] && [ -f "$fixtures/xsave" ]; then
    printf '\n== diagnostics: cost of the vector state (no PASS or FAIL)\n'
    darwin=$(sysctl -n kern.osrelease 2>/dev/null | cut -d. -f1)
    for how in default host-xsave; do
        set --
        if [ "$how" = host-xsave ]; then
            [ "$host" = intel ] || [ "${darwin:-0}" -ge 25 ] || { printf '    host XSAVE: not on Darwin %s (it faults)\n' "$darwin"; continue; }
            set -- --debug shadow-host-xsave
        fi
        printf '    %s:\n' "$how"
        limit 120 "$vmia" run "$@" --cpu x86-64-v3-crypto -v "$fixtures:/fixtures:ro" --root "$x86_root" \
            /fixtures/xsave bench 200000 2>&1 | sed 's/^/      /'
    done
fi
begin 'x86-64 snapshot and restore on this Mac'
if [ "$x86" = 0 ]; then skip 'no x86-64 root or no Rosetta'; else snapshot_here x86snap "$x86_root"; fi
# restore_from NAME ROOT: a snapshot of the fixtures, restored on ROOT, counts on from NAME.before.
# Each line it prints is also kept with the seconds since the restore started (NAME.stamped); if
# it still runs after 100 seconds, the state of vmia's processes (ps, and sample(1)'s stacks) is
# printed before the limit ends it; when it ran 20 seconds or more, the gaps of a second or more
# between its lines are. It fails when its first line, or any line after another, took 30 seconds
# or more: the shell's lines are 0.1 s apart and the restore takes seconds, so only a wait woken by
# a timeout instead of the event it waits for takes that long. A relay that measured its scans
# for children on the guest's clock, which the restore set back by as long as this Mac had been up
# beyond the snapshot's guest time, waited minutes for the end of the restored sleep
# (refactor/11-snapshot.md, "Darwin 上恢复的子进程的结束").
restore_from() {
    rm -f "$work/$1.status"
    { limit 120 "$vmia" restore --root "$2" "$fixtures/$1.snap" 2>&1; echo "$?" >"$work/$1.status"; } |
        perl -MTime::HiRes=time -e 'open(my $o, ">", shift) or die; open(my $s, ">", shift) or die;
            $o->autoflush(1); $s->autoflush(1); my $t0 = time;
            while (<STDIN>) { print $o $_; printf $s "%7.2f %s", time - $t0, $_ }' "$work/$1.after" "$work/$1.stamped" &
    restoring=$!
    waited=0
    while [ ! -f "$work/$1.status" ] && [ "$waited" -lt 1000 ]; do sleep 0.1; waited=$((waited + 1)); done
    if [ ! -f "$work/$1.status" ]; then
        printf '    still restoring after 100 s; vmia processes (pid ppid state %%cpu time command):\n'
        for pid in $(vmia_processes); do
            printf '    %s\n' "$(ps -o pid=,ppid=,stat=,%cpu=,time=,command= -p "$pid" | cut -c1-150)"
            stacks "$pid"
        done
    fi
    wait "$restoring"
    if [ -f "$work/$1.stamped" ] && [ "$waited" -ge 200 ]; then
        printf '    the restore ran %s s; its lines after a pause of a second or more (seconds since it started):\n' \
            "$((waited / 10))"
        awk '{ if (NR == 1 || $1 - last >= 1) print "      " $0; last = $1 }' "$work/$1.stamped" | head -n 40
    fi
    # The longest wait for a line: the first one's from the start, each other's from the one before.
    pause=$(awk '{ gap = $1 - last; if (gap > most) most = gap; last = $1 } END { printf "%d", most }' \
        "$work/$1.stamped" 2>/dev/null)
    if [ "${pause:-0}" -ge 30 ]; then
        fail "a line came $pause s after the one before it (or the start): a wait woke on a timeout, not on its event"
    elif [ "$(cat "$work/$1.status" 2>/dev/null)" = 0 ] && counts_on "$fixtures/$1.before" "$work/$1.after"; then
        pass
    elif grep -q 'cannot run on this CPU' "$work/$1.after"; then
        fail "this CPU (Rosetta's, or an Intel Mac's) lacks a feature of the snapshot's CPU baseline (MANIFEST): $(grep -v '^tick ' "$work/$1.after" | tail -n 3)"
    else
        fail "status $(cat "$work/$1.status" 2>/dev/null || echo unknown) (142: the limit's SIGALRM): $(grep -v '^tick ' "$work/$1.after" | tail -n 3)"
    fi
}
begin 'restore of the browser page snapshot (page.snap, x86-64)'
if [ "$x86" = 0 ]; then skip 'no x86-64 root or no Rosetta'; elif [ -z "$fixtures" ]; then skip 'no vmia-macos-check'; else
    grep '^page.snap' "$fixtures/MANIFEST"
    restore_from page "$fixtures/rootfs.pack"
fi
begin 'restore of a Linux vmia snapshot (linux.snap, x86-64)'
if [ "$x86" = 0 ]; then skip 'no x86-64 root or no Rosetta'; elif [ -z "$fixtures" ]; then skip 'no vmia-macos-check'; else
    grep '^linux.snap' "$fixtures/MANIFEST"
    restore_from linux "$x86_root"
fi

printf '\n==== SUMMARY (send this back) ====\n'
printf 'archive: %s (%s)\n' "$(basename -- "$archive")" "$(cat "$package/BUILD-INFO")"
[ -z "$fixtures" ] || printf 'fixtures: %s\n' "$(head -n 1 "$fixtures/MANIFEST")"
if [ "$host" = intel ]; then rosetta_said='not needed (Intel)'; elif [ "$rosetta" = 1 ]; then rosetta_said=installed; else
    rosetta_said=absent
fi
printf 'host: macOS %s (%s), %s, %s, Rosetta %s\n' "$(sw_vers -productVersion 2>/dev/null)" \
    "$(sw_vers -buildVersion 2>/dev/null)" "$host" "$(sysctl -n machdep.cpu.brand_string 2>/dev/null)" "$rosetta_said"
cat "$results"
passed=$(grep -c '^PASS' "$results")
failed=$(grep -c '^FAIL' "$results")
skipped=$(grep -c '^SKIP' "$results")
printf '%s passed, %s failed, %s skipped\n' "$passed" "$failed" "$skipped"
[ "$failed" = 0 ]
