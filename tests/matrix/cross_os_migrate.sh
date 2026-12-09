#!/bin/sh
# Bidirectional cross-OS snapshot/restore verification between macOS and Linux (via QEMU).
#
# Usage:
#   sh tests/matrix/cross_os_migrate.sh <aarch64|x86_64> [OUT_DIR]
#
# Directions tested:
#   aarch64:
#     1. macOS arm64 (shadow) -> Linux aarch64 (QEMU)
#     2. macOS arm64 (hv)     -> Linux aarch64 (QEMU)
#     3. Linux aarch64 (QEMU) -> macOS arm64 (shadow)
#     4. Linux aarch64 (QEMU) -> macOS arm64 (hv)
#   x86_64:
#     1. macOS x86_64 (Rosetta 2, --cpu x86-64-v2) -> Linux x86_64 (QEMU)
#     2. Linux x86_64 (QEMU, --cpu x86-64-v2)      -> macOS x86_64 (Rosetta 2)
#
# Every direction verifies strict monotonic continuation (first restored tick == last frozen tick + 1)
# and completion through tick 12 + DONE.
set -eu

ARCH="${1:-}"
OUT_DIR="${2:-${VMIA_MOON_OUT:-.moon/cache/out}}"

case "$ARCH" in
aarch64|x86_64) ;;
*)
    printf 'usage: sh tests/matrix/cross_os_migrate.sh <aarch64|x86_64> [OUT_DIR]\n' >&2
    exit 2
    ;;
esac

if [ "$(uname -s)" != "Darwin" ]; then
    printf 'SKIP: cross_os_migrate.sh requires a macOS host\n'
    exit 0
fi

