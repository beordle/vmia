#!/bin/sh
# The first run on a Mac of the macOS archive cross-built on Linux (runtime/tools/build_macos_cross.sh,
# runtime/refactor/51-release.md section 2.3): until this passes on Apple Silicon, that archive is
# "compiled only". A few minutes; needs the archive, curl and the network (Alpine's minirootfs,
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
#   - AArch64, as before: Apple's codesign checks the three signatures and the entitlements
#     rcodesign wrote; --version; busybox in Alpine for AArch64; --gpu and a --gui window refused as
#     "not in this build"; a counting shell snapshotted with --exit and restored, counting on.
#   - x86-64, which vmia hands to vmia-x86_64 under Rosetta (runtime/refactor/06-hosts.md
#     section 6.4.7): busybox in Alpine for x86-64, from a directory, from a rootfs pack and with
#     --platform linux/amd64; `vmia exec` into a named x86-64 instance; a counting shell snapshotted
#     and restored on this Mac; and the two snapshots from elsewhere restored, counting on. Without
#     Rosetta, the run must say how to install it.
set -u

archive=${1:?usage: sh tests/release/macos_cross.sh vmia-macos-arm64.tar.gz [vmia-macos-check.tar.gz]}
check=${2:-}
[ "$(uname -s)-$(uname -m)" = Darwin-arm64 ] || { echo 'run this on Apple Silicon macOS' >&2; exit 2; }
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
# alpine ARCH SHA256 DIR: Alpine 3.21.3's minirootfs for ARCH, checked, unpacked into DIR.
alpine() {
    file=$work/alpine-$1.tar.gz
    curl -fsSL -o "$file" "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/$1/alpine-minirootfs-3.21.3-$1.tar.gz" &&
        echo "$2  $file" | shasum -a 256 -c - >/dev/null && mkdir -p "$3" && tar -xzf "$file" -C "$3"
}

begin "unpack $(basename -- "$archive")"
package=$work/vmia-macos-arm64
vmia=$package/vmia
if tar -xzf "$archive" -C "$work" && [ -x "$vmia" ] && [ -x "$package/vmia-x86_64" ]; then
    pass
else
    fail 'the archive has no vmia-macos-arm64/vmia and vmia-x86_64'
    cat "$results"
    exit 1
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
for file in "$vmia" "$package/ELFRuntimeWorker.app" "$package/vmia-x86_64"; do
    codesign --verify --strict --verbose=2 "$file" >"$work/codesign" 2>&1 || why="$why codesign rejects $(basename -- "$file");"
    sed 's/^/    /' "$work/codesign"
done
codesign -d --entitlements - "$vmia" 2>/dev/null | grep -q com.apple.security.hypervisor ||
    why="$why vmia lacks the hypervisor entitlement;"
codesign -d --entitlements - "$package/ELFRuntimeWorker.app" 2>/dev/null | grep -q com.apple.security.app-sandbox ||
    why="$why the worker lacks the App Sandbox entitlement;"
if [ -z "$why" ]; then pass; else fail "$why"; fi

begin 'vmia --version'
version=$("$vmia" --version 2>&1)
printf '%s\n' "$version"
if [ "$version" = "$(cat "$package/BUILD-INFO")" ]; then pass; else fail "--version said $version"; fi

# Rosetta, which vmia-x86_64 needs: without it, the x86-64 steps check the message that says so.
rosetta=1
/usr/bin/arch -x86_64 /usr/bin/true 2>/dev/null || rosetta=0
begin 'vmia-x86_64 --version (Rosetta)'
if [ "$rosetta" = 0 ]; then
    skip 'Rosetta is not installed (softwareupdate --install-rosetta --agree-to-license)'
