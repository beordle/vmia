#!/bin/sh
# ReDroid 10 on the Linux x86-64 worker (the shadow engine), to sys.boot_completed: the x86-64 image,
# or the arm64 one, whose programs run as AArch64 guests on the cross path (worker/cross_aarch64_elf.c).
# Usage: sh tests/android/run_redroid_shadow.sh VMIA REDROID_ROOTFS
# REDROID_ROOTFS is the image's layer unpacked by tests/android/unpack_layer.py, which keeps the
# links and the owners (runtime/refactor/43-android-devices.md, "x86-64 ReDroid 在 Linux shadow 上").
# VMIA_ANDROID_BOOT_SECONDS bounds the wait for sys.boot_completed (default 300).
# VMIA_ANDROID_STABLE_SECONDS reads it again after this many seconds (default 20).
# VMIA_ANDROID_RUN_OPTIONS adds options to the instance's `vmia run` (--debug shadow-perfmap, ...).
# The instance runs with --allow-setuid, as the image expects of a kernel: its programs' file
# capabilities count (surfaceflinger's CAP_SYS_NICE, run-as's CAP_SETUID and CAP_SETGID), and so does
# the set-user-ID bit of /system/xbin/su (runtime/refactor/15-credentials.md, section 28).
# VMIA_ANDROID_ALLOW_SETUID=0 runs it without, as on a nosuid mount.
# The state directory it prints keeps boot.log and logcat.log; the copies of the partitions it ran
# (about 2 GB) go when it ends, unless VMIA_ANDROID_KEEP=1.
# VMIA_ANDROID_SCREEN=WxH gives the instance a screen (runtime/core/instance/screen.h): /dev/fb0 and
# the touchscreen /dev/input/event0, shown in a window of the host's display (VMIA_ANDROID_DISPLAY:
# headless, the default, or x11 for the X server of $DISPLAY). The image's own hwcomposer.redroid
# sends frames to a socket of ReDroid's, not to a display; the board is then named vmia
# (androidboot.hardware), which has no hwcomposer module, so that the composer HAL falls back to
# the gralloc module's framebuffer (HWC2OnFbAdapter) as on a device whose kernel gives fbdev alone,
# and ro.hardware.gatekeeper keeps the image's gatekeeper. Nothing else of the image changes.
# VMIA_ANDROID_STATE=DIR is a state directory that outlives the run: the partitions are copied there
# once and kept, and so are the translations each run keeps as the script stops it
# (runtime/refactor/30-persistent-translations.md), which the next run with the same DIR takes.
set -eu
if [ "$#" -ne 2 ]; then
    echo 'usage: run_redroid_shadow.sh VMIA REDROID_ROOTFS' >&2
    exit 2
fi
vmia=$1
root=$2
boot_seconds=${VMIA_ANDROID_BOOT_SECONDS:-300}
stable=${VMIA_ANDROID_STABLE_SECONDS:-20}
for value in "$boot_seconds" "$stable"; do
    case "$value" in
        '' | *[!0-9]*) echo 'invalid VMIA_ANDROID_BOOT_SECONDS or VMIA_ANDROID_STABLE_SECONDS' >&2; exit 2 ;;
    esac
done
screen=${VMIA_ANDROID_SCREEN:-}
board=redroid
gui=
if [ -n "$screen" ]; then
    case "$screen" in
        *[!0-9x]* | x* | *x | *x*x*) echo 'invalid VMIA_ANDROID_SCREEN (WIDTHxHEIGHT)' >&2; exit 2 ;;
    esac
    case "${VMIA_ANDROID_DISPLAY:-headless}" in
        headless) gui="--gui=headless,screen=$screen,wayland=off" ;;
        x11) gui="--gui=screen=$screen,wayland=off" ;;
        *) echo 'invalid VMIA_ANDROID_DISPLAY (headless or x11)' >&2; exit 2 ;;
    esac
    board=vmia
fi
[ -x "$root/system/bin/app_process64" ] || { echo "not an unpacked ReDroid root: $root" >&2; exit 2; }
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
kept=${VMIA_ANDROID_STATE:-}
if [ -n "$kept" ]; then
    mkdir -p "$kept"
    state=$(CDPATH= cd -- "$kept" && pwd)
else
    state=$(mktemp -d /tmp/vmia-redroid-shadow.XXXX)
fi
echo "$state"
export VMIA_HOME="$state"
mkdir -p "$state/probe"
# The two large partitions stay host directories (immutable); the small init ramdisk is packed, so
# that the root mount has a fresh tmpfs upper. cp -a keeps the links and vmia's owner records.
if [ ! -d "$state/system" ]; then
    cp -a "$root" "$state/root"
    mv "$state/root/system" "$state/system"
    mv "$state/root/vendor" "$state/vendor"
    mkdir "$state/root/system" "$state/root/vendor"
