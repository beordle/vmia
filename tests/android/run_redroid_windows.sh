#!/bin/sh
# ReDroid 10 x86-64 on the Windows x64 worker, run under wine on a Linux host, toward sys.boot_completed.
# Usage: sh tests/android/run_redroid_windows.sh VMIA_EXE REDROID_ROOTFS
# VMIA_EXE is runtime/tools/build_windows.sh's vmia.exe, or its --engine-test vmia-engine-test.exe,
# which runs without the AppContainer that wine has none of. REDROID_ROOTFS is the image's layer
# unpacked by tests/android/unpack_layer.py (runtime/refactor/43-android-devices.md, "x86-64 ReDroid
# 在 Windows worker 上").
#
# A Windows host directory keeps a guest file's owner in an NTFS extended attribute, which wine has
# none of, so the whole root is one rootfs pack (runtime/tools/pack_rootfs.py: owners, modes and links
# in its records), with the changes in memory (--root PACK:rw). Run as tests/android/run_redroid_shadow.sh
# runs the Linux worker otherwise: --allow-setuid, init with a tmpfs on /data, and the same changes to
# the vendor partition's properties.
# VMIA_ANDROID_BOOT_SECONDS bounds the wait for sys.boot_completed (default 600).
# VMIA_ANDROID_STABLE_SECONDS reads it again after this many seconds (default 20).
# VMIA_ANDROID_RUN_OPTIONS adds options to the instance's `vmia run`.
# VMIA_ANDROID_STATE=DIR is a state directory that outlives the run: the pack is made there once.
# WINE is the wine to run (default: wine on PATH), WINEPREFIX its prefix (default: STATE/wineprefix),
# ZIG the zig that builds the helper.
# The state directory it prints keeps boot.log, kmsg.log (what init writes to /dev/kmsg, from the
# start: tests/android/launch_tmpfs_init.c --kmsg) and logcat.log; the pack (about 2 GB) goes when it ends,
# unless VMIA_ANDROID_KEEP=1 or VMIA_ANDROID_STATE is given.
set -eu
if [ "$#" -ne 2 ]; then
    echo 'usage: run_redroid_windows.sh VMIA_EXE REDROID_ROOTFS' >&2
    exit 2
fi
exe=$1
root=$2
boot_seconds=${VMIA_ANDROID_BOOT_SECONDS:-600}
stable=${VMIA_ANDROID_STABLE_SECONDS:-20}
for value in "$boot_seconds" "$stable"; do
    case "$value" in
        '' | *[!0-9]*) echo 'invalid VMIA_ANDROID_BOOT_SECONDS or VMIA_ANDROID_STABLE_SECONDS' >&2; exit 2 ;;
    esac
done
[ -x "$root/system/bin/app_process64" ] || { echo "not an unpacked ReDroid root: $root" >&2; exit 2; }
[ -f "$exe" ] || { echo "no such worker: $exe" >&2; exit 2; }
wine=$(command -v "${WINE:-wine}") || { echo 'wine not found; set WINE' >&2; exit 2; }
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exe=$(CDPATH= cd -- "$(dirname -- "$exe")" && pwd)/$(basename -- "$exe")
kept=${VMIA_ANDROID_STATE:-}
if [ -n "$kept" ]; then
    mkdir -p "$kept"
    state=$(CDPATH= cd -- "$kept" && pwd)
else
    state=$(mktemp -d /tmp/vmia-redroid-windows.XXXX)
fi
echo "$state"
# Wine sees the Linux file system as drive Z:.
windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }
prefix=${WINEPREFIX:-$state/wineprefix}
mkdir -p "$state/probe" "$state/home"
# Wine starts in an environment of its own: some variables of a caller's (a sandbox's) crash wineserver.
vmia() {
    env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        VMIA_HOME="$(windows_path "$state/home")" "$wine" "$exe" "$@"
}
"${ZIG:-zig}" cc -target x86_64-linux-musl -static -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$here/launch_tmpfs_init.c" -o "$state/probe/launch-tmpfs-init"
if [ ! -f "$state/redroid.pack" ]; then
    # A copy of the tree whose files are the image's own (hard links where they can be), but for the
    # two property files it changes, which are new files.
    rm -rf "$state/root"
    cp -al "$root" "$state/root" 2>/dev/null || { rm -rf "$state/root"; cp -a "$root" "$state/root"; }
    for name in default.prop build.prop; do
        cp "$state/root/vendor/$name" "$state/$name"
        rm "$state/root/vendor/$name"
        mv "$state/$name" "$state/root/vendor/$name"
    done
    python3 -I -B - "$state" "$here/../../runtime/tools" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[2])