else
    version=$("$package/vmia-x86_64" --version 2>&1)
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
begin 'AArch64 busybox'
if [ -z "$arm_root" ]; then skip 'no AArch64 root'; else
    release=$(limit 60 "$vmia" run --root "$arm_root" /bin/busybox cat /etc/alpine-release 2>&1)
    machine=$(limit 60 "$vmia" run --root "$arm_root" /bin/busybox uname -m 2>&1)
    count=$(limit 60 "$vmia" run --root "$arm_root" /bin/busybox sh -c 'ls / | wc -l' 2>&1)
    if [ "$release" = 3.21.3 ] && [ "$machine" = aarch64 ] && [ "$count" -gt 10 ] 2>/dev/null; then pass; else
        fail "cat /etc/alpine-release: $release; uname -m: $machine; ls / | wc -l: $count"
    fi
fi
begin 'what this build leaves out (--gpu, --gui)'
if [ -z "$arm_root" ]; then skip 'no AArch64 root'; else
    why=
    for option in --gpu --gui; do
        status=0
        limit 60 "$vmia" run "$option" --root "$arm_root" /bin/true 2>"$work/refused" || status=$?
        [ "$status" = 125 ] && grep -q 'not in this build' "$work/refused" ||
            why="$why $option: status $status, $(cat "$work/refused");"
    done
    if [ -z "$why" ]; then pass; else fail "$why"; fi
fi
begin 'AArch64 snapshot and restore'
if [ -z "$arm_root" ]; then skip 'no AArch64 root'; else snapshot_here arm "$arm_root"; fi

# ---- x86-64, handed to vmia-x86_64 under Rosetta ----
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
begin 'x86-64 busybox (vmia hands it to vmia-x86_64)'
if [ -z "$x86_root" ]; then skip 'no x86-64 root'; elif [ "$rosetta" = 0 ]; then
    status=0
    limit 60 "$vmia" run --root "$x86_root" /bin/busybox uname -m >"$work/no-rosetta" 2>&1 || status=$?
    cat "$work/no-rosetta"
    if [ "$status" = 125 ] && grep -q 'softwareupdate --install-rosetta' "$work/no-rosetta"; then pass; else
        fail "without Rosetta: status $status, no word of how to install it"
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
    machine=$(limit 60 "$vmia" exec x86 /bin/busybox uname -m 2>&1)
    listed=$("$vmia" ps 2>&1)
    limit 30 "$vmia" stop x86 >/dev/null 2>&1
    wait "$guest" 2>/dev/null
    guest=
    if [ "$machine" = x86_64 ] && printf '%s\n' "$listed" | grep -q '^x86 '; then pass; else
        fail "vmia exec x86 uname -m: $machine; vmia ps: $listed; the instance said: $(tail -n 3 "$work/x86.out")"
    fi
fi
begin 'x86-64 snapshot and restore on this Mac'
if [ "$x86" = 0 ]; then skip 'no x86-64 root or no Rosetta'; else snapshot_here x86snap "$x86_root"; fi
# restore_from NAME ROOT: a snapshot of the fixtures, restored on ROOT, counts on from NAME.before.
restore_from() {
    if limit 120 "$vmia" restore --root "$2" "$fixtures/$1.snap" >"$work/$1.after" 2>&1 &&
            counts_on "$fixtures/$1.before" "$work/$1.after"; then
        pass
    elif grep -q 'cannot run on this CPU' "$work/$1.after"; then
        fail "Rosetta lacks a feature of the snapshot's CPU baseline (MANIFEST): $(grep -v '^tick ' "$work/$1.after" | tail -n 3)"
    else
        fail "$(grep -v '^tick ' "$work/$1.after" | tail -n 3)"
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
printf 'host: macOS %s (%s), %s, Rosetta %s\n' "$(sw_vers -productVersion 2>/dev/null)" \
    "$(sw_vers -buildVersion 2>/dev/null)" "$(sysctl -n machdep.cpu.brand_string 2>/dev/null)" \
    "$([ "$rosetta" = 1 ] && echo installed || echo absent)"
cat "$results"
passed=$(grep -c '^PASS' "$results")
failed=$(grep -c '^FAIL' "$results")
skipped=$(grep -c '^SKIP' "$results")
printf '%s passed, %s failed, %s skipped\n' "$passed" "$failed" "$skipped"
[ "$failed" = 0 ]