# Resolve OUT_DIR relative to repo root so QEMU sees the exact same path under /mnt/repo.
REPO_ROOT="$(pwd)"
case "$OUT_DIR" in
/*)
    case "$OUT_DIR" in
    "$REPO_ROOT"/*) OUT_REL="${OUT_DIR#"$REPO_ROOT"/}" ;;
    *)
        printf 'cross_os_migrate: OUT_DIR (%s) must be inside repo root (%s) for QEMU 9p sharing\n' "$OUT_DIR" "$REPO_ROOT" >&2
        exit 2
        ;;
    esac
    ;;
*) OUT_REL="$OUT_DIR" ;;
esac

SHARE_REL="$OUT_REL/cross-mig-$ARCH-$$"
SHARE_HOST="$REPO_ROOT/$SHARE_REL"
SHARE_GUEST="/mnt/repo/$SHARE_REL"
MAC_HOME="$(mktemp -d "${TMPDIR:-/tmp}/vmia-xmig.XXXXXX")"

cleanup() {
    rm -rf "$SHARE_HOST" "$MAC_HOME"
}
trap cleanup EXIT
mkdir -p "$SHARE_HOST"

wait_tick1() {
    file="$1"
    i=0
    while [ "$i" -lt 100 ] && ! grep -q '^tick 1$' "$file" 2>/dev/null; do
        sleep 0.1
        i=$((i + 1))
    done
    grep -q '^tick 1$' "$file" 2>/dev/null
}

check_ticks() {
    label="$1"
    pre="$2"
    post="$3"
    last="$(grep '^tick ' "$pre" 2>/dev/null | tail -n 1 | awk '{print $2}')"
    first="$(grep '^tick ' "$post" 2>/dev/null | head -n 1 | awk '{print $2}')"
    if [ -z "$last" ] || [ -z "$first" ] || [ "$first" -ne $((last + 1)) ]; then
        printf '[FAIL] %s: non-monotonic ticks (last_frozen=%s, first_restored=%s)\n' "$label" "${last:-none}" "${first:-none}" >&2
        printf '--- pre (%s) ---\n' "$pre" >&2
        cat "$pre" >&2 || true
        printf '--- post (%s) ---\n' "$post" >&2
        cat "$post" >&2 || true
        exit 1
    fi
    if ! grep -qx 'tick 12' "$post" || ! grep -qx 'DONE' "$post"; then
        printf '[FAIL] %s: restored guest did not finish cleanly\n' "$label" >&2
        cat "$post" >&2 || true
        exit 1
    fi
    printf '[OK] %s (frozen@tick %s -> resumed@tick %s .. DONE)\n' "$label" "$last" "$first"
}

if [ "$ARCH" = "aarch64" ]; then
    MAC_VMIA="$REPO_ROOT/$OUT_REL/macos-arm64/vmia"
    PACK_HOST="$REPO_ROOT/$OUT_REL/alpine-aarch64.pack"
    PACK_GUEST="/mnt/repo/$OUT_REL/alpine-aarch64.pack"
    LINUX_VMIA="/mnt/repo/$OUT_REL/linux-aarch64/vmia"

    # 1. Freeze on macOS arm64 (shadow)
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" run --name msh --root "$PACK_HOST" /usr/bin/counter \
        >"$SHARE_HOST/pre-mac-shadow.out" 2>"$SHARE_HOST/pre-mac-shadow.err" &
    P=$!
    wait_tick1 "$SHARE_HOST/pre-mac-shadow.out"
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" snapshot --exit msh "$SHARE_HOST/mac-shadow.snap"
    wait "$P" || true

    # 2. Freeze on macOS arm64 (hv)
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" run --name mhv --debug engine=hv --root "$PACK_HOST" /usr/bin/counter \
        >"$SHARE_HOST/pre-mac-hv.out" 2>"$SHARE_HOST/pre-mac-hv.err" &
    P=$!
    wait_tick1 "$SHARE_HOST/pre-mac-hv.out"
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" snapshot --exit mhv "$SHARE_HOST/mac-hv.snap"
    wait "$P" || true

    # 2b. Freeze on iOS Simulator (no-JIT threaded) when ios_smoke + simulator are available
    IOS_BIN="$REPO_ROOT/$OUT_REL/ios-sim/ios_smoke"
    IOS_UDID="$(xcrun simctl list devices available 2>/dev/null | awk -F '[()]' '/iPhone 16 \(/ { print $2; exit }' || true)"
    HAS_IOS=0
    if [ -x "$IOS_BIN" ] && [ -n "$IOS_UDID" ]; then
        HAS_IOS=1
        xcrun simctl boot "$IOS_UDID" 2>/dev/null || true
        xcrun simctl bootstatus "$IOS_UDID" -b >/dev/null
        xcrun simctl spawn "$IOS_UDID" "$IOS_BIN" --threaded --snapshot-on-tick1 "$SHARE_HOST/ios-sim.snap" \
            --root "$PACK_HOST" --state "$MAC_HOME" -- /usr/bin/counter \
            >"$SHARE_HOST/pre-ios-sim.out" 2>"$SHARE_HOST/pre-ios-sim.err"
    fi

    # 3. Single QEMU Linux aarch64 session: restore macOS + iOS snapshots + freeze Linux snapshot
    IOS_LINUX_RESTORE=""
    if [ "$HAS_IOS" -eq 1 ]; then
        IOS_LINUX_RESTORE="\"$LINUX_VMIA\" restore --root \"$PACK_GUEST\" \"$SHARE_GUEST/ios-sim.snap\" >\"$SHARE_GUEST/post-ios-to-linux.out\""
    fi
    python3 tests/matrix/qemu_linux.py run aarch64 -- "
set -eu
export VMIA_HOME=/tmp/vmia-xmig-linux
mkdir -p \"\$VMIA_HOME\"
\"$LINUX_VMIA\" restore --root \"$PACK_GUEST\" \"$SHARE_GUEST/mac-shadow.snap\" >\"$SHARE_GUEST/post-mac-shadow-to-linux.out\"
\"$LINUX_VMIA\" restore --root \"$PACK_GUEST\" \"$SHARE_GUEST/mac-hv.snap\" >\"$SHARE_GUEST/post-mac-hv-to-linux.out\"
$IOS_LINUX_RESTORE
\"$LINUX_VMIA\" run --name lx --root \"$PACK_GUEST\" /usr/bin/counter >\"$SHARE_GUEST/pre-linux.out\" 2>\"$SHARE_GUEST/pre-linux.err\" &
P=\$!
i=0
while [ \"\$i\" -lt 100 ] && ! grep -q '^tick 1$' \"$SHARE_GUEST/pre-linux.out\" 2>/dev/null; do
    sleep 0.1
    i=\$((i + 1))
done
\"$LINUX_VMIA\" snapshot --exit lx \"$SHARE_GUEST/linux-arm64.snap\"
wait \"\$P\" || true
"

    # 4. Restore Linux snapshot on macOS arm64 (shadow & hv)
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" restore --root "$PACK_HOST" "$SHARE_HOST/linux-arm64.snap" \
        >"$SHARE_HOST/post-linux-to-mac-shadow.out"
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" restore --debug engine=hv --root "$PACK_HOST" "$SHARE_HOST/linux-arm64.snap" \
        >"$SHARE_HOST/post-linux-to-mac-hv.out"

    check_ticks "macOS arm64 (shadow) -> Linux aarch64" "$SHARE_HOST/pre-mac-shadow.out" "$SHARE_HOST/post-mac-shadow-to-linux.out"
    check_ticks "macOS arm64 (hv)     -> Linux aarch64" "$SHARE_HOST/pre-mac-hv.out" "$SHARE_HOST/post-mac-hv-to-linux.out"
    check_ticks "Linux aarch64        -> macOS arm64 (shadow)" "$SHARE_HOST/pre-linux.out" "$SHARE_HOST/post-linux-to-mac-shadow.out"
    check_ticks "Linux aarch64        -> macOS arm64 (hv)" "$SHARE_HOST/pre-linux.out" "$SHARE_HOST/post-linux-to-mac-hv.out"
    if [ "$HAS_IOS" -eq 1 ]; then
        VMIA_HOME="$MAC_HOME" "$MAC_VMIA" restore --root "$PACK_HOST" "$SHARE_HOST/ios-sim.snap" \
            >"$SHARE_HOST/post-ios-to-mac-shadow.out"
        VMIA_HOME="$MAC_HOME" "$MAC_VMIA" restore --debug engine=hv --root "$PACK_HOST" "$SHARE_HOST/ios-sim.snap" \
            >"$SHARE_HOST/post-ios-to-mac-hv.out"
        xcrun simctl spawn "$IOS_UDID" "$IOS_BIN" --threaded --restore "$SHARE_HOST/mac-shadow.snap" \
            --root "$PACK_HOST" --state "$MAC_HOME" >"$SHARE_HOST/post-mac-shadow-to-ios.out"
        xcrun simctl spawn "$IOS_UDID" "$IOS_BIN" --threaded --restore "$SHARE_HOST/linux-arm64.snap" \
            --root "$PACK_HOST" --state "$MAC_HOME" >"$SHARE_HOST/post-linux-to-ios.out"
        check_ticks "iOS Sim (threaded)   -> macOS arm64 (shadow)" "$SHARE_HOST/pre-ios-sim.out" "$SHARE_HOST/post-ios-to-mac-shadow.out"
        check_ticks "iOS Sim (threaded)   -> macOS arm64 (hv)" "$SHARE_HOST/pre-ios-sim.out" "$SHARE_HOST/post-ios-to-mac-hv.out"
        check_ticks "iOS Sim (threaded)   -> Linux aarch64" "$SHARE_HOST/pre-ios-sim.out" "$SHARE_HOST/post-ios-to-linux.out"
        check_ticks "macOS arm64 (shadow) -> iOS Sim (threaded)" "$SHARE_HOST/pre-mac-shadow.out" "$SHARE_HOST/post-mac-shadow-to-ios.out"
        check_ticks "Linux aarch64        -> iOS Sim (threaded)" "$SHARE_HOST/pre-linux.out" "$SHARE_HOST/post-linux-to-ios.out"
    fi

    # 5. Lossless PTY migration (macOS arm64 <-> Linux aarch64) + unified run -t primary shell migration
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" run --name mpty --root "$PACK_HOST" /usr/bin/pty_migrate_test \
        >"$SHARE_HOST/pre-mac-pty.out" 2>"$SHARE_HOST/pre-mac-pty.err" &
    P=$!
    wait_tick1 "$SHARE_HOST/pre-mac-pty.out"
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" snapshot --exit mpty "$SHARE_HOST/mac-pty.snap"
    wait "$P" || true

    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" run -t --tty-size 111x37 --name mrunt --root "$PACK_HOST" \
        /bin/busybox sh -c 'echo READY_RUNT; i=0; while [ $i -lt 30000 ]; do i=$((i+1)); done; echo "AFTER $(tty) $(stty size)"; echo RUN_T_MIGRATE_OK' \
        </dev/null >"$SHARE_HOST/pre-mac-runt.out" 2>"$SHARE_HOST/pre-mac-runt.err" &
    P=$!
    i=0
    while [ "$i" -lt 100 ] && ! grep -q 'READY_RUNT' "$SHARE_HOST/pre-mac-runt.out" 2>/dev/null; do
        sleep 0.05
        i=$((i + 1))
    done
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" snapshot --exit mrunt "$SHARE_HOST/mac-runt.snap"
    wait "$P" || true

    python3 tests/matrix/qemu_linux.py run aarch64 -- "
set -eu
export VMIA_HOME=/tmp/vmia-xmig-pty
mkdir -p \"\$VMIA_HOME\"
\"$LINUX_VMIA\" restore --root \"$PACK_GUEST\" \"$SHARE_GUEST/mac-pty.snap\" | grep -qx 'PTY_MIGRATE_OK'
\"$LINUX_VMIA\" restore --root \"$PACK_GUEST\" \"$SHARE_GUEST/mac-runt.snap\" </dev/null | tr -d '\\r' >\"$SHARE_GUEST/post-mac-runt-to-linux.out\"
grep -q 'AFTER /dev/pts/0 37 111' \"$SHARE_GUEST/post-mac-runt-to-linux.out\"
grep -q 'RUN_T_MIGRATE_OK' \"$SHARE_GUEST/post-mac-runt-to-linux.out\"
\"$LINUX_VMIA\" run --name lpty --root \"$PACK_GUEST\" /usr/bin/pty_migrate_test >\"$SHARE_GUEST/pre-linux-pty.out\" 2>&1 &
P=\$!
i=0
while [ \"\$i\" -lt 100 ] && ! grep -q '^tick 1$' \"$SHARE_GUEST/pre-linux-pty.out\" 2>/dev/null; do
    sleep 0.05
    i=\$((i + 1))
done
\"$LINUX_VMIA\" snapshot --exit lpty \"$SHARE_GUEST/linux-pty.snap\"
wait \"\$P\" || true
"

    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" restore --root "$PACK_HOST" "$SHARE_HOST/linux-pty.snap" | grep -qx 'PTY_MIGRATE_OK'
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" restore --debug engine=hv --root "$PACK_HOST" "$SHARE_HOST/linux-pty.snap" | grep -qx 'PTY_MIGRATE_OK'
    printf '[OK] lossless PTY & run -t primary shell migration (macOS arm64 <-> Linux aarch64)\n'
    printf 'CROSS_OS_MIGRATE_AARCH64_OK\n'
else
    MAC_VMIA="$REPO_ROOT/$OUT_REL/macos-x86_64"
    PACK_HOST="$REPO_ROOT/$OUT_REL/alpine-x86_64.pack"
    PACK_GUEST="/mnt/repo/$OUT_REL/alpine-x86_64.pack"
    LINUX_VMIA="/mnt/repo/$OUT_REL/linux-x86_64/vmia"
    CPU="x86-64-v2"

    # 1. Freeze on macOS x86_64 (Rosetta 2)
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" run --name mros --cpu "$CPU" --root "$PACK_HOST" /usr/bin/counter \
        >"$SHARE_HOST/pre-mac-rosetta.out" 2>"$SHARE_HOST/pre-mac-rosetta.err" &
    P=$!
    wait_tick1 "$SHARE_HOST/pre-mac-rosetta.out"
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" snapshot --exit mros "$SHARE_HOST/mac-rosetta.snap"
    wait "$P" || true

    # 2. Single QEMU Linux x86_64 session: restore Rosetta snapshot + freeze Linux snapshot
    python3 tests/matrix/qemu_linux.py run x86_64 -- "
set -eu
export VMIA_HOME=/tmp/vmia-xmig-linux
mkdir -p \"\$VMIA_HOME\"
\"$LINUX_VMIA\" restore --root \"$PACK_GUEST\" \"$SHARE_GUEST/mac-rosetta.snap\" >\"$SHARE_GUEST/post-mac-rosetta-to-linux.out\"
\"$LINUX_VMIA\" run --name lx --cpu \"$CPU\" --root \"$PACK_GUEST\" /usr/bin/counter >\"$SHARE_GUEST/pre-linux.out\" 2>\"$SHARE_GUEST/pre-linux.err\" &
P=\$!
i=0
while [ \"\$i\" -lt 100 ] && ! grep -q '^tick 1$' \"$SHARE_GUEST/pre-linux.out\" 2>/dev/null; do
    sleep 0.1
    i=\$((i + 1))
done
\"$LINUX_VMIA\" snapshot --exit lx \"$SHARE_GUEST/linux-x86_64.snap\"
wait \"\$P\" || true
"

    # 3. Restore Linux snapshot on macOS x86_64 (Rosetta 2)
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" restore --root "$PACK_HOST" "$SHARE_HOST/linux-x86_64.snap" \
        >"$SHARE_HOST/post-linux-to-mac-rosetta.out"

    check_ticks "macOS Rosetta -> Linux x86_64" "$SHARE_HOST/pre-mac-rosetta.out" "$SHARE_HOST/post-mac-rosetta-to-linux.out"
    check_ticks "Linux x86_64  -> macOS Rosetta" "$SHARE_HOST/pre-linux.out" "$SHARE_HOST/post-linux-to-mac-rosetta.out"
    # 4. Lossless PTY migration (macOS Rosetta -> Linux x86_64)
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" run --name mptyx --cpu "$CPU" --root "$PACK_HOST" /usr/bin/pty_migrate_test \
        >"$SHARE_HOST/pre-mac-pty-x64.out" 2>"$SHARE_HOST/pre-mac-pty-x64.err" &
    P=$!
    wait_tick1 "$SHARE_HOST/pre-mac-pty-x64.out"
    VMIA_HOME="$MAC_HOME" "$MAC_VMIA" snapshot --exit mptyx "$SHARE_HOST/mac-pty-x64.snap"
    wait "$P" || true
    python3 tests/matrix/qemu_linux.py run x86_64 -- \
        "\"$LINUX_VMIA\" restore --root \"$PACK_GUEST\" \"$SHARE_GUEST/mac-pty-x64.snap\" | grep -qx 'PTY_MIGRATE_OK'"
    printf '[OK] lossless PTY migration (macOS Rosetta -> Linux x86_64)\n'
    printf 'CROSS_OS_MIGRATE_X86_64_OK\n'
fi
