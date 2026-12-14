#!/bin/sh
# The first run on a Mac of the macOS archive cross-built on Linux (runtime/tools/build_macos_cross.sh,
# runtime/refactor/51-release.md): until this passes on Apple Silicon, that archive is "compiled
# only". A few minutes; needs only the archive, curl and the network (Alpine's minirootfs for
# AArch64, checked against its SHA-256), no checkout, no Xcode, no zig.
#
#   sh tests/release/macos_cross.sh vmia-macos-arm64.tar.gz [ALPINE_MINIROOTFS_AARCH64.tar.gz]
#
# Steps: unpack; Apple's codesign checks both signatures and the entitlements rcodesign wrote;
# vmia --version; a busybox command in Alpine; --gpu and a --gui window are refused as "not in
# this build"; a counting shell started with --name, snapshotted with --exit, restored, and seen
# to count on from where it stopped. Prints PASS or the step that failed; send the output back.
set -eu

archive=${1:?usage: sh tests/release/macos_cross.sh vmia-macos-arm64.tar.gz [alpine-minirootfs-3.21.3-aarch64.tar.gz]}
rootfs_archive=${2:-}
[ "$(uname -s)-$(uname -m)" = Darwin-arm64 ] || { echo 'run this on Apple Silicon macOS' >&2; exit 2; }
archive=$(CDPATH= cd -- "$(dirname -- "$archive")" && pwd)/$(basename -- "$archive")
work=$(mktemp -d -t vmia-macos-cross)
cleanup() {
    [ -z "${counter:-}" ] || kill "$counter" 2>/dev/null || true
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
step() { printf '== %s\n' "$*"; }
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }

step "unpack $archive"
tar -xzf "$archive" -C "$work"
package=$work/vmia-macos-arm64
vmia=$package/vmia
sw_vers || true

step 'signatures'
codesign --verify --strict --verbose=2 "$vmia" || fail 'codesign rejects vmia'
codesign --verify --strict --verbose=2 "$package/ELFRuntimeWorker.app" || fail 'codesign rejects ELFRuntimeWorker.app'
codesign -d --entitlements - "$vmia" 2>/dev/null | grep -q com.apple.security.hypervisor ||
    fail 'vmia lacks the hypervisor entitlement'
codesign -d --entitlements - "$package/ELFRuntimeWorker.app" 2>/dev/null | grep -q com.apple.security.app-sandbox ||
    fail 'the worker lacks the App Sandbox entitlement'

step 'vmia --version'
"$vmia" --version
[ "$("$vmia" --version)" = "$(cat "$package/BUILD-INFO")" ] || fail '--version differs from BUILD-INFO'

step 'Alpine root'
if [ -z "$rootfs_archive" ]; then
    rootfs_archive=$work/alpine.tar.gz
    curl -fsSL -o "$rootfs_archive" \
        https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/aarch64/alpine-minirootfs-3.21.3-aarch64.tar.gz
fi
echo "ead8a4b37867bd19e7417dd078748e2312c0aea364403d96758d63ea8ff261ea  $rootfs_archive" | shasum -a 256 -c - ||
    fail 'the minirootfs is not Alpine 3.21.3 for AArch64'
mkdir "$work/alpine"
tar -xzf "$rootfs_archive" -C "$work/alpine"

step 'busybox'
release=$("$vmia" run --root "$work/alpine" /bin/busybox cat /etc/alpine-release)
[ "$release" = 3.21.3 ] || fail "cat /etc/alpine-release said: $release"
count=$("$vmia" run --root "$work/alpine" /bin/busybox sh -c 'ls / | wc -l')
[ "$count" -gt 10 ] || fail "ls / | wc -l said: $count"

step 'what this build leaves out'
for option in --gpu --gui; do
    status=0
    "$vmia" run "$option" --root "$work/alpine" /bin/true 2>"$work/refused" || status=$?
    [ "$status" = 125 ] && grep -q 'not in this build' "$work/refused" ||
        fail "$option: status $status, $(cat "$work/refused")"
done

step 'snapshot and restore'
export VMIA_HOME="$work/home"
script='i=0; while [ $i -lt 60 ]; do i=$((i+1)); echo tick $i; sleep 0.1; done'
"$vmia" run --name cross --root "$work/alpine" /bin/busybox sh -c "$script" >"$work/before" 2>&1 &
counter=$!
sleep 2
"$vmia" snapshot --exit cross "$work/counter.snap" || fail 'vmia snapshot'
wait "$counter" || true
counter=
"$vmia" restore --root "$work/alpine" "$work/counter.snap" >"$work/after" 2>&1 || fail "vmia restore: $(tail -n 5 "$work/after")"
last=$(sed -n 's/^tick //p' "$work/before" | tail -n 1)
first=$(sed -n 's/^tick //p' "$work/after" | head -n 1)
end=$(sed -n 's/^tick //p' "$work/after" | tail -n 1)
printf 'before the snapshot: up to %s; after the restore: %s to %s\n' "$last" "$first" "$end"
[ -n "$last" ] && [ "$last" -lt 60 ] || fail "the counter was not stopped by the snapshot: $(tail -n 3 "$work/before")"
[ "$first" = $((last + 1)) ] && [ "$end" = 60 ] || fail 'the restored counter did not go on from where it stopped'

echo PASS