fi
# The launcher is a program of the image's own architecture (ELF e_machine of its init: 0xb7 AArch64),
# so that its exec of /init stays in one guest machine.
arch=x86_64
[ "$(od -An -tx1 -j18 -N1 "$state/system/bin/init" | tr -d ' ')" = b7 ] && arch=aarch64
"${ZIG:-zig}" cc -target $arch-linux-musl -static -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$here/launch_tmpfs_init.c" -o "$state/probe/launch-tmpfs-init"
# The image keeps both zygotes: an x86-64 one its IA-32 zygote, an arm64 one its AArch32 zygote, which
# runs on the worker's AArch32 path (runtime/refactor/58-aarch32.md). VMIA_ANDROID_64ONLY=1 makes an
# arm64 image the 64-bit-only device AOSP also builds: zygote64 alone (init.zygote64.rc is AOSP's, the
# primary service of init.zygote64_32.rc) and no 32-bit ABI in the lists.
python3 -I -B - "$state" "$here/../../runtime/tools" "$arch" "${VMIA_ANDROID_64ONLY:-0}" <<'PY'
from pathlib import Path
import re
import sys
sys.path.insert(0, sys.argv[2])
from pack_rootfs import pack_rootfs

state = Path(sys.argv[1])
root = state / 'root'
if sys.argv[3] == 'aarch64' and sys.argv[4] == '1':
    both = (root / 'init.zygote64_32.rc').read_text()
    (root / 'init.zygote64.rc').write_text(both.split('\n\nservice zygote_secondary ')[0] + '\n')
    for path in (state / 'vendor' / 'default.prop', state / 'system' / 'build.prop', state / 'vendor' / 'build.prop'):
        old = text = path.read_text()
        text = text.replace('ro.zygote=zygote64_32', 'ro.zygote=zygote64')
        text = re.sub(r'^(ro(?:\.vendor)?\.product\.cpu\.abilist)=.*$', r'\1=arm64-v8a', text, flags=re.M)
        text = re.sub(r'^(ro(?:\.vendor)?\.product\.cpu\.abilist32)=.*$', r'\1=', text, flags=re.M)
        if text != old:
            path.write_text(text)
for name in ('default.prop', 'build.prop'):
    path = state / 'vendor' / name
    old = text = path.read_text()
    text = text.replace('ro.product.first_api_level=29', 'ro.product.first_api_level=27')
    if name == 'build.prop':
        # Each line once, also in a kept state's copy of an older run.
        for line in ('ro.hardware.egl=swiftshader', 'ro.hardware.gralloc=redroid', 'ro.hardware.vulkan=pastel',
                     'debug.stagefright.ccodec=1', 'ro.hardware.gatekeeper=redroid'):
            if line not in text.split('\n'):
                text += ('' if text.endswith('\n') else '\n') + line + '\n'

    if text != old:
        path.write_text(text)
pack_rootfs(root, state / 'init.pack', ['.'])
PY
setuid=--allow-setuid
[ "${VMIA_ANDROID_ALLOW_SETUID:-1}" = 0 ] && setuid=
# shellcheck disable=SC2086 # the options are words
"$vmia" run --name redroid $setuid $gui ${VMIA_ANDROID_RUN_OPTIONS:-} \
    --root "$state/init.pack:rw" -v "$state/system:/system:immutable" -v "$state/vendor:/vendor:immutable" \
    -v "$state/probe:/boot-probe:ro" /boot-probe/launch-tmpfs-init /init androidboot.hardware=$board \
    >"$state/boot.log" 2>&1 &
runner=$!
finish() {
    "$vmia" stop redroid >"$state/stop.log" 2>&1 || true
    wait "$runner" 2>/dev/null || true
    [ "${VMIA_ANDROID_KEEP:-0}" = 1 ] || [ -n "$kept" ] ||
        rm -rf "$state/system" "$state/vendor" "$state/root" "$state/init.pack" "$state/cache"
}
trap finish EXIT
getprop() {
    timeout -s KILL 20 "$vmia" exec redroid /system/bin/getprop "$1" 2>>"$state/exec.err" || true
}
started=$(date +%s)
logging=
while [ $(( $(date +%s) - started )) -lt "$boot_seconds" ]; do
    if ! kill -0 "$runner" 2>/dev/null; then
        echo 'the instance ended before sys.boot_completed' >&2
        tail -20 "$state/boot.log" >&2
        exit 1
    fi
    if [ -z "$logging" ] && [ "$(getprop init.svc.logd)" = running ]; then
        "$vmia" exec redroid /system/bin/logcat -v threadtime >"$state/logcat.log" 2>&1 &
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
exit 1
