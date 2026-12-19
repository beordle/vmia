#!/bin/sh
# ReDroid 10 x86-64 on the Linux x86-64 worker (the shadow engine), to sys.boot_completed.
# Usage: sh tests/android/run_redroid_shadow.sh VMIA REDROID_ROOTFS
# REDROID_ROOTFS is the image's layer unpacked by tests/android/unpack_layer.py, which keeps the
# links and the owners (runtime/refactor/43-android-devices.md, "x86-64 ReDroid 在 Linux shadow 上").
# VMIA_ANDROID_BOOT_SECONDS bounds the wait for sys.boot_completed (default 300).
# VMIA_ANDROID_STABLE_SECONDS reads it again after this many seconds (default 20).
# The state directory it prints keeps boot.log, logcat.log and the copies it ran.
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
[ -x "$root/system/bin/app_process64" ] || { echo "not an unpacked ReDroid root: $root" >&2; exit 2; }
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
state=$(mktemp -d /tmp/vmia-redroid-shadow.XXXX)
echo "$state"
export VMIA_HOME="$state"
mkdir -p "$state/probe"
# The two large partitions stay host directories (immutable); the small init ramdisk is packed, so
# that the root mount has a fresh tmpfs upper. cp -a keeps the links and vmia's owner records.
cp -a "$root" "$state/root"
mv "$state/root/system" "$state/system"
mv "$state/root/vendor" "$state/vendor"
mkdir "$state/root/system" "$state/root/vendor"
"${ZIG:-zig}" cc -target x86_64-linux-musl -static -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$here/launch_tmpfs_init.c" -o "$state/probe/launch-tmpfs-init"
python3 -I -B - "$state" "$here/../../runtime/tools" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[2])
from pack_rootfs import pack_rootfs

state = Path(sys.argv[1])
root = state / 'root'
# 64-bit only: the 32-bit zygote and its x86 ABI are not run (refactor/43-android-devices.md).
system = state / 'system/build.prop'
text = system.read_text()
text = text.replace('ro.product.cpu.abilist=x86_64,x86', 'ro.product.cpu.abilist=x86_64')
text = text.replace('ro.product.cpu.abilist32=x86', 'ro.product.cpu.abilist32=')
system.write_text(text)
for name in ('default.prop', 'build.prop'):
    path = state / 'vendor' / name
    text = path.read_text()
    text = text.replace('ro.zygote=zygote64_32', 'ro.zygote=zygote64')
    text = text.replace('ro.vendor.product.cpu.abilist=x86_64,x86', 'ro.vendor.product.cpu.abilist=x86_64')
    text = text.replace('ro.vendor.product.cpu.abilist32=x86', 'ro.vendor.product.cpu.abilist32=')
    text = text.replace('ro.product.first_api_level=29', 'ro.product.first_api_level=27')
    if name == 'build.prop':
        text += ('\nro.hardware.egl=swiftshader\nro.hardware.gralloc=redroid\n'
                 'ro.hardware.vulkan=pastel\ndebug.stagefright.ccodec=1\n')
    path.write_text(text)
primary = (root / 'init.zygote64_32.rc').read_text().split('service zygote_secondary ', 1)[0]
(root / 'init.zygote64.rc').write_text(primary)
pack_rootfs(root, state / 'init.pack', ['.'])
PY
"$vmia" run --name redroid \
    --root "$state/init.pack:rw" -v "$state/system:/system:immutable" -v "$state/vendor:/vendor:immutable" \
    -v "$state/probe:/boot-probe:ro" /boot-probe/launch-tmpfs-init /init androidboot.hardware=redroid \
    >"$state/boot.log" 2>&1 &
runner=$!
trap '"$vmia" stop redroid >"$state/stop.log" 2>&1 || true; wait "$runner" 2>/dev/null || true' EXIT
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