from pack_rootfs import pack_rootfs

state = Path(sys.argv[1])
root = state / 'root'
for name in ('default.prop', 'build.prop'):
    path = root / 'vendor' / name
    old = text = path.read_text()
    text = text.replace('ro.product.first_api_level=29', 'ro.product.first_api_level=27')
    if name == 'build.prop' and 'ro.hardware.egl=swiftshader' not in text:
        text += ('\nro.hardware.egl=swiftshader\nro.hardware.gralloc=redroid\n'
                 'ro.hardware.vulkan=pastel\ndebug.stagefright.ccodec=1\n')
    if text != old:
        path.write_text(text)
pack_rootfs(root, state / 'redroid.pack.part', ['.'])
PY
    mv "$state/redroid.pack.part" "$state/redroid.pack"
    rm -rf "$state/root"
fi
setuid=--allow-setuid
[ "${VMIA_ANDROID_ALLOW_SETUID:-1}" = 0 ] && setuid=
# shellcheck disable=SC2086 # the options are words
vmia run --name redroid $setuid ${VMIA_ANDROID_RUN_OPTIONS:-} --root "$(windows_path "$state/redroid.pack"):rw" \
    -v "$(windows_path "$state/probe"):/boot-probe" /boot-probe/launch-tmpfs-init --kmsg /boot-probe/kmsg.log /init \
    androidboot.hardware=redroid >"$state/boot.log" 2>&1 &
runner=$!
finish() {
    vmia stop redroid >"$state/stop.log" 2>&1 || true
    wait "$runner" 2>/dev/null || true
    cp "$state/probe/kmsg.log" "$state/kmsg.log" 2>/dev/null || true
    [ "${VMIA_ANDROID_KEEP:-0}" = 1 ] || [ -n "$kept" ] || rm -f "$state/redroid.pack"
}
trap finish EXIT
# Into a file, not a pipe: a client that timeout ends leaves the guest's program, a worker of its
# own, holding what it writes to.
getprop() {
    timeout -s KILL 60 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        VMIA_HOME="$(windows_path "$state/home")" "$wine" "$exe" exec redroid /system/bin/getprop "$1" \
        >"$state/getprop.out" 2>>"$state/exec.err" || true
    tr -d '\r' <"$state/getprop.out"
}
started=$(date +%s)
logging=
while [ $(( $(date +%s) - started )) -lt "$boot_seconds" ]; do
    if ! kill -0 "$runner" 2>/dev/null; then
        echo 'the instance ended before sys.boot_completed' >&2
        tail -20 "$state/boot.log" >&2
        tail -20 "$state/probe/kmsg.log" 2>/dev/null | cut -d';' -f2- >&2 || true
        exit 1
    fi
    if [ -z "$logging" ] && [ "$(getprop init.svc.logd)" = running ]; then
        vmia exec redroid /system/bin/logcat -v threadtime >"$state/logcat.log" 2>&1 &
        logging=1
    fi
    if [ "$(getprop sys.boot_completed)" = 1 ]; then
        echo "sys.boot_completed=1 after $(( $(date +%s) - started )) s"
        sleep "$stable"
        if [ "$(getprop sys.boot_completed)" != 1 ]; then
            echo "sys.boot_completed did not stay 1 for $stable s" >&2
            exit 1
        fi
        echo "still 1 after $stable s"
        exit 0
    fi
    sleep 5
done
echo "no sys.boot_completed in $boot_seconds s" >&2
vmia exec redroid /system/bin/getprop >"$state/props.txt" 2>&1 || true
exit 1
